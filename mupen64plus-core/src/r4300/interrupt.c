/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - interrupt.c                                              *
 *   Mupen64Plus homepage: http://code.google.com/p/mupen64plus/           *
 *   Copyright (C) 2002 Hacktarux                                          *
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

#define M64P_CORE_PROTOTYPES 1

#include "interrupt.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "ai/ai_controller.h"
#include "api/callbacks.h"
#include "api/m64p_types.h"
#include "pifbootrom/pifbootrom.h"
#include "cached_interp.h"
#include "cp0_private.h"
#include "cpu_time_model.h"
#include "dd/dd_controller.h"
#include "exception.h"
#include "idle_yield.h"
#include "main/main.h"
#include "main/device.h"
#include "main/master_clock.h"
#include "main/savestates.h"
#include "main/scheduler.h"
#include "mi_controller.h"
#include "new_dynarec/new_dynarec.h"
#include "pi/pi_controller.h"
#include "plugin/plugin.h"
#include "r4300.h"
#include "tlb.h"
#include "r4300_core.h"
#include "rdp/rdp_core.h"
#include "recomp.h"
#include "reset.h"
#include "ri/dma_work.h"
#include "ri/rdram_guard.h"
#include "rsp/rsp_core.h"
#include "si/si_controller.h"
#include "vi/vi_controller.h"

#include <boolean.h>

extern int retro_return(bool just_flipping);

int interrupt_unsafe_state = 0;

/* Frame-end switch to the frontend (see take_deferred_frame_end). Pending: a
 * VI was taken where the core cannot yield. Forced: the pending switch waits
 * for the interrupt check that ends the branch whose delay slot took the VI,
 * so next_interrupt holds Count until that check runs and puts the real value
 * back. That check then calls gen_interrupt even when no event is due; it
 * handles exactly the events it would have handled anyway, so the emulated
 * instruction stream is unchanged. Nothing between the delay slot and that
 * check reads or writes next_interrupt (an idle-loop skip needs a NOP slot). */
static int frame_end_pending;
static int frame_end_forced;
static uint32_t frame_end_next_interrupt;

/* Whole-instruction point: not inside an instruction's own interrupt check
 * and not inside a branch delay slot (whose branch has yet to finish).
 * new_dynarec does not keep the delay_slot flag (and keeps its cycle counter
 * relative to next_interrupt, which force_interrupt_check would disturb), so
 * there only the instruction's own check defers the switch. */
static int frame_end_can_switch(void)
{
#ifdef NEW_DYNAREC
   if (r4300emu == CORE_DYNAREC)
      return !interrupt_unsafe_state;
#endif
   return !interrupt_unsafe_state && !g_dev.r4300.delay_slot;
}

static void switch_to_frontend_if_pending(void)
{
   if (frame_end_pending && frame_end_can_switch())
   {
      frame_end_pending = 0;
      retro_return(false);
   }
}

static void force_interrupt_check(void)
{
   frame_end_next_interrupt = next_interrupt;
   next_interrupt = g_cp0_regs[CP0_COUNT_REG];
   frame_end_forced = 1;
}

void take_deferred_frame_end(void)
{
   if (!frame_end_pending || frame_end_forced)
      return;
   if (frame_end_can_switch())
      switch_to_frontend_if_pending();
   else
      force_interrupt_check();
}

int frame_can_end_after_store(void)
{
#ifdef NEW_DYNAREC
   return r4300emu != CORE_DYNAREC;
#else
   return 1;
#endif
}

void end_frame_after_store(void)
{
   frame_end_pending = 1;
   take_deferred_frame_end();
}

void clear_deferred_frame_end(void)
{
   frame_end_pending = 0;
   frame_end_forced = 0;
}

int frame_end_waiting(void)
{
   return frame_end_pending || frame_end_forced;
}

/***************************************************************************
 * Machine time
 *
 * Events are held at their master time (main/scheduler.h) and the clock is
 * main/master_clock.h. The engines see neither: they advance the COP0 Count
 * word and call gen_interrupt once (int)(Count - next_interrupt) >= 0, so
 * this file keeps next_interrupt at the Count where the next event is due.
 **************************************************************************/

/* Defined here, where most of its writers are, so that tests linking this
 * file alone need nothing more (see idle_yield.h). */
int idle_yield_disturbed;

static struct master_clock master_clock;
static struct scheduler q;

const struct scheduler *interrupt_queue(void)
{
   return &q;
}

/* Credits the clock with what the engine has run and returns the time. */
static mclock_t fold_clock(void)
{
   mclock_fold(&master_clock, g_cp0_regs[CP0_COUNT_REG]);
   return master_clock.now;
}

mclock_t master_clock_now(void)
{
   return fold_clock();
}

void master_clock_poweron(void)
{
   mclock_poweron(&master_clock, g_cp0_regs[CP0_COUNT_REG]);
}

/* A write of `count` to COP0 Count: the register moves against the clock. */
static void write_count(uint32_t count)
{
   fold_clock();
   mclock_set_count(&master_clock, count);
   g_cp0_regs[CP0_COUNT_REG] = count;
}

/* Count ticks since Count's base, as of the last fold. */
static int64_t count_ticks(void)
{
   return (master_clock.now - master_clock.count_base) >> 2;
}

