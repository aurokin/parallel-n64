/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - cp0.h                                                   *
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

#ifndef M64P_R4300_CP0_H
#define M64P_R4300_CP0_H

#include <stdint.h>

enum
{
    CP0_STATUS_IE   = 0x00000001,
    CP0_STATUS_EXL  = 0x00000002,
    CP0_STATUS_ERL  = 0x00000004,
    /* Execution modes */
    CP0_STATUS_MODE_K    = 0   << 3,
    CP0_STATUS_MODE_S    = 1   << 3,
    CP0_STATUS_MODE_U    = 2   << 3,
    CP0_STATUS_MODE_MASK = 0x3 << 3,

    CP0_STATUS_UX   = 0x00000020,
    CP0_STATUS_SX   = 0x00000040,
    CP0_STATUS_KX   = 0x00000080,
    CP0_STATUS_IM0  = 0x00000100,
    CP0_STATUS_IM1  = 0x00000200,
    CP0_STATUS_IM2  = 0x00000400,
    CP0_STATUS_IM3  = 0x00000800,
    CP0_STATUS_IM4  = 0x00001000,
    CP0_STATUS_IM5  = 0x00002000,
    CP0_STATUS_IM6  = 0x00004000,
    CP0_STATUS_IM7  = 0x00008000,
    /* bit 16 and 17 are left for compatibility */
    CP0_STATUS_CH   = 0x00040000,
    /* bit 19 is zero */
    CP0_STATUS_SR   = 0x00100000,
    CP0_STATUS_TS   = 0x00200000,
    CP0_STATUS_BEV  = 0x00400000,
    CP0_STATUS_RSVD = 0x00800000,
    CP0_STATUS_ITS  = 0x01000000,
    CP0_STATUS_RE   = 0x02000000,
    CP0_STATUS_FR   = 0x04000000,
    CP0_STATUS_RP   = 0x08000000,
    CP0_STATUS_CU0  = 0x10000000,
    CP0_STATUS_CU1  = 0x20000000,
    CP0_STATUS_CU2  = 0x40000000,
    CP0_STATUS_CU3  = 0x80000000,
};

enum
{
    /* Execution Codes */
    CP0_CAUSE_EXCCODE_INT   = 0    << 2,
    CP0_CAUSE_EXCCODE_MOD   = 1    << 2,
    CP0_CAUSE_EXCCODE_TLBL  = 2    << 2,
    CP0_CAUSE_EXCCODE_TLBS  = 3    << 2,
    CP0_CAUSE_EXCCODE_ADEL  = 4    << 2,
    CP0_CAUSE_EXCCODE_ADES  = 5    << 2,
    CP0_CAUSE_EXCCODE_IBE   = 6    << 2,
    CP0_CAUSE_EXCCODE_DBE   = 7    << 2,
    CP0_CAUSE_EXCCODE_SYS   = 8    << 2,
    CP0_CAUSE_EXCCODE_BP    = 9    << 2,
    CP0_CAUSE_EXCCODE_RI    = 10   << 2,
    CP0_CAUSE_EXCCODE_CPU   = 11   << 2,
    CP0_CAUSE_EXCCODE_OV    = 12   << 2,
    CP0_CAUSE_EXCCODE_TR    = 13   << 2,
    /* 14 is reserved */
    CP0_CAUSE_EXCCODE_FPE   = 15   << 2,
    /* 16-22 are reserved */
    CP0_CAUSE_EXCCODE_WATCH = 23   << 2,
    /* 24-31 are reserved */
    CP0_CAUSE_EXCCODE_MASK  = 0x1f << 2,

    /* Interrupt Pending */
    CP0_CAUSE_IP0  = 0x00000100,
    CP0_CAUSE_IP1  = 0x00000200,
    CP0_CAUSE_IP2  = 0x00000400,
    CP0_CAUSE_IP3  = 0x00000800,
    CP0_CAUSE_IP4  = 0x00001000,
    CP0_CAUSE_IP5  = 0x00002000,
    CP0_CAUSE_IP6  = 0x00004000,
    CP0_CAUSE_IP7  = 0x00008000,
    CP0_CAUSE_IP_MASK = 0x0000ff00,

    /* Not a bit the program can see: a watch exception waits for EXL and ERL
     * to be cleared. It is kept here so that a savestate holds it. */
    CP0_CAUSE_WATCH_WAITS = 0x00400000,

    CP0_CAUSE_CE1 = 0x10000000,
    CP0_CAUSE_CE_MASK = 0x30000000,
    CP0_CAUSE_BD  = 0x80000000,
};

/* WatchLo: which accesses to the doubleword it names raise an exception. */
enum
{
    CP0_WATCHLO_W = 0x1,
    CP0_WATCHLO_R = 0x2,
};

enum r4300_cp0_registers
{
    CP0_INDEX_REG,
    CP0_RANDOM_REG,
    CP0_ENTRYLO0_REG,
    CP0_ENTRYLO1_REG,
    CP0_CONTEXT_REG,
    CP0_PAGEMASK_REG,
    CP0_WIRED_REG,
    /* 7 is unused */
    CP0_BADVADDR_REG = 8,
    CP0_COUNT_REG,
    CP0_ENTRYHI_REG,
    CP0_COMPARE_REG,
    CP0_STATUS_REG,
    CP0_CAUSE_REG,
    CP0_EPC_REG,
    CP0_PREVID_REG,
    CP0_CONFIG_REG,
    CP0_LLADDR_REG,
    CP0_WATCHLO_REG,
    CP0_WATCHHI_REG,
    CP0_XCONTEXT_REG,
    /* 21 - 25 are unused */
    CP0_PARITYERR_REG = 26,
    CP0_CACHEERR_REG,
    CP0_TAGLO_REG = 28,
    CP0_TAGHI_REG,
    CP0_ERROREPC_REG,
    /* 31 is unused */
    CP0_REGS_COUNT = 32
};

