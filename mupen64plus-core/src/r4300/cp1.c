/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - cp1.c                                                   *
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

#include "cp0.h"
#include "cp1_private.h"

#include "new_dynarec/new_dynarec.h"

#if NEW_DYNAREC < NEW_DYNAREC_ARM
float *reg_cop1_simple[32];
double *reg_cop1_double[32];
uint32_t FCR0, FCR31;
#else
/* ARM backend requires a different memory layout
 * and therefore manually allocates these variables */
extern float *reg_cop1_simple[32];
extern double *reg_cop1_double[32];
extern uint32_t FCR0, FCR31;
#endif

int64_t reg_cop1_fgr_64[32];
float *reg_cop1_fs_simple[32];
int64_t *reg_cop1_fgr[32];

/* This is the x86 version of the rounding mode contained in FCR31.
 * It should not really be here. Its size should also really be uint16_t,
 * because FLDCW (Floating-point LoaD Control Word) loads 16-bit control
 * words. However, x86/gcop1.c and x86-64/gcop1.c update this variable
 * using 32-bit stores. */
uint32_t rounding_mode = UINT32_C(0x33F);

#define FPU_MXCSR_IE 0x01u
#define FPU_MXCSR_DE 0x02u
#define FPU_MXCSR_ZE 0x04u
#define FPU_MXCSR_OE 0x08u
#define FPU_MXCSR_UE 0x10u
#define FPU_MXCSR_PE 0x20u
/* MXCSR flags that always send an inline operation to the shared
 * implementation, whatever FCR31 enables. */
#define FPU_ALWAYS_SLOW (FPU_MXCSR_IE | FPU_MXCSR_DE | FPU_MXCSR_ZE | FPU_MXCSR_UE)
/* MXCSR flags that fpu_fcsr_of_mxcsr has no FCR31 translation for. */
#define FPU_TABLE_UNMAPPED (FPU_MXCSR_IE | FPU_MXCSR_DE | FPU_MXCSR_ZE | FPU_MXCSR_UE)

/* XXX: This shouldn't really be here, but rounding_mode is used by the
 * Hacktarux JIT and updated by CTC1 and saved states. Figure out a better
 * place for this. */
/* For the recompiler's inline FPU arithmetic (gen_fpu_binary): the MXCSR an
 * operation runs under (FCSR's rounding, exceptions masked, flags clear, no
 * FTZ/DAZ, as fpu_ops.c guest_mxcsr), the MXCSR flags that send it to the
 * shared implementation (invalid, denormal operand, divide-by-zero and
 * underflow always; overflow and inexact when enabled), and FCR31's cause and
 * flag bits for each combination of MXCSR flags. Derived from FCR31 wherever
 * its control bits change (CTC1, power-on, savestate load). */
uint32_t fpu_guest_mxcsr = 0x1F80, fpu_slow_mask = FPU_ALWAYS_SLOW;
uint32_t fpu_host_mxcsr, fpu_mxcsr_after;
/* The inline arithmetic path has already rejected IE, DE, ZE and UE.
 * Only OE and PE can remain. The causes and sticky flag positions are
 * constants independent of rounding mode or exception enables. */
const uint64_t fpu_fcsr_of_mxcsr[64] = {
   [0x08] = 0x4010, [0x20] = 0x1004, [0x28] = 0x5014
};
/* An unmapped flag that reached the fast path would lose its FCR31 cause and
 * sticky flag, so every unmapped flag must always be slow. Compile-time check
 * in a form older MSVC C compilers also accept. */
typedef char fpu_fcsr_table_unmapped_flags_must_be_slow[
   (FPU_ALWAYS_SLOW & FPU_TABLE_UNMAPPED) == FPU_TABLE_UNMAPPED ? 1 : -1];

static void update_fpu_inline_state(uint32_t fcr31)
{
   static const uint32_t rc[4] = { 0, 3, 2, 1 };
   fpu_guest_mxcsr = 0x1F80u | (rc[fcr31 & 3] << 13);
   fpu_slow_mask = FPU_ALWAYS_SLOW
      | ((fcr31 & 0x200) ? FPU_MXCSR_OE : 0)
      | ((fcr31 & 0x080) ? FPU_MXCSR_PE : 0);
}

