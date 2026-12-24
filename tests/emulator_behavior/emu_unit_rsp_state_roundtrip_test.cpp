/* A task that yields mid-program and is resumed from the exported register
 * file (rsp/rsp_state.h) ends exactly as the same task run without the
 * interruption: under CXD4, under paraLLEl-RSP, and when the state moves from
 * one RSP to the other. The program leaves values in the scalar and vector
 * registers, all three accumulator slices, VCO/VCC/VCE and the divide latches
 * before the yield and reads every one of them afterwards; it also polls
 * SP_STATUS again after the resume, so a lost SP_STATUS timeout changes
 * where it yields next. */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "m64p_plugin.h"
#include "plugin/plugin.h"
#include "rsp/rsp_state.h"
#include "support/rsp_dpc_stub.h"

extern "C"
{
unsigned int cxd4DoRspCycles(unsigned int cycles);
void cxd4_run_slice(unsigned instructions);
void parallelRSPRunSlice(unsigned instructions);
unsigned parallelRSPRunPrivate(unsigned instructions);
void parallelRSPIMEMChanged(void);
void cxd4InitiateRSP(RSP_INFO info, unsigned int *cycle_count);
int cxd4GetState(struct rsp_arch_state *state);
void cxd4SetState(const struct rsp_arch_state *state);
unsigned int parallelRSPDoRspCycles(unsigned int cycles);
void parallelRSPInitiateRSP(RSP_INFO info, unsigned int *cycle_count);
int parallelRSPGetState(struct rsp_arch_state *state);
void parallelRSPSetState(const struct rsp_arch_state *state);

/* CXD4 links against these core symbols. */
m64p_rom_header ROM_HEADER;
void DebugMessage(int, const char *, ...) {}
}

/* rsp_state.c's trailer functions read the active plugin table. */
rsp_plugin_functions rsp;

struct Plugin
{
	const char *name;
	unsigned int (*run)(unsigned int);
	int (*get)(struct rsp_arch_state *);
	void (*set)(const struct rsp_arch_state *);
	void (*initiate)(RSP_INFO, unsigned int *);
};

static const Plugin cxd4 = { "cxd4", cxd4DoRspCycles, cxd4GetState, cxd4SetState, cxd4InitiateRSP };
static const Plugin parallel = { "parallel", parallelRSPDoRspCycles, parallelRSPGetState, parallelRSPSetState,
	                             parallelRSPInitiateRSP };
static RSP_INFO info;

alignas(16) static uint32_t sp_memory[0x2000 / 4];
alignas(16) static uint32_t rdram[0x1000 / 4];
static uint32_t regs[32];

static unsigned submissions;
static void check_interrupts(void) {}
static void write_dpc(uint32_t reg, uint32_t value) { submissions += rsp_dpc_stub_write(&info, reg, value); }

static void fail(const char *what)
{
	std::fprintf(stderr, "%s\n", what);
	std::exit(1);
}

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
	info.WriteDpc = write_dpc;
	cxd4InitiateRSP(info, nullptr);
	parallelRSPInitiateRSP(info, nullptr);
}

enum { STATUS = 4, PC = 8 };

static uint32_t cop2(unsigned funct, unsigned vd, unsigned vs, unsigned vt, unsigned e)
{
	return 0x4a000000u | (e << 21) | (vt << 16) | (vs << 11) | (vd << 6) | funct;
}
static uint32_t lqv(unsigned vt, unsigned offset) { return 0xc8000000u | (vt << 16) | (4u << 11) | offset; }
static uint32_t sqv(unsigned vt, unsigned offset) { return 0xe8000000u | (vt << 16) | (4u << 11) | offset; }
static uint32_t sw(unsigned rt, unsigned offset) { return 0xac000000u | (rt << 16) | offset; }
static uint32_t ori(unsigned rt, unsigned rs, unsigned imm) { return 0x34000000u | (rs << 21) | (rt << 16) | imm; }
static uint32_t addiu(unsigned rt, unsigned rs, int imm) { return 0x24000000u | (rs << 21) | (rt << 16) | uint16_t(imm); }
static uint32_t cfc2(unsigned rt, unsigned rd) { return 0x48400000u | (rt << 16) | (rd << 11); }
static const uint32_t MFC0_STATUS_T0 = 0x40082000u;

