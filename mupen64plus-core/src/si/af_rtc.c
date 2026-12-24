/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
* Mupen64plus - af_rtc.c *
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

#include "af_rtc.h"

#include "api/m64p_types.h"
#include "api/callbacks.h"

#include <string.h>
#include <time.h>

static uint8_t byte2bcd(int n)
{
   n %= 100;
   return ((n / 10) << 4) | (n % 10);
}

static int bcd2int(uint8_t bcd)
{
   return (bcd >> 4) * 10 + (bcd & 0xf);
}

const struct tm* af_rtc_get_time(struct af_rtc* rtc)
{
   return rtc->get_time(rtc->user_data);
}

/* Seconds since 1970 of a calendar time, as if it were UTC: differences of
 * two of them do not depend on the host's time zone rules. */
static int64_t calendar_seconds(int year, int month, int day, int hour, int min, int sec)
{
   static const int days_before[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
   const int leap_years = (year - (month <= 2)) / 4 - (year - (month <= 2)) / 100 + (year - (month <= 2)) / 400;
   const int64_t days   = (int64_t)(year - 1970) * 365 + leap_years - 477 + days_before[(month + 11) % 12] + day - 1;

   return ((days * 24 + hour) * 60 + min) * 60 + sec;
}

static int64_t host_seconds(struct af_rtc* rtc)
{
   const struct tm* now = af_rtc_get_time(rtc);

   return calendar_seconds(now->tm_year + 1900, now->tm_mon + 1, now->tm_mday,
         now->tm_hour, now->tm_min, now->tm_sec);
}

static int stopped(const struct af_rtc* rtc)
{
   return (rtc->control[1] & 0x04) != 0;
}

/* Bit 7: the clock is stopped. */
static uint8_t status_byte(const struct af_rtc* rtc)
{
   return stopped(rtc) ? 0x80 : 0x00;
}

static int64_t clock_seconds(struct af_rtc* rtc)
{
   uint64_t offset = 0;
   int i;

   if (stopped(rtc))
      return rtc->stopped_at;
   for (i = 7; i >= 0; --i)
      offset = offset << 8 | rtc->saved_offset[i];
   return host_seconds(rtc) + (int64_t)offset;
}

static void set_clock(struct af_rtc* rtc, int64_t seconds)
{
   uint64_t offset;
   int i;

   rtc->stopped_at = seconds;
   if (stopped(rtc))
      return;
   offset = (uint64_t)(seconds - host_seconds(rtc));
   for (i = 0; i < 8; ++i)
      rtc->saved_offset[i] = (uint8_t)(offset >> (8 * i));
}

void af_rtc_status_command(struct af_rtc *rtc, uint8_t *cmd)
{
   /* AF-RTC status query */
   cmd[3] = 0x00;
   cmd[4] = 0x10;
   cmd[5] = status_byte(rtc);
}

void af_rtc_read_command(struct af_rtc *rtc, uint8_t *cmd)
{
   /* read RTC block (cmd[3]: block number) */
   switch (cmd[3])
   {
      case 0:
         cmd[4] = rtc->control[0];
         cmd[5] = rtc->control[1];
         cmd[12] = status_byte(rtc);
         break;
      case 1:
         DebugMessage(M64MSG_ERROR, "AF-RTC read command: cannot read block 1");
         break;
      case 2:
      {
         const time_t now = (time_t)clock_seconds(rtc);
         const struct tm *rtc_time = gmtime(&now);

         if (!rtc_time)
            break;
         cmd[4] = byte2bcd(rtc_time->tm_sec);
         cmd[5] = byte2bcd(rtc_time->tm_min);
         cmd[6] = 0x80 + byte2bcd(rtc_time->tm_hour);
         cmd[7] = byte2bcd(rtc_time->tm_mday);
         cmd[8] = byte2bcd(rtc_time->tm_wday);
         cmd[9] = byte2bcd(rtc_time->tm_mon + 1);
         cmd[10] = byte2bcd(rtc_time->tm_year);
         cmd[11] = byte2bcd(rtc_time->tm_year / 100);
         cmd[12] = status_byte(rtc);
         break;
      }
   }
}

/* cmd[3] is the block, cmd[4..11] its data and cmd[12] the reply. A game sets
 * the clock by stopping it, writing block 2 and starting it again. */
void af_rtc_write_command(struct af_rtc *rtc, uint8_t* cmd)
{
   const uint8_t* data = cmd + 4;

   switch (cmd[3])
   {
      case 0:
      {
         const int64_t now = clock_seconds(rtc);

         rtc->control[0] = data[0];
         rtc->control[1] = data[1];
         set_clock(rtc, now);
         break;
      }
      case 1:
         DebugMessage(M64MSG_ERROR, "AF-RTC write command: cannot write block 1");
         break;
      case 2:
         if (!(rtc->control[0] & 0x02))
            set_clock(rtc, calendar_seconds(1900 + bcd2int(data[7]) * 100 + bcd2int(data[6]),
                     bcd2int(data[5]), bcd2int(data[3]), bcd2int(data[2] & 0x7f), bcd2int(data[1]), bcd2int(data[0])));
         break;
   }
   cmd[12] = status_byte(rtc);
}

void init_af_rtc(struct af_rtc* rtc,
      void* user_data,
      const struct tm* (*get_time)(void*))
{
   rtc->user_data = user_data;
   rtc->get_time = get_time;
   rtc->present = 0;
   memset(rtc->offset, 0, sizeof(rtc->offset));
   rtc->saved_offset = rtc->offset;
   rtc->control[0] = 0x00;
   rtc->control[1] = 0x02;
   rtc->stopped_at = 0;
}
