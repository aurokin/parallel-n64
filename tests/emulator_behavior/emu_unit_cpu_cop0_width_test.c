/* COP0 register widths, write masks and read-back, and the fault-address
 * fields a TLB exception sets, as the VR4300 has them (ares
 * cpu/interpreter-scc.cpp get/setControlRegister and cpu/memory.cpp
 * addressException; n64-systemtest cop0/mod.rs masking tests and
 * tlb/exceptions.rs test_miss_exception):
 * - Context, BadVAddr, EntryHi, EPC, XContext and ErrorEPC are 64 bits; MTC0
 *   writes all 64 bits of rt like DMTC0; MFC0 reads bits 31:0 sign-extended,
 *   DMFC0 all 64 bits, narrower registers (TagLo) zero-extended.
 * - Writable fields: Context PTEBase 63:23, XContext PTEBase 63:33, EntryHi
 *   ASID 7:0, VPN2 39:13 and region 63:62; TagLo all 32 bits.
 * - Context and XContext show one PTEBase: a write to either sets 63:23 of it
 *   (Accu64 1700, on a console).
 * - Nonexistent registers read the 64-bit value of the last COP0 write.
 * - A TLB miss sets BadVAddr to the sign-extended address, BadVPN2 in Context
 *   and XContext (and XContext's region), EntryHi's VPN2 and region, and
 *   keeps EntryHi's ASID.
 * Results are stored with SD to RDRAM and compared from C. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define OUT 0x00002000u

static int failures;

static uint32_t mips_dmfc0(unsigned rt, unsigned rd) { return (0x10u << 26) | (1u << 21) | (rt << 16) | (rd << 11); }
static uint32_t mips_dmtc0(unsigned rt, unsigned rd) { return (0x10u << 26) | (5u << 21) | (rt << 16) | (rd << 11); }

static uint64_t out64(unsigned slot)
{
   return ((uint64_t)cpu_harness_read_word(OUT + 8 * slot) << 32) | cpu_harness_read_word(OUT + 8 * slot + 4);
}

static void check(enum cpu_engine e, const char *what, uint64_t got, uint64_t want)
{
   if (got != want) {
      printf("FAIL %-18s %s: 0x%016llx, want 0x%016llx\n", cpu_engine_names[e], what,
             (unsigned long long)got, (unsigned long long)want);
      failures++;
   } else
      printf("ok   %-18s %s\n", cpu_engine_names[e], what);
}

/* Handler at both vectors: DMFC0 BadVAddr, Context, XContext, EntryHi into
 * slots 16 + 4 * s7 .. , skip the load, count entries in s7. */
static void load_handler(void)
{
   struct mips_program h;
   h.count = 0;
   emit_li(&h, K0, 0x80000000u | (OUT + 16 * 8));
   emit(&h, mips_r(0, S7, K1, 5, 0x00));            /* sll k1, s7, 5 (32 bytes per entry) */
   emit(&h, mips_r(K0, K1, K0, 0, 0x21));           /* addu k0, k0, k1 */
   emit(&h, mips_dmfc0(K1, 8));
   emit(&h, mips_sd(K1, 0, K0));
   emit(&h, mips_dmfc0(K1, 4));
   emit(&h, mips_sd(K1, 8, K0));
   emit(&h, mips_dmfc0(K1, 20));
   emit(&h, mips_sd(K1, 16, K0));
   emit(&h, mips_dmfc0(K1, 10));
   emit(&h, mips_sd(K1, 24, K0));
   emit(&h, mips_addiu(S7, S7, 1));
   emit(&h, mips_mfc0(K1, 14));
   emit(&h, mips_addiu(K1, K1, 4));
   emit(&h, mips_mtc0(K1, 14));
   emit(&h, mips_eret());
   cpu_harness_load(0x000, h.words, h.count);
   cpu_harness_load(0x180, h.words, h.count);
}