/* The program, loaded at IMEM 0; inputs at DMEM 0x000/0x010, results from 0x100. */
static void load(void)
{
	std::memset(sp_memory, 0, sizeof(sp_memory));
	static const uint16_t a[8] = { 0x7fff, 0x8000, 0x1234, 0xfedc, 0x0001, 0xffff, 0x4000, 0x0100 };
	static const uint16_t b[8] = { 0x7fff, 0x0002, 0x8765, 0x0123, 0xffff, 0xffff, 0xc000, 0x00ff };
	/* DMEM holds big-endian halfwords inside host-order words. */
	for (unsigned i = 0; i < 8; i += 2)
	{
		sp_memory[i / 2] = (uint32_t(a[i]) << 16) | a[i + 1];
		sp_memory[4 + i / 2] = (uint32_t(b[i]) << 16) | b[i + 1];
	}
	const uint32_t program[] = {
		lqv(1, 0), lqv(2, 1),
		cop2(0x07, 3, 1, 2, 0),  /* VMUDH v3, v1, v2: all accumulator slices */
		cop2(0x0f, 4, 1, 2, 0),  /* VMADH v4 */
		cop2(0x14, 5, 1, 2, 0),  /* VADDC v5: VCO carry */
		cop2(0x25, 6, 1, 2, 0),  /* VCH v6: VCO, VCC, VCE */
		cop2(0x32, 7, 0, 1, 9),  /* VRCPH v7[0], v1[1]: latches div_in, arms dp */
		ori(1, 0, 0x1234), ori(2, 0, 0x5678),
		MFC0_STATUS_T0, MFC0_STATUS_T0, /* the second poll yields (timeout 2) */
		/* resumed here */
		cfc2(9, 0), cfc2(10, 1), cfc2(11, 2),
		cop2(0x31, 8, 1, 2, 10), /* VRCPL v8[1], v2[2]: uses div_in and dp */
		cop2(0x32, 9, 2, 2, 11), /* VRCPH v9[2], v2[3]: reads div_out */
		cop2(0x10, 10, 1, 2, 0), /* VADD v10: VADD consumes VCO's carry */
		cop2(0x1d, 11, 0, 0, 8), cop2(0x1d, 12, 0, 0, 9), cop2(0x1d, 13, 0, 0, 10), /* VSAR hi/md/lo */
		sqv(3, 0x10), sqv(4, 0x11), sqv(5, 0x12), sqv(6, 0x13), sqv(7, 0x14), sqv(8, 0x15),
		sqv(9, 0x16), sqv(10, 0x17), sqv(11, 0x18), sqv(12, 0x19), sqv(13, 0x1a),
		sw(1, 0x200), sw(2, 0x204), sw(9, 0x208), sw(10, 0x20c), sw(11, 0x210),
		/* 20 more polls, counted: with the timeout at 16 the task yields again
		 * after the 16th, so a lost timeout changes the number of runs. */
		ori(12, 0, 20),
		MFC0_STATUS_T0,
		addiu(13, 13, 1),
		addiu(12, 12, -1),
		0x1d80fffcu, /* BGTZ t4, -4 */
		0,
		sw(13, 0x214),
		0x0000000du, /* BREAK */
	};
	std::memcpy(sp_memory + 0x1000 / 4, program, sizeof(program));
}

static uint32_t ctc2(unsigned rt, unsigned rd) { return 0x48c00000u | (rt << 16) | (rd << 11); }

/* Puts different values in every register-file field than the test program
 * leaves, so a field SetState forgets shows up as a mismatch. */
