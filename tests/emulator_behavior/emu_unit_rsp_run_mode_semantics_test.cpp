/* One RSP semantics in both run modes, on both RSPs.
 *
 * Each case is a short RSP program with a stated expected result. It runs in
 * four configurations, and every configuration must give that result:
 *
 *   cxd4/task   cxd4DoRspCycles           the default core's CXD4 path
 *   cxd4/slice  cxd4_run_slice            CXD4 under the time slice
 *   par/task    parallelRSPDoRspCycles    the default core's paraLLEl-RSP path
 *   par/slice   parallelRSPRunSlice       paraLLEl-RSP under the time slice
 *
 * The run mode may change when a task gives the host thread back (task mode
 * yields on SP_STATUS polls, semaphore spins and SET_INTR, and after its
 * budget), never what an
 * instruction does. Where no console result is known, the expected value is
 * the ares rule or the behaviour the RSPs already agreed on under the slice;
 * those cases say "not hardware-verified".
 */
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include <csignal>
#include <ctime>
#include <sys/wait.h>
#include <unistd.h>

#include "m64p_plugin.h"
#include "plugin/plugin.h"
#include "rsp/rsp_state.h"
#include "support/rsp_dpc_stub.h"

extern "C"
{
unsigned int cxd4DoRspCycles(unsigned int cycles);
void cxd4_run_slice(unsigned instructions);
void cxd4_set_stall_timing(int enabled);
void cxd4InitiateRSP(RSP_INFO info, unsigned int *cycle_count);
int cxd4GetState(struct rsp_arch_state *state);
void cxd4SetState(const struct rsp_arch_state *state);
unsigned int parallelRSPDoRspCycles(unsigned int cycles);
void parallelRSPRunSlice(unsigned instructions);
void parallelRSPSetStallTiming(int enabled);
void parallelRSPInitiateRSP(RSP_INFO info, unsigned int *cycle_count);
int parallelRSPGetState(struct rsp_arch_state *state);
void parallelRSPSetState(const struct rsp_arch_state *state);
void parallelRSPIMEMChanged(void);

/* CXD4 links against these core symbols. */
m64p_rom_header ROM_HEADER;
void DebugMessage(int, const char *, ...) {}
}

rsp_plugin_functions rsp;

