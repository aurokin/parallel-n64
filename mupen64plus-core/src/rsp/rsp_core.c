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

#include "main/main.h"
#include "main/profile.h"
#include "main/rom.h"
#include "memory/memory.h"
#include "plugin/plugin.h"
#include "r4300/r4300_core.h"
#include "../rdp/rdp_core.h"
#include "../ri/ri_controller.h"
#include "../ri/safe_rdram.h"

#include <stdio.h>
#include <string.h>

/* Whether a microcode that halts itself without BREAK has been reported in
 * this run. Under the old yield handling such a task was resumed silently;
 * the warning lets game and boot-sweep logs show whether any shipped
 * microcode does it. Not emulation state. */
static int self_halt_reported;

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
        for(i = 0; i < length; i++)
        {
            spmem[(memaddr^S8) & 0xfffu] = rdram_safe_read_byte(dram, dramaddr^S8);
            memaddr++;
            dramaddr++;
        }
    }

    dma_sp_finish(sp, l, bank, memaddr, dramaddr);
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
        invalidate_rdram_dma(dramaddr, length);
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
    if (sp->rsp_task_locked || !(sp->regs[SP_STATUS_REG] & SP_STATUS_HALT) ||
        !has_interrupt_event(SP_INT))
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
         if (sp->audio_signal)
             signal_rcp_interrupt(sp->r4300, MI_INTR_SP);
     }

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

    memset(sp->mem, 0, SP_MEM_SIZE);
    memset(sp->regs, 0, SP_REGS_COUNT*sizeof(uint32_t));
    memset(sp->regs2, 0, SP_REGS2_COUNT*sizeof(uint32_t));

    sp->rsp_task_locked     = 0;
    sp->regs[SP_STATUS_REG] = 1;
    self_halt_reported      = 0;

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

    *value = sp->mem[addr];

    return 0;
}

int write_rsp_mem(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t addr       = RSP_MEM_ADDR(address);

    sp->mem[addr] = MASKED_WRITE(&sp->mem[addr], value, mask);

    return 0;
}


int read_rsp_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg        = RSP_REG(address);

    *value = (reg < SP_REGS_COUNT) ? sp->regs[reg] : 0u;

    if (reg == SP_STATUS_REG)
        deliver_observed_completion(sp);
    if (reg == SP_SEMAPHORE_REG)
        sp->regs[SP_SEMAPHORE_REG] = 1;

    return 0;
}

int write_rsp_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
   unsigned l, length, count, skip;
   struct rsp_core* sp = (struct rsp_core*)opaque;
   uint32_t reg        = RSP_REG(address);

    switch(reg)
    {
       case SP_STATUS_REG:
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

          dma_sp_write(sp, l, length, count, skip);
          break;
       case SP_WR_LEN_REG:
          l        = sp->regs[SP_WR_LEN_REG];
          length   = ((l & 0xfff) | 7) + 1;
          count    = ((l >> 12) & 0xff) + 1;
          skip     = ((l >> 20) & 0xff8);
          dma_sp_read(sp, l, length, count, skip);
          break;
       case SP_SEMAPHORE_REG:
          sp->regs[SP_SEMAPHORE_REG] = 0;
          break;
    }

    return 0;
}


int read_rsp_regs2(void* opaque, uint32_t address, uint32_t* value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg        = RSP_REG2(address);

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

    if (reg == SP_PC_REG)
        mask &= 0xffc;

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

void do_SP_Task(struct rsp_core* sp)
{
    uint32_t save_pc = sp->regs2[SP_PC_REG] & ~0xfff;
    uint32_t task_type = sp->mem[0xfc0/4];
    uint32_t completion_delay = task_type == 2 ? 4000 : (task_type == 1 ? 1000 : 0);
    uint32_t sp_intr_pending = sp->r4300->mi.regs[MI_INTR_REG] & MI_INTR_SP;

    if (sp->mem[0xfc0/4] == 1)
    {
	if (ROM_PARAMS.special_rom != PERFECT_DARK)
	{
	   /* Display list */
	   /* don't do the task now
	    * the task will be done when
	    * DP is unfreezed (see update_dpc_status) */
	   if (sp->dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE) /* DP frozen (DK64, BC) */
	      return;
	}

        unprotect_framebuffers(sp->dp);

        sp->regs2[SP_PC_REG] &= 0xfff;
        timed_section_start(TIMED_SECTION_GFX);
        rsp.doRspCycles(0xffffffff);
        timed_section_end(TIMED_SECTION_GFX);
        sp->regs2[SP_PC_REG] |= save_pc;
        new_frame();

        if (sp->r4300->mi.regs[MI_INTR_REG] & MI_INTR_DP)
	{
	    cp0_update_count();
            add_interrupt_event(DP_INT, 4000);
	    sp->r4300->mi.regs[MI_INTR_REG] &= ~MI_INTR_DP;
	}

        protect_framebuffers(sp->dp);
    }
    else if (sp->mem[0xfc0/4] == 2)
    {
       /* Audio List */
        sp->regs2[SP_PC_REG] &= 0xfff;
        timed_section_start(TIMED_SECTION_AUDIO);
        rsp.doRspCycles(0xffffffff);
        timed_section_end(TIMED_SECTION_AUDIO);
        sp->regs2[SP_PC_REG] |= save_pc;
    }
    else
    {
       /* Unknown list */
        sp->regs2[SP_PC_REG] &= 0xfff;
        rsp.doRspCycles(0xffffffff);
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

	sp->rsp_task_locked = 1;
	add_interrupt_event(SP_INT, 1000);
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
   if (sp->rsp_task_locked && !(sp->regs[SP_STATUS_REG] & SP_STATUS_INTR_BREAK))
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
