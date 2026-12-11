/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - scheduler.h                                             *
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

#ifndef M64P_MAIN_SCHEDULER_H
#define M64P_MAIN_SCHEDULER_H

#include <stddef.h>
#include <stdint.h>

#include "master_clock.h"

/* The machine's event queue: what happens next, and when, in master time.
 *
 * This file is the queue itself and knows nothing of the devices or the CPU.
 * It keeps the events in the order they will be dispatched; who decides that
 * order is the caller. There are two ways to place an event:
 *
 *   - scheduler_insert puts it in master order: by time, then by priority
 *     (lower first), then by insertion. This is the order the machine is
 *     meant to have.
 *   - scheduler_insert_at puts it at a position the caller worked out. The
 *     interrupt code uses it to keep the order the Count-based queue gave,
 *     which is not master order in every case (r4300/interrupt.c).
 *
 * The queue is small and fixed: at most SCHEDULER_CAPACITY events, one or two
 * per device. */
#define SCHEDULER_CAPACITY 16

struct scheduler_event
{
   mclock_t time;
   int32_t type;
   uint32_t priority;
};

struct scheduler
{
   struct scheduler_event events[SCHEDULER_CAPACITY];
   unsigned int count;
};

void scheduler_clear(struct scheduler *queue);

/* Both return 0, and change nothing, when the queue is full. */
int scheduler_insert(struct scheduler *queue, int type, mclock_t time, uint32_t priority);
int scheduler_insert_at(struct scheduler *queue, unsigned int position,
      int type, mclock_t time, uint32_t priority);

void scheduler_remove_at(struct scheduler *queue, unsigned int position);

/* Position of the first event of this type in dispatch order, or -1. */
int scheduler_find(const struct scheduler *queue, int type);

/* Saved form: the clock and the queue, little-endian on every host.
 *
 *   offset  size  field
 *        0     8  now
 *        8     8  count_base
 *       16     4  number of events, at most SCHEDULER_CAPACITY
 *       20   192  the events in dispatch order, 12 bytes each: type (4),
 *                 time (8); unused entries are zero
 *
 * Priority is not saved: it is a fixed property of the type, and the saved
 * order already reflects it. The size never depends on how many events are
 * pending, and equal states give equal bytes. */
#define SCHEDULER_SAVE_SIZE (20u + 12u * SCHEDULER_CAPACITY)

void scheduler_save(const struct master_clock *clock, const struct scheduler *queue,
      unsigned char payload[SCHEDULER_SAVE_SIZE]);

/* Reads a saved clock and queue; events are appended in their saved order
 * with priority 0. The clock's window is left for the caller, who knows the
 * engines' Count word. Returns 0, leaving both untouched, for a payload no
 * writer produces: too many events, anything but zero in an unused entry, or
 * Count's base after `now`. */
int scheduler_load(struct master_clock *clock, struct scheduler *queue,
      const unsigned char payload[SCHEDULER_SAVE_SIZE]);

#endif /* M64P_MAIN_SCHEDULER_H */
