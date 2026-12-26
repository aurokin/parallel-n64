/* VR4300 cost model: how many PClock cycles each instruction takes.
 *
 * On with the accurate-timing option ("N64 speed"), or with
 * PARALLEL_N64_CPU_TIME set, both read at content load: the model then drives
 * COP0 Count. Every instruction is charged its modelled cost (one cycle, plus
 * cache line fills, uncached bus accesses, the write buffer, interlocks,
 * multi-cycle instructions, exception entry) in place of the flat CountPerOp
 * charge and its per-cartridge table. Off, the core charges as it always has
 * and none of this state exists in a savestate.
 *
 * What is modelled and the evidence for each number:
 * docs/CPU_TIMING_INSTRUMENT.md. Cache tags are kept, never cache contents.
 *
 * Engines. The pure interpreter is the definition: it calls
 * cpu_time_instruction() before each instruction it executes. The block JIT
 * settles what an instruction's word and its neighbours decide when it
 * compiles a block and leaves the rest to a few inline tests
 * (bjit.c, plan_costs, on cpu_time_private.h); code it cannot do that for,
 * uncached code above all, makes the same calls as the interpreter. Either
 * way Count and the model's saved state are the interpreter's wherever they
 * can be seen, which the fuzzer checks (emu.unit.cpu_time_fuzz_*). The
 * cached interpreter and new_dynarec do not charge the model: under the
 * switch the core runs the block JIT, or the pure interpreter when that is
 * the engine asked for (cpu_time_engine).
 *
 * Time. The model counts whole PClock cycles; Count is one tick per two.
 * cpu_time_fold() gives Count the cycles charged since the last fold and
 * keeps the odd one, so Count reads floor(PClock / 2) and no cycle is lost.
 * Every reader of Count already brings it up to date through
 * cp0_update_count(), which folds. */
#ifndef M64P_R4300_CPU_TIME_MODEL_H
#define M64P_R4300_CPU_TIME_MODEL_H

#include <stddef.h>
#include <stdint.h>

/* The model's parameters: PClock cycles, each named so that a run can state
 * the value it used. X(name, nominal). The nominal values and their
 * evidence are the table in docs/CPU_TIMING_INSTRUMENT.md. */
#define CPU_TIME_PARAMETERS(X) \
   X(base, 1)                  /* every executed instruction */ \
   X(nullified, 1)             /* the skipped delay slot of a likely branch not taken */ \
   X(icache_fill, 48)          /* instruction cache line fill */ \
   X(itlb_miss, 3)             /* instruction micro-TLB refill */ \
   X(dcache_fill, 40)          /* data cache line fill */ \
   X(line_drain, 34)           /* bus time of a dirty line in the write buffer */ \
   X(writeback_stall, 0)       /* nonzero: a dirty line's write-back stalls the pipeline this long instead of being buffered */ \
   X(uncached_rdram, 31)       /* uncached RDRAM read */ \
   X(uncached_rdram64, 34)     /* the same, a doubleword */ \
   X(uncached_rcp, 21)         /* RCP register read */ \
   X(uncached_pi, 216)         /* cartridge bus read */ \
   X(uncached_si, 2961)        /* PIF RAM read */ \
   X(uncached_write_drain, 15) /* bus time of a buffered uncached store */ \
   X(icache_fill_open, 44)     /* with cpu_time_bus_wait set: the three costs above that */ \
   X(dcache_fill_open, 34)     /* include a page change, without it */ \
   X(line_drain_open, 27) \
   X(load_interlock, 1) \
   X(store_busy, 1)            /* data cache access right after a cached store */ \
   X(fpu_interlock, 1) \
   X(mult, 4) \
   X(dmult, 7) \
   X(div, 36) \
   X(ddiv, 68) \
   X(mtc0, 1) \
   X(cache_op, 5) \
   X(fpu_add, 2) \
   X(fpu_mul_s, 4) \
   X(fpu_mul_d, 7) \
   X(fpu_div_s, 28)            /* DIV.S and SQRT.S */ \
   X(fpu_div_d, 57)            /* DIV.D and SQRT.D */ \
   X(fpu_convert, 4) \
   X(fpu_cvt_s_d, 1) \
   X(fpu_trivial, 1)           /* a multi-cycle FPU operation that ends in its second cycle */ \
   X(exception_syscall, 4) \
   X(exception_other, 5) \
   X(exception_interrupt, 5)

