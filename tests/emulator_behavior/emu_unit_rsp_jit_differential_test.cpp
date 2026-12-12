/* Differential test of the paraLLEl-RSP JIT.
 *
 * Every case is a generated RSP program with generated register, DMEM and
 * RDRAM contents. It runs to its halt under a reference and under the JIT
 * through the plugin entry points, and the two must leave the same DMEM,
 * IMEM, RDRAM, SP and DP registers, register file (rsp/rsp_state.h), number
 * of runs and RDP list calls.
 *
 * Two passes:
 *   - "cxd4": the reference is CXD4, the JIT runs at every code generation
 *     level. The programs stay inside what the two RSPs agree on: no VMACU,
 *     VMADL or VMADN (CXD4's vector path returns the unclamped slice when the
 *     accumulator overflows with a middle slice of exactly 0x7fff or 0x8000;
 *     the JIT clamps as documented) and no branch in a delay slot (the two
 *     model that case differently).
 *   - "levels": the reference is the JIT's reference mode (level 0, the C
 *     implementation of every vector instruction), the JIT runs at every
 *     other level. No instruction is excluded, so the inline SIMD is held to
 *     the reference mode on the cases CXD4 cannot judge.
 *
 * A third pass, "slices", covers the instruction budget (parallelRSPRunSlice,
 * parallelRSPRunPrivate), under which a task is issued a few instructions at
 * a time and may stop before any of them. Where the slices end must not
 * change anything:
 *   - the reference is the JIT's reference mode issuing one instruction per
 *     slice, so it stops and resumes before every instruction;
 *   - the JIT at every level then runs the same case under generated slice
 *     lengths, some of them private runs, and at some boundaries the register
 *     file is saved and loaded back, which makes the JIT continue in a newly
 *     dispatched region instead of the one it stopped in;
 *   - the two must agree on the complete state at every boundary of the
 *     second run, and at the halt;
 *   - a program without COP0 and without a branch in a delay slot must also
 *     halt in the state the unbudgeted JIT leaves (the budget changes what
 *     some COP0 accesses do, and how two branches in a row resolve).
 *
 * The generator keeps every program finite without limiting what the
 * instructions compute:
 *   - branches and jumps go forward, except the loop tail
 *     "addiu r30,r30,-1; bgtz r30,back", and nothing else writes r30, so the
 *     number of backward transfers is bounded by r30's initial value;
 *   - a branch in a delay slot goes forward as well. The pair can still move
 *     control back, from the first branch's target to the second's, but only
 *     to a point beyond the pair, so it happens once per execution of the
 *     pair;
 *   - an instruction that must follow its setup (the loop tail's branch, a JR
 *     after the load of its target, an MTC0 after the load of its value) is
 *     never a branch target;
 *   - IMEM outside the program is BREAK, and DMA into IMEM is only generated
 *     in programs without loops, from RDRAM that holds straight-line code.
 *
 * Environment:
 *   RSP_FUZZ_CASES   number of cases per pass (default 600)
 *   RSP_FUZZ_SEED    first seed (default 1); case i uses seed + i
 *   RSP_FUZZ_VERBOSE print the reduced failing program
 *   RSP_FUZZ_MAX_FAILURES stop after this many failing cases (default 8)
 *   RSP_FUZZ_SHOW    run nothing: print the program of the unrestricted case
 *                    RSP_FUZZ_SEED, for a seed that hangs or crashes
 *   RSP_FUZZ_DUMP    compare nothing: print a hash of the JIT's result for
 *                    every unrestricted case, at level RSP_FUZZ_LEVEL
 *                    (default: the highest). Two builds of the JIT agree on a
 *                    seed range when their dumps are equal. With
 *                    RSP_FUZZ_SLICED set the cases run under the instruction
 *                    budget, in generated slices, and the hash also covers
 *                    the state at every slice boundary.
 *   RSP_FUZZ_BENCH   compare nothing: time the generated code. Builds this
 *                    many cases (loops, a vector-heavy mix, no COP0), and
 *                    per round and level compiles them once and times
 *                    RSP_FUZZ_REPS (default 20) runs of each; the rounds
 *                    (RSP_FUZZ_ROUNDS, default 5) alternate the levels.
 *                    Prints the time per case of each level and its ratio
 *                    to level 0 within each round. Only the run loop is
 *                    timed, not the setup of a case.
 */
#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "m64p_plugin.h"
#include "plugin/plugin.h"
#include "rsp/rsp_state.h"

extern "C"
{
unsigned int cxd4DoRspCycles(unsigned int cycles);
void cxd4InitiateRSP(RSP_INFO info, unsigned int *cycle_count);
int cxd4GetState(struct rsp_arch_state *state);
void cxd4SetState(const struct rsp_arch_state *state);
unsigned int parallelRSPDoRspCycles(unsigned int cycles);
void parallelRSPInitiateRSP(RSP_INFO info, unsigned int *cycle_count);
int parallelRSPGetState(struct rsp_arch_state *state);
void parallelRSPSetState(const struct rsp_arch_state *state);
void parallelRSPRunSlice(unsigned instructions);
unsigned parallelRSPRunPrivate(unsigned instructions);
void parallelRSPIMEMChanged(void);
/* Selects the JIT's code generation level when `level` is one, and returns
 * how many the host has. Level 0 is the reference mode. */
unsigned parallelRSPSetCodegenLevel(unsigned level);

/* CXD4 links against these core symbols. */
m64p_rom_header ROM_HEADER;
void DebugMessage(int, const char *, ...) {}
}

/* rsp_state.c's trailer functions read the active plugin table. */
rsp_plugin_functions rsp;

namespace RSP
{
std::string disassemble(uint32_t pc, uint32_t instr);
}

