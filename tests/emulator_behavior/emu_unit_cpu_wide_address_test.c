/* Data accesses at 64-bit addresses. With Status.KX set, an address that is no
 * sign-extended 32-bit one is looked up whole: the TLB compares its region and
 * all 27 bits of VPN2, a miss goes to the XTLB vector at 0x80, and an address
 * in no segment raises an address error (VR4300 User's Manual, "Memory
 * Management System"; n64-systemtest tlb64).
 *
 * With 32-bit addresses such an address still reaches the TLB when bit 31 is
 * clear: kernel mode looks all of it up, user mode its low half only (Accu64
 * 2244 and 2245, on a console). With bit 31 set it is an address error
 * (n64-systemtest "LW with address not sign extended"). */
#include <stdio.h>

#include "support/cpu_harness.h"

#include "r4300/cp0.h"

#define STATUS   UINT32_C(0x34000000)
#define PAGE     UINT32_C(0x00100000)
#define WIDE     UINT64_C(0x0000001234400000)
#define VALID_DIRTY_GLOBAL 7

static int failures;

static void check(enum cpu_engine engine, const char *what, uint64_t got, uint64_t want)
{
   if (got != want) {
      printf("FAIL %s %s: %016llx, want %016llx\n", cpu_engine_names[engine], what,
             (unsigned long long)got, (unsigned long long)want);
      failures++;
   }
}

static uint32_t dmtc0(unsigned rt, unsigned rd) { return (0x10u << 26) | (5u << 21) | (rt << 16) | (rd << 11); }
static uint32_t dmfc0(unsigned rt, unsigned rd) { return (0x10u << 26) | (1u << 21) | (rt << 16) | (rd << 11); }

/* Runs `access` with T0 = `vaddr` and one global entry for WIDE's page. An
 * exception leaves its vector's number in S1 and its Cause and BadVAddr in S2
 * and S3; without one LLAddr is in S4. */
static void run_in(enum cpu_engine engine, uint32_t status, uint64_t vaddr, uint32_t access)
{
   static const uint16_t vectors[] = { 0x000, 0x080, 0x180 };
   const uint32_t data[] = { 0x11223344, 0x55667788 };
   struct mips_program p = {0};
   unsigned i;

   for (i = 0; i < 3; ++i)
   {
      struct mips_program h = {0};
      emit(&h, mips_addiu(S1, R0, (int16_t)(i + 1)));
      emit(&h, mips_mfc0(S2, CP0_CAUSE_REG));
      emit(&h, dmfc0(S3, CP0_BADVADDR_REG));
      emit_stop(&h);
      cpu_harness_load(vectors[i], h.words, h.count);
   }
   cpu_harness_load(PAGE, data, 2);
   cpu_harness_set_gpr(T0, vaddr);
   cpu_harness_set_gpr(T1, WIDE);

   emit(&p, dmtc0(T1, CP0_ENTRYHI_REG));
   emit_li(&p, T2, ((PAGE >> 12) << 6) | VALID_DIRTY_GLOBAL);
   emit(&p, mips_mtc0(T2, CP0_ENTRYLO0_REG));
   emit_li(&p, T2, (((PAGE + 0x1000) >> 12) << 6) | VALID_DIRTY_GLOBAL);
   emit(&p, mips_mtc0(T2, CP0_ENTRYLO1_REG));
   emit(&p, mips_mtc0(R0, CP0_PAGEMASK_REG));
   emit(&p, mips_mtc0(R0, CP0_INDEX_REG));
   emit(&p, mips_tlbwi());
   emit_li(&p, T3, status);
   emit(&p, mips_mtc0(T3, CP0_STATUS_REG));
   emit(&p, mips_nop());
   emit(&p, mips_nop());
   emit(&p, access);
   emit(&p, mips_mfc0(S4, CP0_LLADDR_REG));
   emit_stop(&p);
   check(engine, "program stopped", cpu_harness_run(engine, p.words, p.count, 0x1000), 1);
}

