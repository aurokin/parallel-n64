/* RSP pipeline timing (rsp/rsp_timing.h) as both RSPs charge it.
 *
 * Each snippet below takes a number of RSP clocks that follows from the
 * pipeline rules by hand. CXD4 and paraLLEl-RSP must both take exactly that
 * many, and must agree on every observable (register file, DMEM, SP
 * registers and the pipeline history itself) wherever a budget ends: after
 * every single clock, at mixed strides, with the state exported and
 * re-imported at each cut, and across paraLLEl-RSP's private runs.
 *
 * The last part is the loop the x105 boot code runs on the RSP while IPL3
 * loads the boot segment. It must outlast the cartridge bus time of that
 * load, which it does at seven clocks a pass and does not at one clock per
 * instruction (Donkey Kong 64 and Banjo-Tooie then fail to boot). */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "m64p_plugin.h"
#include "plugin/plugin.h"
#include "rsp/rsp_state.h"
#include "rsp/rsp_timing.h"

extern "C"
{
void cxd4_run_slice(unsigned instructions);
void cxd4_set_stall_timing(int enabled);
void parallelRSPRunSlice(unsigned instructions);
unsigned parallelRSPRunPrivate(unsigned instructions);
void parallelRSPSetStallTiming(int enabled);
void parallelRSPIMEMChanged(void);
void cxd4InitiateRSP(RSP_INFO info, unsigned int *cycle_count);
int cxd4GetState(struct rsp_arch_state *state);
void cxd4SetState(const struct rsp_arch_state *state);
void parallelRSPInitiateRSP(RSP_INFO info, unsigned int *cycle_count);
int parallelRSPGetState(struct rsp_arch_state *state);
void parallelRSPSetState(const struct rsp_arch_state *state);

/* CXD4 links against these core symbols. */
m64p_rom_header ROM_HEADER;
void DebugMessage(int, const char *, ...) {}
}

rsp_plugin_functions rsp;

struct Engine
{
	const char *name;
	void (*run)(unsigned);
	int (*get)(struct rsp_arch_state *);
	void (*set)(const struct rsp_arch_state *);
};

static const Engine cxd4 = { "cxd4", cxd4_run_slice, cxd4GetState, cxd4SetState };
static const Engine parallel = { "parallel", parallelRSPRunSlice, parallelRSPGetState, parallelRSPSetState };
static RSP_INFO info;

alignas(16) static uint32_t sp_memory[0x2000 / 4];
alignas(16) static uint32_t rdram[0x1000 / 4];
static uint32_t regs[32];
static uint32_t *const imem = sp_memory + 0x1000 / 4;

static unsigned submissions;
static void check_interrupts(void) {}
static void submit_rdp(void) { ++submissions; }

static void fail(const char *what)
{
	std::fprintf(stderr, "%s\n", what);
	std::exit(1);
}

enum { STATUS = 4, SEMAPHORE = 7, PC = 8 };

static void initiate()
{
	info.RDRAM = reinterpret_cast<unsigned char *>(rdram);
	info.DMEM = reinterpret_cast<unsigned char *>(sp_memory);
	info.IMEM = info.DMEM + 0x1000;
	unsigned int **slots[] = {
		&info.SP_MEM_ADDR_REG, &info.SP_DRAM_ADDR_REG, &info.SP_RD_LEN_REG, &info.SP_WR_LEN_REG,
		&info.SP_STATUS_REG, &info.SP_DMA_FULL_REG, &info.SP_DMA_BUSY_REG, &info.SP_SEMAPHORE_REG,
		&info.SP_PC_REG, &info.MI_INTR_REG, &info.DPC_START_REG, &info.DPC_END_REG,
		&info.DPC_CURRENT_REG, &info.DPC_STATUS_REG, &info.DPC_CLOCK_REG, &info.DPC_BUFBUSY_REG,
		&info.DPC_PIPEBUSY_REG, &info.DPC_TMEM_REG,
	};
	for (unsigned i = 0; i < sizeof(slots) / sizeof(slots[0]); i++)
		*slots[i] = &regs[i];
	info.CheckInterrupts = check_interrupts;
	info.ProcessRdpList = submit_rdp;
	cxd4InitiateRSP(info, nullptr);
	parallelRSPInitiateRSP(info, nullptr);
}

/* Scalar registers used below. */
enum { T0 = 8, T1 = 9, T2 = 10, T3 = 11, COUNTER = 20 };