namespace
{
enum
{
	SP_WORDS = 0x2000 / 4,
	IMEM_BASE = 0x1000 / 4,
	RDRAM_WORDS = 0x800000 / 4,
	R_MEM = 0, R_DRAM, R_RDLEN, R_WRLEN, R_STATUS, R_FULL, R_BUSY, R_SEMA, R_PC, R_MI,
	R_DPSTART, R_DPEND, R_DPCUR, R_DPSTATUS, R_DPCLOCK, R_DPBUF, R_DPPIPE, R_DPTMEM,
	R_COUNT,
	MAX_RUNS = 64,
	SLICE = 1 << 16,
};

enum Config { CXD4_TASK, CXD4_SLICE, PAR_TASK, PAR_SLICE, CONFIGS };
const char *const config_names[CONFIGS] = { "cxd4/task", "cxd4/slice", "par/task", "par/slice" };
bool is_parallel(Config c) { return c == PAR_TASK || c == PAR_SLICE; }

RSP_INFO info;
alignas(64) uint32_t sp_memory[SP_WORDS];
/* RDRAM, with slack past 8 MiB so that a wrong access shows as a changed
 * word rather than a crash. */
std::vector<uint32_t> rdram_store(RDRAM_WORDS + 64);
uint32_t *rdram;
uint32_t regs[R_COUNT];
unsigned rdp_lists;
unsigned failures;

void write_dpc(uint32_t reg, uint32_t value) { rdp_lists += rsp_dpc_stub_write(&info, reg, value); }
void check_interrupts(void) {}
unsigned shown_frames;
void show_cfb(void) { shown_frames++; }

uint32_t ram_pattern(uint32_t i) { return (i * 0x9e3779b1u) ^ 0x5a5a0000u; }

void initiate()
{
	rdram = rdram_store.data();
	for (uint32_t i = 0; i < rdram_store.size(); i++)
		rdram[i] = ram_pattern(i);
	info.RDRAM = reinterpret_cast<unsigned char *>(rdram);
	info.DMEM = reinterpret_cast<unsigned char *>(sp_memory);
	info.IMEM = info.DMEM + 0x1000;
	unsigned int **slots[R_COUNT] = {
		&info.SP_MEM_ADDR_REG, &info.SP_DRAM_ADDR_REG, &info.SP_RD_LEN_REG, &info.SP_WR_LEN_REG,
		&info.SP_STATUS_REG, &info.SP_DMA_FULL_REG, &info.SP_DMA_BUSY_REG, &info.SP_SEMAPHORE_REG,
		&info.SP_PC_REG, &info.MI_INTR_REG, &info.DPC_START_REG, &info.DPC_END_REG,
		&info.DPC_CURRENT_REG, &info.DPC_STATUS_REG, &info.DPC_CLOCK_REG, &info.DPC_BUFBUSY_REG,
		&info.DPC_PIPEBUSY_REG, &info.DPC_TMEM_REG,
	};
	for (unsigned i = 0; i < R_COUNT; i++)
		*slots[i] = &regs[i];
	info.CheckInterrupts = check_interrupts;
	info.WriteDpc = write_dpc;
	info.ShowCFB = show_cfb;
	cxd4InitiateRSP(info, nullptr);
	parallelRSPInitiateRSP(info, nullptr);
	cxd4_set_stall_timing(0);
	parallelRSPSetStallTiming(0);
}

const uint32_t BREAK = 0x0000000du;

struct Case
{
	std::vector<uint32_t> code; /* at IMEM 0; the rest of IMEM is BREAK */
	uint32_t regs[R_COUNT] = {};
	rsp_arch_state state;
	Case() { rsp_state_power_on(&state); }
};

struct Result
{
	uint32_t sp[SP_WORDS];
	uint32_t regs[R_COUNT];
	rsp_arch_state state;
	std::vector<std::pair<uint32_t, uint32_t>> ram; /* changed RDRAM words: byte address, value */
	unsigned rdp_lists;
	bool halted;
};

/* Runs a case to its halt (or MAX_RUNS calls) and restores RDRAM after. */
void run(Config config, const Case &c, Result &out)
{
	std::memcpy(regs, c.regs, sizeof(regs));
	for (unsigned i = 0; i < IMEM_BASE; i++)
		sp_memory[i] = 0x01020304u * (i + 1) + 0x80000000u * (i & 1);
	for (unsigned i = 0; i < IMEM_BASE; i++)
		sp_memory[IMEM_BASE + i] = i < c.code.size() ? c.code[i] : BREAK;
	rdp_lists = 0;

	if (is_parallel(config))
	{
		parallelRSPSetState(&c.state);
		parallelRSPIMEMChanged();
	}
	else
		cxd4SetState(&c.state);

	for (unsigned runs = 0; !(regs[R_STATUS] & 1) && runs < MAX_RUNS; runs++)
	{
		switch (config)
		{
		case CXD4_TASK: cxd4DoRspCycles(RSP_TASK_UNLIMITED); break;
		case CXD4_SLICE: cxd4_run_slice(SLICE); break;
		case PAR_TASK: parallelRSPDoRspCycles(RSP_TASK_UNLIMITED); break;
		default: parallelRSPRunSlice(SLICE); break;
		}
	}
	out.halted = (regs[R_STATUS] & 1) != 0;
	out.rdp_lists = rdp_lists;
	std::memcpy(out.sp, sp_memory, sizeof(sp_memory));
	std::memcpy(out.regs, regs, sizeof(regs));
	std::memset(&out.state, 0, sizeof(out.state));
	if (is_parallel(config))
		parallelRSPGetState(&out.state);
	else
		cxd4GetState(&out.state);
	out.ram.clear();
	for (uint32_t i = 0; i < rdram_store.size(); i++)
		if (rdram[i] != ram_pattern(i))
		{
			out.ram.emplace_back(i * 4, rdram[i]);
			rdram[i] = ram_pattern(i);
		}
}

void check(bool ok, const char *config, const char *name, const std::string &what)
{
	if (ok)
		return;
	failures++;
	std::fprintf(stderr, "FAIL %s [%s]: %s\n", name, config, what.c_str());
}

std::string hex(uint32_t v)
{
	char text[16];
	std::snprintf(text, sizeof(text), "%08" PRIx32, v);
	return text;
}

/* Runs a case in every configuration and hands each result to `verify`. */
void each_config(const char *name, const Case &c, const std::function<void(const char *, const Result &)> &verify)
{
	for (int k = 0; k < CONFIGS; k++)
	{
		Result r;
		run(Config(k), c, r);
		check(r.halted, config_names[k], name, "did not halt");
		verify(config_names[k], r);
	}
}

/* ---- encodings ---- */
uint32_t itype(unsigned op, unsigned rt, unsigned rs, unsigned imm)
{
	return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xffff);
}
uint32_t ori(unsigned rt, unsigned rs, unsigned imm) { return itype(015, rt, rs, imm); }
uint32_t lui(unsigned rt, unsigned imm) { return itype(017, rt, 0, imm); }
uint32_t mtc0(unsigned rt, unsigned rd) { return 0x40800000u | (rt << 16) | (rd << 11); }
uint32_t mfc0(unsigned rt, unsigned rd) { return 0x40000000u | (rt << 16) | (rd << 11); }
void load32(std::vector<uint32_t> &code, unsigned rt, uint32_t value)
{
	code.push_back(lui(rt, value >> 16));
	code.push_back(ori(rt, rt, value & 0xffff));
}

