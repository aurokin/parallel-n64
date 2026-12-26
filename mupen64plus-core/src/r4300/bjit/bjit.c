/* Block JIT for the VR4300: the portable engine. See bjit.h for the rule
 * the engine keeps, and bjit_emit.h for what a host backend receives.
 *
 * This file forms blocks, keeps them, drops them when their source changes
 * and dispatches to them. It also holds the few C functions generated code
 * calls. Each of those is a transcription of what the pure interpreter does
 * at the same point (pure_interp.c, DECLARE_JUMP), so that a block and the
 * interpreter cannot drift apart in the parts that are hard to see: the
 * delay slot, Count, and when an interrupt is taken. */
#include "bjit.h"
#include "bjit_emit.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "api/callbacks.h"
#include "api/m64p_types.h"
#include "main/device.h"
#include "main/main.h"
#include "main/rom.h"
#include "memory/memory.h"
#include "r4300/cp0_private.h"
#include "r4300/cp1_private.h"
#include "r4300/cpu_time_model.h"
#include "r4300/cpu_time_private.h"
#include "r4300/exception.h"
#include "r4300/fpu.h"
#include "r4300/fpu_ops.h"
#include "r4300/idle_yield.h"
#include "r4300/interrupt.h"
#include "r4300/pure_interp.h"
#include "r4300/r4300.h"
#include "r4300/tlb.h"
#include "ri/rdram_guard.h"

int retro_stop_stepping(void);

int r4300_block_jit;
struct bjit_config bjit_config = { 1, BJIT_INLINE_ALL, 1, BJIT_WARM_UP };
struct bjit_stats bjit_stats;

#define PAGE_SHIFT 12
#define PAGE_SIZE  (1u << PAGE_SHIFT)
#define PAGE_COUNT (RDRAM_MAX_SIZE >> PAGE_SHIFT)
#define MAX_INSNS  128
#define HASH_BITS  15
#define HASH_SIZE  (1u << HASH_BITS)

/* A block is found by its virtual address and is valid for one physical
 * address: the same virtual address can come to mean other memory when the
 * TLB changes. Dispatch translates afresh. Chained entries check the
 * same read LUT slot before executing anything. A block never crosses
 * a virtual page, so one translation covers it. */
struct bjit_block
{
   uint32_t vaddr, paddr;
   uint32_t mapping;                /* exact entry guard, before physical address masking */
   uint32_t count;                  /* instructions, a branch's delay slot included */
   int costed;                      /* the code adds the cost model's cycles itself */
   int waits;                       /* the head of a loop of idle_yield.h */
   void *code;                      /* host code, or NULL: run by run_threaded */
   struct bjit_block *hash_next;
   struct bjit_block *page_next;    /* the other blocks on this physical page */
   struct bjit_insn insns[];
};

static struct bjit_block *hash_table[HASH_SIZE];
/* Cartridge writes change the PI latch, never the instruction bytes. All
 * cartridge blocks share one list for reset, outside the RDRAM store map. */
#define CART_BASE UINT32_C(0x10000000)
static struct bjit_block *page_blocks[PAGE_COUNT + 1];

static unsigned source_page(uint32_t paddr)
{
   return paddr >= CART_BASE ? PAGE_COUNT : paddr >> PAGE_SHIFT;
}

static const uint32_t *source_words(uint32_t paddr)
{
   if (paddr >= CART_BASE)
      return (const uint32_t *)(g_dev.pi.cart_rom.rom + (paddr - CART_BASE));
   return g_dev.ri.rdram.dram + (paddr >> 2);
}

/* Nonzero for a page some block was compiled from. A store that misses every
 * such page cannot have changed code, and that is the only test the inline
 * store path makes. */
static uint8_t code_page[PAGE_COUNT];
/* Blocks dropped while a block may still be running. Their code is released
 * by the dispatcher, never from under the block that caused the drop. */
static struct bjit_block *dead_blocks;
/* The one test between two blocks for everything rare: nonzero while there may
 * be dead blocks, while watching(), and after anything that may have changed
 * mapped_accesses_inline(). Whatever changes WatchLo or whether the TLB has
 * extended entries reports it with bjit_invalidate(0, 0): MTC0, the TLB
 * writes, a loaded state and a reset. */
static int unsettled;
/* Set when any block is dropped. The running block leaves at its next
 * interpreter call, because it may be the one whose source changed. */
static int exit_request;

static uint32_t *pc_addr;
static int native;
/* Blocks report their instructions to the cost model (cpu_time_model.h).
 * Decided when the engine starts; every block is made after that. */
static int charging;
/* Whether kseg0 is cached (Config.K0). Costed blocks are only made while it
 * is; a change drops every block. */
static int kseg0_cached;

/* Whether compiled accesses may go by the TLB's lookup tables. An entry for a
 * 64-bit address is in them under its low 32 bits, for instruction fetches,
 * so while there is one the interpreter's instructions translate. */
static int inline_mapped;

static int mapped_accesses_inline(void)
{
   return (bjit_config.inline_mask & BJIT_INLINE_MAPPED) && !tlb_extended_entries;
}

/* A costed block found that its code is fetched uncached now, and left with
 * the first instruction still to run. */
static int fetch_is_uncached;
static struct bjit_chain_entry chain_table[1u << BJIT_CHAIN_BITS];

static struct bjit_chain_entry *chain_slot(uint32_t vaddr)
{
   return &chain_table[(vaddr >> 2) & ((1u << BJIT_CHAIN_BITS) - 1)];
}

/* The heads of the loops that idle_yield.h may skip, by address, as compiled
 * branches back to them show. Blocks do not jump to such a block: it goes
 * through the dispatcher, which tries the skip. When there is nothing to gain
 * it is offered like any other, until the next event. */
static uint32_t waiting_heads[64];
static struct bjit_chain_entry offers[8];
static unsigned offer_count;

static uint32_t *waiting_head(uint32_t vaddr)
{
   return &waiting_heads[(vaddr >> 2) % (sizeof(waiting_heads) / sizeof(waiting_heads[0]))];
}

static int offers_expired(void)
{
   return offer_count && idle_yield_disturbed && !g_dev.sp.active;
}

/* After an event or an exception, which may have ended what the loop waits for
 * or made room for a skip. While a time-sliced RSP task runs there is none. */
static void withdraw_offers(void)
{
   if (!offers_expired())
      return;
   while (offer_count)
   {
      const struct bjit_chain_entry *const offer = &offers[--offer_count];
      struct bjit_chain_entry *const slot = chain_slot(offer->vaddr);
      if (slot->code == offer->code)
      {
         slot->vaddr = BJIT_CHAIN_EMPTY;
         slot->code = NULL;
      }
   }
}

static int offered(const struct bjit_block *block)
{
   unsigned i;
   for (i = 0; i < offer_count; ++i)
      if (offers[i].vaddr == block->vaddr && offers[i].code == block->code)
         return 1;
   return 0;
}

static void note_waiting_head(uint32_t vaddr);

/* ---- decoding ------------------------------------------------------------ */
#define RS(op) (((op) >> 21) & 31)
#define RT(op) (((op) >> 16) & 31)
#define RD(op) (((op) >> 11) & 31)

/* An instruction the interpreter runs through DECLARE_JUMP: it has a delay
 * slot. The reserved COP1 branch encodings are included; they are left to
 * the interpreter either way. */
static int has_delay_slot(uint32_t op)
{
   switch (op >> 26)
   {
      case 0: return (op & 0x3F) == 8 || (op & 0x3F) == 9;
      case 1:
         switch (RT(op))
         {
            case 0: case 1: case 2: case 3: case 16: case 17: case 18: case 19: return 1;
            default: return 0;
         }
      case 2: case 3: case 4: case 5: case 6: case 7:
      case 20: case 21: case 22: case 23:
         return 1;
      case 17: return RS(op) == 8;
      default: return 0;
   }
}

static int may_store(uint32_t op)
{
   switch (op >> 26)
   {
      case 40: case 41: case 42: case 43: case 44: case 45: case 46:   /* SB SH SWL SW SDL SDR SWR */
      case 56: case 57: case 60: case 61: case 63:                     /* SC SWC1 SCD SDC1 SD */
         return 1;
      default: return 0;
   }
}

/* The kind of an instruction without a delay slot. It follows the decode in
 * InterpretOpcode case for case: the same encodings are no-ops there (a
 * result register of r0) and here. */