static uint32_t ori(unsigned rt, unsigned rs, unsigned imm) { return 0x34000000u | (rs << 21) | (rt << 16) | imm; }
static uint32_t andi(unsigned rt, unsigned rs, unsigned imm) { return 0x30000000u | (rs << 21) | (rt << 16) | imm; }
static uint32_t addiu(unsigned rt, unsigned rs, int imm) { return 0x24000000u | (rs << 21) | (rt << 16) | uint16_t(imm); }
static uint32_t addi(unsigned rt, unsigned rs, int imm) { return 0x20000000u | (rs << 21) | (rt << 16) | uint16_t(imm); }
static uint32_t lui(unsigned rt, unsigned imm) { return 0x3c000000u | (rt << 16) | imm; }
static uint32_t addu(unsigned rd, unsigned rs, unsigned rt) { return 0x00000021u | (rs << 21) | (rt << 16) | (rd << 11); }
static uint32_t lw(unsigned rt, unsigned offset) { return 0x8c000000u | (rt << 16) | offset; }
static uint32_t sw(unsigned rt, unsigned offset) { return 0xac000000u | (rt << 16) | offset; }
static uint32_t mfc0(unsigned rt, unsigned rd) { return 0x40000000u | (rt << 16) | (rd << 11); }
static uint32_t mtc0(unsigned rt, unsigned rd) { return 0x40800000u | (rt << 16) | (rd << 11); }
static uint32_t mfc2(unsigned rt, unsigned vs) { return 0x48000000u | (rt << 16) | (vs << 11); }
static uint32_t cfc2(unsigned rt, unsigned rd) { return 0x48400000u | (rt << 16) | (rd << 11); }
static uint32_t mtc2(unsigned rt, unsigned vs) { return 0x48800000u | (rt << 16) | (vs << 11); }
static uint32_t ctc2(unsigned rt, unsigned rd) { return 0x48c00000u | (rt << 16) | (rd << 11); }
static uint32_t cop2(unsigned funct, unsigned vd, unsigned vs, unsigned vt, unsigned e = 0)
{
	return 0x4a000000u | (e << 21) | (vt << 16) | (vs << 11) | (vd << 6) | funct;
}
static uint32_t vadd(unsigned vd, unsigned vs, unsigned vt) { return cop2(0x10, vd, vs, vt); }
static uint32_t vand(unsigned vd, unsigned vs, unsigned vt) { return cop2(0x28, vd, vs, vt); }
static uint32_t vmrg(unsigned vd, unsigned vs, unsigned vt) { return cop2(0x27, vd, vs, vt); }
/* VRCP vd[de], vt[e]: `de` sits in the field other computes use for vs. */
static uint32_t vrcp(unsigned vd, unsigned de, unsigned vt, unsigned e) { return cop2(0x30, vd, de, vt, e); }
static const uint32_t VNOP = 0x4a000037u;
static uint32_t lqv(unsigned vt, unsigned offset) { return 0xc8000000u | (vt << 16) | (4u << 11) | offset; }
static uint32_t ltv(unsigned vt, unsigned offset) { return 0xc8000000u | (vt << 16) | (11u << 11) | offset; }
static uint32_t sqv(unsigned vt, unsigned offset) { return 0xe8000000u | (vt << 16) | (4u << 11) | offset; }
/* Branches from word `at` to word `to`. */
static uint32_t beq(unsigned rs, unsigned rt, int at, int to) { return 0x10000000u | (rs << 21) | (rt << 16) | uint16_t(to - at - 1); }
static uint32_t bne(unsigned rs, unsigned rt, int at, int to) { return 0x14000000u | (rs << 21) | (rt << 16) | uint16_t(to - at - 1); }
static uint32_t bltz(unsigned rs, int at, int to) { return 0x04000000u | (rs << 21) | uint16_t(to - at - 1); }
static const uint32_t NOP = 0, BREAK = 0x0000000du;

using Program = std::vector<uint32_t>;

/* A powered-on RSP of the given engine at IMEM 0 with `program` loaded;
 * `prepare` then sets up memory and the SP registers. */
static void start(const Engine &engine, const Program &program, void (*prepare)() = nullptr)
{
	std::memset(regs, 0, sizeof(regs));
	std::memset(sp_memory, 0, sizeof(sp_memory));
	std::memset(rdram, 0, sizeof(rdram));
	submissions = 0;
	rsp_arch_state power_on;
	rsp_state_power_on(&power_on);
	engine.set(&power_on);
	for (unsigned i = 0; i < 0x80 / 4; i++)
		sp_memory[i] = 0x01020304u * (i + 1);
	std::memcpy(imem, program.data(), program.size() * 4);
	if (&engine == &parallel) parallelRSPIMEMChanged();
	if (prepare) prepare();
}

