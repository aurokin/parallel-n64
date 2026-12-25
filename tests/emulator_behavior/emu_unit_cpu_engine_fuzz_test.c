/* Differential fuzzer for the CPU engines. Each case is a random machine
 * state and a random instruction stream. It runs on the pure interpreter and
 * on the engine under test, and the two machines must be equal afterwards:
 * every CPU register, the TLB, the event queue, the device registers and all
 * of RDRAM and SP memory.
 *
 * A case ends at its stop sequence, after a bounded number of exceptions, or
 * at a watchdog event queued a random number of Count ticks after the start,
 * so the comparison also lands in the middle of programs. Exceptions go to a
 * handler that logs EPC, Cause, BadVAddr and Count to RDRAM and resumes after
 * the faulting instruction, so one case crosses many of them and the log
 * makes their order and time part of the compared memory.
 *
 * The engine is a parameter: the same generator compares any engine with the
 * interpreter. A mismatch prints the seed; --seed N --count 1 --shrink
 * replays it and reduces the program.
 *
 *   emu_unit_cpu_engine_fuzz_test [--engine NAME] [--seed N] [--count N] [--mapped]
 *                                 [--shrink] [--dump] [--trace] [--keep-going] [--wide]
 *                                 [--rare] [--extended-tlb]
 *
 * --mapped selects targeted code mapping and self-modification cases. They
 * repeat every MAPPED_CASES seeds, which is their default count.
 * --wide makes many pointers 64-bit addresses (xkphys, a page with a 64-bit
 * TLB entry, addresses with no entry and in no segment) and mostly selects
 * 64-bit addressing. It also puts ERETs in branches' delay slots. It is an
 * option so that other runs' seeds keep their cases.
 * --rare adds what random words almost never set up: a watched address that is
 * then used, the MI's repeat and upper modes, LL and SC to one address, FPU
 * conversions at the edge of a word, a long and the VR4300's own limits, a
 * timer interrupt within the next few instructions, and an SP DMA over the
 * running code.
 * --extended-tlb lets a TLB entry with a 64-bit address come and go while the
 * program runs, and turns 64-bit addressing on more often. The low half of its
 * address is that of the data pages' mapping, so an engine that goes on with
 * 32-bit lookups reads the wrong page.
 * For the block JIT: --bjit-threaded runs its blocks through the interpreter
 * (no host code), --bjit-inline MASK limits what a block does inline
 * (BJIT_INLINE_*, to bisect a mismatch to an instruction class), and
 * --bjit-warm-up N interprets code the first N times it is met,
 * --bjit-no-verify stops it re-checking a block's source before each run,
 * so that only its invalidation keeps blocks current. With the check on, a
 * block found stale is a failure too: something wrote code unreported.
 *
 * --cpu-time SETTING runs both machines with the VR4300 cost model driving
 * Count (r4300/cpu_time_model.h; SETTING as PARALLEL_N64_CPU_TIME, "1" for
 * the build's values). The model's own state, as a savestate would carry it,
 * and its totals are then part of what must be equal: the engine has to
 * charge every instruction exactly as the interpreter does.
 *
 * --cpu-bus adds a cpu_time_bus_wait function to that, one whose answer
 * depends on the whole call and on the calls before it. Every bus access has
 * to be reported alike by both, in order and at the same machine time, and
 * those times may never go back.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "support/cpu_harness.h"

#include "main/device.h"
#include "main/main.h"
#include "main/rom.h"
#include "memory/memory.h"
#include "r4300/bjit/bjit.h"
#include "r4300/cp0_private.h"
#include "r4300/cp1_private.h"
#include "r4300/cpu_time_model.h"
#include "r4300/interrupt.h"
#include "r4300/interrupt.h"
#include "r4300/r4300.h"
#include "r4300/r4300_core.h"
#include "r4300/tlb.h"
#include "vi/vi_controller.h"

/* ---- layout (physical) -------------------------------------------------- */
#define PROLOGUE_PHYS 0x00001000u
#define CODE_PHYS     0x00010000u   /* four pages; the body starts in the first */
#define CODE_SIZE     0x00004000u
/* The last two code pages hold a variant of the first two: the same words
 * with some arithmetic replaced. Remapping the code alias onto them gives
 * one virtual address two different instruction streams. */
#define VARIANT_PHYS  (CODE_PHYS + 0x2000u)
#define VARIANT_SIZE  0x00002000u
/* A short subroutine at this offset in the body's pages and another in the
 * variant's, past any body. The body calls it through the alias with
 * `jalr STUB_LINK`, so one alias address runs both before and after the
 * alias is remapped. */
#define STUB_OFFSET   0x1E00u
#define STUB_LINK     T9
#define STUB_WORDS    10
#define DATA_PHYS     0x00100000u   /* four pages of random bytes */
#define DATA_SIZE     0x00004000u
#define LOG_PHYS      0x00200000u   /* exception count, then 16-byte records */

#define MAPPED_DATA   0x00400000u   /* TLB view of the data pages */
#define MAPPED_CODE   0x00800000u   /* TLB view of the code pages */

/* --wide: a 64-bit view of the first two data pages, and an address in the
 * same 32-bit page that has no entry. */
#define WIDE_DATA     UINT64_C(0x0000001234400000)

#define MAX_BODY 320

enum { TLB_G = 1, TLB_V = 2, TLB_D = 4 };

/* ---- random numbers ----------------------------------------------------- */
static uint64_t rng_state;

/* Every draw is its own statement or declaration. C leaves unspecified
 * the order in which function arguments, and the operands of most
 * operators, are evaluated, so two draws in one expression make a seed mean
 * different cases under different compilers. */
static uint64_t rnd64(void)
{
   uint64_t z = (rng_state += UINT64_C(0x9E3779B97F4A7C15));
   z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
   z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
   return z ^ (z >> 31);
}

static uint32_t rnd(uint32_t n) { return (uint32_t)(rnd64() % n); }
static int chance(unsigned percent) { return rnd(100) < percent; }

/* --cpu-time: the cost model's setting, or NULL for the flat charge. */
static const char *cpu_time_setting;

/* --wide: 64-bit addresses. */
static int wide_addresses;

/* --rare: set-ups a random word almost never makes. */
static int rare_items;

/* --extended-tlb: gen_extended_entry() among the remaps. */
static int extended_tlb;

/* --cpu-bus: the calls of cpu_time_bus_wait in this run. */
static int cpu_bus;
static struct { uint64_t digest, calls, last, backwards; } bus_log;
static uint32_t bus_wait_logged(enum cpu_bus_access kind, uint32_t paddr, uint32_t bytes, uint32_t ahead)
{
   /* PClock on the master clock, a unit of which is half a PClock. */
   const uint64_t at = (uint64_t)master_clock_now() / 2 + ahead;
   uint64_t h = bus_log.digest;

   h = (h ^ kind) * UINT64_C(0x100000001B3);
   h = (h ^ paddr) * UINT64_C(0x100000001B3);
   h = (h ^ bytes) * UINT64_C(0x100000001B3);
   h = (h ^ at) * UINT64_C(0x100000001B3);
   bus_log.digest = h;
   bus_log.backwards += bus_log.calls && at < bus_log.last;
   bus_log.last = at;
   ++bus_log.calls;
   return (uint32_t)(h >> 40) % 24;
}

/* ---- coverage counters --------------------------------------------------- */
enum item_class
{
   ITEM_ALU, ITEM_ALU_IMM, ITEM_SHIFT, ITEM_MULDIV, ITEM_LOAD, ITEM_STORE,
   ITEM_BRANCH, ITEM_JUMP, ITEM_TRAP, ITEM_COP0, ITEM_TLB, ITEM_FPU_ARITH,
   ITEM_FPU_MOVE, ITEM_FPU_MEM, ITEM_POINTER, ITEM_CODE_STORE, ITEM_MISC,
   ITEM_ERET, ITEM_IDLE, ITEM_WIDE, ITEM_ALIAS_JUMP, ITEM_REMAP, ITEM_FRAME_END,
   ITEM_FPU_PAIR, ITEM_WATCH, ITEM_MI_MODE, ITEM_LINKED, ITEM_CONVERT, ITEM_TIMER, ITEM_CODE_DMA, ITEM_CLASSES
};
static const char *const item_names[ITEM_CLASSES] = {
   "alu", "alu_imm", "shift", "muldiv", "load", "store", "branch", "jump",
   "trap", "cop0", "tlb", "fpu_arith", "fpu_move", "fpu_mem", "pointer",
   "code_store", "misc", "eret", "idle_loop", "wide", "alias_jump", "remap", "frame_end",
   "fpu_pair", "watch", "mi_mode", "linked", "convert", "timer", "code_dma"
};
static uint64_t item_counts[ITEM_CLASSES];
static uint64_t exception_counts[32];
static uint64_t interrupt_count, instructions_run;
/* Measured: none in 36,000 cases of every kind. What the warm-up interprets is
 * not counted, nor are steps while a watch address is set or a watch exception
 * waits: everything is interpreted then, and one loop can run for millions of
 * them. */
#define RDRAM_STEPS_ONE_IN 1000u
static uint64_t end_stop, end_watchdog, end_limit, end_other;

/* ---- one generated case --------------------------------------------------- */
struct fuzz_case
{
   uint32_t body[MAX_BODY + 8];
   unsigned body_count;          /* words, including the stop sequence */
   uint32_t body_vaddr;          /* address of body[0] */
   uint32_t body_phys;
   uint32_t prologue[128];
   unsigned prologue_count;
   uint32_t data[DATA_SIZE / 4];
   uint32_t variant[VARIANT_SIZE / 4];
   uint32_t stub_offset, cart_pc;
   unsigned country;
   uint32_t variant_phys;        /* where the variant pages are */
   /* Nonzero: a cartridge image of this many bytes whose last rom_words
    * words are stub[0] (the end-of-image cases). */
   uint32_t rom_size, rom_words;
   int sp_store;
   uint32_t stub[2][STUB_WORDS];   /* in the body's pages, in the variant's */
   uint64_t gpr[32], hi, lo, fpr[32];
   uint64_t cop2, cp0_latch_value;
   uint32_t fcr31, llbit_value;
   uint32_t watchdog;            /* Count ticks until the HW2 event that ends the case */
   uint32_t exception_limit;     /* exceptions after which the handler ends the case */
   /* Nonzero: a VI every vi_period Count ticks, the first after vi_first.
    * Zero: the power-on VI timing (one VI in most cases). */
   uint32_t vi_period, vi_first, vi_sync;
   unsigned frame_limit;         /* frames after which the frame watchdog ends the case */
};

static struct fuzz_case current;

/* Branches and code stores name a body index that may lie past the end until
 * the body is complete; they are patched then. */
struct fixup { unsigned word; int target; int kind; };
/* The _ALIAS forms load the address of the target through the other view of
 * the code pages: the TLB alias for a body in kseg0 or kseg1, kseg0 for a
 * body in the alias. */
enum { FIX_BRANCH, FIX_JUMP, FIX_LUI, FIX_ORI, FIX_ALIAS_LUI, FIX_ALIAS_ORI, FIX_DATA_LUI, FIX_DATA_ORI, FIX_PHYS_LUI, FIX_PHYS_ORI };
static struct fixup fixups[MAX_BODY * 2];
static unsigned fixup_count;

static unsigned pointer_mask;        /* registers believed to hold an address */

static void put(uint32_t word)
{
   if (current.body_count < MAX_BODY + 4)
      current.body[current.body_count++] = word;
}

static void add_fixup(int target, int kind)
{
   fixups[fixup_count].word = current.body_count;
   fixups[fixup_count].target = target;
   fixups[fixup_count++].kind = kind;
}

/* ---- values ---------------------------------------------------------------- */
static uint32_t random_address_raw(void)
{
   switch (rnd(20))
   {
      case 0: case 1: case 2: case 3: case 4: case 5:
         return UINT32_C(0x80000000) + DATA_PHYS + rnd(DATA_SIZE);
      case 6: case 7: case 8:
         return UINT32_C(0xA0000000) + DATA_PHYS + rnd(DATA_SIZE);
      case 9: case 10: case 11: case 12:
         return MAPPED_DATA + rnd(DATA_SIZE);          /* valid, read-only, invalid and writable pages */
      case 13:
         return MAPPED_DATA + DATA_SIZE + rnd(0x1000); /* no TLB entry */
      case 14:
         return UINT32_C(0x80000000) + CODE_PHYS + rnd(CODE_SIZE);
      case 15:
         return UINT32_C(0xA4000000) + rnd(0x2000);    /* SP memory */
      case 16:
         return UINT32_C(0xB0000000) + rnd(0x1000);    /* cartridge ROM */
      case 17:
      {
         static const uint32_t devices[] = {
            0xA4040000, 0xA4100000, 0xA4300000, 0xA4400000, 0xA4500000,
            0xA4600000, 0xA4700000, 0xA4800000, 0xA3F00000, 0xBFC007C0
         };
         const uint32_t device = devices[rnd(sizeof(devices) / sizeof(devices[0]))];
         return device + (rnd(12) << 2);
      }
      case 18:
         return MAPPED_CODE + rnd(CODE_SIZE);
      default:
         return UINT32_C(0x80000000) + LOG_PHYS + 0x1000 + rnd(0x1000);
   }
}

/* Mostly aligned for any access size, so that a base register is usable
 * more often than it faults. */
static uint32_t random_address(void)
{
   const uint32_t address = random_address_raw();
   return chance(88) ? address & ~UINT32_C(7) : address;
}

static uint64_t random_value(void)
{
   switch (rnd(17))
   {
      case 14: case 15: return rnd64();
      case 16:
      {
         const uint64_t high = 1 + rnd(0xFFFF);
         return (high << 32) | (uint32_t)rnd64();
      }
      case 0: return 0;
      case 1: return 1;
      case 2: return UINT64_MAX;
      case 3: return UINT64_C(0x7FFFFFFF);
      case 4: return UINT64_C(0xFFFFFFFF80000000);
      case 5: return UINT64_C(0x80000000);             /* not a sign-extended word */
      case 6: return UINT64_C(0x7FFFFFFFFFFFFFFF);
      case 7: return UINT64_C(0x8000000000000000);
      case 8: case 9: return (uint64_t)(int64_t)(int32_t)rnd64();
      case 10: return rnd64();
      case 11: return (uint64_t)(int64_t)((int)rnd(33) - 16);
      default: return (uint64_t)(int64_t)(int32_t)random_address();
   }
}

