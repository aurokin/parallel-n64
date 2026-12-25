/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - ri_controller.h                                         *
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

#ifndef M64P_RI_RI_CONTROLLER_H
#define M64P_RI_RI_CONTROLLER_H

#include <stdint.h>

#include "rdram.h"
#include "rdram_bus.h"

#ifndef RI_REG
#define RI_REG(a) ((a & 0xffff) >> 2)
#endif

enum ri_registers
{
    RI_MODE_REG,
    RI_CONFIG_REG,
    RI_CURRENT_LOAD_REG,
    RI_SELECT_REG,
    RI_REFRESH_REG,
    RI_LATENCY_REG,
    RI_ERROR_REG,
    RI_WERROR_REG,
    RI_REGS_COUNT
};

/* What IPL3 does to the RDRAM at a cold boot, which this core leaves out: it
 * powers on with the modules set up and RI_SELECT set, as after a reset, and
 * IPL3 reads that register to decide. The work is real time on a console, the
 * more so as it runs uncached from DMEM: three waits, then for each module
 * the search for its output current, four times over, and the same search
 * without an answer where the modules end. N64 speed charges it when that read
 * comes; Count started at zero a few instructions before.
 *
 * PClock, for the boot code of the 6102 with the CPU model's own costs; the
 * derivation and its range are in docs/CPU_TIMING_INSTRUMENT.md. */
#define RI_SETUP_PCLOCK        UINT64_C(4490000)
#define RI_SETUP_MODULE_PCLOCK UINT64_C(1830000)
#define RI_SETUP_MODULE_SIZE   UINT32_C(0x200000)

struct ri_controller
{
    uint32_t regs[RI_REGS_COUNT];

    /* Powered on, and RI_SELECT not read yet. Not in savestates: IPL3 reads it
     * in its sixth instruction. */
    int cold;

    struct rdram rdram;
    struct rdram_bus bus;
    /* What DMAs copied in this field, since when, and whether one was refused
     * (ri/dma_work.h). */
    uint32_t dma_work;
    mclock_t dma_since;
    int dma_refused;
};

void init_ri(struct ri_controller* ri,
      uint32_t* dram,
      size_t dram_size);

void poweron_ri(struct ri_controller* ri);

int read_ri_regs(void* opaque, uint32_t address, uint32_t* value);
int write_ri_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

#endif
