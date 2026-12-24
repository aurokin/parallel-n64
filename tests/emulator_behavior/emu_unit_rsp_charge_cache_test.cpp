/* The recompiler's stall-timing charge table (rsp_jit_charge.hpp) against the
 * timing model it remembers (rsp/rsp_timing.h).
 *
 * The table is a memo: what it charges for a block must be what simulating
 * the block gives, on every call. This test runs paraLLEl-RSP four ways on
 * the same programs and budgets:
 *
 *   regions  as the core runs it: compiled regions that pay for each
 *            straight run themselves, from cells the table fills;
 *   table    the dispatcher charging block by block;
 *   rebuild  with the table bypassed, every charge simulating its block;
 *   shadow   the table, each charge checked against a rebuild on the spot
 *            (a difference aborts), together with whether the table's idea
 *            of IMEM is still what IMEM holds.
 *
 * The last three must make the same charges, one for one (pc, branch key,
 * words issued, clocks, pipeline state behind it), and at every budget cut all four
 * register file, DMEM, IMEM, SP registers and pipeline history must equal
 * CXD4's, which charges instruction by instruction and has no table. Every
 * charge is also recomputed here from rsp_timing_account with the model's
 * own per-word memo cleared, so neither memo is in the reference.
 *
 * The programs: generated mixes of every instruction class, the device and
 * delay-slot programs of the stall timing test, private runs, one PC entered
 * with each branch key and many pipeline states, and IMEM changed under a
 * running block by each route (an RSP DMA, a CPU write, a state load) at
 * each place that matters (inside the block, the word behind it, across a
 * group, a code block and the 0xffc wrap), with the old content coming back
 * to find its charges still there, and a state loaded from another moment of
 * the task. Then the same with tables of two entries and two ids, IMEM
 * changing while the ids run out, and the code cache flushing inside the
 * lookup. */
#include <map>
#include <string>

#include "support/rsp_stall_fixture.hpp"

#include "rsp_jit.hpp"
#include "rsp_jit_charge.hpp"

namespace RSP
{
extern JIT::CPU cpu;
}

using RSP::JIT::ChargeRecord;
using RSP::JIT::ChargeStats;

static const unsigned default_limits[3] = { 16384, 16384, 2048 };
static unsigned limits[3] = { 16384, 16384, 2048 };

static std::vector<ChargeRecord> trace;
/* Timings simulated by the table up to and including each charge. */
static std::vector<uint64_t> built;
static unsigned long long total_charges, total_cuts, total_runs;

static ChargeStats stats()
{
	const ChargeStats *live = RSP::cpu.charge_stats();
	if (!live) fail("stall timing is off");
	return *live;
}

/* An empty table with the current limits. The pipeline state stays. */
static void empty_table()
{
	RSP::cpu.set_charge_limits(limits[0], limits[1], limits[2]);
}

static void set_limits(unsigned entries, unsigned states, unsigned windows)
{
	limits[0] = entries;
	limits[1] = states;
	limits[2] = windows;
	empty_table();
}

/* One charge as the model gives it, an instruction at a time, with the
 * model's remembered issue cleared before each. The dispatcher takes the
 * longest run of the block that the budget covers and a private run may
 * issue; when not even the first instruction fits, the clocks pass and
 * nothing issues. */
static void oracle(const ChargeRecord &r)
{
	static rsp_timing model;
	const unsigned pc = r.pc >> 2;
	const uint32_t target = r.branch == 2 ? 4 : 0;
	unsigned credit = r.before, words = 0;

	model.state = r.entry;
	if (credit || model.state.paired)
	{
		for (unsigned i = 0;; i++)
		{
			if (i)
			{
				/* A block is the delay slot alone, or runs to the end of
				 * its group of 16, a branch, an observable instruction or a
				 * read of the DMA bits. */
				rsp_timing_op last;
				rsp_timing_decode(imem[pc + i - 1], &last);
				if (r.branch || (pc + i) % 16 == 0 || (last.flags & (RSP_TIMING_VISIBLE | RSP_TIMING_CLOCK | RSP_TIMING_BRANCH)))
					break;
			}
			const rsp_pipeline_state before = model.state;
			const unsigned had = credit;
			model.cache[pc + i].charge = 0;
			if (rsp_timing_account(&model, imem, (pc + i) << 2, &credit, r.branch != 0, target, r.private_only) !=
			    RSP_TIMING_ISSUE)
			{
				/* Past the first instruction the dispatcher stops clean
				 * and the next charge does the waiting. */
				if (i)
				{
					model.state = before;
					credit = had;
				}
				break;
			}
			words = i + 1;
		}
	}
	if (words != r.words || credit != r.after || std::memcmp(&model.state, &r.state, sizeof(r.state)))
	{
		std::fprintf(stderr, "charge at pc %03x key %u private %u with %u clocks: %u words, %u clocks left; the model "
		                     "gives %u words, %u left\n",
		             r.pc, r.branch, r.private_only, r.before, r.words, r.after, words, credit);
		fail("a charge is not what the timing model gives");
	}
}

static void record(const ChargeRecord &r)
{
	oracle(r);
	trace.push_back(r);
	const ChargeStats now = stats();
	built.push_back(now.blocks_built + now.prefixes_built);
	++total_charges;
}

static const RSP::JIT::ChargeMode modes[] = { RSP::JIT::CHARGE_TABLE, RSP::JIT::CHARGE_REBUILD, RSP::JIT::CHARGE_REGIONS,
                                                RSP::JIT::CHARGE_SHADOW };
