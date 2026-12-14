/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - pi_controller.c                                         *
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

#include "../ri/rdram_guard.h"
#include "pi_controller.h"

#define M64P_CORE_PROTOTYPES 1
#include "../api/callbacks.h"
#include "../api/m64p_types.h"
#include "../main/main.h"
#include "../main/device.h"
#include "../memory/memory.h"
#include "../r4300/cp0.h"
#include "../r4300/interrupt.h"
#include "../r4300/cp0_private.h"
#include "../r4300/r4300_core.h"
#include "../ri/rdram_detection_hack.h"
#include "../ri/ri_controller.h"
#include "../ri/safe_rdram.h"
#include "../dd/dd_controller.h"

#include <string.h>

extern int g_rom_size;

int validate_pi_request(struct pi_controller *pi)
{
   /* Legacy overlapping DMAs can leave queued completions after busy clears.
    * A CPU IO event must start with an empty PI queue to retain its identity. */
   if ((pi->regs[PI_STATUS_REG] & (PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY)) ||
       has_interrupt_event(PI_INT))
   {
      static unsigned rejected;
      pi->regs[PI_STATUS_REG] |= PI_STATUS_ERROR;
      ++rejected;
      if (rejected <= 4 || (rejected & (rejected - 1)) == 0)
         DebugMessage(M64MSG_WARNING, "PI request rejected while busy (status=%x)", pi->regs[PI_STATUS_REG]);
      return 0;
   }
   return 1;
}

int pi_finish_io_write(struct pi_controller *pi, uint32_t *latch)
{
   /* Legacy DMA states can have both busy bits; only a CPU write qualifies. */
   if ((pi->regs[PI_STATUS_REG] & (PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY)) != PI_STATUS_IO_BUSY)
      return 0;

   /* validate_pi_request accepted the write with an empty PI queue and no
    * DMA can start while it is pending, so the queued event is its own. */
   *latch = pi->cart_rom.last_write;
   pi->regs[PI_STATUS_REG] &= ~PI_STATUS_IO_BUSY;
   remove_event(PI_INT);
   return 1;
}

static int validate_pi_dma_request(struct pi_controller *pi)
{
   /* Hardware has one bus and no queue: a DMA asked for while the PI is busy
    * sets the error bit and is dropped. */
   if (pi->device_time)
      return validate_pi_request(pi);

   /* Keep existing DMA overlap behavior. An IO-only event belongs to its
    * CPU bus write and must not be replaced by a new DMA. */
   if ((pi->regs[PI_STATUS_REG] & (PI_STATUS_IO_BUSY | PI_STATUS_DMA_BUSY)) != PI_STATUS_IO_BUSY)
      return 1;
   return validate_pi_request(pi);
}

/* The 64DD registers and buffers and the cartridge's save memory answer on
 * domain 2; every other PI address uses domain 1. The split is wired into
 * the PI. */
static int pi_address_in_domain2(uint32_t cart)
{
   return (cart >= 0x05000000 && cart < 0x06000000)
       || (cart >= 0x08000000 && cart < 0x10000000);
}

/* RCP cycles a DMA of `length` bytes at PI address `cart` keeps the bus.
 *
 * The PI moves 16 bits at a time. Each page of 4 << PGS bytes the transfer
 * touches latches its address (LAT + 1 cycles after a fixed 14), each word
 * takes a strobe of PWD + 1 and a release of RLS + 1, and each ROM buffer
 * transfer costs 28 on the RDRAM side. The bus runs for the requested
 * length whatever the device holds there.
 *
 * The register meanings are documented; the fixed terms are fitted to
 * console measurements (n64-systembench's PI DMA rows, which this
 * reproduces within 1% from 128 bytes up). With the timing every
 * commercial header sets (LAT 0x40, PWD 0x12, PGS 7, RLS 3) a cartridge
 * delivers about 5.3 MB/s: 64 KiB take 12.4 ms. */
