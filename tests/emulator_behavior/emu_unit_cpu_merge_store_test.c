/* SWL/SWR/SDL/SDR take store exceptions even though they merge bytes with
 * memory, and LWL/LWR/LDL/LDR, which read the aligned unit, still report the
 * address they name (Accu64 2210 and 2211, on a console). Check the effective address in CP0, permissions and written bytes
 * through the real dispatch paths of all three engines. */
#include <stdio.h>

#include "support/cpu_harness.h"
#include "r4300/cp0_private.h"

#define CODE UINT32_C(0x1000)
#define PHYS UINT32_C(0x5000)
#define VA UINT32_C(0x12344000)
#define ASID UINT32_C(0x52)
#define OLD_BYTES UINT64_C(0x1020304050607080)
#define SOURCE UINT64_C(0x1122334455667788)

enum mapping { UNMAPPED, INVALID, CLEAN, DIRTY, DIRTY_BESIDE_WIDE };
static const char *const mapping_name[] = { "unmapped", "invalid", "clean", "dirty", "dirty beside a 64-bit entry" };

struct test_case {
   const char *name;
   unsigned opcode, offset;
   uint64_t merged;
};

static const struct test_case cases[] = {
   { "SWL",          0x2a, 1, UINT64_C(0x1055667750607080) },
   { "SWR",          0x2e, 1, UINT64_C(0x7788304050607080) },
   { "SDL",          0x2c, 3, UINT64_C(0x1020301122334455) },
   { "SDR",          0x2d, 4, UINT64_C(0x4455667788607080) },
   { "SWR full word", 0x2e, 3, UINT64_C(0x5566778850607080) },
   { "SDR full word", 0x2d, 7, SOURCE },
};

/* Only their faults are of interest here. */
static const struct test_case loads[] = {
   { "LWL", 0x22, 1, 0 }, { "LWR", 0x26, 1, 0 }, { "LWR full word", 0x26, 3, 0 },
   { "LDL", 0x1a, 3, 0 }, { "LDR", 0x1b, 4, 0 }, { "LDR full word", 0x1b, 7, 0 },
};

static int failures;

static void check(enum cpu_engine engine, const struct test_case *test, enum mapping mapping,
                  const char *what, uint64_t got, uint64_t want)
{
   if (got != want) {
      printf("FAIL %s %s %s %s: %016llx, want %016llx\n",
             cpu_engine_names[engine], test->name, mapping_name[mapping], what,
             (unsigned long long)got, (unsigned long long)want);
      failures++;
   }
}

