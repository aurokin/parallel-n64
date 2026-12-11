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

/* Diagnostic VR4300 timing model; see cpu_timing_instrument.h and
 * docs/CPU_TIMING_INSTRUMENT.md, which gives the source of every constant.
 *
 * The model keeps cache tags, never cache contents. Everything it needs it
 * reads before the interpreter executes the instruction: register values
 * for the effective address and the FPU operands, the TLB lookup tables for
 * the physical page. It writes only its own state. */

#ifdef CPU_TIMING_INSTRUMENT

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cp0_private.h"
#include "cp1_private.h"
#include "cpu_timing_instrument.h"
#include "main/device.h"
#include "main/main.h"
#include "main/rom.h"
#include "r4300.h"
#include "tlb.h"

/* Extra PClock beyond the one cycle every instruction takes. The tag after
 * each value is its evidence class in docs/CPU_TIMING_INSTRUMENT.md. */
enum
{
   COST_ICACHE_FILL          = 48,   /* model */
   COST_ITLB_MISS            = 3,    /* doc */
   COST_DCACHE_FILL          = 40,   /* hw */
   COST_LINE_DRAIN           = 40,   /* model: bus time of an evicted dirty line */
   COST_UNCACHED_RDRAM       = 31,   /* hw */
   COST_UNCACHED_RDRAM64     = 34,   /* hw */
   COST_UNCACHED_RCP         = 21,   /* hw */
   COST_UNCACHED_PI          = 216,  /* hw */
   COST_UNCACHED_SI          = 2961, /* hw */
   COST_UNCACHED_WRITE_DRAIN = 31,   /* inferred: bus time of one buffered store */
   COST_LOAD_INTERLOCK       = 1,    /* hw */
   COST_STORE_BUSY           = 1,    /* doc */
   COST_FPU_INTERLOCK        = 1,    /* hw */
   COST_MULT                 = 4,    /* hw */
   COST_DMULT                = 7,    /* hw */
   COST_DIV                  = 36,   /* hw */
   COST_DDIV                 = 68,   /* hw */
   COST_MTC0                 = 1,    /* hw */
   COST_CACHE_OP             = 5,    /* hw for one operation, inferred for the rest */
   COST_FPU_ADD              = 2,    /* hw */
   COST_FPU_MUL_S            = 4,    /* hw */
   COST_FPU_MUL_D            = 7,    /* hw */
   COST_FPU_DIV_S            = 28,   /* hw */
   COST_FPU_DIV_D            = 57,   /* hw */
   COST_FPU_CONVERT          = 4,    /* hw */
   COST_FPU_CVT_S_D          = 1,    /* hw */
   COST_FPU_TRIVIAL          = 1,    /* hw: a multi-cycle operation ending in its 2nd cycle */
   COST_EXCEPTION_SYSCALL    = 4,    /* hw */
   COST_EXCEPTION_OTHER      = 5,    /* hw */
   COST_EXCEPTION_INTERRUPT  = 5     /* inferred */
};

#define ICACHE_LINES 512   /* 16 KiB, 32-byte lines, direct mapped */
#define DCACHE_LINES 512   /* 8 KiB, 16-byte lines, direct mapped */
#define WRITE_BUFFER_ENTRIES 4
#define NO_REGISTER (-1)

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

/* A page whose cacheability was looked up in the TLB entries. */
struct mapped_page
{
   uint32_t vpn, lut;
   int cached;
};

static struct
{
   int started;

   /* Tags are (physical page number << 1) | valid. Both caches are indexed
    * by virtual address bits and tagged by the physical page. */
   uint32_t itag[ICACHE_LINES];
   uint32_t dtag[DCACHE_LINES];
   uint8_t ddirty[DCACHE_LINES];
   /* Bumped when a CACHE instruction changes an I-cache tag, so that the
    * fetch fast path looks the current line up again. */
   uint32_t icache_generation;

   /* The I-cache line the last fetch came from. Fetches inside it need no
    * lookup: only a fetch from another line can replace it. */
   int fetch_valid, fetch_cached;
   uint32_t fetch_line, fetch_generation, fetch_cost;
   enum cpu_timing_event fetch_event;
   uint32_t itlb[2];
   unsigned itlb_oldest;
   struct mapped_page fetch_page, data_page;

   /* Model time in PClock, and when each buffered write leaves the bus,
    * oldest first. */
   uint64_t now;
   uint64_t write_done[WRITE_BUFFER_ENTRIES];
   unsigned write_pending;