static const char *const mode_names[] = { "table", "rebuild", "regions", "shadow" };
/* Regions charge themselves without a record, so for them the cuts are the
 * evidence; the others make the same charges, one for one. */
static const unsigned mode_count = 4, regions = 2;

static void begin(RSP::JIT::ChargeMode mode)
{
	RSP::cpu.set_charge_mode(mode);
	trace.clear();
	built.clear();
	++total_runs;
}

static void same_charges(const char *what, const std::vector<ChargeRecord> &want, const char *mode)
{
	if (want.size() == trace.size() &&
	    (want.empty() || !std::memcmp(want.data(), trace.data(), want.size() * sizeof(ChargeRecord))))
		return;
	size_t i = 0;
	while (i < want.size() && i < trace.size() && !std::memcmp(&want[i], &trace[i], sizeof(ChargeRecord)))
		i++;
	std::fprintf(stderr, "%s: %s made %zu charges, the table %zu; they part at charge %zu\n", what, mode, trace.size(),
	             want.size(), i);
	if (i < want.size() && i < trace.size())
		std::fprintf(stderr, "  table pc %03x key %u words %u clocks %u -> %u; %s pc %03x key %u words %u clocks %u -> %u\n",
		             want[i].pc, want[i].branch, want[i].words, want[i].before, want[i].after, mode, trace[i].pc,
		             trace[i].branch, trace[i].words, trace[i].before, trace[i].after);
	fail("the charge sequences differ");
}

static void same_cut(const char *what, const char *mode, unsigned stride, size_t cut, const Snapshot &want,
                     const Snapshot &actual)
{
	++total_cuts;
	if (!std::memcmp(&want, &actual, sizeof(Snapshot)))
		return;
	std::fprintf(stderr, "%s: %s, stride %u, cut %zu\n", what, mode, stride, cut);
	describe(want, actual);
	fail("paraLLEl-RSP disagrees with CXD4 at a slice boundary");
}

static std::vector<Snapshot> reference_cuts(const Snapshot &initial, unsigned stride)
{
	restore(cxd4, initial);
	std::vector<Snapshot> cuts;
	do
	{
		cxd4_run_slice(stride);
		cuts.push_back(capture(cxd4));
		if (cuts.size() > 20000)
			fail("reference program did not complete");
	} while (!halted());
	return cuts;
}

/* What happens between two slices. */
enum Reload
{
	RUN_ON,    /* nothing */
	LOAD_WARM, /* CXD4's state of that cut is loaded: a state saved under one RSP and loaded under the other */
	LOAD_COLD  /* the same into an instance whose table is empty */
};
static const char *const reload_names[] = { "running on", "loading each cut", "loading each cut into an empty table" };

/* paraLLEl-RSP in every mode from `initial`, cut every `stride` clocks,
 * against CXD4 at each cut and the modes against each other charge by
 * charge. */
static void differential(const char *what, const Snapshot &initial, unsigned stride, bool reloads = true)
{
	const std::vector<Snapshot> expected = reference_cuts(initial, stride);
	for (int reload = RUN_ON; reload <= (reloads ? LOAD_COLD : RUN_ON); reload++)
	{
		std::vector<ChargeRecord> table;
		for (unsigned m = 0; m < mode_count; m++)
		{
			begin(modes[m]);
			empty_table();
			restore(parallel, initial);
			for (size_t i = 0; i < expected.size(); i++)
			{
				if (i && reload != RUN_ON)
				{
					if (reload == LOAD_COLD) empty_table();
					restore(parallel, expected[i - 1]);
				}
				parallelRSPRunSlice(stride);
				char label[96];
				std::snprintf(label, sizeof(label), "%s, %s", mode_names[m], reload_names[reload]);
				same_cut(what, label, stride, i, expected[i], capture(parallel));
			}
			if (m == 0)
				table = trace;
			else if (m != regions)
				same_charges(what, table, mode_names[m]);
		}
	}
}

static const unsigned all_strides[] = { 1, 2, 3, 5, 7, 17, 64, 4096 };

static void differential(const char *what, const Program &program, void (*prepare)() = nullptr)
{
	start(cxd4, program, prepare);
	const Snapshot initial = capture(cxd4);
	for (unsigned stride : all_strides)
		differential(what, initial, stride);
}

static uint32_t j(unsigned word) { return 0x08000000u | (word & 0x3ff); }
static uint32_t jal(unsigned word) { return 0x0c000000u | (word & 0x3ff); }
static uint32_t jr(unsigned rs) { return 0x00000008u | (rs << 21); }
static uint32_t sll(unsigned rd, unsigned rt, unsigned sa) { return (rt << 16) | (rd << 11) | (sa << 6); }
enum { T4 = 12, T5 = 13, T6 = 14, PHASE = 21, RA = 31 };

/* The generator of the stall timing test, with instructions a private run
 * stops before: the semaphore's release and its test-and-set read. */
static Program observable_program(unsigned seed)
{
	Generator generator = { seed * 2246822519u, {} };
	generator.generate(40 + seed % 4 * 20);
	Program &words = generator.words;
	/* Never a delay slot: the generator's branches own the word behind them. */
	for (size_t i = 2; i + 1 < words.size(); i++)
	{
		const uint32_t before = words[i - 1] >> 26;
		const bool after_branch = before == 4 || before == 5;
		const bool is_branch = (words[i] >> 26) == 4 || (words[i] >> 26) == 5;
		/* Nor a loop's counter. */
		const bool counts = ((words[i] >> 16) & 31) == COUNTER;
		if (!after_branch && !is_branch && !counts && generator.next(7) == 0)
			words[i] = generator.next(2) ? mtc0(generator.scalar(), 7) : mfc0(generator.scalar(), 7);
	}
	return words;
}

