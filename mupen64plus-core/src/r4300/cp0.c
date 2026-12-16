/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - cp0.c                                                   *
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

#include <stdint.h>
#include <string.h>

#include "cp0_private.h"
#include "cpu_time_model.h"
#include "exception.h"
#include "new_dynarec/new_dynarec.h"
#include "r4300.h"
#include "recomp.h"

#ifdef DBG
#include "debugger/dbg_debugger.h"
#include "debugger/dbg_types.h"
#endif

/* global variable */
#if NEW_DYNAREC < NEW_DYNAREC_ARM
/* ARM backend requires a different memory layout
 * and therefore manually allocate that variable */
uint32_t g_cp0_regs[CP0_REGS_COUNT];
#endif

uint32_t g_cp0_regs_hi[CP0_REGS_COUNT];

/* Nonexistent CP0 slots read the source latched by the last MTC0. */
uint64_t cp0_latch;

uint32_t cp0_upper_half_of(unsigned reg, uint32_t low)
{
   const uint32_t sign = (low & UINT32_C(0x80000000)) ? UINT32_C(0xFFFFFFFF) : 0;
   switch (reg)
   {
      case CP0_CONTEXT_REG:
      case CP0_BADVADDR_REG:
      case CP0_EPC_REG:
      case CP0_ERROREPC_REG:
         return sign;
      case CP0_ENTRYHI_REG:   /* region 63:62 and VPN2 39:32 */
         return sign & UINT32_C(0xC00000FF);
      case CP0_XCONTEXT_REG:  /* region bit 32; PTEBase is not known */
         return sign & 1;
   }
   return 0;
}

void cp0_derive_upper_halves(void)
{
   unsigned reg;
   for (reg = 0; reg < CP0_REGS_COUNT; reg++)
      g_cp0_regs_hi[reg] = cp0_upper_half_of(reg, g_cp0_regs[reg]);
}

static const unsigned char savestate_upper_regs[6] = {
   CP0_CONTEXT_REG, CP0_BADVADDR_REG, CP0_ENTRYHI_REG,
   CP0_EPC_REG, CP0_XCONTEXT_REG, CP0_ERROREPC_REG,
};

static void put_le32(unsigned char *p, uint32_t v)
{
   p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff;
}

