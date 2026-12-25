/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - pi_controller.h                                         *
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

#ifndef M64P_PI_PI_CONTROLLER_H
#define M64P_PI_PI_CONTROLLER_H

#include <stddef.h>
#include <stdint.h>

#include "cart_rom.h"
#include "flashram.h"
#include "is_viewer.h"
#include "sram.h"
#include "../dd/dd_rom.h"
#include "../main/device_time.h"
#include "../r4300/interrupt.h"

#ifndef PI_REG
#define PI_REG(a) ((a & 0xffff) >> 2)
#endif

struct r4300_core;
struct ri_controller;

enum pi_registers
{
    PI_DRAM_ADDR_REG,
    PI_CART_ADDR_REG,
    PI_RD_LEN_REG,
    PI_WR_LEN_REG,
    PI_STATUS_REG,
    PI_BSD_DOM1_LAT_REG,
    PI_BSD_DOM1_PWD_REG,
    PI_BSD_DOM1_PGS_REG,
    PI_BSD_DOM1_RLS_REG,
    PI_BSD_DOM2_LAT_REG,
    PI_BSD_DOM2_PWD_REG,
    PI_BSD_DOM2_PGS_REG,
    PI_BSD_DOM2_RLS_REG,
    PI_REGS_COUNT
};

/* How long a CPU write to the PI bus (cartridge, IS-Viewer) keeps the PI
 * IO-busy, at either speed. A console takes 134 RCP cycles from the store to
 * IO-busy clearing (n64-systembench's "PI IO W"
 * row); n64-systemtest's hardware "Temp value decay" test agrees: the written
 * value is still on the bus after 10 iterations of a 3-instruction loop and
 * gone after 110. The console figure was measured with the domain 1 timing
 * every commercial header sets and is not yet derived from the registers. */
#define PI_IO_WRITE_CYCLES 134u

enum pi_status
{
   /* PI_STATUS - read */
   PI_STATUS_DMA_BUSY  = 0x01,
   PI_STATUS_IO_BUSY   = 0x02,
   PI_STATUS_ERROR     = 0x04,
   PI_STATUS_INTERRUPT = 0x08,

   /* PI_STATUS - write */
   PI_STATUS_RESET     = 0x01,
   PI_STATUS_CLR_INTR  = 0x02
};

/* What the cartridge keeps its save in, on domain 2 of the bus. */
enum save_chip
{
   /* Not known: the program's first access tells (use_flashram). */
   SAVE_CHIP_UNKNOWN,
   SAVE_CHIP_SRAM,
   SAVE_CHIP_FLASHRAM
};

struct pi_controller
{
    uint32_t regs[PI_REGS_COUNT];

    struct cart_rom cart_rom;
    struct flashram flashram;
    struct sram sram;
    struct dd_rom dd_rom;
    struct is_viewer is_viewer;

    enum save_chip save_chip;
    /* 1: the program used the chip as FlashRAM, -1: as SRAM, 0: not yet. */
    int use_flashram;

    /* Development switch (main/device_time.h): durations from the bus. */
    unsigned int device_time;

    /* A ROM load in progress with device time: where its next block reads and
     * lands, the bytes still to come (0: no load), whether that block is the
     * first, and the machine time the next piece lands. */
    struct
    {
        uint32_t cart, dram, left;
        int first;
        mclock_t due;
    } load;

    struct r4300_core* r4300;
    struct ri_controller *ri;
};

void init_pi(struct pi_controller* pi,
                uint8_t* rom, size_t rom_size,
                uint8_t* ddrom, size_t ddrom_size,
                void* flashram_user_data, void (*flashram_save)(void*), uint8_t* flashram_data,
                void* sram_user_data, void (*sram_save)(void*), uint8_t* sram_data,
                struct r4300_core* r4300,
                struct ri_controller *ri);

void poweron_pi(struct pi_controller* pi);

int read_pi_regs(void* opaque, uint32_t address, uint32_t* value);
int write_pi_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

int validate_pi_request(struct pi_controller* pi);

/* A CPU read of the PI bus waits for a pending CPU write: if one is in
 * flight, completes it and stores the value it put on the bus in *latch.
 * Returns 0, leaving *latch alone, when no CPU write is pending. */
int pi_finish_io_write(struct pi_controller* pi, uint32_t* latch);

/* Schedules the end of a CPU write to the PI bus. The caller has set IO-busy
 * and brought Count up to date. */
static inline void pi_schedule_io_write_end(void)
{
   schedule_event(PI_INT, mclock_from_rcp(PI_IO_WRITE_CYCLES));
}

/* Whether an access to domain 2 is for a FlashRAM chip. */
static inline int pi_has_flashram(const struct pi_controller* pi)
{
   return pi->save_chip == SAVE_CHIP_UNKNOWN ? pi->use_flashram == 1 : pi->save_chip == SAVE_CHIP_FLASHRAM;
}

void pi_end_of_dma_event(struct pi_controller* pi);

#endif
