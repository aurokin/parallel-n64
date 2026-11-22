/* A hard reset must not carry anything the previous program deferred into the
 * new one: after the reset, the new program's frame ends (where the frontend
 * gets control) fall at the same PCs and Counts as a fresh process's.
 *
 * A frame end is deferred while a VI is taken inside an instruction's own
 * interrupt check: inside MTC0 it is handed over when the instruction ends; in
 * a delay slot, at the branch's closing check (5b038790). A reset the frontend
 * requests (retro_reset sets reset_hard_job) is taken at the next interrupt
 * check that is not inside an instruction. Whether a frame end due before the
 * reset is delivered as the old program's last one or not depends on timing
 * (the Count-write retiming changed it); either is fine. What must hold is
 * that nothing of it reaches the new program: before ba96917e a frame end
 * still pending when the reset ran was handed over at the reset vector, a
 * frame end a fresh process never has.
 *
 * Program A requests the reset from a hook (as the frontend does between
 * frames) and swaps the boot code for program B. Four situations:
 *  - mtc0:     a VI due now, taken inside MTC0 Count (not in a delay slot),
 *              whose frame end is handed over when the instruction ends;
 *  - slot:     a VI due now, taken inside MTC0 Count in a delay slot, handed
 *              over at the branch's closing check;
 *  - pending:  the reset taken while a frame end is still deferred. An
 *              instruction's own check takes a VI (the hook runs the check as
 *              MTC0 does, with interrupt_unsafe_state set), the switch is
 *              deferred, and the next check finds another event due and goes
 *              on to the reset. Since the Count-write retiming (5b380135,
 *              272d5251) MTC0 Count re-bases the queue on the new Count, so a
 *              program no longer reaches this through MTC0 Count in a slot,
 *              but the state is the one ba96917e is about;
 *  - none:     nothing due; the reset waits for the next scheduled event.
 * The reset is seen through poweron_renderer, which poweron_device calls
 * first. A forked fresh process runs B from a power-on with the PIF boot. The
 * frame ends after the reset (PC, Count) must equal the fresh process's, on
 * every engine. */
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "support/cpu_harness.h"
#include "main/device.h"
#include "r4300/cp0_private.h"
#include "r4300/interrupt.h"
#include "r4300/r4300_core.h"
#include "r4300/reset.h"

#define MAX_FRAMES 6

enum situation { MTC0, SLOT, PENDING, NONE, SITUATIONS };
static const char *const situation_names[SITUATIONS] = { "mtc0", "slot", "pending", "none" };

struct frames
{
   uint32_t pc[MAX_FRAMES], count[MAX_FRAMES];
   unsigned n, resets;
   int completed;
};

static struct mips_program program_b;
static struct frames seen;
static enum situation current;
static int recording;

static void build_a(struct mips_program *p, enum situation s)
{
   p->count = 0;
   emit(p, mips_mfc0(T3, 9));
   emit(p, mips_lui(K0, CPU_HARNESS_HOOK >> 16));
   emit(p, mips_sw(R0, 0, K0));                 /* request the reset */
   if (s == MTC0)
   {
      emit(p, mips_mtc0(T3, 9));                /* takes the VI, hands it over at its end */
      emit(p, mips_nop());
   }
   else if (s == SLOT)
   {
      emit(p, mips_beq(R0, R0, 2));
      emit(p, mips_mtc0(T3, 9));                /* delay slot: takes the VI */
      emit(p, mips_nop());
   }
   emit(p, mips_beq(R0, R0, -1));               /* wait for the reset */
   emit(p, mips_nop());
}

/* Long enough for several frame ends (a VI every 500,000 Count before the
 * program sets the VI up). */
static void build_b(struct mips_program *p)
{
   size_t loop;
   p->count = 0;
   emit_li(p, S0, 1500000);
   loop = emit(p, mips_addiu(S0, S0, -1));
   emit(p, mips_bne(S0, R0, (int16_t)(loop - p->count - 1)));
   emit(p, mips_nop());
   emit_stop(p);
}

static void request_reset(void)
{
   uint32_t now = g_cp0_regs[CP0_COUNT_REG];
   cpu_harness_set_boot(program_b.words, program_b.count);
   reset_hard_job = 1;
   if (current != NONE)
      add_interrupt_event_count(VI_INT, now);
   if (current == PENDING)
   {
      add_interrupt_event_count(CHECK_INT, now);
      interrupt_unsafe_state = 1;                    /* an instruction's own check */
      gen_interrupt();                                /* takes the VI: frame end deferred */
      interrupt_unsafe_state = 0;
   }
}

/* poweron_device runs once at the harness's power-on and again in reset_hard. */
static void reset_seen(void)
{
   if (++seen.resets >= 2)
      recording = 1;
}

/* The frontend's side of a frame end; a reset rebuilt the memory map, so the
 * harness handlers go back in for B's stop. */
static void frame_end(void)
{
   cpu_harness_install_handlers();
   if (recording && seen.n < MAX_FRAMES)
   {
      seen.pc[seen.n] = *r4300_pc();
      seen.count[seen.n] = g_cp0_regs[CP0_COUNT_REG];
      seen.n++;
   }
}

static void run(enum cpu_engine engine, int after_reset, enum situation s, struct frames *out)
{
   int fds[2], status;
   pid_t child;
   memset(out, 0, sizeof(*out));
   if (pipe(fds) != 0)
      return;
   child = fork();
   if (child == 0)
   {
      struct mips_program a;
      close(fds[0]);
      current = s;
      cpu_harness_set_frame_hook(frame_end);
      if (after_reset)
      {
         build_a(&a, s);
         cpu_harness_set_hook(request_reset);
         seen.completed = cpu_harness_run_boot_pif(engine, a.words, a.count);
      }
      else
      {
         recording = 1;
         seen.completed = cpu_harness_run_boot_pif(engine, program_b.words, program_b.count);
      }
      if (write(fds[1], &seen, sizeof(seen)) != (ssize_t)sizeof(seen))
         _exit(2);
      _exit(0);
   }
   close(fds[1]);
   if (read(fds[0], out, sizeof(*out)) != (ssize_t)sizeof(*out))
      out->completed = 0;
   close(fds[0]);
   waitpid(child, &status, 0);
}

int main(void)
{
   enum cpu_engine e;
   int failures = 0;

   setvbuf(stdout, NULL, _IONBF, 0);
   build_b(&program_b);
   poweron_renderer = reset_seen;
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e)
   {
      struct frames fresh;
      enum situation s;
      run(e, 0, NONE, &fresh);
      if (!fresh.completed || fresh.n < 2)
      {
         printf("FAIL %-18s fresh run: completed %d, %u frame ends\n", cpu_engine_names[e], fresh.completed, fresh.n);
         failures++;
         continue;
      }
      for (s = MTC0; s < SITUATIONS; s++)
      {
         struct frames reset;
         unsigned i;
         int ok;
         run(e, 1, s, &reset);
         ok = reset.completed && reset.resets == 2 && reset.n == fresh.n;
         for (i = 0; ok && i < fresh.n; i++)
            ok = reset.pc[i] == fresh.pc[i] && reset.count[i] == fresh.count[i];
         printf("%s %-18s %-9s frame ends after the reset: %u (fresh %u), first pc %08x Count %08x "
                "(fresh %08x %08x)\n", ok ? "ok  " : "FAIL", cpu_engine_names[e], situation_names[s],
                reset.n, fresh.n, reset.pc[0], reset.count[0], fresh.pc[0], fresh.count[0]);
         failures += !ok;
      }
   }
   return failures ? 1 : 0;
}
