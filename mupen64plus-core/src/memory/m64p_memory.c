/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - memory.c                                                *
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

#include "memory.h"

#include "../api/m64p_types.h"
#include "../api/callbacks.h"

#include "../main/device.h"
#include "../main/main.h"

#include "../r4300/cached_interp.h"
#include "../r4300/new_dynarec/new_dynarec.h"
#include "../r4300/r4300.h"
#include "../r4300/r4300_core.h"

#include "../plugin/plugin.h"
#include "../rdp/rdp_core.h"
#include "../rsp/rsp_core.h"

#include "../ai/ai_controller.h"
#include "../pi/pi_controller.h"
#include "../ri/ri_controller.h"
#include "../ri/rdram_guard.h"
#include "../si/si_controller.h"
#include "../vi/vi_controller.h"
#include "../dd/dd_controller.h"

#ifdef DBG
#include "../debugger/dbg_types.h"
#include "../debugger/dbg_memory.h"
#include "../debugger/dbg_breakpoints.h"

#include <string.h>
#endif

#include <stddef.h>
#include <stdint.h>

#if NEW_DYNAREC < NEW_DYNAREC_ARM
// address : address of the read/write operation being done
uint32_t address = 0;
#endif

// values that are being written are stored in these variables
#if NEW_DYNAREC < NEW_DYNAREC_ARM
uint32_t cpu_word;
uint8_t cpu_byte;
uint16_t cpu_hword;
uint64_t cpu_dword;
#endif

// address where the read value will be stored
uint64_t* rdword;

// hash tables of read functions
void (*readmem[0x10000])(void);
void (*readmemb[0x10000])(void);
void (*readmemh[0x10000])(void);
void (*readmemd[0x10000])(void);

// hash tables of write functions
void (*writemem[0x10000])(void);
void (*writememb[0x10000])(void);
void (*writememd[0x10000])(void);
void (*writememh[0x10000])(void);

typedef int (*readfn)(void*,uint32_t,uint32_t*);
typedef int (*writefn)(void*,uint32_t,uint32_t,uint32_t);

#ifndef BYTE4_XOR_BE
#ifdef MSB_FIRST
#define BYTE4_XOR_BE(a) (a)
#else
#define BYTE4_XOR_BE(a) ((a) ^ 3)
#endif
#endif

#ifndef BSHIFT
#define BSHIFT(a) (BYTE4_XOR_BE((a & 3)) << 3)
#endif

#ifndef HSHIFT
#define HSHIFT(a) (((a & 2) ^ 2) << 3)
#endif

/* A register that refuses an address (read_flashram_status) leaves the word as
 * it is: the program then reads 0, not what the host's stack held. */
static int readb(readfn read_word, void* opaque, uint32_t address, uint64_t* value)
{
   uint32_t w = 0;
   unsigned shift = BSHIFT(address);
   int     result = read_word(opaque, address, &w);
   *value = (w >> shift) & 0xff;
   return result;
}

static int readh(readfn read_word, void* opaque, uint32_t address, uint64_t* value)
{
   uint32_t w = 0;
   unsigned shift = HSHIFT(address);
   int result     = read_word(opaque, address, &w);
   *value = (w >> shift) & 0xffff;
   return result;
}

static int readw(readfn read_word, void* opaque, uint32_t address, uint64_t* value)
{
   uint32_t w = 0;
   int result = read_word(opaque, address, &w);
   *value = w;
   return result;
}

static int readd(readfn read_word, void* opaque, uint32_t address, uint64_t* value)
{
   uint32_t w[2] = {0};
   int result =
      read_word(opaque, address , &w[0]);
   read_word(opaque, address + 4, &w[1]);
   *value = ((uint64_t)w[0] << 32) | w[1];
   return result;
}

static int writeb(writefn write_word, void *opaque, uint32_t address, uint8_t value)
{
   unsigned int shift = BSHIFT(address);
   uint32_t w         = (uint32_t)value << shift;
   uint32_t mask      = (uint32_t)0xff << shift;
   return write_word(opaque, address, w, mask);
}

static int writeh(writefn write_word, void *opaque, uint32_t address, uint16_t value)
{
   unsigned int shift = HSHIFT(address);
   uint32_t w         = (uint32_t)value << shift;
   uint32_t mask      = (uint32_t)0xffff << shift;
   return write_word(opaque, address, w, mask);
}

static int writew(writefn write_word, void *opaque, uint32_t address, uint32_t value)
{
   return write_word(opaque, address, value, ~0U);
}

/* For the registers of a device that writes memory by DMA. */
static void write_dma_regs(writefn write_word, void *opaque, uint32_t address, uint32_t value)
{
   writew(write_word, opaque, address, value);
   if (r4300emu == CORE_INTERPRETER)
      code_dma_done();
}

static int writed(writefn write_word, void *opaque, uint32_t address, uint64_t value)
{
   int result;
   const uint64_t doubleword = (uint64_t)value;
   const uint32_t word_hi    = (uint32_t)(doubleword >> 32);
   const uint32_t word_lo    = (uint32_t)(doubleword >>  0);

   result =
      write_word(opaque, address + 0, word_hi, ~0U);
   write_word   (opaque, address + 4, word_lo, ~0U);
   return result;
}

/* A CPU store reaches the RCP as one 32-bit bus word, or two for a
 * doubleword. Only RDRAM uses the size that goes with it. The RCP's own
 * memories and registers, PIF RAM and the PI bus take the first word whole
 * (n64-systemtest spmem and pifram "SB", "SH" and "SD", cart-writing "Write8
 * (with offset), Read32"; those cover the memories and the cartridge, and the
 * registers are taken to be the same bus). For an SB or SH that word is the
 * source register shifted so the stored bytes are in their lanes, with the
 * register's other bytes around them. The interpreters leave the register in
 * cpu_word; new_dynarec sets only cpu_byte or cpu_hword, so zeros stand for
 * the rest there. */
static uint32_t bus_word(uint32_t address, unsigned int size)
{
   const unsigned int shift = size == 1 ? BSHIFT(address) : HSHIFT(address);
   if (r4300emu == CORE_DYNAREC)
      return (size == 1 ? (uint32_t)cpu_byte : (uint32_t)cpu_hword) << shift;
   return cpu_word << shift;
}

/* MI repeat mode (MI_MODE bit 7, count in bits 6:0; n64brew "MIPS
 * Interface", MI_MODE; libdragon's mi_memset.S and its start-up check in
 * n64sys.c; the nemu64-test "MI Repeat" sub-tests, which fix the details).
 * While it is set, the next uncached CPU store to RDRAM is repeated by the
 * RCP:
 * - it fills the bytes from the store's address up to its 8-byte aligned
 *   doubleword plus the repeat count plus one, so a store that starts at or
 *   past that end writes nothing at all;
 * - every byte takes the lane of the store's bus data that its address
 *   selects: the doubleword of an SD or SDC1, else the 32-bit bus word,
 *   which holds the source register shifted so the stored bytes sit in their
 *   lanes (an SB or SH carries the register's other low bytes in the other
 *   lanes);
 * - the address wraps within its 2 KiB RDRAM row;
 * - repeat mode then clears itself, whatever was written ("after a single
 *   Rambus write"), so a write to the RDRAM registers clears it too (without
 *   repeating, which is not modelled).
 * Only uncached stores reach the bus as single writes. This core has no data
 * cache, so a cached (kseg0 or TLB-mapped) store writes just its own bytes
 * and leaves repeat mode set, as a store into the cache does on hardware;
 * line write-backs, which would take it, do not exist here. DMA does not
 * act on it. */