static uint8_t decode_plain(uint32_t op)
{
   const unsigned mask = bjit_config.inline_mask;
   uint8_t kind = BJ_INTERP;
   unsigned target = 1;   /* the register an ALU kind writes; r0 makes it a no-op */

   switch (op >> 26)
   {
      case 0:
         target = RD(op);
         switch (op & 0x3F)
         {
            case 0: kind = BJ_SLL; break;
            case 2: kind = BJ_SRL; break;
            case 3: kind = BJ_SRA; break;
            case 4: kind = BJ_SLLV; break;
            case 6: kind = BJ_SRLV; break;
            case 7: kind = BJ_SRAV; break;
            case 15: kind = BJ_NOP; break;              /* SYNC */
            case 16: kind = BJ_MFHI; break;
            case 17: kind = BJ_MTHI; target = 1; break;
            case 18: kind = BJ_MFLO; break;
            case 19: kind = BJ_MTLO; target = 1; break;
            case 20: kind = BJ_DSLLV; break;
            case 22: kind = BJ_DSRLV; break;
            case 23: kind = BJ_DSRAV; break;
            case 33: kind = BJ_ADDU; break;
            case 35: kind = BJ_SUBU; break;
            case 36: kind = BJ_AND; break;
            case 37: kind = BJ_OR; break;
            case 38: kind = BJ_XOR; break;
            case 39: kind = BJ_NOR; break;
            case 42: kind = BJ_SLT; break;
            case 43: kind = BJ_SLTU; break;
            case 45: kind = BJ_DADDU; break;
            case 47: kind = BJ_DSUBU; break;
            case 56: kind = BJ_DSLL; break;
            case 58: kind = BJ_DSRL; break;
            case 59: kind = BJ_DSRA; break;
            case 60: kind = BJ_DSLL32; break;
            case 62: kind = BJ_DSRL32; break;
            case 63: kind = BJ_DSRA32; break;
            /* These write HI and LO whatever rd is. */
            case 24: case 25: case 26: case 27: case 28: case 29: case 30: case 31:
               return (mask & BJIT_INLINE_MULDIV) ? (uint8_t)(BJ_MULT + (op & 7)) : BJ_INTERP;
            /* These trap on overflow whatever the result register. */
            case 32: return (mask & BJIT_INLINE_TRAP) ? BJ_ADD : BJ_INTERP;
            case 34: return (mask & BJIT_INLINE_TRAP) ? BJ_SUB : BJ_INTERP;
            case 44: return (mask & BJIT_INLINE_TRAP) ? BJ_DADD : BJ_INTERP;
            case 46: return (mask & BJIT_INLINE_TRAP) ? BJ_DSUB : BJ_INTERP;
            /* Conditional traps; the code field (rd, sa) is ignored. */
            case 48: case 49: case 50: case 51: case 52: case 54:
               return (mask & BJIT_INLINE_CTRAP) ? (uint8_t)(BJ_TGE + ((op & 0x3F) == 54 ? 5 : (op & 7))) : BJ_INTERP;
            default: return BJ_INTERP;                  /* SYSCALL, BREAK, reserved */
         }
         break;
      case 1:
         /* REGIMM without a delay slot: the immediate traps, or reserved. */
         switch (RT(op))
         {
            case 8: case 9: case 10: case 11: case 12: case 14:
               return (mask & BJIT_INLINE_CTRAP) ? (uint8_t)(BJ_TGEI + (RT(op) == 14 ? 5 : RT(op) - 8)) : BJ_INTERP;
            default: return BJ_INTERP;
         }
      case 8: return (mask & BJIT_INLINE_TRAP) ? BJ_ADDI : BJ_INTERP;
      case 24: return (mask & BJIT_INLINE_TRAP) ? BJ_DADDI : BJ_INTERP;
      case 9: kind = BJ_ADDIU; target = RT(op); break;
      case 10: kind = BJ_SLTI; target = RT(op); break;
      case 11: kind = BJ_SLTIU; target = RT(op); break;
      case 12: kind = BJ_ANDI; target = RT(op); break;
      case 13: kind = BJ_ORI; target = RT(op); break;
      case 14: kind = BJ_XORI; target = RT(op); break;
      case 15: kind = BJ_LUI; target = RT(op); break;
      case 25: kind = BJ_DADDIU; target = RT(op); break;

      case 16:
         /* Random and Count are worked out when they are read, and seven
          * numbers name no register (read_cop0_register). */
         if (RS(op) == 0 && (mask & BJIT_INLINE_COP0) && RD(op) != CP0_RANDOM_REG && RD(op) != CP0_COUNT_REG
               && RD(op) != 7 && !(RD(op) >= 21 && RD(op) <= 25) && RD(op) != 31)
            return BJ_MFC0;
         /* MFC0 and DMFC0 change nothing a block depends on. Every other COP0
          * instruction can change the mapping or the mode (MTC0 to EntryHi
          * or Status, the TLB writes, ERET) or take an interrupt, so the
          * block ends and the dispatcher looks again. */
         return RS(op) <= 1 ? BJ_INTERP : BJ_INTERP_END;

      case 17:
         /* COP1: the transfers, MOV and the basic arithmetic. CFC1 and CTC1
          * (FCR31, the rounding mode, and a CTC1 can raise), the
          * conversions and the compares stay with the interpreter. */
         if ((RS(op) == 16 || RS(op) == 17) && (mask & BJIT_INLINE_FPU_ARITH)
               && ((op & 0x3F) <= 5 || (op & 0x3F) == 7))
            return RS(op) == 16 ? BJ_FARITH_S : BJ_FARITH_D;
         if (mask & BJIT_INLINE_FPU_OTHER)
         {
            const unsigned function = op & 0x3F;
            switch (RS(op))
            {
               case 16: case 17:   /* S, D */
                  if (function >= 48)
                     return BJ_FCOMPARE;
                  if ((function >= 8 && function <= 15) || function == 36 || function == 37
                        || function == (RS(op) == 16 ? 33u : 32u))   /* CVT.D.S, CVT.S.D */
                     return BJ_FCONVERT;
                  break;
               case 20: case 21:   /* W, L */
                  if (function == 32 || function == 33)
                     return BJ_FCONVERT;
                  break;
            }
         }
         if (!(mask & BJIT_INLINE_FPU_MOVE))
            return BJ_INTERP;
         switch (RS(op))
         {
            case 0: return BJ_MFC1;
            case 1: return BJ_DMFC1;
            case 4: return BJ_MTC1;
            case 5: return BJ_DMTC1;
            case 16: return (op & 0x3F) == 6 ? BJ_MOV_S : BJ_INTERP;
            case 17: return (op & 0x3F) == 6 ? BJ_MOV_D : BJ_INTERP;
            default: return BJ_INTERP;
         }
      case 49: return (mask & BJIT_INLINE_FPU_MOVE) ? BJ_LWC1 : BJ_INTERP;
      case 53: return (mask & BJIT_INLINE_FPU_MOVE) ? BJ_LDC1 : BJ_INTERP;
      case 57: return (mask & BJIT_INLINE_FPU_MOVE) ? BJ_SWC1 : BJ_INTERP;
      case 61: return (mask & BJIT_INLINE_FPU_MOVE) ? BJ_SDC1 : BJ_INTERP;

      case 26: return (mask & BJIT_INLINE_UNALIGNED) ? BJ_LDL : BJ_INTERP;
      case 27: return (mask & BJIT_INLINE_UNALIGNED) ? BJ_LDR : BJ_INTERP;
      case 34: return (mask & BJIT_INLINE_UNALIGNED) ? BJ_LWL : BJ_INTERP;
      case 38: return (mask & BJIT_INLINE_UNALIGNED) ? BJ_LWR : BJ_INTERP;
      case 42: return (mask & BJIT_INLINE_UNALIGNED) ? BJ_SWL : BJ_INTERP;
      case 44: return (mask & BJIT_INLINE_UNALIGNED) ? BJ_SDL : BJ_INTERP;
      case 45: return (mask & BJIT_INLINE_UNALIGNED) ? BJ_SDR : BJ_INTERP;
      case 46: return (mask & BJIT_INLINE_UNALIGNED) ? BJ_SWR : BJ_INTERP;

      case 32: return (mask & BJIT_INLINE_LOAD) ? BJ_LB : BJ_INTERP;
      case 33: return (mask & BJIT_INLINE_LOAD) ? BJ_LH : BJ_INTERP;
      case 35: return (mask & BJIT_INLINE_LOAD) ? BJ_LW : BJ_INTERP;
      case 36: return (mask & BJIT_INLINE_LOAD) ? BJ_LBU : BJ_INTERP;
      case 37: return (mask & BJIT_INLINE_LOAD) ? BJ_LHU : BJ_INTERP;
      case 39: return (mask & BJIT_INLINE_LOAD) ? BJ_LWU : BJ_INTERP;
      case 55: return (mask & BJIT_INLINE_LOAD) ? BJ_LD : BJ_INTERP;

      case 40: return (mask & BJIT_INLINE_STORE) ? BJ_SB : BJ_INTERP;
      case 41: return (mask & BJIT_INLINE_STORE) ? BJ_SH : BJ_INTERP;
      case 43: return (mask & BJIT_INLINE_STORE) ? BJ_SW : BJ_INTERP;
      case 63: return (mask & BJIT_INLINE_STORE) ? BJ_SD : BJ_INTERP;

      case 47: return (mask & BJIT_INLINE_COP0) && !charging ? BJ_CACHE : BJ_INTERP;

      default: return BJ_INTERP;
   }

   if (!(mask & BJIT_INLINE_ALU))
      return BJ_INTERP;
   return target ? kind : BJ_NOP;
}

