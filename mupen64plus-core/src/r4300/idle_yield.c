/* Idle skip for the yield-loop form of an idle thread; see idle_yield.h. */
#include <stdlib.h>
#include <string.h>

#include "idle_yield.h"

#include "cp0_private.h"
#include "cp1_private.h"
#include "cpu_time_model.h"
#include "interrupt.h"
#include "main/device.h"
#include "main/main.h"
#include "memory/memory.h"
#include "r4300.h"
#include "ri/rdram_guard.h"
#include "rsp/rsp_core.h"
#include "tlb.h"

int idle_yield_enabled = 1;
int idle_yield_tracing;
struct idle_yield_stats idle_yield_stats;

/* The RDRAM words the traced turn has stored to, with their values before
 * its first store to each. */
static struct { uint32_t index, word; } stored[IDLE_YIELD_MAX_STORES];
static unsigned stored_count;
static int trace_failed;

/* What the probe last learnt about one loop head: the length of its last
 * qualifying turn, and a back-off after turns that did not qualify so a loop
 * that never does is not traced on every pass. */
static struct
{
   uint32_t head;
   uint32_t turn;
   unsigned misses;
   unsigned wait;
} memo;

/* The loop of the last pass, for counting entries. */
static uint32_t entry_head;

void idle_yield_init(void)
{
   const char *env = getenv("PARALLEL_N64_IDLE_YIELD");
   idle_yield_enabled = !(env && *env && strtol(env, NULL, 0) == 0);
   idle_yield_tracing = 0;
   memset(&memo, 0, sizeof(memo));
   memset(&idle_yield_stats, 0, sizeof(idle_yield_stats));
   entry_head = 0;
   idle_yield_disturbed = 1;
}

int idle_yield_jump_at(uint32_t addr, uint32_t jump)
{
   const uint32_t *word;
   /* Cheap rejections first: this runs for every J the interpreter takes. */
   if ((((jump & UINT32_C(0x3FFFFFF)) << 2) | ((addr + 4) & UINT32_C(0xF0000000))) != addr - 8
         || (addr & 0xFFF) < 8 || (addr & 0xFFF) == 0xFFC)
      return 0;
   /* The J itself was fetched from this page, so it translates. */
   word = fast_mem_access(addr - 8);
   return word && idle_yield_form(addr, jump, word[3], word[0], word[1]);
}

/* ---- tracing --------------------------------------------------------------- */

static void note_store(unsigned size)
{
   const uint32_t first = ((address & UINT32_C(0x3FFFFFF)) & ~(uint32_t)(size == 8 ? 7 : 3)) >> 2;
   const unsigned words = size == 8 ? 2 : 1;
   const uint32_t limit = (uint32_t)(g_dev.ri.rdram.dram_size / 4);
   unsigned w, i;

   /* A repeated store writes more than its own bytes (MI repeat mode). */
   if (g_dev.r4300.mi.regs[MI_INIT_MODE_REG] & MI_MODE_REPEAT)
   {
      trace_failed = 1;
      return;
   }
   for (w = 0; w < words; ++w)
   {
      const uint32_t index = first + w;
      if (index >= limit || index >= UINT32_C(0x200000))
      {
         trace_failed = 1;
         return;
      }
      for (i = 0; i < stored_count; ++i)
         if (stored[i].index == index)
            break;
      if (i < stored_count)
         continue;
      if (stored_count == IDLE_YIELD_MAX_STORES)
      {
         trace_failed = 1;
         return;
      }
      stored[stored_count].index = index;
      /* The value before the store, read ahead of the store's own check. */
      rdram_guard_before_dma_read(index * 4, 4);
      stored[stored_count].word = g_dev.ri.rdram.dram[index];
      ++stored_count;
   }
}

/* Runs before the handler: `address` is the address it is given. */
void idle_yield_trace_access(void (*handler)(void), unsigned size, int store)
{
   switch (memory_handler_kind(handler))
   {
      case MEMORY_HANDLER_MAPPED:
         /* It translates and dispatches again, which is traced in turn (or
          * raises a TLB exception, which disturbs the turn). */
         return;
      case MEMORY_HANDLER_MI:
         /* Its registers are compared after the turn. */
         return;
      case MEMORY_HANDLER_RDRAM:
         if (store)
            note_store(size);
         return;
      default:
         trace_failed = 1;
         return;
   }
}

/* ---- the probe ------------------------------------------------------------- */

/* Everything a turn could leave changed, except Count, RDRAM (checked word by
 * word) and the event queue (compared whole). Zeroed before filling, so
 * padding compares equal. */