enum cpu_time_parameter
{
#define X(name, nominal) CPU_TIME_P_##name,
   CPU_TIME_PARAMETERS(X)
#undef X
   CPU_TIME_P_COUNT
};

struct cpu_time_settings
{
   /* The switch as content load resolved it. */
   int requested;
   uint32_t cost[CPU_TIME_P_COUNT];
};

/* Session totals, for the log. Not machine state: a loaded savestate does
 * not change them. */
struct cpu_time_totals
{
   uint64_t instructions;   /* executed */
   uint64_t nullified;      /* skipped slots of likely branches */
   uint64_t pclock;         /* charged to them, exception entry included */
   uint64_t idle_pclock;    /* skipped by the interpreter's idle loop test */
   uint64_t bus_accesses;   /* calls of cpu_time_bus_wait, */
   uint64_t bus_wait;       /* the PClock they added, */
   uint32_t bus_ahead;      /* and the largest `ahead` among them */
};

extern struct cpu_time_settings cpu_time_settings;
extern struct cpu_time_totals cpu_time_totals;

/* Nonzero while the model drives Count: the switch is on and the engine
 * charges it. Set at power-on, constant while the machine runs. */
extern int cpu_time_driving;
/* Nonzero while the engine reports instructions to the model: when it
 * drives Count, and in a build with the diagnostic instrument on the pure
 * interpreter, where it only watches. */
extern int cpu_time_active;

/* Resolves the switch (PARALLEL_N64_CPU_TIME, NULL when unset) at content
 * load.
 *   unset, "" or "0"   off
 *   "1"                on, with the build's parameter values
 *   a list             on; comma-separated items, applied in order over the
 *                      build's values: a table name (nominal, low, high),
 *                      which sets every parameter, or name=value for one
 *                      parameter of CPU_TIME_PARAMETERS
 * The build's values are the nominal table with the make variable
 * CPU_TIME_COSTS (the same list syntax) applied.
 * Returns zero for a setting it cannot read, with the reason in `error`;
 * the switch is then off, never on with some other values. */
int cpu_time_configure(const char *setting, char *error, size_t error_size);

/* The setting to configure with: the variable's value, or "1" where the
 * accurate-timing option asks for the model and the variable does not name
 * values. A build without a compiled block JIT (bjit.h names the hosts that
 * have one) keeps its engine and the flat charge under the option: only the
 * interpreter could charge the model there, which is too slow to play on. */
const char *cpu_time_resolve(const char *variable, int option);

/* The parameter values in use as "name=value name=value ...", and a 32-bit
 * digest of them (the one a savestate records). */
void cpu_time_describe(char *out, size_t size);
uint32_t cpu_time_parameter_digest(void);

/* A parameter's name, or NULL past the last. */
const char *cpu_time_parameter_name(unsigned index);

/* The R4300Emulator mode to run for the mode the frontend asked for. With
 * the switch off, that mode. With it on: the pure interpreter if asked for,
 * otherwise the block JIT. */
unsigned int cpu_time_engine(unsigned int emumode);

/* Power-on: every cache line invalid, an empty write buffer and pipeline,
 * and cpu_time_driving decided from the switch and the engine
 * (init_r4300 has run). */
void cpu_time_poweron(void);

/* The bus under the model. Without this function an RDRAM access takes the
 * same time wherever it goes and whatever else uses the bus. With it, the
 * model charges what the access takes in an open RDRAM page on a free bus,
 * and the function returns what comes on top, in PClock: a page to open, a
 * refresh, the RCP's transfers.
 *
 * One call per RDRAM access of the CPU, made when its time is worked out:
 * cache line fills, line writes, uncached reads (an uncached instruction
 * fetch among them) and uncached stores. Cache hits, RCP registers, the
 * cartridge and the PIF make none. A miss that replaces a dirty line makes
 * two: the fill, then the line write with the replaced line's address.
 *
 * `paddr` is aligned to `bytes`: 32 or 16 for a line, 8, 4, 2 or 1 for an
 * uncached access. An unaligned load or store (LWL, SDR, ...) is given as
 * the whole word or doubleword it lies in.
 *
 * `ahead` is when the access gets the bus, in PClock after
 * master_clock_now(). Reads wait until the write buffer is empty and stall
 * the pipeline, so theirs is the CPU's own time. Writes are buffered: theirs
 * is when the writes before them are done, and what the function returns
 * keeps the bus, not the CPU. Accesses come in the order they get the bus:
 * `ahead` on the master clock never goes back from one call to the next.
 *
 * The block JIT makes the same calls at the same times as the pure
 * interpreter, but where in a block it brings the master clock up to date
 * differs: only the sum of the two is the same. */
