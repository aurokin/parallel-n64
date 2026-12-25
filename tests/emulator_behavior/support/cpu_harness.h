/* Headless harness that runs short MIPS programs on the real r4300 engines
 * (pure interpreter, cached interpreter, block JIT) with the real memory map, TLB and exception code, but without plugins, ROM boot
 * or a frontend. A program is loaded into RDRAM and entered through a jump
 * placed at the boot address 0xA4000040; it ends by storing to CPU_HARNESS_STOP
 * (a kseg1 address with its own write handler), after which registers and
 * RDRAM can be inspected. */
#ifndef CPU_HARNESS_H
#define CPU_HARNESS_H

#include <stddef.h>
#include <stdint.h>

/* The values are the core's R4300Emulator modes. Tests loop over the two
 * interpreters; the block JIT runs in the interpreter's place in the
 * .block_jit variants (below) and is otherwise addressed by name. 2 is the
 * AArch64 new_dynarec, which this harness does not build. */
enum cpu_engine { ENGINE_PURE = 0, ENGINE_CACHED = 1, ENGINE_BLOCK_JIT = 4 };

#define CPU_HARNESS_STOP UINT32_C(0xBFF00000)
/* A store to this kseg1 address calls the hook set by cpu_harness_set_hook. */
#define CPU_HARNESS_HOOK UINT32_C(0xBFE00000)
#define CPU_HARNESS_RDRAM_SIZE 0x800000

/* Indexed by enum cpu_engine; NULL where no engine has that value. */
extern const char *const cpu_engine_names[5];

/* Resets the machine, copies `count` words to physical `load_address` and
 * runs from its kseg0 alias until the program stores to CPU_HARNESS_STOP or
 * `max_steps` interrupt checks pass (a guard against hangs; returns 0 then). */
int cpu_harness_run(enum cpu_engine engine, const uint32_t *words, size_t count,
                    uint32_t load_address);

/* Each test of the pure interpreter also runs as a .block_jit variant
 * (CPU_HARNESS_PURE_AS_BLOCK_JIT), whose runs that ask for ENGINE_PURE get
 * the block JIT, so the test's other engines become its reference. This
 * returns whether the process is that variant, and stops the redirection:
 * the test then runs ENGINE_PURE as the reference and ENGINE_BLOCK_JIT by
 * name. For a test whose other engines are too slow to run again only as a
 * reference. */
int cpu_harness_claim_block_jit_variant(void);

/* Runs `words` as the cartridge's boot code: it executes from DMEM 0x40
 * (kseg1 0xA4000040) and is copied there again by every reset
 * (pifbootrom_hle_execute), which also clears RDRAM. */
int cpu_harness_run_boot(enum cpu_engine engine, const uint32_t *words, size_t count);

/* As cpu_harness_run_boot, but powering on as a fresh frontend process does
 * (main_init: poweron_device, then the PIF boot, which sets the registers IPL3
 * expects), with no registers seeded. */
int cpu_harness_run_boot_pif(enum cpu_engine engine, const uint32_t *words, size_t count);

/* Powers on with a whole cartridge image (host word order, as the core keeps
 * it) and boots it through the PIF: the machine a frontend session runs, less
 * its renderer and input. Nothing in the ROM reaches the harness's stop
 * address, so a hook must end the run (cpu_harness_stop). */
int cpu_harness_run_rom(enum cpu_engine engine, uint8_t *rom, size_t size);

/* Replaces the cartridge's boot code, which the next reset copies to DMEM. */
void cpu_harness_set_boot(const uint32_t *words, size_t count);

/* Installs the stop and hook write handlers; a hard reset rebuilds the
 * memory map (poweron_device), so a hook that resets must call it again. */
/* Nonzero in an *.all_guarded run (EMU_CPU_HARNESS_GUARD_ALL=1), in which
 * every RDRAM access takes the RDRAM guard's handlers, and in a
 * *.guarded_clean one (2), in which the block JIT may still go by the page. */
int cpu_harness_all_guarded(void);
void cpu_harness_install_handlers(void);

/* Ends the run from a hook, as a store to CPU_HARNESS_STOP does. */
void cpu_harness_stop(void);

/* Queues `count` words for physical `address`, copied into RDRAM by the next
 * cpu_harness_run after it clears memory (exception handlers, mapped pages). */
void cpu_harness_load(uint32_t address, const uint32_t *words, size_t count);