static void run(enum cpu_engine engine, uint64_t vaddr, uint32_t access)
{
   run_in(engine, STATUS | CP0_STATUS_KX, vaddr, access);
}

static void faulted(enum cpu_engine engine, const char *what, unsigned vector, unsigned code, uint64_t badvaddr)
{
   check(engine, what, cpu_harness_gpr(S1), vector);
   check(engine, what, (cpu_harness_gpr(S2) >> 2) & 31, code);
   check(engine, what, cpu_harness_gpr(S3), badvaddr);
}

static void faults(enum cpu_engine engine, const char *what, uint64_t vaddr, uint32_t access,
                   unsigned vector, unsigned code)
{
   run(engine, vaddr, access);
   faulted(engine, what, vector, code, vaddr);
}

/* A subroutine fetched through the entry, by the low 32 bits, which are all PC
 * has here. The cached interpreter translates again for each word it decodes;
 * that must not count as a load from the 32-bit address, which has no entry.
 * The slot of the call is the MFC0 behind it. */
static void call_through_wide_entry(enum cpu_engine engine)
{
   const uint32_t code[] = { mips_ori(S0, S0, 1), mips_ori(S0, S0, 2), mips_jr(RA), mips_ori(S0, S0, 4) };
   cpu_harness_load(PAGE + 0x20, code, 4);
   run(engine, WIDE + 0x20, mips_jalr(RA, T0));
   check(engine, "code through a 64-bit entry", cpu_harness_gpr(S0), 7);
   check(engine, "code through a 64-bit entry, exception", cpu_harness_gpr(S1), 0);
}

/* One load at a 32-bit address, run in a loop while an entry for a 64-bit
 * address with the same low 32 bits is written and replaced: the load reads its
 * own page every time. The block JIT has compiled it by the time the entry
 * comes, and the entry is the later one, whose page the lookup tables hold. */
static void wide_entry_comes_and_goes(enum cpu_engine engine)
{
   enum { TABLE = 0x00200000, OWN = 0x00100000, OTHER = 0x00108000, ROW = 16 };
   static const struct { uint32_t hi_upper, hi_lower, lo, index; } rows[] = {
      { UINT32_C(0xFFFFFFFF), UINT32_C(0xC0EA0000), ((OWN >> 12) << 6) | VALID_DIRTY_GLOBAL, 1 },
      { UINT32_C(0xFFFFFFFF), UINT32_C(0xC0EA0000), ((OWN >> 12) << 6) | VALID_DIRTY_GLOBAL, 1 },
      { UINT32_C(0xC00000AB), UINT32_C(0xC0EA0000), ((OTHER >> 12) << 6) | VALID_DIRTY_GLOBAL, 2 },
      { UINT32_C(0xFFFFFFFF), UINT32_C(0xC0F00000), 1, 2 },   /* invalid */
   };
   static const char *const what[] = { "own entry", "own entry again", "64-bit entry added", "64-bit entry replaced" };
   const uint32_t own = 0xAAAA, other = 0xBBBB;
   const unsigned count = sizeof(rows) / sizeof(rows[0]);
   struct mips_program p = {0};
   unsigned i;
   int loop;

   cpu_harness_load(TABLE, (const uint32_t *)rows, sizeof(rows) / 4);
   cpu_harness_load(OWN, &own, 1);
   cpu_harness_load(OTHER, &other, 1);
   cpu_harness_set_gpr(T0, UINT64_C(0xFFFFFFFFC0EA0000));
   emit_li(&p, T3, STATUS | CP0_STATUS_KX);
   emit(&p, mips_mtc0(T3, CP0_STATUS_REG));
   emit(&p, mips_mtc0(R0, CP0_PAGEMASK_REG));
   emit_li(&p, S0, UINT32_C(0x80000000) | TABLE);
   emit_li(&p, S1, UINT32_C(0x80000000) | (TABLE + count * ROW));
   loop = (int)p.count;
   emit(&p, mips_ld(T1, 0, S0));
   emit(&p, dmtc0(T1, CP0_ENTRYHI_REG));
   emit(&p, mips_lw(T1, 8, S0));
   emit(&p, mips_mtc0(T1, CP0_ENTRYLO0_REG));
   emit(&p, mips_mtc0(T1, CP0_ENTRYLO1_REG));
   emit(&p, mips_lw(T1, 12, S0));
   emit(&p, mips_mtc0(T1, CP0_INDEX_REG));
   emit(&p, mips_nop());
   emit(&p, mips_tlbwi());
   emit(&p, mips_nop());
   emit(&p, mips_nop());
   emit(&p, mips_lw(T2, 0, T0));
   emit(&p, mips_sw(T2, 0, S0));   /* over the row's EntryHi */
   emit(&p, mips_addiu(S0, S0, ROW));
   emit(&p, mips_bne(S0, S1, (int16_t)(loop - (int)p.count - 1)));
   emit(&p, mips_nop());
   emit_stop(&p);
   check(engine, "loop stopped", cpu_harness_run(engine, p.words, p.count, 0x1000), 1);
   for (i = 0; i < count; ++i)
      check(engine, what[i], cpu_harness_read_word(TABLE + i * ROW), own);
}

