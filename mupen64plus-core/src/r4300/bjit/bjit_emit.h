/* Block JIT: the boundary between the portable engine (bjit.c) and a host
 * backend. The engine decodes a block into a plan of bjit_insn; a backend
 * turns the plan into host code. The header is plain C so that the engine
 * never sees the emitter library. */
#ifndef M64P_R4300_BJIT_EMIT_H
#define M64P_R4300_BJIT_EMIT_H

#include <stdint.h>

#include "r4300/cache_op.h"
#include "r4300/cpu_time_private.h"

#ifdef __cplusplus
extern "C" {
#endif

/* What a block does with one instruction. The inline kinds have the same
 * names and exactly the semantics of the interpreter's instructions
 * (mips_instructions.def). */
enum bjit_kind
{
   /* The interpreter's own instruction. */
   BJ_INTERP,         /* then continue if PC moved to the next instruction */
   BJ_INTERP_END,     /* then leave the block (branches, ERET, TLB and COP0 writes) */

   BJ_NOP,
   BJ_ADDU, BJ_SUBU, BJ_AND, BJ_OR, BJ_XOR, BJ_NOR, BJ_SLT, BJ_SLTU, BJ_DADDU, BJ_DSUBU,
   BJ_ADDIU, BJ_SLTI, BJ_SLTIU, BJ_ANDI, BJ_ORI, BJ_XORI, BJ_LUI, BJ_DADDIU,
   BJ_SLL, BJ_SRL, BJ_SRA, BJ_SLLV, BJ_SRLV, BJ_SRAV,
   BJ_DSLL, BJ_DSRL, BJ_DSRA, BJ_DSLL32, BJ_DSRL32, BJ_DSRA32, BJ_DSLLV, BJ_DSRLV, BJ_DSRAV,
   BJ_MFHI, BJ_MFLO, BJ_MTHI, BJ_MTLO,
   /* HI and LO only; the rd field is ignored. In the order of their function
    * codes, 24 to 31. */
   BJ_MULT, BJ_MULTU, BJ_DIV, BJ_DIVU, BJ_DMULT, BJ_DMULTU, BJ_DDIV, BJ_DDIVU,

   /* Inline until they would raise an exception; then the interpreter's
    * instruction raises it. */
   BJ_ADD, BJ_SUB, BJ_DADD, BJ_DSUB, BJ_ADDI, BJ_DADDI,                  /* overflow */
   /* The conditional traps: TGE TGEU TLT TLTU TEQ TNE with a register, then
    * the same six with an immediate (TGEI ... TNEI). */
   BJ_TGE, BJ_TGEU, BJ_TLT, BJ_TLTU, BJ_TEQ, BJ_TNE,
   BJ_TGEI, BJ_TGEIU, BJ_TLTI, BJ_TLTIU, BJ_TEQI, BJ_TNEI,
   /* COP1 transfers: inline when Status.CU1 is set, through the register
    * view tables (bjit_env.fpr_*), which follow Status.FR. */
   BJ_MFC1, BJ_DMFC1, BJ_MTC1, BJ_DMTC1, BJ_MOV_S, BJ_MOV_D,
   /* COP1 ADD SUB MUL DIV SQRT ABS NEG (the function code, 0-5 and 7,
    * selects which): the shared fpu_ops.c function is called directly. */
   BJ_FARITH_S, BJ_FARITH_D,
   /* The COP1 conversions and compares: bjit_env.fpu_convert or
    * fpu_compare does the instruction after the CU1 test. */
   BJ_FCONVERT, BJ_FCOMPARE,
   /* MFC0 of a register whose word in memory is its value, inline in kernel
    * mode; the interpreter's instruction tests Status.CU0 in the others. */
   BJ_MFC0,
   /* CACHE when nothing models the caches: only its address test is left. */
   BJ_CACHE,
   /* Memory: inline for RDRAM through kseg0 or kseg1. */
   BJ_LB, BJ_LBU, BJ_LH, BJ_LHU, BJ_LW, BJ_LWU, BJ_LD,
   BJ_LWL, BJ_LWR, BJ_LDL, BJ_LDR, BJ_LWC1, BJ_LDC1,
   BJ_SB, BJ_SH, BJ_SW, BJ_SD,
   BJ_SWL, BJ_SWR, BJ_SDL, BJ_SDR, BJ_SWC1, BJ_SDC1,

   /* Branches: followed in the plan by their delay slot, which ends the
    * block. `target` is the destination, except for BJ_JR (register rs). */
   BJ_BEQ, BJ_BNE, BJ_BLEZ, BJ_BGTZ, BJ_BLTZ, BJ_BGEZ, BJ_J, BJ_JR,
   /* BC1F and BC1T, likely or not: FCR31's condition bit, behind the CU1
    * test, which comes before the delay slot. */
   BJ_BC1F, BJ_BC1T
};

struct bjit_insn
{
   uint32_t op;       /* the instruction word */
   uint32_t addr;     /* its virtual address */
   uint32_t target;   /* branches: destination */
   uint8_t kind;      /* enum bjit_kind */
   uint8_t likely;    /* branches: the slot runs only when taken */
   uint8_t link;      /* branches: register that receives the return address, or 0 */
   uint8_t may_store; /* run by the interpreter, it may write memory */
   /* The cost model (cpu_time_model.h). Nonzero: before this instruction,
    * and before the condition of a branch whose slot this is has gone from
    * the host's flags, call bjit_env.charge for this instruction and the
    * charge - 1 that follow it. Zero everywhere when the model is off, and
    * for an instruction the interpreter runs, which reports itself. An
    * inline instruction that gives up to the interpreter's has been
    * reported: it goes through bjit_env.slow_*. */
   uint8_t charge;

   /* The same for a costed block (BJIT_CODE_COSTED), which has `charge` zero
    * and adds the cycles itself. All of it is known when the block is made;
    * bjit.c, plan_costs, says what each part assumes. */
   uint8_t cost_flags;    /* BJIT_COST_* */
   uint8_t index;         /* its place in the block */
   uint32_t cost_before;  /* cycles of the instructions before it in the block */
   uint32_t cost;         /* its own */
   uint32_t itag;         /* the I-cache tag its line has when it hits */
   uint32_t load_stall;   /* the block's first: the wait for a load into its rs or rt just before */
   uint32_t fpu_cost;     /* BJIT_COST_FPU: its latency with ordinary operands */
   struct cpu_time_op model;   /* cpu_time_decode(op) */
};

/* Not the block's first instruction, and the first of its I-cache line. */
#define BJIT_COST_LINE        1
/* A store that the next instruction, or whatever runs after the block,
 * needs the outcome of: it leaves in the pipeline's flags whether it wrote
 * the data cache. */
#define BJIT_COST_MARK        2
/* `cost` includes the wait for the data cache after a cached store. */
#define BJIT_COST_AFTER_STORE 4
/* A COP1 instruction whose latency depends on its operands: not in `cost`,
 * the block calls bjit_env.cost_fpu, or adds fpu_cost itself once it has
 * seen that neither operand ends the operation early. */
#define BJIT_COST_FPU         8
#define BJIT_COST_DWORD       16
/* A likely branch: the pipeline says so to the instruction after it. */
#define BJIT_COST_LIKELY      32
/* A store in the block before this instruction has BJIT_COST_MARK, so the
 * pipeline's flags in memory may not be zero. */
#define BJIT_COST_FLAGS_DIRTY 64
#define BJIT_COST_LAST        128

#define BJIT_IS_BRANCH(kind) ((kind) >= BJ_BEQ)
#define BJIT_IS_TRAPPING(kind) ((kind) >= BJ_ADD && (kind) <= BJ_DADDI)
#define BJIT_IS_LOAD(kind)   ((kind) >= BJ_LB && (kind) <= BJ_LDC1)
#define BJIT_IS_STORE(kind)  ((kind) >= BJ_SB && (kind) <= BJ_SDC1)
/* The partial loads and stores, which merge with the register or memory. */
#define BJIT_IS_UNALIGNED(kind) (((kind) >= BJ_LWL && (kind) <= BJ_LDR) || ((kind) >= BJ_SWL && (kind) <= BJ_SDR))
#define BJIT_IS_FPU_MOVE(kind) ((kind) >= BJ_MFC1 && (kind) <= BJ_MOV_D)
#define BJIT_IS_FPU_ARITH(kind) ((kind) == BJ_FARITH_S || (kind) == BJ_FARITH_D)
#define BJIT_IS_FPU_CALL(kind) ((kind) == BJ_FCONVERT || (kind) == BJ_FCOMPARE)
#define BJIT_IS_COP0(kind)   ((kind) == BJ_MFC0 || (kind) == BJ_CACHE)
/* The memory and transfer kinds that test Status.CU1 first. */
#define BJIT_IS_COP1(kind)   (BJIT_IS_FPU_MOVE(kind) || (kind) == BJ_LWC1 || (kind) == BJ_LDC1 \
                              || (kind) == BJ_SWC1 || (kind) == BJ_SDC1)
