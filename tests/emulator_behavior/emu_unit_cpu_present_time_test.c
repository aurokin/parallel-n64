/* The time at which a frame is presented changes nothing in the machine.
 *
 * vi_controller.c presents a frame when the game's retrace handler has written
 * the VI registers, not when the field ends (ADR-0042). Where the frontend
 * gets control moves with it, from the VI interrupt to the inside of a store.
 * A game must not be able to tell: the same instructions run at the same
 * Count, and every interrupt is taken before the same instruction.
 *
 * Generated programs behave as games do: a retrace handler that writes the VI
 * registers (in some, only in some fields, or VI_CTRL in a delay slot), sound
 * buffers queued from the AI's interrupt, controller reads, critical sections
 * under Status and MI_INTR_MASK, waits for the next retrace and an idle loop
 * the handler leaves. They fold Count, AI_LEN and VI_CURRENT into a hash and a
 * log all the time and stop themselves after a number of retraces, so the two
 * runs are compared at the same instruction: registers, Count and RDRAM.
 *
 * Compared with the presentation at the field's end: the plain run; a run whose
 * frontend saves at every frame; runs whose frontend runs ahead (at every frame
 * it saves, runs one or two more to show the last, and loads); and runs that load
 * a state saved at a field's end, as every state from before the change was,
 * after one or two frames of their own. "At every frame" is for 12 frames in a
 * row, then not for 36. All of it at both speeds: with the main line's durations,
 * and with device time and the CPU's cost model. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "support/cpu_harness.h"
#include "main/device.h"
#include "main/main.h"
#include "main/savestates.h"
#include "r4300/cpu_time_model.h"
#include "r4300/interrupt.h"
#include "r4300/r4300_core.h"

#define STATE_MAX (24u << 20)
#define PROGRAM 0x1000u
#define FIELDS_AT 0x800u     /* the handler counts retraces here */
#define PIF_BLOCK 0x900u
#define LOG_AT 0x100000u
#define SAVE_FRAME 7
#define STATUS_ON 0x34000401u
#define STATUS_OFF 0x34000400u

struct end {
   int done, frames, in_store, bad_point;
   uint32_t count, cp0[32];
   uint64_t gpr[32];
   uint32_t rdram[CPU_HARNESS_RDRAM_SIZE / 4];
};

struct shared {
   size_t saved_size;
   int saved_ok, loaded_ok;
   unsigned char saved[STATE_MAX], scratch[STATE_MAX];
   struct end field_end, other;
};

static struct shared *sh;

struct run { int at_field_end, save_each, save_frame, load_frame, ahead; };
static struct run run;
static int n64_speed;
static int frames, in_store;

static uint64_t random_state;
static unsigned rnd(unsigned n)
{
   random_state ^= random_state << 13;
   random_state ^= random_state >> 7;
   random_state ^= random_state << 17;
   return (unsigned)((random_state >> 11) % n);
}

static uint32_t mips_addu(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x21); }
static uint32_t mips_subu(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x23); }
static uint32_t mips_xor(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x26); }
static uint32_t mips_andi(unsigned rt, unsigned rs, uint16_t imm) { return mips_i(0x0C, rs, rt, imm); }
static uint32_t mips_sll(unsigned rd, unsigned rt, unsigned sa) { return mips_r(0, rt, rd, sa, 0); }
static uint32_t mips_sltiu(unsigned rt, unsigned rs, uint16_t imm) { return mips_i(0x0B, rs, rt, imm); }

/* A forward branch whose target is set later. */
static size_t branch(struct mips_program *p, uint32_t op) { return emit(p, op & 0xFFFF0000u); }
static void land(struct mips_program *p, size_t at) { p->words[at] |= (uint16_t)(p->count - at - 1); }
static int16_t back(const struct mips_program *p, size_t to) { return (int16_t)((int)to - (int)p->count - 1); }

/* hash = hash * 31 + value */
static void fold(struct mips_program *p, unsigned hash, unsigned value, unsigned temp)
{
   emit(p, mips_sll(temp, hash, 5));
   emit(p, mips_subu(hash, temp, hash));
   emit(p, mips_addu(hash, hash, value));
}

/* The handler owns k0, k1, t8, t9, s6 (hash), gp (log) and s7 (the idle loop's
 * address, left by moving EPC on, as another thread's wake would). */
