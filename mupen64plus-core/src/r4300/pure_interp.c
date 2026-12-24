/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - pure_interp.c                                           *
 *   Mupen64Plus homepage: http://code.google.com/p/mupen64plus/           *
 *   Copyright (C) 2015 Nebuleon <nebuleon.fumika@gmail.com>               *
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

#define __STDC_FORMAT_MACROS
#ifdef _MSC_VER
#define PRIx32 "x"
#define PRIX32 "X"
#else
#include <inttypes.h>
#endif

#include "api/callbacks.h"
#include "api/debugger.h"
#include "api/m64p_types.h"
#include "cached_interp.h"
#include "cp0_private.h"
#include "cp1_private.h"
#include "cpu_time_model.h"
#include "exception.h"
#include "idle_yield.h"
#include "bjit/bjit.h"
#include "interrupt.h"
#include "main/device.h"
#include "main/main.h"
#include "memory/memory.h"
#include "osal/preproc.h"
#include "r4300.h"
#include "tlb.h"

#ifdef DBG
#include "debugger/dbg_debugger.h"
#include "debugger/dbg_types.h"
#endif

static struct precomp_instr interp_PC;

/* Set for one step by pure_interpreter_step_charged: the block JIT has
 * reported the instruction at PC to the cost model already. */
static int already_charged;

static void InterpretOpcode(void);

/* The address of the instruction after the running branch's delay slot: the
 * branch's target, or the next instruction when it is not taken. */
static uint32_t after_slot;

/* A branch in the delay slot of another branch. The CPU fetches one
 * instruction behind the first branch, so the first branch's target is the
 * second one's delay slot, and the second one's offset and link count from
 * there (n64-systemtest jumps "JAL: Within delay slot of J", "BEQ: Within
 * delay slot of J"). The second branch computes its result as if it stood in
 * front of that slot and leaves it here; the first one, whose slot it was, then
 * runs the slot. That one can be a branch again, without end. */
static struct { uint32_t address, slot, next; int waiting, runs_slot; } slot_branch;

/* Moves PC for the operands of a branch in a slot. A cleared delay_slot tells
 * the first branch that its slot has jumped, as for ERET. Returns 1 when the
 * branch raised an exception instead. */
static int enter_branch_in_slot(int cop1)
{
   if (cop1 && check_cop1_unusable())
      return 1;
   cp0_update_count();
   slot_branch.address = interp_PC.addr;
   slot_branch.slot = after_slot;
   slot_branch.waiting = 1;
   interp_PC.addr = after_slot - 4;
   last_addr = interp_PC.addr;
   g_dev.r4300.delay_slot = 0;
   return 0;
}

static void finish_branches_in_slots(void)
{
   unsigned chain = 0;

   while (slot_branch.waiting)
   {
      const uint32_t address = slot_branch.address, slot = slot_branch.slot, next = slot_branch.next;
      const uint32_t status_before = g_cp0_regs[CP0_STATUS_REG];
      const int runs_slot = slot_branch.runs_slot;

      slot_branch.waiting = 0;
      if (runs_slot)
      {
         int jumped;
         /* Interrupts are taken between branches. In a longer chain, which may
          * never end, one is taken at a slot, as the CPU does: it returns to
          * the branch before that slot. */
         if (++chain > 8 && (int)(g_cp0_regs[CP0_COUNT_REG] - next_interrupt) >= 0)
         {
            interp_PC.addr = address;
            return;
         }
         after_slot = next;
         interp_PC.addr = slot;
         g_dev.r4300.delay_slot = 1;
         if (slot & 3)
            address_error_exception((uint64_t)(int64_t)(int32_t)slot, 2);
         else
            InterpretOpcode();
         cp0_update_count();
         jumped = !g_dev.r4300.delay_slot;
         g_dev.r4300.delay_slot = 0;
         if (skip_jump)
         {
            exception_in_moved_slot(address, slot, status_before);
            return;
         }
         if (jumped)
            continue;   /* one more branch, or ERET */
      }
      interp_PC.addr = next;
      if (!runs_slot)
         cp0_update_count();
      if (next & 3)
         address_error_exception((uint64_t)(int64_t)(int32_t)next, 2);
   }
}

