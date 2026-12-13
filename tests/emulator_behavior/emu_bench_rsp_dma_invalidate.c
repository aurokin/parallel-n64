/* Times SP DMA to RDRAM started by RSP microcode, with and without the code
 * invalidation its BeforeDramWrite hook now makes (rsp_before_dram_write
 * against the RDRAM guard alone). Not a test and not a game: it bounds what
 * the reports add per DMA row, on each CPU engine, after the CPU has decoded
 * code on many pages.
 *
 * The RSP task writes `rows` rows of 0x140 bytes (an audio buffer's size)
 * from DMEM to RDRAM, each 0x40 bytes into its own page; the CPU starts it
 * `tasks` times and waits for each. In "data" mode those pages hold no code.
 * In "mixed" mode each also starts with a routine, which the CPU calls after
 * every task: the worst case, where every row drops decoded code that then
 * runs again (the cached interpreter decodes whole pages, so a row anywhere
 * on the page drops it; the block JIT drops only overlapping blocks).
 *
 *   emu_bench_rsp_dma_invalidate [tasks] [rows] [data|mixed]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "support/cpu_harness.h"
#include "main/device.h"
#include "main/main.h"
#include "plugin/plugin.h"
#include "ri/rdram_guard.h"
#include "rsp/rsp_core.h"

#define CODE     0x00001000u
#define BUFFER   0x00100000u   /* the rows' destination */
#define ROW      0x140u
#define CODE_PAGES 64u         /* pages of decoded code besides the buffer's */

extern RSP_INFO rsp_info;   /* plugin.c */

static enum rsp_plugin_type rsp_under_test;
static int report;

static void connect_rsp(void)
{
   plugin_connect_all(rsp_under_test);
   rsp_info.RDRAM = (unsigned char *)g_dev.ri.rdram.dram;
   if (!report)
      rsp_info.BeforeDramWrite = rdram_guard_before_dma;
   rsp.initiateRSP(rsp_info, NULL);
}

static uint32_t rsp_i(unsigned op, unsigned rs, unsigned rt, uint16_t imm) { return (op << 26) | (rs << 21) | (rt << 16) | imm; }
static uint32_t rsp_mtc0(unsigned rt, unsigned rd) { return 0x40800000u | (rt << 16) | (rd << 11); }

