/* The idle skip for loops that wait (r4300/idle_yield.h) is exact: a synthetic
 * idle thread spinning in `for (;;) yield();`, and one that waits for a word
 * the interrupt handler changes, give the same machine with the skip on as
 * with it off (PARALLEL_N64_IDLE_YIELD=0), on every engine.
 *
 * yield() is shaped like libultra's osYieldThread: it saves registers to a
 * thread record and a stack frame, links and unlinks the record, disables
 * and restores interrupts through Status, reads MI_INTR_MASK and writes it
 * back unchanged, and runs a short counted loop with interrupts on. COP0
 * Compare interrupts at a period that changes from event to event, so they
 * land at different points of it; the handler records Count, EPC, Cause and
 * Random, moves Compare on and returns, and the last stops the run. VI events (no CPU interrupt) fall in
 * between and end skips too. The two runs must agree on those records, on
 * every GPR and Count at the stop, and on the thread record and stack.
 *
 * The skip must also take place where it applies (the pure interpreter, the
 * block JIT, the cached interpreter), and nowhere
 * else: not when a turn changes memory or reads Count. The per-session count
 * of loop entries must be the same with the skip on and off, and nonzero on
 * every engine; the count of skipped turns zero with it off. Each case
 * runs in kseg0 and through a TLB mapping (Indiana Jones runs its idle loop
 * at 0x40000000), at CountPerOp 1 to 3, at half a tick per instruction and
 * under the CPU cost model, where a turn may end inside a tick. yield() is on
 * another page than the loop, as osYieldThread is, so a turn leaves the
 * loop's block and comes back to it.
 *
 * The threads that wait have the loops games have: a load, a branch back; the
 * load in the slot of a branch to itself; the load in a function with a stack
 * frame; a test that leaves and a J back; the last words of a cartridge. Only
 * the block JIT skips them. Loops that look alike but count their turns,
 * store, or read Count must run in full on every engine.
 *
 * What the probe has learnt of a loop is not in the savestate, so a state
 * loaded in the middle must go on the same in the process that made it as in
 * one that has just started. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "support/cpu_harness.h"
#include "main/savestates.h"
#include "r4300/cached_interp.h"
#include "r4300/cpu_time_model.h"
#include "r4300/idle_yield.h"
#include "r4300/r4300.h"
#include "r4300/r4300_core.h"

#define EVENTS 12
#define FIRST_EVENT 50000u
#define PERIOD 300007u

#define CODE_PHYS 0x40000u   /* the loop, at +0x100 */
#define DATA_PHYS 0x41000u   /* thread record */
#define YIELD_PHYS 0x42000u  /* yield(), at +0x200 */
/* The same in cache lines that something else needs too: */
#define DATA_EVICTED 0x46000u      /* the handler's records */
#define YIELD_EVICTED 0x43F80u     /* the handler */
#define YIELD_IN_CONFLICT 0x43F00u /* the loop */
#define STACK_TOP 0x80030000u
#define RECORDS 0x80010000u  /* event count, then Count, EPC, Cause, Random per event */

enum variant { IDLE, BUSY, READS_COUNT,
   WAIT_WORD, WAIT_SLOT, WAIT_CALL, WAIT_JUMP, WAIT_ROM_END, WAIT_COUNTS, WAIT_STORES, WAIT_CLOCK, VARIANTS };

/* What happens at the third event: nothing, or the machine is saved and
 * loaded, going on with what the probe learnt or, as in a new process,
 * without. */
enum reload { NO_RELOAD, RELOAD_HERE, RELOAD_FRESH };

struct outcome
{
   uint32_t records[4 + 4 * EVENTS];
   uint64_t gpr[32];
   uint32_t count;
   uint32_t data[64];
   uint32_t stack[64];
   uint64_t instructions, nullified;   /* the cost model's totals */
   struct idle_yield_stats stats;
};