/* The first time, from tick `from` on, at which Count reads `count`. */
static mclock_t next_time_of_count(uint32_t count, int64_t from)
{
   return master_clock.count_base + (from + (uint32_t)(count - (uint32_t)from)) * MCLOCK_PER_COUNT;
}

/* The time meant by an event given as a Count value. Compare matches the
 * next time Count gets there, now included; anything else is taken as the
 * nearest such time, which may be behind (an event already due). */
static mclock_t time_of_count(int type, uint32_t count)
{
   fold_clock();
   return type == COMPARE_INT
      ? next_time_of_count(count, count_ticks())
      : mclock_time_of_count(&master_clock, count);
}

/* The Count at which an event is due. */
static uint32_t count_of(const struct scheduler_event *event)
{
   return mclock_count_due(&master_clock, event->time);
}

/***************************************************************************
 * The order of the Count-based queue
 *
 * Until the machine-time epoch the queue keeps, exactly, the order the
 * Count-based queue gave, because that order is emulated behaviour: it
 * decides which event an interrupt check takes. It is taken from each
 * event's Count and the current Count modulo 2^32, and so is not master
 * order where an event is half the Count range or more away, where Count
 * wraps (the SPECIAL_INT marker at Count 0), and for an interrupt check
 * (CHECK_INT goes first whatever is overdue). An event is taken when it is
 * first in this order and the engine's check fires, not by its time.
 **************************************************************************/

static int SPECIAL_done = 0;

/* Whether an event at Count evt1 goes before one of type2 at Count evt2,
 * seen from Count `count`. */