static double now(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static struct mips_program p;

static void build(unsigned tasks, unsigned rows, int mixed)
{
   const uint32_t task[] = {
      rsp_i(0x0D, 0, 5, (uint16_t)rows),      /* ori $5, rows */
      rsp_i(0x0F, 0, 2, BUFFER >> 16),        /* lui $2, BUFFER */
      rsp_i(0x0D, 2, 2, 0x40),                /* ori $2, 0x40 */
      rsp_mtc0(0, 0),                         /* loop: SP_MEM_ADDR = 0 */
      rsp_mtc0(2, 1),                         /* SP_DRAM_ADDR */
      rsp_i(0x0D, 0, 3, ROW - 1),
      rsp_mtc0(3, 3),                         /* SP_WR_LEN */
      rsp_i(0x09, 2, 2, 0x1000),              /* addiu $2, page */
      rsp_i(0x09, 5, 5, 0xFFFF),              /* addiu $5, -1 */
      rsp_i(0x05, 5, 0, 0xFFF9),              /* bne $5, $0, loop */
      0,
      0x0000000Du, 0 };                       /* break */
   const uint32_t routine[] = { mips_addiu(V0, V0, 1), mips_jr(RA), mips_nop() };
   const uint32_t first = BUFFER >> 12, last = first + rows - 1;
   size_t i, outer, wait;
   uint32_t page;

   /* Routines to decode: CODE_PAGES pages below the buffer and, when mixed,
    * the start of each row's page. */
   for (page = 0; page < CODE_PAGES; ++page)
      cpu_harness_load(0x00010000u + (page << 12), routine, 3);
   if (mixed)
      for (page = first; page <= last; ++page)
         cpu_harness_load(page << 12, routine, 3);

   p.count = 0;
   for (page = 0; page < CODE_PAGES; ++page) {
      emit(&p, mips_jal(0x80010000u + (page << 12)));
      emit(&p, mips_nop());
   }
   if (mixed)
      for (page = first; page <= last; ++page) {
         emit(&p, mips_jal(0x80000000u | (page << 12)));
         emit(&p, mips_nop());
      }
   emit_li(&p, S0, 0xA4000000u);
   for (i = 0; i < sizeof(task) / sizeof(task[0]); ++i) {
      emit_li(&p, T0, task[i]);
      emit(&p, mips_sw(T0, (int16_t)(0x1000 + 4 * i), S0));
   }
   emit(&p, mips_sw(R0, 0xFC0, S0));
   emit_li(&p, S1, 0xA4040010u);
   emit_li(&p, S2, 0xA4080000u);
   emit_li(&p, S3, tasks);
   outer = emit(&p, mips_sw(R0, 0, S2));           /* SP_PC = 0 */
   emit(&p, mips_addiu(T0, R0, 0x5));
   emit(&p, mips_sw(T0, 0, S1));                   /* start */
   wait = emit(&p, mips_lw(T1, 0, S1));
   emit(&p, mips_i(0x0C, T1, T1, 1));
   emit(&p, mips_beq(T1, R0, (int16_t)(wait - (p.count + 1))));
   emit(&p, mips_nop());
   if (mixed)
      for (page = first; page <= last; ++page) {
         emit(&p, mips_jal(0x80000000u | (page << 12)));
         emit(&p, mips_nop());
      }
   emit(&p, mips_addiu(S3, S3, -1));
   emit(&p, mips_bne(S3, R0, (int16_t)(outer - (p.count + 1))));
   emit(&p, mips_nop());
   emit_stop(&p);
}

int main(int argc, char **argv)
{
   static const enum cpu_engine engines[] = { ENGINE_CACHED, ENGINE_DYNAREC, ENGINE_BLOCK_JIT };
   static const enum rsp_plugin_type rsps[] = {
      RSP_CXD4,
#ifdef CPU_HARNESS_PARALLEL_RSP
      RSP_PARALLEL,
#endif
   };
   static const char *const rsp_names[] = { "cxd4", "parallel_rsp" };
   const unsigned tasks = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 0) : 2000;
   const unsigned rows = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 64;
   const int mixed = argc > 3 && !strcmp(argv[3], "mixed");
   unsigned r, e, rep;

   cpu_harness_claim_block_jit_variant();
   cpu_harness_set_prepare_hook(connect_rsp);
   printf("%u tasks x %u rows of 0x%x bytes, %s pages; best of 5, ns per row\n",
          tasks, rows, ROW, mixed ? "mixed" : "data");
   printf("%-13s %-18s %10s %10s %10s\n", "rsp", "engine", "guard only", "reported", "added");
   for (r = 0; r < sizeof(rsps) / sizeof(rsps[0]); ++r)
      for (e = 0; e < sizeof(engines) / sizeof(engines[0]); ++e) {
         double best[2] = { 1e30, 1e30 };
         rsp_under_test = rsps[r];
         for (rep = 0; rep < 5; ++rep)
            for (report = 0; report < 2; ++report) {
               double t0, t;
               build(tasks, rows, mixed);
               t0 = now();
               if (!cpu_harness_run(engines[e], p.words, p.count, CODE)) {
                  printf("%s %s: did not stop\n", rsp_names[rsps[r]], cpu_engine_names[engines[e]]);
                  return 1;
               }
               t = now() - t0;
               if (t < best[report])
                  best[report] = t;
            }
         printf("%-13s %-18s %10.1f %10.1f %10.1f\n", rsp_names[rsps[r]], cpu_engine_names[engines[e]],
                best[0] * 1e9 / ((double)tasks * rows), best[1] * 1e9 / ((double)tasks * rows),
                (best[1] - best[0]) * 1e9 / ((double)tasks * rows));
      }
   return 0;
}