static uint64_t pi_dma_bus_cycles(const struct pi_controller *pi, uint32_t cart,
      uint32_t length, uint32_t rom_blocks)
{
   const uint32_t *bsd = &pi->regs[pi_address_in_domain2(cart) ? PI_BSD_DOM2_LAT_REG : PI_BSD_DOM1_LAT_REG];
   const uint64_t lat  = bsd[PI_BSD_DOM1_LAT_REG - PI_BSD_DOM1_LAT_REG] & 0xff;
   const uint64_t pwd  = bsd[PI_BSD_DOM1_PWD_REG - PI_BSD_DOM1_LAT_REG] & 0xff;
   const unsigned pgs  = bsd[PI_BSD_DOM1_PGS_REG - PI_BSD_DOM1_LAT_REG] & 0x0f;
   const uint64_t rls  = bsd[PI_BSD_DOM1_RLS_REG - PI_BSD_DOM1_LAT_REG] & 0x03;
   const uint64_t len  = ((uint64_t)length + 1) & ~UINT64_C(1);
   const uint64_t last = (uint64_t)cart + len - 1;
   const uint64_t pages = (last >> (pgs + 2)) - (cart >> (pgs + 2)) + 1;

   /* Console timings for short ROM reads (n64_pi_dma_test) show a cost
    * even for a single halfword, and a second step at the RDRAM row edge.
    * Charge each buffer once, including a partial last one. Keep the prior
    * tail estimate for devices and directions without those measurements. */
   const uint64_t rdram = rom_blocks ? 28 * rom_blocks : (len / 128) * 28 + (len % 128);
   return pages * (lat + 15) + (len / 2) * (pwd + rls + 2) + rdram;
}

/* IPL3's load of the boot segment (1 MiB from just past the boot code, on
 * the cartridge or the 64DD IPL ROM), started while an RSP program runs.
 *
 * The CIC x105 boot code starts an RSP program just before this load. The
 * program takes the SP semaphore and polls it, giving up after 2^21 passes of
 * a four-instruction loop; the boot code releases the semaphore when the load
 * is done, and the program then hashes the start of the boot segment. Games
 * that check what it leaves behind (Donkey Kong 64, Banjo-Tooie) do not start
 * if it gives up.
 *
 * On a console the wait outlasts the load (about 11.0 against 9.3 million
 * Count: the taken branch and the MFC0 result used at once stall the RSP's
 * pipeline, seven cycles a pass). This core gives the RSP no clock: a task
 * runs inside the store that starts it, a polling task yields after 4096
 * semaphore reads, and one that leaves interrupt-on-break clear, as this one
 * does, gets its next 4096 a fixed 1000 Count later. Its patience is then
 * half a million Count, a twentieth of a console's, so this one load keeps
 * the short duration the core has always given it and finishes first, as on
 * a console. Every other DMA, and the same load with the RSP halted (every
 * other boot code), takes its bus time. This goes when the RSP's wait loop
 * is timed. */
static int ipl3_boot_load_beside_rsp(const struct pi_controller *pi)
{
   const uint32_t cart = pi->regs[PI_CART_ADDR_REG];

   return (cart == 0x10001000 || cart == 0x06001000)
      && (pi->regs[PI_WR_LEN_REG] & 0xFFFFFF) == 0xFFFFF
      && !(g_dev.sp.regs[SP_STATUS_REG] & SP_STATUS_HALT);
}

/* The main line's duration for that load, one Count per 8 bytes of 1 MiB,
 * written in RCP cycles. */
enum { IPL3_BOOT_LOAD_CYCLES = 174762 };

/* RCP cycles the DMA the registers now describe keeps the bus. `length_reg`
 * is PI_RD_LEN_REG or PI_WR_LEN_REG. Taken when the DMA is requested, before
 * the transfer advances the address registers. */
