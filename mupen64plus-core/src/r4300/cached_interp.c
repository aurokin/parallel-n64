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
#include "bjit/bjit.h"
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
#include "ri/rdram_guard.h"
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
// Cached interpreter functions
// -----------------------------------------------------------
#ifdef DBG
#define UPDATE_DEBUGGER() if (g_DebuggerActive) update_debugger(PC->addr)
#else
#define UPDATE_DEBUGGER() do { } while(0)
#endif

/* Whether the branch at PC, in the last word of its page, is an idle loop: to
 * itself, with a NOP as its slot. The decoder marks the others as _IDLE, but it
 * sees one page only, and a store to the next page does not decode this one
 * again, so this looks each time. */
static int idle_over_page_end(uint32_t target)
{
   const uint32_t addr = PC->addr;
   const uint32_t *slot;
   if (target != addr || (addr & 0xFFF) != 0xFFC)
      return 0;
   if ((addr & UINT32_C(0xC0000000)) == UINT32_C(0x80000000)
         ? (addr & UINT32_C(0x0FFFFFFF)) == UINT32_C(0x0FFFFFFC) : !tlb_LUT_r[(addr + 4) >> 12])
      return 0;
   slot = fast_mem_access(addr + 4);
   return slot && *slot == 0;
}

/* Skips the turns of an idle loop up to the next event, or returns 0. */
static int skip_idle_turns(void)
{
   int skip;
   cp0_update_count();
   skip = next_interrupt - g_cp0_regs[CP0_COUNT_REG];
   if (skip <= 3)
      return 0;
   g_cp0_regs[CP0_COUNT_REG] += (skip & UINT32_C(0xFFFFFFFC));
   return 1;
}

/* As in pure_interp.c: the address of the instruction after the running
 * branch's delay slot, and a branch that stands in the slot of another one,
 * left for the first one to finish. A branch reads its operands through PC, so
 * the one in a slot runs from a copy whose address is the one in front of its
 * real slot. */
static uint32_t after_slot;
static struct precomp_instr moved_branch;
static struct { uint32_t address, slot, next; int waiting, runs_slot; } slot_branch;

static int enter_branch_in_slot(int cop1)
{
   if (cop1 && check_cop1_unusable())
      return 1;
   cp0_update_count();
   slot_branch.address = PC->addr;
   slot_branch.slot = after_slot;
   slot_branch.waiting = 1;
   moved_branch = *PC;
   moved_branch.addr = after_slot - 4;
   PC = &moved_branch;
   last_addr = PC->addr;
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

      slot_branch.waiting = 0;
      if (slot_branch.runs_slot)
      {
         if (++chain > 8 && (int)(g_cp0_regs[CP0_COUNT_REG] - next_interrupt) >= 0)
         {
            jump_to(address);
            return;
         }
         after_slot = next;
         g_dev.r4300.delay_slot = 1;
         jump_to(slot);   /* a fetch that faults raises its exception here */
         if (!skip_jump)
            PC->ops();
         cp0_update_count();
         if (skip_jump)
         {
            g_dev.r4300.delay_slot = 0;
            exception_in_moved_slot(address, slot, status_before);
         }
         else if (g_dev.r4300.delay_slot)
         {
            g_dev.r4300.delay_slot = 0;
            jump_to(next);
         }
      }
      else
      {
         PC->addr = next;   /* of moved_branch */
         cp0_update_count();
         jump_to(next);
      }
   }
}

#define PCADDR PC->addr
#define ADD_TO_PC(x) PC += x;
#define DECLARE_INSTRUCTION(name) static void name(void)