/* Fills a branch the block can run inline. Zero for the COP1 branches, which
 * stay with the interpreter (they check for an unusable coprocessor first). */
static int decode_branch(uint32_t op, uint32_t addr, struct bjit_insn *insn)
{
   const uint32_t relative = addr + 4 + ((uint32_t)(int32_t)(int16_t)op << 2);
   insn->target = relative;
   insn->likely = 0;
   insn->link = 0;
   switch (op >> 26)
   {
      case 0:
         insn->kind = BJ_JR;
         insn->target = 0;
         if ((op & 0x3F) == 9)
            insn->link = (uint8_t)RD(op);
         return 1;
      case 1:
         insn->kind = (RT(op) & 1) ? BJ_BGEZ : BJ_BLTZ;
         insn->likely = (RT(op) & 2) != 0;
         if (RT(op) & 16)
            insn->link = 31;
         return 1;
      case 2: case 3:
         insn->kind = BJ_J;
         insn->target = ((op & UINT32_C(0x3FFFFFF)) << 2) | ((addr + 4) & UINT32_C(0xF0000000));
         if ((op >> 26) == 3)
            insn->link = 31;
         return 1;
      case 17:   /* BC1F BC1T BC1FL BC1TL; other rt values are reserved */
         if (RS(op) != 8 || (RT(op) & 0x1C) || !(bjit_config.inline_mask & BJIT_INLINE_FPU_OTHER))
            return 0;
         insn->kind = (RT(op) & 1) ? BJ_BC1T : BJ_BC1F;
         insn->likely = (RT(op) & 2) != 0;
         return 1;
      case 4: case 20: insn->kind = BJ_BEQ; break;
      case 5: case 21: insn->kind = BJ_BNE; break;
      case 6: case 22: insn->kind = BJ_BLEZ; break;
      case 7: case 23: insn->kind = BJ_BGTZ; break;
      default: return 0;
   }
   insn->likely = (op >> 26) >= 20;
   return 1;
}

/* The interpreter's idle-loop tests (IS_RELATIVE_IDLE_LOOP and
 * IS_ABSOLUTE_IDLE_LOOP): a branch to itself over a NOP skips Count to the
 * next event. Those branches stay with the interpreter. */
static int is_idle_loop(uint32_t op, uint32_t addr, uint32_t slot)
{
   if (slot != 0)
      return 0;
   switch (op >> 26)
   {
      case 0: return 0;
      case 2: case 3:
         return (op & UINT32_C(0x3FFFFFF)) == (addr & UINT32_C(0x0FFFFFFF)) >> 2
             && (addr & UINT32_C(0x0FFFFFFF)) != UINT32_C(0x0FFFFFFC);
      default: return (int16_t)op == -1;
   }
}

static void set_interp(struct bjit_insn *insn, uint8_t kind, int stores)
{
   insn->kind = kind;
   insn->target = 0;
   insn->likely = 0;
   insn->link = 0;
   insn->may_store = (uint8_t)stores;
}

/* The head of the loop of idle_yield.h that the branch closes, or 0. The head
 * words of a yield loop are the two at addr - 8 on the same page; `at` points
 * to the branch in the page's source. */
static uint32_t loop_head(uint32_t op, uint32_t addr, uint32_t slot, const uint32_t *at)
{
   if ((addr & 0xFFF) >= 8 && idle_yield_form(addr, op, slot, at[-2], at[-1]))
      return addr - 8;
   return idle_wait_head(addr, op);
}

/* Decodes the block that starts at `vaddr`. It ends after a branch and its
 * delay slot, after an instruction that must return to the dispatcher, at
 * the end of the page, or at the length limit. */
static unsigned build_plan(uint32_t vaddr, const uint32_t *words, unsigned in_page,
                           struct bjit_insn *insns)
{
   const unsigned limit = in_page < MAX_INSNS ? in_page : MAX_INSNS;
   unsigned n = 0;

   while (n < limit)
   {
      struct bjit_insn *insn = &insns[n];
      const uint32_t op = words[n];
      insn->op = op;
      insn->addr = vaddr + 4 * n;
      insn->charge = 0;
      insn->cost_flags = 0;

      if (has_delay_slot(op))
      {
         /* With the slot on the next page, a branch in the slot, or a slot
          * that must end the block by itself, the interpreter runs the
          * branch and its slot as one step. */
         if (n + 1 < in_page)
         {
            const uint32_t slot_op = words[n + 1];
            if ((bjit_config.inline_mask & BJIT_INLINE_BRANCH)
                  && !has_delay_slot(slot_op)
                  && decode_plain(slot_op) != BJ_INTERP_END
                  && !is_idle_loop(op, insn->addr, slot_op)
                  && decode_branch(op, insn->addr, insn))
            {
               struct bjit_insn *slot = &insns[n + 1];
               const uint32_t head = loop_head(op, insn->addr, slot_op, &words[n]);
               if (head)
                  note_waiting_head(head);
               insn->may_store = 0;
               slot->op = slot_op;
               slot->addr = insn->addr + 4;
               slot->charge = 0;
               slot->cost_flags = 0;
               set_interp(slot, decode_plain(slot_op), may_store(slot_op));
               return n + 2;
            }
            set_interp(insn, BJ_INTERP_END, may_store(slot_op) || has_delay_slot(slot_op));
         }
         else
            set_interp(insn, BJ_INTERP_END, 1);   /* the slot is not known here */
         return n + 1;
      }

      set_interp(insn, decode_plain(op), may_store(op));
      ++n;
      if (insn->kind == BJ_INTERP_END)
         break;
   }
   return n;
}

/* ---- the cost model --------------------------------------------------------- */

/* Kinds the model charges without reading a guest register or any state an
 * instruction of these kinds can change, and that always fall through: the
 * arithmetic, logic and shifts, the HI and LO moves, multiply and divide.
 * Reporting a run of them before the first runs is reporting each before it
 * runs. */
static int charge_is_fixed(uint8_t kind)
{
   return kind >= BJ_NOP && kind <= BJ_DDIVU;
}

/* Kinds charged like those, which may not fall through: an overflow or a
 * trap raises, and a branch has its slot and its tail. One may end a run,
 * since nothing reported after it has yet to run when it leaves. The BC1
 * branches test CU1 through the interpreter's instruction and stay alone. */
static int charge_ends_run(uint8_t kind)
{
   return BJIT_IS_TRAPPING(kind) || BJIT_IS_TRAP(kind)
       || (BJIT_IS_BRANCH(kind) && kind != BJ_BC1F && kind != BJ_BC1T);
}

/* Sets bjit_insn.charge over a plan: where the block calls the model, and
 * for how many instructions. The interpreter reports each instruction
 * right before running it, with the registers as that instruction finds
 * them, and Count takes what was charged wherever time is observed (an
 * exception, an interpreter instruction, a branch's tail). A block keeps
 * both: a call covers more than one instruction only for a run that the
 * model charges alike whatever the registers hold and that cannot be left
 * before its last instruction.
 *
 *   an interpreter instruction   reports itself; no call
 *   a delay slot                 its own call: a likely branch may skip it
 *   loads, stores, COP1          one call each: the charge depends on the
 *                                address or the operands, and they can raise
 *   everything else              one call per run, see above */
static void plan_charges(struct bjit_insn *insns, unsigned count)
{
   unsigned i = 0;

   while (i < count)
   {
      unsigned n = 0;

      if (BJIT_IS_INTERP(insns[i].kind))
      {
         ++i;
         continue;
      }
      if (i == 0 || !BJIT_IS_BRANCH(insns[i - 1].kind))
      {
         while (i + n < count && charge_is_fixed(insns[i + n].kind))
            ++n;
         /* A branch's slot follows it and is never part of its run. */
         if (i + n < count && charge_ends_run(insns[i + n].kind))
            ++n;
      }
      if (n == 0)
         n = 1;
      insns[i].charge = (uint8_t)n;
      i += n;
   }
}