static bool halted() { return (regs[STATUS] & 1) != 0; }

/* RSP clocks from power-on to the BREAK's issue, one clock per slice, and
 * checked against single slices on either side of the answer. */
static unsigned clocks(const Engine &engine, const Program &program, void (*prepare)() = nullptr)
{
	start(engine, program, prepare);
	unsigned taken = 0;
	while (!halted())
	{
		engine.run(1);
		if (++taken > 100000)
			fail("snippet did not reach BREAK");
	}
	start(engine, program, prepare);
	if (taken > 1) engine.run(taken - 1);
	if (halted())
		fail("a snippet finished a clock early in one slice");
	start(engine, program, prepare);
	engine.run(taken);
	if (!halted())
		fail("a snippet needed more clocks in one slice than clock by clock");
	return taken;
}

struct Snippet
{
	const char *rule;
	unsigned clocks;
	Program program;
	/* No branch is taken, so a compiler can cost it from the entry state. */
	bool straight;
};

static void hazards()
{
	const Snippet snippets[] = {
		{ "one clock per instruction", 4, { ori(T0, 0, 1), ori(T1, 0, 2), ori(T2, 0, 3), BREAK }, true },
		/* A loaded scalar register is ready three clocks after the load. */
		{ "load, use next: two clocks of wait", 5, { lw(T0, 0), addu(T1, T0, T0), BREAK }, true },
		{ "load, use one later: one clock of wait", 5, { lw(T0, 0), ori(T2, 0, 1), addu(T1, T0, T0), BREAK }, true },
		{ "load, use two later: no wait", 5,
		  { lw(T0, 0), ori(T2, 0, 1), ori(T3, 0, 1), addu(T1, T0, T0), BREAK }, true },
		{ "a scalar compute's result is bypassed", 3, { addiu(T0, 0, 1), addu(T1, T0, T0), BREAK }, true },
		{ "MFC0 loads its register", 5, { mfc0(T0, 4), andi(T1, T0, 1), BREAK }, true },
		{ "MFC2 loads its register", 5, { mfc2(T0, 1), addu(T1, T0, T0), BREAK }, true },
		{ "CFC2 loads its register", 5, { cfc2(T0, 0), addu(T1, T0, T0), BREAK }, true },
		/* As ares has it: the pipeline compares register numbers, not values. */
		{ "a bypassed write does not cancel a load's wait", 5,
		  { lw(T0, 0), addiu(T0, 0, 5), addu(T1, T0, T0), BREAK }, true },

		/* A vector register is ready four clocks after its producer. The
		 * consumer below pairs with the BREAK behind it. */
		{ "vector result, use next: three clocks of wait", 5, { vadd(3, 1, 2), vadd(4, 3, 3), BREAK }, true },
		{ "vector result, use one later", 5, { vadd(3, 1, 2), VNOP, vadd(4, 3, 3), BREAK }, true },
		{ "vector result, use two later", 5, { vadd(3, 1, 2), VNOP, VNOP, vadd(4, 3, 3), BREAK }, true },
		{ "vector result, use three later: no wait", 5,
		  { vadd(3, 1, 2), VNOP, VNOP, VNOP, vadd(4, 3, 3), BREAK }, true },
		{ "vector result, use four later", 6,
		  { vadd(3, 1, 2), VNOP, VNOP, VNOP, VNOP, vadd(4, 3, 3), BREAK }, true },
		{ "independent vector computes", 2, { vadd(3, 1, 2), vadd(4, 1, 1), BREAK }, true },
		{ "a vector load's register waits like a compute's", 5, { lqv(1, 0), vadd(2, 1, 1), BREAK }, true },
		{ "MTC2's register waits like a compute's", 5, { mtc2(T0, 1), vadd(2, 1, 1), BREAK }, true },
		{ "LTV writes all eight registers of its group", 5, { ltv(8, 0), vadd(2, 9, 9), BREAK }, true },
		{ "LTV pairs with a compute outside its group", 2, { ltv(8, 0), vadd(2, 1, 1), BREAK }, true },

		/* A store-class instruction exactly two clocks behind a load-class one. */
		{ "store two clocks after a load: one clock of wait", 5,
		  { lw(T0, 0), ori(T2, 0, 1), sw(T1, 4), BREAK }, true },
		{ "store right after a load: no wait", 3, { lw(T0, 0), sw(T1, 4), BREAK }, true },
		{ "store three clocks after a load: no wait", 5,
		  { lw(T0, 0), ori(T2, 0, 1), ori(T3, 0, 1), sw(T1, 4), BREAK }, true },
		{ "store after two loads: the second load holds it again", 6,
		  { lw(T0, 0), lw(T2, 4), sw(T1, 8), BREAK }, true },
		{ "MFC0 counts as a store", 5, { lw(T0, 0), ori(T2, 0, 1), mfc0(T3, 4), BREAK }, true },
		{ "MTC2 counts as a load", 5, { mtc2(T1, 5), ori(T2, 0, 1), sw(T1, 4), BREAK }, true },
		{ "MTC2 then CFC2 two clocks later", 5, { mtc2(T1, 5), ori(T2, 0, 1), cfc2(T3, 1), BREAK }, true },

		/* Branches: the slot issues alone and a taken branch adds a clock. */
		{ "branch not taken", 4, { bne(0, 0, 0, 3), ori(T0, 0, 1), ori(T1, 0, 2), BREAK }, true },
		{ "branch taken: one extra clock after the slot", 4,
		  { beq(0, 0, 0, 4), ori(T0, 0, 1), BREAK, BREAK, BREAK }, false },
		/* n64brew's example: LW at 0, branch at 1, slot at 3, target at 5. */
		{ "a wait in the delay slot moves the extra clock", 7,
		  { lw(T0, 0), beq(0, 0, 1, 4), addiu(T0, T0, 8), BREAK, addiu(T0, T0, 1), BREAK }, false },
		/* As ares has it: the extra clock is a clock like any other. */
		{ "the extra clock counts toward a wait at the target", 6,
		  { beq(0, 0, 0, 4), lw(T0, 0), BREAK, BREAK, addu(T1, T0, T0), BREAK }, false },

		/* Dual issue: one SU and one VU instruction, in either order. */
		{ "VU then SU issue together", 2, { vadd(3, 1, 2), ori(T0, 0, 1), BREAK }, true },
		{ "SU then VU issue together", 2, { ori(T0, 0, 1), vadd(3, 1, 2), BREAK }, true },
		{ "no pair when the second writes the first's result", 3, { vand(4, 1, 2), lqv(4, 0), BREAK }, true },
		{ "no pair across a control register: CTC2 then a compute using it", 3,
		  { ctc2(T0, 0), vadd(3, 1, 2), VNOP, BREAK }, true },
		{ "no pair across a control register: a compute then CTC2", 3, { vmrg(3, 1, 2), ctc2(T0, 1), BREAK }, true },
		{ "a compute that leaves the control registers alone pairs with CTC2", 2,
		  { vand(3, 1, 2), ctc2(T0, 0), BREAK }, true },
		{ "no pair when VRCP's element field names the first's register", 3,
		  { mtc2(T0, 4), vrcp(1, 4, 2, 7), VNOP, BREAK }, true },
		{ "the same element through its other encoding pairs", 2,
		  { mtc2(T0, 4), vrcp(1, 12, 2, 7), VNOP, BREAK }, true },
		{ "a delay slot issues alone", 4, { bne(0, 0, 0, 4), ori(T0, 0, 1), vadd(3, 1, 2), VNOP, BREAK }, true },
		{ "a branch target off the 8-byte grid issues alone", 6,
		  { beq(0, 0, 0, 5), NOP, BREAK, BREAK, BREAK, ori(T0, 0, 1), vadd(3, 1, 2), VNOP, BREAK }, false },
		{ "a branch target on the 8-byte grid pairs", 5,
		  { beq(0, 0, 0, 4), NOP, BREAK, BREAK, ori(T0, 0, 1), vadd(3, 1, 2), VNOP, BREAK }, false },
	};
	for (const Snippet &snippet : snippets)
	{
		const unsigned reference = clocks(cxd4, snippet.program);
		const unsigned jit = clocks(parallel, snippet.program);
		if (reference != snippet.clocks || jit != snippet.clocks)
		{
			std::fprintf(stderr, "%s: expected %u clocks, CXD4 %u, paraLLEl %u\n", snippet.rule, snippet.clocks,
			             reference, jit);
			fail("a snippet took the wrong number of clocks");
		}
		if (snippet.straight)
		{
			/* What a compiler that keys blocks by entry state would add up. */
			static rsp_timing timing;
			rsp_pipeline_state entry = {};
			rsp_timing_import(&timing, &entry);
			unsigned sum = 0;
			for (unsigned pc = 0; pc < snippet.program.size() * 4; pc += 4)
				sum += rsp_timing_cost(&timing, snippet.program.data(), pc, 0, 0);
			if (sum != snippet.clocks)
			{
				std::fprintf(stderr, "%s: static cost %u, expected %u\n", snippet.rule, sum, snippet.clocks);
				fail("the static cost of a snippet differs from its run time");
			}
		}
	}
}