static uint64_t pi_dma_cycles(const struct pi_controller *pi, unsigned int length_reg, uint32_t rom_blocks)
{
   if (length_reg == PI_WR_LEN_REG && ipl3_boot_load_beside_rsp(pi))
      return IPL3_BOOT_LOAD_CYCLES;
   return pi_dma_bus_cycles(pi, pi->regs[PI_CART_ADDR_REG],
         (pi->regs[length_reg] & 0xFFFFFF) + 1, rom_blocks);
}

/* Schedules a DMA's completion: after its bus time, or after the fixed
 * duration the main line gives this path. The data has already moved: RDRAM
 * (or the device) holds all of it from the start, which never withholds a
 * byte hardware would have delivered by then. */
static void schedule_pi_dma_end(const struct pi_controller *pi, uint64_t bus_cycles, uint32_t legacy_count)
{
   cp0_update_count();
   if (pi->device_time)
      schedule_event(PI_INT, mclock_from_rcp(bus_cycles));
   else
      add_interrupt_event(PI_INT, legacy_count);
}

/* Copies data from the PI into RDRAM */
static void dma_pi_read(struct pi_controller *pi)
{
   uint64_t bus_cycles;
   uint32_t length, i;
   uint32_t dram_address;
   uint32_t rom_address;
   const uint8_t* dram;
   uint8_t* rom;

   if (!validate_pi_dma_request(pi))
      return;
   bus_cycles = pi_dma_cycles(pi, PI_RD_LEN_REG, 0);

   /* Every RDRAM-to-cartridge path below reads at most this span. */
   rdram_guard_before_dma_read(pi->regs[PI_DRAM_ADDR_REG], (pi->regs[PI_RD_LEN_REG] & 0xFFFFFF) + 1);

   /* XXX: end of domain is wrong ? */
   if (pi->regs[PI_CART_ADDR_REG] >= 0x05000000 && pi->regs[PI_CART_ADDR_REG] < 0x06000000)
   {
      //64DD BUFFER WRITES
      length = (pi->regs[PI_RD_LEN_REG] & 0xFFFFFF) + 1;
      i = (pi->regs[PI_CART_ADDR_REG] - 0x05000000) & 0x1FFFFFF;

      if (pi->regs[PI_CART_ADDR_REG] == 0x05000400)
      {
         //SECTOR BUFFER
         i -= 0x400;
         length = (i + length) > 0x100 ? (0x100 - i) : length;
         rom_address = (pi->regs[PI_CART_ADDR_REG] - 0x05000400) & 0x3fffff;
         rom = g_dev.dd.sec_buf;
      }
      else
      {
         pi->regs[PI_STATUS_REG] |= 1;
         schedule_pi_dma_end(pi, bus_cycles, 0x1000);
         return;
      }

      /* Check the start before subtracting, including savestate values. */
      dram_address = pi->regs[PI_DRAM_ADDR_REG];
      if (dram_address >= pi->ri->rdram.dram_size)
         length = 0;
      else if (length > pi->ri->rdram.dram_size - dram_address)
         length = (uint32_t)(pi->ri->rdram.dram_size - dram_address);

      dram_address = pi->regs[PI_DRAM_ADDR_REG];
      dram = (uint8_t*)pi->ri->rdram.dram;

      for (i = 0; i < length; ++i)
      {
         const unsigned int rom_i = (rom_address + i) ^ S8;
         if (rom_i >= sizeof(g_dev.dd.sec_buf)) continue;
         rom[rom_i] = rdram_safe_read_byte(dram, (dram_address + i) ^ S8);
      }
   }
   else if (pi->regs[PI_CART_ADDR_REG] >= 0x08000000
         && pi->regs[PI_CART_ADDR_REG] < 0x08010000)
   {
      if (pi->use_flashram != 1)
      {
         dma_write_sram(pi);
         pi->use_flashram = -1;
      }
      else
      {
         dma_write_flashram(pi);
      }
   }
   else
   {
      DebugMessage(M64MSG_WARNING, "Unknown dma read at 0x%08X in dma_pi_read()", pi->regs[PI_CART_ADDR_REG]);
   }

   /* Mark DMA as busy */
   pi->regs[PI_STATUS_REG] |= PI_STATUS_DMA_BUSY;

   schedule_pi_dma_end(pi, bus_cycles, 0x1000);
}

