/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - rsp_core.h                                              *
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

#ifndef M64P_RSP_RSP_CORE_H
#define M64P_RSP_RSP_CORE_H

#include <stdint.h>

#include "main/master_clock.h"

#ifndef RSP_MEM_ADDR
#define RSP_MEM_ADDR(a) ((a & 0x1fff) >> 2)
#endif

#ifndef RSP_REG
#define RSP_REG(a)      ((a & 0xffff) >> 2)
#endif

#ifndef RSP_REG2
#define RSP_REG2(a)     ((a & 0xffff) >> 2)
#endif

struct r4300_core;
struct rdp_core;
struct ri_controller;

enum { SP_MEM_SIZE = 0x2000 };

enum
{
   /* SP_STATUS - read */
   SP_STATUS_HALT       = 0x0001,
   SP_STATUS_BROKE      = 0x0002,
   SP_STATUS_DMA_BUSY   = 0x0004,
   SP_STATUS_DMA_FULL   = 0x0008,
   SP_STATUS_IO_FULL    = 0x0010,
   SP_STATUS_SSTEP      = 0x0020,
   SP_STATUS_INTR_BREAK = 0x0040,
   SP_STATUS_SIG0       = 0x0080,
   SP_STATUS_YIELD      = 0x0080,
   SP_STATUS_SIG1       = 0x0100,
   SP_STATUS_YIELDED    = 0x0100,
   SP_STATUS_SIG2       = 0x0200,
   SP_STATUS_TASKDONE   = 0x0200,
   SP_STATUS_SIG3       = 0x0400,
   SP_STATUS_SIG4       = 0x0800,
   SP_STATUS_SIG5       = 0x1000,
   SP_STATUS_SIG6       = 0x2000,
   SP_STATUS_SIG7       = 0x4000,
};

enum sp_registers
{
    SP_MEM_ADDR_REG,
    SP_DRAM_ADDR_REG,
    SP_RD_LEN_REG,
    SP_WR_LEN_REG,
    SP_STATUS_REG,
    SP_DMA_FULL_REG,
    SP_DMA_BUSY_REG,
    SP_SEMAPHORE_REG,
    SP_REGS_COUNT
};

enum sp_registers2
{
    SP_PC_REG,
    SP_IBIST_REG,
    SP_REGS2_COUNT
};

enum
{
    RSP_TASK_NONE,
    /* It waits for the CPU, which resumes it by writing SP_STATUS. */
    RSP_TASK_YIELDED,
    /* It ran for so long that it probably never ends (RSP_TASK_BUDGET). It
     * goes on a field at a time, at each SP_INT. */
    RSP_TASK_OVERRUN
};

struct rsp_core
{
    uint32_t mem[SP_MEM_SIZE/4];
    uint32_t regs[SP_REGS_COUNT];
    uint32_t regs2[SP_REGS2_COUNT];
    /* At full speed, the task doRspCycles left running: RSP_TASK_NONE,
     * RSP_TASK_YIELDED or RSP_TASK_OVERRUN. */
    uint32_t rsp_task_locked;
    uint32_t audio_signal;
    /* CXD4's optional Count scheduler: last synchronization point, issue
     * clock remainder (thirds), and whether to finish a graphics frame. */
    unsigned timeslice, active, last_count, phase, graphics;
    /* With the scheduler: an instruction takes the RSP clocks its pipeline
     * needs (rsp/rsp_timing.h) rather than one. A development switch. */
    unsigned stalls;
    /* With stall timing: when the clocks the RSP was last granted began, and
     * when the SP DMA whose rows are being moved was asked for. */
    mclock_t granted_at, dma_at;

    struct r4300_core* r4300;
    struct rdp_core* dp;
    struct ri_controller* ri;
};

void init_rsp(struct rsp_core* sp,
                 struct r4300_core* r4300,
                 struct rdp_core* dp,
                 struct ri_controller* ri,
		 uint32_t audio_signal);

void poweron_rsp(struct rsp_core* sp);

int read_rsp_mem(void* opaque, uint32_t address, uint32_t* value);
int write_rsp_mem(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

int read_rsp_regs(void* opaque, uint32_t address, uint32_t* value);
int write_rsp_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

int read_rsp_regs2(void* opaque, uint32_t address, uint32_t* value);
int write_rsp_regs2(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

/* Count between the periodic wakes of a time-sliced RSP. */
#define RSP_SLICE_COUNT 48

/* Time-slice counters for the unload log; the frontend resets them per
 * session. */
struct rsp_slice_stats
{
   uint64_t wakes;          /* periodic slice events */
   uint64_t syncs;          /* catch-ups at CPU accesses to RSP/RDP state */
   uint64_t idle_batches;   /* wakes that issued idle-batched instructions */
   uint64_t idle_skipped;   /* periodic wakes those batches made unnecessary */
   uint64_t idle_issued;    /* instructions issued ahead by idle batching */
};
extern struct rsp_slice_stats rsp_slice_stats;

/* Before the CPU or a device touches the RSP: gives it the clocks that have
 * passed and leaves SP memory, SP_PC and the plugin's registers as they are
 * now. */
void rsp_sync(struct rsp_core *sp);
/* The same for a read of a register that only an instruction another processor
 * can see changes (SP, DPC and MI, but not SP_PC), and for any access to MI.
 * A plugin that has run ahead need not go back for it. */
void rsp_sync_registers(struct rsp_core *sp);
void rsp_slice_event(struct rsp_core *sp);
void rsp_idle_slice_event(struct rsp_core *sp, unsigned prepaid);
void do_SP_Task(struct rsp_core* sp);
/* The RSP is about to get clocks that began `ticks` of the master clock ago. */
void rsp_grant(struct rsp_core *sp, uint32_t ticks);
/* RSP_INFO.BeforeDma: microcode starts an SP DMA, `clocks` into its grant. */
void rsp_before_dma(int32_t clocks);
/* RSP_INFO.DmaStatus: SP_STATUS's DMA bits, `clocks` into the RSP's grant. */
uint32_t rsp_dma_status(int32_t clocks);
/* RSP_INFO.BeforeDramWrite: microcode is about to DMA a row to RDRAM. */
void rsp_before_dram_write(uint32_t address, uint32_t length);
/* RSP_INFO.BeforeDramRead: microcode is about to DMA a row from RDRAM. */
void rsp_before_dram_read(uint32_t address, uint32_t length);

void rsp_interrupt_event(struct rsp_core* sp);

#endif
