#ifndef RSP_JIT_COMPILER_HPP__
#define RSP_JIT_COMPILER_HPP__

// Internal to the RSP recompiler: the per-region compiler shared by
// rsp_jit.cpp (analysis, control flow, scalar unit) and rsp_jit_vu.cpp
// (vector unit). Nothing outside those two files includes this.

#include <asmjit/ujit.h>

#include <functional>
#include <stddef.h>
#include <stdint.h>
#include <vector>

#include "rsp_op.hpp"
#include "rsp_jit_charge.hpp"
#include "state.hpp"

namespace RSP
{
namespace JIT
{
// Host constants that generated code reads through the state pointer, so no
// instruction needs an absolute address or a register for a constant pool.
struct alignas(16) Constants
{
	// Byte-shuffle key per element specifier (the operand broadcast of vt).
	uint8_t element_key[16][16];
	// Lane i holds 1 << i: turns a lane mask into one bit per lane.
	uint16_t lane_bit[8];
	// Lane masks by element count: lane_mask[n] has the first n lanes set.
	uint16_t lane_mask[9][8];
};

// What a compiled region receives: the architectural state first, so the
// plugin glue and the C helpers share the pointer.
struct alignas(64) Context
{
	CPUState state;
	Constants k;
	// Under the instruction budget: the instruction of the region in
	// state.resume_entry to continue at, written by the region when it runs
	// out of budget and consumed by its entry. Zero means "from the start".
	uint32_t resume_index = 0;
	// Under stall timing: the id of the pipeline state in the ChargeTable
	// while a timed region runs, and the head it left at (MODE_CHARGE).
	uint32_t pipe = 0;
	ChargeHead *head = nullptr;
};

// How a region is compiled.
enum BlockKind : unsigned
{
	BLOCK_PLAIN,    // no budget: a task, or a prefix the dispatcher charged
	BLOCK_BUDGETED, // one instruction per unit of budget (emit_budget_check)
	BLOCK_TIMED     // stall timing charged at its heads (emit_charge_head)
};

struct CodegenLevel
{
	const char *name;
	// False for the reference mode: the vector unit runs through the C helpers.
	bool inline_vu;
	// Host features generated code may use at this level.
	asmjit::CpuFeatures features;
};

// The vector unit's state, split into the 128-bit pieces instructions read
// and write independently. Liveness and the register cache work on these.
enum Unit : unsigned
{
	UNIT_VR0 = 0, // 32 vector registers
	UNIT_ACC_HI = 32,
	UNIT_ACC_MD,
	UNIT_ACC_LO,
	UNIT_VCO_HI,
	UNIT_VCO_LO,
	UNIT_VCC_HI,
	UNIT_VCC_LO,
	UNIT_VCE,
	UNIT_COUNT
};

using UnitMask = uint64_t;
static const UnitMask UNIT_ALL = (UnitMask(1) << UNIT_COUNT) - 1;

static inline UnitMask unit_bit(unsigned unit)
{
	return UnitMask(1) << unit;
}

// Which units one instruction reads and writes.
struct UnitEffect
{
	UnitMask use;  // read (a partly written unit is read too)
	UnitMask kill; // every lane overwritten
	UnitMask mod;  // written at all: kill plus the partly written units
};

UnitEffect unit_effect(uint32_t instr);

// Byte offset of a unit from the state pointer.
int32_t unit_offset(unsigned unit);

enum : unsigned
{
	MAX_REGION = CODE_BLOCK_WORDS * 2
};

class BlockCompiler
{
public:
	// BLOCK_TIMED fills `heads`. The generated code holds addresses in it, so
	// it must stay as it is for as long as the code lives.
	BlockCompiler(asmjit::ujit::UniCompiler &uc, asmjit::FuncNode *func, const CodegenLevel &level,
	              const uint32_t *imem, unsigned base_word, unsigned count, BlockKind kind,
	              std::vector<ChargeHead> *heads);

	void emit();

private:
	using Gp = asmjit::ujit::Gp;
	using Vec = asmjit::ujit::Vec;
	using Mem = asmjit::ujit::Mem;
	using Label = asmjit::Label;