static void build_handler(struct mips_program *h)
{
   const int in_slot = rnd(3) == 0, ctrl_every = rnd(3) == 0 ? 3 : 0;
   int buffers = 1 + (int)rnd(2);
   size_t not_vi, not_ai, not_si, not_idle, skip = 0, full;
   h->count = 0;
   emit(h, mips_mfc0(K1, 9));
   fold(h, S6, K1, T8);
   emit(h, mips_sw(S6, 0, GP));
   emit(h, mips_addiu(GP, GP, 4));
   emit(h, mips_mfc0(K1, 14));
   fold(h, S6, K1, T8);                       /* where the interrupt was taken */
   emit(h, mips_lui(K0, 0xA430));
   emit(h, mips_lw(T9, 8, K0));               /* MI_INTR */

   emit(h, mips_andi(K1, T9, 8));
   not_vi = branch(h, mips_beq(K1, R0, 0));
   emit(h, mips_lui(K0, 0xA440));
   emit(h, mips_sw(R0, 0x10, K0));
   emit(h, mips_lui(T8, 0x8000));
   emit(h, mips_lw(K1, FIELDS_AT, T8));
   emit(h, mips_addiu(K1, K1, 1));
   emit(h, mips_sw(K1, FIELDS_AT, T8));
   if (ctrl_every) {
      emit(h, mips_andi(T8, K1, (uint16_t)ctrl_every));
      skip = branch(h, mips_beq(T8, R0, 0));
      emit(h, mips_nop());
   }
   emit(h, mips_andi(K1, K1, 1));
   emit(h, mips_sll(K1, K1, 17));
   emit(h, mips_sw(K1, 4, K0));               /* VI_ORIGIN */
   emit(h, mips_addiu(K1, R0, 320));
   emit(h, mips_sw(K1, 8, K0));               /* VI_WIDTH */
   emit(h, mips_ori(K1, R0, 0x320E));
   if (in_slot) {
      emit(h, mips_beq(R0, R0, 2));
      emit(h, mips_sw(K1, 0, K0));            /* VI_CTRL */
      emit(h, mips_addiu(S6, S6, 1));         /* jumped over */
   } else
      emit(h, mips_sw(K1, 0, K0));
   if (ctrl_every)
      land(h, skip);
   emit(h, mips_mfc0(K1, 9));
   fold(h, S6, K1, T8);
   land(h, not_vi);

   emit(h, mips_andi(K1, T9, 4));
   not_ai = branch(h, mips_beq(K1, R0, 0));
   emit(h, mips_nop());
   emit(h, mips_lui(K0, 0xA450));
   emit(h, mips_sw(R0, 0xC, K0));
   while (buffers-- > 0 && h->count < 200) {
      emit(h, mips_lw(K1, 0xC, K0));          /* AI_STATUS: full is the sign bit */
      full = branch(h, mips_i(0x01, K1, 0x00, 0));    /* BLTZ */
      emit(h, mips_lw(K1, 4, K0));            /* AI_LEN */
      fold(h, S6, K1, T8);
      emit(h, mips_lui(T8, 0x0019));
      emit(h, mips_sw(T8, 0, K0));
      emit(h, mips_sll(K1, K1, 1));           /* the next length depends on what is left, as Ocarina's does */
      emit(h, mips_andi(K1, K1, 0x1F8));
      emit(h, mips_addiu(K1, K1, 0x400));
      emit(h, mips_sw(K1, 4, K0));
      land(h, full);
   }
   emit(h, mips_nop());
   land(h, not_ai);

   emit(h, mips_andi(K1, T9, 2));
   not_si = branch(h, mips_beq(K1, R0, 0));
   emit(h, mips_lui(K0, 0xA480));
   emit(h, mips_sw(R0, 0x18, K0));
   land(h, not_si);

   emit(h, mips_mfc0(K1, 14));
   not_idle = branch(h, mips_bne(K1, S7, 0));
   emit(h, mips_addiu(K1, K1, 8));
   emit(h, mips_mtc0(K1, 14));
   land(h, not_idle);
   emit(h, mips_eret());
}