static int mi_repeat_pending(uint32_t address)
{
   return (g_dev.r4300.mi.regs[MI_INIT_MODE_REG] & MI_MODE_REPEAT)
      && (address & UINT32_C(0xE0000000)) == UINT32_C(0xA0000000);
}

/* While repeat mode is set no RDRAM store may be made inline: the handlers
 * below decide which ones fill. The block JIT's inline stores compare the
 * handler table entry with these handlers (bjit_env.rdram_store_handler), and
 * NULL fails every compare, so all of them, cached or not, then take the
 * interpreter's instruction. No block is recompiled. Indexed by log2 of the
 * access size. */
void mi_repeat_mode_changed(struct r4300_core* r4300)
{
   static void (*const handlers[4])(void) =
      { write_rdramb, write_rdramh, write_rdram, write_rdramd };
   const int armed = (r4300->mi.regs[MI_INIT_MODE_REG] & MI_MODE_REPEAT) != 0;
   unsigned int size;

   for (size = 0; size < 4; ++size)
      r4300->rdram_store_handler[size] = armed ? NULL : handlers[size];
}

static void mi_repeat_clear(void)
{
   g_dev.r4300.mi.regs[MI_INIT_MODE_REG] &= ~(uint32_t)MI_MODE_REPEAT;
   mi_repeat_mode_changed(&g_dev.r4300);
}

/* `even` and `odd` are the bus words for the first and second word of each
 * doubleword. */
static void write_rdram_repeat(writefn write_word, void *opaque, uint32_t address,
                               uint32_t even, uint32_t odd)
{
   const uint32_t row = address & ~UINT32_C(0x7FF);
   const uint32_t end = (address & ~UINT32_C(7))
      + (g_dev.r4300.mi.regs[MI_INIT_MODE_REG] & MI_MODE_REPEAT_COUNT) + 1;
   uint32_t pos = address & 0x7FF;
   uint32_t left = end > address ? end - address : 0;

   mi_repeat_clear();

   if (left)
   {
      const uint32_t first = left < 0x800 - pos ? left : 0x800 - pos;
      /* The RDRAM guard's store wrappers order only the store's own bytes
       * against RDP work. The fill reaches up to 128 bytes, so it is ordered
       * as a DMA write: any overlap with a mark waits, changed or not. */
      rdram_guard_before_dma(address & UINT32_C(0x7FFFFF), first);
      invalidate_r4300_physical_range(address & UINT32_C(0x1FFFFFFF), first);
      if (left > first)
      {
         rdram_guard_before_dma(row & UINT32_C(0x7FFFFF), left - first);
         invalidate_r4300_physical_range(row & UINT32_C(0x1FFFFFFF), left - first);
      }
   }

   while (left)
   {
      const unsigned int lane = pos & 3;
      const unsigned int span = left < 4 - lane ? left : 4 - lane;
      uint32_t mask = UINT32_C(0xFFFFFFFF) >> (8 * lane);
      if (lane + span < 4)
         mask &= ~(UINT32_C(0xFFFFFFFF) >> (8 * (lane + span)));
      write_word(opaque, row | pos, (pos & 4) ? odd : even, mask);
      pos = (pos + span) & 0x7FF;
      left -= span;
   }

   /* The store checks only its own word for decoded code. The fill, all in
    * one page, may have reached the instructions that run next. */
   if (r4300emu == CORE_INTERPRETER)
      code_store_hit(address >> 12);
}

static void read_nothing(void)
{
    *rdword = 0;
}

static void read_nothingb(void)
{
    *rdword = 0;
}

static void read_nothingh(void)
{
    *rdword = 0;
}

static void read_nothingd(void)
{
    *rdword = 0;
}

static void write_nothing(void)
{
}

static void write_nothingb(void)
{
}

static void write_nothingh(void)
{
}

static void write_nothingd(void)
{
}

void read_nomem(void)
{
    address = virtual_to_physical_address(&g_dev.r4300, address,0);
    if (address == 0x00000000) return;
    read_word_in_memory();
}

void read_nomemb(void)
{
    address = virtual_to_physical_address(&g_dev.r4300, address,0);
    if (address == 0x00000000) return;
    read_byte_in_memory();
}

void read_nomemh(void)
{
    address = virtual_to_physical_address(&g_dev.r4300, address,0);
    if (address == 0x00000000) return;
    read_hword_in_memory();
}

void read_nomemd(void)
{
    address = virtual_to_physical_address(&g_dev.r4300, address,0);
    if (address == 0x00000000) return;
    read_dword_in_memory();
}

void write_nomem(void)
{
    invalidate_r4300_cached_code(address, 4);
    address = virtual_to_physical_address(&g_dev.r4300, address,1);
    if (address == 0x00000000) return;
    write_word_in_memory();
}

void write_nomemb(void)
{
    invalidate_r4300_cached_code(address, 1);
    address = virtual_to_physical_address(&g_dev.r4300, address,1);
    if (address == 0x00000000) return;
    write_byte_in_memory();
}

void write_nomemh(void)
{
    invalidate_r4300_cached_code(address, 2);
    address = virtual_to_physical_address(&g_dev.r4300, address,1);
    if (address == 0x00000000) return;
    write_hword_in_memory();
}

void write_nomemd(void)
{
    invalidate_r4300_cached_code(address, 8);
    address = virtual_to_physical_address(&g_dev.r4300, address,1);
    if (address == 0x00000000) return;
    write_dword_in_memory();
}


void read_rdram(void)
{
    readw(read_rdram_dram, &g_dev.ri, address, rdword);
}

void read_rdramb(void)
{
    readb(read_rdram_dram, &g_dev.ri, address, rdword);
}

void read_rdramh(void)
{
    readh(read_rdram_dram, &g_dev.ri, address, rdword);
}

void read_rdramd(void)
{
    readd(read_rdram_dram, &g_dev.ri, address, rdword);
}

void write_rdram(void)
{
    if (mi_repeat_pending(address))
        write_rdram_repeat(write_rdram_dram, &g_dev.ri, address, cpu_word, cpu_word);
    else
        writew(write_rdram_dram, &g_dev.ri, address, cpu_word);
}

void write_rdramb(void)
{
    if (mi_repeat_pending(address))
    {
        const uint32_t w = bus_word(address, 1);
        write_rdram_repeat(write_rdram_dram, &g_dev.ri, address, w, w);
    }
    else
        writeb(write_rdram_dram, &g_dev.ri, address, cpu_byte);
}

void write_rdramh(void)
{
    if (mi_repeat_pending(address))
    {
        const uint32_t w = bus_word(address, 2);
        write_rdram_repeat(write_rdram_dram, &g_dev.ri, address, w, w);
    }
    else
        writeh(write_rdram_dram, &g_dev.ri, address, cpu_hword);
}

void write_rdramd(void)
{
    if (mi_repeat_pending(address))
        write_rdram_repeat(write_rdram_dram, &g_dev.ri, address,
              (uint32_t)(cpu_dword >> 32), (uint32_t)cpu_dword);
    else
        writed(write_rdram_dram, &g_dev.ri, address, cpu_dword);
}


void read_rdramFB(void)
{
    readw(read_rdram_fb, &g_dev.dp, address, rdword);
}

void read_rdramFBb(void)
{
    readb(read_rdram_fb, &g_dev.dp, address, rdword);
}

void read_rdramFBh(void)
{
    readh(read_rdram_fb, &g_dev.dp, address, rdword);
}

void read_rdramFBd(void)
{
    readd(read_rdram_fb, &g_dev.dp, address, rdword);
}

