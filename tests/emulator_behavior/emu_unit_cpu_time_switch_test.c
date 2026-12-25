/* The CPU time switch (r4300/cpu_time_model.h): how PARALLEL_N64_CPU_TIME is
 * read, that the VR4300 cost model then drives COP0 Count on the pure
 * interpreter and on the block JIT alike, what it tells the function that
 * models the bus, and that its state travels in the optional PRCT savestate
 * chunk while a state made without the switch still loads.
 *
 * That the two engines charge every instruction alike is the fuzzer's
 * subject (emu.unit.cpu_time_fuzz_*); what each parameter stands for and
 * where its number comes from is emu.unit.cpu_timing_model's. */
#include <stdio.h>
#include <string.h>

#include "support/cpu_harness.h"

#include "main/device.h"
#include "main/main.h"
#include "main/savestates.h"
#include "r4300/bjit/bjit.h"
#include "r4300/cp0_private.h"
#include "r4300/cpu_time_model.h"
#include "ri/rdram_bus.h"
#include "r4300/interrupt.h"
#include "ri/rdram_guard.h"

#define CODE 0x00001000u          /* starts an instruction cache line */
#define DATA 0x80100000u          /* kseg0, cached */
#define UNCACHED 0xA0100000u      /* kseg1 alias of the same RDRAM */
#define COP0_COUNT 9
#define COP0_CONFIG 16

static const enum cpu_engine engines[2] = { ENGINE_PURE, ENGINE_BLOCK_JIT };
static int failures;

static void check(int ok, const char *what, const char *detail)
{
   printf("%s %s%s%s\n", ok ? "ok  " : "FAIL", what, detail[0] ? ": " : "", detail);
   failures += !ok;
}

static int configure(const char *setting)
{
   char error[160];
   return cpu_time_configure(setting, error, sizeof(error));
}

/* ---- the setting ---------------------------------------------------------- */
static void test_settings(void)
{
   static const struct
   {
      const char *setting;
      int ok, on;
      enum cpu_time_parameter parameter;
      uint32_t value;
   } cases[] = {
      { NULL, 1, 0, CPU_TIME_P_icache_fill, 48 },
      { "", 1, 0, CPU_TIME_P_icache_fill, 48 },
      { "0", 1, 0, CPU_TIME_P_icache_fill, 48 },
      { "1", 1, 1, CPU_TIME_P_icache_fill, 48 },
      { "nominal", 1, 1, CPU_TIME_P_dcache_fill, 40 },
      { "low", 1, 1, CPU_TIME_P_line_drain, 0 },
      { "high", 1, 1, CPU_TIME_P_writeback_stall, 40 },
      { "div=0", 1, 1, CPU_TIME_P_div, 0 },
      /* Items apply in order, and a table sets every parameter. */
      { "high,icache_fill=50", 1, 1, CPU_TIME_P_icache_fill, 50 },
      { "icache_fill=50,high", 1, 1, CPU_TIME_P_icache_fill, 52 },
      /* A setting that cannot be read turns nothing on and changes no value. */
      { "on", 0, 0, CPU_TIME_P_icache_fill, 48 },
      { "icache_fill", 0, 0, CPU_TIME_P_icache_fill, 48 },
      { "icache_fill=", 0, 0, CPU_TIME_P_icache_fill, 48 },
      { "icache_fill=4x", 0, 0, CPU_TIME_P_icache_fill, 48 },
      { "icache_fill=50,nosuch=1", 0, 0, CPU_TIME_P_icache_fill, 48 },
      { "icache_fill=1000001", 0, 0, CPU_TIME_P_icache_fill, 48 },
   };
   size_t i;

   for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
   {
      char error[160], name[96];
      const int ok = cpu_time_configure(cases[i].setting, error, sizeof(error));

      snprintf(name, sizeof(name), "setting %s%s%s", cases[i].setting ? "\"" : "",
               cases[i].setting ? cases[i].setting : "unset", cases[i].setting ? "\"" : "");
      check(!ok == !cases[i].ok && cpu_time_settings.requested == cases[i].on
            && cpu_time_settings.cost[cases[i].parameter] == cases[i].value
            && (error[0] != '\0') == !cases[i].ok
            /* The chunk comes and goes with the switch. */
            && (savestate_cpu_time_get != NULL) == cases[i].on
            && (savestate_cpu_time_set != NULL) == cases[i].on,
            name, error);
   }
   /* The accurate-timing option asks for the build's values; values the
    * variable names win, and without the option the variable stands alone. */
   check(!strcmp(cpu_time_resolve(NULL, 1), "1") && !strcmp(cpu_time_resolve("0", 1), "1")
         && !strcmp(cpu_time_resolve("high", 1), "high")
         && !cpu_time_resolve(NULL, 0) && !strcmp(cpu_time_resolve("0", 0), "0"), "setting under the option", "");
   {
      /* Two settings with the same values have the same digest; others differ. */
      uint32_t nominal, high;
      configure("1");
      nominal = cpu_time_parameter_digest();
      configure("high");
      high = cpu_time_parameter_digest();
      configure("high,icache_fill=48,dcache_fill=40,writeback_stall=0");
      check(nominal != high && cpu_time_parameter_digest() == nominal, "parameter digest", "");
   }
}

