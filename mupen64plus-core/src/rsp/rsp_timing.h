/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   ParaLLEish - rsp_timing.h                                             *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#ifndef M64P_RSP_RSP_TIMING_H
#define M64P_RSP_RSP_TIMING_H

#include <stdint.h>
#include <string.h>

#include "rsp_state.h"

/* How many RSP clocks pass before each instruction issues.
 *
 * The RSP is a five-stage pipeline with a scalar unit (SU) and a vector unit
 * (VU). It issues one instruction per clock, or two when an SU and a VU
 * instruction are adjacent and do not conflict, and it holds an instruction
 * back while a register it reads is still on its way through the pipeline:
 *
 *  - A vector register is written four clocks after the instruction that
 *    produces it issues, so a reader up to three clocks behind waits.
 *    Vector computes, vector loads and MTC2 all produce one this way.
 *  - A scalar register loaded from memory or a coprocessor (LB..LWU, MFC0,
 *    MFC2, CFC2) is written three clocks after, so a reader up to two clocks
 *    behind waits. Results of scalar computes are bypassed and never wait.
 *  - A store-class instruction waits one clock when a load-class instruction
 *    issued exactly two clocks before it. Coprocessor moves are both.
 *  - The instruction in a delay slot issues alone. A taken branch costs one
 *    more clock after its delay slot issues, however long the branch or the
 *    slot waited, and a target that is not 8-byte aligned issues alone.
 *  - A pair forms from one SU and one VU instruction, in either order, when
 *    the second neither reads nor writes a vector or vector control register
 *    the first writes. A pair waits as one instruction.
 *
 * The rules are those of the n64brew wiki's "RSP CPU Pipeline" page and of
 * the ares emulator (ares/n64/rsp, ISC licence, checked against a console
 * with random instruction streams by its authors); SGI's RSP Programmer's
 * Guide gives microcode authors the same ones. Where the page leaves a
 * detail open this follows ares: which instructions count as loads and
 * stores, the vector control registers each compute touches, the pairs a
 * misread register field forbids, a stale load still holding back a reader
 * after a bypassed write to the same register, and a taken branch's extra
 * clock counting toward a wait at the target.
 *
 * How long an SP DMA takes, and with it the time an RSP program spends
 * waiting on SP_DMA_BUSY, belongs to the device, not the pipeline:
 * ri/rdram_bus.h. Not modelled: that DMEM and IMEM have one port, which a DMA
 * shares with the program.
 *
 * Both RSPs charge time through rsp_timing_account, so they agree by
 * construction. The state is the issue history of the last three clocks
 * (struct rsp_pipeline_state) and nothing else, never where a budget ran
 * out: clocks an instruction could not finish waiting in are simply clocks
 * that passed. A compiler can therefore key a block by that state and add
 * up its cost once (rsp_timing_cost). */

