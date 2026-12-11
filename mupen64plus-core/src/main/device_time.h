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

#include <string.h>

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
 * becomes machine time at the master clock's conversions and nowhere else
 * (main/master_clock.h): RCP cycles exactly (mclock_from_rcp), video clock
 * cycles with the fraction of a unit carried (mclock_from_clock). A periodic
 * source (VI lines, AI samples) keeps that fraction and the time of its last
 * event as saved state, so it neither drifts nor depends on where a state
 * was saved. Its events are scheduled in machine time (schedule_event and
 * schedule_event_at in r4300/interrupt.h); the flag-clear paths stay on the
 * Count calls. */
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

#endif