/* ---- Count under the model ------------------------------------------------- */
static uint32_t count_at_start;
static void note_start(void) { count_at_start = cpu_harness_cp0(COP0_COUNT); }

/* Count as MFC0 reads it after one cache line of eight `word`s. */
static int count_after_line(enum cpu_engine engine, const char *setting, uint32_t word, uint32_t *count)
{
   struct mips_program p;
   int i;

   p.count = 0;
   for (i = 0; i < 8; ++i)
      emit(&p, word);
   emit(&p, mips_mfc0(T2, COP0_COUNT));
   emit_stop(&p);
   configure(setting);
   if (!cpu_harness_run(engine, p.words, p.count, CODE))
      return 0;
   *count = (uint32_t)cpu_harness_gpr(T2);
   return 1;
}

static void test_count(void)
{
   /* Eight MULTs in place of eight NOPs on the same cache line: with the
    * flat charge nothing changes, under the model Count gains half of
    * eight times the `mult` parameter. */
   static const struct { const char *setting; uint32_t extra; } cases[] = {
      { NULL, 0 }, { "1", 16 }, { "mult=6", 24 }, { "mult=0", 0 },
   };
   size_t c, e;

   for (e = 0; e < 2; ++e)
      for (c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c)
      {
         char name[96], detail[64];
         uint32_t nops = 0, mults = 0;
         const uint64_t failed_before = bjit_stats.native_failures, run_before = bjit_stats.blocks_run;
         const int ran = count_after_line(engines[e], cases[c].setting, mips_nop(), &nops)
                      && count_after_line(engines[e], cases[c].setting, mips_mult(T0, T1), &mults)
                      /* The block JIT's own host code, not a fallback. */
                      && (engines[e] != ENGINE_BLOCK_JIT || bjit_stats.blocks_run > run_before);

         snprintf(name, sizeof(name), "%s, %s: Count gained by eight MULTs", cpu_engine_names[engines[e]],
                  cases[c].setting ? cases[c].setting : "switch off");
         snprintf(detail, sizeof(detail), "%u, expected %u", (unsigned)(mults - nops), (unsigned)cases[c].extra);
         check(ran && mults - nops == cases[c].extra && bjit_stats.native_failures == failed_before, name, detail);
      }

   /* Count is half the PClock charged, rounded down: nothing is lost
    * between the model and Count, whichever engine reports to it. */
   cpu_harness_set_prepare_hook(note_start);
   for (e = 0; e < 2; ++e)
   {
      char name[96], detail[96];
      uint32_t count = 0;
      const int ran = count_after_line(engines[e], "1", mips_mult(T0, T1), &count);
      uint64_t charged;

      cpu_time_fold();
      charged = cpu_time_totals.pclock + cpu_time_totals.idle_pclock;
      snprintf(name, sizeof(name), "%s: Count is half the PClock charged", cpu_engine_names[engines[e]]);
      snprintf(detail, sizeof(detail), "Count +%u, %llu PClock", (unsigned)(cpu_harness_cp0(COP0_COUNT) - count_at_start),
               (unsigned long long)charged);
      check(ran && charged > 8 * 5 && cpu_harness_cp0(COP0_COUNT) - count_at_start == (uint32_t)(charged >> 1),
            name, detail);
   }
   cpu_harness_set_prepare_hook(NULL);
}

/* ---- the cold boot's RDRAM set-up ------------------------------------------- */
/* Count around the first and the second read of RI_SELECT after power-on. The
 * set-up it stands for is charged once, and only by the model. */