/* How time is charged: count_per_op >> shift ticks for each instruction, or
 * by the cost model (which has no cached interpreter). There the first turn
 * after an interrupt that evicted the thread's data or code takes longer
 * than the next, and may not be multiplied. With `bus` the loop and yield()
 * evict each other from the I-cache, and what a line fill waits for the
 * RDRAM bus changes from one to the next: no turn may be skipped.
 * The I-cache is indexed by virtual addresses, so yield() conflicts only in
 * kseg0. */
struct charge
{
   const char *name;
   unsigned cpo, shift;
   int model, bus;
   uint32_t yield, data;
};
static const struct charge *charge;

static unsigned fills;
static uint32_t uneven_bus_wait(enum cpu_bus_access kind, uint32_t paddr, uint32_t bytes, uint32_t ahead)
{
   (void)kind; (void)paddr; (void)bytes; (void)ahead;
   return ++fills % 5;
}

static enum reload reload;
static unsigned events_seen;
static int reloaded;

/* A loop of two words at the very end of a cartridge whose size is no
 * multiple of 4 KiB: what looks for the four of a yield loop there must not
 * read past it. */
#define ROM_SIZE 0x1804u
#define ROM_LOOP (0x90000000u + ROM_SIZE - 8)
static int loop_in_rom;

static void prepare(void)
{
   if (loop_in_rom)
   {
      uint32_t *const last = (uint32_t *)(void *)(cpu_harness_cartridge(ROM_SIZE) + ROM_SIZE - 8);
      last[0] = mips_beq(R0, R0, -1);
      last[1] = mips_lw(V0, 0, S1);
   }
   count_per_op = charge->cpo;
   count_shift = charge->shift;
}

static void at_event(void)
{
   static unsigned char state[24u << 20];

   if (++events_seen != 3 || reload == NO_RELOAD)
      return;
   if (!savestates_save_m64p(state, sizeof(state)))
      return;
   if (get_r4300_emumode() != 0)
   {
      free_blocks();
      init_blocks();
      savestates_load_set_pc(UINT32_C(0xA4000040));
   }
   reloaded = savestates_load_m64p(state, savestates_get_m64p_size());
   if (reload == RELOAD_FRESH)
      idle_yield_init();
}

static uint32_t mips_and(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x24); }
static uint32_t mips_lbu(unsigned rt, int16_t off, unsigned base) { return mips_i(0x24, base, rt, (uint16_t)off); }
static uint32_t mips_addu(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x21); }
static uint32_t mips_sll(unsigned rd, unsigned rt, unsigned sa) { return mips_r(0, rt, rd, sa, 0x00); }

/* The idle thread's loop at virtual `code` (physical CODE_PHYS) and yield()
 * at virtual `yield` (physical `yield_phys`), with the thread record at
 * virtual `data`. An idle turn is an odd number of instructions, so at half
 * a tick for each it does not end on a tick. */
