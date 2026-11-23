/* Every engine starts from the same emulated state: a fixed boot program
 * reads the same Count on the pure interpreter, the cached interpreter and
 * the recompiler at power-on, after a hard reset (reset_hard) and after a
 * soft reset (the NMI that reset_soft schedules). Each engine runs in its own
 * forked process, so nothing left by another engine's run in this process
 * (last_addr, skip_jump, ...) can mask a missing initialisation, exactly as
 * in a fresh frontend process. The program is the cartridge's boot code: it
 * runs from DMEM at 0xA4000040 and every reset copies it there again. A
 * pending skip_jump (what an exception in an interpreted delay slot leaves
 * for the next gen_interrupt) is planted before power-on, as an earlier game
 * in the same process could leave it, and before the hard reset; neither may
 * survive into the new run. */
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "support/cpu_harness.h"
#include "r4300/r4300.h"
#include "r4300/reset.h"

#define STALE_JUMP 0x80000180u   /* exception vector; RDRAM is empty there */

enum { POWER_ON, HARD_RESET, SOFT_RESET, PHASES };
static const char *const phase_names[PHASES] = { "power-on", "after reset_hard", "after soft reset (NMI)" };

static uint64_t counts[PHASES][2];
static int phase;

/* Runs at the end of each pass: record, then reset. A hard reset runs here,
 * inside the store, as gen_interrupt runs it inside the CPU; it rebuilds the
 * memory map, so the harness handlers go back in. The soft reset's NMI comes
 * through the event queue while the program waits in an idle loop. */
static void pass_done(void)
{
   counts[phase][0] = cpu_harness_gpr(T2);
   counts[phase][1] = cpu_harness_gpr(T3);
   switch (phase++) {
   case POWER_ON:
      skip_jump = STALE_JUMP;
      reset_hard();
      cpu_harness_install_handlers();
      break;
   case HARD_RESET:
      /* The reset switch raises a pre-NMI interrupt at once; like a game's
       * handler, return from it and wait for the NMI. RDRAM was cleared by
       * the hard reset, so the handler goes in now. */
      cpu_harness_write_word(0x180, mips_eret());
      reset_soft();                               /* NMI 50,000,000 Count later */
      break;
   default:
      cpu_harness_stop();
      break;
   }
}

static void boot_program(struct mips_program *p)
{
   size_t loop, spin;
   p->count = 0;
   emit(p, mips_beq(R0, R0, 1));                  /* a branch: every engine updates Count */
   emit(p, mips_nop());
   emit(p, mips_nop());
   emit(p, mips_mfc0(T2, 9));
   emit(p, mips_addiu(S0, R0, 100));
   loop = emit(p, mips_addiu(S0, S0, -1));
   emit(p, mips_bne(S0, R0, (int16_t)(loop - p->count - 1)));
   emit(p, mips_nop());
   emit(p, mips_mfc0(T3, 9));
   emit(p, mips_lui(K0, CPU_HARNESS_HOOK >> 16));
   emit(p, mips_sw(R0, 0, K0));
   spin = emit(p, mips_beq(R0, R0, -1));          /* wait for the reset */
   emit(p, mips_nop());
   (void)spin;
}

int main(void)
{
   uint64_t results[3][PHASES][2];
   struct mips_program p;
   enum cpu_engine e;
   int failures = 0, k;

   setvbuf(stdout, NULL, _IONBF, 0);
   boot_program(&p);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      int fds[2], status;
      pid_t child;
      if (pipe(fds) != 0)
         return 2;
      child = fork();
      if (child == 0) {
         close(fds[0]);
         cpu_harness_set_hook(pass_done);
         skip_jump = STALE_JUMP;
         if (!cpu_harness_run_boot(e, p.words, p.count))
            memset(counts, 0xFF, sizeof(counts));
         if (write(fds[1], counts, sizeof(counts)) != (ssize_t)sizeof(counts))
            _exit(2);
         _exit(phase == PHASES ? 0 : 1);
      }
      close(fds[1]);
      if (read(fds[0], results[e], sizeof(results[e])) != (ssize_t)sizeof(results[e]))
         memset(results[e], 0xFF, sizeof(results[e]));
      close(fds[0]);
      waitpid(child, &status, 0);
      if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
         printf("FAIL %s did not complete all three passes\n", cpu_engine_names[e]);
         failures++;
      }
   }
   for (k = 0; k < PHASES; ++k)
      for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
         const int ok = results[e][k][0] == results[ENGINE_PURE][k][0]
                     && results[e][k][1] == results[ENGINE_PURE][k][1];
         printf("%s %-18s %-24s Count %llu, %llu after the loop\n", ok ? "ok  " : "FAIL",
                cpu_engine_names[e], phase_names[k], (unsigned long long)results[e][k][0],
                (unsigned long long)results[e][k][1]);
         failures += !ok;
      }
   return failures ? 1 : 0;
}
