/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - pif.c                                                   *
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

#include "pif.h"
#include "n64_cic_nus_6105.h"
#include "game_controller.h"
#include "si_controller.h"

#include "../api/m64p_types.h"
#include "../api/callbacks.h"
#include "../memory/memory.h"
#include "../plugin/plugin.h"
#include "r4300/r4300_core.h"

#include "../plugin/emulate_game_controller_via_input_plugin.h"
#include "../plugin/rumble_via_input_plugin.h"

#include <string.h>

//#define DEBUG_PIF
#ifdef DEBUG_PIF
void print_pif(struct pif* pif)
{
   int i;
   for (i=0; i<(64/8); i++)
      DebugMessage(M64MSG_INFO, "%x %x %x %x | %x %x %x %x",
            pif->ram[i*8+0], pif->ram[i*8+1], pif->ram[i*8+2], pif->ram[i*8+3],
            pif->ram[i*8+4], pif->ram[i*8+5], pif->ram[i*8+6], pif->ram[i*8+7]);
}
#endif

/* Bytes that stand where a command's transmit length would. */
enum { PIF_SKIP_CHANNEL = 0x00, PIF_RESET_CHANNEL = 0xFD };

static int is_pif_padding(uint8_t byte)
{
   return byte == 0xFF || byte == 0xB4 || byte == 0x56 || byte == 0xB8;
}

/* Bytes, from the transmit-length byte on, that the handler for the command
 * at ram[i] reads or writes. The handlers use fixed offsets whatever lengths
 * the frame gives (a Controller Pak read stores 32 bytes and a CRC at cmd[5]
 * to cmd[37]), so the frame's own lengths are not enough to bound them. */
static unsigned pif_command_footprint(const uint8_t* cmd, int channel)
{
   const unsigned lengths = 2u + cmd[0] + (cmd[1] & 0x3F);
   unsigned handler;

   if (channel < 4)
   {
      switch (cmd[2])
      {
         case PIF_CMD_STATUS: case PIF_CMD_RESET: handler = 6; break;
         case PIF_CMD_CONTROLLER_READ: handler = 7; break;
         case PIF_CMD_PAK_READ: case PIF_CMD_PAK_WRITE: handler = 38; break;
         default: handler = 3; break;
      }
   }
   else
   {
      switch (cmd[2])
      {
         case PIF_CMD_STATUS: case PIF_CMD_AF_RTC_STATUS: handler = 6; break;
         case PIF_CMD_EEPROM_READ: handler = 12; break;
         case PIF_CMD_EEPROM_WRITE: case PIF_CMD_AF_RTC_READ: case PIF_CMD_AF_RTC_WRITE: handler = 13; break;
         default: handler = 3; break;
      }
   }
   return lengths > handler ? lengths : handler;
}

/* A command whose handler would reach past PIF RAM ends the frame. Without
 * this a command late in the frame wrote into the controller records that
 * follow `ram` in struct pif (a pak read at byte 40 put its CRC into the top
 * bytes of controllers[0].user_data), and the next poll of port 1 crashed. */
static int pif_command_fits(const struct pif* pif, int i, int channel)
{
   static int warned;
   unsigned footprint;

   if (i + 3 > PIF_RAM_SIZE)
      return 0;
   footprint = pif_command_footprint(&pif->ram[i], channel);
   if (i + footprint <= PIF_RAM_SIZE)
      return 1;
   /* Once per session: a game that does this may do it every frame. */
   if (!warned)
   {
      warned = 1;
      DebugMessage(M64MSG_WARNING,
            "PIF: command %02x on channel %d at byte %d needs %u bytes, past the end of PIF RAM; frame ended",
            pif->ram[i + 2], channel, i, footprint);
   }
   return 0;
}

static void process_cart_command(struct pif* pif, uint8_t* cmd)
{
   if (!pif->af_rtc.present && cmd[2] >= PIF_CMD_AF_RTC_STATUS && cmd[2] <= PIF_CMD_AF_RTC_WRITE)
   {
      cmd[1] |= pif->eeprom.size ? PIF_NO_REPLY : PIF_NO_DEVICE;
      return;
   }

   switch (cmd[2])
   {
      case PIF_CMD_STATUS: eeprom_status_command(&pif->eeprom, cmd); break;
      case PIF_CMD_EEPROM_READ: eeprom_read_command(&pif->eeprom, cmd); break;
      case PIF_CMD_EEPROM_WRITE: eeprom_write_command(&pif->eeprom, cmd); break;
      case PIF_CMD_AF_RTC_STATUS: af_rtc_status_command(&pif->af_rtc, cmd); break;
      case PIF_CMD_AF_RTC_READ: af_rtc_read_command(&pif->af_rtc, cmd); break;
      case PIF_CMD_AF_RTC_WRITE: af_rtc_write_command(&pif->af_rtc, cmd); break;
      default:
         DebugMessage(M64MSG_ERROR, "unknown PIF command: %02x", cmd[2]);
         cmd[1] |= PIF_NO_REPLY;
   }
}