/* An RSP-started SP DMA: SP_MEM_ADDR, SP_DRAM_ADDR, then the length. */
Case sp_dma(uint32_t mem, uint32_t dram, uint32_t length, bool to_dram)
{
	Case c;
	load32(c.code, 6, mem);
	c.code.push_back(mtc0(6, 0));
	load32(c.code, 6, dram);
	c.code.push_back(mtc0(6, 1));
	load32(c.code, 6, length);
	c.code.push_back(mtc0(6, to_dram ? 3 : 2));
	c.code.push_back(BREAK);
	return c;
}

/* ---- cases ---- */

/* RDRAM ends at 8 MiB on the SP bus. A DMA from there reads zero and a DMA
 * to there is dropped; neither wraps into low RDRAM. paraLLEl-RSP wrapped in
 * task mode before. Not hardware-verified (RSP.md gap G7). */
void dma_past_rdram()
{
	each_config("DMA write of 8 bytes to 0x800000", sp_dma(0, 0x800000, 7, true),
	            [](const char *config, const Result &r) {
		            check(r.ram.empty(), config, "DMA write of 8 bytes to 0x800000",
		                  "changed RDRAM at " + hex(r.ram.empty() ? 0 : r.ram[0].first));
	            });

	each_config("DMA write of 16 bytes to 0x7ffff8", sp_dma(0, 0x7ffff8, 15, true),
	            [](const char *config, const Result &r) {
		            /* DMEM words 0 and 1 land in the last doubleword; the second
		             * doubleword falls past the end. */
		            bool ok = r.ram.size() == 2 && r.ram[0].first == 0x7ffff8 && r.ram[0].second == r.sp[0] &&
		                      r.ram[1].first == 0x7ffffc && r.ram[1].second == r.sp[1];
		            check(ok, config, "DMA write of 16 bytes to 0x7ffff8",
		                  std::to_string(r.ram.size()) + " RDRAM words changed, first at " +
		                      hex(r.ram.empty() ? 0 : r.ram[0].first));
	            });

	each_config("DMA read of 8 bytes from 0x800000", sp_dma(0x100, 0x800000, 7, false),
	            [](const char *config, const Result &r) {
		            check(r.sp[0x40] == 0 && r.sp[0x41] == 0, config, "DMA read of 8 bytes from 0x800000",
		                  "DMEM 0x100 holds " + hex(r.sp[0x40]) + " " + hex(r.sp[0x41]));
	            });
}

