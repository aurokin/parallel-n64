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
   uint32_t keep = CP0_CAUSE_IP_MASK | CP0_CAUSE_WATCH_WAITS;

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
 * TLBL/TLBS/Mod/AdEL/AdES (or WATCH, for an access WatchLo names) and `vector` the offset from 0x80000000 used when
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
   if (exccode != CP0_CAUSE_EXCCODE_WATCH)   /* it leaves BadVAddr alone */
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

/* The exception of a mapped access that `result` (tlb_find) refused. The
 * refill handler of a mode with 64-bit addresses is the XTLB one. */
static void tlb_exception(uint64_t vaddr, int w, enum tlb_result result)
{
   if (result == TLB_CLEAN)
      access_exception(CP0_CAUSE_EXCCODE_MOD, vaddr, w, 0x180);
   else
      access_exception(w == 1 ? CP0_CAUSE_EXCCODE_TLBS : CP0_CAUSE_EXCCODE_TLBL, vaddr, w,
            result != TLB_NO_ENTRY ? 0x180 : cp0_addressing_is_64bit(g_cp0_regs[CP0_STATUS_REG]) ? 0x80 : 0);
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
   enum tlb_result found = TLB_NO_ENTRY;
   int i;

   if (address >= UINT32_C(0x80000000) && address < UINT32_C(0xc0000000))
      found = TLB_INVALID;
   else if (w != 2)
   {
      uint64_t physical;
      found = tlb_find((uint64_t)(int64_t)(int32_t)address, w, &physical);
      if (found == TLB_FOUND)
         found = TLB_INVALID;   /* the caller could not use the mapping */
   }
   else
      /* PC has 32 bits here, so a fetch goes by those bits. */
      for (i = 0; i < 32 && found == TLB_NO_ENTRY; i++)
         if (tlb_entry_visible(&tlb_e[i], asid) && address >= tlb_e[i].start_even && address <= tlb_e[i].end_odd)
            found = TLB_INVALID;
   tlb_exception((uint64_t)(int64_t)(int32_t)address, w, found);
}

void address_error_exception(uint64_t vaddr, int w)
{
   access_exception(w == 1 ? CP0_CAUSE_EXCCODE_ADES : CP0_CAUSE_EXCCODE_ADEL, vaddr, w, 0x180);
}

/* Whether a 64-bit address that is no sign-extended 32-bit one lies in a
 * segment the current mode may use: 40 bits in each mapped region, 32 in
 * xkphys, and in xkseg the part below the 32-bit segments (n64-systemtest
 * tlb64 "LW TLB Miss or Address Exception (64 bit addressing mode)"). */
static int wide_address_exists(uint64_t vaddr, uint32_t status)
{
   const uint64_t offset = vaddr & UINT64_C(0x3FFFFFFFFFFFFFFF);
   const int in_region = offset < (UINT64_C(1) << 40);
   const int kernel = (status & (CP0_STATUS_EXL | CP0_STATUS_ERL)) || (status & CP0_STATUS_MODE_MASK) == CP0_STATUS_MODE_K;

   switch (vaddr >> 62)
   {
      case 0:  return in_region;
      case 1:  return in_region && (kernel || (status & CP0_STATUS_MODE_MASK) == CP0_STATUS_MODE_S);
      case 2:  return kernel && !(vaddr & UINT64_C(0x07FFFFFF00000000));
      default: return kernel && offset < UINT64_C(0xFF80000000);
   }
}

/* Whether WatchLo stops the access. Inside a handler the access goes on and
 * the exception waits (take_waiting_watch_exception). WatchLo holds a physical
 * address without its low three bits (VR4300 User's Manual, "Watch
 * Exception"; Accu64 tests 3 to 9 ran on a console). */
static int watch_refuses(uint64_t vaddr, uint64_t physical, int store)
{
   const uint32_t watch = g_cp0_regs[CP0_WATCHLO_REG];

   if (!(watch & (store ? CP0_WATCHLO_W : CP0_WATCHLO_R)) || (physical ^ watch) >> 3)
      return 0;
   if (g_cp0_regs[CP0_STATUS_REG] & (CP0_STATUS_EXL | CP0_STATUS_ERL))
   {
      g_cp0_regs[CP0_CAUSE_REG] |= CP0_CAUSE_WATCH_WAITS;
      return 0;
   }
   access_exception(CP0_CAUSE_EXCCODE_WATCH, vaddr, store, 0x180);
   return 1;
}