static void test_rdram_setup(void)
{
   static const struct { const char *setting; int modules; } cases[] = { { NULL, 0 }, { "1", 1 } };
   size_t c, e;

   for (e = 0; e < 2; ++e)
      for (c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c)
      {
         struct mips_program p;
         char name[96], detail[96];
         uint32_t first, second, expected;
         int ran;

         p.count = 0;
         emit_li(&p, V1, 0xA4700000u);
         emit(&p, mips_mfc0(T0, COP0_COUNT));
         emit(&p, mips_lw(T3, 0xC, V1));
         emit(&p, mips_mfc0(T1, COP0_COUNT));
         emit(&p, mips_lw(T3, 0xC, V1));
         emit(&p, mips_mfc0(T2, COP0_COUNT));
         emit_stop(&p);
         configure(cases[c].setting);
         ran = cpu_harness_run(engines[e], p.words, p.count, CODE);
         first = (uint32_t)(cpu_harness_gpr(T1) - cpu_harness_gpr(T0));
         second = (uint32_t)(cpu_harness_gpr(T2) - cpu_harness_gpr(T1));
         expected = cases[c].modules
               ? (uint32_t)((4490000 + g_dev.ri.rdram.dram_size / 0x200000 * 1830000) / 2) : 0;
         snprintf(name, sizeof(name), "%s, %s: the first read of RI_SELECT", cpu_engine_names[engines[e]],
                  cases[c].setting ? "model on" : "switch off");
         snprintf(detail, sizeof(detail), "Count +%u, then +%u, set-up %u", (unsigned)first, (unsigned)second,
                  (unsigned)expected);
         check(ran && second < 100 && first - second - expected + 1 <= 2, name, detail);
         if (cases[c].modules)
         {
            snprintf(detail, sizeof(detail), "%llu PClock", (unsigned long long)cpu_time_totals.pclock);
            check(cpu_time_totals.pclock < 100000, "the set-up is charged to no instruction", detail);
         }
      }
   configure(NULL);
}

/* ---- Config.K0 -------------------------------------------------------------- */
/* K0 = 2 makes kseg0 uncached. The block JIT compiles the cached case into
 * its blocks, so one block that runs under both values has to cost what the
 * pure interpreter says each time. The loads sit on the cache line of the MTC0
 * before them: that line is already fetched, so the code goes on as cached code
 * while its data no longer is. */
static void build_k0_program(struct mips_program *p, uint16_t toggle)
{
   size_t loop;

   p->count = 0;
   emit_li(p, V1, DATA);
   emit(p, mips_mfc0(S2, COP0_CONFIG));
   emit(p, mips_ori(S2, S2, 7));
   emit(p, mips_addiu(S2, S2, -4));           /* K0 = 3 */
   emit_li(p, S1, 8);
   while (p->count % 8)
      emit(p, mips_nop());
   loop = p->count;                             /* CODE starts a cache line, so this does */
   emit(p, mips_mfc0(T0, COP0_COUNT));
   emit(p, mips_mtc0(S2, COP0_CONFIG));
   emit(p, mips_lw(T1, 0, V1));
   emit(p, mips_lw(T1, 8, V1));
   emit(p, mips_sw(T1, 4, V1));
   emit(p, mips_mfc0(T1, COP0_COUNT));
   emit(p, mips_nop());
   emit(p, mips_nop());
   emit(p, mips_or(T2, T3, R0));              /* the pass before: cached at the end */
   emit(p, mips_r(T1, T0, T3, 0, 0x23));      /* SUBU: this pass */
   emit(p, mips_i(0x0E, S2, S2, toggle));     /* XORI: K0 = 3, 2, 3, ... with toggle 1 */
   emit(p, mips_addiu(S1, S1, -1));
   emit(p, mips_bne(S1, R0, (int16_t)((int)loop - (int)p->count - 1)));
   emit(p, mips_nop());
   emit_stop(p);
}

static void test_k0(void)
{
   struct mips_program p;
   uint32_t steady, cached[2], uncached[2], count[2];
   unsigned char model[2][CPU_TIME_SAVESTATE_PAYLOAD];
   size_t e;
   int ran;
   char detail[96];

   configure("1");
   build_k0_program(&p, 0);
   ran = cpu_harness_run(ENGINE_PURE, p.words, p.count, CODE);
   steady = (uint32_t)cpu_harness_gpr(T3);
   build_k0_program(&p, 1);
   for (e = 0; e < 2; ++e)
   {
      configure("1");
      ran = cpu_harness_run(engines[e], p.words, p.count, CODE) && ran;
      cached[e] = (uint32_t)cpu_harness_gpr(T2);
      uncached[e] = (uint32_t)cpu_harness_gpr(T3);
      count[e] = cpu_harness_cp0(COP0_COUNT);
      cpu_time_savestate_write(model[e]);
   }
   snprintf(detail, sizeof(detail), "Count +%u, with K0 left at 3 +%u", (unsigned)uncached[0], (unsigned)steady);
   check(ran && uncached[0] > steady + 20, "pure_interpreter: K0 = 2 makes kseg0 loads uncached", detail);
   snprintf(detail, sizeof(detail), "+%u, +%u, Count %u; pure +%u, +%u, Count %u", (unsigned)cached[1],
            (unsigned)uncached[1], (unsigned)count[1], (unsigned)cached[0], (unsigned)uncached[0], (unsigned)count[0]);
   check(ran && cached[0] == cached[1] && uncached[0] == uncached[1] && count[0] == count[1]
         && !memcmp(model[0], model[1], sizeof(model[0])), "both engines cost a K0 change alike", detail);
   configure(NULL);
}