static void segment(struct mips_program *p)
{
   size_t loop, leave;
   unsigned i, n;
   switch (rnd(12)) {
   case 0: case 1:
      for (i = 0, n = 1 + rnd(24); i < n; ++i)
         emit(p, rnd(2) ? mips_addu(T0 + rnd(4), T0 + rnd(4), S1) : mips_xor(T0 + rnd(4), T0 + rnd(4), S1));
      break;
   case 2: case 3:                            /* a counted loop */
      emit(p, mips_addiu(T4, R0, (int16_t)(20 + rnd(3000))));
      loop = p->count;
      for (i = 0, n = rnd(9); i < n; ++i)
         emit(p, mips_addu(T0 + rnd(4), T0 + rnd(4), T4));
      emit(p, mips_addiu(T4, T4, -1));
      emit(p, mips_bne(T4, R0, back(p, loop)));
      emit(p, mips_xor(S1, S1, T0));
      break;
   case 4:
      emit(p, mips_mfc0(T5, 9));
      fold(p, S1, T5, T6);
      break;
   case 5:                                    /* critical section under Status */
      emit(p, mips_mtc0(S3, 12));
      for (i = 0, n = rnd(300); i < n; ++i)
         emit(p, mips_addu(T0, T0, T1));
      if (rnd(2)) {
         emit(p, mips_beq(R0, R0, 1));
         emit(p, mips_mtc0(S2, 12));
      } else
         emit(p, mips_mtc0(S2, 12));
      break;
   case 6:                                    /* and under MI_INTR_MASK */
      emit(p, mips_lui(T5, 0xA430));
      emit(p, mips_ori(T6, R0, 0x40));
      emit(p, mips_sw(T6, 0xC, T5));
      for (i = 0, n = rnd(200); i < n; ++i)
         emit(p, mips_addu(T1, T1, T2));
      emit(p, mips_ori(T6, R0, 0x80));
      emit(p, mips_sw(T6, 0xC, T5));
      break;
   case 7:                                    /* wait for the next retrace */
      emit(p, mips_lw(T5, FIELDS_AT, S0));
      loop = p->count;
      emit(p, mips_lw(T6, FIELDS_AT, S0));
      emit(p, mips_beq(T6, T5, back(p, loop)));
      emit(p, mips_nop());
      break;
   case 8:                                    /* idle until any interrupt */
      emit_li(p, S7, 0x80000000u + PROGRAM + 4 * (uint32_t)(p->count + 2));
      emit(p, mips_beq(R0, R0, -1));
      emit(p, mips_nop());
      emit(p, mips_addiu(S7, R0, 0));
      break;
   case 9:                                    /* what a game can see of the time */
      emit(p, mips_lui(T5, 0xA440));
      emit(p, mips_lw(T6, 0x10, T5));
      fold(p, S1, T6, T7);
      emit(p, mips_lui(T5, 0xA450));
      emit(p, mips_lw(T6, 4, T5));
      fold(p, S1, T6, T7);
      break;
   case 10:                                   /* a controller read, if none is under way */
      emit(p, mips_lui(T5, 0xA480));
      emit(p, mips_lw(T6, 0x18, T5));
      emit(p, mips_andi(T6, T6, 1));
      leave = branch(p, mips_bne(T6, R0, 0));
      emit(p, mips_ori(T6, R0, PIF_BLOCK));
      emit(p, mips_sw(T6, 0, T5));
      emit(p, mips_lui(T6, 0x1FC0));
      emit(p, mips_ori(T6, T6, 0x07C0));
      emit(p, mips_sw(T6, 4, T5));
      land(p, leave);
      break;
   default:                                   /* the game writes the VI itself */
      emit(p, mips_lui(T5, 0xA440));
      emit(p, mips_sw(S3, 4, T5));
      if (rnd(2))
         emit(p, mips_mfc0(T6, 9));
      emit(p, mips_ori(T6, R0, 0x320E));
      emit(p, mips_sw(T6, 0, T5));
      break;
   }
}

