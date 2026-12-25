/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - sram.c                                                  *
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
#include "sram.h"
#include "pi_controller.h"

#include "memory/memory.h"

#include "ri/ri_controller.h"
#include "ri/safe_rdram.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

void init_sram(struct sram* sram, void* user_data, void (*save)(void*), uint8_t* data)
{
   sram->user_data = user_data;
   sram->save      = save;
   sram->data      = data;
   sram->banked    = 0;
   sram->size      = SRAM_SIZE;
}

void attach_banked_sram(struct sram* sram, uint8_t* data)
{
   sram->data   = data;
   sram->banked = 1;
}

void attach_large_sram(struct sram* sram, uint8_t* data)
{
   sram->data = data;
   sram->size = SRAM_LARGE_SIZE;
}

/* The index in data of the byte `offset` bytes into domain 2; UINT32_MAX
 * where no chip answers. */
static uint32_t sram_index(const struct sram* sram, uint32_t offset)
{
   const uint32_t bank = offset >> 18;

   if (!sram->banked)
      return offset < sram->size ? offset : UINT32_MAX;
   return bank < 3 && (offset & 0x3ffff) < SRAM_SIZE ? bank * SRAM_SIZE + (offset & 0x3ffff) : UINT32_MAX;
}

void sram_save(struct sram* sram)
{
   sram->save(sram->user_data);
}

void format_sram(uint8_t* sram)
{
   memset(sram, 0, SRAM_SIZE);
}

int blank_unused_sram(uint8_t* sram)
{
   size_t i;

   for (i = 0; i < SRAM_SIZE; ++i)
      if (sram[i] != 0)
         return 0;
   memset(sram, 0xff, SRAM_SIZE);
   return 1;
}

void dma_write_sram(struct pi_controller* pi)
{
   size_t i;
   size_t length = (pi->regs[PI_RD_LEN_REG] & 0xffffff) + 1;

   uint8_t* sram = pi->sram.data;
   uint8_t* dram = (uint8_t*)pi->ri->rdram.dram;
   uint32_t cart_addr = pi->regs[PI_CART_ADDR_REG] - 0x08000000;
   uint32_t dram_addr = pi->regs[PI_DRAM_ADDR_REG];

   for(i = 0; i < length; ++i)
   {
      const uint32_t sram_i = sram_index(&pi->sram, (uint32_t)(cart_addr+i));
      if (sram_i == UINT32_MAX) continue;
      sram[sram_i^S8] = rdram_safe_read_byte(dram, (dram_addr+i)^S8);
   }

   sram_save(&pi->sram);
}

void dma_read_sram(struct pi_controller* pi)
{
   size_t i;
   size_t length = (pi->regs[PI_WR_LEN_REG] & 0xffffff) + 1;

   uint8_t* sram = pi->sram.data;
   uint8_t* dram = (uint8_t*)pi->ri->rdram.dram;
   uint32_t cart_addr = pi->regs[PI_CART_ADDR_REG] - 0x08000000;
   uint32_t dram_addr = pi->regs[PI_DRAM_ADDR_REG];

   rdram_guard_before_dma(dram_addr, (uint32_t)length);
   invalidate_rdram_dma(dram_addr, length);
   for(i = 0; i < length; ++i)
   {
      const uint32_t sram_i = sram_index(&pi->sram, (uint32_t)(cart_addr+i));
      rdram_safe_write_byte(dram, (dram_addr+i)^S8, sram_i != UINT32_MAX ? sram[sram_i^S8] : 0);
   }
}

int read_sram(void* opaque, uint32_t address, uint32_t* value)
{
   const struct pi_controller* pi = (const struct pi_controller*)opaque;
   const uint32_t offset = address & 0x1fffc;
   unsigned i;

   *value = 0;
   for (i = 0; i < 4; ++i)
   {
      const uint32_t sram_i = sram_index(&pi->sram, offset + i);
      *value = *value << 8 | (sram_i != UINT32_MAX ? pi->sram.data[sram_i ^ S8] : 0);
   }
   return 0;
}

int write_sram(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
   struct pi_controller* pi = (struct pi_controller*)opaque;
   const uint32_t offset = address & 0x1fffc;
   unsigned i;

   for (i = 0; i < 4; ++i)
   {
      const uint32_t sram_i = sram_index(&pi->sram, offset + i);
      const unsigned shift = 24 - 8 * i;
      if (sram_i != UINT32_MAX && (mask >> shift & 0xff))
         pi->sram.data[sram_i ^ S8] = (uint8_t)(value >> shift);
   }
   sram_save(&pi->sram);
   return 0;
}