static void clobber(const Plugin &p)
{
	std::memset(sp_memory, 0, sizeof(sp_memory));
	std::memset(regs, 0, sizeof(regs));
	for (unsigned i = 0; i < 0x200 / 4; i++)
		sp_memory[0x300 / 4 + i] = 0x5a5a0000u + i * 0x00010203u;
	uint32_t program[128];
	unsigned n = 0;
	for (unsigned r = 1; r < 32; r++)
		program[n++] = ori(r, 0, 0xa5a0 + r);
	for (unsigned v = 0; v < 32; v++)
		program[n++] = 0xc8000000u | (v << 16) | (4u << 11) | (0x30 + (v & 15)); /* LQV v, 0x300+ */
	program[n++] = cop2(0x07, 0, 1, 2, 0);  /* VMUDH: accumulator */
	program[n++] = cop2(0x0f, 0, 3, 4, 0);  /* VMADH */
	program[n++] = ctc2(1, 0);
	program[n++] = ctc2(2, 1);
	program[n++] = ctc2(3, 2);
	program[n++] = cop2(0x32, 5, 1, 6, 9);  /* VRCPH: div_in */
	program[n++] = cop2(0x31, 3, 0, 4, 8);  /* VRCPL: div_out, and dp ends 0 (the saved state has 1) */
	program[n++] = 0x0000000du;
	std::memcpy(sp_memory + 0x1000 / 4, program, n * 4);
	p.run(RSP_TASK_UNLIMITED);
	if (!(regs[STATUS] & 1))
		fail("clobber program did not BREAK");
}

struct Result
{
	uint32_t dmem[0x1000 / 4];
	rsp_arch_state state;
	unsigned runs;
};

static void start(const Plugin &p)
{
	std::memset(regs, 0, sizeof(regs));
	rsp_arch_state power_on;
	rsp_state_power_on(&power_on);
	power_on.status_timeout = 2;
	p.set(&power_on);
	load();
}

static unsigned run_to_break(const Plugin &p)
{
	unsigned runs = 0;
	while (!(regs[STATUS] & 1))
	{
		p.run(RSP_TASK_UNLIMITED);
		if (++runs > 16)
			fail("task did not reach BREAK");
	}
	return runs;
}

static Result finish(const Plugin &p, unsigned runs)
{
	Result r = {};
	std::memcpy(r.dmem, sp_memory, sizeof(r.dmem));
	if (!p.get(&r.state))
		fail("no state at BREAK");
	r.runs = runs;
	return r;
}

static Result uninterrupted(const Plugin &p)
{
	start(p);
	return finish(p, run_to_break(p));
}

/* Runs to the first yield on `from`, moves the state to `to` (after putting
 * `to` back to power-on, as a fresh process would be), and finishes there. */
static Result moved(const Plugin &from, const Plugin &to)
{
	start(from);
	from.run(1);
	if (regs[STATUS] & 1)
		fail("expected a yield");
	rsp_arch_state saved;
	if (!from.get(&saved))
		fail("no state at the yield");
	if (saved.status_timeout != 16 || saved.pending_branch)
		fail("yield state: timeout should have dropped to 16, no pending branch");
	uint32_t memory[0x2000 / 4], registers[32];
	std::memcpy(memory, sp_memory, sizeof(memory));
	std::memcpy(registers, regs, sizeof(registers));
	/* Initiating sets the SP_STATUS timeout back to 0x7fff without SetState. */
	to.initiate(info, nullptr);
	clobber(to);
	std::memcpy(sp_memory, memory, sizeof(memory));
	std::memcpy(regs, registers, sizeof(registers));
	/* The encoding is part of the round trip. */
	unsigned char payload[RSP_TRAILER_PAYLOAD];
	rsp_state_encode(&saved, 1, payload);
	rsp_arch_state decoded = {};
	uint32_t locked;
	rsp_state_decode(payload, &decoded, &locked);
	to.set(&decoded);
	return finish(to, 1 + run_to_break(to));
}