/* ---- a TLB entry's C field -------------------------------------------------- */
/* Two pages, one of data and one of code, stay mapped to the same frames while
 * the entry's C field makes them cached and uncached in turn. The block JIT
 * remembers pages it found cached, for the data and for the code it enters,
 * and both have to go when the entry is written, though the translation is the
 * same as before. */
#define MAPPED_DATA 0x00400000u
#define MAPPED_CODE 0x00401000u      /* CODE's frame, at the same I-cache lines */
#define C_CACHED_TO_UNCACHED 8       /* 3 to 2, in EntryLo */
static void build_c_field_program(struct mips_program *p, uint16_t toggle_data, uint16_t toggle_code)
{
   size_t function, loop, skip;

   p->count = 0;
   skip = p->count;
   emit(p, 0);
   emit(p, mips_nop());
   while (p->count % 8)
      emit(p, mips_nop());
   function = p->count;
   emit(p, mips_addiu(T2, T2, 1));
   emit(p, mips_addiu(T2, T2, 1));
   emit(p, mips_r(31, R0, R0, 0, 8));         /* JR ra */
   emit(p, mips_addiu(T2, T2, 1));
   p->words[skip] = mips_i(4, R0, R0, (uint16_t)(p->count - skip - 1));   /* BEQ: over it */

   emit_li(p, V1, MAPPED_DATA);
   emit_li(p, S5, MAPPED_CODE + 4 * (uint32_t)function);
   emit(p, mips_mtc0(V1, CP0_ENTRYHI_REG));
   emit(p, mips_mtc0(R0, CP0_PAGEMASK_REG));
   emit(p, mips_mtc0(R0, CP0_INDEX_REG));
   emit_li(p, S2, ((DATA & 0x1FFFFFFF) >> 12) << 6 | 0x1F);   /* C = 3, D, V, G */
   emit_li(p, S3, (CODE >> 12) << 6 | 0x1F);
   emit_li(p, S1, 8);
   loop = p->count;
   emit(p, mips_mtc0(S2, CP0_ENTRYLO0_REG));
   emit(p, mips_mtc0(S3, CP0_ENTRYLO1_REG));
   emit(p, mips_nop());
   emit(p, mips_tlbwi());
   emit(p, mips_nop());
   emit(p, mips_nop());
   emit(p, mips_mfc0(T0, COP0_COUNT));
   emit(p, mips_lw(T1, 0, V1));
   emit(p, mips_lw(T1, 8, V1));
   emit(p, mips_sw(T1, 4, V1));
   emit(p, mips_r(S5, R0, 31, 0, 9));         /* JALR */
   emit(p, mips_nop());
   emit(p, mips_mfc0(T1, COP0_COUNT));
   emit(p, mips_r(T1, T0, T3, 0, 0x23));      /* SUBU: this pass */
   emit(p, mips_i(0x0E, S2, S2, toggle_data));
   emit(p, mips_i(0x0E, S3, S3, toggle_code));
   emit(p, mips_addiu(S1, S1, -1));
   emit(p, mips_bne(S1, R0, (int16_t)((int)loop - (int)p->count - 1)));
   emit(p, mips_nop());
   emit_stop(p);
}

static void test_c_field(void)
{
   static const struct { const char *what; uint16_t data, code; } cases[2] = {
      { "data", C_CACHED_TO_UNCACHED, 0 }, { "code", 0, C_CACHED_TO_UNCACHED },
   };
   struct mips_program p;
   uint32_t steady, last[2], count[2];
   unsigned char model[2][CPU_TIME_SAVESTATE_PAYLOAD];
   size_t c, e;
   int ran;
   char name[96], detail[96];

   configure("1");
   build_c_field_program(&p, 0, 0);
   ran = cpu_harness_run(ENGINE_PURE, p.words, p.count, CODE) && (uint32_t)cpu_harness_gpr(T2) == 8 * 3;
   steady = (uint32_t)cpu_harness_gpr(T3);
   for (c = 0; c < 2; ++c)
   {
      build_c_field_program(&p, cases[c].data, cases[c].code);
      for (e = 0; e < 2; ++e)
      {
         configure("1");
         ran = cpu_harness_run(engines[e], p.words, p.count, CODE) && ran;
         last[e] = (uint32_t)cpu_harness_gpr(T3);   /* the eighth pass: uncached */
         count[e] = cpu_harness_cp0(COP0_COUNT);
         cpu_time_savestate_write(model[e]);
      }
      snprintf(name, sizeof(name), "pure_interpreter: C = 2 makes a mapped page's %s uncached", cases[c].what);
      snprintf(detail, sizeof(detail), "Count +%u, with C left at 3 +%u", (unsigned)last[0], (unsigned)steady);
      check(ran && last[0] > steady + 20, name, detail);
      snprintf(name, sizeof(name), "both engines cost a C field change alike (%s)", cases[c].what);
      snprintf(detail, sizeof(detail), "+%u, Count %u; pure +%u, Count %u", (unsigned)last[1], (unsigned)count[1],
               (unsigned)last[0], (unsigned)count[0]);
      check(ran && last[0] == last[1] && count[0] == count[1] && !memcmp(model[0], model[1], sizeof(model[0])),
            name, detail);
   }
   configure(NULL);
}

