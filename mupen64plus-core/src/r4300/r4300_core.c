/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - r4300_core.c                                            *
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

#include <string.h>

#include "r4300_core.h"

#include "bjit/bjit.h"
#include "cached_interp.h"
#include "cp0_private.h"
#include "cp1_private.h"
#include "cpu_time_model.h"
#include "mi_controller.h"
#include "new_dynarec/new_dynarec.h"
#include "r4300.h"
#include "recomp.h"

void init_r4300(struct r4300_core* r4300, unsigned int emumode, unsigned int count_per_op, int special_rom)
{
    /* The block JIT runs on the pure interpreter's state model, so every
     * site that tests r4300emu treats it as the interpreter. */
    r4300_block_jit = emumode == R4300_EMUMODE_BLOCK_JIT;
    r4300emu = r4300_block_jit ? CORE_PURE_INTERPRETER : emumode;

    init_cp0(count_per_op);

#if 0
    r4300->recomp.no_compiled_jump = no_compiled_jump;
#endif
    r4300->special_rom = special_rom;
}

void poweron_r4300(struct r4300_core* r4300)
{
   unsigned int i;


   /* A fresh process starts with every register zero (the PIF boot then sets
    * the few IPL3 reads); a hard reset must not keep the previous program's. */
   memset(reg, 0, sizeof(reg));
   hi=0;
   lo=0;
   llbit=0;
   cop2_latch=0;

   r4300->delay_slot = 0;

   r4300->recomp.fast_memory = 1;
   r4300->recomp.delay_slot_compiled = 0;

   /* set COP0 registers */
   poweron_cp0();

   /* setup CP1 registers */
   poweron_cp1();

   poweron_mi(&r4300->mi);
   mi_repeat_mode_changed(r4300);

   /* The cost model: its caches start invalid, and it drives Count from
    * here on if the switch is on and this engine charges it. */
   cpu_time_poweron();
}

int64_t* r4300_regs(void)
{
    return reg;
}

int64_t* r4300_mult_hi(void)
{
    return &hi;
}

int64_t* r4300_mult_lo(void)
{
    return &lo;
}

unsigned int* r4300_llbit(void)
{
    return &llbit;
}

uint32_t* r4300_pc(void)
{
#ifdef NEW_DYNAREC
   if (r4300emu == CORE_DYNAREC)
      return (uint32_t*)&pcaddr;
#endif
   return &PC->addr;
}

uint32_t* r4300_last_addr(void)
{
    return &last_addr;
}

unsigned int* r4300_next_interrupt(void)
{
    return &next_interrupt;
}

unsigned int get_r4300_emumode(void)
{
    return r4300emu;
}

void invalidate_r4300_cached_code(uint32_t address, size_t size)
{
   if (r4300_block_jit)
      bjit_invalidate(address, size);
   if (r4300emu == CORE_PURE_INTERPRETER)
      return;

#ifdef NEW_DYNAREC
   if (r4300emu == CORE_DYNAREC)
      invalidate_cached_code_new_dynarec(address, size);
   else
#endif
      invalidate_cached_code_hacktarux(address, size);
}

void r4300_frontend_wrote_rdram(void)
{
   invalidate_r4300_cached_code(0, 0);
}

/* XXX: not really a good interface but it gets the job done... */
void savestates_load_set_pc(uint32_t pc)
{
#ifdef NEW_DYNAREC
    if (r4300emu == CORE_DYNAREC)
    {
        pcaddr = pc;
        pending_exception = 1;
        invalidate_all_pages();
    }
    else
#endif
    {
        /* Drop decoded code first, then jump: jump_to rebuilds the page that
         * holds PC and leaves it valid, in the saving run and in a fresh load
         * alike. Jumping first kept the saving run in its old block, and the
         * invalidation then left the running page marked invalid, so the store
         * checks (which skip invalid pages) missed stores into it there but
         * not in a run without the save (ADR-0019). */
        invalidate_r4300_cached_code(0,0);
        generic_jump_to(pc);
    }
}
