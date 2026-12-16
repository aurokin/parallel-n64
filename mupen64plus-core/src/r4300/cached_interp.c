/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - cached_interp.c                                         *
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

#define __STDC_FORMAT_MACROS
#ifdef _MSC_VER
#define PRIx32 "x"
#define PRIX32 "X"
#else
#include <inttypes.h>
#endif
#include <string.h>

#include "api/callbacks.h"
#include "api/debugger.h"
#include "api/m64p_types.h"
#include "cached_interp.h"
#include "cp0_private.h"
#include "cp1_private.h"
#include "exception.h"
#include "idle_yield.h"
#include "interrupt.h"
#include "macros.h"
#include "main/device.h"
#include "main/main.h"
#include "main/rom.h"
#include "memory/memory.h"
#include "ops.h"
#include "r4300.h"
#include "recomp.h"
#include "tlb.h"

#ifdef DBG
#include "debugger/dbg_debugger.h"
#include "debugger/dbg_types.h"
#endif

/* global variables */
char invalid_code[0x100000];
struct precomp_block *blocks[0x100000];
struct precomp_block *actual           = NULL;
uint32_t jump_to_address;

// -----------------------------------------------------------
// Cached interpreter functions (and fallback for dynarec).
// -----------------------------------------------------------
#ifdef DBG
#define UPDATE_DEBUGGER() if (g_DebuggerActive) update_debugger(PC->addr)
#else
#define UPDATE_DEBUGGER() do { } while(0)
#endif

#define PCADDR PC->addr
#define ADD_TO_PC(x) PC += x;
#define DECLARE_INSTRUCTION(name) static void name(void)

/* The recompiler runs these through gencallinterp(..., 1), which sets
 * dyna_interp so that an exception in the delay slot is handled as an
 * interpreted one. Once the slot is done the flag is cleared here: the branch
 * may leave through jump_to, whose dyna_jump returns straight into the
 * target's native code, past gencallinterp's own clearing. A flag left set
 * made a later fault in a native delay slot both return to the vector and
 * arm skip_jump, so the vector's first instructions ran twice.
 * Under the recompiler a target that does not translate goes through
 * dynarec_jump_after_interrupt_check, which also runs the branch's interrupt
 * check; the branch then ends there. */
#define DECLARE_JUMP(name, destination, condition, link, likely, cop1) \
   static void name(void) \
   { \
      const int take_jump = (condition); \
      const uint32_t jump_target = (destination); \
      int64_t *link_register = (link); \
      if (cop1 && check_cop1_unusable()) return; \
      if (link_register != &reg[0]) \
      { \
         *link_register = SE32(PC->addr + 8); \
      } \
      if (!likely || take_jump) \
      { \
         PC++; \
         g_dev.r4300.delay_slot=1; \
         UPDATE_DEBUGGER(); \
         PC->ops(); \
         cp0_update_count(); \
         g_dev.r4300.delay_slot=0; \
         dyna_interp = 0; \
         if (!skip_jump && invalid_code[actual->start>>12]) \
         { \
            if (dynarec_jump_after_interrupt_check(take_jump ? jump_target : PC->addr)) return; \
            jump_to(take_jump ? jump_target : PC->addr); \
         } \
         else if (take_jump && !skip_jump) \
         { \
            if (jump_target & 3) { jump_to(jump_target); } \
            else PC=actual->block+((jump_target-actual->start)>>2); \
         } \
      } \
      else \
      { \
         PC += 2; \
         cp0_update_count(); \
      } \
      last_addr = PC->addr; \
      if ((int)(g_cp0_regs[CP0_COUNT_REG] - next_interrupt) >= 0) gen_interrupt(); \
   } \
   static void name##_OUT(void) \
   { \
      const int take_jump = (condition); \
      const uint32_t jump_target = (destination); \
      int64_t *link_register = (link); \
      if (cop1 && check_cop1_unusable()) return; \
      if (link_register != &reg[0]) \
      { \
         *link_register = SE32(PC->addr + 8); \
      } \
      if (!likely || take_jump) \
      { \
         PC++; \
         g_dev.r4300.delay_slot=1; \
         UPDATE_DEBUGGER(); \
         PC->ops(); \
         cp0_update_count(); \
         g_dev.r4300.delay_slot=0; \
         dyna_interp = 0; \
         if (take_jump && !skip_jump) \
         { \
            if (dynarec_jump_after_interrupt_check(jump_target)) return; \
            jump_to(jump_target); \
         } \
         else if (!skip_jump && invalid_code[actual->start>>12]) \
         { \
            if (dynarec_jump_after_interrupt_check(PC->addr)) return; \
            jump_to(PC->addr); \
         } \
      } \
      else \
      { \
         PC += 2; \
         cp0_update_count(); \
      } \
      last_addr = PC->addr; \
      if ((int)(g_cp0_regs[CP0_COUNT_REG] - next_interrupt) >= 0) gen_interrupt(); \
   } \
   static void name##_IDLE(void) \
   { \
      const int take_jump = (condition); \
      int skip; \
      if (cop1 && check_cop1_unusable()) return; \
      if (take_jump) \
      { \
         cp0_update_count(); \
         skip = next_interrupt - g_cp0_regs[CP0_COUNT_REG]; \
         if (skip > 3) g_cp0_regs[CP0_COUNT_REG] += (skip & UINT32_C(0xFFFFFFFC)); \
         else name(); \
      } \
      else name(); \
   }

