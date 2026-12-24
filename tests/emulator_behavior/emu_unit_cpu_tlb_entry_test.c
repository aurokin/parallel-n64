/* TLB entry contents and the exception a refused mapped store takes (ares
 * cpu/tlb.cpp Entry::synchronize and store(); n64-systemtest tlb/mod.rs
 * "PageMask after TLBWI/TLBR", "EntryLo0/1/Hi after TLBWI/TLBR" and
 * tlb/exceptions.rs "Store inside 4k page which isn't dirty, expect Mod",
 * "... TLBS wins over Mod"):
 * - PageMask takes effect in bit pairs (13+14, 15+16, ...): the upper bit
 *   selects a pair, a lower bit alone is dropped; TLBR reads the result;
 * - an entry keeps a 20-bit PFN (32-bit physical addresses): TLBR reads EntryLo
 *   bits 29:26 as 0, and G as the AND of both halves' G;
 * - an entry keeps EntryHi's whole VPN2 (39:13) and region (63:62): TLBR reads
 *   them back with the VPN2 bits under the page mask as 0, and TLBP matches
 *   only an EntryHi with the same region, a miss leaving Index 0x80000000;
 * - an access ignores the VPN2 and PFN bits under the page mask, whatever the
 *   entry was written with;
 * - a store to a valid page whose D bit is clear raises Mod (ExcCode 1), one to
 *   an invalid page of a matching entry TLBS, both at the general vector;
 * - a valid page whose physical address no device answers takes no exception;
 * - at power-on no entry matches page 0: TLBP misses and a load there takes the
 *   refill vector (krom's ExceptionTLBReadMiss console picture).
 * The handlers count refill-vector (s6) and general-vector (s7) entries and
 * shift each ExcCode into s2. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u

static int failures;

static uint32_t mips_tlbr(void) { return 0x42000001u; }
static uint32_t mips_tlbp(void) { return 0x42000008u; }
static uint32_t mips_dmfc0(unsigned rt, unsigned rd) { return (0x10u << 26) | (1u << 21) | (rt << 16) | (rd << 11); }
static uint32_t mips_dmtc0(unsigned rt, unsigned rd) { return (0x10u << 26) | (5u << 21) | (rt << 16) | (rd << 11); }
static uint32_t mips_andi(unsigned rt, unsigned rs, uint16_t imm) { return mips_i(0x0C, rs, rt, imm); }

static void load_handler(unsigned vector, unsigned counter)
{
   struct mips_program h;
   h.count = 0;
   emit(&h, mips_addiu(counter, counter, 1));
   emit(&h, mips_mfc0(K0, 13));
   emit(&h, mips_andi(K0, K0, 0x7C));
   emit(&h, mips_r(0, S2, S2, 8, 0x00));      /* sll s2, s2, 8 */
   emit(&h, mips_or(S2, S2, K0));
   emit(&h, mips_mfc0(K1, 14));
   emit(&h, mips_addiu(K1, K1, 4));
   emit(&h, mips_mtc0(K1, 14));
   emit(&h, mips_eret());
   cpu_harness_load(vector, h.words, h.count);
}

static void check(enum cpu_engine e, const char *what, uint64_t got, uint64_t want)
{
   if (got != want) {
      printf("FAIL %-18s %s: 0x%llx, want 0x%llx\n", cpu_engine_names[e], what,
             (unsigned long long)got, (unsigned long long)want);
      failures++;
   } else
      printf("ok   %-18s %s\n", cpu_engine_names[e], what);
}

static void write_entry(struct mips_program *p, uint32_t index, uint32_t pagemask, uint32_t lo0, uint32_t lo1, uint32_t hi)
{
   emit_li(p, T0, pagemask); emit(p, mips_mtc0(T0, 5));
   emit_li(p, T0, lo0);      emit(p, mips_mtc0(T0, 2));
   emit_li(p, T0, lo1);      emit(p, mips_mtc0(T0, 3));
   emit_li(p, T0, hi);       emit(p, mips_mtc0(T0, 10));
   emit_li(p, T0, index);    emit(p, mips_mtc0(T0, 0));
   emit(p, mips_tlbwi());
}

static void readback(enum cpu_engine e, const char *name, uint32_t pagemask, uint32_t lo0, uint32_t lo1,
                     uint32_t want_pagemask, uint32_t want_lo0, uint32_t want_lo1)
{
   struct mips_program p;
   char what[96];
   p.count = 0;
   write_entry(&p, 6, pagemask, lo0, lo1, 0x0DEA0000u);
   emit(&p, mips_mtc0(R0, 5));
   emit(&p, mips_mtc0(R0, 2));
   emit(&p, mips_mtc0(R0, 3));
   emit(&p, mips_tlbr());
   emit(&p, mips_mfc0(S0, 5));
   emit(&p, mips_mfc0(S1, 2));
   emit(&p, mips_mfc0(S3, 3));
   emit_stop(&p);
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s %s: did not stop\n", cpu_engine_names[e], name);
      failures++;
      return;
   }
   snprintf(what, sizeof(what), "%s: PageMask", name);
   check(e, what, cpu_harness_gpr(S0), want_pagemask);
   snprintf(what, sizeof(what), "%s: EntryLo0", name);
   check(e, what, cpu_harness_gpr(S1), (uint64_t)(int64_t)(int32_t)want_lo0);
   snprintf(what, sizeof(what), "%s: EntryLo1", name);
   check(e, what, cpu_harness_gpr(S3), (uint64_t)(int64_t)(int32_t)want_lo1);
}

