/* A state saved while the RDP is frozen draws after the load, at the speed it
 * was saved at and at the other one.
 *
 * The CPU freezes the RDP, starts a graphics task, waits, ends the freeze and
 * waits for the task's interrupt and the Sync Full's. The task hands the RDP
 * one list, two, or two and a third that needs room: it polls DPC_STATUS until
 * the second no longer waits. The state is saved right after the task's start
 * or when the task has had time to run. After the load every list must be read
 * once, in order, none of them before the freeze ends, and both interrupts must
 * come.
 *
 * Two of the savers write what version 0.4.0 did. At full speed it did not
 * begin a graphics task before the freeze ended: the RSP is not halted, and
 * nothing else in the state tells of the task. At N64 speed the task ran and
 * its list waited, without DMA_BUSY.
 *
 * Full speed refuses a state with a task in the middle of a time slice, as it
 * always has: the machine must then be left alone.
 *
 * The CPU, the RSPs (CXD4 everywhere, paraLLEl-RSP where the tests build it)
 * and the savestate code are the real ones; the RDP only reads commands. */
#include <stdio.h>
#include <string.h>

#include "support/cpu_harness.h"
#include "main/device.h"
#include "main/main.h"
#include "main/savestates.h"
#include "plugin/plugin.h"
#include "r4300/cached_interp.h"
#include "r4300/r4300_core.h"
#include "rdp/rdp_time.h"

#define CODE   0x00001000u
#define POINT  0x00003000u   /* which of the points below the program is at */
#define LIST   0x00004000u   /* 0x100 bytes apart, two commands each */
#define LIST_AT(i) (LIST + 0x100u * (i))

enum task { ONE_LIST, TWO_LISTS, NEEDS_ROOM };
enum speed { FULL_SPEED, N64_SPEED };
enum point { STARTED = 1, HAD_TIME, FREEZE_ENDS, LOAD };
enum run { SAVING, LOADING };

static const struct saver {
   const char *name;
   enum task task;
   enum speed speed;
   enum point at;
   int v030;
} savers[] = {
   { "one list",                      ONE_LIST,   FULL_SPEED, HAD_TIME, 0 },
   { "one list",                      ONE_LIST,   N64_SPEED,  HAD_TIME, 0 },
   { "two lists, just started",       TWO_LISTS,  FULL_SPEED, STARTED,  0 },
   { "two lists, just started",       TWO_LISTS,  N64_SPEED,  STARTED,  0 },
   { "two lists",                     TWO_LISTS,  FULL_SPEED, HAD_TIME, 0 },
   { "two lists",                     TWO_LISTS,  N64_SPEED,  HAD_TIME, 0 },
   { "needs room, just started",      NEEDS_ROOM, FULL_SPEED, STARTED,  0 },
   { "needs room, just started",      NEEDS_ROOM, N64_SPEED,  STARTED,  0 },
   { "needs room",                    NEEDS_ROOM, FULL_SPEED, HAD_TIME, 0 },
   { "needs room",                    NEEDS_ROOM, N64_SPEED,  HAD_TIME, 0 },
   { "0.4.0, task not begun",         TWO_LISTS,  FULL_SPEED, HAD_TIME, 1 },
   { "0.4.0, one list",               ONE_LIST,   N64_SPEED,  HAD_TIME, 1 },
};

static const char *const speed_names[] = { "full", "N64" };
static const char *const rsp_names[] = { "cxd4", "parallel_rsp" };

static enum rsp_plugin_type rsp_under_test;
static const struct saver *saver;
static enum speed speed;
static enum run run;
static int saved, loaded, task_was_active, drawn_early;
static unsigned char state[24u << 20];
static size_t state_size;
static uint32_t drawn[16];
static unsigned drawn_count;

extern RSP_INFO rsp_info;   /* plugin.c */

static uint32_t rsp_ori(unsigned rt, uint16_t imm) { return 0x34000000u | (rt << 16) | imm; }
static uint32_t rsp_mtc0(unsigned rt, unsigned rd) { return 0x40800000u | (rt << 16) | (rd << 11); }
static uint32_t rsp_mfc0(unsigned rt, unsigned rd) { return 0x40000000u | (rt << 16) | (rd << 11); }
#define RSP_BREAK 0x0000000Du
enum { RSP_SP_STATUS = 4, RSP_DPC_START = 8, RSP_DPC_END = 9, RSP_DPC_STATUS = 11 };

/* Reads from CURRENT to END, notes each command's second word and raises the
 * DP interrupt at a Sync Full, as rdp.cpp does. */
static void read_list(void)
{
   uint32_t *dpc = g_dev.dp.dpc_regs;

   while (dpc[DPC_CURRENT_REG] < dpc[DPC_END_REG]) {
      const uint32_t *w = &g_dev.ri.rdram.dram[dpc[DPC_CURRENT_REG] / 4];
      if (rdp_time_enabled())
         rdp_time_command(w);
      if (drawn_count < sizeof(drawn) / sizeof(drawn[0]))
         drawn[drawn_count++] = w[1];
      if (((w[0] >> 24) & 63) == 0x29) {
         if (rdp_time_enabled())
            rdp_time_sync_full();
         else
            g_dev.r4300.mi.regs[MI_INTR_REG] |= MI_INTR_DP;
      }
      dpc[DPC_CURRENT_REG] += 8;
   }
   if (rdp_time_enabled())
      rdp_time_list_end();
}

