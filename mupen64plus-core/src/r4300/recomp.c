/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - recomp.c                                                *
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
#include <stdlib.h>
#include <string.h>

#define __STDC_FORMAT_MACROS
#ifdef CORE_DBG
#include <inttypes.h>
#endif

#include "api/callbacks.h"
#include "api/m64p_types.h"
#include "cached_interp.h"
#include "cp0_private.h"
#include "main/main.h"
#include "main/device.h"
#include "main/profile.h"
#include "memory/memory.h"
#include "ops.h"
#include "r4300.h"
#include "r4300_core.h"
#include "recomp.h"
#include "idle_yield.h"
#include "tlb.h"

static uint32_t block_init_epoch;    /* last precomp_block init_epoch handed out */

static struct precomp_instr *dst;    /* the instruction being decoded */
static uint32_t src;                 /* its opcode */
static const uint32_t *SRC;          /* where src was read, in the page's words */
static struct precomp_block *dst_block; /* the page being decoded */
static int check_nop;                /* next instruction is NOP ? */

static void RSV(void)
{
   dst->ops = current_instruction_table.RESERVED;
}

static void RFIN_BLOCK(void)
{
   dst->ops = current_instruction_table.FIN_BLOCK;
}

static void RNOTCOMPILED(void)
{
   dst->ops = current_instruction_table.NOTCOMPILED;
}

static void recompile_standard_i_type(void)
{
   dst->f.i.rs = reg + ((src >> 21) & 0x1F);
   dst->f.i.rt = reg + ((src >> 16) & 0x1F);
   dst->f.i.immediate = (int16_t) src;
}

static void recompile_standard_j_type(void)
{
   dst->f.j.inst_index = src & UINT32_C(0x3FFFFFF);
}

static void recompile_standard_r_type(void)
{
   dst->f.r.rs = reg + ((src >> 21) & 0x1F);
   dst->f.r.rt = reg + ((src >> 16) & 0x1F);
   dst->f.r.rd = reg + ((src >> 11) & 0x1F);
   dst->f.r.sa = (src >>  6) & 0x1F;
}

static void recompile_standard_lf_type(void)
{
   dst->f.lf.base = (src >> 21) & 0x1F;
   dst->f.lf.ft = (src >> 16) & 0x1F;
   dst->f.lf.offset = src & 0xFFFF;
}

static void recompile_standard_cf_type(void)
{
   dst->f.cf.ft = (src >> 16) & 0x1F;
   dst->f.cf.fs = (src >> 11) & 0x1F;
   dst->f.cf.fd = (src >>  6) & 0x1F;
}

//-------------------------------------------------------------------------
//                                  SPECIAL                                
//-------------------------------------------------------------------------

static void RNOP(void)
{
   dst->ops = current_instruction_table.NOP;
}