/* ---- the bus ---------------------------------------------------------------- */
struct bus_call { enum cpu_bus_access kind; uint32_t paddr, bytes; uint64_t at; };
static struct bus_call calls[256];
static size_t call_count;

/* Each call gets another answer, so that a time that misses one shows. */
static uint32_t bus_answer(size_t index) { return 5 + 3 * (uint32_t)index; }
static uint32_t bus_logged(enum cpu_bus_access kind, uint32_t paddr, uint32_t bytes, uint32_t ahead)
{
   if (call_count == sizeof(calls) / sizeof(calls[0]))
      return 0;
   calls[call_count].kind = kind;
   calls[call_count].paddr = paddr;
   calls[call_count].bytes = bytes;
   calls[call_count].at = (uint64_t)master_clock_now() / 2 + ahead;   /* PClock */
   return bus_answer(call_count++);
}

#define BUS_LINE (CODE + 0x40)       /* the instruction line that makes the accesses below */
#define BUS_UNCACHED_CODE (CODE + 0x80)

static void build_bus_program(struct mips_program *p)
{
   p->count = 0;
   emit_li(p, V1, DATA);
   emit_li(p, S0, UNCACHED);
   emit_li(p, S1, 0xA0000000u + BUS_UNCACHED_CODE);
   while (p->count < (BUS_LINE - CODE) / 4)
      emit(p, mips_nop());
   emit(p, mips_sw(R0, 0, V1));                 /* a miss that leaves its line dirty */
   emit(p, mips_lw(T1, 0x2004, V1));            /* one that replaces that line */
   emit(p, mips_lw(T0, 0x14, S0));
   emit(p, mips_sb(R0, 0x19, S0));
   emit(p, mips_sd(R0, 0x20, S0));
   emit(p, mips_i(37, S0, T0, 0x2A));           /* LHU */
   emit(p, mips_lw(T1, 0x2008, V1));            /* a hit */
   emit(p, mips_nop());
   emit(p, mips_i(34, S0, T0, 0x31));           /* LWL */
   emit(p, mips_mfc0(T2, COP0_CONFIG));
   emit(p, mips_i(0, S1, 0, 8));                /* JR */
   while (p->count < (BUS_UNCACHED_CODE - CODE) / 4)
      emit(p, mips_nop());
   emit(p, mips_nop());
   emit_stop(p);
}

