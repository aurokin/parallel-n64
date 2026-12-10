/* A hard reset is a cold reset here (reset_hard runs poweron_device and the PIF
 * boot, as a fresh process's main_init does), so the CPU must come out of it
 * as a fresh process starts: a program run after a reset ends in the same
 * state as the same program in a fresh process.
 *
 * Program A (the cartridge's boot code) leaves values everywhere a program can:
 * every general register, HI/LO, LLbit (LL), the FPU registers and FCR31, and
 * the CP0 latch (MTC0 to unimplemented register 7, which MFC0 of it returns),
 * bits 63:32 of the 64-bit CP0 registers (DMTC0 to EPC, ErrorEPC, XContext,
 * EntryHi), a TLB entry with VPN2 39:32 set, and FCR31 enables, from which
 * the recompiler's inline FPU state is derived.
 * It then asks for a reset, which swaps the cartridge's boot code for program
 * B and runs reset_hard inside the store, as gen_interrupt runs it inside the
 * CPU. B reads the CP0 latch and stops. A forked fresh process runs B from a
 * power-on with the PIF boot. Everything B ends with must be equal, on every
 * engine. Each engine runs in its own forked processes. */
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "support/cpu_harness.h"
#include "r4300/cp0_private.h"
#include "r4300/cp1.h"
#include "r4300/cp1_private.h"
#include "r4300/tlb.h"
#include "r4300/r4300_core.h"
#include "r4300/reset.h"

struct cpu_state
{
   uint64_t gpr[32], hi, lo, fpr[32];
   uint32_t llbit, fcr0, fcr31, cp0[32], cp0_hi[32];
   uint64_t latch;
   uint32_t fpu_guest_mxcsr, fpu_slow_mask, tlb_vpn2[32], tlb_r[32];
   int completed;
};

static struct mips_program program_b;

static uint32_t mips_ll(unsigned rt, int16_t off, unsigned base) { return mips_i(0x30, base, rt, (uint16_t)off); }
static uint32_t mips_mtc1(unsigned rt, unsigned fs) { return (0x11u << 26) | (0x04u << 21) | (rt << 16) | (fs << 11); }
static uint32_t mips_ctc1(unsigned rt, unsigned fs) { return (0x11u << 26) | (0x06u << 21) | (rt << 16) | (fs << 11); }
static uint32_t mips_dmtc0(unsigned rt, unsigned rd) { return (0x10u << 26) | (5u << 21) | (rt << 16) | (rd << 11); }
static uint32_t mips_dsll32(unsigned rd, unsigned rt, unsigned sa) { return mips_r(0, rt, rd, sa, 0x3C); }

static void build_a(struct mips_program *p)
{
   unsigned r;
   p->count = 0;
   emit_li(p, T0, 0x80001000u);
   emit(p, mips_ll(T1, 0, T0));                 /* LLbit set */
   emit_li(p, T0, 0x0BADF00Du);
   emit_li(p, T1, 0x12345679u);
   emit(p, mips_mult(T0, T1));                  /* HI, LO */
   for (r = 0; r < 32; r++)
      emit(p, mips_mtc1(T0, r));                 /* every FPR */
   emit_li(p, T2, 0x01000383u);                 /* FS, EO, EU, EI, round toward minus infinity */
   emit(p, mips_ctc1(T2, 31));
   emit_li(p, T3, 0x12345678u);                 /* t3 = 0x12345678_00005678 */
   emit(p, mips_dsll32(T3, T3, 0));
   emit(p, mips_ori(T3, T3, 0x5678));
   emit(p, mips_dmtc0(T3, 14));                 /* EPC, ErrorEPC, XContext: bits 63:32 */
   emit(p, mips_dmtc0(T3, 30));
   emit(p, mips_dmtc0(T3, 20));
   emit(p, mips_dmtc0(T3, 10));                 /* EntryHi: VPN2 39:32 = 0x78 */
   emit(p, mips_mtc0(R0, 0));
   emit(p, mips_tlbwi());                       /* entry 0 keeps them */
   emit(p, mips_dmtc0(T3, 7));                  /* the CP0 latch, 64 bits */
   for (r = 1; r < 32; r++)
      if (r != K0 && r != K1)
         emit_li(p, r, 0xA5000000u | (r << 16) | (0xFFFFu - r));
   emit(p, mips_lui(K0, CPU_HARNESS_HOOK >> 16));
   emit(p, mips_sw(R0, 0, K0));
   emit(p, mips_beq(R0, R0, -1));               /* wait for the reset */
   emit(p, mips_nop());
}

static void build_b(struct mips_program *p)
{
   p->count = 0;
   emit(p, mips_mfc0(T4, 7));                   /* the CP0 latch */
   emit(p, mips_nop());
   emit_stop(p);
}