static uint32_t random_float_bits(void)
{
   const uint32_t sign = rnd(2) << 31;
   switch (rnd(12))
   {
      case 0: return sign;                                           /* zero */
      case 1: return sign | UINT32_C(0x3F800000);                    /* one */
      case 2: return sign | UINT32_C(0x7F800000);                    /* infinity */
      case 3: return sign | UINT32_C(0x7F800000) | (1 + rnd(0x3FFFFF));                  /* quiet NaN (VR4300) */
      case 4: return sign | UINT32_C(0x7FC00000) | rnd(0x400000);    /* signaling NaN (VR4300) */
      case 5: return sign | (1 + rnd(0x7FFFFF));                     /* subnormal */
      case 6: return sign | UINT32_C(0x00800000) | rnd(4);           /* smallest normals */
      case 7: return sign | UINT32_C(0x7F7FFFFF) - rnd(4);           /* largest normals */
      case 8:
      {
         const uint32_t exponent = 127 + rnd(48) - 24;
         return sign | (exponent << 23) | rnd(0x800000);
      }
      case 9: return sign | ((127 + rnd(8)) << 23);                  /* powers of two */
      case 10:
      {
         const uint32_t exponent = rnd(254) + 1;
         return sign | (exponent << 23) | rnd(0x800000);
      }
      default: return (uint32_t)rnd64();
   }
}

static uint64_t random_double_bits(void)
{
   const uint64_t sign = (uint64_t)rnd(2) << 63;
   const uint64_t mantissa = rnd64() & UINT64_C(0xFFFFFFFFFFFFF);
   switch (rnd(12))
   {
      case 0: return sign;
      case 1: return sign | UINT64_C(0x3FF0000000000000);
      case 2: return sign | UINT64_C(0x7FF0000000000000);
      case 3: return sign | UINT64_C(0x7FF0000000000000) | (mantissa & UINT64_C(0x7FFFFFFFFFFFF)) | 1;
      case 4: return sign | UINT64_C(0x7FF8000000000000) | (mantissa & UINT64_C(0x7FFFFFFFFFFFF));
      case 5: return sign | mantissa | 1;
      case 6: return sign | UINT64_C(0x0010000000000000) | rnd(4);
      case 7: return sign | (UINT64_C(0x7FEFFFFFFFFFFFFF) - rnd(4));
      case 8: return sign | ((uint64_t)(1023 + rnd(96) - 48) << 52) | mantissa;
      case 9: return sign | ((uint64_t)(1023 + rnd(8)) << 52);
      case 10: return sign | ((uint64_t)(rnd(2046) + 1) << 52) | mantissa;
      default: return rnd64();
   }
}

/* A small set of registers takes most roles so that instructions depend on
 * each other; r0 and the rest appear often enough to cover them. */
static unsigned any_reg(void)
{
   static const unsigned hot[] = { V0, V1, A0, A1, T0, T1, S0, S1 };
   if (chance(8)) return 0;
   if (chance(65)) return hot[rnd(8)];
   return rnd(31) + 1;
}

static unsigned base_reg(void)
{
   if (pointer_mask && chance(93))
   {
      unsigned r = rnd(32), i;
      for (i = 0; i < 32; ++i, r = (r + 1) & 31)
         if (pointer_mask & (1u << r))
            return r;
   }
   return any_reg();
}

static void wrote(unsigned r) { pointer_mask &= ~(1u << r); }

/* ---- single instructions --------------------------------------------------- */
static uint32_t gen_alu(void)
{
   static const unsigned fn[] = { 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2A, 0x2B,
                                  0x2C, 0x2D, 0x2E, 0x2F, 0x21, 0x23, 0x25, 0x2D };
   const unsigned rd = any_reg();
   const unsigned rs = any_reg();
   const unsigned rt = any_reg();
   const unsigned f = fn[rnd(sizeof(fn) / sizeof(fn[0]))];
   wrote(rd);
   item_counts[ITEM_ALU]++;
   return mips_r(rs, rt, rd, 0, f);
}

static uint32_t gen_alu_imm(void)
{
   static const unsigned op[] = { 8, 9, 9, 9, 10, 11, 12, 13, 13, 14, 15, 24, 25, 25 };
   const unsigned rt = any_reg();
   uint16_t imm = (uint16_t)rnd64();
   if (chance(40)) imm = (uint16_t)(int16_t)((int)rnd(65) - 32);
   wrote(rt);
   item_counts[ITEM_ALU_IMM]++;
   const unsigned o = op[rnd(sizeof(op) / sizeof(op[0]))];
   const unsigned rs = any_reg();
   return mips_i(o, rs, rt, imm);
}

static uint32_t gen_shift(void)
{
   static const unsigned fn[] = { 0, 2, 3, 4, 6, 7, 0x14, 0x16, 0x17, 0x38, 0x3A, 0x3B, 0x3C, 0x3E, 0x3F };
   const unsigned rd = any_reg();
   const unsigned rs = any_reg();
   const unsigned rt = any_reg();
   const unsigned sa = rnd(32);
   const unsigned f = fn[rnd(sizeof(fn) / sizeof(fn[0]))];
   wrote(rd);
   item_counts[ITEM_SHIFT]++;
   /* The immediate forms ignore rs, the variable forms ignore sa; both
    * fields are random so the decoders must agree on that. */
   return mips_r(rs, rt, rd, sa, f);
}

static uint32_t gen_muldiv(void)
{
   static const unsigned fn[] = { 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x10, 0x12, 0x10, 0x12, 0x11, 0x13 };
   const unsigned f = fn[rnd(sizeof(fn) / sizeof(fn[0]))];
   const unsigned rd = (f == 0x10 || f == 0x12) ? any_reg() : (chance(5) ? any_reg() : 0);
   const unsigned rs = any_reg();
   const unsigned rt = any_reg();
   wrote(rd);
   item_counts[ITEM_MULDIV]++;
   return mips_r(rs, rt, rd, 0, f);
}

/* A multiply or divide whose operands were just set to the values where
 * the host instructions differ from the VR4300 or fault: the minimum value
 * divided by -1, division by zero, operands that are not sign-extended
 * words. The operands may be the same register. */
static void gen_muldiv_edge(void)
{
   const unsigned rs = rnd(31) + 1, rt = chance(15) ? rs : rnd(31) + 1;
   unsigned i;
   if (rs != rt && chance(40))
   {
      /* The pair the host division faults on, for DIV or DDIV. */
      const int wide = chance(50);
      put(mips_lui(rs, 0x8000));
      if (wide) put(mips_r(0, rs, rs, 0, 0x3C));
      put(mips_addiu(rt, R0, -1));
      wrote(rs);
      wrote(rt);
      put(mips_r(rs, rt, 0, 0, wide ? 0x1E : 0x1A));
      return;
   }
   for (i = 0; i < 2; ++i)
   {
      const unsigned r = i ? rt : rs;
      switch (rnd(6))
      {
         case 0: put(mips_lui(r, 0x8000)); break;                                  /* INT32_MIN */
         case 1: put(mips_lui(r, 0x8000)); put(mips_r(0, r, r, 0, 0x3C)); break;   /* INT64_MIN */
         case 2: put(mips_addiu(r, R0, -1)); break;
         case 3: put(mips_or(r, R0, R0)); break;
         case 4: put(mips_addiu(r, R0, (int16_t)((int)rnd(9) - 4))); break;
         default: put(mips_r(0, r, r, rnd(32), 0x3C)); break;                      /* dsll32: not a word */
      }
      wrote(r);
   }
   put(mips_r(rs, rt, 0, 0, 0x18 + rnd(8)));
}

static uint16_t memory_offset(unsigned size)
{
   int off = ((int)rnd(33) - 16) * (int)size;
   if (chance(3)) off = (int16_t)rnd64();
   else if (chance(5)) off += 1 + (int)rnd(size > 1 ? size - 1 : 1);
   return (uint16_t)off;
}

static uint32_t gen_load(void)
{
   static const struct { unsigned op, size; } forms[] = {
      {32,1},{36,1},{33,2},{37,2},{35,4},{35,4},{35,4},{39,4},{55,8},{55,8},
      {34,1},{38,1},{26,1},{27,1},{48,4},{52,8}
   };
   const unsigned f = rnd(sizeof(forms) / sizeof(forms[0]));
   const unsigned rt = any_reg();
   const unsigned base = base_reg();
   item_counts[ITEM_LOAD]++;
   wrote(rt);
   return mips_i(forms[f].op, base, rt, memory_offset(forms[f].size));
}

static uint32_t gen_store(void)
{
   static const struct { unsigned op, size; } forms[] = {
      {40,1},{41,2},{43,4},{43,4},{43,4},{63,8},{63,8},{42,1},{46,1},{44,1},{45,1},{56,4},{60,8}
   };
   const unsigned f = rnd(sizeof(forms) / sizeof(forms[0]));
   const unsigned rt = any_reg();
   const unsigned base = base_reg();
   const uint16_t offset = memory_offset(forms[f].size);
   item_counts[ITEM_STORE]++;
   if (forms[f].op == 56 || forms[f].op == 60) wrote(rt);
   return mips_i(forms[f].op, base, rt, offset);
}

static uint32_t gen_trap(void)
{
   item_counts[ITEM_TRAP]++;
   switch (rnd(10))
   {
      case 0: return mips_r(0, 0, 0, 0, 0x0C) | (rnd(0x100) << 6);      /* SYSCALL */
      case 1: return mips_r(0, 0, 0, 0, 0x0D) | (rnd(0x100) << 6);      /* BREAK */
      case 2: case 3: case 4:
      {
         static const unsigned rt[] = { 8, 9, 10, 11, 12, 14 };
         const uint16_t imm = chance(50) ? (uint16_t)(int16_t)((int)rnd(9) - 4) : (uint16_t)rnd64();
         const unsigned rs = any_reg();
         return mips_i(1, rs, rt[rnd(6)], imm);
      }
      default:
      {
         static const unsigned fn[] = { 0x30, 0x31, 0x32, 0x33, 0x34, 0x36 };
         const unsigned rs = any_reg();
         const unsigned rt = any_reg();
         const unsigned rd = rnd(32);
         const unsigned sa = rnd(32);
         return mips_r(rs, rt, rd, sa, fn[rnd(6)]);
      }
   }
}

static uint32_t gen_cop0(void)
{
   static const unsigned written[] = { 0, 2, 3, 4, 5, 6, 9, 9, 10, 10, 11, 11, 12, 13, 13, 14, 16, 17, 18, 19, 20, 26, 28, 30 };
   const unsigned rt = any_reg();
   item_counts[ITEM_COP0]++;
   switch (rnd(10))
   {
      case 0: case 1: case 2: case 3:                                     /* MFC0 */
         wrote(rt);
         return (0x10u << 26) | (rt << 16) | (rnd(32) << 11);
      case 4:                                                             /* DMFC0 */
         wrote(rt);
         return (0x10u << 26) | (1u << 21) | (rt << 16) | (rnd(32) << 11);
      case 5:                                                             /* DMTC0 */
         return (0x10u << 26) | (5u << 21) | (rt << 16) | (written[rnd(sizeof(written) / sizeof(written[0]))] << 11);
      case 6:                                                             /* any register, any encoding */
      {
         const unsigned rs = rnd(32);
         const unsigned rd = rnd(32);
         return (0x10u << 26) | (rs << 21) | (rt << 16) | (rd << 11) | rnd(8);
      }
      default:                                                            /* MTC0 */
         return (0x10u << 26) | (4u << 21) | (rt << 16) | (written[rnd(sizeof(written) / sizeof(written[0]))] << 11);
   }
}

static uint32_t gen_tlb(void)
{
   static const uint32_t ops[] = { 0x42000001, 0x42000002, 0x42000002, 0x42000006, 0x42000008, 0x42000008 };
   item_counts[ITEM_TLB]++;
   return ops[rnd(6)];
}

static uint32_t gen_fpu_arith(void)
{
   static const unsigned fmts[] = { 16, 16, 16, 16, 17, 17, 17, 17, 20, 21 };
   static const unsigned fn[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 32, 33, 36, 37,
                                  0, 1, 2, 3, 0, 1, 2, 3, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58,
                                  59, 60, 61, 62, 63 };
   const unsigned fmt = fmts[rnd(10)];
   unsigned func = fn[rnd(sizeof(fn) / sizeof(fn[0]))];
   if (fmt >= 20 && chance(85)) func = 32 + rnd(2);
   if (chance(2)) func = rnd(64);
   item_counts[ITEM_FPU_ARITH]++;
   {
      const unsigned ft = rnd(32);
      const unsigned fs = rnd(32);
      const unsigned fd = rnd(32);
      return (0x11u << 26) | (fmt << 21) | (ft << 16) | (fs << 11) | (fd << 6) | func;
   }
}

static uint32_t gen_fpu_move(void)
{
   static const unsigned rs[] = { 0, 0, 1, 2, 2, 4, 4, 5, 6, 6 };
   unsigned sub = rs[rnd(10)];
   unsigned fs = rnd(32);
   const unsigned rt = any_reg();
   if (chance(2)) sub = rnd(32);
   if ((sub == 2 || sub == 6) && chance(85)) fs = chance(80) ? 31 : 0;
   if (sub < 3) wrote(rt);
   item_counts[ITEM_FPU_MOVE]++;
   return (0x11u << 26) | (sub << 21) | (rt << 16) | (fs << 11);
}

static uint32_t gen_fpu_mem(void)
{
   static const struct { unsigned op, size; } forms[] = { {49,4},{53,8},{57,4},{61,8} };
   const unsigned f = rnd(4);
   const unsigned base = base_reg();
   const unsigned ft = rnd(32);
   const uint16_t offset = memory_offset(forms[f].size);
   item_counts[ITEM_FPU_MEM]++;
   return mips_i(forms[f].op, base, ft, offset);
}

static uint32_t gen_misc(void)
{
   static const unsigned reserved_major[] = { 19, 28, 29, 30, 31, 50, 51, 54, 58, 59, 62 };
   static const unsigned reserved_special[] = { 1, 5, 10, 11, 14, 21, 40, 41, 53, 55, 57, 61 };
   unsigned a, b, c, d;
   item_counts[ITEM_MISC]++;
   switch (rnd(8))
   {
      case 0: case 1:                                                                   /* CACHE */
         a = base_reg();
         b = rnd(32);
         return mips_i(47, a, b, memory_offset(4));
      case 2:                                                                           /* COP2 */
         a = rnd(32);
         b = any_reg();
         c = rnd(32);
         return (18u << 26) | (a << 21) | (b << 16) | (c << 11);
      case 3:
         a = reserved_major[rnd(11)];
         return (a << 26) | (uint32_t)(rnd64() & 0x03FFFFFF);
      case 4:
         a = any_reg();
         b = any_reg();
         c = any_reg();
         d = rnd(32);
         return mips_r(a, b, c, d, reserved_special[rnd(12)]);
      case 5: return mips_r(0, 0, 0, rnd(32), 0x0F);                                    /* SYNC */
      case 6:                                                                           /* reserved REGIMM */
         a = any_reg();
         b = 4 + rnd(4);
         return mips_i(1, a, b, (uint16_t)rnd64());
      default: return 0;                                                                /* NOP */
   }
}