void take_waiting_watch_exception(void)
{
   if (!(g_cp0_regs[CP0_CAUSE_REG] & CP0_CAUSE_WATCH_WAITS)
         || (g_cp0_regs[CP0_STATUS_REG] & (CP0_STATUS_EXL | CP0_STATUS_ERL)))
      return;
   g_cp0_regs[CP0_CAUSE_REG] &= ~CP0_CAUSE_WATCH_WAITS;
   set_exception_cause(CP0_CAUSE_EXCCODE_WATCH);
   exception_general();
}

uint32_t resolve_data_address(uint64_t vaddr, uint32_t align_mask, int store)
{
   const uint32_t status = g_cp0_regs[CP0_STATUS_REG];
   uint64_t physical = (uint32_t)vaddr;

   if (data_address_is_plain(vaddr, align_mask))   /* here only because WatchLo is set */
   {
      if ((vaddr & UINT32_C(0xC0000000)) == UINT32_C(0x80000000))
         physical &= UINT32_C(0x1FFFFFFF);
      else
      {
         const enum tlb_result result = tlb_find(vaddr, store, &physical);
         if (result != TLB_FOUND)
         {
            tlb_exception(vaddr, store, result);
            return 0;
         }
      }
      if (watch_refuses(vaddr, physical, store))
         return 0;
      return vaddr ? (uint32_t)vaddr : (uint32_t)physical | UINT32_C(0x80000000);
   }

   if (!cp0_addressing_is_64bit(status) && !(vaddr & UINT32_C(0x80000000)))
   {
      /* A wide address whose low half lies in the mapped lower 2 GiB. Kernel
       * and supervisor mode look all of it up; user mode looks up the low half
       * and keeps some of the upper bits only in BadVAddr (Accu64 2244 and
       * 2245, on a console). */
      const int user = !(status & (CP0_STATUS_EXL | CP0_STATUS_ERL))
         && (status & CP0_STATUS_MODE_MASK) != CP0_STATUS_MODE_K && (status & CP0_STATUS_MODE_MASK) != CP0_STATUS_MODE_S;
      const uint64_t looked_up = user ? (uint32_t)vaddr : vaddr;
      const enum tlb_result result = (vaddr & align_mask) ? TLB_NO_ENTRY : tlb_find(looked_up, store, &physical);
      if (result != TLB_FOUND)
      {
         if (vaddr & align_mask)
            address_error_exception(looked_up, store);
         else
            tlb_exception(looked_up, store, result);
         if (user)
            g_cp0_regs_hi[CP0_BADVADDR_REG] = (uint32_t)(vaddr >> 32) & UINT32_C(0x3FFFFF00);
         return 0;
      }
   }
   else if ((vaddr & align_mask) || !cp0_addressing_is_64bit(status) || !wide_address_exists(vaddr, status))
   {
      address_error_exception(vaddr, store);
      return 0;
   }
   else if ((vaddr >> 62) != 2)
   {
      const enum tlb_result result = tlb_find(vaddr, store, &physical);
      if (result != TLB_FOUND)
      {
         tlb_exception(vaddr, store, result);
         return 0;
      }
   }
   if (watch_refuses(vaddr, physical, store))
      return 0;
   /* The access goes on through the unmapped segments. Physical addresses
    * they cannot name have no device: an address in the RCP's unmapped
    * registers stands for them, as in virtual_to_physical_address. The
    * uncached segment is named only for xkphys, whose attribute is in the
    * address; nothing but the cost model tells the two apart. */
   if (physical >= UINT32_C(0x20000000))
      return UINT32_C(0xa4900000) | ((uint32_t)vaddr & UINT32_C(0xFFF));
   return (uint32_t)physical | ((vaddr >> 59) == (UINT64_C(0x90) >> 3) ? UINT32_C(0xa0000000) : UINT32_C(0x80000000));
}

void exception_in_moved_slot(uint32_t branch, uint32_t slot, uint32_t status_before)
{
   if ((status_before & CP0_STATUS_EXL) || !(g_cp0_regs[CP0_STATUS_REG] & CP0_STATUS_EXL) || !(g_cp0_regs[CP0_CAUSE_REG] & CP0_CAUSE_BD)
         || g_cp0_regs[CP0_EPC_REG] != slot - 4)
      return;
   g_cp0_regs[CP0_EPC_REG] = branch;
   g_cp0_regs_hi[CP0_EPC_REG] = cp0_upper_half_of(CP0_EPC_REG, branch);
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