static void generated()
{
	for (unsigned seed = 1; seed <= 40; seed++)
	{
		Generator generator = { seed * 2654435761u, {} };
		generator.generate(24 + seed % 5 * 24);
		char what[48];
		std::snprintf(what, sizeof(what), "generated program %u", seed);
		differential(what, generator.words);
	}
	for (unsigned seed = 1; seed <= 16; seed++)
	{
		char what[48];
		std::snprintf(what, sizeof(what), "observable program %u", seed);
		differential(what, observable_program(seed));
	}
}

/* The device programs of the stall timing test. */
static void devices()
{
	differential("devices", {
		ori(3, 0, 20), ori(2, 0, 0x400), 0x00600008, mtc0(2, 4), BREAK,
		ori(4, 0, 4), mfc0(5, 7), addiu(4, 4, -1), 0x1c80fffd, mfc0(T0, 4),
		ori(6, 0, 8), mtc0(6, 11), mtc0(0, 8), mtc0(6, 9), ori(6, 0, 4), mtc0(6, 11),
		mtc0(0, 0), mtc0(0, 1), mtc0(0, 2), 0x10000002, BREAK, 0, 0,
	}, [] { rdram[0] = 0x89abcdef; regs[STATUS] = 0x40; });
	differential("overlay", {
		ori(2, 0, 0x1018), mtc0(2, 0), mtc0(0, 1), mtc0(0, 2),
		ori(4, 0, 8), ori(5, 0, 16), BREAK, BREAK,
	}, [] { rdram[0] = addiu(4, 4, 1); rdram[1] = BREAK; });
	differential("branch in a delay slot", {
		0x08000004, 0x0c000006, BREAK, BREAK,
		ori(2, 0, 19), BREAK, sw(2, 0), BREAK,
	});
	differential("conditional branch in a delay slot", {
		0x08000004, 0x10000004, BREAK, BREAK,
		ori(2, 0, 19), BREAK, sw(2, 0), BREAK,
	});
	differential("pair ahead of patched code", {
		ori(2, 0, 0x1018), mtc0(2, 0), mtc0(0, 1), vadd(3, 1, 2),
		mtc0(0, 2), vadd(4, 3, 3), BREAK, BREAK,
	}, [] { rdram[0] = addiu(4, 4, 1); rdram[1] = BREAK; });
	differential("boot wait", {
		ori(5, 0, 40), bltz(5, 1, 5), mfc0(3, 7), bne(3, 0, 3, 1), addi(5, 5, -1), BREAK,
	}, [] { regs[SEMAPHORE] = 1; });
}

/* Private runs between ordinary slices. A private run stops before an
 * observable instruction having spent the clocks it waits, so CXD4 given the
 * clocks both spent is at the same place. */
static void private_runs()
{
	for (unsigned seed = 1; seed <= 24; seed++)
	{
		const Program program = observable_program(seed);
		char what[48];
		std::snprintf(what, sizeof(what), "private runs, program %u", seed);
		std::vector<ChargeRecord> table;
		std::vector<unsigned> table_spent;
		for (unsigned m = 0; m < mode_count; m++)
		{
			begin(modes[m]);
			empty_table();
			start(parallel, program);
			Snapshot before = capture(parallel);
			std::vector<unsigned> spent;
			uint32_t lcg = seed * 40503u;
			for (unsigned step = 0; !halted(); step++)
			{
				if (step > 20000) fail("private-run program did not complete");
				lcg = lcg * 1664525u + 1013904223u;
				const unsigned private_max = (lcg >> 8) % 23;
				const unsigned ordinary = (lcg >> 20) % 5;
				const unsigned used = parallelRSPRunPrivate(private_max);
				if (used > private_max) fail("a private run overspent");
				if (ordinary) parallelRSPRunSlice(ordinary);
				spent.push_back(used);
				const Snapshot jit = capture(parallel);
				restore(cxd4, before);
				if (used + ordinary) cxd4_run_slice(used + ordinary);
				same_cut(what, mode_names[m], private_max, step, capture(cxd4), jit);
				restore(parallel, jit);
				before = jit;
			}
			if (m == 0)
			{
				table = trace;
				table_spent = spent;
			}
			else
			{
				if (m != regions) same_charges(what, table, mode_names[m]);
				if (spent != table_spent) fail("private runs spent different clocks in another mode");
			}
		}
	}
}

/* One PC entered with each branch key and with many pipeline states. The
 * word at SLOT is reached straight from a jump (key 0) and as the delay slot
 * of a JR to an 8-byte aligned target (key 1) and to one that is not (key
 * 2), each with a different instruction issued just before. */