/* One word that is not a branch. `calm` asks for one that cannot fault. */
static uint32_t gen_simple(int calm)
{
   const unsigned pick = rnd(calm ? 44 : 100);
   if (pick < 22) return gen_alu();
   if (pick < 36) return gen_alu_imm();
   if (pick < 44) return gen_shift();
   if (pick < 49) return gen_muldiv();
   if (pick < 62) return gen_load();
   if (pick < 73) return gen_store();
   if (pick < 76) return gen_trap();
   if (pick < 80) return gen_cop0();
   if (pick < 81) return gen_tlb();
   if (pick < 89) return gen_fpu_arith();
   if (pick < 92) return gen_fpu_move();
   if (pick < 95) return gen_fpu_mem();
   if (pick < 98) return gen_misc();
   return 0;
}

static int branch_delta(void)
{
   const unsigned pick = rnd(100);
   if (pick < 72) return 2 + (int)rnd(12);
   if (pick < 94) return -(int)rnd(10) - 1;
   if (pick < 97) return 1;
   return 0;
}

static uint32_t gen_branch_word(void)
{
   static const unsigned regimm[] = { 0, 1, 2, 3, 16, 17, 18, 19 };
   unsigned rs, rt;
   switch (rnd(14))
   {
      case 0: case 1: rs = any_reg(); rt = any_reg(); return mips_i(4, rs, rt, 0);
      case 2: case 3: rs = any_reg(); rt = any_reg(); return mips_i(5, rs, rt, 0);
      case 4: rs = any_reg(); rt = chance(5) ? any_reg() : 0; return mips_i(6, rs, rt, 0);
      case 5: rs = any_reg(); rt = chance(5) ? any_reg() : 0; return mips_i(7, rs, rt, 0);
      case 6: rs = any_reg(); rt = any_reg(); return mips_i(20, rs, rt, 0);
      case 7: rs = any_reg(); rt = any_reg(); return mips_i(21, rs, rt, 0);
      case 8: rt = 22 + rnd(2); rs = any_reg(); return mips_i(rt, rs, 0, 0);
      case 9: case 10: case 11:
      {
         const unsigned rt = regimm[rnd(8)];
         if (rt >= 16) wrote(RA);
         return mips_i(1, any_reg(), rt, 0);
      }
      default: return mips_i(17, 8, chance(3) ? rnd(32) : rnd(4), 0);   /* BC1F/T/FL/TL */
   }
}

static uint32_t gen_slot(void)
{
   const unsigned pick = rnd(100);
   if (pick < 65) return gen_simple(1);
   if (pick < 88) return gen_simple(0);
   if (pick < 95) return 0;
   add_fixup((int)current.body_count + 1 + branch_delta(), FIX_BRANCH);
   return gen_branch_word();   /* a branch in a delay slot */
}

static void gen_branch(void)
{
   item_counts[ITEM_BRANCH]++;
   add_fixup((int)current.body_count + 1 + branch_delta(), FIX_BRANCH);
   put(gen_branch_word());
   put(gen_slot());
}

/* A branch to itself with a NOP in the slot: the interpreter's idle-loop
 * skip, which moves Count to the next event. */
static void gen_idle_loop(void)
{
   item_counts[ITEM_IDLE]++;
   if (chance(70)) put(mips_beq(R0, R0, -1));
   else
   {
      const unsigned op = 4 + rnd(2);
      const unsigned rs = any_reg();
      const unsigned rt = any_reg();
      put(mips_i(op, rs, rt, 0xFFFF));
   }
   put(0);
}

static void emit_address(unsigned r, uint32_t address)
{
   put(mips_lui(r, (uint16_t)(address >> 16)));
   put(mips_ori(r, r, (uint16_t)address));
}

static uint64_t random_wide_address(void)
{
   const uint64_t offset = rnd(0x2000);
   const uint64_t address = chance(88) ? offset & ~UINT64_C(7) : offset;
   switch (rnd(10))
   {
      case 0: case 1: return UINT64_C(0x9800000000000000) + DATA_PHYS + address;   /* xkphys, cached */
      case 2: return UINT64_C(0x9000000000000000) + DATA_PHYS + address;           /* uncached */
      case 3: return UINT64_C(0x9000000004000000) + address;                       /* SP memory */
      case 4: case 5: case 6: return WIDE_DATA + address;
      case 7: return WIDE_DATA + UINT64_C(0x100000000) + address;                  /* no entry */
      case 8: return WIDE_DATA + UINT64_C(0x4000000000000000) + address;           /* another region */
      default: return UINT64_C(0x0000010000000000) + address;                      /* in no segment */
   }
}

static void gen_pointer(void)
{
   const unsigned r = rnd(31) + 1;
   item_counts[ITEM_POINTER]++;
   if (wide_addresses && chance(50))
   {
      const uint64_t address = random_wide_address();
      put(mips_lui(r, (uint16_t)(address >> 48)));
      put(mips_ori(r, r, (uint16_t)(address >> 32)));
      put(mips_r(0, r, r, 16, 0x38));              /* dsll */
      put(mips_ori(r, r, (uint16_t)(address >> 16)));
      put(mips_r(0, r, r, 16, 0x38));
      put(mips_ori(r, r, (uint16_t)address));
      pointer_mask |= 1u << r;
      return;
   }
   emit_address(r, random_address());
   pointer_mask |= 1u << r;
}

static void gen_jump(void)
{
   const int target = (int)current.body_count + 1 + branch_delta();
   item_counts[ITEM_JUMP]++;
   if (chance(45))
   {
      add_fixup(target, FIX_JUMP);
      put((chance(50) ? 2u : 3u) << 26);
      if (current.body[current.body_count - 1] >> 26 == 3) wrote(RA);
      put(gen_slot());
      return;
   }
   {
      const unsigned r = rnd(31) + 1;
      const unsigned rd = chance(80) ? RA : any_reg();
      const int link = chance(40);
      if (chance(6))
      {
         /* Somewhere execution cannot continue: an unaligned address or one
          * with no mapping. Never a kseg0 address without memory behind it,
          * which the interpreter itself cannot fetch. */
         uint32_t address;
         if (chance(50))
         {
            address = UINT32_C(0x80000000) + CODE_PHYS + rnd(CODE_SIZE);
            address += 1 + rnd(3);
         }
         else
            address = MAPPED_DATA + DATA_SIZE + (rnd(0x400) << 2);
         emit_address(r, address);
      }
      else
      {
         add_fixup(target + 2, FIX_LUI);
         put(mips_lui(r, 0));
         add_fixup(target + 2, FIX_ORI);
         put(mips_ori(r, r, 0));
      }
      wrote(r);
      if (link) wrote(rd);
      put(link ? mips_jalr(rd, r) : mips_jr(r));
      put(gen_slot());
   }
}

/* A call to the subroutine at STUB_OFFSET through the code alias. Which
 * of the two subroutines runs depends on how entry 2 maps the alias now. */
static void gen_stub_call(void)
{
   const uint32_t stub = MAPPED_CODE + STUB_OFFSET;
   put(mips_lui(T8, (uint16_t)(stub >> 16)));
   put(mips_ori(T8, T8, (uint16_t)stub));
   put(mips_jalr(STUB_LINK, T8));
   put(mips_nop());
   wrote(T8);
   wrote(STUB_LINK);
}

/* A register jump into the other view of the code (see FIX_ALIAS_LUI), so
 * that the same instructions run under a mapped and an unmapped address,
 * and blocks exist for the alias when gen_remap changes what it means. */
static void gen_alias_jump(void)
{
   const int target = (int)current.body_count + 3 + branch_delta();
   const unsigned r = rnd(31) + 1;
   item_counts[ITEM_ALIAS_JUMP]++;
   if (chance(50))
   {
      gen_stub_call();
      return;
   }
   add_fixup(target, FIX_ALIAS_LUI);
   put(mips_lui(r, 0));
   add_fixup(target, FIX_ALIAS_ORI);
   put(mips_ori(r, r, 0));
   wrote(r);
   put(mips_jr(r));
   put(gen_slot());
}

/* Rewrites TLB entry 2, the even and odd pages at the start of the code
 * alias, to the variant pages or back to the body's pages, keeping the
 * current address space. A block made for an alias address before the write
 * must not run for it after. When the alias is where this runs, the next
 * instruction already comes from the new pages. */
static void gen_remap(void)
{
   const uint32_t phys = chance(50) ? VARIANT_PHYS : CODE_PHYS;
   const unsigned flags = TLB_G | TLB_V | TLB_D;
   const unsigned r = rnd(30) + 2;
   item_counts[ITEM_REMAP]++;
   put(mips_mfc0(r, CP0_ENTRYHI_REG));
   put(mips_i(0x0C, r, r, 0xFF));                 /* andi: the ASID */
   put(mips_lui(AT, MAPPED_CODE >> 16));
   put(mips_or(AT, AT, r));
   put(mips_mtc0(AT, CP0_ENTRYHI_REG));
   emit_address(AT, ((phys >> 12) << 6) | flags);
   put(mips_mtc0(AT, CP0_ENTRYLO0_REG));
   emit_address(AT, (((phys + 0x1000) >> 12) << 6) | flags);
   put(mips_mtc0(AT, CP0_ENTRYLO1_REG));
   put(mips_mtc0(R0, CP0_PAGEMASK_REG));
   put(mips_addiu(AT, R0, 2));
   put(mips_mtc0(AT, CP0_INDEX_REG));
   put(mips_tlbwi());
   wrote(AT);
   wrote(r);
   if (chance(60))
      gen_stub_call();
}

/* Puts a 64-bit address into TLB entry 31, whose low half is MAPPED_DATA and
 * whose pages are the data pages swapped, or takes it out again. Loads through
 * the 32-bit mapping follow. Wired at 31 makes TLBWR write the same entry. */
static void gen_extended_entry(void)
{
   const unsigned r = rnd(30) + 2;
   const int come = chance(60);
   const int random_write = chance(50);
   const unsigned flags = TLB_G | TLB_V | TLB_D;
   int loads = rnd(4);
   item_counts[ITEM_REMAP]++;
   put(mips_mfc0(r, CP0_ENTRYHI_REG));
   put(mips_i(0x0C, r, r, 0xFF));                 /* andi: the ASID */
   put(mips_addiu(AT, R0, come));
   put(mips_r(0, AT, AT, 3, 0x3C));               /* dsll32: bit 35 */
   put(mips_or(AT, AT, r));
   put(mips_lui(r, come ? MAPPED_DATA >> 16 : 0x7E00));
   put(mips_or(AT, AT, r));
   put(mips_mtc0(AT, CP0_ENTRYHI_REG) | (1u << 21));   /* dmtc0 */
   emit_address(r, come ? (((DATA_PHYS + 0x1000) >> 12) << 6) | flags : 0);
   put(mips_mtc0(r, CP0_ENTRYLO0_REG));
   emit_address(r, come ? ((DATA_PHYS >> 12) << 6) | flags : 0);
   put(mips_mtc0(r, CP0_ENTRYLO1_REG));
   put(mips_mtc0(R0, CP0_PAGEMASK_REG));
   put(mips_addiu(r, R0, 31));
   put(mips_mtc0(r, random_write ? CP0_WIRED_REG : CP0_INDEX_REG));
   put(random_write ? 0x42000006 : mips_tlbwi());       /* TLBWR */
   put(mips_i(0x0C, AT, AT, 0xFF));
   put(mips_mtc0(AT, CP0_ENTRYHI_REG));
   while (loads-- > 0)
   {
      const unsigned value = rnd(30) + 2;
      const uint16_t offset = (uint16_t)(rnd(0x800) << 2);
      put(mips_lui(AT, MAPPED_DATA >> 16));
      put(mips_i(0x23, AT, value, offset));       /* lw, from either page */
      wrote(value);
   }
   wrote(AT);
   wrote(r);
}

/* An instruction that always raises, for a delay slot. */
static uint32_t gen_raising(void)
{
   switch (rnd(4))
   {
      case 0: return mips_r(0, 0, 0, 0, 0x34);                         /* teq r0, r0 */
      case 1: return mips_r(0, 0, 0, 0, 0x0C);                         /* syscall */
      case 2: return mips_r(0, 0, 0, 0, 0x0D);                         /* break */
      default:                                                         /* no TLB entry */
      {
         const unsigned rt = any_reg();
         return mips_lw(rt, (int16_t)(rnd(0x400) << 2), R0);
      }
   }
}

/* A frame end the core cannot take where the VI arrives: MTC0 to Count in
 * a delay slot takes the VI inside an instruction and in a slot, so the
 * switch to the frontend is held for a later interrupt check
 * (interrupt.c, force_interrupt_check). A delay slot that raises while it
 * is held leaves skip_jump set past the end of its branch, and the next
 * branch that would be taken is not. The calm instructions before the MTC0
 * widen the window in which the VI can come due; cases with a fast VI
 * (vi_period) make that likely. */
static void gen_frame_end(void)
{
   unsigned n = rnd(24);
   item_counts[ITEM_FRAME_END]++;
   put(mips_mfc0(AT, CP0_COUNT_REG));
   while (n--)
      put(gen_simple(1));
   put(mips_beq(R0, R0, 1));
   put(mips_mtc0(AT, CP0_COUNT_REG));
   wrote(AT);
   if (chance(80))
   {
      put(mips_beq(R0, R0, 1));
      put(gen_raising());
   }
}

/* Overwrites an instruction near the store, including the one right after
 * it, with another valid instruction. */
