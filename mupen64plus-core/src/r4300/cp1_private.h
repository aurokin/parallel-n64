/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - cp1_private.h                                           *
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

#ifndef M64P_R4300_CP1_PRIVATE_H
#define M64P_R4300_CP1_PRIVATE_H

#include <stdint.h>

#include "cp1.h"

extern float *reg_cop1_simple[32];
extern double *reg_cop1_double[32];
extern uint32_t FCR0, FCR31;
extern int64_t reg_cop1_fgr_64[32];
extern float *reg_cop1_fs_simple[32];
extern uint32_t fpu_guest_mxcsr, fpu_slow_mask, fpu_host_mxcsr, fpu_mxcsr_after;
extern const uint64_t fpu_fcsr_of_mxcsr[64];
extern int64_t *reg_cop1_fgr[32];

/* Index of the low and high 32-bit word of a 64-bit FPU register. */
#ifdef MSB_FIRST
#define COP1_LO_WORD 1
#define COP1_HI_WORD 0
#else
#define COP1_LO_WORD 0
#define COP1_HI_WORD 1
#endif
extern uint32_t rounding_mode;

#endif /* M64P_R4300_CP1_PRIVATE_H */


