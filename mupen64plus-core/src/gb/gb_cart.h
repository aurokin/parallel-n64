/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - gb_cart.h                                               *
 *   Mupen64Plus homepage: http://code.google.com/p/mupen64plus/           *
 *   Copyright (C) 2015 Bobby Smiles                                       *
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

#ifndef M64P_GB_GB_CART_H
#define M64P_GB_GB_CART_H

#include <stddef.h>
#include <stdint.h>

enum gb_mapper { GB_ROM_ONLY, GB_MBC1, GB_MBC3, GB_MBC5 };

enum { GB_CART_MAX_RAM = 0x20000 };

/* A Game Boy cartridge as the Transfer Pak sees it: its bus, not its console.
 * MBC3's clock registers read 0 and ignore writes. */
struct gb_cart
{
   const uint8_t* rom;      /* NULL without a cartridge */
   size_t rom_size;
   uint8_t* ram;
   size_t ram_size;
   enum gb_mapper mapper;
   uint8_t ram_bank_mask;

   /* What the program wrote to the mapper. */
   uint16_t rom_bank;
   uint8_t ram_bank;
   uint8_t ram_enabled;
   uint8_t mode;            /* MBC1's banking mode */
};

/* Takes `rom` and `ram` (GB_CART_MAX_RAM bytes, the battery-backed part of the
 * save), which must outlive the cartridge. Returns 0, or -1 and leaves the
 * slot empty if the image is no supported cartridge. */
int init_gb_cart(struct gb_cart* cart, const uint8_t* rom, size_t rom_size, uint8_t* ram);

/* The cartridge's supply comes on: the mapper forgets its banks. */
void poweron_gb_cart(struct gb_cart* cart);

void read_gb_cart(const struct gb_cart* cart, uint16_t address, uint8_t* data, size_t size);
/* `size` bytes from `address` on. A mapper register keeps the last one. */
void write_gb_cart(struct gb_cart* cart, uint16_t address, const uint8_t* data, size_t size);

#endif