int main(void)
{
   enum { REFILL = 1, XTLB = 2, GENERAL = 3, TLBL = 2, TLBS = 3, ADEL = 4 };
   enum cpu_engine e;

   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
   {
      run(e, WIDE, mips_lw(S0, 4, T0));
      check(e, "LW through a 64-bit entry", cpu_harness_gpr(S0), 0x55667788);
      check(e, "LW through a 64-bit entry, exception", cpu_harness_gpr(S1), 0);

      run(e, WIDE, mips_sw(T0, 0, T0));
      check(e, "SW through a 64-bit entry", cpu_harness_read_word(PAGE), (uint32_t)WIDE);

      faults(e, "same low 32 bits, no entry", WIDE & 0xFFFFFFFF, mips_lw(S0, 0, T0), XTLB, TLBL);
      faults(e, "another region", WIDE | UINT64_C(0x4000000000000000), mips_lw(S0, 0, T0), XTLB, TLBL);
      faults(e, "store without an entry", WIDE + 0x10000000, mips_sw(S0, 0, T0), XTLB, TLBS);
      faults(e, "past the 40 bits of a region", UINT64_C(0x0000010000000000), mips_lw(S0, 0, T0), GENERAL, ADEL);

      run(e, UINT64_C(0x900000007FFFFFF8), mips_i(0x30, T0, S0, 0));
      check(e, "LLAddr of LL in xkphys", cpu_harness_gpr(S4), 0x7FFFFFF);
      run(e, WIDE, mips_i(0x34, T0, S0, 0));
      check(e, "LLAddr of LLD through a 64-bit entry", cpu_harness_gpr(S4), PAGE >> 4);

      run_in(e, STATUS, WIDE, mips_lw(S0, 4, T0));
      check(e, "32-bit kernel, LW through the entry", cpu_harness_gpr(S0), 0x55667788);
      check(e, "32-bit kernel, LW through the entry, exception", cpu_harness_gpr(S1), 0);
      run_in(e, STATUS, WIDE + 0x10000000, mips_lw(S0, 0, T0));
      faulted(e, "32-bit kernel, no entry", REFILL, TLBL, WIDE + 0x10000000);
      run_in(e, STATUS, UINT64_C(0x80100000), mips_lw(S0, 0, T0));
      faulted(e, "32-bit kernel, bit 31 set", GENERAL, ADEL, UINT64_C(0x80100000));
      /* The program stays in kseg0; the core does not refuse that to user mode. */
      run_in(e, STATUS | CP0_STATUS_MODE_U, WIDE | UINT64_C(0xF000010000000000), mips_lw(S0, 0, T0));
      faulted(e, "32-bit user, the entry is not the low half's", REFILL, TLBL, UINT64_C(0x3000010034400000));

      call_through_wide_entry(e);
      wide_entry_comes_and_goes(e);
   }
   if (!failures)
      printf("ok data accesses at 64-bit addresses\n");
   return failures != 0;
}