void write_rdramFB(void)
{
    if (mi_repeat_pending(address))
        write_rdram_repeat(write_rdram_fb, &g_dev.dp, address, cpu_word, cpu_word);
    else
        writew(write_rdram_fb, &g_dev.dp, address, cpu_word);
}

void write_rdramFBb(void)
{
    if (mi_repeat_pending(address))
    {
        const uint32_t w = bus_word(address, 1);
        write_rdram_repeat(write_rdram_fb, &g_dev.dp, address, w, w);
    }
    else
        writeb(write_rdram_fb, &g_dev.dp, address, cpu_byte);
}

void write_rdramFBh(void)
{
    if (mi_repeat_pending(address))
    {
        const uint32_t w = bus_word(address, 2);
        write_rdram_repeat(write_rdram_fb, &g_dev.dp, address, w, w);
    }
    else
        writeh(write_rdram_fb, &g_dev.dp, address, cpu_hword);
}

void write_rdramFBd(void)
{
    if (mi_repeat_pending(address))
        write_rdram_repeat(write_rdram_fb, &g_dev.dp, address,
              (uint32_t)(cpu_dword >> 32), (uint32_t)cpu_dword);
    else
        writed(write_rdram_fb, &g_dev.dp, address, cpu_dword);
}


static void read_rdramreg(void)
{
    readw(read_rdram_regs, &g_dev.ri, address, rdword);
}

static void read_rdramregb(void)
{
    readb(read_rdram_regs, &g_dev.ri, address, rdword);
}

static void read_rdramregh(void)
{
    readh(read_rdram_regs, &g_dev.ri, address, rdword);
}

static void read_rdramregd(void)
{
    readd(read_rdram_regs, &g_dev.ri, address, rdword);
}

static void write_rdramreg(void)
{
    if (mi_repeat_pending(address))
        mi_repeat_clear();
    writew(write_rdram_regs, &g_dev.ri, address, cpu_word);
}

static void write_rdramregb(void)
{
    if (mi_repeat_pending(address))
        mi_repeat_clear();
    writew(write_rdram_regs, &g_dev.ri, address, bus_word(address, 1));
}

static void write_rdramregh(void)
{
    if (mi_repeat_pending(address))
        mi_repeat_clear();
    writew(write_rdram_regs, &g_dev.ri, address, bus_word(address, 2));
}

static void write_rdramregd(void)
{
    if (mi_repeat_pending(address))
        mi_repeat_clear();
    writew(write_rdram_regs, &g_dev.ri, address, (uint32_t)(cpu_dword >> 32));
}


static void read_rspmem(void)
{
    readw(read_rsp_mem, &g_dev.sp, address, rdword);
}

static void read_rspmemb(void)
{
    readb(read_rsp_mem, &g_dev.sp, address, rdword);
}

static void read_rspmemh(void)
{
    readh(read_rsp_mem, &g_dev.sp, address, rdword);
}

static void read_rspmemd(void)
{
    readd(read_rsp_mem, &g_dev.sp, address, rdword);
}

static void write_rspmem(void)
{
    writew(write_rsp_mem, &g_dev.sp, address, cpu_word);
}

static void write_rspmemb(void)
{
    writew(write_rsp_mem, &g_dev.sp, address, bus_word(address, 1));
}

static void write_rspmemh(void)
{
    writew(write_rsp_mem, &g_dev.sp, address, bus_word(address, 2));
}

static void write_rspmemd(void)
{
    writew(write_rsp_mem, &g_dev.sp, address, (uint32_t)(cpu_dword >> 32));
}


static void read_rspreg(void)
{
    readw(read_rsp_regs, &g_dev.sp, address, rdword);
}

static void read_rspregb(void)
{
    readb(read_rsp_regs, &g_dev.sp, address, rdword);
}

static void read_rspregh(void)
{
    readh(read_rsp_regs, &g_dev.sp, address, rdword);
}

static void read_rspregd(void)
{
    readd(read_rsp_regs, &g_dev.sp, address, rdword);
}

static void write_rspreg(void)
{
    write_dma_regs(write_rsp_regs, &g_dev.sp, address, cpu_word);
}

static void write_rspregb(void)
{
    write_dma_regs(write_rsp_regs, &g_dev.sp, address, bus_word(address, 1));
}

static void write_rspregh(void)
{
    write_dma_regs(write_rsp_regs, &g_dev.sp, address, bus_word(address, 2));
}

static void write_rspregd(void)
{
    write_dma_regs(write_rsp_regs, &g_dev.sp, address, (uint32_t)(cpu_dword >> 32));
}


static void read_rspreg2(void)
{
    readw(read_rsp_regs2, &g_dev.sp, address, rdword);
}

static void read_rspreg2b(void)
{
    readb(read_rsp_regs2, &g_dev.sp, address, rdword);
}

static void read_rspreg2h(void)
{
    readh(read_rsp_regs2, &g_dev.sp, address, rdword);
}

static void read_rspreg2d(void)
{
    readd(read_rsp_regs2, &g_dev.sp, address, rdword);
}

static void write_rspreg2(void)
{
    writew(write_rsp_regs2, &g_dev.sp, address, cpu_word);
}

static void write_rspreg2b(void)
{
    writew(write_rsp_regs2, &g_dev.sp, address, bus_word(address, 1));
}

static void write_rspreg2h(void)
{
    writew(write_rsp_regs2, &g_dev.sp, address, bus_word(address, 2));
}

static void write_rspreg2d(void)
{
    writew(write_rsp_regs2, &g_dev.sp, address, (uint32_t)(cpu_dword >> 32));
}


static void read_dp(void)
{
    readw(read_dpc_regs, &g_dev.dp, address, rdword);
}

static void read_dpb(void)
{
    readb(read_dpc_regs, &g_dev.dp, address, rdword);
}

static void read_dph(void)
{
    readh(read_dpc_regs, &g_dev.dp, address, rdword);
}

static void read_dpd(void)
{
    readd(read_dpc_regs, &g_dev.dp, address, rdword);
}

static void write_dp(void)
{
    writew(write_dpc_regs, &g_dev.dp, address, cpu_word);
}

static void write_dpb(void)
{
    writew(write_dpc_regs, &g_dev.dp, address, bus_word(address, 1));
}

static void write_dph(void)
{
    writew(write_dpc_regs, &g_dev.dp, address, bus_word(address, 2));
}

static void write_dpd(void)
{
    writew(write_dpc_regs, &g_dev.dp, address, (uint32_t)(cpu_dword >> 32));
}


static void read_dps(void)
{
    readw(read_dps_regs, &g_dev.dp, address, rdword);
}

static void read_dpsb(void)
{
    readb(read_dps_regs, &g_dev.dp, address, rdword);
}

static void read_dpsh(void)
{
    readh(read_dps_regs, &g_dev.dp, address, rdword);
}

static void read_dpsd(void)
{
    readd(read_dps_regs, &g_dev.dp, address, rdword);
}

static void write_dps(void)
{
    writew(write_dps_regs, &g_dev.dp, address, cpu_word);
}

static void write_dpsb(void)
{
    writew(write_dps_regs, &g_dev.dp, address, bus_word(address, 1));
}

static void write_dpsh(void)
{
    writew(write_dps_regs, &g_dev.dp, address, bus_word(address, 2));
}

static void write_dpsd(void)
{
    writew(write_dps_regs, &g_dev.dp, address, (uint32_t)(cpu_dword >> 32));
}


static void read_mi(void)
{
    readw(read_mi_regs, &g_dev.r4300, address, rdword);
}

static void read_mib(void)
{
    readb(read_mi_regs, &g_dev.r4300, address, rdword);
}

