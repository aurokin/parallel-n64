/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - sram.h                                                  *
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

#ifndef M64P_PI_SRAM_H
#define M64P_PI_SRAM_H

#include <stdint.h>

struct pi_controller;

enum
{
   SRAM_SIZE        = 0x8000,
   SRAM_BANKED_SIZE = 3 * SRAM_SIZE,
   SRAM_LARGE_SIZE  = 0x20000
};

struct sram
{
   /* external sram storage */
   void* user_data;
   void (*save)(void*);
   uint8_t* data;
   /* SRAM_BANKED_SIZE bytes: three chips, 256 KiB apart in domain 2. */
   int banked;
   /* Bytes of the chip; of each chip if banked. */
   uint32_t size;
};

void init_sram(struct sram* sram, void* user_data, void (*save)(void*), uint8_t* data);

/* Dezaemon 3D's 96 KiB cartridge, in place of the 32 KiB of init_sram. */
void attach_banked_sram(struct sram* sram, uint8_t* data);

/* Homebrew's 128 KiB in one piece. */
void attach_large_sram(struct sram* sram, uint8_t* data);

/* Whether a DMA starting at this PI bus address is for the save chip. */
static inline int sram_decodes(const struct sram* sram, uint32_t cart_addr)
{
   return cart_addr >= 0x08000000 && cart_addr < (sram->banked ? 0x080c0000u : sram->size == SRAM_LARGE_SIZE ? 0x08020000u : 0x08010000u);
}

void sram_save(struct sram* sram);

/* The SRAM part of a new save file, for a game with any save chip: zeros,
 * which Animal Forest's clock setting there starts from. */
void format_sram(uint8_t* sram);

/* Before a game with SRAM starts, with its save file loaded: a part still all
 * zeros was never saved to, and becomes 0xff like the other new save chips.
 * To a game that only compares a checksum, zeros are a valid save. Returns
 * whether it did. */
int blank_unused_sram(uint8_t* sram);

void dma_write_sram(struct pi_controller* pi);
void dma_read_sram(struct pi_controller* pi);

/* A CPU load or store in the first 128 KiB of domain 2. */
int read_sram(void* opaque, uint32_t address, uint32_t* value);
int write_sram(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

#endif