/* TLBWI with EntryHi `entryhi` (64 bits, from a seeded register) and
 * `pagemask`, then TLBR into a cleared EntryHi; then TLBP with `probe`. */
static void entryhi_case(enum cpu_engine e, const char *name, uint64_t entryhi, uint32_t pagemask,
                         uint64_t want_entryhi, uint64_t probe, int want_match)
{
   struct mips_program p;
   char what[96];
   p.count = 0;
   emit_li(&p, T0, pagemask); emit(&p, mips_mtc0(T0, 5));
   emit_li(&p, T0, 0x7u);    emit(&p, mips_mtc0(T0, 2));   /* V, D, G */
   emit_li(&p, T0, 0x7u);    emit(&p, mips_mtc0(T0, 3));
   emit(&p, mips_dmtc0(T4, 10));
   emit_li(&p, T0, 9);       emit(&p, mips_mtc0(T0, 0));
   emit(&p, mips_tlbwi());
   emit(&p, mips_dmtc0(R0, 10));
   emit(&p, mips_tlbr());
   emit(&p, mips_dmfc0(S0, 10));
   emit(&p, mips_dmtc0(T5, 10));
   emit(&p, mips_tlbp());
   emit(&p, mips_mfc0(S1, 0));
   emit_stop(&p);
   cpu_harness_set_gpr(T4, entryhi);
   cpu_harness_set_gpr(T5, probe);
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s %s: did not stop\n", cpu_engine_names[e], name);
      failures++;
      return;
   }
   snprintf(what, sizeof(what), "%s: EntryHi after TLBR", name);
   check(e, what, cpu_harness_gpr(S0), want_entryhi);
   /* A miss reads 0x80000000: P set, the index bits cleared. */
   snprintf(what, sizeof(what), "%s: TLBP Index", name);
   check(e, what, cpu_harness_gpr(S1), want_match ? 9 : UINT64_C(0xFFFFFFFF80000000));
}

static void mod_case(enum cpu_engine e)
{
   struct mips_program p;
   p.count = 0;
   /* Even 4 KiB page 0x12344000 -> physical 0x100000, valid, clean, global;
    * odd page invalid. */
   write_entry(&p, 10, 0, ((0x100000u >> 12) << 6) | (3u << 3) | 2u | 1u, 1u, 0x12344000u);
   emit_li(&p, T1, 0x12344FFCu);
   emit_li(&p, T2, 0x12345000u);
   emit(&p, mips_sw(T0, 0, T1));      /* Mod */
   emit(&p, mips_sw(T0, 0, T2));      /* TLBS */
   emit(&p, mips_lw(T3, 0, T1));      /* reads fine */
   emit_stop(&p);
   load_handler(0x000, S6);
   load_handler(0x180, S7);
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s Mod: did not stop\n", cpu_engine_names[e]);
      failures++;
      return;
   }
   check(e, "stores to a clean and an invalid page: refill-vector entries", cpu_harness_gpr(S6), 0);
   check(e, "stores to a clean and an invalid page: general-vector entries", cpu_harness_gpr(S7), 2);
   check(e, "stores to a clean and an invalid page: Mod then TLBS", cpu_harness_gpr(S2), (1u << 2 << 8) | (3u << 2));
}

/* 16 KiB pages (mask 0x6000) written with an EntryHi and two EntryLo whose
 * low page-number bits, which the mask covers, are not zero. */
static void unaligned_large_page_case(enum cpu_engine e)
{
   static const uint32_t even = 0x11111111u, odd = 0x22222222u;
   struct mips_program p;
   p.count = 0;
   write_entry(&p, 12, 0x6000u, ((0x101000u >> 12) << 6) | 7u, ((0x10B000u >> 12) << 6) | 7u, 0x12342000u);
   emit_li(&p, T1, 0x12340000u);
   emit(&p, mips_lw(S0, 0x0010, T1));
   emit(&p, mips_lw(S1, 0x4010, T1));
   emit_stop(&p);
   load_handler(0x000, S6);
   load_handler(0x180, S7);
   cpu_harness_load(0x100010u, &even, 1);
   cpu_harness_load(0x108010u, &odd, 1);
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s large page: did not stop\n", cpu_engine_names[e]);
      failures++;
      return;
   }
   check(e, "large page, even half", cpu_harness_gpr(S0), even);
   check(e, "large page, odd half", cpu_harness_gpr(S1), odd);
   check(e, "large page: exceptions", cpu_harness_gpr(S6) + cpu_harness_gpr(S7), 0);
}