static void RSLL(void)
{
   dst->ops = current_instruction_table.SLL;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RSRL(void)
{
   dst->ops = current_instruction_table.SRL;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RSRA(void)
{
   dst->ops = current_instruction_table.SRA;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RSLLV(void)
{
   dst->ops = current_instruction_table.SLLV;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RSRLV(void)
{
   dst->ops = current_instruction_table.SRLV;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RSRAV(void)
{
   dst->ops = current_instruction_table.SRAV;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RJR(void)
{
   dst->ops = current_instruction_table.JR;
   recompile_standard_i_type();
}

static void RJALR(void)
{
   dst->ops = current_instruction_table.JALR;
   recompile_standard_r_type();
}

static void RSYSCALL(void)
{
   dst->ops = current_instruction_table.SYSCALL;
}

static void RBREAK(void)
{
   dst->ops = current_instruction_table.BREAK;
}

static void RSYNC(void)
{
   dst->ops = current_instruction_table.SYNC;
}

static void RMFHI(void)
{
   dst->ops = current_instruction_table.MFHI;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RMTHI(void)
{
   dst->ops = current_instruction_table.MTHI;
   recompile_standard_r_type();
}

static void RMFLO(void)
{
   dst->ops = current_instruction_table.MFLO;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RMTLO(void)
{
   dst->ops = current_instruction_table.MTLO;
   recompile_standard_r_type();
}

static void RDSLLV(void)
{
   dst->ops = current_instruction_table.DSLLV;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RDSRLV(void)
{
   dst->ops = current_instruction_table.DSRLV;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RDSRAV(void)
{
   dst->ops = current_instruction_table.DSRAV;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RMULT(void)
{
   dst->ops = current_instruction_table.MULT;
   recompile_standard_r_type();
}

static void RMULTU(void)
{
   dst->ops = current_instruction_table.MULTU;
   recompile_standard_r_type();
}

static void RDIV(void)
{
   dst->ops = current_instruction_table.DIV;
   recompile_standard_r_type();
}

static void RDIVU(void)
{
   dst->ops = current_instruction_table.DIVU;
   recompile_standard_r_type();
}

static void RDMULT(void)
{
   dst->ops = current_instruction_table.DMULT;
   recompile_standard_r_type();
}

static void RDMULTU(void)
{
   dst->ops = current_instruction_table.DMULTU;
   recompile_standard_r_type();
}

static void RDDIV(void)
{
   dst->ops = current_instruction_table.DDIV;
   recompile_standard_r_type();
}

static void RDDIVU(void)
{
   dst->ops = current_instruction_table.DDIVU;
   recompile_standard_r_type();
}

static void RADD(void)
{
   dst->ops = current_instruction_table.ADD;
   recompile_standard_r_type();   /* traps on overflow even into r0 */
}

static void RADDU(void)
{
   dst->ops = current_instruction_table.ADDU;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RSUB(void)
{
   dst->ops = current_instruction_table.SUB;
   recompile_standard_r_type();   /* traps on overflow even into r0 */
}

static void RSUBU(void)
{
   dst->ops = current_instruction_table.SUBU;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RAND(void)
{
   dst->ops = current_instruction_table.AND;
   recompile_standard_r_type();
   if(dst->f.r.rd == reg) RNOP();
}

static void ROR(void)
{
   dst->ops = current_instruction_table.OR;
   recompile_standard_r_type();
   if(dst->f.r.rd == reg) RNOP();
}

static void RXOR(void)
{
   dst->ops = current_instruction_table.XOR;
   recompile_standard_r_type();
   if(dst->f.r.rd == reg) RNOP();
}

static void RNOR(void)
{
   dst->ops = current_instruction_table.NOR;
   recompile_standard_r_type();
   if(dst->f.r.rd == reg) RNOP();
}

static void RSLT(void)
{
   dst->ops = current_instruction_table.SLT;
   recompile_standard_r_type();
   if(dst->f.r.rd == reg) RNOP();
}

static void RSLTU(void)
{
   dst->ops = current_instruction_table.SLTU;
   recompile_standard_r_type();
   if(dst->f.r.rd == reg) RNOP();
}

static void RDADD(void)
{
   dst->ops = current_instruction_table.DADD;
   recompile_standard_r_type();   /* traps on overflow even into r0 */
}

static void RDADDU(void)
{
   dst->ops = current_instruction_table.DADDU;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RDSUB(void)
{
   dst->ops = current_instruction_table.DSUB;
   recompile_standard_r_type();   /* traps on overflow even into r0 */
}

static void RDSUBU(void)
{
   dst->ops = current_instruction_table.DSUBU;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RTGE(void)
{
   dst->ops = current_instruction_table.TGE;
   recompile_standard_r_type();
}

static void RTGEU(void)
{
   dst->ops = current_instruction_table.TGEU;
   recompile_standard_r_type();
}

static void RTLT(void)
{
   dst->ops = current_instruction_table.TLT;
   recompile_standard_r_type();
}

static void RTLTU(void)
{
   dst->ops = current_instruction_table.TLTU;
   recompile_standard_r_type();
}

static void RTEQ(void)
{
   dst->ops = current_instruction_table.TEQ;
   recompile_standard_r_type();
}

static void RTNE(void)
{
   dst->ops = current_instruction_table.TNE;
   recompile_standard_r_type();
}

static void RDSLL(void)
{
   dst->ops = current_instruction_table.DSLL;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RDSRL(void)
{
   dst->ops = current_instruction_table.DSRL;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RDSRA(void)
{
   dst->ops = current_instruction_table.DSRA;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RDSLL32(void)
{
   dst->ops = current_instruction_table.DSLL32;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RDSRL32(void)
{
   dst->ops = current_instruction_table.DSRL32;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void RDSRA32(void)
{
   dst->ops = current_instruction_table.DSRA32;
   recompile_standard_r_type();
   if (dst->f.r.rd == reg) RNOP();
}

static void (*const recomp_special[64])(void) =
{
   RSLL , RSV   , RSRL , RSRA , RSLLV   , RSV    , RSRLV  , RSRAV  ,
   RJR  , RJALR , RSV  , RSV  , RSYSCALL, RBREAK , RSV    , RSYNC  ,
   RMFHI, RMTHI , RMFLO, RMTLO, RDSLLV  , RSV    , RDSRLV , RDSRAV ,
   RMULT, RMULTU, RDIV , RDIVU, RDMULT  , RDMULTU, RDDIV  , RDDIVU ,
   RADD , RADDU , RSUB , RSUBU, RAND    , ROR    , RXOR   , RNOR   ,
   RSV  , RSV   , RSLT , RSLTU, RDADD   , RDADDU , RDSUB  , RDSUBU ,
   RTGE , RTGEU , RTLT , RTLTU, RTEQ    , RSV    , RTNE   , RSV    ,
   RDSLL, RSV   , RDSRL, RDSRA, RDSLL32 , RSV    , RDSRL32, RDSRA32
};

//-------------------------------------------------------------------------
//                                   REGIMM                                
//-------------------------------------------------------------------------

static void RBLTZ(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BLTZ;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BLTZ_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BLTZ_OUT;
   }
}

static void RBGEZ(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BGEZ;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BGEZ_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BGEZ_OUT;
   }
}

static void RBLTZL(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BLTZL;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BLTZL_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BLTZL_OUT;
   }
}

static void RBGEZL(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BGEZL;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BGEZL_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BGEZL_OUT;
   }
}

static void RTGEI(void)
{
   dst->ops = current_instruction_table.TGEI;
   recompile_standard_i_type();
}

static void RTGEIU(void)
{
   dst->ops = current_instruction_table.TGEIU;
   recompile_standard_i_type();
}

static void RTLTI(void)
{
   dst->ops = current_instruction_table.TLTI;
   recompile_standard_i_type();
}

static void RTLTIU(void)
{
   dst->ops = current_instruction_table.TLTIU;
   recompile_standard_i_type();
}

static void RTEQI(void)
{
   dst->ops = current_instruction_table.TEQI;
   recompile_standard_i_type();
}

static void RTNEI(void)
{
   dst->ops = current_instruction_table.TNEI;
   recompile_standard_i_type();
}

static void RBLTZAL(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BLTZAL;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BLTZAL_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BLTZAL_OUT;
   }
}

static void RBGEZAL(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BGEZAL;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BGEZAL_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BGEZAL_OUT;
   }
}

static void RBLTZALL(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BLTZALL;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BLTZALL_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BLTZALL_OUT;
   }
}

static void RBGEZALL(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BGEZALL;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BGEZALL_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BGEZALL_OUT;
   }
}

static void (*const recomp_regimm[32])(void) =
{
   RBLTZ  , RBGEZ  , RBLTZL  , RBGEZL  , RSV  , RSV, RSV  , RSV,
   RTGEI  , RTGEIU , RTLTI   , RTLTIU  , RTEQI, RSV, RTNEI, RSV,
   RBLTZAL, RBGEZAL, RBLTZALL, RBGEZALL, RSV  , RSV, RSV  , RSV,
   RSV    , RSV    , RSV     , RSV     , RSV  , RSV, RSV  , RSV
};

//-------------------------------------------------------------------------
//                                     TLB                                 
//-------------------------------------------------------------------------

static void RTLBR(void)
{
   dst->ops = current_instruction_table.TLBR;
}

static void RTLBWI(void)
{
   dst->ops = current_instruction_table.TLBWI;
}

static void RTLBWR(void)
{
   dst->ops = current_instruction_table.TLBWR;
}

static void RTLBP(void)
{
   dst->ops = current_instruction_table.TLBP;
}

static void RERET(void)
{
   dst->ops = current_instruction_table.ERET;
}

/* Reserved CO=1 functions are no-ops, except RFE (function 0x10). */
static void (*const recomp_tlb[64])(void) =
{
   RNOP , RTLBR, RTLBWI, RNOP, RNOP, RNOP, RTLBWR, RNOP,
   RTLBP, RNOP , RNOP , RNOP, RNOP, RNOP, RNOP , RNOP,
   RSV  , RNOP , RNOP , RNOP, RNOP, RNOP, RNOP , RNOP,
   RERET, RNOP , RNOP , RNOP, RNOP, RNOP, RNOP , RNOP,
   RNOP , RNOP , RNOP , RNOP, RNOP, RNOP, RNOP , RNOP,
   RNOP , RNOP , RNOP , RNOP, RNOP, RNOP, RNOP , RNOP,
   RNOP , RNOP , RNOP , RNOP, RNOP, RNOP, RNOP , RNOP,
   RNOP , RNOP , RNOP , RNOP, RNOP, RNOP, RNOP , RNOP
};

//-------------------------------------------------------------------------
//                                    COP0                                 
//-------------------------------------------------------------------------

static void RMFC0(void)
{
   dst->ops = current_instruction_table.MFC0;
   recompile_standard_r_type();
   dst->f.r.rd = (int64_t*) (g_cp0_regs + ((src >> 11) & 0x1F));
   dst->f.r.nrd = (src >> 11) & 0x1F;
}

static void RDMFC0(void)
{
   dst->ops = current_instruction_table.DMFC0;
   recompile_standard_r_type();
   dst->f.r.nrd = (src >> 11) & 0x1F;
}

static void RMTC0(void)
{
   dst->ops = current_instruction_table.MTC0;
   recompile_standard_r_type();
   dst->f.r.nrd = (src >> 11) & 0x1F;
}

static void RTLB(void)
{
   recomp_tlb[(src & 0x3F)]();
}

static void (*const recomp_cop0[32])(void) =
{
   RMFC0, RDMFC0, RNOP, RSV, RMTC0, RMTC0, RNOP, RSV, /* CFC0 and CTC0 do nothing, */
   RNOP , RSV, RSV, RSV, RSV  , RSV, RSV, RSV, /* nor does BC0 */
   RTLB , RTLB, RTLB, RTLB, RTLB , RTLB, RTLB, RTLB,
   RTLB , RTLB, RTLB, RTLB, RTLB , RTLB, RTLB, RTLB
};

//-------------------------------------------------------------------------
//                                     BC                                  
//-------------------------------------------------------------------------

static void RBC1F(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BC1F;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BC1F_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BC1F_OUT;
   }
}

static void RBC1T(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BC1T;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BC1T_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BC1T_OUT;
   }
}

static void RBC1FL(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BC1FL;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BC1FL_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BC1FL_OUT;
   }
}

static void RBC1TL(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BC1TL;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BC1TL_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BC1TL_OUT;
   }
}

static void (*const recomp_bc[4])(void) =
{
   RBC1F , RBC1T ,
   RBC1FL, RBC1TL
};

//-------------------------------------------------------------------------
//                                     S                                   
//-------------------------------------------------------------------------

static void RADD_S(void)
{
   dst->ops = current_instruction_table.ADD_S;
   recompile_standard_cf_type();
}

static void RSUB_S(void)
{
   dst->ops = current_instruction_table.SUB_S;
   recompile_standard_cf_type();
}

static void RMUL_S(void)
{
   dst->ops = current_instruction_table.MUL_S;
   recompile_standard_cf_type();
}

static void RDIV_S(void)
{
   dst->ops = current_instruction_table.DIV_S;
   recompile_standard_cf_type();
}

static void RSQRT_S(void)
{
   dst->ops = current_instruction_table.SQRT_S;
   recompile_standard_cf_type();
}

static void RABS_S(void)
{
   dst->ops = current_instruction_table.ABS_S;
   recompile_standard_cf_type();
}

static void RMOV_S(void)
{
   dst->ops = current_instruction_table.MOV_S;
   recompile_standard_cf_type();
}

static void RNEG_S(void)
{
   dst->ops = current_instruction_table.NEG_S;
   recompile_standard_cf_type();
}

static void RROUND_L_S(void)
{
   dst->ops = current_instruction_table.ROUND_L_S;
   recompile_standard_cf_type();
}

static void RTRUNC_L_S(void)
{
   dst->ops = current_instruction_table.TRUNC_L_S;
   recompile_standard_cf_type();
}

static void RCEIL_L_S(void)
{
   dst->ops = current_instruction_table.CEIL_L_S;
   recompile_standard_cf_type();
}

static void RFLOOR_L_S(void)
{
   dst->ops = current_instruction_table.FLOOR_L_S;
   recompile_standard_cf_type();
}

static void RROUND_W_S(void)
{
   dst->ops = current_instruction_table.ROUND_W_S;
   recompile_standard_cf_type();
}

static void RTRUNC_W_S(void)
{
   dst->ops = current_instruction_table.TRUNC_W_S;
   recompile_standard_cf_type();
}

static void RCEIL_W_S(void)
{
   dst->ops = current_instruction_table.CEIL_W_S;
   recompile_standard_cf_type();
}

static void RFLOOR_W_S(void)
{
   dst->ops = current_instruction_table.FLOOR_W_S;
   recompile_standard_cf_type();
}

static void RCVT_D_S(void)
{
   dst->ops = current_instruction_table.CVT_D_S;
   recompile_standard_cf_type();
}

static void RCVT_W_S(void)
{
   dst->ops = current_instruction_table.CVT_W_S;
   recompile_standard_cf_type();
}

static void RCVT_L_S(void)
{
   dst->ops = current_instruction_table.CVT_L_S;
   recompile_standard_cf_type();
}

static void RC_F_S(void)
{
   dst->ops = current_instruction_table.C_F_S;
   recompile_standard_cf_type();
}

static void RC_UN_S(void)
{
   dst->ops = current_instruction_table.C_UN_S;
   recompile_standard_cf_type();
}

static void RC_EQ_S(void)
{
   dst->ops = current_instruction_table.C_EQ_S;
   recompile_standard_cf_type();
}

static void RC_UEQ_S(void)
{
   dst->ops = current_instruction_table.C_UEQ_S;
   recompile_standard_cf_type();
}

static void RC_OLT_S(void)
{
   dst->ops = current_instruction_table.C_OLT_S;
   recompile_standard_cf_type();
}

static void RC_ULT_S(void)
{
   dst->ops = current_instruction_table.C_ULT_S;
   recompile_standard_cf_type();
}

static void RC_OLE_S(void)
{
   dst->ops = current_instruction_table.C_OLE_S;
   recompile_standard_cf_type();
}

static void RC_ULE_S(void)
{
   dst->ops = current_instruction_table.C_ULE_S;
   recompile_standard_cf_type();
}

static void RC_SF_S(void)
{
   dst->ops = current_instruction_table.C_SF_S;
   recompile_standard_cf_type();
}

static void RC_NGLE_S(void)
{
   dst->ops = current_instruction_table.C_NGLE_S;
   recompile_standard_cf_type();
}

static void RC_SEQ_S(void)
{
   dst->ops = current_instruction_table.C_SEQ_S;
   recompile_standard_cf_type();
}

static void RC_NGL_S(void)
{
   dst->ops = current_instruction_table.C_NGL_S;
   recompile_standard_cf_type();
}

static void RC_LT_S(void)
{
   dst->ops = current_instruction_table.C_LT_S;
   recompile_standard_cf_type();
}

static void RC_NGE_S(void)
{
   dst->ops = current_instruction_table.C_NGE_S;
   recompile_standard_cf_type();
}

static void RC_LE_S(void)
{
   dst->ops = current_instruction_table.C_LE_S;
   recompile_standard_cf_type();
}

static void RC_NGT_S(void)
{
   dst->ops = current_instruction_table.C_NGT_S;
   recompile_standard_cf_type();
}

static void (*const recomp_s[64])(void) =
{
   RADD_S    , RSUB_S    , RMUL_S   , RDIV_S    , RSQRT_S   , RABS_S    , RMOV_S   , RNEG_S    , 
   RROUND_L_S, RTRUNC_L_S, RCEIL_L_S, RFLOOR_L_S, RROUND_W_S, RTRUNC_W_S, RCEIL_W_S, RFLOOR_W_S, 
   RSV       , RSV       , RSV      , RSV       , RSV       , RSV       , RSV      , RSV       , 
   RSV       , RSV       , RSV      , RSV       , RSV       , RSV       , RSV      , RSV       , 
   RSV       , RCVT_D_S  , RSV      , RSV       , RCVT_W_S  , RCVT_L_S  , RSV      , RSV       , 
   RSV       , RSV       , RSV      , RSV       , RSV       , RSV       , RSV      , RSV       , 
   RC_F_S    , RC_UN_S   , RC_EQ_S  , RC_UEQ_S  , RC_OLT_S  , RC_ULT_S  , RC_OLE_S , RC_ULE_S  , 
   RC_SF_S   , RC_NGLE_S , RC_SEQ_S , RC_NGL_S  , RC_LT_S   , RC_NGE_S  , RC_LE_S  , RC_NGT_S
};

//-------------------------------------------------------------------------
//                                     D                                   
//-------------------------------------------------------------------------

static void RADD_D(void)
{
   dst->ops = current_instruction_table.ADD_D;
   recompile_standard_cf_type();
}

static void RSUB_D(void)
{
   dst->ops = current_instruction_table.SUB_D;
   recompile_standard_cf_type();
}

static void RMUL_D(void)
{
   dst->ops = current_instruction_table.MUL_D;
   recompile_standard_cf_type();
}

static void RDIV_D(void)
{
   dst->ops = current_instruction_table.DIV_D;
   recompile_standard_cf_type();
}

static void RSQRT_D(void)
{
   dst->ops = current_instruction_table.SQRT_D;
   recompile_standard_cf_type();
}

static void RABS_D(void)
{
   dst->ops = current_instruction_table.ABS_D;
   recompile_standard_cf_type();
}

static void RMOV_D(void)
{
   dst->ops = current_instruction_table.MOV_D;
   recompile_standard_cf_type();
}

static void RNEG_D(void)
{
   dst->ops = current_instruction_table.NEG_D;
   recompile_standard_cf_type();
}

static void RROUND_L_D(void)
{
   dst->ops = current_instruction_table.ROUND_L_D;
   recompile_standard_cf_type();
}

static void RTRUNC_L_D(void)
{
   dst->ops = current_instruction_table.TRUNC_L_D;
   recompile_standard_cf_type();
}

static void RCEIL_L_D(void)
{
   dst->ops = current_instruction_table.CEIL_L_D;
   recompile_standard_cf_type();
}

static void RFLOOR_L_D(void)
{
   dst->ops = current_instruction_table.FLOOR_L_D;
   recompile_standard_cf_type();
}

static void RROUND_W_D(void)
{
   dst->ops = current_instruction_table.ROUND_W_D;
   recompile_standard_cf_type();
}

static void RTRUNC_W_D(void)
{
   dst->ops = current_instruction_table.TRUNC_W_D;
   recompile_standard_cf_type();
}

static void RCEIL_W_D(void)
{
   dst->ops = current_instruction_table.CEIL_W_D;
   recompile_standard_cf_type();
}

static void RFLOOR_W_D(void)
{
   dst->ops = current_instruction_table.FLOOR_W_D;
   recompile_standard_cf_type();
}

static void RCVT_S_D(void)
{
   dst->ops = current_instruction_table.CVT_S_D;
   recompile_standard_cf_type();
}

static void RCVT_W_D(void)
{
   dst->ops = current_instruction_table.CVT_W_D;
   recompile_standard_cf_type();
}

static void RCVT_L_D(void)
{
   dst->ops = current_instruction_table.CVT_L_D;
   recompile_standard_cf_type();
}

static void RC_F_D(void)
{
   dst->ops = current_instruction_table.C_F_D;
   recompile_standard_cf_type();
}

static void RC_UN_D(void)
{
   dst->ops = current_instruction_table.C_UN_D;
   recompile_standard_cf_type();
}

static void RC_EQ_D(void)
{
   dst->ops = current_instruction_table.C_EQ_D;
   recompile_standard_cf_type();
}

static void RC_UEQ_D(void)
{
   dst->ops = current_instruction_table.C_UEQ_D;
   recompile_standard_cf_type();
}

static void RC_OLT_D(void)
{
   dst->ops = current_instruction_table.C_OLT_D;
   recompile_standard_cf_type();
}

static void RC_ULT_D(void)
{
   dst->ops = current_instruction_table.C_ULT_D;
   recompile_standard_cf_type();
}

static void RC_OLE_D(void)
{
   dst->ops = current_instruction_table.C_OLE_D;
   recompile_standard_cf_type();
}

static void RC_ULE_D(void)
{
   dst->ops = current_instruction_table.C_ULE_D;
   recompile_standard_cf_type();
}

static void RC_SF_D(void)
{
   dst->ops = current_instruction_table.C_SF_D;
   recompile_standard_cf_type();
}

static void RC_NGLE_D(void)
{
   dst->ops = current_instruction_table.C_NGLE_D;
   recompile_standard_cf_type();
}

static void RC_SEQ_D(void)
{
   dst->ops = current_instruction_table.C_SEQ_D;
   recompile_standard_cf_type();
}

static void RC_NGL_D(void)
{
   dst->ops = current_instruction_table.C_NGL_D;
   recompile_standard_cf_type();
}

static void RC_LT_D(void)
{
   dst->ops = current_instruction_table.C_LT_D;
   recompile_standard_cf_type();
}

static void RC_NGE_D(void)
{
   dst->ops = current_instruction_table.C_NGE_D;
   recompile_standard_cf_type();
}

static void RC_LE_D(void)
{
   dst->ops = current_instruction_table.C_LE_D;
   recompile_standard_cf_type();
}

static void RC_NGT_D(void)
{
   dst->ops = current_instruction_table.C_NGT_D;
   recompile_standard_cf_type();
}

static void (*recomp_d[64])(void) =
{
   RADD_D    , RSUB_D    , RMUL_D   , RDIV_D    , RSQRT_D   , RABS_D    , RMOV_D   , RNEG_D    ,
   RROUND_L_D, RTRUNC_L_D, RCEIL_L_D, RFLOOR_L_D, RROUND_W_D, RTRUNC_W_D, RCEIL_W_D, RFLOOR_W_D,
   RSV       , RSV       , RSV      , RSV       , RSV       , RSV       , RSV      , RSV       ,
   RSV       , RSV       , RSV      , RSV       , RSV       , RSV       , RSV      , RSV       ,
   RCVT_S_D  , RSV       , RSV      , RSV       , RCVT_W_D  , RCVT_L_D  , RSV      , RSV       ,
   RSV       , RSV       , RSV      , RSV       , RSV       , RSV       , RSV      , RSV       ,
   RC_F_D    , RC_UN_D   , RC_EQ_D  , RC_UEQ_D  , RC_OLT_D  , RC_ULT_D  , RC_OLE_D , RC_ULE_D  ,
   RC_SF_D   , RC_NGLE_D , RC_SEQ_D , RC_NGL_D  , RC_LT_D   , RC_NGE_D  , RC_LE_D  , RC_NGT_D
};

//-------------------------------------------------------------------------
//                                     W                                   
//-------------------------------------------------------------------------

static void RCVT_S_W(void)
{
   dst->ops = current_instruction_table.CVT_S_W;
   recompile_standard_cf_type();
}

static void RCVT_D_W(void)
{
   dst->ops = current_instruction_table.CVT_D_W;
   recompile_standard_cf_type();
}

static void (*const recomp_w[64])(void) =
{
   RSV     , RSV     , RSV, RSV, RSV, RSV, RSV, RSV, 
   RSV     , RSV     , RSV, RSV, RSV, RSV, RSV, RSV, 
   RSV     , RSV     , RSV, RSV, RSV, RSV, RSV, RSV, 
   RSV     , RSV     , RSV, RSV, RSV, RSV, RSV, RSV, 
   RCVT_S_W, RCVT_D_W, RSV, RSV, RSV, RSV, RSV, RSV, 
   RSV     , RSV     , RSV, RSV, RSV, RSV, RSV, RSV, 
   RSV     , RSV     , RSV, RSV, RSV, RSV, RSV, RSV, 
   RSV     , RSV     , RSV, RSV, RSV, RSV, RSV, RSV
};

//-------------------------------------------------------------------------
//                                     L                                   
//-------------------------------------------------------------------------

static void RCVT_S_L(void)
{
   dst->ops = current_instruction_table.CVT_S_L;
   recompile_standard_cf_type();
}

static void RCVT_D_L(void)
{
   dst->ops = current_instruction_table.CVT_D_L;
   recompile_standard_cf_type();
}

static void (*const recomp_l[64])(void) =
{
   RSV     , RSV     , RSV, RSV, RSV, RSV, RSV, RSV, 
   RSV     , RSV     , RSV, RSV, RSV, RSV, RSV, RSV, 
   RSV     , RSV     , RSV, RSV, RSV, RSV, RSV, RSV, 
   RSV     , RSV     , RSV, RSV, RSV, RSV, RSV, RSV,
   RCVT_S_L, RCVT_D_L, RSV, RSV, RSV, RSV, RSV, RSV, 
   RSV     , RSV     , RSV, RSV, RSV, RSV, RSV, RSV, 
   RSV     , RSV     , RSV, RSV, RSV, RSV, RSV, RSV, 
   RSV     , RSV     , RSV, RSV, RSV, RSV, RSV, RSV, 
};

//-------------------------------------------------------------------------
//                                    COP1                                 
//-------------------------------------------------------------------------

static void RMFC1(void)
{
   dst->ops = current_instruction_table.MFC1;
   recompile_standard_r_type();
   dst->f.r.nrd = (src >> 11) & 0x1F;
}

static void RDMFC1(void)
{
   dst->ops = current_instruction_table.DMFC1;
   recompile_standard_r_type();
   dst->f.r.nrd = (src >> 11) & 0x1F;
}

static void RCFC1(void)
{
   dst->ops = current_instruction_table.CFC1;
   recompile_standard_r_type();
   dst->f.r.nrd = (src >> 11) & 0x1F;
}

static void RMTC1(void)
{
   dst->ops = current_instruction_table.MTC1;
   recompile_standard_r_type();
   dst->f.r.nrd = (src >> 11) & 0x1F;
}

static void RDMTC1(void)
{
   dst->ops = current_instruction_table.DMTC1;
   recompile_standard_r_type();
   dst->f.r.nrd = (src >> 11) & 0x1F;
}

static void RCTC1(void)
{
   dst->ops = current_instruction_table.CTC1;
   recompile_standard_r_type();
   dst->f.r.nrd = (src >> 11) & 0x1F;
}

/* BC1 with rt 4-31 is not a branch: the FPU raises an unimplemented
 * operation (ares cpu/interpreter.cpp decoderFPU; n64-systemtest
 * exception_instructions/reserved.rs "Reserved COP1 encodings raise FPE"). */
static void RBC(void)
{
   if ((src >> 16) & 0x1C)
      RSV();
   else
      recomp_bc[((src >> 16) & 3)]();
}

static void RS(void)
{
   recomp_s[(src & 0x3F)]();
}

static void RD(void)
{
   recomp_d[(src & 0x3F)]();
}

static void RW(void)
{
   recomp_w[(src & 0x3F)]();
}

static void RL(void)
{
   recomp_l[(src & 0x3F)]();
}

static void (*const recomp_cop1[32])(void) =
{
   RMFC1, RDMFC1, RCFC1, RSV, RMTC1, RDMTC1, RCTC1, RSV,
   RBC  , RSV   , RSV  , RSV, RSV  , RSV   , RSV  , RSV,
   RS   , RD    , RSV  , RSV, RW   , RL    , RSV  , RSV,
   RSV  , RSV   , RSV  , RSV, RSV  , RSV   , RSV  , RSV
};

//-------------------------------------------------------------------------
//                                   R4300                                 
//-------------------------------------------------------------------------

static void RSPECIAL(void)
{
   recomp_special[(src & 0x3F)]();
}

static void RREGIMM(void)
{
   recomp_regimm[((src >> 16) & 0x1F)]();
}

static void RJ(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.J;
   recompile_standard_j_type();
   target = (dst->f.j.inst_index<<2) | (dst->addr & UINT32_C(0xF0000000));
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.J_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.J_OUT;
   }
   /* The J that closes a yield loop (idle_yield.h): the two head words are
    * the two before it on this page. */
   else if ((dst->addr & 0xFFF) >= 8 && check_nop
         && idle_yield_form(dst->addr, src, SRC[1], SRC[-2], SRC[-1]))
      dst->ops = current_instruction_table.J_YIELD;
}

static void RJAL(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.JAL;
   recompile_standard_j_type();
   target = (dst->f.j.inst_index<<2) | (dst->addr & UINT32_C(0xF0000000));
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.JAL_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.JAL_OUT;
   }
}

static void RBEQ(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BEQ;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BEQ_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BEQ_OUT;
   }
}

static void RBNE(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BNE;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BNE_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BNE_OUT;
   }
}

static void RBLEZ(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BLEZ;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BLEZ_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BLEZ_OUT;
   }
}

static void RBGTZ(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BGTZ;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BGTZ_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BGTZ_OUT;
   }
}

static void RADDI(void)
{
   dst->ops = current_instruction_table.ADDI;
   recompile_standard_i_type();   /* traps on overflow even into r0 */
}

static void RADDIU(void)
{
   dst->ops = current_instruction_table.ADDIU;
   recompile_standard_i_type();
   if(dst->f.i.rt == reg) RNOP();
}

static void RSLTI(void)
{
   dst->ops = current_instruction_table.SLTI;
   recompile_standard_i_type();
   if(dst->f.i.rt == reg) RNOP();
}

static void RSLTIU(void)
{
   dst->ops = current_instruction_table.SLTIU;
   recompile_standard_i_type();
   if(dst->f.i.rt == reg) RNOP();
}

static void RANDI(void)
{
   dst->ops = current_instruction_table.ANDI;
   recompile_standard_i_type();
   if(dst->f.i.rt == reg) RNOP();
}

static void RORI(void)
{
   dst->ops = current_instruction_table.ORI;
   recompile_standard_i_type();
   if (dst->f.i.rt == reg) RNOP();
}

static void RXORI(void)
{
   dst->ops = current_instruction_table.XORI;
   recompile_standard_i_type();
   if (dst->f.i.rt == reg) RNOP();
}

static void RLUI(void)
{
   dst->ops = current_instruction_table.LUI;
   recompile_standard_i_type();
   if (dst->f.i.rt == reg) RNOP();
}

static void RCOP0(void)
{
   recomp_cop0[((src >> 21) & 0x1F)]();
}

static void RCOP1(void)
{
   recomp_cop1[((src >> 21) & 0x1F)]();
}

static void RBEQL(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BEQL;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BEQL_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BEQL_OUT;
   }
}

static void RBNEL(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BNEL;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BNEL_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BNEL_OUT;
   }
}