/* Duration of a ROM-to-RDRAM DMA, in Count units. This is the length the
 * core has always used (the requested length clipped to the ROM and to
 * 8 MiB of RDRAM, one Count per 8 bytes); it does not model PI bus timing. */
static uint32_t legacy_rom_dma_duration(const struct pi_controller *pi,
      size_t rom_size, uint32_t rom_base, uint32_t offset_mask)
{
   uint32_t length = (pi->regs[PI_WR_LEN_REG] & 0xFFFFFE) + 2;
   uint32_t i      = (pi->regs[PI_CART_ADDR_REG] - rom_base) & offset_mask;

   length = (i + length) > rom_size ? (uint32_t)(rom_size - i) : length;
   length = (pi->regs[PI_DRAM_ADDR_REG] + length) > 0x7FFFFF ?
      (0x7FFFFF - pi->regs[PI_DRAM_ADDR_REG]) : length;
   return length / 8;
}

static void invalidate_rdram_span(uint32_t start, uint32_t end)
{
   if (start >= 0x800000 || end <= start)
      return;
   if (end > 0x800000)
      end = 0x800000;
   /* Whole words at both aliases: a misaligned first block starts inside one. */
   invalidate_r4300_physical_range(start, end - start);
}

/* Copies ROM (cartridge or 64DD IPL) into RDRAM as the PI does.
 *
 * The PI reads the cartridge a halfword at a time into a 128-byte buffer and
 * writes RDRAM a block at a time. A block is at most 128 bytes counted from
 * the 8-byte-aligned RDRAM address below its start, and never crosses a
 * 2 KiB RDRAM row. With a misaligned start (m = RDRAM address & 7) the first
 * block reads its full length from the cartridge but writes m bytes fewer,
 * dropping the last m bytes it read. A first block shorter than 127 - m
 * writes exactly the requested bytes; every other block writes whole
 * halfwords. After each block the RDRAM address rounds up to 8. If the row
 * end cut the first block below 8 bytes, the second block is also m bytes
 * short. PI_CART_ADDR and PI_DRAM_ADDR end up after the last block.
 *
 * These rules reproduce n64-systemtest's hardware-checked cart_memory DMA
 * results. Bytes whose source lies outside the ROM are not written, as
 * before. */