/* Reading the state at the yield, as a save does, changes nothing. */
static Result observed(const Plugin &p)
{
	start(p);
	p.run(RSP_TASK_UNLIMITED);
	rsp_arch_state ignored;
	if (!p.get(&ignored) || !p.get(&ignored))
		fail("no state at the yield");
	return finish(p, 1 + run_to_break(p));
}

static void same(const char *what, const Result &x, const Result &y)
{
	if (std::memcmp(x.dmem, y.dmem, sizeof(x.dmem)) != 0)
	{
		for (unsigned i = 0; i < 0x1000 / 4; i++)
			if (x.dmem[i] != y.dmem[i])
				std::fprintf(stderr, "%s: DMEM 0x%03x %08x vs %08x\n", what, i * 4, x.dmem[i], y.dmem[i]);
		fail(what);
	}
	if (std::memcmp(&x.state, &y.state, sizeof(x.state)) != 0)
		fail(what);
	if (x.runs != y.runs)
	{
		std::fprintf(stderr, "%s: %u runs vs %u\n", what, x.runs, y.runs);
		fail(what);
	}
}

/* Save exactly before a taken branch's delay slot. The straight-line path
 * overwrites r2, so losing the target changes both DMEM and the final state. */
static Result sliced(bool reload)
{
    start(cxd4);
    uint32_t program[] = {
        ori(2,0,7), 0x10000002, addiu(2,2,1), ori(2,0,13), sw(2,0), 0x0000000d
    };
    std::memcpy(sp_memory + 0x1000 / 4, program, sizeof(program));
    cxd4_run_slice(2);
    if (reload) {
        rsp_arch_state saved = {}, decoded = {};
        if (!cxd4.get(&saved) || !saved.pending_branch)
            fail("expected to save before the delay slot");
        uint32_t memory[0x2000 / 4], registers[32], lock;
        std::memcpy(memory, sp_memory, sizeof(memory));
        std::memcpy(registers, regs, sizeof(registers));
        clobber(cxd4);
        unsigned char payload[RSP_TRAILER_PAYLOAD];
        rsp_state_encode(&saved,0,payload);
        rsp_state_decode(payload,&decoded,&lock);
        std::memcpy(sp_memory,memory,sizeof(memory));
        std::memcpy(regs,registers,sizeof(registers));
        cxd4.set(&decoded);
    }
    cxd4_run_slice(3);
    if (sp_memory[0] != 8 || !(regs[STATUS] & 1))
        fail("sliced task did not execute its delay slot and finish");
    return finish(cxd4,2);
}

struct Snapshot
{
	rsp_arch_state state;
	uint32_t memory[sizeof(sp_memory) / 4];
	uint32_t registers[sizeof(regs) / 4];
	uint32_t ram[sizeof(rdram) / 4];
	unsigned submits;
};

static Snapshot capture(const Plugin &engine)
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

static void restore(const Plugin &engine, const Snapshot &snap)
{
	engine.set(&snap.state);
	if (&engine == &parallel) parallelRSPIMEMChanged();
	std::memcpy(sp_memory, snap.memory, sizeof(sp_memory));
	std::memcpy(regs, snap.registers, sizeof(regs));
	std::memcpy(rdram, snap.ram, sizeof(rdram));
	submissions = snap.submits;
}

static uint32_t mtc0(unsigned rt, unsigned rd) { return 0x40800000 | rt << 16 | rd << 11; }

enum class Fragment { vector, devices, overlay, branches, nested_condition, vector_latches, dma_address, unmapped_dma };

