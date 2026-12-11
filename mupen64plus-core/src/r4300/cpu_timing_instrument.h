/* Diagnostic VR4300 timing instrument (docs/CPU_TIMING_INSTRUMENT.md).
 *
 * Compiled only with CPU_TIMING_INSTRUMENT defined, and active only on the
 * pure interpreter. It watches the instruction stream and estimates how many
 * PClock cycles the same stream would take on the console: I- and D-cache
 * tags, uncached accesses, the write buffer and the pipeline's interlocks and
 * multi-cycle instructions.
 *
 * It is observational. It reads emulator state and never writes any of it,
 * so emulated Count and every other guest-visible value are the same with
 * the flag on and off (emu.unit.cpu_timing_count_parity). No shipping build
 * defines the flag; without it every hook below expands to nothing. */
#ifndef M64P_R4300_CPU_TIMING_INSTRUMENT_H
#define M64P_R4300_CPU_TIMING_INSTRUMENT_H

#ifdef CPU_TIMING_INSTRUMENT

#include <stdint.h>

/* Where an estimated PClock is booked. Every cycle lands in exactly one. */
enum cpu_timing_bucket
{
   CT_B_BASE,            /* one per executed instruction */
   CT_B_NULLIFIED,       /* delay slot of a likely branch not taken */
   CT_B_ICACHE_FILL,
   CT_B_ITLB,            /* micro-TLB refill from the joint TLB */
   CT_B_UNCACHED_FETCH,
   CT_B_DCACHE_FILL,
   CT_B_UNCACHED_READ,
   CT_B_WRITE_BUFFER,    /* waiting for the write buffer to drain */
   CT_B_LOAD_INTERLOCK,
   CT_B_STORE_BUSY,      /* D-cache access right after a cached store */
   CT_B_MULT_DIV,
   CT_B_FPU,
   CT_B_FPU_INTERLOCK,
   CT_B_COP0,
   CT_B_CACHE_OP,
   CT_B_EXCEPTION,
   CT_B_COUNT
};

/* Things that happened, counted so that the analysis script can re-cost a
 * run under other constants without the emulator. */
enum cpu_timing_event
{
   CT_E_CACHED_FETCH_LINES,   /* I-cache line changes on cached fetches */
   CT_E_ICACHE_MISS,
   CT_E_ITLB_MISS,
   CT_E_UNCACHED_FETCH,
   CT_E_DCACHE_LOAD,
   CT_E_DCACHE_LOAD_MISS,
   CT_E_DCACHE_STORE,
   CT_E_DCACHE_STORE_MISS,
   CT_E_DCACHE_DIRTY_EVICT,   /* a dirty line went to the write buffer */
   CT_E_UNCACHED_READ_RDRAM,
   CT_E_UNCACHED_READ_RDRAM64,
   CT_E_UNCACHED_READ_RCP,
   CT_E_UNCACHED_READ_PI,
   CT_E_UNCACHED_READ_SI,
   CT_E_UNCACHED_WRITE,
   CT_E_WRITE_BUFFER_FULL,    /* a store or eviction found four entries */
   CT_E_WRITE_BUFFER_FLUSH,   /* a read waited for a non-empty buffer */
   CT_E_LOAD_INTERLOCK,
   CT_E_STORE_BUSY,
   CT_E_FPU_INTERLOCK,
   CT_E_FPU_TRIVIAL,          /* multi-cycle FPU op ended in its 2nd cycle */
   CT_E_MTC0,
   CT_E_CACHE_OP,
   CT_E_CACHE_OP_WRITEBACK,
   CT_E_EXCEPTION_INTERRUPT,
   CT_E_EXCEPTION_TLB,
   CT_E_EXCEPTION_SYSCALL_BREAK,
   CT_E_EXCEPTION_OTHER,
   CT_E_IDLE_SKIP,            /* idle-loop skips taken by the interpreter */
   CT_E_COUNT
};

/* Instruction classes. A class's cycles are those the instruction spends
 * executing (base, data access, latency, interlocks); fetch-side stalls,
 * nullified slots and exception entry are window-level buckets only. */
enum cpu_timing_class
{
   CT_C_ALU,
   CT_C_BRANCH,
   CT_C_LOAD,
   CT_C_STORE,
   CT_C_MULT,
   CT_C_DIV,
   CT_C_FPU_ADD_MUL,
   CT_C_FPU_DIV_SQRT,
   CT_C_FPU_CONVERT,
   CT_C_FPU_MOVE,       /* MOV/ABS/NEG/C.cond and FPR<->GPR moves */
   CT_C_COP0,
   CT_C_CACHE,
   CT_C_TRAP,           /* SYSCALL, BREAK, traps, reserved */
   CT_C_COUNT
};

/* Instructions per block of the within-window CPI histogram, and its bins:
 * bin i holds blocks with 1 + i/8 <= CPI < 1 + (i+1)/8, the last bin
 * everything from 8.875 up. */
#define CPU_TIMING_BLOCK_INSTRUCTIONS 4096
#define CPU_TIMING_CPI_BINS 64

struct cpu_timing_window
{
   uint64_t index;
   uint64_t vi_first;          /* VI interrupts seen before the window began */
   uint64_t vi_count;          /* VI interrupts inside the window */
   uint32_t count_first;       /* emulated Count when the window began */
   uint64_t count_delta;       /* emulated Count advance inside the window */
   uint64_t idle_count;        /* part of count_delta skipped as idle */
   uint64_t instructions;      /* executed */
   uint64_t nullified;         /* skipped slots; charged by Count like instructions */
   uint64_t bucket[CT_B_COUNT];
   uint64_t event[CT_E_COUNT];
   uint64_t class_instructions[CT_C_COUNT];
   uint64_t class_pclock[CT_C_COUNT];
   uint64_t block_cpi_hist[CPU_TIMING_CPI_BINS];
};

/* Hooks. Each returns at once unless the pure interpreter is running. */
void cpu_timing_instruction(uint32_t pc, uint32_t op);
void cpu_timing_exception(void);
void cpu_timing_idle_skip(uint32_t count);
void cpu_timing_vi(void);

/* Forgets cache tags, pipeline state and the open window. Runs start with
 * every cache line invalid; the console's reset leaves them as they were. */
void cpu_timing_reset(void);

/* The window in progress, with count_delta brought up to date. */
void cpu_timing_snapshot(struct cpu_timing_window *out);

/* Sum of a window's buckets: its estimated PClock. */
uint64_t cpu_timing_window_pclock(const struct cpu_timing_window *w);

#define CPU_TIMING_INSTRUCTION(pc, op) cpu_timing_instruction((pc), (op))
#define CPU_TIMING_EXCEPTION() cpu_timing_exception()
#define CPU_TIMING_IDLE_SKIP(count) cpu_timing_idle_skip(count)
#define CPU_TIMING_VI() cpu_timing_vi()

#else

#define CPU_TIMING_INSTRUCTION(pc, op)
#define CPU_TIMING_EXCEPTION()
#define CPU_TIMING_IDLE_SKIP(count)
#define CPU_TIMING_VI()

#endif /* CPU_TIMING_INSTRUMENT */

#endif /* M64P_R4300_CPU_TIMING_INSTRUMENT_H */
