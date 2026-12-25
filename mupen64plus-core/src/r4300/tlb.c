/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - tlb.c                                                   *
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

#include "tlb.h"

#include "api/m64p_types.h"
#include "cached_interp.h"
#include "cp0_private.h"
#include "exception.h"
#include "main/device.h"
#include "main/main.h"
#include "main/rom.h"
#include "memory/memory.h"
#include "r4300.h"
#include "r4300_core.h"
#include "recomp.h"
#include "ri/rdram_guard.h"

#define XXH_INLINE_ALL
#include "../../../mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/xxhash.h"

tlb tlb_e[32];
unsigned int tlb_extended_entries;

static int tlb_entry_is_extended(const tlb *entry)
{
    /* VA bit 31 (VPN2 bit 18) determines the sign extension. */
    const int upper = (entry->vpn2 >> 18) & 1;
    return (entry->vpn2 >> 19) != (upper ? UINT32_C(0xFF) : 0)
        || (entry->r & 3) != (upper ? 3 : 0);
}

uint32_t tlb_LUT_r[0x100000];
uint32_t tlb_LUT_w[0x100000];
uint32_t tlb_mapping_generation;

void poweron_tlb(void)
{
   int i;
   tlb_extended_entries = 0;
   /* All-zero entries would match page 0 with ASID 0, and an access there
    * would take the invalid exception. krom's console pictures show the refill
    * for the one address its TLB ROMs use, after the boot code. That the other
    * addresses match nothing either is a guess. These hold the page libultra's
    * osUnmapTLBAll writes, the start of KSEG0, which no access translates. */
   memset(tlb_e, 0, 32 * sizeof(tlb_e[0]));
   for (i = 0; i < 32; i++)
   {
      tlb_e[i].vpn2 = UINT32_C(0x7FC0000);
      tlb_e[i].r = 3;
      tlb_e[i].start_even = UINT32_C(0x80000000);
      tlb_e[i].end_even = UINT32_C(0x80000FFF);
      tlb_e[i].start_odd = UINT32_C(0x80001000);
      tlb_e[i].end_odd = UINT32_C(0x80001FFF);
   }
   memset(tlb_LUT_r, 0, 0x100000 * sizeof(tlb_LUT_r[0]));		
   memset(tlb_LUT_w, 0, 0x100000 * sizeof(tlb_LUT_w[0]));
}

/* Savestates written before TLB entries kept VPN2 39:32 and the region hold
 * only VPN2 31:13 there, with the region 0. A 32-bit program writes EntryHi
 * from sign-extended registers, so its entries for 0x80000000 and up have
 * VPN2 39:32 all ones and region 3: restore that, or TLBP would no longer
 * find them. An entry already holding upper bits is left alone. States with a
 * PRCP chunk were written with the whole fields and are taken as they are (an
 * entry for 0x00000000_80000000 is then not mistaken for 0xFFFFFFFF_80000000). */
void tlb_complete_loaded_entries(int entries_complete)
{
    int i;
    for (i = 0; i < 32 && !entries_complete; i++)
        if (tlb_e[i].r == 0 && (tlb_e[i].vpn2 >> 18) == 1)
        {
            tlb_e[i].vpn2 |= UINT32_C(0xFF) << 19;
            tlb_e[i].r = 3;
        }
    /* Rebuild using the restored Status and ASID before the load sets PC. */
    tlb_extended_entries = 0;
    memset(tlb_LUT_r, 0, sizeof(tlb_LUT_r));
    memset(tlb_LUT_w, 0, sizeof(tlb_LUT_w));
    for (i = 0; i < 32; i++)
    {
        tlb_extended_entries += tlb_entry_is_extended(&tlb_e[i]);
        tlb_map(&tlb_e[i]);
    }
}

int tlb_entry_visible(const tlb *entry, uint32_t asid)
{
    if (!entry->g && entry->asid != (asid & 0xFF))
        return 0;
    /* Only low address bits reach the MMU. In 64-bit addressing mode
     * they cannot rule out a mapping with a different region or VPN2 high. */
    return !tlb_entry_is_extended(entry)
        || cp0_addressing_is_64bit(g_cp0_regs[CP0_STATUS_REG]);
}