static void load_thread(uint32_t code, uint32_t yield, uint32_t yield_phys, uint32_t data, enum variant v)
{
   struct mips_program loop, y;
   size_t back;

   loop.count = 0;
   emit(&loop, mips_jal(yield + 0x200));
   emit(&loop, mips_nop());
   emit(&loop, mips_j(code + 0x100));
   emit(&loop, mips_nop());
   cpu_harness_load(CODE_PHYS + 0x100, loop.words, loop.count);

   y.count = 0;
   emit(&y, mips_addiu(SP, SP, -32));
   emit(&y, mips_sw(RA, 28, SP));
   emit(&y, mips_sw(S0, 24, SP));
   emit_li(&y, S1, data);
   /* Interrupts off, as __osDisableInt. */
   emit(&y, mips_mfc0(T0, 12));
   emit(&y, mips_addiu(AT, R0, -2));
   emit(&y, mips_and(T1, T0, AT));
   emit(&y, mips_mtc0(T1, 12));
   /* The context save. */
   emit(&y, mips_sd(S0, 0, S1));
   emit(&y, mips_sd(SP, 8, S1));
   emit(&y, mips_sd(RA, 16, S1));
   emit(&y, mips_sw(T0, 24, S1));
   /* Into the run queue and out again. */
   emit(&y, mips_lw(T2, 32, S1));
   emit(&y, mips_sw(S1, 32, S1));
   emit(&y, mips_sw(T2, 32, S1));
   emit(&y, mips_lbu(T5, 40, S1));
   emit(&y, mips_sb(T5, 40, S1));
   emit(&y, mips_sh(R0, 42, S1));
   /* The RCP interrupt mask, written back unchanged (0 sets and clears
    * nothing). */
   emit(&y, mips_lui(T3, 0xA430));
   emit(&y, mips_lw(T4, 0x000C, T3));
   emit(&y, mips_sw(R0, 0x000C, T3));
   if (v == BUSY)
   {
      /* A counter the turn moves on: no turn repeats the last. */
      emit(&y, mips_lw(T7, 48, S1));
      emit(&y, mips_addiu(T7, T7, 1));
      emit(&y, mips_sw(T7, 48, S1));
   }
   if (v == READS_COUNT)
      emit(&y, mips_mfc0(T7, 9));
   /* Interrupts back on, as __osRestoreInt: a Compare interrupt that came
    * due while they were off is taken here. */
   emit(&y, mips_mtc0(T0, 12));
   /* A short counted loop, with interrupts on: one that comes due here is
    * taken at a branch. */
   emit(&y, mips_addiu(T6, R0, 5));
   back = emit(&y, mips_addiu(T6, T6, -1));
   emit(&y, mips_bne(T6, R0, (int16_t)((int)back - (int)y.count - 1)));
   emit(&y, mips_nop());
   emit(&y, mips_lw(S0, 24, SP));
   emit(&y, mips_lw(RA, 28, SP));
   emit(&y, mips_jr(RA));
   emit(&y, mips_addiu(SP, SP, 32));
   cpu_harness_load(yield_phys + 0x200, y.words, y.count);
}

/* The thread that waits until the handler has counted one more event, then
 * works for a few instructions (more after each event) and waits again. */
static void load_waiting_thread(uint32_t code, uint32_t yield, uint32_t yield_phys, enum variant v)
{
   struct mips_program loop, f;
   size_t head, leave = 0, back;

   loop.count = 0;
   emit(&loop, mips_lui(S1, RECORDS >> 16));
   emit(&loop, mips_addiu(S2, R0, 0));
   emit(&loop, mips_addiu(V0, R0, 0));
   head = loop.count;
#define BACK_TO_HEAD ((int16_t)((int)head - (int)loop.count - 1))
   switch (v)
   {
      case WAIT_SLOT:
         emit(&loop, mips_i(0x14, V0, S2, 0xFFFF));   /* BEQL to itself */
         emit(&loop, mips_lw(V0, 0, S1));
         break;
      case WAIT_CALL:
         emit(&loop, mips_jal(yield + 0x200));
         emit(&loop, mips_nop());
         emit(&loop, mips_beq(V0, S2, BACK_TO_HEAD));
         emit(&loop, mips_nop());
         break;
      case WAIT_JUMP:
         emit(&loop, mips_lui(T0, RECORDS >> 16));
         emit(&loop, mips_lw(V0, 0, T0));
         leave = emit(&loop, mips_i(0x15, V0, S2, 0));  /* BNEL: its slot is nullified in every turn that waits */
         emit(&loop, mips_nop());
         emit(&loop, mips_j(code + 0x100 + 4 * (uint32_t)head));
         emit(&loop, mips_nop());
         loop.words[leave] = mips_i(0x15, V0, S2, (uint16_t)(loop.count - leave - 1));
         break;
      default:
         emit(&loop, mips_lui(T0, RECORDS >> 16));
         emit(&loop, mips_lw(V0, 0, T0));
         if (v == WAIT_COUNTS)
            emit(&loop, mips_addiu(S3, S3, 1));
         if (v == WAIT_STORES)
            emit(&loop, mips_sw(V0, 0x800, T0));
         if (v == WAIT_CLOCK)
            emit(&loop, mips_mfc0(S3, 9));
         emit(&loop, mips_beq(V0, S2, BACK_TO_HEAD));
         emit(&loop, mips_nop());
   }
#undef BACK_TO_HEAD
   emit(&loop, mips_addu(S2, V0, R0));
   emit(&loop, mips_addu(T1, V0, R0));
   back = emit(&loop, mips_addiu(T1, T1, -1));
   emit(&loop, mips_bne(T1, R0, (int16_t)((int)back - (int)loop.count - 1)));
   emit(&loop, mips_addiu(S0, S0, 3));
   emit(&loop, mips_j(code + 0x100 + 4 * (uint32_t)head));
   emit(&loop, mips_nop());
   cpu_harness_load(CODE_PHYS + 0x100, loop.words, loop.count);

   f.count = 0;
   emit(&f, mips_addiu(SP, SP, -8));
   emit(&f, mips_sw(S1, 0, SP));
   emit(&f, mips_lui(S1, RECORDS >> 16));
   emit(&f, mips_lw(V0, 0, S1));
   emit(&f, mips_lw(S1, 0, SP));
   emit(&f, mips_jr(RA));
   emit(&f, mips_addiu(SP, SP, 8));
   cpu_harness_load(yield_phys + 0x200, f.words, f.count);
}