/* Physical 4 KiB frame of page index `page` (address >> 12); kseg0 and kseg1
 * share theirs, an unmapped TLB page has none (UINT32_MAX). */
static uint32_t code_frame(uint32_t page)
{
   if (page >= 0x80000 && page < 0xC0000)
      return page & 0x1FFFF;
   if (tlb_LUT_r[page])
      return (tlb_LUT_r[page] >> 12) & 0x1FFFF;
   return UINT32_MAX;
}

/* A CPU store at page index `page` changed a word that a block engine had
 * decoded; the page is already marked invalid. When the word belongs to the
 * block being executed (through any alias), the rest of that block is stale:
 * mark it invalid too and continue at the next instruction through jump_to,
 * which decodes it again from memory. Hardware fetches the new word whenever
 * its I-cache line is not loaded yet, which is the case the pure interpreter
 * (no decoded copy) always models; n64-systemtest's icache group checks it.
 * A store in a delay slot cannot leave yet: the branch does, after the slot
 * (DECLARE_JUMP here and for the recompiler's interpreted branches,
 * dynarec_finish_branch_after_code_store for its native ones). The
 * recompiler calls this for its inline stores with PC set to the next
 * instruction. */
void code_store_hit(uint32_t page)
{
   if (actual == NULL || code_frame(page) != code_frame(actual->start >> 12))
      return;
   invalid_code[actual->start >> 12] = 1;
   if (!g_dev.r4300.delay_slot)
   {
      jump_to(PC->addr);
   }
#ifdef HAVE_DYNAREC_HACKTARUX
   else if (r4300emu == CORE_DYNAREC && !dyna_interp)
      dynarec_finish_branch_after_code_store();
#endif
}

#define CHECK_MEMORY() \
   if (!invalid_code[address>>12]) \
      if (blocks[address>>12]->block[(address&0xFFF)/4].ops != \
          current_instruction_table.NOTCOMPILED) \
      { \
         invalid_code[address>>12] = 1; \
         code_store_hit(address>>12); \
      }

// two functions are defined from the macros above but never used
// these prototype declarations will prevent a warning
#if defined(__GNUC__)
  static void JR_IDLE(void) __attribute__((used));
  static void JALR_IDLE(void) __attribute__((used));
#endif

#include "mips_instructions.def"