static void test_bus(void)
{
   const uint32_t data = DATA & 0x1FFFFFFF;
   /* In program order. `gap`: PClock from when the access before it is off
    * the bus, that is its start, its cost in an open page and its answer. An
    * access that found the buffer busy starts right there; one instruction
    * lies between a read that has stalled and the access after it. */
   const struct { enum cpu_bus_access kind; uint32_t paddr, bytes, cost; int gap; } expected[] = {
      { CPU_BUS_ICACHE_FILL, BUS_LINE, 32, 44, -1 },
      { CPU_BUS_DCACHE_FILL, data, 16, 34, 1 },
      { CPU_BUS_DCACHE_FILL, data + 0x2000, 16, 34, 2 },   /* the store kept the cache busy a cycle */
      { CPU_BUS_LINE_WRITE, data, 16, 27, 0 },
      { CPU_BUS_READ, data + 0x14, 4, 31, 0 },
      { CPU_BUS_WRITE, data + 0x19, 1, 15, 1 },
      { CPU_BUS_WRITE, data + 0x20, 8, 15, 0 },
      { CPU_BUS_READ, data + 0x2A, 2, 31, 0 },
      { CPU_BUS_ICACHE_FILL, BUS_LINE + 0x20, 32, 44, 2 },   /* the hit and the NOP */
      { CPU_BUS_READ, data + 0x30, 4, 31, 1 },
      { CPU_BUS_READ, BUS_UNCACHED_CODE, 4, 31, 3 },
      { CPU_BUS_READ, BUS_UNCACHED_CODE + 4, 4, 31, 1 },
   };
   const size_t count = sizeof(expected) / sizeof(expected[0]);
   struct mips_program p;
   uint32_t without[2];
   size_t e, i, first;

   build_bus_program(&p);
   for (e = 0; e < 2; ++e)
   {
      const char *const engine = cpu_engine_names[engines[e]];
      char name[96], detail[160] = "";
      uint64_t waited = 0;
      int ran, ok;

      configure("1");
      ran = cpu_harness_run(engines[e], p.words, p.count, CODE);
      without[e] = cpu_harness_cp0(COP0_COUNT);

      configure("1");
      call_count = 0;
      cpu_time_bus_wait = bus_logged;
      ran = cpu_harness_run(engines[e], p.words, p.count, CODE) && ran;
      cpu_time_bus_wait = NULL;

      for (first = 0; first < call_count && calls[first].paddr != BUS_LINE; ++first)
         ;
      ok = ran && first + count <= call_count;
      for (i = 0; ok && i < count; ++i)
      {
         const struct bus_call *const c = &calls[first + i], *const before = c - 1;

         ok = c->kind == expected[i].kind && c->paddr == expected[i].paddr && c->bytes == expected[i].bytes;
         if (ok && i)
            ok = c->at == before->at + expected[i - 1].cost + bus_answer(first + i - 1) + (uint64_t)expected[i].gap;
         if (!ok)
            snprintf(detail, sizeof(detail), "access %u: kind %d, %08x, %u bytes, %d PClock after the last was done",
                     (unsigned)i, (int)c->kind, (unsigned)c->paddr, (unsigned)c->bytes,
                     i ? (int)(c->at - before->at - expected[i - 1].cost - bus_answer(first + i - 1)) : 0);
      }
      snprintf(name, sizeof(name), "%s: every RDRAM access is reported once, with its place and time", engine);
      check(ok, name, detail);
      for (i = 0; i < call_count; ++i)
         waited += bus_answer(i);
      snprintf(name, sizeof(name), "%s: the totals of the bus", engine);
      check(cpu_time_totals.bus_accesses == call_count && cpu_time_totals.bus_wait == waited
            && cpu_time_totals.bus_ahead > 0, name, "");

      configure("1");
      ran = cpu_harness_run(engines[e], p.words, p.count, CODE);
      snprintf(name, sizeof(name), "%s: without the function the bus costs what it did", engine);
      check(ran && cpu_harness_cp0(COP0_COUNT) == without[e] && !cpu_time_totals.bus_accesses, name, "");
   }
   check(without[0] == without[1], "both engines cost the bus program alike", "");
   configure(NULL);
}

/* ---- beside a mark of the RDRAM guard ------------------------------------- */
/* A mark in the bank changes how the block JIT reaches the memory beside it
 * (ri/rdram_guard.h), never what the access costs. */
static int marking;
static void guard_nothing(void) {}
static int guard_not_reached(uint64_t timeline) { (void)timeline; return 0; }
static void guard_no_wait(uint64_t timeline) { (void)timeline; }
static const struct rdram_guard_renderer guard_renderer = { guard_nothing, guard_not_reached, guard_no_wait };
static void mark_hook(void) { if (marking) rdram_guard_mark_output(DATA & 0x7FFFFF, 8); }

static void build_beside_program(struct mips_program *p, uint32_t segment)
{
   const uint32_t page = segment | ((DATA & 0x7FFFFF) + 0x2000);
   size_t loop;

   p->count = 0;
   if (segment < 0x80000000u)
   {
      emit(p, mips_mtc0(R0, 5));                                      /* PageMask */
      emit_li(p, T0, (((page & 0x7FFFFF) >> 12) << 6) | (3 << 3) | 7);   /* cached, D, V, G */
      emit(p, mips_mtc0(T0, 2));                                      /* EntryLo0 */
      emit_li(p, T0, 1);
      emit(p, mips_mtc0(T0, 3));                                      /* EntryLo1 */
      emit(p, mips_mtc0(T0, 0));                                      /* Index */
      emit_li(p, T0, page);
      emit(p, mips_mtc0(T0, 10));                                     /* EntryHi */
      emit(p, mips_tlbwi());
   }
   emit(p, mips_lui(K1, CPU_HARNESS_HOOK >> 16));
   emit(p, mips_sw(R0, 0, K1));
   emit_li(p, V1, page);
   emit_li(p, S1, 32);
   loop = p->count;
   emit(p, mips_sw(S1, 0, V1));
   emit(p, mips_lw(T1, 0, V1));
   emit(p, mips_sd(T1, 0x18, V1));
   emit(p, mips_ld(T2, 0x18, V1));
   emit(p, mips_swl(T2, 0x21, V1));
   emit(p, mips_lwr(T2, 0x22, V1));
   emit(p, mips_addiu(V1, V1, 0x18));        /* new lines and old ones */
   emit(p, mips_addiu(S1, S1, -1));
   emit(p, mips_bne(S1, R0, (int16_t)((int)loop - (int)p->count - 1)));
   emit(p, mips_nop());
   emit_stop(p);
}