static void rom_to_rdram_dma(struct pi_controller *pi, const uint8_t *rom,
      size_t rom_size, uint32_t rom_base, uint32_t offset_mask)
{
   const uint32_t start_cart = pi->regs[PI_CART_ADDR_REG];
   const uint32_t start_dram = pi->regs[PI_DRAM_ADDR_REG] & 0xFFFFFF;
   const uint32_t duration   = legacy_rom_dma_duration(pi, rom_size, rom_base, offset_mask);
   uint64_t bus_cycles;
   uint32_t blocks           = 0;
   uint8_t *dram             = (uint8_t*)pi->ri->rdram.dram;
   uint32_t cart             = start_cart;
   uint32_t dram_address     = start_dram;
   uint32_t remaining        = (pi->regs[PI_WR_LEN_REG] & 0xFFFFFF) + 1;
   uint32_t max_block        = 128;
   uint32_t written_end      = start_dram;  /* past the last byte written; not wrapped */
   int first_block           = 1;

   while (remaining > 0)
   {
      const uint32_t misalign = dram_address & 7;
      const uint32_t row_left = 0x800 - (dram_address & 0x7FF);
      const uint32_t block    = (max_block - misalign) < row_left ? (max_block - misalign) : row_left;
      const uint32_t chunk    = remaining < block ? remaining : block;
      const uint32_t read     = (chunk + 1) & ~UINT32_C(1);
      uint32_t written = 0;
      uint32_t i;

      if (chunk > misalign)
         written = (first_block && chunk < 127 - misalign) ?
            chunk - misalign : ((chunk - misalign + 1) & ~UINT32_C(1));

      /* Each block is ordered against RDP work still in flight before its
       * bytes land (ri/rdram_guard.h). */
      if (written)
         rdram_guard_before_dma(dram_address & 0xFFFFFF, written);
      for (i = 0; i < written; ++i)
      {
         const uint32_t rom_index = ((cart + i - rom_base) & offset_mask) ^ S8;
         if (rom != NULL && rom_index < rom_size)
            rdram_safe_write_byte(dram, ((dram_address + i) & 0xFFFFFF) ^ S8, rom[rom_index]);
      }
      if (written)
         written_end = dram_address + written;

      ++blocks;
      cart         += read;
      remaining     = read < remaining ? remaining - read : 0;
      dram_address  = (dram_address + written + 7) & ~UINT32_C(7);
      max_block     = row_left < 8 ? 128 - misalign : 128;
      first_block   = 0;
   }

   /* Only the bytes written, not the padding the address register also
    * skips. written_end is not wrapped: a span past 16 MiB continued at 0. */
   invalidate_rdram_span(start_dram, written_end < 0x1000000 ? written_end : 0x1000000);
   if (written_end > 0x1000000)
      invalidate_rdram_span(0, written_end - 0x1000000);

   /* HACK: monitor PI DMA to trigger RDRAM size detection
    * hack just before initial cart ROM loading. */
   if (start_cart == 0x10001000 || start_cart == 0x06001000)
      force_detected_rdram_size_hack();

   bus_cycles = pi_dma_cycles(pi, PI_WR_LEN_REG, blocks);
   pi->regs[PI_CART_ADDR_REG] = cart;
   pi->regs[PI_DRAM_ADDR_REG] = dram_address & 0xFFFFFF;

   /* mark both DMA and IO as busy */
   pi->regs[PI_STATUS_REG] |= PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY;

   schedule_pi_dma_end(pi, bus_cycles, duration);
}

