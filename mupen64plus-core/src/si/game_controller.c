/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - game_controller.c                                       *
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

#include "game_controller.h"
#include "pif.h"
#include "si_controller.h"

#include "api/m64p_types.h"
#include "api/callbacks.h"

#include "../../libretro/libretro_memory.h"

#include <stdint.h>
#include <string.h>

enum { PAK_CHUNK_SIZE = 0x20 };

static uint8_t pak_data_crc(uint8_t *data)
{
   int i;
   uint8_t crc = 0;

   for (i = 0; i <= PAK_CHUNK_SIZE; i++)
   {
      int mask;
      for (mask = 0x80; mask >= 1; mask >>= 1)
      {
         int xor_tap = (crc & 0x80) ? 0x85 : 0x00;
         crc <<= 1;
         if (i != PAK_CHUNK_SIZE && (data[i] & mask)) crc |= 1;
         crc ^= xor_tap;
      }
   }
   return crc;
}

/* The CRC the pak commands send in the low five bits of their address. */
static uint8_t pak_address_crc(uint16_t address)
{
   int bit;
   uint8_t crc = 0;

   for (bit = 15; bit >= 0; --bit)
   {
      const int xor_tap = (crc & 0x10) ? 0x15 : 0x00;
      crc = (uint8_t)((crc << 1) & 0x1f);
      if (bit >= 5 && (address >> bit & 1)) crc |= 1;
      crc ^= xor_tap;
   }
   return crc;
}

/* The device in the port and the pak in its slot. A pak that was not there
 * at the last command is a new one, even if the slot was never seen empty. */
static int look_at_port(struct game_controller* cont, enum pak_type* pak)
{
   const int connected = game_controller_is_connected(cont, pak);

   cont->slot = *pak;
   if (connected != CONT_JOYPAD)
      *pak = PAK_NONE;
   if (*pak != cont->pak)
   {
      rumblepak_off(&cont->rumblepak);
      cont->new_pak = *pak != PAK_NONE && cont->pak_known;
      cont->pulled  = *pak == PAK_NONE;
      cont->pak     = *pak;
   }
   /* Without its power the controller forgets; a mouse has no slot. */
   if (connected != CONT_JOYPAD)
      cont->pulled = 0;
   cont->pak_known = 1;
   return connected;
}

void game_controller_look(struct game_controller* cont)
{
   enum pak_type pak = PAK_NONE;

   look_at_port(cont, &pak);
}

static void controller_status_command(struct game_controller* cont, int connected, enum pak_type pak, uint8_t* cmd)
{
   /* Bit 0: a pak is in the slot. Bit 1: one was pulled since the reset, by the
    * Nintendo 64 Programming Manual; a new pak shows both bits once. n64brew
    * has 2 for every empty slot. No console was measured. */
   enum { NEVER_A_PAK = 0, PAK_IN = 1, PAK_PULLED = 2, PAK_IS_NEW = 3 };

   cmd[3] = connected == CONT_MOUSE ? 0x02 : 0x05;
   cmd[4] = 0x00;
   if (pak == PAK_NONE)
      cmd[5] = cont->pulled ? PAK_PULLED : NEVER_A_PAK;
   else
      cmd[5] = cont->new_pak ? PAK_IS_NEW : PAK_IN;
   /* The game knows now. */
   cont->new_pak = 0;
}

/* The controller reaches its slot for a pak the game has been told of, at an
 * address that arrived intact. Otherwise it answers as for an empty slot. */
static enum pak_type reachable_pak(const struct game_controller* cont, enum pak_type pak, const uint8_t* cmd)
{
   const uint16_t address = (uint16_t)(cmd[3] << 8 | cmd[4]);

   return cont->new_pak || pak_address_crc(address) != (address & 0x1f) ? PAK_NONE : pak;
}

