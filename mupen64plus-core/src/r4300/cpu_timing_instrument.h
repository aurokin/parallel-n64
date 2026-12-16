/* Diagnostic VR4300 timing instrument (docs/CPU_TIMING_INSTRUMENT.md).
 *
 * Compiled only with CPU_TIMING_INSTRUMENT defined. It records what the cost
 * model (cpu_time_model.h) charges: PClock by cause, events, instruction
 * classes and a histogram, in windows of vertical interrupts.
 *
 * The model is the same code whether or not it drives COP0 Count. With the
 * CPU time switch off, the instrument makes the pure interpreter report its
 * instructions to the model, which then only watches: it reads emulator
 * state and never writes any of it, so emulated Count and every other
 * guest-visible value are the same with the flag on and off
 * (emu.unit.cpu_timing_count_parity). With the switch on it records the
 * charges that drive Count, on either engine that makes them. No shipping
 * build defines the flag; without it every macro below expands to nothing. */
#ifndef M64P_R4300_CPU_TIMING_INSTRUMENT_H
#define M64P_R4300_CPU_TIMING_INSTRUMENT_H

#include <stdint.h>

/* Where a modelled PClock is booked. Every cycle lands in exactly one. The
 * model names one for every charge it makes, in every build. */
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

#ifdef CPU_TIMING_INSTRUMENT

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

/* What the model tells the instrument, in the order it happens for one
 * instruction: a nullified slot before it (then a step), its fetch, its
 * execution, its class, a step. Charges and events arrive in between. */
void cpu_timing_observe_charge(enum cpu_timing_bucket bucket, uint64_t pclock);
void cpu_timing_observe_event(enum cpu_timing_event event);
void cpu_timing_observe_nullified(void);
void cpu_timing_observe_fetch(void);
void cpu_timing_observe_execute(void);
void cpu_timing_observe_class(enum cpu_timing_class cls);
void cpu_timing_observe_step(void);
void cpu_timing_observe_exception(enum cpu_timing_event event);
void cpu_timing_observe_idle_skip(uint32_t count);

/* A vertical interrupt: windows are counted in them. */
void cpu_timing_vi(void);

/* Forgets the open window. The model itself forgets its cache tags and
 * pipeline state at power-on, so a run starts with every cache line invalid
 * (a reset on the console leaves them as they were). */
void cpu_timing_reset(void);

/* The window in progress, with count_delta brought up to date. */
void cpu_timing_snapshot(struct cpu_timing_window *out);

/* Sum of a window's buckets: its estimated PClock. */
uint64_t cpu_timing_window_pclock(const struct cpu_timing_window *w);

#define CPU_TIMING_OBSERVE_CHARGE(bucket, pclock) cpu_timing_observe_charge((bucket), (pclock))
#define CPU_TIMING_OBSERVE_EVENT(event) cpu_timing_observe_event(event)
#define CPU_TIMING_OBSERVE_NULLIFIED() cpu_timing_observe_nullified()
#define CPU_TIMING_OBSERVE_FETCH() cpu_timing_observe_fetch()
#define CPU_TIMING_OBSERVE_EXECUTE() cpu_timing_observe_execute()
#define CPU_TIMING_OBSERVE_CLASS(cls) cpu_timing_observe_class(cls)
#define CPU_TIMING_OBSERVE_STEP() cpu_timing_observe_step()
#define CPU_TIMING_OBSERVE_EXCEPTION(event) cpu_timing_observe_exception(event)
#define CPU_TIMING_OBSERVE_IDLE_SKIP(count) cpu_timing_observe_idle_skip(count)
#define CPU_TIMING_VI() cpu_timing_vi()

#else

#define CPU_TIMING_OBSERVE_CHARGE(bucket, pclock)
#define CPU_TIMING_OBSERVE_EVENT(event)
#define CPU_TIMING_OBSERVE_NULLIFIED()
#define CPU_TIMING_OBSERVE_FETCH()
#define CPU_TIMING_OBSERVE_EXECUTE()
#define CPU_TIMING_OBSERVE_CLASS(cls)
#define CPU_TIMING_OBSERVE_STEP()
#define CPU_TIMING_OBSERVE_EXCEPTION(event)
#define CPU_TIMING_OBSERVE_IDLE_SKIP(count)
#define CPU_TIMING_VI()

#endif /* CPU_TIMING_INSTRUMENT */

#endif /* M64P_R4300_CPU_TIMING_INSTRUMENT_H */