   /* What the previous instruction left in the pipeline. */
   int prev_gpr_load, prev_fpr_load, prev_fpu_result, prev_cached_store;
   int prev_likely;
   uint32_t prev_pc;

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

static void charge(enum cpu_timing_bucket bucket, uint64_t pclock)
{
   ct.win.bucket[bucket] += pclock;
   ct.now += pclock;
   ct.block_pclock += pclock;
   if (ct.in_execute)
      ct.execute_pclock += pclock;
}

static void clear_pipeline(void)
{
   ct.prev_gpr_load = 0;
   ct.prev_fpr_load = NO_REGISTER;
   ct.prev_fpu_result = NO_REGISTER;
   ct.prev_cached_store = 0;
   ct.prev_likely = 0;
}

/* ---- output ---------------------------------------------------------- */

static void write_header(void)
{
   fprintf(ct.out, "{\"record\":\"header\",\"format\":\"paralleish-cpu-timing/1\""
           ",\"count_per_op\":%u,\"window_vis\":%u,\"block_instructions\":%d"
           ",\"cpi_bins\":%d,\"cpi_bin_origin\":1.0,\"cpi_bin_width\":0.125",
           count_per_op, ct.window_vis, CPU_TIMING_BLOCK_INSTRUCTIONS, CPU_TIMING_CPI_BINS);
   fprintf(ct.out, ",\"geometry\":{\"icache_bytes\":%d,\"icache_line\":32"
           ",\"dcache_bytes\":%d,\"dcache_line\":16,\"write_buffer_entries\":%d}",
           ICACHE_LINES * 32, DCACHE_LINES * 16, WRITE_BUFFER_ENTRIES);
   fprintf(ct.out, ",\"costs\":{\"icache_fill\":%d,\"itlb_miss\":%d,\"dcache_fill\":%d"
           ",\"line_drain\":%d,\"uncached_rdram\":%d,\"uncached_rdram64\":%d"
           ",\"uncached_rcp\":%d,\"uncached_pi\":%d,\"uncached_si\":%d"
           ",\"uncached_write_drain\":%d,\"load_interlock\":%d,\"store_busy\":%d"
           ",\"fpu_interlock\":%d,\"mult\":%d,\"dmult\":%d,\"div\":%d,\"ddiv\":%d"
           ",\"mtc0\":%d,\"cache_op\":%d,\"fpu_add\":%d,\"fpu_mul_s\":%d"
           ",\"fpu_mul_d\":%d,\"fpu_div_s\":%d,\"fpu_div_d\":%d,\"fpu_convert\":%d"
           ",\"fpu_cvt_s_d\":%d,\"fpu_trivial\":%d,\"exception_syscall\":%d"
           ",\"exception_other\":%d,\"exception_interrupt\":%d}}\n",
           COST_ICACHE_FILL, COST_ITLB_MISS, COST_DCACHE_FILL, COST_LINE_DRAIN,
           COST_UNCACHED_RDRAM, COST_UNCACHED_RDRAM64, COST_UNCACHED_RCP,
           COST_UNCACHED_PI, COST_UNCACHED_SI, COST_UNCACHED_WRITE_DRAIN,
           COST_LOAD_INTERLOCK, COST_STORE_BUSY, COST_FPU_INTERLOCK, COST_MULT,
           COST_DMULT, COST_DIV, COST_DDIV, COST_MTC0, COST_CACHE_OP, COST_FPU_ADD,
           COST_FPU_MUL_S, COST_FPU_MUL_D, COST_FPU_DIV_S, COST_FPU_DIV_D,
           COST_FPU_CONVERT, COST_FPU_CVT_S_D, COST_FPU_TRIVIAL,
           COST_EXCEPTION_SYSCALL, COST_EXCEPTION_OTHER, COST_EXCEPTION_INTERRUPT);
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

static void start(void)
{
   if (!ct.configured)
      configure();
   ct.started = 1;
   clear_pipeline();
   ct.itlb[0] = ct.itlb[1] = UINT32_MAX;
   ct.fetch_page.vpn = ct.data_page.vpn = UINT32_MAX;
   open_window(0);
}

static int active(void)
{
   if (r4300emu != CORE_PURE_INTERPRETER)
      return 0;
   if (!ct.started)
      start();
   return 1;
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
   if (!active())
      return;
   sync_count();
   ++ct.vi_total;
   if (++ct.win.vi_count >= ct.window_vis)
   {
      if (ct.out)
         write_window(&ct.win, 1);
      open_window(ct.win.index + 1);
   }
}

void cpu_timing_idle_skip(uint32_t count)
{
   if (!active())
      return;
   ++ct.win.event[CT_E_IDLE_SKIP];
   ct.win.idle_count += count;
   /* Count runs at half the PClock rate; buffered writes drain meanwhile. */
   ct.now += (uint64_t)count * 2;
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

/* ---- address translation --------------------------------------------- */

/* Whether the TLB entry mapping `vaddr` asks for cached access (EntryLo C
 * field other than 2). `lut` is the page's lookup-table word, which changes
 * whenever the mapping does. */
static int mapped_page_cached(struct mapped_page *memo, uint32_t vaddr, uint32_t lut)
{
   int i;

   if (memo->vpn == vaddr >> 12 && memo->lut == lut)
      return memo->cached;
   memo->vpn = vaddr >> 12;
   memo->lut = lut;
   memo->cached = 1;
   for (i = 0; i < 32; ++i)
   {
      const tlb *e = &tlb_e[i];
      if (!tlb_entry_visible(e, g_cp0_regs[CP0_ENTRYHI_REG] & UINT32_C(0xFF)))
         continue;
      if (e->v_even && vaddr >= e->start_even && vaddr <= e->end_even)
      {
         memo->cached = e->c_even != 2;
         break;
      }
      if (e->v_odd && vaddr >= e->start_odd && vaddr <= e->end_odd)
      {
         memo->cached = e->c_odd != 2;
         break;
      }
   }
   return memo->cached;
}

/* The physical address and cacheability of an access that will succeed.
 * Returns 0 for one the interpreter is about to turn into a TLB exception,
 * which then reaches cpu_timing_exception. */
static int translate(uint32_t vaddr, int write, struct mapped_page *memo, uint32_t *paddr,
                     int *cached, int *mapped)
{
   uint32_t lut;

   *mapped = 0;
   if ((vaddr & UINT32_C(0xC0000000)) == UINT32_C(0x80000000))
   {
      *paddr = vaddr & UINT32_C(0x1FFFFFFF);
      /* kseg0 follows Config.K0 (2 = uncached); kseg1 is never cached. */
      *cached = !(vaddr & UINT32_C(0x20000000)) && (g_cp0_regs[CP0_CONFIG_REG] & 7) != 2;
      return 1;
   }
   *mapped = 1;
   lut = (write ? tlb_LUT_w : tlb_LUT_r)[vaddr >> 12];
   if (lut)
   {
      *paddr = (lut & UINT32_C(0x1FFFF000)) | (vaddr & UINT32_C(0xFFF));
      *cached = mapped_page_cached(memo, vaddr, lut);
      return 1;
   }
   /* GoldenEye's 0x7F000000 block is served straight from the cartridge by
    * the core (r4300/tlb.c) instead of through the game's own TLB handler.
    * Give it a stable pseudo-physical page so that it is cached like the
    * RDRAM pages the console would have mapped there. */
   if (!write && vaddr >= UINT32_C(0x7F000000) && vaddr < UINT32_C(0x80000000)
       && g_dev.r4300.special_rom == GOLDEN_EYE)
   {
      *paddr = UINT32_C(0x10000000) | (vaddr & UINT32_C(0x00FFFFFF));
      *cached = 1;
      return 1;
   }
   return 0;
}

/* ---- write buffer and bus -------------------------------------------- */

static void write_buffer_expire(void)
{
   unsigned done = 0, i;

   while (done < ct.write_pending && ct.write_done[done] <= ct.now)
      ++done;
   if (!done)
      return;
   for (i = done; i < ct.write_pending; ++i)
      ct.write_done[i - done] = ct.write_done[i];
   ct.write_pending -= done;
}

/* A read needs the bus: every buffered write goes out first. */
static void write_buffer_flush(void)
{
   write_buffer_expire();
   if (!ct.write_pending)
      return;
   ++ct.win.event[CT_E_WRITE_BUFFER_FLUSH];
   charge(CT_B_WRITE_BUFFER, ct.write_done[ct.write_pending - 1] - ct.now);
   ct.write_pending = 0;
}

/* Queues a write that keeps the bus for `drain` PClock once its turn comes.
 * The pipeline runs on unless all four entries are taken. */
static void write_buffer_push(unsigned drain)
{
   uint64_t begin;

   write_buffer_expire();
   if (ct.write_pending == WRITE_BUFFER_ENTRIES)
   {
      ++ct.win.event[CT_E_WRITE_BUFFER_FULL];
      charge(CT_B_WRITE_BUFFER, ct.write_done[0] - ct.now);
      write_buffer_expire();
   }
   begin = ct.write_pending ? ct.write_done[ct.write_pending - 1] : ct.now;
   ct.write_done[ct.write_pending++] = begin + drain;
}

static unsigned uncached_read_cost(uint32_t paddr, int dword, enum cpu_timing_event *event)
{
   if (paddr < UINT32_C(0x03F00000))
   {
      *event = dword ? CT_E_UNCACHED_READ_RDRAM64 : CT_E_UNCACHED_READ_RDRAM;
      return dword ? COST_UNCACHED_RDRAM64 : COST_UNCACHED_RDRAM;
   }
   if (paddr < UINT32_C(0x05000000))
   {
      *event = CT_E_UNCACHED_READ_RCP;
      return COST_UNCACHED_RCP;
   }
   if (paddr >= UINT32_C(0x1FC00000) && paddr < UINT32_C(0x1FC00800))
   {
      *event = CT_E_UNCACHED_READ_SI;
      return COST_UNCACHED_SI;
   }
   *event = CT_E_UNCACHED_READ_PI;
   return COST_UNCACHED_PI;
}

/* ---- fetch ----------------------------------------------------------- */

static void fetch_new_line(uint32_t pc)
{
   uint32_t paddr;
   int cached, mapped;

   ct.fetch_valid = 0;
   if (!translate(pc, 0, &ct.fetch_page, &paddr, &cached, &mapped))
      return;
   if (mapped)
   {
      const uint32_t vpn = pc >> 12;
      if (ct.itlb[0] != vpn && ct.itlb[1] != vpn)
      {
         ++ct.win.event[CT_E_ITLB_MISS];
         charge(CT_B_ITLB, COST_ITLB_MISS);
         ct.itlb[ct.itlb_oldest] = vpn;
         ct.itlb_oldest ^= 1;
      }
      else
         ct.itlb_oldest = ct.itlb[0] == vpn;
   }
   ct.fetch_valid = 1;
   ct.fetch_line = pc >> 5;
   ct.fetch_generation = ct.icache_generation;
   ct.fetch_cached = cached;
   if (cached)
   {
      const unsigned index = (pc >> 5) & (ICACHE_LINES - 1);
      const uint32_t tag = ((paddr >> 12) << 1) | 1;

      ++ct.win.event[CT_E_CACHED_FETCH_LINES];
      if (ct.itag[index] != tag)
      {
         ++ct.win.event[CT_E_ICACHE_MISS];
         write_buffer_flush();
         charge(CT_B_ICACHE_FILL, COST_ICACHE_FILL);
         ct.itag[index] = tag;
      }
   }
   else
      ct.fetch_cost = uncached_read_cost(paddr, 0, &ct.fetch_event);
}

static void fetch(uint32_t pc)
{
   if (!ct.fetch_valid || ct.fetch_line != pc >> 5
       || ct.fetch_generation != ct.icache_generation)
      fetch_new_line(pc);
   if (ct.fetch_valid && !ct.fetch_cached)
   {
      /* Uncached code pays a bus read for every instruction. */
      ++ct.win.event[CT_E_UNCACHED_FETCH];
      write_buffer_flush();
      charge(CT_B_UNCACHED_FETCH, ct.fetch_cost);
   }
}

/* ---- data access ----------------------------------------------------- */

/* Returns whether the access was a store into the data cache, which keeps
 * the cache busy for the next instruction. */
static int data_access(uint32_t vaddr, int store, int dword)
{
   uint32_t paddr;
   int cached, mapped;

   if (!translate(vaddr, store, &ct.data_page, &paddr, &cached, &mapped))
      return 0;
   if (cached)
   {
      const unsigned index = (vaddr >> 4) & (DCACHE_LINES - 1);
      const uint32_t tag = ((paddr >> 12) << 1) | 1;

      if (ct.prev_cached_store)
      {
         ++ct.win.event[CT_E_STORE_BUSY];
         charge(CT_B_STORE_BUSY, COST_STORE_BUSY);
      }
      ++ct.win.event[store ? CT_E_DCACHE_STORE : CT_E_DCACHE_LOAD];
      if (ct.dtag[index] != tag)
      {
         const int evicts_dirty = (ct.dtag[index] & 1) && ct.ddirty[index];

         ++ct.win.event[store ? CT_E_DCACHE_STORE_MISS : CT_E_DCACHE_LOAD_MISS];
         write_buffer_flush();
         charge(CT_B_DCACHE_FILL, COST_DCACHE_FILL);
         if (evicts_dirty)
         {
            /* The old line waits in the write buffer while the new one is
             * read, then takes the bus. */
            ++ct.win.event[CT_E_DCACHE_DIRTY_EVICT];
            write_buffer_push(COST_LINE_DRAIN);
         }
         ct.dtag[index] = tag;
         ct.ddirty[index] = 0;
      }
      if (store)
         ct.ddirty[index] = 1;
      return store;
   }
   if (store)
   {
      ++ct.win.event[CT_E_UNCACHED_WRITE];
      write_buffer_push(COST_UNCACHED_WRITE_DRAIN);
   }
   else
   {
      enum cpu_timing_event event;
      const unsigned cost = uncached_read_cost(paddr, dword, &event);

      ++ct.win.event[event];
      write_buffer_flush();
      charge(CT_B_UNCACHED_READ, cost);
   }
   return 0;
}

static void dcache_write_back(unsigned index)
{
   if ((ct.dtag[index] & 1) && ct.ddirty[index])
   {
      ++ct.win.event[CT_E_CACHE_OP_WRITEBACK];
      write_buffer_push(COST_LINE_DRAIN);
   }
   ct.ddirty[index] = 0;
}

/* CACHE: rt selects the cache (bits 1:0; 0 = instruction, 1 = data) and the
 * operation (bits 4:2). Index operations use the address's index bits only;
 * hit operations act when the addressed line holds that physical page. */
static void cache_instruction(uint32_t vaddr, unsigned selector)
{
   const unsigned operation = selector >> 2;
   const uint32_t taglo = g_cp0_regs[CP0_TAGLO_REG];
   /* TagLo: PTagLo in bits 27:8 is physical address bits 31:12, PState in
    * bits 7:6 is valid when its upper bit is set. */
   const uint32_t stored_tag = (((taglo >> 8) & UINT32_C(0xFFFFF)) << 1) | ((taglo >> 7) & 1);
   uint32_t paddr = 0, tag = 0;
   int cached, mapped;
   const int translated = translate(vaddr, 0, &ct.data_page, &paddr, &cached, &mapped);

   ++ct.win.event[CT_E_CACHE_OP];
   charge(CT_B_CACHE_OP, COST_CACHE_OP);
   if (translated)
      tag = ((paddr >> 12) << 1) | 1;

   if ((selector & 3) == 0)
   {
      const unsigned index = (vaddr >> 5) & (ICACHE_LINES - 1);
      const int hit = translated && ct.itag[index] == tag;

      switch (operation)
      {
         case 0: ct.itag[index] &= ~UINT32_C(1); break;           /* Index_Invalidate */
         case 2: ct.itag[index] = stored_tag; break;              /* Index_Store_Tag */
         case 4: if (hit) ct.itag[index] &= ~UINT32_C(1); break;  /* Hit_Invalidate */
         case 5:                                                  /* Fill */
            if (translated)
            {
               write_buffer_flush();
               charge(CT_B_ICACHE_FILL, COST_ICACHE_FILL);
               ct.itag[index] = tag;
            }
            break;
         case 6:                                                  /* Hit_Write_Back */
            if (hit)
            {
               ++ct.win.event[CT_E_CACHE_OP_WRITEBACK];
               write_buffer_push(COST_LINE_DRAIN);
            }
            break;
         default: return;                                         /* Index_Load_Tag */
      }
      ++ct.icache_generation;
   }
   else if ((selector & 3) == 1)
   {
      const unsigned index = (vaddr >> 4) & (DCACHE_LINES - 1);
      const int hit = translated && ct.dtag[index] == tag;

      switch (operation)
      {
         case 0:                                                  /* Index_Write_Back_Invalidate */
            dcache_write_back(index);
            ct.dtag[index] &= ~UINT32_C(1);
            break;
         case 2: ct.dtag[index] = stored_tag; break;              /* Index_Store_Tag */
         case 3:                                                  /* Create_Dirty_Exclusive */
            if (translated)
            {
               if (!hit)
                  dcache_write_back(index);
               ct.dtag[index] = tag;
               ct.ddirty[index] = 1;
            }
            break;
         case 4: if (hit) ct.dtag[index] &= ~UINT32_C(1); break;  /* Hit_Invalidate */
         case 5:                                                  /* Hit_Write_Back_Invalidate */
            if (hit)
            {
               dcache_write_back(index);
               ct.dtag[index] &= ~UINT32_C(1);
            }
            break;
         case 6: if (hit) dcache_write_back(index); break;        /* Hit_Write_Back */
         default: break;                                          /* Index_Load_Tag */
      }
   }
}

/* ---- floating point --------------------------------------------------- */

struct fpu_operand
{
   int zero, special, power_of_two, negative;
};

static struct fpu_operand fpu_operand(unsigned format, unsigned index)
{
   struct fpu_operand o;
   uint64_t bits, exponent, fraction, exponent_max;

   if (format == 16)
   {
      uint32_t single;
      memcpy(&single, reg_cop1_simple[index], sizeof(single));
      bits = single;
      exponent = (single >> 23) & 0xFF;
      fraction = single & UINT32_C(0x7FFFFF);
      exponent_max = 0xFF;
      o.negative = single >> 31;
   }
   else
   {
      memcpy(&bits, reg_cop1_double[index], sizeof(bits));
      exponent = (bits >> 52) & 0x7FF;
      fraction = bits & UINT64_C(0xFFFFFFFFFFFFF);
      exponent_max = 0x7FF;
      o.negative = (int)(bits >> 63);
   }
   o.zero = exponent == 0 && fraction == 0;
   /* NaN, infinity and denormals: the operation ends early, with a source
    * exception or a result known at once. */
   o.special = exponent == exponent_max || (exponent == 0 && fraction != 0);
   o.power_of_two = !o.zero && !o.special && fraction == 0;
   return o;
}

/* Extra cycles of a COP1 arithmetic instruction (format S, D, W or L). */
static unsigned fpu_latency(uint32_t op, enum cpu_timing_class *cls)
{
   const unsigned format = (op >> 21) & 31, ft = (op >> 16) & 31, fs = (op >> 11) & 31;
   const unsigned function = op & 63;
   const int real = format == 16 || format == 17;
   unsigned full = 0;
   int trivial = 0;

   *cls = CT_C_FPU_MOVE;
   if (function < 5 && real)
   {
      const struct fpu_operand a = fpu_operand(format, fs);
      const struct fpu_operand b = function == 4 ? a : fpu_operand(format, ft);
      const int early = a.zero || a.special || b.zero || b.special;

      switch (function)
      {
         case 0: case 1:
            full = COST_FPU_ADD;
            trivial = early;
            break;
         case 2:
            full = format == 16 ? COST_FPU_MUL_S : COST_FPU_MUL_D;
            trivial = early || a.power_of_two || b.power_of_two;
            break;
         case 3:
            full = format == 16 ? COST_FPU_DIV_S : COST_FPU_DIV_D;
            trivial = early;
            break;
         default:
            full = format == 16 ? COST_FPU_DIV_S : COST_FPU_DIV_D;
            trivial = a.zero || a.special || a.negative;
            break;
      }
      *cls = function < 3 ? CT_C_FPU_ADD_MUL : CT_C_FPU_DIV_SQRT;
   }
   else if ((function >= 8 && function < 16) || function == 36 || function == 37)
   {
      full = COST_FPU_CONVERT;
      *cls = CT_C_FPU_CONVERT;
   }
   else if (function == 32 || function == 33)
   {
      *cls = CT_C_FPU_CONVERT;
      if (real)
         full = function == 32 && format == 17 ? COST_FPU_CVT_S_D : 0;
      else
      {
         /* From a fixed-point word or long; zero converts at once. */
         uint64_t integer = 0;
         if (format == 20)
            memcpy(&integer, reg_cop1_simple[fs], 4);
         else
            memcpy(&integer, reg_cop1_double[fs], 8);
         full = COST_FPU_CONVERT;
         trivial = integer == 0;
      }
   }
   if (trivial && full > COST_FPU_TRIVIAL)
   {
      ++ct.win.event[CT_E_FPU_TRIVIAL];
      return COST_FPU_TRIVIAL;
   }
   return full;
}

/* ---- instruction ------------------------------------------------------ */

static void execute(uint32_t op)
{
   const unsigned opcode = op >> 26, rs = (op >> 21) & 31, rt = (op >> 16) & 31;
   const unsigned function = op & 63;
   const uint32_t address = (uint32_t)reg[rs] + (uint32_t)(int32_t)(int16_t)op;
   enum cpu_timing_class cls = CT_C_ALU;
   /* The load interlock compares the previous load's target with this
    * instruction's rs and rt fields, used as sources or not. J, JAL and the
    * floating-point formats are the exceptions. */
   int rs_field = (int)rs, rt_field = (int)rt;
   int fpu_use_a = NO_REGISTER, fpu_use_b = NO_REGISTER;
   int gpr_load = 0, fpr_load = NO_REGISTER, fpu_result = NO_REGISTER;
   int likely = 0, load = 0, store = 0, dword = 0, cache_op = 0, cached_store = 0;
   unsigned latency = 0;
   enum cpu_timing_bucket latency_bucket = CT_B_MULT_DIV;

   switch (opcode)
   {
      case 0:
         switch (function)
         {
            case 8: case 9: cls = CT_C_BRANCH; break;
            case 12: case 13: cls = CT_C_TRAP; break;
            case 24: case 25: cls = CT_C_MULT; latency = COST_MULT; break;
            case 28: case 29: cls = CT_C_MULT; latency = COST_DMULT; break;
            case 26: case 27: cls = CT_C_DIV; latency = COST_DIV; break;
            case 30: case 31: cls = CT_C_DIV; latency = COST_DDIV; break;
            default: break;
         }
         break;
      case 1:
         if (rt < 4 || (rt >= 16 && rt < 20))
         {
            cls = CT_C_BRANCH;
            likely = (rt & 2) != 0;
         }
         break;
      case 2: case 3:
         cls = CT_C_BRANCH;
         rs_field = rt_field = NO_REGISTER;
         break;
      case 4: case 5: case 6: case 7:
         cls = CT_C_BRANCH;
         break;
      case 20: case 21: case 22: case 23:
         cls = CT_C_BRANCH;
         likely = 1;
         break;
      case 16:
         cls = CT_C_COP0;
         if (rs == 0 || rs == 1)
            gpr_load = (int)rt;   /* a CP0 read is bypassed like a load */
         else if (rs == 4 || rs == 5)
         {
            ++ct.win.event[CT_E_MTC0];
            latency = COST_MTC0;
            latency_bucket = CT_B_COP0;
         }
         break;
      case 17:
         rs_field = NO_REGISTER;
         if (rs == 8)
         {
            cls = CT_C_BRANCH;
            likely = (rt & 2) != 0;
            rt_field = NO_REGISTER;
         }
         else if (rs < 8)
         {
            cls = CT_C_FPU_MOVE;
            if (rs < 2)
               fpu_use_a = (int)((op >> 11) & 31);
         }
         else
         {
            rt_field = NO_REGISTER;
            fpu_use_a = (int)((op >> 11) & 31);
            fpu_use_b = (int)rt;
            if (function < 48)
               fpu_result = (int)((op >> 6) & 31);
            cls = CT_C_FPU_MOVE;
            if (g_cp0_regs[CP0_STATUS_REG] & CP0_STATUS_CU1)
               latency = fpu_latency(op, &cls);
            latency_bucket = CT_B_FPU;
         }
         break;
      case 26: case 27: case 52: case 55:
         dword = 1;
         /* fall through */
      case 32: case 33: case 34: case 35: case 36: case 37: case 38: case 39: case 48:
         cls = CT_C_LOAD;
         load = 1;
         gpr_load = (int)rt;
         break;
      case 53:
         dword = 1;
         /* fall through */
      case 49:
         cls = CT_C_LOAD;
         load = 1;
         rt_field = NO_REGISTER;
         fpr_load = (int)rt;
         break;
      case 44: case 45: case 63:
         dword = 1;
         /* fall through */
      case 40: case 41: case 42: case 43: case 46:
         cls = CT_C_STORE;
         store = 1;
         break;
      case 60:
         dword = 1;
         /* fall through */
      case 56:
         cls = CT_C_STORE;
         store = llbit != 0;
         break;
      case 61:
         dword = 1;
         /* fall through */
      case 57:
         cls = CT_C_STORE;
         store = 1;
         rt_field = NO_REGISTER;
         fpu_use_a = (int)rt;
         break;
      case 47:
         cls = CT_C_CACHE;
         cache_op = 1;
         break;
      case 18: case 19: case 28: case 29: case 30: case 31:
      case 50: case 51: case 54: case 58: case 59: case 62:
         cls = CT_C_TRAP;
         break;
      default:
         break;
   }

   if ((ct.prev_gpr_load && (rs_field == ct.prev_gpr_load || rt_field == ct.prev_gpr_load))
       || (ct.prev_fpr_load != NO_REGISTER
           && (fpu_use_a == ct.prev_fpr_load || fpu_use_b == ct.prev_fpr_load)))
   {
      ++ct.win.event[CT_E_LOAD_INTERLOCK];
      charge(CT_B_LOAD_INTERLOCK, COST_LOAD_INTERLOCK);
   }
   if (ct.prev_fpu_result != NO_REGISTER
       && (fpu_use_a == ct.prev_fpu_result || fpu_use_b == ct.prev_fpu_result))
   {
      ++ct.win.event[CT_E_FPU_INTERLOCK];
      charge(CT_B_FPU_INTERLOCK, COST_FPU_INTERLOCK);
   }

   if (load || store)
      cached_store = data_access(address, store, dword);
   else if (cache_op)
      cache_instruction(address, rt);
   if (latency)
      charge(latency_bucket, latency);

   ct.prev_gpr_load = gpr_load;
   ct.prev_fpr_load = fpr_load;
   ct.prev_fpu_result = fpu_result;
   ct.prev_cached_store = cached_store;
   ct.prev_likely = likely;

   ++ct.win.class_instructions[cls];
   ct.win.class_pclock[cls] += ct.execute_pclock;
}

/* One block of the within-window CPI histogram. */
static void block_step(void)
{
   uint64_t bin;

   if (++ct.block_instructions < CPU_TIMING_BLOCK_INSTRUCTIONS)
      return;
   /* (CPI - 1) * 8, rounded down. */
   bin = (ct.block_pclock - ct.block_instructions) * 8 / ct.block_instructions;
   if (bin >= CPU_TIMING_CPI_BINS)
      bin = CPU_TIMING_CPI_BINS - 1;
   ++ct.win.block_cpi_hist[bin];
   ct.block_instructions = ct.block_pclock = 0;
}

void cpu_timing_instruction(uint32_t pc, uint32_t op)
{
   if (!active())
      return;

   /* A likely branch that was not taken skipped its delay slot, which the
    * pipeline still spends a cycle on. */
   if (ct.prev_likely && pc == ct.prev_pc + 8)
   {
      ++ct.win.nullified;
      charge(CT_B_NULLIFIED, 1);
      clear_pipeline();
      block_step();
   }

   ++ct.win.instructions;
   ct.in_execute = 0;
   fetch(pc);
   ct.in_execute = 1;
   ct.execute_pclock = 0;
   charge(CT_B_BASE, 1);
   execute(op);
   ct.in_execute = 0;
   ct.prev_pc = pc;
   block_step();
}

void cpu_timing_exception(void)
{
   unsigned cost = COST_EXCEPTION_OTHER;
   enum cpu_timing_event event = CT_E_EXCEPTION_OTHER;

   if (!active())
      return;
   switch (g_cp0_regs[CP0_CAUSE_REG] & CP0_CAUSE_EXCCODE_MASK)
   {
      case CP0_CAUSE_EXCCODE_INT:
         cost = COST_EXCEPTION_INTERRUPT;
         event = CT_E_EXCEPTION_INTERRUPT;
         break;
      case CP0_CAUSE_EXCCODE_MOD:
      case CP0_CAUSE_EXCCODE_TLBL:
      case CP0_CAUSE_EXCCODE_TLBS:
         event = CT_E_EXCEPTION_TLB;
         break;
      case CP0_CAUSE_EXCCODE_SYS:
      case CP0_CAUSE_EXCCODE_BP:
         cost = COST_EXCEPTION_SYSCALL;
         event = CT_E_EXCEPTION_SYSCALL_BREAK;
         break;
      default:
         break;
   }
   ++ct.win.event[event];
   ct.in_execute = 0;
   charge(CT_B_EXCEPTION, cost);
   clear_pipeline();
}

#endif /* CPU_TIMING_INSTRUMENT */