static void aliasing()
{
	enum { JUMP = 8, SLOT = 9, EVEN = 12, ODD = 15, START = 20 };
	const uint32_t history[] = { NOP, lw(T0, 0), mfc0(T0, 4), lqv(3, 0), vadd(3, 1, 2), mtc2(T0, 3) };
	for (uint32_t reader : { addu(T1, T0, T0), vadd(5, 3, 3), sw(T0, 0x40) })
	{
		Program program(START, NOP);
		program[0] = j(START);
		program[JUMP] = jr(T3);
		program[SLOT] = reader;
		program[SLOT + 1] = jr(RA);
		program[EVEN] = jr(RA);
		program[ODD] = jr(RA);
		program.push_back(ori(COUNTER, 0, 3));
		const int head = int(program.size());
		for (uint32_t earlier : history)
		{
			program.push_back(jal(SLOT));
			program.push_back(earlier);
			program.push_back(ori(T3, 0, EVEN * 4));
			program.push_back(jal(JUMP));
			program.push_back(earlier);
			program.push_back(ori(T3, 0, ODD * 4));
			program.push_back(jal(JUMP));
			program.push_back(earlier);
		}
		program.push_back(addiu(COUNTER, COUNTER, -1));
		program.push_back(bne(COUNTER, 0, int(program.size()), head));
		program.push_back(NOP);
		program.push_back(BREAK);
		differential("one PC, every key and many states", program);

		/* The last run was the shadow at the widest stride: what it saw at SLOT. */
		unsigned keys = 0;
		std::map<std::string, int> states;
		for (const ChargeRecord &r : trace)
			if (r.pc == SLOT * 4 && r.words)
			{
				keys |= 1u << r.branch;
				states[std::string(reinterpret_cast<const char *>(&r.entry), sizeof(r.entry))]++;
			}
		if (keys != 7 || states.size() < 6)
		{
			std::fprintf(stderr, "keys %x, %zu entry states\n", keys, states.size());
			fail("the aliasing program did not enter one PC with every key and six states");
		}
	}
}

/* IMEM changing under a running block.
 *
 * A loop runs through the word at `at` (`runs_through`), or ends its block
 * on an MTC0 just before it, so that the word only decides whether that
 * MTC0 issues as half of a pair. The word starts as `first`, becomes
 * `second`, and goes back to `first`, each time between two rounds of the
 * loop, by one of three routes. */
enum Route { RSP_DMA, CPU_WRITE, STATE_LOAD };
static const char *const route_names[] = { "RSP DMA", "CPU write", "state load" };

struct Site
{
	const char *place;
	unsigned at;
	bool runs_through;
	/* NOPs between the loop's head and the instructions around the word. */
	unsigned lead = 0;
};

enum { DRIVER = 512, ROUND = DRIVER + 1, NEXT = DRIVER + 4, DMA = DRIVER + 12, PASSES = 6 };

static uint32_t image[1024];
static uint32_t site_rdram[4];

static void load_image()
{
	std::memcpy(imem, image, sizeof(image));
	std::memcpy(rdram, site_rdram, sizeof(site_rdram));
	regs[PC] = DRIVER * 4;
}

static void build_image(const Site &site, Route route, uint32_t first, uint32_t second)
{
	const auto at = [&site](int offset) -> uint32_t & { return image[(site.at + 1024 + offset) & 1023]; };
	const unsigned loop = (site.at + 1024 - 3 - site.lead) & 1023;

	std::memset(image, 0, sizeof(image));
	at(-3) = lw(T0, 0);
	/* Behind a region the VADD has to be free to pair with the word. */
	at(-2) = site.lead ? vadd(5, 1, 2) : site.runs_through ? addu(T1, T0, T0) : ori(T1, 0, 3);
	at(-1) = site.runs_through ? vadd(3, 1, 2) : mtc0(0, 7);
	at(0) = first;
	at(1) = addiu(COUNTER, COUNTER, -1);
	at(2) = bne(COUNTER, 0, 2, -3 - int(site.lead));
	at(3) = sw(T1, 0x40);
	at(4) = route == RSP_DMA ? j(NEXT) : BREAK;

	uint32_t *control = image + DRIVER;
	control[0] = ori(PHASE, 0, 0);
	control[1] = ori(COUNTER, 0, PASSES); /* ROUND */
	control[2] = j(loop);
	control[4] = ori(T3, 0, 2); /* NEXT: the word's next content, or done */
	control[5] = beq(PHASE, T3, 5, 16);
	control[7] = sll(T4, PHASE, 3);
	control[8] = ori(T5, 0, 0x1000 | ((site.at * 4) & 0xff8));
	control[9] = mtc0(T5, 0);
	control[10] = mtc0(T4, 1);
	control[11] = ori(T6, 0, 7);
	control[12] = mtc0(T6, 2); /* DMA: eight bytes over the word and the one behind it */
	control[13] = addiu(PHASE, PHASE, 1);
	control[14] = j(ROUND);
	control[16] = BREAK;

	site_rdram[0] = second;
	site_rdram[1] = at(1);
	site_rdram[2] = first;
	site_rdram[3] = at(1);
}

/* Trace index at which each later round of the loop starts. */
static std::vector<size_t> round_starts;

static std::vector<Snapshot> drive(const Engine &engine, const Site &site, Route route, unsigned stride, uint32_t first,
                                   uint32_t second)
{
	std::vector<Snapshot> cuts;
	round_starts.clear();
	start(engine, {}, load_image);
	for (unsigned round = 0;; round++)
	{
		do
		{
			engine.run(stride);
			cuts.push_back(capture(engine));
			if (cuts.size() > 20000) fail("a site program did not complete");
		} while (!halted());
		if (route == RSP_DMA || round == 2)
			return cuts;

		/* The loop has ended on its BREAK. Change the word and start the
		 * next round. */
		const uint32_t word = round == 0 ? second : first;
		if (route == CPU_WRITE)
		{
			imem[site.at] = word;
			if (&engine == &parallel) parallelRSPIMEMChanged();
			regs[STATUS] &= ~3u;
			regs[PC] = ROUND * 4;
		}
		else
		{
			Snapshot loaded = cuts.back();
			loaded.memory[0x1000 / 4 + site.at] = word;
			loaded.registers[STATUS] &= ~3u;
			loaded.registers[PC] = ROUND * 4;
			restore(engine, loaded);
		}
		round_starts.push_back(trace.size());
	}
}