// -----------------------------------------------------------
// Flow control 'fake' instructions
// -----------------------------------------------------------
static void FIN_BLOCK(void)
{
   if (!g_dev.r4300.delay_slot)
   {
      jump_to((PC-1)->addr+4);
#if defined(HAVE_DYNAREC_HACKTARUX) && (defined(__x86_64__) || defined(__LIBRETRO_WIN64__))
      if (r4300emu == CORE_DYNAREC)
         return;  /* jump_to installed the checked native entry */
#endif
#if 0
#ifdef DBG
      if (g_DebuggerActive) update_debugger(PC->addr);
#endif
      /* Used by dynarec only, check should be unnecessary */
#endif
      PC->ops();
      if (r4300emu == CORE_DYNAREC) dyna_jump();
   }
   else
   {
      struct precomp_block *blk = actual;
      struct precomp_instr *inst = PC;
      jump_to((PC-1)->addr+4);

#if 0
#ifdef DBG
      if (g_DebuggerActive) update_debugger(PC->addr);
#endif
      /* Used by dynarec only, check should be unnecessary */
#endif
      /* When fetching the delay slot raised an exception (a TLB miss on the
       * next page), PC is already the vector and skip_jump makes the branch
       * finish the exception entry; nothing executes here, or the vector's
       * first instruction would run twice. */
      if (!skip_jump)
      {
#if defined(HAVE_DYNAREC_HACKTARUX) && (defined(__x86_64__) || defined(__LIBRETRO_WIN64__))
         /* C executes this slot while its branch is pending, bypassing the
          * native fetch check. Validate its decoded word before calling it. */
         if (r4300emu == CORE_DYNAREC && PC->ops != current_instruction_table.NOTCOMPILED &&
             PC->ops != current_instruction_table.NOTCOMPILED2)
         {
            uint32_t *word = fast_mem_access(PC->addr);
            if (word == NULL || actual->first_word != *word)
            {
               invalid_code[PC->addr >> 12] = 1;
               jump_to(PC->addr);
            }
         }
#endif
         PC->ops();
         actual = blk;
         PC = inst+1;
      }

      if (r4300emu == CORE_DYNAREC) dyna_jump();
   }
}

static int compile_at_pc(void)
{
   uint32_t fetch_address = PC->addr;
   uint32_t *mem = fast_mem_access(fetch_address);
   /* Translation can take a fetch exception. Preserve its exact BadVAddr,
    * EPC and vector. The memory helper may return RDRAM[0] on that path. */
   if (PC->addr != fetch_address)
      return 0;
#ifdef CORE_DBG
   DebugMessage(M64MSG_INFO, "NOTCOMPILED: addr = %x ops = %lx", PC->addr, (long) PC->ops);
#endif

   if (mem == NULL)
   {
      DebugMessage(M64MSG_ERROR, "No executable memory at %08x", PC->addr);
      stop = 1;
      if (r4300emu == CORE_DYNAREC)
         dyna_stop();
      return 0;
   }
   mem -= (fetch_address & 0xfff) / 4;
#if defined(HAVE_DYNAREC_HACKTARUX) && (defined(__x86_64__) || defined(__LIBRETRO_WIN64__))
   if (r4300emu == CORE_DYNAREC)
   {
      struct precomp_block *block = blocks[PC->addr >> 12];
      unsigned i;
      /* A helper may read operands via the shared instruction descriptor.
       * Do not rewrite one beneath an older lexical trace with different
       * bytes, even if a raw writer later changes the bytes back. */
      /* A sequence of ascending interior targets can duplicate a long
       * suffix quadratically. Allow two pages of emitted words before
       * compacting. The learned clean boundaries survive init_block. */
      if (block->trace_words >= 2 * 1024)
         init_block(block);
      for (i = (PC->addr & 0xfff) / 4; block->trace_words && i < 1024; ++i)
      {
         struct precomp_instr *inst = &block->block[i];
         if (inst->ops != current_instruction_table.NOTCOMPILED &&
             inst->ops != current_instruction_table.NOTCOMPILED2 &&
             inst->reg_cache_infos.decoded_word != mem[i])
         {
            init_block(block);
            break;
         }
      }
   }
#endif
   recompile_block(mem, blocks[PC->addr >> 12], PC->addr);
   return 1;
}

#if defined(HAVE_DYNAREC_HACKTARUX) && (defined(__x86_64__) || defined(__LIBRETRO_WIN64__))
/* A native miss resumes at the new native entry. C callers such as the
 * page-end delay-slot handler still need one interpreted instruction. */
void dynarec_compile_entry(void)
{
   if ((PC->reg_cache_infos.native_entry || PC->reg_cache_infos.generic_word_access) &&
       PC->ops != current_instruction_table.NOTCOMPILED &&
       PC->ops != current_instruction_table.NOTCOMPILED2)
   {
      /* An existing public entry missed its guard, or a direct access needs
       * its generic implementation. Replace its published code and links. */
      PC->reg_cache_infos.native_entry = 1;
      invalid_code[PC->addr >> 12] = 1;
      jump_to(PC->addr);
      return;
   }
   if (compile_at_pc())
      dyna_jump();
}
#endif