/* The general exception vector: record the event, move Compare on, return;
 * the EVENTS-th event stops the run. Only k0 and k1 are used. */
static void load_handler(uint32_t period)
{
   struct mips_program h;
   size_t branch;

   h.count = 0;
   emit(&h, mips_lui(K1, RECORDS >> 16));
   emit(&h, mips_lw(K0, 0, K1));
   emit(&h, mips_addiu(K0, K0, 1));
   emit(&h, mips_sw(K0, 0, K1));
   emit(&h, mips_sll(K0, K0, 4));
   emit(&h, mips_addu(K1, K1, K0));
   emit(&h, mips_mfc0(K0, 9));
   emit(&h, mips_sw(K0, 0, K1));
   emit(&h, mips_mfc0(K0, 14));
   emit(&h, mips_sw(K0, 4, K1));
   emit(&h, mips_mfc0(K0, 13));
   emit(&h, mips_sw(K0, 8, K1));
   emit(&h, mips_mfc0(K0, 1));
   emit(&h, mips_sw(K0, 12, K1));
   emit_li(&h, K0, CPU_HARNESS_HOOK);
   emit(&h, mips_sw(R0, 0, K0));
   emit(&h, mips_lui(K1, RECORDS >> 16));
   emit(&h, mips_lw(K0, 0, K1));
   emit(&h, mips_addiu(K0, K0, -EVENTS));
   branch = emit(&h, mips_bne(K0, R0, 0));
   emit(&h, mips_nop());
   emit_stop(&h);
   h.words[branch] = mips_bne(K0, R0, (int16_t)((int)h.count - (int)branch - 1));
   /* The next one after PERIOD and eight ticks for each event so far: with
    * one period, a turn that divides it would put every event at one place. */
   emit(&h, mips_lui(K1, RECORDS >> 16));
   emit(&h, mips_lw(K1, 0, K1));
   emit(&h, mips_sll(K1, K1, 3));
   emit(&h, mips_mfc0(K0, 11));
   emit(&h, mips_addu(K0, K0, K1));
   emit_li(&h, K1, period);
   emit(&h, mips_addu(K0, K0, K1));
   emit(&h, mips_mtc0(K0, 11));
   /* The value the thread wrote to COP0 last, so that reads of registers
    * COP0 does not have give what they gave before the event. Otherwise the
    * first turn would not qualify for that alone, whatever it cost. */
   emit(&h, mips_mtc0(T0, 28));
   emit(&h, mips_eret());
   cpu_harness_load(0x180, h.words, h.count);
}