uint32_t cop2(unsigned funct, unsigned vd, unsigned vs, unsigned vt, unsigned e = 0)
{
	return 0x4a000000u | (e << 21) | (vt << 16) | (vs << 11) | (vd << 6) | funct;
}

/* Accumulator lanes at the clamp edges. The multiply is by zero, so the
 * accumulator is what the clamp sees. */
const uint16_t clamp_hi[8] = { 0x0000, 0x0001, 0x7fff, 0xffff, 0xfffe, 0x8000, 0x0000, 0xffff };
const uint16_t clamp_md[8] = { 0x7fff, 0x7fff, 0x7fff, 0x8000, 0x8000, 0x8000, 0x8000, 0x7fff };

void clamp_case(const char *name, unsigned funct, const uint16_t (&expect)[8])
{
	Case c;
	for (unsigned i = 0; i < 8; i++)
	{
		c.state.acc[0][i] = clamp_hi[i];
		c.state.acc[1][i] = clamp_md[i];
		c.state.acc[2][i] = uint16_t(0x1230 + i);
		c.state.vr[1][i] = 0;
		c.state.vr[2][i] = uint16_t(0x1111 * (i + 1));
	}
	c.code = { cop2(funct, 3, 1, 2), BREAK };
	each_config(name, c, [&](const char *config, const Result &r) {
		std::string got;
		for (unsigned i = 0; i < 8; i++)
			got += hex(r.state.vr[3][i]).substr(4) + (i < 7 ? " " : "");
		check(!std::memcmp(r.state.vr[3], expect, sizeof(expect)), config, name, "v3 = " + got);
	});
}

/* VMACU: 0 below zero, 0xffff above +0x7fff, else mid (the ares rule).
 * n64-systemtest checks high 0x7fff with mid 0x8003 on a console; lanes 1
 * and 2 (a positive high slice with mid 0x7fff) are not hardware-verified.
 * CXD4 returned 0x7fff there before. */
void vmacu_clamp()
{
	static const uint16_t expect[8] = { 0x7fff, 0xffff, 0xffff, 0x0000, 0x0000, 0x0000, 0xffff, 0x0000 };
	clamp_case("VMACU clamp", 0x09, expect);
}

/* VMADL and VMADN: the low slice when bits 47..16 fit in 16 signed bits,
 * else 0xffff above and 0 below (the ares rule). CXD4 in task mode returned
 * the low slice whenever mid already equalled its clamp (lanes 1, 2, 4, 5). */
void vmadl_vmadn_clamp()
{
	static const uint16_t expect[8] = { 0x1230, 0xffff, 0xffff, 0x1233, 0x0000, 0x0000, 0xffff, 0x0000 };
	clamp_case("VMADL clamp", 0x0c, expect);
	clamp_case("VMADN clamp", 0x0e, expect);
}

/* The divide input latch (div_in, saved in the savestate) changes only on
 * VRCPH and VRSQH. CXD4 in task mode overwrote it with every divide input. */
void divide_latch()
{
	static const struct { const char *name; std::vector<uint32_t> code; uint16_t div_in; } cases[] = {
		{ "VRCP keeps div_in", { cop2(0x30, 3, 0, 2, 0), BREAK }, 0x5555 },
		{ "VRSQ keeps div_in", { cop2(0x34, 3, 0, 2, 0), BREAK }, 0x5555 },
		{ "VRCPL with dp clear keeps div_in", { cop2(0x31, 3, 0, 2, 0), BREAK }, 0x5555 },
		{ "VRCPH; VRCP; VRCPL keeps the VRCPH latch",
		  { cop2(0x32, 3, 0, 2, 0), cop2(0x30, 3, 1, 2, 1), cop2(0x31, 3, 2, 2, 2), BREAK }, 0x8123 },
	};
	for (auto &d : cases)
	{
		Case c;
		static const uint16_t v2[8] = { 0x8123, 0x0123, 0x4567, 0xffff, 0x0000, 0x8000, 0x7fff, 0x0001 };
		std::memcpy(c.state.vr[2], v2, sizeof(v2));
		c.state.div_in = 0x5555;
		c.state.div_out = 0x6666;
		c.code = d.code;
		each_config(d.name, c, [&](const char *config, const Result &r) {
			check(r.state.div_in == d.div_in, config, d.name, "div_in " + hex(r.state.div_in).substr(4));
		});
	}
}