namespace
{
struct Plugin
{
	const char *name;
	unsigned int (*run)(unsigned int);
	int (*get)(struct rsp_arch_state *);
	void (*set)(const struct rsp_arch_state *);
};

const Plugin cxd4 = { "cxd4", cxd4DoRspCycles, cxd4GetState, cxd4SetState };
const Plugin parallel = { "jit", parallelRSPDoRspCycles, parallelRSPGetState, parallelRSPSetState };

enum
{
	SP_WORDS = 0x2000 / 4,
	IMEM_BASE = 0x1000 / 4,
	IMEM_WORDS = 0x1000 / 4,
	/* Both RSPs address RDRAM modulo 8 MiB or more. The generator keeps DMA
	 * below RDRAM_USED; the rest only has to exist. */
	RDRAM_WORDS = 0x800000 / 4,
	RDRAM_USED = 0x40000 / 4,
	REG_STATUS = 4,
	REG_PC = 8,
	REG_MI_INTR = 9,
	MAX_RUNS = 400,
	/* No generated program issues this many instructions. */
	MAX_ISSUED = 1 << 20,
	LOOP_COUNTER = 30,
	TARGET_REGISTER = 29,
	VALUE_REGISTER = 28,
};

RSP_INFO info;
alignas(64) uint32_t sp_memory[SP_WORDS];
alignas(64) uint32_t rdram[RDRAM_WORDS];
uint32_t regs[32];
unsigned rdp_lists, interrupt_checks;

void process_rdp_list(void) { rdp_lists++; }
void check_interrupts(void) { interrupt_checks++; }
void show_cfb(void) {}

void initiate()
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
	info.ProcessRdpList = process_rdp_list;
	info.ShowCFB = show_cfb;
	cxd4InitiateRSP(info, nullptr);
	parallelRSPInitiateRSP(info, nullptr);
}

struct Rng
{
	uint64_t s;
	uint32_t next()
	{
		s ^= s << 13;
		s ^= s >> 7;
		s ^= s << 17;
		return uint32_t((s * 0x2545f4914f6cdd1dull) >> 32);
	}
	uint32_t below(uint32_t n) { return n ? next() % n : 0; }
	bool chance(uint32_t num, uint32_t den) { return below(den) < num; }
};

/* Values at the edges of the 16-bit arithmetic far more often than uniform
 * values would be: the clamps, carries and compares all turn on them. */
uint16_t operand16(Rng &r)
{
	static const uint16_t corners[] = { 0x0000, 0x0001, 0x0002, 0x7fff, 0x8000, 0x8001, 0xffff, 0xfffe,
		                                0x4000, 0xc000, 0x00ff, 0xff00, 0x0080, 0x7ffe, 0x3fff, 0xbfff };
	uint32_t x = r.next();
	if ((x & 15) < 7)
		return corners[(x >> 4) % (sizeof(corners) / sizeof(corners[0]))];
	return uint16_t(x >> 8);
}

uint32_t operand32(Rng &r)
{
	uint32_t x = r.next();
	switch (x & 7)
	{
	case 0:
		return (uint32_t(operand16(r)) << 16) | operand16(r);
	case 1:
		return uint32_t(int32_t(int16_t(operand16(r))));
	case 2:
		return r.next() & 0xfff; /* an address inside DMEM */
	case 3:
		return 0xff0 + r.below(0x20); /* an address near the wrap */
	default:
		return r.next();
	}
}

/* ---- encodings ---- */
uint32_t rtype(unsigned funct, unsigned rd, unsigned rs, unsigned rt, unsigned sa = 0)
{
	return (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | funct;
}
uint32_t itype(unsigned op, unsigned rt, unsigned rs, unsigned imm)
{
	return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xffff);
}
uint32_t ori(unsigned rt, unsigned imm) { return itype(015, rt, 0, imm); }
uint32_t lui(unsigned rt, unsigned imm) { return itype(017, rt, 0, imm); }
uint32_t mtc0(unsigned rt, unsigned rd) { return 0x40800000u | (rt << 16) | (rd << 11); }
uint32_t mfc0(unsigned rt, unsigned rd) { return 0x40000000u | (rt << 16) | (rd << 11); }
const uint32_t BREAK = 0x0000000du;

/* What a pass may generate. */
enum Profile
{
	AGREED,       /* what CXD4 and the JIT both implement the same way */
	UNRESTRICTED, /* every instruction, and branches in delay slots */
	BENCH         /* loops and a vector-heavy mix, for timing */
};

struct Options
{
	bool agreed;
	bool loops;
	bool imem_dma;
	bool cop0;
	bool branch_in_delay_slot;
	bool reserved_vector_ops;
	unsigned vector_weight; /* out of 100 */
};

struct Program
{
	std::vector<uint32_t> code;
	/* False where an instruction relies on the one before it. */
	std::vector<bool> targetable;
	struct Fixup
	{
		unsigned index;
		unsigned distance;
		bool absolute; /* J/JAL and the load of a JR target */
	};
	std::vector<Fixup> fixups;
	unsigned origin; /* word index in IMEM */

	void put(uint32_t word, bool target_ok = true)
	{
		code.push_back(word);
		targetable.push_back(target_ok);
	}
};

struct Generator
{
	Rng &r;
	const Options &opt;
	Program &p;

	/* A register the program may overwrite. */
	unsigned dest()
	{
		unsigned x = r.below(32);
		return (x == LOOP_COUNTER || x == TARGET_REGISTER || x == VALUE_REGISTER) ? 1 + r.below(8) : x;
	}
	unsigned any() { return r.below(32); }

	uint32_t vector_op()
	{
		static const uint8_t common[] = { 0x00, 0x01, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0c, 0x0d, 0x0e, 0x0f,
			                              0x10, 0x11, 0x13, 0x14, 0x15, 0x1d, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25,
			                              0x26, 0x27, 0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x30, 0x31, 0x32, 0x33,
			                              0x34, 0x35, 0x36, 0x37, 0x02, 0x03, 0x0a, 0x0b };
		unsigned funct;
		do
		{
			funct = common[r.below(sizeof(common))];
			if (opt.reserved_vector_ops && r.chance(1, 12))
				funct = r.below(64);
		} while (opt.agreed && (funct == 0x09 || funct == 0x0c || funct == 0x0e)); /* VMACU, VMADL, VMADN */
		unsigned e = r.chance(1, 2) ? 0 : r.below(16);
		/* A small register pool makes results feed later instructions. */
		unsigned pool = r.chance(3, 4) ? 8 : 32;
		return 0x4a000000u | (e << 21) | (r.below(pool) << 16) | (r.below(pool) << 11) | (r.below(pool) << 6) | funct;
	}