struct cpu_state
{
   int64_t gpr[32], hi, lo, fgr[32];
   uint64_t cp0_latch, cop2_latch;
   uint32_t cp0[CP0_REGS_COUNT], cp0_hi[CP0_REGS_COUNT];
   uint32_t fcr0, fcr31, llbit, next_interrupt;
   uint32_t mi[MI_REGS_COUNT];
};

static void capture(struct cpu_state *s)
{
   memset(s, 0, sizeof(*s));
   memcpy(s->gpr, reg, sizeof(s->gpr));
   s->hi = hi;
   s->lo = lo;
   memcpy(s->fgr, reg_cop1_fgr_64, sizeof(s->fgr));
   s->cp0_latch = cp0_latch;
   s->cop2_latch = cop2_latch;
   memcpy(s->cp0, g_cp0_regs, sizeof(s->cp0));
   memcpy(s->cp0_hi, g_cp0_regs_hi, sizeof(s->cp0_hi));
   s->cp0[CP0_COUNT_REG] = 0;
   s->cp0_hi[CP0_COUNT_REG] = 0;
   s->fcr0 = FCR0;
   s->fcr31 = FCR31;
   s->llbit = llbit;
   s->next_interrupt = next_interrupt;
   memcpy(s->mi, g_dev.r4300.mi.regs, sizeof(s->mi));
}

static int has_delay_slot(uint32_t op)
{
   switch (op >> 26)
   {
      case 0: return (op & 0x3E) == 8;                       /* JR, JALR */
      case 1: return (((op >> 16) & 0x1F) & 0x0C) == 0;      /* BLTZ ... BGEZALL */
      case 2: case 3: case 4: case 5: case 6: case 7:
      case 20: case 21: case 22: case 23:
         return 1;
      case 17: return ((op >> 21) & 0x1F) == 8;              /* BC1F ... BC1TL */
      default: return 0;
   }
}

/* Instructions a traced turn may run. Refused are those that read the time
 * (MFC0 of Count or Random), move it or what depends on it (writes to
 * Count, Compare, Wired, Random), touch the TLB or caches, and those that
 * only raise exceptions. A refusal stops the trace before the instruction,
 * which the engine then runs itself. */
static int probe_allows(uint32_t op)
{
   switch (op >> 26)
   {
      case 0:
         switch (op & 0x3F)
         {
            case 12: case 13:                                   /* SYSCALL, BREAK */
            case 48: case 49: case 50: case 51: case 52: case 54: /* TGE ... TNE */
               return 0;
            default:
               return 1;
         }
      case 1:
         return (((op >> 16) & 0x1F) & 0x18) != 0x08;           /* TGEI ... TNEI */
      case 16:
      {
         const unsigned rs = (op >> 21) & 0x1F, rd = (op >> 11) & 0x1F;
         if (rs == 0 || rs == 1)                                /* MFC0, DMFC0 */
            return rd != CP0_COUNT_REG && rd != CP0_RANDOM_REG;
         if (rs == 4 || rs == 5)                                /* MTC0, DMTC0 */
            return rd != CP0_COUNT_REG && rd != CP0_COMPARE_REG
                && rd != CP0_WIRED_REG && rd != CP0_RANDOM_REG;
         if (rs >= 16)
            return (op & 0x3F) == 0x18;                         /* ERET only */
         return 0;
      }
      case 47:                                                  /* CACHE */
         return 0;
      default:
         return 1;
   }
}

/* The word at `vaddr`, or NULL where fetching it would fault (the engine
 * then takes that fault itself). */
static const uint32_t *probe_word(uint32_t vaddr)
{
   if (vaddr & 3)
      return NULL;
   if (!(vaddr >= UINT32_C(0x80000000) && vaddr < UINT32_C(0xC0000000))
         && !tlb_LUT_r[vaddr >> 12] && !tlb_rom_address(&g_dev.r4300, vaddr))
      return NULL;
   return fast_mem_access(vaddr);
}

static int probe_allows_at(uint32_t pc)
{
   const uint32_t *op = probe_word(pc);
   const uint32_t *slot;
   if (!op || !probe_allows(*op))
      return 0;
   if (!has_delay_slot(*op))
      return 1;
   slot = probe_word(pc + 4);
   return slot && !has_delay_slot(*slot) && probe_allows(*slot);
}

/* A whole-instruction point at `head` with nothing pending that the trace or
 * a skip could disturb: no delay slot or redirected branch, no frame end
 * waiting for its switch, Count credited up to PC, no time-sliced RSP task
 * (its catch-up runs on MI accesses, at the time they happen), no MI repeat. */
static int quiet_at(uint32_t head)
{
   return PC->addr == head && last_addr == head
      && !g_dev.r4300.delay_slot && !skip_jump && !interrupt_unsafe_state && !stop
      && !frame_end_waiting() && !g_dev.sp.active
      && !(g_dev.r4300.mi.regs[MI_INIT_MODE_REG] & MI_MODE_REPEAT);
}