static void gen_code_store(void)
{
   static const int deltas[] = { 1, 1, 1, 2, 2, 3, 4, 6, 9, -1, -2, -4, -7, 0 };
   const unsigned value = AT, pointer = rnd(30) + 2;
   const uint32_t word = chance(70) ? gen_simple(1) : (chance(50) ? 0 : gen_simple(0));
   item_counts[ITEM_CODE_STORE]++;
   emit_address(value, word);
   {
      /* The store is the fifth word of this item. */
      const int target = (int)current.body_count + 2 + deltas[rnd(sizeof(deltas) / sizeof(deltas[0]))];
      add_fixup(target, FIX_DATA_LUI);
      put(mips_lui(pointer, 0));
      add_fixup(target, FIX_DATA_ORI);
      put(mips_ori(pointer, pointer, 0));
   }
   wrote(value);
   wrote(pointer);
   put(mips_sw(value, 0, pointer));
}

/* ERET outside the handler: to a label, or to wherever the last exception
 * left EPC. The NOP keeps an exception or an MTC0 interrupt from returning
 * straight to the ERET with EPC naming it, which would loop without Count
 * moving. */
static void gen_eret(void)
{
   item_counts[ITEM_ERET]++;
   if (chance(70))
   {
      const int target = (int)current.body_count + 2 + branch_delta();
      add_fixup(target, FIX_LUI);
      put(mips_lui(AT, 0));
      add_fixup(target, FIX_ORI);
      put(mips_ori(AT, AT, 0));
      put(mips_mtc0(AT, CP0_EPC_REG));
      wrote(AT);
   }
   put(0);
   if (wide_addresses && chance(40))   /* in the slot of a branch, which it replaces */
   {
      add_fixup((int)current.body_count + 1 + branch_delta(), FIX_BRANCH);
      put(gen_branch_word());
   }
   put(mips_eret());
}

/* Gives a register a value that is not a sign-extended word. Most
 * instructions produce sign-extended words, and the 32-bit ones are defined
 * on the others too (SRA shifts all 64 bits; ADDU adds the low words), so
 * those inputs have to be kept in supply. */
static void gen_wide(void)
{
   const unsigned r = any_reg();
   const unsigned shifted = any_reg();
   const unsigned sa = rnd(32);
   unsigned other;
   item_counts[ITEM_WIDE]++;
   put(mips_r(0, shifted, r, sa, 0x3C));               /* dsll32 */
   other = any_reg();
   put(mips_r(r, other, r, 0, chance(50) ? 0x25 : 0x26));   /* or, xor */
   wrote(r);
}

/* An FPU load or result in the last instruction of one block, and an
 * instruction that reads the register, or its neighbour, first in the next.
 * The cost model charges an interlock across the two, which a block cannot
 * know when it is made. */
static void gen_fpu_pair(void)
{
   const unsigned value = rnd(32);
   const unsigned other = rnd(32);
   const unsigned read = chance(75) ? value : value ^ 1;
   const unsigned result = rnd(32);
   const unsigned size = chance(50) ? 4 : 8;
   uint32_t producer;
   item_counts[ITEM_FPU_PAIR]++;
   if (chance(50))
   {
      const unsigned base = base_reg();
      producer = mips_i(size == 4 ? 49 : 53, base, value, memory_offset(size));      /* lwc1, ldc1 */
   }
   else
      producer = (0x11u << 26) | (16u << 21) | (other << 16) | (other << 11) | (value << 6);   /* add.s */
   put(mips_beq(R0, R0, 1));
   put(producer);
   if (chance(50))
      put((0x11u << 26) | (16u << 21) | (other << 16) | (read << 11) | (result << 6));         /* add.s, fs */
   else
      put((0x11u << 26) | (16u << 21) | (read << 16) | (other << 11) | (result << 6) | 2);     /* mul.s, ft */
}

static void emit_value(unsigned r, uint64_t value)
{
   put(mips_lui(r, (uint16_t)(value >> 48)));
   put(mips_ori(r, r, (uint16_t)(value >> 32)));
   put(mips_r(0, r, r, 16, 0x38));              /* dsll */
   put(mips_ori(r, r, (uint16_t)(value >> 16)));
   put(mips_r(0, r, r, 16, 0x38));
   put(mips_ori(r, r, (uint16_t)value));
   wrote(r);
}

/* A watched doubleword in the data pages and accesses to it and beside it,
 * through any view of those pages. The watch often stays set, so that code
 * further on runs into it. Op 47 is CACHE, here with any operation: a watch
 * does not stop it. */
static void gen_watch(void)
{
   static const uint32_t views[] = { UINT32_C(0x80000000) + DATA_PHYS, UINT32_C(0xA0000000) + DATA_PHYS, MAPPED_DATA };
   const uint32_t offset = rnd(DATA_SIZE / 8) << 3;
   const uint32_t view = views[rnd(3)];
   const unsigned r = rnd(31) + 1;
   unsigned n = 1 + rnd(4);
   item_counts[ITEM_WATCH]++;
   emit_address(AT, (DATA_PHYS + offset) | (1 + rnd(3)));
   put(mips_mtc0(AT, CP0_WATCHLO_REG));
   wrote(AT);
   emit_address(r, view + offset);
   pointer_mask = (pointer_mask | 1u << r) & ~(1u << AT);
   while (n--)
   {
      static const unsigned ops[] = { 32, 35, 55, 40, 43, 63, 49, 57, 26, 46, 48, 56, 47 };
      const unsigned op = ops[rnd(sizeof(ops) / sizeof(ops[0]))];
      const unsigned rt = any_reg();
      const int16_t near_by = (int16_t)(((int)rnd(3) - 1) * 8);
      if (rt != r)
         put(mips_i(op, r, rt, (uint16_t)near_by));
      if (op < 40 || op == 56 || op == 48)
         wrote(rt);
   }
   if (chance(40))
      put(mips_mtc0(R0, CP0_WATCHLO_REG));
}

/* The MI's repeat mode (the next store fills up to 128 bytes) and upper mode,
 * then a store. The handler's log is in RDRAM too, so an exception between
 * the two takes the repeat. */
static void gen_mi_mode(void)
{
   const int upper = chance(25);
   const unsigned r = rnd(30) + 2;
   const uint32_t view = chance(50) ? UINT32_C(0x80000000) : UINT32_C(0xA0000000);
   item_counts[ITEM_MI_MODE]++;
   put(mips_lui(AT, 0xA430));
   put(mips_ori(r, R0, (uint16_t)(upper ? 0x2000 : 0x100 | rnd(128))));
   put(mips_sw(r, 0, AT));
   wrote(r);
   emit_address(r, view + DATA_PHYS + (rnd(DATA_SIZE / 8) << 3));
   wrote(AT);
   pointer_mask |= 1u << r;
   {
      static const unsigned ops[] = { 40, 41, 43, 43, 63, 42, 57, 61 };
      const unsigned op = ops[rnd(8)];
      const unsigned rt = any_reg();
      const uint16_t offset = memory_offset(8);
      put(mips_i(op, r, rt, offset));
   }
   if (chance(30)) put(gen_store());
   if (upper || chance(50))
   {
      put(mips_lui(AT, 0xA430));
      put(mips_ori(r, R0, 0x1080));   /* clears both modes */
      put(mips_sw(r, 0, AT));
      wrote(r);
   }
}

/* LL and SC, or their doubleword forms, to one address with something in
 * between, and a branch on the result as a lock has it. */
static void gen_linked(void)
{
   const unsigned base = base_reg();
   const int wide = chance(35);
   const uint16_t offset = memory_offset(wide ? 8 : 4);
   const unsigned value = rnd(31) + 1;
   unsigned n = rnd(4);
   item_counts[ITEM_LINKED]++;
   if (value == base)
      return;
   put(mips_i(wide ? 52 : 48, base, value, offset));
   while (n--)
      put(chance(70) ? gen_alu() : gen_simple(0));
   put(mips_i(chance(90) == wide ? 60 : 56, base, value, offset));
   wrote(value);
   add_fixup((int)current.body_count + 1 + 2 + (int)rnd(6), FIX_BRANCH);
   put(mips_beq(value, R0, 0));
   put(gen_simple(1));
}

/* A conversion or compare of a value near a power of two at which a word, a
 * long, a mantissa or the VR4300's conversion range ends: the power itself,
 * a few units in the last place away, or a quarter to four integers away. */
static void gen_convert(void)
{
   static const unsigned exponents[] = { 0, 1, 23, 24, 30, 31, 32, 52, 53, 54, 55, 62, 63, 64 };
   static const unsigned functions[] = { 8, 9, 10, 11, 12, 13, 14, 15, 36, 37, 32, 33, 50, 60 };
   const unsigned exponent = exponents[rnd(sizeof(exponents) / sizeof(exponents[0]))];
   const uint64_t sign = rnd(2);
   const unsigned pick = rnd(10);
   const unsigned even = chance(80) ? ~1u : ~0u;
   const unsigned from = rnd(32) & even;
   const unsigned to = rnd(32) & even;
   unsigned function = functions[rnd(sizeof(functions) / sizeof(functions[0]))];
   const unsigned mantissa = pick < 5 ? 52 : 23;
   uint64_t value, step = rnd(4);
   unsigned format;
   item_counts[ITEM_CONVERT]++;
   if (pick < 8)
   {
      format = mantissa == 52 ? 17 : 16;
      value = (uint64_t)((mantissa == 52 ? 1023 : 127) + exponent) << mantissa;
      if (exponent < mantissa && chance(60))
      {
         const unsigned unit = mantissa - exponent + rnd(5);   /* a quarter integer and up */
         step = UINT64_C(1) << (unit > 2 ? unit - 2 : 0);
      }
      value = chance(50) ? value + step : value - step;
      value |= sign << (mantissa == 52 ? 63 : 31);
      if (mantissa == 23)
         value = (uint64_t)(int64_t)(int32_t)value;
   }
   else
   {
      format = 20 + rnd(2);
      value = UINT64_C(1) << (exponent & 63);
      value = chance(50) ? value + step : value - step;
      if (sign)
         value = 0 - value;
      function = 32 + rnd(2);
   }
   emit_value(AT, value);
   if (chance(35))
   {
      const unsigned r = any_reg();
      put(mips_ori(r, R0, (uint16_t)rnd(4)));                                  /* the rounding mode, no enables */
      put((0x11u << 26) | (6u << 21) | (r << 16) | (31u << 11));
      wrote(r);
   }
   put((0x11u << 26) | (5u << 21) | (AT << 16) | (from << 11));                /* dmtc1 */
   if (function >= 48)   /* C.cond: with the same value, or the one a unit in the last place away */
   {
      put(mips_i(0x19, AT, AT, (uint16_t)(rnd(3) - 1)));                       /* daddiu */
      put((0x11u << 26) | (5u << 21) | (AT << 16) | (to << 11));
      put((0x11u << 26) | (format << 21) | (to << 16) | (from << 11) | function);
      return;
   }
   put((0x11u << 26) | (format << 21) | (from << 16) | (from << 11) | (to << 6) | function);
}

/* The timer due among the next instructions, or already past. */
static void gen_timer(void)
{
   item_counts[ITEM_TIMER]++;
   put(mips_mfc0(AT, CP0_COUNT_REG));
   put(mips_addiu(AT, AT, (int16_t)(rnd(40) - 4)));
   put(mips_mtc0(AT, CP0_COMPARE_REG));
   wrote(AT);
}

/* An SP DMA over the running code: a stretch of the body goes to DMEM, one of
 * its words is replaced there, and it comes back over the same place, at or
 * near the store that starts the DMA. That store may be in a delay slot, and
 * the timer may be due at it. */
static void gen_code_dma(void)
{
   const unsigned dram = 2 + rnd(10), length = 12 + rnd(10);
   const uint32_t bytes = 8 * (1 + rnd(8));
   const uint32_t word = chance(80) ? gen_simple(1) : 0;
   const uint32_t at = 4 * rnd(bytes / 4);
   const int in_slot = chance(35);
   item_counts[ITEM_CODE_DMA]++;
   if (chance(30))
      gen_timer();
   {
      /* The store is 15 words on, or 16 behind its branch. */
      const int target = (int)current.body_count + 15 + in_slot + (int)rnd(8) - 5;
      add_fixup(target, FIX_PHYS_LUI);
      put(mips_lui(dram, 0));
      add_fixup(target, FIX_PHYS_ORI);
      put(mips_ori(dram, dram, 0));
   }
   put(mips_lui(AT, 0xA404));
   put(mips_ori(length, R0, (uint16_t)(bytes - 1)));
   put(mips_sw(R0, 0, AT));
   put(mips_sw(dram, 4, AT));
   put(mips_sw(length, 8, AT));      /* to DMEM */
   emit_address(K1, word);
   put(mips_lui(AT, 0xA400));
   put(mips_sw(K1, (int16_t)at, AT));
   put(mips_lui(AT, 0xA404));
   put(mips_sw(R0, 0, AT));
   put(mips_sw(dram, 4, AT));
   put(0);
   if (in_slot)
   {
      add_fixup((int)current.body_count + 1 + branch_delta(), FIX_BRANCH);
      put(gen_branch_word());
   }
   put(mips_sw(length, 12, AT));     /* and back */
   wrote(AT);
   wrote(dram);
   wrote(length);
}

static void gen_item(void)
{
   unsigned pick;
   if (rare_items && chance(20))
   {
      switch (rnd(10))
      {
         case 0: case 1: gen_watch(); break;
         case 2: gen_mi_mode(); break;
         case 3: case 4: gen_linked(); break;
         case 5: case 6: case 7: gen_convert(); break;
         case 8: gen_timer(); break;
         default: gen_code_dma(); break;
      }
      return;
   }
   /* Only with the cost model, so that other runs' seeds keep their cases. */
   if (cpu_time_setting && chance(3))
   {
      gen_fpu_pair();
      return;
   }
   pick = rnd(1000);
   if (pick < 110) gen_branch();
   else if (pick < 140) gen_jump();
   else if (pick < 195) gen_pointer();
   else if (pick < 215) gen_code_store();
   else if (pick < 221) gen_idle_loop();
   else if (pick < 224) gen_eret();
   else if (pick < 264) gen_wide();
   else if (pick < 279) gen_alias_jump();
   else if (pick < 286)
   {
      if (extended_tlb && chance(60)) gen_extended_entry();
      else gen_remap();
   }
   else if (pick < 298) gen_frame_end();
   else if (pick < 310) { item_counts[ITEM_MULDIV]++; gen_muldiv_edge(); }
   else put(gen_simple(0));
}

static int is_register_jump(uint32_t word)
{
   return (word & 0xFC00003Eu) == 0x00000008u || word == 0x42000018u;   /* JR, JALR, ERET */
}

/* `code`: the address will be executed. Execution never enters at a JR, a
 * JALR or an ERET, whose target was set up by the words before it; entered
 * directly they would go wherever a random register points, which is where
 * the interpreter has no memory to fetch from. */
