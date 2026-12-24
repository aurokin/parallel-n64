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
#include "support/rsp_stall_fixture.hpp"
#include "ri/rdram_bus.h"

#ifdef RSP_CHARGE_TEST_HOOKS
/* Built a second time with the recompiler checking every charge of its
 * table against the timing model (rsp_jit.hpp); a difference aborts. */
#include "rsp_jit.hpp"
namespace RSP
{
extern JIT::CPU cpu;
}
#endif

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
			/* The model also reads the word behind the one it is asked about. */
			uint32_t words[1024] = {};
			std::memcpy(words, snippet.program.data(), snippet.program.size() * 4);
			rsp_pipeline_state entry = {};
			rsp_timing_import(&timing, &entry);
			unsigned sum = 0;
			for (unsigned pc = 0; pc < snippet.program.size() * 4; pc += 4)
				sum += rsp_timing_cost(&timing, words, pc, 0, 0);
			if (sum != snippet.clocks)
			{
				std::fprintf(stderr, "%s: static cost %u, expected %u\n", snippet.rule, sum, snippet.clocks);
				fail("the static cost of a snippet differs from its run time");
			}
		}
	}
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

/* A DMA takes time on the RSP's own clock, wherever a slice ends and in a
 * private run too. The program starts a DMA of 128 bytes and one behind it,
 * then waits for DMA_FULL and for DMA_BUSY. Every read that finds a bit set is
 * logged with its clock: each engine must read the same at the same clocks under every
 * stride, and the bits must end when the bus model says. */
struct DmaRead
{
	mclock_t at;
	uint32_t bits;
	bool operator==(const DmaRead &other) const { return at == other.at && bits == other.bits; }
};
static struct rdram_bus dma_bus;
static mclock_t dma_granted_at, dma_first_asked;
static std::vector<DmaRead> dma_reads;

static mclock_t dma_clock(int32_t clocks) { return dma_granted_at + (mclock_t)clocks * MCLOCK_PER_RCP; }

static void dma_asked(int32_t clocks)
{
	if (!dma_first_asked) dma_first_asked = dma_clock(clocks);
	rdram_bus_sp_dma(&dma_bus, dma_clock(clocks));
	rdram_bus_sp_row(&dma_bus, dma_clock(clocks), 0, 128);
}

static uint32_t dma_bits(int32_t clocks)
{
	const mclock_t at = dma_clock(clocks);
	const uint32_t bits = (rdram_bus_sp_busy(&dma_bus, at) ? 4 : 0) | (rdram_bus_sp_full(&dma_bus, at) ? 8 : 0);
	/* No instruction reads at 0: the plugin asks whether a DMA is still running,
	 * and if none is, it may leave out the reads. */
	if (clocks && bits) dma_reads.push_back({ at, bits });
	return bits;
}

static Snapshot dma_run(const Engine &engine, unsigned stride, bool ahead)
{
	const Program program = {
		ori(T0, 0, 0x100), ori(T1, 0, 127), mtc0(T0, 0), mtc0(0, 1), mtc0(T1, 2), mtc0(T1, 2),
		mfc0(T2, 5), bne(T2, 0, 7, 6), addiu(COUNTER, COUNTER, 1),
		mfc0(T2, 6), bne(T2, 0, 10, 9), addiu(COUNTER + 1, COUNTER + 1, 1),
		mfc0(T3, 4), BREAK,
	};
	start(engine, program);
	dma_bus = {};
	dma_reads.clear();
	dma_first_asked = 0;
	dma_granted_at = 3000;
	for (unsigned passes = 0; !halted(); passes++)
	{
		unsigned left = stride;
		if (passes > 10000) fail("the DMA program did not end");
		if (ahead)
		{
			const unsigned spent = parallelRSPRunPrivate(stride);
			dma_granted_at = dma_clock(int32_t(spent));
			left -= spent;
		}
		if (left) engine.run(left);
		dma_granted_at = dma_clock(int32_t(left));
	}
	return capture(engine);
}

static void dma_time()
{
	info.BeforeDma = dma_asked;
	info.DmaStatus = dma_bits;
	initiate();
	const Snapshot want = dma_run(cxd4, 4096, false);
	const std::vector<DmaRead> reads = dma_reads;
	/* 12 clocks of setup once, and 16 doublewords and 3 clocks a DMA. */
	const mclock_t queue_moves = dma_first_asked + mclock_from_rcp(12 + 19);
	const mclock_t done = dma_first_asked + mclock_from_rcp(12 + 2 * 19);
	const mclock_t pass = mclock_from_rcp(6);
	mclock_t last_full = 0;
	unsigned full = 0, busy = 0;
	for (const DmaRead &read : reads)
	{
		if (((read.bits & 8) != 0) != (read.at < queue_moves) || ((read.bits & 4) != 0) != (read.at < done))
			fail("DMA_FULL or DMA_BUSY ended at the wrong clock");
		full += (read.bits & 8) != 0;
		if (read.bits & 8) last_full = read.at;
		busy += (read.bits & 12) == 4;
	}
	if (last_full < queue_moves - pass || reads.back().at < done - pass)
		fail("a loop of six clocks a pass left early");
	/* The first read with FULL clear leaves the first loop and finds BUSY set. */
	if (full < 2 || busy < 3 || want.state.sr[COUNTER] != full + 1 || want.state.sr[COUNTER + 1] != busy ||
	    (want.state.sr[T3] & 12) || (regs[STATUS] & 12))
	{
		std::fprintf(stderr, "full %u busy %u passes %u %u status %x %x\n", full, busy, want.state.sr[COUNTER],
		             want.state.sr[COUNTER + 1], want.state.sr[T3], regs[STATUS]);
		fail("the program did not see the DMA bits it was given");
	}
	for (unsigned stride : { 1u, 2u, 3u, 5u, 7u, 17u, 64u, 4096u })
		for (unsigned mode = 0; mode < 3; mode++)
		{
			const Snapshot got = dma_run(mode ? parallel : cxd4, stride, mode == 2);
			if (dma_reads != reads || std::memcmp(got.state.sr, want.state.sr, sizeof(want.state.sr)))
			{
				std::fprintf(stderr, "stride %u mode %u: %zu reads, expected %zu\n", stride, mode, dma_reads.size(), reads.size());
				fail("a DMA's time depends on the engine or on where a slice ends");
			}
		}
	info.BeforeDma = nullptr;
	info.DmaStatus = nullptr;
	initiate();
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
	 * emu_unit_pi_dma_time_test.c). */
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
		/* Ocarina of Time and Jet Force Gemini take the machine for a copy if it
		 * has not counted down to 0x4c000 to 0x4ffff by now (docs/RDP_TIME.md). */
		const uint32_t left = capture(*engine).state.sr[5];
		if (left < 0x4c000 || left > 0x4ffff)
			fail("the boot wait's count is outside a console's window");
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
#ifdef RSP_CHARGE_TEST_HOOKS
	RSP::cpu.set_charge_mode(RSP::JIT::CHARGE_SHADOW);
#endif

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
	dma_time();
	boot_wait_shape();
	return 0;
}