	uint32_t vector_memory_op()
	{
		static const uint8_t loads[] = { 0, 1, 2, 3, 4, 4, 4, 5, 6, 7, 8, 9, 11 };
		static const uint8_t stores[] = { 0, 1, 2, 3, 4, 4, 4, 5, 6, 7, 8, 9, 10, 11 };
		bool store = r.chance(1, 2);
		unsigned opc = store ? stores[r.below(sizeof(stores))] : loads[r.below(sizeof(loads))];
		unsigned e = r.chance(2, 3) ? 0 : r.below(16);
		unsigned base = r.chance(1, 2) ? 0 : any();
		return ((store ? 072u : 062u) << 26) | (base << 21) | (r.below(32) << 16) | (opc << 11) | (e << 7) |
		       r.below(128);
	}

	uint32_t cop2_move()
	{
		unsigned e = r.below(16);
		switch (r.below(4))
		{
		case 0:
			return 0x48000000u | (dest() << 16) | (r.below(32) << 11) | (e << 7); /* MFC2 */
		case 1:
			return 0x48400000u | (dest() << 16) | (r.below(32) << 11); /* CFC2 */
		case 2:
			return 0x48800000u | (any() << 16) | (r.below(32) << 11) | (e << 7); /* MTC2 */
		default:
			return 0x48c00000u | (any() << 16) | (r.below(32) << 11); /* CTC2 */
		}
	}

	uint32_t scalar_op()
	{
		static const uint8_t functs[] = { 000, 002, 003, 004, 006, 007, 040, 041, 042, 043,
			                              044, 045, 046, 047, 052, 053 };
		static const uint8_t imm_ops[] = { 010, 011, 012, 013, 014, 015, 016, 017 };
		if (r.chance(1, 2))
			return rtype(functs[r.below(sizeof(functs))], dest(), any(), any(), r.below(32));
		return itype(imm_ops[r.below(sizeof(imm_ops))], dest(), any(), operand16(r));
	}

	uint32_t scalar_memory_op()
	{
		static const uint8_t loads[] = { 040, 041, 043, 044, 045, 047 };
		static const uint8_t stores[] = { 050, 051, 053 };
		unsigned base = r.chance(1, 3) ? 0 : any();
		if (r.chance(1, 2))
			return itype(loads[r.below(sizeof(loads))], dest(), base, r.next());
		return itype(stores[r.below(sizeof(stores))], any(), base, r.next());
	}

	/* A value loaded into VALUE_REGISTER and moved to an SP register. The
	 * words stay together, so the SP register only receives generated values. */
	void cop0_write(unsigned rd, uint32_t value, bool first_is_target = true)
	{
		if (value > 0xffff)
		{
			p.put(lui(VALUE_REGISTER, value >> 16), first_is_target);
			p.put(itype(015, VALUE_REGISTER, VALUE_REGISTER, value & 0xffff), false);
		}
		else
			p.put(ori(VALUE_REGISTER, value), first_is_target);
		p.put(mtc0(VALUE_REGISTER, rd), false);
	}

	/* One transfer: address, RDRAM address and length written together, so
	 * the RDRAM range is always the generated one.
	 *
	 * Programs that may load code keep RDRAM read-only (it then holds only
	 * straight-line code). The others never load IMEM. */
	void dma()
	{
		bool to_imem = opt.imem_dma && r.chance(1, 2);
		bool read = opt.imem_dma || r.chance(1, 2);
		unsigned mem = r.below(0x1000) & 0xff8;
		if (to_imem || (!read && r.chance(1, 8)))
			mem |= 0x1000;
		unsigned dram, length;
		if (opt.imem_dma)
		{
			dram = r.below(0x7000) & ~7u;
			length = r.below(0x100);
		}
		else
		{
			dram = 0x8000 + (r.below(0x8000) & ~7u);
			length = r.chance(3, 4) ? r.below(0x80) : r.below(0x1000);
			if (r.chance(1, 8))
				length |= (r.below(3) << 12) | ((r.below(0x200) & 0xff8) << 20); /* rows and a skip */
		}
		cop0_write(0, mem);
		cop0_write(1, dram, false);
		cop0_write(read ? 2 : 3, length, false);
	}

	void cop0()
	{
		switch (r.below(10))
		{
		case 0:
		case 1:
		case 2:
			p.put(mfc0(dest(), 4)); /* SP_STATUS poll: may yield */
			break;
		case 3:
			p.put(mfc0(dest(), r.below(16)));
			break;
		case 4:
			p.put(mfc0(dest(), 7)); /* semaphore test-and-set */
			break;
		case 5:
			p.put(mtc0(any(), 7)); /* semaphore release */
			break;
		case 6:
		case 7:
		{
			/* SP_STATUS write: each of interrupt, interrupt-on-break and the
			 * eight signals is set, cleared or left; BROKE may be cleared; a
			 * self-halt now and then. Never single step, and never both the
			 * set and the clear bit of one flag. */
			uint32_t value = r.chance(1, 4) ? 4 : 0;
			for (unsigned bit = 3; bit < 25; bit += 2)
			{
				if (bit == 5)
					continue;
				unsigned choice = r.below(4);
				if (choice < 2)
					value |= 1u << (bit + choice);
			}
			if (r.chance(1, 6))
				value |= 2; /* SET_HALT */
			cop0_write(4, value);
			break;
		}
		default:
			dma();
			break;
		}
	}

