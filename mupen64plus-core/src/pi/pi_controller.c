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
#include "../main/rom.h"
#include "../memory/memory.h"
#include "../r4300/cp0.h"
#include "../r4300/interrupt.h"
#include "../r4300/cp0_private.h"
#include "../r4300/r4300_core.h"
#ifdef NEW_DYNAREC
#include "../r4300/r4300.h"
#endif
#include "../ri/rdram_detection_hack.h"
#include "../ri/dma_work.h"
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

static int validate_pi_dma_request(struct pi_controller *pi, unsigned int length_reg)
{
   /* Hardware has one bus and no queue: a DMA asked for while the PI is busy
    * sets the error bit and is dropped. At full speed the existing DMA overlap
    * behaviour stays; only an IO event, which belongs to its CPU bus write, is
    * not replaced by a new DMA. */
   if ((pi->device_time || (pi->regs[PI_STATUS_REG] & (PI_STATUS_IO_BUSY | PI_STATUS_DMA_BUSY)) == PI_STATUS_IO_BUSY)
         && !validate_pi_request(pi))
      return 0;

   /* Last, so that a dropped request takes nothing of the field's share. */
   if (!dma_work_take(pi->ri, (pi->regs[length_reg] & 0xFFFFFF) + 1, 1))
   {
      pi->regs[PI_STATUS_REG] |= PI_STATUS_ERROR;
      return 0;
   }
   return 1;
}

/* The 64DD registers and buffers and the cartridge's save memory answer on
 * domain 2; every other PI address uses domain 1. The split is wired into
 * the PI. */
static int pi_address_in_domain2(uint32_t cart)
{
   return (cart >= 0x05000000 && cart < 0x06000000)
       || (cart >= 0x08000000 && cart < 0x10000000);
}

/* RCP cycles the RDRAM side of one ROM buffer transfer takes. */
enum { PI_ROM_BLOCK_CYCLES = 28 };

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
   /* A ROM load is on domain 1 to its end, also where a 64DD IPL load runs
    * into domain 2's addresses. */
   const int domain2   = !rom_blocks && pi_address_in_domain2(cart);
   const uint32_t *bsd = &pi->regs[domain2 ? PI_BSD_DOM2_LAT_REG : PI_BSD_DOM1_LAT_REG];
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
   const uint64_t rdram = rom_blocks ? PI_ROM_BLOCK_CYCLES * rom_blocks : (len / 128) * 28 + (len % 128);
   return pages * (lat + 15) + (len / 2) * (pwd + rls + 2) + rdram;
}

/* RCP cycles the DMA the registers now describe keeps the bus. `length_reg`
 * is PI_RD_LEN_REG or PI_WR_LEN_REG. Taken when the DMA is requested, before
 * the transfer advances the address registers. */
static uint64_t pi_dma_cycles(const struct pi_controller *pi, unsigned int length_reg, uint32_t rom_blocks)
{
   return pi_dma_bus_cycles(pi, pi->regs[PI_CART_ADDR_REG],
         (pi->regs[length_reg] & 0xFFFFFF) + 1, rom_blocks);
}

/* Schedules a DMA's completion: after its bus time, or after the fixed
 * duration the main line gives this path. The data has already moved. A load
 * from ROM with device time comes here only when it leaves RDRAM alone
 * (cpu_has_buffer_cached): see the ROM load below. */
static void schedule_pi_dma_end(int use_bus_time, uint64_t bus_cycles, uint32_t legacy_count)
{
   cp0_update_count();
   if (use_bus_time)
      schedule_event(PI_INT, mclock_from_rcp(bus_cycles));
   else
      add_interrupt_event(PI_INT, legacy_count);
}

static void finish_rom_load_before_dma(struct pi_controller *pi);

