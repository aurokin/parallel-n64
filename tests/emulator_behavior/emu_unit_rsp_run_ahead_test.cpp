/* paraLLEl-RSP running ahead of the clocks it is granted
 * (parallelRSPRunSliceAhead, `ahead` in parallel.cpp).
 *
 * The core grants the RSP a few dozen clocks at a time. The recompiler goes
 * on past them and pays later slices from what it has done, which nothing
 * outside may notice. Here CXD4, which never runs ahead, and paraLLEl-RSP
 * follow one script of uneven slices and private runs, and between them of
 * what the rest of the machine does:
 *
 *   a look      the core settles, then everything must match: register
 *               file, pipeline, DMEM, IMEM, SP registers, RDRAM;
 *   a device    changes a register the program reads, with no word to the
 *               plugin, as the RDP does;
 *   the CPU     writes DMEM or IMEM, having settled, or takes the RDRAM bus,
 *               which moves the end of a running SP DMA, with no word to
 *               the plugin.
 *
 * Without settling, the registers other than SP_PC and RDRAM must match at
 * every slice. The programs loop, poll device registers, start DMAs into
 * DMEM and IMEM and wait for them. */
#include "support/rsp_stall_fixture.hpp"

extern "C"
{
void parallelRSPRunSliceAhead(unsigned instructions);
void parallelRSPSettle(void);
}

/* How often SP memory really was ahead when the core looked. Zero would mean
 * that the test compares nothing it was written for. */
static unsigned rewinds, looks;

struct Random
{
	uint32_t seed;
	unsigned operator()(unsigned bound)
	{
		seed = seed * 1664525u + 1013904223u;
		return (seed >> 8) % bound;
	}
};

/* The core's side of an SP DMA (rsp_core.c), in RSP clocks: when the clocks
 * last granted began and how many they were, when the DMA that runs ends, and
 * when the one behind it can start. */
static struct
{
	int64_t began, clocks, until, queued;
	unsigned waits, moved;
} dma;

static void dma_starts(int32_t clocks)
{
	const int64_t at = dma.began + clocks;
	dma.queued = dma.until > at ? dma.until : 0;
	dma.until = std::max(dma.until, at) + 150;
}

static uint32_t dma_status(int32_t clocks)
{
	const int64_t at = dma.began + clocks;
	const uint32_t bits = (at < dma.until ? 4 : 0) | (at < dma.queued ? 8 : 0);
	dma.waits += clocks && bits;
	return bits;
}

static void dma_grant(unsigned clocks)
{
	dma.began += dma.clocks;
	dma.clocks = clocks;
}

/* An access of the CPU, now, that a running DMA has to wait for. */
static void cpu_takes_bus(unsigned clocks)
{
	const int64_t now = dma.began + dma.clocks;
	if (now >= dma.until) return;
	dma.until += clocks;
	if (dma.queued > now) dma.queued += clocks;
	dma.moved++;
}

static void grant(const Engine &engine, unsigned clocks, bool private_first)
{
	if (&engine == &cxd4)
	{
		dma_grant(clocks);
		cxd4_run_slice(clocks);
		return;
	}
	if (private_first)
	{
		dma_grant(clocks);
		const unsigned spent = parallelRSPRunPrivate(clocks);
		dma.clocks = spent;
		clocks -= spent;
	}
	if (clocks)
	{
		dma_grant(clocks);
		parallelRSPRunSliceAhead(clocks);
	}
}

/* What another processor may see without making the RSP settle. */
static Snapshot glimpse()
{
	Snapshot snap = {};
	std::memcpy(snap.registers, regs, sizeof(regs));
	snap.registers[PC] = 0;
	std::memcpy(snap.ram, rdram, sizeof(rdram));
	snap.submits = submissions;
	return snap;
}

/* The word in IMEM of a routine the programs call, which the CPU patches and a
 * DMA from RDRAM 0x800 puts back. */
enum { ROUTINE = 0x3f0 };

static Snapshot look(const Engine &engine)
{
	if (&engine == &parallel)
	{
		static uint32_t before[0x1000 / 4];
		std::memcpy(before, sp_memory, sizeof(before));
		parallelRSPSettle();
		rewinds += std::memcmp(before, sp_memory, sizeof(before)) != 0;
		looks++;
	}
	return capture(engine);
}