static void NOTCOMPILED(void)
{
   if (!compile_at_pc())
      return;
#if defined(HAVE_DYNAREC_HACKTARUX) && (defined(__x86_64__) || defined(__LIBRETRO_WIN64__))
   /* Only interpreted callers arrive here. A miss has the same effect on
    * their pending branch and exception state as a decoded slot. */
   PC->ops();
#else
   /* The recompiler runs the first instruction of a fresh block here, in the
    * interpreter, so mark it as an interpreted instruction (as gencallinterp
    * with a jump does): a branch's delay slot that raises an exception must
    * suppress the branch through skip_jump rather than be treated as native
    * code that the exception has already left. */
   if (r4300emu == CORE_DYNAREC)
   {
      dyna_interp = 1;
      PC->ops();
      dyna_interp = 0;
      dyna_jump();
   }
   else
      PC->ops();
#endif
}

static void NOTCOMPILED2(void)
{
   NOTCOMPILED();
}

/* The J that closes a yield loop (idle_yield.h) under the cached
 * interpreter: the jump, then the probe, which traces with this
 * interpreter's own instructions (the J it meets again is this one, which
 * does not trace while tracing). */
static int cached_yield_step(void)
{
   PC->ops();
   return 1;
}

static void J_YIELD(void)
{
   const uint32_t head = PC->addr - 8;
   J();
   idle_yield_after_jump(head, cached_yield_step);
}

