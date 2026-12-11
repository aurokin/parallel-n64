/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - device_time.h                                           *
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

#ifndef M64P_MAIN_DEVICE_TIME_H
#define M64P_MAIN_DEVICE_TIME_H

#include <stdint.h>
#include <string.h>

#include "../r4300/interrupt.h"

/* Device time: how long the PI, SI, AI and VI take, from hardware state.
 *
 * DEVELOPMENT SWITCH, not an option. Each of the four devices carries a
 * `device_time` flag, set once when content loads from the environment
 * variable PARALLEL_N64_DEVICE_TIME: "1" or "all" for every device, or a
 * comma-separated list of pi, si, ai and vi. With its flag clear a device
 * keeps the durations and per-game tables it has always had, so each
 * device's effect can be told apart on the integration branch. The flags
 * and everything they keep alive are deleted when the timing epoch lands.
 * A savestate belongs to the setting it was made under.
 *
 * With the flag set, a duration is computed in the device's own clock from
 * emulated state only (its registers, the transfer, what is attached) and
 * leaves hardware units in this header and nowhere else. The scheduler counts
 * in Count today (46.875 MHz, half the CPU clock): four RCP cycles are three
 * ticks, and a one-shot duration rounds up to a whole tick. When the
 * scheduler moves to the master clock only DEVICE_TICK_RATE and the two
 * conversions below change. A periodic source (VI lines, AI samples) carries
 * its division's remainder as saved state, so it neither drifts nor depends
 * on where a state was saved. */
enum
{
   DEVICE_TIME_PI  = 1,
   DEVICE_TIME_SI  = 2,
   DEVICE_TIME_AI  = 4,
   DEVICE_TIME_VI  = 8,
   DEVICE_TIME_ALL = 15
};

static inline unsigned int device_time_members(const char *setting)
{
   static const char names[4][3] = { "pi", "si", "ai", "vi" };
   unsigned int members = 0, i;

   if (!setting)
      return 0;
   if (!strcmp(setting, "1") || !strcmp(setting, "all"))
      return DEVICE_TIME_ALL;

   while (*setting)
   {
      const size_t length = strcspn(setting, ",");
      for (i = 0; i < 4; i++)
         if (length == 2 && !memcmp(setting, names[i], 2))
            members |= 1u << i;
      setting += length;
      if (*setting == ',')
         setting++;
   }
   return members;
}

/* Scheduler ticks per second. */
enum { DEVICE_TICK_RATE = 46875000 };

/* The event queue orders events less than half its range ahead. */
#define DEVICE_DURATION_MAX UINT32_C(0x40000000)

static inline uint32_t rcp_cycles_to_ticks(uint64_t cycles)
{
   uint64_t ticks = (cycles * 3 + 3) / 4;
   return ticks < DEVICE_DURATION_MAX ? (uint32_t)ticks : DEVICE_DURATION_MAX;
}

/* Schedules `type` to fire `rcp_cycles` RCP cycles (62.5 MHz) from now. The
 * caller has brought Count up to date. */
static inline void add_device_event(int type, uint64_t rcp_cycles)
{
   add_interrupt_event(type, rcp_cycles_to_ticks(rcp_cycles));
}

/* Whole ticks in `cycles` of a clock running at `hz`. *remainder holds the
 * fraction of a tick left over, in units of 1/hz tick, and is carried into
 * the next call. */
static inline uint64_t clock_cycles_to_ticks(uint64_t cycles, uint32_t hz, uint64_t *remainder)
{
   const uint64_t scaled = cycles * DEVICE_TICK_RATE + *remainder;
   *remainder = scaled % hz;
   return scaled / hz;
}

/* The whole cycles of a clock running at `hz` that fit in `ticks` ticks from
 * a moment whose carried fraction is `remainder`: the inverse of
 * clock_cycles_to_ticks. */
static inline uint64_t ticks_to_clock_cycles(uint64_t ticks, uint32_t hz, uint64_t remainder)
{
   return ((ticks + 1) * hz - remainder - 1) / DEVICE_TICK_RATE;
}

#endif