/* The cost model's part of a costed block, settled when the block is made:
 * for each instruction what cpu_time_instruction() would charge, given that
 * its line and the one it loads or stores are in the caches. The numbers and
 * the rules are the model's own (cpu_time_decode, cpu_time_interlock). What
 * depends on the run is left to the code:
 *
 *   the first instruction        what the block before it left in the
 *                                pipeline (bjit_env.cost_enter)
 *   the first in each I-cache line, every load and store
 *                                a compare with the tag, and a call when it
 *                                is another line (cost_fetch, cost_data)
 *   after a store in the block   the data cache is taken to be busy; an
 *                                uncached store takes that back
 *   COP1 arithmetic              cost_fpu where the operands matter
 *   the interpreter's own        report themselves; their cost here is 0
 *
 * Nothing in a block sees the time between two instructions except the
 * calls, so the code adds it once, at the end; a call is given its
 * instruction and adds the part before it from here. */
static void plan_costs(struct bjit_insn *insns, unsigned count, uint32_t itag)
{
   const uint32_t *const cost = cpu_time_settings.cost;
   struct cpu_time_pipe pipe = { 0, CPU_TIME_NO_REGISTER, CPU_TIME_NO_REGISTER, 0, 0 };
   const unsigned access = CPU_TIME_OP_LOAD | CPU_TIME_OP_STORE;
   uint32_t total = 0;
   unsigned i;
   int marked = 0;

   for (i = 0; i < count; ++i)
   {
      struct bjit_insn *insn = &insns[i];
      struct cpu_time_op op;
      const int after_store = i && insns[i - 1].may_store && !BJIT_IS_BRANCH(insns[i - 1].kind);
      unsigned flags = 0;

      cpu_time_decode(insn->op, &op);
      insn->index = (uint8_t)i;
      insn->itag = itag;
      insn->load_stall = cost[CPU_TIME_P_load_interlock];
      insn->cost = 0;
      insn->cost_before = total;
      if (i && !(insn->addr & 31))
         flags |= BJIT_COST_LINE;
      if (i == count - 1)
         flags |= BJIT_COST_LAST;
      if (op.flags & CPU_TIME_OP_DWORD)
         flags |= BJIT_COST_DWORD;
      if (op.flags & CPU_TIME_OP_LIKELY)
         flags |= BJIT_COST_LIKELY;
      if (!BJIT_IS_INTERP(insn->kind))
      {
         insn->cost = cost[CPU_TIME_P_base] + op.latency;
         if (op.flags & CPU_TIME_OP_FPU)
         {
            enum cpu_timing_class cls;
            if (cpu_time_fpu_reads_operands(insn->op))
            {
               flags |= BJIT_COST_FPU;
               insn->fpu_cost = cpu_time_fpu_ordinary_latency(insn->op);
            }
            else
               insn->cost += cpu_time_fpu_latency(insn->op, &cls);
         }
         if (i)
            insn->cost += cpu_time_interlock(&pipe, &op);
         if (after_store && (op.flags & access))
         {
            flags |= BJIT_COST_AFTER_STORE;
            insn->cost += cost[CPU_TIME_P_store_busy];
         }
      }
      if (after_store && ((flags & BJIT_COST_AFTER_STORE) || BJIT_IS_INTERP(insn->kind)))
      {
         insns[i - 1].cost_flags |= BJIT_COST_MARK;
         marked = 1;
      }
      if (marked)
         flags |= BJIT_COST_FLAGS_DIRTY;
      if (i == count - 1 && insn->may_store)
         flags |= BJIT_COST_MARK;
      insn->cost_flags = (uint8_t)flags;
      insn->model = op;
      pipe.gpr_load = op.gpr_load;
      pipe.fpr_load = op.fpr_load;
      pipe.fpu_result = op.fpu_result;
      total += insn->cost;
   }
}

/* ---- the block cache ------------------------------------------------------ */
static unsigned hash_index(uint32_t vaddr)
{
   return (vaddr >> 2) & (HASH_SIZE - 1);
}

/* How often the dispatcher has met the addresses of a hash index with no
 * block to run. Compiling an instruction costs as much as interpreting it
 * many times, and a good part of a game's code runs only a few times: what a
 * new scene brings, code that is rewritten, the rest of a block an interrupt
 * returned into. The engines give the same results, so all this decides is
 * time; addresses that share an index only compile sooner.
 *
 * How often is enough depends on the address, evenly from once to
 * bjit_config.warm_up times. Much of a game's code runs once a picture: with
 * one limit for all, a new scene's code would be compiled in one field again,
 * only later. */
static uint8_t warmth[HASH_SIZE];

/* Where interpreting goes on without another look for a block: the address
 * after the last instruction, up to the next branch or page. */
#define NO_ADDRESS UINT32_C(1)
static uint32_t cold_next = NO_ADDRESS;

static int still_cold(uint32_t pc)
{
   const unsigned index = hash_index(pc);
   uint8_t *const met = &warmth[index];
   const uint32_t scattered = (index * UINT32_C(2654435761)) >> 16;

   if (!bjit_config.warm_up || *met > (scattered * bjit_config.warm_up) >> 16)
      return 0;
   ++*met;
   return 1;
}

/* Takes a block out of the cache. Its memory goes when the dispatcher next
 * runs. */
static void drop_block(struct bjit_block *block)
{
   const unsigned page = source_page(block->paddr);
   struct bjit_block **link;
   for (link = &hash_table[hash_index(block->vaddr)]; *link; link = &(*link)->hash_next)
      if (*link == block)
      {
         *link = block->hash_next;
         break;
      }
   for (link = &page_blocks[page]; *link; link = &(*link)->page_next)
      if (*link == block)
      {
         *link = block->page_next;
         break;
      }
   if (page < PAGE_COUNT && !page_blocks[page])
      code_page[page] = 0;
   if (block->code && chain_slot(block->vaddr)->code == block->code)
   {
      chain_slot(block->vaddr)->vaddr = BJIT_CHAIN_EMPTY;
      chain_slot(block->vaddr)->code = NULL;
   }
   block->hash_next = dead_blocks;
   dead_blocks = block;
   unsettled = 1;
   warmth[hash_index(block->vaddr)] = 0;
   exit_request = 1;
}

static void release_dead_blocks(void)
{
   while (dead_blocks)
   {
      struct bjit_block *block = dead_blocks;
      dead_blocks = block->hash_next;
      if (block->code)
         bjit_backend_release(block->code);
      free(block);
   }
}

/* Drops the blocks whose source overlaps physical [start, end). */
static void invalidate_physical(uint32_t start, uint32_t end)
{
   uint32_t page;
   if (end > RDRAM_MAX_SIZE)
      end = RDRAM_MAX_SIZE;
   if (start >= end)
      return;
   for (page = start >> PAGE_SHIFT; page <= (end - 1) >> PAGE_SHIFT; ++page)
   {
      struct bjit_block *block = page_blocks[page], *next;
      for (; block; block = next)
      {
         next = block->page_next;
         if (block->paddr < end && block->paddr + 4 * block->count > start)
         {
            drop_block(block);
            ++bjit_stats.blocks_invalidated;
         }
      }
   }
}

static void invalidate_everything(void)
{
   unsigned page;
   for (page = 0; page <= PAGE_COUNT; ++page)
      while (page_blocks[page])
         drop_block(page_blocks[page]);
}

void bjit_invalidate(uint32_t address, size_t size)
{
   uint64_t at, end;
   if (!pc_addr)
      return;
   if (size == 0)
   {
      invalidate_everything();
      unsettled = 1;
      return;
   }
   /* 64-bit: a range that reaches the top of the address space must not
    * wrap around. */
   at = address;
   end = at + size;
   while (at < end)
   {
      const uint64_t page_end = (at | (PAGE_SIZE - 1)) + 1;
      const uint64_t chunk_end = page_end < end ? page_end : end;
      uint32_t physical = (uint32_t)at;
      int mapped = 1;
      if ((physical & UINT32_C(0xc0000000)) != UINT32_C(0x80000000))
      {
         /* A store through the TLB reports its virtual address. Either
          * table gives the page; neither has side effects. */
         uint32_t entry = tlb_LUT_w[physical >> PAGE_SHIFT];
         if (!entry)
            entry = tlb_LUT_r[physical >> PAGE_SHIFT];
         mapped = entry != 0;
         physical = (entry & UINT32_C(0xFFFFF000)) | (physical & (PAGE_SIZE - 1));
      }
      if (mapped)
      {
         physical &= UINT32_C(0x1fffffff);
         if (physical < RDRAM_MAX_SIZE)
            invalidate_physical(physical, physical + (uint32_t)(chunk_end - at));
      }
      at = chunk_end;
   }
}

