/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - rsp_core.c                                              *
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

#include "rsp_core.h"
#include "rsp_state.h"

#include "api/callbacks.h"
#include "api/m64p_types.h"

#include "main/device.h"
#include "main/main.h"
#include "main/profile.h"
#include "main/rom.h"
#include "memory/memory.h"
#include "plugin/plugin.h"
#include "r4300/r4300.h"
#include "r4300/r4300_core.h"
#include "r4300/tlb.h"
#include "../rdp/rdp_core.h"
#include "../ri/dma_work.h"
#include "../ri/ri_controller.h"
#include "../ri/safe_rdram.h"
#include "../ri/rdram_guard.h"

#include <stdio.h>
#include <string.h>

#include <stdio.h>
#include <stdlib.h>
#include "main/master_clock.h"
static void dpf_ev(const char *w, unsigned a, unsigned b) { static int on = -1; if (on < 0) on = getenv("DPF_E") != 0; if (on) printf("E %lld %s %x %x\n", (long long)master_clock_now(), w, a, b); }

/* OSTask flags: set by the OS in a task it restarts after a yield. */
#define OS_TASK_YIELDED 0x1u

/* Whether a microcode that halts itself without BREAK has been reported in
 * this run. Under the old yield handling such a task was resumed silently;
 * the warning lets game and boot-sweep logs show whether any shipped
 * microcode does it. Not emulation state. */
static int self_halt_reported;

/* At full speed a task runs to its end inside the CPU's SP_STATUS store. One
 * that never ends, as when the RSP runs data or a game's own fault makes it
 * loop, would keep the frontend from ever getting its field. On a console the
 * RSP spins beside a CPU that goes on. So a task gets about 32 fields of RSP
 * time (62.5 million instructions a second) in one go; the longest one
 * measured, in GoldenEye 007, took two. After that it gets one field of RSP
 * time per field, without an interrupt, until it ends or the CPU halts it. */
enum
{
    RSP_TASK_BUDGET        = 32 << 20,
    RSP_OVERRUN_BUDGET     = 1 << 20,
    RSP_OVERRUN_COUNT      = 781250 /* a sixtieth of a second */
};

/* Reported once per run, as above. */
static int overrun_reported;

/* An SP DMA stays inside the 4 KiB bank (DMEM or IMEM) that bit 12 of the
 * memory address picks, wrapping there; the skip falls between rows, not
 * after the last one. Afterwards the memory address keeps its bank, the
 * DRAM address is 8-byte aligned and both length registers read back the
 * skip with a zero count and a 0xff8 length. */
static void dma_sp_finish(struct rsp_core* sp, uint32_t l, unsigned int bank,
      unsigned int memaddr, unsigned int dramaddr)
{
    sp->regs[SP_MEM_ADDR_REG]  = bank | (memaddr & 0xff8);
    sp->regs[SP_DRAM_ADDR_REG] = dramaddr & 0xfffff8;
    sp->regs[SP_RD_LEN_REG]    = (l & 0xff800000) | 0xff8;
    sp->regs[SP_WR_LEN_REG]    = (l & 0xff800000) | 0xff8;
}

/* Where the RSP's own clock stands `clocks` into what it was last granted, or
 * before that if negative. It runs a grant after the machine's clock has passed
 * it, or ahead of it. Without stall timing the RSPs do not say how far they
 * are. */
static mclock_t rsp_time(const struct rsp_core* sp, int32_t clocks)
{
    return sp->stalls ? sp->granted_at + (mclock_t)clocks * MCLOCK_PER_RCP : master_clock_now();
}

void rsp_grant(struct rsp_core* sp, uint32_t ticks)
{
    sp->granted_at = master_clock_now() - ticks;
}

/* A DMA moves its data the moment it is asked for, and takes its time only on
 * the clock: DMA_BUSY and DMA_FULL say how far a console's would be. The bits
 * are never in the registers' memory. They answer for any time since the last
 * DMA was asked for, not only for now. */
static void dma_sp_start(struct rsp_core* sp, mclock_t now)
{
    if (!sp->timeslice)
        return;
    sp->dma_at = now;
    rdram_bus_sp_dma(&sp->ri->bus, now);
}

static void cpu_starts_dma(struct rsp_core* sp)
{
    if (!sp->timeslice)
        return;
    cp0_update_count();
    dma_sp_start(sp, master_clock_now());
}

static uint32_t dma_sp_status(const struct rsp_core* sp, mclock_t now)
{
    return !sp->timeslice || !sp->stalls ? 0 :
        (rdram_bus_sp_busy(&sp->ri->bus, now) ? SP_STATUS_DMA_BUSY : 0) |
        (rdram_bus_sp_full(&sp->ri->bus, now) ? SP_STATUS_DMA_FULL : 0);
}

void rsp_before_dma(int32_t clocks)
{
    dma_sp_start(&g_dev.sp, rsp_time(&g_dev.sp, clocks));
}

uint32_t rsp_dma_status(int32_t clocks)
{
    return dma_sp_status(&g_dev.sp, rsp_time(&g_dev.sp, clocks));
}

/* A DMA row holds up the RDP, and the CPU (ri/rdram_bus.h). Without the time
 * slice a whole task runs in no time, so when its DMAs happen says nothing. */