static void read_mih(void)
{
    readh(read_mi_regs, &g_dev.r4300, address, rdword);
}

static void read_mid(void)
{
    readd(read_mi_regs, &g_dev.r4300, address, rdword);
}

void write_mi(void)
{
    writew(write_mi_regs, &g_dev.r4300, address, cpu_word);
}

void write_mib(void)
{
    writew(write_mi_regs, &g_dev.r4300, address, bus_word(address, 1));
}

void write_mih(void)
{
    writew(write_mi_regs, &g_dev.r4300, address, bus_word(address, 2));
}

void write_mid(void)
{
    writew(write_mi_regs, &g_dev.r4300, address, (uint32_t)(cpu_dword >> 32));
}


static void read_vi(void)
{
    readw(read_vi_regs, &g_dev.vi, address, rdword);
}

static void read_vib(void)
{
    readb(read_vi_regs, &g_dev.vi, address, rdword);
}

static void read_vih(void)
{
    readh(read_vi_regs, &g_dev.vi, address, rdword);
}

static void read_vid(void)
{
    readd(read_vi_regs, &g_dev.vi, address, rdword);
}

static void write_vi(void)
{
    writew(write_vi_regs, &g_dev.vi, address, cpu_word);
}

static void write_vib(void)
{
    writew(write_vi_regs, &g_dev.vi, address, bus_word(address, 1));
}

static void write_vih(void)
{
    writew(write_vi_regs, &g_dev.vi, address, bus_word(address, 2));
}

static void write_vid(void)
{
    writew(write_vi_regs, &g_dev.vi, address, (uint32_t)(cpu_dword >> 32));
}


static void read_ai(void)
{
    readw(read_ai_regs, &g_dev.ai, address, rdword);
}

static void read_aib(void)
{
    readb(read_ai_regs, &g_dev.ai, address, rdword);
}

static void read_aih(void)
{
    readh(read_ai_regs, &g_dev.ai, address, rdword);
}

static void read_aid(void)
{
    readd(read_ai_regs, &g_dev.ai, address, rdword);
}

static void write_ai(void)
{
    writew(write_ai_regs, &g_dev.ai, address, cpu_word);
}

static void write_aib(void)
{
    writew(write_ai_regs, &g_dev.ai, address, bus_word(address, 1));
}

static void write_aih(void)
{
    writew(write_ai_regs, &g_dev.ai, address, bus_word(address, 2));
}

static void write_aid(void)
{
    writew(write_ai_regs, &g_dev.ai, address, (uint32_t)(cpu_dword >> 32));
}


static void read_pi(void)
{
    readw(read_pi_regs, &g_dev.pi, address, rdword);
}

static void read_pib(void)
{
    readb(read_pi_regs, &g_dev.pi, address, rdword);
}

static void read_pih(void)
{
    readh(read_pi_regs, &g_dev.pi, address, rdword);
}

static void read_pid(void)
{
    readd(read_pi_regs, &g_dev.pi, address, rdword);
}

static void write_pi(void)
{
    write_dma_regs(write_pi_regs, &g_dev.pi, address, cpu_word);
}

static void write_pib(void)
{
    write_dma_regs(write_pi_regs, &g_dev.pi, address, bus_word(address, 1));
}

static void write_pih(void)
{
    write_dma_regs(write_pi_regs, &g_dev.pi, address, bus_word(address, 2));
}

static void write_pid(void)
{
    write_dma_regs(write_pi_regs, &g_dev.pi, address, (uint32_t)(cpu_dword >> 32));
}


static void read_ri(void)
{
    readw(read_ri_regs, &g_dev.ri, address, rdword);
}

static void read_rib(void)
{
    readb(read_ri_regs, &g_dev.ri, address, rdword);
}

static void read_rih(void)
{
    readh(read_ri_regs, &g_dev.ri, address, rdword);
}

static void read_rid(void)
{
    readd(read_ri_regs, &g_dev.ri, address, rdword);
}

static void write_ri(void)
{
    writew(write_ri_regs, &g_dev.ri, address, cpu_word);
}

static void write_rib(void)
{
    writew(write_ri_regs, &g_dev.ri, address, bus_word(address, 1));
}

static void write_rih(void)
{
    writew(write_ri_regs, &g_dev.ri, address, bus_word(address, 2));
}

static void write_rid(void)
{
    writew(write_ri_regs, &g_dev.ri, address, (uint32_t)(cpu_dword >> 32));
}


static void read_si(void)
{
    readw(read_si_regs, &g_dev.si, address, rdword);
}

static void read_sib(void)
{
    readb(read_si_regs, &g_dev.si, address, rdword);
}

static void read_sih(void)
{
    readh(read_si_regs, &g_dev.si, address, rdword);
}

static void read_sid(void)
{
    readd(read_si_regs, &g_dev.si, address, rdword);
}

static void write_si(void)
{
    write_dma_regs(write_si_regs, &g_dev.si, address, cpu_word);
}

static void write_sib(void)
{
    write_dma_regs(write_si_regs, &g_dev.si, address, bus_word(address, 1));
}

static void write_sih(void)
{
    write_dma_regs(write_si_regs, &g_dev.si, address, bus_word(address, 2));
}

static void write_sid(void)
{
    write_dma_regs(write_si_regs, &g_dev.si, address, (uint32_t)(cpu_dword >> 32));
}

static void read_pi_flashram_status(void)
{
    readw(read_flashram_status, &g_dev.pi, address, rdword);
}

static void read_pi_flashram_statusb(void)
{
    readb(read_flashram_status, &g_dev.pi, address, rdword);
}

static void read_pi_flashram_statush(void)
{
    readh(read_flashram_status, &g_dev.pi, address, rdword);
}

static void read_pi_flashram_statusd(void)
{
    readd(read_flashram_status, &g_dev.pi, address, rdword);
}

static void write_pi_flashram_command(void)
{
    writew(write_flashram_command, &g_dev.pi, address, cpu_word);
}

static void write_pi_flashram_commandb(void)
{
    writew(write_flashram_command, &g_dev.pi, address, bus_word(address, 1));
}

static void write_pi_flashram_commandh(void)
{
    writew(write_flashram_command, &g_dev.pi, address, bus_word(address, 2));
}

static void write_pi_flashram_commandd(void)
{
    writew(write_flashram_command, &g_dev.pi, address, (uint32_t)(cpu_dword >> 32));
}

static void read_pi_sram(void)
{
    readw(read_sram, &g_dev.pi, address, rdword);
}

static void read_pi_sramb(void)
{
    readb(read_sram, &g_dev.pi, address, rdword);
}

static void read_pi_sramh(void)
{
    readh(read_sram, &g_dev.pi, address, rdword);
}

static void read_pi_sramd(void)
{
    readd(read_sram, &g_dev.pi, address, rdword);
}

static void write_pi_sram(void)
{
    writew(write_sram, &g_dev.pi, address, cpu_word);
}

static void write_pi_sramb(void)
{
    writeb(write_sram, &g_dev.pi, address, cpu_byte);
}

static void write_pi_sramh(void)
{
    writeh(write_sram, &g_dev.pi, address, cpu_hword);
}

static void write_pi_sramd(void)
{
    writed(write_sram, &g_dev.pi, address, cpu_dword);
}


static void read_rom(void)
{
    readw(read_cart_rom, &g_dev.pi, address, rdword);
}

static void read_romb(void)
{
    readb(read_cart_rom, &g_dev.pi, address, rdword);
}

static void read_romh(void)
{
    readh(read_cart_rom, &g_dev.pi, address, rdword);
}

static void read_romd(void)
{
    readd(read_cart_rom, &g_dev.pi, address, rdword);
}