static std::vector<Snapshot> follow(const Engine &engine, const Program &program, uint32_t seed, unsigned longest)
{
	Random random = { seed };
	start(engine, program, [] {
		for (unsigned i = 0; i < 0x200; i++) rdram[i] = 0x9e3779b9u * i;
		std::memcpy(rdram + 0x200, imem + ROUTINE, 16);
	});
	dma = { 0, 0, 0, 0, dma.waits, dma.moved };
	std::vector<Snapshot> seen;
	for (unsigned slice = 0; !halted(); slice++)
	{
		if (slice > 200000)
			fail("a program did not end");
		const bool private_first = random(4) == 0;
		grant(engine, 1 + random(longest), private_first);
		seen.push_back(glimpse());
		switch (random(24))
		{
		case 0: case 1:
			seen.push_back(look(engine));
			break;
		case 2: /* DPC_CURRENT and DPC_CLOCK */
			regs[12 + 2 * random(2)] = random(4) * 8;
			break;
		case 3:
			seen.push_back(look(engine));
			sp_memory[random(0x80 / 4)] = random(1u << 24);
			break;
		case 4:
		{
			seen.push_back(look(engine));
			imem[ROUTINE + random(2)] = addiu(T0 + random(8), T0, int(random(9)));
			if (&engine == &parallel) parallelRSPIMEMChanged();
			break;
		}
		case 5: case 6: case 7: case 8:
			/* Not more than a slice, or a DMA would never end. */
			cpu_takes_bus(1 + random(longest));
			break;
		default:
			break;
		}
	}
	seen.push_back(look(engine));
	return seen;
}

static uint32_t jal(unsigned word) { return 0x0c000000u | word; }
static const uint32_t JR_RA = 0x03e00008u;

/* A generated body run `passes` times. Now and then it reads a register a
 * device changes, starts a DMA into DMEM or over the routine, or calls it. */
static Program program_for(unsigned seed, unsigned passes)
{
	enum { PASS = 21, ADDRESS = 2, LENGTH = 3, BITS = 4, WAITED = 5 };
	Random random = { seed * 40503u + 7 };
	Program words = { ori(PASS, 0, passes) };
	const int head = int(words.size());
	for (unsigned part = 0; part < 4; part++)
	{
		/* Branches are relative, so a body can be put anywhere. */
		Generator body = { random(1u << 24), {} };
		body.generate(12 + random(40));
		body.words.pop_back();
		for (uint32_t &word : body.words)
			if ((word & 0xffe0f800u) == mfc0(0, 4) && random(2))
				word = (word & ~0xf800u) | ((random(2) ? 10u : 12u) << 11);
		words.insert(words.end(), body.words.begin(), body.words.end());
		if (random(2))
		{
			const bool to_imem = random(3) == 0;
			words.push_back(ori(ADDRESS, 0, to_imem ? 0x1000 + ROUTINE * 4 : 0x40));
			words.push_back(mtc0(ADDRESS, 0));
			words.push_back(ori(ADDRESS, 0, to_imem ? 0x800 : 0x100));
			words.push_back(mtc0(ADDRESS, 1));
			words.push_back(ori(LENGTH, 0, to_imem ? 15 : 31));
			words.push_back(mtc0(LENGTH, to_imem || random(2) ? 2 : 3));
			/* Waits for room or for the end, as microcode does, and counts
			 * the passes: how long it took is in the registers. */
			if (const unsigned wait = random(3))
			{
				const int loop = int(words.size());
				words.push_back(mfc0(BITS, wait == 1 ? 5 : 6));
				if (random(2)) words.push_back(vadd(5, 1, 2));
				words.push_back(bne(BITS, 0, int(words.size()), loop));
				words.push_back(addiu(WAITED, WAITED, 1));
				words.push_back(mfc0(BITS, 4));
				words.push_back(sw(BITS, 0x48));
			}
		}
		if (random(2))
		{
			words.push_back(jal(ROUTINE));
			words.push_back(NOP);
		}
	}
	words.push_back(addiu(PASS, PASS, -1));
	words.push_back(bne(PASS, 0, int(words.size()), head));
	words.push_back(NOP);
	words.push_back(BREAK);
	if (words.size() > ROUTINE)
		fail("a program is too long");
	words.resize(1024);
	words[ROUTINE] = addiu(T0, T0, 1);
	words[ROUTINE + 1] = vadd(3, 1, 2);
	words[ROUTINE + 2] = JR_RA;
	words[ROUTINE + 3] = sw(T0, 0x40);
	return words;
}