static uint32_t get_le32(const unsigned char *p)
{
   return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void cp0_savestate_write(unsigned char *payload)
{
   unsigned i;
   for (i = 0; i < sizeof(savestate_upper_regs); i++)
      put_le32(payload + 4 * i, g_cp0_regs_hi[savestate_upper_regs[i]]);
   put_le32(payload + 24, (uint32_t)cp0_latch);
   put_le32(payload + 28, (uint32_t)(cp0_latch >> 32));
}

void cp0_savestate_load(const unsigned char *payload)
{
   unsigned i;
   if (!payload)
   {
      cp0_derive_upper_halves();
      return;
   }
   memset(g_cp0_regs_hi, 0, sizeof(g_cp0_regs_hi));
   for (i = 0; i < sizeof(savestate_upper_regs); i++)
      g_cp0_regs_hi[savestate_upper_regs[i]] = get_le32(payload + 4 * i);
   /* EntryHi bits 61:40 do not exist (MTC0's write mask). */
   g_cp0_regs_hi[CP0_ENTRYHI_REG] &= UINT32_C(0xC00000FF);
   cp0_latch = (uint64_t)get_le32(payload + 24) | ((uint64_t)get_le32(payload + 28) << 32);
}

void cp0_set_fault_address(uint64_t vaddr)
{
   const uint64_t xcontext = cp0_reg64(g_cp0_regs, g_cp0_regs_hi, CP0_XCONTEXT_REG);
   const uint64_t entryhi = cp0_reg64(g_cp0_regs, g_cp0_regs_hi, CP0_ENTRYHI_REG);
   /* XContext: BadVPN2 (vaddr 39:13) in bits 30:4, region (vaddr 63:62) in 32:31. */
   const uint64_t new_xcontext = (xcontext & ~UINT64_C(0x1FFFFFFFF))
      | (((vaddr >> 13) & UINT64_C(0x7FFFFFF)) << 4) | ((vaddr >> 62) << 31);
   const uint64_t new_entryhi = (entryhi & UINT64_C(0xFF))
      | (vaddr & UINT64_C(0xC00000FFFFFFE000));

   g_cp0_regs[CP0_BADVADDR_REG] = (uint32_t)vaddr;
   g_cp0_regs_hi[CP0_BADVADDR_REG] = (uint32_t)(vaddr >> 32);
   /* Context: BadVPN2 (vaddr 31:13) in bits 22:4 under PTEBase. */
   g_cp0_regs[CP0_CONTEXT_REG] = (g_cp0_regs[CP0_CONTEXT_REG] & UINT32_C(0xFF800000))
      | ((uint32_t)(vaddr >> 9) & UINT32_C(0x007FFFF0));
   g_cp0_regs[CP0_XCONTEXT_REG] = (uint32_t)new_xcontext;
   g_cp0_regs_hi[CP0_XCONTEXT_REG] = (uint32_t)(new_xcontext >> 32);
   g_cp0_regs[CP0_ENTRYHI_REG] = (uint32_t)new_entryhi;
   g_cp0_regs_hi[CP0_ENTRYHI_REG] = (uint32_t)(new_entryhi >> 32);
}

void init_cp0(unsigned int _count_per_op)
{
#if 0
   count_per_op = _count_per_op;
#endif
}

void poweron_cp0(void)
{
   memset(g_cp0_regs, 0, CP0_REGS_COUNT * sizeof(g_cp0_regs[0]));
   /* The value MFC0 of an unimplemented register returns (the last MTC0). */
   cp0_latch = 0;
   g_cp0_regs[CP0_RANDOM_REG] = UINT32_C(31);
   g_cp0_regs[CP0_STATUS_REG]= UINT32_C(0x34000000);
   set_fpr_pointers(g_cp0_regs[CP0_STATUS_REG]);
   g_cp0_regs[CP0_CONFIG_REG]= UINT32_C(0x6e463);
   /* VR4300 implementation 0x0B, revision 2.2, as most consoles report. */
   g_cp0_regs[CP0_PREVID_REG] = UINT32_C(0xb22);
   g_cp0_regs[CP0_COUNT_REG] = UINT32_C(0x5000);
   g_cp0_regs[CP0_CAUSE_REG] = UINT32_C(0x5C);
   g_cp0_regs[CP0_CONTEXT_REG] = UINT32_C(0x7FFFF0);
   g_cp0_regs[CP0_EPC_REG] = UINT32_C(0xFFFFFFFF);
   g_cp0_regs[CP0_BADVADDR_REG] = UINT32_C(0xFFFFFFFF);
   g_cp0_regs[CP0_ERROREPC_REG] = UINT32_C(0xFFFFFFFF);
   cp0_derive_upper_halves();

   /* Count is set: the clock starts from it, then the queue. */
   master_clock_poweron();
   init_interrupt();

   poweron_tlb();
}

/* global functions */
uint32_t* r4300_cp0_regs(void)
{
    return g_cp0_regs;
}

int check_cop1_unusable(void)
{
   if (!(g_cp0_regs[CP0_STATUS_REG] & CP0_STATUS_CU1))
   {
      set_exception_cause(CP0_CAUSE_EXCCODE_CPU | CP0_CAUSE_CE1);
      exception_general();
      return 1;
   }
   return 0;
}

void cp0_update_count(void)
{
   /* Under the cost model Count gets the cycles charged since it was last
    * brought up to date, not a multiple of the distance PC has moved. */
   if (cpu_time_driving)
   {
      cpu_time_fold();
      last_addr = PC->addr;
      return;
   }
#ifdef NEW_DYNAREC
   if (r4300emu != CORE_DYNAREC)
   {
#endif
      g_cp0_regs[CP0_COUNT_REG] += ((PC->addr - last_addr) >> 2) * count_per_op;
      last_addr = PC->addr;
#ifdef NEW_DYNAREC
   }
#endif
}