static void write_rom(void)
{
    writew(write_cart_rom, &g_dev.pi, address, cpu_word);
}

static void write_romb(void)
{
    writew(write_cart_rom, &g_dev.pi, address, bus_word(address, 1));
}

static void write_romh(void)
{
    writew(write_cart_rom, &g_dev.pi, address, bus_word(address, 2));
}

static void write_romd(void)
{
    writew(write_cart_rom, &g_dev.pi, address, (uint32_t)(cpu_dword >> 32));
}

static void read_cart_unmapped_word(void)
{
    readw(read_cart_unmapped, &g_dev.pi, address, rdword);
}

static void read_cart_unmappedb(void)
{
    readb(read_cart_unmapped, &g_dev.pi, address, rdword);
}

static void read_cart_unmappedh(void)
{
    readh(read_cart_unmapped, &g_dev.pi, address, rdword);
}

static void read_cart_unmappedd(void)
{
    readd(read_cart_unmapped, &g_dev.pi, address, rdword);
}

static void read_is_viewer_word(void)
{
    readw(read_is_viewer, &g_dev.pi, address, rdword);
}

static void read_is_viewerb(void)
{
    readb(read_is_viewer, &g_dev.pi, address, rdword);
}

static void read_is_viewerh(void)
{
    readh(read_is_viewer, &g_dev.pi, address, rdword);
}

static void read_is_viewerd(void)
{
    readd(read_is_viewer, &g_dev.pi, address, rdword);
}

static void write_is_viewer_word(void)
{
    writew(write_is_viewer, &g_dev.pi, address, cpu_word);
}


static void read_pif(void)
{
    readw(read_pif_ram, &g_dev.si, address, rdword);
}

static void read_pifb(void)
{
    readb(read_pif_ram, &g_dev.si, address, rdword);
}

static void read_pifh(void)
{
    readh(read_pif_ram, &g_dev.si, address, rdword);
}

static void read_pifd(void)
{
    readd(read_pif_ram, &g_dev.si, address, rdword);
}

static void write_pif(void)
{
    writew(write_pif_ram, &g_dev.si, address, cpu_word);
}

static void write_pifb(void)
{
    writew(write_pif_ram, &g_dev.si, address, bus_word(address, 1));
}

static void write_pifh(void)
{
    writew(write_pif_ram, &g_dev.si, address, bus_word(address, 2));
}

static void write_pifd(void)
{
    writew(write_pif_ram, &g_dev.si, address, (uint32_t)(cpu_dword >> 32));
}

static void read_dd(void)
{
    readw(read_dd_regs, &g_dev.dd, address, rdword);
}

static void read_ddb(void)
{
    readb(read_dd_regs, &g_dev.dd, address, rdword);
}

static void read_ddh(void)
{
    readh(read_dd_regs, &g_dev.dd, address, rdword);
}

static void read_ddd(void)
{
    readd(read_dd_regs, &g_dev.dd, address, rdword);
}

static void write_dd(void)
{
    writew(write_dd_regs, &g_dev.dd, address, cpu_word);
}

static void write_ddb(void)
{
    writew(write_dd_regs, &g_dev.dd, address, bus_word(address, 1));
}

static void write_ddh(void)
{
    writew(write_dd_regs, &g_dev.dd, address, bus_word(address, 2));
}

static void write_ddd(void)
{
    writew(write_dd_regs, &g_dev.dd, address, (uint32_t)(cpu_dword >> 32));
}

static void read_ddipl(void)
{
   readw(read_dd_ipl, &g_dev.pi, address, rdword);
}

static void read_ddiplb(void)
{
   readb(read_dd_ipl, &g_dev.pi, address, rdword);
}

static void read_ddiplh(void)
{
   readh(read_dd_ipl, &g_dev.pi, address, rdword);
}

static void read_ddipld(void)
{
   readd(read_dd_ipl, &g_dev.pi, address, rdword);
}

static void write_ddipl(void)
{
   writew(write_dd_ipl, &g_dev.pi, address, cpu_word);
}

#ifdef DBG
static int memtype[0x10000];
static void (*saved_readmemb[0x10000])(void);
static void (*saved_readmemh[0x10000])(void);
static void (*saved_readmem [0x10000])(void);
static void (*saved_readmemd[0x10000])(void);
static void (*saved_writememb[0x10000])(void);
static void (*saved_writememh[0x10000])(void);
static void (*saved_writemem [0x10000])(void);
static void (*saved_writememd[0x10000])(void);

static void readmemb_with_bp_checks(void)
{
   check_breakpoints_on_mem_access((*r4300_pc())-0x4, address, 1,
         M64P_BKP_FLAG_ENABLED | M64P_BKP_FLAG_READ);

   saved_readmemb[address>>16]();
}

static void readmemh_with_bp_checks(void)
{
   check_breakpoints_on_mem_access((*r4300_pc())-0x4, address, 2,
         M64P_BKP_FLAG_ENABLED | M64P_BKP_FLAG_READ);

   saved_readmemh[address>>16]();
}

static void readmem_with_bp_checks(void)
{
   check_breakpoints_on_mem_access((*r4300_pc())-0x4, address, 4,
         M64P_BKP_FLAG_ENABLED | M64P_BKP_FLAG_READ);

   saved_readmem[address>>16]();
}

static void readmemd_with_bp_checks(void)
{
   check_breakpoints_on_mem_access((*r4300_pc())-0x4, address, 8,
         M64P_BKP_FLAG_ENABLED | M64P_BKP_FLAG_READ);

   saved_readmemd[address>>16]();
}

static void writememb_with_bp_checks(void)
{
   check_breakpoints_on_mem_access((*r4300_pc())-0x4, address, 1,
         M64P_BKP_FLAG_ENABLED | M64P_BKP_FLAG_WRITE);

   return saved_writememb[address>>16]();
}

static void writememh_with_bp_checks(void)
{
   check_breakpoints_on_mem_access((*r4300_pc())-0x4, address, 2,
         M64P_BKP_FLAG_ENABLED | M64P_BKP_FLAG_WRITE);

   return saved_writememh[address>>16]();
}

static void writemem_with_bp_checks(void)
{
   check_breakpoints_on_mem_access((*r4300_pc())-0x4, address, 4,
         M64P_BKP_FLAG_ENABLED | M64P_BKP_FLAG_WRITE);

   return saved_writemem[address>>16]();
}

static void writememd_with_bp_checks(void)
{
   check_breakpoints_on_mem_access((*r4300_pc())-0x4, address, 8,
         M64P_BKP_FLAG_ENABLED | M64P_BKP_FLAG_WRITE);

   return saved_writememd[address>>16]();
}

void activate_memory_break_read(uint32_t address)
{
   uint16_t region = address >> 16;

   if (saved_readmem[region] != NULL)
      return;

   saved_readmemb[region] = readmemb[region];
   saved_readmemh[region] = readmemh[region];
   saved_readmem [region] = readmem [region];
   saved_readmemd[region] = readmemd[region];
   readmemb[region] = readmemb_with_bp_checks;
   readmemh[region] = readmemh_with_bp_checks;
   readmem [region] = readmem_with_bp_checks;
   readmemd[region] = readmemd_with_bp_checks;
}

void deactivate_memory_break_read(uint32_t address)
{
   uint16_t region = address >> 16;

   if (saved_readmem[region] == NULL)
      return;

   readmemb[region] = saved_readmemb[region];
   readmemh[region] = saved_readmemh[region];
   readmem [region] = saved_readmem [region];
   readmemd[region] = saved_readmemd[region];
   saved_readmemb[region] = NULL;
   saved_readmemh[region] = NULL;
   saved_readmem [region] = NULL;
   saved_readmemd[region] = NULL;
}