	void branch_or_jump()
	{
		/* Distance 0 targets the branch's own delay slot. */
		unsigned distance = r.chance(1, 10) ? 0 : 1 + r.below(r.chance(1, 4) ? 40 : 6);
		unsigned index = unsigned(p.code.size());
		switch (r.below(12))
		{
		case 0:
			p.put(itype(004, any(), any(), 0)); /* BEQ */
			break;
		case 1:
			p.put(itype(005, any(), any(), 0)); /* BNE */
			break;
		case 2:
			p.put(itype(006, 0, any(), 0)); /* BLEZ */
			break;
		case 3:
			p.put(itype(007, 0, any(), 0)); /* BGTZ */
			break;
		case 4:
			p.put(itype(001, 000, any(), 0)); /* BLTZ */
			break;
		case 5:
			p.put(itype(001, 001, any(), 0)); /* BGEZ */
			break;
		case 6:
			p.put(itype(001, 020, any(), 0)); /* BLTZAL */
			break;
		case 7:
			p.put(itype(001, 021, any(), 0)); /* BGEZAL */
			break;
		case 8:
			p.put(002u << 26); /* J */
			p.fixups.push_back({ index, distance, true });
			return;
		case 9:
			p.put(003u << 26); /* JAL */
			p.fixups.push_back({ index, distance, true });
			return;
		default:
		{
			/* JR / JALR through TARGET_REGISTER, loaded just before; now and
			 * then with bits set that the jump must ignore. */
			p.put(ori(TARGET_REGISTER, r.chance(1, 4) ? r.below(4) : 0));
			unsigned extra = 0;
			if (r.chance(1, 4))
			{
				p.put(lui(VALUE_REGISTER, r.next() & 0xffff), false);
				p.put(rtype(045, TARGET_REGISTER, TARGET_REGISTER, VALUE_REGISTER), false);
				extra = 2;
			}
			if (r.chance(1, 2))
				p.put(rtype(010, 0, TARGET_REGISTER, 0), false);
			else
				p.put(rtype(011, dest(), TARGET_REGISTER, 0), false);
			p.fixups.push_back({ index, distance + extra + 1, true });
			return;
		}
		}
		p.fixups.push_back({ index, distance, false });
	}

	void plain()
	{
		unsigned x = r.below(100);
		if (x < opt.vector_weight)
			p.put(vector_op());
		else if (x < opt.vector_weight + (100 - opt.vector_weight) * 25 / 100)
			p.put(vector_memory_op());
		else if (x < opt.vector_weight + (100 - opt.vector_weight) * 40 / 100)
			p.put(cop2_move());
		else if (x < opt.vector_weight + (100 - opt.vector_weight) * 75 / 100)
			p.put(scalar_op());
		else if (x < opt.vector_weight + (100 - opt.vector_weight) * 97 / 100)
			p.put(scalar_memory_op());
		else if (opt.cop0)
			cop0();
		else
			p.put(0);
	}

	void delay_slot()
	{
		if (opt.branch_in_delay_slot && r.chance(1, 12))
			branch_or_jump();
		else
			plain();
	}

	void generate(unsigned length)
	{
		std::vector<unsigned> loop_heads;
		while (p.code.size() < length)
		{
			unsigned x = r.below(100);
			if (x < 7)
			{
				branch_or_jump();
				delay_slot();
			}
			else if (opt.loops && x < 10)
				loop_heads.push_back(unsigned(p.code.size()));
			else if (opt.loops && x < 14 && !loop_heads.empty())
			{
				unsigned head = loop_heads.back();
				loop_heads.pop_back();
				unsigned index = unsigned(p.code.size()) + 1;
				p.put(itype(011, LOOP_COUNTER, LOOP_COUNTER, 0xffff));
				p.put(itype(007, 0, LOOP_COUNTER, (head - (index + 1)) & 0xffff), false);
				plain();
			}
			else if (x < 15 && r.chance(1, 6))
				p.put(BREAK); /* a BREAK that a branch may skip */
			else
				plain();
		}
		p.put(BREAK);
		resolve();
	}

	void resolve()
	{
		unsigned count = unsigned(p.code.size());
		for (const auto &f : p.fixups)
		{
			unsigned target = f.index + 1 + f.distance;
			while (target < count && !p.targetable[target])
				target++;
			/* Past the end is the BREAK that fills IMEM. */
			unsigned word = (p.origin + target) & 0x3ff;
			if (f.absolute && (p.code[f.index] >> 26) == 015)
				p.code[f.index] |= word << 2;
			else if (f.absolute)
				p.code[f.index] |= word;
			else
				p.code[f.index] |= (target - (f.index + 1)) & 0xffff;
		}
	}
};

struct Case
{
	uint32_t sp[SP_WORDS];
	std::vector<uint32_t> ram; /* RDRAM_USED words */
	uint32_t regs[32];
	rsp_arch_state state;
	unsigned origin, length;
	Profile profile;
	/* Neither COP0 nor a branch in a delay slot. */
	bool plain;
};