/* Copies data from the PI into RDRAM */
static void dma_pi_read(struct pi_controller *pi)
{
   uint64_t bus_cycles;
   uint32_t length, i;
   uint32_t dram_address;
   uint32_t rom_address;
   const uint8_t* dram;
   uint8_t* rom;

   if (!validate_pi_dma_request(pi, PI_RD_LEN_REG))
      return;
   finish_rom_load_before_dma(pi);
   bus_cycles = pi_dma_cycles(pi, PI_RD_LEN_REG, 0);

   /* Every RDRAM-to-cartridge path below reads at most this span, but for the
    * flash's, which orders its own page. */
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
         schedule_pi_dma_end(pi->device_time, bus_cycles, 0x1000);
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
   else if (sram_decodes(&pi->sram, pi->regs[PI_CART_ADDR_REG]))
   {
      if (!pi_has_flashram(pi))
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

   schedule_pi_dma_end(pi->device_time, bus_cycles, 0x1000);
}

/* Duration of a ROM-to-RDRAM DMA, in Count units. This is the length the
 * core has always used (the requested length clipped to the ROM and to
 * 8 MiB of RDRAM, one Count per 8 bytes); it does not model PI bus timing.
 * A DMA that starts at or past either end keeps the length asked for: the
 * bus runs for it whatever is there. */
static uint32_t legacy_rom_dma_duration(const struct pi_controller *pi,
      size_t rom_size, uint32_t rom_base, uint32_t offset_mask)
{
   uint32_t length = (pi->regs[PI_WR_LEN_REG] & 0xFFFFFE) + 2;
   const uint32_t offset = (pi->regs[PI_CART_ADDR_REG] - rom_base) & offset_mask;
   const uint32_t dram   = pi->regs[PI_DRAM_ADDR_REG];

   if (offset < rom_size && length > rom_size - offset)
      length = (uint32_t)(rom_size - offset);
   if (dram < 0x7FFFFF && length > 0x7FFFFF - dram)
      length = 0x7FFFFF - dram;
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

/* Rocket: Robot on Wheels starts a message's load again on every pass of the
 * loop that waits for it. When the first copy is in, it frees the buffer (the
 * link of the free list is its first word) and takes it again 36 us later; one
 * of the repeats lands in between. On a console the link is in the data cache,
 * and the CPU reads it from there whatever the PI does to RDRAM. There is no
 * cache here, and with the link gone the game's main thread faults.
 *
 * So for this title a load into the buffer of the last one leaves RDRAM alone
 * while no CACHE instruction has dropped a line since. It invalidates every
 * buffer before it starts a load, so one that brings something new is never
 * taken for a repeat. new_dynarec does not run CACHE instructions, and goes
 * without. */
static int cpu_has_buffer_cached(struct pi_controller *pi, uint32_t dram)
{
   int cached;

   if (pi->r4300->special_rom != ROCKET_ROBOT)
      return 0;
#ifdef NEW_DYNAREC
   if (r4300emu == CORE_DYNAREC)
      return 0;
#endif
   cached                 = dram && pi->r4300->cached_load == dram;
   pi->r4300->cached_load = dram;
   return cached;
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
struct rom_blocks
{
   uint32_t cart, dram;   /* where the next block reads and lands; dram is not wrapped */
   uint32_t left;         /* bytes still asked for */
   uint32_t max_block;
   int first;
};

/* Moves on by one block and returns the bytes it writes at the old `dram`. */
static uint32_t next_rom_block(struct rom_blocks *at)
{
   const uint32_t misalign = at->dram & 7;
   const uint32_t row_left = 0x800 - (at->dram & 0x7FF);
   const uint32_t block    = (at->max_block - misalign) < row_left ? (at->max_block - misalign) : row_left;
   const uint32_t chunk    = at->left < block ? at->left : block;
   const uint32_t read     = (chunk + 1) & ~UINT32_C(1);
   uint32_t written = 0;

   if (chunk > misalign)
      written = (at->first && chunk < 127 - misalign) ?
         chunk - misalign : ((chunk - misalign + 1) & ~UINT32_C(1));

   at->cart     += read;
   at->left      = read < at->left ? at->left - read : 0;
   at->dram      = (at->dram + written + 7) & ~UINT32_C(7);
   at->max_block = row_left < 8 ? 128 - misalign : 128;
   at->first     = 0;
   return written;
}

/* Copies up to `blocks` blocks into RDRAM and returns how many there were. */
static uint32_t copy_rom_blocks(struct pi_controller *pi, struct rom_blocks *at, uint32_t blocks)
{
   /* No load starts from 0x08000000 to the cartridge's 0x10000000: a piece
    * there belongs to an IPL load that runs past the end of its range. */
   const int dd_ipl           = at->cart >= 0x06000000 && at->cart < 0x10000000;
   const uint8_t *rom         = dd_ipl ? pi->dd_rom.rom : pi->cart_rom.rom;
   const size_t rom_size      = dd_ipl ? pi->dd_rom.rom_size : pi->cart_rom.rom_size;
   const uint32_t rom_base    = dd_ipl ? 0x06000000 : 0x10000000;
   const uint32_t offset_mask = dd_ipl ? 0x1FFFFFF : 0x3FFFFFF;
   const uint32_t start_dram  = at->dram;
   uint8_t *dram              = (uint8_t*)pi->ri->rdram.dram;
   uint32_t written_end       = start_dram;  /* past the last byte written; not wrapped */
   uint32_t done;

   for (done = 0; done < blocks && at->left; ++done)
   {
      const uint32_t cart = at->cart, to = at->dram;
      const uint32_t written = next_rom_block(at);
      uint32_t i;

      /* Each block is ordered against RDP work still in flight before its
       * bytes land (ri/rdram_guard.h). */
      if (written)
         rdram_guard_before_dma(to & 0xFFFFFF, written);
      for (i = 0; i < written; ++i)
      {
         const uint32_t rom_index = ((cart + i - rom_base) & offset_mask) ^ S8;
         if (rom != NULL && rom_index < rom_size)
            rdram_safe_write_byte(dram, ((to + i) & 0xFFFFFF) ^ S8, rom[rom_index]);
      }
      if (written)
         written_end = to + written;
   }

   /* Only the bytes written, not the padding the address register also
    * skips. written_end is not wrapped: a span past 16 MiB continued at 0. */
   invalidate_rdram_span(start_dram, written_end < 0x1000000 ? written_end : 0x1000000);
   if (written_end > 0x1000000)
      invalidate_rdram_span(0, written_end - 0x1000000);
   return done;
}

/* A ROM load with device time.
 *
 * The bytes reach RDRAM in order while the bus brings them, and PI_DRAM_ADDR
 * follows them. libdragon's decompressors rely on both: they run while the
 * load does and take every byte more than 16 below the register as arrived
 * (src/compress/lz4_dec_fast.S, .Lwaitdma). Bass Rush needs it without
 * knowing: it loads code over a function that has not returned yet, and on
 * a console returns from it before the load gets there.
 *
 * The rate is pi_dma_bus_cycles(), so a load ends when it did before. It
 * lands in pieces of 8 blocks (1 KiB, about 0.2 ms from a cartridge), each
 * when its last byte is due: a byte is never early and up to a piece late.
 * The hardware's step is one block; 8 keep the events of a machine that
 * loads without a pause near 90 a field instead of 700. */
enum { ROM_LOAD_PIECE = 8 };

static void copy_rom_load(struct pi_controller *pi, uint32_t blocks)
{
   /* Only a load's first block can be unusual, and it is in the first piece. */
   struct rom_blocks at = { pi->load.cart, pi->load.dram, pi->load.left, 128, pi->load.first };

   copy_rom_blocks(pi, &at, blocks);
   pi->load.cart  = at.cart;
   pi->load.dram  = at.dram & 0xFFFFFF;
   pi->load.left  = at.left;
   pi->load.first = 0;
}

/* At full speed a DMA may start while another one runs. What is still to come
 * of a load from a state made with device time then lands first, as it would
 * have at the load's request: later it would overwrite the new DMA's bytes. */
static void finish_rom_load_before_dma(struct pi_controller *pi)
{
   if (pi->load.left)
      copy_rom_load(pi, UINT32_MAX);
}

/* Schedules the next piece's arrival: the bus time of what is left now, less
 * that of what is left after it, so all pieces add up to the whole load. */
static void schedule_rom_load(struct pi_controller *pi)
{
   struct rom_blocks at = { pi->load.cart, pi->load.dram, pi->load.left, 128, pi->load.first };
   uint32_t blocks = 0;
   uint64_t cycles;
   const mclock_t now = master_clock_now();
   mclock_t wait;

   while (blocks < ROM_LOAD_PIECE && at.left)
   {
      next_rom_block(&at);
      ++blocks;
   }
   cycles = pi_dma_bus_cycles(pi, pi->load.cart, pi->load.left, blocks);
   if (at.left)
      cycles -= pi_dma_bus_cycles(pi, at.cart, at.left, 1) - PI_ROM_BLOCK_CYCLES;

   /* From when the last piece was due, not from when its event ran. An event
    * never runs a second off: only a damaged state says so, and the PI would
    * stay busy for as long as it says. */
   if (pi->load.due < now - MCLOCK_HZ || pi->load.due > now + MCLOCK_HZ)
      pi->load.due = now;
   pi->load.due += mclock_from_rcp(cycles);
   wait = pi->load.due - now;
   schedule_event(PI_INT, wait > 0 ? wait : 0);
}

static void rom_to_rdram_dma(struct pi_controller *pi, const uint8_t *rom,
      size_t rom_size, uint32_t rom_base, uint32_t offset_mask)
{
   const uint32_t start_cart = pi->regs[PI_CART_ADDR_REG];
   const uint32_t start_dram = pi->regs[PI_DRAM_ADDR_REG] & 0xFFFFFF;
   const uint32_t length     = (pi->regs[PI_WR_LEN_REG] & 0xFFFFFF) + 1;
   /* IPL3 loads 1 MiB immediately after the boot code. With pipeline
    * stalls the x105 semaphore wait lasts seven clocks per pass, longer
    * than this load at the usual bus timing. Time this transfer even
    * when testing stalls in isolation. PI device time always times it,
    * and content load never runs it without stalls (main/device_time.h). */
   const int boot_load       = (start_cart == 0x10001000 || start_cart == 0x06001000)
      && length == 0x100000;
   const uint32_t duration   = legacy_rom_dma_duration(pi, rom_size, rom_base, offset_mask);
   struct rom_blocks at      = { start_cart, start_dram, length, 128, 1 };
   const int cached          = cpu_has_buffer_cached(pi, start_dram);
   uint64_t bus_cycles       = 0;

   if (cached)
   {
      /* The bus runs, and nothing comes to RDRAM: not in pieces either. */
      uint32_t blocks = 0;
      while (at.left)
      {
         next_rom_block(&at);
         ++blocks;
      }
      bus_cycles = pi_dma_cycles(pi, PI_WR_LEN_REG, blocks);
   }
   else if (pi->device_time)
   {
      pi->load.cart  = start_cart;
      pi->load.dram  = start_dram;
      pi->load.left  = length;
      pi->load.first = 1;
      while (at.left)
         next_rom_block(&at);
   }
   else
   {
      const uint32_t blocks = copy_rom_blocks(pi, &at, UINT32_MAX);
      bus_cycles = pi_dma_cycles(pi, PI_WR_LEN_REG, blocks);
   }

   /* HACK: monitor PI DMA to trigger RDRAM size detection
    * hack just before initial cart ROM loading. */
   if (start_cart == 0x10001000 || start_cart == 0x06001000)
      force_detected_rdram_size_hack();

   /* The registers get their end values now; read_pi_regs shows a load's
    * progress until it is over. */
   pi->regs[PI_CART_ADDR_REG] = at.cart;
   pi->regs[PI_DRAM_ADDR_REG] = at.dram & 0xFFFFFF;

   /* mark both DMA and IO as busy */
   pi->regs[PI_STATUS_REG] |= PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY;

   if (pi->device_time && !cached)
   {
      cp0_update_count();
      pi->load.due = master_clock_now();
      schedule_rom_load(pi);
      return;
   }

   /* Rat Attack's main thread uses a buffer that its low-priority loader
    * thread allocates while the main thread waits for 64 KB of ROM loads. The
    * loader needs about 11,000 instructions, more than the short main-line
    * durations leave it, and the main thread then writes through NULL.
    * J.League Tactics Soccer asks once, soon after the start, whether its pak
    * thread has found a Controller Pak. With the short durations it asks before
    * the thread has looked, and then plays without saves.
    * Mahjong Hourouki Classic registers its sound player before the player's
    * first event exists. With the short durations the retrace always comes in
    * between, and the sound thread stops on a null pointer. */
   schedule_pi_dma_end(pi->device_time || (g_dev.sp.stalls && boot_load)
         || g_dev.r4300.special_rom == CARTRIDGE_BUS_TIME, bus_cycles, duration);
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

   if (!validate_pi_dma_request(pi, PI_WR_LEN_REG))
      return;
   finish_rom_load_before_dma(pi);
   bus_cycles = pi_dma_cycles(pi, PI_WR_LEN_REG, 0);

   if (pi->regs[PI_CART_ADDR_REG] < 0x10000000 && !(pi->regs[PI_CART_ADDR_REG] >= 0x06000000 && pi->regs[PI_CART_ADDR_REG] < 0x08000000))
   {
      pi->r4300->cached_load = 0;

      /* XXX: end of domain is wrong ? */
      if (sram_decodes(&pi->sram, pi->regs[PI_CART_ADDR_REG]))
      {
         if (!pi_has_flashram(pi))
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

            schedule_pi_dma_end(pi->device_time, bus_cycles, length / 8);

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

      schedule_pi_dma_end(pi->device_time, bus_cycles, (pi->regs[PI_WR_LEN_REG] * 63) / 25);

      return;
   }

   /* XXX: why need special treatment ? */
   if (pi->regs[PI_CART_ADDR_REG] >= 0x1fc00000) /* for paper mario */
   {
      /* mark DMA as busy */
      pi->regs[PI_STATUS_REG] |= PI_STATUS_DMA_BUSY;

      schedule_pi_dma_end(pi->device_time, bus_cycles, 0x1000);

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

   pi->save_chip = SAVE_CHIP_UNKNOWN;
   pi->use_flashram = 0;

   pi->r4300 = r4300;
   pi->ri    = ri;
}

/* Initializes the PI. */
void poweron_pi(struct pi_controller* pi)
{
    memset(pi->regs, 0, PI_REGS_COUNT*sizeof(uint32_t));
    memset(&pi->load, 0, sizeof(pi->load));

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

    /* During a ROM load with device time the address registers move with it. */
    if (pi->load.left && reg == PI_DRAM_ADDR_REG)
        *value = pi->load.dram;
    if (pi->load.left && reg == PI_CART_ADDR_REG)
        *value = pi->load.cart;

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
 * The length registers take these values when the DMA is requested, and the
 * end of the DMA does not change them. The address registers hold their end
 * values from then on too, but a ROM load with device time shows them
 * moving (read_pi_regs). */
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
            if (pi->load.left)
            {
               pi->load.left = 0; /* what has not arrived never does */
               pi->r4300->cached_load = 0; /* and the same load again brings it */
            }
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
   /* The next piece of a ROM load is due. Without device time the load is
    * from a state made with it, and all of the rest lands. */
   if (pi->load.left)
   {
      copy_rom_load(pi, pi->device_time ? ROM_LOAD_PIECE : UINT32_MAX);
      if (pi->load.left)
      {
         cp0_update_count();
         schedule_rom_load(pi);
         return;
      }
   }
   pi->regs[PI_STATUS_REG] &= ~(PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY);
   raise_rcp_interrupt(pi->r4300, MI_INTR_PI);

   if ((pi->regs[PI_CART_ADDR_REG] == 0x05000000) || (pi->regs[PI_CART_ADDR_REG] == 0x05000400))
   {
      dd_update_bm(&g_dev.dd);
   }
}