static void reset_into_b(void)
{
   cpu_harness_set_boot(program_b.words, program_b.count);
   reset_hard();
   cpu_harness_install_handlers();
}

static void capture(struct cpu_state *s)
{
   unsigned i;
   for (i = 0; i < 32; i++)
   {
      s->gpr[i] = cpu_harness_gpr(i);
      s->fpr[i] = (uint64_t)r4300_cp1_regs()[i];
      s->cp0[i] = cpu_harness_cp0(i);
      s->cp0_hi[i] = g_cp0_regs_hi[i];
      s->tlb_vpn2[i] = tlb_e[i].vpn2;
      s->tlb_r[i] = (uint32_t)tlb_e[i].r;
   }
   s->latch = cp0_latch;
   s->fpu_guest_mxcsr = fpu_guest_mxcsr;
   s->fpu_slow_mask = fpu_slow_mask;
   s->hi = (uint64_t)*r4300_mult_hi();
   s->lo = (uint64_t)*r4300_mult_lo();
   s->llbit = *r4300_llbit();
   s->fcr0 = *r4300_cp1_fcr0();
   s->fcr31 = *r4300_cp1_fcr31();
}

/* Runs `after_reset` (A, then a reset into B) or B alone in a fresh process. */
static void run(enum cpu_engine engine, int after_reset, struct cpu_state *out)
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
      struct cpu_state s;
      memset(&s, 0, sizeof(s));
      close(fds[0]);
      if (after_reset)
      {
         build_a(&a);
         cpu_harness_set_hook(reset_into_b);
         s.completed = cpu_harness_run_boot_pif(engine, a.words, a.count);
      }
      else
         s.completed = cpu_harness_run_boot_pif(engine, program_b.words, program_b.count);
      capture(&s);
      if (write(fds[1], &s, sizeof(s)) != (ssize_t)sizeof(s))
         _exit(2);
      _exit(0);
   }
   close(fds[1]);
   if (read(fds[0], out, sizeof(*out)) != (ssize_t)sizeof(*out))
      out->completed = 0;
   close(fds[0]);
   waitpid(child, &status, 0);
}

static int compare(const char *engine, const struct cpu_state *fresh, const struct cpu_state *reset)
{
   int failures = 0;
   unsigned i;
#define FIELD(name, a, b) do { if ((a) != (b)) { \
      printf("FAIL %-18s %-8s fresh %016llx, after reset %016llx\n", engine, name, \
             (unsigned long long)(a), (unsigned long long)(b)); failures++; } } while (0)
   for (i = 0; i < 32; i++)
   {
      char name[16];
      snprintf(name, sizeof(name), "r%u", i);
      FIELD(name, fresh->gpr[i], reset->gpr[i]);
      snprintf(name, sizeof(name), "f%u", i);
      FIELD(name, fresh->fpr[i], reset->fpr[i]);
      snprintf(name, sizeof(name), "cp0 %u", i);
      FIELD(name, fresh->cp0[i], reset->cp0[i]);
      snprintf(name, sizeof(name), "cp0hi %u", i);
      FIELD(name, fresh->cp0_hi[i], reset->cp0_hi[i]);
      snprintf(name, sizeof(name), "tlb %u", i);
      FIELD(name, fresh->tlb_vpn2[i], reset->tlb_vpn2[i]);
      FIELD(name, fresh->tlb_r[i], reset->tlb_r[i]);
   }
   FIELD("latch", fresh->latch, reset->latch);
   FIELD("fpumxcsr", fresh->fpu_guest_mxcsr, reset->fpu_guest_mxcsr);
   FIELD("fpuslow", fresh->fpu_slow_mask, reset->fpu_slow_mask);
   FIELD("hi", fresh->hi, reset->hi);
   FIELD("lo", fresh->lo, reset->lo);
   FIELD("llbit", fresh->llbit, reset->llbit);
   FIELD("fcr0", fresh->fcr0, reset->fcr0);
   FIELD("fcr31", fresh->fcr31, reset->fcr31);
#undef FIELD
   return failures;
}

int main(void)
{
   enum cpu_engine e;
   int failures = 0;

   setvbuf(stdout, NULL, _IONBF, 0);
   build_b(&program_b);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e)
   {
      struct cpu_state fresh, reset;
      int f;
      run(e, 0, &fresh);
      run(e, 1, &reset);
      if (!fresh.completed || !reset.completed)
      {
         printf("FAIL %s did not finish (fresh %d, after reset %d)\n", cpu_engine_names[e],
                fresh.completed, reset.completed);
         failures++;
         continue;
      }
      f = compare(cpu_engine_names[e], &fresh, &reset);
      printf("%s %s: program B after a hard reset ends as in a fresh process\n", f ? "FAIL" : "ok  ",
             cpu_engine_names[e]);
      failures += f;
   }
   return failures ? 1 : 0;
}