/* Charges of the third round, when the first content is back: its timings
 * are all in the table, so none is simulated again. */
static void content_returned(const Site &site, Route route)
{
	size_t from, to = trace.size();
	if (route == RSP_DMA)
	{
		/* From the second DMA to the control code's look at the phase. */
		unsigned dmas = 0;
		for (from = 0; from < trace.size(); from++)
			if (trace[from].pc <= DMA * 4 && trace[from].pc + 4 * trace[from].words > DMA * 4 && ++dmas == 2)
				break;
		for (to = from + 1; to < trace.size() && trace[to].pc != NEXT * 4; to++)
		{
		}
		if (from == trace.size() || to == trace.size()) fail("a DMA site did not run its three rounds");
	}
	else
	{
		if (round_starts.size() != 2) fail("a site did not run its three rounds");
		from = round_starts[1] - 1;
	}
	if (to - from < 2 * PASSES) fail("the third round of a site is missing from the trace");
	if (built[to - 1] != built[from])
	{
		std::fprintf(stderr, "%s at %s: %llu timings simulated again when the first content came back\n",
		             route_names[route], site.place, (unsigned long long)(built[to - 1] - built[from]));
		fail("content that returned did not find its charges");
	}
}

/* Window-table resets seen by the table runs of changing_sites. */
static uint64_t site_window_resets;

/* Every site by every route. `returns` also asks that the first content,
 * when it comes back, finds its charges (tables of the default size only). */
static void changing_sites(bool returns)
{
	static const Site sites[] = {
		{ "inside the block", 328, true },
		{ "the next group's first word", 112, true },
		{ "the next code block's first word", 192, true },
		{ "word 0 behind 0xffc", 0, true },
		{ "the word behind the block", 486, false },
		{ "the word behind the block, in the next group", 144, false },
		{ "the word behind the block, in the next code block", 320, false },
		{ "the word behind the block, across the wrap", 0, false },
		/* From two code blocks back a region ends just before this one. */
		{ "the word behind a region", 176, true, 70 },
	};
	for (const Site &site : sites)
		for (int route = RSP_DMA; route <= STATE_LOAD; route++)
		{
			/* A scalar instruction pairs with the VADD before it; a vector
			 * one waits for its result instead. Behind an MTC0 it is the
			 * vector instruction that pairs. */
			const uint32_t scalar = ori(T2, 0, 5), vector = site.runs_through ? vadd(4, 3, 3) : vadd(4, 1, 1);
			const uint32_t first = site.runs_through ? scalar : vector, second = site.runs_through ? vector : scalar;
			char what[112];
			std::snprintf(what, sizeof(what), "%s, %s", route_names[route], site.place);
			build_image(site, Route(route), first, second);
			/* 64 pays for whole runs inside a region and still cuts the round,
			 * which shows a run charged for the content before. */
			for (unsigned stride : { 1u, 3u, 17u, 64u, 4096u })
			{
				trace.clear();
				const std::vector<Snapshot> expected = drive(cxd4, site, Route(route), stride, first, second);
				std::vector<ChargeRecord> table;
				for (unsigned m = 0; m < mode_count; m++)
				{
					begin(modes[m]);
					empty_table();
					const std::vector<Snapshot> actual = drive(parallel, site, Route(route), stride, first, second);
					if (actual.size() != expected.size())
						fail("a site program took a different number of slices under paraLLEl-RSP");
					for (size_t i = 0; i < expected.size(); i++)
						same_cut(what, mode_names[m], stride, i, expected[i], actual[i]);
					if (m == 0)
					{
						table = trace;
						site_window_resets += stats().window_resets;
						if (returns && stride == 4096) content_returned(site, Route(route));
					}
					else if (m != regions)
						same_charges(what, table, mode_names[m]);
				}
			}
		}
}

static void invalidation()
{
	changing_sites(true);
}

/* Programs with calls, returns through a register and loops around them, in
 * slices of every length mixed: control enters regions at all their heads,
 * with every state the cuts leave. Only the regions against CXD4. */
