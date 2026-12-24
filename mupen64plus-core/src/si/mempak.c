/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
* Mupen64plus - mempak.c *
* Mupen64Plus homepage: http://code.google.com/p/mupen64plus/ *
* Copyright (C) 2014 Bobby Smiles *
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
#include "mempak.h"

#include <stdint.h>
#include <string.h>

/* Pages of a one-bank pak: the ID block with its copies, the page table, the
 * table's copy, the directory of sixteen notes (two pages), then the data. */
enum
{
   PAK_PAGE_SIZE   = 0x100,
   PAK_PAGES       = MEMPAK_SIZE / PAK_PAGE_SIZE,
   PAGE_TABLE      = 1 * PAK_PAGE_SIZE,
   PAGE_TABLE_COPY = 2 * PAK_PAGE_SIZE,
   DIRECTORY       = 3 * PAK_PAGE_SIZE,
   FIRST_DATA_PAGE = 5,
   NOTE_SIZE       = 0x20
};

/* format_mempak used to fill the directory with the page table's "free" mark,
 * 0x0003. A game reads that as sixteen notes in use, with no room for its own.
 * Save files written then still hold it, some beside real notes a game has
 * put in their place, so each note is judged alone. None of the player's can
 * be taken for one: this pattern puts the note's start page at 3, which is
 * the directory itself (data begins at page 5), and has the status flag that
 * marks a written note (0x02) clear. */
static void empty_false_notes(uint8_t* data)
{
   size_t note, i;

   for (note = DIRECTORY; note < FIRST_DATA_PAGE * PAK_PAGE_SIZE; note += NOTE_SIZE)
   {
      for (i = 0; i < NOTE_SIZE && data[note + i] == (i & 1 ? 0x03 : 0x00); ++i);
      if (i == NOTE_SIZE)
         memset(&data[note], 0, NOTE_SIZE);
   }
}

void init_mempak(struct mempak* mpk, void* user_data, void (*save)(void*), uint8_t* data)
{
   mpk->user_data = user_data;
   mpk->save = save;
   mpk->data = data;
   empty_false_notes(data);
}

void mempak_save(struct mempak* mpk)
{
   mpk->save(mpk->user_data);
}

void format_mempak(uint8_t* mpk_data)
{
   size_t i;

   static const uint8_t init[] =
   {
      0x81,0x01,0x02,0x03, 0x04,0x05,0x06,0x07, 0x08,0x09,0x0a,0x0b, 0x0c,0x0d,0x0e,0x0f,
      0x10,0x11,0x12,0x13, 0x14,0x15,0x16,0x17, 0x18,0x19,0x1a,0x1b, 0x1c,0x1d,0x1e,0x1f,
      0xff,0xff,0xff,0xff, 0x05,0x1a,0x5f,0x13, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,
      0xff,0xff,0xff,0xff, 0xff,0xff,0xff,0xff, 0xff,0xff,0x01,0xff, 0x66,0x25,0x99,0xcd,
      0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,
      0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,
      0xff,0xff,0xff,0xff, 0x05,0x1a,0x5f,0x13, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,
      0xff,0xff,0xff,0xff, 0xff,0xff,0xff,0xff, 0xff,0xff,0x01,0xff, 0x66,0x25,0x99,0xcd,
      0xff,0xff,0xff,0xff, 0x05,0x1a,0x5f,0x13, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,
      0xff,0xff,0xff,0xff, 0xff,0xff,0xff,0xff, 0xff,0xff,0x01,0xff, 0x66,0x25,0x99,0xcd,
      0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,
      0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,
      0xff,0xff,0xff,0xff, 0x05,0x1a,0x5f,0x13, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,
      0xff,0xff,0xff,0xff, 0xff,0xff,0xff,0xff, 0xff,0xff,0x01,0xff, 0x66,0x25,0x99,0xcd,
      0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,
      0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00
   };

   memset(mpk_data, 0, MEMPAK_SIZE);
   memcpy(mpk_data, init, sizeof(init));

   /* Every data page is free (3). The first entry's low byte is the sum of
    * the data pages' entries. */
   for (i = FIRST_DATA_PAGE; i < PAK_PAGES; ++i)
   {
      mpk_data[PAGE_TABLE + 2 * i + 1] = 0x03;
      mpk_data[PAGE_TABLE + 1] += 0x03;
   }
   memcpy(&mpk_data[PAGE_TABLE_COPY], &mpk_data[PAGE_TABLE], PAK_PAGE_SIZE);
}

int mempak_has_notes(const uint8_t* data)
{
   size_t note;

   /* Bytes 6 and 7 are the note's first page: 0 in an empty entry, 3 in a
    * false one (see empty_false_notes). */
   for (note = DIRECTORY; note < FIRST_DATA_PAGE * PAK_PAGE_SIZE; note += NOTE_SIZE)
      if (data[note + 6] == 0 && data[note + 7] >= FIRST_DATA_PAGE && data[note + 7] < PAK_PAGES)
         return 1;
   return 0;
}

void mempak_read_command(struct mempak* mpk, uint16_t address, uint8_t *data, size_t size)
{
   if (address < 0x8000)
      memcpy(data, &mpk->data[address], size);
   else
      memset(data, 0x00, size);
}

void mempak_write_command(struct mempak* mpk, uint16_t address, const uint8_t *data, size_t size)
{
   if (address < 0x8000)
   {
      memcpy(&mpk->data[address], data, size);
      mempak_save(mpk);
   }
}