/* Like fast_mem_access, without raising a refill exception on a miss.
 * Only stable backing stores are eligible: RDRAM and the cartridge image.
 * Cartridge code compiles however it is reached: through GoldenEye's fixed
 * 0x7f000000 window, through kseg0 or kseg1 (0x90000000, 0xb0000000), or
 * through a TLB page whose frame lies in the cartridge. Like the
 * interpreter's fetch, it reads the raw image, with no PI latch. Only the
 * first word is checked against the image here; the cartridge offset need
 * not be page aligned, so compile_block bounds decoding by the virtual page
 * and by the end of the image. */
static int code_address(uint32_t pc, uint32_t *paddr, uint32_t *mapping)
{
   uint32_t address = pc;
   *mapping = 0;
   if (pc & 3)
      return 0;
   if ((pc & UINT32_C(0xc0000000)) != UINT32_C(0x80000000))
   {
      address = tlb_rom_address(&g_dev.r4300, pc);
      if (!address)
      {
         *mapping = tlb_LUT_r[pc >> PAGE_SHIFT];
         if (!*mapping)
            return 0;
         address = (*mapping & UINT32_C(0xFFFFF000)) | (pc & (PAGE_SIZE - 1));
      }
   }
   *paddr = address & UINT32_C(0x1ffffffc);
   return *paddr < RDRAM_MAX_SIZE || (*paddr >= CART_BASE && g_dev.pi.cart_rom.rom
         && *paddr - CART_BASE + 4 <= g_dev.pi.cart_rom.rom_size);
}

static struct bjit_block *compile_block(uint32_t vaddr, uint32_t paddr, uint32_t mapping)
{
   struct bjit_insn plan[MAX_INSNS + 2];
   const uint32_t *words = source_words(paddr);
   const unsigned page = source_page(paddr);
   unsigned available = PAGE_SIZE - (vaddr & (PAGE_SIZE - 1));
   /* The only bound on decoding, source_unchanged and check_source past
    * the first word of cartridge code. */
   if (paddr >= CART_BASE && available > g_dev.pi.cart_rom.rom_size - (paddr - CART_BASE))
      available = (unsigned)(g_dev.pi.cart_rom.rom_size - (paddr - CART_BASE));
   /* Decoding reads the page's words as a fetch does (fast_mem_access). */
   if (paddr < CART_BASE)
      rdram_guard_before_dma_read(paddr, available);
   const unsigned count = build_plan(vaddr, words, available / 4, plan);
   const unsigned index = hash_index(vaddr);
   struct bjit_block *block = malloc(sizeof(*block) + count * sizeof(plan[0]));
   if (!block)
      return NULL;
   block->vaddr = vaddr;
   block->paddr = paddr;
   block->mapping = mapping;
   block->count = count;
   block->costed = 0;
   if (charging)
   {
      uint32_t itag = 0;
      /* Inline, a load or store at a kseg0 address only looks for its line in
       * the D-cache, where it may still be when kseg0 is not cached any more. */
      block->costed = native && kseg0_cached && BJIT_COSTS_INLINE && (bjit_config.inline_mask & BJIT_INLINE_COST)
         && (bjit_config.inline_mask & BJIT_INLINE_TAIL) && cpu_time_code_line(vaddr, &itag);
      if (block->costed)
         plan_costs(plan, count, itag);
      else
         plan_charges(plan, count);
   }
   memcpy(block->insns, plan, count * sizeof(plan[0]));
   block->waits = *waiting_head(vaddr) == vaddr;
   block->code = NULL;
   if (native)
   {
      /* The block's own copy of the plan: host code keeps addresses in it
       * (bjit_env.charge) for as long as the block lives. */
      block->code = bjit_backend_compile(block->insns, count, words, mapping,
            block->costed ? BJIT_CODE_COSTED : charging ? BJIT_CODE_REPORTS : 0);
      if (!block->code)
         ++bjit_stats.native_failures;
   }
   block->hash_next = hash_table[index];
   hash_table[index] = block;
   block->page_next = page_blocks[page];
   page_blocks[page] = block;
   if (page < PAGE_COUNT)
      code_page[page] = 1;
   ++bjit_stats.blocks_compiled;
   return block;
}

static int source_unchanged(const struct bjit_block *block)
{
   const uint32_t *words = source_words(block->paddr);
   unsigned i;
   for (i = 0; i < block->count; ++i)
      if (words[i] != block->insns[i].op)
         return 0;
   return 1;
}

/* Lets other blocks jump to this one: only blocks with host code, which
 * check their mapping even when source verification is disabled. */
static void offer_chain(const struct bjit_block *block)
{
   if (block->waits && !offered(block))
      return;
   if (block->code && (bjit_config.inline_mask & BJIT_INLINE_CHAIN))
   {
      chain_slot(block->vaddr)->vaddr = block->vaddr;
      chain_slot(block->vaddr)->code = block->code;
   }
}

static void offer_waiting(const struct bjit_block *block)
{
   if (!block->code)
      return;
   if (offer_count == sizeof(offers) / sizeof(offers[0]))
      return;
   offers[offer_count].vaddr = block->vaddr;
   offers[offer_count++].code = block->code;
   offer_chain(block);
}

static void note_waiting_head(uint32_t vaddr)
{
   struct bjit_block *block;
   if (*waiting_head(vaddr) == vaddr)
      return;
   *waiting_head(vaddr) = vaddr;
   for (block = hash_table[hash_index(vaddr)]; block; block = block->hash_next)
      if (block->vaddr == vaddr)
      {
         block->waits = 1;
         if (block->code && chain_slot(vaddr)->code == block->code)
         {
            chain_slot(vaddr)->vaddr = BJIT_CHAIN_EMPTY;
            chain_slot(vaddr)->code = NULL;
         }
      }
}

/* With verify on, host code compares its own source each time it is
 * entered (bjit_env.check_source) and sets this when it differed, leaving
 * with PC at its address; the dispatcher then compares that block, and
 * every block without host code. */
static int source_changed;

/* The block at `pc`, made if there is none. NULL if its code cannot be
 * compiled or, with `cold` set, is not to be yet. */
static struct bjit_block *find_block(uint32_t pc, int *cold)
{
   struct bjit_block *block;
   uint32_t paddr;
   uint32_t mapping;
   const int recheck = source_changed;
   source_changed = 0;
   if (!code_address(pc, &paddr, &mapping))
      return NULL;
   for (block = hash_table[hash_index(pc)]; block; block = block->hash_next)
      if (block->vaddr == pc && block->paddr == paddr && block->mapping == mapping)
      {
         if (bjit_config.verify && (recheck || !block->code) && !source_unchanged(block))
         {
            /* Something wrote this code without reporting it. */
            ++bjit_stats.verify_failures;
            drop_block(block);
            break;
         }
         offer_chain(block);   /* its slot may have gone to another block */
         return block;
      }
   if (still_cold(pc))
   {
      *cold = 1;
      return NULL;
   }
   block = compile_block(pc, paddr, mapping);
   if (block)
      offer_chain(block);
   return block;
}

/* ---- what generated code calls --------------------------------------------- */

/* After a store by the interpreter: `address` is where its handler wrote,
 * already translated, or what an earlier access left there if this one was
 * refused. Blocks made from those bytes go. The window covers a doubleword
 * from either of its words; dropping too much costs a recompile, never
 * correctness. */
static void note_store(void)
{
   const uint32_t physical = address & UINT32_C(0x1ffffff8);
   if (address != 0 && physical < RDRAM_MAX_SIZE)
      invalidate_physical(physical, physical + 16);
}

/* After an interpreter step inside a block: must the block stop here? It
 * must when the instruction did not fall through (an exception, an interrupt
 * taken after an MTC0), when the machine was told to stop, and when a block
 * was dropped. The interpreter's loop tests the same two stop conditions
 * after every instruction. */
static void bjit_cop1_exception(void);

static int must_leave(uint32_t next)
{
   return (*pc_addr != next) | stop | exit_request | retro_stop_stepping();
}

static int bjit_step(uint32_t next)
{
   pure_interpreter_step();
   return must_leave(next);
}

static int bjit_step_store(uint32_t next)
{
   pure_interpreter_step();
   note_store();
   return must_leave(next);
}

