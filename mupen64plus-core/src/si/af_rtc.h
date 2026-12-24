/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - af_rtc.h                                                *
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

#ifndef M64P_SI_AF_RTC_H
#define M64P_SI_AF_RTC_H

#include <stdint.h>

struct tm;

struct af_rtc
{
   /* external time source */
   void* user_data;
   const struct tm* (*get_time)(void*);
   /* Whether the cartridge has the clock. */
   uint8_t present;
   /* Seconds the cartridge clock is ahead of the host's, little-endian:
    * where the save file keeps them, or offset below without one. */
   uint8_t* saved_offset;
   uint8_t offset[8];
   /* Block 0: byte 0 write-protects blocks 1 and 2 (bits 0 and 1), byte 1
    * stops the clock (bit 2). */
   uint8_t control[2];
   /* What a stopped clock shows. */
   int64_t stopped_at;
};

const struct tm* af_rtc_get_time(struct af_rtc* rtc);

void init_af_rtc(struct af_rtc* rtc,
      void* user_data,
      const struct tm* (*get_time)(void*));

void af_rtc_status_command(struct af_rtc* rtc, uint8_t* cmd);
void af_rtc_read_command(struct af_rtc* rtc, uint8_t* cmd);
void af_rtc_write_command(struct af_rtc* rtc, uint8_t* cmd);

#endif