#define PCADDR interp_PC.addr
#define ADD_TO_PC(x) interp_PC.addr += x*4;
#define DECLARE_INSTRUCTION(name) static void name(uint32_t op)
#define DECLARE_JUMP(name, destination, condition, link, likely, cop1) \
   static void name(uint32_t op) \
   { \
      const int in_slot = g_dev.r4300.delay_slot; \
      const int refused = in_slot && enter_branch_in_slot(cop1); \
      const int take_jump = (condition); \
      const uint32_t jump_target = (destination); \
      int64_t *link_register = (link); \
      if (refused || (cop1 && check_cop1_unusable())) return; \
      if (link_register != &reg[0]) \
      { \
          *link_register = SE32(interp_PC.addr + 8); \
      } \
      if (in_slot) \
      { \
        slot_branch.runs_slot = !likely || take_jump; \
        slot_branch.next = take_jump ? jump_target : interp_PC.addr + 8; \
        return; \
      } \
      if (!likely || take_jump) \
      { \
        int slot_jumped; \
        after_slot = take_jump ? jump_target : interp_PC.addr + 8; \
        interp_PC.addr += 4; \
        g_dev.r4300.delay_slot=1; \
        InterpretOpcode(); \
        cp0_update_count(); \
        slot_jumped = !g_dev.r4300.delay_slot; \
        g_dev.r4300.delay_slot=0; \
        if (slot_jumped) \
          finish_branches_in_slots(); \
        else if (take_jump && !skip_jump) \
        { \
          interp_PC.addr = jump_target; \
          if (jump_target & 3) \
            address_error_exception((uint64_t)(int64_t)(int32_t)jump_target, 2); \
        } \
      } \
      else \
      { \
         interp_PC.addr += 8; \
         cp0_update_count(); \
      } \
      last_addr = interp_PC.addr; \
      if ((int)(g_cp0_regs[CP0_COUNT_REG] - next_interrupt) >= 0) gen_interrupt(); \
   } \
   static void name##_IDLE(uint32_t op) \
   { \
      const int take_jump = (condition); \
      int skip; \
      if (cop1 && check_cop1_unusable()) return; \
      if (take_jump && !g_dev.r4300.delay_slot) \
      { \
         cp0_update_count(); \
         skip = next_interrupt - g_cp0_regs[CP0_COUNT_REG]; \
         if (skip > 3) \
         { \
            g_cp0_regs[CP0_COUNT_REG] += (skip & UINT32_C(0xFFFFFFFC)); \
            if (cpu_time_active) cpu_time_idle_skip(skip & UINT32_C(0xFFFFFFFC)); \
         } \
         else name(op); \
      } \
      else name(op); \
   }
#define CHECK_MEMORY()

#define RD_OF(op)      (((op) >> 11) & 0x1F)
#define RS_OF(op)      (((op) >> 21) & 0x1F)
#define RT_OF(op)      (((op) >> 16) & 0x1F)
#define SA_OF(op)      (((op) >>  6) & 0x1F)
#define IMM16S_OF(op)  ((int16_t) (op))
#define IMM16U_OF(op)  ((uint16_t) (op))
#define FD_OF(op)      (((op) >>  6) & 0x1F)
#define FS_OF(op)      (((op) >> 11) & 0x1F)
#define FT_OF(op)      (((op) >> 16) & 0x1F)
#define JUMP_OF(op)    ((op) & UINT32_C(0x3FFFFFF))

/* Determines whether a relative jump in a 16-bit immediate goes back to the
 * same instruction without doing any work in its delay slot. The jump is
 * relative to the instruction in the delay slot, so 1 instruction backwards
 * (-1) goes back to the jump. */
#define IS_RELATIVE_IDLE_LOOP(op, addr) \
	(IMM16S_OF(op) == -1 && *fast_mem_access((addr) + 4) == 0)

/* Determines whether an absolute jump in a 26-bit immediate goes back to the
 * same instruction without doing any work in its delay slot. The jump is
 * in the same 256 MiB segment as the delay slot, so if the jump instruction
 * is at the last address in its segment, it does not jump back to itself. */