/* SP_MEM_ADDR keeps bits 12..3 and SP_DRAM_ADDR bits 23..3 as soon as they
 * are written, not only once a DMA has run. CXD4 in task mode kept every bit
 * above them until the DMA. */
void dma_address_read_back()
{
	Case c;
	load32(c.code, 6, 0xffffffffu);
	c.code.push_back(mtc0(6, 0));
	c.code.push_back(mfc0(10, 0));
	c.code.push_back(mtc0(6, 1));
	c.code.push_back(mfc0(11, 1));
	c.code.push_back(BREAK);
	each_config("DMA address read-back", c, [](const char *config, const Result &r) {
		check(r.state.sr[10] == 0x1ff8 && r.state.sr[11] == 0xfffff8, config, "DMA address read-back",
		      "SP_MEM_ADDR " + hex(r.state.sr[10]) + " SP_DRAM_ADDR " + hex(r.state.sr[11]));
	});
}

/* SET_SSTEP from the RSP sets the single-step bit, as it does from the CPU.
 * CXD4 in task mode dropped it. */
void set_single_step()
{
	Case c;
	c.code = { ori(6, 0, 0x40), mtc0(6, 4), mfc0(7, 4), BREAK };
	each_config("SET_SSTEP", c, [](const char *config, const Result &r) {
		check((r.state.sr[7] & 0x20) && (r.regs[R_STATUS] & 0x20), config, "SET_SSTEP",
		      "read back " + hex(r.state.sr[7]) + ", final SP_STATUS " + hex(r.regs[R_STATUS]));
	});
}

/* A finished RSP-started DMA leaves SP_DMA_BUSY and the SP_STATUS busy bit
 * clear, whatever they held before. paraLLEl-RSP in task mode left them. */
void dma_clears_busy()
{
	Case c = sp_dma(0x100, 0x1000, 7, false);
	c.regs[R_BUSY] = 1;
	c.regs[R_STATUS] = 0x4;
	each_config("DMA clears BUSY", c, [](const char *config, const Result &r) {
		check(r.regs[R_BUSY] == 0 && !(r.regs[R_STATUS] & 0x4), config, "DMA clears BUSY",
		      "SP_DMA_BUSY " + hex(r.regs[R_BUSY]) + ", SP_STATUS " + hex(r.regs[R_STATUS]));
	});
}

uint32_t rtype(unsigned funct, unsigned rd, unsigned rs, unsigned rt)
{
	return (rs << 21) | (rt << 16) | (rd << 11) | funct;
}
uint32_t jump(unsigned word) { return 0x08000000u | word; }
uint32_t jal(unsigned word) { return 0x0c000000u | word; }
uint32_t jr(unsigned rs) { return rtype(010, 0, rs, 0); }
uint32_t jalr(unsigned rd, unsigned rs) { return rtype(011, rd, rs, 0); }
/* Relative branches between IMEM word indices. */
uint32_t beq(unsigned rs, unsigned rt, int at, int to) { return itype(004, rt, rs, unsigned(to - at - 1)); }
uint32_t bne(unsigned rs, unsigned rt, int at, int to) { return itype(005, rt, rs, unsigned(to - at - 1)); }
uint32_t bgezal(unsigned rs, int at, int to) { return itype(001, 021, rs, unsigned(to - at - 1)); }
uint32_t bltzal(unsigned rs, int at, int to) { return itype(001, 020, rs, unsigned(to - at - 1)); }

/* A branch in the delay slot of another branch, by the two-PC model ares
 * has: each branch takes its link and relative target from its own address,
 * the instruction at the first target runs as the second branch's delay
 * slot, and then control goes to the second target. Under the time slice
 * both RSPs already did this; in task mode CXD4 linked to the first target
 * + 4 and counted a relative target from there, and paraLLEl-RSP dropped a
 * conditional branch after an unconditional one. No console result is known
 * for any of these: not hardware-verified.
 *
 * Targets A (word 16), B (word 24) and C (word 32) each OR their tag into r1
 * with their first instruction and into r2 with their second, then BREAK.
 * Word 8 ORs 8 into r4. r3 marks the fall-through after the pair. */
