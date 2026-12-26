/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - rdp_core.c                                              *
 *   Mupen64Plus homepage: http://code.google.com/p/mupen64plus/           *
 *   Copyright (C) 2014 Bobby Smiles                                       *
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

#include "rdp_core.h"

#include "../main/device.h"
#include "../main/main.h"
#include "../main/rom.h"
#include "../memory/memory.h"
#include "../plugin/plugin.h"
#include "../r4300/cp0.h"
#include "../r4300/interrupt.h"
#include "../r4300/r4300_core.h"
#include "../rsp/rsp_core.h"

#include <string.h>

/* DPC_START, DPC_END and DPC_CURRENT hold a 24-bit, 8-byte-aligned address. */
#define DPC_ADDRESS_MASK 0x00fffff8u

void rdp_graphics_task_started(int resumed)
{
   if (!ROM_PARAMS.rdp_field_floor || resumed)
      return;
   remove_event(RDP_FLOOR_INT);
   cp0_update_count();
   add_interrupt_event(RDP_FLOOR_INT, vi_field_count(&g_dev.vi));
}

int rdp_hold_full_sync(struct rdp_core* dp)
{
   unsigned int deadline;

   if (!has_interrupt_event(RDP_FLOOR_INT))
      return 0;
   deadline = get_event(RDP_FLOOR_INT);
   remove_event(RDP_FLOOR_INT);
   dp->r4300->mi.regs[MI_INTR_REG] &= ~MI_INTR_DP;
   add_interrupt_event_count(DP_INT, deadline);
   return 1;
}

void rdp_delay_full_sync(struct rdp_core* dp)
{
   /* With RDP time a Sync Full has queued its own DP_INT, and a line that is up
    * belongs to an earlier picture the CPU has not acknowledged yet: it stays. */
   if (dp->device_time || !(dp->r4300->mi.regs[MI_INTR_REG] & MI_INTR_DP) || rdp_hold_full_sync(dp))
      return;
   cp0_update_count();
   add_interrupt_event(DP_INT, 4000);
   dp->r4300->mi.regs[MI_INTR_REG] &= ~MI_INTR_DP;
}

/* Hands the commands from CURRENT to END to the renderer. FLUSH ends every
 * transfer at once, so they are dropped. */
static void read_commands(struct rdp_core* dp)
{
   if (dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FLUSH)
      dp->dpc_regs[DPC_CURRENT_REG] = dp->dpc_regs[DPC_END_REG];
   else
      gfx.processRDPList();
}

/* A freeze stops the RDP reading commands, not the registers: a transfer
 * asked for meanwhile is there to see (CURRENT is its start, DMA_BUSY) and
 * runs when the freeze ends. One more can wait behind it, marked by
 * START_VALID and END_VALID; START and END then belong to that one, and
 * unread_end is where the first ends.
 *
 * A console reads up to 240 bytes ahead into the RDP's own buffer even while
 * frozen (a comment in n64-systemtest's RDP tests); here CURRENT stays put. */
static int commands_wait(const struct rdp_core* dp)
{
   const uint32_t* regs = dp->dpc_regs;

   return (regs[DPC_STATUS_REG] & DPC_STATUS_END_VALID) || regs[DPC_CURRENT_REG] < regs[DPC_END_REG];
}

static void run_waiting_commands(struct rdp_core* dp)
{
   uint32_t* regs = dp->dpc_regs;

   regs[DPC_STATUS_REG] &= ~DPC_STATUS_DMA_BUSY;
   if (regs[DPC_STATUS_REG] & DPC_STATUS_END_VALID)
   {
      const uint32_t end = regs[DPC_END_REG];

      regs[DPC_END_REG] = dp->unread_end;
      read_commands(dp);
      regs[DPC_END_REG]     = end;
      regs[DPC_CURRENT_REG] = regs[DPC_START_REG];
      regs[DPC_STATUS_REG] &= ~(DPC_STATUS_START_VALID | DPC_STATUS_END_VALID);
      dp->unread_end        = 0;
   }
   read_commands(dp);
}

