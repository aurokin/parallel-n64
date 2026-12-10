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

static int validate_pi_dma_request(struct pi_controller *pi)
{
   /* Keep existing DMA overlap behavior. An IO-only event belongs to its
    * CPU bus write and must not be replaced by a new DMA. */
   if ((pi->regs[PI_STATUS_REG] & (PI_STATUS_IO_BUSY | PI_STATUS_DMA_BUSY)) != PI_STATUS_IO_BUSY)
      return 1;
   return validate_pi_request(pi);
}

/* Copies data from the PI into RDRAM */
static void dma_pi_read(struct pi_controller *pi)
{
   uint32_t length, i;
   uint32_t dram_address;
   uint32_t rom_address;
   const uint8_t* dram;
   uint8_t* rom;

   if (!validate_pi_dma_request(pi))
      return;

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
         cp0_update_count();
         add_interrupt_event(PI_INT, 0x1000/* pi->regs[PI_RD_LEN_REG] */);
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

   /* schedule end of dma interrupt event */

   cp0_update_count();
   add_interrupt_event(PI_INT, /*pi->regs[PI_WR_LEN_REG]*/0x1000); /* XXX: 0x1000 ??? */
}

/* Copies data from the PI into RDRAM. */
static void dma_pi_write(struct pi_controller *pi)
{
   uint32_t length, i;
   uint32_t dram_address;
   uint32_t rom_address;
   size_t buffer_size;
   uint8_t* dram;
   const uint8_t* rom;

   if (!validate_pi_dma_request(pi))
      return;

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

            /* schedule end of dma interrupt event */
            cp0_update_count();
            add_interrupt_event(PI_INT, length / 8);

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
            rdram_safe_write_byte(dram, (dram_address + i) ^ S8, (rom_i < buffer_size) ? rom[rom_i] : 0u);
         }

         invalidate_r4300_cached_code(0x80000000 + dram_address, length);
         invalidate_r4300_cached_code(0xa0000000 + dram_address, length);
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

      /* schedule end of dma interrupt event */
      cp0_update_count();
#if 0
      add_interrupt_event(PI_INT, /*pi->regs[PI_WR_LEN_REG]*/0x1000);
#else
      add_interrupt_event(PI_INT, ((pi->regs[PI_WR_LEN_REG] * 63) / 25));
#endif

      return;
   }

   /* XXX: why need special treatment ? */
   if (pi->regs[PI_CART_ADDR_REG] >= 0x1fc00000) /* for paper mario */
   {
      /* mark DMA as busy */
      pi->regs[PI_STATUS_REG] |= PI_STATUS_DMA_BUSY;

      /* schedule end of dma interrupt event */
      cp0_update_count();
      add_interrupt_event(PI_INT, 0x1000); /* XXX: 0x1000 ??? */

      return;
   }

   if (pi->regs[PI_CART_ADDR_REG] >= 0x06000000 && pi->regs[PI_CART_ADDR_REG] < 0x08000000)
   {
      /* 64DD IPL */
      length = (pi->regs[PI_WR_LEN_REG] & 0xFFFFFE) + 2;
      i = (pi->regs[PI_CART_ADDR_REG] - 0x06000000) & 0x1FFFFFF;
      length = (i + length) > pi->dd_rom.rom_size ?
         (pi->dd_rom.rom_size - i) : length;
      length = (pi->regs[PI_DRAM_ADDR_REG] + length) > 0x7FFFFF ?
         (0x7FFFFF - pi->regs[PI_DRAM_ADDR_REG]) : length;

      if (i > pi->dd_rom.rom_size || pi->regs[PI_DRAM_ADDR_REG] > 0x7FFFFF)
      {
         pi->regs[PI_STATUS_REG] |= 3;
         cp0_update_count();
         add_interrupt_event(PI_INT, length / 8);

         return;
      }

      dram_address = pi->regs[PI_DRAM_ADDR_REG];
      rom_address = (pi->regs[PI_CART_ADDR_REG] - 0x06000000) & 0x3fffff;
      dram = (uint8_t*)pi->ri->rdram.dram;
      rom = pi->dd_rom.rom;
   }
   else
   {
      /* CART ROM */
      length = (pi->regs[PI_WR_LEN_REG] &  0xFFFFFE) + 2;
      i = (pi->regs[PI_CART_ADDR_REG] - 0x10000000) & 0x3FFFFFF;
      length = (i + length) > pi->cart_rom.rom_size ?
         (pi->cart_rom.rom_size - i) : length;
      length = (pi->regs[PI_DRAM_ADDR_REG] + length) > 0x7FFFFF ?
         (0x7FFFFF - pi->regs[PI_DRAM_ADDR_REG]) : length;

      if (i > pi->cart_rom.rom_size || pi->regs[PI_DRAM_ADDR_REG] > 0x7FFFFF)
      {
         /* mark both DMA and IO as busy */
         pi->regs[PI_STATUS_REG] |=
            PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY;

         /* schedule end of dma interrupt event */
         cp0_update_count();
         add_interrupt_event(PI_INT, length / 8);

         return;
      }

      dram_address = pi->regs[PI_DRAM_ADDR_REG];
      rom_address = (pi->regs[PI_CART_ADDR_REG] - 0x10000000) & 0x3ffffff;
      dram = (uint8_t*)pi->ri->rdram.dram;
      rom = pi->cart_rom.rom;
   }

   for (i = 0; i < length; ++i) {
      const unsigned int rom_i = (rom_address + i) ^ S8;
      rdram_safe_write_byte(dram, (dram_address + i) ^ S8, (rom_i < (uint32_t)g_rom_size) ? rom[rom_i] : 0);
   }

   invalidate_r4300_cached_code(0x80000000 + dram_address, length);
   invalidate_r4300_cached_code(0xa0000000 + dram_address, length);

   /* HACK: monitor PI DMA to trigger RDRAM size detection
    * hack just before initial cart ROM loading. */
   if (pi->regs[PI_CART_ADDR_REG] == 0x10001000 || pi->regs[PI_CART_ADDR_REG] == 0x06001000)
   {
      force_detected_rdram_size_hack();
   }

   /* mark both DMA and IO as busy */
   pi->regs[PI_STATUS_REG] |=
      PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY;

   /* schedule end of dma interrupt event */
   cp0_update_count();
   add_interrupt_event(PI_INT, length / 8);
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
         dma_pi_read(pi);
         return 0;

      case PI_WR_LEN_REG:
         pi->regs[PI_WR_LEN_REG] = MASKED_WRITE(&pi->regs[PI_WR_LEN_REG], value, mask);
         dma_pi_write(pi);
         return 0;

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