static void rsp_takes_bus(struct rsp_core* sp, uint32_t address, uint32_t length, int write)
{
    if (!sp->timeslice)
        return;
    rdp_time_bus(sp->dp, length, write);
    rdram_bus_sp_row(&sp->ri->bus, sp->dma_at, address, length);
}

static void dma_sp_write(struct rsp_core* sp, uint32_t l, unsigned length, unsigned count, unsigned skip)
{
    unsigned int i,j;
    unsigned int bank     = sp->regs[SP_MEM_ADDR_REG] & 0x1000;
    unsigned int memaddr  = sp->regs[SP_MEM_ADDR_REG] & 0xff8;
    unsigned int dramaddr = sp->regs[SP_DRAM_ADDR_REG] & 0xfffff8;

    unsigned char *spmem  = (unsigned char*)sp->mem + bank;
    unsigned char *dram   = (unsigned char*)sp->ri->rdram.dram;

    /* DMA advances contiguously on the SP side, wrapping within its bank.
     * Drop both direct CPU aliases of every overwritten instruction. */
    unsigned int span = length * count;
    if (span >= 0x1000) {
        invalidate_r4300_physical_range(0x04000000 + bank, 0x1000);
    } else {
        unsigned int first = 0x1000 - memaddr;
        if (first > span)
            first = span;
        invalidate_r4300_physical_range(0x04000000 + bank + memaddr, first);
        invalidate_r4300_physical_range(0x04000000 + bank, span - first);
    }

    for(j = 0; j < count; j++)
    {
        if (j != 0)
            dramaddr += skip;
        rsp_takes_bus(sp, dramaddr, length, 0);
        rdram_guard_before_dma_read(dramaddr, length);
        for(i = 0; i < length; i++)
        {
            spmem[(memaddr^S8) & 0xfffu] = rdram_safe_read_byte(dram, dramaddr^S8);
            memaddr++;
            dramaddr++;
        }
    }

    if (bank && sp->timeslice && rsp.imemChanged) rsp.imemChanged();
    dma_sp_finish(sp, l, bank, memaddr, dramaddr);
}

/* An SP DMA that RSP microcode starts (MTC0 to SP_WR_LEN) changes RDRAM as
 * one the CPU starts does, so it reports the same way. Both LLE RSPs call
 * this through RSP_INFO.BeforeDramWrite before they write each row. They run
 * on the emulation thread, inside the CPU: a whole task in the CPU's
 * SP_STATUS store, a slice (g_dev.sp.timeslice) from gen_interrupt or from
 * the sync a CPU access to an SP register makes. So the engines drop code
 * here exactly as for a DMA the CPU starts, with no ordering of their own.
 * paraLLEl-RDP's threads are the only others near RDRAM; the guard call
 * orders the write against them. */
void rsp_before_dram_write(uint32_t address, uint32_t length)
{
    rsp_takes_bus(&g_dev.sp, address, length, 1);
    invalidate_rdram_dma(address, length);
    rdram_guard_before_dma(address, length);
}

/* The same for a row that microcode is about to read. */
void rsp_before_dram_read(uint32_t address, uint32_t length)
{
    rsp_takes_bus(&g_dev.sp, address, length, 0);
    rdram_guard_before_dma_read(address, length);
}

static void dma_sp_read(struct rsp_core* sp, uint32_t l, unsigned length, unsigned count, unsigned skip)
{
    unsigned int i,j;
    unsigned int bank     = sp->regs[SP_MEM_ADDR_REG] & 0x1000;
    unsigned int memaddr  = sp->regs[SP_MEM_ADDR_REG] & 0xff8;
    unsigned int dramaddr = sp->regs[SP_DRAM_ADDR_REG] & 0xfffff8;

    unsigned char *spmem  = (unsigned char*)sp->mem + bank;
    unsigned char *dram   = (unsigned char*)sp->ri->rdram.dram;

    for(j = 0; j < count; j++)
    {
        if (j != 0)
            dramaddr += skip;
        /* RDRAM written behind the CPU's back: drop code decoded from it, in
         * both segments, as PI DMA does. */
        rsp_takes_bus(sp, dramaddr, length, 1);
        invalidate_rdram_dma(dramaddr, length);
        rdram_guard_before_dma(dramaddr, length);
        for(i = 0; i < length; i++)
        {
            rdram_safe_write_byte(dram, dramaddr^S8, spmem[(memaddr^S8) & 0xfffu]);
            memaddr++;
            dramaddr++;
        }
    }

    dma_sp_finish(sp, l, bank, memaddr, dramaddr);
}

/* Whether a finished task's SP_INT raises the SP line: a BREAK with
 * INTR_BREAK set, or a task that raised SP_INTR itself and then halted. */
static int completion_raises_interrupt(const struct rsp_core* sp);

/* Whether a task has finished here while its interrupt still waits in an
 * SP_INT event. */
static int completion_waits(const struct rsp_core* sp)
{
    return !sp->rsp_task_locked && (sp->regs[SP_STATUS_REG] & SP_STATUS_HALT) &&
           has_interrupt_event(SP_INT);
}

