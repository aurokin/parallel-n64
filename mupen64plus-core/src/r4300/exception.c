/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - exception.c                                             *
 *   Mupen64Plus homepage: http://code.google.com/p/mupen64plus/           *
 *   Copyright (C) 2002 Hacktarux                                          *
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

#include "api/callbacks.h"
#include "api/m64p_types.h"
#include "cp0_private.h"
#include "exception.h"
#include "main/main.h"
#include "main/device.h"
#include "memory/memory.h"
#include "r4300.h"
#include "r4300_core.h"
#include "recomp.h"
#include "recomph.h"
#include "tlb.h"

/* Replaces ExcCode, CE and BD with `cause`, keeping the interrupt lines.
 * While EXL is set the new exception is nested inside a handler and keeps
 * the first exception's BD, so callers that build a fresh exception must
 * call this before they set EXL. */
void set_exception_cause(uint32_t cause)
{
   uint32_t keep = CP0_CAUSE_IP_MASK;

   if (g_cp0_regs[CP0_STATUS_REG] & CP0_STATUS_EXL)
      keep |= CP0_CAUSE_BD;

   g_cp0_regs[CP0_CAUSE_REG] = (g_cp0_regs[CP0_CAUSE_REG] & keep) | cause;
}

/* Count at a load/store TLB exception covers the instructions before the
 * faulting access, as exception_general's update does for every other
 * exception. Every engine has PC one instruction past the access here (the
 * interpreters advance it before the access, the recompiler's slow paths
 * set it to the next instruction). Before, the interpreters also counted the
 * access and the Hacktarux recompiler counted nothing since its last branch.
 * new_dynarec keeps its own Count. */
static void update_count_before_faulting_access(void)
{
   const uint32_t pc = PC->addr - 4;
#ifdef NEW_DYNAREC
   if (r4300emu == CORE_DYNAREC)
      return;
#endif
   if ((int32_t)(pc - last_addr) > 0)
   {
      g_cp0_regs[CP0_COUNT_REG] += ((pc - last_addr) >> 2) * count_per_op;
      last_addr = pc;
   }
}

void TLB_refill_exception(uint32_t address, int w)
{
   int usual_handler = 0, i, exl;

   if (w != 2) update_count_before_faulting_access();
   set_exception_cause(w == 1 ? CP0_CAUSE_EXCCODE_TLBS : CP0_CAUSE_EXCCODE_TLBL);
   cp0_set_fault_address((uint64_t)(int64_t)(int32_t)address);
   /* A miss taken inside a handler (EXL already set) goes to the general
    * vector and leaves EPC and BD alone, so the handler's own ERET still
    * returns where the first exception was taken. */
   exl = (g_cp0_regs[CP0_STATUS_REG] & CP0_STATUS_EXL) != 0;
   if (exl)
   {
      generic_jump_to(UINT32_C(0x80000180));
   }
   else
   {
      if (r4300emu != CORE_PURE_INTERPRETER) 
      {
         if (w!=2)
            g_cp0_regs[CP0_EPC_REG] = PC->addr;
         else
            g_cp0_regs[CP0_EPC_REG] = address;
      }
      else g_cp0_regs[CP0_EPC_REG] = PC->addr;

      g_cp0_regs[CP0_CAUSE_REG] &= ~CP0_CAUSE_BD;
      g_cp0_regs[CP0_STATUS_REG] |= CP0_STATUS_EXL;

      if (address >= UINT32_C(0x80000000) && address < UINT32_C(0xc0000000))
         usual_handler = 1;
      for (i=0; i<32; i++)
      {
         if (/*tlb_e[i].v_even &&*/ address >= tlb_e[i].start_even &&
               address <= tlb_e[i].end_even)
            usual_handler = 1;
         if (/*tlb_e[i].v_odd &&*/ address >= tlb_e[i].start_odd &&
               address <= tlb_e[i].end_odd)
            usual_handler = 1;
      }
      if (usual_handler)
      {
         generic_jump_to(UINT32_C(0x80000180));
      }
      else
      {
         generic_jump_to(UINT32_C(0x80000000));
      }
   }
   if (!exl)
   {
      if(g_dev.r4300.delay_slot==1 || g_dev.r4300.delay_slot==3)
      {
         g_cp0_regs[CP0_CAUSE_REG] |= CP0_CAUSE_BD;
         g_cp0_regs[CP0_EPC_REG]-=4;
      }
      else
      {
         g_cp0_regs[CP0_CAUSE_REG] &= ~CP0_CAUSE_BD;
      }
      if(w != 2) g_cp0_regs[CP0_EPC_REG]-=4;
      g_cp0_regs_hi[CP0_EPC_REG] = cp0_upper_half_of(CP0_EPC_REG, g_cp0_regs[CP0_EPC_REG]);
   }

   last_addr = PC->addr;

   if (r4300emu == CORE_DYNAREC) 
   {
      dyna_jump();
      if (!dyna_interp) g_dev.r4300.delay_slot = 0;
   }

   if (r4300emu != CORE_DYNAREC || dyna_interp)
   {
      dyna_interp = 0;
      if (g_dev.r4300.delay_slot)
      {
         skip_jump = PC->addr;
         /* Due now: interrupt checks take an event once
          * (int)(Count - next_interrupt) >= 0, so 0 is not "now" while
          * Count is at or above 0x80000000. */
         next_interrupt = g_cp0_regs[CP0_COUNT_REG];
      }
   }
}

void exception_general(void)
{
   cp0_update_count();

   /* An exception taken inside a handler (EXL already set) keeps the
    * handler's EPC and BD, so its own ERET still returns where the first
    * exception was taken. */
   if (!(g_cp0_regs[CP0_STATUS_REG] & CP0_STATUS_EXL))
   {
      g_cp0_regs[CP0_EPC_REG] = PC->addr;

      if(g_dev.r4300.delay_slot==1 || g_dev.r4300.delay_slot==3)
      {
         g_cp0_regs[CP0_CAUSE_REG] |= CP0_CAUSE_BD;
         g_cp0_regs[CP0_EPC_REG]-=4;
      }
      else
      {
         g_cp0_regs[CP0_CAUSE_REG] &= ~CP0_CAUSE_BD;
      }
      g_cp0_regs_hi[CP0_EPC_REG] = cp0_upper_half_of(CP0_EPC_REG, g_cp0_regs[CP0_EPC_REG]);
   }
   g_cp0_regs[CP0_STATUS_REG] |= CP0_STATUS_EXL;

   generic_jump_to(UINT32_C(0x80000180));
   last_addr = PC->addr;
   if (r4300emu == CORE_DYNAREC)
   {
      dyna_jump();
      if (!dyna_interp) g_dev.r4300.delay_slot = 0;
   }
   if (r4300emu != CORE_DYNAREC || dyna_interp)
   {
      dyna_interp = 0;
      if (g_dev.r4300.delay_slot)
      {
         skip_jump = PC->addr;
         /* Due now: interrupt checks take an event once
          * (int)(Count - next_interrupt) >= 0, so 0 is not "now" while
          * Count is at or above 0x80000000. */
         next_interrupt = g_cp0_regs[CP0_COUNT_REG];
      }
   }
}

