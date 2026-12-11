/* A state saved while a CPU write to cartridge space is in flight continues
 * as the saving run does (ADR-0019): the "PRPI" chunk carries the write's bus
 * value and the event queue its deadline.
 *
 * The program writes a new value to cartridge space on every pass, polls
 * PI_STATUS and, on every other pass, reads cartridge space back (which
 * returns the bus value while the write is pending and finishes it), folding
 * everything it sees into a running hash. Its timing therefore depends on
 * both the bus value and when IO_BUSY clears.
 *
 * The saving run saves at the first frame end from SAVE_FRAME on where a
 * write is pending and records its state FRAMES_AFTER frames later. A fresh
 * process (forked) runs the same program, puts a different value on its own
 * latch, loads the state at its first frame end and records FRAMES_AFTER
 * frames later; a third process runs without saving. All three records must
 * be the same bytes, on each CPU engine.
 *
 * A state whose PRPI chunk is unknown (an older state) loads with no write in
 * flight: IO_BUSY clear and the write's PI event gone. */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "support/cpu_harness.h"
#include "main/device.h"
#include "main/main.h"
#include "main/savestates.h"
#include "r4300/interrupt.h"
#include "r4300/r4300_core.h"

#define SAVE_FRAME 3
#define FRAMES_AFTER 2
#define STATE_MAX (24u << 20)
#define CART_BASE 0xB0000000u
#define PI_BASE 0xA4600000u
#define SCRATCH 0x80002000u

enum role { SAVER, LOADER, PLAIN, OLD_LOADER };

struct record {
   size_t size;
   uint32_t pc, count;
   unsigned char bytes[STATE_MAX];
};

/* Shared with the forked runs. */
struct shared {
   int saved_ok, loaded_ok, save_frame;
   uint32_t saved_latch, saved_status;
   uint32_t loaded_latch, loaded_status;
   int loaded_pi_event;
   size_t saved_size;
   unsigned char saved[STATE_MAX];
   struct record end[3];
};

static struct shared *sh;
static enum role role;
static int frames;

static uint32_t mips_addu(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x21); }
static uint32_t mips_sll(unsigned rd, unsigned rt, unsigned sa) { return mips_r(0, rt, rd, sa, 0x00); }
static uint32_t mips_andi(unsigned rt, unsigned rs, uint16_t imm) { return mips_i(0x0C, rs, rt, imm); }

static int write_pending(void)
{
   return (g_dev.pi.regs[PI_STATUS_REG] & (PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY)) == PI_STATUS_IO_BUSY;
}

static void record_end(struct record *r)
{
   r->pc = *r4300_pc();
   r->count = cpu_harness_cp0(9);
   r->size = savestates_get_m64p_size();
   if (r->size > STATE_MAX || !savestates_save_m64p(r->bytes, STATE_MAX))
      r->size = 0;
}

/* Renames the PRPI chunk, so the state reads like one saved before it. */
static void hide_pi_chunk(unsigned char *state, size_t size)
{
   size_t i;
   for (i = 0; i + 4 <= size; ++i)
      if (memcmp(state + i, "PRPI", 4) == 0 && memcmp(state + i + 16, "PRSI", 4) == 0) {
         memcpy(state + i, "ZZZZ", 4);
         return;
      }
}

/* The frontend's side of each frame end. */
static void frame_end(void)
{
   ++frames;
   if (role == SAVER && !sh->save_frame && frames >= SAVE_FRAME && write_pending()) {
      sh->save_frame = frames;
      sh->saved_latch = g_dev.pi.cart_rom.last_write;
      sh->saved_status = g_dev.pi.regs[PI_STATUS_REG];
      sh->saved_size = savestates_get_m64p_size();
      sh->saved_ok = sh->saved_size <= STATE_MAX && savestates_save_m64p(sh->saved, STATE_MAX);
   }
   if ((role == LOADER || role == OLD_LOADER) && frames == 1) {
      g_dev.pi.cart_rom.last_write = 0xdeadbeef;   /* this process's own bus value */
      sh->loaded_ok = savestates_load_m64p(sh->saved, sh->saved_size);
      sh->loaded_latch = g_dev.pi.cart_rom.last_write;
      sh->loaded_status = g_dev.pi.regs[PI_STATUS_REG];
      sh->loaded_pi_event = has_interrupt_event(PI_INT);
      if (role == OLD_LOADER)
         cpu_harness_stop();
   }
   if ((role == LOADER && frames == 1 + FRAMES_AFTER) ||
       ((role == SAVER || role == PLAIN) && sh->save_frame && frames == sh->save_frame + FRAMES_AFTER)) {
      record_end(&sh->end[role]);
      cpu_harness_stop();
   }
   if (frames > 60)
      cpu_harness_stop();   /* never found a pending write */
}