static int before_event(unsigned int evt1, unsigned int evt2, int type2, uint32_t count)
{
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
                  if(SPECIAL_done)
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

/* The one departure from that order: an event still ahead does not go before a
 * frame end (VI_INT) that is due. The Count-based queue put a frame end that
 * was already late when it was queued behind everything else, and a new Compare
 * before one that waited behind a serviced marker; the frontend, which gets
 * control back only when a frame ends, then waited for that later event, up to
 * 91 s for Compare. Only a program that runs a whole field without a branch, or
 * writes Compare before its first, gets there. */
static unsigned int keep_due_frame_end_first(int type, mclock_t time, unsigned int position)
{
   const mclock_t now = master_clock.now;
   unsigned int i;

   if (type == VI_INT && time <= now)
   {
      for (i = 0; i < position; i++)
         if (q.events[i].time > now)
            return i;
   }
   else if (time > now)
   {
      for (i = position; i < q.count; i++)
         if (q.events[i].type == VI_INT && q.events[i].time <= now)
            return i + 1;
   }
   return position;
}

/* Puts an event due at `time` in the queue, ordered as seen from Count
 * `count_now` (the current Count, except where Compare is queued again from
 * its own handler). */
static void place_event(int type, mclock_t time, uint32_t count_now)
{
   const uint32_t count = mclock_count_due(&master_clock, time);
   const int special = (type == SPECIAL_INT);
   unsigned int position;

   if(count_now > UINT32_C(0x80000000)) SPECIAL_done = 0;

   if (q.count >= SCHEDULER_CAPACITY)
   {
      DebugMessage(M64MSG_ERROR, "Failed to allocate node for new interrupt event");
      return;
   }

   /* Ahead of the first event that it goes before, so behind any already
    * queued for the same Count; the wrap marker always goes last. */
   position = 0;
   while (position < q.count &&
         (special || !before_event(count, count_of(&q.events[position]), q.events[position].type, count_now)))
      position++;
   position = keep_due_frame_end_first(type, time, position);

   if (position == 0)
      next_interrupt = count;

   scheduler_insert_at(&q, position, type, time, 0);
}

/* Queues an event. One of its type already queued is reported; the new
 * one is queued all the same. */
static void queue_event(int type, mclock_t time, uint32_t count_now)
{
   if (get_event(type))
   {
      DebugMessage(M64MSG_WARNING, "two events of type 0x%x in interrupt queue", type);
   }

   place_event(type, time, count_now);
}

void schedule_event(int type, mclock_t delay)
{
   const mclock_t now = fold_clock();

   if (delay < 0)
      delay = 0;
   else if (delay > SCHEDULE_DELAY_MAX)
      delay = SCHEDULE_DELAY_MAX;
   queue_event(type, now + delay, g_cp0_regs[CP0_COUNT_REG]);
}

void schedule_event_at(int type, mclock_t time)
{
   const mclock_t now = fold_clock();

   schedule_event(type, time < now ? 0 : time - now);
}

int scheduled_event_time(int type, mclock_t *time)
{
   const int position = scheduler_find(&q, type);

   if (position < 0)
      return 0;
   *time = q.events[position].time;
   return 1;
}

/* Any 32-bit delay, as the Count-based queue took it: half the Count range
 * or more ahead is an event already due. */
void add_interrupt_event(int type, unsigned int delay)
{
   const mclock_t now = fold_clock();
   queue_event(type, now + mclock_from_count(delay), g_cp0_regs[CP0_COUNT_REG]);
}

/* For an event whose only queued instance the caller has just taken off the
 * queue (the Count-budgeted RSP's periodic wake): skips the duplicate scan.
 * The time and the placement are add_interrupt_event's. */
void add_unique_interrupt_event(int type, unsigned int delay)
{
   const mclock_t now = fold_clock();
   place_event(type, now + mclock_from_count(delay), g_cp0_regs[CP0_COUNT_REG]);
}

void add_interrupt_event_count(int type, unsigned int count)
{
   const mclock_t time = time_of_count(type, count);
   queue_event(type, time, g_cp0_regs[CP0_COUNT_REG]);
}

/* next_interrupt for the current queue head: its Count, or 0 when the head
 * is more than half the Count range behind (the wrap marker's case). */
static void set_next_interrupt_from_queue(void)
{
   const uint32_t count = g_cp0_regs[CP0_COUNT_REG];
   const uint32_t head = q.count != 0 ? count_of(&q.events[0]) : 0;

   next_interrupt = (q.count != 0
         && (head > count
            || (count - head) < UINT32_C(0x80000000)))
      ? head
      : 0;
}

static void remove_interrupt_event(void)
{
   scheduler_remove_at(&q, 0);

   set_next_interrupt_from_queue();
}

static void queue_wrap_marker(void);

/* Whether the queue of a loaded state gets to its VI event within a second.
 * Only a damaged one does not: a field lasts 43 ms at most. An event ahead of
 * the VI holds it up if it is due later, and so does a wrap marker that
 * special_int_handler would leave where it is. A marker that is not at Count
 * 0 would do so once the VI event in front of it is taken. */
int loaded_frame_end_is_near(void)
{
   const mclock_t now = fold_clock();
   const uint32_t count = g_cp0_regs[CP0_COUNT_REG];
   const int vi = scheduler_find(&q, VI_INT);
   int i;

   if (vi < 0 || q.events[vi].time - now < -MCLOCK_HZ
         || (int32_t)(next_interrupt - count) > MCLOCK_HZ / MCLOCK_PER_COUNT)
      return 0;
   for (i = 0; i < (int)q.count; i++)
   {
      const mclock_t ahead = q.events[i].time - now;
      const int marker = q.events[i].type == SPECIAL_INT;

      if (marker && count_of(&q.events[i]) != 0)
         return 0;
      if (i < vi && (ahead > MCLOCK_HZ || (marker && ahead <= 0 && count > UINT32_C(0x10000000))))
         return 0;
   }
   return q.events[vi].time - now <= MCLOCK_HZ;
}

void restart_loaded_events(void)
{
   DebugMessage(M64MSG_WARNING, "savestate: its pending events are damaged; the video interrupt starts over");
   scheduler_clear(&q);
   queue_wrap_marker();
   add_interrupt_event_count(COMPARE_INT, g_cp0_regs[CP0_COMPARE_REG]);
   set_next_interrupt_from_queue();
}

unsigned int get_event(int type)
{
   const int position = scheduler_find(&q, type);

   return position >= 0
      ? count_of(&q.events[position])
      : 0;
}

int has_interrupt_event(int type)
{
   return scheduler_find(&q, type) >= 0;
}

int get_next_event_type(void)
{
   return (q.count == 0)
      ? 0
      : q.events[0].type;
}

/* Drops the first event of this type. Dropping the head moves the next
 * interrupt check to the new head; otherwise the check would come at the
 * dropped event's Count and take whatever is first then, early. */
void remove_event(int type)
{
   const int position = scheduler_find(&q, type);

   if (position < 0)
      return;

   scheduler_remove_at(&q, (unsigned int)position);
   if (position == 0)
      set_next_interrupt_from_queue();
}

/* Queues the wrap marker (SPECIAL_INT at Count 0) where Count 0 falls for
 * the current Count. queue_event always appends it, which is right only
 * while the wrap is more than half the Count range away: below 0x80000000
 * the marker goes last and counts as passed (SPECIAL_done), above it every
 * event due after the wrap must come after the marker. */
static void queue_wrap_marker(void)
{
   const uint32_t count = g_cp0_regs[CP0_COUNT_REG];
   unsigned int position = 0;

   if (q.count >= SCHEDULER_CAPACITY)
   {
      DebugMessage(M64MSG_ERROR, "Failed to allocate node for new interrupt event");
      return;
   }
   SPECIAL_done = count <= UINT32_C(0x80000000);

   if (count > UINT32_C(0x80000000))
      for (; position < q.count; position++)
      {
         uint32_t distance = count_of(&q.events[position]) - count;
         if (distance < UINT32_C(0x80000000) && distance >= 0u - count)
            break;
      }
   else
      position = q.count;

   fold_clock();
   scheduler_insert_at(&q, position, SPECIAL_INT, mclock_next_count_wrap(&master_clock), 0);
}

/* A write of base to Count. Count is the only thing it changes: the clock
 * and every event stay where they are in master time (VI, AI, PI, SI, SP and
 * DP run on their own clocks), so each keeps its distance from now. What is
 * tied to Count's value moves: Compare fires when the new Count reaches it,
 * the wrap marker goes back to Count 0, and the devices that still keep a
 * time as a Count (the VI's next_vi, the RDP clock's last reading, the
 * time-sliced RSP's last_count) are shifted with it. The new Count is in place before Compare and the marker
 * are queued, since the queue order is taken relative to Count; the wrap
 * marker goes in first so that a Compare already passed waits behind it for
 * the next match; and next_interrupt follows the new head. */
void translate_event_queue(unsigned int base)
{
   const uint32_t count = g_cp0_regs[CP0_COUNT_REG];

   remove_event(COMPARE_INT);
   remove_event(SPECIAL_INT);

   /* The VI keeps the Count of its next interrupt to schedule the one after
    * and to compute VI_CURRENT; it moves with the register. So does the
    * Count the time-sliced RSP was last brought up to. */
   g_dev.vi.next_vi = (g_dev.vi.next_vi - count) + base;
   if (g_dev.sp.active) g_dev.sp.last_count += base - count;
   /* Count writes change the epoch, preserving elapsed time for the RDP. */
   g_dev.dp.dpc_clock_last_count += base - count;
   write_count(base);
   queue_wrap_marker();
   add_interrupt_event_count(COMPARE_INT, g_cp0_regs[CP0_COMPARE_REG]);
   set_next_interrupt_from_queue();
}

int save_eventqueue_infos(char *buf)
{
   const uint32_t end = UINT32_MAX;
   unsigned int i;
   int len = 0;

   for (i = 0; i < q.count; i++)
   {
      const uint32_t type = (uint32_t)q.events[i].type;
      const uint32_t count = count_of(&q.events[i]);
      memcpy(buf + len    , &type , 4);
      memcpy(buf + len + 4, &count, 4);
      len += 8;
   }

   memcpy(buf + len, &end, 4);
   return len+4;
}

void save_master_clock(unsigned char *payload)
{
   fold_clock();
   scheduler_save(&master_clock, &q, payload);
}

int interrupt_wrap_marker_serviced(void)
{
   return SPECIAL_done;
}

/* The wrap phase of a state that does not record one: saved by a core that
 * wrote PRIQ's phase for the x86-64 recompiler it had only (payload 2), or before PRIQ.
 * Such a core queued the events again on load with whatever phase the loading
 * session had, so a session past Count 0x80000000 (phase 0) loading a state
 * just below 0x10000000 could put the next VI behind a serviced marker, which
 * refuses service above 0x10000000 and so held the VI for a turn of Count.
 *
 * Above Count 0x80000000 queueing an event sets the phase to 0 anyway, and
 * from 0x10000000 up to there no ordering consults it. Below, the marker's
 * master time tells: due at or before now, it stands for the wrap just
 * passed and has not been serviced (0); after now, for the next wrap (1).
 * Without that time (no clock chunk, or one that does not match the queue)
 * the phase is 1, the guess that cannot hold anything: if it is wrong, events
 * queued after the load go ahead of a marker that is overdue, and the marker
 * is serviced at the next wrap instead of at once. Servicing it only moves it
 * to the next wrap, so that changes the marker's place in the queue and
 * nothing else. A wrong 0 is the hold described above. */
static int legacy_wrap_phase(const char *buf, const struct scheduler *saved, uint32_t count_now)
{
   unsigned int index;

   if (count_now > UINT32_C(0x80000000))
      return 0;
   if (count_now > UINT32_C(0x10000000))
      return 1;
   for (index = 0; index < SCHEDULER_CAPACITY; index++)
   {
      uint32_t type, count;

      memcpy(&type, buf + 8 * index, 4);
      if (type == UINT32_MAX)
         break;
      memcpy(&count, buf + 8 * index + 4, 4);
      if (type == SPECIAL_INT && count == 0
            && index < saved->count
            && saved->events[index].type == SPECIAL_INT
            && count_of(&saved->events[index]) == 0)
         return saved->events[index].time > master_clock.now;
   }
   return 1;
}

/* Loads a saved queue. `phase` is the wrap phase, or -1 for the one the
 * state implies; `exact` keeps the saved order rather than queueing the
 * events again one by one. */
static void load_queue(char *buf, int phase, int exact, const unsigned char *saved_clock)
{
   const uint32_t count_now = g_cp0_regs[CP0_COUNT_REG];
   struct scheduler saved;
   unsigned int index;
   int len = 0;

   /* The clock, and with it each event's whole time. It must agree with the
    * Count the state holds. A state from before the master clock has only
    * Counts: it gets the clock of a machine that has run since power-on
    * without a write to Count, and each event the time its Count stands
    * for (time_of_count). The wrap marker of a checkpoint whose wrap has
    * been serviced stands for the next one. */
   scheduler_clear(&saved);
   if (saved_clock != NULL)
   {
      struct master_clock loaded = master_clock;
      if (scheduler_load(&loaded, &saved, saved_clock)
            && mclock_count_at(&loaded, loaded.now) == count_now)
      {
         loaded.window = count_now;
         master_clock = loaded;
      }
      else
      {
         scheduler_clear(&saved);
         saved_clock = NULL;
      }
   }
   if (saved_clock == NULL)
      mclock_poweron(&master_clock, count_now);

   /* The queue section says what is pending and in which order. An exact
    * checkpoint carries the service order, deadline and wrap phase:
    * insertion would order a pending marker against another phase and could
    * replace the serialized deadline. Otherwise the events are queued again
    * one by one, as they always were, under the phase the saving core had
    * (legacy_wrap_phase), not the loading session's. */
   scheduler_clear(&q);
   SPECIAL_done = phase >= 0 ? phase : legacy_wrap_phase(buf, &saved, count_now);
   for (index = 0; index < SCHEDULER_CAPACITY; index++)
   {
      uint32_t type, count;
      mclock_t time;

      memcpy(&type, buf + len, 4);
      if (type == UINT32_MAX)
         break;
      memcpy(&count, buf + len + 4, 4);
      len += 8;

      if (index < saved.count
            && saved.events[index].type == (int32_t)type
            && count_of(&saved.events[index]) == count)
         time = saved.events[index].time;
      else if (type == SPECIAL_INT && count == 0 && exact && phase == 1)
         time = mclock_next_count_wrap(&master_clock);
      else
         time = time_of_count((int)type, count);

      if (exact)
         scheduler_insert_at(&q, q.count, (int)type, time, 0);
      else
         queue_event((int)type, time, count_now);
   }
}

void load_eventqueue_infos(char *buf, int serviced, const unsigned char *saved_clock)
{
   load_queue(buf, serviced, serviced >= 0, saved_clock);
}

void requeue_eventqueue(void)
{
   char buf[EVENT_QUEUE_SAVE_SIZE];
   unsigned char clock[SCHEDULER_SAVE_SIZE];

   save_eventqueue_infos(buf);
   save_master_clock(clock);
   load_queue(buf, SPECIAL_done, 0, clock);
}

void init_interrupt(void)
{
   SPECIAL_done = 1;
   /* Every caller sets next_interrupt afresh; a pending frame end survives
    * (it is taken at the next whole-instruction point). */
   frame_end_forced = 0;


   scheduler_clear(&q);
   add_interrupt_event_count(SPECIAL_INT, 0);
}

void check_interrupt(void)
{
   if (g_dev.r4300.mi.regs[MI_INTR_REG] & g_dev.r4300.mi.regs[MI_INTR_MASK_REG])
      g_cp0_regs[CP0_CAUSE_REG] |= CP0_CAUSE_IP2;
   else
      g_cp0_regs[CP0_CAUSE_REG] &= ~CP0_CAUSE_IP2;
   if ((g_cp0_regs[CP0_STATUS_REG] & (CP0_STATUS_IE | CP0_STATUS_EXL | CP0_STATUS_ERL)) != CP0_STATUS_IE) return;
   if (g_cp0_regs[CP0_STATUS_REG] & g_cp0_regs[CP0_CAUSE_REG] & UINT32_C(0xFF00))
   {
      if (q.count >= SCHEDULER_CAPACITY)
      {
         DebugMessage(M64MSG_ERROR, "Failed to allocate node for new interrupt event");
         return;
      }

      /* Due now and first, ahead of anything overdue. */
      next_interrupt = g_cp0_regs[CP0_COUNT_REG];
      scheduler_insert_at(&q, 0, CHECK_INT, fold_clock(), 0);
   }
}

/* Delivers an interrupt exception. A synchronous exception taken while the
 * interrupt was pending left its code in Cause, so the code is reset here
 * rather than relying on whoever raised the interrupt to clear it. CE is
 * cleared too: every exception writes it, 0 for all but coprocessor-unusable
 * ones (ares cpu/exceptions.cpp trigger(); n64-systemtest
 * exception_instructions "SoftwareInterrupt*" preset CE to 2 first). */
static void wrapped_exception_general(void)
{
   g_cp0_regs[CP0_CAUSE_REG] &= ~(CP0_CAUSE_EXCCODE_MASK | CP0_CAUSE_CE_MASK);
#ifdef NEW_DYNAREC
   if (r4300emu == CORE_DYNAREC)
   {
      g_cp0_regs[CP0_EPC_REG] = (pcaddr&~3)-(pcaddr&1)*4;
      g_cp0_regs_hi[CP0_EPC_REG] = cp0_upper_half_of(CP0_EPC_REG, g_cp0_regs[CP0_EPC_REG]);
      pcaddr = 0x80000180;
      tlb_set_status(g_cp0_regs[CP0_STATUS_REG] | CP0_STATUS_EXL);
      if(pcaddr&1)
         g_cp0_regs[CP0_CAUSE_REG] |= CP0_CAUSE_BD;
      else
         g_cp0_regs[CP0_CAUSE_REG] &= ~CP0_CAUSE_BD;
      pending_exception=1;
   }
   else
   {
      interrupt_exception();
   }
#else
   interrupt_exception();
#endif
}

void raise_maskable_interrupt(uint32_t cause)
{
   /* Asserting a line is not an exception; delivery sets ExcCode below. */
   g_cp0_regs[CP0_CAUSE_REG] |= cause;

   if (!(g_cp0_regs[CP0_STATUS_REG] & g_cp0_regs[CP0_CAUSE_REG] & UINT32_C(0xff00)))
      return;

   if ((g_cp0_regs[CP0_STATUS_REG] & (CP0_STATUS_IE | CP0_STATUS_EXL | CP0_STATUS_ERL)) != CP0_STATUS_IE)
      return;

   wrapped_exception_general();
}

int take_interrupt_before_store(void)
{
#ifdef NEW_DYNAREC
   if (r4300emu == CORE_DYNAREC)
      return 0;
#endif
   if (!(g_cp0_regs[CP0_STATUS_REG] & g_cp0_regs[CP0_CAUSE_REG] & UINT32_C(0xff00)) ||
       (g_cp0_regs[CP0_STATUS_REG] & (CP0_STATUS_IE | CP0_STATUS_EXL | CP0_STATUS_ERL)) != CP0_STATUS_IE)
      return 0;

   /* The interpreters step PC past a store before they make it. EPC has to
    * name the store, which runs again when the handler returns. If Count has
    * been brought up to date since, the store is in it and is not taken out. */
   if (r4300emu == CORE_PURE_INTERPRETER)
      PC->addr -= 4;
   else
      PC--;
   if ((int32_t)(last_addr - PC->addr) > 0)
      last_addr = PC->addr;
   wrapped_exception_general();
   return 1;
}

static void special_int_handler(void)
{
   if (g_cp0_regs[CP0_COUNT_REG] > UINT32_C(0x10000000))
      return;

   SPECIAL_done = 1;
   remove_interrupt_event();
   /* This wrap is done; the marker goes back for the next one. */
   queue_event(SPECIAL_INT, mclock_next_count_wrap(&master_clock), g_cp0_regs[CP0_COUNT_REG]);
}

static void report_refused_dma(void)
{
   static int reported;
   if (!reported)
      DebugMessage(M64MSG_WARNING, "The game started more DMA than RDRAM can carry in a field; the rest was dropped (reported once)");
   reported = 1;
}

static void compare_int_handler(void)
{
   remove_interrupt_event();
   /* The next match, looked for and ordered from one instruction past now:
    * the match being handled, with Count still at Compare, is not it. */
   queue_event(COMPARE_INT,
         next_time_of_count(g_cp0_regs[CP0_COMPARE_REG], count_ticks() + cpu_time_count_step()),
         g_cp0_regs[CP0_COUNT_REG] + cpu_time_count_step());

   raise_maskable_interrupt(CP0_CAUSE_IP7);
}

static void hw2_int_handler(void)
{
   /* Hardware Interrupt 2 -- remove interrupt event from queue */
   remove_interrupt_event();

   g_cp0_regs[CP0_STATUS_REG] = (g_cp0_regs[CP0_STATUS_REG] & ~(CP0_STATUS_SR | CP0_STATUS_TS | UINT32_C(0x00080000))) | CP0_STATUS_IM4;
   g_cp0_regs[CP0_CAUSE_REG] = (g_cp0_regs[CP0_CAUSE_REG] | CP0_CAUSE_IP4) & ~CP0_CAUSE_EXCCODE_MASK;

   wrapped_exception_general();
}

static void nmi_int_handler(void)
{
   /* Non Maskable Interrupt -- remove interrupt event from queue */
   remove_interrupt_event();
   /* setup r4300 Status flags: reset TS and SR, set BEV, ERL, and SR */
   tlb_set_status((g_cp0_regs[CP0_STATUS_REG] & ~(CP0_STATUS_SR | CP0_STATUS_TS | UINT32_C(0x00080000)))
      | (CP0_STATUS_ERL | CP0_STATUS_BEV | CP0_STATUS_SR));
   g_cp0_regs[CP0_CAUSE_REG]  = 0x00000000;
   /* simulate the soft reset code which would run from the PIF ROM */
   rsp_settle();
   pifbootrom_hle_execute(&g_dev);
   g_dev.sp.active = 0;
   /* clear all interrupts, reset interrupt counters back to 0 */
   g_dev.dp.dpc_clock_last_count -= g_cp0_regs[CP0_COUNT_REG];
   write_count(0);
   g_gs_vi_counter = 0;
   init_interrupt();

   vi_restart(&g_dev.vi);

   /* The SI transfer in flight went with the event queue. */
   si_drop_transfer(&g_dev.si);
   /* clear the audio status register so that subsequent write_ai() calls will work properly */
   g_dev.ai.regs[AI_STATUS_REG] = 0;
   /* set ErrorEPC with the last instruction address */
   g_cp0_regs[CP0_ERROREPC_REG] = PC->addr;
   /* reset the r4300 internal state */
   if (r4300emu != CORE_PURE_INTERPRETER)
   {
      /* clear all the compiled instruction blocks and re-initialize */
      free_blocks();
      init_blocks();
   }
   /* adjust ErrorEPC if we were in a delay slot, and clear the delay_slot flag */
   if(g_dev.r4300.delay_slot==1 || g_dev.r4300.delay_slot==3)
   {
      g_cp0_regs[CP0_ERROREPC_REG]-=4;
   }
   g_cp0_regs_hi[CP0_ERROREPC_REG] = cp0_upper_half_of(CP0_ERROREPC_REG, g_cp0_regs[CP0_ERROREPC_REG]);
   g_dev.r4300.delay_slot = 0;
   /* set next instruction address to reset vector */
   last_addr = UINT32_C(0xa4000040);
   generic_jump_to(UINT32_C(0xa4000040));

#ifdef NEW_DYNAREC
   if (r4300emu == CORE_DYNAREC)
   {
      g_cp0_regs[CP0_ERROREPC_REG]=(pcaddr&~3)-(pcaddr&1)*4;
      g_cp0_regs_hi[CP0_ERROREPC_REG] = cp0_upper_half_of(CP0_ERROREPC_REG, g_cp0_regs[CP0_ERROREPC_REG]);
      pcaddr = 0xa4000040;
      pending_exception = 1;
      invalidate_all_pages();
   }
#endif
}


#ifdef BJIT_NATIVE_BACKEND
#define RSP_IDLE_BATCHING 1
#include "bjit/bjit.h"
#include "cpu_time_model.h"

/* Count-budgeted RSP work across idle CPU wakes.
 *
 * The regular schedule wakes the RSP every RSP_SLICE_COUNT (rsp_slice_event).
 * While the block JIT sits in an idle self-branch (BEQ zero, zero or J to
 * itself, NOP slot; the interpreter's instruction runs it) the time from one
 * wake to the next is known: the slice plus the branch and its slot, which
 * take 2 * CountPerOp, or under the CPU cost model what cpu_time_idle_laps
 * gives. The loop touches no memory, so until the next queued event nothing
 * can observe the RSP. Its private instructions (everything but BREAK, MTC0
 * and a semaphore read; rsp_plugin_functions.runPrivate stops before one) can
 * therefore run ahead across those wakes, and Count can jump to the wake at
 * which the regular schedule would issue the first instruction that is not
 * private, or to the last wake before the next event. rsp_idle_slice_event
 * then performs that wake as usual. The RSP, CPU and queue state afterwards
 * are those of the regular schedule.
 *
 * Returns the instructions issued ahead (0 when the conditions do not hold:
 * another engine or RSP plugin, a pending frame end or delay slot, a branch
 * that is not the idle form, or a wake that is not recent). */
static unsigned run_idle_private(void)
{
   struct rsp_core *sp = &g_dev.sp;
   uint32_t now = g_cp0_regs[CP0_COUNT_REG];
   uint32_t pc, *op, initial_ticks;
   unsigned steps, maximum, consumed, i;
   /* Count from one wake to the next, by the cycle the model had left over
    * at the first: alike for the flat charge, which has none. */
   struct cpu_time_lap lap[2];
   uint32_t ahead[65];   /* Count from now to each wake */
   unsigned left_over;

   if (!sp->active || !rsp.runPrivate ||
       !r4300_block_jit || frame_end_pending || frame_end_forced ||
       g_dev.r4300.delay_slot || interrupt_unsafe_state || stop || PC->addr != last_addr)
      return 0;
   pc = PC->addr;
   if ((pc & 0xc0000000) != 0x80000000 || (pc & 0x1fffffffu) >= 0x7ffffc ||
       (pc & 0xfff) == 0xffc ||
       q.count == 0 || !next_interrupt || next_interrupt <= now ||
       next_interrupt - now > 0x40000000 || now - sp->last_count > 1024 ||
       count_per_op == 0 || count_per_op > 16)
      return 0;
   /* BEQ zero, zero, -1 or J to itself, then a NOP. */
   rdram_guard_before_dma_read(pc & 0x7fffff, 8);
   op = g_dev.ri.rdram.dram + ((pc & 0x7fffff) >> 2);
   if (op[1] || (op[0] != 0x1000ffff && op[0] != (0x08000000 | ((pc >> 2) & 0x3ffffff))))
      return 0;

   if (cpu_time_driving)
   {
      if (!cpu_time_idle_laps(pc, RSP_SLICE_COUNT, lap))
         return 0;
      left_over = cpu_time_left_over();
   }
   else
   {
      lap[0].ticks = RSP_SLICE_COUNT + 2 * count_per_op;
      left_over = lap[0].left_over = 0;
   }
   ahead[0] = 0;
   for (steps = 0; steps < 64; ++steps)
   {
      const uint32_t next = ahead[steps] + lap[left_over].ticks;
      if (next >= next_interrupt - now)
         break;
      ahead[steps + 1] = next;
      left_over = lap[left_over].left_over;
   }
   if (!steps)
      return 0;
   /* Budget the regular schedule grants by the last of those wakes. */
   initial_ticks = 4 * (now - sp->last_count) + sp->phase;
   maximum = (initial_ticks + 4 * ahead[steps]) / 3;
   rsp_grant(sp, initial_ticks);
   consumed = rsp.runPrivate(maximum);
   if (consumed != maximum)
   {
      /* The first wake whose budget reaches the stopping instruction. With
       * stall timing the private run has already spent the clocks that
       * instruction waits, so it is one clock away there too. */
      unsigned first_barrier = 3 * (consumed + 1);
      for (i = 0; initial_ticks + 4 * ahead[i] < first_barrier; ++i)
         ;
      steps = i;
   }
   /* The Count word moves as if the engine had run to that wake. To the
    * master clock that is time passing: it is credited at the next fold,
    * which the wake makes before it queues the one after. */
   if (cpu_time_driving)
      cpu_time_idle_run(lap, steps);
   g_cp0_regs[CP0_COUNT_REG] = now + ahead[steps];
   if (consumed)
   {
      ++rsp_slice_stats.idle_batches;
      rsp_slice_stats.idle_skipped += steps;
      rsp_slice_stats.idle_issued += consumed;
   }
   return consumed;
}
#endif

int take_event_after_skip_jump;

void gen_interrupt(void)
{
   idle_yield_disturbed = 1;
   fold_clock();

   if (stop == 1)
      g_gs_vi_counter = 0; /* debug */

   if (frame_end_forced)
   {
      frame_end_forced = 0;
      next_interrupt = frame_end_next_interrupt;
      /* Called only for the pending frame end: nothing else is due. */
      if ((int)(g_cp0_regs[CP0_COUNT_REG] - next_interrupt) < 0)
      {
         if (frame_end_can_switch())
            switch_to_frontend_if_pending();
         else
            force_interrupt_check();
         return;
      }
   }

   if (!interrupt_unsafe_state)
   {
      if (reset_hard_job)
      {
         reset_hard();
         reset_hard_job = 0;
         switch_to_frontend_if_pending();
         return;
      }
   }

   if (skip_jump)
   {
      uint32_t dest  = skip_jump;
      skip_jump = 0;

      set_next_interrupt_from_queue();

      last_addr = dest;
      generic_jump_to(dest);
      if (!take_event_after_skip_jump || (int)(g_cp0_regs[CP0_COUNT_REG] - next_interrupt) < 0)
      {
         take_event_after_skip_jump = 0;
         switch_to_frontend_if_pending();
         return;
      }
      take_event_after_skip_jump = 0;
   }

   if (q.count == 0)
   {
      /* Nothing to take (the queue always holds the next VI). */
      set_next_interrupt_from_queue();
      return;
   }

take_first_event:
   switch(q.events[0].type)
   {
      case SPECIAL_INT:
         special_int_handler();
         break;

      case VI_INT:
         rdp_sync_clock(&g_dev.dp, g_cp0_regs[CP0_COUNT_REG]);
         remove_interrupt_event();
         /* A frame presented here ends here: the frontend gets control
          * below, or once the instruction (or branch) running this check has
          * finished. */
         if (vi_vertical_interrupt_event(&g_dev.vi))
            frame_end_pending = 1;
         /* At every event, whether or not it ends a frame: transfers must
          * not stay refused. */
         if (dma_work_renew(&g_dev.ri, master_clock_now()))
            report_refused_dma();
         break;

      case COMPARE_INT:
         compare_int_handler();
         break;

      case CHECK_INT:
         remove_interrupt_event();
         /* The check was queued when an interrupt became pending; take it
          * only if it still is, and is still enabled, now that it fires. */
         raise_maskable_interrupt(0);
         /* The check goes ahead of anything overdue, and the handler's next
          * branch takes that. A handler with no branch before its ERET, for an
          * interrupt it does not clear, would have the check come first for
          * ever, and no frame would end: what is a whole field late is taken
          * here. */
         if (q.count != 0 && master_clock.now - q.events[0].time > MCLOCK_HZ / 50)
            goto take_first_event;
         break;

      case SI_INT:
         remove_interrupt_event();
         si_end_of_dma_event(&g_dev.si);
         break;

      case PI_INT:
         remove_interrupt_event();
         pi_end_of_dma_event(&g_dev.pi);
         break;

      case AI_INT:
         remove_interrupt_event();
         ai_end_of_dma_event(&g_dev.ai);
         break;

      case RSP_SLICE_INT:
         remove_interrupt_event();
#ifdef RSP_IDLE_BATCHING
         rsp_idle_slice_event(&g_dev.sp, run_idle_private());
#else
         rsp_slice_event(&g_dev.sp);
#endif
         break;

      case SP_INT:
         remove_interrupt_event();
         rsp_interrupt_event(&g_dev.sp);
         break;

      case DP_INT:
         remove_interrupt_event();
         rdp_interrupt_event(&g_dev.dp);
         break;

      case RDP_FLOOR_INT:
         /* Passed with the task still drawing: its full sync interrupts at once. */
         remove_interrupt_event();
         break;

      case HW2_INT:
         hw2_int_handler();
         break;

      case NMI_INT:
         nmi_int_handler();
         break;

      case CART_INT:
         g_cp0_regs[CP0_CAUSE_REG] |= 0x00000800; /* set IP3 */
         g_cp0_regs[CP0_CAUSE_REG] &= 0xFFFFFF83; /* mask out old exception code */
         remove_interrupt_event();

#if 0
         if (dd_end_of_dma_event(&g_dd) == 1)
         {
            remove_interrupt_event();
            g_cp0_regs[CP0_CAUSE_REG] &= ~0x00000800;
         }
#endif
         break;

      default:
         DebugMessage(M64MSG_ERROR, "Unknown interrupt queue event type %.8X.", q.events[0].type);
         remove_interrupt_event();
         wrapped_exception_general();
         break;
   }

   /* A likely branch that is not taken checks here even in the delay slot of
    * another branch, whose own check then has to hand over: code whose only
    * check is in such a slot would never end a frame. An instruction that made
    * the check itself (MTC0) asks when it is complete. */
   if (!interrupt_unsafe_state)
      take_deferred_frame_end();
}