static uint32_t current_asid(void)
{
    return g_cp0_regs[CP0_ENTRYHI_REG] & 0xFF;
}

enum tlb_result tlb_find(uint64_t vaddr, int store, uint64_t *physical)
{
    const uint32_t vpn2 = (uint32_t)(vaddr >> 13) & UINT32_C(0x7FFFFFF);
    int i;
    for (i = 0; i < 32; i++)
    {
        const tlb *e = &tlb_e[i];
        const uint32_t mask = (uint16_t)e->mask;
        const uint32_t offset_mask = (mask << 12) | UINT32_C(0xFFF);
        const int odd = ((uint32_t)vaddr & (offset_mask + 1)) != 0;
        if ((!e->g && e->asid != current_asid()) || ((e->vpn2 ^ vpn2) & ~mask)
                || (uint32_t)(e->r & 3) != (uint32_t)(vaddr >> 62))
            continue;
        if (!(odd ? e->v_odd : e->v_even))
            return TLB_INVALID;
        if (store && !(odd ? e->d_odd : e->d_even))
            return TLB_CLEAN;
        *physical = (((uint64_t)(odd ? e->pfn_odd : e->pfn_even) << 12) & ~(uint64_t)offset_mask)
            | ((uint32_t)vaddr & offset_mask);
        return TLB_FOUND;
    }
    return TLB_NO_ENTRY;
}

/* The lookup tables hold the entries visible to the current ASID: tlb_map and
 * tlb_unmap act only on those, and a change of EntryHi's ASID moves the
 * non-global entries in and out (MTC0, mips_instructions.def).
 * The mapping loops count pages, not bytes: an entry ending at 0xFFFFFFFF
 * made a byte counter wrap to 0 and loop forever. */
void tlb_unmap(tlb *entry)
{
    unsigned int i;

    ++tlb_mapping_generation;
    if (!tlb_entry_visible(entry, current_asid()))
        return;

    if (entry->v_even)
    {
        for (i=entry->start_even>>12; i<=entry->end_even>>12; i++)
            tlb_LUT_r[i] = 0;
        if (entry->d_even)
            for (i=entry->start_even>>12; i<=entry->end_even>>12; i++)
                tlb_LUT_w[i] = 0;
    }

    if (entry->v_odd)
    {
        for (i=entry->start_odd>>12; i<=entry->end_odd>>12; i++)
            tlb_LUT_r[i] = 0;
        if (entry->d_odd)
            for (i=entry->start_odd>>12; i<=entry->end_odd>>12; i++)
                tlb_LUT_w[i] = 0;
    }
}

/* The table entry for a physical page: its kseg0 address, never another
 * mapped one. An entry from a damaged savestate can span all of memory, and a
 * page that led to itself would be translated for ever. */
static uint32_t mapped_page(uint32_t physical)
{
    return UINT32_C(0x80000000) | (physical & UINT32_C(0x1FFFF000)) | 0xFFF;
}

void tlb_map(tlb *entry)
{
    unsigned int i;

    ++tlb_mapping_generation;
    if (!tlb_entry_visible(entry, current_asid()))
        return;

    if (entry->v_even)
    {
        if (entry->start_even < entry->end_even &&
            !(entry->start_even >= 0x80000000 && entry->end_even < 0xC0000000) &&
            entry->phys_even < 0x20000000)
        {
            for (i = entry->start_even >> 12; i <= entry->end_even >> 12; i++)
            {
                tlb_LUT_r[i] = mapped_page(entry->phys_even + ((i << 12) - entry->start_even));
                tlb_LUT_w[i] = entry->d_even ? tlb_LUT_r[i] : 0;
            }
        }
    }

    if (entry->v_odd)
    {
        if (entry->start_odd < entry->end_odd &&
            !(entry->start_odd >= 0x80000000 && entry->end_odd < 0xC0000000) &&
            entry->phys_odd < 0x20000000)
        {
            for (i = entry->start_odd >> 12; i <= entry->end_odd >> 12; i++)
            {
                tlb_LUT_r[i] = mapped_page(entry->phys_odd + ((i << 12) - entry->start_odd));
                tlb_LUT_w[i] = entry->d_odd ? tlb_LUT_r[i] : 0;
            }
        }
    }
}