static void region_programs(unsigned first, unsigned count)
{
	enum { OUTER = COUNTER + 1 };
	uint64_t runs = 0, charges = 0, filled = 0, compiled = 0;
	for (unsigned seed = first; seed < first + count; seed++)
	{
		Generator generator = { seed * 2654435761u, {} };
		Program program = { j(0), NOP };
		Program high;
		std::vector<int> routines;
		for (unsigned n = 1 + generator.next(3); n; n--)
		{
			routines.push_back(int(program.size()));
			generator.words.clear();
			generator.generate(3 + generator.next(60));
			generator.words.pop_back();
			for (unsigned m = generator.next(4); m; m--)
				generator.words.push_back(generator.next(2) ? generator.plain() : mtc0(4, 0));
			/* The generated branches are relative. */
			program.insert(program.end(), generator.words.begin(), generator.words.end());
			program.push_back(jr(RA));
			program.push_back(generator.plain());
		}
		/* A third of the programs have their routines against the end of
		 * IMEM, where the last region stops short of the last word. */
		if (seed % 3 == 0)
		{
			const int base = int(1024 - program.size() + 2 - generator.next(3));
			high.assign(program.begin() + 2, program.end());
			program.resize(2);
			for (int &routine : routines) routine += base - 2;
		}
		const int main = int(program.size());
		program[0] = j(main);
		program.push_back(ori(OUTER, 0, 3 + generator.next(4)));
		const int head = int(program.size());
		for (unsigned n = 1 + generator.next(4); n; n--)
		{
			generator.words.clear();
			generator.generate(1 + generator.next(40));
			generator.words.pop_back();
			program.insert(program.end(), generator.words.begin(), generator.words.end());
			/* Half the time a branch goes round the call, so that one region
			 * holds the call and what it returns to, a waiting loop: code
			 * nothing in the region leads to. */
			const bool round = generator.next(2) != 0;
			size_t around = 0;
			if (round)
			{
				around = program.size();
				program.push_back(NOP);
				program.push_back(generator.plain());
			}
			/* Or into the middle of the routine, at a group of 16: there a
			 * region of the whole routine has a head that no branch of its
			 * own leads to, and the registers hold what the code before it
			 * would not have left. */
			const unsigned which = generator.next(unsigned(routines.size()));
			const int next = which + 1 < routines.size() ? routines[which + 1] :
			                 high.empty() ? main : routines[0] + int(high.size());
			const int middle = (routines[which] + 16) & ~15;
			const bool inside = middle < next - 2 && generator.next(2);
			if (inside) program.push_back(ori(COUNTER, 0, 2));
			program.push_back(jal(inside ? middle : routines[which]));
			program.push_back(generator.plain());
			if (round)
			{
				const int wait = int(program.size());
				program.push_back(mfc0(COUNTER, 6));
				program.push_back(generator.plain());
				program.push_back(bne(COUNTER, 0, wait + 2, wait));
				program.push_back(NOP);
				program[around] = beq(generator.scalar(), generator.scalar(), int(around), int(program.size()));
			}
		}
		program.push_back(addiu(OUTER, OUTER, -1));
		program.push_back(bne(OUTER, 0, int(program.size()), head));
		program.push_back(generator.plain());
		program.push_back(BREAK);
		if (!high.empty())
		{
			if (int(program.size()) > routines[0]) fail("a region program does not fit IMEM");
			program.resize(routines[0], NOP);
			program.insert(program.end(), high.begin(), high.end());
		}

		start(cxd4, program);
		Snapshot now = capture(cxd4);
		begin(RSP::JIT::CHARGE_REGIONS);
		if (seed % 4 == 0) empty_table();
		restore(parallel, now);
		char what[48];
		std::snprintf(what, sizeof(what), "region program %u", seed);
		for (unsigned cut = 0; !halted(); cut++)
		{
			static const unsigned bounds[] = { 4, 30, 100, 600 };
			const unsigned slice = 1 + generator.next(bounds[generator.next(4)]);
			if (cut > 20000) fail("region program did not complete");
			/* Every third one a private run, which stops before what another
			 * processor can observe; CXD4 gets the clocks it spent, and the
			 * ordinary slice that follows has to get past it. */
			unsigned spent = slice;
			if (cut % 3 == 1)
			{
				spent = parallelRSPRunPrivate(slice);
				if (spent > slice) fail("a private run overspent");
			}
			else
				parallelRSPRunSlice(slice);
			const Snapshot jit = capture(parallel);
			restore(cxd4, now);
			if (spent) cxd4_run_slice(spent);
			now = capture(cxd4);
			same_cut(what, "regions", slice, cut, now, jit);
			restore(parallel, now);
		}
		runs += stats().region_runs;
		filled += stats().cells_filled;
		compiled += stats().regions_compiled;
		charges += trace.size();
	}
	std::printf("region programs: %llu region runs, %llu cells filled, %llu regions compiled, %llu charges by the dispatcher\n",
	            (unsigned long long)runs, (unsigned long long)filled, (unsigned long long)compiled,
	            (unsigned long long)charges);
	if (!runs) fail("no region ever ran");
}

/* Loops that wait for a device, with an instruction another processor can see
 * right behind them, or in the delay slot itself. A private run stops before
 * that one, and on no other turn: as long as the loop goes round, compiled
 * code pays for it. */