int bjit_idle_yield_step(void)
{
   const uint32_t *word = fast_mem_access(*pc_addr);
   /* The probe has checked that PC translates. A slot on the next page may
    * not follow in memory: count it as a store. */
   const int stores = !word || may_store(word[0]) || (has_delay_slot(word[0])
         && ((*pc_addr & 0xFFF) == 0xFFC || may_store(word[1])));
   pure_interpreter_step();
   if (stores)
      note_store();
   return 1;
}

static void bjit_slot(void)
{
   pure_interpreter_step();
}

static void bjit_slot_store(void)
{
   pure_interpreter_step();
   note_store();
}

/* The four steps above for an instruction its block has reported to the
 * cost model already (bjit_env.slow_*). */
static int bjit_step_charged(uint32_t next)
{
   pure_interpreter_step_charged();
   return must_leave(next);
}

static int bjit_step_store_charged(uint32_t next)
{
   pure_interpreter_step_charged();
   note_store();
   return must_leave(next);
}

static void bjit_slot_charged(void)
{
   pure_interpreter_step_charged();
}

static void bjit_slot_store_charged(void)
{
   pure_interpreter_step_charged();
   note_store();
}

/* bjit_env.charge: the interpreter's report for each of `count`
 * instructions that the block is about to run inline. */
static void bjit_charge(const struct bjit_insn *insns, uint32_t count)
{
   uint32_t i;
   for (i = 0; i < count; ++i)
      cpu_time_instruction(insns[i].addr, insns[i].op);
}

/* ---- costed blocks (bjit_env.cost_*) ---- */

/* The model's state as cpu_time_instruction() finds it before `insn`. */
static void cost_sync(const struct bjit_insn *insn)
{
   struct cpu_time_state *const s = &cpu_time_state;

   if (insn->index)
   {
      const struct bjit_insn *const before = insn - 1;

      if ((insn->cost_flags & BJIT_COST_AFTER_STORE) && !(s->pipe.flags & CPU_TIME_PIPE_CACHED_STORE))
         s->now += cpu_time_settings.cost[CPU_TIME_P_store_busy];   /* cost_resume, cost_data */
      s->now += insn->cost_before;
      cpu_time_totals.instructions += insn->index;
      s->pipe.gpr_load = before->model.gpr_load;
      s->pipe.fpr_load = before->model.fpr_load;
      s->pipe.fpu_result = before->model.fpu_result;
      if (!(before->cost_flags & BJIT_COST_MARK))
         s->pipe.flags = before->cost_flags & BJIT_COST_LIKELY ? CPU_TIME_PIPE_LIKELY : 0;
      s->pipe.pc = before->addr;
   }
   else if (BJIT_IS_INTERP(insn->kind))
      return;   /* nothing has happened: the state is as the block found it */
   /* The code has fetched the line of an inline instruction; one that the
    * interpreter runs fetches its own. */
   s->fetch.line = (BJIT_IS_INTERP(insn->kind) ? insn->addr - 4 : insn->addr) >> 5;
   s->fetch.valid = s->fetch.cached = 1;
}

/* After the interpreter ran `insn` and fell through: back to what the code
 * of the next instruction expects. Nonzero if the block has to leave. */
static int cost_resume(const struct bjit_insn *insn)
{
   struct cpu_time_state *const s = &cpu_time_state;
   const struct bjit_insn *const next = insn + 1;
   const int cached_store = s->pipe.flags & CPU_TIME_PIPE_CACHED_STORE;

   if (insn->cost_flags & BJIT_COST_LAST)
      return 1;
   /* A CACHE instruction may have hit this very line. */
   if (!(next->cost_flags & BJIT_COST_LINE) && !cpu_time_fetch_line(next->addr))
      return 1;
   s->pipe.gpr_load = 0;
   s->pipe.fpr_load = s->pipe.fpu_result = CPU_TIME_NO_REGISTER;
   s->pipe.flags = insn->cost_flags & BJIT_COST_MARK ? cached_store : 0;
   if ((next->cost_flags & BJIT_COST_AFTER_STORE) && !cached_store)
      s->now -= cpu_time_settings.cost[CPU_TIME_P_store_busy];
   s->now -= insn->cost_before + insn->cost;
   cpu_time_totals.instructions -= insn->index + 1;
   return 0;
}

static int cost_enter(const struct bjit_insn *insn)
{
   if (cpu_time_enter(insn->addr, insn->op, &insn->model, insn->itag))
      return 1;
   fetch_is_uncached = 1;
   return 0;
}

static int cost_step(const struct bjit_insn *insn)
{
   cost_sync(insn);
   *pc_addr = insn->addr;
   pure_interpreter_step();
   if (insn->may_store)
      note_store();
   if (insn->kind == BJ_INTERP_END || BJIT_IS_BRANCH(insn->kind) || must_leave(insn->addr + 4))
      return 1;
   return cost_resume(insn);
}

static void cost_slot(const struct bjit_insn *insn)
{
   cost_sync(insn);
   *pc_addr = insn->addr;
   g_dev.r4300.delay_slot = 1;
   pure_interpreter_step();
   if (insn->may_store)
      note_store();
}

static void cost_fetch(const struct bjit_insn *insn, uint32_t unused)
{
   struct cpu_time_state *const s = &cpu_time_state;
   uint32_t early = 0;

   (void)unused;
   if ((insn->cost_flags & BJIT_COST_AFTER_STORE) && !(s->pipe.flags & CPU_TIME_PIPE_CACHED_STORE))
      early = cpu_time_settings.cost[CPU_TIME_P_store_busy];
   s->now += insn->cost_before + early;
   s->fetch.valid = 0;   /* it still names a line the code has left */
   cpu_time_fetch_line(insn->addr);
   s->now -= insn->cost_before + early;
}

static void cost_data(const struct bjit_insn *insn, uint32_t vaddr)
{
   struct cpu_time_state *const s = &cpu_time_state;
   const uint32_t busy = cpu_time_settings.cost[CPU_TIME_P_store_busy];
   const uint32_t lag = insn->cost_before + insn->cost;
   int cached_store;

   s->now += lag;
   if (!(insn->cost_flags & BJIT_COST_AFTER_STORE))
      s->pipe.flags = 0;
   else if (s->pipe.flags & CPU_TIME_PIPE_CACHED_STORE)
      s->now -= busy;   /* it is in `cost`; the model decides now */
   cached_store = cpu_time_access(vaddr, insn->op, BJIT_IS_STORE(insn->kind),
         (insn->cost_flags & BJIT_COST_DWORD) != 0);
   s->pipe.flags = cached_store && (insn->cost_flags & BJIT_COST_MARK) ? CPU_TIME_PIPE_CACHED_STORE : 0;
   if (!cached_store && !(insn->cost_flags & BJIT_COST_LAST) && (insn[1].cost_flags & BJIT_COST_AFTER_STORE))
      s->now -= busy;
   s->now -= lag;
}

static void cost_cop1_exception(const struct bjit_insn *insn)
{
   struct cpu_time_state *const s = &cpu_time_state;

   s->now += insn->cost_before + insn->cost;
   cpu_time_totals.instructions += insn->index + 1;
   s->fetch.line = insn->addr >> 5;
   s->fetch.valid = s->fetch.cached = 1;
   s->pipe.pc = insn->addr;
   bjit_cop1_exception();   /* clears the rest of the pipeline */
}

/* The end of a branch, after its delay slot: DECLARE_JUMP from the call to
 * cp0_update_count() on. PC is past the slot, or at an exception vector if
 * the slot raised one (skip_jump then keeps the branch from being taken).
 * A likely branch that is not taken arrives with taken 0 and PC past the
 * slot it skipped, which is the macro's other arm. */
static void bjit_branch_tail(uint32_t taken, uint32_t target)
{
   cp0_update_count();
   g_dev.r4300.delay_slot = 0;
   if (taken && !skip_jump)
   {
      *pc_addr = target;
      if (target & 3)
         address_error_exception((uint64_t)(int64_t)(int32_t)target, 2);
   }
   last_addr = *pc_addr;
   if ((int)(g_cp0_regs[CP0_COUNT_REG] - next_interrupt) >= 0)
      gen_interrupt();
}

/* bjit_env.next_block: the code of the block at PC as a block's own tail
 * finds it, by the chain table. Whatever bjit_execute() checks between two
 * blocks sends the caller back to it: a stop, what `unsettled` stands for (a
 * loaded state is one), another cache mode of kseg0, and a line the model has
 * as uncached. It comes after an event and after an MTC0, which may let one
 * in, so the offers of loops that wait may have ended. */