static void budget_boundaries(Fragment fragment)
{
	start(cxd4);
	submissions = 0;
	if (fragment == Fragment::devices)
	{
		// JR's delay slot sets a signal. Loop over a held semaphore,
		// thaw a frozen display list, DMA into DMEM, and BREAK in a delay slot.
		const uint32_t program[] = {
			ori(3, 0, 20), ori(2, 0, 0x400), 0x00600008, mtc0(2, 4), 0x0000000d,
			ori(4, 0, 4), 0x40053800, addiu(4, 4, -1), 0x1c80fffd, MFC0_STATUS_T0,
			ori(6, 0, 8), mtc0(6, 11), mtc0(0, 8), mtc0(6, 9), ori(6, 0, 4), mtc0(6, 11),
			mtc0(0, 0), mtc0(0, 1), mtc0(0, 2), 0x10000002, 0x0000000d, 0, 0,
		};
		std::memcpy(info.IMEM, program, sizeof(program));
		rdram[0] = 0x89abcdef;
		regs[STATUS] = 0x40;
	}
	if (fragment == Fragment::overlay)
	{
		// The DMA overwrites two instructions already translated into the
		// currently executing block. Its register destination is in IMEM.
		const uint32_t program[] = {
			ori(2, 0, 0x1018), mtc0(2, 0), mtc0(0, 1), mtc0(0, 2),
			ori(4, 0, 8), ori(5, 0, 16), 0x0000000d, 0x0000000d,
		};
		std::memcpy(info.IMEM, program, sizeof(program));
		rdram[0] = addiu(4, 4, 1);
		rdram[1] = 0x0000000d;
	}
	if (fragment == Fragment::branches || fragment == Fragment::nested_condition)
	{
		// A taken branch in a taken branch's delay slot. Resume the
		// second delay slot at the first branch's destination.
		const uint32_t program[] = {
			0x08000004, 0x0c000006, 0x0000000d, 0x0000000d,
			ori(2, 0, 19), 0x0000000d, sw(2, 0), 0x0000000d,
		};
		std::memcpy(info.IMEM, program, sizeof(program));
	}
	if (fragment == Fragment::nested_condition)
		reinterpret_cast<uint32_t *>(info.IMEM)[1] = 0x10000004; // BEQ zero,zero,6 in J's slot
	if (fragment == Fragment::vector_latches)
	{
		rsp_arch_state state = {};
		cxd4.get(&state);
		const uint16_t hi[] = {1, 0xfffe, 0, 0xffff};
		const uint16_t mid[] = {0x7fff, 0x8000, 0x7fff, 0x8000};
		for (unsigned i = 0; i < 4; i++)
		{
			state.acc[0][i] = hi[i];
			state.acc[1][i] = mid[i];
			state.acc[2][i] = 0x1234;
		}
		state.vr[1][0] = 0x8787;
		cxd4.set(&state);
		const uint32_t program[] = {
			cop2(0x0c, 2, 0, 0, 0), cop2(0x0e, 3, 0, 0, 0),
			cop2(0x32, 4, 0, 1, 0), cop2(0x31, 5, 0, 1, 0),
			cop2(0x30, 6, 0, 0, 0), cop2(0x34, 7, 0, 0, 0), 0x0000000d,
		};
		std::memcpy(info.IMEM, program, sizeof(program));
	}
	if (fragment == Fragment::dma_address)
	{
		const uint32_t program[] = {
			0x3c028123, ori(2, 2, 0x456f), mtc0(2, 0), mtc0(2, 1),
			0x40030000, 0x40040800, 0x0000000d,
		};
		std::memcpy(info.IMEM, program, sizeof(program));
	}
	if (fragment == Fragment::unmapped_dma)
	{
		const uint32_t program[] = {
			0x3c020080, ori(2, 2, 16), mtc0(0, 0), mtc0(2, 1), mtc0(0, 2),
			mtc0(2, 1), mtc0(0, 3), 0x3c0200ff, ori(2, 2, 0xfff8),
			mtc0(2, 1), ori(3, 0, 15), mtc0(3, 2), 0x0000000d,
		};
		std::memcpy(info.IMEM, program, sizeof(program));
		rdram[0] = 0x87654321;
		rdram[4] = 0xfeedface;
		sp_memory[2] = 0x12345678;
		regs[STATUS] = 4;
		regs[6] = 1;
	}
	const Snapshot initial = capture(cxd4);
	for (unsigned stride : {1u, 2u, 3u, 7u, 17u, 64u})
	{
		restore(cxd4, initial);
		std::vector<Snapshot> expected;
		do
		{
			cxd4_run_slice(stride);
			expected.push_back(capture(cxd4));
			if (expected.size() > 256)
				fail("reference fragment did not complete");
		} while (!(regs[STATUS] & 1));
		if (fragment == Fragment::devices && (submissions != 1 || sp_memory[0] != 0x89abcdef || regs[9] != 1))
			fail("expected one thawed submission, one DMA and a BREAK interrupt");
		if (fragment == Fragment::overlay && expected.back().state.sr[4] != 9)
			fail("the DMA patch did not execute");
		if (fragment == Fragment::nested_condition && sp_memory[0] != 19)
			fail("second branch lost its predicate");
		if (fragment == Fragment::branches && (sp_memory[0] != 19 || expected.back().state.sr[31] != 12))
			fail("branch in a delay slot did not execute both targets");

		if (fragment == Fragment::vector_latches)
		{
			const rsp_arch_state &end = expected.back().state;
			const uint16_t lanes[] = {0xffff, 0, 0x1234, 0x1234};
			if (std::memcmp(end.vr[2], lanes, sizeof(lanes)) || std::memcmp(end.vr[3], lanes, sizeof(lanes)))
				fail("VMADL/VMADN must saturate on overflow of the entire accumulator");
			if (end.div_in != 0x8787 || end.dp != 0)
				fail("a completed divide must leave the high input latch intact");
		}
		if (fragment == Fragment::dma_address &&
		    (expected.back().state.sr[3] != 0x568 || expected.back().state.sr[4] != 0x234568))
			fail("reserved DMA address bits read back before a transfer");
		if (fragment == Fragment::unmapped_dma &&
		    (sp_memory[0] || rdram[4] != 0xfeedface || sp_memory[4] || sp_memory[6] != rdram[0] ||
		     (regs[STATUS] & 4) || regs[6]))
			fail("SP DMA must ignore absent memory and wrap its 24-bit address");
		for (bool import_each_cut : {false, true})
		{
			restore(parallel, initial);
			for (size_t i = 0; i < expected.size(); ++i)
			{
				if (i && import_each_cut) restore(parallel, expected[i - 1]);
				parallelRSPRunSlice(stride);
				const Snapshot actual = capture(parallel);
				const Snapshot &want = expected[i];
				if (std::memcmp(&want, &actual, sizeof(want)))
				{
					std::fprintf(stderr, "fragment %d budget %u cut %zu import %d PC %x/%x pending %u/%u target %x/%x\n",
					    int(fragment), stride, i, import_each_cut, want.registers[PC], actual.registers[PC],
					    want.state.pending_branch, actual.state.pending_branch, want.state.branch_target, actual.state.branch_target);
					fail("the engines disagree at a slice boundary");
				}
			}
		}
	}
}

