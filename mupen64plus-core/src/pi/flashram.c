/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - flashram.c                                              *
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

#include "../ri/rdram_guard.h"
#include "flashram.h"
#include "pi_controller.h"

#include "../api/m64p_types.h"
#include "../api/callbacks.h"
#include "../memory/memory.h"
#include "../ri/ri_controller.h"
#include "../ri/safe_rdram.h"

#include <string.h>

void init_flashram(struct flashram* flashram,
      void* user_data,
      void (*save)(void*),
      uint8_t* data)
{
   flashram->user_data = user_data;
   flashram->save = save;
   flashram->data = data;
}

/* Commands take effect at once: the chip is never seen busy. The model follows
 * upstream mupen64plus-core's and ares' (n64/cartridge/flash.cpp). */
static void flashram_command(struct flashram *flashram, uint32_t command)
{
   unsigned int i;
   /* A page number: 1024 pages of 128 bytes. */
   const unsigned int page_offset = (command & 0x3ff) * FLASHRAM_PAGE_SIZE;

   switch (command & 0xff000000)
   {
      case 0x3c000000:
         flashram->mode = FLASHRAM_MODE_CHIP_ERASE;
         break;
      case 0x4b000000:
         flashram->mode = FLASHRAM_MODE_SECTOR_ERASE;
         flashram->erase_offset = page_offset;
         break;
      case 0x78000000:
         if (flashram->mode == FLASHRAM_MODE_CHIP_ERASE)
            memset(flashram->data, 0xff, FLASHRAM_SIZE);
         else if (flashram->mode == FLASHRAM_MODE_SECTOR_ERASE)
            memset(flashram->data + (flashram->erase_offset & (FLASHRAM_SIZE - FLASHRAM_SECTOR_SIZE)),
                  0xff, FLASHRAM_SECTOR_SIZE);
         else
         {
            DebugMessage(M64MSG_WARNING, "flashram erase without a setup (mode %x)", (int)flashram->mode);
            break;
         }
         flashram_save(flashram);
         flashram->mode = FLASHRAM_MODE_STATUS;
         flashram->status = 0x1111800800c20000LL;
         break;
      case 0xa5000000:
         flashram->erase_offset = page_offset;
         /* Programming can only clear bits; an erase sets them. */
         for (i = 0; i < FLASHRAM_PAGE_SIZE; ++i)
            flashram->data[(page_offset + i) ^ S8] &= flashram->page_buf[i];
         memset(flashram->page_buf, 0xff, FLASHRAM_PAGE_SIZE);
         flashram_save(flashram);
         flashram->mode = FLASHRAM_MODE_STATUS;
         flashram->status = 0x1111800400c20000LL;
         break;
      case 0xb4000000:
         flashram->mode = FLASHRAM_MODE_PAGE_PROGRAM;
         break;
      case 0xd2000000:
         flashram->mode = FLASHRAM_MODE_STATUS;
         break;
      case 0xe1000000:
         flashram->mode = FLASHRAM_MODE_SILICON_ID;
         flashram->status = 0x1111800100c20000LL;
         flashram->status |= 0x01; /* Needed for Pokemon Puzzle League */
         break;
      case 0xf0000000:
         flashram->mode = FLASHRAM_MODE_READ;
         flashram->status = 0x11118004f0000000LL;
         break;
      default:
         DebugMessage(M64MSG_WARNING, "unknown flashram command: %x", (int)command);
         break;
   }
}

void poweron_flashram(struct flashram* flashram)
{
   flashram->mode          = FLASHRAM_MODE_STATUS;
   flashram->status        = 0;
   flashram->erase_offset  = 0;
   flashram->write_pointer = 0;
   memset(flashram->page_buf, 0xff, FLASHRAM_PAGE_SIZE);
}

void flashram_save(struct flashram* flashram)
{
   flashram->save(flashram->user_data);
}

void format_flashram(uint8_t* flash)
{
   memset(flash, 0xff, FLASHRAM_SIZE);
}