/* Connects the RSP after the harness has stubbed every plugin, then points it
 * at the harness's RDRAM (plugin.c hands it the core's own array). */
static void connect(void)
{
   g_dev.sp.timeslice = g_dev.dp.device_time = speed == N64_SPEED;
   plugin_connect_all(rsp_under_test);
   rsp_info.RDRAM = (unsigned char *)g_dev.ri.rdram.dram;
   rsp.initiateRSP(rsp_info, NULL);
   gfx.processRDPList = read_list;
}

static void save(void)
{
   if (saver->v030 && saver->speed == N64_SPEED)
      g_dev.dp.dpc_regs[DPC_STATUS_REG] &= ~DPC_STATUS_DMA_BUSY;
   task_was_active = g_dev.sp.active;
   state_size = savestates_get_m64p_size();
   saved = state_size <= sizeof(state) && savestates_save_m64p(state, sizeof(state));
}

static void load(void)
{
   /* A fresh process has no decoded blocks and is parked at some valid PC of
    * its own. */
   if (get_r4300_emumode() != 0) {
      free_blocks();
      init_blocks();
      savestates_load_set_pc(UINT32_C(0xa4000040));
   }
   loaded = savestates_load_m64p(state, state_size);
}

static void hook(void)
{
   const enum point point = (enum point)cpu_harness_read_word(POINT);

   if (point == LOAD)
      load();
   else if (point == FREEZE_ENDS)
      drawn_early = drawn_count != 0;
   else if (run == SAVING) {
      /* All that 0.4.0 did at a start during a freeze, at full speed. */
      if (point == STARTED && saver->v030 && speed == FULL_SPEED)
         g_dev.sp.regs[SP_STATUS_REG] = SP_STATUS_INTR_BREAK;
      if (point == saver->at)
         save();
   }
}

static void at_point(struct mips_program *p, enum point point)
{
   emit(p, mips_addiu(T0, R0, point));
   emit(p, mips_sw(T0, 0, S5));
   emit(p, mips_sw(R0, 0, S6));
}

static void spin(struct mips_program *p, int16_t turns)
{
   emit(p, mips_addiu(T2, R0, turns));
   emit(p, mips_addiu(T2, T2, -1));
   emit(p, mips_bne(T2, R0, -2));
   emit(p, mips_nop());
}

static void put_task(struct mips_program *p, const uint32_t *words, size_t count)
{
   size_t i;
   emit_li(p, S0, 0xA4000000u);
   emit(p, mips_addiu(T0, R0, 1));
   emit(p, mips_sw(T0, 0xFC0, S0));                 /* a graphics task */
   for (i = 0; i < count; ++i) {
      emit_li(p, T0, words[i]);
      emit(p, mips_sw(T0, (int16_t)(0x1000 + 4 * i), S0));
   }
   emit_li(p, S1, 0xA4080000u);
   emit(p, mips_sw(R0, 0, S1));                     /* SP_PC = 0 */
}

static void build_game(struct mips_program *p)
{
   const unsigned lists = saver->task + 1u;
   uint32_t task[32];
   size_t n = 0;
   unsigned i;

   for (i = 0; i < lists; ++i) {
      const uint32_t list[] = { 0xE7000000u, 0x10u * (i + 1), i + 1 == lists ? 0xE9000000u : 0xE7000000u, 0x10u * (i + 1) + 1 };
      cpu_harness_load(LIST_AT(i), list, 4);
      if (i == 2) {
         task[n++] = rsp_mfc0(2, RSP_DPC_STATUS);
         task[n++] = 0x30420000u | DPC_STATUS_START_VALID | DPC_STATUS_END_VALID;   /* andi $2, $2, ... */
         task[n++] = 0x1440FFFDu;                                                   /* bnez $2, back to the mfc0 */
         task[n++] = 0;
      }
      task[n++] = rsp_ori(1, LIST_AT(i));
      task[n++] = rsp_mtc0(1, RSP_DPC_START);
      task[n++] = rsp_ori(1, LIST_AT(i) + 16);
      task[n++] = rsp_mtc0(1, RSP_DPC_END);
   }
   task[n++] = rsp_ori(1, 0x4000);                  /* set SIG2: task done */
   task[n++] = rsp_mtc0(1, RSP_SP_STATUS);
   task[n++] = RSP_BREAK;
   task[n++] = 0;

   emit_li(p, S2, 0xA4040010u);                     /* SP_STATUS */
   emit_li(p, S3, 0xA410000Cu);                     /* DPC_STATUS */
   emit_li(p, S4, 0xA4300008u);                     /* MI_INTR */
   put_task(p, task, n);
   emit(p, mips_addiu(T0, R0, 0x9));                /* RDRAM lists, freeze */
   emit(p, mips_sw(T0, 0, S3));
   if (!(saver->v030 && speed == FULL_SPEED)) {
      emit(p, mips_addiu(T0, R0, 0x105));           /* clear HALT and BROKE, interrupt on BREAK */
      emit(p, mips_sw(T0, 0, S2));
   }
   at_point(p, STARTED);
   spin(p, 5000);
   at_point(p, HAD_TIME);
   spin(p, 100);
   at_point(p, FREEZE_ENDS);
   emit(p, mips_addiu(T0, R0, 0x4));
   emit(p, mips_sw(T0, 0, S3));
   /* Both interrupts, or give up. */
   emit(p, mips_addiu(T2, R0, 20000));
   emit(p, mips_addiu(T3, R0, MI_INTR_SP | MI_INTR_DP));
   emit(p, mips_lw(T1, 0, S4));
   emit(p, mips_r(T1, T3, T1, 0, 0x24));            /* and t1, t1, t3 */
   emit(p, mips_beq(T1, T3, 4));
   emit(p, mips_addiu(T2, T2, -1));
   emit(p, mips_bne(T2, R0, -5));
   emit(p, mips_nop());
   emit(p, mips_nop());
   emit_stop(p);
}