static void run(enum cpu_engine e)
{
   struct mips_program p;
   uint64_t context0, xcontext0, v;
   unsigned slot = 0;
   p.count = 0;
   emit_li(&p, S0, 0x80000000u | OUT);
#define STORE_DMFC0(reg) do { emit(&p, mips_dmfc0(T9, reg)); emit(&p, mips_sd(T9, (int16_t)(8 * slot++), S0)); } while (0)
#define STORE_MFC0(reg) do { emit(&p, mips_mfc0(T9, reg)); emit(&p, mips_sd(T9, (int16_t)(8 * slot++), S0)); } while (0)
   STORE_DMFC0(4);                                  /* 0: Context before */
   STORE_DMFC0(20);                                 /* 1: XContext before */
   emit(&p, mips_dmtc0(T0, 4));  STORE_DMFC0(4);    /* 2 */
   emit(&p, mips_mtc0(T1, 4));   STORE_DMFC0(4);    /* 3: MTC0 transfers bits 63:32 */
   STORE_MFC0(4);                                   /* 4: MFC0 sign-extends bits 31:0 */
   emit(&p, mips_dmtc0(T2, 20)); STORE_DMFC0(20);   /* 5 */
   emit(&p, mips_dmtc0(T3, 14)); STORE_DMFC0(14);   /* 6 */
   emit(&p, mips_dmtc0(T3, 30)); STORE_DMFC0(30);   /* 7 */
   emit(&p, mips_dmtc0(T4, 10)); STORE_DMFC0(10);   /* 8 */
   emit(&p, mips_dmtc0(T2, 28)); STORE_DMFC0(28);   /* 9 */
   emit(&p, mips_dmtc0(T5, 7));  STORE_DMFC0(7);    /* 10: latch, 64 bits */
   emit(&p, mips_mtc0(T6, 22));  STORE_MFC0(22);    /* 11: latch, MFC0 sign-extends */
   emit(&p, mips_dmtc0(T2, 20)); STORE_DMFC0(4);    /* 12: PTEBase written through XContext */
   emit(&p, mips_dmtc0(T0, 4));  STORE_DMFC0(20);   /* 13: and through Context */
   /* TLB misses: kuseg 0x12344FFC and kseg3 0xC0001000 with ASID 0x42. */
   emit_li(&p, T0, 0x42);
   emit(&p, mips_mtc0(T0, 10));
   emit(&p, mips_mtc0(R0, 4));
   emit(&p, mips_dmtc0(R0, 20));
   emit_li(&p, T1, 0x12344FFCu);
   emit(&p, mips_lw(T7, 0, T1));
   emit_li(&p, T1, 0xC0001000u);
   emit(&p, mips_lw(T7, 0, T1));
   emit_stop(&p);
#undef STORE_DMFC0
#undef STORE_MFC0
   load_handler();
   cpu_harness_set_gpr(T0, UINT64_C(0x12345678FFFFFFFF));
   cpu_harness_set_gpr(T1, UINT64_C(0xFF123FFF8B000000));
   cpu_harness_set_gpr(T2, UINT64_C(0xF123456789ABCDEF));
   cpu_harness_set_gpr(T3, UINT64_C(0xF765432189ABCDEF));
   cpu_harness_set_gpr(T4, UINT64_C(0x12345678FFFFFFFF));
   cpu_harness_set_gpr(T5, UINT64_C(0x1234567813171A1E));
   cpu_harness_set_gpr(T6, UINT64_C(0xFFFFFFFF8BADF00D));
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s did not stop\n", cpu_engine_names[e]);
      failures++;
      return;
   }
   context0 = out64(0);
   xcontext0 = out64(1);
   check(e, "DMTC0 Context", out64(2), UINT64_C(0x12345678FF800000) | (context0 & 0x7FFFF0));
   check(e, "MTC0 Context (64-bit rt)", out64(3), UINT64_C(0xFF123FFF8B000000) | (context0 & 0x7FFFF0));
   check(e, "MFC0 Context", out64(4), UINT64_C(0xFFFFFFFF8B000000) | (context0 & 0x7FFFF0));
   check(e, "DMTC0 XContext (PTEBase only)", out64(5), UINT64_C(0xF123456600000000) | (xcontext0 & UINT64_C(0x1FFFFFFFF)));
   check(e, "DMTC0 EPC", out64(6), UINT64_C(0xF765432189ABCDEF));
   check(e, "DMTC0 ErrorEPC", out64(7), UINT64_C(0xF765432189ABCDEF));
   check(e, "DMTC0 EntryHi", out64(8), UINT64_C(0x00000078FFFFE0FF));
   check(e, "DMTC0 TagLo", out64(9), UINT64_C(0x89ABCDEF));
   check(e, "DMFC0 nonexistent register", out64(10), UINT64_C(0x1234567813171A1E));
   check(e, "MFC0 nonexistent register", out64(11), UINT64_C(0xFFFFFFFF8BADF00D));
   check(e, "Context after DMTC0 XContext", out64(12), UINT64_C(0xF123456789800000) | (context0 & 0x7FFFF0));
   check(e, "XContext after DMTC0 Context", out64(13), UINT64_C(0x1234567800000000) | (xcontext0 & UINT64_C(0x1FFFFFFFF)));
   check(e, "TLB misses taken", cpu_harness_gpr(S7), 2);
   /* kuseg miss: Context/XContext PTEBase were cleared, region 0. */
   check(e, "kuseg miss BadVAddr", out64(16), UINT64_C(0x12344FFC));
   check(e, "kuseg miss Context", out64(17), UINT64_C(0x91A20));
   check(e, "kuseg miss XContext", out64(18), UINT64_C(0x91A20));
   check(e, "kuseg miss EntryHi (ASID kept)", out64(19), UINT64_C(0x12344042));
   /* kseg3 miss: the sign-extended address, region 3 and VPN2 39:32 all ones. */
   v = UINT64_C(0xFFFFFFFFC0001000);
   check(e, "kseg3 miss BadVAddr", out64(20), v);
   check(e, "kseg3 miss Context", out64(21), (v >> 9) & 0x7FFFF0);
   check(e, "kseg3 miss XContext", out64(22), (((v >> 13) & 0x7FFFFFF) << 4) | (UINT64_C(3) << 31));
   check(e, "kseg3 miss EntryHi", out64(23), UINT64_C(0xC00000FFC0000042));
}

int main(void)
{
   enum cpu_engine e;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
      run(e);
   return failures ? 1 : 0;
}