static int run(enum cpu_engine engine, int mapped, enum variant v, int skip, struct outcome *out)
{
   const uint32_t code = mapped ? 0x40000000u : 0x80000000u | CODE_PHYS;
   const uint32_t yield_phys = charge->yield, data_phys = charge->data;
   const uint32_t yield = mapped ? 0x40001000u : 0x80000000u | yield_phys;
   const uint32_t data = mapped ? 0x40002000u : 0x80000000u | data_phys;
   struct mips_program p;
   unsigned i;

   if (skip)
      unsetenv("PARALLEL_N64_IDLE_YIELD");
   else
      setenv("PARALLEL_N64_IDLE_YIELD", "0", 1);

   if (v >= WAIT_WORD)
      load_waiting_thread(code, yield, yield_phys, v);
   else
      load_thread(code, yield, yield_phys, data, v);
   /* The short loops that wait make enough turns in less time. */
   load_handler(v >= WAIT_WORD ? PERIOD / 4 : PERIOD);

   p.count = 0;
   if (mapped)
   {
      /* Two TLB entries, cached, dirty, valid, global: 0x40000000 ->
       * CODE_PHYS and 0x40001000 -> YIELD_PHYS; 0x40002000 -> `data_phys`
       * (its odd page invalid). */
      emit(&p, mips_mtc0(R0, 0));
      emit(&p, mips_mtc0(R0, 5));
      emit_li(&p, T0, 0x40000000u);
      emit(&p, mips_mtc0(T0, 10));
      emit_li(&p, T0, ((CODE_PHYS >> 12) << 6) | 0x1F);
      emit(&p, mips_mtc0(T0, 2));
      emit_li(&p, T0, ((YIELD_PHYS >> 12) << 6) | 0x1F);
      emit(&p, mips_mtc0(T0, 3));
      emit(&p, mips_tlbwi());
      emit_li(&p, T0, 1);
      emit(&p, mips_mtc0(T0, 0));
      emit_li(&p, T0, 0x40002000u);
      emit(&p, mips_mtc0(T0, 10));
      emit_li(&p, T0, ((data_phys >> 12) << 6) | 0x1F);
      emit(&p, mips_mtc0(T0, 2));
      emit_li(&p, T0, 0x01);
      emit(&p, mips_mtc0(T0, 3));
      emit(&p, mips_tlbwi());
   }
   emit_li(&p, SP, STACK_TOP);
   emit_li(&p, S0, 0x12345678u);
   emit(&p, mips_mfc0(T0, 9));
   emit_li(&p, T1, FIRST_EVENT);
   emit(&p, mips_addu(T0, T0, T1));
   emit(&p, mips_mtc0(T0, 11));
   emit_li(&p, T1, 0x8001u);           /* IM7 and IE; EXL, ERL, BEV clear */
   emit(&p, mips_mtc0(T1, 12));
   emit_li(&p, S1, RECORDS);
   loop_in_rom = v == WAIT_ROM_END;
   emit_li(&p, T0, loop_in_rom ? ROM_LOOP : code + 0x100);
   emit(&p, mips_jr(T0));
   emit(&p, mips_nop());

   cpu_harness_set_prepare_hook(prepare);
   cpu_harness_set_hook(at_event);
   events_seen = fills = 0;
   reloaded = 0;
   memset(&cpu_time_totals, 0, sizeof(cpu_time_totals));
   if (cpu_harness_run(engine, p.words, p.count, 0x1000) != 1)
      return 0;

   memset(out, 0, sizeof(*out));
   for (i = 0; i < sizeof(out->records) / 4; ++i)
      out->records[i] = cpu_harness_read_word((RECORDS & 0x7FFFFF) + 4 * i);
   for (i = 0; i < 32; ++i)
      out->gpr[i] = cpu_harness_gpr(i);
   out->count = cpu_harness_cp0(9);
   for (i = 0; i < 64; ++i)
   {
      out->data[i] = cpu_harness_read_word(data_phys + 4 * i);
      out->stack[i] = cpu_harness_read_word((STACK_TOP & 0x7FFFFF) - 256 + 4 * i);
   }
   out->instructions = cpu_time_totals.instructions;
   out->nullified = cpu_time_totals.nullified;
   out->stats = idle_yield_stats;
   return out->records[0] == EVENTS && reloaded == (reload != NO_RELOAD);
}