#define BJIT_IS_INTERP(kind) ((kind) <= BJ_INTERP_END)
#define BJIT_IS_MULDIV(kind) ((kind) >= BJ_MULT && (kind) <= BJ_DDIVU)
#define BJIT_IS_TRAP(kind)   ((kind) >= BJ_TGE && (kind) <= BJ_TNEI)

/* One slot of the chain table: the host code of the block at `vaddr`. A
 * block that ends without having called C looks the next PC up here and
 * jumps straight to its block. Mapped blocks guard their own entry. An empty
 * slot holds an address no aligned PC equals. */
struct bjit_chain_entry
{
   uint32_t vaddr;
   uint32_t unused;
   void *code;
};
#define BJIT_CHAIN_BITS  14
#define BJIT_CHAIN_EMPTY 1u

/* Where the machine state lives and what generated code may call. Calls go
 * through these pointers, never to a fixed distance from the code. */
struct bjit_env
{
   int64_t *reg;                 /* the 32 general registers */
   int64_t *hi, *lo;
   uint32_t *pc;
   unsigned int *delay_slot;
   uint32_t *cached_load;        /* r4300_core.h */
   uint8_t *rdram;               /* host-endian 32-bit words */
   uint8_t *code_page;           /* one byte per 4 KiB of RDRAM: nonzero if a block reads it */
   uint32_t *cp0_status;
   uint32_t *cp0_regs;           /* the 32 COP0 registers, low words */
   /* The COP1 register views, 32 pointers each (cp1.c, set_fpr_pointers):
    * 32-bit transfers, 64-bit transfers and the fs of MOV, the register
    * itself (fd of MOV). They change with Status.FR, so code reads the
    * pointer at run time and never holds a pointee's address. */
   void **fpr_simple, **fpr_double, **fpr_full;
   /* fs of a single-precision operation (reg_cop1_fs_simple). */
   void **fpr_fs_simple;
   /* The shared FPU arithmetic (fpu_ops.h): it updates FCR31 and returns
    * zero when the instruction must take a floating-point exception. */
   int (*fpu_arith_s)(int op, uint32_t fs, uint32_t ft, uint32_t *result);
   int (*fpu_arith_d)(int op, uint64_t fs, uint64_t ft, uint64_t *result);
   /* COP1_EXCEPTION(): the exception an arithmetic instruction takes when
    * fpu_arith_* returned zero. PC (and the delay-slot flag) are set. */
   void (*cop1_exception)(void);
   uint64_t *fpu_result;         /* where fpu_arith_* writes its result */
   /* A conversion or compare, given its instruction word, after the CU1
    * test: operands, FCR31 and fd as the interpreter's instruction; zero
    * when it must take a floating-point exception (nothing else done). */
   int (*fpu_convert)(uint32_t op);
   int (*fpu_compare)(uint32_t op);
   uint32_t *fcr31;