struct Snapshot
{
	rsp_arch_state state;
	uint32_t memory[sizeof(sp_memory) / 4];
	uint32_t registers[sizeof(regs) / 4];
	uint32_t ram[sizeof(rdram) / 4];
	unsigned submits;
};

static Snapshot capture(const Engine &engine)
{
	Snapshot snap = {};
	if (!engine.get(&snap.state))
		fail("could not export a budget exit");
	std::memcpy(snap.memory, sp_memory, sizeof(sp_memory));
	std::memcpy(snap.registers, regs, sizeof(regs));
	std::memcpy(snap.ram, rdram, sizeof(rdram));
	snap.submits = submissions;
	return snap;
}

static void restore(const Engine &engine, const Snapshot &snap)
{
	engine.set(&snap.state);
	if (&engine == &parallel) parallelRSPIMEMChanged();
	std::memcpy(sp_memory, snap.memory, sizeof(sp_memory));
	std::memcpy(regs, snap.registers, sizeof(regs));
	std::memcpy(rdram, snap.ram, sizeof(rdram));
	submissions = snap.submits;
}

static void describe(const Snapshot &want, const Snapshot &actual)
{
	const rsp_pipeline_state &a = want.state.pipeline, &b = actual.state.pipeline;
	std::fprintf(stderr, "  PC %x/%x pending %u/%u status %x/%x\n", want.registers[PC], actual.registers[PC],
	             want.state.pending_branch, actual.state.pending_branch, want.registers[STATUS],
	             actual.registers[STATUS]);
	std::fprintf(stderr, "  pipeline gpr %x,%x/%x,%x vr %x,%x,%x/%x,%x,%x load %u%u/%u%u single %u/%u bubble %u/%u paired %u/%u\n",
	             a.gpr_write[0], a.gpr_write[1], b.gpr_write[0], b.gpr_write[1], a.vr_write[0], a.vr_write[1],
	             a.vr_write[2], b.vr_write[0], b.vr_write[1], b.vr_write[2], a.load[0], a.load[1], b.load[0],
	             b.load[1], a.single_issue, b.single_issue, a.bubble, b.bubble, a.paired, b.paired);
	for (unsigned r = 0; r < 32; r++)
		if (want.state.sr[r] != actual.state.sr[r])
			std::fprintf(stderr, "  r%u %x/%x\n", r, want.state.sr[r], actual.state.sr[r]);
}

