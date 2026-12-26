/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - cpu_time_model.c                                        *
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

/* The VR4300 cost model; see cpu_time_model.h. docs/CPU_TIMING_INSTRUMENT.md
 * gives the source of every number.
 *
 * Everything the model needs it reads before the engine executes the
 * instruction: register values for the effective address and the FPU
 * operands, the TLB lookup tables for the physical page. Of the machine it
 * writes only COP0 Count, in cpu_time_fold. */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "api/callbacks.h"
#include "api/m64p_types.h"
#include "bjit/bjit.h"
#include "cp0_private.h"
#include "cp1_private.h"
#include "cpu_time_model.h"
#include "cpu_time_private.h"
#include "cpu_timing_instrument.h"
#include "main/device.h"
#include "main/main.h"
#include "main/rom.h"
#include "main/savestates.h"
#include "r4300.h"
#include "tlb.h"

#define ICACHE_LINES CPU_TIME_ICACHE_LINES
#define DCACHE_LINES CPU_TIME_DCACHE_LINES
#define WRITE_BUFFER_ENTRIES CPU_TIME_WRITE_BUFFER
#define NO_REGISTER CPU_TIME_NO_REGISTER
/* A parameter above this is a mistake, not a cost. */
#define PARAMETER_LIMIT UINT32_C(1000000)

static const char *const parameter_names[CPU_TIME_P_COUNT] = {
#define X(name, nominal) #name,
   CPU_TIME_PARAMETERS(X)
#undef X
};

static const uint32_t nominal_costs[CPU_TIME_P_COUNT] = {
#define X(name, nominal) nominal,
   CPU_TIME_PARAMETERS(X)
#undef X
};

struct cpu_time_settings cpu_time_settings = {
   0,
   {
#define X(name, nominal) nominal,
      CPU_TIME_PARAMETERS(X)
#undef X
   }
};
struct cpu_time_totals cpu_time_totals;
int cpu_time_driving;
int cpu_time_active;
uint32_t (*cpu_time_bus_wait)(enum cpu_bus_access kind, uint32_t paddr, uint32_t bytes, uint32_t ahead);

#define COST(name) (cpu_time_settings.cost[CPU_TIME_P_##name])

struct cpu_time_state cpu_time_state;
#define cm cpu_time_state

static void charge(enum cpu_timing_bucket bucket, uint64_t pclock)
{
   (void)bucket;
   cm.now += pclock;
   CPU_TIMING_OBSERVE_CHARGE(bucket, pclock);
}

static void clear_pipeline(void)
{
   cm.pipe.gpr_load = 0;
   cm.pipe.fpr_load = NO_REGISTER;
   cm.pipe.fpu_result = NO_REGISTER;
   cm.pipe.flags = 0;
}

/* ---- settings ---------------------------------------------------------- */

const char *cpu_time_parameter_name(unsigned index)
{
   return index < CPU_TIME_P_COUNT ? parameter_names[index] : NULL;
}

static void set_table(uint32_t *cost, const char *name)
{
   memcpy(cost, nominal_costs, sizeof(nominal_costs));
   if (!strcmp(name, "low"))
   {
      /* The bottom of each measured or derived range, and no time for the
       * two stalls no console test has measured. */
      cost[CPU_TIME_P_icache_fill] = 46;
      cost[CPU_TIME_P_dcache_fill] = 38;
      cost[CPU_TIME_P_line_drain] = 0;
      cost[CPU_TIME_P_uncached_write_drain] = 0;
      cost[CPU_TIME_P_store_busy] = 0;
   }
   else if (!strcmp(name, "high"))
   {
      /* The top of each range, and every write-back of a dirty line
       * stalling the pipeline for its bus transfer. */
      cost[CPU_TIME_P_icache_fill] = 52;
      cost[CPU_TIME_P_dcache_fill] = 42;
      cost[CPU_TIME_P_writeback_stall] = 40;
   }
}

/* Applies a comma-separated list of table names and name=value items. */
static int apply_list(uint32_t *cost, const char *list, const char *source,
                      char *error, size_t error_size)
{
   while (*list)
   {
      const size_t length = strcspn(list, ",");
      const char *equals = memchr(list, '=', length);
      const size_t name_length = equals ? (size_t)(equals - list) : length;
      unsigned i;

      if (!equals && ((length == 7 && !memcmp(list, "nominal", 7))
                      || (length == 3 && !memcmp(list, "low", 3))
                      || (length == 4 && !memcmp(list, "high", 4))))
         set_table(cost, length == 3 ? "low" : length == 4 ? "high" : "nominal");
      else
      {
         uint64_t value = 0;
         const char *digit = equals ? equals + 1 : list + length;
         const char *const end = list + length;

         for (i = 0; i < CPU_TIME_P_COUNT; ++i)
            if (strlen(parameter_names[i]) == name_length
                && !memcmp(parameter_names[i], list, name_length))
               break;
         if (i == CPU_TIME_P_COUNT || digit == end)
         {
            snprintf(error, error_size, "%s: cannot read \"%.*s\"", source, (int)length, list);
            return 0;
         }
         for (; digit < end; ++digit)
         {
            if (*digit < '0' || *digit > '9' || value > PARAMETER_LIMIT)
            {
               snprintf(error, error_size, "%s: cannot read \"%.*s\"", source, (int)length, list);
               return 0;
            }
            value = value * 10 + (uint64_t)(*digit - '0');
         }
         if (value > PARAMETER_LIMIT)
         {
            snprintf(error, error_size, "%s: \"%.*s\" is over %u", source, (int)length, list,
                     (unsigned)PARAMETER_LIMIT);
            return 0;
         }
         cost[i] = (uint32_t)value;
      }
      list += length;
      if (*list == ',')
         ++list;
   }
   return 1;
}

const char *cpu_time_resolve(const char *variable, int option)
{
#ifdef BJIT_NATIVE_BACKEND
   if (option && (!variable || !*variable || !strcmp(variable, "0")))
      return "1";
#else
   (void)option;
#endif
   return variable;
}

int cpu_time_configure(const char *setting, char *error, size_t error_size)
{
   uint32_t cost[CPU_TIME_P_COUNT];
   int ok = 1;

   if (error_size)
      error[0] = '\0';
   memcpy(cost, nominal_costs, sizeof(cost));
#ifdef CPU_TIME_BUILD_COSTS
   ok = apply_list(cost, CPU_TIME_BUILD_COSTS, "build value CPU_TIME_COSTS", error, error_size);
#endif
   cpu_time_settings.requested = 0;
   if (ok)
      memcpy(cpu_time_settings.cost, cost, sizeof(cost));
   if (ok && setting && *setting && strcmp(setting, "0"))
   {
      if (strcmp(setting, "1"))
         ok = apply_list(cost, setting, "PARALLEL_N64_CPU_TIME", error, error_size);
      if (ok)
      {
         memcpy(cpu_time_settings.cost, cost, sizeof(cost));
         cpu_time_settings.requested = 1;
      }
   }
   memset(&cpu_time_totals, 0, sizeof(cpu_time_totals));
   cm.now = cm.folded = cm.uncharged = 0;
   /* The chunk comes and goes with the switch, here, so that the size of a
    * state is known from content load on. */
   savestate_cpu_time_get = cpu_time_settings.requested ? cpu_time_savestate_write : NULL;
   savestate_cpu_time_set = cpu_time_settings.requested ? cpu_time_savestate_load : NULL;
   return ok;
}