   /* Handler tables indexed by address >> 16, by access size: byte, half,
    * word, doubleword. */
   void (**readmem[4])(void);
   void (**writemem[4])(void);
   /* The handlers that mean "plain RDRAM" for a load. */
   void (*read_rdram[4])(void);
   /* The same for a store, as four entries read at run time: the plain
    * RDRAM handler while MI repeat mode is clear, NULL while it is set
    * (r4300_core.rdram_store_handler, kept by mi_repeat_mode_changed).
    * No table entry is NULL, so while repeat mode is set every store goes
    * to the interpreter's instruction, whose handler repeats it. */
   void (*const *rdram_store_handler)(void);
   /* While the RDRAM guard holds a mark in a bank the tables hold these
    * wrappers instead (ri/rdram_guard.h). Code still accesses RDRAM inline
    * when the wrapper replaced a plain handler (guard_over_plain, a byte per
    * bank) and the access's page needs no check (guard_page, a byte of
    * flags per 4 KiB): one of guard_load_flags or guard_store_flags set
    * sends the access to the interpreter's instruction. */
   void (*read_guarded[4])(void);
   void (*write_guarded[4])(void);
   const uint8_t *guard_over_plain, *guard_page;
   unsigned guard_load_flags, guard_store_flags;
   /* With *inline_mapped nonzero, an access whose page has the handlers
    * that translate through the TLB (read_nomem ...) looks the page up in
    * tlb_LUT_r or tlb_LUT_w, 1 << 20 entries, as virtual_to_physical_address
    * does, and continues inline when the entry is present and the physical
    * page is plain RDRAM. Read while a block is compiled: the engine drops
    * the blocks when it changes. */
   const int *inline_mapped;
   void (*read_nomem[4])(void);
   void (*write_nomem[4])(void);
   uint32_t *tlb_lut_r, *tlb_lut_w;

   /* One interpreter instruction at PC; `next` is the address after it.
    * Nonzero: leave the block. The _store forms are for instructions that
    * may write memory (bjit_insn.may_store). */
   int (*step)(uint32_t next);
   int (*step_store)(uint32_t next);
   /* One interpreter instruction at PC, as a delay slot. */
   void (*slot)(void);
   void (*slot_store)(void);
   /* The end of a branch, after its delay slot. */
   void (*branch_tail)(uint32_t taken, uint32_t target);