void update_x86_rounding_mode(uint32_t FCR31)
{
   update_fpu_inline_state(FCR31);
   switch (FCR31 & 3)
   {
      case 0: /* Round to nearest, or to even if equidistant */
         rounding_mode = UINT32_C(0x33F);
         break;
      case 1: /* Truncate (toward 0) */
         rounding_mode = UINT32_C(0xF3F);
         break;
      case 2: /* Round up (toward +Inf) */
         rounding_mode = UINT32_C(0xB3F);
         break;
      case 3: /* Round down (toward -Inf) */
         rounding_mode = UINT32_C(0x73F);
         break;
   }
}

void poweron_cp1(void)
{
   memset(reg_cop1_fgr_64, 0, 32 * sizeof(reg_cop1_fgr_64[0]));
   FCR0 = UINT32_C(0xA00);
   FCR31=0;
   update_x86_rounding_mode(FCR31);
}

int64_t* r4300_cp1_regs(void)
{
    return reg_cop1_fgr_64;
}

float** r4300_cp1_regs_simple(void)
{
    return reg_cop1_simple;
}

double** r4300_cp1_regs_double(void)
{
    return reg_cop1_double;
}

uint32_t* r4300_cp1_fcr0(void)
{
    return &FCR0;
}

uint32_t* r4300_cp1_fcr31(void)
{
    return &FCR31;
}



/* Refer to Figure 6-2 on page 155 and explanation on page B-11
   of MIPS R4000 Microprocessor User's Manual (Second Edition)
   by Joe Heinrich.
*/
void shuffle_fpr_data(uint32_t oldStatus, uint32_t newStatus)
{
   int i;
   int32_t temp_fgr_32[32];
   if ((newStatus & CP0_STATUS_FR) == (oldStatus & CP0_STATUS_FR))
      return;

   /* pack or unpack the FGR register data */
   if (newStatus & CP0_STATUS_FR)
   {
      /* switching into 64-bit mode
       * retrieve 32 FPR values from packed 32-bit FGR registers */
      for (i = 0; i < 32; i++)
      {
#ifdef MSB_FIRST
         temp_fgr_32[i] = *((int32_t *) &reg_cop1_fgr_64[i>>1] + ((i & 1) ^ 1));
#else
         temp_fgr_32[i] = *((int32_t *) &reg_cop1_fgr_64[i>>1] + ((i & 1) ^ 0));
#endif
      }
      // unpack them into 32 64-bit registers, taking the high 32-bits from their temporary place in the upper 16 FGRs
      for (i = 0; i < 32; i++)
      {
         int32_t high32 = *((int32_t *) &reg_cop1_fgr_64[(i>>1)+16] + (i & 1));
#ifdef MSB_FIRST
         *((int32_t *) &reg_cop1_fgr_64[i])         = high32;
         *((int32_t *) &reg_cop1_fgr_64[i] + 1)     = temp_fgr_32[i];
#else
         *((int32_t *) &reg_cop1_fgr_64[i])         = temp_fgr_32[i];
         *((int32_t *) &reg_cop1_fgr_64[i] + 1)     = high32;
#endif
      }
   }
   else
   {
      /* switching into 32-bit mode
       * retrieve the high 32 bits from each 64-bit FGR register and store in temp array */
      for (i = 0; i < 32; i++)
      {
#ifdef MSB_FIRST
         temp_fgr_32[i] = *((int32_t *) &reg_cop1_fgr_64[i]);
#else
         temp_fgr_32[i] = *((int32_t *) &reg_cop1_fgr_64[i] + 1);
#endif
      }
      // take the low 32 bits from each register and pack them together into 64-bit pairs
      for (i = 0; i < 16; i++)
      {
#ifdef MSB_FIRST
         uint32_t least32 = *((uint32_t *) &reg_cop1_fgr_64[i*2]  + 1);
         uint32_t most32 = *((uint32_t *) &reg_cop1_fgr_64[i*2+1] + 1);
#else
         uint32_t least32 = *((uint32_t *) &reg_cop1_fgr_64[i*2]);
         uint32_t most32 = *((uint32_t *) &reg_cop1_fgr_64[i*2+1]);
#endif
         reg_cop1_fgr_64[i] = ((uint64_t) most32 << 32) | (uint64_t) least32;
      }
      /* store the high bits in the upper 16 FGRs, which wont be accessible in 32-bit mode */
      for (i = 0; i < 32; i++)
         *((int32_t *) &reg_cop1_fgr_64[(i>>1)+16] + (i & 1)) = temp_fgr_32[i];
   }
}

