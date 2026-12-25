/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - machine_time.h                                          *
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

#ifndef M64P_MAIN_MACHINE_TIME_H
#define M64P_MAIN_MACHINE_TIME_H

#include "main/device.h"
#include "main/device_time.h"
#include "main/savestates.h"

/* Puts resolved machine-time switches (main/device_time.h) into the machine.
 * Content load calls it once, before any state loads; the flags then decide
 * which savestate chunks are written and accepted, so a state belongs to the
 * setting it was made under, and the option is recorded in the states made
 * with it ("PRAT"). Kept apart from device_time.h, which the device headers
 * include and so cannot include main/device.h. */
static inline void machine_time_apply(struct device *dev, const struct device_time_switches *sw)
{
   dev->sp.timeslice   = sw->timeslice;
   dev->sp.stalls      = sw->stalls;
   dev->pi.device_time = (sw->members & DEVICE_TIME_PI) != 0;
   dev->si.device_time = (sw->members & DEVICE_TIME_SI) != 0;
   dev->vi.device_time = (sw->members & DEVICE_TIME_VI) != 0;
   dev->ai.device_time = (sw->members & DEVICE_TIME_AI) != 0;
   dev->dp.device_time = (sw->members & DEVICE_TIME_DP) != 0;
   savestate_accurate_timing = sw->accurate ? ACCURATE_TIMING_MEMBERS : 0;
}

/* A title that needs drawing to take time (ROM_PARAMS.full_speed_rdp_time)
 * gets the RDP's time there, and only that. Content load calls it once, right
 * after machine_time_apply: the flag decides the size of a savestate, which a
 * frontend may ask for before the first frame. At N64 speed the flag is on
 * already. Returns whether it changed the machine. */
static inline int machine_time_full_speed(struct device *dev, int rdp_time)
{
   if (!rdp_time || dev->sp.timeslice || dev->dp.device_time)
      return 0;
   dev->dp.device_time = 1;
   return 1;
}

#endif
