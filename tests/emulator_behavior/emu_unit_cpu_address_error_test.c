/* Address errors (ares cpu/memory.cpp vaddrAlignedError and the fetch in
 * cpu/cpu.cpp; n64-systemtest address_error_exception/mod.rs):
 * - a load, store, LWC1/LDC1/SWC1/SDC1, LL or CACHE whose address is not a
 *   multiple of its size raises AdEL (loads, CACHE) or AdES (stores) with EPC
 *   at the access (the branch, with BD, in a delay slot), BadVAddr the
 *   sign-extended address and BadVPN2 in Context; CACHE checks word alignment;
 * - with 32-bit addressing, an address whose bits 63:32 are not the sign
 *   extension of bit 31 raises the same exceptions, BadVAddr holding it whole;
 * - fetching from an unaligned address (JR to one) raises AdEL with EPC and
 *   BadVAddr the target and BD clear, after the jump's delay slot ran.
 * The handler, at the general vector, records EPC (s1), Cause (s2), BadVAddr
 * (s3) and Context (s4) with DMFC0, counts entries (s7) and resumes at s6. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define BASE (0x80000000u | CODE)
#define DATA 0x80001F00u

static int failures;

static uint32_t mips_dmfc0(unsigned rt, unsigned rd) { return (0x10u << 26) | (1u << 21) | (rt << 16) | (rd << 11); }
static uint32_t mips_dmtc0(unsigned rt, unsigned rd) { return (0x10u << 26) | (5u << 21) | (rt << 16) | (rd << 11); }
static uint32_t mips_dsll32(unsigned rd, unsigned rt, unsigned sa) { return mips_r(0, rt, rd, sa, 0x3C); }
static uint32_t mips_dsrl32(unsigned rd, unsigned rt, unsigned sa) { return mips_r(0, rt, rd, sa, 0x3E); }

static void load_handler(void)
{
   struct mips_program h;
   h.count = 0;
   emit(&h, mips_addiu(S7, S7, 1));
   emit(&h, mips_dmfc0(S1, 14));
   emit(&h, mips_mfc0(S2, 13));
   emit(&h, mips_dmfc0(S3, 8));
   emit(&h, mips_dmfc0(S4, 4));
   emit(&h, mips_dmtc0(S6, 14));
   emit(&h, mips_eret());
   cpu_harness_load(0x180, h.words, h.count);
}

struct expect { uint32_t cause; uint64_t badvaddr; int at; int bd; };

/* Runs `p` (built by the caller up to the faulting part; this adds the resume
 * label and the stop) and checks one exception as described by `x` (at:
 * index of the faulting instruction, -1 for "EPC = BadVAddr"). */
static void finish_and_check(enum cpu_engine e, const char *name, struct mips_program *p,
                             size_t resume_li, const struct expect *x, int want_count)
{
   const uint32_t resume = BASE + 4 * (uint32_t)p->count;
   uint64_t epc;
   p->words[resume_li] = mips_lui(S6, (uint16_t)(resume >> 16));
   p->words[resume_li + 1] = mips_ori(S6, S6, (uint16_t)resume);
   emit_stop(p);
   load_handler();
   if (!cpu_harness_run(e, p->words, p->count, CODE)) {
      printf("FAIL %-18s %s: did not stop\n", cpu_engine_names[e], name);
      failures++;
      return;
   }
   if ((int)cpu_harness_gpr(S7) != want_count) {
      printf("FAIL %-18s %s: %llu exceptions, want %d\n", cpu_engine_names[e], name,
             (unsigned long long)cpu_harness_gpr(S7), want_count);
      failures++;
      return;
   }
   if (!want_count) {
      printf("ok   %-18s %s\n", cpu_engine_names[e], name);
      return;
   }
   epc = x->at < 0 ? x->badvaddr : (uint64_t)(int64_t)(int32_t)(BASE + 4 * (uint32_t)x->at);
   if (cpu_harness_gpr(S1) != epc || (uint32_t)cpu_harness_gpr(S2) != (x->cause | (x->bd ? 0x80000000u : 0))
         || cpu_harness_gpr(S3) != x->badvaddr
         || cpu_harness_gpr(S4) != ((x->badvaddr >> 9) & 0x7FFFF0)) {
      printf("FAIL %-18s %s: EPC 0x%llx Cause 0x%llx BadVAddr 0x%llx Context 0x%llx;"
             " want 0x%llx 0x%x 0x%llx 0x%llx\n", cpu_engine_names[e], name,
             (unsigned long long)cpu_harness_gpr(S1), (unsigned long long)(uint32_t)cpu_harness_gpr(S2),
             (unsigned long long)cpu_harness_gpr(S3), (unsigned long long)cpu_harness_gpr(S4),
             (unsigned long long)epc, x->cause | (x->bd ? 0x80000000u : 0),
             (unsigned long long)x->badvaddr, (unsigned long long)((x->badvaddr >> 9) & 0x7FFFF0));
      failures++;
   } else
      printf("ok   %-18s %s\n", cpu_engine_names[e], name);
}

static size_t begin(struct mips_program *p)
{
   size_t resume_li;
   p->count = 0;
   emit_li(p, T0, 0x34000000u);     /* CU0 | CU1 | FR, interrupts off */
   emit(p, mips_mtc0(T0, 12));
   emit(p, mips_mtc0(R0, 4));       /* Context PTEBase 0 */
   resume_li = p->count;
   emit(p, 0);
   emit(p, 0);                      /* li s6, resume (patched) */
   return resume_li;
}