static int same_machine(const struct outcome *a, const struct outcome *b)
{
   return !memcmp(a->records, b->records, sizeof(a->records))
       && !memcmp(a->gpr, b->gpr, sizeof(a->gpr))
       && a->count == b->count
       && a->instructions == b->instructions && a->nullified == b->nullified
       && !memcmp(a->data, b->data, sizeof(a->data))
       && !memcmp(a->stack, b->stack, sizeof(a->stack));
}

/* The interrupts land at different points of the turn. */
static int epcs_vary(const struct outcome *o)
{
   unsigned i;
   for (i = 2; i <= EVENTS; ++i)
      if (o->records[4 * i + 1] != o->records[5])
         return 1;
   return 0;
}

static int form_cases(void)
{
   const uint32_t at = 0x80040108u;
   const uint32_t jal = mips_jal(0x80040200u), j = mips_j(0x80040100u);
   int failures = 0;

#define EXPECT(cond, what) do { if (!(cond)) { printf("FAIL form: %s\n", what); ++failures; } } while (0)
   EXPECT(idle_yield_form(at, j, 0, jal, 0), "the loop");
   EXPECT(!idle_yield_form(at, j, 1, jal, 0), "a J slot that is not a NOP");
   EXPECT(!idle_yield_form(at, j, 0, jal, 1), "a JAL slot that is not a NOP");
   EXPECT(!idle_yield_form(at, mips_j(0x80040104u), 0, jal, 0), "a J to elsewhere");
   EXPECT(!idle_yield_form(at, j, 0, mips_j(0x80040200u), 0), "a head that is not a JAL");
   EXPECT(!idle_yield_form(at, j, 0, mips_jal(0x80040104u), 0), "a call into the loop");
   EXPECT(!idle_yield_form(0x80041004u, mips_j(0x80040FFCu), 0, jal, 0), "a head on the page before");
   EXPECT(!idle_yield_form(0x80040FFCu, mips_j(0x80040FF4u), 0, jal, 0), "a slot on the next page");
   EXPECT(idle_yield_form(0x40036DA8u, 0x0800DB68u, 0, 0x0C0112ECu, 0), "Indiana Jones's loop");
#undef EXPECT
   printf("%s idle_yield_form\n", failures ? "FAIL" : "ok  ");
   return failures;
}

/* The harness can give the pure interpreter's runs to the block JIT. */
static int is_block_jit(enum cpu_engine engine)
{
   return engine == ENGINE_BLOCK_JIT || (engine == ENGINE_PURE && getenv("CPU_HARNESS_PURE_AS_BLOCK_JIT") != NULL);
}

/* The skip on against off, and where it applies. */
static int skip_case(enum cpu_engine engine, int mapped, enum variant v)
{
   static const char *const variants[VARIANTS] = { "idle", "busy", "reads-count", "waits", "waits, load in the slot",
      "waits, load in a function", "waits, J back", "waits, last words of the ROM",
      "waits and counts", "waits and stores", "waits and reads-count" };
   static struct outcome off, on;
   /* The bus is only used where the loop and the function share cache lines. */
   const int skips = (v == IDLE && !charge->bus) || v == WAIT_WORD || v == WAIT_SLOT || v == WAIT_JUMP || v == WAIT_ROM_END
      || (v == WAIT_CALL && !charge->bus);
   /* Only a loop that closes in a form of idle_yield.h counts as entered. */
   const int seen = v <= READS_COUNT || (v <= WAIT_ROM_END && is_block_jit(engine));
   int ok;

   reload = NO_RELOAD;
   ok = run(engine, mapped, v, 0, &off) && run(engine, mapped, v, 1, &on);
   ok = ok && same_machine(&off, &on) && off.stats.skips == 0 && off.stats.turns == 0
      && (off.stats.entries > 0) == seen && off.stats.entries == on.stats.entries
      && (skips && seen ? on.stats.skips > 0 && on.stats.turns > 1000 : on.stats.skips == 0);
   /* A loop with one branch takes them all there. */
   if (ok && v < WAIT_WORD && !epcs_vary(&on))
   {
      printf("every event came at the same place: this case proves little\n");
      ok = 0;
   }
   printf("%s %s, %s, %s %s: entered %llu loops (off %llu), traced %llu, qualified %llu, "
          "skips %llu over %llu turns, Count at stop %08x (off %08x)\n",
         ok ? "ok  " : "FAIL", cpu_engine_names[engine], charge->name,
         mapped ? "mapped" : "kseg0", variants[v],
         (unsigned long long)on.stats.entries, (unsigned long long)off.stats.entries,
         (unsigned long long)on.stats.probes, (unsigned long long)on.stats.qualified,
         (unsigned long long)on.stats.skips, (unsigned long long)on.stats.turns, on.count, off.count);
   return ok;
}

