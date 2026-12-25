/* The event queue holds its events at master time, but until the
 * machine-time epoch it must take them exactly as the Count-based queue it
 * replaced did: which event an interrupt check takes, and the value of
 * next_interrupt, are emulated behaviour, wrap heuristics and all. The one
 * exception keeps the frontend alive (keep_due_frame_end_first in
 * r4300/interrupt.c, and what gen_interrupt does after a CHECK_INT when the
 * next event is a field late); the old queue below has it added.
 *
 * Part one checks how Count hangs off the clock through r4300/interrupt.c:
 * power-on, the passing of time, Count writes, Compare, and durations given
 * in master units.
 *
 * Part two runs the queue against the old one. `ref_*` below is the
 * Count-based queue as it stood in r4300/interrupt.c before the master clock,
 * copied with its state renamed (and its unaligned reads of a saved queue
 * made portable), working on its own Count, Compare and next_interrupt. Random sequences of everything the core does to the queue
 * (time passing, events added, removed and taken, interrupt checks, Count
 * and Compare writes, soft reset, states saved and loaded in each form, and
 * the time-sliced RSP's wake, which queues itself again from its handler) are
 * applied to both, and after every step the two must agree on everything
 * the rest of the core can see: next_interrupt, the pending events and their
 * order as the savestate's queue section lists them, the wrap phase and
 * get_event. The clock is checked against Count at every step as well, and
 * each event's master time against the Count it is listed at. */

#include "main/device.h"
#include "plugin/plugin.h"
#include "main/master_clock.h"
#include "main/scheduler.h"
#include "r4300/cp0_private.h"
#include "r4300/exception.h"
#include "r4300/interrupt.h"
#include "r4300/r4300.h"
#include "r4300/r4300_core.h"
#include "r4300/recomp.h"
#include "r4300/tlb.h"
#include "rdp/rdp_core.h"

#include <boolean.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* What interrupt.c links against. */
struct device g_dev;
uint32_t g_cp0_regs[CP0_REGS_COUNT];
uint32_t g_cp0_regs_hi[CP0_REGS_COUNT];
struct precomp_instr *PC;
uint32_t skip_jump;
unsigned int r4300emu = CORE_PURE_INTERPRETER;
uint32_t next_interrupt;
uint32_t last_addr;
unsigned int count_per_op = 2;
int stop;
int reset_hard_job;
int g_gs_vi_counter;
static struct precomp_instr current_instr;

void generic_jump_to(uint32_t address) { current_instr.addr = address; }
uint32_t cp0_upper_half_of(unsigned reg, uint32_t low) { (void)reg; (void)low; return 0; }
unsigned int tlb_extended_entries;
void tlb_change_addressing(uint32_t status) { g_cp0_regs[CP0_STATUS_REG] = status; }
void interrupt_exception(void) {}
void init_blocks(void) {}
void free_blocks(void) {}
void reset_hard(void) {}
int retro_return(bool just_flipping) { (void)just_flipping; return 0; }
void DebugMessage(int level, const char *message, ...) { (void)level; (void)message; }
void pifbootrom_hle_execute(struct device *dev) { (void)dev; }
void si_end_of_dma_event(struct si_controller *si) { (void)si; }
void si_drop_transfer(struct si_controller *si) { (void)si; }
void pi_end_of_dma_event(struct pi_controller *pi) { (void)pi; }
void ai_end_of_dma_event(struct ai_controller *ai) { (void)ai; }
void rsp_interrupt_event(struct rsp_core *sp) { (void)sp; }
void rdp_interrupt_event(struct rdp_core *dp) { (void)dp; }
/* The VI schedules its next interrupt from the Count of this one, and every
 * one ends a frame. */
int vi_vertical_interrupt_event(struct vi_controller *vi)
{
   vi->next_vi += vi->delay;
   add_interrupt_event_count(VI_INT, vi->next_vi);
   return 1;
}
/* A soft reset starts the VI again 5000 Count from the cleared Count. */
void vi_restart(struct vi_controller *vi)
{
   vi->delay = vi->next_vi = 5000;
   add_interrupt_event_count(VI_INT, vi->next_vi);
}

#define COUNT   g_cp0_regs[CP0_COUNT_REG]
#define COMPARE g_cp0_regs[CP0_COMPARE_REG]

/* The time-sliced RSP's wake, as far as the queue goes. The handler first
 * credits Count with what the engine has run since the check (and, in an
 * idle loop, with the wakes it runs ahead of): `slice_wake_ran` ticks that
 * the clock has not seen. The RSP is brought up to that Count and, while its
 * task runs, asks for the next wake. */
static uint32_t slice_wake_ran;
rsp_plugin_functions rsp;
void rsp_slice_event(struct rsp_core *sp)
{
   COUNT += slice_wake_ran;
   sp->last_count = COUNT;
   if (sp->active)
      add_unique_interrupt_event(RSP_SLICE_INT, 48);
}

static const char *step_name = "start";
static unsigned long step_number;
static uint64_t step_seed;

#define CHECK(condition) \
   do { if (!(condition)) { \
      fprintf(stderr, "%s:%d: %s\n  seed %llu step %lu (%s)\n", __FILE__, __LINE__, #condition, \
            (unsigned long long)step_seed, step_number, step_name); \
      abort(); } } while (0)

/* The clock and the events' master times, read from the saved form. */
struct clock_view
{
   mclock_t now, count_base;
   unsigned int count;
   int32_t type[SCHEDULER_CAPACITY];
   mclock_t time[SCHEDULER_CAPACITY];
};