// -----------------------------------------------------------
// Cached interpreter instruction table
// -----------------------------------------------------------
const cpu_instruction_table cached_interpreter_table = {
   LB,
   LBU,
   LH,
   LHU,
   LW,
   LWL,
   LWR,
   SB,
   SH,
   SW,
   SWL,
   SWR,

   LD,
   LDL,
   LDR,
   LL,
   LLD,
   LWU,
   SC,
   SCD,
   SD,
   SDL,
   SDR,
   SYNC,

   ADDI,
   ADDIU,
   SLTI,
   SLTIU,
   ANDI,
   ORI,
   XORI,
   LUI,

   DADDI,
   DADDIU,

   ADD,
   ADDU,
   SUB,
   SUBU,
   SLT,
   SLTU,
   AND,
   OR,
   XOR,
   NOR,

   DADD,
   DADDU,
   DSUB,
   DSUBU,

   MULT,
   MULTU,
   DIV,
   DIVU,
   MFHI,
   MTHI,
   MFLO,
   MTLO,

   DMULT,
   DMULTU,
   DDIV,
   DDIVU,

   J,
   J_OUT,
   J_IDLE,
   J_YIELD,
   JAL,
   JAL_OUT,
   JAL_IDLE,
   // Use the _OUT versions of JR and JALR, since we don't know
   // until runtime if they're going to jump inside or outside the block
   JR_OUT,
   JALR_OUT,
   BEQ,
   BEQ_OUT,
   BEQ_IDLE,
   BNE,
   BNE_OUT,
   BNE_IDLE,
   BLEZ,
   BLEZ_OUT,
   BLEZ_IDLE,
   BGTZ,
   BGTZ_OUT,
   BGTZ_IDLE,
   BLTZ,
   BLTZ_OUT,
   BLTZ_IDLE,
   BGEZ,
   BGEZ_OUT,
   BGEZ_IDLE,
   BLTZAL,
   BLTZAL_OUT,
   BLTZAL_IDLE,
   BGEZAL,
   BGEZAL_OUT,
   BGEZAL_IDLE,

   BEQL,
   BEQL_OUT,
   BEQL_IDLE,
   BNEL,
   BNEL_OUT,
   BNEL_IDLE,
   BLEZL,
   BLEZL_OUT,
   BLEZL_IDLE,
   BGTZL,
   BGTZL_OUT,
   BGTZL_IDLE,
   BLTZL,
   BLTZL_OUT,
   BLTZL_IDLE,
   BGEZL,
   BGEZL_OUT,
   BGEZL_IDLE,
   BLTZALL,
   BLTZALL_OUT,
   BLTZALL_IDLE,
   BGEZALL,
   BGEZALL_OUT,
   BGEZALL_IDLE,
   BC1TL,
   BC1TL_OUT,
   BC1TL_IDLE,
   BC1FL,
   BC1FL_OUT,
   BC1FL_IDLE,

   SLL,
   SRL,
   SRA,
   SLLV,
   SRLV,
   SRAV,

   DSLL,
   DSRL,
   DSRA,
   DSLLV,
   DSRLV,
   DSRAV,
   DSLL32,
   DSRL32,
   DSRA32,

   MTC0,
   MFC0,
   DMFC0,

   TLBR,
   TLBWI,
   TLBWR,
   TLBP,
   CACHE,
   ERET,

   LWC1,
   SWC1,
   MTC1,
   MFC1,
   CTC1,
   CFC1,
   BC1T,
   BC1T_OUT,
   BC1T_IDLE,
   BC1F,
   BC1F_OUT,
   BC1F_IDLE,

   DMFC1,
   DMTC1,
   LDC1,
   SDC1,

   CVT_S_D,
   CVT_S_W,
   CVT_S_L,
   CVT_D_S,
   CVT_D_W,
   CVT_D_L,
   CVT_W_S,
   CVT_W_D,
   CVT_L_S,
   CVT_L_D,

   ROUND_W_S,
   ROUND_W_D,
   ROUND_L_S,
   ROUND_L_D,

   TRUNC_W_S,
   TRUNC_W_D,
   TRUNC_L_S,
   TRUNC_L_D,

   CEIL_W_S,
   CEIL_W_D,
   CEIL_L_S,
   CEIL_L_D,

   FLOOR_W_S,
   FLOOR_W_D,
   FLOOR_L_S,
   FLOOR_L_D,

   ADD_S,
   ADD_D,

   SUB_S,
   SUB_D,

   MUL_S,
   MUL_D,

   DIV_S,
   DIV_D,

   ABS_S,
   ABS_D,

   MOV_S,
   MOV_D,

   NEG_S,
   NEG_D,

   SQRT_S,
   SQRT_D,

   C_F_S,
   C_F_D,
   C_UN_S,
   C_UN_D,
   C_EQ_S,
   C_EQ_D,
   C_UEQ_S,
   C_UEQ_D,
   C_OLT_S,
   C_OLT_D,
   C_ULT_S,
   C_ULT_D,
   C_OLE_S,
   C_OLE_D,
   C_ULE_S,
   C_ULE_D,
   C_SF_S,
   C_SF_D,
   C_NGLE_S,
   C_NGLE_D,
   C_SEQ_S,
   C_SEQ_D,
   C_NGL_S,
   C_NGL_D,
   C_LT_S,
   C_LT_D,
   C_NGE_S,
   C_NGE_D,
   C_LE_S,
   C_LE_D,
   C_NGT_S,
   C_NGT_D,

   SYSCALL,
   BREAK,

   TEQ,
   TNE,
   TGE,
   TGEU,
   TLT,
   TLTU,
   TEQI,
   TNEI,
   TGEI,
   TGEIU,
   TLTI,
   TLTIU,

   NOP,
   COP2,
   RESERVED,
   NI,

   FIN_BLOCK,
   NOTCOMPILED,
   NOTCOMPILED2
};

static unsigned int update_invalid_addr(unsigned int addr)
{
   if (addr >= 0x80000000 && addr < 0xc0000000)
   {
      if (invalid_code[addr>>12]) invalid_code[(addr^0x20000000)>>12] = 1;
      if (invalid_code[(addr^0x20000000)>>12]) invalid_code[addr>>12] = 1;
      return addr;
   }
   else
   {
      unsigned int paddr = virtual_to_physical_address(&g_dev.r4300, addr, 2);
      if (paddr)
      {
         unsigned int beg_paddr = paddr - (addr - (addr&~0xFFF));
         update_invalid_addr(paddr);
         if (invalid_code[(beg_paddr+0x000)>>12]) invalid_code[addr>>12] = 1;
         if (invalid_code[(beg_paddr+0xFFC)>>12]) invalid_code[addr>>12] = 1;
         if (invalid_code[addr>>12]) invalid_code[(beg_paddr+0x000)>>12] = 1;
         if (invalid_code[addr>>12]) invalid_code[(beg_paddr+0xFFC)>>12] = 1;
         /* The frame's kseg0 page held the marks through which stores reach
          * this page's decoded words. Once it has been decoded again (by
          * kseg0 code or another mapping of the frame), those marks are gone
          * and a store since then may have changed them unseen, so decode
          * this page again. The recompiler's mapped entries compare their
          * decoded words with memory instead (gencheck_fetch). */
         if (r4300emu == CORE_INTERPRETER && !invalid_code[addr>>12]
               && (!blocks[beg_paddr>>12]
                  || blocks[beg_paddr>>12]->init_epoch != blocks[addr>>12]->frame_epoch))
            invalid_code[addr>>12] = 1;
      }
      return paddr;
   }
}