static void RBLEZL(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BLEZL;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BLEZL_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BLEZL_OUT;
   }
}

static void RBGTZL(void)
{
   uint32_t target;
   dst->ops = current_instruction_table.BGTZL;
   recompile_standard_i_type();
   target = dst->addr + dst->f.i.immediate*4 + 4;
   if (target == dst->addr && check_nop)
   {
      dst->ops = current_instruction_table.BGTZL_IDLE;
   }
   else if (target < dst_block->start || target >= dst_block->end || dst->addr == (dst_block->end-4))
   {
      dst->ops = current_instruction_table.BGTZL_OUT;
   }
}

static void RDADDI(void)
{
   dst->ops = current_instruction_table.DADDI;
   recompile_standard_i_type();   /* traps on overflow even into r0 */
}

static void RDADDIU(void)
{
   dst->ops = current_instruction_table.DADDIU;
   recompile_standard_i_type();
   if(dst->f.i.rt == reg) RNOP();
}

static void RLDL(void)
{
   dst->ops = current_instruction_table.LDL;
   recompile_standard_i_type();
}

static void RLDR(void)
{
   dst->ops = current_instruction_table.LDR;
   recompile_standard_i_type();
}

static void RLB(void)
{
   dst->ops = current_instruction_table.LB;
   recompile_standard_i_type();
}