#define DECLARE_JUMP(name, destination, condition, link, likely, cop1) \
   static void name(void) \
   { \
      const int in_slot = g_dev.r4300.delay_slot; \
      const int refused = in_slot && enter_branch_in_slot(cop1); \
      const int take_jump = (condition); \
      const uint32_t jump_target = (destination); \
      int64_t *link_register = (link); \
      if (refused || (cop1 && check_cop1_unusable())) return; \
      if (link_register != &reg[0]) \
      { \
         *link_register = SE32(PC->addr + 8); \
      } \
      if (in_slot) \
      { \
         slot_branch.runs_slot = !likely || take_jump; \
         slot_branch.next = take_jump ? jump_target : PC->addr + 8; \
         return; \
      } \
      if (!likely || take_jump) \
      { \
         int slot_jumped; \
         after_slot = take_jump ? jump_target : PC->addr + 8; \
         PC++; \
         g_dev.r4300.delay_slot=1; \
         UPDATE_DEBUGGER(); \
         PC->ops(); \
         cp0_update_count(); \
         slot_jumped = !g_dev.r4300.delay_slot; \
         g_dev.r4300.delay_slot=0; \
         if (slot_jumped) finish_branches_in_slots(); \
         if (!skip_jump && invalid_code[actual->start>>12]) \
         { \
            jump_to(take_jump && !slot_jumped ? jump_target : PC->addr); \
         } \
         else if (take_jump && !skip_jump && !slot_jumped) \
         { \
            /* A branch in the delay slot can have left the page. */ \
            if ((jump_target ^ actual->start) & ~UINT32_C(0xffc)) { jump_to(jump_target); } \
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
      const int in_slot = g_dev.r4300.delay_slot; \
      const int refused = in_slot && enter_branch_in_slot(cop1); \
      const int take_jump = (condition); \
      const uint32_t jump_target = (destination); \
      int64_t *link_register = (link); \
      if (refused || (cop1 && check_cop1_unusable())) return; \
      if (take_jump && !in_slot && idle_over_page_end(jump_target) && skip_idle_turns()) return; \
      if (link_register != &reg[0]) \
      { \
         *link_register = SE32(PC->addr + 8); \
      } \
      if (in_slot) \
      { \
         slot_branch.runs_slot = !likely || take_jump; \
         slot_branch.next = take_jump ? jump_target : PC->addr + 8; \
         return; \
      } \
      if (!likely || take_jump) \
      { \
         int slot_jumped; \
         after_slot = take_jump ? jump_target : PC->addr + 8; \
         PC++; \
         g_dev.r4300.delay_slot=1; \
         UPDATE_DEBUGGER(); \
         PC->ops(); \
         cp0_update_count(); \
         slot_jumped = !g_dev.r4300.delay_slot; \
         g_dev.r4300.delay_slot=0; \
         if (slot_jumped) finish_branches_in_slots(); \
         if (take_jump && !skip_jump && !slot_jumped) \
         { \
            jump_to(jump_target); \
         } \
         else if (!skip_jump && invalid_code[actual->start>>12]) \
         { \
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
      if (cop1 && check_cop1_unusable()) return; \
      if (!take_jump || g_dev.r4300.delay_slot || !skip_idle_turns()) name(); \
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
 * (DECLARE_JUMP). */
void code_store_hit(uint32_t page)
{
   if (actual == NULL || code_frame(page) != code_frame(actual->start >> 12))
      return;
   invalid_code[actual->start >> 12] = 1;
   if (!g_dev.r4300.delay_slot)
   {
      jump_to(PC->addr);
   }
}

/* A register store may have started a DMA, or an RSP task that made one, over
 * the block being executed. Its page, or for a mapped one the kseg0 page of
 * its frame, is then marked invalid. */
void code_dma_done(void)
{
   uint32_t page, frame;
   if (actual == NULL)
      return;
   page = actual->start >> 12;
   frame = code_frame(page);
   if (invalid_code[page] || (frame != UINT32_MAX && invalid_code[0x80000 | frame]))
      code_store_hit(page);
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
      PC->ops();
   }
   else
   {
      struct precomp_block *blk = actual;
      struct precomp_instr *inst = PC;
      jump_to((PC-1)->addr+4);

      /* When fetching the delay slot raised an exception (a TLB miss on the
       * next page), PC is already the vector and skip_jump makes the branch
       * finish the exception entry; nothing executes here, or the vector's
       * first instruction would run twice. */
      if (!skip_jump)
      {
         PC->ops();
         /* Nor when the slot itself raised one: PC is at the vector, and
          * Count, already up to date there, would count from it to here. A
          * branch in the slot (enter_branch_in_slot) has set PC as well. */
         if (!skip_jump && g_dev.r4300.delay_slot)
         {
            actual = blk;
            PC = inst+1;
         }
      }
   }
}

static int compile_at_pc(void)
{
   uint32_t fetch_address = PC->addr;
   const uint32_t *page = fetch_page(fetch_address);
   /* Translation can take a fetch exception. Preserve its exact BadVAddr,
    * EPC and vector. The memory helper may return RDRAM[0] on that path. */
   if (PC->addr != fetch_address)
      return 0;
#ifdef CORE_DBG
   DebugMessage(M64MSG_INFO, "NOTCOMPILED: addr = %x ops = %lx", PC->addr, (long) PC->ops);
#endif

   /* fetch_page ordered the first words only; decoding may run to the end of
    * the page. */
   {
      const uintptr_t offset = (uintptr_t)page + (fetch_address & 0xfff) - (uintptr_t)g_dev.ri.rdram.dram;
      if (offset < RDRAM_GUARD_SIZE)
         rdram_guard_before_dma_read((uint32_t)offset, 0x1000 - (fetch_address & 0xfff));
   }
   recompile_block(page, blocks[PC->addr >> 12], PC->addr);
   return 1;
}


static void NOTCOMPILED(void)
{
   if (!compile_at_pc())
      return;
   PC->ops();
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
          * this page again. */
         if (!invalid_code[addr>>12]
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

/* Stands for the instruction at an address where no memory answers
 * (is_empty_memory): NOPs up to the next interrupt or memory, run without
 * decoding a block for each page, of which there are 260,000. */
static struct precomp_instr empty_memory_instr;

static void EMPTY_MEMORY(void)
{
   uint32_t addr = PC->addr;
   int due;
   cp0_update_count();
   do
   {
      const uint32_t left = (0x1000 - (addr & 0xFFF)) / 4;
      uint32_t count;
      due = (int)(next_interrupt - g_cp0_regs[CP0_COUNT_REG]);
      count = due <= 0 ? 1 : ((uint32_t)due + count_per_op - 1) / count_per_op;
      if (count > left)
         count = left;
      g_cp0_regs[CP0_COUNT_REG] += count * count_per_op;
      addr += count * 4;
      due = (int)(g_cp0_regs[CP0_COUNT_REG] - next_interrupt) >= 0;
   } while (!due && fetch_translates(addr) && is_empty_memory(fast_mem_access(addr)));
   last_addr = addr;
   jump_to(addr);
   if (due)
      gen_interrupt();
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
    * no check in between, so its fault is still raised here. */
   if (!g_dev.r4300.delay_slot && !fetch_translates(addr))
   {
      fetch_fault_instr.addr = addr;
      fetch_fault_instr.ops = FETCH_FAULT;
      PC = &fetch_fault_instr;
      return;
   }
   if (!g_dev.r4300.delay_slot && is_empty_memory(fast_mem_access(addr)))
   {
      empty_memory_instr.addr = addr;
      empty_memory_instr.ops = EMPTY_MEMORY;
      PC = &empty_memory_instr;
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
         blocks[addr>>12]->block = NULL;
      }
      blocks[addr>>12]->start = addr & ~0xFFF;
      blocks[addr>>12]->end = (addr & ~0xFFF) + 0x1000;
      init_block(blocks[addr>>12]);
   }
   PC=actual->block+((addr-actual->start)>>2);
}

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

void invalidate_cached_interp_code(uint32_t address, size_t size)
{
   if (size == 0)
   {
      /* invalidate everthing */
      memset(invalid_code, 1, 0x100000);
   }
   else
   {
      /* The last word, inclusive: a range may end with the address space. */
      const uint32_t last = (address + (uint32_t)size - 1) & ~UINT32_C(3);
      uint32_t addr = address & ~UINT32_C(3);

      for (;; addr += 4)
      {
         const uint32_t i = addr >> 12;

         if (invalid_code[i] == 0 && blocks[i] != NULL
               && blocks[i]->block[(addr & 0xfff) / 4].ops == current_instruction_table.NOTCOMPILED)
         {
            if (addr == last)
               break;
            continue;
         }
         /* Compiled code, or a page already invalid: on to the next page. */
         invalid_code[i] = 1;
         addr |= 0xffc;
         if (addr >= last)
            break;
      }
   }
}