	// Static facts about one instruction's effect on control flow.
	struct Info
	{
		uint32_t target = 0;
		bool indirect = false;
		bool branch = false;
		bool conditional = false;
		// The instruction leaves the region itself (BREAK), so no delay slot
		// handling follows it.
		bool exits = false;
	};

	// Where control goes once an instruction and the handling that follows it
	// (delay slot of the previous branch, pending slot from another region)
	// are done.
	struct Flow
	{
		bool falls = false;  // continues with the next instruction, or runs off the region
		bool jumps = false;  // may jump to `target` inside the region
		bool leaves = false; // may leave the region
		unsigned target = 0;
	};

	// Dirty state to store on a path that leaves the straight line.
	struct SyncSet
	{
		uint32_t scalars = 0;
		UnitMask units = 0;
		Vec regs[UNIT_COUNT];
	};

	asmjit::ujit::UniCompiler &uc;
	asmjit::FuncNode *func;
	const CodegenLevel &level;
	const bool budgeted;
	const bool timed;
	std::vector<ChargeHead> *const heads;
	// Stall timing: whether a straight run begins at the instruction.
	bool head[MAX_REGION] = {};
	// Stall timing: reads of the DMA bits, which end a run.
	bool clock_read[MAX_REGION] = {};
	// Heads whose run the code that falls into them has paid for.
	bool paid[MAX_REGION] = {};
	// Heads at a delay slot that also pay for the run at the branch target.
	bool pays_target[MAX_REGION] = {};

	// Region.
	uint32_t words[MAX_REGION];
	uint32_t next_word; // the word behind the region, which its last one may pair with
	unsigned base_word;
	unsigned count;
	uint32_t base_pc;
	uint32_t end_pc;
	bool entry[MAX_REGION + 1] = {};
	bool reach[MAX_REGION] = {};
	Info info[MAX_REGION];
	UnitEffect effect[MAX_REGION];
	UnitMask live_in[MAX_REGION] = {};
	UnitMask live_out[MAX_REGION] = {};
	Label labels[MAX_REGION];
	// Behind the charge of a head: where a path goes on that has paid.
	Label landing[MAX_REGION];

	// Emission state.
	Gp st;
	Gp dmem;
	Gp cond;         // the pending branch is taken (0 or 1)
	Gp indirect;     // target of the pending JR/JALR
	Gp ill_cond;     // `cond` of a branch whose delay slot is a branch
	Gp ill_indirect; // `indirect` of such a branch
	unsigned cur = 0;
	unsigned run_start = 0;
	std::vector<std::function<void()>> deferred;

	// Instruction budget (only when `budgeted`).
	Gp credit;      // instructions left in the slice
	Gp poll_head;   // target of the last taken polling backedge, or -1
	Gp poll_credit; // `credit` at that backedge
	struct ResumePoint
	{
		unsigned index;
		Label stub;
	};
	std::vector<ResumePoint> resume_points;

	// Scalar register cache: one virtual register per MIPS register, valid
	// inside a basic block.
	Gp sreg[32];
	uint32_t svalid = 0;
	uint32_t sdirty = 0;

	// Vector unit cache. A unit's host register is never modified once bound,
	// so several units may share one.
	struct VSlot
	{
		Vec reg;
		bool valid = false;
		bool dirty = false;
		uint32_t used = 0;  // clock of the last read or bind
		uint32_t bound = 0; // clock of the last bind
	};
	VSlot vslot[UNIT_COUNT];
	uint32_t vclock = 0;
	uint32_t vinstr = 0; // clock at the start of the current instruction
	unsigned vcount = 0;
	unsigned vcap;
	bool has_byte_shuffle;

	// Analysis (rsp_jit.cpp).
	void decode();
	Flow flow_after(unsigned i) const;
	bool is_local(const Info &branch) const;
	void analyze();
	void find_heads();
	void link_heads();
	ChargeHead *head_at(unsigned i) const;
	UnitMask live_at(unsigned i) const;