/* Compiled code for the virtual pages of a mapping about to disappear is
 * invalidated, keeping a hash of each page's bytes so that a mapping showing
 * the same bytes there again revalidates it (tlb_pages_mapped). Only entries
 * the lookup tables hold (visible to the current ASID) have pages to drop. */
static void tlb_pages_unmapping(unsigned int idx)
{
   const tlb *e = &tlb_e[idx];
   unsigned int half, i;
   if (r4300emu == CORE_PURE_INTERPRETER || !tlb_entry_visible(e, g_cp0_regs[CP0_ENTRYHI_REG]))
      return;
   for (half = 0; half < 2; half++)
   {
      if (!(half ? e->v_odd : e->v_even))
         continue;
      for (i = (half ? e->start_odd : e->start_even) >> 12; i <= (half ? e->end_odd : e->end_even) >> 12; i++)
      {
         if (!tlb_LUT_r[i])
            continue;
         if(!invalid_code[i] &&(invalid_code[tlb_LUT_r[i]>>12] ||
            invalid_code[(tlb_LUT_r[i]>>12)+0x20000]))
            invalid_code[i] = 1;
         if (!invalid_code[i])
         {
            blocks[i]->code_frame = tlb_LUT_r[i];
            rdram_guard_before_dma_read(tlb_LUT_r[i] & 0x7FF000, 0x1000);
            blocks[i]->code_hash = XXH3_64bits((const void*)&g_dev.ri.rdram.dram[(tlb_LUT_r[i]&0x7FF000)/4], 0x1000);
            invalid_code[i] = 1;
         }
         else if (blocks[i])
         {
            blocks[i]->code_hash = 0;
         }
      }
   }
}

static void tlb_pages_mapped(unsigned int idx)
{
   const tlb *e = &tlb_e[idx];
   unsigned int half, i;
   if (r4300emu == CORE_PURE_INTERPRETER || !tlb_entry_visible(e, g_cp0_regs[CP0_ENTRYHI_REG]))
      return;
   for (half = 0; half < 2; half++)
   {
      if (!(half ? e->v_odd : e->v_even))
         continue;
      for (i = (half ? e->start_odd : e->start_even) >> 12; i <= (half ? e->end_odd : e->end_even) >> 12; i++)
      {
         if(tlb_LUT_r[i] && blocks[i] && blocks[i]->code_hash && blocks[i]->code_frame == tlb_LUT_r[i])
         {
            rdram_guard_before_dma_read(tlb_LUT_r[i] & 0x7FF000, 0x1000);
            if(blocks[i]->code_hash == XXH3_64bits((const void*)&g_dev.ri.rdram.dram[(tlb_LUT_r[i]&0x7FF000)/4],0x1000))
               invalid_code[i] = 0;
         }
      }
   }
}

/* Maps an entry. Pages that another entry still maps change their frame here
 * without being unmapped first, so the cached interpreter's code for them is
 * dropped as in tlb_pages_unmapping. Two entries that match one address are
 * undefined on the console; the engines agree that the last one mapped wins. */
static void tlb_map_over(unsigned int idx)
{
   if (r4300emu == CORE_INTERPRETER)
      tlb_pages_unmapping(idx);
   tlb_map(&tlb_e[idx]);
}

/* Truncation can alias two otherwise distinct entries. Rebuild in slot
 * order whenever extended entries are installed, so removing an alias
 * restores the underlying mapping and the same entries rebuild on load. */
static void tlb_remove_mappings(int nonglobal_only)
{
    unsigned int i;
    for (i = 0; i < 32; i++)
        if (!nonglobal_only || !tlb_e[i].g)
            tlb_pages_unmapping(i);
    for (i = 0; i < 32; i++)
        if (!nonglobal_only || !tlb_e[i].g)
            tlb_unmap(&tlb_e[i]);
}

static void tlb_install_mappings(int nonglobal_only)
{
    unsigned int i;
    for (i = 0; i < 32; i++)
        if (!nonglobal_only || !tlb_e[i].g)
            tlb_map_over(i);
    for (i = 0; i < 32; i++)
        if (!nonglobal_only || !tlb_e[i].g)
            tlb_pages_mapped(i);
}

