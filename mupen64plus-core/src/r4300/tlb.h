/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - tlb.h                                                   *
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

#ifndef M64P_R4300_TLB_H
#define M64P_R4300_TLB_H

#include <stdint.h>
#include <string.h>

#include "cp0_private.h"
#include "r4300_core.h"

typedef struct _tlb
{
   short mask;
   unsigned int vpn2;
   char g;
   unsigned char asid;
   unsigned int pfn_even;
   char c_even;
   char d_even;
   char v_even;
   unsigned int pfn_odd;
   char c_odd;
   char d_odd;
   char v_odd;
   char r;
   //int check_parity_mask;
   
   unsigned int start_even;
   unsigned int end_even;
   unsigned int phys_even;
   unsigned int start_odd;
   unsigned int end_odd;
   unsigned int phys_odd;
} tlb;

extern tlb tlb_e[32];
extern uint32_t tlb_LUT_r[0x100000];
extern uint32_t tlb_LUT_w[0x100000];
/* Changes whenever an entry is put into or taken out of the lookup tables,
 * so that anything derived from the entries can tell it is out of date. */
extern uint32_t tlb_mapping_generation;

void poweron_tlb(void);

/* Rebuilds the lookup tables from entries loaded from a savestate. Unless
 * `entries_complete` (the state has a PRCP chunk, so it was written with VPN2
 * bits 39:32 and the region), first completes the entries as tlb.c says. */
void tlb_complete_loaded_entries(int entries_complete);

/* ASID/global matching always applies. The region and upper VPN2 bits
 * must be sign-extended when the current mode uses 32-bit addresses. */
int tlb_entry_visible(const tlb *entry, uint32_t asid);
/* Looks a full 64-bit address up in the entries themselves: an instruction's
 * data address is not cut to 32 bits before the MMU sees it, as the lookup
 * tables' index is. Sets *physical only for TLB_FOUND. */
enum tlb_result { TLB_NO_ENTRY, TLB_INVALID, TLB_CLEAN, TLB_FOUND };
enum tlb_result tlb_find(uint64_t vaddr, int store, uint64_t *physical);
void tlb_switch_asid(uint32_t new_entryhi_low);
void tlb_write_entry(unsigned int index, const tlb *entry);

extern unsigned int tlb_extended_entries;
void tlb_change_addressing(uint32_t status);

/* Update before any fetch in the new mode. Ordinary TLB entries are
 * visible in either width and need no work on a Status write. */
static inline int tlb_set_status(uint32_t status)
{
    if (tlb_extended_entries
        && cp0_addressing_is_64bit(g_cp0_regs[CP0_STATUS_REG]) != cp0_addressing_is_64bit(status))
    {
        tlb_change_addressing(status);
        return 1;
    }
    g_cp0_regs[CP0_STATUS_REG] = status;
    return 0;
}

void tlb_unmap(tlb *entry);
void tlb_map(tlb *entry);
/* Fixed cartridge mapping, or zero when normal TLB lookup applies. */
uint32_t tlb_rom_address(const struct r4300_core *r4300, uint32_t addresse);
uint32_t virtual_to_physical_address(struct r4300_core *r4300, uint32_t addresse, int w);

/* The physical address a load from `vaddr` read: kseg0/kseg1 directly,
 * mapped segments through the TLB lookup table. Only meaningful once the
 * load succeeded, so a mapped address has a valid entry. */
uint32_t physical_address_of_load(uint32_t vaddr);

#endif /* M64P_R4300_TLB_H */