static int reload_case(enum cpu_engine engine, int mapped, enum variant v)
{
   static struct outcome here, fresh;
   int ok;

   reload = RELOAD_HERE;
   ok = run(engine, mapped, v, 1, &here);
   reload = RELOAD_FRESH;
   ok = run(engine, mapped, v, 1, &fresh) && ok;
   reload = NO_RELOAD;
   ok = ok && same_machine(&here, &fresh);
   printf("%s %s, %s, %s, %s: a loaded state goes on the same here and in a new process, Count at stop %08x and %08x\n",
         ok ? "ok  " : "FAIL", cpu_engine_names[engine], charge->name, mapped ? "mapped" : "kseg0", v == IDLE ? "idle" : "waits",
         here.count, fresh.count);
   return ok;
}

int main(void)
{
   static const enum cpu_engine engines[] = { ENGINE_PURE, ENGINE_BLOCK_JIT, ENGINE_CACHED };
   static const struct charge charges[] = {
      { "CountPerOp 1", 1, 0, 0, 0, YIELD_PHYS, DATA_PHYS },
      { "CountPerOp 2", 2, 0, 0, 0, YIELD_PHYS, DATA_PHYS },
      { "CountPerOp 3", 3, 0, 0, 0, YIELD_PHYS, DATA_PHYS },
      { "half a tick", 1, 1, 0, 0, YIELD_PHYS, DATA_PHYS },
      { "cost model, data evicted", 2, 0, 1, 0, YIELD_PHYS, DATA_EVICTED },
      { "cost model, code evicted", 2, 0, 1, 0, YIELD_EVICTED, DATA_PHYS },
      { "cost model and bus", 2, 0, 1, 1, YIELD_IN_CONFLICT, DATA_PHYS },
   };
   int failures = form_cases();
   unsigned c, e, mapped, v;
   char error[200];

   setvbuf(stdout, NULL, _IONBF, 0);
   for (c = 0; c < sizeof(charges) / sizeof(charges[0]); ++c)
   {
      charge = &charges[c];
      cpu_time_configure(charge->model ? "1" : "0", error, sizeof(error));
      cpu_time_bus_wait = charge->bus ? uneven_bus_wait : NULL;
      for (e = 0; e < sizeof(engines) / sizeof(engines[0]); ++e)
      {
         if (charge->model && engines[e] == ENGINE_CACHED)
            continue;
         for (mapped = 0; mapped < (charge->yield == YIELD_PHYS ? 2u : 1u); ++mapped)
         {
            /* The interpreters run the loops that wait in full, which takes
             * long and is the same at every charge: once is enough. */
            const int waits = is_block_jit(engines[e]) || (c == 0 && !mapped);
            for (v = IDLE; v < (waits ? VARIANTS : WAIT_WORD); ++v)
               failures += !skip_case(engines[e], (int)mapped, (enum variant)v);
            failures += !reload_case(engines[e], (int)mapped, IDLE);
            if (waits)
               failures += !reload_case(engines[e], (int)mapped, WAIT_CALL);
         }
      }
   }
   cpu_time_configure("0", error, sizeof(error));
   cpu_time_bus_wait = NULL;
   unsetenv("PARALLEL_N64_IDLE_YIELD");
   return failures ? 1 : 0;
}