#ifdef __cplusplus
extern "C" {
#endif

/* Everything lives in this header so each RSP plugin, and every test that
 * builds one, gets the same model without a link dependency. */
#if defined(__GNUC__)
#define RSP_TIMING_FN static __inline__ __attribute__((unused))
#elif defined(_MSC_VER)
#define RSP_TIMING_FN static __inline
#else
#define RSP_TIMING_FN static
#endif

enum
{
   RSP_TIMING_LOAD       = 1 << 0,
   RSP_TIMING_STORE      = 1 << 1,
   RSP_TIMING_BRANCH     = 1 << 2,  /* the next instruction issues alone */
   RSP_TIMING_VECTOR     = 1 << 3,  /* issues in the VU; everything else in the SU */
   RSP_TIMING_VNOP_GROUP = 1 << 4,
   /* BREAK, MTC0 and the semaphore's test-and-set MFC0: what a private run
    * (rsp_plugin_functions.runPrivate) must not issue. */
   RSP_TIMING_VISIBLE    = 1 << 5,
   /* MFC0 of SP_STATUS, DMA_FULL or DMA_BUSY: the answer depends on the RSP's
    * clock, so a compiler ends a run it charges in one go here. */
   RSP_TIMING_CLOCK      = 1 << 6
};

/* What the pipeline needs to know about one instruction word. */
struct rsp_timing_op
{
   uint32_t r_use;   /* scalar registers read */
   uint32_t r_def;   /* scalar registers written late (not bypassed) */
   uint32_t v_use;   /* vector registers read */
   uint32_t v_def;   /* vector registers written */
   /* Vector registers named by a field the instruction does not really
    * use. They only forbid some pairs (rsp_timing_can_pair). */
   uint32_t v_fake;
   uint8_t  vc_use;  /* vector control registers: bit 0 VCO, 1 VCC, 2 VCE */
   uint8_t  vc_def;
   uint8_t  flags;
};

/* What one issue asks of the pipeline and leaves in it: an instruction
 * alone, or a pair as one. */
struct rsp_timing_issue
{
   uint32_t r_use, r_def, v_use, v_def;
   uint32_t flags;
};

/* A decode cached by IMEM word index, valid while both words match. A
 * zeroed entry is the decode of two zero words.
 *
 * It also remembers the last issue from here. What an instruction costs
 * and leaves behind depends only on the pipeline state it finds and on the
 * branch it may be the delay slot of, and code in a loop finds the same
 * state every pass, so most charges are a comparison and a copy. */
struct rsp_timing_decoded
{
   uint32_t word, next;
   struct rsp_timing_issue alone;
   struct rsp_timing_issue paired;   /* with the word after it, when `pairs` */
   uint32_t pairs;
   uint32_t charge;                  /* clocks the remembered issue cost, plus one; 0: none */
   uint32_t branch;                  /* rsp_timing_branch_key of that issue */
   uint32_t visible;                 /* which of RSP_TIMING_VISIBLE and RSP_TIMING_CLOCK it had */
   struct rsp_pipeline_state from, to;
};

/* The pipeline itself is `state`, the form the plugins exchange and the
 * savestate keeps; all zero is an idle pipeline with an empty cache. It is
 * only ever changed field by field from zeroed storage, so two equal states
 * are equal bytes. */
struct rsp_timing
{
   struct rsp_pipeline_state state;
   struct rsp_timing_decoded cache[1024];
};

enum rsp_timing_result
{
   RSP_TIMING_ISSUE = 0,  /* charged; execute the instruction */
   RSP_TIMING_WAIT,       /* the budget ran out first; all of it is spent */
   RSP_TIMING_BARRIER     /* private run: stop before this instruction */
};

/* Which fields of an instruction word name registers the pipeline tracks. */
enum
{
   RSP_TIMING_USE_RS     = 1 << 0,   /* scalar read, bits 25:21 */
   RSP_TIMING_USE_RT     = 1 << 1,   /* scalar read, bits 20:16 */
   RSP_TIMING_DEF_RT     = 1 << 2,   /* late scalar write, bits 20:16 */
   RSP_TIMING_VUSE_VS    = 1 << 3,   /* vector read, bits 15:11 */
   RSP_TIMING_VUSE_VT    = 1 << 4,   /* vector read, bits 20:16 */
   RSP_TIMING_VDEF_VD    = 1 << 5,   /* vector write, bits 10:6 */
   RSP_TIMING_VDEF_VS    = 1 << 6,   /* vector write, bits 15:11 */
   RSP_TIMING_VDEF_VT    = 1 << 7,   /* vector write, bits 20:16 */
   RSP_TIMING_VT_GROUP   = 1 << 8,   /* VT stands for its group of eight (LTV, STV) */
   RSP_TIMING_VFAKE_VS   = 1 << 9,   /* bits 15:11 misread as a vector register */
   RSP_TIMING_VFAKE_VD   = 1 << 10,  /* bits 10:6 misread as a vector register */
   RSP_TIMING_VCUSE_RD   = 1 << 11,  /* vector control read, bits 12:11 */
   RSP_TIMING_VCDEF_RD   = 1 << 12,  /* vector control write, bits 12:11 */
   RSP_TIMING_SEMAPHORE  = 1 << 13   /* visible when bits 14:11 name SP_SEMAPHORE */
};

/* One row of the tables below: everything about an opcode's timing that
 * does not depend on its register numbers. */
struct rsp_timing_class
{
   uint16_t fields;
   uint8_t  flags;
   uint8_t  vc;      /* vector control registers a compute reads and writes */
};

/* Clocks from an instruction's issue to the first clock a reader of its
 * result can issue, and from a load to the store it holds back. */
enum
{
   RSP_TIMING_SCALAR_LATENCY = 3,
   RSP_TIMING_VECTOR_LATENCY = 4,
   RSP_TIMING_LOAD_TO_STORE  = 2
};

/* The opcode tables. These rows and rsp_timing_can_pair are the whole
 * per-instruction input of the model; a compiler can read them directly.
 * Results of scalar computes and link registers are bypassed, so they have
 * no row entry: only late writes are tracked. */
#define T_NONE    { 0, 0, 0 }
#define T_RS      { RSP_TIMING_USE_RS, 0, 0 }
#define T_RT      { RSP_TIMING_USE_RT, 0, 0 }
#define T_RS_RT   { RSP_TIMING_USE_RS | RSP_TIMING_USE_RT, 0, 0 }
#define T_JUMP    { 0, RSP_TIMING_BRANCH, 0 }
#define T_BR_RS   { RSP_TIMING_USE_RS, RSP_TIMING_BRANCH, 0 }
#define T_BR_2    { RSP_TIMING_USE_RS | RSP_TIMING_USE_RT, RSP_TIMING_BRANCH, 0 }
#define T_BREAK   { 0, RSP_TIMING_BRANCH | RSP_TIMING_VISIBLE, 0 }
#define T_LOAD    { RSP_TIMING_USE_RS | RSP_TIMING_DEF_RT, RSP_TIMING_LOAD, 0 }
#define T_STORE   { RSP_TIMING_USE_RS | RSP_TIMING_USE_RT, RSP_TIMING_STORE, 0 }
#define T_MOVE    (RSP_TIMING_LOAD | RSP_TIMING_STORE)
#define T_MFC0    { RSP_TIMING_DEF_RT | RSP_TIMING_SEMAPHORE, T_MOVE, 0 }
#define T_MTC0    { RSP_TIMING_USE_RT, T_MOVE | RSP_TIMING_VISIBLE, 0 }
#define T_MFC2    { RSP_TIMING_DEF_RT | RSP_TIMING_VUSE_VS, T_MOVE, 0 }
#define T_CFC2    { RSP_TIMING_DEF_RT | RSP_TIMING_VCUSE_RD, T_MOVE, 0 }
#define T_MTC2    { RSP_TIMING_USE_RT | RSP_TIMING_VDEF_VS, T_MOVE | RSP_TIMING_VNOP_GROUP, 0 }
#define T_CTC2    { RSP_TIMING_USE_RT | RSP_TIMING_VCDEF_RD, T_MOVE, 0 }
#define T_VLOAD   { RSP_TIMING_USE_RS | RSP_TIMING_VDEF_VT, RSP_TIMING_LOAD, 0 }
#define T_LTV     { RSP_TIMING_USE_RS | RSP_TIMING_VDEF_VT | RSP_TIMING_VT_GROUP, \
                    RSP_TIMING_LOAD | RSP_TIMING_VNOP_GROUP, 0 }