static void build(struct mips_program *p, struct mips_program *h, int fields)
{
   size_t loop;
   unsigned i, n;
   p->count = 0;
   build_handler(h);
   emit(p, mips_lui(S0, 0x8000));
   emit_li(p, GP, 0x80000000u + LOG_AT);
   emit_li(p, S2, STATUS_ON);
   emit_li(p, S3, STATUS_OFF);
   emit(p, mips_mtc0(S3, 12));
   emit(p, mips_lui(T5, 0xA440));
   emit(p, mips_addiu(T6, R0, 3093));
   emit(p, mips_sw(T6, 0x1C, T5));            /* VI_H_SYNC, for the line counter of N64 speed */
   emit(p, mips_ori(T6, R0, 0x320E));
   emit(p, mips_sw(T6, 0, T5));
   /* Short fields; at N64 speed a raster over 200 fields a second is none. */
   emit(p, mips_addiu(T6, R0, (int16_t)(n64_speed ? 160 + rnd(100) : 30 + rnd(100))));
   emit(p, mips_sw(T6, 0x18, T5));            /* VI_V_SYNC */
   emit(p, mips_addiu(T6, R0, 2));
   emit(p, mips_sw(T6, 0xC, T5));
   emit(p, mips_lui(T5, 0xA450));
   emit(p, mips_addiu(T6, R0, 1520));
   emit(p, mips_sw(T6, 0x10, T5));            /* AI_DACRATE */
   emit(p, mips_addiu(T6, R0, 0x200));
   emit(p, mips_sw(T6, 4, T5));
   emit(p, mips_lui(T5, 0xA430));
   emit(p, mips_ori(T6, R0, 0xA8));           /* MI_INTR_MASK: SI, AI, VI */
   emit(p, mips_sw(T6, 0xC, T5));
   emit(p, mips_mtc0(S2, 12));
   loop = p->count;
   for (i = 0, n = 4 + rnd(20); i < n && p->count < 3400; ++i)
      segment(p);
   emit(p, mips_lw(T5, FIELDS_AT, S0));
   emit(p, mips_sltiu(T6, T5, (uint16_t)fields));
   emit(p, mips_bne(T6, R0, back(p, loop)));
   emit(p, mips_nop());
   emit(p, mips_mtc0(S3, 12));
   emit(p, mips_mfc0(S4, 9));
   emit_stop(p);
}

static void prepare(void)
{
   g_dev.vi.present_at_field_end = run.at_field_end;
}

static void frame_end(void)
{
   ++frames;
   in_store += g_dev.vi.frame_due == 0 && !run.at_field_end;
   if (interrupt_unsafe_state || g_dev.r4300.delay_slot)
      sh->other.bad_point = 1;
   if (frames == run.save_frame) {
      sh->saved_size = savestates_get_m64p_size();
      sh->saved_ok = sh->saved_size <= STATE_MAX && savestates_save_m64p(sh->saved, STATE_MAX);
   }
   /* Copying a state takes as long as running a frame, and longer on a busy
    * machine: 12 frames in a row, then none for 36. */
   const int copies = (frames - 1) / 12 % 4 == 0;
   if (run.save_each && copies)
      savestates_save_m64p(sh->scratch, STATE_MAX);
   if (run.ahead && copies) {
      if (frames % (run.ahead + 1) == 1)
         sh->saved_ok = savestates_save_m64p(sh->scratch, STATE_MAX);
      else if (frames % (run.ahead + 1) == 0)
         sh->loaded_ok = savestates_load_m64p(sh->scratch, savestates_get_m64p_size());
   }
   if (frames == run.load_frame)
      sh->loaded_ok = savestates_load_m64p(sh->saved, sh->saved_size);
}

static const char *run_forked(enum cpu_engine e, const struct mips_program *p, const struct mips_program *h,
                              struct run r, struct end *out)
{
   static char why[64];
   int status;
   pid_t pid;
   memset(out, 0, sizeof(*out));
   fflush(stdout);
   pid = fork();
   if (pid == 0) {
      unsigned i;
      run = r;
      if (n64_speed) {
         char error[160];
         g_dev.pi.device_time = g_dev.si.device_time = g_dev.vi.device_time = g_dev.ai.device_time = 1;
         if (!cpu_time_configure("1", error, sizeof(error)))
            _exit(4);
      }
      cpu_harness_set_prepare_hook(prepare);
      cpu_harness_set_frame_hook(frame_end);
      cpu_harness_load(0x180, h->words, h->count);
      if (cpu_harness_run(e, p->words, p->count, PROGRAM) != 1)
         _exit(3);
      out->count = cpu_harness_cp0(9);
      for (i = 0; i < 32; ++i) {
         out->gpr[i] = cpu_harness_gpr(i);
         out->cp0[i] = i == 1 ? 0 : cpu_harness_cp0(i);   /* Random is kept as a start time */
      }
      for (i = 0; i < CPU_HARNESS_RDRAM_SIZE / 4; ++i)
         out->rdram[i] = cpu_harness_read_word(4 * i);
      out->frames = frames;
      out->in_store = in_store;
      out->done = 1;
      _exit(0);
   }
   if (pid < 0 || waitpid(pid, &status, 0) != pid)
      return "fork failed";
   if (WIFSIGNALED(status))
      snprintf(why, sizeof(why), "killed by signal %d", WTERMSIG(status));
   else if (WEXITSTATUS(status) != 0)
      snprintf(why, sizeof(why), "exit %d", WEXITSTATUS(status));
   else
      return NULL;
   return why;
}