/* Status.FR changes how instructions name the FPU registers, not the register
 * file, which always holds 32 64-bit registers (ares cpu/interpreter-fpu.cpp
 * fgr_t/fgr_s/fgr_d; n64-systemtest cop1/full_vs_half_mode.rs). With FR=1
 * register i is reg_cop1_fgr_64[i]. With FR=0 this core keeps register 2k in
 * reg_cop1_fgr_64[k] (its halves are the even and odd 32-bit registers of the
 * pair, the FR=0 layout savestates have always stored through
 * shuffle_fpr_data) and register 2k+1, which FR=0 code mostly cannot see, in
 * reg_cop1_fgr_64[16 + k]. A mode change moves the registers between the two
 * placements without changing them. */
void cp1_switch_fr_mode(uint32_t oldStatus, uint32_t newStatus)
{
   int64_t old_regs[32];
   int k;
   if ((newStatus & CP0_STATUS_FR) == (oldStatus & CP0_STATUS_FR))
      return;
   memcpy(old_regs, reg_cop1_fgr_64, sizeof(old_regs));
   for (k = 0; k < 16; k++)
   {
      if (newStatus & CP0_STATUS_FR)
      {
         reg_cop1_fgr_64[2 * k] = old_regs[k];
         reg_cop1_fgr_64[2 * k + 1] = old_regs[16 + k];
      }
      else
      {
         reg_cop1_fgr_64[k] = old_regs[2 * k];
         reg_cop1_fgr_64[16 + k] = old_regs[2 * k + 1];
      }
   }
}

/* The register views, by the role an operand plays (ares fgr_*):
 * - reg_cop1_simple: 32-bit transfers (MTC1, MFC1, LWC1, SWC1): with FR=0 an
 *   odd index is the upper half of the even register;
 * - reg_cop1_double: 64-bit transfers (DMTC1, DMFC1, LDC1, SDC1) and fs of
 *   D/L operations: with FR=0 the even register of the pair;
 * - reg_cop1_fs_simple: fs of S/W operations: with FR=0 the lower half of the
 *   even register;
 * - reg_cop1_fgr: register i itself, for ft and for results; a 32-bit result
 *   clears the upper half.
 * With FR=1 all of them name register i. */
void set_fpr_pointers(uint32_t newStatus)
{
   int i;

   /* update the FPR register pointers */
   if (newStatus & CP0_STATUS_FR)
   {
      for (i = 0; i < 32; i++)
      {
         reg_cop1_double[i] = (double*) &reg_cop1_fgr_64[i];
         reg_cop1_simple[i] = ((float*) &reg_cop1_fgr_64[i]) + COP1_LO_WORD;
         reg_cop1_fs_simple[i] = reg_cop1_simple[i];
         reg_cop1_fgr[i] = &reg_cop1_fgr_64[i];
      }
   }
   else
   {
      for (i = 0; i < 32; i++)
      {
         reg_cop1_double[i] = (double*) &reg_cop1_fgr_64[i>>1];
         reg_cop1_simple[i] = ((float*) &reg_cop1_fgr_64[i>>1]) + ((i & 1) ? COP1_HI_WORD : COP1_LO_WORD);
         reg_cop1_fs_simple[i] = ((float*) &reg_cop1_fgr_64[i>>1]) + COP1_LO_WORD;
         reg_cop1_fgr[i] = (i & 1) ? &reg_cop1_fgr_64[16 + (i>>1)] : &reg_cop1_fgr_64[i>>1];
      }
   }
}

