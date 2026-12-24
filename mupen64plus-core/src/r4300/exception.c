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

#include <string.h>

#include "api/callbacks.h"
#include "api/m64p_types.h"
#include "cp0_private.h"
#include "cp1_private.h"
#include "cpu_time_model.h"
#include "exception.h"
#include "idle_yield.h"
#include "main/main.h"
#include "main/device.h"
#include "memory/memory.h"
#include "r4300.h"
#include "r4300_core.h"
#include "recomp.h"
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

struct guest_fault_stats guest_faults;

void guest_faults_init(void)
{
   memset(&guest_faults, 0, sizeof(guest_faults));
}

/* Called with Cause already set, for the exceptions that can be faults. */
static void count_guest_fault(uint32_t pc)
{
   const uint64_t before = guest_faults.fpu + guest_faults.address_error + guest_faults.reserved_instruction;
   unsigned i;

   switch (g_cp0_regs[CP0_CAUSE_REG] & CP0_CAUSE_EXCCODE_MASK)
   {
      case CP0_CAUSE_EXCCODE_FPE:
      {
         const uint32_t taken = (FCR31 >> 12) & (((FCR31 >> 7) & 0x1F) | 0x20);
         guest_faults.fpu++;
         for (i = 0; i < 6; i++)
            guest_faults.fpu_cause[i] += (taken >> i) & 1;
         break;
      }
      case CP0_CAUSE_EXCCODE_ADEL:
      case CP0_CAUSE_EXCCODE_ADES:
         guest_faults.address_error++;
         break;
      case CP0_CAUSE_EXCCODE_RI:
         guest_faults.reserved_instruction++;
         break;
      default:
         return;
   }
   if (!before)
   {
      guest_faults.first_pc    = pc;
      guest_faults.first_fcr31 = FCR31;
   }
}

/* Count at a load/store TLB exception covers the instructions before the
 * faulting access, as exception_general's update does for every other
 * exception. PC is one instruction past the access here (the interpreters
 * advance it before the access). new_dynarec keeps its own Count. */
static void update_count_before_faulting_access(void)
{
   const uint32_t pc = PC->addr - 4;
#ifdef NEW_DYNAREC
   if (r4300emu == CORE_DYNAREC)
      return;
#endif
   /* Under the cost model the cycles charged so far are Count's, whatever
    * PC says: the faulting instruction's own cycle with them, which the
    * pipeline spent before it found the fault. */
   if (cpu_time_driving)
   {
      cpu_time_fold();
      return;
   }
   if ((int32_t)(pc - last_addr) > 0)
   {
      g_cp0_regs[CP0_COUNT_REG] += ((pc - last_addr) >> 2) * count_per_op;
      last_addr = pc;
   }
}

/* For an instruction that PC's distance does not count and that can repeat
 * with none in between: Count must move, or no event comes due and no frame
 * ends. The cost model has charged it already. */
void charge_one_instruction(void)
{
   if (cpu_time_driving)
      cpu_time_fold();
   else
      g_cp0_regs[CP0_COUNT_REG] += count_per_op;
}

/* Ends the entry of an exception that was raised while a handler ran (EXL
 * already set). A handler that faults comes back to its own vector, and if it
 * never reaches a branch no engine would look at the event queue again: no
 * frame would end and the frontend would wait for ever. When the vector's
 * first instruction is the one that faults, Count would not move either. So
 * the faulting instruction is charged here (the cost model charges the
 * exception itself) and an event that is due is taken. Other exceptions need
 * none of this: their handler either leaves through ERET, which checks, or
 * faults. An interrupt is not a fault, and gen_interrupt delivers it, so
 * interrupt_exception does not come here. */
static void finish_exception_in_handler(void)
{
#ifdef NEW_DYNAREC
   if (r4300emu == CORE_DYNAREC)
      return;
#endif
   charge_one_instruction();

   if (g_dev.r4300.delay_slot)
   {
      /* The branch's own check comes next and jumps to the vector. */
      next_interrupt = g_cp0_regs[CP0_COUNT_REG];
      take_event_after_skip_jump = 1;
   }
   else if ((int)(g_cp0_regs[CP0_COUNT_REG] - next_interrupt) >= 0)
      gen_interrupt();
}

/* Takes an exception for an access to `vaddr` that the MMU refused: a data
 * load (w 0), a data store (w 1) or an instruction fetch (w 2). `exccode` is
 * TLBL/TLBS/Mod/AdEL/AdES and `vector` the offset from 0x80000000 used when
 * no exception is being handled already (0 for a TLB refill, 0x180 for the
 * rest). The data cases have PC one instruction past the access (every
 * engine advances it before the access); a fetch has PC (pure interpreter) or
 * `vaddr` at the instruction that could not be fetched. */