static void waiting_loops()
{
	static const struct
	{
		const char *what;
		Program program;
		bool waits; /* a private run goes round until its clocks are spent */
	} loops[] = {
		{ "BEQ, MTC0 behind it", { mfc0(T0, 10), lw(T1, 0), beq(T0, 0, 2, 0), NOP, mtc0(T1, 7), BREAK }, true },
		{ "BEQ, BREAK behind it", { mfc0(T0, 10), beq(T0, 0, 1, 0), addiu(T2, T2, 1), BREAK }, true },
		{ "BEQ, MTC0 in its slot", { mfc0(T0, 10), beq(T0, 0, 1, 0), mtc0(T1, 7), BREAK }, false },
		{ "J, MTC0 behind it", { mfc0(T0, 10), bne(T0, 0, 1, 5), addiu(T2, T2, 1), j(0), NOP, mtc0(T1, 7), BREAK }, true },
		{ "J, MTC0 in its slot", { mfc0(T0, 10), bne(T0, 0, 1, 5), addiu(T2, T2, 1), j(0), mtc0(T1, 7), BREAK }, false },
		/* A DMA into unused IMEM ends the region behind the slot, so the slot
		 * must not have paid for the run at the loop's start. The branch in
		 * between makes that a run of its own, which a slot may pay for. */
		{ "BEQ, DMA into IMEM in its slot",
		  { ori(T1, 0, 0x1800), mtc0(T1, 0), mtc0(0, 1), mfc0(T0, 10), bne(T0, 0, 4, 9), NOP, addiu(T2, T2, 1),
		    beq(0, 0, 7, 3), mtc0(0, 2), BREAK }, false },
		{ "JR, MTC0 behind it", { mfc0(T0, 10), bne(T0, 0, 1, 5), addiu(T2, T2, 1), jr(0), NOP, mtc0(T1, 7), BREAK }, true },
	};
	for (const auto &loop : loops)
	{
		begin(RSP::JIT::CHARGE_REGIONS);
		empty_table();
		start(cxd4, loop.program);
		Snapshot now = capture(cxd4);
		restore(parallel, now);
		for (unsigned cut = 0; !halted(); cut++)
		{
			if (cut > 200) fail("a waiting loop did not end");
			const unsigned slice = cut == 20 ? 2048 : 1 + cut * 37 % 90;
			const bool private_run = cut % 2 == 0;
			const uint64_t entered = stats().region_runs, charged = trace.size();
			unsigned spent = slice;
			if (private_run)
				spent = parallelRSPRunPrivate(slice);
			else
				parallelRSPRunSlice(slice);
			const Snapshot jit = capture(parallel);
			/* CXD4 gets the clocks a private run spent, so comparing would not
			 * show an instruction issued too early. These loops have one on
			 * every turn. */
			if (private_run && !loop.waits && spent > 40)
				fail("a private run went past an MTC0 in a delay slot");
			if (cut == 20 && loop.waits)
			{
				if (spent != slice) fail("a private run left a loop that waits");
				if (stats().region_runs - entered > 8 || trace.size() - charged > 8)
				{
					std::fprintf(stderr, "%s: %llu region runs and %llu charges by the dispatcher in %u clocks\n", loop.what,
					             (unsigned long long)(stats().region_runs - entered),
					             (unsigned long long)(trace.size() - charged), slice);
					fail("a waiting loop leaves compiled code on its turns");
				}
			}
			restore(cxd4, now);
			if (spent) cxd4_run_slice(spent);
			now = capture(cxd4);
			same_cut(loop.what, "regions", slice, cut, now, jit);
			if (cut == 40) now.registers[12] = 0x1000; /* DPC_CURRENT */
			restore(parallel, now);
		}
	}
}

/* A state loaded from another moment of the same task, as a rewind loads
 * it: the pipeline history the table last left is not the one that goes on,
 * and the table is not emptied in between. */
static void rewinds()
{
	for (unsigned seed = 1; seed <= 16; seed++)
	{
		Generator generator = { seed * 2654435761u, {} };
		generator.generate(48 + seed % 3 * 24);
		start(cxd4, generator.words);
		const Snapshot initial = capture(cxd4);
		for (unsigned stride : { 1u, 5u, 64u })
		{
			const std::vector<Snapshot> expected = reference_cuts(initial, stride);
			std::vector<ChargeRecord> table;
			for (unsigned m = 0; m < mode_count; m++)
			{
				begin(modes[m]);
				empty_table();
				restore(parallel, initial);
				uint32_t lcg = seed * 69069u + stride;
				unsigned jumps = 0;
				for (size_t i = 0; i < expected.size(); i++)
				{
					parallelRSPRunSlice(stride);
					same_cut("rewind", mode_names[m], stride, i, expected[i], capture(parallel));
					lcg = lcg * 1664525u + 1013904223u;
					if (jumps < 64 && expected.size() > 1 && (lcg >> 8) % 4 == 0)
					{
						/* On from any cut but the last, where the task has ended. */
						i = (lcg >> 12) % (expected.size() - 1);
						restore(parallel, expected[i]);
						jumps++;
					}
				}
				if (m == 0)
					table = trace;
				else if (m != regions)
					same_charges("rewind", table, mode_names[m]);
			}
		}
	}
}

/* One block cut at every length from the same state, as slice budgets cut
 * it: the block and its fifteen prefixes are sixteen entries that differ
 * only in the prefix part of the key. A table with room for thousands keeps
 * them all, so going over the same cuts again simulates nothing. */
static void cuts_of_one_block()
{
	Program program;
	for (unsigned i = 0; i < 15; i++)
		program.push_back(ori(T0 + i % 4, 0, i + 1));
	program.push_back(BREAK);
	start(cxd4, program);
	const Snapshot initial = capture(cxd4);

	begin(RSP::JIT::CHARGE_TABLE);
	empty_table();
	uint64_t first = 0;
	for (unsigned pass = 0; pass < 2; pass++)
	{
		for (unsigned budget = 1; budget <= 15; budget++)
		{
			restore(parallel, initial);
			parallelRSPRunSlice(budget);
		}
		const ChargeStats now = stats();
		if (pass == 0)
		{
			first = now.blocks_built + now.prefixes_built;
			if (now.prefixes_built < 12)
				fail("the budgets did not cut the block at enough lengths");
		}
		else if (now.blocks_built + now.prefixes_built != first || now.evictions)
			fail("cuts of one block pushed each other out of a table with room");
	}
}

/* Tables too small for any program: entries are pushed out and the ids run
 * out all the time, and every charge is still the model's. */