/* CXD4 cut every `stride` clocks is the reference; paraLLEl-RSP must match
 * every cut, both running on and re-importing CXD4's state at each. The
 * exported state at a cut includes the pipeline history. */
static void boundaries(const char *what, const Snapshot &initial, unsigned stride)
{
	restore(cxd4, initial);
	std::vector<Snapshot> expected;
	do
	{
		cxd4_run_slice(stride);
		expected.push_back(capture(cxd4));
		if (expected.size() > 20000)
			fail("reference program did not complete");
	} while (!halted());
	for (bool import_each_cut : { false, true })
	{
		restore(parallel, initial);
		for (size_t i = 0; i < expected.size(); ++i)
		{
			if (i && import_each_cut) restore(parallel, expected[i - 1]);
			parallelRSPRunSlice(stride);
			const Snapshot actual = capture(parallel);
			if (std::memcmp(&expected[i], &actual, sizeof(Snapshot)))
			{
				std::fprintf(stderr, "%s: stride %u cut %zu import %d\n", what, stride, i, import_each_cut);
				describe(expected[i], actual);
				fail("the engines disagree at a slice boundary");
			}
		}
	}
}

static void boundaries(const char *what, const Program &program, void (*prepare)() = nullptr)
{
	start(cxd4, program, prepare);
	const Snapshot initial = capture(cxd4);
	for (unsigned stride : { 1u, 2u, 3u, 5u, 7u, 17u, 64u })
		boundaries(what, initial, stride);
}

/* A deterministic generator for programs that mix every instruction class
 * the model distinguishes, with forward branches and counted loops. */
struct Generator
{
	uint32_t seed;
	Program words;

	unsigned next(unsigned bound)
	{
		seed = seed * 1664525u + 1013904223u;
		return (seed >> 8) % bound;
	}
	unsigned scalar() { return T0 + next(8); }
	unsigned offset() { return next(16) * 4; }

