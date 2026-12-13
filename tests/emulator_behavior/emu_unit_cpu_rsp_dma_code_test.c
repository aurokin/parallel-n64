/* RDRAM written by an SP DMA that RSP microcode starts (MTC0 to SP_WR_LEN,
 * DMEM to RDRAM) drops the code decoded from it, as a DMA the CPU starts
 * does: a routine that ran once, is overwritten by the RSP and is called
 * again runs the new words.
 *
 * The RSP is a real one: CXD4 everywhere, and paraLLEl-RSP where the tests
 * build it (x86-64). Each runs its task both ways the core runs it: whole,
 * inside the CPU's SP_STATUS store, and in Count-budgeted slices
 * (g_dev.sp.timeslice) from gen_interrupt while the CPU runs a delay loop.
 *
 * The block JIT is run by name with its configured source check
 * (bjit_config.verify, which PARALLEL_N64_BJIT_VERIFY sets). The check would
 * hide a missing report, so the .bjit_noverify variant of this test turns it
 * off. */
#include <stdio.h>

#include "support/cpu_harness.h"
#include "main/device.h"
#include "main/main.h"
#include "plugin/plugin.h"

#define CODE    0x00001000u   /* the CPU program */
#define ROUTINE 0x00002000u   /* overwritten by the RSP */

#define OLD_ADD 1
#define NEW_ADD 0x100

static int failures;
static enum rsp_plugin_type rsp_under_test;
static int sliced;

static uint32_t rsp_ori(unsigned rt, unsigned rs, uint16_t imm) { return 0x34000000u | (rs << 21) | (rt << 16) | imm; }
static uint32_t rsp_mtc0(unsigned rt, unsigned rd) { return 0x40800000u | (rt << 16) | (rd << 11); }
#define RSP_BREAK 0x0000000Du

extern RSP_INFO rsp_info;   /* plugin.c */

/* Connects the RSP after the harness has stubbed every plugin, then points
 * it at the harness's RDRAM (plugin.c hands it the core's own array). */
static void connect_rsp(void)
{
   g_dev.sp.timeslice = sliced;
   plugin_connect_all(rsp_under_test);
   rsp_info.RDRAM = (unsigned char *)g_dev.ri.rdram.dram;
   rsp.initiateRSP(rsp_info, NULL);
}

static void build(struct mips_program *p)
{
   /* The RSP's task: DMA the 16 bytes at DMEM 0 to ROUTINE, then halt. */
   const uint32_t task[] = {
      rsp_ori(1, 0, 0), rsp_mtc0(1, 0),             /* SP_MEM_ADDR */
      rsp_ori(2, 0, ROUTINE), rsp_mtc0(2, 1),       /* SP_DRAM_ADDR */
      rsp_ori(3, 0, 15), rsp_mtc0(3, 3),            /* SP_WR_LEN: 16 bytes */
      RSP_BREAK, 0 };
   const uint32_t replacement[] = {
      mips_addiu(V0, V0, NEW_ADD), mips_jr(RA), mips_nop(), mips_nop() };
   const uint32_t routine[] = { mips_addiu(V0, V0, OLD_ADD), mips_jr(RA), mips_nop() };
   size_t i, spin, wait;

   cpu_harness_load(ROUTINE, routine, 3);
   p->count = 0;
   emit(p, mips_addiu(V0, R0, 0));
   emit(p, mips_jal(0x80000000u | ROUTINE));       /* decode the routine */
   emit(p, mips_nop());

   emit_li(p, S0, 0xA4000000u);                     /* DMEM */
   for (i = 0; i < 4; ++i) {
      emit_li(p, T0, replacement[i]);
      emit(p, mips_sw(T0, (int16_t)(4 * i), S0));
   }
   emit(p, mips_sw(R0, 0xFC0, S0));                 /* task type: none of the known ones */
   for (i = 0; i < sizeof(task) / sizeof(task[0]); ++i) {
      emit_li(p, T0, task[i]);
      emit(p, mips_sw(T0, (int16_t)(0x1000 + 4 * i), S0));
   }
   emit_li(p, S1, 0xA4080000u);
   emit(p, mips_sw(R0, 0, S1));                     /* SP_PC = 0 */
   emit_li(p, S1, 0xA4040010u);
   emit(p, mips_addiu(T0, R0, 0x5));                /* clear HALT and BROKE: start */
   emit(p, mips_sw(T0, 0, S1));
   /* Run on without touching the RSP, so sliced tasks run from gen_interrupt
    * rather than from the sync a read of SP_STATUS makes. */
   emit(p, mips_addiu(T2, R0, 2000));
   spin = emit(p, mips_addiu(T2, T2, -1));
   emit(p, mips_bne(T2, R0, (int16_t)(spin - (p->count + 1))));
   emit(p, mips_nop());
   wait = emit(p, mips_lw(T1, 0, S1));              /* until the RSP halts */
   emit(p, mips_i(0x0C, T1, T1, 1));                /* andi t1, t1, HALT */
   emit(p, mips_beq(T1, R0, (int16_t)(wait - (p->count + 1))));
   emit(p, mips_nop());

   emit(p, mips_jal(0x80000000u | ROUTINE));       /* the RSP's words */
   emit(p, mips_nop());
   emit_stop(p);
}

static void check(enum cpu_engine e)
{
   static const char *const rsp_names[] = { "cxd4", "parallel_rsp" };
   struct mips_program p;
   uint64_t got;
   int ran;

   build(&p);
   ran = cpu_harness_run(e, p.words, p.count, CODE);
   got = cpu_harness_gpr(V0);
   if (!ran || got != OLD_ADD + NEW_ADD) {
      printf("FAIL %-18s %-12s %-6s: %s v0=0x%llx want 0x%x\n", cpu_engine_names[e],
             rsp_names[rsp_under_test], sliced ? "sliced" : "task", ran ? "" : "did not stop,",
             (unsigned long long)got, OLD_ADD + NEW_ADD);
      failures++;
   } else
      printf("ok   %-18s %-12s %s\n", cpu_engine_names[e], rsp_names[rsp_under_test],
             sliced ? "sliced" : "task");
}

int main(void)
{
   static const enum cpu_engine engines[] = {
      ENGINE_PURE, ENGINE_CACHED, ENGINE_DYNAREC, ENGINE_BLOCK_JIT };
   static const enum rsp_plugin_type rsps[] = {
      RSP_CXD4,
#ifdef CPU_HARNESS_PARALLEL_RSP
      RSP_PARALLEL,
#endif
   };
   unsigned r, e;

   setvbuf(stdout, NULL, _IONBF, 0);
   /* Engines are named here; the .block_jit redirection would only repeat
    * the block JIT run. */
   cpu_harness_claim_block_jit_variant();
   cpu_harness_set_prepare_hook(connect_rsp);
   for (r = 0; r < sizeof(rsps) / sizeof(rsps[0]); ++r)
      for (sliced = 0; sliced < 2; ++sliced)
         for (e = 0; e < sizeof(engines) / sizeof(engines[0]); ++e) {
            rsp_under_test = rsps[r];
            check(engines[e]);
         }
   return failures ? 1 : 0;
}