/* Queues `count` words for cartridge ROM byte `offset`, copied into the
 * harness's 8 KiB ROM (host word order, as the core keeps it) by the next run
 * after it clears the ROM. */
void cpu_harness_load_rom(uint32_t offset, const uint32_t *words, size_t count);

/* Function run by a word store to CPU_HARNESS_HOOK (kept across runs; NULL
 * makes the store a no-op). It runs inside the store, as the frontend's
 * savestate calls run inside the CPU. */
void cpu_harness_set_hook(void (*hook)(void));

/* Function run at every frame end, where the core hands control to the
 * frontend (retro_return from the VI interrupt), as RetroArch's savestate
 * calls run while the emulation coroutine is parked there (kept across runs;
 * NULL disables it). */
void cpu_harness_set_frame_hook(void (*hook)(void));

/* Function run once the machine is powered on, loaded and seeded, just before
 * the engine starts (kept across runs; NULL disables it). It may set any core
 * state the seeding calls below do not reach. */
void cpu_harness_set_prepare_hook(void (*hook)(void));

/* In a prepare hook, install a zeroed cartridge image of `size` bytes (a
 * multiple of 4, at most 256 KiB) and return it. An inaccessible page
 * follows its last byte, so any read past the end faults. */
uint8_t *cpu_harness_cartridge(size_t size);

/* In a prepare hook, supply a synthetic 256 KiB cartridge for the 0x7f fetch
 * path, with `words` where `pc` reads in the region `country`. */
void cpu_harness_goldeneye(unsigned country, uint32_t pc, const uint32_t *words, size_t count);

/* With recovery on, a host fault (SIGSEGV, SIGBUS, SIGFPE, SIGILL) or a hang
 * inside a run ends that run instead of the process, and the run returns
 * CPU_HARNESS_FAULT. For generated programs, where the reference engine may
 * itself fault (a fetch from an address with no memory behind it). */
#define CPU_HARNESS_FAULT (-1)
/* After CPU_HARNESS_FAULT: 1 when the run hit the time limit
 * (CPU_HARNESS_ALARM), 0 when it faulted. A slow host can cause the first. */
extern volatile int cpu_harness_hung;
void cpu_harness_set_fault_recovery(int enabled);

/* Registers seeded before the run (cleared by every cpu_harness_run). */
void cpu_harness_set_gpr(unsigned index, uint64_t value);
uint64_t cpu_harness_gpr(unsigned index);
uint32_t cpu_harness_cp0(unsigned index);
void cpu_harness_set_cp0(unsigned index, uint32_t value);
uint32_t cpu_harness_read_word(uint32_t physical_address);
void cpu_harness_write_word(uint32_t physical_address, uint32_t value);

/* MIPS encoders for the test programs. */
enum { R0 = 0, AT, V0, V1, A0, A1, A2, A3, T0, T1, T2, T3, T4, T5, T6, T7,
       S0, S1, S2, S3, S4, S5, S6, S7, T8, T9, K0, K1, GP, SP, FP, RA };

