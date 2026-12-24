/* Block JIT for the VR4300: public interface.
 *
 * The engine shares the pure interpreter's machine state and its rules. A
 * block is a straight run of instructions on one virtual page backed by RDRAM or ROM. What a
 * block does inline it does exactly as the interpreter's instruction would;
 * everything else it does by calling the interpreter's own instruction. The
 * interpreter is therefore the definition of this engine's behaviour, and
 * the differential fuzzer (tests/emulator_behavior,
 * emu_unit_cpu_engine_fuzz_test.c) holds it to that.
 *
 * Time: Count advances at branch tails and at the instructions that read
 * it, from the distance PC has moved. Under the cost model
 * (r4300/cpu_time_model.h) a block instead reports every inline instruction
 * to the model before it runs, as the interpreter does, and Count takes what
 * the model charged at the same points. Where the host's backend can, code
 * in cached memory adds the model's cycles inline instead (bjit.c,
 * plan_costs), with the same Count wherever the guest can look. */
#ifndef M64P_R4300_BJIT_H
#define M64P_R4300_BJIT_H

#include <stddef.h>
#include <stdint.h>

/* The R4300Emulator value (and init_r4300 mode) that selects this engine. */
#define R4300_EMUMODE_BLOCK_JIT 4

/* Whether host code can add the cost model's cycles inline
 * (BJIT_CODE_COSTED), which every backend does. A build with the diagnostic
 * instrument needs every report. Where no backend is built, blocks run
 * through the interpreter, which reports. */
#if (defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)) && !defined(CPU_TIMING_INSTRUMENT)
#define BJIT_COSTS_INLINE 1
#else
#define BJIT_COSTS_INLINE 0
#endif

/* The CPU engine a build runs unless the user picks another, for its two
 * readers: the default of the frontend's CPU option (libretro/core_options.h),
 * by name, and the R4300Emulator fallback (main.c), by mode.
 *
 * It is the block JIT where the build has a backend that generates code for
 * the host (BJIT_NATIVE_BACKEND): x86-64 Linux and Windows, AArch64 Linux and
 * 64-bit Android. Elsewhere the block JIT runs its blocks through the
 * interpreter (bjit_none.c), so the default stays new_dynarec
 * ("dynamic_recompiler") where a build has only that, else the cached
 * interpreter. The
 * option values keep their names, so a saved config that names an engine keeps
 * it; one that names a recompiler the build does not have gets the default
 * (r4300_emumode_available). See docs/adr/0032. */
#if defined(BJIT_NATIVE_BACKEND)
#define R4300_EMUMODE_DEFAULT R4300_EMUMODE_BLOCK_JIT
#define R4300_ENGINE_DEFAULT "block_jit"
#elif defined(NEW_DYNAREC)
#define R4300_EMUMODE_DEFAULT 2
#define R4300_ENGINE_DEFAULT "dynamic_recompiler"
#else
#define R4300_EMUMODE_DEFAULT 1
#define R4300_ENGINE_DEFAULT "cached_interpreter"
#endif

/* The engine to run for the R4300Emulator value `asked`. 2 and 3 name a
 * dynamic recompiler; configs saved on hosts that had one may still ask. */
static inline unsigned int r4300_emumode_available(unsigned int asked)
{
#if !defined(NEW_DYNAREC)
   if (asked == 2 || asked == 3)
      return R4300_EMUMODE_DEFAULT;
#endif
   return asked;
}

/* Nonzero while the block JIT is the selected engine. r4300emu stays
 * CORE_PURE_INTERPRETER, so every site that asks which state model is in use
 * gets the interpreter's answer. */
extern int r4300_block_jit;

void bjit_init(void);
void bjit_shutdown(void);

/* Runs until `stop` is set (or the frontend asks for the frame to end). */
void bjit_execute(void);

/* An interpreter step for the yield-loop probe (r4300/idle_yield.h) while
 * this engine runs: a store it makes drops the blocks made from its bytes,
 * as the engine's own interpreter steps do. */
int bjit_idle_yield_step(void);

/* Something other than the running program wrote `size` bytes at virtual
 * address `address` (size 0: anything may have changed). */
void bjit_invalidate(uint32_t address, size_t size);

/* Instruction classes a block may run inline rather than through the
 * interpreter. Clearing bits bisects a mismatch to a class. */
enum
{
   BJIT_INLINE_ALU    = 1 << 0,   /* arithmetic, logic, shifts, HI/LO moves */
   BJIT_INLINE_LOAD   = 1 << 1,
   BJIT_INLINE_STORE  = 1 << 2,
   BJIT_INLINE_BRANCH = 1 << 3,
   BJIT_INLINE_TRAP   = 1 << 4,   /* ADD, ADDI and the like, up to the overflow */
   BJIT_INLINE_TAIL   = 1 << 5,   /* the end of a branch: Count, the event test */
   BJIT_INLINE_CHAIN  = 1 << 6,   /* blocks jump to their successors */
   BJIT_INLINE_MULDIV = 1 << 7,   /* multiply and divide, to HI and LO */
   BJIT_INLINE_CTRAP  = 1 << 8,   /* TGE ... TNE and TGEI ... TNEI, up to the trap */
   BJIT_INLINE_FPU_MOVE = 1 << 9, /* MFC1 DMFC1 MTC1 DMTC1 MOV.S MOV.D LWC1 LDC1 SWC1 SDC1 */
   BJIT_INLINE_FPU_ARITH = 1 << 10, /* ADD SUB MUL DIV SQRT ABS NEG, .S and .D: direct calls */
   BJIT_INLINE_FPU_OTHER = 1 << 11, /* conversions and compares (direct calls), BC1F BC1T BC1FL BC1TL */
   BJIT_INLINE_UNALIGNED = 1 << 12, /* LWL LWR LDL LDR SWL SWR SDL SDR */
   BJIT_INLINE_MAPPED = 1 << 13,  /* loads and stores through a present TLB entry */
   BJIT_INLINE_COST   = 1 << 14,  /* the cost model's cycles; needs BJIT_INLINE_TAIL */
   BJIT_INLINE_COP0   = 1 << 15,  /* MFC0 of a register that just sits there; CACHE at full speed */
   BJIT_INLINE_ALL    = 0xFFFF
};

#define BJIT_WARM_UP 8   /* see still_cold() */

struct bjit_config
{
   int native;             /* 0: blocks are run by a C loop over interpreter steps */
   unsigned inline_mask;   /* BJIT_INLINE_* */
   int verify;             /* compare a block's source with memory before each run */
   unsigned warm_up;       /* code is interpreted the first 1 to N times it is met, then compiled; 0: compiled at once */
};
extern struct bjit_config bjit_config;

struct bjit_stats
{
   uint64_t blocks_compiled;
   uint64_t blocks_run;           /* entered from the dispatcher; chained entries are not counted */
   uint64_t blocks_invalidated;
   uint64_t interpreter_steps;    /* instructions run outside any block */
   uint64_t interpreter_steps_rdram; /* those of them at a kseg address in RDRAM, while nothing is watched and no watch exception waits; not the warm-up's */
   uint64_t verify_failures;      /* a block's source had changed unreported */
   uint64_t native_failures;      /* blocks the backend could not compile */
};
extern struct bjit_stats bjit_stats;

#endif /* M64P_R4300_BJIT_H */
