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
#define CPU_TIME_DATA_PAGES 256     /* cpu_time_state.data_pages */
#define CPU_TIME_MAPPED_PAGES 64    /* cpu_time_state.pages */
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

/* Whether that latency depends on the operands. */
int cpu_time_fpu_reads_operands(uint32_t op);

/* ADD.S, SUB.S, MUL.S and DIV.S with operands that do not end the operation
 * early: neither is zero, subnormal, infinite or a NaN, nor for a product a
 * power of two. Zero for any other instruction. */
unsigned cpu_time_fpu_ordinary_latency(uint32_t op);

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

/* The first four bytes of struct cpu_time_pipe as a little-endian word, and
 * its value when nothing is left for the next instruction. */
#define CPU_TIME_PIPE_WORD(gpr, fpr, result, flags) \
   ((uint32_t)(uint8_t)(gpr) | (uint32_t)(uint8_t)(fpr) << 8 \
    | (uint32_t)(uint8_t)(result) << 16 | (uint32_t)(flags) << 24)
#define CPU_TIME_PIPE_CLEAN CPU_TIME_PIPE_WORD(0, CPU_TIME_NO_REGISTER, CPU_TIME_NO_REGISTER, 0)

/* The stall cycles of an instruction that follows `pipe`: the load and the
 * FPU interlock. */
unsigned cpu_time_interlock(const struct cpu_time_pipe *pipe, const struct cpu_time_op *op);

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

/* A data cache tag as it is kept: the line's kseg0 page address, with the
 * low bits zero for a valid line. A cached kseg0 access hits exactly when
 * the word equals its virtual page address, and no uncached (kseg1) address
 * equals any tag: a page past the 512 MiB a kseg0 address can name, which
 * only a CACHE instruction can store, has CPU_TIME_DTAG_FAR set. */
#define CPU_TIME_DTAG_INVALID 1u
#define CPU_TIME_DTAG_FAR 2u
#define CPU_TIME_DTAG(page, valid) \
   (((uint32_t)(page) << 12 ^ UINT32_C(0x80000000)) \
    | ((page) >= UINT32_C(0x20000) ? CPU_TIME_DTAG_FAR : 0) | ((valid) ? 0 : CPU_TIME_DTAG_INVALID))
#define CPU_TIME_DTAG_PAGE(tag) (((tag) ^ UINT32_C(0x80000000)) >> 12)

struct cpu_time_state
{
   /* Model time in PClock; the part of it Count has received (the rest is
    * under two cycles after a fold). `now` only moves forward: power-on and
    * a loaded state keep it and place everything else relative to it.
    * `folded` is always even, so after a fold it is `now` without its low
    * bit. `uncharged` is the part of `now` that no instruction was charged:
    * skipped idle time and the adjustments of a loaded state. */
   uint64_t now, folded, uncharged;
   struct cpu_time_pipe pipe;
   struct cpu_time_fetch fetch;
   uint32_t fetch_cost;            /* of each instruction of an uncached line */
   uint32_t itlb[2];
   unsigned itlb_oldest;
   /* The page of the last mapped fetch lookup, when it was cached, and the
    * TLB generation it was looked up in. While both still hold, another
    * lookup in that page would find it cached and change nothing.
    * fetch_other is the page looked up before it, on the same terms: the
    * instruction micro-TLB's other entry. UINT32_MAX: none. */
   uint32_t fetch_vpn, fetch_other, fetch_generation;
   /* Virtual pages that data accesses found mapped and cached, each at its
    * number modulo the size, UINT32_MAX for none: good while the TLB's
    * mappings are those of data_generation. */
   uint32_t data_pages[CPU_TIME_DATA_PAGES], data_generation;
   /* When each buffered write leaves the bus, oldest first. */
   uint64_t write_done[CPU_TIME_WRITE_BUFFER];
   unsigned write_pending;

   /* Both caches are indexed by virtual address bits and tagged by the
    * physical page: itag is (physical page number << 1) | valid, dtag is
    * CPU_TIME_DTAG. */
   uint32_t itag[CPU_TIME_ICACHE_LINES];
   uint32_t dtag[CPU_TIME_DCACHE_LINES];
   uint8_t ddirty[CPU_TIME_DCACHE_LINES];

   /* Lookups of mapped pages, each at its number modulo the size. */
   struct cpu_time_mapped_page pages[CPU_TIME_MAPPED_PAGES];
};
extern struct cpu_time_state cpu_time_state;

/* The pieces of cpu_time_instruction() that a block cannot settle when it is
 * compiled. The caller brings `now` up to date around each.
 *
 * cpu_time_enter: everything the instruction `op` at `pc` is charged before
 * its base cycle and its own latency, for a block that starts there: a
 * nullified slot, the fetch, the interlocks and a busy data cache. The
 * pipeline is left clean. `itag` is what cpu_time_code_line gave for the line,
 * `decoded` what cpu_time_decode gives for `op`. Returns zero, with only the
 * slot and the fetch charged, if the instruction is fetched uncached.
 * cpu_time_fetch: the fetch alone. Returns whether the line is cached.
 * cpu_time_access: the load or store `op`, which will succeed, given
 * pipe.flags as the instruction before it left them. Returns whether it was
 * a store into the data cache.
 * cpu_time_charge_fpu: a COP1 arithmetic instruction's latency.
 * cpu_time_code_line: whether code at `pc` is cached now, and its itag. */
int cpu_time_enter(uint32_t pc, uint32_t op, const struct cpu_time_op *decoded, uint32_t itag);
int cpu_time_fetch_line(uint32_t pc);
int cpu_time_access(uint32_t vaddr, uint32_t op, int store, int dword);
void cpu_time_charge_fpu(uint32_t op);
int cpu_time_code_line(uint32_t pc, uint32_t *tag);

#ifdef __cplusplus
}
#endif

#endif /* M64P_R4300_CPU_TIME_PRIVATE_H */
