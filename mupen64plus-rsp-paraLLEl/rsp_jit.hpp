#ifndef RSP_JIT_HPP__
#define RSP_JIT_HPP__

#include <stdint.h>

#include "state.hpp"
#include "../mupen64plus-core/src/rsp/rsp_timing.h"

namespace RSP
{
namespace JIT
{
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

private:
	template <bool Timed> ReturnMode dispatch();
	struct Impl;
	Impl *impl;
	CPUState *state;
};
} // namespace JIT
} // namespace RSP

#endif