#define T_VSTORE  { RSP_TIMING_USE_RS | RSP_TIMING_VUSE_VT, RSP_TIMING_STORE, 0 }
#define T_STV     { RSP_TIMING_USE_RS | RSP_TIMING_VUSE_VT | RSP_TIMING_VT_GROUP, RSP_TIMING_STORE, 0 }
/* Vector computes: three-operand with the control registers it touches,
 * VT only, result only, no registers, the divide family, VNOP. */
#define T_V3(vc)  { RSP_TIMING_VDEF_VD | RSP_TIMING_VUSE_VS | RSP_TIMING_VUSE_VT, RSP_TIMING_VECTOR, vc }
#define T_V       T_V3(0)
#define T_V_VT    { RSP_TIMING_VDEF_VD | RSP_TIMING_VUSE_VT, RSP_TIMING_VECTOR, 0 }
#define T_V_OUT   { RSP_TIMING_VDEF_VD, RSP_TIMING_VECTOR, 0 }
#define T_V_NONE  { 0, RSP_TIMING_VECTOR, 0 }
#define T_V_DIV   { RSP_TIMING_VDEF_VD | RSP_TIMING_VFAKE_VS | RSP_TIMING_VUSE_VT, RSP_TIMING_VECTOR, 0 }
#define T_VNOP    { RSP_TIMING_VFAKE_VD, RSP_TIMING_VECTOR | RSP_TIMING_VNOP_GROUP, 0 }

/* By bits 31:26. SPECIAL, REGIMM, COP0, COP2, LWC2 and SWC2 have their own
 * tables. */
