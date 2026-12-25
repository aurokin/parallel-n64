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

#include <stdio.h>
#include <stdlib.h>
#include "main/master_clock.h"
static void dpf_ev(const char *w, unsigned a, unsigned b) { static int on = -1; if (on < 0) on = getenv("DPF_E") != 0; if (on) printf("E %lld %s %x %x\n", (long long)master_clock_now(), w, a, b); }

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

/* FULL_SYNC in the submitted commands drives MI.DP. END alone only sets
 * the DMA limit, which can move repeatedly while the DPC is frozen. */
static void process_sliced_list(struct rdp_core *dp)
{
   gfx.processRDPList();
   if ((dp->r4300->mi.regs[MI_INTR_REG] & MI_INTR_DP) && !rdp_hold_full_sync(dp))
      signal_rcp_interrupt(dp->r4300, MI_INTR_DP);
}

static int update_dpc_status(struct rdp_core* dp, uint32_t w)
{
   /* see do_SP_Task for more info */
   int do_sp_task_on_unfreeze = 0;

   /* clear / set xbus_dmem_dma */
   if (w & DPC_STATUS_CLR_XBUS_DMEM_DMA) dp->dpc_regs[DPC_STATUS_REG] &= ~DPC_STATUS_XBUS_DMEM_DMA;
   if (w & DPC_STATUS_SET_XBUS_DMEM_DMA) dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_XBUS_DMEM_DMA;

   /* clear / set freeze */
   if (w & DPC_STATUS_CLR_FREEZE)
   {
      unsigned int was_frozen = dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE;
      dp->dpc_regs[DPC_STATUS_REG] &= ~DPC_STATUS_FREEZE;
      if (dp->sp->timeslice && was_frozen && dp->dpc_regs[DPC_CURRENT_REG] < dp->dpc_regs[DPC_END_REG])
         process_sliced_list(dp);

      /* A task deferred by the freeze runs if the RSP is not halted; BROKE
       * does not stop it (see update_sp_status). */
      if (!(dp->sp->regs[SP_STATUS_REG] & SP_STATUS_HALT))
         do_sp_task_on_unfreeze = 1;
   }

   if (w & DPC_STATUS_SET_FREEZE) dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_FREEZE;

   /* clear / set flush */
   if (w & DPC_STATUS_CLR_FLUSH) dp->dpc_regs[DPC_STATUS_REG] &= ~DPC_STATUS_FLUSH;
   if (w & DPC_STATUS_SET_FLUSH) dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_FLUSH;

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

   return do_sp_task_on_unfreeze;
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
    dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_START_GCLK;

    dp->dpc_cpu_clock = 0;
    dp->dpc_clock_last_count = r4300_cp0_regs()[CP0_COUNT_REG];
    dp->dpc_clock_phase = 0;
    rdp_time_load_state(&dp->time, NULL);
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

int write_dpc_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
   struct rdp_core* dp = (struct rdp_core*)opaque;
   uint32_t reg        = DPC_REG(address);

   dpf_ev("dpc", reg, value & mask);
   rsp_sync(dp->sp);
   switch(reg)
   {
      case DPC_STATUS_REG:
         if (update_dpc_status(dp, value & mask) != 0)
            do_SP_Task(dp->sp);
      case DPC_CURRENT_REG:
      case DPC_CLOCK_REG:
      case DPC_BUFBUSY_REG:
      case DPC_PIPEBUSY_REG:
      case DPC_TMEM_REG:
         return 0;
   }

   switch(reg)
   {
      case DPC_START_REG:
         /* A START written while an earlier one is still pending is
          * dropped; only the END write consumes it. */
         if (!(dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_START_VALID))
            dp->dpc_regs[DPC_START_REG] = MASKED_WRITE(&dp->dpc_regs[DPC_START_REG], value, mask) & DPC_ADDRESS_MASK;
         dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_START_VALID;
         return 0;
      case DPC_END_REG:
         dp->dpc_regs[DPC_END_REG] = MASKED_WRITE(&dp->dpc_regs[DPC_END_REG], value, mask) & DPC_ADDRESS_MASK;
         /* A pending START becomes the read position; without one the list
          * continues from CURRENT. END itself is consumed at once, so
          * END_VALID never shows. */
         if (dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_START_VALID)
         {
            dp->dpc_regs[DPC_CURRENT_REG] = dp->dpc_regs[DPC_START_REG];
            dp->dpc_regs[DPC_STATUS_REG] &= ~DPC_STATUS_START_VALID;
         }
         if (dp->sp->timeslice) {
            if (!(dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE))
               process_sliced_list(dp);
         } else if (dp->device_time) {
            gfx.processRDPList();
         } else {
            gfx.processRDPList();
            signal_rcp_interrupt(dp->r4300, MI_INTR_DP);
         }
         return 0;
   }

   if (reg < DPC_REGS_COUNT)
       dp->dpc_regs[reg] = MASKED_WRITE(&dp->dpc_regs[reg], value, mask);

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
   dpf_ev("dpint", 0, 0);
   raise_rcp_interrupt(dp->r4300, MI_INTR_DP);
}