/* Copies data from the PI into RDRAM. */
static void dma_pi_write(struct pi_controller *pi)
{
   uint64_t bus_cycles;
   uint32_t length, i;
   uint32_t dram_address;
   uint32_t rom_address;
   size_t buffer_size;
   uint8_t* dram;
   const uint8_t* rom;

   if (!validate_pi_dma_request(pi))
      return;
   bus_cycles = pi_dma_cycles(pi, PI_WR_LEN_REG, 0);

   if (pi->regs[PI_CART_ADDR_REG] < 0x10000000 && !(pi->regs[PI_CART_ADDR_REG] >= 0x06000000 && pi->regs[PI_CART_ADDR_REG] < 0x08000000))
   {
      /* XXX: end of domain is wrong ? */
      if (pi->regs[PI_CART_ADDR_REG] >= 0x08000000 && pi->regs[PI_CART_ADDR_REG] < 0x08010000)
      {
         if (pi->use_flashram != 1)
         {
            dma_read_sram(pi);
            pi->use_flashram = -1;
         }
         else
         {
            dma_read_flashram(pi);
         }
      }
      else if (pi->regs[PI_CART_ADDR_REG] >= 0x05000000 && pi->regs[PI_CART_ADDR_REG] < 0x06000000)
      {
         /* 64DD REG/BUFFER */
         length = (pi->regs[PI_WR_LEN_REG] & 0xFFFFFF) + 1;
         i = (pi->regs[PI_CART_ADDR_REG] - 0x05000000) & 0x1FFFFFF;

         if (pi->regs[PI_CART_ADDR_REG] == 0x05000400)
         {
            /* SECTOR BUFFER */
            i -= 0x400;
            length = (i + length) > 0x100 ? (0x100 - i) : length;
            rom_address = (pi->regs[PI_CART_ADDR_REG] - 0x05000400) & 0x3fffff;
            rom = g_dev.dd.sec_buf;
            buffer_size = sizeof(g_dev.dd.sec_buf);
         }
         else if (pi->regs[PI_CART_ADDR_REG] == 0x05000000)
         {
            /* C2 BUFFER */
            rom_address = (pi->regs[PI_CART_ADDR_REG] - 0x05000000) & 0x3fffff;
            length      = (i + length) > 0x400 ? (0x400 - i) : length;
            rom         = g_dev.dd.c2_buf;
            buffer_size = sizeof(g_dev.dd.c2_buf);
         }
         else
         {
            /* mark both DMA and IO as busy */
            pi->regs[PI_STATUS_REG] |=
               PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY;

            schedule_pi_dma_end(pi, bus_cycles, length / 8);

            return;
         }

         /* Check the start before subtracting, including savestate values. */
         dram_address = pi->regs[PI_DRAM_ADDR_REG];
         if (dram_address >= pi->ri->rdram.dram_size)
            length = 0;
         else if (length > pi->ri->rdram.dram_size - dram_address)
            length = (uint32_t)(pi->ri->rdram.dram_size - dram_address);

         dram_address = pi->regs[PI_DRAM_ADDR_REG];
         dram = (uint8_t*)pi->ri->rdram.dram;
         rdram_guard_before_dma(dram_address, length);

         for (i = 0; i < length; ++i)
         {
            const unsigned int rom_i = (rom_address + i) ^ S8;
            rdram_safe_write_byte(dram, (dram_address + i) ^ S8, (rom_i < buffer_size) ? rom[rom_i] : 0u);
         }

         invalidate_rdram_dma(dram_address, length);
      }
      else
      {
#if 0
         DebugMessage(M64MSG_WARNING, "Unknown dma write 0x%" PRIX32 " in dma_pi_write()", pi->regs[PI_CART_ADDR_REG]);
#endif
      }

      /* mark both DMA and IO as busy */
      pi->regs[PI_STATUS_REG] |=
         PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY;

      schedule_pi_dma_end(pi, bus_cycles, (pi->regs[PI_WR_LEN_REG] * 63) / 25);

      return;
   }

   /* XXX: why need special treatment ? */
   if (pi->regs[PI_CART_ADDR_REG] >= 0x1fc00000) /* for paper mario */
   {
      /* mark DMA as busy */
      pi->regs[PI_STATUS_REG] |= PI_STATUS_DMA_BUSY;

      schedule_pi_dma_end(pi, bus_cycles, 0x1000);

      return;
   }

   if (pi->regs[PI_CART_ADDR_REG] >= 0x06000000 && pi->regs[PI_CART_ADDR_REG] < 0x08000000)
      rom_to_rdram_dma(pi, pi->dd_rom.rom, pi->dd_rom.rom_size, 0x06000000, 0x1FFFFFF);
   else
      rom_to_rdram_dma(pi, pi->cart_rom.rom, pi->cart_rom.rom_size, 0x10000000, 0x3FFFFFF);
}

void init_pi(struct pi_controller* pi,
                uint8_t *rom, size_t rom_size,
                uint8_t *ddrom, size_t ddrom_size,
                void* flashram_user_data, void (*flashram_save)(void*), uint8_t* flashram_data,
                void* sram_user_data, void (*sram_save)(void*), uint8_t* sram_data,
                struct r4300_core* r4300,
                struct ri_controller *ri)
{
   init_cart_rom(&pi->cart_rom, rom, rom_size);
   init_dd_rom(&pi->dd_rom, ddrom, ddrom_size);
   init_flashram(&pi->flashram, flashram_user_data, flashram_save, flashram_data);
   init_sram(&pi->sram, sram_user_data, sram_save, sram_data);

   pi->use_flashram = 0;

   pi->r4300 = r4300;
   pi->ri    = ri;
}

