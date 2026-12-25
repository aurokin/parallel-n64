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
   int has_ram, has_clock = 0;

   cart->ram_bank_mask = 0x03;
   cart->ram_size      = 0;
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
      case 0x05: case 0x06:
         /* The mapper's own 512 half bytes, which the header does not count. */
         cart->mapper   = GB_MBC2;
         cart->ram_size = 0x200;
         return 0;
      case 0x0f: case 0x10: case 0x11: case 0x12: case 0x13:
         cart->mapper = GB_MBC3;
         has_ram      = type != 0x0f && type != 0x11;
         has_clock    = type <= 0x10;
         /* The larger board, of the Japanese Crystal, has eight banks. */
         if (ram == 0x05)
            cart->ram_bank_mask = 0x07;
         break;
      case 0x19: case 0x1a: case 0x1b: case 0x1c: case 0x1d: case 0x1e:
         cart->mapper = GB_MBC5;
         has_ram      = type != 0x19 && type != 0x1c;
         /* Bit 3 drives the motor of a rumble cartridge. */
         cart->ram_bank_mask = type >= 0x1c ? 0x07 : 0x0f;
         break;
      case 0xfe: case 0xff:
         cart->mapper = type == 0xfe ? GB_HUC3 : GB_HUC1;
         has_ram      = 1;
         break;
      default:
         return -1;
   }
   cart->ram_size = has_ram && ram < sizeof(ram_sizes) / sizeof(ram_sizes[0]) ? ram_sizes[ram] : 0;
   if (has_clock)
      cart->clock = cart->ram + cart->ram_size;
   return 0;
}

int init_gb_cart(struct gb_cart* cart, const uint8_t* rom, size_t rom_size, uint8_t* save)
{
   memset(cart, 0, sizeof(*cart));
   if (rom == NULL || rom_size < 2 * ROM_BANK || rom_size % ROM_BANK != 0)
      return -1;

   cart->rom      = rom;
   cart->rom_size = rom_size;
   cart->ram      = save;
   if (parse_header(cart) != 0)
   {
      memset(cart, 0, sizeof(*cart));
      return -1;
   }
   poweron_gb_cart(cart);
   return 0;
}