/* libultra's osInitialize maps the development board's debugger port (physical
 * 0x80000000) at 0xC0000000, and osSyncPrintf stores there on retail consoles
 * too: Elmo's Number Journey froze when that raised an exception. The loop
 * runs the accesses more than once, so generated code repeats them. */
static void high_physical_case(enum cpu_engine e)
{
   struct mips_program p;
   p.count = 0;
   write_entry(&p, 31, 0, 0x02000017u, 1u, 0xC0000000u);
   emit_li(&p, T1, 0xC0000000u);
   emit_li(&p, T2, 4);
   emit_li(&p, T3, 0x1234);
   emit(&p, mips_sw(T3, 0, T1));                  /* loop: */
   emit(&p, mips_i(0x28, T1, T3, 5));             /* sb t3, 5(t1) */
   emit(&p, mips_i(0x3F, T1, T3, 8));             /* sd t3, 8(t1) */
   emit(&p, mips_lw(S0, 0, T1));
   emit(&p, mips_addiu(T2, T2, 0xFFFF));
   emit(&p, mips_i(0x05, T2, R0, 0xFFFA));        /* bne t2, r0, loop */
   emit(&p, mips_nop());
   emit_stop(&p);
   load_handler(0x000, S6);
   load_handler(0x180, S7);
   cpu_harness_set_gpr(S0, 0x5555);
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s physical 0x80000000: did not stop\n", cpu_engine_names[e]);
      failures++;
      return;
   }
   check(e, "physical 0x80000000: refill-vector entries", cpu_harness_gpr(S6), 0);
   check(e, "physical 0x80000000: general-vector entries", cpu_harness_gpr(S7), 0);
   check(e, "physical 0x80000000: passes made", cpu_harness_gpr(T2), 0);
   check(e, "physical 0x80000000: a load reads", cpu_harness_gpr(S0), 0);
}

/* The last page of the address space can be mapped and stored to like any
 * other. The cached interpreter used to look for code to drop from there on
 * without an end. */
static void last_page_case(enum cpu_engine e)
{
   struct mips_program p;
   p.count = 0;
   write_entry(&p, 3, 0, 1u, (0x200u << 6) | 7u, 0xFFFFE000u);
   emit_li(&p, T1, 0xFFFFF000u);
   emit_li(&p, T3, 0x1234);
   emit(&p, mips_sw(T3, 0x7F8, T1));
   emit(&p, mips_sw(T3, 0x7FC, T1));
   emit_stop(&p);
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s stores to the last page: did not stop\n", cpu_engine_names[e]);
      failures++;
      return;
   }
   check(e, "stores to the last page", cpu_harness_read_word(0x2007F8) + cpu_harness_read_word(0x2007FC), 2 * 0x1234);
}

static void poweron_case(enum cpu_engine e)
{
   struct mips_program p;
   p.count = 0;
   emit(&p, mips_mtc0(R0, 10));
   emit(&p, mips_tlbp());
   emit(&p, mips_mfc0(S1, 0));
   emit(&p, mips_lw(T3, 0x10, R0));
   emit_stop(&p);
   load_handler(0x000, S6);
   load_handler(0x180, S7);
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s power-on entries: did not stop\n", cpu_engine_names[e]);
      failures++;
      return;
   }
   check(e, "power-on entries: TLBP of page 0", cpu_harness_gpr(S1), UINT64_C(0xFFFFFFFF80000000));
   check(e, "power-on entries: refill-vector entries", cpu_harness_gpr(S6), 1);
   check(e, "power-on entries: general-vector entries", cpu_harness_gpr(S7), 0);
}

int main(void)
{
   enum cpu_engine e;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e) {
      readback(e, "PageMask 0x2000 (lower bit alone)", 0x2000u, 0x3FFFFFFFu, 0x3FFFFFFEu, 0, 0x03FFFFFEu, 0x03FFFFFEu);
      readback(e, "PageMask 0x6000 (pair)", 0x6000u, 0x3FFFFFFFu, 0x3FFFFFFFu, 0x6000u, 0x03FFFFFFu, 0x03FFFFFFu);
      readback(e, "PageMask 0x1FFE000 (all pairs)", 0x1FFE000u, 0x00000006u, 0x00000006u, 0x1FFE000u, 0x6u, 0x6u);
      entryhi_case(e, "EntryHi 0x00000000_FFFFE0FF, PageMask 0x6000", UINT64_C(0x00000000FFFFE0FF), 0x6000u,
                   UINT64_C(0x00000000FFFF80FF), UINT64_C(0x00000000FFFF80FF), 1);
      entryhi_case(e, "EntryHi region 3", UINT64_C(0xC00000FFFFFFE0FF), 0,
                   UINT64_C(0xC00000FFFFFFE0FF), UINT64_C(0xC00000FFFFFFE0FF), 1);
      entryhi_case(e, "TLBP with another region", UINT64_C(0x400000000DEA6001), 0,
                   UINT64_C(0x400000000DEA6001), UINT64_C(0x000000000DEA6001), 0);
      mod_case(e);
      high_physical_case(e);
      unaligned_large_page_case(e);
      last_page_case(e);
      poweron_case(e);
   }
   return failures ? 1 : 0;
}