static void controller_read_pak_command(struct game_controller* cont, enum pak_type pak, uint8_t* cmd)
{
    const uint16_t address = (cmd[3] << 8) | (cmd[4] & 0xe0);
    uint8_t* data = &cmd[5];
    uint8_t* crc  = &cmd[5 + PAK_CHUNK_SIZE];

    pak = reachable_pak(cont, pak, cmd);
    switch (pak)
    {
       case PAK_NONE:
          memset(data, 0, PAK_CHUNK_SIZE);
          break;
       case PAK_MEM:
          mempak_read_command(&cont->mempak, address, data, PAK_CHUNK_SIZE);
          break;
       case PAK_RUMBLE:
          rumblepak_read_command(&cont->rumblepak, address, data, PAK_CHUNK_SIZE);
          break;
       case PAK_TRANSFER:
          transferpak_read_command(&cont->transferpak, address, data, PAK_CHUNK_SIZE);
          break;
    }

    *crc = (pak == PAK_NONE) ? ~pak_data_crc(data) : pak_data_crc(data);
}

static void controller_write_pak_command(struct game_controller* cont, enum pak_type pak, uint8_t* cmd)
{
    const uint16_t address = (cmd[3] << 8) | (cmd[4] & 0xe0);
    uint8_t* data = &cmd[5];
    uint8_t* crc  = &cmd[5 + PAK_CHUNK_SIZE];

    pak = reachable_pak(cont, pak, cmd);
    switch (pak)
    {
       case PAK_NONE:
          /* do nothing */
          break;
       case PAK_MEM:
          mempak_write_command(&cont->mempak, address, data, PAK_CHUNK_SIZE);
          break;
       case PAK_RUMBLE:
          rumblepak_write_command(&cont->rumblepak, address, data, PAK_CHUNK_SIZE);
          break;
       case PAK_TRANSFER:
          transferpak_write_command(&cont->transferpak, address, data, PAK_CHUNK_SIZE);
          break;
    }

    *crc = (pak == PAK_NONE) ? ~pak_data_crc(data) : pak_data_crc(data);
}

void init_game_controller(struct game_controller *cont,
      void *cont_user_data,
      int (*cont_is_connected)(void*,enum pak_type*),
      uint32_t (*cont_get_input)(void*),
      void* mpk_user_data,
      void (*mpk_save)(void*),
      uint8_t* mpk_data,
      void* rpk_user_data,
      void (*rpk_rumble)(void*,enum rumble_action))
{
   /* connect external game controllers */
   cont->user_data    = cont_user_data;
   cont->is_connected = cont_is_connected;
   cont->get_input    = cont_get_input;

   init_mempak(&cont->mempak, mpk_user_data, mpk_save, mpk_data);
   init_rumblepak(&cont->rumblepak, rpk_user_data, rpk_rumble);
}

int game_controller_is_connected(struct game_controller* cont, enum pak_type* pak)
{
    return cont->is_connected(cont->user_data, pak);
}

uint32_t game_controller_get_input(struct game_controller* cont)
{
    return cont->get_input(cont->user_data);
}


void poweron_game_controller(struct game_controller* cont)
{
   cont->pak_known = 0;
   cont->new_pak   = 0;
   cont->pulled    = 0;
   cont->pak       = PAK_NONE;
   cont->slot      = PAK_NONE;
   rumblepak_off(&cont->rumblepak);
   poweron_transferpak(&cont->transferpak);
}

void process_controller_command(struct game_controller* cont, uint8_t* cmd)
{
   enum pak_type pak = PAK_NONE;
   const int connected = look_at_port(cont, &pak);

   if (!connected)
   {
      cmd[1] |= PIF_NO_DEVICE;
      return;
   }

   switch (cmd[2])
   {
      case PIF_CMD_STATUS:
      case PIF_CMD_RESET:
         controller_status_command(cont, connected, pak, cmd);
         return;
      case PIF_CMD_CONTROLLER_READ:
      {
         const uint32_t buttons = game_controller_get_input(cont);
         memcpy(&cmd[3], &buttons, sizeof(buttons));
         return;
      }
      case PIF_CMD_PAK_READ:
         if (connected != CONT_JOYPAD)
            break;
         controller_read_pak_command(cont, pak, cmd);
         return;
      case PIF_CMD_PAK_WRITE:
         if (connected != CONT_JOYPAD)
            break;
         controller_write_pak_command(cont, pak, cmd);
         return;
   }
   cmd[1] |= PIF_NO_REPLY;
}