enum cpu_bus_access
{
   CPU_BUS_ICACHE_FILL,
   CPU_BUS_DCACHE_FILL,
   CPU_BUS_READ,
   CPU_BUS_LINE_WRITE,
   CPU_BUS_WRITE
};
extern uint32_t (*cpu_time_bus_wait)(enum cpu_bus_access kind, uint32_t paddr, uint32_t bytes, uint32_t ahead);

/* The session totals to the core's log, when the model drove. */
void cpu_time_log_session(void);

/* The engine's reports. Call them only while cpu_time_active.
 *
 * cpu_time_instruction: before executing the instruction `op` at `pc`,
 * with the registers, COP0 state and TLB as that instruction finds them.
 * cpu_time_exception: at exception entry, with Cause set.
 * cpu_time_idle_skip: the interpreter moved Count ahead by `count` ticks
 * instead of running an idle loop. */
void cpu_time_instruction(uint32_t pc, uint32_t op);
void cpu_time_exception(void);
void cpu_time_idle_skip(uint32_t count);

/* Time the CPU spent on work the core does not run, charged to no
 * instruction. Only while cpu_time_driving. */
void cpu_time_pass(uint64_t pclock);

/* A turn of a loop that idle_yield.c wants to multiply; only while
 * cpu_time_driving, and between whole instructions.
 *
 * cpu_time_turn_end fills in what passed since cpu_time_turn_begin, and
 * returns nonzero when the next turn has to cost the same: the model is as it
 * was, but for the time, and nothing asked the bus, where a wait depends on
 * the time. cpu_time_turns_run then runs `turns` more, all but their effect
 * on Count. */
struct cpu_time_turn
{
   uint64_t pclock, instructions, nullified;
};
void cpu_time_turn_begin(void);
int cpu_time_turn_end(struct cpu_time_turn *turn);
void cpu_time_turns_run(const struct cpu_time_turn *turn, uint64_t turns);

/* The interpreter's idle loop (a branch to itself over a NOP) under the
 * model, from one event check to the next: from the check that found Count at
 * some time T, with an event due at T + `interval`, to the check that takes
 * it. How long that is depends only on whether a cycle was left over at T.
 *
 * cpu_time_idle_laps fills one lap for no cycle left over, one for one, and
 * returns nonzero when the loop at `pc` has settled: it has run through at
 * least once, so its instructions are in the I-cache and nothing else is in
 * the pipeline. cpu_time_idle_run then runs `count` laps at once, all but
 * their effect on Count, and returns that. */
struct cpu_time_lap
{
   uint32_t ticks;         /* Count from check to check */
   uint32_t skipped;       /* the part of it that no instruction was charged */
   uint32_t instructions;
   uint32_t left_over;     /* cycles left over at its end, 0 or 1 */
};
int cpu_time_idle_laps(uint32_t pc, uint32_t interval, struct cpu_time_lap lap[2]);
uint32_t cpu_time_idle_run(const struct cpu_time_lap lap[2], unsigned count);
/* Cycles left over now, 0 or 1; Count is up to date. */
unsigned cpu_time_left_over(void);

/* Instructions the machine has been through, for COP0 Random. An idle loop
 * that was skipped would have run about one in each cycle. */
uint64_t cpu_time_instructions_passed(void);

/* Gives Count the whole ticks of the cycles charged since the last fold.
 * Only while cpu_time_driving. */
void cpu_time_fold(void);

/* Count ticks from one instruction to the next where an event has to be
 * ordered "one instruction past now": CountPerOp, or one tick under the
 * model, which has no fixed distance. */
unsigned int cpu_time_count_step(void);

/* Savestates: the "PRCT" chunk (docs/SAVESTATE_FORMAT.md), written only
 * with the switch on. main/savestates.c reaches these through its
 * savestate_cpu_time_* hooks, which cpu_time_configure sets. A load without
 * the chunk (a state made with the switch off) gets `payload` NULL and
 * starts from the power-on state. */
#define CPU_TIME_SAVESTATE_VERSION 1u
#define CPU_TIME_SAVESTATE_PAYLOAD 4688u
void cpu_time_savestate_write(unsigned char *payload);
void cpu_time_savestate_load(const unsigned char *payload);

#endif /* M64P_R4300_CPU_TIME_MODEL_H */