void cpu_time_describe(char *out, size_t size)
{
   size_t used = 0;
   unsigned i;

   if (size)
      out[0] = '\0';
   for (i = 0; i < CPU_TIME_P_COUNT && used < size; ++i)
   {
      const int n = snprintf(out + used, size - used, "%s%s=%u", i ? " " : "",
                             parameter_names[i], (unsigned)cpu_time_settings.cost[i]);
      if (n < 0)
         break;
      used += (size_t)n;
   }
}

uint32_t cpu_time_parameter_digest(void)
{
   /* FNV-1a over the values, each as four little-endian bytes. */
   uint32_t h = UINT32_C(0x811C9DC5);
   unsigned i, b;

   for (i = 0; i < CPU_TIME_P_COUNT; ++i)
      for (b = 0; b < 4; ++b)
         h = (h ^ ((cpu_time_settings.cost[i] >> (8 * b)) & 0xFF)) * UINT32_C(0x01000193);
   return h;
}

unsigned int cpu_time_engine(unsigned int emumode)
{
   if (!cpu_time_settings.requested || emumode == CORE_PURE_INTERPRETER)
      return emumode;
   return R4300_EMUMODE_BLOCK_JIT;
}

unsigned int cpu_time_count_step(void)
{
   return cpu_time_driving ? 1 : count_per_op;
}

uint64_t cpu_time_instructions_passed(void)
{
   return cpu_time_totals.instructions + cpu_time_totals.idle_pclock;
}

static void forget_state(void)
{
   const uint64_t now = (cm.now + 1) & ~UINT64_C(1), uncharged = cm.uncharged + (now - cm.now);
   unsigned i;

   memset(&cm, 0, sizeof(cm));
   cm.now = cm.folded = now;
   cm.uncharged = uncharged;
   clear_pipeline();
   for (i = 0; i < DCACHE_LINES; ++i)
      cm.dtag[i] = CPU_TIME_DTAG(0, 0);
   cm.itlb[0] = cm.itlb[1] = cm.fetch_vpn = cm.fetch_other = UINT32_MAX;
   memset(cm.data_pages, 0xFF, sizeof(cm.data_pages));
   for (i = 0; i < CPU_TIME_MAPPED_PAGES; ++i)
      cm.pages[i].vpn = UINT32_MAX;
}

void cpu_time_poweron(void)
{
   forget_state();
   cpu_time_driving = cpu_time_settings.requested && r4300emu == CORE_PURE_INTERPRETER;
   cpu_time_active = cpu_time_driving;
#ifdef CPU_TIMING_INSTRUMENT
   /* Watching only: the pure interpreter reports every instruction. The
    * block JIT reports the ones it runs inline only when the model drives. */
   if (r4300emu == CORE_PURE_INTERPRETER && !r4300_block_jit)
      cpu_time_active = 1;
#endif
}

static void total_pclock(void)
{
   cpu_time_totals.pclock = cm.now - cm.uncharged;
}

void cpu_time_log_session(void)
{
   const uint64_t charged = cm.now - cm.uncharged;
   const uint64_t steps = cpu_time_totals.instructions + cpu_time_totals.nullified;

   if (!cpu_time_driving)
      return;
   /* Per charged instruction, as CountPerOp charges: an executed one or a
    * nullified slot. 2 x CountPerOp is the flat charge on the same scale. */
   DebugMessage(M64MSG_INFO, "CPU time: %llu instructions, %llu nullified slots, %llu PClock "
         "(%.4f per charged instruction), %llu PClock idle.",
         (unsigned long long)cpu_time_totals.instructions,
         (unsigned long long)cpu_time_totals.nullified, (unsigned long long)charged,
         steps ? (double)charged / (double)steps : 0.0,
         (unsigned long long)cpu_time_totals.idle_pclock);
   if (cpu_time_totals.bus_accesses)
      DebugMessage(M64MSG_INFO, "CPU time: %llu bus accesses waited %llu PClock, the furthest %u ahead of the master clock.",
            (unsigned long long)cpu_time_totals.bus_accesses, (unsigned long long)cpu_time_totals.bus_wait,
            (unsigned)cpu_time_totals.bus_ahead);
}

void cpu_time_fold(void)
{
   const uint64_t pending = cm.now - cm.folded;

   g_cp0_regs[CP0_COUNT_REG] += (uint32_t)(pending >> 1);
   cm.folded += pending & ~UINT64_C(1);
   total_pclock();
}

void cpu_time_pass(uint64_t pclock)
{
   cm.now += pclock;
   cm.uncharged += pclock;
}

void cpu_time_idle_skip(uint32_t count)
{
   /* Count runs at half the PClock rate; buffered writes drain meanwhile. */
   const uint64_t pclock = (uint64_t)count * 2;

   CPU_TIMING_OBSERVE_IDLE_SKIP(count);
   cpu_time_totals.idle_pclock += pclock;
   cm.now += pclock;
   cm.uncharged += pclock;
   /* The interpreter added `count` to Count itself. */
   if (cpu_time_driving)
      cm.folded += pclock;
}

/* For idle_yield.c: the model before a turn of a loop, without `pages`,
 * which only remembers lookups. */
static struct
{
   struct cpu_time_state state;
   uint64_t instructions, nullified, bus_accesses;
} turn_start;

static void write_buffer_expire(void);

void cpu_time_turn_begin(void)
{
   write_buffer_expire();
   memcpy(&turn_start.state, &cm, offsetof(struct cpu_time_state, pages));
   turn_start.instructions = cpu_time_totals.instructions;
   turn_start.nullified = cpu_time_totals.nullified;
   turn_start.bus_accesses = cpu_time_totals.bus_accesses;
}

int cpu_time_turn_end(struct cpu_time_turn *turn)
{
   const struct cpu_time_state *const was = &turn_start.state;
   unsigned i;

   write_buffer_expire();
   turn->pclock = cm.now - was->now;
   turn->instructions = cpu_time_totals.instructions - turn_start.instructions;
   turn->nullified = cpu_time_totals.nullified - turn_start.nullified;
   if (cpu_time_totals.bus_accesses != turn_start.bus_accesses
         || memcmp(&cm.pipe, &was->pipe, sizeof(cm.pipe))
         || cm.fetch.line != was->fetch.line || cm.fetch.valid != was->fetch.valid
         || cm.fetch.cached != was->fetch.cached || cm.fetch_cost != was->fetch_cost
         || memcmp(cm.itlb, was->itlb, sizeof(cm.itlb)) || cm.itlb_oldest != was->itlb_oldest
         || cm.write_pending != was->write_pending
         || memcmp(cm.itag, was->itag, sizeof(cm.itag))
         || memcmp(cm.dtag, was->dtag, sizeof(cm.dtag))
         || memcmp(cm.ddirty, was->ddirty, sizeof(cm.ddirty)))
      return 0;
   for (i = 0; i < cm.write_pending; ++i)
      if (cm.write_done[i] - cm.now != was->write_done[i] - was->now)
         return 0;
   return 1;
}

void cpu_time_turns_run(const struct cpu_time_turn *turn, uint64_t turns)
{
   unsigned i;

   CPU_TIMING_OBSERVE_IDLE_SKIP(turns * turn->pclock / 2);
   cpu_time_totals.instructions += turns * turn->instructions;
   cpu_time_totals.nullified += turns * turn->nullified;
   cm.now += turns * turn->pclock;
   cm.folded += (cm.now - cm.folded) & ~UINT64_C(1);
   for (i = 0; i < cm.write_pending; ++i)
      cm.write_done[i] += turns * turn->pclock;
}

/* For run_idle_private (interrupt.c). The loop is pure_interp.c's
 * name##_IDLE: a pass skips to within three ticks of the event, or, closer
 * than that, runs the branch and its slot and checks. */
