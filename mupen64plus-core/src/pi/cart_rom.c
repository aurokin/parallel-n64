/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - cart_rom.c                                              *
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

#include "cart_rom.h"
#include "pi_controller.h"
#include "../r4300/cp0.h"
#include "../r4300/interrupt.h"

void init_cart_rom(struct cart_rom* cart_rom,
                      uint8_t* rom, size_t rom_size)
{
    cart_rom->rom      = rom;
    cart_rom->rom_size = rom_size;
}

void poweron_cart_rom(struct cart_rom* cart_rom)
{
    cart_rom->last_write  = 0;
}


/* Cartridge bus writes (n64-systemtest cart-writing tests, checked on
 * hardware): a write puts its word on the PI bus and keeps the PI IO-busy
 * for a short while. Further writes while it is busy are dropped, so the
 * first write's value stays on the bus. The next read from the cartridge
 * waits for the write to finish and returns that bus value instead of ROM
 * data; reads after it see the ROM again. */
int read_cart_rom(void* opaque, uint32_t address, uint32_t* value)
{
    struct pi_controller* pi    = (struct pi_controller*)opaque;
    uint32_t addr               = ROM_ADDR(address);

    if (!pi_finish_io_write(pi, value))
    {
        /* The last ROM region may be only partly filled: a word past the
         * end of the ROM reads 0, as unmapped cartridge space does. */
        if ((size_t)addr + 4 <= pi->cart_rom.rom_size)
            *value = *(uint32_t*)(pi->cart_rom.rom + addr);
        else
            *value = 0;
    }

    return 0;
}

/* Reads from cartridge space past the end of the ROM, which have always
 * returned 0 here, still complete a pending write. */
int read_cart_unmapped(void* opaque, uint32_t address, uint32_t* value)
{
    struct pi_controller* pi = (struct pi_controller*)opaque;
    (void)address;

    if (!pi_finish_io_write(pi, value))
        *value = 0;

    return 0;
}

/* Any width of CPU store reaches here as its 32-bit bus lane: bytes and
 * halfwords zero-extended in place, doublewords as two words, of which the
 * second is dropped as the first is still pending. */
int write_cart_rom(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct pi_controller* pi = (struct pi_controller*)opaque;
    (void)address;

    if (!validate_pi_request(pi))
        return 0;

    pi->cart_rom.last_write  = value & mask;
    pi->regs[PI_STATUS_REG] |= PI_STATUS_IO_BUSY;
    cp0_update_count();
    add_interrupt_event(PI_INT, 0x1000);
    return 0;
}