void tlb_switch_asid(uint32_t new_entryhi_low)
{
    const int nonglobal_only = !tlb_extended_entries;
    tlb_remove_mappings(nonglobal_only);
    g_cp0_regs[CP0_ENTRYHI_REG] = new_entryhi_low;
    tlb_install_mappings(nonglobal_only);
}

void tlb_write_entry(unsigned int index, const tlb *entry)
{
    const int extended = tlb_entry_is_extended(entry);
    if (tlb_extended_entries || extended)
    {
        tlb_remove_mappings(0);
        tlb_extended_entries += extended - tlb_entry_is_extended(&tlb_e[index]);
        tlb_e[index] = *entry;
        tlb_install_mappings(0);
        return;
    }
    tlb_pages_unmapping(index);
    tlb_unmap(&tlb_e[index]);
    tlb_e[index] = *entry;
    tlb_map_over(index);
    tlb_pages_mapped(index);
}

void tlb_change_addressing(uint32_t status)
{
    tlb_remove_mappings(0);
    g_cp0_regs[CP0_STATUS_REG] = status;
    tlb_install_mappings(0);
}

uint32_t physical_address_of_load(uint32_t vaddr)
{
    if ((vaddr & UINT32_C(0xC0000000)) == UINT32_C(0x80000000))
        return vaddr & UINT32_C(0x1FFFFFFF);
    return (tlb_LUT_r[vaddr >> 12] & UINT32_C(0x1FFFF000)) | (vaddr & UINT32_C(0xFFF));
}

/* Load and store opcodes (all I-type: base in bits 25:21, offset 15:0). */
static int is_load_store(uint32_t op)
{
    return op == 0x1a || op == 0x1b || (op >= 0x20 && op <= 0x2e) || op == 0x30 || op == 0x31
        || op == 0x34 || op == 0x35 || op == 0x37 || op == 0x38 || op == 0x39 || op == 0x3c
        || op == 0x3d || op == 0x3f;
}

/* In 64-bit kernel mode (Status.KX) an address whose bits 63:62 are 10 is in
 * xkphys: unmapped, bits 61:59 the cache attribute (2 = uncached), bits 31:0
 * the physical address when bits 58:32 are zero. This core forms data
 * addresses from the low 32 bits of the base register, so such an access
 * arrives here as a kuseg address the TLB does not map. Every engine has
 * already stepped PC past the access (exceptions take EPC from PC - 4), so
 * the full address can be rebuilt from that instruction. A sign-extended
 * 32-bit base, which is what all 32-bit code uses, never has bits 63:62 = 10.
 * Returns the matching kseg1/kseg0 alias, or 0 when the access is not an
 * xkphys one this core can serve (physical addresses from 0x20000000 up). */
static uint32_t xkphys_alias(uint32_t addresse)
{
    uint32_t word, op, high;
    uint64_t ea;

    if (!(g_cp0_regs[CP0_STATUS_REG] & CP0_STATUS_KX) || addresse >= UINT32_C(0x20000000) || PC == NULL)
        return 0;
    word = *fast_mem_access(PC->addr - 4);
    op = word >> 26;
    if (!is_load_store(op))
        return 0;
    ea = (uint64_t)r4300_regs()[(word >> 21) & 31] + (uint64_t)(int64_t)(int16_t)(word & 0xffff);
    high = (uint32_t)(ea >> 32);
    if ((high >> 30) != 2 || (high & UINT32_C(0x07ffffff)) != 0
            || (((uint32_t)ea ^ addresse) & ~UINT32_C(0xfff)) != 0)
        return 0;
    return (((high >> 27) & 7) == 2 ? UINT32_C(0xa0000000) : UINT32_C(0x80000000)) | addresse;
}

