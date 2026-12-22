/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
* Mupen64plus - flashram.h *
* Mupen64Plus homepage: http://code.google.com/p/mupen64plus/ *
* Copyright (C) 2014 Bobby Smiles *
* Copyright (C) 2002 Hacktarux *
* *
* This program is free software; you can redistribute it and/or modify *
* it under the terms of the GNU General Public License as published by *
* the Free Software Foundation; either version 2 of the License, or *
* (at your option) any later version. *
* *
* This program is distributed in the hope that it will be useful, *
* but WITHOUT ANY WARRANTY; without even the implied warranty of *
* MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the *
* GNU General Public License for more details. *
* *
* You should have received a copy of the GNU General Public License *
* along with this program; if not, write to the *
* Free Software Foundation, Inc., *
* 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA. *
* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#ifndef M64P_PI_FLASHRAM_H
#define M64P_PI_FLASHRAM_H

#include <stdint.h>

struct pi_controller;

enum
{
   FLASHRAM_SIZE        = 0x20000,
   FLASHRAM_SECTOR_SIZE = 0x4000,
   FLASHRAM_PAGE_SIZE   = 0x80
};

/* The values are stored in savestates. */
enum flashram_mode
{
   FLASHRAM_MODE_STATUS       = 0,
   FLASHRAM_MODE_SECTOR_ERASE = 1, /* set up; 0x78 executes it */
   FLASHRAM_MODE_PAGE_PROGRAM = 2, /* DMA fills the page buffer */
   FLASHRAM_MODE_READ         = 3,
   FLASHRAM_MODE_SILICON_ID   = 4,
   FLASHRAM_MODE_CHIP_ERASE   = 5  /* set up; 0x78 executes it */
};

struct flashram
{
   /* external sram storage */
   void* user_data;
   void (*save)(void*);
   uint8_t* data;

   enum flashram_mode mode;
   uint64_t status;
   unsigned int erase_offset;
   /* RDRAM address of the last page loaded. States hold it in place of the
    * page: flashram_after_load reads the page again. */
   unsigned int write_pointer;
   /* The chip's own copy of the page to program, all ones when none is loaded. */
   uint8_t page_buf[FLASHRAM_PAGE_SIZE];
};

void init_flashram(struct flashram* flashram,
      void* user_data,
      void (*save)(void*),
      uint8_t* data);

void poweron_flashram(struct flashram* flashram);

void flashram_save(struct flashram* flashram);

void format_flashram(uint8_t* flash);

/* After a state load has restored RDRAM and the fields above. */
void flashram_after_load(struct pi_controller* pi);

int read_flashram_status(void* opaque, uint32_t address, uint32_t* value);
int write_flashram_command(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

void dma_read_flashram(struct pi_controller* pi);
void dma_write_flashram(struct pi_controller* pi);

#endif