/* A finished task's interrupt waits in an SP_INT event for completion_delay
 * counts, but the plugin ran inside the CPU's SP_STATUS store, so SP_STATUS
 * already shows HALT (and BROKE). On hardware BREAK sets HALT, BROKE and the
 * SP line in the same cycle (ares rsp/interpreter-ipu.cpp BREAK), so a CPU
 * that sees the halted RSP, or starts the next task on it, has already had
 * the interrupt raised. When the CPU reads SP_STATUS with HALT set, or clears
 * HALT, while such a completion is queued, deliver it now. Otherwise a game
 * that polls HALT with interrupts enabled (Top Gear Rally 2, War Gods) starts
 * its next task first; that task's SP_INT is queued ahead of the old one
 * ("two events of type 0x80 in interrupt queue") and the CPU takes the two
 * completions in the wrong order. A locked (yielded) task's SP_INT resumes it
 * and is left alone. Delivery uses the CPU-side path (signal_rcp_interrupt),
 * so the exception is taken after the instruction, not inside it. */
static void deliver_observed_completion(struct rsp_core* sp)
{
    if (!completion_waits(sp))
        return;
    remove_event(SP_INT);
    if (completion_raises_interrupt(sp))
        signal_rcp_interrupt(sp->r4300, MI_INTR_SP);
}