void activate_memory_break_write(uint32_t address)
{
   uint16_t region = address >> 16;

   if (saved_writemem[region] != NULL)
      return;

   saved_writememb[region] = writememb[region];
   saved_writememh[region] = writememh[region];
   saved_writemem [region] = writemem [region];
   saved_writememd[region] = writememd[region];
   writememb[region] = writememb_with_bp_checks;
   writememh[region] = writememh_with_bp_checks;
   writemem [region] = writemem_with_bp_checks;
   writememd[region] = writememd_with_bp_checks;
}

void deactivate_memory_break_write(uint32_t address)
{
   uint16_t region = address >> 16;

   if (saved_writemem[region] == NULL)
      return;

   writememb[region] = saved_writememb[region];
   writememh[region] = saved_writememh[region];
   writemem [region] = saved_writemem [region];
   writememd[region] = saved_writememd[region];
   saved_writememb[region] = NULL;
   saved_writememh[region] = NULL;
   saved_writemem [region] = NULL;
   saved_writememd[region] = NULL;
}

int get_memory_type(uint32_t address)
{
   return memtype[address >> 16];
}
#endif

/* RDRAM banks routed through the RDP access guard (ri/rdram_guard.h). While
 * the guard holds a mark in a bank it installs these over the bank's kseg0
 * and kseg1 write handlers (any mark) or read handlers (an RDP output mark);
 * they check the access, then call the handlers they replaced. Interpreters,
 * TLB-mapped accesses and the block JIT's slow path all dispatch through
 * these tables. */
static void (*guard_saved_access[2][2][RDRAM_GUARD_BANKS][4])(void);
static uint8_t guard_over_plain[RDRAM_GUARD_BANKS];

void map_region_w(uint16_t region, void (*write8)(void), void (*write16)(void),
      void (*write32)(void), void (*write64)(void));
static void map_region_r(uint16_t region, void (*read8)(void), void (*read16)(void),
      void (*read32)(void), void (*read64)(void));

/* The handlers the guard replaced for `address`; `loads` picks reads. */
static void (**guard_saved(int loads))(void)
{
   return guard_saved_access[loads][(address >> 29) & 1][(address >> 16) & (RDRAM_GUARD_BANKS - 1)];
}

static void write_rdram_guardedb(void)
{
   rdram_guard_before_cpu_store(address, 1, cpu_byte);
   guard_saved(0)[0]();
}

static void write_rdram_guardedh(void)
{
   rdram_guard_before_cpu_store(address, 2, cpu_hword);
   guard_saved(0)[1]();
}

static void write_rdram_guarded(void)
{
   rdram_guard_before_cpu_store(address, 4, cpu_word);
   guard_saved(0)[2]();
}

static void write_rdram_guardedd(void)
{
   rdram_guard_before_cpu_store(address, 8, cpu_dword);
   guard_saved(0)[3]();
}

static void read_rdram_guardedb(void)
{
   rdram_guard_before_cpu_load(address, 1);
   guard_saved(1)[0]();
}

static void read_rdram_guardedh(void)
{
   rdram_guard_before_cpu_load(address, 2);
   guard_saved(1)[1]();
}

static void read_rdram_guarded(void)
{
   rdram_guard_before_cpu_load(address, 4);
   guard_saved(1)[2]();
}

static void read_rdram_guardedd(void)
{
   rdram_guard_before_cpu_load(address, 8);
   guard_saved(1)[3]();
}

void memory_get_guard_wrappers(struct memory_guard_wrappers *wrappers)
{
   wrappers->read[0] = read_rdram_guardedb;   wrappers->read[1] = read_rdram_guardedh;
   wrappers->read[2] = read_rdram_guarded;    wrappers->read[3] = read_rdram_guardedd;
   wrappers->write[0] = write_rdram_guardedb; wrappers->write[1] = write_rdram_guardedh;
   wrappers->write[2] = write_rdram_guarded;  wrappers->write[3] = write_rdram_guardedd;
   wrappers->over_plain = guard_over_plain;
}

static void route_rdram_bank(unsigned bank, int loads, int guarded)
{
   unsigned seg;
   for (seg = 0; seg < 2; ++seg)
   {
      uint16_t region = (uint16_t)((seg ? 0xa000 : 0x8000) + bank);
      void (**saved)(void) = guard_saved_access[loads != 0][seg][bank];
      if (!guarded)
      {
         if (loads)
            map_region_r(region, saved[0], saved[1], saved[2], saved[3]);
         else
            map_region_w(region, saved[0], saved[1], saved[2], saved[3]);
         continue;
      }
      if (loads)
      {
#ifdef DBG
         /* Keep the breakpoint wrappers' targets, not the wrappers. */
         if (saved_readmem[region] != NULL)
         {
            saved[0] = saved_readmemb[region];
            saved[1] = saved_readmemh[region];
            saved[2] = saved_readmem [region];
            saved[3] = saved_readmemd[region];
         }
         else
#endif
         {
            saved[0] = readmemb[region];
            saved[1] = readmemh[region];
            saved[2] = readmem [region];
            saved[3] = readmemd[region];
         }
         map_region_r(region, read_rdram_guardedb, read_rdram_guardedh,
               read_rdram_guarded, read_rdram_guardedd);
      }
      else
      {
#ifdef DBG
         if (saved_writemem[region] != NULL)
         {
            saved[0] = saved_writememb[region];
            saved[1] = saved_writememh[region];
            saved[2] = saved_writemem [region];
            saved[3] = saved_writememd[region];
         }
         else
#endif
         {
            saved[0] = writememb[region];
            saved[1] = writememh[region];
            saved[2] = writemem [region];
            saved[3] = writememd[region];
         }
         map_region_w(region, write_rdram_guardedb, write_rdram_guardedh,
               write_rdram_guarded, write_rdram_guardedd);
         /* Stores are routed whenever loads are, and frame-buffer tracking
          * replaces both, so the store handlers tell for either. */
         guard_over_plain[bank] = saved[0] == write_rdramb && (!seg || guard_over_plain[bank]);
      }
   }
}

#define R(x) read_ ## x ## b, read_ ## x ## h, read_ ## x, read_ ## x ## d
#define W(x) write_ ## x ## b, write_ ## x ## h, write_ ## x, write_ ## x ## d
#define RW(x) R(x), W(x)

static void drop_code_under_rdp_output(uint32_t address, uint32_t length)
{
   invalidate_r4300_physical_range(address, length);
}