#define IS_ABSOLUTE_IDLE_LOOP(op, addr) \
	(JUMP_OF(op) == ((addr) & UINT32_C(0x0FFFFFFF)) >> 2 \
	 && ((addr) & UINT32_C(0x0FFFFFFF)) != UINT32_C(0x0FFFFFFC) \
	 && *fast_mem_access((addr) + 4) == 0)

#define SE8(a) ((int64_t) ((int8_t) (a)))
#define SE16(a) ((int64_t) ((int16_t) (a)))
#define SE32(a) ((int64_t) ((int32_t) (a)))

/* These macros are like those in macros.h, but they parse opcode fields. */
#define rrt reg[RT_OF(op)]
#define rrd reg[RD_OF(op)]
#define rfs FS_OF(op)
#define rrs reg[RS_OF(op)]
#define rsa SA_OF(op)
#define irt reg[RT_OF(op)]
#define ioffset IMM16S_OF(op)
#define iimmediate IMM16S_OF(op)
#define irs reg[RS_OF(op)]
#define ibase reg[RS_OF(op)]
#define jinst_index JUMP_OF(op)
#define lfbase RS_OF(op)
#define lfft FT_OF(op)
#define lfoffset IMM16S_OF(op)
#define cfft FT_OF(op)
#define cffs FS_OF(op)
#define cffd FD_OF(op)

/* 32 bits macros */
#ifdef MSB_FIRST
#define rrt32 *((int32_t*) &reg[RT_OF(op)] + 1)
#define rrd32 *((int32_t*) &reg[RD_OF(op)] + 1)
#define rrs32 *((int32_t*) &reg[RS_OF(op)] + 1)
#define irs32 *((int32_t*) &reg[RS_OF(op)] + 1)
#define irt32 *((int32_t*) &reg[RT_OF(op)] + 1)
#else
#define rrt32 *((int32_t*) &reg[RT_OF(op)])
#define rrd32 *((int32_t*) &reg[RD_OF(op)])
#define rrs32 *((int32_t*) &reg[RS_OF(op)])
#define irs32 *((int32_t*) &reg[RS_OF(op)])
#define irt32 *((int32_t*) &reg[RT_OF(op)])
#endif

/* two functions are defined from the macros above but never used
 * these prototype declarations will prevent a warning */
#if defined(__GNUC__)
  static void JR_IDLE(uint32_t) __attribute__((used));
  static void JALR_IDLE(uint32_t) __attribute__((used));
#endif

#include "mips_instructions.def"

/* The J that closes a yield loop (idle_yield.h): the jump, then the probe,
 * which traces with this interpreter's steps. The block JIT sends this J
 * here; its steps also drop the blocks made from bytes a traced store
 * changes. */
static int yield_step(void)
{
	InterpretOpcode();
	return 1;
}

static void J_YIELD(uint32_t op)
{
	const uint32_t head = interp_PC.addr - 8;
	J(op);
	idle_yield_after_jump(head, r4300_block_jit ? bjit_idle_yield_step : yield_step);
}