static void game_controller_dummy_save(void *user_data)
{
}

void init_pif(struct pif *pif,
      void *eeprom_user_data,
      void (*eeprom_save)(void*),
      uint8_t *eeprom_data,
      size_t eeprom_size,
      uint16_t eeprom_id,
      void* af_rtc_user_data,
      const struct tm* (*af_rtc_get_time)(void*),
      const uint8_t *ipl3
      )
{
   size_t i;

   for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i)
   {
      static int32_t channels[] = { 0, 1, 2, 3 };
      init_game_controller(
            &pif->controllers[i], 
            (void*)&channels[i],
            egcvip_is_connected,
            egcvip_get_input,
            NULL,
            &game_controller_dummy_save,
            &saved_memory.mempack[i][0],
            &channels[i],
            rvip_rumble
            );
   }

   init_eeprom(&pif->eeprom,
         eeprom_user_data, eeprom_save, eeprom_data, eeprom_size, eeprom_id);
   init_af_rtc(&pif->af_rtc, af_rtc_user_data, af_rtc_get_time);
   init_cic_using_ipl3(&pif->cic, ipl3);
}

void poweron_pif(struct pif* pif)
{
   size_t i;

   memset(pif->ram, 0, PIF_RAM_SIZE);
   pif->cic_challenge = 0;
   for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i)
      poweron_game_controller(&pif->controllers[i]);
}

int read_pif_ram(void* opaque, uint32_t address, uint32_t* value)
{
   struct si_controller* si = (struct si_controller*)opaque;
   uint32_t addr            = PIF_RAM_ADDR(address);

   if (addr >= PIF_RAM_SIZE)
   {
      DebugMessage(M64MSG_ERROR, "Invalid PIF address: %08x", address);
      *value = 0;
      return -1;
   }

   memcpy(value, si->pif.ram + addr, sizeof(*value));
   *value = sl(*value);
   return 0;
}

int write_pif_ram(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
   struct si_controller* si = (struct si_controller*)opaque;
   uint32_t addr            = PIF_RAM_ADDR(address);

   if (addr >= PIF_RAM_SIZE)
   {
      DebugMessage(M64MSG_ERROR, "Invalid PIF address: %08x", address);
      return -1;
   }

   if (!si->device_time)
   {
      /* The main line's store, kept while the development switch exists. It
       * assigns the merged word to one byte, so only the first byte of the
       * addressed word arrives. */
      si->pif.ram[addr] = MASKED_WRITE((uint32_t*)(&si->pif.ram[addr]), sl(value), sl(mask));

      if ((addr == 0x3c) && (mask & 0xff))
      {
         if (si->pif.ram[0x3f] == 0x08)
         {
            si->pif.ram[0x3f] = 0;
            cp0_update_count();
            add_interrupt_event(SI_INT, /*0x100*/0x900);
         }
         else
         {
            update_pif_write(si);
         }
      }
      return 0;
   }

   {
      uint32_t word;
      memcpy(&word, si->pif.ram + addr, sizeof(word));
      word = MASKED_WRITE(&word, sl(value), sl(mask));
      memcpy(si->pif.ram + addr, &word, sizeof(word));
   }

   if ((addr == 0x3c) && (mask & 0xff))
      update_pif_write(si);
   si_pif_ram_written(si);
   return 0;
}

/* A write to PIF RAM. The PIF parses a joybus frame here but sends nothing to
 * the devices: every DMA from the PIF runs the frame (update_pif_read). */
void update_pif_write(struct si_controller *si)
{
   int i;
   struct pif* pif = &si->pif;

   pif->cic_challenge = 0;

   if (pif->ram[0x3F] > 1)
   {
      int8_t challenge[30], response[30];

      switch (pif->ram[0x3F])
      {
         case 0x02:
#ifdef DEBUG_PIF
            DebugMessage(M64MSG_INFO, "update_pif_write() pif_ram[0x3f] = 2 - CIC challenge");
#endif
            // format the 'challenge' message into 30 nibbles for X-Scale's CIC code
            for (i = 0; i < 15; i++)
            {
               challenge[i*2] =   (pif->ram[48+i] >> 4) & 0x0f;
               challenge[i*2+1] =  pif->ram[48+i]       & 0x0f;
            }
            // calculate the proper response for the given challenge (X-Scale's algorithm)
            n64_cic_nus_6105(challenge, response, CHL_LEN - 2);
            pif->ram[46] = 0;
            pif->ram[47] = 0;
            // re-format the 'response' into a byte stream
            for (i = 0; i < 15; i++)
               pif->ram[48+i] = (response[i*2] << 4) + response[i*2+1];
            // the last byte (2 nibbles) is always 0
            pif->ram[63] = 0;
            pif->cic_challenge = 1;
            break;
         case 0x08:
#ifdef DEBUG_PIF
            DebugMessage(M64MSG_INFO, "update_pif_write() pif_ram[0x3f] = 8");
#endif
            pif->ram[0x3F] = 0;
            break;
         default:
            DebugMessage(M64MSG_ERROR, "error in update_pif_write(): %x", pif->ram[0x3F]);
      }
      return;
   }
}