int cpu_time_idle_laps(uint32_t pc, uint32_t interval, struct cpu_time_lap lap[2])
{
   const uint32_t slot = pc + 4, base = COST(base);
   uint32_t tag[2], left_over;
   unsigned passes;

   if (cm.now - cm.folded > 1 || cm.pipe.gpr_load || cm.pipe.fpr_load != NO_REGISTER
       || cm.pipe.fpu_result != NO_REGISTER || cm.pipe.flags || cm.pipe.pc != slot
       || !cm.fetch.valid || !cm.fetch.cached || cm.fetch.line != slot >> 5
       || (pc & UINT32_C(0xE0000000)) != UINT32_C(0x80000000)
       || !cpu_time_code_line(pc, &tag[0]) || !cpu_time_code_line(slot, &tag[1])
       || cm.itag[(pc >> 5) & (ICACHE_LINES - 1)] != tag[0]
       || cm.itag[(slot >> 5) & (ICACHE_LINES - 1)] != tag[1])
      return 0;
   for (left_over = 0; left_over < 2; ++left_over)
   {
      struct cpu_time_lap l = { 0, 0, 0, left_over };

      for (passes = 0; ; ++passes)
      {
         if (passes == 16)
            return 0;
         l.left_over += base;   /* the branch */
         ++l.instructions;
         l.ticks += l.left_over >> 1;
         l.left_over &= 1;
         if ((int32_t)(interval - l.ticks) > 3)
         {
            const uint32_t skip = (interval - l.ticks) & ~UINT32_C(3);
            l.ticks += skip;
            l.skipped += skip;
            continue;
         }
         l.left_over += base;   /* its slot */
         ++l.instructions;
         l.ticks += l.left_over >> 1;
         l.left_over &= 1;
         if ((int32_t)(l.ticks - interval) >= 0)
            break;
      }
      lap[left_over] = l;
   }
   return 1;
}

unsigned cpu_time_left_over(void)
{
   return (unsigned)(cm.now - cm.folded);
}

uint32_t cpu_time_idle_run(const struct cpu_time_lap lap[2], unsigned count)
{
   uint32_t ticks = 0;

   while (count--)
   {
      const struct cpu_time_lap *l = &lap[cm.now - cm.folded];

      ticks += l->ticks;
      cm.folded += 2 * (uint64_t)l->ticks;
      cm.now = cm.folded + l->left_over;
      cm.uncharged += 2 * (uint64_t)l->skipped;
      cpu_time_totals.idle_pclock += 2 * (uint64_t)l->skipped;
      cpu_time_totals.instructions += l->instructions;
   }
   return ticks;
}

/* ---- address translation --------------------------------------------- */

/* Whether the TLB entry mapping `vaddr` asks for cached access (EntryLo C
 * field other than 2). `lut` is the page's lookup-table word. */