/* What the program and the RDP must have seen by the end of a run. */
static const char *fault(int stopped)
{
   const unsigned lists = saver->task + 1u;
   const uint32_t sp = g_dev.sp.regs[SP_STATUS_REG], dpc = g_dev.dp.dpc_regs[DPC_STATUS_REG];
   const uint32_t done = SP_STATUS_HALT | SP_STATUS_BROKE | SP_STATUS_SIG2;
   unsigned i;

   if (!stopped)
      return "did not stop";
   if (drawn_early)
      return "commands were read during the freeze";
   if (drawn_count != 2 * lists)
      return "not every list was read once";
   for (i = 0; i < drawn_count; ++i)
      if (drawn[i] != 0x10u * (i / 2 + 1) + i % 2)
         return "the lists were read in the wrong order";
   if ((sp & done) != done)
      return "the task did not end";
   if (cpu_harness_gpr(T1) != (MI_INTR_SP | MI_INTR_DP))
      return "an interrupt is missing";
   if (dpc & (DPC_STATUS_FREEZE | DPC_STATUS_DMA_BUSY | DPC_STATUS_START_VALID | DPC_STATUS_END_VALID))
      return "DPC_STATUS shows a transfer";
   return NULL;
}

static int report(const char *what, const char *wrong)
{
   printf("%s %-12s %-26s saved at %-4s speed, %s%s%s\n", wrong ? "FAIL" : "ok  ", rsp_names[rsp_under_test],
          saver->name, speed_names[saver->speed], what, wrong ? ": " : "", wrong ? wrong : "");
   return wrong != NULL;
}

static int check(void)
{
   struct mips_program p;
   int failures, to;

   run = SAVING;
   speed = saver->speed;
   saved = drawn_early = 0;
   drawn_count = 0;
   p.count = 0;
   emit_li(&p, S5, 0xA0000000u | POINT);
   emit_li(&p, S6, CPU_HARNESS_HOOK);
   build_game(&p);
   {
      const int stopped = cpu_harness_run(ENGINE_PURE, p.words, p.count, CODE);
      failures = report("not loaded", saved ? fault(stopped) : "the save failed");
      if (failures)
         return failures;
   }

   for (to = FULL_SPEED; to <= N64_SPEED; ++to) {
      const int refused = task_was_active && to == FULL_SPEED;
      const char *const what = to == FULL_SPEED ? "loaded at full speed" : "loaded at N64 speed";
      int stopped;

      run = LOADING;
      speed = (enum speed)to;
      loaded = drawn_early = 0;
      drawn_count = 0;
      p.count = 0;
      emit_li(&p, S5, 0xA0000000u | POINT);
      emit_li(&p, S6, CPU_HARNESS_HOOK);
      at_point(&p, LOAD);
      emit_stop(&p);
      stopped = cpu_harness_run(ENGINE_PURE, p.words, p.count, CODE);
      if (refused)
         failures += report("refused at full speed", loaded || !stopped || drawn_count ||
               g_dev.dp.dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE ? "it was not, or not cleanly" : NULL);
      else
         failures += report(what, loaded ? fault(stopped) : "the load failed");
   }
   return failures;
}

int main(void)
{
   static const enum rsp_plugin_type rsps[] = {
      RSP_CXD4,
#ifdef CPU_HARNESS_PARALLEL_RSP
      RSP_PARALLEL,
#endif
   };
   int failures = 0;
   unsigned r, i;

   setvbuf(stdout, NULL, _IONBF, 0);
   cpu_harness_set_prepare_hook(connect);
   cpu_harness_set_hook(hook);
   for (r = 0; r < sizeof(rsps) / sizeof(rsps[0]); ++r)
      for (i = 0; i < sizeof(savers) / sizeof(savers[0]); ++i) {
         rsp_under_test = rsps[r];
         saver = &savers[i];
         failures += check();
      }
   return failures ? 1 : 0;
}
