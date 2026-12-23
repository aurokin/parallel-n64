/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - rdp_time.c                                              *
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


#include "rdp_time.h"

#include "main/device.h"
#include "main/main.h"
#include "r4300/interrupt.h"
#include "rdp_core.h"

#define DPC_BUSY_BITS (DPC_STATUS_PIPE_BUSY | DPC_STATUS_CMD_BUSY | DPC_STATUS_START_GCLK)

static void add_cycles(uint32_t *counter, uint32_t cycles)
{
   *counter = (*counter + cycles) & DPC_CLOCK_MASK;
}

void rdp_time_count(struct rdp_core *dp)
{
   struct rdp_time *time = &dp->time;
   const mclock_t now = master_clock_now();
   const mclock_t end = time->busy_until < now ? time->busy_until : now;
   uint32_t cycles, loads;

   if (end <= time->counted)
      return;
   cycles = (uint32_t)((end - time->counted) / MCLOCK_PER_RCP);
   loads = cycles < time->load_cycles ? cycles : time->load_cycles;
   time->counted += mclock_from_rcp(cycles);
   time->load_cycles -= loads;
   add_cycles(&dp->dpc_regs[DPC_BUFBUSY_REG], cycles);
   add_cycles(&dp->dpc_regs[DPC_PIPEBUSY_REG], cycles);
   add_cycles(&dp->dpc_regs[DPC_TMEM_REG], loads);
}

/* Moves whole cycles of the accepted cost into busy_until: work starts now,
 * or behind the work already accepted. */
static void rdp_time_start_work(struct rdp_core *dp)
{
   struct rdp_time *time = &dp->time;
   const mclock_t now = master_clock_now();

   rdp_time_count(dp);
   if (time->busy_until < now)
   {
      time->busy_until = time->counted = now;
      time->work = time->exposed = 0;
      time->late = 0;
   }
   time->work += time->cost;
   time->exposed += time->cost_exposed;
   time->cost_exposed = 0;
   time->busy_until += mclock_from_rcp(time->cost / RDP_COST_CYCLE);
   time->cost %= RDP_COST_CYCLE;
}

int rdp_time_enabled(void)
{
   return g_dev.dp.device_time;
}

void rdp_time_command(const uint32_t *words)
{
   struct rdp_time *time = &g_dev.dp.time;
   uint32_t loaded;
   const uint32_t cost = rdp_time_command_cost(&time->registers, g_dev.vi.regs[VI_ORIGIN_REG], words, &loaded);

   if (cost > UINT32_MAX - time->cost)
      rdp_time_start_work(&g_dev.dp);
   time->cost += cost;
   time->cost_exposed += rdp_time_exposed(&time->registers, (words[0] >> 24) & 63, cost);
   time->load_cycles += loaded;
   time->open = 1;
}

void rdp_time_sync_full(void)
{
   struct rdp_core *dp = &g_dev.dp;
   struct rdp_time *time = &dp->time;
   mclock_t done, floor;

   rdp_time_start_work(dp);
   done = time->busy_until;
   if (!has_interrupt_event(DP_INT))
      time->sync_until = done;
   /* A title whose graphics tasks take at least a field (rdp_core.h). */
   if (scheduled_event_time(RDP_FLOOR_INT, &floor))
   {
      remove_event(RDP_FLOOR_INT);
      if (done < floor)
         done = floor;
   }
   time->open = 0;
   dp->dpc_regs[DPC_STATUS_REG] |= DPC_BUSY_BITS;
   /* The queue holds one DP_INT. A second Sync Full waits behind it, and a
    * third moves the second: the CPU could not tell the two interrupts apart
    * unless it took the first in between. */
   if (has_interrupt_event(DP_INT))
      time->next_sync = done;
   else
      schedule_event_at(DP_INT, done);
}

void rdp_time_list_end(void)
{
   rdp_time_start_work(&g_dev.dp);
}

int rdp_time_finished(struct rdp_core *dp)
{
   struct rdp_time *time = &dp->time;

   rdp_time_count(dp);
   if (time->sync_until > master_clock_now())
   {
      schedule_event_at(DP_INT, time->sync_until);
      return 0;
   }
   time->sync_until = time->next_sync;
   if (time->next_sync)
   {
      schedule_event_at(DP_INT, time->next_sync);
      time->next_sync = 0;
   }
   else if (!time->open)
      dp->dpc_regs[DPC_STATUS_REG] &= ~DPC_BUSY_BITS;
   return 1;
}

void rdp_time_bus(struct rdp_core *dp, uint32_t length, int write)
{
   struct rdp_time *time = &dp->time;
   const uint32_t words = (length + 7) / 8, transactions = (words + RDP_BUS_WORDS - 1) / RDP_BUS_WORDS;
   mclock_t now, delay;
   uint64_t late;

   if (!dp->device_time || !time->exposed)
      return;
   now = master_clock_now();
   if (now >= time->busy_until)
      return;

   /* The commands in progress at this moment are not known, only their sum. */
   late = words * RDP_BUS_WORD + transactions * (write ? RDP_BUS_WRITE : RDP_BUS_READ);
   late = time->late + late * time->exposed / time->work;
   time->late = (uint32_t)(late % RDP_COST_CYCLE);
   delay = mclock_from_rcp(late / RDP_COST_CYCLE);

   /* The queued DP_INT stays where it is and finds out when it comes. */
   time->busy_until += delay;
   if (time->sync_until > now)
      time->sync_until += delay;
   if (time->next_sync)
      time->next_sync += delay;
}
