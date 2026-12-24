/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - rdp_core.h                                              *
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

#ifndef M64P_RDP_RDP_CORE_H
#define M64P_RDP_RDP_CORE_H

#include <stdint.h>

#include "fb.h"
#include "rdp_time.h"

#ifndef DPC_REG
#define DPC_REG(a)   ((a & 0xffff) >> 2)
#endif

#ifndef DPS_REG
#define DPS_REG(a)   ((a & 0xffff) >> 2)
#endif

struct r4300_core;
struct rsp_core;
struct ri_controller;

enum
{
   /* DPC status - read */
   DPC_STATUS_XBUS_DMEM_DMA = 0x001,
   DPC_STATUS_FREEZE        = 0x002,
   DPC_STATUS_FLUSH         = 0x004,
   DPC_STATUS_START_GCLK    = 0x008,
   DPC_STATUS_TMEM_BUSY     = 0x010,
   DPC_STATUS_PIPE_BUSY     = 0x020,
   DPC_STATUS_CMD_BUSY      = 0x040,
   DPC_STATUS_CBUF_READY    = 0x080,
   DPC_STATUS_DMA_BUSY      = 0x100,
   DPC_STATUS_END_VALID     = 0x200,
   DPC_STATUS_START_VALID   = 0x400,
   /* DPC status - write */
   DPC_STATUS_CLR_XBUS_DMEM_DMA = 0x001,
   DPC_STATUS_SET_XBUS_DMEM_DMA = 0x002,
   DPC_STATUS_CLR_FREEZE        = 0x004,
   DPC_STATUS_SET_FREEZE        = 0x008,
   DPC_STATUS_CLR_FLUSH         = 0x010,
   DPC_STATUS_SET_FLUSH         = 0x020,
   DPC_STATUS_CLR_TMEM_CTR      = 0x040,
   DPC_STATUS_CLR_PIPE_CTR      = 0x080,
   DPC_STATUS_CLR_CMD_CTR       = 0x100,
   DPC_STATUS_CLR_CLOCK_CTR     = 0x200,
};

enum dpc_registers
{
    DPC_START_REG,
    DPC_END_REG,
    DPC_CURRENT_REG,
    DPC_STATUS_REG,
    DPC_CLOCK_REG,
    DPC_BUFBUSY_REG,
    DPC_PIPEBUSY_REG,
    DPC_TMEM_REG,
    DPC_REGS_COUNT
};

enum dps_registers
{
    DPS_TBIST_REG,
    DPS_TEST_MODE_REG,
    DPS_BUFTEST_ADDR_REG,
    DPS_BUFTEST_DATA_REG,
    DPS_REGS_COUNT
};


/* DPC_CLOCK is a read-only, free-running 24-bit RCP cycle counter. */
#define DPC_CLOCK_MASK UINT32_C(0x00ffffff)

struct rdp_core
{
    uint32_t dpc_regs[DPC_REGS_COUNT];
    uint32_t dps_regs[DPS_REGS_COUNT];
    /* While END_VALID shows that a second list waits behind a freeze: where
     * the first one ends. Otherwise zero. */
    uint32_t unread_end;
    /* CPU MMIO uses elapsed Count. Synchronous RSP plugins still access
     * dpc_regs directly and have no cycle clock within their tasks. */
    uint32_t dpc_cpu_clock;
    uint32_t dpc_clock_last_count;
    uint8_t dpc_clock_phase; /* Thirds of an RCP cycle. */

    /* Set once at content load (main/device_time.h): Sync Full takes the time
     * rdp_time.h gives it. Clear, it is immediate. */
    uint8_t device_time;
    struct rdp_time time;

    struct fb fb;

    struct r4300_core* r4300;
    struct rsp_core* sp;
    struct ri_controller* ri;
};

void init_rdp(struct rdp_core* dp,
                 struct r4300_core* r4300,
                 struct rsp_core* sp,
                 struct ri_controller* ri);

void poweron_rdp(struct rdp_core* dp);

/* The RCP runs at 62.5 MHz while Count runs at 46.875 MHz (4:3).
 * Sample at least once per Count wrap, including while the RDP is frozen. */
static inline void rdp_sync_clock(struct rdp_core* dp, uint32_t count)
{
    const uint32_t elapsed = count - dp->dpc_clock_last_count;
    const uint64_t cycles = (uint64_t)elapsed * 4 + dp->dpc_clock_phase;
    dp->dpc_clock_last_count = count;
    dp->dpc_clock_phase = cycles % 3;
    dp->dpc_cpu_clock = (dp->dpc_cpu_clock + cycles / 3) & DPC_CLOCK_MASK;
}

int read_dpc_regs(void* opaque, uint32_t address, uint32_t* value);
int write_dpc_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);
/* RSP_INFO.WriteDpc: microcode writes a DPC register (enum dpc_registers). */
void rsp_write_dpc(uint32_t reg, uint32_t value);

int read_dps_regs(void* opaque, uint32_t address, uint32_t* value);
int write_dps_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

/* Without device_time RDP time is not modelled: a graphics task's drawing is done when the RSP has
 * written its commands. For titles that need it to take time
 * (ROM_PARAMS.rdp_field_floor) the task's DP interrupt comes no earlier than
 * one video field after the task started; a task that takes longer is not
 * delayed. The deadline is the queued event RDP_FLOOR_INT, so a savestate made
 * meanwhile carries it.
 *
 * rdp_graphics_task_started: the RSP begins a graphics task. `resumed` is a
 * task that had yielded, whose field already runs.
 * rdp_hold_full_sync: a full sync has just raised MI's DP bit. Before the
 * deadline this clears the bit, queues DP_INT for the deadline and returns 1.
 * rdp_delay_full_sync: the same for the synchronous RSP, whose drawing takes
 * no time: without a deadline the interrupt comes 4000 counts later. With RDP
 * time it does nothing. */
void rdp_graphics_task_started(int resumed);
int rdp_hold_full_sync(struct rdp_core* dp);
void rdp_delay_full_sync(struct rdp_core* dp);

void rdp_interrupt_event(struct rdp_core* dp);

#endif