/* Bits 63:32 of the 64-bit COP0 registers: Context, BadVAddr, EntryHi, EPC,
 * XContext and ErrorEPC (ares cpu/interpreter-scc.cpp; n64-systemtest cop0
 * "Context (sign extension)", "ExceptPC (no masking)"). g_cp0_regs holds bits
 * 31:0 of every register and is what savestates store; the other entries of
 * this array stay 0. MTC0 and DMTC0 both write all 64 bits of rt. */
extern uint32_t g_cp0_regs_hi[CP0_REGS_COUNT];

static inline uint64_t cp0_reg64(const uint32_t* regs, const uint32_t* regs_hi, unsigned reg)
{
    return ((uint64_t)regs_hi[reg] << 32) | regs[reg];
}

/* The upper half a 32-bit program leaves in `reg` when its low half is `low`
 * (every value it writes is a sign-extended register, every address it faults
 * on a sign-extended address). Used where only the low half is known: power-on,
 * savestate load, TLBR and writers that set only the low half. */
uint32_t cp0_upper_half_of(unsigned reg, uint32_t low);
void cp0_derive_upper_halves(void);

/* The payload of a savestate's "PRCP" chunk (docs/SAVESTATE_FORMAT.md): the
 * COP0 state the M64+SAVE body has no room for. Little-endian: bits 63:32 of
 * Context, BadVAddr, EntryHi, EPC, XContext and ErrorEPC, then the 64-bit
 * latch (bits 31:0, then 63:32). */
#define CP0_SAVESTATE_PAYLOAD 32u
void cp0_savestate_write(unsigned char *payload);
/* Restores that state after the body's COP0 registers are loaded. Without
 * the chunk (payload NULL: a state saved before it existed) the upper halves
 * are derived from the low halves and the latch is kept, as such states have
 * always loaded. */
void cp0_savestate_load(const unsigned char *payload);

/* Records a faulting virtual address as an address error or TLB exception
 * does: BadVAddr, the BadVPN2 fields of Context and XContext (and XContext's
 * region), EntryHi's VPN2 and region; EntryHi's ASID is kept (ares
 * cpu/memory.cpp addressException; n64-systemtest tlb/exceptions.rs checks
 * EntryHi keeps the previous ASID). */
void cp0_set_fault_address(uint64_t vaddr);

/* Whether the mode Status selects uses 64-bit addresses: KX in kernel mode
 * (KSU 0, or EXL or ERL set), SX in supervisor mode, UX in user mode (KSU 2;
 * the reserved KSU 3 behaves as user mode, as in ares cpu/context.cpp). */
static inline int cp0_addressing_is_64bit(uint32_t status)
{
    if ((status & (CP0_STATUS_EXL | CP0_STATUS_ERL)) || (status & CP0_STATUS_MODE_MASK) == CP0_STATUS_MODE_K)
        return (status & CP0_STATUS_KX) != 0;
    if ((status & CP0_STATUS_MODE_MASK) == CP0_STATUS_MODE_S)
        return (status & CP0_STATUS_SX) != 0;
    return (status & CP0_STATUS_UX) != 0;
}

void init_cp0(unsigned int _count_per_op);

void poweron_cp0(void);

uint32_t* r4300_cp0_regs(void);

void cp0_update_count(void);

/* COP0 Random. It goes down by one with each instruction executed, from 31 to
 * Wired and back to 31, and a write to Wired restarts it at 31 (VR4300 User's
 * Manual 5.4.2, 5.4.4). From a Wired of 32 or more the 6-bit register passes 0
 * and 63 on the way (n64-systemtest tlb "Wired OOB/Random"). The restart shows
 * two instructions after the MTC0; the instruction in between still sees the
 * old countdown (n64-systemtest cop0 "Random (decrement)", "Random (read
 * early)").
 *
 * The flat charge counts instructions as time that has passed at count_per_op
 * a piece (half that with count_shift), by the master clock, so a guest write
 * to Count does not disturb Random. That takes the time an idle loop was
 * skipped for instructions, and it is what the loop would have run. The CPU
 * cost model counts them itself.
 *
 * Count must be up to date (cp0_update_count) for all of these. */

/* The countdown's value `steps` instructions after 31. */
static inline uint32_t cp0_random_after(uint32_t wired, uint64_t steps)
{
    wired &= 63;
    return (31 - (uint32_t)(steps % (wired < 32 ? 32 - wired : 96 - wired))) & 63;
}

/* Random as MFC0 reads it. */
uint32_t cp0_random(void);

/* The entry TLBWR replaces: Random, or 31 where that names no entry. */
uint32_t cp0_random_index(void);

/* Puts Random at 31, now for power-on, or as a write to Wired does. The latter
 * comes before the new Wired is stored. */
void cp0_random_poweron(void);
void cp0_random_wired_write(void);

/* Random's word in a savestate. Bits 5:0 are its value; the rest places the
 * next step, and bit 30 is count_rest (docs/SAVESTATE_FORMAT.md). Older states
 * hold the last value read, and go on from there. The load needs the clock,
 * Wired and the cost model in place. */
uint32_t cp0_random_save(void);
void cp0_random_load(uint32_t word);

#endif /* M64P_R4300_CP0_H */