/* The lookup tables can only name physical addresses below 0x20000000, so
 * tlb_map leaves the pages of an entry that maps higher out of them. Such a
 * mapping is still valid and must not fault: no device answers there, and a
 * write is ignored. libultra depends on it, because osInitialize maps the
 * development board's debugger port (physical 0x80000000) at 0xC0000000 and
 * osSyncPrintf stores to it, on retail consoles too.
 * Returns an address inside the RCP's unmapped registers, where a write does
 * nothing and a read gives 0 (a read at or above 0x80000000 would hang the
 * console), or 0 when no valid entry covers the access. */
static uint32_t unanswered_address(uint32_t addresse, int store)
{
    int i;
    for (i = 0; i < 32; i++)
    {
        const tlb *e = &tlb_e[i];
        uint32_t phys;
        if (!tlb_entry_visible(e, current_asid()))
            continue;
        if (addresse >= e->start_even && addresse <= e->end_even)
        {
            if (!e->v_even || (store && !e->d_even))
                return 0;
            phys = e->phys_even + (addresse - e->start_even);
        }
        else if (addresse >= e->start_odd && addresse <= e->end_odd)
        {
            if (!e->v_odd || (store && !e->d_odd))
                return 0;
            phys = e->phys_odd + (addresse - e->start_odd);
        }
        else
            continue;
        return phys >= UINT32_C(0x20000000) ? UINT32_C(0xa4900000) | (addresse & UINT32_C(0xFFF)) : 0;
    }
    return 0;
}

uint32_t tlb_rom_address(const struct r4300_core *r4300, uint32_t addresse)
{
    if (addresse >= UINT32_C(0x7f000000) && addresse < UINT32_C(0x80000000) && r4300->special_rom == GOLDEN_EYE)
    {
        /**************************************************
         GoldenEye 007 hack allows for use of TLB.
         Recoded by okaygo to support all US, J, and E ROMS.
        **************************************************/
        switch (ROM_HEADER.destination_code & UINT16_C(0xFF))
        {
           case 0x45:
              /* U */
              return UINT32_C(0xb0034b30) + (addresse & UINT32_C(0xFFFFFF));
           case 0x4A:
              /* J */
              return UINT32_C(0xb0034b70) + (addresse & UINT32_C(0xFFFFFF));
           case 0x50:
              /* E */
              return UINT32_C(0xb00329f0) + (addresse & UINT32_C(0xFFFFFF));
           default:
              /* UNKNOWN COUNTRY CODE FOR GOLDENEYE USING AMERICAN VERSION HACK */
              break;
        }
        return UINT32_C(0xb0034b30) + (addresse & UINT32_C(0xFFFFFF));
    }

    return 0;
}

uint32_t virtual_to_physical_address(struct r4300_core *r4300, uint32_t addresse, int w)
{
    const uint32_t rom = tlb_rom_address(r4300, addresse);
    if (rom)
        return rom;

    /* An extended entry is in the lookup tables for instruction fetches,
     * which only have PC's low 32 bits. Data with a wider address does not come
     * here (resolve_data_address), so such an entry never serves this one. */
    if (tlb_extended_entries && w != 2 && r4300emu != CORE_DYNAREC)
    {
        uint64_t physical;
        if (tlb_find((uint64_t)(int64_t)(int32_t)addresse, w, &physical) == TLB_FOUND)
            return physical < UINT32_C(0x20000000) ? UINT32_C(0x80000000) | (uint32_t)physical
                : UINT32_C(0xa4900000) | (addresse & UINT32_C(0xFFF));
    }
    else if (w == 1)
    {
        if (tlb_LUT_w[addresse>>12])
            return (tlb_LUT_w[addresse>>12] & UINT32_C(0xFFFFF000)) | (addresse & UINT32_C(0xFFF));
    }
    else
    {
        if (tlb_LUT_r[addresse>>12])
            return (tlb_LUT_r[addresse>>12] & UINT32_C(0xFFFFF000)) | (addresse & UINT32_C(0xFFF));
    }

    if (w != 2)
    {
        uint32_t alias = xkphys_alias(addresse);
        if (alias)
            return alias;
        alias = unanswered_address(addresse, w == 1);
        if (alias)
            return alias;
    }

    //printf("tlb exception !!! @ %x, %x, add:%x\n", addresse, w, PC->addr);
    //getchar();
    TLB_refill_exception(addresse,w);
    //return 0x80000000;
    return 0x00000000;
}
