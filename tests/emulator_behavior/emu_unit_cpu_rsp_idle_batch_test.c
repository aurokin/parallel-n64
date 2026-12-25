/* Count-budgeted RSP wakes while the block JIT idles
 * (run_idle_private in r4300/interrupt.c) give the same machine as taking
 * every 48-Count wake. A scripted RSP stands in for the plugin: every 257th
 * instruction is one a private run must stop before, and an optional BREAK
 * halts the task. Each such instruction is hashed with the Count at which
 * the ordinary slice issues it. For CountPerOp 1-3, both idle-branch forms,
 * with and without a BREAK, and for a busy loop that must not batch, the
 * runs with and without runPrivate must agree on Count, the RSP budget
 * phase, the queued wake, SP and MI state and that hash at eight frame ends;
 * the idle runs must actually batch. The same under the CPU cost model
 * (r4300/cpu_time_model.h), at three settings that make a loop take an even
 * and an odd number of cycles, where the model's
 * saved state and totals must agree too. */
#include <stdio.h>
#include <string.h>

#include "support/cpu_harness.h"
#include "main/device.h"
#include "main/main.h"
#include "plugin/plugin.h"
#include "r4300/cpu_time_model.h"
#include "r4300/interrupt.h"
#include "r4300/r4300.h"
#include "rsp/rsp_core.h"

#define FRAMES 8
#define PERIOD 257 /* every PERIOD-th instruction is observable */

struct frame
{
   uint32_t count, work, status, mi, wake, phase;
   unsigned long long hash;
   unsigned long long instructions, pclock, idle_pclock;
   unsigned char cpu_time[CPU_TIME_SAVESTATE_PAYLOAD];
};

static struct frame frames[FRAMES];
static unsigned frame_count;
static unsigned total, target, cpo, private_calls, private_issued;
static int batching;
static const char *model;   /* the cost model's setting, or NULL */
static unsigned long long hash;

static unsigned run_private(unsigned max)
{
   unsigned until = (PERIOD - 1) - total % PERIOD;
   unsigned n = max < until ? max : until;
   ++private_calls;
   if (target && total < target && n > target - total - 1)
      n = target - total - 1;
   total += n;
   private_issued += n;
   return n;
}

static void run_slice(unsigned n)
{
   unsigned end = total + n, i;
   uint32_t now = cpu_harness_cp0(9);
   for (i = PERIOD * (total / PERIOD + 1) - 1; i < end; i += PERIOD)
      hash = (hash ^ (i + now)) * 1099511628211ull;
   if (target && total < target && end >= target)
   {
      end = target;
      g_dev.sp.regs[SP_STATUS_REG] |= SP_STATUS_HALT | SP_STATUS_BROKE;
      g_dev.r4300.mi.regs[MI_INTR_REG] |= MI_INTR_SP;
      hash ^= now;
   }
   total = end;
}

static void start_task(void)
{
   count_per_op = cpo;
   g_dev.sp.timeslice = 1;
   g_dev.sp.regs[SP_STATUS_REG] = SP_STATUS_INTR_BREAK;
   g_dev.sp.mem[0xfc0 / 4] = 2;
   rsp.runSlice = run_slice;
   rsp.runSliceAhead = NULL;
   rsp.runPrivate = batching ? run_private : NULL;
   do_SP_Task(&g_dev.sp);
}

static void frame_end(void)
{
   struct frame *f = &frames[frame_count];
   f->count = cpu_harness_cp0(9);
   f->work = total;
   f->status = g_dev.sp.regs[SP_STATUS_REG];
   f->mi = g_dev.r4300.mi.regs[MI_INTR_REG];
   f->wake = get_event(RSP_SLICE_INT);
   f->phase = g_dev.sp.phase;
   f->hash = hash;
   if (model)
   {
      cpu_time_savestate_write(f->cpu_time);
      f->instructions = cpu_time_totals.instructions;
      f->pclock = cpu_time_totals.pclock;
      f->idle_pclock = cpu_time_totals.idle_pclock;
   }
   if (++frame_count == FRAMES)
      cpu_harness_stop();
}

static int run(int batch, int jump, unsigned busy, struct frame out[FRAMES])
{
   struct mips_program p;
   unsigned loop, i;
   batching = batch;
   frame_count = 0;
   total = private_calls = private_issued = 0;
   hash = 17;
   memset(frames, 0, sizeof(frames));
   p.count = 0;
   emit_li(&p, S0, CPU_HARNESS_HOOK);
   emit(&p, mips_sw(R0, 0, S0));
   loop = (unsigned)p.count;
   for (i = 0; i < busy; ++i)
      emit(&p, mips_addiu(S1, S1, 1));
   emit(&p, jump ? mips_j(0x80001000u + loop * 4) : mips_beq(R0, R0, (int16_t)((int)loop - (int)p.count - 1)));
   emit(&p, mips_nop());
   /* Blocks are translated with the CountPerOp in force then, which may be
    * before the hook runs. */
   count_per_op = cpo;
   {
      char error[160];
      cpu_time_configure(model, error, sizeof(error));
   }
   if (!cpu_harness_run(ENGINE_BLOCK_JIT, p.words, p.count, 0x1000) || frame_count != FRAMES)
      return 0;
   memcpy(out, frames, sizeof(frames));
   return 1;
}

int main(void)
{
   static const unsigned targets[] = { 0, 91, 12287 };
   static const char *const models[] = { NULL, "1", "high,base=3", "low,base=2" };
   int failures = 0;
   unsigned t, jump, busy, m;

   setvbuf(stdout, NULL, _IONBF, 0);
   cpu_harness_set_hook(start_task);
   cpu_harness_set_frame_hook(frame_end);
   for (m = 0; m < sizeof(models) / sizeof(models[0]); ++m)
   for (cpo = 1; cpo <= (models[m] ? 1 : 3); ++cpo)   /* the model takes its place */
      for (t = 0; t < sizeof(targets) / sizeof(targets[0]); ++t)
         for (jump = 0; jump < 2; ++jump)
            for (busy = 0; busy <= 7; busy += 7)
            {
               static struct frame reference[FRAMES], batched[FRAMES];
               int ok;
               model = models[m];
               target = targets[t];
               ok = run(0, jump, busy, reference);
               ok = ok && run(1, jump, busy, batched);
               ok = ok && !memcmp(reference, batched, sizeof(reference));
               /* An idle loop batches; a busy one must not. */
               ok = ok && (busy ? private_calls == 0 : private_issued > 0);
               printf("%s model=%s cpo=%u break=%u %s busy=%u: private calls=%u issued=%u work=%u\n",
                     ok ? "ok  " : "FAIL", model ? model : "off", cpo, target, jump ? "J" : "BEQ", busy,
                     private_calls, private_issued, batched[FRAMES - 1].work);
               failures += !ok;
            }
   return failures ? 1 : 0;
}
