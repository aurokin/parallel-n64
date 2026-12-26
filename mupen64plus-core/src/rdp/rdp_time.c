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

/* What the VI leaves of the bus at `when`, of VI_BUS_ALL, for work that would
 * take `exposure`/256 longer if the VI held the bus all the time. */
static uint32_t rdp_time_free(mclock_t when, uint32_t exposure, mclock_t *until)
{
   const uint64_t taken = (uint64_t)vi_bus_share(&g_dev.vi, when, until) * exposure / 256;
   /* A mode so dense that the RDP would starve is outside what was measured. */
   return VI_BUS_ALL - (uint32_t)(taken < VI_BUS_ALL * 3 / 4 ? taken : VI_BUS_ALL * 3 / 4);
}

/* How long work of `cycles` takes from `start` on, with the VI fetching its
 * lines beside it: `exposure` is how much longer it would take, in 1/256, if
 * the VI held the bus all the time. */
static mclock_t rdp_time_beside_vi(mclock_t start, uint32_t cycles, uint32_t exposure)
{
   mclock_t left = mclock_from_rcp(cycles), end = start;

   while (left > 0)
   {
      mclock_t until;
      const uint32_t free = rdp_time_free(end, exposure, &until);
      const mclock_t span = until - end < 4 * left ? until - end : 4 * left; /* enough: free is a quarter at least */
      const mclock_t done = span * free / VI_BUS_ALL;

      if (done >= left)
         return end + (left * VI_BUS_ALL + free - 1) / free - start;
      left -= done;
      end = until;
   }
   return end - start;
}

/* Moves whole cycles of the accepted cost into busy_until: work starts now,
 * or behind the work already accepted. */
static void rdp_time_start_work(struct rdp_core *dp)
{
   struct rdp_time *time = &dp->time;
   const mclock_t now = master_clock_now();
   const uint32_t exposure = time->cost ? (uint32_t)((uint64_t)time->cost_exposed_vi * 256 / time->cost) : 0;

   rdp_time_count(dp);
   if (time->busy_until < now)
   {
      time->busy_until = time->counted = now;
      time->work = time->exposed = time->exposed_cpu = 0;
      time->late = 0;
   }
   time->work += time->cost;
   time->exposed += time->cost_exposed;
   time->exposed_cpu += time->cost_exposed_cpu;
   time->cost_exposed = time->cost_exposed_vi = time->cost_exposed_cpu = 0;
   time->busy_until += rdp_time_beside_vi(time->busy_until, time->cost / RDP_COST_CYCLE, exposure);
   time->cost %= RDP_COST_CYCLE;
}

int rdp_time_enabled(void)
{
   return g_dev.dp.device_time;
}

void rdp_time_command(const uint32_t *words)
{
   struct rdp_time *time = &g_dev.dp.time;
   const unsigned int op = (words[0] >> 24) & 63;
   uint32_t loaded, cost, read;

   time->registers.depth = rdp_depth_followed();
   cost = rdp_time_command_cost(&time->registers, words, &loaded);
   /* Lists that come over the XBUS are read from DMEM and leave the bus alone. */
   read = g_dev.dp.dpc_regs[DPC_STATUS_REG] & DPC_STATUS_XBUS_DMEM_DMA ? 0 :
         rdp_time_triangle_read(&time->registers, words);

   /* The exposed sums grow up to twice as fast as the cost. */
   if ((uint64_t)time->cost + cost + read > UINT32_MAX / 2)
      rdp_time_start_work(&g_dev.dp);
   time->cost += cost + read;
   time->cost_exposed += rdp_time_exposed(&time->registers, 0, words, cost);
   time->cost_exposed_cpu += rdp_time_exposed_cpu(&time->registers, words, cost);
   time->cost_exposed_vi += rdp_time_exposed(&time->registers,
         rdp_time_banks(&time->registers, g_dev.vi.regs[VI_ORIGIN_REG]), words, cost);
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

/* `exposed` is the time's `exposed` or `exposed_cpu`, for who has the bus. */
static void rdp_time_put_off(struct rdp_core *dp, mclock_t at, uint32_t held, uint64_t exposed)
{
   struct rdp_time *time = &dp->time;
   mclock_t delay, until;
   uint64_t late;

   if (!dp->device_time || !exposed || at >= time->busy_until)
      return;

   /* The commands in progress at this moment are not known, only their sum. */
   late = held * exposed / time->work;
   late = time->late + late * VI_BUS_ALL / rdp_time_free(time->busy_until, (uint32_t)(time->exposed * 256 / time->work), &until);
   /* These delays are a few cycles each: what is left over is kept for the
    * next, or the rounding would show. */
   delay = (mclock_t)(late * MCLOCK_PER_RCP / RDP_COST_CYCLE);
   time->late = (uint32_t)(late - (uint64_t)delay * RDP_COST_CYCLE / MCLOCK_PER_RCP);

   /* The queued DP_INT stays where it is and finds out when it comes. */
   time->busy_until += delay;
   if (time->sync_until > at)
      time->sync_until += delay;
   if (time->next_sync > at)
      time->next_sync += delay;
}

void rdp_time_bus(struct rdp_core *dp, uint32_t length, int write)
{
   const uint32_t words = (length + 7) / 8, transactions = (words + RDP_BUS_WORDS - 1) / RDP_BUS_WORDS;

   rdp_time_put_off(dp, master_clock_now(), words * RDP_BUS_WORD + transactions * (write ? RDP_BUS_WRITE : RDP_BUS_READ),
         dp->time.exposed);
}

void rdp_time_held(struct rdp_core *dp, mclock_t at, uint32_t held)
{
   rdp_time_put_off(dp, at, held, dp->time.exposed_cpu);
}
