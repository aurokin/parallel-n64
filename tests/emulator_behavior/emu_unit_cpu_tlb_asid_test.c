/* TLB translation honours the ASID, the global bit and the region (ares
 * cpu/tlb.cpp load/store: an entry matches only if global or of EntryHi's
 * ASID, and with the address's VPN2 and region; n64-systemtest tlb/mod.rs "TLB:
 * Use and test reading, match via ASID"). Two non-global entries map VA
 * 0x00400000: ASID 5 to physical 0x5000, ASID 6 to 0x6000, each page holding
 * "ori v0, r0, id; jr ra". Calls under ASID 5, 6 and 5 again must reach their
 * own page, through compiled code too. A load under ASID 7 from that VA
 * misses (refill vector), one from a global entry's page under ASID 7 hits.
 * An entry written with EntryHi 0x00000000_C0000000 (region 0, VPN2 39:32
 * zero) does not translate the sign-extended kseg3 address 0xC0000000. The
 * refill handler counts misses (s7) and skips the load. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u

static int failures;

static uint32_t mips_dmtc0(unsigned rt, unsigned rd) { return (0x10u << 26) | (5u << 21) | (rt << 16) | (rd << 11); }

static void write_entry(struct mips_program *p, unsigned index, uint32_t entryhi, uint32_t phys, int global)
{
   emit_li(p, T0, ((phys >> 12) << 6) | (3u << 3) | 6u | (global ? 1u : 0u));
   emit(p, mips_mtc0(T0, 2));
   emit_li(p, T0, global ? 1u : 0u);
   emit(p, mips_mtc0(T0, 3));
   emit(p, mips_mtc0(R0, 5));
   emit_li(p, T0, entryhi);
   emit(p, mips_mtc0(T0, 10));
   emit_li(p, T0, index);
   emit(p, mips_mtc0(T0, 0));
   emit(p, mips_tlbwi());
}

static void set_asid(struct mips_program *p, unsigned asid)
{
   emit_li(p, T0, asid);
   emit(p, mips_mtc0(T0, 10));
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

static void run(enum cpu_engine e)
{
   struct mips_program p, page, h;
   p.count = page.count = h.count = 0;
   emit(&h, mips_addiu(S7, S7, 1));
   emit(&h, mips_mfc0(K1, 14));
   emit(&h, mips_addiu(K1, K1, 4));
   emit(&h, mips_mtc0(K1, 14));
   emit(&h, mips_eret());
   cpu_harness_load(0x000, h.words, h.count);
   emit(&page, mips_jr(RA));
   emit(&page, mips_ori(V0, R0, 0x55));
   cpu_harness_load(0x5000, page.words, page.count);
   page.words[1] = mips_ori(V0, R0, 0x66);
   cpu_harness_load(0x6000, page.words, page.count);
   page.words[0] = 0x0000ABCDu;
   cpu_harness_load(0x7000, page.words, 1);

   write_entry(&p, 1, 0x00400005u, 0x5000, 0);
   write_entry(&p, 2, 0x00400006u, 0x6000, 0);
   write_entry(&p, 3, 0x00800005u, 0x7000, 1);
   emit_li(&p, T1, 0x00400000u);
   set_asid(&p, 5);
   emit(&p, mips_jalr(RA, T1)); emit(&p, mips_nop()); emit(&p, mips_or(S0, V0, R0));
   set_asid(&p, 6);
   emit(&p, mips_jalr(RA, T1)); emit(&p, mips_nop()); emit(&p, mips_or(S1, V0, R0));
   set_asid(&p, 5);
   emit(&p, mips_jalr(RA, T1)); emit(&p, mips_nop()); emit(&p, mips_or(S2, V0, R0));
   set_asid(&p, 7);
   emit(&p, mips_lw(S3, 0, T1));             /* no entry for ASID 7: miss */
   emit_li(&p, T2, 0x00800000u);
   emit(&p, mips_lw(S4, 0, T2));             /* global: hits */
   /* EntryHi 0x00000000_C0000000 via DMTC0: region 0 and VPN2 39:32 zero. */
   emit_li(&p, T0, ((0x7000u >> 12) << 6) | (3u << 3) | 6u | 1u);
   emit(&p, mips_mtc0(T0, 2));
   emit_li(&p, T0, 1u);
   emit(&p, mips_mtc0(T0, 3));
   emit(&p, mips_dmtc0(T4, 10));
   emit_li(&p, T0, 4);
   emit(&p, mips_mtc0(T0, 0));
   emit(&p, mips_tlbwi());
   emit_li(&p, T2, 0xC0000000u);
   emit(&p, mips_lw(S5, 0, T2));             /* region mismatch: miss */
   emit_stop(&p);
   cpu_harness_set_gpr(T4, UINT64_C(0x00000000C0000000));
   cpu_harness_set_gpr(S3, 0xDEAD);
   cpu_harness_set_gpr(S5, 0xDEAD);
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s did not stop\n", cpu_engine_names[e]);
      failures++;
      return;
   }
   check(e, "call under ASID 5", cpu_harness_gpr(S0), 0x55);
   check(e, "call under ASID 6", cpu_harness_gpr(S1), 0x66);
   check(e, "call under ASID 5 again", cpu_harness_gpr(S2), 0x55);
   check(e, "global entry under ASID 7", cpu_harness_gpr(S4), 0xABCD);
   check(e, "misses: ASID 7 non-global and the region-0 kseg3 entry", cpu_harness_gpr(S7), 2);
   check(e, "missed loads leave rt", cpu_harness_gpr(S3) + cpu_harness_gpr(S5), 2 * 0xDEAD);
}