static void write_dpc_end(struct rdp_core* dp, uint32_t end)
{
   uint32_t* regs = dp->dpc_regs;
   const int frozen = (regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE) != 0;

   /* A pending START becomes the read position; without one the transfer goes
    * on from CURRENT. */
   if ((regs[DPC_STATUS_REG] & (DPC_STATUS_START_VALID | DPC_STATUS_END_VALID)) == DPC_STATUS_START_VALID)
   {
      if (frozen && commands_wait(dp))
      {
         dp->unread_end = regs[DPC_END_REG];
         regs[DPC_STATUS_REG] |= DPC_STATUS_END_VALID;
      }
      else
      {
         regs[DPC_CURRENT_REG] = regs[DPC_START_REG];
         regs[DPC_STATUS_REG] &= ~DPC_STATUS_START_VALID;
      }
   }
   regs[DPC_END_REG] = end;

   if (!frozen || (regs[DPC_STATUS_REG] & DPC_STATUS_FLUSH))
      read_commands(dp);
   else if (commands_wait(dp))
      regs[DPC_STATUS_REG] |= DPC_STATUS_DMA_BUSY;
}

static void write_dpc_status(struct rdp_core* dp, uint32_t w)
{
   uint32_t* status = &dp->dpc_regs[DPC_STATUS_REG];

   /* clear / set xbus_dmem_dma */
   if (w & DPC_STATUS_CLR_XBUS_DMEM_DMA) *status &= ~DPC_STATUS_XBUS_DMEM_DMA;
   if (w & DPC_STATUS_SET_XBUS_DMEM_DMA) *status |= DPC_STATUS_XBUS_DMEM_DMA;

   /* clear / set flush */
   if (w & DPC_STATUS_CLR_FLUSH) *status &= ~DPC_STATUS_FLUSH;
   if (w & DPC_STATUS_SET_FLUSH)
   {
      *status |= DPC_STATUS_FLUSH;
      /* Lists that wait behind a freeze end here too. */
      if (commands_wait(dp))
         run_waiting_commands(dp);
   }

   /* clear / set freeze */
   if (w & DPC_STATUS_CLR_FREEZE)
   {
      const int held = (*status & DPC_STATUS_FREEZE) && commands_wait(dp);

      /* END may have gone back to CURRENT: then no list waits any more. */
      *status &= ~(DPC_STATUS_FREEZE | DPC_STATUS_DMA_BUSY);
      if (held)
         run_waiting_commands(dp);
   }
   if (w & DPC_STATUS_SET_FREEZE) *status |= DPC_STATUS_FREEZE;

   /* clear hardware counters */
   if (dp->device_time && (w & (DPC_STATUS_CLR_TMEM_CTR | DPC_STATUS_CLR_PIPE_CTR | DPC_STATUS_CLR_CMD_CTR)))
   {
      cp0_update_count();
      rdp_time_count(dp);
   }
   if (w & DPC_STATUS_CLR_TMEM_CTR)  dp->dpc_regs[DPC_TMEM_REG]     = 0;
   if (w & DPC_STATUS_CLR_PIPE_CTR)  dp->dpc_regs[DPC_PIPEBUSY_REG] = 0;
   if (w & DPC_STATUS_CLR_CMD_CTR)   dp->dpc_regs[DPC_BUFBUSY_REG]  = 0;
   if (w & DPC_STATUS_CLR_CLOCK_CTR)
   {
      cp0_update_count();
      rdp_sync_clock(dp, r4300_cp0_regs()[CP0_COUNT_REG]);
      dp->dpc_cpu_clock = 0;
      dp->dpc_regs[DPC_CLOCK_REG] = 0;
   }
}

/* A write by either processor. The rest of the registers is read-only. */
static void write_dpc_reg(struct rdp_core* dp, uint32_t reg, uint32_t value, uint32_t mask)
{
   uint32_t* regs = dp->dpc_regs;

   switch (reg)
   {
      case DPC_START_REG:
         /* A START written while an earlier one is still pending is
          * dropped; only the END write consumes it. */
         if (!(regs[DPC_STATUS_REG] & DPC_STATUS_START_VALID))
            regs[DPC_START_REG] = MASKED_WRITE(&regs[DPC_START_REG], value, mask) & DPC_ADDRESS_MASK;
         regs[DPC_STATUS_REG] |= DPC_STATUS_START_VALID;
         break;
      case DPC_END_REG:
         write_dpc_end(dp, MASKED_WRITE(&regs[DPC_END_REG], value, mask) & DPC_ADDRESS_MASK);
         break;
      case DPC_STATUS_REG:
         write_dpc_status(dp, value & mask);
         break;
   }
}

/* The core raises the interrupt of a list the RSP starts when the RSP hands
 * back to it (do_SP_Task, sync_after_private). */
void rsp_write_dpc(uint32_t reg, uint32_t value)
{
   write_dpc_reg(&g_dev.dp, reg, value, UINT32_MAX);
}

void init_rdp(struct rdp_core* dp,
                 struct r4300_core* r4300,
                 struct rsp_core* sp,
                 struct ri_controller *ri)
{
    dp->r4300 = r4300;
    dp->sp    = sp;
    dp->ri    = ri;
}