static int mapped_page_cached(uint32_t vaddr, uint32_t lut)
{
   struct cpu_time_mapped_page *const memo = &cm.pages[(vaddr >> 12) % CPU_TIME_MAPPED_PAGES];
   int i;

   if (memo->vpn == vaddr >> 12 && memo->lut == lut && memo->generation == tlb_mapping_generation)
      return memo->cached;
   memo->vpn = vaddr >> 12;
   memo->lut = lut;
   memo->generation = tlb_mapping_generation;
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

/* Where an access goes. Small enough to be returned in a register. */
struct place
{
   uint32_t paddr;
   uint8_t known;    /* 0: the engine is about to turn the access into a TLB
                      * exception, which then reaches cpu_time_exception */
   uint8_t cached;
   uint8_t mapped;   /* through the TLB */
};

static struct place translate_mapped(uint32_t vaddr, int write)
{
   struct place at = { 0, 0, 0, 1 };
   const uint32_t lut = (write ? tlb_LUT_w : tlb_LUT_r)[vaddr >> 12];

   if (lut)
   {
      at.paddr = (lut & UINT32_C(0x1FFFF000)) | (vaddr & UINT32_C(0xFFF));
      at.cached = mapped_page_cached(vaddr, lut) != 0;
      at.known = 1;
      return at;
   }
   /* GoldenEye's 0x7F000000 block is served straight from the cartridge by
    * the core (r4300/tlb.c) instead of through the game's own TLB handler.
    * Give it a stable pseudo-physical page so that it is cached like the
    * RDRAM pages the console would have mapped there. */
   if (!write && vaddr >= UINT32_C(0x7F000000) && vaddr < UINT32_C(0x80000000)
       && g_dev.r4300.special_rom == GOLDEN_EYE)
   {
      at.paddr = UINT32_C(0x10000000) | (vaddr & UINT32_C(0x00FFFFFF));
      at.cached = at.known = 1;
   }
   return at;
}

/* Nearly every access is to kseg0, and this runs for each one the block
 * JIT's own tests do not settle. */
static inline struct place translate(uint32_t vaddr, int write)
{
   struct place at = { 0, 1, 0, 0 };

   if ((vaddr & UINT32_C(0xC0000000)) != UINT32_C(0x80000000))
      return translate_mapped(vaddr, write);
   at.paddr = vaddr & UINT32_C(0x1FFFFFFF);
   /* kseg0 follows Config.K0 (2 = uncached); kseg1 is never cached. */
   at.cached = !(vaddr & UINT32_C(0x20000000)) && (g_cp0_regs[CP0_CONFIG_REG] & 7) != 2;
   return at;
}

/* ---- write buffer and bus -------------------------------------------- */

#define RDRAM_SPACE_END UINT32_C(0x03F00000)

/* Whether cpu_time_bus_wait is asked about an access to `paddr`. */
static int asks_bus(uint32_t paddr)
{
   return cpu_time_bus_wait && cpu_time_driving && paddr < RDRAM_SPACE_END;
}

/* What the access takes beyond its own time, given that it gets the bus at
 * `start` in model time. */
static uint32_t bus_wait(enum cpu_bus_access kind, uint32_t paddr, uint32_t bytes, uint64_t start)
{
   uint32_t ahead, wait;

   if (!asks_bus(paddr))
      return 0;
   /* Count, and with it the master clock, has received `folded`. */
   ahead = (uint32_t)(start - cm.folded);
   wait = cpu_time_bus_wait(kind, paddr & ~(bytes - 1), bytes, ahead);
   ++cpu_time_totals.bus_accesses;
   cpu_time_totals.bus_wait += wait;
   if (ahead > cpu_time_totals.bus_ahead)
      cpu_time_totals.bus_ahead = ahead;
   return wait;
}

/* The bytes a load or store transfers, from its opcode. */
static uint32_t access_bytes(uint32_t op, int dword)
{
   if (dword)
      return 8;
   switch (op >> 26)
   {
      case 32: case 36: case 40: return 1;   /* LB, LBU, SB */
      case 33: case 37: case 41: return 2;   /* LH, LHU, SH */
      default: return 4;
   }
}

static void write_buffer_expire(void)
{
   unsigned done = 0, i;

   while (done < cm.write_pending && cm.write_done[done] <= cm.now)
      ++done;
   if (!done)
      return;
   for (i = done; i < cm.write_pending; ++i)
      cm.write_done[i - done] = cm.write_done[i];
   cm.write_pending -= done;
}

/* A read needs the bus: every buffered write goes out first. */
static void write_buffer_flush(void)
{
   write_buffer_expire();
   if (!cm.write_pending)
      return;
   CPU_TIMING_OBSERVE_EVENT(CT_E_WRITE_BUFFER_FLUSH);
   charge(CT_B_WRITE_BUFFER, cm.write_done[cm.write_pending - 1] - cm.now);
   cm.write_pending = 0;
}

/* Queues a write that keeps the bus for `drain` PClock, and what the bus
 * adds, once its turn comes. The pipeline runs on unless all four entries
 * are taken. */
static void write_buffer_push(enum cpu_bus_access kind, uint32_t paddr, uint32_t bytes, unsigned drain)
{
   uint64_t begin;

   write_buffer_expire();
   if (cm.write_pending == WRITE_BUFFER_ENTRIES)
   {
      CPU_TIMING_OBSERVE_EVENT(CT_E_WRITE_BUFFER_FULL);
      charge(CT_B_WRITE_BUFFER, cm.write_done[0] - cm.now);
      write_buffer_expire();
   }
   begin = cm.write_pending ? cm.write_done[cm.write_pending - 1] : cm.now;
   cm.write_done[cm.write_pending++] = begin + drain + bus_wait(kind, paddr, bytes, begin);
}

/* A read of an RDRAM line or word, with the write buffer empty. */
static void bus_read(enum cpu_timing_bucket bucket, enum cpu_bus_access kind, uint32_t paddr, uint32_t bytes, unsigned cost)
{
   charge(bucket, (uint64_t)cost + bus_wait(kind, paddr, bytes, cm.now));
}

/* The line of `bytes` at `paddr` leaves its cache: to the write buffer, or,
 * with the writeback_stall parameter set, straight to the bus with the
 * pipeline waiting for it (after whatever is buffered). */
static void line_write_back(uint32_t paddr, uint32_t bytes)
{
   if (COST(writeback_stall))
   {
      write_buffer_flush();
      charge(CT_B_WRITE_BUFFER, (uint64_t)COST(writeback_stall) + bus_wait(CPU_BUS_LINE_WRITE, paddr, bytes, cm.now));
   }
   else
      write_buffer_push(CPU_BUS_LINE_WRITE, paddr, bytes, asks_bus(paddr) ? COST(line_drain_open) : COST(line_drain));
}

static void icache_fill(uint32_t paddr)
{
   write_buffer_flush();
   bus_read(CT_B_ICACHE_FILL, CPU_BUS_ICACHE_FILL, paddr, 32, asks_bus(paddr) ? COST(icache_fill_open) : COST(icache_fill));
}

static void dcache_fill(uint32_t paddr)
{
   write_buffer_flush();
   bus_read(CT_B_DCACHE_FILL, CPU_BUS_DCACHE_FILL, paddr, 16, asks_bus(paddr) ? COST(dcache_fill_open) : COST(dcache_fill));
}

/* The address of the line a data cache tag names. */
static uint32_t dcache_line_address(unsigned index)
{
   return CPU_TIME_DTAG_PAGE(cm.dtag[index]) << 12 | (index << 4 & 0xFFF);
}

static unsigned uncached_read_cost(uint32_t paddr, int dword, enum cpu_timing_event *event)
{
   if (paddr < RDRAM_SPACE_END)
   {
      *event = dword ? CT_E_UNCACHED_READ_RDRAM64 : CT_E_UNCACHED_READ_RDRAM;
      return dword ? COST(uncached_rdram64) : COST(uncached_rdram);
   }
   if (paddr < UINT32_C(0x05000000))
   {
      *event = CT_E_UNCACHED_READ_RCP;
      return COST(uncached_rcp);
   }
   if (paddr >= UINT32_C(0x1FC00000) && paddr < UINT32_C(0x1FC00800))
   {
      *event = CT_E_UNCACHED_READ_SI;
      return COST(uncached_si);
   }
   *event = CT_E_UNCACHED_READ_PI;
   return COST(uncached_pi);
}

/* ---- fetch ----------------------------------------------------------- */

static void fetch_new_line(uint32_t pc)
{
   const struct place at = translate(pc, 0);

   cm.fetch.valid = 0;
   if (!at.known)
      return;
   if (at.mapped)
   {
      const uint32_t vpn = pc >> 12;
      if (cm.itlb[0] != vpn && cm.itlb[1] != vpn)
      {
         CPU_TIMING_OBSERVE_EVENT(CT_E_ITLB_MISS);
         charge(CT_B_ITLB, COST(itlb_miss));
         cm.itlb[cm.itlb_oldest] = vpn;
         cm.itlb_oldest ^= 1;
      }
      else
         cm.itlb_oldest = cm.itlb[0] == vpn;
      if (cm.fetch_generation != tlb_mapping_generation)
         cm.fetch_vpn = cm.fetch_other = UINT32_MAX;
      if (cm.fetch_vpn != vpn)
         cm.fetch_other = cm.fetch_vpn;   /* the two pages used last are the two it holds */
      cm.fetch_vpn = at.cached ? vpn : UINT32_MAX;
      cm.fetch_generation = tlb_mapping_generation;
   }
   cm.fetch.valid = 1;
   cm.fetch.line = pc >> 5;
   cm.fetch.cached = at.cached;
   cm.fetch_cost = 0;
   if (at.cached)
   {
      const unsigned index = (pc >> 5) & (ICACHE_LINES - 1);
      const uint32_t tag = ((at.paddr >> 12) << 1) | 1;

      CPU_TIMING_OBSERVE_EVENT(CT_E_CACHED_FETCH_LINES);
      if (cm.itag[index] != tag)
      {
         CPU_TIMING_OBSERVE_EVENT(CT_E_ICACHE_MISS);
         icache_fill(at.paddr);
         cm.itag[index] = tag;
      }
   }
   else
   {
      enum cpu_timing_event event;
      cm.fetch_cost = uncached_read_cost(at.paddr, 0, &event);
   }
}

static void fetch(uint32_t pc)
{
   if (!cm.fetch.valid || cm.fetch.line != pc >> 5)
      fetch_new_line(pc);
   if (cm.fetch.valid && !cm.fetch.cached)
   {
      /* Uncached code pays a bus read for every instruction. */
      CPU_TIMING_OBSERVE_EVENT(CT_E_UNCACHED_FETCH);
      const struct place at = translate(pc, 0);

      write_buffer_flush();
      bus_read(CT_B_UNCACHED_FETCH, CPU_BUS_READ, at.known ? at.paddr : UINT32_MAX, 4, cm.fetch_cost);
   }
}

/* ---- data access ----------------------------------------------------- */

/* The access of `op` to `vaddr`, which is `at`. Returns whether it was a
 * store into the data cache, which keeps the cache busy for the next
 * instruction. */
static int data_access(struct place at, uint32_t vaddr, uint32_t op, int store, int dword)
{
   const uint32_t paddr = at.paddr;

   if (!at.known)
      return 0;
   if (at.cached)
   {
      const unsigned index = (vaddr >> 4) & (DCACHE_LINES - 1);
      const uint32_t tag = CPU_TIME_DTAG(paddr >> 12, 1);

      if (cm.pipe.flags & CPU_TIME_PIPE_CACHED_STORE)
      {
         CPU_TIMING_OBSERVE_EVENT(CT_E_STORE_BUSY);
         charge(CT_B_STORE_BUSY, COST(store_busy));
      }
      CPU_TIMING_OBSERVE_EVENT(store ? CT_E_DCACHE_STORE : CT_E_DCACHE_LOAD);
      if (cm.dtag[index] != tag)
      {
         const int evicts_dirty = !(cm.dtag[index] & CPU_TIME_DTAG_INVALID) && cm.ddirty[index];

         CPU_TIMING_OBSERVE_EVENT(store ? CT_E_DCACHE_STORE_MISS : CT_E_DCACHE_LOAD_MISS);
         dcache_fill(paddr);
         if (evicts_dirty)
         {
            /* The old line waits in the write buffer while the new one is
             * read, then takes the bus. */
            CPU_TIMING_OBSERVE_EVENT(CT_E_DCACHE_DIRTY_EVICT);
            line_write_back(dcache_line_address(index), 16);
         }
         cm.dtag[index] = tag;
         cm.ddirty[index] = 0;
      }
      if (store)
         cm.ddirty[index] = 1;
      return store;
   }
   if (store)
   {
      CPU_TIMING_OBSERVE_EVENT(CT_E_UNCACHED_WRITE);
      write_buffer_push(CPU_BUS_WRITE, paddr, access_bytes(op, dword), COST(uncached_write_drain));
   }
   else
   {
      enum cpu_timing_event event;
      const unsigned cost = uncached_read_cost(paddr, dword, &event);

      CPU_TIMING_OBSERVE_EVENT(event);
      write_buffer_flush();
      bus_read(CT_B_UNCACHED_READ, CPU_BUS_READ, paddr, access_bytes(op, dword), cost);
   }
   return 0;
}

static void dcache_write_back(unsigned index)
{
   if (!(cm.dtag[index] & CPU_TIME_DTAG_INVALID) && cm.ddirty[index])
   {
      CPU_TIMING_OBSERVE_EVENT(CT_E_CACHE_OP_WRITEBACK);
      line_write_back(dcache_line_address(index), 16);
   }
   cm.ddirty[index] = 0;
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
   const uint32_t stored_page = (taglo >> 8) & UINT32_C(0xFFFFF), stored_valid = (taglo >> 7) & 1;
   const struct place at = translate(vaddr, 0);
   const uint32_t paddr = at.paddr;
   const int translated = at.known;

   CPU_TIMING_OBSERVE_EVENT(CT_E_CACHE_OP);
   charge(CT_B_CACHE_OP, COST(cache_op));

   if ((selector & 3) == 0)
   {
      const unsigned index = (vaddr >> 5) & (ICACHE_LINES - 1);
      const uint32_t tag = ((paddr >> 12) << 1) | 1;
      const int hit = translated && cm.itag[index] == tag;

      switch (operation)
      {
         case 0: cm.itag[index] &= ~UINT32_C(1); break;           /* Index_Invalidate */
         case 2: cm.itag[index] = stored_page << 1 | stored_valid; break;              /* Index_Store_Tag */
         case 4: if (hit) cm.itag[index] &= ~UINT32_C(1); break;  /* Hit_Invalidate */
         case 5:                                                  /* Fill */
            if (translated)
            {
               icache_fill(paddr);
               cm.itag[index] = tag;
            }
            break;
         case 6:                                                  /* Hit_Write_Back */
            if (hit)
            {
               CPU_TIMING_OBSERVE_EVENT(CT_E_CACHE_OP_WRITEBACK);
               line_write_back(paddr, 32);
            }
            break;
         default: return;                                         /* Index_Load_Tag */
      }
      /* The next fetch looks its line up again. */
      cm.fetch.valid = 0;
   }
   else if ((selector & 3) == 1)
   {
      const unsigned index = (vaddr >> 4) & (DCACHE_LINES - 1);
      const uint32_t tag = CPU_TIME_DTAG(paddr >> 12, 1);
      const int hit = translated && cm.dtag[index] == tag;

      switch (operation)
      {
         case 0:                                                  /* Index_Write_Back_Invalidate */
            dcache_write_back(index);
            cm.dtag[index] |= CPU_TIME_DTAG_INVALID;
            break;
         case 2: cm.dtag[index] = CPU_TIME_DTAG(stored_page, stored_valid); break;              /* Index_Store_Tag */
         case 3:                                                  /* Create_Dirty_Exclusive */
            if (translated)
            {
               if (!hit)
                  dcache_write_back(index);
               cm.dtag[index] = tag;
               cm.ddirty[index] = 1;
            }
            break;
         case 4: if (hit) cm.dtag[index] |= CPU_TIME_DTAG_INVALID; break;  /* Hit_Invalidate */
         case 5:                                                  /* Hit_Write_Back_Invalidate */
            if (hit)
            {
               dcache_write_back(index);
               cm.dtag[index] |= CPU_TIME_DTAG_INVALID;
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

unsigned cpu_time_fpu_latency(uint32_t op, enum cpu_timing_class *cls)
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
            full = COST(fpu_add);
            trivial = early;
            break;
         case 2:
            full = format == 16 ? COST(fpu_mul_s) : COST(fpu_mul_d);
            trivial = early || a.power_of_two || b.power_of_two;
            break;
         case 3:
            full = format == 16 ? COST(fpu_div_s) : COST(fpu_div_d);
            trivial = early;
            break;
         default:
            full = format == 16 ? COST(fpu_div_s) : COST(fpu_div_d);
            trivial = a.zero || a.special || a.negative;
            break;
      }
      *cls = function < 3 ? CT_C_FPU_ADD_MUL : CT_C_FPU_DIV_SQRT;
   }
   else if ((function >= 8 && function < 16) || function == 36 || function == 37)
   {
      full = COST(fpu_convert);
      *cls = CT_C_FPU_CONVERT;
   }
   else if (function == 32 || function == 33)
   {
      *cls = CT_C_FPU_CONVERT;
      if (real)
         full = function == 32 && format == 17 ? COST(fpu_cvt_s_d) : 0;
      else
      {
         /* From a fixed-point word or long; zero converts at once. */
         uint64_t integer = 0;
         if (format == 20)
            memcpy(&integer, reg_cop1_simple[fs], 4);
         else
            memcpy(&integer, reg_cop1_double[fs], 8);
         full = COST(fpu_convert);
         trivial = integer == 0;
      }
   }
   if (trivial && full > COST(fpu_trivial))
   {
      CPU_TIMING_OBSERVE_EVENT(CT_E_FPU_TRIVIAL);
      return COST(fpu_trivial);
   }
   return full;
}

int cpu_time_fpu_reads_operands(uint32_t op)
{
   const unsigned format = (op >> 21) & 31, function = op & 63;
   const int real = format == 16 || format == 17;

   return real ? function < 5 : function == 32 || function == 33;
}

unsigned cpu_time_fpu_ordinary_latency(uint32_t op)
{
   if (((op >> 21) & 31) != 16)
      return 0;
   switch (op & 63)
   {
      case 0: case 1: return COST(fpu_add);
      case 2: return COST(fpu_mul_s);
      case 3: return COST(fpu_div_s);
      default: return 0;
   }
}

/* ---- instruction ------------------------------------------------------ */

void cpu_time_decode(uint32_t op, struct cpu_time_op *out)
{
   const unsigned opcode = op >> 26, rs = (op >> 21) & 31, rt = (op >> 16) & 31;
   const unsigned function = op & 63;

   out->cls = CT_C_ALU;
   /* The load interlock compares the previous load's target with this
    * instruction's rs and rt fields, used as sources or not. J, JAL and the
    * floating-point formats are the exceptions. */
   out->rs_field = (int8_t)rs;
   out->rt_field = (int8_t)rt;
   out->fpu_use_a = out->fpu_use_b = NO_REGISTER;
   out->gpr_load = 0;
   out->fpr_load = out->fpu_result = NO_REGISTER;
   out->flags = 0;
   out->latency = 0;
   out->latency_bucket = CT_B_MULT_DIV;

   switch (opcode)
   {
      case 0:
         switch (function)
         {
            case 8: case 9: out->cls = CT_C_BRANCH; break;
            case 12: case 13: out->cls = CT_C_TRAP; break;
            case 24: case 25: out->cls = CT_C_MULT; out->latency = COST(mult); break;
            case 28: case 29: out->cls = CT_C_MULT; out->latency = COST(dmult); break;
            case 26: case 27: out->cls = CT_C_DIV; out->latency = COST(div); break;
            case 30: case 31: out->cls = CT_C_DIV; out->latency = COST(ddiv); break;
            default: break;
         }
         break;
      case 1:
         if (rt < 4 || (rt >= 16 && rt < 20))
         {
            out->cls = CT_C_BRANCH;
            if (rt & 2)
               out->flags |= CPU_TIME_OP_LIKELY;
         }
         break;
      case 2: case 3:
         out->cls = CT_C_BRANCH;
         out->rs_field = out->rt_field = NO_REGISTER;
         break;
      case 4: case 5: case 6: case 7:
         out->cls = CT_C_BRANCH;
         break;
      case 20: case 21: case 22: case 23:
         out->cls = CT_C_BRANCH;
         out->flags |= CPU_TIME_OP_LIKELY;
         break;
      case 16:
         out->cls = CT_C_COP0;
         if (rs == 0 || rs == 1)
            out->gpr_load = (int8_t)rt;   /* a CP0 read is bypassed like a load */
         else if (rs == 4 || rs == 5)
         {
            out->latency = COST(mtc0);
            out->latency_bucket = CT_B_COP0;
         }
         break;
      case 17:
         out->rs_field = NO_REGISTER;
         if (rs == 8)
         {
            out->cls = CT_C_BRANCH;
            if (rt & 2)
               out->flags |= CPU_TIME_OP_LIKELY;
            out->rt_field = NO_REGISTER;
         }
         else if (rs < 8)
         {
            out->cls = CT_C_FPU_MOVE;
            if (rs < 2)
               out->fpu_use_a = (int8_t)((op >> 11) & 31);
         }
         else
         {
            out->rt_field = NO_REGISTER;
            out->fpu_use_a = (int8_t)((op >> 11) & 31);
            out->fpu_use_b = (int8_t)rt;
            if (function < 48)
               out->fpu_result = (int8_t)((op >> 6) & 31);
            out->cls = CT_C_FPU_MOVE;
            out->flags |= CPU_TIME_OP_FPU;
            out->latency_bucket = CT_B_FPU;
         }
         break;
      case 26: case 27: case 52: case 55:
         out->flags |= CPU_TIME_OP_DWORD;
         /* fall through */
      case 32: case 33: case 34: case 35: case 36: case 37: case 38: case 39: case 48:
         out->cls = CT_C_LOAD;
         out->flags |= CPU_TIME_OP_LOAD;
         out->gpr_load = (int8_t)rt;
         break;
      case 53:
         out->flags |= CPU_TIME_OP_DWORD;
         /* fall through */
      case 49:
         out->cls = CT_C_LOAD;
         out->flags |= CPU_TIME_OP_LOAD;
         out->rt_field = NO_REGISTER;
         out->fpr_load = (int8_t)rt;
         break;
      case 44: case 45: case 63:
         out->flags |= CPU_TIME_OP_DWORD;
         /* fall through */
      case 40: case 41: case 42: case 43: case 46:
         out->cls = CT_C_STORE;
         out->flags |= CPU_TIME_OP_STORE;
         break;
      case 60:
         out->flags |= CPU_TIME_OP_DWORD;
         /* fall through */
      case 56:
         out->cls = CT_C_STORE;
         out->flags |= CPU_TIME_OP_STORE | CPU_TIME_OP_CONDITIONAL;
         break;
      case 61:
         out->flags |= CPU_TIME_OP_DWORD;
         /* fall through */
      case 57:
         out->cls = CT_C_STORE;
         out->flags |= CPU_TIME_OP_STORE;
         out->rt_field = NO_REGISTER;
         out->fpu_use_a = (int8_t)rt;
         break;
      case 47:
         out->cls = CT_C_CACHE;
         out->flags |= CPU_TIME_OP_CACHE;
         break;
      case 18: case 19: case 28: case 29: case 30: case 31:
      case 50: case 51: case 54: case 58: case 59: case 62:
         out->cls = CT_C_TRAP;
         break;
      default:
         break;
   }
}

static int load_interlock(const struct cpu_time_pipe *pipe, const struct cpu_time_op *op)
{
   return (pipe->gpr_load && (op->rs_field == pipe->gpr_load || op->rt_field == pipe->gpr_load))
       || (pipe->fpr_load != NO_REGISTER
           && (op->fpu_use_a == pipe->fpr_load || op->fpu_use_b == pipe->fpr_load));
}

static int fpu_interlock(const struct cpu_time_pipe *pipe, const struct cpu_time_op *op)
{
   return pipe->fpu_result != NO_REGISTER
       && (op->fpu_use_a == pipe->fpu_result || op->fpu_use_b == pipe->fpu_result);
}

unsigned cpu_time_interlock(const struct cpu_time_pipe *pipe, const struct cpu_time_op *op)
{
   return (load_interlock(pipe, op) ? COST(load_interlock) : 0)
        + (fpu_interlock(pipe, op) ? COST(fpu_interlock) : 0);
}

static enum cpu_timing_class execute(uint32_t op)
{
   struct cpu_time_op d;
   enum cpu_timing_class cls;
   uint32_t address;
   unsigned latency;
   int cached_store = 0;

   cpu_time_decode(op, &d);
   cls = (enum cpu_timing_class)d.cls;
   latency = d.latency;
   if ((d.flags & CPU_TIME_OP_FPU) && (g_cp0_regs[CP0_STATUS_REG] & CP0_STATUS_CU1))
      latency = cpu_time_fpu_latency(op, &cls);
   if (d.latency_bucket == CT_B_COP0)
      CPU_TIMING_OBSERVE_EVENT(CT_E_MTC0);

   if (load_interlock(&cm.pipe, &d))
   {
      CPU_TIMING_OBSERVE_EVENT(CT_E_LOAD_INTERLOCK);
      charge(CT_B_LOAD_INTERLOCK, COST(load_interlock));
   }
   if (fpu_interlock(&cm.pipe, &d))
   {
      CPU_TIMING_OBSERVE_EVENT(CT_E_FPU_INTERLOCK);
      charge(CT_B_FPU_INTERLOCK, COST(fpu_interlock));
   }

   address = (uint32_t)reg[(op >> 21) & 31] + (uint32_t)(int32_t)(int16_t)op;
   if (d.flags & CPU_TIME_OP_CACHE)
      cache_instruction(address, (op >> 16) & 31);
   else if ((d.flags & CPU_TIME_OP_LOAD)
         || ((d.flags & CPU_TIME_OP_STORE) && (!(d.flags & CPU_TIME_OP_CONDITIONAL) || llbit)))
      cached_store = data_access(translate(address, (d.flags & CPU_TIME_OP_STORE) != 0), address, op,
            (d.flags & CPU_TIME_OP_STORE) != 0, (d.flags & CPU_TIME_OP_DWORD) != 0);
   if (latency)
      charge((enum cpu_timing_bucket)d.latency_bucket, latency);

   cm.pipe.gpr_load = d.gpr_load;
   cm.pipe.fpr_load = d.fpr_load;
   cm.pipe.fpu_result = d.fpu_result;
   cm.pipe.flags = cached_store ? CPU_TIME_PIPE_CACHED_STORE
      : d.flags & CPU_TIME_OP_LIKELY ? CPU_TIME_PIPE_LIKELY : 0;
   return cls;
}

/* A likely branch that was not taken skipped its delay slot, which the
 * pipeline still spends a cycle on. */
static void skipped_slot(uint32_t pc)
{
   if ((cm.pipe.flags & CPU_TIME_PIPE_LIKELY) && pc == cm.pipe.pc + 8)
   {
      ++cpu_time_totals.nullified;
      CPU_TIMING_OBSERVE_NULLIFIED();
      charge(CT_B_NULLIFIED, COST(nullified));
      clear_pipeline();
      CPU_TIMING_OBSERVE_STEP();
   }
}

void cpu_time_instruction(uint32_t pc, uint32_t op)
{
   enum cpu_timing_class cls;

   skipped_slot(pc);
   ++cpu_time_totals.instructions;
   CPU_TIMING_OBSERVE_FETCH();
   fetch(pc);
   CPU_TIMING_OBSERVE_EXECUTE();
   charge(CT_B_BASE, COST(base));
   cls = execute(op);
   (void)cls;
   CPU_TIMING_OBSERVE_CLASS(cls);
   cm.pipe.pc = pc;
   CPU_TIMING_OBSERVE_STEP();
}

/* ---- for the block JIT ------------------------------------------------- */

int cpu_time_fetch_line(uint32_t pc)
{
   if (!cm.fetch.valid || cm.fetch.line != pc >> 5)
      fetch_new_line(pc);
   return cm.fetch.valid && cm.fetch.cached;
}

/* Whether a fetch from the page of `pc` is known to be cached and to take no
 * micro-TLB refill, as fetch_new_line() would find: unmapped, or one of the
 * two pages of fetch_vpn and fetch_other, which then change places. */
static int fetch_page_held(uint32_t pc)
{
   const uint32_t vpn = pc >> 12;

   if ((pc & UINT32_C(0xC0000000)) == UINT32_C(0x80000000))
      return 1;
   if (cm.fetch_generation != tlb_mapping_generation)
      return 0;
   if (cm.fetch_vpn != vpn)
   {
      if (cm.fetch_other != vpn)
         return 0;
      cm.fetch_other = cm.fetch_vpn;
      cm.fetch_vpn = vpn;
      cm.itlb_oldest = cm.itlb[0] == vpn;
   }
   return 1;
}

int cpu_time_enter(uint32_t pc, uint32_t op, const struct cpu_time_op *decoded, uint32_t itag)
{
   skipped_slot(pc);
   /* A hit needs no lookup; the block names the line itself once it matters. */
   if ((cm.itag[(pc >> 5) & (ICACHE_LINES - 1)] != itag || !fetch_page_held(pc)) && !cpu_time_fetch_line(pc))
      return 0;
   charge(CT_B_LOAD_INTERLOCK, cpu_time_interlock(&cm.pipe, decoded));
   if ((cm.pipe.flags & CPU_TIME_PIPE_CACHED_STORE) && (decoded->flags & (CPU_TIME_OP_LOAD | CPU_TIME_OP_STORE)))
   {
      const uint32_t vaddr = (uint32_t)reg[(op >> 21) & 31] + (uint32_t)(int32_t)(int16_t)op;
      const struct place at = translate(vaddr, (decoded->flags & CPU_TIME_OP_STORE) != 0);
      if (at.known && at.cached)
         charge(CT_B_STORE_BUSY, COST(store_busy));
   }
   clear_pipeline();
   return 1;
}

int cpu_time_access(uint32_t vaddr, uint32_t op, int store, int dword)
{
   const struct place at = translate(vaddr, store);

   /* Note the page for the block's own test. */
   if (at.mapped && at.known && at.cached)
   {
      if (cm.data_generation != tlb_mapping_generation)
      {
         memset(cm.data_pages, 0xFF, sizeof(cm.data_pages));
         cm.data_generation = tlb_mapping_generation;
      }
      cm.data_pages[(vaddr >> 12) % CPU_TIME_DATA_PAGES] = vaddr >> 12;
   }
   return data_access(at, vaddr, op, store, dword);
}

/* Neither zero, denormal, infinite nor NaN; for `product`, no power of two
 * either: no operand that ends an operation early. */
static int ordinary_single(uint32_t bits, int product)
{
   return (((bits >> 23) + 1) & 0xFF) > 1 && (!product || (bits & UINT32_C(0x7FFFFF)));
}

void cpu_time_charge_fpu(uint32_t op)
{
   const unsigned function = op & 63;
   enum cpu_timing_class cls;

   if (((op >> 21) & 31) == 16 && function < 4)
   {
      /* cpu_time_fpu_latency() for these four, without its classification:
       * an operand that is not ordinary is one that ends them early. */
      const int product = function == 2;
      unsigned latency = cpu_time_fpu_ordinary_latency(op);
      uint32_t fs, ft;
      memcpy(&fs, reg_cop1_simple[(op >> 11) & 31], sizeof(fs));
      memcpy(&ft, reg_cop1_simple[(op >> 16) & 31], sizeof(ft));
      if (!(ordinary_single(fs, product) && ordinary_single(ft, product)) && latency > COST(fpu_trivial))
      {
         CPU_TIMING_OBSERVE_EVENT(CT_E_FPU_TRIVIAL);
         latency = COST(fpu_trivial);
      }
      charge(CT_B_FPU, latency);
      return;
   }
   charge(CT_B_FPU, cpu_time_fpu_latency(op, &cls));
}

int cpu_time_code_line(uint32_t pc, uint32_t *tag)
{
   const struct place at = translate(pc, 0);

   if (!at.known)
      return 0;
   *tag = ((at.paddr >> 12) << 1) | 1;
   return at.cached;
}

void cpu_time_exception(void)
{
   unsigned cost = COST(exception_other);
   enum cpu_timing_event event = CT_E_EXCEPTION_OTHER;

   switch (g_cp0_regs[CP0_CAUSE_REG] & CP0_CAUSE_EXCCODE_MASK)
   {
      case CP0_CAUSE_EXCCODE_INT:
         cost = COST(exception_interrupt);
         event = CT_E_EXCEPTION_INTERRUPT;
         break;
      case CP0_CAUSE_EXCCODE_MOD:
      case CP0_CAUSE_EXCCODE_TLBL:
      case CP0_CAUSE_EXCCODE_TLBS:
         event = CT_E_EXCEPTION_TLB;
         break;
      case CP0_CAUSE_EXCCODE_SYS:
      case CP0_CAUSE_EXCCODE_BP:
         cost = COST(exception_syscall);
         event = CT_E_EXCEPTION_SYSCALL_BREAK;
         break;
      default:
         break;
   }
   (void)event;
   CPU_TIMING_OBSERVE_EXCEPTION(event);
   charge(CT_B_EXCEPTION, cost);
   clear_pipeline();
}

/* ---- savestates -------------------------------------------------------- */

enum
{
   SAVE_DIGEST = 0,
   SAVE_FLAGS = 4,
   SAVE_PREV_PC = 8,
   SAVE_FETCH_LINE = 12,
   SAVE_FETCH_COST = 16,
   SAVE_ITLB = 20,           /* two words */
   SAVE_PREV_GPR_LOAD = 28,
   SAVE_PREV_FPR_LOAD = 29,
   SAVE_PREV_FPU_RESULT = 30,
   SAVE_WRITE_PENDING = 31,
   SAVE_WRITE_DONE = 32,     /* four 64-bit times */
   SAVE_ITAG = 80,
   SAVE_DTAG = SAVE_ITAG + 4 * ICACHE_LINES,
   SAVE_DDIRTY = SAVE_DTAG + 4 * DCACHE_LINES,
   SAVE_END = SAVE_DDIRTY + DCACHE_LINES
};

enum
{
   SAVE_FLAG_CARRY = 1,             /* one PClock charged that Count has not received */
   SAVE_FLAG_FETCH_VALID = 2,
   SAVE_FLAG_FETCH_CACHED = 4,
   SAVE_FLAG_PREV_CACHED_STORE = 8,
   SAVE_FLAG_PREV_LIKELY = 16,
   SAVE_FLAG_ITLB_OLDEST = 32
};

typedef char cpu_time_savestate_size_check[SAVE_END == CPU_TIME_SAVESTATE_PAYLOAD ? 1 : -1];
typedef char cpu_time_savestate_hook_check[
   CPU_TIME_SAVESTATE_PAYLOAD == SAVESTATE_CPU_TIME_PAYLOAD ? 1 : -1];

static void put_le32(unsigned char *p, uint32_t v)
{
   p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff;
}

static uint32_t get_le32(const unsigned char *p)
{
   return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static unsigned char save_register(int index)
{
   return index == NO_REGISTER ? 0xFF : (unsigned char)index;
}

static int load_register(unsigned char saved)
{
   return saved < 32 ? (int)saved : NO_REGISTER;
}

void cpu_time_savestate_write(unsigned char *payload)
{
   unsigned i;
   uint32_t flags;

   /* A save brings Count up to date first (savestates_save_m64p), so at
    * most the odd cycle is left. Writes that have left the bus by now are
    * dropped here as every user of the buffer drops them first. */
   write_buffer_expire();
   total_pclock();
   flags = (cm.now - cm.folded ? SAVE_FLAG_CARRY : 0)
         | (cm.fetch.valid ? SAVE_FLAG_FETCH_VALID : 0)
         | (cm.fetch.cached ? SAVE_FLAG_FETCH_CACHED : 0)
         | (cm.pipe.flags & CPU_TIME_PIPE_CACHED_STORE ? SAVE_FLAG_PREV_CACHED_STORE : 0)
         | (cm.pipe.flags & CPU_TIME_PIPE_LIKELY ? SAVE_FLAG_PREV_LIKELY : 0)
         | (cm.itlb_oldest ? SAVE_FLAG_ITLB_OLDEST : 0);

   memset(payload, 0, CPU_TIME_SAVESTATE_PAYLOAD);
   put_le32(payload + SAVE_DIGEST, cpu_time_parameter_digest());
   put_le32(payload + SAVE_FLAGS, flags);
   put_le32(payload + SAVE_PREV_PC, cm.pipe.pc);
   put_le32(payload + SAVE_FETCH_LINE, cm.fetch.valid ? cm.fetch.line : 0);
   /* Zero for a cached line, whatever an earlier line left there. */
   put_le32(payload + SAVE_FETCH_COST, cm.fetch.valid && !cm.fetch.cached ? cm.fetch_cost : 0);
   put_le32(payload + SAVE_ITLB, cm.itlb[0]);
   put_le32(payload + SAVE_ITLB + 4, cm.itlb[1]);
   payload[SAVE_PREV_GPR_LOAD] = (unsigned char)cm.pipe.gpr_load;
   payload[SAVE_PREV_FPR_LOAD] = save_register(cm.pipe.fpr_load);
   payload[SAVE_PREV_FPU_RESULT] = save_register(cm.pipe.fpu_result);
   payload[SAVE_WRITE_PENDING] = (unsigned char)cm.write_pending;
   for (i = 0; i < cm.write_pending; ++i)
   {
      /* How long from now until the write leaves the bus. */
      const uint64_t left = cm.write_done[i] - cm.now;
      put_le32(payload + SAVE_WRITE_DONE + 8 * i, (uint32_t)left);
      put_le32(payload + SAVE_WRITE_DONE + 8 * i + 4, (uint32_t)(left >> 32));
   }
   for (i = 0; i < ICACHE_LINES; ++i)
      put_le32(payload + SAVE_ITAG + 4 * i, cm.itag[i]);
   for (i = 0; i < DCACHE_LINES; ++i)
   {
      /* In the chunk, as an instruction tag: (page << 1) | valid. */
      put_le32(payload + SAVE_DTAG + 4 * i,
               CPU_TIME_DTAG_PAGE(cm.dtag[i]) << 1 | !(cm.dtag[i] & CPU_TIME_DTAG_INVALID));
      payload[SAVE_DDIRTY + i] = cm.ddirty[i] != 0;
   }
}

/* PClock. Four writes and what they wait for take under a thousand and a fetch
 * takes 2,961 at most. A damaged state may hold more, and a Count that jumps by
 * 2^31 leaves no event due and no field ending until it comes round. */
#define SAVE_FAR UINT32_C(0x10000)

void cpu_time_savestate_load(const unsigned char *payload)
{
   unsigned i;
   uint32_t flags;

   forget_state();
   if (!payload)
      return;
   if (get_le32(payload + SAVE_DIGEST) != cpu_time_parameter_digest())
      DebugMessage(M64MSG_WARNING, "CPU time: the state was made with other parameter values "
            "(digest %08x, this core %08x); it continues with this core's.",
            (unsigned)get_le32(payload + SAVE_DIGEST), (unsigned)cpu_time_parameter_digest());
   flags = get_le32(payload + SAVE_FLAGS);
   cm.folded = cm.now;
   if (flags & SAVE_FLAG_CARRY)
   {
      cm.now += 1;
      cm.uncharged += 1;
   }
   cm.fetch.valid = (flags & SAVE_FLAG_FETCH_VALID) != 0;
   cm.fetch.cached = (flags & SAVE_FLAG_FETCH_CACHED) != 0;
   cm.pipe.flags = flags & SAVE_FLAG_PREV_CACHED_STORE ? CPU_TIME_PIPE_CACHED_STORE
      : flags & SAVE_FLAG_PREV_LIKELY ? CPU_TIME_PIPE_LIKELY : 0;
   cm.itlb_oldest = (flags & SAVE_FLAG_ITLB_OLDEST) != 0;
   cm.pipe.pc = get_le32(payload + SAVE_PREV_PC);
   cm.fetch.line = get_le32(payload + SAVE_FETCH_LINE);
   cm.fetch_cost = get_le32(payload + SAVE_FETCH_COST);
   if (cm.fetch_cost > SAVE_FAR)
      cm.fetch_cost = SAVE_FAR;
   cm.itlb[0] = get_le32(payload + SAVE_ITLB);
   cm.itlb[1] = get_le32(payload + SAVE_ITLB + 4);
   cm.pipe.gpr_load = payload[SAVE_PREV_GPR_LOAD] & 31;
   cm.pipe.fpr_load = load_register(payload[SAVE_PREV_FPR_LOAD]);
   cm.pipe.fpu_result = load_register(payload[SAVE_PREV_FPU_RESULT]);
   cm.write_pending = payload[SAVE_WRITE_PENDING] <= WRITE_BUFFER_ENTRIES
      ? payload[SAVE_WRITE_PENDING] : WRITE_BUFFER_ENTRIES;
   for (i = 0; i < cm.write_pending; ++i)
   {
      const uint32_t left = get_le32(payload + SAVE_WRITE_DONE + 8 * i);
      const int too_far = left > SAVE_FAR || get_le32(payload + SAVE_WRITE_DONE + 8 * i + 4);
      cm.write_done[i] = cm.now + (too_far ? SAVE_FAR : left);
   }
   for (i = 0; i < ICACHE_LINES; ++i)
      cm.itag[i] = get_le32(payload + SAVE_ITAG + 4 * i);
   for (i = 0; i < DCACHE_LINES; ++i)
   {
      const uint32_t tag = get_le32(payload + SAVE_DTAG + 4 * i);
      cm.dtag[i] = CPU_TIME_DTAG((tag >> 1) & UINT32_C(0xFFFFF), tag & 1);
      cm.ddirty[i] = payload[SAVE_DDIRTY + i] != 0;
   }
}