/* The MTC0 itself runs in the mapping it is about to hide. Its lexical
 * successor must execute from ASID 6, or fault precisely if it is absent. */
static void switch_on_trace(enum cpu_engine engine, int replacement)
{
   struct mips_program p = {0}, handler = {0};
   const unsigned va = 0x00400100;
   uint32_t routine[] = {mips_mtc0(T2,10), mips_ori(S1,R0,5), mips_jr(RA), 0};
   cpu_harness_load(0x5100,routine,4);
   routine[1] = mips_ori(S1,R0,6);
   cpu_harness_load(0x6100,routine,4);
   emit(&handler,mips_mfc0(S2,8));
   emit(&handler,mips_mfc0(S3,14));
   emit_stop(&handler);
   cpu_harness_load(0,handler.words,handler.count);
   cpu_harness_load(0x180,handler.words,handler.count);
   if (replacement) write_entry(&p,2,0x00400006,0x6000,0);
   write_entry(&p,1,0x00400005,0x5000,0);
   emit_li(&p,T2,6);
   emit_li(&p,T1,va);
   emit(&p,mips_jalr(RA,T1)); emit(&p,0);
   emit_stop(&p);
   if (!cpu_harness_run(engine,p.words,p.count,CODE)) {
      ++failures;
      return;
   }
   check(engine,"live ASID switch",cpu_harness_gpr(S1),replacement ? 6 : 0);
   check(engine,"live ASID BadVAddr",cpu_harness_gpr(S2),replacement ? 0 : va+4);
   check(engine,"live ASID EPC",cpu_harness_gpr(S3),replacement ? 0 : va+4);
}

/* TLBR loads EntryHi, so it switches the ASID like the MTC0 above. TLBWI can
 * cover the page it runs from with a second entry: undefined on a console,
 * but the engines must agree, and the entry written last wins. */
static void tlb_instruction_on_trace(enum cpu_engine engine, int tlbr)
{
   struct mips_program p = {0};
   const unsigned va = 0x00400100;
   uint32_t routine[] = {tlbr ? 0x42000001u : mips_tlbwi(), mips_ori(S1,R0,5), mips_jr(RA), 0};
   cpu_harness_load(0x5100,routine,4);
   routine[1] = mips_ori(S1,R0,6);
   cpu_harness_load(0x6100,routine,4);
   if (tlbr) write_entry(&p,2,0x00400006,0x6000,0);
   write_entry(&p,1,0x00400005,0x5000,0);
   emit_li(&p,T0,2);
   emit(&p,mips_mtc0(T0,0));
   emit_li(&p,T0,((0x6000u >> 12) << 6) | (3u << 3) | 6u);
   emit(&p,mips_mtc0(T0,2));
   emit_li(&p,T1,va);
   emit(&p,mips_jalr(RA,T1)); emit(&p,0);
   emit(&p,mips_or(S2,S1,R0));
   emit(&p,mips_jalr(RA,T1)); emit(&p,0);    /* and the page stays the new one */
   emit_stop(&p);
   if (!cpu_harness_run(engine,p.words,p.count,CODE)) {
      ++failures;
      return;
   }
   check(engine,tlbr ? "TLBR switches the ASID of its page" : "TLBWI covers its page",cpu_harness_gpr(S2),6);
   check(engine,"second call",cpu_harness_gpr(S1),6);
}

int main(void)
{
   enum cpu_engine e;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
      run(e);
   for (int replacement=0; replacement<=1; ++replacement) {
      switch_on_trace(ENGINE_PURE,replacement);
      switch_on_trace(ENGINE_CACHED,replacement);
      tlb_instruction_on_trace(ENGINE_PURE,replacement);
      tlb_instruction_on_trace(ENGINE_CACHED,replacement);
   }
   return failures ? 1 : 0;
}