/* The first difference at the common end, or 0. */
static int differs(const struct end *a, const struct end *b, char *text, size_t size)
{
   unsigned i;
   for (i = LOG_AT / 4; i < CPU_HARNESS_RDRAM_SIZE / 4; ++i)
      if (a->rdram[i] != b->rdram[i])
         return snprintf(text, size, "interrupt %u of %u was not the same", i - LOG_AT / 4,
                         ((uint32_t)a->gpr[GP] - 0x80000000u - LOG_AT) / 4);
   for (i = 0; i < LOG_AT / 4; ++i)
      if (a->rdram[i] != b->rdram[i])
         return snprintf(text, size, "RDRAM %06x is %08x, not %08x", 4 * i, b->rdram[i], a->rdram[i]);
   for (i = 0; i < 32; ++i)
      if (a->gpr[i] != b->gpr[i])
         return snprintf(text, size, "register %u is %llx, not %llx", i, (unsigned long long)b->gpr[i],
                         (unsigned long long)a->gpr[i]);
   for (i = 0; i < 32; ++i)
      if (a->cp0[i] != b->cp0[i])
         return snprintf(text, size, "COP0 register %u is %x, not %x", i, b->cp0[i], a->cp0[i]);
   return 0;
}

int main(void)
{
   static const struct { const char *name; struct run run; } others[] = {
      { "presented by the handler",             { 0, 0, 0, 0, 0 } },
      { "the same, a state saved each frame",   { 0, 1, 0, 0, 0 } },
      { "running one frame ahead",              { 0, 0, 0, 0, 1 } },
      { "running two frames ahead",             { 0, 0, 0, 0, 2 } },
      { "field-end state loaded at frame 1",    { 0, 0, 0, 1, 0 } },
      { "field-end state loaded at frame 2",    { 0, 0, 0, 2, 0 } },
      { "field end, its state loaded at 1",     { 1, 0, 0, 1, 0 } },
      { "field end, its state loaded at 2",     { 1, 0, 0, 2, 0 } },
   };
   const char *text = getenv("EMU_PRESENT_TIME_SEEDS"), *first = getenv("EMU_PRESENT_TIME_FIRST");
   const int seeds = text ? atoi(text) : 4, from = first ? atoi(first) : 1;
   int failures = 0, in_stores = 0, all = 0, seed;
   enum cpu_engine e;

   sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
   if (sh == MAP_FAILED)
      return 2;
   for (seed = from; seed < from + seeds; ++seed) {
      static struct mips_program p, h;
      for (n64_speed = 0; n64_speed <= 1; ++n64_speed)
      for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e) {
         const char *speed = n64_speed ? "N64 speed" : "full speed";
         const struct run old = { 1, 0, SAVE_FRAME, 0, 0 };
         const char *why;
         random_state = UINT64_C(0x9E3779B97F4A7C15) * (uint64_t)seed;
         build(&p, &h, n64_speed ? 10 + (int)rnd(8) : 24 + (int)rnd(28));
         sh->saved_ok = 0;
         why = run_forked(e, &p, &h, old, &sh->field_end);
         size_t i;
         if (why || !sh->saved_ok) {
            printf("FAIL seed %d %s, %s: the run it is compared with: %s\n", seed, cpu_engine_names[e], speed, why ? why : "no state");
            ++failures;
            continue;
         }
         for (i = 0; i < sizeof(others) / sizeof(others[0]); ++i) {
            char what[160] = "";
            sh->loaded_ok = 0;
            why = run_forked(e, &p, &h, others[i].run, &sh->other);
            if (why)
               snprintf(what, sizeof(what), "%s", why);
            else if ((others[i].run.load_frame || others[i].run.ahead) && !sh->loaded_ok)
               snprintf(what, sizeof(what), "the state did not load");
            else if (sh->other.bad_point)
               snprintf(what, sizeof(what), "a frame ended inside an instruction");
            else
               differs(&sh->field_end, &sh->other, what, sizeof(what));
            if (i == 0) {
               in_stores += sh->other.in_store;
               all += sh->other.frames;
            }
            if (what[0]) {
               printf("FAIL seed %d %s, %s, %s: %s\n", seed, cpu_engine_names[e], speed, others[i].name, what);
               ++failures;
            }
         }
      }
   }
   printf("%d seeds, %d frames presented with the new timing, %d of them by a store: %d failures\n",
          seeds, all, in_stores, failures);
   if (!in_stores) {
      printf("FAIL: no frame ended in a store\n");
      ++failures;
   }
   return failures ? 1 : 0;
}