void branch_in_delay_slot()
{
	static const struct
	{
		const char *name;
		std::vector<uint32_t> code;
		uint32_t r5, r6;
		uint32_t r1, r2, r3, r4, r7, ra, pc;
	} cases[] = {
		{ "J A; [slot] J B", { jump(16), jump(24), ori(3, 3, 0x33), BREAK }, 0, 0, 3, 2, 0, 0, 0, 0, 0x06c },
		{ "J A; [slot] JAL B", { jump(16), jal(24), ori(3, 3, 0x33), BREAK }, 0, 0, 3, 2, 0, 0, 0, 0x00c, 0x06c },
		{ "JAL A; [slot] JAL B", { jal(16), jal(24), ori(3, 3, 0x33), BREAK }, 0, 0, 3, 2, 0, 0, 0, 0x00c, 0x06c },
		{ "J A; [slot] BEQ r0,r0 to word 8", { jump(16), beq(0, 0, 1, 8), ori(3, 3, 0x33), BREAK }, 0, 0, 1, 0, 0, 8, 0, 0,
		  0x028 },
		{ "J A; [slot] BNE r0,r0 (not taken)", { jump(16), bne(0, 0, 1, 8), ori(3, 3, 0x33), BREAK }, 0, 0, 1, 1, 0, 0, 0, 0,
		  0x04c },
		{ "BEQ to A; [slot] BGEZAL r5<0 (not taken)", { beq(0, 0, 0, 16), bgezal(5, 1, 24), ori(3, 3, 0x33), BREAK },
		  0x80000000u, 0, 1, 1, 0, 0, 0, 0x00c, 0x04c },
		{ "BEQ to A; [slot] BLTZAL r5<0 to B", { beq(0, 0, 0, 16), bltzal(5, 1, 24), ori(3, 3, 0x33), BREAK },
		  0x80000000u, 0, 3, 2, 0, 0, 0, 0x00c, 0x06c },
		{ "J A; [slot] JR r6=C", { jump(16), jr(6), ori(3, 3, 0x33), BREAK }, 0, 32 * 4, 5, 4, 0, 0, 0, 0, 0x08c },
		{ "J A; [slot] JALR r7,r6=C", { jump(16), jalr(7, 6), ori(3, 3, 0x33), BREAK }, 0, 32 * 4, 5, 4, 0, 0, 0x00c, 0,
		  0x08c },
		{ "BNE (not taken); [slot] J B", { bne(0, 0, 0, 16), jump(24), ori(3, 3, 0x33), BREAK }, 0, 0, 2, 2, 0x33, 0, 0, 0,
		  0x06c },
	};
	for (auto &d : cases)
	{
		Case c;
		c.code = d.code;
		c.code.resize(40, BREAK);
		c.code[8] = ori(4, 4, 0x08);
		for (unsigned word : { 16u, 24u, 32u })
		{
			unsigned tag = word == 16 ? 1 : word == 24 ? 2 : 4;
			c.code[word] = ori(1, 1, tag);
			c.code[word + 1] = ori(2, 2, tag);
		}
		c.state.sr[5] = d.r5;
		c.state.sr[6] = d.r6;
		each_config(d.name, c, [&](const char *config, const Result &r) {
			const uint32_t *x = r.state.sr;
			bool ok = x[1] == d.r1 && x[2] == d.r2 && x[3] == d.r3 && x[4] == d.r4 && x[7] == d.r7 && x[31] == d.ra &&
			          (r.regs[R_PC] & 0xffc) == d.pc;
			char got[128];
			std::snprintf(got, sizeof(got), "r1 %x r2 %x r3 %x r4 %x r7 %03x ra %03x PC %03x", x[1], x[2], x[3], x[4],
			              x[7], x[31], r.regs[R_PC] & 0xffc);
			check(ok, config, d.name, got);
		});
	}
}

/* Whether one call of `config` returns from a task that loops without
 * reading SP_STATUS or the semaphore. The call runs in a child process,
 * which is killed if it has not returned after `seconds`. */