/* The PIF parses a joybus frame when it is written, and runs it when a 64-byte
 * read asks for the answers. pif_frame_cycles() gives the time of both, and
 * `*parse` the part that starts at the end of the write: a read requested
 * later waits only for what is left of it.
 *
 * Both together are fitted to n64-systembench's twelve "JOY" rows (a console
 * with one controller, in port 1, each frame read as soon as it was written)
 * and reproduce each within 0.1%:
 *
 *   15030  a frame that ends at once
 *    1404  a skipped channel (0x00)
 *     847  a padding byte (0xFF)
 *   12110  a command a device answers, plus 2000 for each byte sent and
 *          received (a joybus byte is 8 bits of 4 microseconds)
 *   17121  a command nothing answers, plus 2000 for each byte sent: the PIF
 *          waits for the reply before it gives up
 *    -885  for the fifth channel, which ends the frame (its skip takes 519)
 *
 * The parse is counted in the PIF's program (GenericHeroGuy/pif-sm5-rom; an
 * instruction word takes 64 cycles): 95 words for any frame and 91 for a
 * command, and all of a skip and of a padding byte.
 *
 * The time a reset (0xFD) holds the line is not known and not counted. Pro
 * Mahjong Kiwame 64 sends four before it looks for a Controller Pak.
 *
 * Call it after update_pif_read: an unanswered command has an error bit set
 * in its receive length. The frame is walked as update_pif_read walks it. */
uint32_t pif_frame_cycles(const struct pif* pif, uint32_t* parse)
{
   uint32_t run = 15030 - 95 * 64;
   int i = 0, channel = 0;

   *parse = 95 * 64;
   while (i < PIF_RAM_SIZE && channel < 5)
   {
      const uint8_t tx = pif->ram[i++];

      if (is_pif_padding(tx))
      {
         *parse += 847;
         continue;
      }
      if (tx == PIF_SKIP_CHANNEL || tx == PIF_RESET_CHANNEL)
         *parse += 1404;
      else if (tx & 0xC0)
         break;
      else
      {
         const uint8_t rx = (i < PIF_RAM_SIZE) ? pif->ram[i] : 0;

         *parse += 91 * 64;
         run += ((rx & 0xC0) ? 17121 + 2000 * tx : 12110 + 2000 * (tx + (rx & 0x3F))) - 91 * 64;
         i += 1 + tx + (rx & 0x3F);
      }
      if (++channel == 5)
         *parse -= 885;
   }
   return *parse + run;
}

/* Channels 0 to 3 are the controller ports, 4 is the cartridge. */
static void run_joybus_command(struct pif* pif, int channel, uint8_t* cmd)
{
   /* The PIF clears the error bits of the last run first, so a frame that is
    * read again shows what the devices answer now. */
   cmd[1] &= 0x3F;

   if (channel == 4)
      process_cart_command(pif, cmd);
   else if (Controls[channel].Present && Controls[channel].RawData)
   {
      input.controllerCommand(channel, cmd);
      input.readController(channel, cmd);
   }
   else
      process_controller_command(&pif->controllers[channel], cmd);
}

/* A DMA from the PIF runs the joybus frame in PIF RAM and reads the answers.
 * Each one runs it again: libultra writes a controller poll once and then
 * only reads. */
void update_pif_read(struct si_controller *si)
{
   struct pif* pif = &si->pif;
   int i = 0, channel = 0;

   /* When PIF ram contains a CIC challenge result, do not
    * process the memory as if it were normal commands. */
   if (pif->cic_challenge)
      return;

   while (i < PIF_RAM_SIZE && channel < 5)
   {
      const uint8_t tx = pif->ram[i];

      if (is_pif_padding(tx))
         ++i;
      else if (tx == PIF_SKIP_CHANNEL || tx == PIF_RESET_CHANNEL)
      {
         ++i;
         ++channel;
      }
      else if ((tx & 0xC0) || !pif_command_fits(pif, i, channel))
         break;
      else
      {
         run_joybus_command(pif, channel, &pif->ram[i]);
         i += 2 + tx + (pif->ram[i + 1] & 0x3F);
         ++channel;
      }
   }

   /* notify the INPUT plugin that we're at the end of PIF ram processing */
   input.controllerCommand(-1, NULL);
   input.readController(-1, NULL);
}