/* The CPU sets SIG0 while the microcode polls, then clears it after the
 * RSP has sampled it. SIG1 and BREAK are separate observable boundaries.
 * A second BREAK after the CPU's acknowledgement must assert MI.SP anew. */
static std::vector<Snapshot> yield_handoff(const Plugin &engine, void (*run_slice)(unsigned))
{
	start(engine);
	uint32_t program[] = {
		MFC0_STATUS_T0, 0x31080080, 0x1100fffd, 0,
		ori(1, 0, 0x1000), mtc0(1, 4), 0x0000000d,
		ori(1, 0, 0x4000), mtc0(1, 4), 0x0000000d,
	};
	std::memcpy(info.IMEM, program, sizeof(program));
	if (&engine == &parallel) parallelRSPIMEMChanged();
	regs[STATUS] = 0x40;
	std::vector<Snapshot> cuts;
	auto step = [&](unsigned credits) {
		run_slice(credits);
		cuts.push_back(capture(engine));
	};
	step(4);
	if ((regs[PC] & 0xffc) || regs[STATUS] != 0x40 || regs[9])
		fail("polling task must still be running before the CPU requests yield");
	regs[STATUS] |= 0x80;
	step(3);
	regs[STATUS] &= ~0x80u;
	step(3);
	if (regs[STATUS] != 0x140 || regs[9])
		fail("microcode must publish its sampled yield before BREAK");
	step(1);
	if (regs[STATUS] != 0x143 || regs[9] != 1)
		fail("first BREAK did not assert MI.SP");
	regs[9] = 0;
	regs[STATUS] = 0x40;
	step(2);
	if (regs[STATUS] != 0x240 || regs[9])
		fail("previous acknowledgement did not separate the two completions");
	step(1);
	if (regs[STATUS] != 0x243 || regs[9] != 1)
		fail("second BREAK did not independently assert MI.SP");
	return cuts;
}