	uint32_t plain()
	{
		static const unsigned computes[] = { 0x00, 0x07, 0x0e, 0x0f, 0x10, 0x11, 0x14, 0x1d, 0x20, 0x24,
			                                 0x25, 0x27, 0x28, 0x2c, 0x30, 0x31, 0x32, 0x33, 0x34, 0x37 };
		switch (next(16))
		{
		case 0: case 1: return addu(scalar(), scalar(), scalar());
		case 2: return ori(scalar(), scalar(), next(0x100));
		case 3: return addiu(scalar(), scalar(), int(next(16)) - 8);
		case 4: case 5: return lw(scalar(), offset());
		case 6: return sw(scalar(), 0x40 + offset());
		case 7: return mfc0(scalar(), 4);
		case 8: return next(2) ? mfc2(scalar(), next(32)) | (next(8) << 8) : mtc2(scalar(), next(32)) | (next(8) << 8);
		case 9: return next(2) ? cfc2(scalar(), next(3)) : ctc2(scalar(), next(3));
		case 10: return lqv(next(32), next(4));
		case 11: return sqv(next(32), 8 + next(4));
		default: return cop2(computes[next(sizeof(computes) / sizeof(computes[0]))], next(32), next(32), next(32), next(16));
		}
	}

	void generate(unsigned length)
	{
		while (words.size() < length)
		{
			const unsigned shape = next(12);
			if (shape == 0)
			{
				/* Forward branch over up to three instructions. */
				const int at = int(words.size());
				const unsigned skip = 1 + next(3);
				words.push_back(next(2) ? beq(scalar(), scalar(), at, at + 2 + int(skip))
				                        : bne(scalar(), scalar(), at, at + 2 + int(skip)));
				words.push_back(plain());
				for (unsigned i = 0; i < skip; i++) words.push_back(plain());
			}
			else if (shape == 1)
			{
				/* A loop of two to four passes. */
				words.push_back(ori(COUNTER, 0, 2 + next(3)));
				const int head = int(words.size());
				const unsigned body = 1 + next(5);
				for (unsigned i = 0; i < body; i++) words.push_back(plain());
				words.push_back(addiu(COUNTER, COUNTER, -1));
				words.push_back(bne(COUNTER, 0, int(words.size()), head));
				words.push_back(plain());
			}
			else
				words.push_back(plain());
		}
		words.push_back(BREAK);
	}
};

static void generated()
{
	for (unsigned seed = 1; seed <= 40; seed++)
	{
		Generator generator = { seed * 2654435761u, {} };
		generator.generate(24 + seed % 5 * 24);
		start(cxd4, generator.words);
		const Snapshot initial = capture(cxd4);
		char what[32];
		std::snprintf(what, sizeof(what), "generated program %u", seed);
		for (unsigned stride : { 1u, 3u, 17u, 4096u })
			boundaries(what, initial, stride);
	}
}

/* Programs that touch the devices, with branches in delay slots and a DMA
 * that replaces instructions already issued in a pair. */
static void devices()
{
	boundaries("devices", {
		ori(3, 0, 20), ori(2, 0, 0x400), 0x00600008, mtc0(2, 4), BREAK,
		ori(4, 0, 4), mfc0(5, 7), addiu(4, 4, -1), 0x1c80fffd, mfc0(T0, 4),
		ori(6, 0, 8), mtc0(6, 11), mtc0(0, 8), mtc0(6, 9), ori(6, 0, 4), mtc0(6, 11),
		mtc0(0, 0), mtc0(0, 1), mtc0(0, 2), 0x10000002, BREAK, 0, 0,
	}, [] { rdram[0] = 0x89abcdef; regs[STATUS] = 0x40; });
	boundaries("overlay", {
		ori(2, 0, 0x1018), mtc0(2, 0), mtc0(0, 1), mtc0(0, 2),
		ori(4, 0, 8), ori(5, 0, 16), BREAK, BREAK,
	}, [] { rdram[0] = addiu(4, 4, 1); rdram[1] = BREAK; });
	boundaries("branch in a delay slot", {
		0x08000004, 0x0c000006, BREAK, BREAK,
		ori(2, 0, 19), BREAK, sw(2, 0), BREAK,
	});
	boundaries("conditional branch in a delay slot", {
		0x08000004, 0x10000004, BREAK, BREAK,
		ori(2, 0, 19), BREAK, sw(2, 0), BREAK,
	});
	/* The vector half of a pair issued, then the DMA started by its MTC0
	 * partner replaces the instruction after them. */
	boundaries("pair ahead of patched code", {
		ori(2, 0, 0x1018), mtc0(2, 0), mtc0(0, 1), vadd(3, 1, 2),
		mtc0(0, 2), vadd(4, 3, 3), BREAK, BREAK,
	}, [] { rdram[0] = addiu(4, 4, 1); rdram[1] = BREAK; });
}