void build_case(uint64_t seed, Profile profile, Case &c)
{
	Rng r = { seed * 0x9e3779b97f4a7c15ull + 0x632be59bd9b4e019ull };
	for (unsigned i = 0; i < 8; i++)
		r.next();

	c.profile = profile;
	c.plain = false;
	Options opt = {};
	opt.agreed = profile == AGREED;
	opt.loops = r.chance(1, 2);
	opt.cop0 = r.chance(2, 3);
	opt.imem_dma = opt.cop0 && !opt.loops && r.chance(1, 3);
	opt.branch_in_delay_slot = r.chance(1, 3) && profile == UNRESTRICTED;
	opt.reserved_vector_ops = r.chance(1, 4);
	static const unsigned weights[] = { 0, 30, 60, 85, 95 };
	opt.vector_weight = weights[r.below(5)];

	unsigned length;
	switch (r.below(8))
	{
	case 0:
		length = 1 + r.below(8);
		break;
	case 1:
		length = 200 + r.below(600);
		break;
	default:
		length = 8 + r.below(120);
		break;
	}
	if (profile == BENCH)
	{
		/* Shaped like microcode work: long, looping, mostly vector, and no
		 * COP0 (whose C calls would be timed too). No extra draws, so the
		 * other profiles' sequences stay as they are. */
		opt.loops = true;
		opt.cop0 = false;
		opt.imem_dma = false;
		opt.branch_in_delay_slot = false;
		opt.reserved_vector_ops = false;
		opt.vector_weight = (length & 1) ? 95 : 85;
		length = 200 + length % 600;
	}
	c.plain = !opt.cop0 && !opt.branch_in_delay_slot;
	Program p;
	p.origin = r.chance(1, 3) ? r.below(IMEM_WORDS) : 0;
	if (r.chance(1, 16))
		p.origin = IMEM_WORDS - 1 - r.below(length + 1 < IMEM_WORDS ? length + 1 : 1); /* runs off the end of IMEM */
	Generator g = { r, opt, p };
	g.generate(length);
	if (profile == BENCH)
	{
		/* BLEZ r0 becomes BEQ r0,r0 (also always taken): the Lightning JIT
		 * hangs on some BLEZ r0 whose delay slot is a branch target, and
		 * the bench must run on it too. */
		for (uint32_t &word : p.code)
			if ((word >> 26) == 006 && ((word >> 21) & 31) == 0)
				word = (004u << 26) | (word & 0xffff);
	}

	for (unsigned i = 0; i < IMEM_BASE; i++)
		c.sp[i] = r.chance(1, 3) ? operand32(r) : r.next();
	for (unsigned i = 0; i < IMEM_WORDS; i++)
		c.sp[IMEM_BASE + i] = BREAK;
	/* A program that reaches the end of IMEM continues at 0, into BREAK. */
	for (unsigned i = 0; i < p.code.size() && i < IMEM_WORDS; i++)
		c.sp[IMEM_BASE + ((p.origin + i) & 0x3ff)] = p.code[i];
	c.origin = p.origin;
	c.length = unsigned(p.code.size());

	c.ram.resize(RDRAM_USED);
	for (unsigned i = 0; i < RDRAM_USED; i++)
		c.ram[i] = r.next();
	if (opt.imem_dma)
	{
		/* What DMA may load as code: straight-line instructions with a BREAK
		 * at least every eighth word. */
		Options plain_opt = opt;
		plain_opt.cop0 = false;
		Program scratch;
		Generator sg = { r, plain_opt, scratch };
		for (unsigned i = 0; i < 0x8000 / 4; i++)
		{
			scratch.code.clear();
			scratch.targetable.clear();
			sg.plain();
			c.ram[i] = (i & 7) == 7 || r.chance(1, 10) ? BREAK : scratch.code[0];
		}
	}

	std::memset(c.regs, 0, sizeof(c.regs));
	c.regs[REG_PC] = (p.origin << 2) & 0xfff;
	c.regs[7] = r.chance(1, 4); /* semaphore already held */
	c.regs[REG_STATUS] = r.chance(1, 4) ? (r.next() & 0x7f80u) : 0; /* signals, not HALT/BROKE/SSTEP */
	if (r.chance(1, 8))
		c.regs[REG_STATUS] |= 0x40; /* interrupt on BREAK */
	for (unsigned i = 10; i < 18; i++)
		c.regs[i] = r.chance(1, 2) ? r.next() : 0;

	std::memset(&c.state, 0, sizeof(c.state));
	for (unsigned i = 1; i < 32; i++)
		c.state.sr[i] = operand32(r);
	c.state.sr[LOOP_COUNTER] = opt.loops ? r.below(7) : 0;
	if (profile == BENCH)
		c.state.sr[LOOP_COUNTER] = 1024; /* total backward transfers */
	for (unsigned v = 0; v < 32; v++)
		for (unsigned i = 0; i < 8; i++)
			c.state.vr[v][i] = operand16(r);
	for (unsigned s = 0; s < 3; s++)
		for (unsigned i = 0; i < 8; i++)
			c.state.acc[s][i] = operand16(r);
	c.state.vco = uint16_t(r.next());
	c.state.vcc = uint16_t(r.next());
	c.state.vce = uint8_t(r.next());
	c.state.div_in = operand16(r);
	c.state.div_out = operand16(r);
	c.state.dp = r.chance(1, 2);
	static const uint32_t timeouts[] = { 0x7fff, 0x7fff, 16, 1, 2, 3, 9 };
	c.state.status_timeout = timeouts[r.below(7)];
}

struct Result
{
	uint32_t sp[SP_WORDS];
	std::vector<uint32_t> ram;
	uint32_t regs[32];
	rsp_arch_state state;
	int have_state;
	unsigned runs, rdp_lists;
	uint32_t interrupts;
	bool finished;
};

void run_case(const Plugin &plugin, const Case &c, Result &out)
{
	std::memcpy(sp_memory, c.sp, sizeof(sp_memory));
	std::memcpy(rdram, c.ram.data(), RDRAM_USED * 4);
	std::memcpy(regs, c.regs, sizeof(regs));
	rdp_lists = interrupt_checks = 0;
	plugin.set(&c.state);

	/* Between runs the CPU would take the SP interrupt and acknowledge it;
	 * which runs raised it is part of the result. */
	unsigned runs = 0;
	uint32_t interrupts = 0;
	while (!(regs[REG_STATUS] & 1) && runs < MAX_RUNS)
	{
		plugin.run(1);
		runs++;
		interrupts = interrupts * 31 + (regs[REG_MI_INTR] & 1) + 1;
		regs[REG_MI_INTR] &= ~1u;
	}
	out.interrupts = interrupts;

	out.finished = (regs[REG_STATUS] & 1) != 0;
	std::memcpy(out.sp, sp_memory, sizeof(sp_memory));
	out.ram.assign(rdram, rdram + RDRAM_USED);
	std::memcpy(out.regs, regs, sizeof(regs));
	std::memset(&out.state, 0, sizeof(out.state));
	out.have_state = plugin.get(&out.state);
	out.runs = runs;
	out.rdp_lists = rdp_lists;
}

/* Everything a savestate or the CPU could read between two slices. */
uint64_t boundary_hash()
{
	rsp_arch_state state;
	std::memset(&state, 0, sizeof(state));
	parallelRSPGetState(&state);

	uint64_t h = 0xcbf29ce484222325ull;
	auto mix = [&h](const uint32_t *words, size_t count) {
		for (size_t i = 0; i < count; i++)
			h = (h ^ words[i]) * 0x100000001b3ull;
	};
	uint32_t packed[sizeof(state) / 4 + 1] = {};
	std::memcpy(packed, &state, sizeof(state));
	mix(packed, sizeof(packed) / 4);
	mix(regs, 32);
	mix(sp_memory, SP_WORDS);
	return h;
}

/* One sliced run of a case. With `schedule` null every slice issues one
 * instruction and `boundaries` receives the state hash after each. Otherwise
 * the slice lengths come from `schedule`, and `boundaries` receives, per
 * boundary, the number of instructions issued so far and the hash there. */