void poweron_rdp(struct rdp_core* dp)
{
    memset(dp->dpc_regs, 0, DPC_REGS_COUNT*sizeof(uint32_t));
    memset(dp->dps_regs, 0, DPS_REGS_COUNT*sizeof(uint32_t));
    dp->unread_end = 0;
    dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_START_GCLK;

    dp->dpc_cpu_clock = 0;
    dp->dpc_clock_last_count = r4300_cp0_regs()[CP0_COUNT_REG];
    dp->dpc_clock_phase = 0;
    rdp_time_load_state(&dp->time, 0, NULL);
    if (rdp_depth_followed())
        rdp_depth_reset(rdp_depth_followed());
    poweron_fb(&dp->fb);
}


int read_dpc_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct rdp_core* dp = (struct rdp_core*)opaque;
    uint32_t reg        = DPC_REG(address);

    rsp_sync_registers(dp->sp);
    if (reg == DPC_CLOCK_REG)
    {
        cp0_update_count();
        rdp_sync_clock(dp, r4300_cp0_regs()[CP0_COUNT_REG]);
        *value = dp->dpc_cpu_clock;
        return 0;
    }
    if (dp->device_time && (reg == DPC_BUFBUSY_REG || reg == DPC_PIPEBUSY_REG || reg == DPC_TMEM_REG))
    {
        cp0_update_count();
        rdp_time_count(dp);
    }
    *value = (reg < DPC_REGS_COUNT) ? dp->dpc_regs[reg] : 0u;

    return 0;
}

/* FULL_SYNC in the commands drives MI.DP. END alone only sets the DMA limit,
 * which can move repeatedly while the DPC is frozen. */
int write_dpc_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
   struct rdp_core* dp = (struct rdp_core*)opaque;
   uint32_t reg        = DPC_REG(address);
   uint32_t* mi        = &dp->r4300->mi.regs[MI_INTR_REG];
   uint32_t dp_pending;
   int frozen, unfreeze, flush, held;

   rsp_sync(dp->sp);
   dp_pending = *mi & MI_INTR_DP;
   frozen     = (dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE) != 0;
   unfreeze   = reg == DPC_STATUS_REG && (value & mask & DPC_STATUS_CLR_FREEZE);
   flush      = reg == DPC_STATUS_REG && (value & mask & DPC_STATUS_SET_FLUSH);
   held       = frozen && unfreeze && commands_wait(dp);

   /* The drawing starts now, whenever the task did. */
   if (held && !dp->sp->timeslice)
      rdp_graphics_task_started(0);

   write_dpc_reg(dp, reg, value, mask);

   if (dp->sp->timeslice)
   {
      /* With RDP time a Sync Full queues its own DP_INT: a line that is up is
       * an older picture's and stays. */
      if (!dp->device_time && (held || (reg == DPC_END_REG && !frozen)) &&
          (*mi & MI_INTR_DP) && !rdp_hold_full_sync(dp))
         signal_rcp_interrupt(dp->r4300, MI_INTR_DP);
      return 0;
   }

   if (held)
   {
      if (!dp_pending)
         rdp_delay_full_sync(dp);
   }
   else if (reg == DPC_END_REG && !frozen && (*mi & MI_INTR_DP))
      signal_rcp_interrupt(dp->r4300, MI_INTR_DP); /* the commands had a Sync Full */

   /* At full speed a task that found its command buffer full gave up the RSP
    * (do_SP_Task) and goes on now: the buffer has been read, or dropped. */
   if ((unfreeze || flush) && !(dp->sp->regs[SP_STATUS_REG] & SP_STATUS_HALT) && !has_interrupt_event(SP_INT))
      do_SP_Task(dp->sp);

   return 0;
}


int read_dps_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct rdp_core* dp = (struct rdp_core*)opaque;
    uint32_t reg        = DPS_REG(address);

    *value = (reg < DPS_REGS_COUNT) ? dp->dps_regs[reg] : 0u;

    return 0;
}

int write_dps_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rdp_core* dp = (struct rdp_core*)opaque;
    uint32_t reg        = DPS_REG(address);

    if (reg < DPS_REGS_COUNT)
        dp->dps_regs[reg] = MASKED_WRITE(&dp->dps_regs[reg], value, mask);

    return 0;
}

void rdp_interrupt_event(struct rdp_core* dp)
{
   if (dp->device_time && !rdp_time_finished(dp))
      return;
   raise_rcp_interrupt(dp->r4300, MI_INTR_DP);
}
