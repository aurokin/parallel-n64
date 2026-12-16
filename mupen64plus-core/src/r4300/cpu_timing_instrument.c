/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - cpu_timing_instrument.c                                 *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.          *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/* Diagnostic VR4300 timing instrument; see cpu_timing_instrument.h and
 * docs/CPU_TIMING_INSTRUMENT.md. The cost model is cpu_time_model.c; this
 * file books what it charges into windows and writes them out. It writes
 * only its own state. */

#ifdef CPU_TIMING_INSTRUMENT

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cp0_private.h"
#include "cpu_time_model.h"
#include "cpu_timing_instrument.h"
#include "r4300.h"

static const char *const bucket_names[CT_B_COUNT] = {
   "base", "nullified", "icache_fill", "itlb", "uncached_fetch", "dcache_fill",
   "uncached_read", "write_buffer", "load_interlock", "store_busy", "mult_div",
   "fpu", "fpu_interlock", "cop0", "cache_op", "exception"
};

static const char *const event_names[CT_E_COUNT] = {
   "cached_fetch_lines", "icache_miss", "itlb_miss", "uncached_fetch",
   "dcache_load", "dcache_load_miss", "dcache_store", "dcache_store_miss",
   "dcache_dirty_evict", "uncached_read_rdram", "uncached_read_rdram64",
   "uncached_read_rcp", "uncached_read_pi", "uncached_read_si",
   "uncached_write", "write_buffer_full", "write_buffer_flush",
   "load_interlock", "store_busy", "fpu_interlock", "fpu_trivial", "mtc0",
   "cache_op", "cache_op_writeback", "exception_interrupt", "exception_tlb",
   "exception_syscall_break", "exception_other", "idle_skip"
};

static const char *const class_names[CT_C_COUNT] = {
   "alu", "branch", "load", "store", "mult", "div", "fpu_add_mul",
   "fpu_div_sqrt", "fpu_convert", "fpu_move", "cop0", "cache", "trap"
};

static struct
{
   int started;

   /* Cycles the current instruction spends executing, for its class. */
   int in_execute;
   uint64_t execute_pclock;

   struct cpu_timing_window win;
   uint64_t vi_total;
   uint32_t count_last;
   uint64_t block_instructions, block_pclock;

   int configured;
   unsigned window_vis;
   FILE *out;
} ct;

/* ---- output ---------------------------------------------------------- */

static void write_header(void)
{
   unsigned i;

   /* drives_count: the model, not count_per_op, moved Count in this run
    * (the CPU time switch); count_delta is then the model's own time. */
   fprintf(ct.out, "{\"record\":\"header\",\"format\":\"paralleish-cpu-timing/1\""
           ",\"count_per_op\":%u,\"drives_count\":%s,\"window_vis\":%u,\"block_instructions\":%d"
           ",\"cpi_bins\":%d,\"cpi_bin_origin\":1.0,\"cpi_bin_width\":0.125",
           count_per_op, cpu_time_driving ? "true" : "false", ct.window_vis,
           CPU_TIMING_BLOCK_INSTRUCTIONS, CPU_TIMING_CPI_BINS);
   fputs(",\"geometry\":{\"icache_bytes\":16384,\"icache_line\":32"
         ",\"dcache_bytes\":8192,\"dcache_line\":16,\"write_buffer_entries\":4}", ct.out);
   fputs(",\"costs\":{", ct.out);
   for (i = 0; cpu_time_parameter_name(i); ++i)
      fprintf(ct.out, "%s\"%s\":%u", i ? "," : "", cpu_time_parameter_name(i),
              (unsigned)cpu_time_settings.cost[i]);
   fputs("}}\n", ct.out);
}

static void write_window(const struct cpu_timing_window *w, int complete)
{
   int i;

   fprintf(ct.out, "{\"record\":\"window\",\"index\":%" PRIu64 ",\"complete\":%s"
           ",\"vi_first\":%" PRIu64 ",\"vi_count\":%" PRIu64 ",\"count_first\":%" PRIu32
           ",\"count_delta\":%" PRIu64 ",\"idle_count\":%" PRIu64
           ",\"instructions\":%" PRIu64 ",\"nullified\":%" PRIu64 ",\"pclock\":%" PRIu64,
           w->index, complete ? "true" : "false", w->vi_first, w->vi_count,
           w->count_first, w->count_delta, w->idle_count, w->instructions,
           w->nullified, cpu_timing_window_pclock(w));
   fputs(",\"buckets\":{", ct.out);
   for (i = 0; i < CT_B_COUNT; ++i)
      fprintf(ct.out, "%s\"%s\":%" PRIu64, i ? "," : "", bucket_names[i], w->bucket[i]);
   fputs("},\"events\":{", ct.out);
   for (i = 0; i < CT_E_COUNT; ++i)
      fprintf(ct.out, "%s\"%s\":%" PRIu64, i ? "," : "", event_names[i], w->event[i]);
   fputs("},\"classes\":{", ct.out);
   for (i = 0; i < CT_C_COUNT; ++i)
      fprintf(ct.out, "%s\"%s\":[%" PRIu64 ",%" PRIu64 "]", i ? "," : "", class_names[i],
              w->class_instructions[i], w->class_pclock[i]);
   fputs("},\"block_cpi_hist\":[", ct.out);
   for (i = 0; i < CPU_TIMING_CPI_BINS; ++i)
      fprintf(ct.out, "%s%" PRIu64, i ? "," : "", w->block_cpi_hist[i]);
   fputs("]}\n", ct.out);
   fflush(ct.out);
}