static void build(struct mips_program *p)
{
   size_t loop, skip, i;
   p->count = 0;
   emit(p, mips_mtc0(R0, 13));
   emit(p, mips_mtc0(R0, 9));
   emit(p, mips_lui(T4, CART_BASE >> 16));
   emit(p, mips_lui(T5, PI_BASE >> 16));
   emit_li(p, GP, SCRATCH);
   emit_li(p, S0, 0x11110000);
   loop = p->count;
   emit(p, mips_sw(S0, 0, T4));                   /* starts a write when idle */
   emit(p, mips_addiu(S0, S0, 0x0101));
   for (i = 0; i < 6; ++i) {
      emit(p, mips_lw(T0, 0x10, T5));             /* PI_STATUS */
      emit(p, mips_sll(S1, S1, 1));
      emit(p, mips_addu(S1, S1, T0));
   }
   emit(p, mips_andi(T3, S2, 1));
   skip = emit(p, mips_beq(T3, R0, 0));           /* patched below */
   emit(p, mips_nop());
   emit(p, mips_lw(T2, 0, T4));                   /* bus value, or 0 once idle */
   emit(p, mips_sll(S1, S1, 1));
   emit(p, mips_addu(S1, S1, T2));
   p->words[skip] = mips_beq(T3, R0, (int16_t)(p->count - skip - 1));
   emit(p, mips_sw(S1, 0, GP));
   emit(p, mips_addiu(S2, S2, 1));
   emit(p, mips_beq(R0, R0, (int16_t)(loop - p->count - 1)));
   emit(p, mips_nop());
}

/* Runs one role in a fresh process: NULL when it finished, else a description. */
static const char *run_forked(enum cpu_engine e, const struct mips_program *p, enum role r)
{
   static char why[64];
   int status;
   pid_t pid = fork();
   if (pid == 0) {
      role = r;
      frames = 0;
      cpu_harness_set_frame_hook(frame_end);
      _exit(cpu_harness_run_boot(e, p->words, p->count) ? 0 : 3);
   }
   if (pid < 0 || waitpid(pid, &status, 0) != pid)
      return "fork failed";
   if (WIFSIGNALED(status))
      snprintf(why, sizeof(why), "killed by signal %d", WTERMSIG(status));
   else if (WEXITSTATUS(status) == 3)
      snprintf(why, sizeof(why), "hung");
   else
      return NULL;
   return why;
}

static size_t differing(const struct record *a, const struct record *b)
{
   size_t diff = 0, i;
   if (a->size != b->size)
      return (size_t)-1;
   for (i = 0; i < a->size; ++i)
      diff += a->bytes[i] != b->bytes[i];
   return diff;
}

int main(void)
{
   enum cpu_engine e;
   int failures = 0;

   setvbuf(stdout, NULL, _IONBF, 0);
   sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
   if (sh == MAP_FAILED)
      return 2;

   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      const struct record *s = &sh->end[SAVER];
      struct mips_program p;
      const char *why;
      size_t diff;
      int ok;

      build(&p);
      memset(sh, 0, sizeof(*sh));
      why = run_forked(e, &p, SAVER);
      if (why || !sh->saved_ok || !s->size) {
         printf("FAIL %-18s saving run %s\n", cpu_engine_names[e],
                why ? why : sh->save_frame ? "wrote no state" : "never saw a pending write");
         failures++;
         continue;
      }

      why = run_forked(e, &p, PLAIN);
      diff = why ? 0 : differing(s, &sh->end[PLAIN]);
      ok = !why && diff == 0;
      printf("%s %-18s saving run vs a run without the save (frame %d, bus %08x): %s, %zu bytes differ\n",
             ok ? "ok  " : "FAIL", cpu_engine_names[e], sh->save_frame, sh->saved_latch,
             why ? why : "finished", diff);
      failures += !ok;

      why = run_forked(e, &p, LOADER);
      diff = why ? 0 : differing(s, &sh->end[LOADER]);
      ok = !why && sh->loaded_ok && diff == 0
         && sh->loaded_latch == sh->saved_latch && sh->loaded_status == sh->saved_status
         && sh->loaded_pi_event;
      printf("%s %-18s fresh process loads mid-write: bus %08x/%08x status %x/%x, %s, %zu bytes differ\n",
             ok ? "ok  " : "FAIL", cpu_engine_names[e], sh->loaded_latch, sh->saved_latch,
             sh->loaded_status, sh->saved_status, why ? why : "finished", diff);
      failures += !ok;

      hide_pi_chunk(sh->saved, sh->saved_size);
      why = run_forked(e, &p, OLD_LOADER);
      ok = !why && sh->loaded_ok && !(sh->loaded_status & PI_STATUS_IO_BUSY)
         && !sh->loaded_pi_event && sh->loaded_latch == 0;
      printf("%s %-18s state without PRPI loads with no write in flight: status %x, PI event %d\n",
             ok ? "ok  " : "FAIL", cpu_engine_names[e], sh->loaded_status, sh->loaded_pi_event);
      failures += !ok;
   }
   return failures ? 1 : 0;
}