static void RLH(void)
{
   dst->ops = current_instruction_table.LH;
   recompile_standard_i_type();
}

static void RLWL(void)
{
   dst->ops = current_instruction_table.LWL;
   recompile_standard_i_type();
}

static void RLW(void)
{
   dst->ops = current_instruction_table.LW;
   recompile_standard_i_type();
}

static void RLBU(void)
{
   dst->ops = current_instruction_table.LBU;
   recompile_standard_i_type();
}

static void RLHU(void)
{
   dst->ops = current_instruction_table.LHU;
   recompile_standard_i_type();
}

static void RLWR(void)
{
   dst->ops = current_instruction_table.LWR;
   recompile_standard_i_type();
}

static void RLWU(void)
{
   dst->ops = current_instruction_table.LWU;
   recompile_standard_i_type();
}

static void RSB(void)
{
   dst->ops = current_instruction_table.SB;
   recompile_standard_i_type();
}

static void RSH(void)
{
   dst->ops = current_instruction_table.SH;
   recompile_standard_i_type();
}

static void RSWL(void)
{
   dst->ops = current_instruction_table.SWL;
   recompile_standard_i_type();
}

static void RSW(void)
{
   dst->ops = current_instruction_table.SW;
   recompile_standard_i_type();
}

static void RSDL(void)
{
   dst->ops = current_instruction_table.SDL;
   recompile_standard_i_type();
}