// Read-only polling may repeat within one slice. A CPU write between cuts
// and a loop-carried load must still change the instruction that exits.
static std::vector<Snapshot> poll_handoff(const Plugin &engine, void (*run)(unsigned))
{
	start(engine);
	submissions = 0;
	const uint32_t program[] = {
		0x40045000, 0x8c050000, 0x1085fffd, 0, 0x40003800, 0x40063800, 0x0000000d
	};
	std::memcpy(info.IMEM, program, sizeof(program));
	sp_memory[0] = regs[12] = 0x80100000;
	if (&engine == &parallel) parallelRSPIMEMChanged();
	std::vector<Snapshot> cuts;
	for (unsigned budget : {65u, 127u, 29u, 80u})
	{
		run(budget);
		cuts.push_back(capture(engine));
		if (regs[STATUS] & 1) fail("left a stable CP0 polling loop");
	}
	regs[12] = 0x80300000;
	run(16);
	cuts.push_back(capture(engine));
	if (!(regs[STATUS] & 1) || cuts.back().state.sr[4] != regs[12] ||
	    regs[7] != 1 || cuts.back().state.sr[6] != 1)
		fail("lost an external DPC update or a semaphore read to zero");

	// Chase DMEM pointers. The LW uses the previous iteration's result.
	start(engine);
	const uint32_t chase[] = {0x40045000, 0x8ca50000, 0x1485fffd, 0, 0x0000000d};
	std::memcpy(info.IMEM, chase, sizeof(chase));
	for (unsigned i = 0; i <= 32; ++i) sp_memory[i] = 4 * (i + 1);
	regs[12] = 128;
	if (&engine == &parallel) parallelRSPIMEMChanged();
	run(99);
	cuts.push_back(capture(engine));
	run(64);
	cuts.push_back(capture(engine));
	if (!(regs[STATUS] & 1) || cuts.back().state.sr[5] != 128)
		fail("a loop-carried DMEM load was skipped");
	return cuts;
}