static const struct rsp_timing_class rsp_timing_primary[64] = {
   /* 00 */ T_NONE,  T_NONE,  T_JUMP,  T_JUMP,  T_BR_2,  T_BR_2,  T_BR_RS, T_BR_RS, /* J JAL BEQ BNE BLEZ BGTZ */
   /* 08 */ T_RS,    T_RS,    T_RS,    T_RS,    T_RS,    T_RS,    T_RS,    T_NONE,  /* ADDI..XORI, LUI */
   /* 10 */ T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,
   /* 18 */ T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,
   /* 20 */ T_LOAD,  T_LOAD,  T_NONE,  T_LOAD,  T_LOAD,  T_LOAD,  T_NONE,  T_LOAD,  /* LB LH LW LBU LHU LWU */
   /* 28 */ T_STORE, T_STORE, T_NONE,  T_STORE, T_NONE,  T_NONE,  T_NONE,  T_NONE,  /* SB SH SW */
   /* 30 */ T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,
   /* 38 */ T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE
};

/* SPECIAL, by bits 5:0. */
static const struct rsp_timing_class rsp_timing_special[64] = {
   /* 00 */ T_RT,    T_NONE,  T_RT,    T_RT,    T_RS_RT, T_NONE,  T_RS_RT, T_RS_RT, /* SLL SRL SRA SLLV SRLV SRAV */
   /* 08 */ T_BR_RS, T_BR_RS, T_NONE,  T_NONE,  T_NONE,  T_BREAK, T_NONE,  T_NONE,  /* JR JALR BREAK */
   /* 10 */ T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,
   /* 18 */ T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,
   /* 20 */ T_RS_RT, T_RS_RT, T_RS_RT, T_RS_RT, T_RS_RT, T_RS_RT, T_RS_RT, T_RS_RT, /* ADD..NOR */
   /* 28 */ T_NONE,  T_NONE,  T_RS_RT, T_RS_RT, T_NONE,  T_NONE,  T_NONE,  T_NONE,  /* SLT SLTU */
   /* 30 */ T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,
   /* 38 */ T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE
};

/* REGIMM, by bits 20:16. */
static const struct rsp_timing_class rsp_timing_regimm[32] = {
   /* 00 */ T_BR_RS, T_BR_RS, T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  /* BLTZ BGEZ */
   /* 08 */ T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,
   /* 10 */ T_BR_RS, T_BR_RS, T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  /* BLTZAL BGEZAL */
   /* 18 */ T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE,  T_NONE
};

/* COP0 and the COP2 moves, by bits 25:21 (below 0x10 for COP2). */
static const struct rsp_timing_class rsp_timing_cop0[8] = {
   T_MFC0, T_NONE, T_NONE, T_NONE, T_MTC0, T_NONE, T_NONE, T_NONE
};
static const struct rsp_timing_class rsp_timing_cop2[8] = {
   T_MFC2, T_NONE, T_CFC2, T_NONE, T_MTC2, T_NONE, T_CTC2, T_NONE
};

/* Vector computes (COP2 with bit 25 set), by bits 5:0. VCO is bit 0 of the
 * control mask, VCC bit 1, VCE bit 2. */
static const struct rsp_timing_class rsp_timing_vector[64] = {
   /* 00 */ T_V,      T_V,      T_V_VT,   T_V,      T_V,      T_V,      T_V,      T_V,      /* VMULF VMULU VRNDP VMULQ VMUDL VMUDM VMUDN VMUDH */
   /* 08 */ T_V,      T_V,      T_V_VT,   T_V_OUT,  T_V,      T_V,      T_V,      T_V,      /* VMACF VMACU VRNDN VMACQ VMADL VMADM VMADN VMADH */
   /* 10 */ T_V3(1),  T_V3(1),  T_V_NONE, T_V3(1),  T_V3(1),  T_V3(1),  T_V_NONE, T_V_NONE, /* VADD VSUB - VABS VADDC VSUBC */
   /* 18 */ T_V_NONE, T_V_NONE, T_V_NONE, T_V_NONE, T_V_NONE, T_V_OUT,  T_V_NONE, T_V_NONE, /* VSAR at 1d */
   /* 20 */ T_V3(3),  T_V3(3),  T_V3(3),  T_V3(3),  T_V3(7),  T_V3(7),  T_V3(7),  T_V3(3),  /* VLT VEQ VNE VGE VCL VCH VCR VMRG */
   /* 28 */ T_V,      T_V,      T_V,      T_V,      T_V,      T_V,      T_V_NONE, T_V_NONE, /* VAND VNAND VOR VNOR VXOR VNXOR */
   /* 30 */ T_V_DIV,  T_V_DIV,  T_V_DIV,  T_V_DIV,  T_V_DIV,  T_V_DIV,  T_V_DIV,  T_VNOP,   /* VRCP VRCPL VRCPH VMOV VRSQ VRSQL VRSQH VNOP */
   /* 38 */ T_V_NONE, T_V_NONE, T_V_NONE, T_V_NONE, T_V_NONE, T_V_NONE, T_V_NONE, T_V_NONE
};