static void access_exception(uint32_t exccode, uint64_t vaddr, int w, uint32_t vector)
{
   int exl;

   idle_yield_disturbed = 1;
   if (w != 2) update_count_before_faulting_access();
   set_exception_cause(exccode);
   count_guest_fault(w == 2 ? (uint32_t)vaddr : PC->addr - 4);
   if (cpu_time_active) cpu_time_exception();
   cp0_set_fault_address(vaddr);
   /* An exception taken inside a handler (EXL already set) goes to the
    * general vector and leaves EPC and BD alone, so the handler's own ERET
    * still returns where the first exception was taken. */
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
            g_cp0_regs[CP0_EPC_REG] = (uint32_t)vaddr;
      }
      else g_cp0_regs[CP0_EPC_REG] = PC->addr;

      g_cp0_regs[CP0_CAUSE_REG] &= ~CP0_CAUSE_BD;
      tlb_set_status(g_cp0_regs[CP0_STATUS_REG] | CP0_STATUS_EXL);

      generic_jump_to(UINT32_C(0x80000000) + vector);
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
      g_dev.r4300.delay_slot = 0;
   else if (g_dev.r4300.delay_slot)
   {
      skip_jump = PC->addr;
      /* Due now: interrupt checks take an event once
       * (int)(Count - next_interrupt) >= 0, so 0 is not "now" while
       * Count is at or above 0x80000000. */
      next_interrupt = g_cp0_regs[CP0_COUNT_REG];
   }
   if (exl)
      finish_exception_in_handler();
}

/* A mapped access the lookup tables refused: an entry that matches the
 * address and ASID (or is global) but whose page is invalid gives TLBL/TLBS
 * through the general vector, a store to a valid page that is not dirty
 * gives Mod, and no matching entry gives a refill through vector 0 (ares
 * cpu/tlb.cpp load/store; n64-systemtest tlb/exceptions.rs "Store inside 4k
 * page which isn't dirty, expect Mod", "... TLBS wins over Mod"). kseg0 and
 * kseg1 addresses reach here only for an unmapped access new_dynarec
 * forwards, and keep the general vector. */
void TLB_refill_exception(uint32_t address, int w)
{
   const uint32_t asid = g_cp0_regs[CP0_ENTRYHI_REG] & UINT32_C(0xFF);
   uint32_t exccode = w == 1 ? CP0_CAUSE_EXCCODE_TLBS : CP0_CAUSE_EXCCODE_TLBL;
   uint32_t vector = 0;
   int i;

   /* Distinct 64-bit entries can share a truncated page. If the LUT chose
    * a readable, clean alias, classify the miss from that mapping. */
   if (w == 1 && tlb_LUT_r[address >> 12] && !tlb_LUT_w[address >> 12])
   {
      access_exception(CP0_CAUSE_EXCCODE_MOD, (uint64_t)(int64_t)(int32_t)address, w, 0x180);
      return;
   }

   if (address >= UINT32_C(0x80000000) && address < UINT32_C(0xc0000000))
      vector = 0x180;
   for (i = 0; i < 32; i++)
   {
      const tlb *e = &tlb_e[i];
      int valid, dirty;
      if (!tlb_entry_visible(e, asid))
         continue;
      if (address >= e->start_even && address <= e->end_even)
         valid = e->v_even, dirty = e->d_even;
      else if (address >= e->start_odd && address <= e->end_odd)
         valid = e->v_odd, dirty = e->d_odd;
      else
         continue;
      vector = 0x180;
      if (valid && w == 1 && !dirty)
         exccode = CP0_CAUSE_EXCCODE_MOD;
      break;
   }
   access_exception(exccode, (uint64_t)(int64_t)(int32_t)address, w, vector);
}

void address_error_exception(uint64_t vaddr, int w)
{
   access_exception(w == 1 ? CP0_CAUSE_EXCCODE_ADES : CP0_CAUSE_EXCCODE_ADEL, vaddr, w, 0x180);
}

int raise_data_address_error(uint64_t vaddr, uint32_t align_mask, int store)
{
   if (!(vaddr & align_mask) && cp0_addressing_is_64bit(g_cp0_regs[CP0_STATUS_REG]))
      return 0;
   address_error_exception(vaddr, store);
   return 1;
}

/* Returns whether a handler was already running. */
static int enter_general_exception(void)
{
   const int exl = (g_cp0_regs[CP0_STATUS_REG] & CP0_STATUS_EXL) != 0;

   idle_yield_disturbed = 1;
   count_guest_fault(PC->addr);
   cp0_update_count();
   if (cpu_time_active) cpu_time_exception();

   /* An exception taken inside a handler (EXL already set) keeps the
    * handler's EPC and BD, so its own ERET still returns where the first
    * exception was taken. */
   if (!exl)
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
   tlb_set_status(g_cp0_regs[CP0_STATUS_REG] | CP0_STATUS_EXL);

   generic_jump_to(UINT32_C(0x80000180));
   last_addr = PC->addr;
   if (r4300emu == CORE_DYNAREC)
      g_dev.r4300.delay_slot = 0;
   else if (g_dev.r4300.delay_slot)
   {
      skip_jump = PC->addr;
      /* Due now: interrupt checks take an event once
       * (int)(Count - next_interrupt) >= 0, so 0 is not "now" while
       * Count is at or above 0x80000000. */
      next_interrupt = g_cp0_regs[CP0_COUNT_REG];
   }
   return exl;
}

void exception_general(void)
{
   if (enter_general_exception())
      finish_exception_in_handler();
}

void interrupt_exception(void)
{
   enter_general_exception();
}