static uint32_t body_address(int index, int code)
{
   if (index < 0) index = 0;
   if (index > (int)current.body_count - 3) index = (int)current.body_count - 3;   /* the stop sequence */
   while (code && is_register_jump(current.body[index]))
      ++index;
   return current.body_vaddr + 4u * (unsigned)index;
}

/* The same body word seen through the other view of the code pages. */
static uint32_t other_view(uint32_t address)
{
   if ((address & UINT32_C(0xC0000000)) == UINT32_C(0x80000000))
      return MAPPED_CODE + ((address & UINT32_C(0x1FFFFFFF)) - CODE_PHYS);
   return UINT32_C(0x80000000) + CODE_PHYS + (address - MAPPED_CODE);
}

static void apply_fixups(void)
{
   unsigned i;
   for (i = 0; i < fixup_count; ++i)
   {
      uint32_t *word = &current.body[fixups[i].word];
      const uint32_t target = body_address(fixups[i].target, fixups[i].kind < FIX_DATA_LUI);
      switch (fixups[i].kind)
      {
         case FIX_BRANCH:
            *word = (*word & 0xFFFF0000u) | (uint16_t)((int32_t)(target - (current.body_vaddr + 4 * fixups[i].word + 4)) >> 2);
            break;
         case FIX_JUMP:
            *word = (*word & 0xFC000000u) | ((target >> 2) & 0x03FFFFFFu);
            break;
         case FIX_LUI: case FIX_DATA_LUI:
            *word = (*word & 0xFFFF0000u) | (target >> 16);
            break;
         case FIX_ORI: case FIX_DATA_ORI:
            *word = (*word & 0xFFFF0000u) | (target & 0xFFFF);
            break;
         case FIX_PHYS_LUI:
            *word = (*word & 0xFFFF0000u) | ((target - current.body_vaddr + current.body_phys) >> 16);
            break;
         case FIX_PHYS_ORI:
            *word = (*word & 0xFFFF0000u) | ((target - current.body_vaddr + current.body_phys) & 0xFFFF);
            break;
         case FIX_ALIAS_LUI:
            *word = (*word & 0xFFFF0000u) | (other_view(target) >> 16);
            break;
         case FIX_ALIAS_ORI:
            *word = (*word & 0xFFFF0000u) | (other_view(target) & 0xFFFF);
            break;
      }
   }
}

/* ---- prologue and handler --------------------------------------------------- */
static void pro(uint32_t word) { current.prologue[current.prologue_count++] = word; }
static void pro_li(unsigned r, uint32_t value)
{
   pro(mips_lui(r, (uint16_t)(value >> 16)));
   pro(mips_ori(r, r, (uint16_t)value));
}

/* An entry for the two pages at vaddr: the even one to phys, the odd one to
 * odd_phys. */
static void pro_tlb_pair(unsigned index, uint32_t vaddr, uint32_t phys, uint32_t odd_phys,
                         unsigned flags0, unsigned flags1, unsigned asid)
{
   pro_li(K0, (vaddr & 0xFFFFE000u) | asid);
   pro(mips_mtc0(K0, CP0_ENTRYHI_REG));
   pro_li(K0, ((phys >> 12) << 6) | flags0);
   pro(mips_mtc0(K0, CP0_ENTRYLO0_REG));
   pro_li(K0, ((odd_phys >> 12) << 6) | flags1);
   pro(mips_mtc0(K0, CP0_ENTRYLO1_REG));
   pro(mips_mtc0(R0, CP0_PAGEMASK_REG));
   pro(mips_addiu(K0, R0, (int16_t)index));
   pro(mips_mtc0(K0, CP0_INDEX_REG));
   pro(mips_tlbwi());
}

static void pro_tlb_entry(unsigned index, uint32_t vaddr, uint32_t phys, unsigned flags0, unsigned flags1, unsigned asid)
{
   pro_tlb_pair(index, vaddr, phys, phys + 0x1000, flags0, flags1, asid);
}

static uint32_t random_status(void)
{
   uint32_t status = 0;
   if (chance(85)) status |= CP0_STATUS_CU1;
   if (chance(50)) status |= CP0_STATUS_FR;
   if (chance(50)) status |= CP0_STATUS_CU0;
   if (chance(50)) status |= CP0_STATUS_CU2;
   if (chance(55)) status |= CP0_STATUS_IE;
   if (chance(60)) status |= (rnd(256) << 8) | CP0_STATUS_IM7;
   if (chance(extended_tlb ? 60 : 8)) status |= CP0_STATUS_KX;
   if (chance(5)) status |= CP0_STATUS_SX;
   if (chance(5)) status |= CP0_STATUS_UX;
   if (chance(10)) status |= rnd(4) << 3;                     /* KSU */
   if (chance(4)) status |= CP0_STATUS_EXL;
   if (chance(2)) status |= CP0_STATUS_ERL;
   if (chance(4)) status |= rnd(16) << 20;                    /* DS bits */
   if (wide_addresses && chance(85)) status |= CP0_STATUS_KX | CP0_STATUS_SX | CP0_STATUS_UX;
   return status;
}

static void build_prologue(void)
{
   const unsigned asid = chance(70) ? 0 : rnd(4);
   current.prologue_count = 0;
   /* Data: a writable page, a read-only page, an invalid page, a writable
    * page. The second entry is sometimes private to one address space, and
    * its last page is sometimes SP memory instead of RDRAM, so that a
    * mapped access reaches a device. */
   pro_tlb_entry(0, MAPPED_DATA, DATA_PHYS, TLB_G | TLB_V | TLB_D, TLB_G | TLB_V, 0);
   {
      const uint32_t odd_phys = chance(15) ? UINT32_C(0x04000000) : DATA_PHYS + 0x3000;
      const unsigned global0 = chance(75) ? TLB_G : 0;
      const unsigned global1 = chance(75) ? TLB_G : 0;
      pro_tlb_pair(1, MAPPED_DATA + 0x2000, DATA_PHYS + 0x2000, odd_phys,
            global0, global1 | TLB_V | TLB_D, asid);
   }
   pro_tlb_entry(2, MAPPED_CODE, CODE_PHYS, TLB_G | TLB_V | TLB_D, TLB_G | TLB_V | TLB_D, 0);
   pro_tlb_entry(3, MAPPED_CODE + 0x2000, CODE_PHYS + 0x2000, TLB_G | TLB_V | TLB_D, TLB_G | TLB_V | TLB_D, 0);
   if (wide_addresses)
   {
      const uint32_t flags = TLB_G | TLB_V;
      pro_li(K0, (uint32_t)(WIDE_DATA >> 32));
      pro(mips_r(0, K0, K0, 0, 0x3C));             /* dsll32 */
      pro_li(K1, (uint32_t)WIDE_DATA);
      pro(mips_or(K0, K0, K1));
      pro((0x10u << 26) | (5u << 21) | (K0 << 16) | (CP0_ENTRYHI_REG << 11));   /* dmtc0 */
      pro_li(K0, ((DATA_PHYS >> 12) << 6) | flags | TLB_D);
      pro(mips_mtc0(K0, CP0_ENTRYLO0_REG));
      pro_li(K0, (((DATA_PHYS + 0x1000) >> 12) << 6) | flags | (chance(50) ? TLB_D : 0));
      pro(mips_mtc0(K0, CP0_ENTRYLO1_REG));
      pro(mips_mtc0(R0, CP0_PAGEMASK_REG));
      pro(mips_addiu(K0, R0, 4));
      pro(mips_mtc0(K0, CP0_INDEX_REG));
      pro(mips_tlbwi());
   }
   pro_li(K0, asid);
   pro(mips_mtc0(K0, CP0_ENTRYHI_REG));
   /* The timer, a short way ahead; the handler re-arms it. */
   pro(mips_mfc0(K0, CP0_COUNT_REG));
   pro(mips_addiu(K0, K0, (int16_t)(40 + rnd(3000))));
   pro(mips_mtc0(K0, CP0_COMPARE_REG));
   pro_li(K1, current.body_vaddr);
   pro_li(K0, random_status());
   pro(mips_mtc0(K0, CP0_STATUS_REG));
   pro(mips_jr(K1));
   pro(mips_nop());
}

/* Vectors at 0x000, 0x080 and 0x180 of RDRAM. */
static unsigned build_handler(uint32_t *words)
{
   unsigned n = 0, to_stop_limit, to_stop_watchdog, to_sync, stop, sync;
#define H(word) (words[n++] = (word))
   H(mips_lui(K1, 0x8000 | (LOG_PHYS >> 16)));
   H(mips_lw(K0, 0, K1));
   H(mips_addiu(K0, K0, 1));
   H(mips_sw(K0, 0, K1));
   H(mips_r(0, K0, K0, 4, 0x00));                 /* sll k0, k0, 4 */
   H(mips_r(K1, K0, K1, 0, 0x21));                /* addu k1, k1, k0 */
   H(mips_mfc0(K0, CP0_EPC_REG));      H(mips_sw(K0, 0, K1));
   H(mips_mfc0(K0, CP0_CAUSE_REG));    H(mips_sw(K0, 4, K1));
   H(mips_mfc0(K0, CP0_BADVADDR_REG)); H(mips_sw(K0, 8, K1));
   H(mips_mfc0(K0, CP0_COUNT_REG));    H(mips_sw(K0, 12, K1));
   H(mips_lui(K1, 0x8000 | (LOG_PHYS >> 16)));
   H(mips_lw(K0, 0, K1));
   H(mips_i(0x0B, K0, K0, (uint16_t)current.exception_limit));   /* sltiu */
   to_stop_limit = n; H(mips_beq(K0, R0, 0));
   H(mips_mfc0(K0, CP0_CAUSE_REG));
   H(mips_i(0x0C, K0, K1, 0x1000));               /* andi k1, k0, IP4: the watchdog */
   to_stop_watchdog = n; H(mips_bne(K1, R0, 0));
   H(mips_i(0x0C, K0, K1, 0x007C));               /* andi k1, k0, ExcCode */
   to_sync = n; H(mips_bne(K1, R0, 0));
   H(mips_nop());
   /* An interrupt: re-arm the timer (which clears IP7), drop the software
    * interrupts. */
   H(mips_mfc0(K0, CP0_COMPARE_REG));
   H(mips_addiu(K0, K0, 1777));
   H(mips_mtc0(K0, CP0_COMPARE_REG));
   H(mips_mtc0(R0, CP0_CAUSE_REG));
   H(mips_eret());
   sync = n;
   /* An exception: resume after the instruction, or after the branch and its
    * slot when it was taken in a slot. */
   H(mips_mfc0(K0, CP0_EPC_REG));
   H(mips_mfc0(K1, CP0_CAUSE_REG));
   H(mips_r(0, K1, K1, 31, 0x02));                /* srl k1, k1, 31 */
   H(mips_r(0, K1, K1, 2, 0x00));                 /* sll k1, k1, 2 */
   H(mips_r(K0, K1, K0, 0, 0x21));
   H(mips_addiu(K0, K0, 4));
   H(mips_mtc0(K0, CP0_EPC_REG));
   H(mips_eret());
   stop = n;
   H(mips_lui(K1, CPU_HARNESS_STOP >> 16));
   H(mips_sw(R0, 0, K1));
   H(mips_nop());
#undef H
   words[to_stop_limit] |= (uint16_t)(stop - to_stop_limit - 1);
   words[to_stop_watchdog] |= (uint16_t)(stop - to_stop_watchdog - 1);
   words[to_sync] |= (uint16_t)(sync - to_sync - 1);
   return n;
}

/* ---- case generation ---------------------------------------------------------- */
/* Revisit a known target after changing its mapping or backing bytes.
 * Keep the caller in kseg0, except for a mapped jump trampoline. */
static void mapped_call(uint32_t pc)
{
   pro_li(T8, pc);
   pro(mips_jalr(STUB_LINK, T8));
   pro(mips_nop());
}

/* The focused (--mapped) cases, by seed modulo MAPPED_CASES. Each group of
 * MAPPED_GROUP seeds covers every scenario on both pages of an entry, with
 * each cartridge region. The groups differ in where the code alias lies
 * (the guard covers kuseg, kseg2 and kseg3 alike) and in how far apart the
 * two frames it is remapped between are (the guard compares the whole
 * lookup-table word, so frames that differ only above bit 15 must count as
 * different). Seeds 0 to MAPPED_GROUP - 1 are the original set. The edge
 * cases follow the groups. */
enum { INDEXED, RANDOM_WRITE, ASID, GLOBAL, SELF_WRITE, HIDDEN_WRITE, CARTRIDGE,
       INVALID, DIRECT_JUMP, SWITCH_IN_BLOCK, SP_WRITE, MIXED_GLOBAL, SPLIT_SLOT, SCENARIOS,
       /* Edge cases: cartridge code that runs to the last word of its image,
        * and a mapped loop that the timer interrupts. */
       ROM_END = SCENARIOS, INTERRUPT };
#define MAPPED_GROUP (2u * SCENARIOS * 4u)
static const struct mapped_layout
{
   uint32_t alias;     /* the code alias, two entries of two pages */
   uint32_t variant;   /* the frames the alias is remapped to */
} mapped_layouts[] = {
   { MAPPED_CODE, VARIANT_PHYS },           /* kuseg; the frames differ in bits 12-13 */
   { 0xC0800000u, VARIANT_PHYS },           /* kseg2 */
   { 0xE0800000u, CODE_PHYS + 0x40000u },   /* kseg3; 256 KiB apart */
   { MAPPED_CODE, 0x00610000u },            /* kuseg; the frames differ in bits 16-22 */
};
#define MAPPED_LAYOUTS (sizeof(mapped_layouts) / sizeof(mapped_layouts[0]))
#define MAPPED_EDGE_CASES 32u
#define MAPPED_CASES (MAPPED_LAYOUTS * MAPPED_GROUP + MAPPED_EDGE_CASES)

/* Where tlb_rom_address puts the 0x7f000000 window in the cartridge image. */
static uint32_t goldeneye_base(unsigned country)
{
   return country == 0x50 ? 0x329f0u : country == 0x4a ? 0x34b70u : 0x34b30u;
}