/* LWC2 and SWC2, by bits 15:11. */
static const struct rsp_timing_class rsp_timing_lwc2[16] = {
   /* 00 */ T_VLOAD,  T_VLOAD,  T_VLOAD,  T_VLOAD,  T_VLOAD,  T_VLOAD,  T_VLOAD,  T_VLOAD,  /* LBV LSV LLV LDV LQV LRV LPV LUV */
   /* 08 */ T_VLOAD,  T_VLOAD,  T_NONE,   T_LTV,    T_NONE,   T_NONE,   T_NONE,   T_NONE    /* LHV LFV - LTV */
};
static const struct rsp_timing_class rsp_timing_swc2[16] = {
   /* 00 */ T_VSTORE, T_VSTORE, T_VSTORE, T_VSTORE, T_VSTORE, T_VSTORE, T_VSTORE, T_VSTORE, /* SBV SSV SLV SDV SQV SRV SPV SUV */
   /* 08 */ T_VSTORE, T_VSTORE, T_VSTORE, T_STV,    T_NONE,   T_NONE,   T_NONE,   T_NONE    /* SHV SFV SWV STV */
};

#undef T_NONE
#undef T_RS
#undef T_RT
#undef T_RS_RT
#undef T_JUMP
#undef T_BR_RS
#undef T_BR_2
#undef T_BREAK
#undef T_LOAD
#undef T_STORE
#undef T_MOVE
#undef T_MFC0
#undef T_MTC0
#undef T_MFC2
#undef T_CFC2
#undef T_MTC2
#undef T_CTC2
#undef T_VLOAD
#undef T_LTV
#undef T_VSTORE
#undef T_STV
#undef T_V3
#undef T_V
#undef T_V_VT
#undef T_V_OUT
#undef T_V_NONE
#undef T_V_DIV
#undef T_VNOP

/* The table row for an instruction word. */
RSP_TIMING_FN const struct rsp_timing_class *rsp_timing_classify(uint32_t word)
{
   static const struct rsp_timing_class none = { 0, 0, 0 };
   const unsigned rs = (word >> 21) & 31, rt = (word >> 16) & 31, rd = (word >> 11) & 31;

   switch (word >> 26)
   {
   case 0x00: return &rsp_timing_special[word & 63];
   case 0x01: return &rsp_timing_regimm[rt];
   case 0x10: return rs < 8 ? &rsp_timing_cop0[rs] : &none;
   case 0x12: return rs >= 16 ? &rsp_timing_vector[word & 63] : rs < 8 ? &rsp_timing_cop2[rs] : &none;
   case 0x32: return rd < 16 ? &rsp_timing_lwc2[rd] : &none;
   case 0x3a: return rd < 16 ? &rsp_timing_swc2[rd] : &none;
   default:   return &rsp_timing_primary[word >> 26];
   }
}