static void test_beside_mark(void)
{
   static const struct { const char *name; uint32_t segment; } cases[] = {
      { "kseg0", 0x80000000u }, { "kseg1", 0xA0000000u }, { "mapped", 0x20000000u },
   };
   size_t c, i;

   rdram_guard_set_enabled(1);
   rdram_guard_set_renderer(&guard_renderer);
   cpu_harness_set_hook(mark_hook);
   for (c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c)
   {
      uint32_t count[4];
      unsigned char model[4][CPU_TIME_SAVESTATE_PAYLOAD];
      uint64_t checks[4];
      char name[96], detail[128];
      int ok = 1;

      for (i = 0; i < 4; ++i)
      {
         struct rdram_guard_stats before, after;
         struct mips_program p;

         marking = i >= 2;
         configure("1");
         build_beside_program(&p, cases[c].segment);
         rdram_guard_get_stats(&before);
         ok = cpu_harness_run(engines[i & 1], p.words, p.count, CODE) && ok;
         rdram_guard_get_stats(&after);
         checks[i] = after.cpu_checks - before.cpu_checks;
         count[i] = cpu_harness_cp0(COP0_COUNT);
         cpu_time_savestate_write(model[i]);
         rdram_guard_retire();
         ok = ok && count[i] == count[0] && !memcmp(model[i], model[0], sizeof(model[0]));
      }
      /* The interpreter's checks show that the mark was there, the block
       * JIT's that its accesses stayed inline. */
      ok = ok && checks[2] >= 32 && checks[3] == 0;
      snprintf(name, sizeof(name), "%s: accesses beside a mark cost the same on both engines", cases[c].name);
      snprintf(detail, sizeof(detail), "Count %u %u, marked %u %u, checks %u %u", (unsigned)count[0], (unsigned)count[1],
               (unsigned)count[2], (unsigned)count[3], (unsigned)checks[2], (unsigned)checks[3]);
      check(ok, name, detail);
   }
   cpu_harness_set_hook(NULL);
   rdram_guard_set_enabled(0);
   configure(NULL);
}

/* ---- the PRCT chunk --------------------------------------------------------- */
enum resume { NONE, SAVE, LOAD };
static enum resume mode;
static unsigned char saved[24u << 20], other[24u << 20];
static const unsigned char *load_from;
static size_t saved_size, load_size;
static int hook_failures;

static void resume_hook(void)
{
   if (mode == SAVE)
   {
      saved_size = savestates_get_m64p_size();
      if (saved_size > sizeof(saved) || !savestates_save_m64p(saved, sizeof(saved)))
         hook_failures++;
   }
   else if (mode == LOAD && !savestates_load_m64p(load_from, load_size))
      hook_failures++;
}

/* A program whose second half costs what the first half left in the model:
 * two dirty data cache lines, a clean one, and two uncached stores still in
 * the write buffer where the hook saves. With s6 set it goes straight to the
 * hook, with none of that, where a loaded state has to supply it. */
static void build_resume_program(struct mips_program *p)
{
   size_t branch;

   p->count = 0;
   branch = emit(p, 0);
   emit(p, mips_nop());
   emit_li(p, V1, DATA);
   emit_li(p, S0, UNCACHED);
   emit(p, mips_sw(R0, 0, V1));
   emit(p, mips_sw(R0, 0x40, V1));
   emit(p, mips_lw(T0, 0x80, V1));
   emit(p, mips_sb(R0, 0, S0));
   p->words[branch] = mips_bne(S6, R0, (int16_t)(p->count - branch - 1));
   emit_li(p, K0, CPU_HARNESS_HOOK);
   emit(p, mips_sw(R0, 0, K0));          /* the save or load point; an uncached store itself */
   emit(p, mips_lw(T0, 0, V1));          /* in the cache, if the state came along */
   emit(p, mips_lw(T1, 0x2000, V1));     /* evicts that dirty line behind the buffered stores */
   emit(p, mips_lw(T3, 0x80, V1));
   emit(p, mips_lw(T4, 0, S0));          /* an uncached read waits for the write-back */
   emit(p, mips_mult(T0, T1));
   emit(p, mips_mfc0(T2, COP0_COUNT));
   emit_stop(p);
}

struct outcome
{
   int stopped;
   uint32_t count;
   unsigned char model[CPU_TIME_SAVESTATE_PAYLOAD];
};

static struct outcome run_resume(enum cpu_engine engine, const struct mips_program *p, enum resume how,
                                 const unsigned char *state, size_t size)
{
   struct outcome o;

   memset(&o, 0, sizeof(o));
   mode = how;
   load_from = state;
   load_size = size;
   if (how == LOAD)
      cpu_harness_set_gpr(S6, 1);
   o.stopped = cpu_harness_run(engine, p->words, p->count, CODE);
   o.count = (uint32_t)cpu_harness_gpr(T2);
   if (cpu_time_settings.requested)
      cpu_time_savestate_write(o.model);
   return o;
}

