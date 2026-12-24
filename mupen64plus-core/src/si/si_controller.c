/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - si_controller.c                                         *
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
#include "si_controller.h"

#include "../api/m64p_types.h"
#include "../api/callbacks.h"
#include "../main/device.h"
#include "../main/device_time.h"
#include "../main/main.h"
#include "../main/rom.h"
#include "../memory/memory.h"
#include "../r4300/interrupt.h"
#include "../r4300/r4300_core.h"
#include "../ri/ri_controller.h"
#include "../ri/safe_rdram.h"

#include <string.h>

enum
{
   SI_STATUS_DMA_BUSY  = 0x0001,
   SI_STATUS_IO_BUSY   = 0x0002,
   SI_STATUS_DMA_ERROR = 0x0008,
   SI_STATUS_INTERRUPT = 0x1000,

   SI_STATUS_BUSY      = SI_STATUS_DMA_BUSY | SI_STATUS_IO_BUSY
};

/* How long the SI is busy moving PIF RAM over its serial link, in RCP cycles,
 * as a console takes (n64-systembench's "SI DMA W RAM" and "SI IO W" rows):
 * the 64 bytes of a DMA to the PIF, and the one word of a CPU store. A DMA
 * from the PIF takes what the joybus frame takes, pif_frame_cycles(). */
enum
{
   SI_DMA_WRITE_CYCLES = 4065,
   SI_IO_WRITE_CYCLES  = 2158
};

/* The SI has one serial link. A DMA requested while it is busy sets the
 * error bit, which only power-on clears, and is dropped. */
static int si_dma_accepted(struct si_controller* si)
{
   if (!(si->regs[SI_STATUS_REG] & SI_STATUS_BUSY))
      return 1;
   si->regs[SI_STATUS_REG] |= SI_STATUS_DMA_ERROR;
   return 0;
}

static void start_si_transfer(struct si_controller* si, uint32_t busy, mclock_t duration)
{
   si->regs[SI_STATUS_REG] |= busy;
   cp0_update_count();
   schedule_event(SI_INT, duration);
}

/* The PIF parses a frame when the transfer that brought it is over, if the
 * command byte asks for it. */
static void start_pif_parse(struct si_controller* si, uint32_t transfer)
{
   uint32_t parse;

   if (!(si->pif.ram[0x3f] & 1))
      return;
   pif_frame_cycles(&si->pif, &parse);
   si->frame_parsed = master_clock_now() + mclock_from_rcp(transfer + parse);
}

static void dma_si_write(struct si_controller* si)
{
   int i;

   if (si->regs[SI_PIF_ADDR_WR64B_REG] != 0x1FC007C0)
   {
      DebugMessage(M64MSG_ERROR, "dma_si_write(): unknown SI use");
      return;
   }
   if (!si_dma_accepted(si))
      return;

   rdram_guard_before_dma_read(si->regs[SI_DRAM_ADDR_REG] & UINT32_C(0xFFFFFFFC), PIF_RAM_SIZE);
   for (i = 0; i < PIF_RAM_SIZE; i += 4)
   {
      const uint32_t dram_i = (si->regs[SI_DRAM_ADDR_REG] & UINT32_C(0xFFFFFFFC))+i;
      const uint32_t value = rdram_safe_read_word(si->ri->rdram.dram, dram_i);
      *((uint32_t*)(&si->pif.ram[i])) = sl(value);
   }

   update_pif_write(si);
   start_si_transfer(si, SI_STATUS_DMA_BUSY, mclock_from_rcp(SI_DMA_WRITE_CYCLES));
   start_pif_parse(si, SI_DMA_WRITE_CYCLES);
}

/* A DMA from the PIF. The controllers are sampled and the frame answered
 * now, at the request; RDRAM receives the 64 bytes when the transfer
 * completes, as the PIF sends them only after it has run the frame. */
static void dma_si_read(struct si_controller* si)
{
   uint32_t cycles, parse;
   mclock_t left;

   if (si->regs[SI_PIF_ADDR_RD64B_REG] != 0x1FC007C0)
   {
      DebugMessage(M64MSG_ERROR, "dma_si_read(): unknown SI use");
      return;
   }
   if (!si_dma_accepted(si))
      return;

   main_check_inputs();
   update_pif_read(si);
   si->read_pending = 1;
   cycles = pif_frame_cycles(&si->pif, &parse) - parse;
   left = si->frame_parsed - master_clock_now();
   start_si_transfer(si, SI_STATUS_DMA_BUSY, mclock_from_rcp(cycles) + (left > 0 ? left : 0));
}