void poweron_memory(void)
{
   int i;
   int rom_regions;

   /* Accepted RDP work was completed by the renderer's power-on; restore any
    * routed banks before the map is rebuilt below. */
   rdram_guard_set_bank_router(route_rdram_bank);
   rdram_guard_set_output_hook(drop_code_under_rdp_output);
   rdram_guard_set_memory(g_dev.ri.rdram.dram);
   rdram_guard_retire();

#ifdef DBG
   memset(saved_readmem, 0, 0x10000*sizeof(saved_readmem[0]));
   memset(saved_writemem, 0, 0x10000*sizeof(saved_writemem[0]));
#endif

   /* clear mappings */
   for (i = 0; i < 0x10000; ++i)
   {
      map_region(i, M64P_MEM_NOMEM, RW(nomem));
   }

   /* map RDRAM */
   for (i = 0; i< 0x80; ++i)
   {
      map_region(0x8000+i, M64P_MEM_RDRAM, RW(rdram));
      map_region(0xa000+i, M64P_MEM_RDRAM, RW(rdram));
   }

   for(i = 0x80; i < 0x3f0; ++i)
   {
      map_region(0x8000+i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xa000+i, M64P_MEM_NOTHING, RW(nothing));
   }

   /* map RDRAM registers */
   map_region(0x83f0, M64P_MEM_RDRAMREG, RW(rdramreg));
   map_region(0xa3f0, M64P_MEM_RDRAMREG, RW(rdramreg));
   for(i = 1; i < 0x10; ++i)
   {
      map_region(0x83f0+i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xa3f0+i, M64P_MEM_NOTHING, RW(nothing));
   }

   /* map RSP memory */
   map_region(0x8400, M64P_MEM_RSPMEM, RW(rspmem));
   map_region(0xa400, M64P_MEM_RSPMEM, RW(rspmem));
   for (i=0x1; i<0x4; i++)
   {
      map_region(0x8400+i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xa400+i, M64P_MEM_NOTHING, RW(nothing));
   }

   /* map RSP registers (1) */
   map_region(0x8404, M64P_MEM_RSPREG, RW(rspreg));
   map_region(0xa404, M64P_MEM_RSPREG, RW(rspreg));
   for (i=0x5; i<0x8; i++)
   {
      map_region(0x8400+i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xa400+i, M64P_MEM_NOTHING, RW(nothing));
   }

   /* map RSP registers (2) */
   map_region(0x8408, M64P_MEM_RSP, RW(rspreg2));
   map_region(0xa408, M64P_MEM_RSP, RW(rspreg2));

   for(i = 0x9; i < 0x10; ++i)
   {
      map_region(0x8400+i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xa400+i, M64P_MEM_NOTHING, RW(nothing));
   }

   /* map DPC registers */
   map_region(0x8410, M64P_MEM_DP, RW(dp));
   map_region(0xa410, M64P_MEM_DP, RW(dp));
   for(i = 1; i < 0x10; ++i)
   {
      map_region(0x8410+i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xa410+i, M64P_MEM_NOTHING, RW(nothing));
   }

   map_region(0x8420, M64P_MEM_DPS, RW(dps));
   map_region(0xa420, M64P_MEM_DPS, RW(dps));
   for(i = 1; i < 0x10; ++i)
   {
      map_region(0x8420+i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xa420+i, M64P_MEM_NOTHING, RW(nothing));
   }

   /* map MI registers */
   map_region(0x8430, M64P_MEM_MI, RW(mi));
   map_region(0xa430, M64P_MEM_MI, RW(mi));

   for(i = 1; i < 0x10; ++i)
   {
      map_region(0x8430+i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xa430+i, M64P_MEM_NOTHING, RW(nothing));
   }

   /* map VI registers */
   map_region(0x8440, M64P_MEM_VI, RW(vi));
   map_region(0xa440, M64P_MEM_VI, RW(vi));
   for(i = 1; i < 0x10; ++i)
   {
      map_region(0x8440+i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xa440+i, M64P_MEM_NOTHING, RW(nothing));
   }

   /* map AI registers */
   map_region(0x8450, M64P_MEM_AI, RW(ai));
   map_region(0xa450, M64P_MEM_AI, RW(ai));

   for(i = 1; i < 0x10; ++i)
   {
      map_region(0x8450+i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xa450+i, M64P_MEM_NOTHING, RW(nothing));
   }

   /* map PI registers */

   map_region(0x8460, M64P_MEM_PI, RW(pi));
   map_region(0xa460, M64P_MEM_PI, RW(pi));
   for(i = 1; i < 0x10; ++i)
   {
      map_region(0x8460+i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xa460+i, M64P_MEM_NOTHING, RW(nothing));
   }

   /* map RI registers */
   map_region(0x8470, M64P_MEM_RI, RW(ri));
   map_region(0xa470, M64P_MEM_RI, RW(ri));
   for(i = 1; i < 0x10; ++i)
   {
      map_region(0x8470+i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xa470+i, M64P_MEM_NOTHING, RW(nothing));
   }

    /* map SI registers */
   map_region(0x8480, M64P_MEM_SI, RW(si));
   map_region(0xa480, M64P_MEM_SI, RW(si));
   for(i = 0x481; i < 0x500; ++i)
   {
      map_region(0x8000+i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xa000+i, M64P_MEM_NOTHING, RW(nothing));
   }

   /* map DD registers */
   map_region(0x8500, M64P_MEM_DD, RW(dd));
   map_region(0xa500, M64P_MEM_DD, RW(dd));
   for(i = 0x501; i < 0x600; ++i)
   {
      map_region(0x8000+i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xa000+i, M64P_MEM_NOTHING, RW(nothing));
   }

   /* map DD IPL ROM */
   for (i = 0x600; i < 0x640; ++i)
   {
      map_region(0x8000 + i, M64P_MEM_DD, R(ddipl), W(nothing));
      map_region(0xa000 + i, M64P_MEM_DD, R(ddipl), W(nothing));
   }
   for (i = 0x640; i < 0x800; ++i)
   {
      map_region(0x8000 + i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xa000 + i, M64P_MEM_NOTHING, RW(nothing));
   }

   /* map flashram/sram */
   if (g_dev.pi.save_chip == SAVE_CHIP_SRAM)
   {
      map_region(0x8800, M64P_MEM_FLASHRAMSTAT, RW(pi_sram));
      map_region(0xa800, M64P_MEM_FLASHRAMSTAT, RW(pi_sram));
      map_region(0x8801, M64P_MEM_FLASHRAMSTAT, RW(pi_sram));
      map_region(0xa801, M64P_MEM_FLASHRAMSTAT, RW(pi_sram));
   }
   else
   {
      map_region(0x8800, M64P_MEM_FLASHRAMSTAT, R(pi_flashram_status), W(nothing));
      map_region(0xa800, M64P_MEM_FLASHRAMSTAT, R(pi_flashram_status), W(nothing));
      map_region(0x8801, M64P_MEM_NOTHING, R(nothing), W(pi_flashram_command));
      map_region(0xa801, M64P_MEM_NOTHING, R(nothing), W(pi_flashram_command));
   }
   for(i = 0x802; i < 0x1000; ++i)
   {
      map_region(0x8000+i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xa000+i, M64P_MEM_NOTHING, RW(nothing));
   }

   /* map cart ROM */

   /* Every 64 KiB region holding any ROM byte is ROM, including a last one
    * the ROM only partly fills (libdragon places its filesystem at the end of
    * the ROM and reads it directly); read_cart_rom bounds the read to the
    * ROM. Uncached stores of any width reach the cartridge bus
    * (pi/cart_rom.c), also past the end of the ROM. */
   rom_regions = (int)((g_dev.pi.cart_rom.rom_size + 0xffff) >> 16);
   if (rom_regions > 0xfc0)
      rom_regions = 0xfc0;
   for(i = 0; i < rom_regions; ++i)
   {
      map_region(0x9000+i, M64P_MEM_ROM, R(rom), W(nothing));
      map_region(0xb000+i, M64P_MEM_ROM, R(rom), W(rom));
   }
   for(i = rom_regions; i < 0xfc0; ++i)
   {
      map_region(0x9000+i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xb000+i, M64P_MEM_NOTHING,
            read_cart_unmappedb, read_cart_unmappedh, read_cart_unmapped_word, read_cart_unmappedd,
            W(rom));
   }

   /* IS-Viewer debug output, only when asked for (see pi/is_viewer.h). */
   if (is_viewer_requested(g_dev.pi.cart_rom.rom_size))
   {
      const uint16_t region = (uint16_t)(IS_VIEWER_ADDR >> 16);
      map_region(0x9000 + (region & 0xfff), M64P_MEM_NOTHING,
            read_is_viewerb, read_is_viewerh, read_is_viewer_word, read_is_viewerd,
            write_nothingb, write_nothingh, write_is_viewer_word, write_nothingd);
      map_region(0xb000 + (region & 0xfff), M64P_MEM_NOTHING,
            read_is_viewerb, read_is_viewerh, read_is_viewer_word, read_is_viewerd,
            write_nothingb, write_nothingh, write_is_viewer_word, write_nothingd);
      DebugMessage(M64MSG_INFO, "IS-Viewer debug output enabled at 0x%08x", IS_VIEWER_ADDR);
   }

   /* map PIF RAM */
   map_region(0x9fc0, M64P_MEM_PIF, RW(pif));
   map_region(0xbfc0, M64P_MEM_PIF, RW(pif));
   for(i = 0xfc1; i < 0x1000; ++i)
   {
      map_region(0x9000+i, M64P_MEM_NOTHING, RW(nothing));
      map_region(0xb000+i, M64P_MEM_NOTHING, RW(nothing));
   }
}

