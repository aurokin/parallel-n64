/* A hard reset must not carry a deferred frame end (5b038790) into the new
 * program: after the reset the frontend gets its first frame end where a fresh
 * process gets it, at the new program's first VI, not at the reset itself.
 *
 * A frame end is deferred while a VI is taken inside an instruction's own
 * interrupt check in a delay slot (here MTC0 Count); the branch's closing
 * check then hands it to the frontend. If another event is due by then, that
 * check goes on to the reset the frontend requested (retro_reset sets
 * reset_hard_job) with the frame end still pending, and the reset used to
 * yield to the frontend right away, at the reset vector.
 *
 * Program A requests the reset from a hook (as the frontend does between
 * frames), with a VI and a Compare event due now, and then runs MTC0 Count in
 * a delay slot. The reset swaps the boot code for program B, which counts
 * down and stops. A forked fresh process runs B from a power-on with the PIF
 * boot. The first frame end after the reset must be at the same PC and Count
 * as the fresh process's first, on every engine. */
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

#define MAX_FRAMES 8

struct frames
{
   uint32_t pc[MAX_FRAMES], count[MAX_FRAMES];
   unsigned n;
   int completed;
};

static struct mips_program program_b;
static struct frames seen;
static int recording;

static void build_a(struct mips_program *p)
{
   p->count = 0;
   emit(p, mips_mfc0(T3, 9));
   emit(p, mips_lui(K0, CPU_HARNESS_HOOK >> 16));
   emit(p, mips_sw(R0, 0, K0));                 /* request the reset */
   emit(p, mips_beq(R0, R0, 2));
   emit(p, mips_mtc0(T3, 9));                   /* delay slot: takes the VI */
   emit(p, mips_nop());
   emit(p, mips_beq(R0, R0, -1));               /* not reached before the reset */
   emit(p, mips_nop());
}

static void build_b(struct mips_program *p)
{
   size_t loop;
   p->count = 0;
   emit(p, mips_addiu(S0, R0, 3000));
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
   add_interrupt_event_count(VI_INT, now);
   add_interrupt_event_count(COMPARE_INT, now);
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

static void run(enum cpu_engine engine, int after_reset, struct frames *out)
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
      cpu_harness_set_frame_hook(frame_end);
      if (after_reset)
      {
         build_a(&a);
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
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e)
   {
      struct frames fresh, reset;
      int ok;
      run(e, 0, &fresh);
      run(e, 1, &reset);
      ok = fresh.completed && reset.completed && fresh.n > 0 && reset.n > 0 &&
           reset.pc[0] == fresh.pc[0] && reset.count[0] == fresh.count[0];
      printf("%s %-18s first frame end: fresh pc %08x Count %08x (%u frame ends), "
             "after reset pc %08x Count %08x (%u frame ends)\n",
             ok ? "ok  " : "FAIL", cpu_engine_names[e], fresh.pc[0], fresh.count[0], fresh.n,
             reset.pc[0], reset.count[0], reset.n);
      failures += !ok;
   }
   return failures ? 1 : 0;
}
