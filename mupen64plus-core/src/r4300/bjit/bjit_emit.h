/* Block JIT: the boundary between the portable engine (bjit.c) and a host
 * backend. The engine decodes a block into a plan of bjit_insn; a backend
 * turns the plan into host code. The header is plain C so that the engine
 * never sees the emitter library. */
#ifndef M64P_R4300_BJIT_EMIT_H
#define M64P_R4300_BJIT_EMIT_H

#include <stdint.h>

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

   /* Memory: inline for RDRAM through kseg0 or kseg1, else the interpreter. */
   BJ_LB, BJ_LBU, BJ_LH, BJ_LHU, BJ_LW, BJ_LWU, BJ_LD,
   BJ_SB, BJ_SH, BJ_SW, BJ_SD,

   /* Branches: followed in the plan by their delay slot, which ends the
    * block. `target` is the destination, except for BJ_JR (register rs). */
   BJ_BEQ, BJ_BNE, BJ_BLEZ, BJ_BGTZ, BJ_BLTZ, BJ_BGEZ, BJ_J, BJ_JR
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
};

#define BJIT_IS_BRANCH(kind) ((kind) >= BJ_BEQ)
#define BJIT_IS_LOAD(kind)   ((kind) >= BJ_LB && (kind) <= BJ_LD)
#define BJIT_IS_STORE(kind)  ((kind) >= BJ_SB && (kind) <= BJ_SD)
#define BJIT_IS_INTERP(kind) ((kind) <= BJ_INTERP_END)

/* Where the machine state lives and what generated code may call. Calls go
 * through these pointers, never to a fixed distance from the code. */
struct bjit_env
{
   int64_t *reg;                 /* the 32 general registers */
   int64_t *hi, *lo;
   uint32_t *pc;
   unsigned int *delay_slot;
   uint8_t *rdram;               /* host-endian 32-bit words */
   uint8_t *code_page;           /* one byte per 4 KiB of RDRAM: nonzero if a block reads it */

   /* Handler tables indexed by address >> 16, and the handlers that mean
    * "plain RDRAM", by access size: byte, half, word, doubleword. */
   void (**readmem[4])(void);
   void (**writemem[4])(void);
   void (*read_rdram[4])(void);
   void (*write_rdram[4])(void);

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
};

/* Nonzero when this build has a backend for the host and it started. */
int bjit_backend_init(const struct bjit_env *env);
void bjit_backend_shutdown(void);

/* Host code for `count` instructions, or NULL. A block that ends in a branch
 * has the branch and its slot as its last two instructions. */
void *bjit_backend_compile(const struct bjit_insn *insns, unsigned count);
void bjit_backend_release(void *code);

/* Runs a block; returns when it leaves. PC is the block's address on entry
 * and the next instruction to execute on return. */
void bjit_backend_enter(void *code);

#ifdef __cplusplus
}
#endif

#endif /* M64P_R4300_BJIT_EMIT_H */