int read_flashram_status(void* opaque, uint32_t address, uint32_t* value)
{
   struct pi_controller* pi = (struct pi_controller*)opaque;

   if ((pi->save_chip == SAVE_CHIP_UNKNOWN && pi->use_flashram == -1) || ((address & 0xffff) != 0))
   {
      DebugMessage(M64MSG_ERROR, "unknown read in read_flashram_status()");
      return -1;
   }
   pi->use_flashram = 1;
   *value = pi->flashram.status >> 32;
   return 0;
}

int write_flashram_command(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
   struct pi_controller* pi = (struct pi_controller*)opaque;

   if ((pi->save_chip == SAVE_CHIP_UNKNOWN && pi->use_flashram == -1) || ((address & 0xffff) != 0))
   {
      DebugMessage(M64MSG_ERROR, "unknown write in write_flashram_command()");
      return -1;
   }
   pi->use_flashram = 1;
   flashram_command(&pi->flashram, value & mask);
   return 0;
}

void dma_read_flashram(struct pi_controller *pi)
{
   unsigned int dram_addr, cart_addr;
   unsigned int i, length;
   struct flashram* flashram = &pi->flashram;
   uint32_t *dram            = pi->ri->rdram.dram;
   uint8_t *mem              = flashram->data;

   switch (flashram->mode)
   {
      case FLASHRAM_MODE_SILICON_ID:
         rdram_guard_before_dma(pi->regs[PI_DRAM_ADDR_REG], 8);
         invalidate_rdram_dma(pi->regs[PI_DRAM_ADDR_REG] & ~3u, 8);
         rdram_safe_write_word(dram, pi->regs[PI_DRAM_ADDR_REG], (uint32_t)(flashram->status >> 32));
         rdram_safe_write_word(dram, pi->regs[PI_DRAM_ADDR_REG] + 4, (uint32_t)flashram->status);
         break;
      case FLASHRAM_MODE_READ:
         length = (pi->regs[PI_WR_LEN_REG] & 0xffffff) + 1;
         dram_addr = pi->regs[PI_DRAM_ADDR_REG];
         cart_addr = ((pi->regs[PI_CART_ADDR_REG]-0x08000000)&0xffff)*2;
         rdram_guard_before_dma(dram_addr, length);

         invalidate_rdram_dma(dram_addr, length);
         for (i = 0; i < length; ++i)
         {
            const unsigned int cart_i = (cart_addr+i)^S8;
            rdram_safe_write_byte(dram, (dram_addr+i)^S8, (cart_i < (unsigned)FLASHRAM_SIZE) ? mem[cart_i] : 0);
         }
         break;
      default:
         DebugMessage(M64MSG_WARNING, "unknown dma_read_flashram: %x", flashram->mode);
         break;
   }
}

static void load_page(struct flashram *flashram, const uint32_t *dram)
{
   unsigned int i;

   /* A whole page, however short the DMA. */
   rdram_guard_before_dma_read(flashram->write_pointer, FLASHRAM_PAGE_SIZE);
   for (i = 0; i < FLASHRAM_PAGE_SIZE; ++i)
      flashram->page_buf[i] = rdram_safe_read_byte((const uint8_t*)dram, (flashram->write_pointer + i) ^ S8);
}

void dma_write_flashram(struct pi_controller *pi)
{
   struct flashram *flashram = &pi->flashram;

   if (flashram->mode != FLASHRAM_MODE_PAGE_PROGRAM)
   {
      DebugMessage(M64MSG_ERROR, "unknown dma_write_flashram: %x", flashram->mode);
      return;
   }
   flashram->write_pointer = pi->regs[PI_DRAM_ADDR_REG];
   load_page(flashram, pi->ri->rdram.dram);
}

void flashram_after_load(struct pi_controller *pi)
{
   struct flashram *flashram = &pi->flashram;

   if (flashram->mode == FLASHRAM_MODE_PAGE_PROGRAM)
      load_page(flashram, pi->ri->rdram.dram);
   else
      memset(flashram->page_buf, 0xff, FLASHRAM_PAGE_SIZE);
}