bool returns_from_endless_loop(Config config, unsigned seconds)
{
	Case c;
	c.code = { itype(011, 3, 3, 1), beq(0, 0, 1, 0), 0, BREAK }; /* addiu r3,r3,1; beq r0,r0,-2; nop */
	std::fflush(nullptr);
	pid_t child = fork();
	if (child < 0)
	{
		std::perror("fork");
		std::exit(2);
	}
	if (child == 0)
	{
		std::memcpy(regs, c.regs, sizeof(regs));
		for (unsigned i = 0; i < IMEM_BASE; i++)
			sp_memory[IMEM_BASE + i] = i < c.code.size() ? c.code[i] : BREAK;
		if (is_parallel(config))
		{
			parallelRSPSetState(&c.state);
			parallelRSPIMEMChanged();
		}
		else
			cxd4SetState(&c.state);
		switch (config)
		{
		case CXD4_TASK: cxd4DoRspCycles(1 << 20); break;
		case CXD4_SLICE: cxd4_run_slice(SLICE); break;
		case PAR_TASK: parallelRSPDoRspCycles(1 << 20); break;
		default: parallelRSPRunSlice(SLICE); break;
		}
		_exit(0);
	}
	const timespec tick = { 0, 20 * 1000 * 1000 };
	for (unsigned waited = 0; waited < seconds * 50; waited++)
	{
		int status;
		if (waitpid(child, &status, WNOHANG) == child)
			return WIFEXITED(status) && WEXITSTATUS(status) == 0;
		nanosleep(&tick, nullptr);
	}
	kill(child, SIGKILL);
	waitpid(child, nullptr, 0);
	return false;
}

/* A task that never reads SP_STATUS or the semaphore still gives the host
 * thread back: when the time slice, or in task mode the budget, is spent. */
void endless_loop_returns()
{
	for (int k = 0; k < CONFIGS; k++)
		check(returns_from_endless_loop(Config(k), 2), config_names[k], "loop without SP_STATUS reads",
		      "the call did not return");
}

/* A picture is the VI's to present, whatever the task: an HVQM movie task
 * (type 7) used to end the frontend's frame each time CXD4 was entered. */
void task_presents_no_frame()
{
	for (int k = 0; k < CONFIGS; k++)
		for (uint32_t type = 0; type < 9; type++)
		{
			std::memset(regs, 0, sizeof(regs));
			std::memset(sp_memory, 0, IMEM_BASE * sizeof(sp_memory[0]));
			sp_memory[0xfc0 / 4] = type;
			for (unsigned i = 0; i < IMEM_BASE; i++)
				sp_memory[IMEM_BASE + i] = BREAK;
			rsp_arch_state state;
			rsp_state_power_on(&state);
			shown_frames = 0;
			switch (Config(k))
			{
			case CXD4_TASK: cxd4SetState(&state); cxd4DoRspCycles(RSP_TASK_UNLIMITED); break;
			case CXD4_SLICE: cxd4SetState(&state); cxd4_run_slice(SLICE); break;
			case PAR_TASK: parallelRSPSetState(&state); parallelRSPIMEMChanged(); parallelRSPDoRspCycles(RSP_TASK_UNLIMITED); break;
			default: parallelRSPSetState(&state); parallelRSPIMEMChanged(); parallelRSPRunSlice(SLICE); break;
			}
			check((regs[R_STATUS] & 1) && !shown_frames, config_names[k], "a task of any type",
			      "type " + std::to_string(type) + " presented " + std::to_string(shown_frames) + " frames");
		}
}
} // namespace

int main()
{
	initiate();
	dma_past_rdram();
	vmacu_clamp();
	vmadl_vmadn_clamp();
	divide_latch();
	dma_address_read_back();
	set_single_step();
	dma_clears_busy();
	branch_in_delay_slot();
	endless_loop_returns();
	task_presents_no_frame();
	if (failures)
	{
		std::fprintf(stderr, "%u failures\n", failures);
		return 1;
	}
	std::printf("rsp run mode semantics: all cases agree in all four configurations\n");
	return 0;
}
