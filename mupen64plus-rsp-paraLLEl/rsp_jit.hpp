#ifndef RSP_JIT_HPP__
#define RSP_JIT_HPP__

#include <stddef.h>
#include <stdint.h>

#include "state.hpp"
#include "../mupen64plus-core/src/rsp/rsp_timing.h"

namespace RSP
{
namespace JIT
{
#ifdef RSP_CHARGE_TEST_HOOKS
// Hooks for the tests of the stall-timing charge table (rsp_jit_charge.hpp).
// They are compiled only into test programs that define the macro for the
// whole plugin; the core has none of this.
struct ChargeStats;

enum ChargeMode
{
	CHARGE_REGIONS, // as the core runs: compiled regions charge themselves
	CHARGE_TABLE,   // every block goes through the dispatcher, charged from the table
	CHARGE_REBUILD, // no table: every charge simulates its block
	CHARGE_SHADOW   // the table, and every charge checked against a rebuild; a difference aborts
};

// One charge by the dispatcher. No padding, so two compare as bytes.
struct ChargeRecord
{
	uint16_t pc;
	uint8_t branch;       // rsp_timing_branch_key of the pending branch
	uint8_t private_only;
	uint32_t words;       // words of the block issued; 0 when only clocks passed
	uint32_t before;      // clocks of budget before and after
	uint32_t after;
	rsp_pipeline_state entry; // the pipeline before and after
	rsp_pipeline_state state;
};
#endif

// The RSP recompiler. It translates regions of IMEM into host code with
// asmjit, keeps the vector unit in host SIMD registers inside a region, and
// runs under the caller's schedule: run() returns when the task breaks, yields
// or needs the caller to look at SP_STATUS, or when its instruction budget is
// spent (set_budgeted).
class CPU
{
public:
	CPU();
	~CPU();

	CPU(CPU &&) = delete;
	void operator=(CPU &&) = delete;

	void set_dmem(uint32_t *dmem)
	{
		state->dmem = dmem;
	}

	void set_imem(uint32_t *imem)
	{
		state->imem = imem;
	}

	void set_rdram(uint32_t *rdram)
	{
		state->rdram = rdram;
	}

	// Marks the code blocks whose IMEM words differ from the compiled copy.
	void invalidate_imem();

	// Selects how run() is scheduled. Off (the default), a task runs until it
	// breaks, yields or needs SP_STATUS looked at. On, run() also issues at
	// most CPUState::remaining instructions (clocks with stalls) and returns
	// MODE_BUDGET when spent, resumable at an instruction boundary.
	void set_budgeted(bool enabled);
	// Budgeted code charges pipeline stalls (rsp/rsp_timing.h) while set.
	void set_stalls(bool enabled);
	// With stall timing: whether a private run could issue all of the block at
	// the state's PC.
	bool next_block_private();
	rsp_timing *get_timing();

	CPUState &get_state()
	{
		return *state;
	}

	ReturnMode run();

	void print_registers();

	// Code generation levels, lowest first. Level 0 is the reference mode:
	// every vector-unit instruction calls the C implementation. The levels
	// above emit the vector unit inline, one per host SIMD feature set, and
	// the highest one is the default. All levels must give identical state.
	static unsigned codegen_level_count();
	static const char *codegen_level_name(unsigned level);
	unsigned codegen_level() const;
	// Selects a level and drops all compiled code. Out-of-range levels are ignored.
	void set_codegen_level(unsigned level);

#ifdef RSP_CHARGE_TEST_HOOKS
	void set_charge_mode(ChargeMode mode);
	// Sizes of the charge table and its two id tables; the table starts
	// empty again.
	void set_charge_limits(unsigned entries, unsigned states, unsigned windows);
	// Called after every charge; null stops it.
	void set_charge_trace(void (*sink)(const ChargeRecord &));
	// Compiled code is flushed when it grows past this.
	void set_code_cache_limit(size_t bytes);
	// Null without stall timing.
	const ChargeStats *charge_stats() const;
#endif

private:
	template <bool Timed, bool Counted> ReturnMode dispatch();
	struct Impl;
	Impl *impl;
	CPUState *state;
};
} // namespace JIT
} // namespace RSP

#endif