void InterpretOpcode(void)
{
	const uint32_t fetch_address = PC->addr;
	const uint32_t *word = fast_mem_access(fetch_address);
	uint32_t op;
	/* A fetch that raised an exception (TLB miss or invalid page) has moved
	 * PC to the vector; execute nothing, or the word at physical address 0
	 * would run as this instruction (or as a branch's delay slot). */
	if (PC->addr != fetch_address)
		return;
	op = *word;
	/* The cost model is told of every instruction before it runs
	 * (cpu_time_model.h), except the one the block JIT reported itself. */
	if (cpu_time_active)
	{
		if (already_charged)
			already_charged = 0;
		else
			cpu_time_instruction(fetch_address, op);
	}
	switch ((op >> 26) & 0x3F) {
	case 0: /* SPECIAL prefix */
		switch (op & 0x3F) {
		case 0: /* SPECIAL opcode 0: SLL */
			if (RD_OF(op) != 0) SLL(op);
			else {
				NOP(0);
				if (is_empty_memory(word) && !g_dev.r4300.delay_slot) {
					cp0_update_count();
					if ((int)(g_cp0_regs[CP0_COUNT_REG] - next_interrupt) >= 0) gen_interrupt();
				}
			}
			break;
		case 2: /* SPECIAL opcode 2: SRL */
			if (RD_OF(op) != 0) SRL(op);
			else                NOP(0);
			break;
		case 3: /* SPECIAL opcode 3: SRA */
			if (RD_OF(op) != 0) SRA(op);
			else                NOP(0);
			break;
		case 4: /* SPECIAL opcode 4: SLLV */
			if (RD_OF(op) != 0) SLLV(op);
			else                NOP(0);
			break;
		case 6: /* SPECIAL opcode 6: SRLV */
			if (RD_OF(op) != 0) SRLV(op);
			else                NOP(0);
			break;
		case 7: /* SPECIAL opcode 7: SRAV */
			if (RD_OF(op) != 0) SRAV(op);
			else                NOP(0);
			break;
		case 8: JR(op); break;
		case 9: /* SPECIAL opcode 9: JALR */
			/* Note: This can omit the check for Rd == 0 because the JALR
			 * function checks for link_register != &reg[0]. If you're
			 * using this as a reference for a JIT, do check Rd == 0 in it. */
			JALR(op);
			break;
		case 12: SYSCALL(op); break;
		case 13: /* SPECIAL opcode 13: BREAK */
			BREAK(op);
			break;
		case 15: SYNC(op); break;
		case 16: /* SPECIAL opcode 16: MFHI */
			if (RD_OF(op) != 0) MFHI(op);
			else                NOP(0);
			break;
		case 17: MTHI(op); break;
		case 18: /* SPECIAL opcode 18: MFLO */
			if (RD_OF(op) != 0) MFLO(op);
			else                NOP(0);
			break;
		case 19: MTLO(op); break;
		case 20: /* SPECIAL opcode 20: DSLLV */
			if (RD_OF(op) != 0) DSLLV(op);
			else                NOP(0);
			break;
		case 22: /* SPECIAL opcode 22: DSRLV */
			if (RD_OF(op) != 0) DSRLV(op);
			else                NOP(0);
			break;
		case 23: /* SPECIAL opcode 23: DSRAV */
			if (RD_OF(op) != 0) DSRAV(op);
			else                NOP(0);
			break;
		case 24: MULT(op); break;
		case 25: MULTU(op); break;
		case 26: DIV(op); break;
		case 27: DIVU(op); break;
		case 28: DMULT(op); break;
		case 29: DMULTU(op); break;
		case 30: DDIV(op); break;
		case 31: DDIVU(op); break;
		case 32: /* SPECIAL opcode 32: ADD */
			ADD(op); /* traps on overflow even into r0 */
			break;
		case 33: /* SPECIAL opcode 33: ADDU */
			if (RD_OF(op) != 0) ADDU(op);
			else                NOP(0);
			break;
		case 34: /* SPECIAL opcode 34: SUB */
			SUB(op); /* traps on overflow even into r0 */
			break;
		case 35: /* SPECIAL opcode 35: SUBU */
			if (RD_OF(op) != 0) SUBU(op);
			else                NOP(0);
			break;
		case 36: /* SPECIAL opcode 36: AND */
			if (RD_OF(op) != 0) AND(op);
			else                NOP(0);
			break;
		case 37: /* SPECIAL opcode 37: OR */
			if (RD_OF(op) != 0) OR(op);
			else                NOP(0);
			break;
		case 38: /* SPECIAL opcode 38: XOR */
			if (RD_OF(op) != 0) XOR(op);
			else                NOP(0);
			break;
		case 39: /* SPECIAL opcode 39: NOR */
			if (RD_OF(op) != 0) NOR(op);
			else                NOP(0);
			break;
		case 42: /* SPECIAL opcode 42: SLT */
			if (RD_OF(op) != 0) SLT(op);
			else                NOP(0);
			break;
		case 43: /* SPECIAL opcode 43: SLTU */
			if (RD_OF(op) != 0) SLTU(op);
			else                NOP(0);
			break;
		case 44: /* SPECIAL opcode 44: DADD */
			DADD(op); /* traps on overflow even into r0 */
			break;
		case 45: /* SPECIAL opcode 45: DADDU */
			if (RD_OF(op) != 0) DADDU(op);
			else                NOP(0);
			break;
		case 46: /* SPECIAL opcode 46: DSUB */
			DSUB(op); /* traps on overflow even into r0 */
			break;
		case 47: /* SPECIAL opcode 47: DSUBU */
			if (RD_OF(op) != 0) DSUBU(op);
			else                NOP(0);
			break;
		case 48: TGE(op); break;
		case 49: TGEU(op); break;
		case 50: TLT(op); break;
		case 51: TLTU(op); break;
		case 52: TEQ(op); break;
		case 54: TNE(op); break;
		case 56: /* SPECIAL opcode 56: DSLL */
			if (RD_OF(op) != 0) DSLL(op);
			else                NOP(0);
			break;
		case 58: /* SPECIAL opcode 58: DSRL */
			if (RD_OF(op) != 0) DSRL(op);
			else                NOP(0);
			break;
		case 59: /* SPECIAL opcode 59: DSRA */
			if (RD_OF(op) != 0) DSRA(op);
			else                NOP(0);
			break;
		case 60: /* SPECIAL opcode 60: DSLL32 */
			if (RD_OF(op) != 0) DSLL32(op);
			else                NOP(0);
			break;
		case 62: /* SPECIAL opcode 62: DSRL32 */
			if (RD_OF(op) != 0) DSRL32(op);
			else                NOP(0);
			break;
		case 63: /* SPECIAL opcode 63: DSRA32 */
			if (RD_OF(op) != 0) DSRA32(op);
			else                NOP(0);
			break;
		default: /* SPECIAL opcodes 1, 5, 10, 11, 14, 21, 40, 41, 53, 55, 57,
		            61: Reserved Instructions */
			RESERVED(op);
			break;
		} /* switch (op & 0x3F) for the SPECIAL prefix */
		break;
	case 1: /* REGIMM prefix */
		switch ((op >> 16) & 0x1F) {
		case 0: /* REGIMM opcode 0: BLTZ */
			if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BLTZ_IDLE(op);
			else                                     BLTZ(op);
			break;
		case 1: /* REGIMM opcode 1: BGEZ */
			if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BGEZ_IDLE(op);
			else                                     BGEZ(op);
			break;
		case 2: /* REGIMM opcode 2: BLTZL */
			if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BLTZL_IDLE(op);
			else                                     BLTZL(op);
			break;
		case 3: /* REGIMM opcode 3: BGEZL */
			if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BGEZL_IDLE(op);
			else                                     BGEZL(op);
			break;
		case 8: TGEI(op); break;
		case 9: TGEIU(op); break;
		case 10: TLTI(op); break;
		case 11: TLTIU(op); break;
		case 12: TEQI(op); break;
		case 14: TNEI(op); break;
		case 16: /* REGIMM opcode 16: BLTZAL */
			if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BLTZAL_IDLE(op);
			else                                     BLTZAL(op);
			break;
		case 17: /* REGIMM opcode 17: BGEZAL */
			if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BGEZAL_IDLE(op);
			else                                     BGEZAL(op);
			break;
		case 18: /* REGIMM opcode 18: BLTZALL */
			if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BLTZALL_IDLE(op);
			else                                     BLTZALL(op);
			break;
		case 19: /* REGIMM opcode 19: BGEZALL */
			if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BGEZALL_IDLE(op);
			else                                     BGEZALL(op);
			break;
		default: /* REGIMM opcodes 4..7, 13, 15, 20..31:
		            Reserved Instructions */
			RESERVED(op);
			break;
		} /* switch ((op >> 16) & 0x1F) for the REGIMM prefix */
		break;
	case 2: /* Major opcode 2: J */
		if (IS_ABSOLUTE_IDLE_LOOP(op, PC->addr)) J_IDLE(op);
		else if (idle_yield_jump_at(PC->addr, op)) J_YIELD(op);
		else                                     J(op);
		break;
	case 3: /* Major opcode 3: JAL */
		if (IS_ABSOLUTE_IDLE_LOOP(op, PC->addr)) JAL_IDLE(op);
		else                                     JAL(op);
		break;
	case 4: /* Major opcode 4: BEQ */
		if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BEQ_IDLE(op);
		else                                     BEQ(op);
		break;
	case 5: /* Major opcode 5: BNE */
		if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BNE_IDLE(op);
		else                                     BNE(op);
		break;
	case 6: /* Major opcode 6: BLEZ */
		if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BLEZ_IDLE(op);
		else                                     BLEZ(op);
		break;
	case 7: /* Major opcode 7: BGTZ */
		if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BGTZ_IDLE(op);
		else                                     BGTZ(op);
		break;
	case 8: /* Major opcode 8: ADDI */
		ADDI(op); /* traps on overflow even into r0 */
		break;
	case 9: /* Major opcode 9: ADDIU */
		if (RT_OF(op) != 0) ADDIU(op);
		else                NOP(0);
		break;
	case 10: /* Major opcode 10: SLTI */
		if (RT_OF(op) != 0) SLTI(op);
		else                NOP(0);
		break;
	case 11: /* Major opcode 11: SLTIU */
		if (RT_OF(op) != 0) SLTIU(op);
		else                NOP(0);
		break;
	case 12: /* Major opcode 12: ANDI */
		if (RT_OF(op) != 0) ANDI(op);
		else                NOP(0);
		break;
	case 13: /* Major opcode 13: ORI */
		if (RT_OF(op) != 0) ORI(op);
		else                NOP(0);
		break;
	case 14: /* Major opcode 14: XORI */
		if (RT_OF(op) != 0) XORI(op);
		else                NOP(0);
		break;
	case 15: /* Major opcode 15: LUI */
		if (RT_OF(op) != 0) LUI(op);
		else                NOP(0);
		break;
	case 16: /* Coprocessor 0 prefix */
		switch ((op >> 21) & 0x1F) {
		case 0: /* Coprocessor 0 opcode 0: MFC0 */
			MFC0(op); /* also into r0: see MOVE_TARGET */
			break;
		case 1: /* Coprocessor 0 opcode 1: DMFC0 */
			DMFC0(op); /* also into r0: see MOVE_TARGET */
			break;
		case 4:
		case 5: /* DMTC0: MTC0 writes all 64 bits already. */
			MTC0(op); break;
		case 2: /* CFC0, CTC0 and BC0 do nothing (n64-systemtest "COP0 */
		case 6: /* CFC0/CTC0/BC0 are recognised (no RI)"). */
		case 8:
			NOP(0);
			break;
		case 16: case 17: case 18: case 19:
		case 20: case 21: case 22: case 23:
		case 24: case 25: case 26: case 27:
		case 28: case 29: case 30: case 31: /* COP0 CO=1 */
			switch (op & 0x3F) {
			case 1: TLBR(op); break;
			case 2: TLBWI(op); break;
			case 6: TLBWR(op); break;
			case 8: TLBP(op); break;
			case 24: ERET(op); break;
			case 16: RESERVED(op); break; /* RFE raises RI on VR4300. */
			default: NOP(0); break; /* Other reserved CO=1 functions are inert. */
			} /* switch (op & 0x3F) for Coprocessor 0 TLB opcodes */
			break;
		default: /* Other unrecognized COP0 encodings raise RI. */
			RESERVED(op);
			break;
		} /* switch ((op >> 21) & 0x1F) for the Coprocessor 0 prefix */
		break;
	case 17: /* Coprocessor 1 prefix */
		switch ((op >> 21) & 0x1F) {
		case 0: /* Coprocessor 1 opcode 0: MFC1 */
			MFC1(op); /* also into r0: see MOVE_TARGET */
			break;
		case 1: /* Coprocessor 1 opcode 1: DMFC1 */
			DMFC1(op); /* also into r0: see MOVE_TARGET */
			break;
		case 2: /* Coprocessor 1 opcode 2: CFC1 */
			CFC1(op); /* also into r0: see MOVE_TARGET */
			break;
		case 4: MTC1(op); break;
		case 5: DMTC1(op); break;
		case 6: CTC1(op); break;
		case 8: /* Coprocessor 1 opcode 8: Branch on C1 condition... */
			if ((op >> 16) & 0x1C) { /* rt 4-31: unimplemented (FPE) */
				RESERVED(op);
				break;
			}
			switch ((op >> 16) & 0x3) {
			case 0: /* opcode 0: BC1F */
				if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BC1F_IDLE(op);
				else                                     BC1F(op);
				break;
			case 1: /* opcode 1: BC1T */
				if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BC1T_IDLE(op);
				else                                     BC1T(op);
				break;
			case 2: /* opcode 2: BC1FL */
				if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BC1FL_IDLE(op);
				else                                     BC1FL(op);
				break;
			case 3: /* opcode 3: BC1TL */
				if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BC1TL_IDLE(op);
				else                                     BC1TL(op);
				break;
			} /* switch ((op >> 16) & 0x3) for branches on C1 condition */
			break;
		case 16: /* Coprocessor 1 S-format opcodes */
			switch (op & 0x3F) {
			case 0: ADD_S(op); break;
			case 1: SUB_S(op); break;
			case 2: MUL_S(op); break;
			case 3: DIV_S(op); break;
			case 4: SQRT_S(op); break;
			case 5: ABS_S(op); break;
			case 6: MOV_S(op); break;
			case 7: NEG_S(op); break;
			case 8: ROUND_L_S(op); break;
			case 9: TRUNC_L_S(op); break;
			case 10: CEIL_L_S(op); break;
			case 11: FLOOR_L_S(op); break;
			case 12: ROUND_W_S(op); break;
			case 13: TRUNC_W_S(op); break;
			case 14: CEIL_W_S(op); break;
			case 15: FLOOR_W_S(op); break;
			case 33: CVT_D_S(op); break;
			case 36: CVT_W_S(op); break;
			case 37: CVT_L_S(op); break;
			case 48: C_F_S(op); break;
			case 49: C_UN_S(op); break;
			case 50: C_EQ_S(op); break;
			case 51: C_UEQ_S(op); break;
			case 52: C_OLT_S(op); break;
			case 53: C_ULT_S(op); break;
			case 54: C_OLE_S(op); break;
			case 55: C_ULE_S(op); break;
			case 56: C_SF_S(op); break;
			case 57: C_NGLE_S(op); break;
			case 58: C_SEQ_S(op); break;
			case 59: C_NGL_S(op); break;
			case 60: C_LT_S(op); break;
			case 61: C_NGE_S(op); break;
			case 62: C_LE_S(op); break;
			case 63: C_NGT_S(op); break;
			default: /* Coprocessor 1 S-format opcodes 16..32, 34..35, 38..47:
			            Reserved Instructions */
				RESERVED(op);
				break;
			} /* switch (op & 0x3F) for Coprocessor 1 S-format opcodes */
			break;
		case 17: /* Coprocessor 1 D-format opcodes */
			switch (op & 0x3F) {
			case 0: ADD_D(op); break;
			case 1: SUB_D(op); break;
			case 2: MUL_D(op); break;
			case 3: DIV_D(op); break;
			case 4: SQRT_D(op); break;
			case 5: ABS_D(op); break;
			case 6: MOV_D(op); break;
			case 7: NEG_D(op); break;
			case 8: ROUND_L_D(op); break;
			case 9: TRUNC_L_D(op); break;
			case 10: CEIL_L_D(op); break;
			case 11: FLOOR_L_D(op); break;
			case 12: ROUND_W_D(op); break;
			case 13: TRUNC_W_D(op); break;
			case 14: CEIL_W_D(op); break;
			case 15: FLOOR_W_D(op); break;
			case 32: CVT_S_D(op); break;
			case 36: CVT_W_D(op); break;
			case 37: CVT_L_D(op); break;
			case 48: C_F_D(op); break;
			case 49: C_UN_D(op); break;
			case 50: C_EQ_D(op); break;
			case 51: C_UEQ_D(op); break;
			case 52: C_OLT_D(op); break;
			case 53: C_ULT_D(op); break;
			case 54: C_OLE_D(op); break;
			case 55: C_ULE_D(op); break;
			case 56: C_SF_D(op); break;
			case 57: C_NGLE_D(op); break;
			case 58: C_SEQ_D(op); break;
			case 59: C_NGL_D(op); break;
			case 60: C_LT_D(op); break;
			case 61: C_NGE_D(op); break;
			case 62: C_LE_D(op); break;
			case 63: C_NGT_D(op); break;
			default: /* Coprocessor 1 D-format opcodes 16..31, 33..35, 38..47:
			            Reserved Instructions */
				RESERVED(op);
				break;
			} /* switch (op & 0x3F) for Coprocessor 1 D-format opcodes */
			break;
		case 20: /* Coprocessor 1 W-format opcodes */
			switch (op & 0x3F) {
			case 32: CVT_S_W(op); break;
			case 33: CVT_D_W(op); break;
			default: /* Coprocessor 1 W-format opcodes 0..31, 34..63:
			            Reserved Instructions */
				RESERVED(op);
				break;
			}
			break;
		case 21: /* Coprocessor 1 L-format opcodes */
			switch (op & 0x3F) {
			case 32: CVT_S_L(op); break;
			case 33: CVT_D_L(op); break;
			default: /* Coprocessor 1 L-format opcodes 0..31, 34..63:
			            Reserved Instructions */
				RESERVED(op);
				break;
			}
			break;
		default: /* Coprocessor 1 opcodes 3, 7, 9..15, 18..19, 22..31:
		            Reserved Instructions */
			RESERVED(op);
			break;
		} /* switch ((op >> 21) & 0x1F) for the Coprocessor 1 prefix */
		break;
	case 18: COP2(op); break;
	case 20: /* Major opcode 20: BEQL */
		if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BEQL_IDLE(op);
		else                                     BEQL(op);
		break;
	case 21: /* Major opcode 21: BNEL */
		if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BNEL_IDLE(op);
		else                                     BNEL(op);
		break;
	case 22: /* Major opcode 22: BLEZL */
		if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BLEZL_IDLE(op);
		else                                     BLEZL(op);
		break;
	case 23: /* Major opcode 23: BGTZL */
		if (IS_RELATIVE_IDLE_LOOP(op, PC->addr)) BGTZL_IDLE(op);
		else                                     BGTZL(op);
		break;
	case 24: /* Major opcode 24: DADDI */
		DADDI(op); /* traps on overflow even into r0 */
		break;
	case 25: /* Major opcode 25: DADDIU */
		if (RT_OF(op) != 0) DADDIU(op);
		else                NOP(0);
		break;
	case 26: LDL(op); break; /* also into r0: see LOAD_TARGET */
	case 27: LDR(op); break; /* also into r0: see LOAD_TARGET */
	case 32: LB(op); break; /* also into r0: see LOAD_TARGET */
	case 33: LH(op); break; /* also into r0: see LOAD_TARGET */
	case 34: LWL(op); break; /* also into r0: see LOAD_TARGET */
	case 35: LW(op); break; /* also into r0: see LOAD_TARGET */
	case 36: LBU(op); break; /* also into r0: see LOAD_TARGET */
	case 37: LHU(op); break; /* also into r0: see LOAD_TARGET */
	case 38: LWR(op); break; /* also into r0: see LOAD_TARGET */
	case 39: LWU(op); break; /* also into r0: see LOAD_TARGET */
	case 40: SB(op); break;
	case 41: SH(op); break;
	case 42: SWL(op); break;
	case 43: SW(op); break;
	case 44: SDL(op); break;
	case 45: SDR(op); break;
	case 46: SWR(op); break;
	case 47: CACHE(op); break;
	case 48: LL(op); break; /* also into r0: see LOAD_TARGET */
	case 49: LWC1(op); break;
	case 52: LLD(op); break;
	case 53: LDC1(op); break;
	case 55: LD(op); break; /* also into r0: see LOAD_TARGET */
	case 56: SC(op); break; /* also into r0: see LOAD_TARGET */
	case 57: SWC1(op); break;
	case 60: SCD(op); break;
	case 61: SDC1(op); break;
	case 63: SD(op); break;
	default: /* Major opcodes 18..19, 28..31, 50..51, 54, 58..59, 62:
	            Reserved Instructions */
		RESERVED(op);
		break;
	} /* switch ((op >> 26) & 0x3F) */
}

int retro_stop_stepping(void);

void pure_interpreter_step(void)
{
   InterpretOpcode();
}

void pure_interpreter_step_charged(void)
{
   already_charged = 1;
   InterpretOpcode();
   /* A fetch that faulted never reached the report. */
   already_charged = 0;
}

void pure_interpreter_init(void)
{
   stop = 0;
   PC = &interp_PC;
   PC->addr = last_addr = 0xa4000040;
}

void pure_interpreter(void)
{
   while (!stop && !retro_stop_stepping())
   {
#ifdef DBG
     if (g_DebuggerActive) update_debugger(PC->addr);
#endif
     InterpretOpcode();
   }
}