static void generate_mapped(uint64_t seed)
{
   static const unsigned countries[] = { 0x45, 0x4a, 0x50, 0xff };
   const unsigned index = (unsigned)(seed % MAPPED_CASES);
   const int edge = index >= MAPPED_LAYOUTS * MAPPED_GROUP;
   /* An edge case's number within its kind. */
   const unsigned kind_index = edge ? (index - MAPPED_LAYOUTS * MAPPED_GROUP) / 2 : 0;
   const unsigned scenario = !edge ? index % SCENARIOS : index % 2 ? INTERRUPT : ROM_END;
   const unsigned odd = !edge ? index / SCENARIOS % 2 : kind_index % 2;
   const struct mapped_layout *layout =
      &mapped_layouts[!edge ? index / MAPPED_GROUP : scenario == INTERRUPT ? kind_index / 2 % MAPPED_LAYOUTS : 0];
   const uint32_t alias = layout->alias, variant = layout->variant;
   const unsigned rw = TLB_V | TLB_D;
   const unsigned flags = scenario == ASID || scenario == SWITCH_IN_BLOCK ? rw : rw | TLB_G;
   unsigned asid, other, i;
   uint32_t pc;

   memset(&current, 0, sizeof(current));
   rng_state = seed * UINT64_C(0x2545F4914F6CDD1D) + 1;
   asid = rnd(256);
   other = asid ^ (1 + rnd(255));
   current.variant_phys = variant;
   current.stub_offset = odd * 0x1000 + 0x800 + 4 * rnd(400);
   if (scenario == SPLIT_SLOT)
      current.stub_offset = 0xff8; /* JR at 0xffc, its slot on the odd page */
   pc = alias + current.stub_offset;
   current.watchdog = 4000;
   current.exception_limit = 4;
   current.frame_limit = 3;
   current.body_phys = CODE_PHYS;
   current.body_vaddr = 0x80000000 + PROLOGUE_PHYS;
   current.gpr[V0] = rnd64();
   for (i = 0; i < 2; ++i)
   {
      current.stub[i][0] = mips_addiu(V0, V0, (int16_t)(1 + rnd(1024) + i * 1024));
      current.stub[i][1] = mips_jr(STUB_LINK);
      current.stub[i][2] = mips_addiu(V1, V1, (int16_t)(i + 1));
   }

   if (scenario == CARTRIDGE)
   {
      /* The fixed cartridge mapping wins even over a present TLB entry.
       * Exercise both sides of a virtual page boundary and all regions. */
      current.country = countries[index / (2 * SCENARIOS) % 4];
      pc = 0x7f000000 + (odd ? 0xffc : 0xff8);
      current.cart_pc = pc;
      pro_tlb_entry(31, 0x7f000000, CODE_PHYS, flags, flags, asid);
      mapped_call(pc);
   }
   else if (scenario == ROM_END)
   {
      /* A block whose last word is the last word of the cartridge image,
       * reached through the 0x7f000000 window, kseg0, kseg1 or a TLB page
       * on the cartridge. The image ends inside the virtual page and an
       * inaccessible page follows it, so decoding or checking past the end
       * faults. The block ends in a SYSCALL that ends the case: the
       * interpreter does not bound cartridge fetches either, so execution
       * must not continue past the image. */
      const unsigned via = kind_index % 4;
      const unsigned words = 1 + rnd(3);
      uint32_t end;
      current.country = countries[kind_index / 4 % 4];
      current.rom_size = 0x40000u - 0x10u - 4 * rnd(64);
      switch (via)
      {
         case 0: end = 0x7f000000u + current.rom_size - goldeneye_base(current.country); break;
         case 1: end = 0x90000000u + current.rom_size; break;
         case 2: end = 0xb0000000u + current.rom_size; break;
         default:
            end = alias + (current.rom_size & 0xfffu);
            pro_tlb_entry(31, alias, 0x10000000u + (current.rom_size & ~0xfffu), flags, flags, asid);
            break;
      }
      current.rom_words = words;
      current.stub[0][0] = mips_addiu(V0, V0, (int16_t)(1 + rnd(1024)));
      current.stub[0][1] = mips_addiu(V1, V1, 1);
      current.stub[0][2] = 0x0000000C;   /* syscall */
      memmove(current.stub[0], current.stub[0] + 3 - words, 4 * words);
      current.exception_limit = 1;
      pc = end - 4 * words;
      current.cart_pc = pc;
      mapped_call(pc);
   }
   else if (scenario == INTERRUPT)
   {
      /* A loop on the alias that chains to itself while the timer
       * interrupts it every 1777 Count ticks, so interrupts come due at
       * the chain point into a mapped block and return into it. The alias
       * is then remapped and the loop runs again from the variant. */
      for (i = 0; i < 2; ++i)
      {
         current.stub[i][0] = mips_addiu(V0, V0, (int16_t)(1 + rnd(1024) + i * 1024));
         current.stub[i][1] = mips_addiu(T0, T0, -1);
         current.stub[i][2] = mips_bne(T0, R0, -3);
         current.stub[i][3] = mips_addiu(V1, V1, (int16_t)(i + 1));
         current.stub[i][4] = mips_jr(STUB_LINK);
         current.stub[i][5] = mips_nop();
      }
      current.exception_limit = 64;
      current.watchdog = 1u << 22;
      pro_tlb_entry(31, alias, CODE_PHYS, flags, flags, asid);
      /* Only the timer, with EXL and ERL clear. */
      pro(mips_mfc0(K0, CP0_STATUS_REG));
      pro_li(K1, ~UINT32_C(0xFF06));
      pro(mips_r(K0, K1, K0, 0, 0x24));             /* and k0, k0, k1 */
      pro(mips_ori(K0, K0, 0x8001));                /* IM7, IE */
      pro(mips_mtc0(K0, CP0_STATUS_REG));
      pro(mips_mfc0(K0, CP0_COUNT_REG));
      pro(mips_addiu(K0, K0, (int16_t)(20 + rnd(1800))));
      pro(mips_mtc0(K0, CP0_COMPARE_REG));
      pro_li(T0, 200 + rnd(400));
      mapped_call(pc);
      pro_tlb_pair(31, alias, odd ? CODE_PHYS : variant,
            (odd ? variant : CODE_PHYS) + 0x1000, flags, flags, asid);
      pro_li(T0, 200 + rnd(400));
   }
   else
   {
      pro_tlb_entry(31, alias, CODE_PHYS, flags, flags, asid);
      if (scenario == ASID || scenario == SWITCH_IN_BLOCK)
      {
         pro_tlb_entry(30, alias, variant, rw, rw, other);
         pro_li(K0, asid);
         pro(mips_mtc0(K0, CP0_ENTRYHI_REG));
      }
      if (scenario == DIRECT_JUMP)
      {
         /* A constant-target jump, independent of the indirect chain path. */
         pro_tlb_entry(29, alias + 0x4000, DATA_PHYS, flags, flags, asid);
         current.data[0] = mips_j(pc);
         pc = alias + 0x4000;
      }
      if (scenario == SELF_WRITE)
      {
         /* Each visit overwrites the instruction after the store. */
         pro_li(T0, mips_addiu(V0, V0, 2048));
         current.stub[0][0] = mips_sw(T0, 4, T8);
         current.stub[0][1] = mips_addiu(V0, V0, 1);
         current.stub[0][2] = mips_jr(STUB_LINK);
      }
      if (scenario == SWITCH_IN_BLOCK)
      {
         /* The very next instruction must be fetched with the new ASID. */
         pro_li(T0, other);
         current.stub[0][0] = mips_mtc0(T0, CP0_ENTRYHI_REG);
      }
      mapped_call(pc);
      switch (scenario)
      {
         case INDEXED: case RANDOM_WRITE: case DIRECT_JUMP:
            /* Remap only the selected half. Wired=31 forces TLBWR to
             * replace the same entry as the indexed write. */
            pro(mips_addiu(K0, R0, 31));
            pro(mips_mtc0(K0, CP0_WIRED_REG));
            pro_tlb_pair(31, alias, odd ? CODE_PHYS : variant,
                  (odd ? variant : CODE_PHYS) + 0x1000, flags, flags, asid);
            if (scenario == RANDOM_WRITE)
               current.prologue[current.prologue_count - 1] = 0x42000006; /* TLBWR */
            break;
         case ASID: case GLOBAL:
            pro_li(K0, other);
            pro(mips_mtc0(K0, CP0_ENTRYHI_REG));
            break;
         case SELF_WRITE:
            pro_li(T0, mips_addiu(V0, V0, 4096));
            break;
         case SP_WRITE:
            /* The writing instruction itself runs outside any block. */
            current.sp_store = 1;
            pro_li(T0, mips_addiu(V0, V0, 4096));
            pro_li(T1, 0x80000000 + CODE_PHYS + current.stub_offset);
            mapped_call(0xa4000100);
            break;
         case MIXED_GLOBAL:
            /* Only one G bit is set. Switching ASID must hide the entry. */
            pro_tlb_entry(31, alias, CODE_PHYS, rw, rw | TLB_G, asid);
            pro_li(K0, other);
            pro(mips_mtc0(K0, CP0_ENTRYHI_REG));
            break;
         case HIDDEN_WRITE:
            /* Write the physical alias while the old block is hidden. */
            pro_tlb_entry(31, alias, variant, flags, flags, asid);
            mapped_call(pc);
            pro_li(T0, mips_addiu(V0, V0, 4096));
            pro_li(T1, 0xa0000000 + CODE_PHYS + current.stub_offset);
            pro(mips_sw(T0, 0, T1));
            pro_tlb_entry(31, alias, CODE_PHYS, flags, flags, asid);
            break;
         case SPLIT_SLOT:
            pro_tlb_pair(31, alias, CODE_PHYS, variant + 0x1000, flags, flags, asid);
            break;
         case INVALID:
            pro_tlb_entry(31, alias, CODE_PHYS, odd ? flags : TLB_G,
                  odd ? TLB_G : flags, asid);
            break;
      }
   }
   mapped_call(pc);
   pro(mips_lui(K1, CPU_HARNESS_STOP >> 16));
   pro(mips_sw(R0, 0, K1));
   pro(mips_nop());
}

static void generate(uint64_t seed)
{
   unsigned i, target;
   rng_state = seed * UINT64_C(0x2545F4914F6CDD1D) + 1;
   memset(&current, 0, sizeof(current));
   current.stub_offset = STUB_OFFSET;
   current.variant_phys = VARIANT_PHYS;
   fixup_count = 0;
   pointer_mask = 0;

   /* Where the body starts: usually early in the first page, sometimes close
    * enough to its end that the body crosses into the next. */
   current.body_phys = CODE_PHYS + (chance(35) ? 0x1000 - 4 * (1 + rnd(120)) : 4 * rnd(64));
   switch (rnd(10))
   {
      case 0: case 1: current.body_vaddr = UINT32_C(0xA0000000) + current.body_phys; break;
      case 2: case 3: current.body_vaddr = MAPPED_CODE + (current.body_phys - CODE_PHYS); break;
      default: current.body_vaddr = UINT32_C(0x80000000) + current.body_phys; break;
   }

   target = 24 + rnd(MAX_BODY - 40);
   for (i = 3 + rnd(4); i; --i)
      gen_pointer();
   while (current.body_count < target)
      gen_item();
   put(mips_lui(K1, CPU_HARNESS_STOP >> 16));
   put(mips_sw(R0, 0, K1));
   put(mips_nop());
   apply_fixups();

   /* The two subroutines: a few register operations that leave the link
    * register alone, then the return. */
   for (target = 0; target < 2; ++target)
   {
      for (i = 0; i < STUB_WORDS - 2; ++i)
      {
         unsigned rd = any_reg(), rs, rt, sa, fn;
         if (rd == STUB_LINK) rd = V0;
         if (chance(25))
         {
            current.stub[target][i] = 0;
            continue;
         }
         rs = any_reg();
         rt = any_reg();
         sa = rnd(32);
         fn = chance(30) ? rnd(8) & ~1u : 0x21 + 2 * rnd(4);
         current.stub[target][i] = mips_r(rs, rt, rd, sa, fn);
      }
      current.stub[target][STUB_WORDS - 2] = mips_jr(STUB_LINK);
      current.stub[target][STUB_WORDS - 1] = mips_nop();
   }

   /* The variant pages: the code pages as loaded, with about one in eight
    * arithmetic instructions replaced. Words that build addresses (LUI,
    * ORI) and control transfers are kept, so the variant runs like the
    * body but leaves different registers behind. */
   for (i = 0; i < VARIANT_SIZE / 4; ++i)
   {
      const uint32_t at = CODE_PHYS + 4 * i;
      uint32_t word = 0x0000000D;
      if (at >= current.body_phys && at < current.body_phys + 4 * current.body_count)
      {
         word = current.body[(at - current.body_phys) / 4];
         if (((word >> 26 == 0 && (word & 0x3F) >= 0x20 && (word & 0x3F) <= 0x2F)
               || (word >> 26 >= 8 && word >> 26 <= 12)) && chance(12))
         {
            const unsigned rs = any_reg();
            const unsigned rt = any_reg();
            const unsigned rd = any_reg();
            word = mips_r(rs, rt, rd, 0, 0x20 + rnd(16));
         }
      }
      current.variant[i] = word;
   }

   for (i = 0; i < DATA_SIZE / 4; ++i)
      current.data[i] = (uint32_t)rnd64();
   /* Some of the data is addresses, so loaded values make useful bases. */
   for (i = 0; i < 96; ++i)
   {
      const unsigned index = rnd(DATA_SIZE / 4);
      current.data[index] = random_address();
   }
   for (i = 1; i < 32; ++i)
      current.gpr[i] = random_value();
   for (i = 0; i < 32; ++i)
   {
      uint64_t high;
      if (chance(50))
      {
         current.fpr[i] = random_double_bits();
         continue;
      }
      high = chance(70) ? 0 : (uint32_t)rnd64();
      current.fpr[i] = (high << 32) | random_float_bits();
   }
   current.hi = random_value();
   current.lo = random_value();
   current.cop2 = rnd64();
   current.cp0_latch_value = rnd64();
   current.llbit_value = rnd(2);
   /* Rounding mode, flags, enables, FS and the condition bit. A cause with
    * its enable set would be a state no CTC1 can leave behind. */
   current.fcr31 = (uint32_t)rnd64() & UINT32_C(0x01800FFF);
   if (chance(60)) current.fcr31 &= ~UINT32_C(0x00000F80);
   current.watchdog = chance(15) ? 60 + rnd(400) : 400 + rnd(24000);
   current.exception_limit = chance(25) ? 4 + rnd(20) : 40 + rnd(160);
   current.frame_limit = 3;
   if (chance(30))
   {
      /* A VI every 16 to 512 Count ticks: (V_SYNC + 1) lines of vi_rate. */
      current.vi_sync = 1 + rnd(7);
      current.vi_period = (current.vi_sync + 1) * (8 + rnd(57));
      current.vi_first = 20 + rnd(400);
      current.frame_limit = 3 + 1500000 / current.vi_period;
   }
   build_prologue();
}