static void deliver_pif_ram(struct si_controller* si)
{
   const uint32_t dram = si->regs[SI_DRAM_ADDR_REG] & UINT32_C(0x00FFFFFC);
   int i;

   rdram_guard_before_dma(dram, PIF_RAM_SIZE);
   for (i = 0; i < PIF_RAM_SIZE; i += 4)
   {
      const uint32_t value = *(uint32_t*)(&si->pif.ram[i]);
      rdram_safe_write_word(si->ri->rdram.dram, dram + i, sl(value));
   }
   /* Drop code decoded from the RDRAM just written, as PI DMA does. */
   invalidate_r4300_cached_code(0x80000000 + dram, PIF_RAM_SIZE);
   invalidate_r4300_cached_code(0xa0000000 + dram, PIF_RAM_SIZE);
}

void si_pif_ram_written(struct si_controller* si)
{
   if (!si->device_time || (si->regs[SI_STATUS_REG] & SI_STATUS_BUSY))
      return;
   start_si_transfer(si, SI_STATUS_BUSY, mclock_from_rcp(SI_IO_WRITE_CYCLES));
   start_pif_parse(si, SI_IO_WRITE_CYCLES);
}

/* The main line's transfers, kept while the development switch exists: the
 * data moves and the interrupt is raised at the request, or after the
 * per-game SiDmaDuration for the titles in the DelaySI table. */
static void legacy_dma_si_write(struct si_controller* si)
{
   int i;

   if (si->regs[SI_PIF_ADDR_WR64B_REG] != 0x1FC007C0)
   {
      DebugMessage(M64MSG_ERROR, "dma_si_write(): unknown SI use");
      return;
   }

   rdram_guard_before_dma_read(si->regs[SI_DRAM_ADDR_REG] & UINT32_C(0xFFFFFFFC), PIF_RAM_SIZE);
   for (i = 0; i < PIF_RAM_SIZE; i += 4)
   {
      const uint32_t dram_i = (si->regs[SI_DRAM_ADDR_REG] & UINT32_C(0xFFFFFFFC))+i;
      const uint32_t value = rdram_safe_read_word(si->ri->rdram.dram, dram_i);
      *((uint32_t*)(&si->pif.ram[i])) = sl(value);
   }

   update_pif_write(si);
   cp0_update_count();

   if (g_delay_si)
   {
      si->regs[SI_STATUS_REG] |= SI_STATUS_DMA_BUSY;
      add_interrupt_event(SI_INT, ROM_SETTINGS.sidmaduration);
   }
   else
   {
      si->regs[SI_STATUS_REG] |= SI_STATUS_INTERRUPT;
      signal_rcp_interrupt(si->r4300, MI_INTR_SI);
   }
}

static void legacy_dma_si_read(struct si_controller* si)
{
   int i;

   if (si->regs[SI_PIF_ADDR_RD64B_REG] != 0x1FC007C0)
   {
      DebugMessage(M64MSG_ERROR, "dma_si_read(): unknown SI use");
      return;
   }

   /* A frame ends just before the game reads the controllers: without a poll
    * they would answer with what was held before the frontend's wait. The first
    * read of a frame is enough; checking for a pak takes many. */
   if (g_dev.vi.poll_due)
   {
      g_dev.vi.poll_due = 0;
      main_check_inputs();
   }
   update_pif_read(si);

   rdram_guard_before_dma(si->regs[SI_DRAM_ADDR_REG] & UINT32_C(0xFFFFFFFC), PIF_RAM_SIZE);
   for (i = 0; i < PIF_RAM_SIZE; i += 4)
   {
      const uint32_t dram_i = (si->regs[SI_DRAM_ADDR_REG] & UINT32_C(0xFFFFFFFC))+i;
      const uint32_t value = *(uint32_t*)(&si->pif.ram[i]);
      rdram_safe_write_word(si->ri->rdram.dram, dram_i, sl(value));
   }
   /* Drop code decoded from the RDRAM just written, as PI DMA does. */
   invalidate_r4300_cached_code(0x80000000 + (si->regs[SI_DRAM_ADDR_REG] & UINT32_C(0x00FFFFFC)), PIF_RAM_SIZE);
   invalidate_r4300_cached_code(0xa0000000 + (si->regs[SI_DRAM_ADDR_REG] & UINT32_C(0x00FFFFFC)), PIF_RAM_SIZE);
   cp0_update_count();

   if (g_delay_si)
   {
      si->regs[SI_STATUS_REG] |= SI_STATUS_DMA_BUSY;
      add_interrupt_event(SI_INT, ROM_SETTINGS.sidmaduration);
   }
   else
   {
      si->regs[SI_STATUS_REG] |= SI_STATUS_INTERRUPT;
      signal_rcp_interrupt(si->r4300, MI_INTR_SI);
   }
}