static void run(enum cpu_engine engine, const struct test_case *test, enum mapping mapping)
{
   const uint32_t initial[] = { (uint32_t)(OLD_BYTES >> 32), (uint32_t)OLD_BYTES };
   struct mips_program p = {0}, refill = {0}, general = {0};
   const uint32_t effective = VA + test->offset;
   const int load = test->opcode < 0x28;
   const int stores = mapping == DIRTY || mapping == DIRTY_BESIDE_WIDE;
   uint32_t epc;
   uint64_t memory;

   emit(&refill, mips_ori(S0, R0, 1));
   emit_stop(&refill);
   emit(&general, mips_ori(S0, R0, 2));
   emit_stop(&general);
   cpu_harness_load(0, refill.words, refill.count);
   cpu_harness_load(0x180, general.words, general.count);
   cpu_harness_load(PHYS, initial, 2);
   cpu_harness_set_gpr(T2, SOURCE);

   emit_li(&p, T0, VA | ASID);
   emit(&p, mips_mtc0(T0, CP0_ENTRYHI_REG));
   if (mapping != UNMAPPED) {
      const uint32_t flags = mapping == INVALID ? 4 : mapping == CLEAN ? 2 : 6;
      emit_li(&p, T0, ((PHYS >> 12) << 6) | flags);
      emit(&p, mips_mtc0(T0, CP0_ENTRYLO0_REG));
      emit(&p, mips_mtc0(R0, CP0_ENTRYLO1_REG));
      emit(&p, mips_mtc0(R0, CP0_PAGEMASK_REG));
      emit(&p, mips_mtc0(R0, CP0_INDEX_REG));
      emit(&p, mips_tlbwi());
   }
   if (mapping == DIRTY_BESIDE_WIDE) {
      /* A clean entry for a 64-bit address with the same low 32 bits does not
       * match the store: the TLB compares the region and all of VPN2. */
      cpu_harness_set_gpr(T3, UINT64_C(0x000000ab12344052));
      emit_li(&p, T0, UINT32_C(0x34000000) | CP0_STATUS_KX);
      emit(&p, mips_mtc0(T0, CP0_STATUS_REG));
      emit(&p, (0x10u << 26) | (5u << 21) | (T3 << 16) | (CP0_ENTRYHI_REG << 11)); /* DMTC0 */
      emit_li(&p, T0, ((PHYS >> 12) << 6) | 2);
      emit(&p, mips_mtc0(T0, CP0_ENTRYLO0_REG));
      emit_li(&p, T0, 1);
      emit(&p, mips_mtc0(T0, CP0_INDEX_REG));
      emit(&p, mips_tlbwi());
   }
   emit_li(&p, T1, VA);
   epc = UINT32_C(0x80000000) | (CODE + 4 * (uint32_t)p.count);
   emit(&p, mips_i(test->opcode, T1, T2, test->offset));
   emit_stop(&p);

   check(engine, test, mapping, "program stopped", cpu_harness_run(engine, p.words, p.count, CODE), 1);
   memory = ((uint64_t)cpu_harness_read_word(PHYS) << 32) | cpu_harness_read_word(PHYS + 4);
   check(engine, test, mapping, "memory", memory, stores ? test->merged : OLD_BYTES);
   check(engine, test, mapping, "exception vector", cpu_harness_gpr(S0),
         stores ? 0 : mapping == UNMAPPED ? 1 : 2);
   if (!stores) {
      check(engine, test, mapping, "Cause.ExcCode", cpu_harness_cp0(CP0_CAUSE_REG) & CP0_CAUSE_EXCCODE_MASK,
            mapping == CLEAN ? CP0_CAUSE_EXCCODE_MOD : load ? CP0_CAUSE_EXCCODE_TLBL : CP0_CAUSE_EXCCODE_TLBS);
      check(engine, test, mapping, "rt", cpu_harness_gpr(T2), SOURCE);
      check(engine, test, mapping, "EPC", cpu_harness_cp0(CP0_EPC_REG), epc);
      check(engine, test, mapping, "BadVAddr", cp0_reg64(g_cp0_regs, g_cp0_regs_hi, CP0_BADVADDR_REG), effective);
      check(engine, test, mapping, "Context", cp0_reg64(g_cp0_regs, g_cp0_regs_hi, CP0_CONTEXT_REG), VA >> 9);
      check(engine, test, mapping, "XContext", cp0_reg64(g_cp0_regs, g_cp0_regs_hi, CP0_XCONTEXT_REG), VA >> 9);
      check(engine, test, mapping, "EntryHi", cp0_reg64(g_cp0_regs, g_cp0_regs_hi, CP0_ENTRYHI_REG), VA | ASID);
   }
}

int main(void)
{
   enum cpu_engine engine;
   enum mapping mapping;
   size_t i;

   for (engine = ENGINE_PURE; engine <= ENGINE_CACHED; ++engine) {
      for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
         for (mapping = UNMAPPED; mapping <= DIRTY_BESIDE_WIDE; ++mapping)
            run(engine, &cases[i], mapping);
      for (i = 0; i < sizeof(loads) / sizeof(loads[0]); ++i)
         for (mapping = UNMAPPED; mapping <= INVALID; ++mapping)
            run(engine, &loads[i], mapping);
   }
   return failures != 0;
}