void run_sliced(const Case &c, Rng *schedule, Result &out, std::vector<uint64_t> &boundaries)
{
	std::memcpy(sp_memory, c.sp, sizeof(sp_memory));
	std::memcpy(rdram, c.ram.data(), RDRAM_USED * 4);
	std::memcpy(regs, c.regs, sizeof(regs));
	rdp_lists = interrupt_checks = 0;
	parallelRSPSetState(&c.state);
	parallelRSPIMEMChanged();

	boundaries.clear();
	uint64_t issued = 0;
	bool blocked = false; /* the last private run stopped before an instruction */
	while (!(regs[REG_STATUS] & 1) && issued < MAX_ISSUED)
	{
		if (!schedule)
		{
			parallelRSPRunSlice(1);
			issued++;
			if (!(regs[REG_STATUS] & 1))
				boundaries.push_back(boundary_hash());
			continue;
		}

		unsigned length;
		switch (schedule->below(8))
		{
		case 0:
			length = 1;
			break;
		case 1:
			length = 1 + schedule->below(400);
			break;
		case 2:
			length = schedule->chance(1, 4) ? unsigned(MAX_ISSUED) : 64;
			break;
		default:
			length = 1 + schedule->below(24);
			break;
		}
		if (!blocked && schedule->chance(1, 4))
		{
			unsigned done = parallelRSPRunPrivate(length);
			blocked = done != length;
			issued += done;
		}
		else
		{
			parallelRSPRunSlice(length);
			blocked = false;
			issued += length;
		}
		if (regs[REG_STATUS] & 1)
			break;

		if (schedule->chance(1, 4))
		{
			/* As a savestate does: the JIT loses its place in the region. */
			rsp_arch_state state;
			std::memset(&state, 0, sizeof(state));
			parallelRSPGetState(&state);
			parallelRSPSetState(&state);
		}
		boundaries.push_back(issued);
		boundaries.push_back(boundary_hash());
	}

	/* As run_case reports a task that halts in its first run. */
	out.runs = 1;
	out.interrupts = (regs[REG_MI_INTR] & 1) + 1;
	regs[REG_MI_INTR] &= ~1u;
	out.finished = (regs[REG_STATUS] & 1) != 0;
	std::memcpy(out.sp, sp_memory, sizeof(sp_memory));
	out.ram.assign(rdram, rdram + RDRAM_USED);
	std::memcpy(out.regs, regs, sizeof(regs));
	std::memset(&out.state, 0, sizeof(out.state));
	out.have_state = parallelRSPGetState(&out.state);
	out.rdp_lists = rdp_lists;
}

/* run_case's run loop alone, timed. */
double timed_run(const Plugin &plugin, const Case &c)
{
	std::memcpy(sp_memory, c.sp, sizeof(sp_memory));
	std::memcpy(rdram, c.ram.data(), RDRAM_USED * 4);
	std::memcpy(regs, c.regs, sizeof(regs));
	rdp_lists = interrupt_checks = 0;
	plugin.set(&c.state);

	auto start = std::chrono::steady_clock::now();
	unsigned runs = 0;
	while (!(regs[REG_STATUS] & 1) && runs < MAX_RUNS)
	{
		plugin.run(1);
		runs++;
		regs[REG_MI_INTR] &= ~1u;
	}
	return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
}

void bench(unsigned count, unsigned reps, unsigned rounds, uint64_t first, unsigned levels)
{
	std::vector<Case> cases(count);
	for (unsigned i = 0; i < count; i++)
		build_case(first + i, BENCH, cases[i]);

	/* ns[round][level]: time per case. */
	std::vector<std::vector<double>> ns(rounds, std::vector<double>(levels));
	for (unsigned round = 0; round < rounds; round++)
	{
		for (unsigned n = 0; n < levels; n++)
		{
			/* Alternate the order so drift does not favour one level. */
			unsigned level = (round & 1) ? levels - 1 - n : n;
			parallelRSPSetCodegenLevel(level);
			for (const Case &c : cases)
				timed_run(parallel, c); /* compiles */
			double total = 0;
			for (unsigned rep = 0; rep < reps; rep++)
				for (const Case &c : cases)
					total += timed_run(parallel, c);
			ns[round][level] = total / (double(reps) * count);
		}
	}

	std::printf("%u cases from seed %" PRIu64 ", %u runs each per round, %u rounds\n", count, first, reps, rounds);
	std::printf("level  ns/case (median)  ratio to level 0 (median, min, max over rounds)\n");
	for (unsigned level = 0; level < levels; level++)
	{
		std::vector<double> t, ratio;
		for (unsigned round = 0; round < rounds; round++)
		{
			t.push_back(ns[round][level]);
			ratio.push_back(ns[round][level] / ns[round][0]);
		}
		std::sort(t.begin(), t.end());
		std::sort(ratio.begin(), ratio.end());
		std::printf("%5u  %16.0f  %.3f  %.3f  %.3f\n", level, t[rounds / 2], ratio[rounds / 2], ratio.front(),
		            ratio.back());
	}
}

