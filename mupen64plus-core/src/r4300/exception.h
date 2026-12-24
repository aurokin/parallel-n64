/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - exception.h                                             *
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

#ifndef M64P_R4300_EXCEPTION_H
#define M64P_R4300_EXCEPTION_H

#include <stdint.h>

/* Records a synchronous exception's code (and CE bits) in Cause. The
 * interrupt-pending bits are kept: IP2-IP7 follow the interrupt lines, IP7
 * latching the Compare timer until Compare is written, and IP0-IP1 are set by
 * software. An exception taken while an interrupt is pending but not yet
 * serviced (EXL set or IE clear) must leave it pending. BD is cleared; the
 * exception entry sets it. */
void set_exception_cause(uint32_t cause);
void TLB_refill_exception(uint32_t addresse, int w);
void exception_general(void);
void charge_one_instruction(void);
/* The same entry for an interrupt, which gen_interrupt delivers: nothing
 * faulted, so nothing is charged and no event is taken from inside it. */
void interrupt_exception(void);

/* Faults delivered to the guest in this session (cleared at r4300_init, never
 * saved, read by nothing that emulates). libultra answers
 * one by stopping the thread that caused it, so a retail game is not expected
 * to take any on a console, and a count here names a title that may have lost
 * a thread while its picture still moves. FPU causes are counted when enabled (unimplemented operation
 * always is), in FCR31's order from bit 12: inexact, underflow, overflow,
 * divide by zero, invalid, unimplemented. `first_*` describe the first fault
 * of any kind. */
struct guest_fault_stats
{
   uint64_t fpu;
   uint64_t fpu_cause[6];
   uint64_t address_error;
   uint64_t reserved_instruction;
   uint32_t first_pc;
   uint32_t first_fcr31;
};
extern struct guest_fault_stats guest_faults;
void guest_faults_init(void);

/* Address error for a load (w 0, AdEL), store (w 1, AdES) or instruction
 * fetch (w 2, AdEL) of `vaddr`; entered like a TLB exception (see
 * access_exception in exception.c). */
void address_error_exception(uint64_t vaddr, int w);

/* Whether a data access to `vaddr` (the 64-bit base plus offset) of
 * align_mask + 1 bytes is what nearly every one is: aligned, at a
 * sign-extended 32-bit address, which the 32-bit handlers serve in every
 * mode. The unaligned partial loads and stores (LWL, SDR...) pass
 * align_mask 0. */
static inline int data_address_is_plain(uint64_t vaddr, uint32_t align_mask)
{
   return !(vaddr & align_mask) && (uint64_t)(int64_t)(int32_t)vaddr == vaddr;
}

/* Any other access, and every access while WatchLo is set: a 32-bit address that reaches the same memory, or 0 after
 * raising the exception it causes. */
uint32_t resolve_data_address(uint64_t vaddr, uint32_t align_mask, int store);

/* After an exception in the delay slot of a branch that itself stood in a
 * taken branch's slot: the slot is not behind the branch, so EPC, taken from
 * the slot's address, moves to the branch. Under EXL (in `status_before`, the
 * Status before the slot) the exception left EPC alone. */
void exception_in_moved_slot(uint32_t branch, uint32_t slot, uint32_t status_before);

/* Takes the watch exception of an access made while EXL or ERL was set, now
 * that both are clear and PC is at the next instruction. The caller still has
 * to look for a due event: a handler that makes such an access each time it
 * runs, and has no branch, reaches no other check, and no frame would end. */
void take_waiting_watch_exception(void);

#endif /* M64P_R4300_EXCEPTION_H */