/* Whether an instruction fetch from `address` translates, without raising
 * the exception virtual_to_physical_address takes when it does not. */
static int fetch_translates(uint32_t address)
{
   return (address >= UINT32_C(0x80000000) && address < UINT32_C(0xc0000000))
      || tlb_LUT_r[address >> 12] != 0
      || tlb_rom_address(&g_dev.r4300, address) != 0;
}

static void enter_block(uint32_t address);

/* Stands for the instruction at a jump target whose fetch faults (see
 * jump_to_func); running it fetches again, raising the exception unless the
 * mapping appeared in between. */
static struct precomp_instr fetch_fault_instr;

static void FETCH_FAULT(void)
{
   enter_block(PC->addr);
   if (PC != &fetch_fault_instr && PC->addr == fetch_fault_instr.addr)
      PC->ops();
}

void jump_to_func(void)
{
   const uint32_t addr = jump_to_address;
   if (skip_jump) return;
   /* Fetching from an unaligned address (JR, JALR or ERET to one) raises an
    * address error with EPC and BadVAddr the target (ares cpu/cpu.cpp
    * instruction fetch; n64-systemtest address_error_exception "Unaligned
    * jump exception"). */
   if (addr & 3)
   {
      address_error_exception((uint64_t)(int64_t)(int32_t)addr, 2);
      return;
   }
   /* A jump only sets PC: the target is fetched as the next instruction,
    * after the jump's interrupt check, so an interrupt due at that boundary
    * is taken first with EPC the target (the pure interpreter fetches in
    * InterpretOpcode, ares in CPU::instruction after its interrupt test).
    * Translating here raised a fetch TLB exception ahead of that interrupt.
    * The cached interpreter therefore enters a target that does not translate
    * through fetch_fault_instr. A delay slot is fetched within its branch, with
    * no check in between, so its fault is still raised here; the recompiler
    * keeps its own order (it checks interrupts before jump_to). Rat Attack's
    * misses raise nothing and keep the immediate path. */
   if (r4300emu == CORE_INTERPRETER && !g_dev.r4300.delay_slot && !fetch_translates(addr)
         && g_dev.r4300.special_rom != RAT_ATTACK)
   {
      fetch_fault_instr.addr = addr;
      fetch_fault_instr.ops = FETCH_FAULT;
      PC = &fetch_fault_instr;
      return;
   }
   enter_block(addr);
}

static void enter_block(uint32_t addr)
{
   unsigned int paddr = update_invalid_addr(addr);
   if (!paddr) return;
   actual = blocks[addr>>12];
   if (invalid_code[addr>>12])
   {
      if (!blocks[addr>>12])
      {
         blocks[addr>>12] = (struct precomp_block *) malloc(sizeof(struct precomp_block));
         actual = blocks[addr>>12];
         blocks[addr>>12]->code = NULL;
         blocks[addr>>12]->block = NULL;
         blocks[addr>>12]->jumps_table = NULL;
         blocks[addr>>12]->riprel_table = NULL;
      }
      blocks[addr>>12]->start = addr & ~0xFFF;
      blocks[addr>>12]->end = (addr & ~0xFFF) + 0x1000;
      init_block(blocks[addr>>12]);
   }
   PC=actual->block+((addr-actual->start)>>2);

   if (r4300emu == CORE_DYNAREC) dyna_jump();
}