static void compare(const char *what, const Program &program, uint32_t seed, unsigned longest)
{
	const std::vector<Snapshot> want = follow(cxd4, program, seed, longest);
	const std::vector<Snapshot> actual = follow(parallel, program, seed, longest);
	for (size_t i = 0; i < want.size() && i < actual.size(); i++)
		if (std::memcmp(&want[i], &actual[i], sizeof(Snapshot)))
		{
			std::fprintf(stderr, "%s, script %u, slices up to %u: view %zu of %zu\n", what, seed, longest, i, want.size());
			describe(want[i], actual[i]);
			for (unsigned word = 0; word < sizeof(sp_memory) / 4; word++)
				if (want[i].memory[word] != actual[i].memory[word])
					std::fprintf(stderr, "  SP memory %x: %x/%x\n", word * 4, want[i].memory[word], actual[i].memory[word]);
			for (unsigned r = 0; r < 18; r++)
				if (want[i].registers[r] != actual[i].registers[r])
					std::fprintf(stderr, "  register %u: %x/%x\n", r, want[i].registers[r], actual[i].registers[r]);
			fail("running ahead showed");
		}
	if (want.size() != actual.size())
		fail("the engines ended a task in different slices");
}

/* A poll of a register only a device changes: the plugin has read the old
 * value many times ahead of the slice in which it changes. */
static void device_ends_a_poll()
{
	const Program program = {
		mfc0(T0, 10), addiu(T1, T1, 1), sw(T1, 0), beq(T0, 0, 3, 0), NOP, sw(T0, 4), BREAK,
	};
	Snapshot end[2];
	for (const Engine *engine : { &cxd4, &parallel })
	{
		start(*engine, program);
		for (unsigned i = 0; i < 20; i++) grant(*engine, 48, false);
		regs[12] = 0x1000;
		for (unsigned i = 0; i < 20 && !halted(); i++) grant(*engine, 48, false);
		if (!halted())
			fail("a poll missed the change it waits for");
		end[engine == &parallel] = capture(*engine);
	}
	if (std::memcmp(&end[0], &end[1], sizeof(Snapshot)))
	{
		describe(end[0], end[1]);
		fail("a poll ended on another pass");
	}
}

/* A state taken while the plugin is ahead is the state at the last grant, and
 * loading one forgets what was run ahead of another. */
static void states()
{
	const Program program = program_for(99, 200);
	start(parallel, program);
	for (unsigned i = 0; i < 9; i++) grant(parallel, 48, false);
	const Snapshot saved = capture(parallel);
	for (unsigned i = 0; i < 5; i++) grant(parallel, 48, false);
	const Snapshot later = capture(parallel);
	for (unsigned i = 0; i < 3; i++) grant(parallel, 48, false);
	restore(parallel, saved);
	for (unsigned i = 0; i < 5; i++) grant(parallel, 48, false);
	const Snapshot again = capture(parallel);
	restore(cxd4, saved);
	cxd4_run_slice(5 * 48);
	const Snapshot reference = capture(cxd4);
	if (std::memcmp(&later, &again, sizeof(Snapshot)) || std::memcmp(&reference, &again, sizeof(Snapshot)))
		fail("a state loaded while ahead ran on differently");
}

int main()
{
	info.BeforeDma = dma_starts;
	info.DmaStatus = dma_status;
	initiate();
	cxd4_set_stall_timing(1);
	parallelRSPSetStallTiming(1);
	device_ends_a_poll();
	states();
	for (unsigned seed = 1; seed <= 60; seed++)
	{
		char what[32];
		std::snprintf(what, sizeof(what), "program %u", seed);
		const Program program = program_for(seed, 12);
		for (unsigned longest : { 5u, 96u, 700u })
			compare(what, program, seed * 31 + longest, longest);
	}
	std::printf("%u looks, %u of them at an RSP that was ahead in DMEM\n", looks, rewinds);
	if (rewinds < looks / 20)
		fail("the recompiler hardly ever ran ahead");
	std::printf("%u reads found a DMA running, %u times its end moved\n", dma.waits, dma.moved);
	if (dma.waits < 1000 || dma.moved < 100)
		fail("the programs hardly ever waited for a DMA");
	return 0;
}