static uint32_t start_count;
static mclock_t start_time;
static int default_vi_rate, default_vi_rate_saved;

/* Runs between power-on and the first instruction. */
static void prepare(void)
{
   uint32_t *rdram = g_dev.ri.rdram.dram;
   uint32_t handler[64];
   unsigned i, count = build_handler(handler);

   for (i = 0; i < CODE_SIZE / 4; ++i)
      rdram[CODE_PHYS / 4 + i] = 0x0000000D;              /* BREAK around the body */
   memcpy(&rdram[current.body_phys / 4], current.body, 4 * current.body_count);
   memcpy(&rdram[current.variant_phys / 4], current.variant, sizeof(current.variant));
   memcpy(&rdram[(CODE_PHYS + current.stub_offset) / 4], current.stub[0], sizeof(current.stub[0]));
   memcpy(&rdram[(current.variant_phys + current.stub_offset) / 4], current.stub[1], sizeof(current.stub[1]));
   if (current.sp_store)
   {
      g_dev.sp.mem[0x100 / 4] = mips_sw(T0, 0, T1);
      g_dev.sp.mem[0x104 / 4] = mips_jr(STUB_LINK);
      g_dev.sp.mem[0x108 / 4] = mips_nop();
   }
   /* Put a different inline instruction at the competing translation.
    * A BREAK there would call the interpreter, which refetches the right
    * word and can hide a JIT lookup of the wrong page. */
   if (current.rom_size)
   {
      uint8_t *image = cpu_harness_cartridge(current.rom_size);
      memcpy(image + current.rom_size - 4 * current.rom_words, current.stub[0], 4 * current.rom_words);
      g_dev.r4300.special_rom = GOLDEN_EYE;
      ROM_HEADER.destination_code = (char)current.country;
   }
   else if (current.cart_pc)
   {
      rdram[(CODE_PHYS + (current.cart_pc & 0xfff)) / 4] = current.stub[1][0];
      cpu_harness_goldeneye(current.country, current.cart_pc, current.stub[0], STUB_WORDS);
   }
   else if (!current.body_count)
      rdram[(CODE_PHYS + (current.stub_offset ^ 0x1000)) / 4] = current.stub[1][0];
   memcpy(&rdram[DATA_PHYS / 4], current.data, sizeof(current.data));
   rdram[0x000 / 4] = mips_j(0x80000180); rdram[0x004 / 4] = 0;
   rdram[0x080 / 4] = mips_j(0x80000180); rdram[0x084 / 4] = 0;
   memcpy(&rdram[0x180 / 4], handler, 4 * count);

   for (i = 1; i < 32; ++i)
      reg[i] = (int64_t)current.gpr[i];
   hi = (int64_t)current.hi;
   lo = (int64_t)current.lo;
   memcpy(reg_cop1_fgr_64, current.fpr, sizeof(current.fpr));
   FCR31 = current.fcr31;
   cop2_latch = current.cop2;
   cp0_latch = current.cp0_latch_value;
   llbit = current.llbit_value;
   add_interrupt_event(HW2_INT, current.watchdog);

   /* The VI period is (V_SYNC + 1) * g_vi_refresh_rate while the ROM does
    * not ask for video-clock timing (vi_count_per_scanline). */
   if (!default_vi_rate_saved)
   {
      default_vi_rate = g_vi_refresh_rate;
      default_vi_rate_saved = 1;
   }
   g_vi_refresh_rate = default_vi_rate;
   if (current.vi_period)
   {
      g_vi_refresh_rate = (int)(current.vi_period / (current.vi_sync + 1));
      g_dev.vi.regs[VI_V_SYNC_REG] = current.vi_sync;
      g_dev.vi.delay = current.vi_period;
      g_dev.vi.next_vi = g_cp0_regs[CP0_COUNT_REG] + current.vi_first;
      remove_event(VI_INT);
      add_interrupt_event_count(VI_INT, g_dev.vi.next_vi);
   }
   start_count = g_cp0_regs[CP0_COUNT_REG];
   start_time = master_clock_now();
}

/* A second line of defence against a case that never stops (its handler
 * overwritten, say): end it at the third frame, or after as many Count
 * ticks in a case with a fast VI. In such a case a handler that never clears
 * its interrupt gets its frames only once they are a whole field late, so the
 * time is limited too: the frame limit alone would let it run for minutes. */
#define CASE_TIME_LIMIT mclock_from_count(5000000)
static unsigned frames, reference_frames;
static int trace_cases;
static void frame_watchdog(void)
{
   /* The cost model can charge one uncached read more than such a short field.
    * The next VI event is then queued overdue, behind the marker of the Count
    * wrap, and would stay there until Count has wrapped: a case that needs
    * this defence ran 300 million instructions. Queue it ahead instead. */
   if (current.vi_period && (int32_t)(g_cp0_regs[CP0_COUNT_REG] - g_dev.vi.next_vi) > 0)
   {
      g_dev.vi.next_vi = g_cp0_regs[CP0_COUNT_REG] + current.vi_period;
      remove_event(VI_INT);
      add_interrupt_event_count(VI_INT, g_dev.vi.next_vi);
   }
   if (++frames >= current.frame_limit || (current.vi_period && master_clock_now() - start_time >= CASE_TIME_LIMIT))
      cpu_harness_stop();
}

/* ---- machine snapshot ---------------------------------------------------------- */
struct snapshot
{
   int result;
   uint64_t gpr[32], hi, lo, fpr[32], cop2, latch;
   uint32_t pc, count_now, cp0[32], cp0_hi[32], fcr0, fcr31, llbit;
   uint32_t last_addr, count_rest, skip_jump, delay_slot, next_interrupt;
   tlb tlb_entries[32];
   uint64_t tlb_lut;
   uint32_t mi[4], sp[10], sp2[2], dpc[8], vi[14], ai[6], pi[13], ri[8], si[4];
   char queue[1024];
   uint32_t sp_mem[0x2000 / 4];
   /* With --cpu-time: the cost model's state and what it charged this run. */
   unsigned char cpu_time[CPU_TIME_SAVESTATE_PAYLOAD];
   uint64_t charged_instructions, charged_nullified, charged_pclock, idle_pclock;
   uint64_t bus_digest, bus_calls, bus_backwards;   /* with --cpu-bus */
};

static uint32_t *reference_rdram;

static uint64_t hash_words(const uint32_t *words, size_t count)
{
   uint64_t h = UINT64_C(0xCBF29CE484222325);
   size_t i;
   for (i = 0; i < count; ++i)
      h = (h ^ words[i]) * UINT64_C(0x100000001B3);
   return h;
}

/* `with_pc`: the engine leaves a readable program counter behind. The cached
 * interpreter frees its blocks, and the counter with them, when it stops. */
static void capture(struct snapshot *s, int result, int with_pc)
{
   unsigned i;
   memset(s, 0, sizeof(*s));
   s->result = result;
   if (result == CPU_HARNESS_FAULT)
      return;
   for (i = 0; i < 32; ++i)
   {
      s->gpr[i] = (uint64_t)reg[i];
      s->fpr[i] = (uint64_t)reg_cop1_fgr_64[i];
      s->cp0[i] = g_cp0_regs[i];
      s->cp0_hi[i] = g_cp0_regs_hi[i];
      /* Field by field: the struct has padding. */
      s->tlb_entries[i].mask = tlb_e[i].mask;       s->tlb_entries[i].vpn2 = tlb_e[i].vpn2;
      s->tlb_entries[i].g = tlb_e[i].g;             s->tlb_entries[i].asid = tlb_e[i].asid;
      s->tlb_entries[i].pfn_even = tlb_e[i].pfn_even; s->tlb_entries[i].c_even = tlb_e[i].c_even;
      s->tlb_entries[i].d_even = tlb_e[i].d_even;   s->tlb_entries[i].v_even = tlb_e[i].v_even;
      s->tlb_entries[i].pfn_odd = tlb_e[i].pfn_odd; s->tlb_entries[i].c_odd = tlb_e[i].c_odd;
      s->tlb_entries[i].d_odd = tlb_e[i].d_odd;     s->tlb_entries[i].v_odd = tlb_e[i].v_odd;
      s->tlb_entries[i].r = tlb_e[i].r;
      s->tlb_entries[i].start_even = tlb_e[i].start_even; s->tlb_entries[i].end_even = tlb_e[i].end_even;
      s->tlb_entries[i].phys_even = tlb_e[i].phys_even;
      s->tlb_entries[i].start_odd = tlb_e[i].start_odd;   s->tlb_entries[i].end_odd = tlb_e[i].end_odd;
      s->tlb_entries[i].phys_odd = tlb_e[i].phys_odd;
   }
   s->hi = (uint64_t)hi;
   s->lo = (uint64_t)lo;
   s->cop2 = cop2_latch;
   s->latch = cp0_latch;
   if (with_pc)
   {
      s->pc = *r4300_pc();
      /* Count as a read at this point would return it. */
      s->count_now = g_cp0_regs[CP0_COUNT_REG]
         + ((((s->pc - last_addr) >> 2) * count_per_op + count_rest) >> count_shift);
   }
   s->last_addr = last_addr;
   s->count_rest = count_rest;
   s->fcr0 = FCR0;
   s->fcr31 = FCR31;
   s->llbit = llbit;
   s->skip_jump = skip_jump;
   s->delay_slot = g_dev.r4300.delay_slot;
   s->next_interrupt = next_interrupt;
   s->tlb_lut = hash_words(tlb_LUT_r, 0x100000) ^ (hash_words(tlb_LUT_w, 0x100000) * 3);
   memcpy(s->mi, g_dev.r4300.mi.regs, sizeof(s->mi));
   memcpy(s->sp, g_dev.sp.regs, sizeof(s->sp));
   memcpy(s->sp2, g_dev.sp.regs2, sizeof(s->sp2));
   memcpy(s->dpc, g_dev.dp.dpc_regs, sizeof(s->dpc));
   memcpy(s->vi, g_dev.vi.regs, sizeof(s->vi));
   memcpy(s->ai, g_dev.ai.regs, sizeof(s->ai));
   memcpy(s->pi, g_dev.pi.regs, sizeof(s->pi));
   memcpy(s->ri, g_dev.ri.regs, sizeof(s->ri));
   memcpy(s->si, g_dev.si.regs, sizeof(s->si));
   save_eventqueue_infos(s->queue);
   memcpy(s->sp_mem, g_dev.sp.mem, sizeof(s->sp_mem));
   if (cpu_time_driving)
   {
      cpu_time_savestate_write(s->cpu_time);
      s->charged_instructions = cpu_time_totals.instructions;
      s->charged_nullified = cpu_time_totals.nullified;
      s->charged_pclock = cpu_time_totals.pclock;
      s->idle_pclock = cpu_time_totals.idle_pclock;
      s->bus_digest = bus_log.digest;
      s->bus_calls = bus_log.calls;
      s->bus_backwards = bus_log.backwards;
   }
}

/* Every engine must agree with the interpreter on the architectural state.
 * An engine that shares the interpreter's bookkeeping (the block JIT) must
 * also agree on the program counter, on Count as stored and on the lazy
 * Count base; the older engines keep those differently, and what a program
 * can see of them reaches the comparison through the exception log. */
static int strict_bookkeeping;

#define DIFF64(field, name) do { if (a->field != b->field) { \
   printf("  %s: reference %016" PRIx64 ", engine %016" PRIx64 "\n", name, (uint64_t)a->field, (uint64_t)b->field); bad = 1; } } while (0)
#define DIFFMEM(field, name) do { if (memcmp(a->field, b->field, sizeof(a->field))) { \
   size_t k; for (k = 0; k < sizeof(a->field) / 4; ++k) \
      if (((const uint32_t *)a->field)[k] != ((const uint32_t *)b->field)[k]) { \
         printf("  %s[%zu]: reference %08x, engine %08x\n", name, k, \
               ((const uint32_t *)a->field)[k], ((const uint32_t *)b->field)[k]); break; } \
   bad = 1; } } while (0)

static int compare(const struct snapshot *a, const struct snapshot *b, int verbose)
{
   int bad = 0;
   unsigned i;
   char name[32];
   if (a->result != b->result)
   {
      if (verbose) printf("  result: reference %d, engine %d\n", a->result, b->result);
      return 1;
   }
   if (!verbose)
   {
      struct snapshot x = *a, y = *b;
      if (!strict_bookkeeping)
      {
         x.last_addr = y.last_addr = 0; x.count_rest = y.count_rest = 0; x.skip_jump = y.skip_jump = 0;
         x.pc = y.pc = 0; x.count_now = y.count_now = 0;
         x.cp0[CP0_COUNT_REG] = y.cp0[CP0_COUNT_REG] = 0;
      }
      return memcmp(&x, &y, sizeof(x)) != 0
          || memcmp(reference_rdram, g_dev.ri.rdram.dram, CPU_HARNESS_RDRAM_SIZE) != 0;
   }
   for (i = 0; i < 32; ++i)
   {
      snprintf(name, sizeof(name), "r%u", i); DIFF64(gpr[i], name);
      snprintf(name, sizeof(name), "f%u", i); DIFF64(fpr[i], name);
      if (i != CP0_COUNT_REG || strict_bookkeeping)
      {
         snprintf(name, sizeof(name), "cp0[%u]", i); DIFF64(cp0[i], name);
      }
      snprintf(name, sizeof(name), "cp0_hi[%u]", i); DIFF64(cp0_hi[i], name);
      if (memcmp(&a->tlb_entries[i], &b->tlb_entries[i], sizeof(tlb)))
      {
         printf("  tlb[%u] differs (vpn2 %x/%x asid %x/%x)\n", i, a->tlb_entries[i].vpn2,
               b->tlb_entries[i].vpn2, a->tlb_entries[i].asid, b->tlb_entries[i].asid);
         bad = 1;
      }
   }
   DIFF64(hi, "hi"); DIFF64(lo, "lo"); DIFF64(cop2, "cop2 latch"); DIFF64(latch, "cp0 latch");
   if (strict_bookkeeping) { DIFF64(pc, "pc"); DIFF64(count_now, "count"); }
   DIFF64(fcr0, "fcr0"); DIFF64(fcr31, "fcr31");
   DIFF64(llbit, "llbit"); DIFF64(delay_slot, "delay_slot"); DIFF64(next_interrupt, "next_interrupt");
   if (strict_bookkeeping) { DIFF64(last_addr, "last_addr"); DIFF64(count_rest, "count_rest"); DIFF64(skip_jump, "skip_jump"); }
   DIFF64(tlb_lut, "tlb lookup tables");
   DIFFMEM(mi, "mi"); DIFFMEM(sp, "sp"); DIFFMEM(sp2, "sp2"); DIFFMEM(dpc, "dpc"); DIFFMEM(vi, "vi");
   DIFFMEM(ai, "ai"); DIFFMEM(pi, "pi"); DIFFMEM(ri, "ri"); DIFFMEM(si, "si");
   DIFFMEM(queue, "event queue"); DIFFMEM(sp_mem, "sp memory");
   /* The index is a word of the PRCT payload (docs/SAVESTATE_FORMAT.md). */
   DIFFMEM(cpu_time, "cost model state");
   DIFF64(charged_instructions, "instructions charged"); DIFF64(charged_nullified, "nullified slots charged");
   DIFF64(charged_pclock, "PClock charged"); DIFF64(idle_pclock, "PClock skipped idle");
   DIFF64(bus_calls, "bus accesses"); DIFF64(bus_digest, "what the bus accesses were and when");
   if (a->bus_backwards)
   {
      printf("  %" PRIu64 " bus accesses start before the one they follow\n", a->bus_backwards);
      bad = 1;
   }
   {
      const uint32_t *x = reference_rdram, *y = g_dev.ri.rdram.dram;
      unsigned shown = 0;
      for (i = 0; i < CPU_HARNESS_RDRAM_SIZE / 4 && shown < 6; ++i)
         if (x[i] != y[i])
         {
            printf("  rdram[%06x]: reference %08x, engine %08x\n", i * 4, x[i], y[i]);
            bad = 1;
            ++shown;
         }
   }
   return bad;
}