/* Returns an empty string when the results agree, else the first difference. */
std::string compare(const Result &a, const Result &b, bool same_implementation)
{
	char text[160];
	if (a.finished != b.finished)
		return "one side did not halt";
	if (a.interrupts != b.interrupts && a.runs == b.runs)
		return "SP interrupts raised";
	if (a.runs != b.runs)
	{
		std::snprintf(text, sizeof(text), "runs %u vs %u", a.runs, b.runs);
		return text;
	}
	for (unsigned i = 0; i < 32; i++)
		if (a.regs[i] != b.regs[i])
		{
			std::snprintf(text, sizeof(text), "SP/DP register slot %u: %08x vs %08x", i, a.regs[i], b.regs[i]);
			return text;
		}
	for (unsigned i = 0; i < SP_WORDS; i++)
		if (a.sp[i] != b.sp[i])
		{
			std::snprintf(text, sizeof(text), "%s 0x%03x: %08x vs %08x", i < IMEM_BASE ? "DMEM" : "IMEM",
			              (i * 4) & 0xfff, a.sp[i], b.sp[i]);
			return text;
		}
	for (unsigned i = 0; i < RDRAM_USED; i++)
		if (a.ram[i] != b.ram[i])
		{
			std::snprintf(text, sizeof(text), "RDRAM 0x%06x: %08x vs %08x", i * 4, a.ram[i], b.ram[i]);
			return text;
		}
	if (a.have_state != b.have_state)
		return "GetState availability";
	const rsp_arch_state &x = a.state, &y = b.state;
	for (unsigned i = 0; i < 32; i++)
		if (x.sr[i] != y.sr[i])
		{
			std::snprintf(text, sizeof(text), "r%u: %08x vs %08x", i, x.sr[i], y.sr[i]);
			return text;
		}
	for (unsigned v = 0; v < 32; v++)
		for (unsigned i = 0; i < 8; i++)
			if (x.vr[v][i] != y.vr[v][i])
			{
				std::snprintf(text, sizeof(text), "v%u[%u]: %04x vs %04x", v, i, x.vr[v][i], y.vr[v][i]);
				return text;
			}
	static const char *const slices[] = { "hi", "md", "lo" };
	for (unsigned s = 0; s < 3; s++)
		for (unsigned i = 0; i < 8; i++)
			if (x.acc[s][i] != y.acc[s][i])
			{
				std::snprintf(text, sizeof(text), "acc_%s[%u]: %04x vs %04x", slices[s], i, x.acc[s][i], y.acc[s][i]);
				return text;
			}
	if (x.vco != y.vco || x.vcc != y.vcc || x.vce != y.vce)
	{
		std::snprintf(text, sizeof(text), "flags vco %04x/%04x vcc %04x/%04x vce %02x/%02x", x.vco, y.vco, x.vcc,
		              y.vcc, x.vce, y.vce);
		return text;
	}
	/* The divide input latch is only read while dp is set (VRCPL/VRSQL after
	 * VRCPH/VRSQH); the two RSPs leave different values in it otherwise. */
	if (((x.dp || same_implementation) && x.div_in != y.div_in) || x.div_out != y.div_out || x.dp != y.dp)
	{
		std::snprintf(text, sizeof(text), "divide latches in %04x/%04x out %04x/%04x dp %u/%u", x.div_in, y.div_in,
		              x.div_out, y.div_out, x.dp, y.dp);
		return text;
	}
	if (x.status_timeout != y.status_timeout)
		return "status timeout";
	/* CheckInterrupts is not compared: the plugins call it at different
	 * points of their run loops, and the core raises SP interrupts itself. */
	if (a.rdp_lists != b.rdp_lists)
		return "ProcessRdpList calls";
	return std::string();
}

/* Runs the case under its profile's reference and under the JIT at `level`. */
std::string difference(const Case &c, unsigned level)
{
	static Result reference, jit;
	bool levels = c.profile == UNRESTRICTED;
	if (levels)
		parallelRSPSetCodegenLevel(0);
	run_case(levels ? parallel : cxd4, c, reference);
	if (!reference.finished)
		return "generator: the program did not halt under the reference";
	if (reference.regs[1] >= RDRAM_USED * 4)
		return "generator: DMA left the RDRAM window";
	parallelRSPSetCodegenLevel(level);
	run_case(parallel, c, jit);
	return compare(reference, jit, levels);
}

/* The slices pass: `level` under generated slices against the reference mode
 * stopping before every instruction, and both against the unbudgeted JIT
 * where the budget changes nothing. */
std::string slice_difference(const Case &c, uint64_t seed, unsigned level)
{
	static Result reference, jit, unbudgeted;
	static std::vector<uint64_t> every, cuts;
	char text[160];

	parallelRSPSetCodegenLevel(0);
	run_sliced(c, nullptr, reference, every);
	if (!reference.finished)
		return "generator: the program did not halt under the instruction budget";

	if (c.plain)
	{
		run_case(parallel, c, unbudgeted);
		std::string d = compare(unbudgeted, reference, true);
		if (!d.empty())
			return "budgeted against unbudgeted: " + d;
	}

	parallelRSPSetCodegenLevel(level);
	Rng schedule = { (seed + 1) * 0xd1342543de82ef95ull + level };
	run_sliced(c, &schedule, jit, cuts);
	for (size_t i = 0; i < cuts.size(); i += 2)
	{
		uint64_t issued = cuts[i];
		if (issued == 0)
			continue; /* a private run that could not start */
		if (issued > every.size())
			return "the sliced run outlasted the reference";
		if (every[issued - 1] != cuts[i + 1])
		{
			std::snprintf(text, sizeof(text), "state after %" PRIu64 " instructions, at slice boundary %zu", issued,
			              i / 2);
			return text;
		}
	}
	return compare(reference, jit, true);
}

/* FNV-1a over everything compare() looks at. */
uint64_t result_hash(const Result &x)
{
	uint64_t h = 0xcbf29ce484222325ull;
	auto mix = [&h](const void *data, size_t size) {
		const unsigned char *bytes = static_cast<const unsigned char *>(data);
		for (size_t i = 0; i < size; i++)
			h = (h ^ bytes[i]) * 0x100000001b3ull;
	};
	uint32_t scalars[] = { x.finished, x.interrupts, x.runs, x.rdp_lists, uint32_t(x.have_state), x.state.vco,
		                   x.state.vcc, x.state.vce, uint32_t(uint16_t(x.state.div_in)),
		                   uint32_t(uint16_t(x.state.div_out)), x.state.dp, x.state.status_timeout };
	mix(scalars, sizeof(scalars));
	mix(x.regs, sizeof(x.regs));
	mix(x.sp, sizeof(x.sp));
	mix(x.ram.data(), x.ram.size() * sizeof(uint32_t));
	mix(x.state.sr, sizeof(x.state.sr));
	mix(x.state.vr, sizeof(x.state.vr));
	mix(x.state.acc, sizeof(x.state.acc));
	return h;
}

/* True for the instructions the generator's termination argument rests on:
 * those that write the loop counter or the registers a JR or MTC0 takes its
 * operand from. */
bool is_structural(uint32_t word)
{
	unsigned op = word >> 26, rt = (word >> 16) & 31, rd = (word >> 11) & 31;
	if (op == 0)
		return rd >= VALUE_REGISTER && rd <= LOOP_COUNTER;
	return op >= 010 && op <= 017 && rt >= VALUE_REGISTER && rt <= LOOP_COUNTER;
}