static void *bjit_next_block(void)
{
   const struct bjit_chain_entry *next;

   if (stop | exit_request | unsettled | fetch_is_uncached | retro_stop_stepping())
      return NULL;
   if (charging && (((g_cp0_regs[CP0_CONFIG_REG] & 7) != 2) != kseg0_cached
            || (cpu_time_state.fetch.valid && !cpu_time_state.fetch.cached)))
      return NULL;
   withdraw_offers();
   next = chain_slot(*pc_addr);
   return next->vaddr == *pc_addr ? next->code : NULL;
}

/* bjit_env.event: takes the event that is due. At N64 speed the RSP's wakes
 * come about every thirty instructions, and the dispatcher's search costs more
 * than most of them do. */
static void *bjit_event(void)
{
   gen_interrupt();
   return bjit_next_block();
}

/* What a COP1 arithmetic instruction does when the shared function in
 * fpu_ops.c returned zero (COP1_EXCEPTION in mips_instructions.def). FCR31
 * has been updated by then, so this is not a re-run of the instruction. */
static void bjit_cop1_exception(void)
{
   set_exception_cause(CP0_CAUSE_EXCCODE_FPE);
   exception_general();
}

static int bjit_fpu_arith_s(int op, uint32_t fs, uint32_t ft, uint32_t *result)
{
   return fpu_arith_s((enum fpu_arith)op, fs, ft, result);
}

static int bjit_fpu_arith_d(int op, uint64_t fs, uint64_t ft, uint64_t *result)
{
   return fpu_arith_d((enum fpu_arith)op, fs, ft, result);
}

static uint64_t fpu_result;

/* The conversions (mips_instructions.def, ROUND_L_D to CVT_D_W) without
 * their CU1 test and exception: fs through reg_cop1_fs_simple for S and W,
 * reg_cop1_double for D and L; a single result clears fd's upper half, a
 * word result is sign-extended. */
static int bjit_fpu_convert(uint32_t op)
{
   static const enum fpu_round round[4] = { FPU_ROUND_NEAREST, FPU_ROUND_ZERO, FPU_ROUND_UP, FPU_ROUND_DOWN };
   const unsigned fs = (op >> 11) & 0x1F, fd = (op >> 6) & 0x1F, function = op & 0x3F;
   const unsigned fmt = RS(op);
   int64_t integer = 0;
   uint64_t wide = 0;
   uint32_t narrow = 0;
   int ok, narrow_result = 0;

   if (function < 32 || function >= 36)
   {
      /* ROUND TRUNC CEIL FLOOR to L (8-11) or W (12-15), CVT.W (36), CVT.L (37). */
      const enum fpu_round mode = function >= 36 ? FPU_ROUND_CURRENT : round[function & 3];
      const int is_long = function >= 36 ? function == 37 : function < 12;
      ok = fmt == 16 ? fpu_to_int_s(*(const uint32_t *)reg_cop1_fs_simple[fs], mode, is_long, &integer)
                     : fpu_to_int_d(*(const uint64_t *)reg_cop1_double[fs], mode, is_long, &integer);
      wide = (uint64_t)integer;
   }
   else if (function == 32)   /* CVT.S from D, W or L */
   {
      ok = fmt == 17 ? fpu_cvt_s_d(*(const uint64_t *)reg_cop1_double[fs], &narrow)
         : fmt == 20 ? fpu_cvt_s_int(*(const int32_t *)reg_cop1_fs_simple[fs], 0, &narrow)
         :             fpu_cvt_s_int(*(const int64_t *)reg_cop1_double[fs], 1, &narrow);
      narrow_result = 1;
   }
   else   /* 33, CVT.D from S, W or L */
      ok = fmt == 16 ? fpu_cvt_d_s(*(const uint32_t *)reg_cop1_fs_simple[fs], &wide)
         : fmt == 20 ? fpu_cvt_d_int(*(const int32_t *)reg_cop1_fs_simple[fs], 0, &wide)
         :             fpu_cvt_d_int(*(const int64_t *)reg_cop1_double[fs], 1, &wide);
   if (!ok)
      return 0;
   if (narrow_result)
   {
      ((uint32_t *)reg_cop1_fgr[fd])[COP1_LO_WORD] = narrow;
      ((uint32_t *)reg_cop1_fgr[fd])[COP1_HI_WORD] = 0;
   }
   else
      *(uint64_t *)reg_cop1_fgr[fd] = wide;
   return 1;
}

/* C.cond.S and C.cond.D (mips_instructions.def C_F_S ... C_NGT_D) without
 * their CU1 test and exception: fs through reg_cop1_fs_simple or
 * reg_cop1_double, ft through reg_cop1_fgr; fpu.h writes FCR31. */
static int bjit_fpu_compare(uint32_t op)
{
   typedef int (*compare_s)(const float *, const float *);
   typedef int (*compare_d)(const double *, const double *);
   static const compare_s single[16] = {
      c_f_s, c_un_s, c_eq_s, c_ueq_s, c_olt_s, c_ult_s, c_ole_s, c_ule_s,
      c_sf_s, c_ngle_s, c_seq_s, c_ngl_s, c_lt_s, c_nge_s, c_le_s, c_ngt_s };
   static const compare_d dbl[16] = {
      c_f_d, c_un_d, c_eq_d, c_ueq_d, c_olt_d, c_ult_d, c_ole_d, c_ule_d,
      c_sf_d, c_ngle_d, c_seq_d, c_ngl_d, c_lt_d, c_nge_d, c_le_d, c_ngt_d };
   const unsigned ft = RT(op), fs = (op >> 11) & 0x1F, cond = op & 0xF;
   if (RS(op) == 16)
      return !single[cond](reg_cop1_fs_simple[fs], (const float *)reg_cop1_fgr[ft] + COP1_LO_WORD);
   return !dbl[cond](reg_cop1_double[fs], (const double *)reg_cop1_fgr[ft]);
}

/* A block without host code: every instruction through the interpreter. The
 * interpreter runs a branch together with its slot. */
static void run_threaded(const struct bjit_block *block)
{
   unsigned i;
   for (i = 0; i < block->count; ++i)
   {
      const struct bjit_insn *insn = &block->insns[i];
      const int stores = insn->may_store || (BJIT_IS_BRANCH(insn->kind) && block->insns[i + 1].may_store);
      if ((stores ? bjit_step_store : bjit_step)(insn->addr + 4))
         return;
      if (insn->kind == BJ_INTERP_END || BJIT_IS_BRANCH(insn->kind))
         return;
   }
}

/* ---- the engine ------------------------------------------------------------- */

/* Whether something is watched or a watch exception waits. Blocks hold accesses
 * that do not ask WatchLo, and MFC0s that would show the waiting exception's
 * bit of Cause. There are no blocks to chain to then: the MTC0 that sets
 * WatchLo drops them all. */
static int watching(void)
{
   return (g_cp0_regs[CP0_WATCHLO_REG] & (CP0_WATCHLO_R | CP0_WATCHLO_W))
      || (g_cp0_regs[CP0_CAUSE_REG] & CP0_CAUSE_WATCH_WAITS);
}

/* Deals with what `unsettled` stands for. Returns watching(): the interpreter
 * steps while that holds, and the flag stays up. */
static int settle(void)
{
   if (inline_mapped != mapped_accesses_inline())
   {
      inline_mapped = !inline_mapped;
      invalidate_everything();
   }
   release_dead_blocks();
   unsettled = watching();
   return unsettled;
}

void bjit_execute(void)
{
   while (!stop && !retro_stop_stepping())
   {
      struct bjit_block *block;
      const uint32_t pc = *pc_addr;
      int cold = pc == cold_next, watched;
      cold_next = NO_ADDRESS;
      withdraw_offers();
      if (charging)
      {
         const int cached = (g_cp0_regs[CP0_CONFIG_REG] & 7) != 2;
         if (cached != kseg0_cached)
         {
            kseg0_cached = cached;
            invalidate_everything();
         }
      }
      watched = unsettled && settle();
      block = cold || watched ? NULL : find_block(pc, &cold);
      /* A line first fetched uncached stays so for the model until another
       * one is fetched, whatever has changed since. */
      if (block && block->costed && (fetch_is_uncached || (cpu_time_state.fetch.valid
                  && !cpu_time_state.fetch.cached && cpu_time_state.fetch.line == pc >> 5)))
         block = NULL;
      fetch_is_uncached = 0;
      if (!block)
      {
         ++bjit_stats.interpreter_steps;
         if (!cold && (*pc_addr & UINT32_C(0xC0000003)) == UINT32_C(0x80000000)
               && (*pc_addr & UINT32_C(0x1FFFFFFF)) < RDRAM_MAX_SIZE
               && !watched)
            ++bjit_stats.interpreter_steps_rdram;
         /* Code outside the cache (e.g. SP memory) can still write a
          * cached RDRAM page, including from a branch delay slot. */
         pure_interpreter_step();
         note_store();
         if (cold && *pc_addr == pc + 4 && (*pc_addr & (PAGE_SIZE - 1)))
            cold_next = *pc_addr;
         continue;
      }
      if (block->waits && !offered(block))
      {
         const int ran = idle_yield_after_jump(pc, bjit_idle_yield_step);
         if (ran > 0)
            continue;
         if (ran < 0)
            offer_waiting(block);
      }
      exit_request = 0;
      ++bjit_stats.blocks_run;
      if (block->code)
         bjit_backend_enter(block->code);
      else
         run_threaded(block);
   }
}