	// Control flow and exits (rsp_jit.cpp).
	void emit_instruction(unsigned i);
	void emit_latent_check();
	void emit_loop_count(unsigned i, unsigned target);
	void emit_delay_slot(unsigned i);
	void emit_impossible_delay_slot(unsigned i);
	void emit_end_of_block();
	void emit_pending_branch(const Info &last);
	void emit_budget_check(unsigned i);
	void emit_charge_head(unsigned i);
	void emit_charge(const ChargeHead &h, const Info &last, const Label &stop);
	void emit_resume_entry();
	SyncSet cached_registers() const;
	void emit_resume_stub(const Label &stub, const Label &resume, const Info &last, const SyncSet &cached);
	void emit_stop(unsigned i, const Info &last, const SyncSet &dirty);
	void emit_resume_dispatch(const Gp &index, size_t first, size_t last);
	void emit_polling_repeat(unsigned i);
	unsigned polling_period(unsigned head, unsigned slot) const;
	void emit_exit_dynamic(unsigned i, const Gp &mode);
	void emit_chain(const Gp &pc);
	void emit_chain(uint32_t pc);
	void save_impossible_delay_slot(unsigned i);
	void charge_run(unsigned first, unsigned last);

	// Scalar unit (rsp_jit.cpp).
	Gp sr_read(unsigned r);
	Gp sr_write(unsigned r);
	void sr_store(unsigned r);
	void set_bool(const Gp &dst, const asmjit::ujit::UniCondition &condition);
	void emit_special(unsigned i, uint32_t instr);
	void emit_load(uint32_t instr, unsigned size, bool sign);
	void emit_store(uint32_t instr, unsigned size);
	void emit_cop0(unsigned i, uint32_t instr);
	Gp dmem_address(const Gp &base, int32_t offset);
	Mem dmem_ptr(const Gp &address);

	// Cache management (rsp_jit.cpp).
	SyncSet capture(UnitMask live) const;
	void emit_sync(const SyncSet &set);
	void flush_all();
	void invalidate_all();
	void before_helper(unsigned i);
	asmjit::InvokeNode *invoke(const void *fn, const asmjit::FuncSignature &signature);

	// Vector unit (rsp_jit_vu.cpp).
	void emit_cop2(unsigned i, uint32_t instr);
	void emit_vu(unsigned i, uint32_t instr);
	void emit_lwc2(unsigned i, uint32_t instr);
	void emit_swc2(unsigned i, uint32_t instr);
	bool emit_vu_inline(uint32_t instr);
	bool emit_cop2_inline(uint32_t instr);
	// Emits a C helper call; for cold paths of inline instructions.
	using Fallback = std::function<void()>;
	bool emit_lwc2_inline(uint32_t instr, const Fallback &fallback);
	bool emit_swc2_inline(uint32_t instr, const Fallback &fallback);
	void emit_vector_memory(uint32_t instr, bool store, const Fallback &fallback);
	Vec vu_swap_halves(const Vec &value);
	void begin_vu_instruction();
	void end_vu_instruction(unsigned i);

	Vec vtmp();
	Vec vu_read(unsigned unit);
	Vec vu_read_element(unsigned vt, unsigned e);
	void vu_bind(unsigned unit, const Vec &value);
	void vu_drop(unsigned unit);
	void vu_evict();
	bool vu_live(unsigned unit) const;
	Mem const_ptr(size_t offset);
	Vec vu_zero();
	Vec vu_ones();
	void bind_if_live(unsigned unit, const Vec &value);

	Vec vu_carry_add(const Vec &acc, const Vec &value, const Vec &zero, Vec &overflow);
	Vec vu_signed_clamp(const Vec &md, const Vec &hi);
	Vec vu_unsigned_clamp(const Vec &lo, const Vec &md, const Vec &hi, const Vec &zero);
	void vu_multiply(unsigned op, unsigned vd, const Vec &vs, const Vec &vt);
	void vu_multiply_accumulate(unsigned op, unsigned vd, const Vec &vs, const Vec &vt);
	void vu_add_sub(unsigned op, unsigned vd, const Vec &vs, const Vec &vt);
	void vu_compare(unsigned op, unsigned vd, const Vec &vs, const Vec &vt);
	void vu_clip(unsigned op, unsigned vd, const Vec &vs, const Vec &vt);
	void vu_logical(unsigned op, unsigned vd, const Vec &vs, const Vec &vt);
	void sr_write_i16(unsigned rt, const Gp &value);
};
} // namespace JIT
} // namespace RSP

#endif