/* Initializes the PI. */
void poweron_pi(struct pi_controller* pi)
{
    memset(pi->regs, 0, PI_REGS_COUNT*sizeof(uint32_t));

    poweron_cart_rom(&pi->cart_rom);
    poweron_dd_rom(&pi->dd_rom);
    poweron_flashram(&pi->flashram);
    poweron_is_viewer(&pi->is_viewer);

}

/* Reads a word from the PI MMIO register space. */
int read_pi_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct pi_controller* pi = (struct pi_controller*)opaque;
    uint32_t reg             = PI_REG(address);

    *value                   = (reg < PI_REGS_COUNT) ? pi->regs[reg] : 0u;

    /* Bit 3 reports the PI interrupt latch: DMA completion sets it and only
     * a PI_STATUS clear-interrupt write drops it. MI_INTR already holds that
     * latch (and is saved), so derive the bit instead of duplicating state. */
    if (reg == PI_STATUS_REG && (pi->r4300->mi.regs[MI_INTR_REG] & MI_INTR_PI))
        *value |= PI_STATUS_INTERRUPT;

    return 0;
}

/* The length registers do not keep the length written to them: once a DMA
 * has run they read back a value left by the PI's 128-byte block buffer.
 *
 * PI_WR_LEN (PI to RDRAM) reads 0x7F, except when the whole transfer fits
 * in one block of at most 8 bytes; it then reads 0x7F minus the RDRAM
 * misalignment (the start address's low 3 bits). The first block ends at the
 * 2 KiB RDRAM row, so a short transfer that crosses a row takes two blocks
 * and reads 0x7F; later blocks start 8-byte aligned. n64_pi_dma_test's
 * hardware dumps (misalignments 0 to 6, lengths 1 to 383, up to the row
 * end) all follow this. n64brew states it for transfers "smaller than 8
 * bytes", but the dumps include exactly 8.
 *
 * PI_RD_LEN (RDRAM to PI) reads 0x7F; n64brew reports that much and no
 * hardware test here checks it.
 *
 * The core moves the data when the DMA is requested and the address
 * registers already hold their end values from then on; the length
 * registers follow them. Neither changes when the DMA ends. */
enum { PI_LEN_AFTER_DMA = 0x7F };

static uint32_t pi_wr_len_after_dma(uint32_t dram_address, uint32_t wr_len)
{
   const uint32_t length   = (wr_len & 0xFFFFFF) + 1;
   const uint32_t row_left = 0x800 - (dram_address & 0x7FF);

   return (length <= 8 && length <= row_left) ?
      PI_LEN_AFTER_DMA - (dram_address & 7) : PI_LEN_AFTER_DMA;
}

/* Starts the DMA a length write asks for and returns whether it ran. The PI
 * drops a request it cannot take by setting PI_STATUS_ERROR
 * (validate_pi_request); the bit is cleared for the call so a drop shows even
 * when an earlier one set it, and put back after. A dropped request keeps the
 * written length, as before. */
static int pi_start_dma(struct pi_controller *pi, void (*dma)(struct pi_controller*))
{
   const uint32_t earlier_error = pi->regs[PI_STATUS_REG] & PI_STATUS_ERROR;
   int dropped;

   pi->regs[PI_STATUS_REG] &= ~PI_STATUS_ERROR;
   dma(pi);
   dropped = (pi->regs[PI_STATUS_REG] & PI_STATUS_ERROR) != 0;
   pi->regs[PI_STATUS_REG] |= earlier_error;
   return !dropped;
}

