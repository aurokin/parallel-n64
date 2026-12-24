/* The two LLE RSPs side by side for the stall timing tests: CXD4 and
 * paraLLEl-RSP on one set of SP memory and registers, a way to start either
 * on a program, a snapshot of everything a slice can change, the instruction
 * encodings the tests write programs in, and a program generator. For a test
 * that is one translation unit and links both plugins. */
#ifndef EMU_SUPPORT_RSP_STALL_FIXTURE_HPP
#define EMU_SUPPORT_RSP_STALL_FIXTURE_HPP

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "m64p_plugin.h"
#include "plugin/plugin.h"
#include "rsp/rsp_state.h"
#include "rsp_dpc_stub.h"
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
static void write_dpc(uint32_t reg, uint32_t value) { submissions += rsp_dpc_stub_write(&info, reg, value); }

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
	info.WriteDpc = write_dpc;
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

#endif