void init_si(struct si_controller* si,
      void* eeprom_user_data,
      void (*eeprom_save)(void*),
      uint8_t* eeprom_data,
      size_t eeprom_size,
      uint16_t eeprom_id,
      void* af_rtc_user_data,
      const struct tm* (*af_rtc_get_time)(void*),
      const uint8_t* ipl3,
      struct r4300_core* r4300,
      struct ri_controller *ri)
{
   si->r4300 = r4300;
   si->ri    = ri;

   init_pif(&si->pif,
         eeprom_user_data, eeprom_save, eeprom_data, eeprom_size, eeprom_id,
         af_rtc_user_data, af_rtc_get_time, ipl3 
         );
}

void poweron_si(struct si_controller* si)
{
    memset(si->regs, 0, SI_REGS_COUNT*sizeof(uint32_t));
    si->read_pending = 0;
    si->frame_parsed = 0;

    poweron_pif(&si->pif);
}

void si_drop_transfer(struct si_controller* si)
{
    /* Without device time only a state made with it leaves these two. */
    if (!si->device_time && !si->read_pending && !(si->regs[SI_STATUS_REG] & SI_STATUS_IO_BUSY))
       return;
    si->regs[SI_STATUS_REG] &= ~SI_STATUS_BUSY;
    si->read_pending = 0;
}


int read_si_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct si_controller* si = (struct si_controller*)opaque;
    uint32_t reg             = SI_REG(address);

    *value                   = (reg < SI_REGS_COUNT) ? si->regs[reg] : 0u;

    /* Bit 12 is the SI interrupt latch, which MI_INTR holds (and saves). */
    if (reg == SI_STATUS_REG && si->device_time)
    {
        *value &= SI_STATUS_BUSY | SI_STATUS_DMA_ERROR;
        if (si->r4300->mi.regs[MI_INTR_REG] & MI_INTR_SI)
            *value |= SI_STATUS_INTERRUPT;
    }

    return 0;
}

int write_si_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct si_controller* si = (struct si_controller*)opaque;
    uint32_t reg             = SI_REG(address);

    switch (reg)
    {
       case SI_DRAM_ADDR_REG:
          si->regs[SI_DRAM_ADDR_REG] = MASKED_WRITE(&si->regs[SI_DRAM_ADDR_REG], value, mask);
          /* The SI holds a 24-bit RDRAM address. */
          if (si->device_time)
             si->regs[SI_DRAM_ADDR_REG] &= 0x00ffffff;
          break;

       case SI_PIF_ADDR_RD64B_REG:
          si->regs[SI_PIF_ADDR_RD64B_REG] = MASKED_WRITE(&si->regs[SI_PIF_ADDR_RD64B_REG], value, mask);
          if (si->device_time)
             dma_si_read(si);
          else
             legacy_dma_si_read(si);
          break;

       case SI_PIF_ADDR_WR64B_REG:
          si->regs[SI_PIF_ADDR_WR64B_REG] = MASKED_WRITE(&si->regs[SI_PIF_ADDR_WR64B_REG], value, mask);
          if (si->device_time)
             dma_si_write(si);
          else
             legacy_dma_si_write(si);
          break;

       case SI_STATUS_REG:
          if (!si->device_time)
             si->regs[SI_STATUS_REG] &= ~SI_STATUS_INTERRUPT;
          clear_rcp_interrupt(si->r4300, MI_INTR_SI);
          break;
    }

    return 0;
}

void si_end_of_dma_event(struct si_controller* si)
{
   if (!si->device_time)
   {
      /* A transfer from a state made with device time ends as it began: a
       * read has still to reach RDRAM, a CPU store holds both busy bits. */
      if (si->read_pending)
      {
         deliver_pif_ram(si);
         si->read_pending = 0;
      }

      main_check_inputs();

      si->pif.ram[0x3f] = 0x0;

      /* trigger SI interrupt */
      si->regs[SI_STATUS_REG] &= ~SI_STATUS_BUSY;
      si->regs[SI_STATUS_REG] |= SI_STATUS_INTERRUPT;
      raise_rcp_interrupt(si->r4300, MI_INTR_SI);
      return;
   }

   /* By now the PIF has taken its command and turned the command bit off. */
   si->pif.ram[0x3f] = 0x0;

   if (si->read_pending)
   {
      deliver_pif_ram(si);
      si->read_pending = 0;
   }

   si->regs[SI_STATUS_REG] &= ~SI_STATUS_BUSY;
   raise_rcp_interrupt(si->r4300, MI_INTR_SI);
}