// paraLLEl-RSP's private run (rsp_plugin_functions.runPrivate) stops before
// any MTC0, a semaphore read or BREAK, including an MTC0 in a delay slot with
// the branch still pending, and leaves exactly the state CXD4 reaches after
// issuing the same number of instructions. Each stop is then taken as an
// ordinary one-instruction slice on both engines.
static void private_handoff()
{
	const uint32_t program[] = {
		ori(1, 0, 5), addiu(1, 1, 1), sw(1, 0), MFC0_STATUS_T0,
		0x10000002, mtc0(1, 0), ori(6, 0, 6),        // BEQ zero, zero, +2; MTC0 in the slot
		ori(3, 0, 7), 0x40043800, ori(5, 0, 9), 0x0000000d,
	};
	struct Step { unsigned private_max, expect, ordinary; };
	const Step steps[] = {
		{ 3, 3, 0 },    // a short limit is honoured
		{ 100, 2, 1 },  // stops before the delay-slot MTC0, which then runs
		{ 100, 1, 1 },  // the branch target, then the semaphore read
		{ 100, 1, 1 },  // up to BREAK
	};
	start(cxd4);
	std::memcpy(info.IMEM, program, sizeof(program));
	regs[STATUS] = 0x40;
	start(parallel);
	std::memcpy(info.IMEM, program, sizeof(program));
	parallelRSPIMEMChanged();
	regs[STATUS] = 0x40;
	// Both engines share the register block and SP memory, so each step
	// starts from the same snapshot on each.
	Snapshot jit = capture(parallel);
	for (const Step &step : steps)
	{
		const Snapshot before = jit;
		restore(parallel, before);
		const unsigned issued = parallelRSPRunPrivate(step.private_max);
		if (issued != step.expect)
			fail("the private run stopped at the wrong instruction");
		if (step.ordinary)
			parallelRSPRunSlice(step.ordinary);
		jit = capture(parallel);
		restore(cxd4, before);
		cxd4_run_slice(issued + step.ordinary);
		const Snapshot reference = capture(cxd4);
		if (std::memcmp(&reference, &jit, sizeof(Snapshot)))
			fail("a private run disagrees with CXD4");
	}
	if (regs[STATUS] != 0x43 || jit.state.sr[5] != 9 || jit.state.sr[6] != 0 || regs[7] != 1)
		fail("the private-run program did not finish as written");
}

static void patch_suspended_code()
{
	start(parallel);
	uint32_t *imem = reinterpret_cast<uint32_t *>(info.IMEM);
	imem[0] = ori(1, 0, 1);
	imem[1] = addiu(1, 1, 1);
	imem[2] = 0x0000000d;
	parallelRSPIMEMChanged();
	parallelRSPRunSlice(1);
	imem[1] = addiu(1, 1, 8);
	parallelRSPIMEMChanged();
	parallelRSPRunSlice(2);
	if (capture(parallel).state.sr[1] != 9)
		fail("continued into a stale instruction after an external IMEM write");
}

int main()
{
	initiate();
	for (Fragment fragment : {Fragment::vector, Fragment::devices, Fragment::overlay, Fragment::branches, Fragment::nested_condition,
	                          Fragment::vector_latches, Fragment::dma_address, Fragment::unmapped_dma})
		budget_boundaries(fragment);
	const auto reference = yield_handoff(cxd4, cxd4_run_slice);
	const auto candidate = yield_handoff(parallel, parallelRSPRunSlice);
	for (size_t i = 0; i < reference.size(); i++)
		if (std::memcmp(&reference[i], &candidate[i], sizeof(Snapshot)))
			fail("the engines disagree at the CPU yield handoff");
	const auto interpreter_polls = poll_handoff(cxd4, cxd4_run_slice);
	const auto jit_polls = poll_handoff(parallel, parallelRSPRunSlice);
	for (size_t i = 0; i < interpreter_polls.size(); ++i)
		if (std::memcmp(&interpreter_polls[i], &jit_polls[i], sizeof(Snapshot)))
			fail("the engines disagree inside a CP0 polling loop");
	private_handoff();
	patch_suspended_code();
    const Result original = sliced(false);
    same("CXD4 mid-slice reload", original, sliced(true));
	const Result c = uninterrupted(cxd4);
	const Result p = uninterrupted(parallel);
	if (c.runs != 3)
		fail("the program should yield twice before BREAK");
	same("CXD4 and paraLLEl agree on the program", c, p);
	same("saving does not perturb CXD4", c, observed(cxd4));
	same("saving does not perturb paraLLEl", p, observed(parallel));
	same("CXD4 resumed from its own state", c, moved(cxd4, cxd4));
	same("paraLLEl resumed from its own state", p, moved(parallel, parallel));
	same("CXD4 state resumed under paraLLEl", p, moved(cxd4, parallel));
	same("paraLLEl state resumed under CXD4", c, moved(parallel, cxd4));
	return 0;
}