static void RSDR(void)
{
   dst->ops = current_instruction_table.SDR;
   recompile_standard_i_type();
}

static void RSWR(void)
{
   dst->ops = current_instruction_table.SWR;
   recompile_standard_i_type();
}

static void RCACHE(void)
{
   dst->ops = current_instruction_table.CACHE;
   recompile_standard_i_type();
}

static void RLL(void)
{
   dst->ops = current_instruction_table.LL;
   recompile_standard_i_type();
}

static void RLWC1(void)
{
   dst->ops = current_instruction_table.LWC1;
   recompile_standard_lf_type();
}

static void RLLD(void)
{
   dst->ops = current_instruction_table.LLD;
   recompile_standard_i_type();
}

static void RLDC1(void)
{
   dst->ops = current_instruction_table.LDC1;
   recompile_standard_lf_type();
}

static void RLD(void)
{
   dst->ops = current_instruction_table.LD;
   recompile_standard_i_type();
}

static void RSC(void)
{
   dst->ops = current_instruction_table.SC;
   recompile_standard_i_type();
}

static void RSWC1(void)
{
   dst->ops = current_instruction_table.SWC1;
   recompile_standard_lf_type();
}

static void RSCD(void)
{
   dst->ops = current_instruction_table.SCD;
   recompile_standard_i_type();
}

