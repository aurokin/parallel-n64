/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - interrupt.h                                              *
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

#ifndef M64P_R4300_INTERUPT_H
#define M64P_R4300_INTERUPT_H

#include <stdint.h>

#include "main/master_clock.h"
#include "main/scheduler.h"

void init_interrupt(void);

// set to avoid savestates/reset if state may be inconsistent
// (e.g. in the middle of an instruction)
extern int interrupt_unsafe_state;

/* The frontend gets control at a frame end (the VI) and may save or load a
 * state there, so the core never yields to it inside an instruction. A VI
 * taken by an interrupt check inside an instruction (interrupt_unsafe_state)
 * or inside a branch delay slot leaves the switch pending. An instruction that
 * may take such a check (MTC0, a store to MI_INTR_MASK) calls this when it has
 * finished: outside a delay slot the switch happens there; in a delay slot it
 * happens at the branch's own interrupt check, which ends the branch. */
void take_deferred_frame_end(void);

/* Ends the frame from a store to a device register, once the store (and, in a
 * delay slot, its branch) has finished. Not every engine can: new_dynarec does
 * not say whether the store is in a delay slot. */
int frame_can_end_after_store(void);
void end_frame_after_store(void);

/* Drops a pending frame end left by an earlier run (power-on). */
void clear_deferred_frame_end(void);

/* Whether a frame end is waiting for its switch to the frontend (taken at the
 * next whole-instruction point, or forced through the next interrupt check). */
int frame_end_waiting(void);

/* The pending events, for code that must tell whether running something
 * queued or took one (the yield-loop probe, r4300/idle_yield.c). */
const struct scheduler *interrupt_queue(void);

void raise_maskable_interrupt(uint32_t cause);

/* For a device's register write. The engines look for an interrupt only at a
 * branch, so one that was raised some instructions ago can still be waiting
 * when a store runs, though a console's CPU would have taken it before. Where
 * the store destroys what the handler has to read, the device calls this
 * first: nonzero means the CPU has now taken the interrupt, with EPC at the
 * store, and the write must not happen. Always 0 with new_dynarec, whose PC is
 * not known here. */
int take_interrupt_before_store(void);

/* What a CPU engine owes the clock. It adds the Count ticks of what it has
 * run to the COP0 Count word before anything can read Count or schedule an
 * event (cp0_update_count, or its own cycle counter written back), and calls
 * gen_interrupt once (int)(Count - next_interrupt) >= 0, which takes the
 * first pending event. It writes the word for no other reason: a write to
 * Count goes through translate_event_queue. */
void gen_interrupt(void);

/* Set by an exception that a delay slot raised inside a handler: the
 * gen_interrupt that jumps to the vector (skip_jump) also takes the first
 * event if it is due, because such a handler may never check again. */
extern int take_event_after_skip_jump;
void check_interrupt(void);

/* Machine time (main/master_clock.h): the one clock every event is scheduled
 * on. Like a read of Count, it is exact once the engine has credited the
 * instructions it has run (cp0_update_count). */
mclock_t master_clock_now(void);

/* Starts the clock for a machine powered on with COP0 Count already set. */
void master_clock_poweron(void);

/* Schedules an event `delay` from now, or at `time`. Durations are built
 * with the mclock_from_* conversions, so a device states them in its own
 * clock: schedule_event(PI_INT, mclock_from_rcp(cycles)). An engine stops on
 * Count ticks, so the event is taken at the first tick at or after its time;
 * a periodic source keeps the time of its last event and schedules the next
 * a period after that (schedule_event_at), not a period from now.
 *
 * A time already passed is due now, and one further ahead than
 * SCHEDULE_DELAY_MAX (22.9 s) is brought back to it: the queue orders events
 * by Count until the machine-time epoch, and Count cannot tell an event more
 * than half its range ahead from one overdue. */
#define SCHEDULE_DELAY_MAX (INT64_C(0x40000000) * MCLOCK_PER_COUNT)
void schedule_event(int type, mclock_t delay);
void schedule_event_at(int type, mclock_t time);

/* When the first pending event of this type is due; 0 if there is none. */
int scheduled_event_time(int type, mclock_t *time);

void remove_event(int type);
int has_interrupt_event(int type);
int get_next_event_type(void);

/* The same in COP0 Count, for device code that has not moved to master time:
 * a delay in Count ticks, the Count at which an event is due, and for
 * get_event the Count of the first pending event of a type (0 if there is
 * none, or if it is due at Count 0). This is where Count becomes master
 * time; a device leaves these when its timing is modelled. */
void add_interrupt_event(int type, unsigned int delay);
void add_interrupt_event_count(int type, unsigned int count);
unsigned int get_event(int type);

/* add_interrupt_event for a caller that knows no event of this type is
 * queued (the time-sliced RSP's wake, queued again from its own handler):
 * the same time and place in the queue, without the check for one. */
void add_unique_interrupt_event(int type, unsigned int delay);

/* A write of `base` to COP0 Count. */
void translate_event_queue(unsigned int base);

/* The queue holds at most this many events: one more is dropped (and
 * logged). A saved queue is therefore at most EVENT_QUEUE_CAPACITY
 * (type, count) pairs and the terminator. */
#define EVENT_QUEUE_CAPACITY SCHEDULER_CAPACITY
#define EVENT_QUEUE_SAVE_SIZE (EVENT_QUEUE_CAPACITY * 8 + 4)

/* Savestates. The queue section lists the pending events in order as
 * (type, Count) pairs; the master clock payload (SCHEDULER_SAVE_SIZE bytes)
 * holds the clock and the same events at their master times. A load takes
 * what is pending and its order from the queue section, and the clock and
 * each event's time from the payload; with `saved_clock` NULL (a state from
 * before the master clock) both are derived from Count. `serviced` is the
 * saved wrap phase of an exact checkpoint, or -1 to queue the events again
 * one by one under the phase the state implies. */
int save_eventqueue_infos(char *buf);
void save_master_clock(unsigned char *payload);
int interrupt_wrap_marker_serviced(void);
void load_eventqueue_infos(char *buf, int serviced, const unsigned char *saved_clock);
/* Queues every pending event again, one by one in its order, under the
 * current wrap phase: what a load of the queue without its exact order does.
 * Engines that redispatch on save do it before the state is written. */
void requeue_eventqueue(void);
/* For a loaded state (vi_ensure_frame_end): whether its queue gets to the VI
 * event soon, and a fresh queue without one. */
int loaded_frame_end_is_near(void);
void restart_loaded_events(void);

#define VI_INT      0x001
#define COMPARE_INT 0x002
#define CHECK_INT   0x004
#define SI_INT      0x008
#define PI_INT      0x010
#define SPECIAL_INT 0x020
#define AI_INT      0x040
#define SP_INT      0x080
#define DP_INT      0x100
#define HW2_INT     0x200
#define NMI_INT     0x400
#define CART_INT    0x800
#define RSP_SLICE_INT 0x1000
#define RDP_FLOOR_INT 0x2000 /* earliest Count of a graphics task's DP interrupt (rdp_core.h) */

#endif /* M64P_R4300_INTERUPT_H */
