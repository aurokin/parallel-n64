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

/* Device time: how long the PI, SI, AI, VI and RDP take, from hardware state.
 *
 * DEVELOPMENT SWITCH; the accurate-timing core option below turns a vetted
 * subset of it on for users. Each of the five devices carries a
 * `device_time` flag, set once when content loads from the environment
 * variable PARALLEL_N64_DEVICE_TIME: "1" or "all" for every device, or a
 * comma-separated list of pi, si, ai, vi and dp. With its flag clear a device
 * keeps the durations and per-game tables it has always had, so each
 * device's effect can be told apart on the integration branch. The flags
 * and everything they keep alive are deleted when the timing epoch lands.
 * A savestate belongs to the setting it was made under.
 *
 * The PI's member never runs alone: it brings the RSP time slice and its
 * pipeline stall timing with it (device_time_switches below, ADR-0026's
 * 2026-12-14 amendment). IPL3's boot load then takes bus time, and an RSP
 * without stalls gives up waiting for it; Donkey Kong 64 booted to a blank
 * screen and Banjo-Tooie froze with the PI alone.
 *
 * Nor does the VI's: it brings the PI's and the RDP's. A real field is shorter
 * than the main line's, and work that is given no time, or the RSP's
 * synchronous path, then falls in the wrong field: with the VI alone Cruis'n
 * Exotica froze and Indiana Jones stayed blank.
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
   DEVICE_TIME_DP  = 16,  /* the RDP (rdp/rdp_time.h) */
   DEVICE_TIME_ALL = 31
};

static inline unsigned int device_time_members(const char *setting)
{
   static const char names[5][3] = { "pi", "si", "ai", "vi", "dp" };
   unsigned int members = 0, i;

   if (!setting)
      return 0;
   if (!strcmp(setting, "1") || !strcmp(setting, "all"))
      return DEVICE_TIME_ALL;

   while (*setting)
   {
      const size_t length = strcspn(setting, ",");
      for (i = 0; i < 5; i++)
         if (length == 2 && !memcmp(setting, names[i], 2))
            members |= 1u << i;
      setting += length;
      if (*setting == ',')
         setting++;
   }
   return members;
}

/* The machine-time switches as content load applies them. */
struct device_time_switches
{
   unsigned int members;     /* DEVICE_TIME_* */
   unsigned char timeslice;  /* the RSP time slice */
   unsigned char stalls;     /* RSP pipeline stall timing, only with the slice */
   unsigned char pi_implied; /* the PI's member turned the slice or stalls on */
   unsigned char pi_refused; /* ... over an explicit request to keep one off */
   unsigned char accurate;   /* the accurate-timing core option asked for them */
};

/* The rule behind both entry points below, for a member set already parsed.
 * The slice is on for "1"; stalls come with it unless their setting is "0".
 * The VI's member adds the PI's and the RDP's.
 * With the PI's member both are on whatever the other two say: a console
 * never has PI bus time without the RSP timing that waits for it. An
 * explicit off (a slice setting other than "1", or stalls "0") is refused
 * rather than producing PI time alone. */
static inline struct device_time_switches device_time_resolve(
      unsigned int members, const char *timeslice, const char *stalls)
{
   struct device_time_switches out;
   const int slice_off  = timeslice && strcmp(timeslice, "1");
   const int stalls_off = stalls && !strcmp(stalls, "0");

   if (members & DEVICE_TIME_VI)
      members |= DEVICE_TIME_PI | DEVICE_TIME_DP;
   out.members    = members;
   out.timeslice  = timeslice && !slice_off;
   out.stalls     = out.timeslice && !stalls_off;
   out.pi_implied = 0;
   out.pi_refused = 0;
   out.accurate   = 0;
   if (out.members & DEVICE_TIME_PI)
   {
      out.pi_implied = !out.stalls;
      out.pi_refused = slice_off || stalls_off;
      out.timeslice  = 1;
      out.stalls     = 1;
   }
   return out;
}

/* Resolves PARALLEL_N64_DEVICE_TIME, PARALLEL_N64_RSP_TIMESLICE and
 * PARALLEL_N64_RSP_STALLS (each NULL when unset). */
static inline struct device_time_switches device_time_switches(
      const char *device_time, const char *timeslice, const char *stalls)
{
   return device_time_resolve(device_time_members(device_time), timeslice, stalls);
}

/* The accurate-timing core option (parallel-n64-accurate-timing), off by
 * default and read once at content load. It is a user option, not a
 * development switch (ADR-0026's 2026-12-16 amendment), and turns on
 * ACCURATE_TIMING_MEMBERS through the same rule as the environment: PI device
 * time with the RSP time slice and its stall timing, RDP time, VI time and SI
 * time. Tetris 64 needs the first three beside si, which it freezes under
 * alone. The ai member is not in it: it has no evidence yet. */
#define ACCURATE_TIMING_MEMBERS (DEVICE_TIME_PI | DEVICE_TIME_SI | DEVICE_TIME_DP | DEVICE_TIME_VI)

/* The option's value as the frontend reports it: on only for "enabled". */
static inline int accurate_timing_enabled(const char *value)
{
   return value && !strcmp(value, "enabled");
}

/* The switches with the option applied. Off, the result is exactly
 * device_time_switches() of the same variables. On, the option adds its
 * members to whatever the variables name and resolves as if
 * PARALLEL_N64_DEVICE_TIME had named them too, so the variables can add a
 * member but cannot take one away, and an explicit RSP off is refused as it
 * is beside "pi". */
static inline struct device_time_switches accurate_timing_switches(int accurate,
      const char *device_time, const char *timeslice, const char *stalls)
{
   struct device_time_switches out;

   if (!accurate)
      return device_time_switches(device_time, timeslice, stalls);
   out = device_time_resolve(device_time_members(device_time) | ACCURATE_TIMING_MEMBERS,
         timeslice, stalls);
   out.accurate = 1;
   /* HOOK, CPU cost model (ADR-0026 decision 7). The model is built behind
    * its own development switch. To make it part of this option:
    * 1. add its flag to struct device_time_switches;
    * 2. resolve it from its own variable in device_time_switches(), clear
    *    when unset, so the option-off result still follows the variables;
    * 3. set it to 1 on this line;
    * 4. copy it to the CPU in machine_time_apply() (main/machine_time.h);
    * 5. extend emu.unit.accurate_timing_option's option-on expectations. */
   return out;
}

#endif