static void RSDC1(void)
{
   dst->ops = current_instruction_table.SDC1;
   recompile_standard_lf_type();
}

static void RSD(void)
{
   dst->ops = current_instruction_table.SD;
   recompile_standard_i_type();
}

static void RCOP2(void)
{
   dst->ops = current_instruction_table.COP2;
}

static void (*const recomp_ops[64])(void) =
{
   RSPECIAL, RREGIMM, RJ   , RJAL  , RBEQ , RBNE , RBLEZ , RBGTZ ,
   RADDI   , RADDIU , RSLTI, RSLTIU, RANDI, RORI , RXORI , RLUI  ,
   RCOP0   , RCOP1  , RCOP2, RSV   , RBEQL, RBNEL, RBLEZL, RBGTZL,
   RDADDI  , RDADDIU, RLDL , RLDR  , RSV  , RSV  , RSV   , RSV   ,
   RLB     , RLH    , RLWL , RLW   , RLBU , RLHU , RLWR  , RLWU  ,
   RSB     , RSH    , RSWL , RSW   , RSDL , RSDR , RSWR  , RCACHE,
   RLL     , RLWC1  , RSV  , RSV   , RLLD , RLDC1, RSV   , RLD   ,
   RSC     , RSWC1  , RSV  , RSV   , RSCD , RSDC1, RSV   , RSD
};