static int same(const struct outcome *a, const struct outcome *b)
{
   return a->stopped && b->stopped && a->count == b->count && !memcmp(a->model, b->model, sizeof(a->model));
}

static void test_savestate(void)
{
   struct mips_program p;
   struct outcome first[2];
   size_t e, size_off, size_on;

   build_resume_program(&p);
   cpu_harness_set_hook(resume_hook);

   configure(NULL);
   size_off = savestates_get_m64p_size();
   configure("1");
   size_on = savestates_get_m64p_size();
   check(size_on == size_off + 12 + CPU_TIME_SAVESTATE_PAYLOAD + 12 + RDRAM_BUS_SAVE_SIZE,
         "the switch adds a PRCT and a PRRB chunk to a state", "");

   for (e = 0; e < 2; ++e)
   {
      const char *const engine = cpu_engine_names[engines[e]];
      struct outcome plain, saving, loaded, bare, far, across;
      size_t at, i;
      char name[96], detail[96];

      configure("1");
      plain = run_resume(engines[e], &p, NONE, NULL, 0);
      saving = run_resume(engines[e], &p, SAVE, NULL, 0);
      loaded = run_resume(engines[e], &p, LOAD, saved, saved_size);
      first[e] = plain;

      snprintf(name, sizeof(name), "%s: saving changes nothing", engine);
      snprintf(detail, sizeof(detail), "Count %u, then %u", (unsigned)plain.count, (unsigned)saving.count);
      check(same(&plain, &saving), name, detail);
      snprintf(name, sizeof(name), "%s: a loaded state continues as the saving run did", engine);
      snprintf(detail, sizeof(detail), "Count %u, saving run %u", (unsigned)loaded.count, (unsigned)saving.count);
      check(same(&saving, &loaded), name, detail);

      /* The same state with its PRCT chunk renamed is a state from before
       * the chunk: it loads, the model starts cold, and the rest of the
       * program then takes another number of cycles, which is what makes
       * the check above mean something. */
      memcpy(other, saved, saved_size);
      for (at = saved_size - 4; at > 0 && memcmp(other + at, "PRCT", 4); --at)
         ;
      other[at + 3] = 'X';
      bare = run_resume(engines[e], &p, LOAD, other, saved_size);
      snprintf(name, sizeof(name), "%s: a state without the chunk loads and starts the model cold", engine);
      snprintf(detail, sizeof(detail), "Count %u, with the chunk %u", (unsigned)bare.count, (unsigned)loaded.count);
      check(at > 0 && bare.stopped && bare.count != loaded.count, name, detail);

      /* A damaged state's times are taken for no more than a console could
       * need: a Count that jumps by 2^31 or more leaves no event due, and no
       * field ends for as long as it takes to come round. */
      memcpy(other, saved, saved_size);
      other[at + 12 + 31] = 4;                       /* the writes that are waiting */
      for (i = 0; i < 4; ++i)
         memcpy(other + at + 12 + 32 + 8 * i, "\xff\xff\xff\x7f\x01\0\0", 8);   /* 0x17fffffff PClock */
      far = run_resume(engines[e], &p, LOAD, other, saved_size);
      snprintf(name, sizeof(name), "%s: a buffered write that ends in a minute ends soon", engine);
      snprintf(detail, sizeof(detail), "Count %u, undamaged %u", (unsigned)far.count, (unsigned)loaded.count);
      check(far.stopped && far.count - loaded.count < 100000, name, detail);

      /* Across the switch, both ways: a state made with it loads without
       * it, and a state made without it loads with it. */
      configure(NULL);
      across = run_resume(engines[e], &p, LOAD, saved, saved_size);
      snprintf(name, sizeof(name), "%s: a state with the chunk loads with the switch off", engine);
      check(across.stopped, name, "");
      run_resume(engines[e], &p, SAVE, NULL, 0);
      snprintf(name, sizeof(name), "%s: with the switch off a state has no PRCT chunk", engine);
      for (at = saved_size - 4; at > 0 && memcmp(saved + at, "PRCT", 4); --at)
         ;
      check(saved_size == size_off && at == 0, name, "");
      configure("1");
      across = run_resume(engines[e], &p, LOAD, saved, saved_size);
      snprintf(name, sizeof(name), "%s: a state made with the switch off loads with it on", engine);
      check(across.stopped, name, "");
   }
   check(same(&first[0], &first[1]), "both engines end with the same Count and model state", "");
   check(hook_failures == 0, "every savestate call succeeded", "");
   cpu_harness_set_hook(NULL);
   configure(NULL);
}

int main(void)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   test_settings();
   test_count();
   test_rdram_setup();
   test_k0();
   test_c_field();
   test_bus();
   test_beside_mark();
   test_savestate();
   return failures ? 1 : 0;
}