static void map_region_t(uint16_t region, int type)
{
#ifdef DBG
   memtype[region] = type;
#else
   (void)region;
   (void)type;
#endif
}

static void map_region_r(uint16_t region,
 void (*read8)(void),
 void (*read16)(void),
 void (*read32)(void),
 void (*read64)(void))
{
#ifdef DBG
   if (lookup_breakpoint(((uint32_t)region << 16), 0x10000,
            M64P_BKP_FLAG_ENABLED | M64P_BKP_FLAG_READ) != -1)
   {
      saved_readmemb[region] = read8;
      saved_readmemh[region] = read16;
      saved_readmem [region] = read32;
      saved_readmemd[region] = read64;
      readmemb[region] = readmemb_with_bp_checks;
      readmemh[region] = readmemh_with_bp_checks;
      readmem [region] = readmem_with_bp_checks;
      readmemd[region] = readmemd_with_bp_checks;
   }
   else
#endif
   {
      readmemb[region] = read8;
      readmemh[region] = read16;
      readmem [region] = read32;
      readmemd[region] = read64;
   }
}

void map_region_w(uint16_t region,
 void (*write8)(void),
 void (*write16)(void),
 void (*write32)(void),
 void (*write64)(void))
{
#ifdef DBG
   if (lookup_breakpoint(((uint32_t)region << 16), 0x10000,
            M64P_BKP_FLAG_ENABLED | M64P_BKP_FLAG_WRITE) != -1)
   {
      saved_writememb[region] = write8;
      saved_writememh[region] = write16;
      saved_writemem [region] = write32;
      saved_writememd[region] = write64;
      writememb[region] = writememb_with_bp_checks;
      writememh[region] = writememh_with_bp_checks;
      writemem [region] = writemem_with_bp_checks;
      writememd[region] = writememd_with_bp_checks;
   }
   else
#endif
   {
      writememb[region] = write8;
      writememh[region] = write16;
      writemem [region] = write32;
      writememd[region] = write64;
   }
}

void map_region(uint16_t region,
      int type,
 void (*read8)(void),
 void (*read16)(void),
 void (*read32)(void),
 void (*read64)(void),
 void (*write8)(void),
 void (*write16)(void),
 void (*write32)(void),
 void (*write64)(void))
{
   map_region_t(region, type);
   map_region_r(region, read8, read16, read32, read64);
   map_region_w(region, write8, write16, write32, write64);
}

enum memory_handler_kind memory_handler_kind(void (*handler)(void))
{
   if (handler == read_rdram || handler == read_rdramb || handler == read_rdramh
         || handler == read_rdramd || handler == write_rdram || handler == write_rdramb
         || handler == write_rdramh || handler == write_rdramd)
      return MEMORY_HANDLER_RDRAM;
   /* A guard wrapper waits for RDP work, then runs the handler it replaced at
    * `address`: it is of that handler's kind. */
   if (handler == read_rdram_guarded || handler == read_rdram_guardedb
         || handler == read_rdram_guardedh || handler == read_rdram_guardedd)
      return memory_handler_kind(guard_saved(1)[0]);
   if (handler == write_rdram_guarded || handler == write_rdram_guardedb
         || handler == write_rdram_guardedh || handler == write_rdram_guardedd)
      return memory_handler_kind(guard_saved(0)[0]);
   if (handler == read_mi || handler == read_mib || handler == read_mih || handler == read_mid
         || handler == write_mi || handler == write_mib || handler == write_mih || handler == write_mid)
      return MEMORY_HANDLER_MI;
   if (handler == read_nomem || handler == read_nomemb || handler == read_nomemh
         || handler == read_nomemd || handler == write_nomem || handler == write_nomemb
         || handler == write_nomemh || handler == write_nomemd)
      return MEMORY_HANDLER_MAPPED;
   return MEMORY_HANDLER_OTHER;
}

/* Never written: its words are what fast_mem_access gives where nothing
 * answers. */
uint32_t empty_memory[EMPTY_MEMORY_WORDS];

uint32_t *fast_mem_access(uint32_t address)
{
   /* This code is performance critical, specially on pure interpreter mode:
    * RDRAM is tested first, and only the last cases are bounded. */
   if ((address & 0xc0000000) != 0x80000000)
      address = virtual_to_physical_address(&g_dev.r4300, address, 2);

   address &= UINT32_C(0x1ffffffc);

   if (address < RDRAM_MAX_SIZE)
   {
      /* A fetch reads RDRAM like a load: the instruction and its delay slot
       * must hold what the RDP wrote before them. */
      if (rdram_guard_page[address >> RDRAM_GUARD_PAGE_SHIFT] & RDRAM_GUARD_PAGE_OUTPUT)
         rdram_guard_before_dma_read(address, 8);
      return (uint32_t*)((uint8_t*)g_dev.ri.rdram.dram + address);
   }
   else if (address >= UINT32_C(0x10000000))
   {
      const uint32_t offset = address - UINT32_C(0x10000000);
      if (g_dev.pi.cart_rom.rom && (size_t)offset + 4 <= g_dev.pi.cart_rom.rom_size)
         return (uint32_t*)((uint8_t*)g_dev.pi.cart_rom.rom + offset);
   }
   else if ((address & UINT32_C(0xffffe000)) == UINT32_C(0x04000000))
   {
      /* The CPU goes to SP memory for code; sync_after_private keeps the RSP
       * from running ahead as long as it stays there. */
      rsp_settle();
      return (uint32_t*)((uint8_t*)g_dev.sp.mem + (address & UINT32_C(0x1ffc)));
   }
   return empty_memory + (address & UINT32_C(0xffc)) / 4;
}

const uint32_t *fetch_page(uint32_t address)
{
   static uint32_t tail[0x1000 / 4];
   const uint32_t *word = fast_mem_access(address);
   const uint8_t *page = (const uint8_t *)word - (address & UINT32_C(0xffc));
   const uint8_t *rom = (const uint8_t *)g_dev.pi.cart_rom.rom;
   const uintptr_t offset = (uintptr_t)word - (uintptr_t)rom;

   if (rom && offset < g_dev.pi.cart_rom.rom_size)
   {
      const size_t left = g_dev.pi.cart_rom.rom_size - (size_t)(page - rom);
      if (left < sizeof(tail))
      {
         memcpy(tail, page, left & ~(size_t)3);
         memset((uint8_t *)tail + (left & ~(size_t)3), 0, sizeof(tail) - (left & ~(size_t)3));
         return tail;
      }
   }
   return (const uint32_t *)page;
}
