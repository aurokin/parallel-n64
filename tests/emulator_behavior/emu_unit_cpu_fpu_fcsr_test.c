/* FCSR writes and the reserved BC1 encodings (ares cpu/interpreter-fpu.cpp
 * setControlRegisterFPU and cpu/interpreter.cpp decoderFPU; n64-systemtest
 * cop1/mod.rs "CFC1 / CTC1 FCSR", "Fire exception through CTC1", "Fire
 * unimplemented exception through CTC1", exception_instructions/reserved.rs
 * "Reserved COP1 encodings raise FPE"):
 * - FCSR keeps bits 0-17, 23 and 24 of a CTC1 write, the rest reads 0;
 * - a write that leaves a cause bit with its enable bit set, or the
 *   unimplemented-operation cause (bit 17), raises a floating-point exception
 *   at the CTC1 (EPC, BD in a delay slot), FCSR keeping the value written;
 * - BC1 with rt 4-31 is no branch: it raises a floating-point exception with
 *   the unimplemented-operation cause.
 * The handler counts entries (s7), keeps EPC (s1) and Cause (s2), clears
 * FCSR and skips the faulting instruction (the branch and its slot when BD). */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define BASE (0x80000000u | CODE)

static int failures;

static uint32_t mips_ctc1(unsigned rt, unsigned rd) { return 0x44C00000u | (rt << 16) | (rd << 11); }
static uint32_t mips_cfc1(unsigned rt, unsigned rd) { return 0x44400000u | (rt << 16) | (rd << 11); }

static void load_handler(void)
{
   struct mips_program h;
   h.count = 0;
   emit(&h, mips_addiu(S7, S7, 1));
   emit(&h, mips_mfc0(S1, 14));
   emit(&h, mips_mfc0(S2, 13));
   emit(&h, mips_ctc1(R0, 31));       /* clear the cause before returning */
   emit(&h, mips_addiu(K1, S1, 4));
   emit(&h, mips_i(0x01, S2, 0x01, 2)); /* bgez s2: BD clear */
   emit(&h, mips_nop());
   emit(&h, mips_addiu(K1, K1, 4));   /* BD: skip the branch and its slot */
   emit(&h, mips_mtc0(K1, 14));
   emit(&h, mips_eret());
   cpu_harness_load(0x180, h.words, h.count);
}

/* Writes `value` to FCSR (in a delay slot when `delay`), reads FCSR back into
 * s0 before the handler could clear it (the handler only runs if a trap is
 * taken; then s0 is read after it). */
static void ctc1_case(enum cpu_engine e, const char *name, uint32_t value, int delay,
                      int want_exception, uint32_t want_fcsr)
{
   struct mips_program p;
   size_t at;
   uint64_t want_epc;
   p.count = 0;
   emit_li(&p, T0, 0x34000000u);   /* CU0 | CU1 | FR */
   emit(&p, mips_mtc0(T0, 12));
   emit_li(&p, T0, value);
   if (delay) {
      at = emit(&p, mips_beq(R0, R0, 2));
      emit(&p, mips_ctc1(T0, 31));
      emit(&p, mips_nop());
   } else
      at = emit(&p, mips_ctc1(T0, 31));
   emit(&p, mips_cfc1(S0, 31));
   emit_stop(&p);
   load_handler();
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s %s: did not stop\n", cpu_engine_names[e], name);
      failures++;
      return;
   }
   want_epc = (uint64_t)(int64_t)(int32_t)(BASE + 4 * (uint32_t)at);
   if ((int)cpu_harness_gpr(S7) != want_exception
         || (want_exception && (cpu_harness_gpr(S1) != want_epc
                                || (uint32_t)cpu_harness_gpr(S2) != (0x3Cu | (delay ? 0x80000000u : 0))))
         || (!want_exception && (uint32_t)cpu_harness_gpr(S0) != want_fcsr)) {
      printf("FAIL %-18s %s: %llu exceptions (want %d), EPC 0x%llx (want 0x%llx), Cause 0x%llx, FCSR 0x%llx (want 0x%x)\n",
             cpu_engine_names[e], name, (unsigned long long)cpu_harness_gpr(S7), want_exception,
             (unsigned long long)cpu_harness_gpr(S1), (unsigned long long)want_epc,
             (unsigned long long)cpu_harness_gpr(S2), (unsigned long long)cpu_harness_gpr(S0), want_fcsr);
      failures++;
   } else
      printf("ok   %-18s %s\n", cpu_engine_names[e], name);
}

static void reserved_bc1_case(enum cpu_engine e, unsigned rt)
{
   struct mips_program p;
   size_t at;
   p.count = 0;
   emit_li(&p, T0, 0x34000000u);
   emit(&p, mips_mtc0(T0, 12));
   emit(&p, mips_ctc1(R0, 31));
   emit(&p, mips_ori(T1, R0, 1));
   at = emit(&p, 0x45000000u | (rt << 16) | 2);   /* BC1 rt, +2 */
   emit(&p, mips_ori(T1, T1, 2));                 /* runs: no branch, no delay slot */
   emit(&p, mips_ori(T1, T1, 4));
   emit_stop(&p);
   load_handler();
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s BC1 rt %u: did not stop\n", cpu_engine_names[e], rt);
      failures++;
      return;
   }
   if (cpu_harness_gpr(S7) != 1 || cpu_harness_gpr(S1) != (uint64_t)(int64_t)(int32_t)(BASE + 4 * (uint32_t)at)
         || (cpu_harness_gpr(S2) & 0x7C) != 0x3C || cpu_harness_gpr(T1) != 7) {
      printf("FAIL %-18s BC1 rt %u: %llu exceptions, EPC 0x%llx, Cause 0x%llx, t1 %llu (want 1, the BC1, FPE, 7)\n",
             cpu_engine_names[e], rt, (unsigned long long)cpu_harness_gpr(S7),
             (unsigned long long)cpu_harness_gpr(S1), (unsigned long long)cpu_harness_gpr(S2),
             (unsigned long long)cpu_harness_gpr(T1));
      failures++;
   } else
      printf("ok   %-18s BC1 rt %u raises FPE\n", cpu_engine_names[e], rt);
}

int main(void)
{
   enum cpu_engine e;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      ctc1_case(e, "FCSR write mask", 0xFFFDF07Fu, 0, 0, 0xFFFDF07Fu & 0x0183FFFFu);
      ctc1_case(e, "flags and enables without a cause", 0x00000FFCu, 0, 0, 0x00000FFCu);
      ctc1_case(e, "Invalid cause with Invalid enabled", 0x00010800u, 0, 1, 0);
      ctc1_case(e, "Invalid cause with Invalid enabled, delay slot", 0x00010800u, 1, 1, 0);
      ctc1_case(e, "Inexact cause with only Invalid enabled", 0x00001800u, 0, 0, 0x00001800u);
      ctc1_case(e, "Unimplemented cause (no enable bit)", 0x00020000u, 0, 1, 0);
      reserved_bc1_case(e, 4);
      reserved_bc1_case(e, 0x1F);
   }
   return failures ? 1 : 0;
}