/* A table row applied to the word's register fields. */
RSP_TIMING_FN void rsp_timing_decode(uint32_t word, struct rsp_timing_op *op)
{
   const struct rsp_timing_class *row = rsp_timing_classify(word);
   const unsigned fields = row->fields;
   const unsigned rs = (word >> 21) & 31, rt = (word >> 16) & 31;
   const unsigned rd = (word >> 11) & 31, sa = (word >> 6) & 31;
   const uint32_t vt = (fields & RSP_TIMING_VT_GROUP) ? UINT32_C(0xff) << (rt & ~7u) : UINT32_C(1) << rt;

   memset(op, 0, sizeof(*op));
   if (fields & RSP_TIMING_USE_RS)   op->r_use |= UINT32_C(1) << rs;
   if (fields & RSP_TIMING_USE_RT)   op->r_use |= UINT32_C(1) << rt;
   if (fields & RSP_TIMING_DEF_RT)   op->r_def |= UINT32_C(1) << rt;
   if (fields & RSP_TIMING_VUSE_VS)  op->v_use |= UINT32_C(1) << rd;
   if (fields & RSP_TIMING_VUSE_VT)  op->v_use |= vt;
   if (fields & RSP_TIMING_VDEF_VD)  op->v_def |= UINT32_C(1) << sa;
   if (fields & RSP_TIMING_VDEF_VS)  op->v_def |= UINT32_C(1) << rd;
   if (fields & RSP_TIMING_VDEF_VT)  op->v_def |= vt;
   if (fields & RSP_TIMING_VFAKE_VS) op->v_fake |= UINT32_C(1) << rd;
   if (fields & RSP_TIMING_VFAKE_VD) op->v_fake |= UINT32_C(1) << sa;
   op->vc_use = op->vc_def = row->vc;
   if (fields & RSP_TIMING_VCUSE_RD) op->vc_use |= (uint8_t)(1 << (rd & 3));
   if (fields & RSP_TIMING_VCDEF_RD) op->vc_def |= (uint8_t)(1 << (rd & 3));
   op->flags = row->flags;
   if ((fields & RSP_TIMING_SEMAPHORE) && (rd & 15) == 7)
      op->flags |= RSP_TIMING_VISIBLE;
   if ((fields & RSP_TIMING_SEMAPHORE) && (rd & 15) >= 4 && (rd & 15) <= 6)
      op->flags |= RSP_TIMING_CLOCK;
   /* Register zero is never written, so it never holds anything back. */
   op->r_use &= ~UINT32_C(1);
   op->r_def &= ~UINT32_C(1);
}

/* Whether `second`, the word after `first`, issues in the same clock. */
RSP_TIMING_FN int rsp_timing_can_pair(const struct rsp_timing_op *first, const struct rsp_timing_op *second)
{
   if (!((first->flags ^ second->flags) & RSP_TIMING_VECTOR))
      return 0;
   if (first->v_def & (second->v_use | second->v_def))
      return 0;
   if (first->vc_def & (second->vc_use | second->vc_def))
      return 0;
   /* MTC2 and LTV ahead of a VNOP, or anything ahead of a compute that
    * misreads a field as a register. */
   if (((first->flags | ~second->flags) & RSP_TIMING_VNOP_GROUP) && (first->v_def & second->v_fake))
      return 0;
   return 1;
}

RSP_TIMING_FN void rsp_timing_reset(struct rsp_timing *t)
{
   memset(t, 0, sizeof(*t));
}

RSP_TIMING_FN void rsp_timing_fill(struct rsp_timing_decoded *entry, uint32_t word, uint32_t next)
{
   struct rsp_timing_op first, second;

   rsp_timing_decode(word, &first);
   rsp_timing_decode(next, &second);
   entry->word = word;
   entry->next = next;
   entry->alone.r_use = first.r_use;
   entry->alone.r_def = first.r_def;
   entry->alone.v_use = first.v_use;
   entry->alone.v_def = first.v_def;
   entry->alone.flags = first.flags;
   /* A branch issues without the word behind it: its delay slot. */
   entry->pairs = !(first.flags & RSP_TIMING_BRANCH) && rsp_timing_can_pair(&first, &second);
   entry->paired.r_use = first.r_use | second.r_use;
   entry->paired.r_def = first.r_def | second.r_def;
   entry->paired.v_use = first.v_use | second.v_use;
   entry->paired.v_def = first.v_def | second.v_def;
   entry->paired.flags = (uint32_t)first.flags | second.flags;
   entry->charge = 0;
}

/* The part of a delay slot's branch that the pipeline sees. */
RSP_TIMING_FN uint32_t rsp_timing_branch_key(int taken, uint32_t target)
{
   return taken ? 1u + ((target >> 2) & 1u) : 0u;
}