static void update_sp_status(struct rsp_core* sp, uint32_t w)
{
    /* Starting a task means the CPU knows the last one finished. */
    if ((w & 0x3) == 0x1)
        deliver_observed_completion(sp);

    /* clear / set halt */
    if ((w & 0x3) == 0x1) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_HALT;
    if ((w & 0x3) == 0x2) sp->regs[SP_STATUS_REG] |= SP_STATUS_HALT;

    /* clear broke */
    if (w & 0x4) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_BROKE;

    /* clear SP interrupt */
    if ((w & 0x18) == 0x8)
       clear_rcp_interrupt(sp->r4300, MI_INTR_SP);

    /* set SP interrupt */
    if ((w & 0x18) == 0x10)
       signal_rcp_interrupt(sp->r4300, MI_INTR_SP);

    /* clear / set single step */
    if ((w & 0x60) == 0x20) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SSTEP;
    if ((w & 0x60) == 0x40) sp->regs[SP_STATUS_REG] |= SP_STATUS_SSTEP;

    /* clear / set interrupt on break */
    if ((w & 0x180) == 0x80) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_INTR_BREAK;
    if ((w & 0x180) == 0x100) sp->regs[SP_STATUS_REG] |= SP_STATUS_INTR_BREAK;

    /* clear / set signal 0 */
    if ((w & 0x600) == 0x200) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG0;
    if ((w & 0x600) == 0x400)
    {
         sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG0;
         if (sp->audio_signal && !sp->timeslice)
             signal_rcp_interrupt(sp->r4300, MI_INTR_SP);
     }

    /* While a finished task's interrupt still waits, the task has only just
     * started for the CPU. It raises "yielded" (SIG1) or "done" (SIG2) at its
     * end, so a clear written now comes before that and does not touch them.
     * osSpTaskLoad writes such a clear first and only then waits for HALT. With
     * the signals gone, libultra's interrupt handler takes the completion for a
     * plain BREAK and tells no thread: in Top Gear Rally 2 the drawing thread
     * loads its task just after the audio thread has started one, and both then
     * wait for ever. Known difference: a signal left over from before the
     * task started stays, too, where a console clears it. osSpTaskLoad clears
     * both before it starts a task, so libultra leaves none over. */
    if (completion_waits(sp))
        w &= ~(((w & 0x1800) == 0x800 ? 0x800u : 0u) | ((w & 0x6000) == 0x2000 ? 0x2000u : 0u));

    /* clear / set signal 1 */
    if ((w & 0x1800) == 0x800) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG1;
    if ((w & 0x1800) == 0x1000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG1;

    /* clear / set signal 2 */
    if ((w & 0x6000) == 0x2000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG2;
    if ((w & 0x6000) == 0x4000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG2;

    /* clear / set signal 3 */
    if ((w & 0x18000) == 0x8000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG3;
    if ((w & 0x18000) == 0x10000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG3;

    /* clear / set signal 4 */
    if ((w & 0x60000) == 0x20000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG4;
    if ((w & 0x60000) == 0x40000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG4;

    /* clear / set signal 5 */
    if ((w & 0x180000) == 0x80000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG5;
    if ((w & 0x180000) == 0x100000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG5;

    /* clear / set signal 6 */
    if ((w & 0x600000) == 0x200000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG6;
    if ((w & 0x600000) == 0x400000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG6;

    /* clear / set signal 7 */
    if ((w & 0x1800000) == 0x800000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG7;
    if ((w & 0x1800000) == 0x1000000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG7;

    if (sp->timeslice && sp->active && (sp->regs[SP_STATUS_REG] & SP_STATUS_HALT)) {
        sp->active = 0;
        remove_event(RSP_SLICE_INT);
    }
    /* The CPU stopped a task that would not end. */
    if (sp->rsp_task_locked == RSP_TASK_OVERRUN && (sp->regs[SP_STATUS_REG] & SP_STATUS_HALT)) {
        sp->rsp_task_locked = RSP_TASK_NONE;
        remove_event(SP_INT);
        return;
    }
    if (sp->rsp_task_locked && (get_event(SP_INT))) return;
    if (!((w & 0x3) == 1) && !(w & 0x4) && !sp->rsp_task_locked)
        return;

    /* Only HALT stops the RSP. BROKE merely records that a BREAK ran; software
     * that clears HALT but not BROKE still starts the RSP. */
    if (!(sp->regs[SP_STATUS_REG] & SP_STATUS_HALT))
        do_SP_Task(sp);
}

void init_rsp(struct rsp_core* sp,
                 struct r4300_core* r4300,
                 struct rdp_core* dp,
                 struct ri_controller* ri,
		 uint32_t audio_signal)
{
    sp->r4300        = r4300;
    sp->dp           = dp;
    sp->ri           = ri;
    sp->audio_signal = audio_signal;
}

void poweron_rsp(struct rsp_core* sp)
{
    struct rsp_arch_state plugin_state;

    rsp_settle();
    memset(sp->mem, 0, SP_MEM_SIZE);
    if (sp->timeslice && rsp.imemChanged) rsp.imemChanged();
    memset(sp->regs, 0, SP_REGS_COUNT*sizeof(uint32_t));
    memset(sp->regs2, 0, SP_REGS2_COUNT*sizeof(uint32_t));

    sp->active = sp->phase = 0;
    sp->rsp_task_locked     = 0;
    sp->regs[SP_STATUS_REG] = 1;
    self_halt_reported      = 0;
    overrun_reported        = 0;

    /* The plugin's register file and SP_STATUS timeout otherwise outlive a
     * reset or a second game in the same process; start them as a fresh
     * process does. */
    rsp_state_power_on(&plugin_state);
    rsp.setState(&plugin_state);
}


int read_rsp_mem(void* opaque, uint32_t address, uint32_t* value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t addr       = RSP_MEM_ADDR(address);

    rsp_sync(sp);
    *value = sp->mem[addr];

    return 0;
}

int write_rsp_mem(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t addr       = RSP_MEM_ADDR(address);

    rsp_sync(sp);
    sp->mem[addr] = MASKED_WRITE(&sp->mem[addr], value, mask);
    if (addr >= 0x1000 / 4 && sp->timeslice && rsp.imemChanged) rsp.imemChanged();

    return 0;
}


int read_rsp_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg        = RSP_REG(address);

    rsp_sync_registers(sp);
    *value = (reg < SP_REGS_COUNT) ? sp->regs[reg] : 0u;

    if (sp->timeslice && (reg == SP_STATUS_REG || reg == SP_DMA_BUSY_REG || reg == SP_DMA_FULL_REG))
    {
        uint32_t dma;
        cp0_update_count();
        dma = dma_sp_status(sp, master_clock_now());
        *value |= reg == SP_STATUS_REG ? dma :
            (dma & (reg == SP_DMA_BUSY_REG ? SP_STATUS_DMA_BUSY : SP_STATUS_DMA_FULL)) != 0;
    }
    if (reg == SP_STATUS_REG)
        deliver_observed_completion(sp);
    if (reg == SP_SEMAPHORE_REG)
        sp->regs[SP_SEMAPHORE_REG] = 1;

    return 0;
}

/* While the CPU loads the first megabyte of the cartridge, the 6105 IPL3 has
 * the RSP wait for the semaphore and count the passes down from 0x200000 in
 * a1. Ocarina of Time and Jet Force Gemini test the count to tell a console
 * from a copy (pass_failed_console_test). Without the time slice the RSP's
 * passes have no length, so when the CPU lets go of the semaphore the wait gets
 * the count a console has by then: the load is 2048 pages of 6079 RCP clocks
 * at the header timing all these cartridges use (pi_dma_cycles), a pass is
 * seven clocks (rsp_timing.h). */
static void count_boot_load(struct rsp_core* sp)
{
    enum { WAIT = 0x11e8 / 4, COUNT = 5 };
    static const uint32_t wait_loop[] = {
        0x04a0001b, /* bltz a1, give up   */
        0x40033800, /* mfc0 v1, SEMAPHORE */
        0x1460fffd, /* bnez v1, wait_loop */
        0x20a5ffff  /* addi a1, a1, -1    */
    };
    struct rsp_arch_state state;

    if (memcmp(&sp->mem[WAIT], wait_loop, sizeof wait_loop) != 0 || !rsp.getState(&state))
        return;
    state.sr[COUNT] = 0x200000 - 2048 * 6079 / 7;
    rsp.setState(&state);
}

int write_rsp_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
   unsigned l, length, count, skip;
   struct rsp_core* sp = (struct rsp_core*)opaque;
   uint32_t reg        = RSP_REG(address);

    rsp_sync(sp);
    switch(reg)
    {
       case SP_STATUS_REG:
          /* A task on the clock ends with "set SIG2, BREAK", two instructions
           * in a row, and libultra's handler takes an SP interrupt without SIG2
           * for a breakpoint. osSpTaskLoad clears SIG2 for the next task, and
           * may do so while the last one ends. On a console the interrupt comes
           * with the BREAK, so only a store between those two instructions can
           * lose the signal. Here the RSP catches up in slices, at the latest in
           * the rsp_sync above, and its interrupt waits for the next branch. */
          if (sp->timeslice &&
              (sp->r4300->mi.regs[MI_INTR_REG] & sp->r4300->mi.regs[MI_INTR_MASK_REG] & MI_INTR_SP) &&
              take_interrupt_before_store())
             return 0;
          update_sp_status(sp, value & mask);
       case SP_DMA_FULL_REG:
       case SP_DMA_BUSY_REG:
          return 0;
    }

    if (reg < SP_REGS_COUNT)
        sp->regs[reg] = MASKED_WRITE(&sp->regs[reg], value, mask);

    switch(reg)
    {
       /* The address registers hold 8-byte aligned values. */
       case SP_MEM_ADDR_REG:
          sp->regs[SP_MEM_ADDR_REG] &= 0x1ff8;
          break;
       case SP_DRAM_ADDR_REG:
          sp->regs[SP_DRAM_ADDR_REG] &= 0xfffff8;
          break;
       /* Transfers move whole 8-byte units: the length's low three bits
        * read as ones, and the skip is a multiple of 8. */
       case SP_RD_LEN_REG:
          l        = sp->regs[SP_RD_LEN_REG];
          length   = ((l & 0xfff) | 7) + 1;
          count    = ((l >> 12) & 0xff) + 1;
          skip     = ((l >> 20) & 0xff8);

          if (dma_work_take(sp->ri, length, count))
          {
              cpu_starts_dma(sp);
              dma_sp_write(sp, l, length, count, skip);
          }
          break;
       case SP_WR_LEN_REG:
          l        = sp->regs[SP_WR_LEN_REG];
          length   = ((l & 0xfff) | 7) + 1;
          count    = ((l >> 12) & 0xff) + 1;
          skip     = ((l >> 20) & 0xff8);
          if (dma_work_take(sp->ri, length, count))
          {
              cpu_starts_dma(sp);
              dma_sp_read(sp, l, length, count, skip);
          }
          break;
       case SP_SEMAPHORE_REG:
          sp->regs[SP_SEMAPHORE_REG] = 0;
          if (!sp->timeslice && sp->rsp_task_locked)
             count_boot_load(sp);
          break;
    }

    return 0;
}


int read_rsp_regs2(void* opaque, uint32_t address, uint32_t* value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg        = RSP_REG2(address);

    rsp_sync(sp);
    *value = (reg < SP_REGS2_COUNT) ? sp->regs2[reg] : 0u;

    /* SP_PC is a 12-bit word address; the RSP plugins keep IMEM's base in
     * the upper bits of the stored value. */
    if (reg == SP_PC_REG)
        *value &= 0xffc;

    return 0;
}

int write_rsp_regs2(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg        = RSP_REG2(address);

    rsp_sync(sp);
    if (reg == SP_PC_REG) {
        mask &= 0xffc;
        /* The branch a budget stopped in belongs to the old PC. */
        if (mask) {
            struct rsp_arch_state state;
            if (rsp.getState(&state) && state.pending_branch) {
                state.pending_branch = 0;
                state.branch_target = 0;
                rsp.setState(&state);
            }
        }
    }

    if (reg < SP_REGS2_COUNT)
        sp->regs2[reg] = MASKED_WRITE(&sp->regs2[reg], value, mask);

    return 0;
}

/* A task stopped by setting HALT itself: the other way a plugin returns
 * with HALT set, BREAK, also sets BROKE. */
static int rsp_halted_itself(const struct rsp_core* sp)
{
    return (sp->regs[SP_STATUS_REG] & (SP_STATUS_HALT | SP_STATUS_BROKE)) == SP_STATUS_HALT;
}

static void report_self_halt(const struct rsp_core* sp, uint32_t task_type)
{
    if (self_halt_reported)
        return;
    self_halt_reported = 1;
    DebugMessage(M64MSG_WARNING,
          "RSP task halted itself without BREAK (task type %u, RSP PC 0x%03x); reported once per run",
          (unsigned)task_type, (unsigned)(sp->regs2[SP_PC_REG] & 0xffc));
}

/* Code in SP memory (a boot program beside an RSP task) is fetched without a
 * sync, so the RSP may not be ahead while the CPU runs there. On the way in
 * fast_mem_access settles it; the dynarec does not go through that, so with it
 * the RSP is never ahead. */
static int cpu_may_fetch_from_sp_memory(void)
{
    uint32_t pc = *r4300_pc();

    if (r4300emu == CORE_DYNAREC)
        return 1;
    if ((pc & 0xc0000000) != 0x80000000)
    {
        /* Only a look: virtual_to_physical_address raises the refill
         * exception for a page without an entry. The CPU raises it when it
         * gets there, and does not fetch. */
        const uint32_t page = tlb_LUT_r[pc >> 12];
        if (!page)
            return 0;
        pc = (page & 0xfffff000) | (pc & 0xfff);
    }
    return (pc & 0x1fffe000) == 0x04000000;
}

/* Grants the RSP the clocks that have passed. Four ticks per architectural
 * Count and three per RSP clock; retain thirds across observation points.
 * An instruction takes one clock, or with sp->stalls as many as its
 * pipeline needs (rsp/rsp_timing.h); the plugin keeps a wait that a budget
 * interrupts. `prepaid` clocks of this budget were already spent privately
 * (run_idle_private), which never exceeds it. */
static void sync_after_private(struct rsp_core *sp, unsigned prepaid)
{
    if (!sp->active) return;
    cp0_update_count();
    uint32_t now = r4300_cp0_regs()[CP0_COUNT_REG];
    uint64_t ticks = 4ull * (uint32_t)(now - sp->last_count) + sp->phase;
    unsigned issued = ticks / 3;
    unsigned budget = issued > prepaid ? issued - prepaid : 0;
    sp->phase = ticks % 3;
    sp->last_count = now;
    if (!budget) return;
    rsp_grant(sp, (uint32_t)ticks - 3 * prepaid);
    uint32_t mi = sp->r4300->mi.regs[MI_INTR_REG];
    if (rsp.runSliceAhead && !cpu_may_fetch_from_sp_memory())
        rsp.runSliceAhead(budget);
    else
        rsp.runSlice(budget);
    if (sp->regs[SP_STATUS_REG] & SP_STATUS_HALT) {
        sp->active = 0;
        remove_event(RSP_SLICE_INT);
        if (sp->graphics) {
            protect_framebuffers(sp->dp);
            new_frame();
        }
    }
    if (~mi & sp->r4300->mi.regs[MI_INTR_REG] & MI_INTR_DP) rdp_hold_full_sync(sp->dp);
    if (mi != sp->r4300->mi.regs[MI_INTR_REG]) check_interrupt();
}

struct rsp_slice_stats rsp_slice_stats;

void rsp_sync(struct rsp_core *sp)
{
    ++rsp_slice_stats.syncs;
    sync_after_private(sp, 0);
    rsp_settle();
}

void rsp_sync_registers(struct rsp_core *sp)
{
    ++rsp_slice_stats.syncs;
    sync_after_private(sp, 0);
}

/* A periodic wake whose budget already includes `prepaid` private
 * instructions. */
void rsp_idle_slice_event(struct rsp_core *sp, unsigned prepaid)
{
    ++rsp_slice_stats.wakes;
    sync_after_private(sp, prepaid);
    /* gen_interrupt has just dequeued this wake, so it is the only one. */
    if (sp->active) add_unique_interrupt_event(RSP_SLICE_INT, RSP_SLICE_COUNT);
}

void rsp_slice_event(struct rsp_core *sp)
{
    rsp_idle_slice_event(sp, 0);
}

/* Some games with a CIC-6105 start their RSP tasks through boot code that
 * first asks whether the console is real. The cartridge's IPL3 leaves the RSP
 * counting how long the CPU takes to load the first megabyte; the first task's
 * boot code tests that count. If it is right the boot code sets SIG7 and
 * overwrites its own first instruction in RDRAM so that later tasks look at
 * SIG7. If it is wrong, later tasks go to a trap that reads DPC_CLOCK.
 *
 * With the RSP on the clock the count comes out as on a console. Without it
 * the RSP runs in no time and the test failed up to version 0.2.0; the failure
 * stays in RDRAM and in every state saved from such a session. In Jet Force
 * Gemini the trap leaves 0xc0 in the register that a yielded task writes to
 * SP_STATUS when it resumes, and only a task on the clock can yield: the task
 * ends with INTR_BREAK clear, the game waits for an interrupt that never comes
 * and stops itself.
 *
 * So a task on the clock that is about to enter that trap gets what the boot
 * code itself would have written had it passed. Ocarina of Time fails the same
 * test, but its trap does not touch that register, so it is left alone. The
 * trap finds DPC_CLOCK at zero, which it survives: a DPC_CLOCK that runs for
 * the RSP needs Ocarina passed here too, because the trap then writes to RDRAM
 * at random. */
static void pass_failed_console_test(struct rsp_core* sp)
{
    enum { ENTRY = 0x1000 / 4, PASSED = 0x10f0 / 4, TASK_BOOT_CODE = 0xfc8 / 4 };
    /* The two first instructions the boot code chooses between, then the SIG7
     * test and the trap up to where every task goes on. */
    static const uint32_t choice_and_trap[] = {
        0x08000440, 0x8c11ffc4,                         /* passed: go to 0x1100 */
        0x08000443, 0x8c11ffc4,                         /* failed: go to 0x110c */
        0x40102000, 0x32104000, 0x16000008,             /* 0x1100: SIG7? */
        0x40106000, 0x32011fff, 0x14200003, 0x3201007f, /* 0x110c: DPC_CLOCK */
        0x40904800, 0x340200c0,                         /* v0 = 0xc0 */
        0x1020ffeb, 0x00100882, 0x00118f80, 0x06310005
    };
    uint32_t boot = sp->mem[TASK_BOOT_CODE] & 0x7ffff8;
    uint32_t *stored = &sp->ri->rdram.dram[boot / 4];

    if (sp->mem[ENTRY] != choice_and_trap[2] || sp->mem[ENTRY + 1] != choice_and_trap[3] ||
        memcmp(&sp->mem[PASSED], choice_and_trap, sizeof choice_and_trap) != 0)
        return;

    rdram_guard_before_dma_read(boot, 8);
    if (stored[0] == sp->mem[ENTRY] && stored[1] == sp->mem[ENTRY + 1])
    {
        rsp_before_dram_write(boot, 8);
        stored[0] = sp->mem[PASSED];
        stored[1] = sp->mem[PASSED + 1];
    }
    sp->mem[ENTRY]     = sp->mem[PASSED];
    sp->mem[ENTRY + 1] = sp->mem[PASSED + 1];
    if (rsp.imemChanged) rsp.imemChanged();
    sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG7;
}

/* A display list can replace the microcode that runs it (gSPLoadUcode). The
 * new microcode then is what a yield saves, and it leaves its own address in the
 * last word of the save area. osSpTaskLoad starts a resumed task with that
 * microcode only if the game marked the task OS_TASK_LOADABLE, as the manual
 * asks. Nintama Rantarou 64 does not: a yield after the switch resumes the
 * task's first microcode on the second one's data, which jumps to its own start
 * for ever.
 *
 * A console has the same fault waiting, but the switched part lasts about
 * 80 microseconds and the game's yields come once a field, at a time that
 * follows from how long everything before it took. So a small error in our
 * timing decides whether one ever falls there. A resumed task that does not
 * name the microcode it was saved with gets it here, as osSpTaskLoad would have
 * given it. Both must be the ones that switch this way. */
static void resume_with_saved_microcode(struct rsp_core* sp)
{
    enum { FLAGS = 0xfc4 / 4, UCODE = 0xfd0 / 4, UCODE_DATA = 0xfd8 / 4,
           YIELD_DATA = 0xff8 / 4, YIELD_SIZE = 0xffc / 4, SWITCH = 0xf10 };
    /* Part of the switch: the new address goes to the task's ucode field. */
    static const uint32_t switch_code[] = {
        0xac180fd0, 0x035bd020, 0x035cd022, 0xac1a0ff0, 0x20141080
    };
    const uint32_t *dram = sp->ri->rdram.dram;
    const uint32_t area = sp->mem[YIELD_DATA] & 0x7ffff8, ucode = sp->mem[UCODE] & 0x7ffff8;
    uint32_t saved;

    if (!(sp->mem[FLAGS] & OS_TASK_YIELDED) || sp->mem[YIELD_SIZE] != 0xc00 ||
        sp->mem[UCODE_DATA] != sp->mem[YIELD_DATA] || area > 0x800000 - 0xc00)
        return;
    rdram_guard_before_dma_read(area + 0xbfc, 4);
    saved = dram[(area + 0xbfc) / 4];
    if ((saved & 0xff800007) != 0 || saved == ucode || saved > 0x800000 - 0x1000 ||
        ucode > 0x800000 - 0x1000)
        return;
    rdram_guard_before_dma_read(ucode + SWITCH, sizeof switch_code);
    rdram_guard_before_dma_read(saved + SWITCH, sizeof switch_code);
    if (memcmp(&dram[(ucode + SWITCH) / 4], switch_code, sizeof switch_code) != 0 ||
        memcmp(&dram[(saved + SWITCH) / 4], switch_code, sizeof switch_code) != 0)
        return;
    sp->mem[UCODE] = saved;
}

static void report_overrun(const struct rsp_core* sp, uint32_t task_type)
{
    if (overrun_reported)
        return;
    overrun_reported = 1;
    DebugMessage(M64MSG_WARNING,
          "RSP task does not end (task type %u, RSP PC 0x%03x): it goes on one field at a time; reported once per run",
          (unsigned)task_type, (unsigned)(sp->regs2[SP_PC_REG] & 0xffc));
}

void do_SP_Task(struct rsp_core* sp)
{
    uint32_t save_pc = sp->regs2[SP_PC_REG] & ~0xfff;
    uint32_t task_type = sp->mem[0xfc0/4];
    uint32_t completion_delay = task_type == 2 ? 4000 : (task_type == 1 ? 1000 : 0);
    uint32_t sp_intr_pending = sp->r4300->mi.regs[MI_INTR_REG] & MI_INTR_SP;
    const int overrun = sp->rsp_task_locked == RSP_TASK_OVERRUN;
    const unsigned budget = overrun ? RSP_OVERRUN_BUDGET : RSP_TASK_BUDGET;
    unsigned result;

    dpf_ev("task", task_type, sp->dp->dpc_regs[DPC_STATUS_REG]);
    if (sp->timeslice) {
        if (!sp->active) {
            pass_failed_console_test(sp);
            sp->graphics = task_type == 1;
            if (sp->graphics)
                resume_with_saved_microcode(sp);
            if (sp->graphics) {
                unprotect_framebuffers(sp->dp);
                rdp_graphics_task_started(sp->mem[0xfc4/4] & OS_TASK_YIELDED);
            }
            cp0_update_count();
            sp->last_count = r4300_cp0_regs()[CP0_COUNT_REG];
            sp->phase = 0;
            sp->active = 1;
            add_interrupt_event(RSP_SLICE_INT, RSP_SLICE_COUNT);
        }
        return;
    }
    /* Its next turn is queued already. */
    if (overrun && has_interrupt_event(SP_INT))
        return;
    if (task_type == 1)
    {
	if (!overrun && ROM_PARAMS.special_rom != PERFECT_DARK)
	{
	   /* Display list */
	   /* don't do the task now
	    * the task will be done when
	    * DP is unfreezed (see update_dpc_status) */
	   if (sp->dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE) /* DP frozen (DK64, BC) */
	      return;
	}

        unprotect_framebuffers(sp->dp);
        if (!overrun)
            rdp_graphics_task_started(sp->mem[0xfc4/4] & OS_TASK_YIELDED);

        sp->regs2[SP_PC_REG] &= 0xfff;
        timed_section_start(TIMED_SECTION_GFX);
        result = rsp.doRspCycles(budget);
        timed_section_end(TIMED_SECTION_GFX);
        sp->regs2[SP_PC_REG] |= save_pc;
        new_frame();

        /* With RDP time a Sync Full in this task has queued its own DP_INT, and
         * a line that is up belongs to an earlier picture the CPU has not
         * acknowledged yet: it stays. */
        if (!sp->dp->device_time &&
            (sp->r4300->mi.regs[MI_INTR_REG] & MI_INTR_DP) && !rdp_hold_full_sync(sp->dp))
	{
	    cp0_update_count();
            add_interrupt_event(DP_INT, 4000);
	    sp->r4300->mi.regs[MI_INTR_REG] &= ~MI_INTR_DP;
	}

        protect_framebuffers(sp->dp);
    }
    else if (task_type == 2)
    {
       /* Audio List */
        sp->regs2[SP_PC_REG] &= 0xfff;
        timed_section_start(TIMED_SECTION_AUDIO);
        result = rsp.doRspCycles(budget);
        timed_section_end(TIMED_SECTION_AUDIO);
        sp->regs2[SP_PC_REG] |= save_pc;
    }
    else
    {
       /* Unknown list */
        sp->regs2[SP_PC_REG] &= 0xfff;
        result = rsp.doRspCycles(budget);
        sp->regs2[SP_PC_REG] |= save_pc;
    }

    if (rsp_halted_itself(sp))
        report_self_halt(sp, task_type);

    sp->rsp_task_locked = 0;
    /* A plugin that returns with HALT clear has yielded: the task is still
     * running, whatever BROKE says from before it started. */
    if (!(sp->regs[SP_STATUS_REG] & SP_STATUS_HALT))
    {
        cp0_update_count();
        if (result == RSP_TASK_SPENT)
        {
            report_overrun(sp, task_type);
            sp->rsp_task_locked = RSP_TASK_OVERRUN;
            add_interrupt_event(SP_INT, RSP_OVERRUN_COUNT);
        }
        else
        {
            sp->rsp_task_locked = RSP_TASK_YIELDED;
            add_interrupt_event(SP_INT, 1000);
        }
    }
    else if (((sp->regs[SP_STATUS_REG] & (SP_STATUS_INTR_BREAK | SP_STATUS_BROKE)) ==
              (SP_STATUS_INTR_BREAK | SP_STATUS_BROKE) ||
              (!sp_intr_pending && rsp_halted_itself(sp))) &&
             (sp->r4300->mi.regs[MI_INTR_REG] & MI_INTR_SP))
    {
        /* The plugin ran synchronously inside the CPU's SP_STATUS store.
         * Deliver its break after the caller can leave the task-start path,
         * preserving any older interrupt the CPU has not acknowledged.
         * A task that raised SP_INTR itself (MTC0 SET_INTR) and then halted
         * without BREAK is delivered the same way; on hardware both lines
         * rise when the RSP executes the instruction (ares rsp/io.cpp,
         * interpreter-ipu.cpp BREAK).
         * The plugin interrupt callback is inert; if it starts updating
         * Cause or CHECK_INT, those must also be deferred by this path.
         * Match the upstream audio delay: a 1000-count audio completion
         * can preempt the newly dispatched thread before it makes progress
         * and repeatedly rotate it behind an equal-priority busy waiter. */
        if (!sp_intr_pending)
            sp->r4300->mi.regs[MI_INTR_REG] &= ~MI_INTR_SP;
        cp0_update_count();
        add_interrupt_event(SP_INT, completion_delay);
    }
}

void rsp_interrupt_event(struct rsp_core* sp)
{
   /* A yielded task with INTR_BREAK clear gets no interrupt below, so no CPU
    * handler will write SP_STATUS, the only other thing that resumes it. On
    * hardware the RSP keeps running beside a CPU that only polls (as
    * n64-systemtest's run_and_wait does), so give the task its next slice
    * here; a further yield schedules the next SP_INT. With INTR_BREAK set
    * (every libultra task) the task still waits for the CPU's write. */
   if (sp->rsp_task_locked == RSP_TASK_OVERRUN ||
       (sp->rsp_task_locked && !(sp->regs[SP_STATUS_REG] & SP_STATUS_INTR_BREAK)))
   {
      if (!(sp->regs[SP_STATUS_REG] & SP_STATUS_HALT))
         do_SP_Task(sp);
      return;
   }

   /* SP_INT completes a BREAK with INTR_BREAK, a yielded task, or a task that
    * halted itself after raising SP_INTR. The last one is recognised from
    * SP_STATUS (halted, not broke), so a loaded state decides the same way. */
   if (completion_raises_interrupt(sp))
      raise_rcp_interrupt(sp->r4300, MI_INTR_SP);
}

static int completion_raises_interrupt(const struct rsp_core* sp)
{
   return (sp->regs[SP_STATUS_REG] & SP_STATUS_INTR_BREAK) != 0 || rsp_halted_itself(sp);
}