static uint32_t le32(const unsigned char *p)
{
   return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static mclock_t le64(const unsigned char *p)
{
   return (mclock_t)((uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32));
}

static struct clock_view view_clock(void)
{
   unsigned char saved[SCHEDULER_SAVE_SIZE];
   struct clock_view view;
   unsigned int i;

   save_master_clock(saved);
   view.now = le64(saved);
   view.count_base = le64(saved + 8);
   view.count = le32(saved + 16);
   CHECK(view.count <= SCHEDULER_CAPACITY);
   for (i = 0; i < view.count; i++)
   {
      view.type[i] = (int32_t)le32(saved + 20 + 12 * i);
      view.time[i] = le64(saved + 24 + 12 * i);
   }
   return view;
}

/* The Count at which a listed event is due. */
static uint32_t get_event_count(const struct clock_view *view, unsigned int i)
{
   struct master_clock clock;

   clock.now = view->now;
   clock.count_base = view->count_base;
   clock.window = COUNT;
   return mclock_count_due(&clock, view->time[i]);
}

static mclock_t time_of(int type)
{
   mclock_t time = 0;
   CHECK(scheduled_event_time(type, &time));
   return time;
}

/***************************************************************************
 * Part one: Count on the master clock
 **************************************************************************/

static void poweron(void)
{
   memset(g_cp0_regs, 0, sizeof(g_cp0_regs));
   memset(&g_dev, 0, sizeof(g_dev));
   PC = &current_instr;
   skip_jump = 0;
   clear_deferred_frame_end();
   /* As poweron_cp0 and the VI do. */
   COUNT = 0x5000;
   master_clock_poweron();
   init_interrupt();
   g_dev.vi.delay = g_dev.vi.next_vi = 5000;
   add_interrupt_event_count(VI_INT, g_dev.vi.next_vi);
}

static void test_count_follows_the_clock(void)
{
   struct clock_view view;
   mclock_t now, si;

   poweron();
   view = view_clock();
   CHECK(view.now == 4 * 0x5000 && view.count_base == 0 && master_clock_now() == view.now);
   /* The wrap marker and the first VI are both behind Count 0x5000. */
   CHECK(view.count == 2 && view.type[0] == SPECIAL_INT && view.time[0] == 0);
   CHECK(view.type[1] == VI_INT && view.time[1] == 4 * 5000);

   /* Time is what the engine adds to the Count word. */
   COUNT += 100;
   CHECK(master_clock_now() == 4 * 0x5000 + 400);

   /* A duration in Count ticks, and the Count at which it ends. */
   now = master_clock_now();
   add_interrupt_event(SI_INT, 0x900);
   CHECK(time_of(SI_INT) == now + 4 * 0x900 && get_event(SI_INT) == COUNT + 0x900);

   /* A write to Count: time does not move, nor does the SI's event; the
    * Count at which it is due moves with the register. What the engine ran
    * before the write is credited first, though nothing has read the clock
    * since. */
   si = time_of(SI_INT);
   COUNT += 0x100;
   translate_event_queue(0xFFFFFF00u);
   now += 4 * 0x100;
   view = view_clock();
   CHECK(COUNT == 0xFFFFFF00u && view.now == now && time_of(SI_INT) == si);
   CHECK(view.count_base == now - INT64_C(4) * 0xFFFFFF00u);
   CHECK(get_event(SI_INT) == 0xFFFFFF00u + 0x800);
   /* The wrap marker goes to where Count 0 now falls. */
   CHECK(time_of(SPECIAL_INT) == now + 4 * 0x100);

   /* Count wraps under the engine; the clock does not. */
   COUNT += 0x180;
   CHECK(COUNT == 0x80 && master_clock_now() == now + 4 * 0x180);
   CHECK(view_clock().now - view_clock().count_base == INT64_C(4) * (INT64_C(0x100000000) + 0x80));
}

static void write_compare(uint32_t value)
{
   /* MTC0 Compare. */
   remove_event(COMPARE_INT);
   add_interrupt_event_count(COMPARE_INT, value);
   COMPARE = value;
   g_cp0_regs[CP0_CAUSE_REG] &= ~CP0_CAUSE_IP7;
}

static void test_compare(void)
{
   const mclock_t period = INT64_C(4) * INT64_C(0x100000000);
   mclock_t now, match;
   int guard;

   poweron();
   /* Take what is due at power-on: the wrap marker, and the VIs that Count
    * 0x5000 is already past. */
   for (guard = 0; guard < 20 && (int)(COUNT - next_interrupt) >= 0; guard++)
      gen_interrupt();
   CHECK(get_next_event_type() == VI_INT && next_interrupt == 25000);

   /* Compare matches the next time Count gets there: ahead, */
   now = master_clock_now();
   write_compare(COUNT + 10);
   CHECK(time_of(COMPARE_INT) == now + 40 && next_interrupt == COUNT + 10);
   /* at this very Count, */
   write_compare(COUNT);
   CHECK(time_of(COMPARE_INT) == now && next_interrupt == COUNT);
   /* and behind, which is almost a whole turn of Count away. */
   write_compare(COUNT - 1);
   CHECK(time_of(COMPARE_INT) == now + period - 4 && get_next_event_type() == VI_INT);

   /* What the engine has run is credited before the match is looked for: a
    * value Count has just passed is a turn away, not behind. */
   COUNT += 8;
   now += 32;
   write_compare(COUNT - 4);
   CHECK(time_of(COMPARE_INT) == now + period - 16);

   /* A match raises IP7 and waits for the next one, a turn of Count later. */
   write_compare(COUNT + 10);
   match = time_of(COMPARE_INT);
   COUNT += 10;
   gen_interrupt();
   CHECK(g_cp0_regs[CP0_CAUSE_REG] & CP0_CAUSE_IP7);
   CHECK(time_of(COMPARE_INT) == match + period && get_event(COMPARE_INT) == COMPARE);
   CHECK(master_clock_now() == match);

   /* A Count write moves the match: it comes when the new Count reaches
    * Compare. */
   now = master_clock_now();
   translate_event_queue(COMPARE - 0x40);
   CHECK(time_of(COMPARE_INT) == now + 4 * 0x40 && master_clock_now() == now);
   /* Written past Compare, the match is a turn away again. */
   translate_event_queue(COMPARE + 0x40);
   CHECK(time_of(COMPARE_INT) == now + period - 4 * 0x40);

   /* It is delivered there: run the machine to it, a turn of Count on. */
   match = time_of(COMPARE_INT);
   g_cp0_regs[CP0_CAUSE_REG] &= ~CP0_CAUSE_IP7;
   g_dev.vi.delay = 0x04000000;
   for (guard = 0; guard < 1000 && !(g_cp0_regs[CP0_CAUSE_REG] & CP0_CAUSE_IP7); guard++)
   {
      /* The engine idles to the next event. */
      if ((int)(next_interrupt - COUNT) > 0)
         COUNT = next_interrupt;
      gen_interrupt();
   }
   CHECK(g_cp0_regs[CP0_CAUSE_REG] & CP0_CAUSE_IP7);
   CHECK(COUNT == COMPARE && master_clock_now() == match);
}

/* Durations in master units: stored exactly, taken at the first Count tick
 * at or after their time, as the device-timing conversion rounds today. */
static void test_master_durations(void)
{
   mclock_t now, time;
   uint32_t cycles;

   poweron();
   now = master_clock_now();

   for (cycles = 0; cycles < 9; cycles++)
   {
      schedule_event(PI_INT, mclock_from_rcp(cycles));
      CHECK(time_of(PI_INT) == now + 3 * cycles);
      CHECK(get_event(PI_INT) == COUNT + (cycles * 3 + 3) / 4);
      remove_event(PI_INT);
   }

   /* A periodic source schedules a period after the time of its last event,
    * so its period is exact though each event is taken on a tick. */
   schedule_event(AI_INT, 1001);
   COUNT = get_event(AI_INT);
   CHECK(master_clock_now() == now + 1004);
   time = time_of(AI_INT);
   remove_event(AI_INT);
   schedule_event_at(AI_INT, time + 1001);
   CHECK(time_of(AI_INT) == now + 2002 && get_event(AI_INT) == 0x5000 + 501);
   remove_event(AI_INT);

   /* No event of the type: nothing is reported. */
   time = -1;
   CHECK(!scheduled_event_time(AI_INT, &time) && time == -1);

   /* Out of range: a time already passed is due now, and one too far ahead
    * for the Count order comes back to its limit. */
   now = master_clock_now();
   schedule_event(SI_INT, -5);
   CHECK(time_of(SI_INT) == now);
   remove_event(SI_INT);
   schedule_event_at(SI_INT, now - 1000);
   CHECK(time_of(SI_INT) == now);
   remove_event(SI_INT);
   schedule_event(SI_INT, SCHEDULE_DELAY_MAX + 1);
   CHECK(time_of(SI_INT) == now + SCHEDULE_DELAY_MAX);
   CHECK(get_event(SI_INT) == COUNT + 0x40000000u);
   remove_event(SI_INT);
   schedule_event_at(SI_INT, INT64_MAX);
   CHECK(time_of(SI_INT) == now + SCHEDULE_DELAY_MAX);
}

/* A state's clock chunk gives the clock and every event's whole time. A
 * state without one (saved before the master clock), or with one that does
 * not fit the rest of the state, is converted from its Counts. */
static void test_state_conversion(void)
{
   static const int kept_types[4] = { VI_INT, SI_INT, PI_INT, COMPARE_INT };
   char queue[EVENT_QUEUE_SAVE_SIZE + 8], edited[EVENT_QUEUE_SAVE_SIZE + 8];
   unsigned char clock[SCHEDULER_SAVE_SIZE], again[SCHEDULER_SAVE_SIZE], bad[SCHEDULER_SAVE_SIZE];
   mclock_t now, saved_time[4];
   struct clock_view view;
   uint32_t saved_count, si_count;
   unsigned int i, guard;

   poweron();
   for (guard = 0; guard < 20 && (int)(COUNT - next_interrupt) >= 0; guard++)
      gen_interrupt();
   translate_event_queue(0x12345678);        /* Count's base is no longer zero */
   add_interrupt_event(SI_INT, 0x900);
   schedule_event(PI_INT, 3001);             /* between two Count ticks */
   write_compare(COUNT - 1);                 /* almost a turn of Count ahead */
   COUNT += 0x40;

   now = master_clock_now();
   saved_count = COUNT;
   save_eventqueue_infos(queue);
   save_master_clock(clock);
   for (i = 0; i < 4; i++)
      saved_time[i] = time_of(kept_types[i]);
   CHECK(view_clock().count_base != 0 && saved_time[2] % 4 != 0);

   /* With its chunk, on a machine that was somewhere else: everything comes
    * back, to the unit. */
   poweron();
   COUNT = saved_count;
   memcpy(edited, queue, sizeof(edited));
   load_eventqueue_infos(edited, -1, clock);
   save_master_clock(again);
   CHECK(memcmp(clock, again, sizeof(clock)) == 0 && master_clock_now() == now);

   /* Without it: the clock of a machine whose Count was never written, and
    * each event at the time its Count stands for, which keeps its distance
    * from now to the tick. */
   poweron();
   COUNT = saved_count;
   memcpy(edited, queue, sizeof(edited));
   load_eventqueue_infos(edited, -1, NULL);
   view = view_clock();
   CHECK(view.now == INT64_C(4) * saved_count && view.count_base == 0);
   for (i = 0; i < 4; i++)
   {
      const mclock_t distance = saved_time[i] - now;
      CHECK(time_of(kept_types[i]) - view.now == (distance + 3) / 4 * 4);
   }
   save_eventqueue_infos(edited);
   CHECK(memcmp(edited, queue, sizeof(queue)) == 0);

   /* A chunk whose clock does not read as the state's Count is not used. */
   poweron();
   COUNT = saved_count + 4;
   memcpy(edited, queue, sizeof(edited));
   load_eventqueue_infos(edited, -1, clock);
   view = view_clock();
   CHECK(view.now == INT64_C(4) * (saved_count + 4) && view.count_base == 0);

   /* Nor is one that no writer produces. */
   poweron();
   COUNT = saved_count;
   memcpy(bad, clock, sizeof(bad));
   bad[16] = SCHEDULER_CAPACITY + 1;
   memcpy(edited, queue, sizeof(edited));
   load_eventqueue_infos(edited, -1, bad);
   CHECK(view_clock().now == INT64_C(4) * saved_count && view_clock().count_base == 0);

   /* The queue section decides what is pending and where. An event it lists
    * at another Count than the chunk's time gives is taken from the section;
    * the others keep their times. */
   poweron();
   COUNT = saved_count;
   memcpy(edited, queue, sizeof(edited));
   si_count = 0;
   for (i = 0; i < SCHEDULER_CAPACITY; i++)
   {
      uint32_t type, count;
      memcpy(&type, edited + 8 * i, 4);
      if (type == UINT32_MAX)
         break;
      if (type != SI_INT)
         continue;
      memcpy(&count, edited + 8 * i + 4, 4);
      si_count = count + 8;
      memcpy(edited + 8 * i + 4, &si_count, 4);
   }
   CHECK(si_count != 0);
   load_eventqueue_infos(edited, -1, clock);
   CHECK(master_clock_now() == now && get_event(SI_INT) == si_count);
   CHECK(time_of(SI_INT) == saved_time[1] + 32);
   CHECK(time_of(VI_INT) == saved_time[0] && time_of(PI_INT) == saved_time[2]
         && time_of(COMPARE_INT) == saved_time[3]);

   /* The wrap marker stands at Count 0, and an older state does not say of
    * which turn. A checkpoint has the wrap phase:
    * once the wrap behind is serviced the marker is for the one ahead.
    * Without the phase it is the nearest, here the one behind. */
   poweron();
   COUNT = saved_count;
   memcpy(edited, queue, sizeof(edited));
   load_eventqueue_infos(edited, 1, NULL);
   CHECK(time_of(SPECIAL_INT) == INT64_C(4) * INT64_C(0x100000000));
   memcpy(edited, queue, sizeof(edited));
   load_eventqueue_infos(edited, 0, NULL);
   CHECK(time_of(SPECIAL_INT) == 0);
   memcpy(edited, queue, sizeof(edited));
   load_eventqueue_infos(edited, -1, NULL);
   CHECK(time_of(SPECIAL_INT) == 0);
}

/* What the walk reached; it has to reach all of it for the test to mean
 * what it says. */
static struct
{
   unsigned long taken, wraps, marker_waits, compare_matches, checks, full, soft_resets,
      count_writes, exact_loads, reinserted_loads, converted_loads, master_durations, reorders,
      slice_wakes, slice_count_writes, slice_loads, frame_ends_kept, late_events_taken;
} reached;

/***************************************************************************
 * Part two: the Count-based queue, as it was
 **************************************************************************/

static struct
{
   uint32_t count, compare, next_interrupt, next_vi, vi_delay, dpc_last;
   /* The time-sliced RSP: a task is running, and the Count it was last
    * brought up to. */
   uint32_t slice_active, slice_last;
} ref;

struct interrupt_event
{
   int type;
   unsigned int count;
};

#define POOL_CAPACITY 16

struct node
{
   struct interrupt_event data;
   struct node *next;
};

struct pool
{
   struct node nodes[POOL_CAPACITY];
   struct node* stack[POOL_CAPACITY];
   size_t index;
};

static struct node* alloc_node(struct pool* p)
{
   if (p->index >= POOL_CAPACITY)
      return NULL;

   return p->stack[p->index++];
}

static void free_node(struct pool* p, struct node* node)
{
   if (p->index == 0 || node == NULL)
      return;

   p->stack[--p->index] = node;
}

static void clear_pool(struct pool* p)
{
   size_t i;

   for(i = 0; i < POOL_CAPACITY; ++i)
      p->stack[i] = &p->nodes[i];

   p->index = 0;
}

struct interrupt_queue
{
   struct pool pool;
   struct node* first;
};

static struct interrupt_queue ref_q;

static void clear_queue(struct interrupt_queue *_q)
{
   _q->first = NULL;
   clear_pool(&_q->pool);
}

static int ref_SPECIAL_done = 0;

static int ref_before_event(unsigned int evt1, unsigned int evt2, int type2)
{
   uint32_t count = ref.count;

   if(evt1 - count < UINT32_C(0x80000000))
   {
      if(evt2 - count < UINT32_C(0x80000000))
      {
         if((evt1 - count) < (evt2 - count))
            return 1;
         return 0;
      }
      else
      {
         if((count - evt2) < UINT32_C(0x10000000))
         {
            switch(type2)
            {
               case SPECIAL_INT:
                  if(ref_SPECIAL_done)
                     return 1;
                  break;
               default:
                  break;
            }
            return 0;
         }
         return 1;
      }
   }
   else return 0;
}

/* Whether an event is still ahead, by the time the new queue holds it at: it
 * has already taken the step when the old one does. */
static int is_ahead(const struct interrupt_event *event)
{
   const struct clock_view view = view_clock();
   unsigned int i;

   for (i = 0; i < view.count; i++)
      if (view.type[i] == event->type && get_event_count(&view, i) == event->count)
         return view.time[i] > view.now;
   return (int32_t)(event->count - ref.count) > 0;
}

/* An event ahead does not go before a frame end that is due. */
static void ref_keep_due_frame_end_first(struct node *event)
{
   const int frame_end = event->data.type == VI_INT && !is_ahead(&event->data);
   struct node **from = &ref_q.first, **to = NULL, **link;

   while (*from != event)
      from = &(*from)->next;
   if (frame_end)
   {
      for (link = &ref_q.first; *link != event && !to; link = &(*link)->next)
         if (is_ahead(&(*link)->data))
            to = link;
   }
   else if (is_ahead(&event->data))
   {
      for (link = &event->next; *link != NULL && !to; link = &(*link)->next)
         if ((*link)->data.type == VI_INT && !is_ahead(&(*link)->data))
            to = &(*link)->next;
   }
   if (!to)
      return;
   reached.frame_ends_kept++;
   *from = event->next;
   if (to == &event->next)
      to = from;
   event->next = *to;
   *to = event;
}

static void ref_add_interrupt_event_count(int type, unsigned int count)
{
   const uint32_t next_interrupt_before = ref.next_interrupt;
   struct node* event;
   struct node* e;
   int special;

   special = (type == SPECIAL_INT);

   if(ref.count > UINT32_C(0x80000000)) ref_SPECIAL_done = 0;

   event = alloc_node(&ref_q.pool);
   if (event == NULL)
      return;

   event->data.count = count;
   event->data.type = type;

   if (ref_q.first == NULL)
   {
      ref_q.first = event;
      event->next = NULL;
      ref.next_interrupt = ref_q.first->data.count;
   }
   else if (ref_before_event(count, ref_q.first->data.count, ref_q.first->data.type) && !special)
   {
      event->next = ref_q.first;
      ref_q.first = event;
      ref.next_interrupt = ref_q.first->data.count;
   }
   else
   {
      for(e = ref_q.first;
            e->next != NULL &&
            (!ref_before_event(count, e->next->data.count, e->next->data.type) || special);
            e = e->next);

      if (e->next == NULL)
      {
         e->next = event;
         event->next = NULL;
      }
      else
      {
         if (!special)
            for(; e->next != NULL && e->next->data.count == count; e = e->next);

         event->next = e->next;
         e->next = event;
      }
   }

   ref_keep_due_frame_end_first(event);
   ref.next_interrupt = ref_q.first == event ? count : next_interrupt_before;
}

static void ref_add_interrupt_event(int type, unsigned int delay)
{
   ref_add_interrupt_event_count(type, ref.count + delay);
}

static void ref_set_next_interrupt_from_queue(void)
{
   uint32_t count = ref.count;

   ref.next_interrupt = (ref_q.first != NULL
         && (ref_q.first->data.count >count
            || (count - ref_q.first->data.count) < UINT32_C(0x80000000)))
      ? ref_q.first->data.count
      : 0;
}

static void ref_remove_interrupt_event(void)
{
   struct node* e = ref_q.first;

   ref_q.first = e->next;

   free_node(&ref_q.pool, e);

   ref_set_next_interrupt_from_queue();
}

static unsigned int ref_get_event(int type)
{
   struct node* e = ref_q.first;

   if (e == NULL)
      return 0;

   if (e->data.type == type)
      return e->data.count;

   for(; e->next != NULL && e->next->data.type != type; e = e->next);

   return (e->next != NULL)
      ? e->next->data.count
      : 0;
}

static int ref_has_interrupt_event(int type)
{
   struct node* event;
   for (event = ref_q.first; event != NULL; event = event->next)
      if (event->data.type == type)
         return 1;
   return 0;
}

static int ref_get_next_event_type(void)
{
   return (ref_q.first == NULL)
      ? 0
      : ref_q.first->data.type;
}

static void ref_remove_event(int type)
{
   struct node* to_del;
   struct node* e = ref_q.first;

   if (e == NULL)
      return;

   if (e->data.type == type)
   {
      ref_q.first = e->next;
      free_node(&ref_q.pool, e);
      ref_set_next_interrupt_from_queue();
   }
   else
   {
      for(; e->next != NULL && e->next->data.type != type; e = e->next);

      if (e->next != NULL)
      {
         to_del = e->next;
         e->next = to_del->next;
         free_node(&ref_q.pool, to_del);
      }
   }
}

static void ref_queue_wrap_marker(void)
{
   uint32_t count = ref.count;
   struct node **link = &ref_q.first;
   struct node *marker = alloc_node(&ref_q.pool);

   if (marker == NULL)
      return;
   marker->data.type = SPECIAL_INT;
   marker->data.count = 0;
   ref_SPECIAL_done = count <= UINT32_C(0x80000000);

   if (count > UINT32_C(0x80000000))
      for (; *link != NULL; link = &(*link)->next)
      {
         uint32_t distance = (*link)->data.count - count;
         if (distance < UINT32_C(0x80000000) && distance >= 0u - count)
            break;
      }
   else
      while (*link != NULL)
         link = &(*link)->next;

   marker->next = *link;
   *link = marker;
}

static void ref_translate_event_queue(unsigned int base)
{
   struct node* e;

   ref_remove_event(COMPARE_INT);
   ref_remove_event(SPECIAL_INT);

   for(e = ref_q.first; e != NULL; e = e->next)
   {
      e->data.count = (e->data.count - ref.count) + base;
   }
   if (ref.slice_active) ref.slice_last += base - ref.count;
   ref.next_vi = (ref.next_vi - ref.count) + base;
   ref.dpc_last += base - ref.count;
   ref.count = base;
   ref_queue_wrap_marker();
   ref_add_interrupt_event_count(COMPARE_INT, ref.compare);
   ref_set_next_interrupt_from_queue();
}

static int ref_save_eventqueue_infos(char *buf)
{
   int len;
   struct node* e;

   len = 0;

   for(e = ref_q.first; e != NULL; e = e->next)
   {
      memcpy(buf + len    , &e->data.type , 4);
      memcpy(buf + len + 4, &e->data.count, 4);
      len += 8;
   }

   memcpy(buf + len, "\xff\xff\xff\xff", 4);
   return len+4;
}

static void ref_load_eventqueue_infos(char *buf, int serviced)
{
   int len = 0;
   clear_queue(&ref_q);
   if (serviced >= 0)
   {
      struct node **tail = &ref_q.first;
      ref_SPECIAL_done = serviced;
      while (ref_q.pool.index < POOL_CAPACITY)
      {
         uint32_t type;
         struct node *event;
         memcpy(&type, buf + len, 4);
         if (type == UINT32_MAX)
            break;
         event = alloc_node(&ref_q.pool);
         event->data.type = type;
         memcpy(&event->data.count, buf + len + 4, 4);
         *tail = event;
         tail = &event->next;
         len += 8;
      }
      *tail = NULL;
      return;
   }
   for (;;)
   {
      uint32_t type, count;
      memcpy(&type, buf + len, 4);
      if (type == UINT32_MAX)
         break;
      memcpy(&count, buf + len + 4, 4);
      ref_add_interrupt_event_count((int)type, count);
      len += 8;
   }
}

static void ref_init_interrupt(void)
{
   ref_SPECIAL_done = 1;

   clear_queue(&ref_q);
   ref_add_interrupt_event_count(SPECIAL_INT, 0);
}

/* check_interrupt, once an interrupt is pending and enabled. */
static void ref_check_interrupt(void)
{
   struct node* event = alloc_node(&ref_q.pool);

   if (event == NULL)
      return;

   event->data.count = ref.next_interrupt = ref.count;
   event->data.type = CHECK_INT;

   if (ref_q.first == NULL)
   {
      ref_q.first = event;
      event->next = NULL;
   }
   else
   {
      event->next = ref_q.first;
      ref_q.first = event;
   }
}

static void ref_special_int_handler(void)
{
   if (ref.count > UINT32_C(0x10000000))
      return;

   ref_SPECIAL_done = 1;
   ref_remove_interrupt_event();
   ref_add_interrupt_event_count(SPECIAL_INT, 0);
}

static void ref_compare_int_handler(void)
{
   ref_remove_interrupt_event();
   ref.count+=count_per_op;
   ref_add_interrupt_event_count(COMPARE_INT, ref.compare);
   ref.count-=count_per_op;
}

static void ref_nmi_int_handler(void)
{
   ref_remove_interrupt_event();
   ref.slice_active = 0;
   ref.dpc_last -= ref.count;
   ref.count = 0;
   ref_init_interrupt();

   ref.vi_delay = ref.next_vi = 5000;
   ref_add_interrupt_event_count(VI_INT, ref.next_vi);
}

/* gen_interrupt, as far as the queue goes. `late`: how many checks are first
 * with an event a whole field late behind each, which is taken with them. */
static void ref_gen_interrupt(int skipping_jump, int late)
{
   if (skipping_jump)
   {
      uint32_t count = ref.count;

      ref.next_interrupt = (ref_q.first->data.count > count
            || (count - ref_q.first->data.count) < UINT32_C(0x80000000))
         ? ref_q.first->data.count
         : 0;
      return;
   }

   switch(ref_q.first->data.type)
   {
      case SPECIAL_INT:
         ref_special_int_handler();
         break;

      case VI_INT:
         ref.dpc_last = ref.count;      /* rdp_sync_clock */
         ref_remove_interrupt_event();
         ref.next_vi += ref.vi_delay;
         ref_add_interrupt_event_count(VI_INT, ref.next_vi);
         break;

      case COMPARE_INT:
         ref_compare_int_handler();
         break;

      case NMI_INT:
         ref_nmi_int_handler();
         break;

      case RSP_SLICE_INT:
         ref_remove_interrupt_event();
         ref.count += slice_wake_ran;
         ref.slice_last = ref.count;
         if (ref.slice_active)
            ref_add_interrupt_event(RSP_SLICE_INT, 48);
         break;

      default:
         ref_remove_interrupt_event();
         if (late)
            ref_gen_interrupt(0, late - 1);
         break;
   }
}

/***************************************************************************
 * Both queues, step by step
 **************************************************************************/

#define ALL_TYPES 13
static const int all_types[ALL_TYPES] = {
   VI_INT, COMPARE_INT, CHECK_INT, SI_INT, PI_INT, SPECIAL_INT,
   AI_INT, SP_INT, DP_INT, HW2_INT, NMI_INT, CART_INT, RSP_SLICE_INT
};
/* What a device schedules and withdraws. */
static const int device_types[8] = { SI_INT, PI_INT, AI_INT, SP_INT, DP_INT, HW2_INT, CART_INT, NMI_INT };

static uint64_t rng_state;

static uint64_t rng(void)
{
   rng_state ^= rng_state << 13;
   rng_state ^= rng_state >> 7;
   rng_state ^= rng_state << 17;
   return rng_state;
}

static uint32_t below(uint32_t bound) { return (uint32_t)(rng() % bound); }

/* Nothing but a load may set the clock; time otherwise only passes. */
static mclock_t last_now;
static int clock_was_set;

static void agree(void)
{
   char ours[EVENT_QUEUE_SAVE_SIZE + 8], theirs[EVENT_QUEUE_SAVE_SIZE + 8];
   const int length = save_eventqueue_infos(ours);
   struct master_clock clock;
   struct clock_view view;
   unsigned int i;

   CHECK(COUNT == ref.count && COMPARE == ref.compare);
   CHECK(next_interrupt == ref.next_interrupt);
   CHECK(length == ref_save_eventqueue_infos(theirs));
   CHECK(memcmp(ours, theirs, (size_t)length) == 0);
   CHECK(interrupt_wrap_marker_serviced() == ref_SPECIAL_done);
   CHECK(get_next_event_type() == ref_get_next_event_type());
   for (i = 0; i < ALL_TYPES; i++)
   {
      CHECK(get_event(all_types[i]) == ref_get_event(all_types[i]));
      CHECK(has_interrupt_event(all_types[i]) == ref_has_interrupt_event(all_types[i]));
   }
   CHECK(g_dev.vi.next_vi == ref.next_vi && g_dev.vi.delay == ref.vi_delay);
   CHECK(g_dev.dp.dpc_clock_last_count == ref.dpc_last);
   CHECK(g_dev.sp.active == ref.slice_active);
   CHECK(!ref.slice_active || g_dev.sp.last_count == ref.slice_last);

   /* The clock reads as Count, on a tick; the saved clock lists the same
    * events, each at a time that is due at the Count the queue section
    * gives it. */
   view = view_clock();
   clock.now = view.now;
   clock.count_base = view.count_base;
   clock.window = COUNT;
   CHECK(mclock_count_at(&clock, view.now) == COUNT);
   CHECK((view.now - view.count_base) % MCLOCK_PER_COUNT == 0 && view.count_base <= view.now);
   CHECK(master_clock_now() == view.now);
   CHECK((int)(8 * view.count + 4) == length);
   for (i = 0; i < view.count; i++)
   {
      uint32_t type, count;
      memcpy(&type, ours + 8 * i, 4);
      memcpy(&count, ours + 8 * i + 4, 4);
      CHECK((uint32_t)view.type[i] == type);
      CHECK(mclock_count_due(&clock, view.time[i]) == count);
   }

   CHECK(clock_was_set || view.now >= last_now);
   last_now = view.now;
   clock_was_set = 0;
}

static void both_poweron(void)
{
   poweron();
   memset(&ref, 0, sizeof(ref));
   ref.count = 0x5000;
   ref_init_interrupt();
   ref.vi_delay = ref.next_vi = 5000;
   ref_add_interrupt_event_count(VI_INT, ref.next_vi);
   clock_was_set = 1;
}

static void both_advance(uint32_t ticks)
{
   COUNT += ticks;
   ref.count += ticks;
}

/* One interrupt check that fires, as every engine makes it. Returns the
 * Count ticks its handler credited. */
static uint32_t both_gen_interrupt(void)
{
   int type = ref_get_next_event_type(), late = 0;
   const uint32_t count = ref.count;

   if (ref_q.first == NULL)
      return 0;
   if (type == CHECK_INT)
   {
      const struct clock_view view = view_clock();

      while (late + 1 < (int)view.count && view.type[late] == CHECK_INT
            && view.now - view.time[late + 1] > MCLOCK_HZ / 50)
         late++;
      type = view.type[late];
      reached.late_events_taken += late != 0;
   }

   reached.taken++;
   if (type == SPECIAL_INT)
   {
      if (count > UINT32_C(0x10000000)) reached.marker_waits++; else reached.wraps++;
   }
   else if (type == COMPARE_INT)
      reached.compare_matches++;
   else if (type == NMI_INT)
      reached.soft_resets++;
   else if (type == RSP_SLICE_INT && ref.slice_active)
      reached.slice_wakes++;

   /* A wake credits a few instructions, or a run of idle-loop wakes. */
   slice_wake_ran = below(4) == 0 ? (48 + 2 * count_per_op) * below(65) : count_per_op * below(3);
   gen_interrupt();
   ref_gen_interrupt(0, late);
   /* The next wake is 48 Count from where the handler left Count. */
   if (type == RSP_SLICE_INT && ref.slice_active)
      CHECK(time_of(RSP_SLICE_INT) == master_clock_now() + INT64_C(4) * 48);
   return type == RSP_SLICE_INT ? slice_wake_ran : 0;
}

static void both_take_due(void)
{
   int guard;
   for (guard = 0; guard < 40 && (int)(COUNT - next_interrupt) >= 0; guard++)
   {
      /* A marker that is first but not yet due is looked at by every check
       * until Count gets there; a few of those are enough. */
      const int waiting = ref_get_next_event_type() == SPECIAL_INT && ref.count > UINT32_C(0x10000000);

      both_gen_interrupt();
      agree();
      /* The engine runs on before its next check. */
      both_advance(count_per_op * below(3));
      if (waiting && guard >= 2)
         break;
   }
}

/* A walk is tame or wild. A tame one stays where a running machine goes:
 * the engine overshoots an event by a few ticks and devices ask for
 * durations of up to a third of a second. A wild one also does what the old
 * queue accepted and no device does: it leaps millions of ticks past due
 * events, and schedules half the Count range ahead and beyond. */
static int wild;

static uint32_t some_delay(void)
{
   switch (below(10))
   {
      case 0:  return below(8);
      case 1:  return 0x900;
      case 2:  return below(0x1000000);
      case 3:  if (wild) return 0x7FFFFFF0u + below(0x20);          /* around half the range */
               return below(20000);
      case 4:  if (wild) return 0x80000000u + below(0x80000000u);   /* already due, by the old rule */
               return below(20000);
      default: return below(20000);
   }
}

static uint32_t some_count(void)
{
   switch (below(8))
   {
      case 0:  return (uint32_t)rng();
      case 1:  return below(0x40);                           /* just past the wrap */
      case 2:  return 0u - below(0x40);                      /* just before it */
      case 3:  return 0x80000000u - 0x20 + below(0x40);
      case 4:  return COMPARE - 0x20 + below(0x40);
      case 5:  return COUNT - below(0x2000);                 /* behind */
      default: return COUNT + below(0x2000);
   }
}

/* The engine runs a little and credits it to the Count word, as it does
 * before a device is touched; nothing reads the clock in between. Returns
 * the time it then is. */
static mclock_t both_run_unread(void)
{
   const mclock_t earlier = master_clock_now();
   const uint32_t ran = count_per_op * below(30);

   both_advance(ran);
   return earlier + INT64_C(4) * ran;
}

/* How many events are pending, without reading the clock. */
static unsigned int pending_events(void)
{
   char queue[EVENT_QUEUE_SAVE_SIZE + 8];
   return (unsigned int)(save_eventqueue_infos(queue) - 4) / 8;
}

static void both_add(int type, uint32_t delay)
{
   const mclock_t now = both_run_unread();
   const int was_pending = has_interrupt_event(type);
   const unsigned int pending = pending_events();

   add_interrupt_event(type, delay);
   ref_add_interrupt_event(type, delay);
   if (pending == SCHEDULER_CAPACITY)
      reached.full++;
   else if (!was_pending)
      CHECK(time_of(type) == now + INT64_C(4) * delay);
}

/* A duration in RCP cycles through the master-unit call is ordered as the
 * same duration rounded up to Count ticks. */
static void both_add_rcp(int type, uint32_t cycles)
{
   const mclock_t now = both_run_unread();
   const int was_pending = has_interrupt_event(type);
   const unsigned int pending = pending_events();

   schedule_event(type, mclock_from_rcp(cycles));
   ref_add_interrupt_event(type, (uint32_t)(((uint64_t)cycles * 3 + 3) / 4));
   reached.master_durations++;
   if (pending < SCHEDULER_CAPACITY && !was_pending)
      CHECK(time_of(type) == now + INT64_C(3) * cycles);
}

static void both_write_compare(uint32_t value)
{
   const mclock_t now = both_run_unread();
   const unsigned int pending = pending_events() - (has_interrupt_event(COMPARE_INT) ? 1 : 0);

   write_compare(value);
   /* The match is never behind, and less than a turn of Count ahead. */
   if (pending < SCHEDULER_CAPACITY)
      CHECK(time_of(COMPARE_INT) >= now && time_of(COMPARE_INT) - now < INT64_C(4) * INT64_C(0x100000000));
   ref_remove_event(COMPARE_INT);
   ref_add_interrupt_event_count(COMPARE_INT, value);
   ref.compare = value;
}

static void both_write_count(uint32_t value)
{
   const mclock_t earlier = master_clock_now();
   uint32_t ran = count_per_op * below(40);
   mclock_t before[ALL_TYPES], after;
   int pending[ALL_TYPES];
   unsigned int i;

   /* MTC0 Count: the instructions run so far are credited and what is due
    * is taken. Unless something was due, nothing has read the clock since
    * the engine ran. */
   both_advance(ran);
   if ((int)(COUNT - next_interrupt) >= 0)
   {
      ran += both_gen_interrupt();
      agree();
   }
   for (i = 0; i < ALL_TYPES; i++)
      pending[i] = scheduled_event_time(all_types[i], &before[i]);

   translate_event_queue(value);
   ref_translate_event_queue(value);
   reached.count_writes++;
   if (ref.slice_active) reached.slice_count_writes++;

   /* The write took no time, and moved no event but the two tied to
    * Count's value. */
   CHECK(master_clock_now() == earlier + INT64_C(4) * ran);
   for (i = 0; i < ALL_TYPES; i++)
   {
      if (all_types[i] == COMPARE_INT || all_types[i] == SPECIAL_INT)
         continue;
      CHECK(scheduled_event_time(all_types[i], &after) == pending[i]);
      CHECK(!pending[i] || after == before[i]);
   }
}

/* The RSP gets a task (do_SP_Task with the time slice on), or its task
 * halts: the wake is queued, or withdrawn. */
static void both_slice_start_or_halt(void)
{
   both_run_unread();
   if (!ref.slice_active)
   {
      g_dev.sp.last_count = ref.slice_last = COUNT;
      g_dev.sp.active = ref.slice_active = 1;
      add_interrupt_event(RSP_SLICE_INT, 48);
      ref_add_interrupt_event(RSP_SLICE_INT, 48);
   }
   else
   {
      g_dev.sp.active = ref.slice_active = 0;
      remove_event(RSP_SLICE_INT);
      ref_remove_event(RSP_SLICE_INT);
   }
}

/* A savestate: the registers and device times the fixed part of a state
 * holds, the queue section, the wrap phase, the clock chunk and the time
 * slice's chunk (a task is live, and the Count since it was brought up). */
struct saved_state
{
   uint32_t count, compare, next_interrupt, next_vi, vi_delay, dpc_last, slice_active, slice_elapsed;
   int phase;
   char queue[EVENT_QUEUE_SAVE_SIZE + 8];
   unsigned char clock[SCHEDULER_SAVE_SIZE];
};

static void both_save(struct saved_state *state)
{
   char theirs[EVENT_QUEUE_SAVE_SIZE + 8];
   int length;

   memset(state, 0, sizeof(*state));
   state->count = COUNT;
   state->compare = COMPARE;
   state->next_interrupt = next_interrupt;
   state->next_vi = g_dev.vi.next_vi;
   state->vi_delay = g_dev.vi.delay;
   state->dpc_last = g_dev.dp.dpc_clock_last_count;
   state->slice_active = g_dev.sp.active;
   state->slice_elapsed = COUNT - g_dev.sp.last_count;
   state->phase = interrupt_wrap_marker_serviced();
   length = save_eventqueue_infos(state->queue);
   save_master_clock(state->clock);
   CHECK(length == ref_save_eventqueue_infos(theirs) && memcmp(state->queue, theirs, (size_t)length) == 0);
}

/* exact: the queue comes back as listed, with its wrap phase (a
 * checkpoint). Otherwise the events are queued again one by
 * one. with_clock: the state has the clock chunk; without it the state is
 * from before the master clock. */
static void both_load(const struct saved_state *state, int exact, int with_clock)
{
   char queue[EVENT_QUEUE_SAVE_SIZE + 8];
   struct saved_state resaved;

   COUNT = ref.count = state->count;
   COMPARE = ref.compare = state->compare;
   next_interrupt = ref.next_interrupt = state->next_interrupt;
   g_dev.vi.next_vi = ref.next_vi = state->next_vi;
   g_dev.vi.delay = ref.vi_delay = state->vi_delay;
   g_dev.dp.dpc_clock_last_count = ref.dpc_last = state->dpc_last;

   memcpy(queue, state->queue, sizeof(queue));
   load_eventqueue_infos(queue, exact ? state->phase : -1, with_clock ? state->clock : NULL);
   /* Without the phase the old queue kept the loading session's, which could
    * hold the next VI for a turn of Count; a load now takes the phase the
    * state implies (emu_unit_savestate_wrap_phase_test checks which). The
    * reference queues the events again under the same phase. Queueing does
    * not change the phase below Count 0x80000000 and sets 0 above, as the
    * derivation does, so the phase after the load is the derived one. */
   if (!exact)
      ref_SPECIAL_done = interrupt_wrap_marker_serviced();
   memcpy(queue, state->queue, sizeof(queue));
   ref_load_eventqueue_infos(queue, exact ? state->phase : -1);
   clock_was_set = 1;
   /* As a load does: a task is live only with its wake in the queue. */
   g_dev.sp.active = state->slice_active && has_interrupt_event(RSP_SLICE_INT);
   ref.slice_active = state->slice_active && ref_has_interrupt_event(RSP_SLICE_INT);
   g_dev.sp.last_count = ref.slice_last = state->count - state->slice_elapsed;
   if (ref.slice_active) reached.slice_loads++;

   if (exact) reached.exact_loads++; else reached.reinserted_loads++;
   if (!with_clock) reached.converted_loads++;

   if (exact)
   {
      /* A checkpoint saved again at once is the same queue section, and
       * with its clock chunk the same clock: every time came back. */
      both_save(&resaved);
      CHECK(memcmp(resaved.queue, state->queue, sizeof(resaved.queue)) == 0);
      if (with_clock)
         CHECK(memcmp(resaved.clock, state->clock, sizeof(resaved.clock)) == 0);
   }
   else
   {
      both_save(&resaved);
      if (memcmp(resaved.queue, state->queue, sizeof(resaved.queue)) != 0)
         reached.reorders++;
   }
}

static void walk(uint64_t seed, unsigned long steps)
{
   struct saved_state kept, now_state;
   int have_kept = 0;

   step_seed = seed;
   wild = (int)(seed & 1);
   rng_state = seed * UINT64_C(0x9E3779B97F4A7C15) + 1;
   both_poweron();
   step_name = "power-on";
   step_number = 0;
   agree();

   for (step_number = 1; step_number <= steps; step_number++)
   {
      const uint32_t choice = below(100);

      if (choice < 30)
      {
         step_name = "run to the next event";
         if ((int)(next_interrupt - COUNT) > 0)
            both_advance(next_interrupt - COUNT + count_per_op * below(4));
         else
            both_advance(count_per_op * below(8));
         both_take_due();
      }
      else if (choice < 40)
      {
         step_name = "run";
         both_advance(wild && below(4) == 0 ? below(0x30000000) : below(3000));
         both_take_due();
      }
      else if (choice < 42)
      {
         step_name = "RSP task starts or halts";
         both_slice_start_or_halt();
      }
      else if (choice < 54)
      {
         const int type = device_types[below(below(40) == 0 ? 8 : 7)];
         step_name = "add after a delay";
         if (wild && below(150) == 0)
         {
            /* More events than the queue holds: the surplus is dropped. */
            int i;
            for (i = 0; i < SCHEDULER_CAPACITY + 2; i++)
            {
               both_add(device_types[below(7)], some_delay());
               agree();
            }
         }
         /* A second event of a type is a rarity the old queue allowed. */
         else if (!has_interrupt_event(type) || below(12) == 0)
            both_add(type, some_delay());
      }
      else if (choice < 60)
      {
         const int type = device_types[below(7)];
         step_name = "add after RCP cycles";
         if (!has_interrupt_event(type))
            both_add_rcp(type, below(4) == 0 ? below(0x10000000) : below(30000));
      }
      else if (choice < 66)
      {
         const int type = device_types[below(7)];
         uint32_t count;
         step_name = "add at a Count";
         both_run_unread();
         count = wild ? some_count() : COUNT + below(0x2000);
         if (!has_interrupt_event(type) || below(12) == 0)
         {
            const unsigned int pending = pending_events();
            add_interrupt_event_count(type, count);
            ref_add_interrupt_event_count(type, count);
            if (pending == SCHEDULER_CAPACITY) reached.full++;
         }
      }
      else if (choice < 72)
      {
         const int type = below(8) == 0 ? VI_INT : device_types[below(8)];
         step_name = "remove";
         remove_event(type);
         ref_remove_event(type);
         if (type == VI_INT)
         {
            /* Whoever withdraws the VI schedules it again. */
            g_dev.vi.next_vi = ref.next_vi = COUNT + 1 + below(5000);
            add_interrupt_event_count(VI_INT, g_dev.vi.next_vi);
            ref_add_interrupt_event_count(VI_INT, ref.next_vi);
         }
      }
      else if (choice < 78)
      {
         step_name = "interrupt check";
         both_run_unread();
         g_dev.r4300.mi.regs[MI_INTR_REG] = g_dev.r4300.mi.regs[MI_INTR_MASK_REG] = 1;
         g_cp0_regs[CP0_STATUS_REG] = CP0_STATUS_IE | UINT32_C(0xFF00);
         if (pending_events() == SCHEDULER_CAPACITY) reached.full++;
         check_interrupt();
         ref_check_interrupt();
         reached.checks++;
      }
      else if (choice < 84)
      {
         step_name = "Compare write";
         both_write_compare(some_count());
      }
      else if (choice < 90)
      {
         step_name = "Count write";
         both_write_count(some_count());
      }
      else if (choice < 92)
      {
         step_name = "idle-loop skip";
         skip_jump = 0x80001000u;
         gen_interrupt();
         if (ref_q.first != NULL)
            ref_gen_interrupt(1, 0);
      }
      else if (choice < 96)
      {
         /* What every save does on the interpreters, and a load of the
          * state just saved in each of its forms. */
         step_name = "save and load";
         both_run_unread();
         both_save(&now_state);
         both_load(&now_state, below(2), below(3) != 0);
         if (!have_kept || below(4) == 0)
         {
            both_save(&kept);
            have_kept = 1;
         }
      }
      else if (have_kept)
      {
         step_name = "load an earlier state";
         both_load(&kept, below(2), below(3) != 0);
      }

      agree();
   }
}

int main(void)
{
   uint64_t seed;

   test_count_follows_the_clock();
   test_compare();
   test_master_durations();
   test_state_conversion();

   for (seed = 1; seed <= 48; seed++)
      walk(seed, 20000);

   if (getenv("EVENT_QUEUE_TEST_REPORT"))
      fprintf(stderr, "taken %lu wraps %lu marker_waits %lu compare_matches %lu checks %lu full %lu soft_resets %lu\n"
            "count_writes %lu exact_loads %lu reinserted_loads %lu converted_loads %lu master_durations %lu reorders %lu\n"
            "slice_wakes %lu slice_count_writes %lu slice_loads %lu frame_ends_kept %lu late_events_taken %lu\n",
            reached.taken, reached.wraps, reached.marker_waits, reached.compare_matches, reached.checks,
            reached.full, reached.soft_resets, reached.count_writes, reached.exact_loads,
            reached.reinserted_loads, reached.converted_loads, reached.master_durations, reached.reorders,
            reached.slice_wakes, reached.slice_count_writes, reached.slice_loads,
            reached.frame_ends_kept, reached.late_events_taken);

   step_name = "coverage";
   CHECK(reached.taken > 100000 && reached.wraps > 100 && reached.marker_waits > 100);
   CHECK(reached.compare_matches > 100 && reached.checks > 1000 && reached.soft_resets > 10);
   CHECK(reached.count_writes > 1000 && reached.full > 10 && reached.master_durations > 1000);
   CHECK(reached.exact_loads > 100 && reached.reinserted_loads > 100 && reached.converted_loads > 100);
   CHECK(reached.reorders > 10);
   CHECK(reached.frame_ends_kept > 100 && reached.late_events_taken > 100);
   CHECK(reached.slice_wakes > 10000 && reached.slice_count_writes > 1000 && reached.slice_loads > 1000);
   return 0;
}