static int get_block_length(const struct precomp_block *block)
{
   return (block->end-block->start)/4;
}

static size_t get_block_memsize(const struct precomp_block *block)
{
   int length = get_block_length(block);
   return ((length+1)+(length>>2)) * sizeof(struct precomp_instr);
}

/* Sets up the kseg0 page of physical frame `paddr` for a TLB-mapped page
 * being initialized. Its words carry the marks (mark_code_alias) through
 * which stores reach the mapped page's decoded code, so the cached
 * interpreter keeps a valid one: initializing it again would drop the marks
 * of another mapping of the frame (which then sees a new init_epoch and
 * decodes again), and two mappings run in turn would each undo the other. */
static void init_frame_block(uint32_t paddr)
{
   const int valid = !invalid_code[paddr>>12] && !invalid_code[(paddr^UINT32_C(0x20000000))>>12]
      && blocks[paddr>>12] && blocks[paddr>>12]->block;
   invalid_code[paddr>>12] = 0;
   if (!blocks[paddr>>12])
   {
      blocks[paddr>>12] = (struct precomp_block *) malloc(sizeof(struct precomp_block));
      blocks[paddr>>12]->block = NULL;
      blocks[paddr>>12]->start = paddr & ~UINT32_C(0xFFF);
      blocks[paddr>>12]->end = (paddr & ~UINT32_C(0xFFF)) + UINT32_C(0x1000);
   }
   if (!valid)
      init_block(blocks[paddr>>12]);
}

