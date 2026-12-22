/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - gb_cart.c                                               *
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

#include "gb_cart.h"

#include "api/m64p_types.h"
#include "api/callbacks.h"

#include <string.h>

enum { ROM_BANK = 0x4000, RAM_BANK = 0x2000, RAM_BASE = 0xa000, RAM_END = 0xc000 };

/* The header's cartridge type (0x147) and RAM size (0x149). */
static int parse_header(struct gb_cart* cart)
{
   static const size_t ram_sizes[] = { 0, 0x800, 0x2000, 0x8000, 0x20000, 0x10000 };
   const uint8_t type = cart->rom[0x147];
   const uint8_t ram  = cart->rom[0x149];
   int has_ram;

   cart->ram_bank_mask = 0x03;
   switch (type)
   {
      case 0x00: case 0x08: case 0x09:
         cart->mapper = GB_ROM_ONLY;
         has_ram      = type != 0x00;
         break;
      case 0x01: case 0x02: case 0x03:
         cart->mapper = GB_MBC1;
         has_ram      = type != 0x01;
         break;
      case 0x0f: case 0x10: case 0x11: case 0x12: case 0x13:
         cart->mapper = GB_MBC3;
         has_ram      = type != 0x0f && type != 0x11;
         break;
      case 0x19: case 0x1a: case 0x1b: case 0x1c: case 0x1d: case 0x1e:
         cart->mapper = GB_MBC5;
         has_ram      = type != 0x19 && type != 0x1c;
         /* Bit 3 drives the motor of a rumble cartridge. */
         cart->ram_bank_mask = type >= 0x1c ? 0x07 : 0x0f;
         break;
      default:
         return -1;
   }
   cart->ram_size = has_ram && ram < sizeof(ram_sizes) / sizeof(ram_sizes[0]) ? ram_sizes[ram] : 0;
   return 0;
}

int init_gb_cart(struct gb_cart* cart, const uint8_t* rom, size_t rom_size, uint8_t* ram)
{
   memset(cart, 0, sizeof(*cart));
   if (rom == NULL || rom_size < 2 * ROM_BANK || rom_size % ROM_BANK != 0)
      return -1;

   cart->rom      = rom;
   cart->rom_size = rom_size;
   cart->ram      = ram;
   if (parse_header(cart) != 0)
   {
      memset(cart, 0, sizeof(*cart));
      return -1;
   }
   poweron_gb_cart(cart);
   return 0;
}

void poweron_gb_cart(struct gb_cart* cart)
{
   cart->rom_bank    = 1;
   cart->ram_bank    = 0;
   cart->ram_enabled = 0;
   cart->mode        = 0;
}

static size_t rom_offset(const struct gb_cart* cart, uint16_t address)
{
   size_t bank = address / ROM_BANK;

   if (cart->mapper == GB_MBC1)
      bank = address < ROM_BANK ? (cart->mode ? cart->ram_bank << 5 : 0) : (cart->ram_bank << 5 | cart->rom_bank);
   else if (cart->mapper != GB_ROM_ONLY && address >= ROM_BANK)
      bank = cart->rom_bank;
   /* The address lines a smaller chip lacks are not connected. */
   return (bank * ROM_BANK + address % ROM_BANK) % cart->rom_size;
}

/* The byte of RAM the address selects, or NULL if none answers. */
static uint8_t* ram_at(const struct gb_cart* cart, uint16_t address)
{
   size_t bank = cart->ram_bank;

   if (address < RAM_BASE || address >= RAM_END || cart->ram_size == 0)
      return NULL;
   if (cart->mapper != GB_ROM_ONLY && !cart->ram_enabled)
      return NULL;
   if (cart->mapper == GB_ROM_ONLY || (cart->mapper == GB_MBC1 && !cart->mode))
      bank = 0;
   return &cart->ram[(bank * RAM_BANK + (address - RAM_BASE)) % cart->ram_size];
}

static int clock_selected(const struct gb_cart* cart)
{
   return cart->mapper == GB_MBC3 && cart->ram_bank >= 0x08;
}

void read_gb_cart(const struct gb_cart* cart, uint16_t address, uint8_t* data, size_t size)
{
   size_t i;

   for (i = 0; i < size; ++i, ++address)
   {
      if (address < 2 * ROM_BANK)
         data[i] = cart->rom[rom_offset(cart, address)];
      else if (address >= RAM_BASE && address < RAM_END && clock_selected(cart))
         data[i] = 0;
      else
      {
         const uint8_t* ram = ram_at(cart, address);
         data[i] = ram ? *ram : 0xff;
      }
   }
}

static void write_mapper(struct gb_cart* cart, uint16_t address, uint8_t value)
{
   if (cart->mapper == GB_ROM_ONLY)
      return;

   switch (address >> 13)
   {
      case 0:
         cart->ram_enabled = (value & 0x0f) == 0x0a;
         break;
      case 1:
         if (cart->mapper == GB_MBC5)
            cart->rom_bank = address < 0x3000 ? (cart->rom_bank & 0x100) | value
                                              : (cart->rom_bank & 0x0ff) | (value & 1) << 8;
         else
         {
            /* MBC1 and MBC3 cannot select bank 0 here. */
            value &= cart->mapper == GB_MBC1 ? 0x1f : 0x7f;
            cart->rom_bank = value ? value : 1;
         }
         break;
      case 2:
         /* MBC3 selects its clock registers with 8 to 12. */
         cart->ram_bank = cart->mapper == GB_MBC3 && value >= 0x08 && value <= 0x0c ?
            value : value & cart->ram_bank_mask;
         break;
      case 3:
         if (cart->mapper == GB_MBC1)
            cart->mode = value & 1;
         break;
   }
}

void write_gb_cart(struct gb_cart* cart, uint16_t address, const uint8_t* data, size_t size)
{
   size_t i;

   for (i = 0; i < size; ++i, ++address)
   {
      if (address < 2 * ROM_BANK)
         write_mapper(cart, address, data[i]);
      else if (!clock_selected(cart))
      {
         uint8_t* ram = ram_at(cart, address);
         if (ram)
            *ram = data[i];
      }
   }
}
