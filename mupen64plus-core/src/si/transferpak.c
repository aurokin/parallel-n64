/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - transferpak.c                                           *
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

#include "transferpak.h"

#include "api/m64p_types.h"
#include "api/callbacks.h"

#include <string.h>

enum { STATUS_CART_ENABLED = 0x01, STATUS_RESET_SHIFT = 2, STATUS_PAK_ENABLED = 0x80 };

/* The pak shows the cartridge's 64 KiB through a 16 KiB window. */
static uint16_t gb_cart_address(const struct transferpak* tpk, uint16_t address)
{
    return (address & 0x3fff) | (tpk->bank * 0x4000);
}

void poweron_transferpak(struct transferpak* tpk)
{
    tpk->enabled      = 0;
    tpk->bank         = 0;
    tpk->cart_enabled = 0;
    tpk->reset_state  = 3;
    poweron_gb_cart(&tpk->gb_cart);
}

static uint8_t read_status(struct transferpak* tpk)
{
    uint8_t status;

    if (!tpk->enabled)
        return 0;
    status = STATUS_PAK_ENABLED | tpk->reset_state << STATUS_RESET_SHIFT
        | (tpk->cart_enabled ? STATUS_CART_ENABLED : 0);

    /* Each read sees the reset signal one step further: down to 2 while the
     * cartridge is on, on to 0 once it is off. */
    if (tpk->cart_enabled ? tpk->reset_state == 3 : tpk->reset_state == 2 || tpk->reset_state == 1)
        --tpk->reset_state;
    return status;
}

void transferpak_read_command(struct transferpak* tpk, uint16_t address, uint8_t* data, size_t size)
{
    switch (address >> 12)
    {
    case 0x8:
        memset(data, tpk->enabled ? 0x84 : 0x00, size);
        break;
    case 0xb:
        memset(data, read_status(tpk), size);
        break;
    case 0xc: case 0xd: case 0xe: case 0xf:
        if (tpk->enabled && tpk->cart_enabled && tpk->gb_cart.rom)
        {
            read_gb_cart(&tpk->gb_cart, gb_cart_address(tpk, address), data, size);
            break;
        }
        /* fall through */
    default:
        memset(data, 0, size);
    }
}

void transferpak_write_command(struct transferpak* tpk, uint16_t address, const uint8_t* data, size_t size)
{
    const uint8_t value = data[size - 1];

    switch (address >> 12)
    {
    case 0x8:
        if (value == 0xfe)
            tpk->enabled = 0;
        else if (value == 0x84 && !tpk->enabled)
        {
            tpk->enabled      = 1;
            tpk->bank         = 3;
            tpk->cart_enabled = 0;
            tpk->reset_state  = 0;
        }
        break;
    case 0xa:
        if (tpk->enabled)
            tpk->bank = value > 3 ? 0 : value;
        break;
    case 0xb:
        if (tpk->enabled)
        {
            /* Bit 0 switches the cartridge, which starts from reset. */
            if ((value & 1) && !tpk->cart_enabled)
            {
                tpk->reset_state = 3;
                poweron_gb_cart(&tpk->gb_cart);
            }
            tpk->cart_enabled = value & 1;
        }
        break;
    case 0xc: case 0xd: case 0xe: case 0xf:
        if (tpk->enabled && tpk->cart_enabled && tpk->gb_cart.rom)
            write_gb_cart(&tpk->gb_cart, gb_cart_address(tpk, address), data, size);
        break;
    default:
        DebugMessage(M64MSG_WARNING, "Transfer Pak: unknown write %04x <- %02x", address, value);
    }
}