/* A read-only poll may be charged many passes at a time. A CPU write
 * between cuts must still be seen at the same clock by both engines. */
static std::vector<Snapshot> poll_handoff(const Engine &engine)
{
	start(engine, { mfc0(4, 10), lw(5, 0), beq(4, 5, 2, 0), NOP, mfc0(0, 7), mfc0(6, 7), BREAK });
	sp_memory[0] = regs[12] = 0x80100000;
	std::vector<Snapshot> cuts;
	for (unsigned budget : { 65u, 127u, 29u, 80u, 1000u, 3u })
	{
		engine.run(budget);
		cuts.push_back(capture(engine));
		if (halted()) fail("left a stable CP0 polling loop");
	}
	regs[12] = 0x80300000;
	engine.run(40);
	cuts.push_back(capture(engine));
	if (!halted() || cuts.back().state.sr[4] != regs[12] || cuts.back().state.sr[6] != 1)
		fail("lost an external DPC update or a semaphore read");
	return cuts;
}

/* A private run stops before BREAK, MTC0 or a semaphore read, and before a
 * pair that contains one, having spent the clocks that instruction waits,
 * so that it issues on the next clock. CXD4 reaches the same state in the
 * same number of clocks. */
static void private_runs()
{
	const Program program = {
		lw(T0, 0), mtc0(T0, 0),          /* MTC0 waits two clocks for T0 */
		vadd(3, 1, 2), mtc0(T0, 1),      /* a pair: stop before the VADD */
		ori(T1, 0, 9), mfc0(T2, 7), BREAK,
	};
	struct Step { unsigned private_max, expect, ordinary; };
	const Step steps[] = {
		{ 2, 2, 0 },    /* the LW and one clock of the MTC0's wait */
		{ 100, 1, 1 },  /* the rest of the wait, then the MTC0 itself */
		{ 100, 0, 1 },  /* nothing before the pair, which then issues whole */
		{ 100, 2, 1 },  /* ORI, then the clock the read waits behind the MTC0 */
		{ 100, 0, 1 },  /* BREAK */
	};
	start(parallel, program);
	Snapshot jit = capture(parallel);
	for (const Step &step : steps)
	{
		const Snapshot before = jit;
		restore(parallel, before);
		const unsigned spent = parallelRSPRunPrivate(step.private_max);
		if (spent != step.expect)
		{
			std::fprintf(stderr, "private run spent %u clocks, expected %u\n", spent, step.expect);
			fail("the private run stopped at the wrong clock");
		}
		if (step.ordinary)
			parallelRSPRunSlice(step.ordinary);
		jit = capture(parallel);
		restore(cxd4, before);
		cxd4_run_slice(spent + step.ordinary);
		const Snapshot reference = capture(cxd4);
		if (std::memcmp(&reference, &jit, sizeof(Snapshot)))
		{
			describe(reference, jit);
			fail("a private run disagrees with CXD4");
		}
	}
	if (!halted() || jit.state.sr[T1] != 9 || regs[SEMAPHORE] != 1 || regs[1] != (jit.state.sr[T0] & 0xfffff8))
		fail("the private-run program did not finish as written");
}

/* The instruction at 0xffc has not changed, but the word across the
 * IMEM wrap decides whether it pairs with a private-run barrier. */
static void wrapped_pair()
{
	start(parallel, { BREAK, BREAK });
	imem[1023] = VNOP;
	regs[PC] = 0xffc;
	if (parallelRSPRunPrivate(10) != 0 || halted())
		fail("private run split a pair across the IMEM wrap");
	imem[0] = VNOP;
	parallelRSPIMEMChanged();
	if (parallelRSPRunPrivate(10) != 1 || (regs[PC] & 0xffc) != 0 || halted())
		fail("timing cache missed a changed partner across the IMEM wrap");
	parallelRSPRunSlice(1);
	if (!halted())
		fail("the new pair did not issue together");
}

/* Re-enter identical code at the same PC with a pending vector write.
 * The compiled body can be reused but its old clock count cannot. */
static void imported_wait()
{
	start(parallel, { vadd(4, 3, 3), BREAK });
	Snapshot initial = capture(parallel);
	parallelRSPRunSlice(1);
	if (!halted())
		fail("independent pair failed to issue");
	initial.state.pipeline.vr_write[0] = 1u << 3;
	boundaries("imported vector dependency", initial, 3);
}