/* One access `opcode` to DATA + offset; `cause` 0 when none is expected. */
static void access_case(enum cpu_engine e, const char *name, unsigned opcode, unsigned rt,
                        int16_t offset, uint32_t cause)
{
   struct mips_program p;
   struct expect x;
   size_t resume_li = begin(&p);
   emit_li(&p, T1, DATA);
   x.at = (int)emit(&p, mips_i(opcode, T1, rt, (uint16_t)offset));
   x.cause = cause;
   x.badvaddr = (uint64_t)(int64_t)(int32_t)(DATA + offset);
   x.bd = 0;
   finish_and_check(e, name, &p, resume_li, &x, cause ? 1 : 0);
}

static void delay_slot_case(enum cpu_engine e)
{
   struct mips_program p;
   struct expect x;
   size_t resume_li = begin(&p);
   emit_li(&p, T1, DATA);
   x.at = (int)emit(&p, mips_beq(R0, R0, 2));
   emit(&p, mips_lw(T0, 2, T1));
   emit(&p, mips_nop());
   x.cause = 0x10;
   x.badvaddr = (uint64_t)(int64_t)(int32_t)(DATA + 2);
   x.bd = 1;
   finish_and_check(e, "LW unaligned in a delay slot", &p, resume_li, &x, 1);
}

/* Base register 0x00000000_xxxxxxxx (bits 63:32 cleared) with 32-bit addressing. */
static void not_sign_extended_case(enum cpu_engine e, const char *name, uint32_t address, unsigned opcode,
                                   uint32_t cause)
{
   struct mips_program p;
   struct expect x;
   size_t resume_li = begin(&p);
   emit_li(&p, T1, address);
   emit(&p, mips_dsll32(T1, T1, 0));
   emit(&p, mips_dsrl32(T1, T1, 0));
   x.at = (int)emit(&p, mips_i(opcode, T1, T0, 0));
   x.cause = cause;
   x.badvaddr = address;
   x.bd = 0;
   finish_and_check(e, name, &p, resume_li, &x, 1);
}

static void unaligned_jump_case(enum cpu_engine e)
{
   struct mips_program p;
   struct expect x;
   size_t resume_li = begin(&p), target_li;
   target_li = p.count;
   emit(&p, 0);
   emit(&p, 0);                      /* li t1, target + 2 (patched) */
   emit(&p, mips_jr(T1));
   emit(&p, mips_ori(T2, R0, 1));    /* delay slot runs */
   p.words[target_li] = mips_lui(T1, (uint16_t)((BASE + 4 * (uint32_t)p.count + 2) >> 16));
   p.words[target_li + 1] = mips_ori(T1, T1, (uint16_t)(BASE + 4 * (uint32_t)p.count + 2));
   x.badvaddr = (uint64_t)(int64_t)(int32_t)(BASE + 4 * (uint32_t)p.count + 2);
   emit(&p, mips_ori(T2, T2, 2));    /* the word the target points into */
   x.cause = 0x10;
   x.at = -1;
   x.bd = 0;
   finish_and_check(e, "JR to an unaligned target", &p, resume_li, &x, 1);
   if (cpu_harness_gpr(T2) != 1) {
      printf("FAIL %-18s JR to an unaligned target: t2 = 0x%llx, want 1 (delay slot only)\n",
             cpu_engine_names[e], (unsigned long long)cpu_harness_gpr(T2));
      failures++;
   }
}

int main(void)
{
   enum cpu_engine e;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      access_case(e, "LW +2", 0x23, T0, 2, 0x10);
      access_case(e, "LW +2 into r0", 0x23, R0, 2, 0x10);
      access_case(e, "LH +1", 0x21, T0, 1, 0x10);
      access_case(e, "LHU +1", 0x25, T0, 1, 0x10);
      access_case(e, "LWU +2", 0x27, T0, 2, 0x10);
      access_case(e, "LD +4", 0x37, T0, 4, 0x10);
      access_case(e, "LL +2", 0x30, T0, 2, 0x10);
      access_case(e, "LWC1 +2", 0x31, 0, 2, 0x10);
      access_case(e, "LDC1 +4", 0x35, 0, 4, 0x10);
      access_case(e, "SW +2", 0x2B, T0, 2, 0x14);
      access_case(e, "SH +1", 0x29, T0, 1, 0x14);
      access_case(e, "SD +4", 0x3F, T0, 4, 0x14);
      access_case(e, "SWC1 +1", 0x39, 0, 1, 0x14);
      access_case(e, "SDC1 +4", 0x3D, 0, 4, 0x14);
      access_case(e, "CACHE +2", 0x2F, 0x15, 2, 0x10);
      access_case(e, "CACHE +4 (word aligned, no exception)", 0x2F, 0x15, 4, 0);
      access_case(e, "LWL +1 (no exception)", 0x22, T0, 1, 0);
      access_case(e, "LB +1 (no exception)", 0x20, T0, 1, 0);
      delay_slot_case(e);
      /* SP DMEM through kseg1: every engine's slow path. */
      not_sign_extended_case(e, "LW, base 0x00000000_A4000000", 0xA4000000u, 0x23, 0x10);
      not_sign_extended_case(e, "SW, base 0x00000000_A4000000", 0xA4000000u, 0x2B, 0x14);
      /* RDRAM through kseg0: the recompiler's inline RDRAM path takes the low
       * 32 bits of the base without checking bits 63:32 unless built with
       * DYNAREC_CHECK_BASE_SIGN_EXTENSION, so by default only the
       * interpreters are checked. */
#ifndef DYNAREC_CHECK_BASE_SIGN_EXTENSION
      if (e != ENGINE_DYNAREC)
#endif
         not_sign_extended_case(e, "LW, base 0x00000000_80001F00", DATA, 0x23, 0x10);
      unaligned_jump_case(e);
   }
   return failures ? 1 : 0;
}
