/* The VR4300 cost model's insides (cpu_time_model.h), for cpu_time_model.c
 * and the block JIT, which compiles into its blocks what the model would do
 * for an instruction. The rules and their numbers live in cpu_time_model.c
 * alone: a block gets an instruction's fixed part from cpu_time_decode(). */
#ifndef M64P_R4300_CPU_TIME_PRIVATE_H
#define M64P_R4300_CPU_TIME_PRIVATE_H

#include <stdint.h>

#include "cpu_time_model.h"
#include "cpu_timing_instrument.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CPU_TIME_ICACHE_LINES 512   /* 16 KiB, 32-byte lines, direct mapped */
#define CPU_TIME_DCACHE_LINES 512   /* 8 KiB, 16-byte lines, direct mapped */
#define CPU_TIME_WRITE_BUFFER 4
#define CPU_TIME_NO_REGISTER (-1)

/* What an instruction does to the pipeline, from its word alone. What also
 * depends on the machine is named by a flag. */
enum
{
   CPU_TIME_OP_LOAD = 1,
   CPU_TIME_OP_STORE = 2,
   CPU_TIME_OP_DWORD = 4,
   CPU_TIME_OP_CACHE = 8,
   CPU_TIME_OP_LIKELY = 16,        /* a likely branch */
   CPU_TIME_OP_CONDITIONAL = 32,   /* SC, SCD: a store only with llbit set */
   CPU_TIME_OP_FPU = 64            /* COP1 arithmetic: with Status.CU1 set it takes cpu_time_fpu_latency() */
};

struct cpu_time_op
{
   /* The fields the load interlock compares, used as sources or not, and
    * the FPU sources; CPU_TIME_NO_REGISTER where there is none. */
   int8_t rs_field, rt_field, fpu_use_a, fpu_use_b;
   /* What it leaves for the next instruction. gpr_load 0: nothing. */
   int8_t gpr_load, fpr_load, fpu_result;
   uint8_t flags;                  /* CPU_TIME_OP_* */
   uint8_t cls;                    /* enum cpu_timing_class; CPU_TIME_OP_FPU: see cpu_time_fpu_latency() */
   uint8_t latency_bucket;         /* enum cpu_timing_bucket */
   uint32_t latency;               /* cycles beyond the base, FPU arithmetic excluded */
};

void cpu_time_decode(uint32_t op, struct cpu_time_op *out);

/* Extra cycles of a COP1 arithmetic instruction with the operands the
 * registers hold now, and its class. */
unsigned cpu_time_fpu_latency(uint32_t op, enum cpu_timing_class *cls);

/* What the previous instruction left in the pipeline: eight bytes, so that
 * host code can write or test it whole. */
struct cpu_time_pipe
{
   int8_t gpr_load;                /* 0: none */
   int8_t fpr_load, fpu_result;    /* CPU_TIME_NO_REGISTER: none */
   uint8_t flags;                  /* CPU_TIME_PIPE_*, never both */
   uint32_t pc;
};
#define CPU_TIME_PIPE_CACHED_STORE 1
#define CPU_TIME_PIPE_LIKELY 2

/* The I-cache line the last fetch came from. Fetches inside it need no
 * lookup: only a fetch from another line, or a CACHE instruction that
 * changes an I-cache tag (which clears `valid`), can replace it. */
struct cpu_time_fetch
{
   uint32_t line;                  /* virtual address >> 5 */
   uint16_t valid, cached;
};

/* A page whose cacheability was looked up in the TLB entries: valid while
 * the lookup table word and the TLB's mappings are the ones it was made
 * from, so it never holds anything the entries would not give again. */
struct cpu_time_mapped_page
{
   uint32_t vpn, lut, generation;
   int cached;
};

struct cpu_time_state
{
   /* Model time in PClock; the part of it Count has received (the rest is
    * under two cycles after a fold). `now` only moves forward: power-on and
    * a loaded state keep it and place everything else relative to it. */
   uint64_t now, folded;
   struct cpu_time_pipe pipe;
   struct cpu_time_fetch fetch;
   uint32_t fetch_cost;            /* of each instruction of an uncached line */
   uint32_t itlb[2];
   unsigned itlb_oldest;
   struct cpu_time_mapped_page fetch_page, data_page;
   /* When each buffered write leaves the bus, oldest first. */
   uint64_t write_done[CPU_TIME_WRITE_BUFFER];
   unsigned write_pending;

   /* Tags are (physical page number << 1) | valid. Both caches are indexed
    * by virtual address bits and tagged by the physical page. */
   uint32_t itag[CPU_TIME_ICACHE_LINES];
   uint32_t dtag[CPU_TIME_DCACHE_LINES];
   uint8_t ddirty[CPU_TIME_DCACHE_LINES];
};
extern struct cpu_time_state cpu_time_state;

#ifdef __cplusplus
}
#endif

#endif /* M64P_R4300_CPU_TIME_PRIVATE_H */