/* Replaces instructions by NOP while the case still fails, so the report is
 * the part of the program that matters. */
void reduce_and_print(Case c, unsigned level, uint64_t seed = 0, bool slices = false)
{
	auto difference = [seed, slices](const Case &candidate, unsigned at) {
		return slices ? slice_difference(candidate, seed, at) : ::difference(candidate, at);
	};
	for (unsigned pass = 0; pass < 2; pass++)
		for (unsigned i = c.length; i-- > 0;)
		{
			uint32_t &word = c.sp[IMEM_BASE + ((c.origin + i) & 0x3ff)];
			uint32_t saved = word;
			if (saved == 0 || is_structural(saved))
				continue;
			word = 0;
			std::string d = difference(c, level);
			if (d.empty() || d.compare(0, 10, "generator:") == 0)
				word = saved;
		}
	std::fprintf(stderr, "  reduced program (%s):\n", difference(c, level).c_str());
	for (unsigned i = 0; i < c.length; i++)
	{
		unsigned index = (c.origin + i) & 0x3ff;
		uint32_t word = c.sp[IMEM_BASE + index];
		if (word && !is_structural(word))
			std::fprintf(stderr, "    %03x: %08x  %s\n", index * 4, word, RSP::disassemble(index * 4, word).c_str());
	}
}
} // namespace

int main()
{
	const char *env = std::getenv("RSP_FUZZ_CASES");
	uint64_t cases = env ? std::strtoull(env, nullptr, 0) : 600;
	env = std::getenv("RSP_FUZZ_SEED");
	uint64_t first = env ? std::strtoull(env, nullptr, 0) : 1;
	bool verbose = std::getenv("RSP_FUZZ_VERBOSE") != nullptr;
	env = std::getenv("RSP_FUZZ_MAX_FAILURES");
	unsigned max_failures = env ? unsigned(std::strtoul(env, nullptr, 0)) : 8;

	initiate();
	/* An out-of-range level selects nothing and returns the count. */
	unsigned levels = parallelRSPSetCodegenLevel(~0u);
	static Case c;

	if (std::getenv("RSP_FUZZ_SHOW"))
	{
		/* The program of one unrestricted case, for a seed that hangs or
		 * crashes before the reducer can print it. */
		build_case(first, UNRESTRICTED, c);
		for (unsigned i = 0; i < c.length; i++)
		{
			unsigned index = (c.origin + i) & 0x3ff;
			uint32_t word = c.sp[IMEM_BASE + index];
			std::printf("%03x: %08x  %s\n", index * 4, word, RSP::disassemble(index * 4, word).c_str());
		}
		return 0;
	}

	if (std::getenv("RSP_FUZZ_BENCH"))
	{
		unsigned count = unsigned(std::strtoul(std::getenv("RSP_FUZZ_BENCH"), nullptr, 0));
		env = std::getenv("RSP_FUZZ_REPS");
		unsigned reps = env ? unsigned(std::strtoul(env, nullptr, 0)) : 20;
		env = std::getenv("RSP_FUZZ_ROUNDS");
		unsigned rounds = env ? unsigned(std::strtoul(env, nullptr, 0)) : 5;
		bench(count ? count : 200, reps ? reps : 1, rounds ? rounds : 1, first, levels);
		return 0;
	}

	if (std::getenv("RSP_FUZZ_DUMP"))
	{
		env = std::getenv("RSP_FUZZ_LEVEL");
		parallelRSPSetCodegenLevel(env ? unsigned(std::strtoul(env, nullptr, 0)) : levels - 1);
		bool sliced = std::getenv("RSP_FUZZ_SLICED") != nullptr;
		static Result result;
		static std::vector<uint64_t> cuts;
		for (uint64_t i = 0; i < cases; i++)
		{
			build_case(first + i, UNRESTRICTED, c);
			uint64_t hash;
			if (sliced)
			{
				Rng schedule = { (first + i + 1) * 0xd1342543de82ef95ull };
				run_sliced(c, &schedule, result, cuts);
				hash = result_hash(result);
				for (uint64_t cut : cuts)
					hash = (hash ^ cut) * 0x100000001b3ull;
			}
			else
			{
				run_case(parallel, c, result);
				hash = result_hash(result);
			}
			std::printf("%" PRIu64 " %016" PRIx64 "\n", first + i, hash);
		}
		return 0;
	}

	static const struct
	{
		const char *name;
		Profile profile;
		unsigned first_level;
	} passes[] = { { "cxd4", AGREED, 0 }, { "levels", UNRESTRICTED, 1 } };

	unsigned failures = 0;
	for (const auto &pass : passes)
	{
		for (uint64_t i = 0; i < cases && failures < max_failures; i++)
		{
			build_case(first + i, pass.profile, c);
			for (unsigned level = pass.first_level; level < levels; level++)
			{
				std::string d = difference(c, level);
				if (d.empty())
					continue;
				failures++;
				std::fprintf(stderr, "%s seed %" PRIu64 " level %u: %s\n", pass.name, first + i, level, d.c_str());
				if (verbose && d.compare(0, 10, "generator:") != 0)
					reduce_and_print(c, level);
				break;
			}
		}
	}
	for (uint64_t i = 0; i < cases && failures < max_failures; i++)
	{
		build_case(first + i, UNRESTRICTED, c);
		for (unsigned level = 0; level < levels; level++)
		{
			std::string d = slice_difference(c, first + i, level);
			if (d.empty())
				continue;
			failures++;
			std::fprintf(stderr, "slices seed %" PRIu64 " level %u: %s\n", first + i, level, d.c_str());
			if (verbose && d.compare(0, 10, "generator:") != 0)
				reduce_and_print(c, level, first + i, true);
			break;
		}
	}
	if (failures)
	{
		std::fprintf(stderr, "%u failing case(s)\n", failures);
		return 1;
	}
	std::printf("%" PRIu64 " cases per pass from seed %" PRIu64 ": the JIT agrees with CXD4 at %u level(s), and its "
	            "inline levels with its reference mode, also when sliced\n",
	            cases, first, levels);
	return 0;
}