static void configure(void)
{
   const char *path = getenv("PARALLEISH_CPU_TIMING_OUT");
   const char *vis = getenv("PARALLEISH_CPU_TIMING_WINDOW_VIS");

   ct.configured = 1;
   ct.window_vis = 60;
   if (vis && atoi(vis) > 0)
      ct.window_vis = (unsigned)atoi(vis);
   if (path && *path)
   {
      ct.out = fopen(path, "w");
      if (ct.out)
         write_header();
      else
         fprintf(stderr, "cpu_timing: cannot write %s\n", path);
   }
}

/* ---- windows --------------------------------------------------------- */

static void sync_count(void)
{
   const uint32_t count = g_cp0_regs[CP0_COUNT_REG];

   ct.win.count_delta += (uint32_t)(count - ct.count_last);
   ct.count_last = count;
}

static void open_window(uint64_t index)
{
   memset(&ct.win, 0, sizeof(ct.win));
   ct.win.index = index;
   ct.win.vi_first = ct.vi_total;
   ct.win.count_first = ct.count_last = g_cp0_regs[CP0_COUNT_REG];
   ct.block_instructions = ct.block_pclock = 0;
}

/* The first report of a run opens window 0. */
static void start(void)
{
   if (ct.started)
      return;
   if (!ct.configured)
      configure();
   ct.started = 1;
   open_window(0);
}

uint64_t cpu_timing_window_pclock(const struct cpu_timing_window *w)
{
   uint64_t sum = 0;
   int i;

   for (i = 0; i < CT_B_COUNT; ++i)
      sum += w->bucket[i];
   return sum;
}

void cpu_timing_snapshot(struct cpu_timing_window *out)
{
   if (ct.started)
      sync_count();
   *out = ct.win;
}

void cpu_timing_reset(void)
{
   FILE *out = ct.out;
   const int configured = ct.configured;
   const unsigned window_vis = ct.window_vis;

   memset(&ct, 0, sizeof(ct));
   ct.out = out;
   ct.configured = configured;
   ct.window_vis = window_vis;
}

void cpu_timing_vi(void)
{
   if (!cpu_time_active)
      return;
   start();
   sync_count();
   ++ct.vi_total;
   if (++ct.win.vi_count >= ct.window_vis)
   {
      if (ct.out)
         write_window(&ct.win, 1);
      open_window(ct.win.index + 1);
   }
}

#if defined(__GNUC__)
/* The last, partial window, when the core is unloaded or the process ends. */
__attribute__((destructor)) static void cpu_timing_finish(void)
{
   if (!ct.out)
      return;
   if (ct.started && (ct.win.instructions || ct.win.vi_count))
   {
      sync_count();
      write_window(&ct.win, 0);
   }
   fclose(ct.out);
   ct.out = NULL;
}
#endif

/* ---- what the model reports ------------------------------------------- */

void cpu_timing_observe_charge(enum cpu_timing_bucket bucket, uint64_t pclock)
{
   ct.win.bucket[bucket] += pclock;
   ct.block_pclock += pclock;
   if (ct.in_execute)
      ct.execute_pclock += pclock;
}

void cpu_timing_observe_event(enum cpu_timing_event event)
{
   ++ct.win.event[event];
}

void cpu_timing_observe_nullified(void)
{
   start();
   ++ct.win.nullified;
}

void cpu_timing_observe_fetch(void)
{
   start();
   ++ct.win.instructions;
   ct.in_execute = 0;
}

void cpu_timing_observe_execute(void)
{
   ct.in_execute = 1;
   ct.execute_pclock = 0;
}

void cpu_timing_observe_class(enum cpu_timing_class cls)
{
   ++ct.win.class_instructions[cls];
   ct.win.class_pclock[cls] += ct.execute_pclock;
   ct.in_execute = 0;
}

/* One block of the within-window CPI histogram. */
void cpu_timing_observe_step(void)
{
   uint64_t bin;

   if (++ct.block_instructions < CPU_TIMING_BLOCK_INSTRUCTIONS)
      return;
   /* (CPI - 1) * 8, rounded down; a block under one cycle an instruction
    * (the `base` parameter set to 0) goes in the first bin. */
   bin = ct.block_pclock > ct.block_instructions
       ? (ct.block_pclock - ct.block_instructions) * 8 / ct.block_instructions : 0;
   if (bin >= CPU_TIMING_CPI_BINS)
      bin = CPU_TIMING_CPI_BINS - 1;
   ++ct.win.block_cpi_hist[bin];
   ct.block_instructions = ct.block_pclock = 0;
}

void cpu_timing_observe_exception(enum cpu_timing_event event)
{
   start();
   ++ct.win.event[event];
   ct.in_execute = 0;
}

void cpu_timing_observe_idle_skip(uint32_t count)
{
   start();
   ++ct.win.event[CT_E_IDLE_SKIP];
   ct.win.idle_count += count;
}

#endif /* CPU_TIMING_INSTRUMENT */