/**********************************************************************
 ******************** initialize an empty block ***********************
 **********************************************************************/
void init_block(struct precomp_block *block)
{
   int i, length, already_exist = 1;
   timed_section_start(TIMED_SECTION_COMPILER);
#ifdef CORE_DBG
   DebugMessage(M64MSG_INFO, "init block %" PRIX32 " - %" PRIX32, block->start, block->end);
#endif

   block->code_hash = 0;
   block->init_epoch = ++block_init_epoch;
   length = get_block_length(block);

   if (!block->block)
   {
      size_t memsize = get_block_memsize(block);
      block->block = (struct precomp_instr *) malloc(memsize);
      if (!block->block)
      {
         DebugMessage(M64MSG_ERROR, "Memory error: couldn't allocate memory for cached interpreter.");
         return;
      }

      memset(block->block, 0, memsize);
      already_exist = 0;
   }

   if (!already_exist)
   {
      for (i=0; i<length; i++)
      {
         dst = block->block + i;
         dst->addr = block->start + i*4;
         RNOTCOMPILED();
      }
   }
   else
   {
      /* Decode every word again. */
      for (i=0; i<length; i++)
         block->block[i].ops = current_instruction_table.NOTCOMPILED;
   }

   /* here we're marking the block as a valid code even if it's not compiled
    * yet as the game should have already set up the code correctly.
    */
   invalid_code[block->start>>12] = 0;
   if (block->end < UINT32_C(0x80000000) || block->start >= UINT32_C(0xc0000000))
   { 
      uint32_t paddr = virtual_to_physical_address(&g_dev.r4300, block->start, 2);
      init_frame_block(paddr);
      block->frame_epoch = blocks[paddr>>12]->init_epoch;

      paddr += block->end - block->start - 4;
      init_frame_block(paddr);
   }
   else
   {
      uint32_t alt_addr = block->start ^ UINT32_C(0x20000000);

      if (invalid_code[alt_addr>>12])
      {
         if (!blocks[alt_addr>>12])
         {
            blocks[alt_addr>>12] = (struct precomp_block *) malloc(sizeof(struct precomp_block));
            blocks[alt_addr>>12]->block = NULL;
            blocks[alt_addr>>12]->start = alt_addr & ~UINT32_C(0xFFF);
            blocks[alt_addr>>12]->end = (alt_addr & ~UINT32_C(0xFFF)) + UINT32_C(0x1000);
         }
         init_block(blocks[alt_addr>>12]);
      }
   }
   timed_section_end(TIMED_SECTION_COMPILER);
}

void free_block(struct precomp_block *block)
{
   free(block->block);
   block->block = NULL;
}

/* Marks the word at kseg address `address` as code in its block when that
 * block is valid and has not decoded the word itself, so that a store through
 * this alias is seen by the store checks (they test "ops != NOTCOMPILED").
 * Code compiled through kseg0 is thereby protected against stores through
 * kseg1 and the reverse, and TLB-mapped code against both. */
static void mark_code_alias(uint32_t address)
{
   struct precomp_block *alias = blocks[address >> 12];
   struct precomp_instr *slot;

   if (alias == NULL || alias->block == NULL || invalid_code[address >> 12])
      return;
   slot = &alias->block[(address & UINT32_C(0xFFF)) / 4];
   if (slot->ops == current_instruction_table.NOTCOMPILED)
      slot->ops = current_instruction_table.NOTCOMPILED2;
}

/**********************************************************************
 *********************** decode a block of code ***********************
 **********************************************************************/
void recompile_block(const uint32_t *source, struct precomp_block *block, uint32_t func)
{
   uint32_t i;
   int length, finished=0;
   timed_section_start(TIMED_SECTION_COMPILER);
   length = (block->end-block->start)/4;
   dst_block = block;

   block->code_hash = 0;

   for (i = (func & 0xFFF) / 4; finished != 2; i++)
   {
      if(block->start < UINT32_C(0x80000000) || UINT32_C(block->start >= 0xc0000000))
      {
         uint32_t address2 =
            virtual_to_physical_address(&g_dev.r4300, block->start + i*4, 2);
         mark_code_alias(address2);
         mark_code_alias(address2 ^ UINT32_C(0x20000000));
      }
      else
         mark_code_alias((block->start + i*4) ^ UINT32_C(0x20000000));

      SRC = source + i;
      src = source[i];
      check_nop = i + 1 < (uint32_t)length && source[i+1] == 0;
      dst = block->block + i;
      dst->addr = block->start + i*4;
      recomp_ops[((src >> 26) & 0x3F)]();

      /* A block ends at its page boundary in every segment: decoded words
       * always belong to the page whose invalidation drops them. (kseg0 and
       * kseg1 blocks used to decode up to length/4 words into the next page,
       * where a store or DMA invalidated that page but not the copy.) The
       * last word's branch takes its delay slot through FIN_BLOCK. */
      if (i >= (length-1)) finished = 2;
      if (dst->ops == current_instruction_table.ERET || finished == 1) finished = 2;
      if ((dst->ops == current_instruction_table.J ||
             dst->ops == current_instruction_table.J_OUT ||
             dst->ops == current_instruction_table.J_YIELD ||
             dst->ops == current_instruction_table.JR) &&
            i < (length-1))
         finished = 1;
   }

   if (i >= length)
   {
      dst = block->block + i;
      dst->addr = block->start + i*4;
      RFIN_BLOCK();
      i++;
      /* A cutoff branch uses the first sentinel as its delay slot.
       * Initialize its fallthrough too, within the allocated block capacity. */
      if (i < (length + 1) + (length >> 2))
      {
         dst = block->block + i;
         dst->addr = block->start + i*4;
         RFIN_BLOCK();
         i++;
      }
   }

#ifdef CORE_DBG
   DebugMessage(M64MSG_INFO, "block decoded (%" PRIX32 "-%" PRIX32 ")", func, block->start+i*4);
#endif
   timed_section_end(TIMED_SECTION_COMPILER);
}