size_t gb_cart_save_size(const struct gb_cart* cart)
{
   return cart->ram_size + (cart->clock ? GB_CLOCK_SIZE : 0);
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

/* HuC1 shows its RAM unless the infrared port is selected; HuC3 with 0, for
 * reading only, and 10. */
static int huc_shows_ram(const struct gb_cart* cart)
{
   return cart->mapper == GB_HUC1 ? cart->mode != 0x0e : cart->mode == 0x00 || cart->mode == 0x0a;
}

/* The byte of RAM the address selects, or NULL if none answers. */
static uint8_t* ram_at(const struct gb_cart* cart, uint16_t address)
{
   size_t bank = cart->ram_bank;

   if (address < RAM_BASE || address >= RAM_END || cart->ram_size == 0)
      return NULL;
   if (cart->mapper == GB_HUC1 || cart->mapper == GB_HUC3)
   {
      if (!huc_shows_ram(cart))
         return NULL;
   }
   else if (cart->mapper != GB_ROM_ONLY && !cart->ram_enabled)
      return NULL;
   if (cart->mapper == GB_ROM_ONLY || (cart->mapper == GB_MBC1 && !cart->mode))
      bank = 0;
   return &cart->ram[(bank * RAM_BANK + (address - RAM_BASE)) % cart->ram_size];
}

static int clock_selected(const struct gb_cart* cart)
{
   return cart->mapper == GB_MBC3 && cart->ram_bank >= 0x08;
}

enum
{
   CLOCK_SECONDS, CLOCK_MINUTES, CLOCK_HOURS, CLOCK_DAYS, CLOCK_CONTROL, CLOCK_REGS,
   CLOCK_LATCHED = CLOCK_REGS,         /* the same five, as the program reads them */
   CLOCK_TIME    = 2 * CLOCK_REGS * 4, /* offset of the host's time */

   CONTROL_DAY_HIGH = 0x01, CONTROL_HALT = 0x40, CONTROL_CARRY = 0x80
};

/* The bits a register has. */
static const uint8_t clock_masks[CLOCK_REGS] = { 0x3f, 0x3f, 0x1f, 0xff, 0xc1 };

static uint8_t clock_get(const struct gb_cart* cart, unsigned reg)
{
   return cart->clock[4 * reg] & clock_masks[reg % CLOCK_REGS];
}

static void clock_set(struct gb_cart* cart, unsigned reg, unsigned value)
{
   memset(cart->clock + 4 * reg, 0, 4);
   cart->clock[4 * reg] = (uint8_t)value & clock_masks[reg % CLOCK_REGS];
}

/* Brings the registers up to the host's time. */
static void clock_advance(struct gb_cart* cart)
{
   uint8_t* stamp = cart->clock + CLOCK_TIME;
   uint64_t now, then = 0, elapsed, days;
   unsigned control, i;

   if (cart->host_time == NULL)
      return;
   now = cart->host_time();
   for (i = 0; i < 8; ++i)
   {
      then |= (uint64_t)stamp[i] << 8 * i;
      stamp[i] = (uint8_t)(now >> 8 * i);
   }
   /* A save without a clock is filled with 0xff: this one starts at 0. */
   if (then == UINT64_MAX)
   {
      memset(cart->clock, 0, CLOCK_TIME);
      return;
   }
   /* Older emulators wrote the time in 32 bits; the rest is filled with 0xff. */
   if (then >> 32 == 0xffffffff)
      then &= 0xffffffff;
   control = clock_get(cart, CLOCK_CONTROL);
   /* The host's clock may have been set back. */
   if ((control & CONTROL_HALT) || now <= then)
      return;

   elapsed = now - then + clock_get(cart, CLOCK_SECONDS) + 60 * clock_get(cart, CLOCK_MINUTES)
           + 3600 * clock_get(cart, CLOCK_HOURS);
   days = elapsed / 86400 + clock_get(cart, CLOCK_DAYS) + ((control & CONTROL_DAY_HIGH) << 8);
   clock_set(cart, CLOCK_SECONDS, elapsed % 60);
   clock_set(cart, CLOCK_MINUTES, elapsed / 60 % 60);
   clock_set(cart, CLOCK_HOURS, elapsed / 3600 % 24);
   clock_set(cart, CLOCK_DAYS, days & 0xff);
   clock_set(cart, CLOCK_CONTROL, (control & CONTROL_CARRY) | (days >> 8 & CONTROL_DAY_HIGH)
                                | (days > 0x1ff ? CONTROL_CARRY : 0));
}

static void clock_latch(struct gb_cart* cart)
{
   unsigned reg;

   clock_advance(cart);
   for (reg = 0; reg < CLOCK_REGS; ++reg)
      clock_set(cart, CLOCK_LATCHED + reg, clock_get(cart, reg));
}

static uint8_t read_clock(const struct gb_cart* cart)
{
   return cart->clock && cart->ram_enabled ? clock_get(cart, CLOCK_LATCHED + cart->ram_bank - 0x08) : 0xff;
}

static void write_clock(struct gb_cart* cart, uint8_t value)
{
   if (!cart->clock || !cart->ram_enabled)
      return;
   clock_advance(cart);
   clock_set(cart, cart->ram_bank - 0x08, value);
}

/* What the cartridge answers where it shows no RAM. */
static uint8_t read_no_ram(const struct gb_cart* cart)
{
   return cart->mapper == GB_HUC1 && cart->mode == 0x0e ? 0xc0 : 0xff;
}

void read_gb_cart(const struct gb_cart* cart, uint16_t address, uint8_t* data, size_t size)
{
   size_t i;

   for (i = 0; i < size; ++i, ++address)
   {
      if (address < 2 * ROM_BANK)
         data[i] = cart->rom[rom_offset(cart, address)];
      else if (address >= RAM_BASE && address < RAM_END && clock_selected(cart))
         data[i] = read_clock(cart);
      else
      {
         const uint8_t* ram = ram_at(cart, address);
         data[i] = !ram ? read_no_ram(cart) : cart->mapper == GB_MBC2 ? *ram | 0xf0 : *ram;
      }
   }
}

static void write_mapper(struct gb_cart* cart, uint16_t address, uint8_t value)
{
   if (cart->mapper == GB_ROM_ONLY)
      return;
   if (cart->mapper == GB_MBC2)
   {
      /* One address line tells its two registers apart. */
      value &= 0x0f;
      if (address >= ROM_BANK)
         return;
      if (address & 0x100)
         cart->rom_bank = value ? value : 1;
      else
         cart->ram_enabled = value == 0x0a;
      return;
   }

   switch (address >> 13)
   {
      case 0:
         cart->ram_enabled = (value & 0x0f) == 0x0a;
         if (cart->mapper == GB_HUC1 || cart->mapper == GB_HUC3)
            cart->mode = value & 0x0f;
         break;
      case 1:
         if (cart->mapper == GB_MBC5)
            cart->rom_bank = address < 0x3000 ? (cart->rom_bank & 0x100) | value
                                              : (cart->rom_bank & 0x0ff) | (value & 1) << 8;
         else if (cart->mapper == GB_HUC1 || cart->mapper == GB_HUC3)
            cart->rom_bank = value & 0x7f;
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
         else if (cart->mapper == GB_MBC3)
         {
            /* 0 and then 1 copies the time to where the program reads it. */
            if (cart->clock && cart->mode && value == 1)
               clock_latch(cart);
            cart->mode = value == 0;
         }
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
      else if (address >= RAM_BASE && address < RAM_END && clock_selected(cart))
         write_clock(cart, data[i]);
      else if (cart->mapper != GB_HUC3 || cart->mode == 0x0a)
      {
         uint8_t* ram = ram_at(cart, address);
         if (ram)
            *ram = data[i];
      }
   }
}