/* Run switches for measuring the engine in the emulator, where the
 * frontend offers no options for it:
 *   PARALLEL_N64_BJIT_VERIFY=0|1   compare each block's source with memory
 *                                  before it runs (bjit_config.verify)
 *   PARALLEL_N64_BJIT_INLINE=MASK  BJIT_INLINE_* bits (bjit_config.inline_mask)
 *   PARALLEL_N64_BJIT_WARM_UP=N    bjit_config.warm_up, 0 to 255
 * Unset, the configuration is left as it is. */
static void read_run_switches(void)
{
   const char *verify = getenv("PARALLEL_N64_BJIT_VERIFY");
   const char *mask = getenv("PARALLEL_N64_BJIT_INLINE");
   const char *warm_up = getenv("PARALLEL_N64_BJIT_WARM_UP");
   if (verify && *verify)
      bjit_config.verify = strtol(verify, NULL, 0) != 0;
   if (mask && *mask)
      bjit_config.inline_mask = (unsigned)strtoul(mask, NULL, 0) & BJIT_INLINE_ALL;
   if (warm_up && *warm_up)
      bjit_config.warm_up = (unsigned)strtoul(warm_up, NULL, 0) & 0xFF;
}

void bjit_init(void)
{
   struct bjit_env env;
   struct memory_guard_wrappers guard;
   size_t i;

   bjit_shutdown();
   read_run_switches();
   pc_addr = &PC->addr;
   source_changed = 0;
   unsettled = 1;
   cold_next = NO_ADDRESS;
   memset(warmth, 0, sizeof(warmth));
   memset(waiting_heads, 0, sizeof(waiting_heads));
   offer_count = 0;
   /* The switch, not cpu_time_driving, which power-on sets and which may
    * not have run yet: with this engine selected the two are equal. */
   charging = cpu_time_settings.requested != 0;

   memset(&env, 0, sizeof(env));
   env.reg = reg;
   env.hi = &hi;
   env.lo = &lo;
   env.pc = pc_addr;
   env.delay_slot = &g_dev.r4300.delay_slot;
   env.cached_load = &g_dev.r4300.cached_load;
   env.rdram = (uint8_t *)g_dev.ri.rdram.dram;
   env.code_page = code_page;
   env.cp0_status = &g_cp0_regs[CP0_STATUS_REG];
   env.cp0_regs = g_cp0_regs;
   env.fpr_simple = (void **)reg_cop1_simple;
   env.fpr_double = (void **)reg_cop1_double;
   env.fpr_full = (void **)reg_cop1_fgr;
   env.fpr_fs_simple = (void **)reg_cop1_fs_simple;
   env.fpu_arith_s = bjit_fpu_arith_s;
   env.fpu_arith_d = bjit_fpu_arith_d;
   env.cop1_exception = bjit_cop1_exception;
   env.fpu_result = &fpu_result;
   env.fpu_convert = bjit_fpu_convert;
   env.fpu_compare = bjit_fpu_compare;
   env.fcr31 = &FCR31;
   env.readmem[0] = readmemb;   env.readmem[1] = readmemh;
   env.readmem[2] = readmem;    env.readmem[3] = readmemd;
   env.writemem[0] = writememb; env.writemem[1] = writememh;
   env.writemem[2] = writemem;  env.writemem[3] = writememd;
   env.read_rdram[0] = read_rdramb;   env.read_rdram[1] = read_rdramh;
   env.read_rdram[2] = read_rdram;    env.read_rdram[3] = read_rdramd;
   env.rdram_store_handler = g_dev.r4300.rdram_store_handler;
   memory_get_guard_wrappers(&guard);
   memcpy(env.read_guarded, guard.read, sizeof(guard.read));
   memcpy(env.write_guarded, guard.write, sizeof(guard.write));
   env.guard_over_plain = guard.over_plain;
   env.guard_page = rdram_guard_page;
   env.guard_load_flags = RDRAM_GUARD_PAGE_OUTPUT;
   env.guard_store_flags = RDRAM_GUARD_PAGE_INPUT | RDRAM_GUARD_PAGE_OUTPUT;
   inline_mapped = mapped_accesses_inline();
   env.inline_mapped = &inline_mapped;
   env.read_nomem[0] = read_nomemb;   env.read_nomem[1] = read_nomemh;
   env.read_nomem[2] = read_nomem;    env.read_nomem[3] = read_nomemd;
   env.write_nomem[0] = write_nomemb; env.write_nomem[1] = write_nomemh;
   env.write_nomem[2] = write_nomem;  env.write_nomem[3] = write_nomemd;
   env.tlb_lut_r = tlb_LUT_r;
   env.tlb_lut_w = tlb_LUT_w;
   env.step = bjit_step;
   env.step_store = bjit_step_store;
   env.slot = bjit_slot;
   env.slot_store = bjit_slot_store;
   env.branch_tail = bjit_branch_tail;
   env.slow_step = charging ? bjit_step_charged : bjit_step;
   env.slow_step_store = charging ? bjit_step_store_charged : bjit_step_store;
   env.slow_slot = charging ? bjit_slot_charged : bjit_slot;
   env.slow_slot_store = charging ? bjit_slot_store_charged : bjit_slot_store;
   env.charge = bjit_charge;
   env.cost_enter = cost_enter;
   env.cost_step = cost_step;
   env.cost_slot = cost_slot;
   env.cost_fetch = cost_fetch;
   env.cost_data = cost_data;
   env.cost_fpu = cpu_time_charge_fpu;
   env.cost_cop1_exception = cost_cop1_exception;
   env.cost_state = &cpu_time_state;
   env.cost_instructions = &cpu_time_totals.instructions;
   env.mapping_generation = &tlb_mapping_generation;
   kseg0_cached = 1;
   fetch_is_uncached = 0;
   env.inline_tail = (bjit_config.inline_mask & BJIT_INLINE_TAIL) != 0;
   env.count = &g_cp0_regs[CP0_COUNT_REG];
   env.last_addr = &last_addr;
   env.next_interrupt = &next_interrupt;
   env.skip_jump = &skip_jump;
   env.count_per_op = &count_per_op;
   env.count_shift = count_shift;
   env.count_rest = &count_rest;
   env.event = bjit_event;
   env.next_block = bjit_next_block;
   env.chain = (env.inline_tail && (bjit_config.inline_mask & BJIT_INLINE_CHAIN)) ? chain_table : NULL;
   env.check_source = bjit_config.verify;
   env.source_changed = &source_changed;
   for (i = 0; i < sizeof(chain_table) / sizeof(chain_table[0]); ++i)
   {
      chain_table[i].vaddr = BJIT_CHAIN_EMPTY;
      chain_table[i].code = NULL;
   }

   native = bjit_config.native && bjit_backend_init(&env);
   if (bjit_config.native && !native)
      DebugMessage(M64MSG_WARNING, "Block JIT: no host backend, running blocks through the interpreter");
}

void bjit_shutdown(void)
{
   if (!pc_addr)
      return;
   /* Counts since the process started. "found stale" is the number of
    * blocks whose source changed without a report (only with verify on):
    * a writer that does not call invalidate_r4300_cached_code. */
   DebugMessage(M64MSG_INFO, "Block JIT: verify %d, inline 0x%x; %" PRIu64 " blocks compiled, %" PRIu64
         " run, %" PRIu64 " dropped, %" PRIu64 " instructions outside blocks, %" PRIu64
         " without host code, %" PRIu64 " found stale",
         bjit_config.verify, bjit_config.inline_mask, bjit_stats.blocks_compiled, bjit_stats.blocks_run,
         bjit_stats.blocks_invalidated, bjit_stats.interpreter_steps, bjit_stats.native_failures,
         bjit_stats.verify_failures);
   invalidate_everything();
   release_dead_blocks();
   if (native)
      bjit_backend_shutdown();
   native = 0;
   exit_request = 0;
   pc_addr = NULL;
}