/* The part of a tick Count has not received yet: a PClock under the cost
 * model, which is half a tick, else what count_charge() keeps. */
static uint32_t count_left_over(void)
{
   return cpu_time_driving ? cpu_time_left_over() : count_rest;
}

static void missed(void)
{
   const unsigned shift = memo.misses < 8 ? memo.misses : 8;
   ++memo.misses;
   memo.wait = (1u << shift) - 1;
}

static int stores_undone(void)
{
   unsigned i;
   for (i = 0; i < stored_count; ++i)
      if (g_dev.ri.rdram.dram[stored[i].index] != stored[i].word)
         return 0;
   return 1;
}

void idle_yield_after_jump(uint32_t head, int (*step)(void))
{
   struct cpu_state before, after;
   struct scheduler queue;
   struct cpu_time_turn model;
   uint32_t start, now, distance, turn, rest;
   uint64_t parts, turns, passed;
   unsigned shift;
   unsigned steps;
   int back = 0;

   if (idle_yield_tracing)
      return;
   /* Entries: idle_yield_disturbed is set by every event and exception (and
    * cleared only here and by a trace), so the first pass after one, or into
    * another loop, is an entry. Both happen at the same points with the skip
    * on and off, so the count does not depend on it. */
   if (idle_yield_disturbed || head != entry_head)
      ++idle_yield_stats.entries;
   idle_yield_disturbed = 0;
   entry_head = head;

   if (!idle_yield_enabled || !quiet_at(head))
      return;
   if (memo.head != head)
   {
      memset(&memo, 0, sizeof(memo));
      memo.head = head;
   }
   if (memo.wait)
   {
      --memo.wait;
      return;
   }
   /* A skip needs the traced turn and at least one more before the event. */
   distance = next_interrupt - g_cp0_regs[CP0_COUNT_REG];
   if ((int32_t)distance <= 0 || (memo.turn && distance <= 2 * memo.turn))
      return;

   start = g_cp0_regs[CP0_COUNT_REG];
   rest = count_left_over();
   capture(&before);
   if (cpu_time_driving)
      cpu_time_turn_begin();
   queue = *interrupt_queue();
   stored_count = 0;
   trace_failed = 0;
   idle_yield_disturbed = 0;
   ++idle_yield_stats.probes;

   idle_yield_tracing = 1;
   for (steps = 0; steps < IDLE_YIELD_MAX_STEPS; ++steps)
   {
      if (!probe_allows_at(PC->addr) || !step())
         break;
      if (idle_yield_disturbed || trace_failed || stop)
         break;
      if (PC->addr == head)
      {
         back = 1;
         break;
      }
   }
   idle_yield_tracing = 0;

   if (!back || !quiet_at(head) || !stores_undone()
         || memcmp(&queue, interrupt_queue(), sizeof(queue)) != 0)
   {
      missed();
      return;
   }
   capture(&after);
   now = g_cp0_regs[CP0_COUNT_REG];
   turn = now - start;
   if (memcmp(&before, &after, sizeof(before)) != 0 || turn == 0 || turn >= UINT32_C(0x10000000)
         || (cpu_time_driving && !cpu_time_turn_end(&model)))
   {
      missed();
      return;
   }
   ++idle_yield_stats.qualified;
   memo.misses = 0;
   memo.turn = turn;

   /* A turn may end with a part of a tick left over: count in those parts,
    * as whole ticks would not add up. */
   shift = cpu_time_driving ? 1 : count_shift;
   parts = ((uint64_t)turn << shift) + count_left_over() - rest;
   rest = count_left_over();

   /* Whole turns that end before the event. next_interrupt above Count with
    * no wrap in between, so the engines' signed and unsigned interrupt
    * comparisons agree for every Count the skipped turns pass through. */
   distance = next_interrupt - now;
   if (next_interrupt <= now || (int32_t)distance <= 0)
      return;
   turns = (((uint64_t)distance << shift) - 1 - rest) / parts;
   if (!turns)
      return;
   passed = rest + turns * parts;
   g_cp0_regs[CP0_COUNT_REG] = now + (uint32_t)(passed >> shift);
   if (cpu_time_driving)
      cpu_time_turns_run(&model, turns);
   else
   {
      count_rest = (unsigned)passed & ((1u << count_shift) - 1);
      if (cpu_time_active)
         cpu_time_idle_skip((uint32_t)(passed >> shift));
   }
   ++idle_yield_stats.skips;
   idle_yield_stats.turns += turns;
   idle_yield_stats.count += passed >> shift;
}