RSP_TIMING_FN void rsp_timing_remember(struct rsp_timing_decoded *entry, const struct rsp_pipeline_state *from,
      const struct rsp_pipeline_state *to, unsigned clocks, uint32_t branch, uint32_t visible)
{
   memcpy(&entry->from, from, sizeof(*from));
   memcpy(&entry->to, to, sizeof(*to));
   entry->charge = clocks + 1;
   entry->branch = branch;
   entry->visible = visible;
}

RSP_TIMING_FN struct rsp_timing_decoded *rsp_timing_lookup(struct rsp_timing *t, const uint32_t *imem,
      unsigned pc)
{
   const unsigned index = (pc & 0xffc) >> 2;
   struct rsp_timing_decoded *entry = &t->cache[index];
   const uint32_t word = imem[index], next = imem[(index + 1) & 1023];

   if (entry->word != word || entry->next != next)
      rsp_timing_fill(entry, word, next);
   return entry;
}

/* Lets `clocks` pass without an issue: the history ages by that much. */
RSP_TIMING_FN void rsp_timing_idle(struct rsp_timing *t, unsigned *credit, unsigned clocks)
{
   struct rsp_pipeline_state *s = &t->state;

   if (!clocks)
      return;
   s->vr_write[2] = clocks == 1 ? s->vr_write[1] : clocks == 2 ? s->vr_write[0] : 0;
   s->vr_write[1] = clocks == 1 ? s->vr_write[0] : 0;
   s->vr_write[0] = 0;
   s->gpr_write[1] = clocks == 1 ? s->gpr_write[0] : 0;
   s->gpr_write[0] = 0;
   s->load[1] = clocks == 1 ? s->load[0] : 0;
   s->load[0] = 0;
   s->bubble = 0;
   *credit -= clocks;
}

/* Charges the instruction at `pc` against `*credit` clocks, immediately
 * before it executes. `taken` says it is the delay slot of a taken branch
 * to `target`. When the instruction and the word after it form a pair this
 * charges both, and the call for the second half costs nothing; a pair is
 * never split by a budget or by a private run's barrier. */
RSP_TIMING_FN int rsp_timing_account(struct rsp_timing *t, const uint32_t *imem, unsigned pc,
      unsigned *credit, int taken, uint32_t target, int private_only)
{
   struct rsp_pipeline_state *s = &t->state;
   struct rsp_timing_decoded *entry = rsp_timing_lookup(t, imem, pc);
   const uint32_t branch = rsp_timing_branch_key(taken, target);
   const struct rsp_timing_issue *issue;
   struct rsp_pipeline_state from;
   unsigned wait;

   /* The same issue as last time from here, when the budget covers it. */
   if (entry->charge && entry->branch == branch && *credit >= entry->charge - 1 &&
       !(private_only && (entry->visible & RSP_TIMING_VISIBLE)) && !memcmp(&entry->from, s, sizeof(*s)))
   {
      *credit -= entry->charge - 1;
      memcpy(s, &entry->to, sizeof(*s));
      return RSP_TIMING_ISSUE;
   }

   memcpy(&from, s, sizeof(from));
   if (s->paired)
   {
      s->paired = 0;
      rsp_timing_remember(entry, &from, s, 0, branch, 0);
      return RSP_TIMING_ISSUE;
   }

   issue = (entry->pairs && !s->single_issue) ? &entry->paired : &entry->alone;

   /* A taken branch's extra clock is a clock like any other: it counts
    * toward whatever else the instruction waits for. */
   wait = s->bubble;
   if ((issue->r_use & (s->gpr_write[0] | s->gpr_write[1])) |
       (issue->v_use & (s->vr_write[0] | s->vr_write[1] | s->vr_write[2])))
   {
      const unsigned scalar = (issue->r_use & s->gpr_write[0]) ? RSP_TIMING_SCALAR_LATENCY - 1 :
                              (issue->r_use & s->gpr_write[1]) ? RSP_TIMING_SCALAR_LATENCY - 2 : 0;
      const unsigned vector = (issue->v_use & s->vr_write[0]) ? RSP_TIMING_VECTOR_LATENCY - 1 :
                              (issue->v_use & s->vr_write[1]) ? RSP_TIMING_VECTOR_LATENCY - 2 :
                              (issue->v_use & s->vr_write[2]) ? RSP_TIMING_VECTOR_LATENCY - 3 : 0;
      if (scalar > wait) wait = scalar;
      if (vector > wait) wait = vector;
   }
   if (issue->flags & RSP_TIMING_STORE)
   {
      /* A load RSP_TIMING_LOAD_TO_STORE clocks ahead of the issue moves it
       * one clock on, where the load after that one may do the same. */
      if (wait == 0 && s->load[1]) wait = 1;
      if (wait == 1 && s->load[0]) wait = 2;
   }

   if (private_only && (issue->flags & RSP_TIMING_VISIBLE))
   {
      /* Spend the wait, so the stopped instruction is one clock away
       * whenever the budget did not run out first. */
      rsp_timing_idle(t, credit, wait < *credit ? wait : *credit);
      return RSP_TIMING_BARRIER;
   }
   if (*credit <= wait)
   {
      rsp_timing_idle(t, credit, *credit);
      return RSP_TIMING_WAIT;
   }
   *credit -= wait + 1;

   /* The history as the clock after the issue finds it. A register keeps
    * only its newest write. */
   s->vr_write[2] = (wait == 0 ? s->vr_write[1] : wait == 1 ? s->vr_write[0] : 0) & ~issue->v_def;
   s->vr_write[1] = (wait == 0 ? s->vr_write[0] : 0) & ~issue->v_def;
   s->vr_write[0] = issue->v_def;
   s->gpr_write[1] = (wait == 0 ? s->gpr_write[0] : 0) & ~issue->r_def;
   s->gpr_write[0] = issue->r_def;
   s->load[1] = wait == 0 ? s->load[0] : 0;
   s->load[0] = (issue->flags & RSP_TIMING_LOAD) != 0;
   s->paired = issue == &entry->paired;
   s->single_issue = (issue->flags & RSP_TIMING_BRANCH) || branch == 2;
   s->bubble = branch != 0;
   rsp_timing_remember(entry, &from, s, wait + 1, branch, issue->flags & (RSP_TIMING_VISIBLE | RSP_TIMING_CLOCK));
   return RSP_TIMING_ISSUE;
}