   /* The same four steps for an inline instruction that gives up to the
    * interpreter's (a slow path, a BC1 branch with CU1 clear). They are the
    * four above unless the cost model is on: then they keep the
    * interpreter from reporting the instruction a second time. */
   int (*slow_step)(uint32_t next);
   int (*slow_step_store)(uint32_t next);
   void (*slow_slot)(void);
   void (*slow_slot_store)(void);
   /* Reports `count` instructions of the plan to the cost model, in order
    * (bjit_insn.charge). It reads the guest registers and changes nothing a
    * block holds, but it is a call: the flags and the caller-saved
    * registers go. */
   void (*charge)(const struct bjit_insn *insns, uint32_t count);

   /* For costed blocks. While one runs, the model's time lags by the cycles
    * the block has not added yet, which are known at every instruction
    * (cost_before), and the pipeline state in memory is that of a clean
    * pipeline except for what BJIT_COST_MARK leaves. Each of these functions
    * brings the state up to date, does its part, and puts the lag back if
    * the block goes on.
    *   cost_enter   the block's first instruction, unless the interpreter
    *                runs it: when the inline entry test fails. Zero: leave
    *   cost_step    the interpreter's instruction, for one it always runs
    *                and for one that gives up. Nonzero: leave
    *   cost_slot    the same as a delay slot; always followed by branch_tail
    *   cost_fetch   the fetch of a line that is not in the I-cache
    *   cost_data    a load or store at `vaddr` that is about to succeed, and
    *                whose line is not in the data cache or is not known
    *   cost_fpu     a COP1 instruction's operand-dependent latency
    *   cost_cop1_exception  cop1_exception, after `insn` */
   int (*cost_enter)(const struct bjit_insn *insn);
   int (*cost_step)(const struct bjit_insn *insn);
   void (*cost_slot)(const struct bjit_insn *insn);
   void (*cost_fetch)(const struct bjit_insn *insn, uint32_t unused);
   void (*cost_data)(const struct bjit_insn *insn, uint32_t vaddr);
   void (*cost_fpu)(uint32_t op);
   void (*cost_cop1_exception)(const struct bjit_insn *insn);
   struct cpu_time_state *cost_state;
   uint64_t *cost_instructions;       /* the session's count of them */
   uint32_t *mapping_generation;      /* tlb_mapping_generation */

   /* For the end of a branch done inline (inline_tail nonzero): Count and
    * its lazy base, the next event, the delay-slot exception marker, the
    * Count units per instruction, and the function that takes an event. It
    * returns the code of the block at the new PC, or NULL to leave to the
    * dispatcher. */
   int inline_tail;
   uint32_t *count, *last_addr, *next_interrupt, *skip_jump;
   const unsigned *count_per_op;
   unsigned count_shift;    /* count_charge(): when not 0, the tail carries */
   unsigned *count_rest;    /* what the shift drops here */
   void *(*event)(void);
   /* The same without an event, after an instruction that ends its block
    * (BJ_INTERP_END). Only for blocks that chain. */
   void *(*next_block)(void);
   /* 1 << BJIT_CHAIN_BITS entries; null when blocks must not chain. */
   struct bjit_chain_entry *chain;

   /* With check_source nonzero, a block compares the words it was made
    * from with memory whenever it is entered, from the dispatcher or from
    * another block. If they differ it sets *source_changed and leaves
    * before running anything, with PC still its own address. */
   int check_source;
   int *source_changed;
};

/* Nonzero when this build has a backend for the host and it started. */
int bjit_backend_init(const struct bjit_env *env);
void bjit_backend_shutdown(void);

/* Host code for `count` instructions, or NULL. A block that ends in a branch
 * has the branch and its slot as its last two instructions. `words` points to their
 * backing memory. A nonzero `mapping` is the expected read LUT entry
 * for the virtual page. Guard chained entry independently of check_source.
 * A miss leaves PC at the target for the dispatcher to translate again.
 * `insns` stays where it is until the code is released: code that calls
 * bjit_env.charge holds addresses inside it. */
void *bjit_backend_compile(const struct bjit_insn *insns, unsigned count,
      const uint32_t *words, uint32_t mapping, unsigned flags);
/* How the block pays the cost model: not at all (0: the flat charge); each
 * instruction reported through bjit_env.charge, every branch ending in
 * branch_tail; or inline. */
#define BJIT_CODE_REPORTS 1u
#define BJIT_CODE_COSTED  2u
void bjit_backend_release(void *code);

/* Runs a block; returns when it leaves. PC is the block's address on entry
 * and the next instruction to execute on return. */
void bjit_backend_enter(void *code);

#ifdef __cplusplus
}
#endif

#endif /* M64P_R4300_BJIT_EMIT_H */