static void tiny_tables()
{
	static const unsigned sizes[][3] = { { 2, 4, 4 }, { 2, 2, 1 }, { 16, 3, 2 } };
	ChargeStats sum = {};
	for (const unsigned *size : sizes)
	{
		set_limits(size[0], size[1], size[2]);
		for (unsigned seed = 1; seed <= 12; seed++)
		{
			const Program program = seed % 2 ? observable_program(seed) : [seed] {
				Generator generator = { seed * 2654435761u, {} };
				generator.generate(24 + seed % 5 * 24);
				return generator.words;
			}();
			start(cxd4, program);
			const Snapshot initial = capture(cxd4);
			for (unsigned stride : { 1u, 5u, 64u })
			{
				const std::vector<Snapshot> expected = reference_cuts(initial, stride);
				std::vector<ChargeRecord> table;
				for (unsigned m = 0; m < mode_count; m++)
				{
					begin(modes[m]);
					empty_table();
					restore(parallel, initial);
					for (size_t i = 0; i < expected.size(); i++)
					{
						parallelRSPRunSlice(stride);
						same_cut("tiny tables", mode_names[m], stride, i, expected[i], capture(parallel));
					}
					if (m == 0)
					{
						table = trace;
						const ChargeStats now = stats();
						sum.evictions += now.evictions;
						sum.state_resets += now.state_resets;
						sum.window_resets += now.window_resets;
					}
					else if (m != regions)
						same_charges("tiny tables", table, mode_names[m]);
				}
			}
		}
	}
	if (!sum.evictions || !sum.state_resets || !sum.window_resets)
		fail("the tiny tables never overflowed");

	/* IMEM changing while the window ids run out, with room for every
	 * entry: an id handed out a second time must not find what was
	 * remembered under it the first time. */
	static const unsigned few_windows[][3] = { { 16384, 16384, 1 }, { 16384, 16384, 2 }, { 64, 4, 2 } };
	site_window_resets = 0;
	for (const unsigned *size : few_windows)
	{
		set_limits(size[0], size[1], size[2]);
		changing_sites(false);
	}
	if (!site_window_resets)
		fail("the window ids never ran out under changing IMEM");
	set_limits(default_limits[0], default_limits[1], default_limits[2]);
}

/* The code cache limit so low that the lookup which fills an entry's code
 * pointer flushes all compiled code, and the table with it, first. */
static void flushes()
{
	uint64_t resets = 0;
	for (size_t limit : { size_t(0), size_t(2048) })
	{
		RSP::cpu.set_code_cache_limit(limit);
		for (unsigned seed = 1; seed <= (limit ? 12u : 4u); seed++)
		{
			const Program program = observable_program(seed + 20);
			start(cxd4, program);
			const Snapshot initial = capture(cxd4);
			for (unsigned stride : { 3u, 64u })
			{
				differential("flush inside the lookup", initial, stride, false);
				resets += stats().code_resets;
			}
		}
	}
	RSP::cpu.set_code_cache_limit(size_t(64) << 20);
	if (!resets) fail("the code cache never flushed");
}

/* An id is a name for the bytes: equal ids exactly when the records are
 * equal, whatever was interned in between; a full table says so. */
static void id_exactness()
{
	struct Record { uint32_t words[17]; };
	const unsigned capacity = 300;
	RSP::JIT::IdTable<Record> table(capacity);
	std::map<std::string, unsigned> known;
	uint32_t lcg = 12345;
	const auto next = [&lcg] { lcg = lcg * 1664525u + 1013904223u; return lcg >> 8; };
	std::vector<Record> seen;
	for (unsigned round = 0; round < 3; round++)
	{
		for (unsigned i = 0; i < 4000; i++)
		{
			Record record = {};
			const unsigned kind = next() % 4;
			if (kind == 0 || seen.empty())
				for (uint32_t &word : record.words) word = next() % 3 ? 0 : next();
			else
			{
				/* One seen before, as it was or one bit away. */
				record = seen[next() % seen.size()];
				if (kind == 2) record.words[next() % 17] ^= 1u << (next() % 32);
			}
			const std::string bytes(reinterpret_cast<const char *>(&record), sizeof(record));
			const auto found = known.find(bytes);
			const unsigned id = table.intern(record);
			if (found != known.end() ? id != found->second : (id ? id != known.size() + 1 : known.size() != capacity))
				fail("an id does not name exactly one record");
			if (id && std::memcmp(&table[id], &record, sizeof(record)))
				fail("an id gives back other bytes");
			if (id) known[bytes] = id;
			if (seen.size() < 600) seen.push_back(record);
		}
		if (known.size() != capacity || table.size() != capacity)
			fail("the id table did not fill");
		table.clear();
		known.clear();
	}

	/* Pipeline states and IMEM windows as the charge table interns them. */
	RSP::JIT::IdTable<rsp_pipeline_state> states(16);
	rsp_pipeline_state idle = {}, loaded = {}, paired = {};
	loaded.gpr_write[0] = 1u << 8;
	paired.paired = 1;
	const unsigned a = states.intern(idle), b = states.intern(loaded), c = states.intern(paired);
	if (!a || !b || !c || a == b || b == c || a == c || states.intern(idle) != a || states.intern(paired) != c)
		fail("pipeline states do not get exact ids");
}

/* Without arguments the test; with FIRST COUNT that many region programs. */
int main(int argc, char **argv)
{
	initiate();
	cxd4_set_stall_timing(1);
	parallelRSPSetStallTiming(1);
	RSP::cpu.set_charge_trace(record);

	if (argc == 3)
	{
		region_programs(unsigned(std::strtoul(argv[1], nullptr, 10)), unsigned(std::strtoul(argv[2], nullptr, 10)));
		return 0;
	}

	id_exactness();
	region_programs(1, 300);
	waiting_loops();
	generated();
	devices();
	private_runs();
	aliasing();
	invalidation();
	rewinds();
	cuts_of_one_block();
	tiny_tables();
	flushes();
	std::printf("charge table: %llu runs, %llu charges checked against the model, %llu cuts checked against CXD4\n",
	            total_runs, total_charges, total_cuts);
	return 0;
}
