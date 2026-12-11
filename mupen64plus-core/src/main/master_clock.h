/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - master_clock.h                                          *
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

#ifndef M64P_MAIN_MASTER_CLOCK_H
#define M64P_MAIN_MASTER_CLOCK_H

#include <stdint.h>

/* The machine's one time base: a 64-bit count of 187.5 MHz units, the
 * smallest unit in which the three clocks of the console are whole numbers.
 *
 *   CPU pipeline clock (PClock, 93.75 MHz)   2 units
 *   RCP clock (62.5 MHz)                     3 units
 *   COP0 Count tick (46.875 MHz)             4 units
 *
 * Every event is scheduled at a master time and COP0 Count is read off it.
 * The type is signed so that a difference of two times, and an event that is
 * overdue or was due before power-on, need no special case; its range is
 * about 1,560 years. */
typedef int64_t mclock_t;

#define MCLOCK_HZ INT64_C(187500000)

enum
{
   MCLOCK_PER_PCLOCK = 2,
   MCLOCK_PER_RCP    = 3,
   MCLOCK_PER_COUNT  = 4
};

/* Durations. Device code states how long something takes in the clock the
 * hardware counts it in and converts here, and nowhere else. A duration given
 * in Count is a legacy constant: it moves to the device's own clock when that
 * device's timing is modelled. */
static inline mclock_t mclock_from_pclock(uint64_t pclocks) { return (mclock_t)(pclocks * MCLOCK_PER_PCLOCK); }
static inline mclock_t mclock_from_rcp(uint64_t cycles)     { return (mclock_t)(cycles * MCLOCK_PER_RCP); }
static inline mclock_t mclock_from_count(uint64_t ticks)    { return (mclock_t)(ticks * MCLOCK_PER_COUNT); }

/* A clock that is not a whole number of units (the video clock and what is
 * divided from it): `cycles` of a clock running at `hz`, in whole units.
 * *remainder holds the fraction of a unit left over, in 1/hz of a unit, and
 * is carried into the next call, so a periodic source that keeps it as saved
 * state neither drifts nor depends on where a state was saved. Start it at
 * zero. Good for durations up to half an hour. */
static inline mclock_t mclock_from_clock(uint64_t cycles, uint32_t hz, uint64_t *remainder)
{
   const uint64_t scaled = cycles * (uint64_t)MCLOCK_HZ + *remainder;
   *remainder = scaled % hz;
   return (mclock_t)(scaled / hz);
}

/* The inverse: the whole cycles of a clock running at `hz` that fit in
 * `elapsed` units from a moment whose carried fraction is `remainder`. */
static inline uint64_t mclock_to_clock(mclock_t elapsed, uint32_t hz, uint64_t remainder)
{
   return (((uint64_t)elapsed + 1) * hz - remainder - 1) / (uint64_t)MCLOCK_HZ;
}

/* The clock, and how COP0 Count hangs off it.
 *
 * Count is (now - count_base) >> 2, truncated to 32 bits. A write to Count
 * moves count_base and nothing else: `now` and every scheduled time stay.
 *
 * The CPU engines do not add to `now` directly. Each keeps a 32-bit word in
 * Count ticks that it advances as it runs instructions (the COP0 Count slot,
 * which their generated code addresses); `window` is the value of that word
 * already folded into `now`. Whoever needs the time passes the word's
 * current value, and its distance from `window`, modulo 2^32, is the time
 * that has passed. So the word must be folded before it has run
 * 2^32 - MCLOCK_WORD_SETBACK ticks (85.9 s): an engine stops for an event at
 * most half the Count range ahead, and every event taken folds it. A change
 * to the word that is not the passing of time (a Count write, power-on, a
 * loaded state) goes through mclock_set_count or sets the three fields
 * outright.
 *
 * No engine sets the word back otherwise. Should one, the clock follows it:
 * a word up to MCLOCK_WORD_SETBACK ticks (5.7 s) behind `window` is a clock
 * set back by as much, not one that ran a whole turn of Count ahead.
 *
 * Invariant: the word equals Count as derived from `now`, at every fold. */
#define MCLOCK_WORD_SETBACK UINT32_C(0x10000000)

struct master_clock
{
   mclock_t now;
   mclock_t count_base;
   uint32_t window;
};

/* Master time when the engines' Count word reads `count_word`. */
static inline mclock_t mclock_now(const struct master_clock *clock, uint32_t count_word)
{
   const uint32_t ahead = count_word - clock->window;
   const int64_t ticks = ahead < 0u - MCLOCK_WORD_SETBACK
      ? (int64_t)ahead
      : (int64_t)ahead - INT64_C(0x100000000);
   return clock->now + ticks * MCLOCK_PER_COUNT;
}

static inline void mclock_fold(struct master_clock *clock, uint32_t count_word)
{
   clock->now = mclock_now(clock, count_word);
   clock->window = count_word;
}

/* COP0 Count at master time `time`. */
static inline uint32_t mclock_count_at(const struct master_clock *clock, mclock_t time)
{
   return (uint32_t)((uint64_t)(time - clock->count_base) >> 2);
}

/* The first value of Count at which `time` has been reached: where an engine
 * that stops on Count ticks takes an event due at `time`. */
static inline uint32_t mclock_count_due(const struct master_clock *clock, mclock_t time)
{
   return (uint32_t)((uint64_t)(time - clock->count_base + (MCLOCK_PER_COUNT - 1)) >> 2);
}

/* The time, of all those at which Count reads `count`, nearest to the folded
 * `now`: up to half the Count range (45.8 s) behind or ahead of it. */
static inline mclock_t mclock_time_of_count(const struct master_clock *clock, uint32_t count)
{
   const int64_t ticks = (clock->now - clock->count_base) >> 2;
   return clock->count_base + (ticks + (int32_t)(count - (uint32_t)ticks)) * MCLOCK_PER_COUNT;
}

/* The next time after the folded `now` at which Count wraps to zero. */
static inline mclock_t mclock_next_count_wrap(const struct master_clock *clock)
{
   const int64_t ticks = (clock->now - clock->count_base) >> 2;
   return clock->count_base + ((ticks | INT64_C(0xFFFFFFFF)) + 1) * MCLOCK_PER_COUNT;
}

/* A write of `count` to COP0 Count at the folded `now`. */
static inline void mclock_set_count(struct master_clock *clock, uint32_t count)
{
   clock->count_base = clock->now - mclock_from_count(count);
   clock->window = count;
}

/* Power-on: Count holds `count`, and master time zero is the instant at which
 * it would have read zero. */
static inline void mclock_poweron(struct master_clock *clock, uint32_t count)
{
   clock->now = mclock_from_count(count);
   clock->count_base = 0;
   clock->window = count;
}

#endif /* M64P_MAIN_MASTER_CLOCK_H */
