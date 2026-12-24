/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - scheduler.c                                             *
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

#include "scheduler.h"

#include <string.h>

void scheduler_clear(struct scheduler *queue)
{
   queue->count = 0;
}

int scheduler_insert_at(struct scheduler *queue, unsigned int position,
      int type, mclock_t time, uint32_t priority)
{
   struct scheduler_event *at;

   if (queue->count >= SCHEDULER_CAPACITY || position > queue->count)
      return 0;

   at = &queue->events[position];
   memmove(at + 1, at, (queue->count - position) * sizeof(*at));
   at->time = time;
   at->type = type;
   at->priority = priority;
   queue->count++;
   return 1;
}

int scheduler_insert(struct scheduler *queue, int type, mclock_t time, uint32_t priority)
{
   unsigned int position = 0;

   /* After every event that is not later: equal time and priority keep their
    * insertion order. */
   while (position < queue->count)
   {
      const struct scheduler_event *event = &queue->events[position];
      if (event->time > time || (event->time == time && event->priority > priority))
         break;
      position++;
   }
   return scheduler_insert_at(queue, position, type, time, priority);
}

void scheduler_remove_at(struct scheduler *queue, unsigned int position)
{
   struct scheduler_event *at;

   if (position >= queue->count)
      return;

   at = &queue->events[position];
   queue->count--;
   memmove(at, at + 1, (queue->count - position) * sizeof(*at));
}

int scheduler_find(const struct scheduler *queue, int type)
{
   unsigned int position;

   for (position = 0; position < queue->count; position++)
      if (queue->events[position].type == type)
         return (int)position;
   return -1;
}

static void write_le32(unsigned char *p, uint32_t value)
{
   p[0] = value & 0xff;
   p[1] = (value >> 8) & 0xff;
   p[2] = (value >> 16) & 0xff;
   p[3] = (value >> 24) & 0xff;
}

static void write_le64(unsigned char *p, uint64_t value)
{
   write_le32(p, (uint32_t)value);
   write_le32(p + 4, (uint32_t)(value >> 32));
}

static uint32_t read_le32(const unsigned char *p)
{
   return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const unsigned char *p)
{
   return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4) << 32);
}

enum { SAVE_NOW = 0, SAVE_COUNT_BASE = 8, SAVE_EVENT_COUNT = 16, SAVE_EVENTS = 20, SAVE_EVENT_SIZE = 12 };

void scheduler_save(const struct master_clock *clock, const struct scheduler *queue,
      unsigned char payload[SCHEDULER_SAVE_SIZE])
{
   unsigned int i;

   memset(payload, 0, SCHEDULER_SAVE_SIZE);
   write_le64(payload + SAVE_NOW, (uint64_t)clock->now);
   write_le64(payload + SAVE_COUNT_BASE, (uint64_t)clock->count_base);
   write_le32(payload + SAVE_EVENT_COUNT, queue->count);
   for (i = 0; i < queue->count; i++)
   {
      unsigned char *entry = payload + SAVE_EVENTS + SAVE_EVENT_SIZE * i;
      write_le32(entry, (uint32_t)queue->events[i].type);
      write_le64(entry + 4, (uint64_t)queue->events[i].time);
   }
}

int scheduler_load(struct master_clock *clock, struct scheduler *queue,
      const unsigned char payload[SCHEDULER_SAVE_SIZE])
{
   const mclock_t now = (mclock_t)read_le64(payload + SAVE_NOW);
   const mclock_t count_base = (mclock_t)read_le64(payload + SAVE_COUNT_BASE);
   const uint32_t count = read_le32(payload + SAVE_EVENT_COUNT);
   unsigned int i;

   /* 2^60 units are 195 years: a clock that far out is a damaged one, and
    * sums of times must not overflow. */
   if (count > SCHEDULER_CAPACITY || count_base > now
         || now > (INT64_C(1) << 60) || count_base < -(INT64_C(1) << 60))
      return 0;
   for (i = SAVE_EVENTS + SAVE_EVENT_SIZE * count; i < SCHEDULER_SAVE_SIZE; i++)
      if (payload[i] != 0)
         return 0;

   clock->now = now;
   clock->count_base = count_base;
   scheduler_clear(queue);
   for (i = 0; i < count; i++)
   {
      const unsigned char *entry = payload + SAVE_EVENTS + SAVE_EVENT_SIZE * i;
      scheduler_insert_at(queue, i, (int32_t)read_le32(entry), (mclock_t)read_le64(entry + 4), 0);
   }
   return 1;
}