/* The recompiler runs some jumps through this file's interpreter: branches in
 * the last word of a page (gencallinterp) and ERET. Their target is fetched as
 * the next instruction, after the jump's interrupt check, as in the pure
 * interpreter and in the recompiler's own branches, which check before
 * jump_to. jump_to translates at once, so for a target that does not translate
 * the fetch exception came ahead of a due interrupt. For such a target this
 * runs the check first, with PC standing at the target as the recompiler's
 * fake_instr does, then jumps; the fetch exception follows only if nothing
 * else took over. Returns 1 when it has done both, so the caller ends without
 * its own check; 0 when the target translates, is unaligned (the address
 * error is raised by the jump itself in every engine) or another engine runs. */
static struct precomp_instr interrupt_check_instr;

int dynarec_fetch_faults(uint32_t target)
{
#ifdef HAVE_DYNAREC_HACKTARUX
   return r4300emu == CORE_DYNAREC && !(target & 3) && !fetch_translates(target);
#else
   (void)target;
   return 0;
#endif
}

int dynarec_jump_after_interrupt_check(uint32_t target)
{
#ifdef HAVE_DYNAREC_HACKTARUX
   if (!dynarec_fetch_faults(target))
      return 0;
   last_addr = target;
   if ((int)(g_cp0_regs[CP0_COUNT_REG] - next_interrupt) >= 0)
   {
      interrupt_check_instr.addr = target;
      PC = &interrupt_check_instr;
      gen_interrupt();
      if (PC != &interrupt_check_instr)
         return 1;   /* an interrupt, reset or state load moved on */
   }
   jump_to(target);
   return 1;
#else
   (void)target;
   return 0;
#endif
}

#ifdef HAVE_DYNAREC_HACKTARUX
/* A step of the yield-loop probe under the recompiler: one instruction
 * through its cached-interpreter function, as an interpreted instruction
 * (dyna_interp, so a fault in a delay slot suppresses its branch). Like
 * FIN_BLOCK, it refuses a decoded word that is no longer the one in memory;
 * the native code then finds the change itself. */
static int dynarec_yield_step(void)
{
#if defined(__x86_64__) || defined(__LIBRETRO_WIN64__)
   const uint32_t *word = fast_mem_access(PC->addr);
   if (word == NULL)
      return 0;
   if (PC->ops != current_instruction_table.NOTCOMPILED
         && PC->ops != current_instruction_table.NOTCOMPILED2
         && PC->reg_cache_infos.decoded_word != word[0])
      return 0;
   if ((PC->addr & 0xFFF) != 0xFFC
         && (PC + 1)->ops != current_instruction_table.NOTCOMPILED
         && (PC + 1)->ops != current_instruction_table.NOTCOMPILED2
         && (PC + 1)->reg_cache_infos.decoded_word != word[1])
      return 0;
#endif
   dyna_interp = 1;
   PC->ops();
   return 1;
}

void dynarec_yield_jump(void)
{
   const uint32_t head = PC->addr - 8;
   cached_interpreter_table.J();
   idle_yield_after_jump(head, dynarec_yield_step);
   /* The trace's jumps have pointed the native return elsewhere; resume at
    * PC, as gencallinterp's own tail would. */
   dyna_interp = 0;
   dyna_jump();
}
#endif

void init_blocks(void)
{
   int i;
   for (i=0; i<0x100000; i++)
   {
      invalid_code[i] = 1;
      blocks[i] = NULL;
   }
}

void free_blocks(void)
{
   int i;
   for (i=0; i<0x100000; i++)
   {
      if (blocks[i])
      {
         free_block(blocks[i]);
         free(blocks[i]);
         blocks[i] = NULL;
      }
   }
}

void invalidate_cached_code_hacktarux(uint32_t address, size_t size)
{
   size_t i;
   uint32_t addr;
   uint32_t addr_max;

   if (size == 0)
   {
      /* invalidate everthing */
      memset(invalid_code, 1, 0x100000);
   }
   else
   {
      /* invalidate blocks (if necessary) */
      addr_max = address+size;

      for(addr = address; addr < addr_max; addr += 4)
      {
         i = (addr >> 12);

         if (invalid_code[i] == 0)
         {
            if (blocks[i] == NULL
                  || blocks[i]->block[(addr & 0xfff) / 4].ops != current_instruction_table.NOTCOMPILED)
            {
               invalid_code[i] = 1;
               /* go directly to next i */
               addr &= ~0xfff;
               addr |= 0xffc;
            }
         }
         else
         {
            /* go directly to next i */
            addr &= ~0xfff;
            addr |= 0xffc;
         }
      }
   }
}