/* ---- running ------------------------------------------------------------------ */
static enum cpu_engine engine = ENGINE_BLOCK_JIT;
static int run_one(enum cpu_engine which, struct snapshot *s)
{
   int result;
   frames = 0;
   if (cpu_time_setting)
   {
      /* Again for every run: it clears the model's totals. */
      char error[160];
      cpu_time_configure(cpu_time_setting, error, sizeof(error));
      memset(&bus_log, 0, sizeof(bus_log));
      cpu_time_bus_wait = cpu_bus ? bus_wait_logged : NULL;
   }
   result = cpu_harness_run(which, current.prologue, current.prologue_count, PROLOGUE_PHYS);
   capture(s, result, which == ENGINE_PURE || which == ENGINE_BLOCK_JIT);
   return result;
}

static int engine_result;   /* of run_case's second run */

/* 0 equal, 1 different, -1 the reference could not run the case. */
static int run_case(int verbose, struct snapshot *reference)
{
   static struct snapshot other;
   if (run_one(ENGINE_PURE, reference) == CPU_HARNESS_FAULT)
      return -1;
   memcpy(reference_rdram, g_dev.ri.rdram.dram, CPU_HARNESS_RDRAM_SIZE);
   reference_frames = frames;
   engine_result = run_one(engine, &other);
   return compare(reference, &other, verbose);
}


static uint64_t bus_accesses;
static void tally(const struct snapshot *s)
{
   const uint32_t *log = &reference_rdram[LOG_PHYS / 4];
   const unsigned records = log[0] > current.exception_limit ? current.exception_limit : log[0];
   unsigned i, watchdog = 0;
   for (i = 1; i <= records; ++i)
   {
      const uint32_t cause = log[i * 4 + 1];
      if ((cause & 0x7C) == 0) { interrupt_count++; watchdog |= (cause & 0x1000) != 0; }
      else exception_counts[(cause >> 2) & 31]++;
   }
   if (cpu_time_setting)
   {
      instructions_run += s->charged_instructions;
      bus_accesses += s->bus_calls;
   }
   /* An estimate: a program that writes Count moves it. */
   else if (s->count_now - start_count < UINT32_C(0x400000))
      instructions_run += ((s->count_now - start_count) << count_shift) / count_per_op;
   if (watchdog) end_watchdog++;
   else if (log[0] >= current.exception_limit) end_limit++;
   else if (s->pc == current.body_vaddr + 4 * ((current.body_count ? current.body_count : current.prologue_count) - 1)) end_stop++;
   else end_other++;
   if (trace_cases)
   {
      printf("  case: pc %08x, count +%u, %u exceptions, %u frames, watchdog at +%u%s\n", s->pc,
            s->count_now - start_count, log[0], reference_frames, current.watchdog, watchdog ? " (fired)" : "");
      for (i = 1; i <= records; ++i)
         printf("    epc %08x cause %08x badvaddr %08x count +%u\n", log[i * 4], log[i * 4 + 1],
               log[i * 4 + 2], log[i * 4 + 3] - start_count);
   }
}

static void dump_case(void)
{
   unsigned i;
   if (!current.body_count)
   {
      printf("  mapped prologue, stub offset %x, cartridge pc %08x:\n", current.stub_offset, current.cart_pc);
      for (i = 0; i < current.prologue_count; ++i)
         printf("    %3u %08x: %08x\n", i, current.body_vaddr + 4 * i, current.prologue[i]);
      return;
   }
   printf("  body at %08x (physical %06x), %u words, watchdog %u, exception limit %u:\n", current.body_vaddr,
         current.body_phys, current.body_count, current.watchdog, current.exception_limit);
   for (i = 0; i < current.body_count; ++i)
      printf("    %3u %08x: %08x\n", i, current.body_vaddr + 4 * i, current.body[i]);
}

/* Replaces instructions by NOPs while the case still fails. */
static void shrink(void)
{
   static struct snapshot reference;
   unsigned i, removed = 0;
   int progress = 1;
   while (progress)
   {
      progress = 0;
      for (i = 0; i + 3 < current.body_count; ++i)
      {
         const uint32_t saved = current.body[i];
         if (!saved)
            continue;
         current.body[i] = 0;
         if (run_case(0, &reference) == 1) { ++removed; progress = 1; }
         else current.body[i] = saved;
      }
   }
   printf("  shrunk: %u instructions removed\n", removed);
}

int main(int argc, char **argv)
{
   static struct snapshot reference;
   uint64_t seed = 1, count = 0, i, skipped = 0, failed = 0;
   int mapped = 0, do_shrink = 0, do_dump = 0, keep_going = 0, a;

   for (a = 1; a < argc; ++a)
   {
      if (!strcmp(argv[a], "--seed") && a + 1 < argc) seed = strtoull(argv[++a], NULL, 0);
      else if (!strcmp(argv[a], "--count") && a + 1 < argc) count = strtoull(argv[++a], NULL, 0);
      else if (!strcmp(argv[a], "--mapped")) mapped = 1;
      else if (!strcmp(argv[a], "--wide")) wide_addresses = 1;
      else if (!strcmp(argv[a], "--rare")) rare_items = 1;
      else if (!strcmp(argv[a], "--extended-tlb")) extended_tlb = 1;
      else if (!strcmp(argv[a], "--shrink")) do_shrink = 1;
      else if (!strcmp(argv[a], "--dump")) do_dump = 1;
      else if (!strcmp(argv[a], "--keep-going")) keep_going = 1;
      else if (!strcmp(argv[a], "--trace")) trace_cases = 1;
      else if (!strcmp(argv[a], "--bjit-threaded")) bjit_config.native = 0;
      else if (!strcmp(argv[a], "--bjit-no-verify")) bjit_config.verify = 0;
      else if (!strcmp(argv[a], "--bjit-warm-up") && a + 1 < argc) bjit_config.warm_up = (unsigned)strtoul(argv[++a], NULL, 0);
      else if (!strcmp(argv[a], "--bjit-inline") && a + 1 < argc) bjit_config.inline_mask = (unsigned)strtoul(argv[++a], NULL, 0);
      else if (!strcmp(argv[a], "--cpu-time") && a + 1 < argc) cpu_time_setting = argv[++a];
      else if (!strcmp(argv[a], "--cpu-bus")) cpu_bus = 1;
      else if (!strcmp(argv[a], "--half-count")) count_per_op = 1, count_shift = 1;
      else if (!strcmp(argv[a], "--engine") && a + 1 < argc)
      {
         unsigned e;
         ++a;
         for (e = 0; e < 5; ++e)
            if (cpu_engine_names[e] && !strcmp(argv[a], cpu_engine_names[e]))
               break;
         if (e == 5)
         {
            fprintf(stderr, "unknown engine %s\n", argv[a]);
            return 2;
         }
         engine = (enum cpu_engine)e;
      }
      else
      {
         fprintf(stderr, "usage: %s [--engine NAME] [--seed N] [--count N] [--mapped] [--cpu-time SETTING [--cpu-bus]] [--half-count] [--shrink] [--dump] [--trace] [--keep-going]\n", argv[0]);
         return 2;
      }
   }
   if (cpu_bus && !cpu_time_setting)
   {
      fprintf(stderr, "--cpu-bus needs --cpu-time\n");
      return 2;
   }
   if (cpu_time_setting)
   {
      char error[160];
      if (!cpu_time_configure(cpu_time_setting, error, sizeof(error)) || !cpu_time_settings.requested)
      {
         fprintf(stderr, "--cpu-time %s: %s\n", cpu_time_setting, error[0] ? error : "the setting leaves the model off");
         return 2;
      }
      /* The other engines do not charge the model; Count would be theirs. */
      if (engine != ENGINE_PURE && engine != ENGINE_BLOCK_JIT)
      {
         fprintf(stderr, "--cpu-time needs --engine pure_interpreter or block_jit\n");
         return 2;
      }
   }

   if (!count)
      count = mapped ? MAPPED_CASES : 1500;
   /* The interpreter against itself checks that a case is deterministic. */
   strict_bookkeeping = engine == ENGINE_PURE || engine == ENGINE_BLOCK_JIT;
   reference_rdram = malloc(CPU_HARNESS_RDRAM_SIZE);
   if (!reference_rdram)
      return 2;
   cpu_harness_set_prepare_hook(prepare);
   cpu_harness_set_frame_hook(frame_watchdog);
   cpu_harness_set_fault_recovery(1);

   for (i = 0; i < count; ++i)
   {
      int outcome;
      const uint64_t outside = bjit_stats.interpreter_steps;
      if (mapped) generate_mapped(seed + i);
      else generate(seed + i);
      outcome = run_case(0, &reference);
      if (outcome < 0)
      {
         if (mapped)
         {
            fprintf(stderr, "mapped reference fault at seed %" PRIu64 "\n", seed + i);
            return 1;
         }
         /* Without a reference there is nothing to compare, and the emulator
          * itself has crashed or hung on a program: a fault either way. */
         ++skipped;
         printf("NO REFERENCE seed %" PRIu64 ": the pure interpreter %s\n", seed + i,
                cpu_harness_hung ? "ran over the time limit (CPU_HARNESS_ALARM)" : "crashed");
         continue;
      }
      /* Only the three boot steps should be outside blocks here, unless code
       * is interpreted first. A silent fallback would pass every state
       * comparison. */
      if (mapped && current.cart_pc && engine == ENGINE_BLOCK_JIT && !bjit_config.warm_up
            && bjit_stats.interpreter_steps - outside > 3)
      {
         fprintf(stderr, "cartridge code fell back at seed %" PRIu64 "\n", seed + i);
         return 1;
      }
      tally(&reference);
      if (!outcome)
         continue;
      ++failed;
      printf("MISMATCH seed %" PRIu64 " (%s against pure_interpreter)\n", seed + i, cpu_engine_names[engine]);
      if (engine_result == CPU_HARNESS_FAULT)
         printf("  the engine did not finish: %s\n",
                cpu_harness_hung ? "over the time limit (CPU_HARNESS_ALARM)" : "host fault");
      if (do_shrink)
         shrink();
      run_case(1, &reference);
      if (do_dump || do_shrink)
         dump_case();
      if (!keep_going)
         break;
   }

   printf("%s: %" PRIu64 " cases from seed %" PRIu64 ", %" PRIu64 " mismatched, %" PRIu64
         " without a reference, about %" PRIu64 " instructions\n",
         cpu_engine_names[engine], i < count ? i + 1 : count, seed, failed, skipped, instructions_run);
   printf("  ended: stop %" PRIu64 ", watchdog %" PRIu64 ", exception limit %" PRIu64 ", other %" PRIu64 "\n",
         end_stop, end_watchdog, end_limit, end_other);
   if (cpu_time_setting)
   {
      char values[1024];
      cpu_time_describe(values, sizeof(values));
      printf("  cost model, parameters %08x: %s\n", (unsigned)cpu_time_parameter_digest(), values);
      if (cpu_bus)
         printf("  bus accesses compared: %" PRIu64 "\n", bus_accesses);
   }
   if (!mapped)
   {
      printf("  generated:");
      for (a = 0; a < ITEM_CLASSES; ++a)
         printf(" %s %" PRIu64, item_names[a], item_counts[a]);
   }
   printf("%s  taken: interrupts %" PRIu64, mapped ? "" : "\n", interrupt_count);
   for (a = 0; a < 32; ++a)
      if (exception_counts[a])
         printf(", exccode %d x%" PRIu64, a, exception_counts[a]);
   printf("\n");
   if (engine == ENGINE_BLOCK_JIT)
   {
      printf("  block JIT: %" PRIu64 " blocks compiled, %" PRIu64 " run, %" PRIu64 " dropped, %" PRIu64
            " instructions outside blocks (%" PRIu64 " in RDRAM), %" PRIu64 " without host code, %" PRIu64 " found stale\n",
            bjit_stats.blocks_compiled, bjit_stats.blocks_run, bjit_stats.blocks_invalidated,
            bjit_stats.interpreter_steps, bjit_stats.interpreter_steps_rdram, bjit_stats.native_failures,
            bjit_stats.verify_failures);
      if (bjit_stats.verify_failures || (bjit_config.native && bjit_stats.native_failures))
         failed = 1;
      /* What the block JIT hands to the interpreter agrees with it by itself,
       * so too much of that would hide any fault of the engine. Outside RDRAM
       * there is often no block to run; in RDRAM the only common reason, a
       * watch address, is not counted. */
      if (count >= 100 && bjit_stats.interpreter_steps_rdram > instructions_run / RDRAM_STEPS_ONE_IN)
      {
         printf("FAIL: more than one in %u instructions ran in the interpreter although they are in RDRAM\n",
               RDRAM_STEPS_ONE_IN);
         failed = 1;
      }
   }
   return failed || skipped ? 1 : 0;
}