static inline uint32_t mips_i(unsigned op, unsigned rs, unsigned rt, uint16_t imm)
{ return (op << 26) | (rs << 21) | (rt << 16) | imm; }
static inline uint32_t mips_r(unsigned rs, unsigned rt, unsigned rd, unsigned sa, unsigned fn)
{ return (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | fn; }

static inline uint32_t mips_nop(void) { return 0; }
static inline uint32_t mips_lui(unsigned rt, uint16_t imm) { return mips_i(0x0F, 0, rt, imm); }
static inline uint32_t mips_ori(unsigned rt, unsigned rs, uint16_t imm) { return mips_i(0x0D, rs, rt, imm); }
static inline uint32_t mips_addiu(unsigned rt, unsigned rs, int16_t imm) { return mips_i(0x09, rs, rt, (uint16_t)imm); }
static inline uint32_t mips_addi(unsigned rt, unsigned rs, int16_t imm) { return mips_i(0x08, rs, rt, (uint16_t)imm); }
static inline uint32_t mips_daddi(unsigned rt, unsigned rs, int16_t imm) { return mips_i(0x18, rs, rt, (uint16_t)imm); }
static inline uint32_t mips_sw(unsigned rt, int16_t off, unsigned base) { return mips_i(0x2B, base, rt, (uint16_t)off); }
static inline uint32_t mips_sb(unsigned rt, int16_t off, unsigned base) { return mips_i(0x28, base, rt, (uint16_t)off); }
static inline uint32_t mips_sh(unsigned rt, int16_t off, unsigned base) { return mips_i(0x29, base, rt, (uint16_t)off); }
static inline uint32_t mips_sd(unsigned rt, int16_t off, unsigned base) { return mips_i(0x3F, base, rt, (uint16_t)off); }
static inline uint32_t mips_swl(unsigned rt, int16_t off, unsigned base) { return mips_i(0x2A, base, rt, (uint16_t)off); }
static inline uint32_t mips_lw(unsigned rt, int16_t off, unsigned base) { return mips_i(0x23, base, rt, (uint16_t)off); }
static inline uint32_t mips_lwr(unsigned rt, int16_t off, unsigned base) { return mips_i(0x26, base, rt, (uint16_t)off); }
static inline uint32_t mips_ld(unsigned rt, int16_t off, unsigned base) { return mips_i(0x37, base, rt, (uint16_t)off); }
static inline uint32_t mips_beq(unsigned rs, unsigned rt, int16_t off) { return mips_i(0x04, rs, rt, (uint16_t)off); }
static inline uint32_t mips_bne(unsigned rs, unsigned rt, int16_t off) { return mips_i(0x05, rs, rt, (uint16_t)off); }
static inline uint32_t mips_bgezal(unsigned rs, int16_t off) { return mips_i(0x01, rs, 0x11, (uint16_t)off); }
static inline uint32_t mips_bltzal(unsigned rs, int16_t off) { return mips_i(0x01, rs, 0x10, (uint16_t)off); }
static inline uint32_t mips_j(uint32_t target) { return (0x02u << 26) | ((target >> 2) & 0x03FFFFFF); }
static inline uint32_t mips_jal(uint32_t target) { return (0x03u << 26) | ((target >> 2) & 0x03FFFFFF); }
static inline uint32_t mips_jr(unsigned rs) { return mips_r(rs, 0, 0, 0, 0x08); }
static inline uint32_t mips_jalr(unsigned rd, unsigned rs) { return mips_r(rs, 0, rd, 0, 0x09); }
static inline uint32_t mips_or(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x25); }
static inline uint32_t mips_add(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x20); }
static inline uint32_t mips_sub(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x22); }
static inline uint32_t mips_dadd(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x2C); }
static inline uint32_t mips_dsub(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x2E); }
static inline uint32_t mips_mult(unsigned rs, unsigned rt) { return mips_r(rs, rt, 0, 0, 0x18); }
static inline uint32_t mips_multu(unsigned rs, unsigned rt) { return mips_r(rs, rt, 0, 0, 0x19); }
static inline uint32_t mips_mfhi(unsigned rd) { return mips_r(0, 0, rd, 0, 0x10); }
static inline uint32_t mips_mflo(unsigned rd) { return mips_r(0, 0, rd, 0, 0x12); }
static inline uint32_t mips_cache(unsigned op, int16_t off, unsigned base) { return mips_i(0x2F, base, op, (uint16_t)off); }
static inline uint32_t mips_mfc0(unsigned rt, unsigned rd) { return (0x10u << 26) | (rt << 16) | (rd << 11); }
static inline uint32_t mips_mtc0(unsigned rt, unsigned rd) { return (0x10u << 26) | (4u << 21) | (rt << 16) | (rd << 11); }
static inline uint32_t mips_eret(void) { return 0x42000018; }
static inline uint32_t mips_tlbwi(void) { return 0x42000002; }

/* Program builder: words appended at consecutive addresses. */
struct mips_program { uint32_t words[4096]; size_t count; };
static inline size_t emit(struct mips_program *p, uint32_t word) { p->words[p->count] = word; return p->count++; }
/* lui+ori a full 32-bit constant. */
static inline void emit_li(struct mips_program *p, unsigned rt, uint32_t value)
{ emit(p, mips_lui(rt, (uint16_t)(value >> 16))); emit(p, mips_ori(rt, rt, (uint16_t)value)); }
/* Ends the program: sw zero to the stop address through k1. */
static inline void emit_stop(struct mips_program *p)
{ emit(p, mips_lui(K1, CPU_HARNESS_STOP >> 16)); emit(p, mips_sw(R0, 0, K1)); emit(p, mips_nop()); }

#endif