/* The clocks the instruction at `pc` takes from the state in `t`, which
 * advances past it. With rsp_timing_import this is the static cost of a
 * block for a compiler that keys its blocks by pipeline entry state. */
RSP_TIMING_FN unsigned rsp_timing_cost(struct rsp_timing *t, const uint32_t *imem, unsigned pc,
      int taken, uint32_t target)
{
   unsigned credit = ~0u;

   rsp_timing_account(t, imem, pc, &credit, taken, target, 0);
   return ~0u - credit;
}

/* The state in the form both plugins and the savestate share. */
RSP_TIMING_FN void rsp_timing_export(const struct rsp_timing *t, struct rsp_pipeline_state *out)
{
   const struct rsp_pipeline_state *s = &t->state;

   /* Field by field into zeroed storage: the result compares bytewise. */
   memset(out, 0, sizeof(*out));
   out->gpr_write[0] = s->gpr_write[0];
   out->gpr_write[1] = s->gpr_write[1];
   out->vr_write[0] = s->vr_write[0];
   out->vr_write[1] = s->vr_write[1];
   out->vr_write[2] = s->vr_write[2];
   out->load[0] = s->load[0];
   out->load[1] = s->load[1];
   out->single_issue = s->single_issue;
   out->bubble = s->bubble;
   out->paired = s->paired;
}

/* Replaces the history, in the form rsp_timing_account keeps it whatever
 * the source held; the decode cache stays, it only mirrors IMEM. */
RSP_TIMING_FN void rsp_timing_import(struct rsp_timing *t, const struct rsp_pipeline_state *in)
{
   struct rsp_pipeline_state *s = &t->state;

   memset(s, 0, sizeof(*s));
   s->gpr_write[0] = in->gpr_write[0] & ~UINT32_C(1);
   s->gpr_write[1] = in->gpr_write[1] & ~UINT32_C(1) & ~s->gpr_write[0];
   s->vr_write[0] = in->vr_write[0];
   s->vr_write[1] = in->vr_write[1] & ~s->vr_write[0];
   s->vr_write[2] = in->vr_write[2] & ~(s->vr_write[0] | s->vr_write[1]);
   s->load[0] = in->load[0] != 0;
   s->load[1] = in->load[1] != 0;
   s->single_issue = in->single_issue != 0;
   s->bubble = in->bubble != 0;
   s->paired = in->paired != 0;
}

#ifdef __cplusplus
}
#endif

#endif