/* Both halves of a pair take effect on the pair's clock, not before. */
static void pair_waits_whole()
{
	const Program program = {
		vadd(3, 1, 2), ori(T2, 0, 1),    /* issue together at clock 0 */
		ori(T0, 0, 7), vadd(4, 3, 3),    /* a pair that waits for v3 until clock 4 */
		sw(T0, 0), BREAK,
	};
	for (const Engine *engine : { &cxd4, &parallel })
	{
		start(*engine, program);
		engine->run(4);
		if (capture(*engine).state.sr[T0] != 0)
			fail("the scalar half of a waiting pair issued early");
		engine->run(1);
		if (capture(*engine).state.sr[T0] != 7)
			fail("a pair did not issue on the clock its wait ends");
	}
	if (clocks(cxd4, program) != 7 || clocks(parallel, program) != 7)
		fail("a waiting pair took the wrong number of clocks");
}

/* The x105 boot code's RSP wait: BLTZ, a semaphore read in its slot, BNE on
 * the value just read, the count in that branch's slot. Seven clocks a
 * pass: the BNE waits two clocks for the MFC0 and the taken branch adds one.
 * With the semaphore held it gives up after `passes` + 1 passes. */
static Program boot_wait(uint32_t load_counter)
{
	return { load_counter, bltz(5, 1, 5), mfc0(3, 7), bne(3, 0, 3, 1), addi(5, 5, -1), BREAK };
}

static void hold_semaphore() { regs[SEMAPHORE] = 1; }

static void boot_wait_shape()
{
	for (const Engine *engine : { &cxd4, &parallel })
	{
		const unsigned ten = clocks(*engine, boot_wait(ori(5, 0, 10)), hold_semaphore);
		const unsigned hundred = clocks(*engine, boot_wait(ori(5, 0, 110)), hold_semaphore);
		if (ten != 7 * 10 + 12 || hundred - ten != 700)
		{
			std::fprintf(stderr, "%s: %u clocks for 10 passes, %u for 110\n", engine->name, ten, hundred);
			fail("the boot wait loop does not take seven clocks a pass");
		}
	}

	/* The real count, 0x200000. IPL3's 1 MiB load takes 2048 pages of 6079
	 * RCP clocks on the cartridge bus at the usual header timing (see
	 * emu_unit_pi_dma_bus_time_test.c). */
	const unsigned patience = 7 * 0x200000 + 12;
	const unsigned load = 2048 * 6079;
	if (patience <= load)
		fail("the boot wait would give up before the boot segment has loaded");
	for (const Engine *engine : { &cxd4, &parallel })
	{
		start(*engine, boot_wait(lui(5, 0x20)), hold_semaphore);
		engine->run(load);
		if (halted())
			fail("the boot wait gave up while the boot segment was still loading");
		engine->run(patience - load - 1);
		if (halted())
			fail("the boot wait gave up a clock early");
		const Snapshot before = capture(*engine);
		engine->run(1);
		if (!halted() || before.state.sr[5] != 0xffffffffu)
			fail("the boot wait did not end on its last clock");
	}

	/* One clock per instruction, the timing this replaces, gives up first:
	 * 4 instructions a pass. */
	cxd4_set_stall_timing(0);
	parallelRSPSetStallTiming(0);
	for (const Engine *engine : { &cxd4, &parallel })
	{
		start(*engine, boot_wait(lui(5, 0x20)), hold_semaphore);
		engine->run(4 * 0x200000 + 8);
		if (!halted() || 4 * 0x200000 + 8 >= load)
			fail("flat timing should give up before the load completes");
	}
	cxd4_set_stall_timing(1);
	parallelRSPSetStallTiming(1);
}

int main()
{
	initiate();
	cxd4_set_stall_timing(1);
	parallelRSPSetStallTiming(1);

	hazards();
	pair_waits_whole();
	devices();
	generated();
	const auto reference = poll_handoff(cxd4);
	const auto candidate = poll_handoff(parallel);
	for (size_t i = 0; i < reference.size(); i++)
		if (std::memcmp(&reference[i], &candidate[i], sizeof(Snapshot)))
		{
			std::fprintf(stderr, "poll cut %zu\n", i);
			describe(reference[i], candidate[i]);
			fail("the engines disagree inside a CP0 polling loop");
		}
	private_runs();
	wrapped_pair();
	imported_wait();
	boot_wait_shape();
	return 0;
}