/* writes a word to the PI MMIO register space. */
int write_pi_regs(void* opaque, uint32_t address,
      uint32_t value, uint32_t mask)
{
   struct pi_controller* pi = (struct pi_controller*)opaque;
   uint32_t reg             = PI_REG(address);

   switch (reg)
   {
      case PI_DRAM_ADDR_REG:
         /* PI exposes a 24-bit, halfword-aligned RDRAM address. */
         pi->regs[reg] = MASKED_WRITE(&pi->regs[reg], value, mask) & 0x00fffffe;
         return 0;

      case PI_CART_ADDR_REG:
      {
         if (value == 0x05000000)
         {
            g_dev.dd.regs[ASIC_CMD_STATUS] &= ~0x1C000000;
            dd_pi_test();
         }
         else if (value == 0x05000400)
         {
            g_dev.dd.regs[ASIC_CMD_STATUS] &= ~0x4C000000;
            dd_pi_test();
         }
         pi->regs[reg] = MASKED_WRITE(&pi->regs[reg], value, mask) & 0xfffffffeu;
         return 0;
      }
      case PI_RD_LEN_REG:
         pi->regs[PI_RD_LEN_REG] = MASKED_WRITE(&pi->regs[PI_RD_LEN_REG], value, mask);
         if (pi_start_dma(pi, dma_pi_read))
            pi->regs[PI_RD_LEN_REG] = PI_LEN_AFTER_DMA;
         return 0;

      case PI_WR_LEN_REG:
      {
         /* The transfer advances PI_DRAM_ADDR; the readback uses its start. */
         const uint32_t dram_address = pi->regs[PI_DRAM_ADDR_REG];

         pi->regs[PI_WR_LEN_REG] = MASKED_WRITE(&pi->regs[PI_WR_LEN_REG], value, mask);
         if (pi_start_dma(pi, dma_pi_write))
            pi->regs[PI_WR_LEN_REG] = pi_wr_len_after_dma(dram_address, pi->regs[PI_WR_LEN_REG]);
         return 0;
      }

      case PI_STATUS_REG:
         if (value & mask & PI_STATUS_RESET)
         {
            pi->regs[PI_STATUS_REG] = 0;
            while (has_interrupt_event(PI_INT))
               remove_event(PI_INT);
         }
         if (value & mask & PI_STATUS_CLR_INTR)
            clear_rcp_interrupt(pi->r4300, MI_INTR_PI);
         return 0;

      /* The domain timing registers keep their implemented bits: 8 for
       * latency and pulse width, 4 for page size, 2 for release. */
      case PI_BSD_DOM1_LAT_REG:
      case PI_BSD_DOM1_PWD_REG:
      case PI_BSD_DOM2_LAT_REG:
      case PI_BSD_DOM2_PWD_REG:
         pi->regs[reg] = MASKED_WRITE(&pi->regs[reg], value & 0xff, mask);
         return 0;
      case PI_BSD_DOM1_PGS_REG:
      case PI_BSD_DOM2_PGS_REG:
         pi->regs[reg] = MASKED_WRITE(&pi->regs[reg], value & 0x0f, mask);
         return 0;
      case PI_BSD_DOM1_RLS_REG:
      case PI_BSD_DOM2_RLS_REG:
         pi->regs[reg] = MASKED_WRITE(&pi->regs[reg], value & 0x03, mask);
         return 0;
   }

   if (reg < PI_REGS_COUNT)
       pi->regs[reg] = MASKED_WRITE(&pi->regs[reg], value, mask);

   return 0;
}

void pi_end_of_dma_event(struct pi_controller* pi)
{
   /* A CPU bus write expires without a DMA completion interrupt. */
   if ((pi->regs[PI_STATUS_REG] & (PI_STATUS_IO_BUSY | PI_STATUS_DMA_BUSY)) == PI_STATUS_IO_BUSY)
   {
      pi->regs[PI_STATUS_REG] &= ~PI_STATUS_IO_BUSY;
      return;
   }
   pi->regs[PI_STATUS_REG] &= ~(PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY);
   raise_rcp_interrupt(pi->r4300, MI_INTR_PI);

   if ((pi->regs[PI_CART_ADDR_REG] == 0x05000000) || (pi->regs[PI_CART_ADDR_REG] == 0x05000400))
   {
      dd_update_bm(&g_dev.dd);
   }
}
