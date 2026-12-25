// The RSP recompiler: region discovery, the block cache and dispatcher, and
// code generation for control flow and the scalar unit. The vector unit is in
// rsp_jit_vu.cpp.
//
// Region shape, delay slot handling and the scalar semantics follow the
// previous GNU Lightning backend of paraLLEl-RSP (Hans-Kristian Arntzen, MIT),
// which this file replaces; the code generator is new and emits through
// asmjit's portable ujit layer.

#include "rsp_jit.hpp"
#include "rsp_disasm.hpp"
#include "rsp_jit_charge.hpp"
#include "rsp_jit_compiler.hpp"

#include <algorithm>
#include <memory>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unordered_map>

using namespace asmjit;
using namespace asmjit::ujit;

namespace RSP
{
namespace JIT
{
static_assert(offsetof(Context, state) == 0, "Generated code and the C helpers share the state pointer.");

// Compiled code is dropped wholesale when it grows past this. Regions are
// keyed by their contents, so a title recompiles only what it still runs.
static const size_t CODE_CACHE_LIMIT = 64u * 1024u * 1024u;

// ------------------------------------------------------------ code generation levels

static std::vector<CodegenLevel> build_levels()
{
	std::vector<CodegenLevel> table;
	const CpuFeatures &host = CpuInfo::host().features();

#if defined(ASMJIT_UJIT_X86)
	// Fixed feature sets, so one level generates the same code on every host
	// that has it. AVX-512 is never used: it changes nothing for 128-bit
	// integer lanes that the differential test would not have to cover again.
	auto subset = [&host](std::initializer_list<uint32_t> ids) {
		CpuFeatures features;
		for (uint32_t id : ids)
			if (host.has(id))
				features.add(id);
		return features;
	};
	using X86 = CpuFeatures::X86;

	CpuFeatures sse2 = subset({ X86::kSSE, X86::kSSE2 });
	CpuFeatures sse41 = subset({ X86::kSSE, X86::kSSE2, X86::kSSE3, X86::kSSSE3, X86::kSSE4_1 });
	CpuFeatures avx2 = subset({ X86::kSSE, X86::kSSE2, X86::kSSE3, X86::kSSSE3, X86::kSSE4_1, X86::kSSE4_2, X86::kPOPCNT,
	                            X86::kAVX, X86::kAVX2, X86::kBMI, X86::kBMI2, X86::kLZCNT, X86::kMOVBE });

	table.push_back({ "reference", false, sse2 });
	table.push_back({ "sse2", true, sse2 });
	if (host.has(X86::kSSSE3) && host.has(X86::kSSE4_1))
		table.push_back({ "sse4.1", true, sse41 });
	if (host.has(X86::kAVX2))
		table.push_back({ "avx2", true, avx2 });
#else
	table.push_back({ "reference", false, host });
	table.push_back({ "asimd", true, host });
#endif
	return table;
}

static const std::vector<CodegenLevel> &levels()
{
	static const std::vector<CodegenLevel> table = build_levels();
	return table;
}

// ------------------------------------------------------------------- block cache

struct FatalErrors : public ErrorHandler
{
	void handle_error(Error, const char *message, BaseEmitter *) override
	{
		// A failed emit leaves no code to fall back to; the previous backend
		// aborted on its allocation failures in the same way.
		fprintf(stderr, "paraLLEl-RSP: code generation failed: %s\n", message);
		abort();
	}
};

struct CPU::Impl
{
	Context ctx;

	// Entry points by instruction word; cleared for a code block when its IMEM
	// words change.
	BlockFn blocks[IMEM_WORDS] = {};
	alignas(64) uint32_t cached_imem[IMEM_WORDS] = {};

	// Every region compiled so far, by entry word and content hash, so
	// microcode that is reloaded finds its code again.
	std::unordered_map<uint64_t, BlockFn> cached_blocks[IMEM_WORDS];

	JitRuntime runtime;
	size_t code_bytes = 0;
	unsigned level = 0;

	// A region compiled for stall timing, which charges itself.
	struct TimedRegion
	{
		BlockFn fn;
		unsigned start;
		std::vector<ChargeHead> heads;
		// What it was compiled from: its instructions and the word behind.
		std::vector<uint32_t> words;
	};
	// Where a timed region can be entered. Live while `timed_regions` still
	// has the region at its first word.
	struct TimedEntry
	{
		TimedRegion *region;
		const ChargeHead *head;
	};
	// Every timed region compiled so far, by its first word, the last one
	// used in front. The other two are cleared with `blocks`.
	std::vector<std::unique_ptr<TimedRegion>> cached_regions[IMEM_WORDS];
	TimedRegion *timed_regions[IMEM_WORDS] = {};
	TimedEntry timed_entries[IMEM_WORDS] = {};
	// The ChargeTable::generation the regions' cells belong to.
	uint32_t cell_generation = 0;
	// The last charge ended inside a block, so the state is at a PC no
	// region should start at: the rest of the block runs on its own first.
	bool inside_block = false;
	size_t code_cache_limit = CODE_CACHE_LIMIT;
	// Stall timing: the pipeline model and what its blocks cost. It lives
	// outside Context, so none of the offsets in generated code change.
	std::unique_ptr<ChargeTable> timed;
#ifdef RSP_CHARGE_TEST_HOOKS
	ChargeMode charge_mode = CHARGE_REGIONS;
	ChargeLimits charge_limits;
	void (*charge_trace)(const ChargeRecord &) = nullptr;
	// Words of the block the last charge issued.
	unsigned charged_words = 0;
#endif

	Impl()
	{
		level = unsigned(levels().size()) - 1;

		static const uint8_t lane[16][8] = {
			{ 0, 1, 2, 3, 4, 5, 6, 7 }, { 0, 1, 2, 3, 4, 5, 6, 7 }, { 0, 0, 2, 2, 4, 4, 6, 6 }, { 1, 1, 3, 3, 5, 5, 7, 7 },
			{ 0, 0, 0, 0, 4, 4, 4, 4 }, { 1, 1, 1, 1, 5, 5, 5, 5 }, { 2, 2, 2, 2, 6, 6, 6, 6 }, { 3, 3, 3, 3, 7, 7, 7, 7 },
			{ 0, 0, 0, 0, 0, 0, 0, 0 }, { 1, 1, 1, 1, 1, 1, 1, 1 }, { 2, 2, 2, 2, 2, 2, 2, 2 }, { 3, 3, 3, 3, 3, 3, 3, 3 },
			{ 4, 4, 4, 4, 4, 4, 4, 4 }, { 5, 5, 5, 5, 5, 5, 5, 5 }, { 6, 6, 6, 6, 6, 6, 6, 6 }, { 7, 7, 7, 7, 7, 7, 7, 7 },
		};
		for (unsigned e = 0; e < 16; e++)
		{
			for (unsigned i = 0; i < 8; i++)
			{
				ctx.k.element_key[e][2 * i] = uint8_t(2 * lane[e][i]);
				ctx.k.element_key[e][2 * i + 1] = uint8_t(2 * lane[e][i] + 1);
			}
		}
		for (unsigned i = 0; i < 8; i++)
			ctx.k.lane_bit[i] = uint16_t(1u << i);
		for (unsigned n = 0; n <= 8; n++)
			for (unsigned i = 0; i < 8; i++)
				ctx.k.lane_mask[n][i] = i < n ? 0xffff : 0;
	}

	void flush_code()
	{
		if (timed)
			timed->code_flushed();
		ctx.state.resume_entry = nullptr;
		memset(blocks, 0, sizeof(blocks));
		for (auto &map : cached_blocks)
			map.clear();
		memset(timed_regions, 0, sizeof(timed_regions));
		memset(timed_entries, 0, sizeof(timed_entries));
		for (auto &regions : cached_regions)
			regions.clear();
		// A hard reset: asmjit 1.25.0's soft reset re-inserts the block it
		// keeps with stale tree links, and the next allocation crashes.
		runtime.reset(ResetPolicy::kHard);
		code_bytes = 0;
	}

	void invalidate_code()
	{
		CPUState &state = ctx.state;
		if (!state.dirty_blocks)
			return;

		if (timed)
			timed->imem_changed(state.dirty_blocks);

		// The suspended region may be one of those dropped below.
		state.resume_entry = nullptr;

		for (unsigned i = 0; i < CODE_BLOCKS; i++)
		{
			if (state.dirty_blocks & (1 << i))
			{
				memset(blocks + i * CODE_BLOCK_WORDS, 0, CODE_BLOCK_WORDS * sizeof(blocks[0]));
				memset(timed_regions + i * CODE_BLOCK_WORDS, 0, CODE_BLOCK_WORDS * sizeof(timed_regions[0]));
				memcpy(cached_imem + i * CODE_BLOCK_WORDS, state.imem + i * CODE_BLOCK_WORDS, CODE_BLOCK_SIZE);
			}
		}

		state.dirty_blocks = 0;
	}

	// FNV-1 over the region's words, its position, its length and how it is
	// compiled.
	uint64_t hash_imem(unsigned pc, unsigned count, BlockKind kind) const
	{
		const uint32_t *data = ctx.state.imem + pc;
		uint64_t h = 0xcbf29ce484222325ull;
		h = (h * 0x100000001b3ull) ^ pc;
		h = (h * 0x100000001b3ull) ^ (count | (unsigned(kind) << 16));
		for (unsigned i = 0; i < count; i++)
			h = (h * 0x100000001b3ull) ^ data[i];
		return h;
	}

	unsigned analyze_static_end(unsigned pc, unsigned end) const;
	BlockFn compile(unsigned word_pc, unsigned count, BlockKind kind, std::vector<ChargeHead> *heads = nullptr);

	// The region a budgeted run stopped inside, to enter again; null when
	// the run continues from state.pc through the dispatcher. Either way the
	// stale index of a suspension that was since discarded is dropped.
	BlockFn take_resume()
	{
		BlockFn block = reinterpret_cast<BlockFn>(ctx.state.resume_entry);
		ctx.state.resume_entry = nullptr;
		if (!block)
			ctx.resume_index = 0;
		return block;
	}

	BlockFn get_block(uint32_t pc)
	{
		pc &= IMEM_SIZE - 1;
		uint32_t word_pc = pc >> 2;
		BlockFn &block = blocks[word_pc];

		if (!block)
		{
			// A region runs to the end of the next code block at most, and
			// stops where straight-line execution must end.
			unsigned end = (pc + (CODE_BLOCK_SIZE * 2)) >> CODE_BLOCK_SIZE_LOG2;
			end <<= CODE_BLOCK_SIZE_LOG2 - 2;
			end = std::min(end, unsigned(IMEM_SIZE >> 2));
			end = analyze_static_end(word_pc, end);

			block = cached_block(word_pc, end - word_pc, ctx.state.budgeted ? BLOCK_BUDGETED : BLOCK_PLAIN);
		}
		return block;
	}

	BlockFn cached_block(unsigned pc, unsigned count, BlockKind kind)
	{
		uint64_t hash = hash_imem(pc, count, kind);
		auto itr = cached_blocks[pc].find(hash);
		if (itr != cached_blocks[pc].end())
			return itr->second;
		// Only between blocks, so no compiled code is on the stack.
		if (code_bytes > code_cache_limit)
			flush_code();
		BlockFn block = compile(pc, count, kind);
		cached_blocks[pc][hash] = block;
		return block;
	}

	// The timed region starting at `pc`, compiled when it is new; null when
	// there can be none.
	TimedRegion *timed_region(unsigned pc)
	{
		// Overlays bring the same few contents back many times a frame. Where
		// a region ends follows from its words, so one that still matches is
		// the one to run.
		const uint32_t *imem = ctx.state.imem;
		auto &known = cached_regions[pc];
		for (auto &region : known)
		{
			if (!memcmp(region->words.data(), imem + pc, region->words.size() * sizeof(uint32_t)))
			{
				std::swap(region, known.front());
				return known.front().get();
			}
		}

		// The region stops a group short of the end of the next code block:
		// the word behind it takes part in its last charge, and an IMEM
		// change drops only regions that start in the changed code block or
		// the one before. At the end of IMEM one word short is enough for
		// both, and microcode does keep code there.
		unsigned end = ((pc / CODE_BLOCK_WORDS) + 2) * CODE_BLOCK_WORDS;
		end = end < IMEM_WORDS ? end - BlockTiming::width : IMEM_WORDS - 1;
		if (end <= pc)
			return nullptr;
		end = analyze_static_end(pc, end);
		// A branch in a delay slot leaves its charge to the dispatcher.
		rsp_timing_op op;
		rsp_timing_decode(imem[pc], &op);
		for (unsigned i = pc; i < end; i++)
		{
			const bool branch = (op.flags & RSP_TIMING_BRANCH) != 0;
			rsp_timing_decode(imem[i + 1], &op);
			if (branch && (op.flags & RSP_TIMING_BRANCH))
				end = i;
		}
		if (end == pc)
			return nullptr;

		if (code_bytes > code_cache_limit)
			flush_code();
		std::unique_ptr<TimedRegion> region(new TimedRegion{ nullptr, pc, {}, { imem + pc, imem + end + 1 } });
		++timed->stats.regions_compiled;
		region->fn = compile(pc, end - pc, BLOCK_TIMED, &region->heads);
		known.push_back(std::move(region));
		std::swap(known.back(), known.front());
		return known.front().get();
	}

	// Where to enter a timed region for `pc` with no branch pending.
	const TimedEntry *timed_entry(unsigned pc)
	{
		TimedEntry &entry = timed_entries[pc];
		if (entry.region && timed_regions[entry.region->start] == entry.region)
			return &entry;
		TimedRegion *region = timed_region(pc);
		if (!region)
			return nullptr;
		timed_regions[pc] = region;
		for (const ChargeHead &head : region->heads)
		{
			TimedEntry &at = timed_entries[pc + head.index];
			if (head.enter_clean && (!head.index || !at.region || timed_regions[at.region->start] != at.region))
				at = { region, &head };
		}
		return &entry;
	}

	// The region to go on in, or null when charge_block has to take the next
	// step: with the budget spent, for a pending delay slot, and for the rest
	// of a block a slice ended in.
	const TimedEntry *next_region()
	{
#ifdef RSP_CHARGE_TEST_HOOKS
		if (charge_mode != CHARGE_REGIONS)
			return nullptr;
#endif
		const CPUState &state = ctx.state;
		if (inside_block || state.has_delay_slot || !state.remaining)
			return nullptr;
		return timed_entry((state.pc & 0xffc) >> 2);
	}

	// The state ids the cells name were given out afresh.
	void refresh_cells()
	{
		if (cell_generation != timed->generation())
			clear_cells();
	}

	void clear_cells()
	{
		cell_generation = timed ? timed->generation() : 0;
		for (auto &regions : cached_regions)
			for (auto &region : regions)
				for (ChargeHead &head : region->heads)
					memset(static_cast<void *>(head.cells), 0, sizeof(head.cells));
	}

	// What `head`, where the state's PC is, charges for all it covers.
	ChargeCell price(const ChargeHead &head, unsigned key)
	{
		ChargeTable::Run runs[2 + MAX_REGION];
		unsigned count = 0;
		const unsigned pc = (ctx.state.pc & 0xffc) >> 2;
		const ChargeHead *first = &head;
		if (key)
		{
			runs[count++] = { uint16_t(pc), uint8_t(key), 0 };
			first = head.taken ? &head + head.taken : nullptr;
		}
		if (first)
			for (const ChargeHead *h = first; h <= first + first->chain; h++)
				runs[count++] = { uint16_t(pc + h->index - head.index), 0, h->count };
		return timed->resolve_runs(ctx.state.imem, runs, count);
	}

	// At a head the budget cannot pay for. charge_block runs the part that
	// fits, unless the run may end between blocks and a private run can go on
	// from here. The second half of a pair still has to follow the first.
	uint32_t unpaid(bool guarded) const
	{
		return ctx.state.whole_blocks && !guarded && !timed->state().paired ? MODE_BUDGET : MODE_CHARGE;
	}

	// Runs timed regions from the state's PC until control leaves them or
	// the budget cannot pay for the next runs whole. That is MODE_CHARGE when
	// charge_block has to take it from there, and MODE_BUDGET when the run
	// ends here.
	uint32_t run_region(const TimedEntry &entry)
	{
		CPUState &state = ctx.state;
		ChargeTable &table = *timed;
		BlockFn fn = entry.region->fn;
		ctx.resume_index = entry.head->index;
		++table.stats.region_runs;
		table.name_state();
		refresh_cells();
		for (;;)
		{
			ctx.pipe = table.id();
			uint32_t ret = fn(&ctx);
			// Control goes from region to region every dozen instructions.
			// One that is known is entered from here.
			while (ret == MODE_ENTER && !state.has_delay_slot && state.remaining)
			{
				const TimedEntry &next = timed_entries[(state.pc & 0xffc) >> 2];
				if (!next.region || timed_regions[next.region->start] != next.region)
					break;
				fn = next.region->fn;
				ctx.resume_index = next.head->index;
				ret = fn(&ctx);
			}
			table.set_id(ctx.pipe);
			if (ret != MODE_CHARGE)
				return ret;

			ChargeHead &head = *ctx.head;
			const unsigned key = rsp_timing_branch_key(state.has_delay_slot, state.branch_target);
			const bool guarded = key ? head.guarded_taken : head.guarded;
			// Most stops are no miss: the private run or the budget ends here.
			if ((state.private_only && guarded) || (state.hold_clock && head.reads_clock))
				return MODE_CHARGE;
			const ChargeCell &cell = head.cells[key][table.id() % ChargeHead::ways];
			if (cell.from == table.id() && cell.clocks > state.remaining)
				return unpaid(guarded);

			++table.stats.cells_filled;
			const ChargeCell charge = price(head, key);
			refresh_cells();
			head.cells[key][table.id() % ChargeHead::ways] = charge;
			if (charge.clocks > state.remaining)
				return unpaid(guarded);
			ctx.resume_index = head.index;
		}
	}

	// How many words of a whole block the run may issue.
	unsigned issuable(const ChargeEntry *entry) const
	{
		const CPUState &state = ctx.state;
		return std::min<unsigned>(state.private_only ? entry->private_count : BlockTiming::width,
		                          state.hold_clock ? entry->clockless_count : BlockTiming::width);
	}

	// The dispatcher charges the longest prefix that fits before running
	// it. Equal cumulative costs include both halves of a pair. A stop
	// inside a wait ages history without executing the waiting instruction.
	BlockFn charge_block()
	{
		CPUState &state = ctx.state;
		ChargeTable &table = *timed;
		if (!state.remaining && !table.state().paired)
			return nullptr;
		const unsigned pc = (state.pc & 0xffc) >> 2;
		const unsigned key = rsp_timing_branch_key(state.has_delay_slot, state.branch_target);
		ChargeEntry *entry = table.find(table.key_of(pc, key, 0));
		if (!entry)
			entry = table.resolve(state.imem, pc, key, 0);

		inside_block = false;
		if (entry->clocks > state.remaining || issuable(entry) < entry->count)
		{
			unsigned count = entry->count;
			if (state.private_only)
				count = std::min<unsigned>(count, issuable(entry));
			const uint16_t *clocks = table.prefix_clocks(entry);
			// Where a run may stop short, it does not cut a block: a private
			// one ends here, and an ordinary one does if a private run can
			// take the block whole. Not between the halves of a pair: the
			// second has to follow.
			if (state.whole_blocks && !table.state().paired &&
			    (state.private_only || entry->private_count >= entry->count))
				return nullptr;
			if (count && clocks[count - 1] > state.remaining)
				count = unsigned(std::upper_bound(clocks, clocks + count, state.remaining) - clocks);
			if (!count)
			{
				// At a private barrier spend only the wait before the issue.
				const unsigned wait = clocks[0] - 1u;
				rsp_timing_idle(&table.settle(), &state.remaining, std::min(state.remaining, wait));
				return nullptr;
			}
			inside_block = true;
			// A cut block is charged as an entry of its own.
			entry = table.find(table.key_of(pc, key, count));
			if (!entry)
				entry = table.resolve(state.imem, pc, key, count);
		}

		state.remaining -= entry->clocks;
		table.take(entry);
#ifdef RSP_CHARGE_TEST_HOOKS
		charged_words = entry->count;
#endif
		// The body has no internal exits or budget checks. CPUState still
		// marks this as a slice for the COP0 helpers.
		if (BlockFn fn = entry->code)
			return fn;
		const uint32_t generation = table.generation();
		BlockFn fn = cached_block(pc, entry->count, BLOCK_PLAIN);
		// A flush inside the lookup has dropped the entry.
		if (table.generation() == generation)
			entry->code = fn;
		return fn;
	}

#ifdef RSP_CHARGE_TEST_HOOKS
	// The charge from first principles: the block is simulated on every
	// call and nothing is remembered. What the table must reproduce.
	BlockFn charge_block_rebuilt()
	{
		CPUState &state = ctx.state;
		rsp_timing &timing = timed->settle();
		if (!state.remaining && !timing.state.paired)
			return nullptr;
		const unsigned pc = (state.pc & 0xffc) >> 2;
		const unsigned key = rsp_timing_branch_key(state.has_delay_slot, state.branch_target);
		BlockTiming block;
		block.build(state.imem, timing, pc, key);

		unsigned count = block.count;
		if (state.private_only)
			count = std::min(count, block.private_count);
		if (count && block.clocks[count - 1] > state.remaining)
			count = unsigned(std::upper_bound(block.clocks, block.clocks + count, state.remaining) - block.clocks);
		if (!count)
		{
			rsp_timing_idle(&timing, &state.remaining, std::min(state.remaining, block.clocks[0] - 1));
			return nullptr;
		}
		state.remaining -= block.clocks[count - 1];
		timing.state = block.after[count - 1];
		charged_words = count;
		return cached_block(pc, count, BLOCK_PLAIN);
	}

	[[noreturn]] void charge_mismatch(const char *what, unsigned pc, unsigned key, uint32_t remaining) const
	{
		fprintf(stderr,
		        "paraLLEl-RSP: the charge table disagrees with the timing model (%s) at pc 0x%03x, branch key %u, "
		        "%u clocks left, private %d\n",
		        what, pc << 2, key, remaining, int(ctx.state.private_only));
		abort();
	}

	// charge_block in the mode the test selected, reported to its trace.
	BlockFn charge_block_hooked()
	{
		CPUState &state = ctx.state;
		const unsigned pc = (state.pc & 0xffc) >> 2;
		const unsigned key = rsp_timing_branch_key(state.has_delay_slot, state.branch_target);
		const uint32_t before = state.remaining;
		const rsp_pipeline_state entry = timed->state();

		charged_words = 0;
		BlockFn fn = charge_mode == CHARGE_REBUILD ? charge_block_rebuilt() : charge_block();
		const unsigned words = charged_words;

		if (charge_mode == CHARGE_SHADOW)
		{
			if (!timed->window_current(state.imem, pc / BlockTiming::width))
				charge_mismatch("a stale IMEM window", pc, key, before);
			// The same call again without the table, from the state and
			// the budget this one started with.
			const rsp_pipeline_state after = timed->state();
			const uint32_t remaining = state.remaining;
			const uint32_t generation = timed->generation();
			const ChargeTable::Mark mark = timed->mark();
			timed->settle().state = entry;
			state.remaining = before;
			BlockFn reference = charge_block_rebuilt();
			if (state.remaining != remaining)
				charge_mismatch("clocks", pc, key, before);
			if (memcmp(&timed->timing.state, &after, sizeof(after)))
				charge_mismatch("the pipeline state", pc, key, before);
			if (!fn != !reference || charged_words != words)
				charge_mismatch("the words charged", pc, key, before);
			// One compiled prefix per pc, length and content, unless the
			// second lookup flushed the code.
			if (fn != reference && timed->generation() == generation)
				charge_mismatch("the compiled prefix", pc, key, before);
			fn = reference;
			// On with the table's own state, id and all.
			timed->restore(mark);
		}

		if (charge_trace)
		{
			ChargeRecord record = {};
			record.pc = uint16_t(pc << 2);
			record.branch = uint8_t(key);
			record.private_only = state.private_only;
			record.words = words;
			record.before = before;
			record.after = state.remaining;
			record.entry = entry;
			record.state = timed->state();
			charge_trace(record);
		}
		return fn;
	}
#endif
};

// Scans IMEM for the logical end of the instruction stream that starts at
// `pc`: where execution must stop, unless a forward branch inside the region
// jumps past that point. Never goes beyond `end`.
unsigned CPU::Impl::analyze_static_end(unsigned pc, unsigned end) const
{
	const uint32_t *imem = ctx.state.imem;
	unsigned max_static_pc = pc;
	unsigned count = end - pc;

	for (unsigned i = 0; i < count; i++)
	{
		uint32_t instr = imem[pc + i];
		uint32_t type = instr >> 26;
		uint32_t target;

		bool forward_goto;
		if (pc + i + 1 >= max_static_pc)
		{
			forward_goto = false;
			max_static_pc = pc + i + 1;
		}
		else
			forward_goto = true;

		// Vector unit.
		if ((instr >> 25) == 0x25)
			continue;

		switch (type)
		{
		case 000:
			switch (instr & 63)
			{
			case 010:
			case 011:
				// JR and JALR end the region after their delay slot, unless a
				// branch goes past them.
				if (!forward_goto)
					return std::min(std::max(pc + i + 2, max_static_pc), end);
				break;

			case 015:
				// BREAK always terminates.
				if (!forward_goto)
					return std::min(max_static_pc, end);
				break;

			default:
				break;
			}
			break;

		case 001: // REGIMM
			switch ((instr >> 16) & 31)
			{
			case 000: // BLTZ
			case 001: // BGEZ
			case 021: // BGEZAL
			case 020: // BLTZAL
				target = (pc + i + 1 + instr) & 0x3ff;
				if (target >= pc && target < end)
					max_static_pc = std::max(max_static_pc, target + 1);
				break;

			default:
				break;
			}
			break;

		case 002: // J
		case 003: // JAL
			// Where a region ends decides how much gets hashed and compiled:
			// a jump nothing branches past ends it after the delay slot.
			target = instr & 0x3ff;
			if (target >= pc && target < end)
			{
				if (!forward_goto)
					return std::min(std::max(pc + i + 2, max_static_pc), end);
				max_static_pc = std::max(max_static_pc, target + 1);
			}
			else if (!forward_goto)
				return std::min(std::max(pc + i + 2, max_static_pc), end);
			break;

		case 004: // BEQ
		case 005: // BNE
		case 006: // BLEZ
		case 007: // BGTZ
			target = (pc + i + 1 + instr) & 0x3ff;
			if (target >= pc && target < end)
				max_static_pc = std::max(max_static_pc, target + 1);
			break;

		default:
			break;
		}
	}

	return std::min(max_static_pc, end);
}

BlockFn CPU::Impl::compile(unsigned word_pc, unsigned count, BlockKind kind, std::vector<ChargeHead> *heads)
{
	const CodegenLevel &lv = levels()[level];

	CodeHolder code;
	FatalErrors errors;
	code.init(runtime.environment(), lv.features);
	code.set_error_handler(&errors);

	BackendCompiler cc(&code);
	UniCompiler uc(&cc, lv.features, runtime.cpu_hints());
	uc.init_vec_width(VecWidth::k128);

	FuncNode *func = uc.add_func(FuncSignature::build<uint32_t, void *>());
	BlockCompiler compiler(uc, func, lv, ctx.state.imem, word_pc, count, kind, heads);
	compiler.emit();
	uc.end_func();
	uc.finalize();

	BlockFn fn = nullptr;
	Error err = runtime.add(&fn, &code);
	if (err != Error::kOk || !fn)
	{
		fprintf(stderr, "paraLLEl-RSP: could not map generated code: %s\n", asmjit::stringify_error(err));
		abort();
	}

	code_bytes += code.code_size();
	return fn;
}

// --------------------------------------------------------------------------- CPU

CPU::CPU()
{
	impl = new Impl;
	state = &impl->ctx.state;
}

CPU::~CPU()
{
	delete impl;
}

unsigned CPU::codegen_level_count()
{
	return unsigned(levels().size());
}

const char *CPU::codegen_level_name(unsigned level)
{
	return level < levels().size() ? levels()[level].name : "";
}

unsigned CPU::codegen_level() const
{
	return impl->level;
}

void CPU::set_codegen_level(unsigned level)
{
	if (level >= levels().size() || level == impl->level)
		return;
	impl->level = level;
	impl->flush_code();
}

void CPU::set_budgeted(bool enabled)
{
	if (enabled == state->budgeted)
		return;
	state->budgeted = enabled;
	state->resume_entry = nullptr;
	// The two kinds of region share the content-hash cache, keyed apart, but
	// not the direct table.
	memset(impl->blocks, 0, sizeof(impl->blocks));
}

void CPU::set_stalls(bool enabled)
{
	if (enabled == bool(impl->timed))
		return;
	state->resume_entry = nullptr;
#ifdef RSP_CHARGE_TEST_HOOKS
	impl->timed.reset(enabled ? new ChargeTable(impl->charge_limits) : nullptr);
#else
	impl->timed.reset(enabled ? new ChargeTable : nullptr);
#endif
	impl->clear_cells();
}

#ifdef RSP_CHARGE_TEST_HOOKS
void CPU::set_charge_mode(ChargeMode mode)
{
	impl->charge_mode = mode;
}

void CPU::set_charge_limits(unsigned entries, unsigned states, unsigned windows)
{
	impl->charge_limits.entries = entries;
	impl->charge_limits.states = states;
	impl->charge_limits.windows = windows;
	if (impl->timed)
	{
		// The pipeline state is the RSP's; only the memo starts over.
		const rsp_pipeline_state pipeline = impl->timed->timing.state;
		impl->timed.reset(new ChargeTable(impl->charge_limits));
		impl->timed->timing.state = pipeline;
		impl->clear_cells();
	}
}

void CPU::set_charge_trace(void (*sink)(const ChargeRecord &))
{
	impl->charge_trace = sink;
}

void CPU::set_code_cache_limit(size_t bytes)
{
	impl->code_cache_limit = bytes;
}

const ChargeStats *CPU::charge_stats() const
{
	return impl->timed ? &impl->timed->stats : nullptr;
}
#endif

rsp_timing *CPU::get_timing()
{
	return impl->timed ? &impl->timed->timing : nullptr;
}

bool CPU::next_block_private()
{
	impl->invalidate_code();
	ChargeTable &table = *impl->timed;
	table.enter();
	const unsigned pc = (state->pc & 0xffc) >> 2;
	const unsigned key = rsp_timing_branch_key(state->has_delay_slot, state->branch_target);
	const ChargeEntry *entry = table.find(table.key_of(pc, key, 0));
	if (!entry)
		entry = table.resolve(state->imem, pc, key, 0);
	const bool whole = entry->private_count >= entry->count && (!state->hold_clock || entry->clockless_count >= entry->count);
	table.leave();
	return whole;
}

void CPU::invalidate_imem()
{
	for (unsigned i = 0; i < CODE_BLOCKS; i++)
		if (memcmp(impl->cached_imem + i * CODE_BLOCK_WORDS, state->imem + i * CODE_BLOCK_WORDS, CODE_BLOCK_SIZE))
			state->dirty_blocks |= (0x3 << i) >> 1;
}

ReturnMode CPU::run()
{
	impl->invalidate_code();
	if (!(state->budgeted && impl->timed))
		return state->budgeted ? dispatch<false, false>() : dispatch<false, true>();
	// The pipeline state is an id of the charge table while the dispatcher
	// runs, and `timing.state` for everyone else.
	impl->timed->enter();
	ReturnMode mode = dispatch<true, false>();
	impl->timed->leave();
	return mode;
}

// A task that runs in one go counts CPUState::remaining down as a signed
// number: here by a typical distance between jumps for every region entered,
// in plain regions by the length of each loop taken (emit_delay_slot). It
// stops between regions, and unless the code does nothing but branch from
// delay slots, not in front of one: a savestate cannot hold that at full speed.
// A field can enter more than 100,000 regions, so the count itself is only a
// subtraction and a test of its sign; the rest is decided out of line.
constexpr uint32_t REGION_COST = 16;

static __attribute__((noinline, cold)) bool task_spent(CPUState &state)
{
	const int32_t overdraft = 1 << 20;
	const int32_t left = int32_t(state.remaining + REGION_COST);
	if (left > 0 || (state.has_delay_slot && left >= -overdraft))
		return false;
	state.remaining = uint32_t(left);
	return true;
}

template <bool Timed, bool Counted>
ReturnMode CPU::dispatch()
{
	BlockFn block = impl->take_resume();
	for (;;)
	{
		uint32_t ret = MODE_CHARGE;
		if (Timed)
		{
			const Impl::TimedEntry *entry = impl->next_region();
			if (entry)
				ret = impl->run_region(*entry);
			if (ret == MODE_CHARGE)
			{
#ifdef RSP_CHARGE_TEST_HOOKS
				block = impl->charge_block_hooked();
#else
				block = impl->charge_block();
#endif
				if (!block)
					return MODE_BUDGET;
				ret = block(&impl->ctx);
			}
		}
		else
		{
			if (!block)
				block = impl->get_block(state->pc);
			if (Counted && int32_t(state->remaining -= REGION_COST) < 0 && task_spent(*state))
				return MODE_BUDGET;
			ret = block(&impl->ctx);
		}
		switch (ret)
		{
		case MODE_BREAK:
			*state->cp0.cr[CP0_REGISTER_SP_STATUS] |= SP_STATUS_BROKE | SP_STATUS_HALT;
			if (*state->cp0.cr[CP0_REGISTER_SP_STATUS] & SP_STATUS_INTR_BREAK)
				*state->cp0.irq |= 1;
#ifndef PARALLEL_INTEGRATION
			print_registers();
#endif
			return MODE_BREAK;

		case MODE_BUDGET:
			// Out of budget inside the region: continue there next time.
			if (impl->ctx.resume_index)
				state->resume_entry = reinterpret_cast<void *>(block);
			return MODE_BUDGET;

		case MODE_CHECK_FLAGS:
		case MODE_DMA_READ:
			return static_cast<ReturnMode>(ret);

		default:
			break;
		}
		block = nullptr;
	}
}

void CPU::print_registers()
{
#define DUMP_FILE stdout
	fprintf(DUMP_FILE, "RSP state:\n");
	fprintf(DUMP_FILE, "  PC: 0x%03x\n", state->pc);
	for (unsigned i = 1; i < 32; i++)
		fprintf(DUMP_FILE, "  SR[%s] = 0x%08x\n", register_name(i), state->sr[i]);
	fprintf(DUMP_FILE, "\n");
	for (unsigned i = 0; i < 32; i++)
	{
		fprintf(DUMP_FILE, "  VR[%02u] = { 0x%04x, 0x%04x, 0x%04x, 0x%04x, 0x%04x, 0x%04x, 0x%04x, 0x%04x }\n", i,
		        state->cp2.regs[i].e[0], state->cp2.regs[i].e[1], state->cp2.regs[i].e[2], state->cp2.regs[i].e[3],
		        state->cp2.regs[i].e[4], state->cp2.regs[i].e[5], state->cp2.regs[i].e[6], state->cp2.regs[i].e[7]);
	}

	fprintf(DUMP_FILE, "\n");

	for (unsigned i = 0; i < 3; i++)
	{
		static const char *strings[] = { "ACC_HI", "ACC_MD", "ACC_LO" };
		fprintf(DUMP_FILE, "  %s = { 0x%04x, 0x%04x, 0x%04x, 0x%04x, 0x%04x, 0x%04x, 0x%04x, 0x%04x }\n", strings[i],
		        state->cp2.acc.e[8 * i + 0], state->cp2.acc.e[8 * i + 1], state->cp2.acc.e[8 * i + 2],
		        state->cp2.acc.e[8 * i + 3], state->cp2.acc.e[8 * i + 4], state->cp2.acc.e[8 * i + 5],
		        state->cp2.acc.e[8 * i + 6], state->cp2.acc.e[8 * i + 7]);
	}

	fprintf(DUMP_FILE, "\n");

	for (unsigned i = 0; i < 3; i++)
	{
		static const char *strings[] = { "VCO", "VCC", "VCE" };
		uint16_t flags = rsp_get_flags(state->cp2.flags[i].e);
		fprintf(DUMP_FILE, "  %s = 0x%04x\n", strings[i], flags);
	}

	fprintf(DUMP_FILE, "\n");
	fprintf(DUMP_FILE, "  Div Out = 0x%04x\n", state->cp2.div_out);
	fprintf(DUMP_FILE, "  Div In  = 0x%04x\n", state->cp2.div_in);
	fprintf(DUMP_FILE, "  DP flag = 0x%04x\n", state->cp2.dp_flag);
#undef DUMP_FILE
}

// ----------------------------------------------------------------- BlockCompiler

static inline int32_t sr_offset(unsigned r)
{
	return int32_t(offsetof(CPUState, sr) + 4 * r);
}

#define STATE_OFFSET(field) int32_t(offsetof(CPUState, field))

BlockCompiler::BlockCompiler(UniCompiler &uc_, FuncNode *func_, const CodegenLevel &level_, const uint32_t *imem,
                             unsigned base_word_, unsigned count_, BlockKind kind, std::vector<ChargeHead> *heads_)
    : uc(uc_), func(func_), level(level_), budgeted(kind == BLOCK_BUDGETED), timed(kind == BLOCK_TIMED), heads(heads_)
    , base_word(base_word_), count(count_)
{
	if (count == 0 || count > MAX_REGION)
		abort();
	memcpy(words, imem + base_word, count * sizeof(uint32_t));
	next_word = imem[(base_word + count) % IMEM_WORDS];
	base_pc = base_word << 2;
	end_pc = (base_word + count) << 2;

#if defined(ASMJIT_UJIT_X86)
	// Leave host registers for temporaries; what does not fit stays in the
	// state, not in spill slots.
	vcap = 10;
	has_byte_shuffle = uc.has_ssse3();
#else
	vcap = 22;
	has_byte_shuffle = true;
#endif
}

// Fills `info` and `entry`. An entry is an instruction some branch in the
// region targets; it gets a label, and it turns an unconditional branch
// before it into a conditional one, because control can also arrive in the
// delay slot from elsewhere.
void BlockCompiler::decode()
{
	for (unsigned i = 0; i < count; i++)
	{
		uint32_t instr = words[i];
		uint32_t target;
		if ((instr >> 25) == 0x25)
			continue;

		switch (instr >> 26)
		{
		case 001:
			switch ((instr >> 16) & 31)
			{
			case 000:
			case 001:
			case 020:
			case 021:
				target = (base_word + i + 1 + instr) & 0x3ff;
				if (target >= base_word && target < base_word + count)
					entry[target - base_word] = true;
				break;

			default:
				break;
			}
			break;

		case 002:
		case 003:
			target = instr & 0x3ff;
			if (target >= base_word && target < base_word + count)
				entry[target - base_word] = true;
			break;

		case 004:
		case 005:
		case 006:
		case 007:
			target = (base_word + i + 1 + instr) & 0x3ff;
			if (target >= base_word && target < base_word + count)
				entry[target - base_word] = true;
			break;

		default:
			break;
		}
	}

	for (unsigned i = 0; i < count; i++)
	{
		uint32_t instr = words[i];
		uint32_t pc = (base_word + i) << 2;
		Info &inf = info[i];
		bool next_is_entry = i + 1 < count && entry[i + 1];
		uint32_t relative = (pc + 4 + (instr << 2)) & 0xffc;
		unsigned rs = (instr >> 21) & 31;

		if ((instr >> 25) == 0x25)
			continue;

		switch (instr >> 26)
		{
		case 000:
			switch (instr & 63)
			{
			case 010: // JR
			case 011: // JALR
				inf.branch = true;
				inf.indirect = true;
				inf.conditional = next_is_entry;
				break;

			case 015: // BREAK
				inf.exits = true;
				break;

			default:
				break;
			}
			break;

		case 001:
			switch ((instr >> 16) & 31)
			{
			case 000: // BLTZ
			case 001: // BGEZ
			case 020: // BLTZAL
			case 021: // BGEZAL
				inf.branch = true;
				inf.conditional = true;
				inf.target = relative;
				break;

			default:
				break;
			}
			break;

		case 002: // J
		case 003: // JAL
			inf.branch = true;
			inf.target = (instr & 0x3ff) << 2;
			inf.conditional = next_is_entry;
			break;

		case 004: // BEQ
		case 005: // BNE
			inf.branch = true;
			inf.conditional = true;
			inf.target = relative;
			break;

		case 006: // BLEZ; always taken on $0
			// Like a jump, an always-taken branch whose delay slot is a block
			// entry needs the dynamic flag: control that enters at the delay
			// slot has no branch pending. Without it "blez $0" to its own
			// delay slot never leaves the slot.
			inf.branch = true;
			inf.conditional = rs != 0 || next_is_entry;
			inf.target = relative;
			break;

		case 007: // BGTZ; never taken on $0
			if (rs != 0)
			{
				inf.branch = true;
				inf.conditional = true;
				inf.target = relative;
			}
			break;

		default:
			break;
		}
	}
}

bool BlockCompiler::is_local(const Info &branch) const
{
	return !branch.indirect && branch.target >= base_pc && branch.target < end_pc;
}

BlockCompiler::Flow BlockCompiler::flow_after(unsigned i) const
{
	Flow flow;
	const Info &inf = info[i];
	const Info last = i ? info[i - 1] : Info();
	uint32_t instr = words[i];

	if (inf.exits)
	{
		flow.leaves = true;
		return flow;
	}

	flow.falls = true;
	if (i == 0)
	{
		// A delay slot pending from the previous region resolves here. A
		// timed region is never entered with one.
		flow.leaves = !timed;
	}
	else if (inf.branch && last.branch)
	{
		// Branch in a delay slot: leaves if the first branch is taken.
		flow.leaves = true;
		flow.falls = last.conditional;
	}
	else if (last.branch)
	{
		flow.falls = last.conditional;
		if (is_local(last))
		{
			flow.jumps = true;
			flow.target = (last.target - base_pc) >> 2;
		}
		else
			flow.leaves = true;
	}

	// MFC0 and MTC0 can end the time slice.
	if ((instr >> 25) != 0x25 && (instr >> 26) == 020 && (((instr >> 21) & 31) == 0 || ((instr >> 21) & 31) == 4))
		flow.leaves = true;

	// Running off the end chains to the next region.
	if (flow.falls && i + 1 == count)
		flow.leaves = true;

	return flow;
}

// Reachability from the region's entry, and liveness of the vector units.
// A path that leaves the region reads everything, since the state must be
// complete in memory there. Under the instruction budget the region can be
// left before any instruction, so every unit is live everywhere. Under stall
// timing it can be left where a head charges. `live_in` is what the
// instruction itself needs, behind the charge.
void BlockCompiler::analyze()
{
	std::vector<unsigned> work;
	reach[0] = true;
	work.push_back(0);
	while (!work.empty())
	{
		unsigned i = work.back();
		work.pop_back();
		Flow flow = flow_after(i);
		if (flow.falls && i + 1 < count && !reach[i + 1])
		{
			reach[i + 1] = true;
			work.push_back(i + 1);
		}
		if (flow.jumps && !reach[flow.target])
		{
			reach[flow.target] = true;
			work.push_back(flow.target);
		}
	}

	if (timed)
		link_heads();

	for (unsigned i = 0; i < count; i++)
		effect[i] = unit_effect(words[i]);

	bool changed = true;
	while (changed)
	{
		changed = false;
		for (unsigned n = count; n-- > 0;)
		{
			if (!reach[n])
				continue;

			Flow flow = flow_after(n);
			UnitMask out = flow.leaves ? UNIT_ALL : 0;
			if (flow.falls && n + 1 < count)
				out |= paid[n + 1] ? live_in[n + 1] : live_at(n + 1);
			if (flow.jumps)
				out |= pays_target[n] ? live_in[flow.target] : live_at(flow.target);

			UnitMask in = budgeted ? UNIT_ALL : effect[n].use | (out & ~effect[n].kill);
			if (out != live_out[n] || in != live_in[n])
			{
				live_out[n] = out;
				live_in[n] = in;
				changed = true;
			}
		}
	}
}

// The heads of a timed region: where control can arrive from elsewhere, and
// where BlockTiming::build ends a block, so that the run from one head to the
// next is always a prefix of the block the ChargeTable knows at that PC.
void BlockCompiler::find_heads()
{
	unsigned flags[MAX_REGION + 1];
	for (unsigned i = 0; i <= count; i++)
	{
		rsp_timing_op op;
		rsp_timing_decode(i < count ? words[i] : next_word, &op);
		flags[i] = op.flags;
	}
	for (unsigned i = 0; i < count; i++)
		clock_read[i] = (flags[i] & RSP_TIMING_CLOCK) != 0;
	for (unsigned i = 0; i < count; i++)
		head[i] = !i || entry[i] || !((base_word + i) % BlockTiming::width) ||
		          (flags[i - 1] & (RSP_TIMING_BRANCH | RSP_TIMING_VISIBLE | RSP_TIMING_CLOCK)) || info[i - 1].branch;

	for (unsigned i = 0; i < count; i++)
	{
		if (!head[i])
			continue;
		ChargeHead h = {};
		h.index = uint16_t(i);
		h.count = 1;
		while (i + h.count < count && !head[i + h.count])
			h.count++;
		// An unconditional branch's delay slot is compiled for the taken
		// branch only.
		h.enter_clean = !i || !info[i - 1].branch || info[i - 1].conditional;
		// The word behind the run counts: its last word may pair with it.
		for (unsigned n = 0; n <= h.count; n++)
		{
			h.guarded = h.guarded || (flags[i + n] & RSP_TIMING_VISIBLE);
			h.reads_clock = h.reads_clock || (flags[i + n] & RSP_TIMING_CLOCK);
		}
		h.guarded_taken = (flags[i] & RSP_TIMING_VISIBLE) != 0;
		heads->push_back(h);
	}
}

ChargeHead *BlockCompiler::head_at(unsigned i) const
{
	for (ChargeHead &h : *heads)
		if (h.index == i)
			return &h;
	return nullptr;
}

// What control needs in memory or in the caches that arrives at `i` without
// having paid for it.
UnitMask BlockCompiler::live_at(unsigned i) const
{
	return head[i] ? UNIT_ALL : live_in[i];
}

// Which runs one charge can cover (ChargeHead::chain, ChargeHead::taken):
// those that are always executed to their end once the first one is. Not
// around a guarded run. It holds or meets an instruction the CPU can see,
// which may end the region, reads the clocks spent up to its own run, and has
// to be where a private run stops. A read of the DMA bits asks for the clocks
// spent up to it and can only be the last of what a charge covers.
void BlockCompiler::link_heads()
{
	std::vector<ChargeHead> &h = *heads;
	for (size_t k = h.size() - 1; k-- > 0;)
	{
		const unsigned next = h[k + 1].index;
		if (reach[next - 1] && flow_after(next - 1).falls && !info[next - 1].branch && !clock_read[next - 1] && !h[k].guarded &&
		    !h[k + 1].guarded)
		{
			paid[next] = true;
			h[k].chain = uint8_t(h[k + 1].chain + 1);
			h[k].reads_clock = h[k].reads_clock || h[k + 1].reads_clock;
		}
	}
	for (ChargeHead &slot : h)
	{
		if (!slot.index || !reach[slot.index] || slot.guarded_taken || clock_read[slot.index])
			continue;
		const Info &branch = info[slot.index - 1];
		if (!branch.branch || info[slot.index].branch || !is_local(branch))
			continue;
		const ChargeHead *target = head_at((branch.target - base_pc) >> 2);
		if (!target->guarded)
		{
			slot.taken = int16_t(target - &slot);
			slot.reads_clock = slot.reads_clock || target->reads_clock;
			pays_target[slot.index] = target != &slot;
		}
	}
}

// Where a machine-time schedule charges clocks. Every path that leaves the
// straight-line run of instructions [first, last] passes through here once,
// before it stores state or transfers control, with the state pointer live;
// a static cost for the run (rsp_timing_cost over these instructions from the
// region's entry pipeline state) is added to the task's clock at this point.
// Under the legacy schedule the RSP is not charged per instruction, so this
// emits nothing.
void BlockCompiler::charge_run(unsigned, unsigned)
{
}

BlockCompiler::SyncSet BlockCompiler::capture(UnitMask live) const
{
	SyncSet set;
	set.scalars = sdirty;
	for (unsigned u = 0; u < UNIT_COUNT; u++)
	{
		if (vslot[u].valid && vslot[u].dirty && (live & unit_bit(u)))
		{
			set.units |= unit_bit(u);
			set.regs[u] = vslot[u].reg;
		}
	}
	return set;
}

void BlockCompiler::emit_sync(const SyncSet &set)
{
	for (unsigned r = 1; r < 32; r++)
		if (set.scalars & (1u << r))
			uc.store_u32(mem_ptr(st, sr_offset(r)), sreg[r]);

	for (unsigned u = 0; u < UNIT_COUNT; u++)
		if (set.units & unit_bit(u))
			uc.v_storea128(mem_ptr(st, unit_offset(u)), set.regs[u]);
}

// Stores everything dirty on the path being emitted and keeps the cache.
void BlockCompiler::flush_all()
{
	emit_sync(capture(UNIT_ALL));
	sdirty = 0;
	for (auto &slot : vslot)
		slot.dirty = false;
}

void BlockCompiler::invalidate_all()
{
	svalid = 0;
	sdirty = 0;
	for (auto &slot : vslot)
		slot = {};
	vcount = 0;
}

// A C helper reads and writes the vector state in memory, and host vector
// registers do not survive the call: store what the helper or later code
// reads, then forget the vector cache. Scalar registers stay cached; the
// callers store and invalidate the ones their helper touches.
void BlockCompiler::before_helper(unsigned i)
{
	SyncSet set = capture(live_in[i]);
	set.scalars = 0;
	emit_sync(set);
	for (auto &slot : vslot)
		slot = {};
	vcount = 0;
}

// Calls go through a register: generated code can be mapped further from the
// helpers than a direct call reaches.
InvokeNode *BlockCompiler::invoke(const void *fn, const FuncSignature &signature)
{
	Gp target = uc.new_gpz("helper");
	uc.mov(target, Imm(uint64_t(uintptr_t(fn))));
	InvokeNode *node = nullptr;
	uc.cc->invoke(Out(node), target, signature);
	return node;
}

Gp BlockCompiler::sr_read(unsigned r)
{
	if (r == 0)
	{
		Gp zero = uc.new_gp32("zero");
		uc.mov(zero, Imm(0));
		return zero;
	}

	if (!(svalid & (1u << r)))
	{
		if (!sreg[r].is_valid())
			sreg[r] = uc.new_gp32("r%u", r);
		uc.load_u32(sreg[r], mem_ptr(st, sr_offset(r)));
		svalid |= 1u << r;
	}
	return sreg[r];
}

// The register to assign a new value of `r` to. Read the instruction's
// sources first: this marks `r` valid without loading it.
Gp BlockCompiler::sr_write(unsigned r)
{
	if (!sreg[r].is_valid())
		sreg[r] = uc.new_gp32("r%u", r);
	svalid |= 1u << r;
	sdirty |= 1u << r;
	return sreg[r];
}

void BlockCompiler::sr_store(unsigned r)
{
	if (sdirty & (1u << r))
	{
		uc.store_u32(mem_ptr(st, sr_offset(r)), sreg[r]);
		sdirty &= ~(1u << r);
	}
}

void BlockCompiler::set_bool(const Gp &dst, const UniCondition &condition)
{
	Gp one = uc.new_gp32("one");
	Gp zero = uc.new_gp32("zero");
	uc.mov(one, Imm(1));
	uc.mov(zero, Imm(0));
	uc.select(dst, one, zero, condition);
}

void BlockCompiler::emit_chain(const Gp &pc)
{
	uc.store_u32(mem_ptr(st, STATE_OFFSET(pc)), pc);
	if (budgeted)
		uc.store_u32(mem_ptr(st, STATE_OFFSET(remaining)), credit);
	Gp mode = uc.new_gp32("mode");
	uc.mov(mode, Imm(MODE_ENTER));
	uc.ret(mode);
}

void BlockCompiler::emit_chain(uint32_t pc)
{
	Gp next = uc.new_gp32("next");
	uc.mov(next, Imm(pc));
	emit_chain(next);
}

void BlockCompiler::emit()
{
	decode();
	if (timed)
		find_heads();
	analyze();
	// What nothing in the region leads to, as the code behind a call, has no
	// host code and so no resume point.
	if (timed)
		for (ChargeHead &h : *heads)
			h.enter_clean = h.enter_clean && reach[h.index];

	st = uc.new_gpz("state");
	func->set_arg(0, st);
	dmem = uc.new_gpz("dmem");
	uc.load(dmem, mem_ptr(st, STATE_OFFSET(dmem)));

	cond = uc.new_gp32("cond");
	indirect = uc.new_gp32("indirect");
	ill_cond = uc.new_gp32("ill_cond");
	ill_indirect = uc.new_gp32("ill_indirect");
	uc.mov(cond, Imm(0));
	uc.mov(indirect, Imm(0));
	uc.mov(ill_cond, Imm(0));
	uc.mov(ill_indirect, Imm(0));

	if (budgeted)
	{
		credit = uc.new_gp32("credit");
		poll_head = uc.new_gp32("poll_head");
		poll_credit = uc.new_gp32("poll_credit");
		uc.load_u32(credit, mem_ptr(st, STATE_OFFSET(remaining)));
		uc.mov(poll_head, Imm(-1));
		uc.mov(poll_credit, Imm(0));
	}
	if (budgeted || timed)
		emit_resume_entry();

	for (unsigned i = 0; i < count; i++)
	{
		if (entry[i] && reach[i])
			labels[i] = uc.new_label();
		if (head[i] && reach[i])
			landing[i] = uc.new_label();
	}

	// Whether the emission point can be reached by falling through.
	bool open = true;

	for (unsigned i = 0; i < count; i++)
	{
		if (!reach[i])
		{
			open = false;
			continue;
		}

		if (entry[i])
		{
			// Paths merge at a label, so the caches start empty there and
			// whatever the code after it reads must be in memory.
			if (open)
			{
				charge_run(run_start, i - 1);
				emit_sync(capture(paid[i] ? live_in[i] : live_at(i)));
			}
			invalidate_all();
			// Who has not paid enters behind the region's body.
			if (!paid[i])
				uc.bind(labels[i]);
			run_start = i;
		}
		open = true;

		cur = i;
		if (budgeted)
			emit_budget_check(i);
		else if (head[i])
			emit_charge_head(i);
		emit_instruction(i);

		const Info &inf = info[i];
		const Info last = i ? info[i - 1] : Info();
		if (!inf.exits)
		{
			if (i == 0)
			{
				// The dispatcher starts a timed region only with no branch
				// pending.
				if (!timed)
					emit_latent_check();
			}
			else if (inf.branch && last.branch)
				emit_impossible_delay_slot(i);
			else if (last.branch)
				emit_delay_slot(i);
		}

		open = flow_after(i).falls;
		if (!open)
			invalidate_all();
	}

	if (open)
		emit_end_of_block();

	// Cold paths go after the region's body.
	for (size_t n = 0; n < deferred.size(); n++)
		deferred[n]();
}

// A region suspended at one of its later instructions continues there
// (emit_budget_check, emit_charge_head). The first instruction has no resume
// point: the dispatcher enters the region for it.
void BlockCompiler::emit_resume_entry()
{
	bool resumable = false;
	for (unsigned i = 1; i < count; i++)
		resumable = resumable || (reach[i] && (budgeted || head[i]));
	if (!resumable)
		return;

	Gp index = uc.new_gp32("resume");
	Label dispatch = uc.new_label();
	uc.load_u32(index, mem_ptr(st, int32_t(offsetof(Context, resume_index))));
	uc.j(dispatch, test_nz(index));
	deferred.push_back([this, index, dispatch] {
		uc.bind(dispatch);
		uc.store_zero_u32(mem_ptr(st, int32_t(offsetof(Context, resume_index))));
		emit_resume_dispatch(index, 0, resume_points.size());
	});
}

// After the first instruction: if the previous region ended on a branch whose
// delay slot this instruction was, the branch resolves now.
void BlockCompiler::emit_latent_check()
{
	Gp pending = uc.new_gp32("pending");
	uc.load_u32(pending, mem_ptr(st, STATE_OFFSET(has_delay_slot)));
	Label latent = uc.new_label();
	uc.j(latent, test_nz(pending));

	SyncSet set = capture(UNIT_ALL);
	Info first = info[0];
	deferred.push_back([this, latent, set, first] {
		uc.bind(latent);
		charge_run(0, 0);
		emit_sync(set);

		Gp next = uc.new_gp32("next");
		Gp value = uc.new_gp32("value");
		if (first.branch)
		{
			// Two branches in a row across a region boundary: this one's
			// delay slot is the first instruction at the pending target.
			if (first.conditional)
				uc.store_u32(mem_ptr(st, STATE_OFFSET(has_delay_slot)), cond);
			else
			{
				uc.mov(value, Imm(1));
				uc.store_u32(mem_ptr(st, STATE_OFFSET(has_delay_slot)), value);
			}

			uc.load_u32(next, mem_ptr(st, STATE_OFFSET(branch_target)));
			if (first.indirect)
				uc.store_u32(mem_ptr(st, STATE_OFFSET(branch_target)), indirect);
			else
			{
				uc.mov(value, Imm(first.target));
				uc.store_u32(mem_ptr(st, STATE_OFFSET(branch_target)), value);
			}
		}
		else
		{
			uc.store_zero_u32(mem_ptr(st, STATE_OFFSET(has_delay_slot)));
			uc.load_u32(next, mem_ptr(st, STATE_OFFSET(branch_target)));
		}
		emit_chain(next);
	});
}

// A plain region is about to loop from the delay slot `i` back to `target`.
// The one that uses up the task's budget goes through the dispatcher, which
// ends the run there (task_spent). Nothing else would stop a loop that does
// not end.
void BlockCompiler::emit_loop_count(unsigned i, unsigned target)
{
	Label spent = uc.new_label();
	Gp left = uc.new_gp32("left");
	uc.load_u32(left, mem_ptr(st, STATE_OFFSET(remaining)));
	uc.j(spent, sub_s(left, Imm(i - target + 1)));
	uc.store_u32(mem_ptr(st, STATE_OFFSET(remaining)), left);

	SyncSet set = capture(UNIT_ALL);
	uint32_t pc = info[i - 1].target;
	deferred.push_back([this, spent, left, set, pc] {
		uc.bind(spent);
		uc.store_u32(mem_ptr(st, STATE_OFFSET(remaining)), left);
		emit_sync(set);
		emit_chain(pc);
	});
}

// Instruction `i` was the delay slot of the branch before it.
void BlockCompiler::emit_delay_slot(unsigned i)
{
	const Info &last = info[i - 1];
	bool local = is_local(last);
	unsigned target = local ? (last.target - base_pc) >> 2 : 0;

	Label skip;
	if (last.conditional)
	{
		skip = uc.new_label();
		uc.j(skip, test_z(cond));
	}

	// The branch is taken.
	charge_run(run_start, i);
	uc.mov(cond, Imm(0));
	if (local)
	{
		if (budgeted && last.conditional)
			emit_polling_repeat(i);
		if (!budgeted && !timed && target <= i)
			emit_loop_count(i, target);
		const bool pays = pays_target[i];
		emit_sync(capture(pays ? live_in[target] : live_at(target)));
		uc.j(pays ? landing[target] : labels[target]);
	}
	else
	{
		emit_sync(capture(UNIT_ALL));
		if (last.indirect)
			emit_chain(indirect);
		else
			emit_chain(last.target);
	}

	if (last.conditional)
		uc.bind(skip);
}

// Instruction `i` is a branch in the delay slot of the branch before it. If
// the first branch is taken, control goes to its target with this branch
// pending there; if not, this branch is handled after its own delay slot.
void BlockCompiler::emit_impossible_delay_slot(unsigned i)
{
	const Info &inf = info[i];
	const Info &last = info[i - 1];

	Label skip;
	if (last.conditional)
	{
		skip = uc.new_label();
		uc.j(skip, test_z(ill_cond));
	}

	charge_run(run_start, i);
	emit_sync(capture(UNIT_ALL));

	// Whether the second branch is pending: always when it is unconditional,
	// else when its predicate holds, whatever the first branch was. A slice
	// that ends between the two branches resolves the pair across two
	// regions (emit_latent_check) the same way, so neither the budget nor
	// where a slice ends changes the result. The previous backend dropped a
	// conditional second branch after an unconditional first one in task
	// mode. This is the two-PC model as ares has it; no console result is
	// known for a branch in a delay slot: not hardware-verified.
	Gp value = uc.new_gp32("value");
	if (!inf.conditional)
	{
		uc.mov(value, Imm(1));
		uc.store_u32(mem_ptr(st, STATE_OFFSET(has_delay_slot)), value);
	}
	else
		uc.store_u32(mem_ptr(st, STATE_OFFSET(has_delay_slot)), cond);

	if (inf.indirect)
		uc.store_u32(mem_ptr(st, STATE_OFFSET(branch_target)), indirect);
	else
	{
		uc.mov(value, Imm(inf.target));
		uc.store_u32(mem_ptr(st, STATE_OFFSET(branch_target)), value);
	}

	if (last.indirect)
		emit_chain(ill_indirect);
	else
		emit_chain(last.target);

	if (last.conditional)
		uc.bind(skip);
}

// Running off the region: a branch in the last instruction stays pending for
// the first instruction of the next region.
void BlockCompiler::emit_end_of_block()
{
	const Info &last = info[count - 1];

	charge_run(run_start, count - 1);
	emit_sync(capture(UNIT_ALL));
	emit_pending_branch(last);
	emit_chain(end_pc);
}

// Leaving the region before the delay slot of `last`: if that branch is
// taken, it becomes the pending branch of the state.
void BlockCompiler::emit_pending_branch(const Info &last)
{
	if (!last.branch)
		return;

	Label skip;
	if (last.conditional)
	{
		skip = uc.new_label();
		uc.j(skip, test_z(cond));
	}

	Gp value = uc.new_gp32("value");
	if (last.indirect)
		uc.store_u32(mem_ptr(st, STATE_OFFSET(branch_target)), indirect);
	else
	{
		uc.mov(value, Imm(last.target));
		uc.store_u32(mem_ptr(st, STATE_OFFSET(branch_target)), value);
	}
	uc.mov(value, Imm(1));
	uc.store_u32(mem_ptr(st, STATE_OFFSET(has_delay_slot)), value);

	if (last.conditional)
		uc.bind(skip);
}

// BREAK, MTC0 and the semaphore's test-and-set MFC0: what another processor
// can observe, or a read with a side effect. A private run stops before one.
static bool is_observable(uint32_t instr)
{
	if ((instr & 0xfc00003f) == 015)
		return true;
	unsigned cop = instr >> 21;
	return cop == ((020u << 5) | 004) || (cop == (020u << 5) && ((instr >> 11) & 15) == CP0_REGISTER_SP_SEMAPHORE);
}

// The instruction budget, checked before instruction `i`. A budgeted region
// issues one instruction per unit of CPUState::remaining. Before the first
// one it cannot pay for it returns MODE_BUDGET with the complete state in
// memory: the PC at that instruction, and the branch whose delay slot it is
// pending in has_delay_slot and branch_target, as when a region ends on a
// branch. A private run (CPUState::private_only) leaves the same way before
// an observable instruction, and keeps its budget.
//
// That state is enough to continue in a freshly dispatched region, and that
// is what happens after a savestate load or an IMEM write. But slices are a
// few dozen instructions long and end anywhere, so the ordinary case must not
// compile a region for every PC a slice stops at. The exit names the
// instruction in Context::resume_index instead, and the region's entry jumps
// to a stub that puts the pending branch and the register caches back as
// they were here, then continues at this check.
void BlockCompiler::emit_budget_check(unsigned i)
{
	bool observable = is_observable(words[i]);

	Label resume;
	Label stub;
	if (i != 0)
	{
		resume = uc.new_label();
		stub = uc.new_label();
		resume_points.push_back({ i, stub });
		uc.bind(resume);
	}

	Label barrier;
	if (observable)
	{
		Gp private_only = uc.new_gp32("private");
		barrier = uc.new_label();
		uc.load_u8(private_only, mem_ptr(st, STATE_OFFSET(private_only)));
		uc.j(barrier, test_nz(private_only));
	}
	Label spent = uc.new_label();
	uc.j(spent, sub_c(credit, Imm(1)));

	SyncSet dirty = capture(UNIT_ALL);
	SyncSet cached = cached_registers();
	Info last = i ? info[i - 1] : Info();
	unsigned first = run_start;

	deferred.push_back([this, i, observable, resume, stub, barrier, spent, dirty, cached, last, first] {
		if (i != 0)
			emit_resume_stub(stub, resume, last, cached);

		uc.bind(spent);
		// The subtraction that found the budget empty wrapped it.
		uc.mov(credit, Imm(0));
		if (observable)
			uc.bind(barrier);

		if (i > first)
			charge_run(first, i - 1);
		emit_stop(i, last, dirty);
		if (i != 0)
		{
			Gp value = uc.new_gp32("value");
			uc.mov(value, Imm(i));
			uc.store_u32(mem_ptr(st, int32_t(offsetof(Context, resume_index))), value);
		}
		uc.store_u32(mem_ptr(st, STATE_OFFSET(remaining)), credit);

		Gp mode = uc.new_gp32("mode");
		uc.mov(mode, Imm(MODE_BUDGET));
		uc.ret(mode);
	});
}

// Everything the register caches hold here: what a resume stub loads.
BlockCompiler::SyncSet BlockCompiler::cached_registers() const
{
	SyncSet cached;
	cached.scalars = svalid;
	for (unsigned u = 0; u < UNIT_COUNT; u++)
	{
		if (vslot[u].valid)
		{
			cached.units |= unit_bit(u);
			cached.regs[u] = vslot[u].reg;
		}
	}
	return cached;
}

// Puts back the pending branch `last` and the registers cached at a stopping
// point from the state, then goes on there.
void BlockCompiler::emit_resume_stub(const Label &stub, const Label &resume, const Info &last, const SyncSet &cached)
{
	uc.bind(stub);
	if (last.branch)
	{
		if (last.conditional)
			uc.load_u32(cond, mem_ptr(st, STATE_OFFSET(has_delay_slot)));
		if (last.indirect)
			uc.load_u32(indirect, mem_ptr(st, STATE_OFFSET(branch_target)));
		uc.store_zero_u32(mem_ptr(st, STATE_OFFSET(has_delay_slot)));
	}
	for (unsigned r = 1; r < 32; r++)
		if (cached.scalars & (1u << r))
			uc.load_u32(sreg[r], mem_ptr(st, sr_offset(r)));
	for (unsigned u = 0; u < UNIT_COUNT; u++)
		if (cached.units & unit_bit(u))
			uc.v_loada128(cached.regs[u], mem_ptr(st, unit_offset(u)));
	uc.j(resume);
}

// Makes the state in memory complete with instruction `i` still to run.
void BlockCompiler::emit_stop(unsigned i, const Info &last, const SyncSet &dirty)
{
	emit_sync(dirty);
	if (i != 0)
		emit_pending_branch(last);

	Gp value = uc.new_gp32("value");
	uc.mov(value, Imm((base_word + i) << 2));
	uc.store_u32(mem_ptr(st, STATE_OFFSET(pc)), value);
}

// Stall timing. At a head the region pays for the whole run up to the next
// one, before the run's first instruction: Context::pipe names the pipeline
// state, and the cell of the head that belongs to it says what the run costs
// and which state it leaves. A delay slot is charged for the branch it
// belongs to: alone when the branch is taken, else as the start of the run
// that goes on behind it. A cell also covers the runs that can only follow
// (link_heads), and their heads charge nothing on that way. Theirs is for
// control that arrives from elsewhere, and out of line.
//
// The region stops here with MODE_CHARGE, and with nothing charged, when the
// cell holds another state, when the budget is short of the whole run, or in
// a private run that may have to end inside it. The dispatcher then fills the
// cell and comes back, or charges the part that fits as a block of its own.
void BlockCompiler::emit_charge_head(unsigned i)
{
	ChargeHead *h = head_at(i);
	const Info last = i ? info[i - 1] : Info();
	Label charge = uc.new_label();
	Label stop = uc.new_label();
	Label stub;
	if (i != 0)
	{
		stub = uc.new_label();
		resume_points.push_back({ i, stub });
	}

	SyncSet dirty;
	if (!paid[i])
	{
		uc.bind(charge);
		emit_charge(*h, last, stop);
		dirty = capture(UNIT_ALL);
	}
	uc.bind(landing[i]);

	const SyncSet cached = cached_registers();
	// Two units in one host register are equal on every path the region has
	// to here. Control from elsewhere may bring two values, and the stub would
	// load one over the other.
	for (unsigned u = 0; u < UNIT_COUNT; u++)
		for (unsigned v = 0; v < u; v++)
			if ((cached.units & unit_bit(u)) && (cached.units & unit_bit(v)) && cached.regs[u].id() == cached.regs[v].id())
				h->enter_clean = false;

	deferred.push_back([this, i, h, charge, stub, stop, dirty, cached, last] {
		if (i != 0)
			emit_resume_stub(stub, charge, last, cached);
		if (paid[i])
		{
			// Only control from elsewhere charges here. It comes with the
			// state in memory complete.
			if (entry[i])
				uc.bind(labels[i]);
			uc.bind(charge);
			emit_charge(*h, last, stop);
			uc.j(landing[i]);
		}

		uc.bind(stop);
		emit_stop(i, last, dirty);
		Gp address = uc.new_gpz("head");
		uc.mov(address, Imm(uint64_t(uintptr_t(h))));
		uc.store(mem_ptr(st, int32_t(offsetof(Context, head))), address);
		Gp mode = uc.new_gp32("mode");
		uc.mov(mode, Imm(MODE_CHARGE));
		uc.ret(mode);
	});
}

// The charge itself: pays from the head's cell, or goes to `stop`.
void BlockCompiler::emit_charge(const ChargeHead &h, const Info &last, const Label &stop)
{
	const bool always_taken = last.branch && !last.conditional;
	if (always_taken ? h.guarded_taken : h.guarded)
	{
		Gp private_only = uc.new_gp32("private");
		uc.load_u8(private_only, mem_ptr(st, STATE_OFFSET(private_only)));
		if (last.branch && last.conditional && !h.guarded_taken)
			uc.j(stop, ucmp_gt(private_only, cond)); // both are 0 or 1
		else
			uc.j(stop, test_nz(private_only));
	}
	if (h.reads_clock)
	{
		Gp hold_clock = uc.new_gp32("hold");
		uc.load_u8(hold_clock, mem_ptr(st, STATE_OFFSET(hold_clock)));
		uc.j(stop, test_nz(hold_clock));
	}

	const uint32_t set_bytes = sizeof(h.cells[0]);
	Gp cells = uc.new_gpz("cells");
	const bool fixed = last.branch && !last.conditional && !last.indirect;
	const unsigned fixed_key = fixed ? rsp_timing_branch_key(1, last.target) : 0;
	uc.mov(cells, Imm(uint64_t(uintptr_t(h.cells[fixed_key]))));
	if (last.branch && last.indirect)
	{
		// Keys 1 and 2: bit 2 of the target (rsp_timing_branch_key).
		static_assert(sizeof(ChargeCell) * ChargeHead::ways == 32, "A target's bit 2 picks the set.");
		Gp offset = uc.new_gp32("offset");
		uc.and_(offset, indirect, Imm(4));
		uc.shl(offset, offset, Imm(3));
		uc.add(offset, offset, Imm(set_bytes));
		if (last.conditional)
		{
			Gp none = uc.new_gp32("none");
			uc.mov(none, Imm(0));
			uc.select(offset, offset, none, test_nz(cond));
		}
		uc.add(cells, cells, offset.r64());
	}
	else if (last.branch && last.conditional)
	{
		Gp offset = uc.new_gp32("offset");
		uc.shl(offset, cond, Imm(rsp_timing_branch_key(1, last.target) == 2 ? 6 : 5));
		uc.add(cells, cells, offset.r64());
	}

	Gp pipe = uc.new_gp32("pipe");
	Gp way = uc.new_gp32("way");
	Gp value = uc.new_gp32("cell");
	Gp left = uc.new_gp32("left");
	uc.load_u32(pipe, mem_ptr(st, int32_t(offsetof(Context, pipe))));
	uc.and_(way, pipe, Imm(ChargeHead::ways - 1));
	uc.shl(way, way, Imm(3));
	uc.add(cells, cells, way.r64());
	uc.load_u16(value, mem_ptr(cells, int32_t(offsetof(ChargeCell, from))));
	uc.j(stop, cmp_ne(value, pipe));
	uc.load_u32(left, mem_ptr(st, STATE_OFFSET(remaining)));
	uc.load_u32(value, mem_ptr(cells, int32_t(offsetof(ChargeCell, clocks))));
	uc.j(stop, sub_c(left, value));
	uc.load_u16(value, mem_ptr(cells, int32_t(offsetof(ChargeCell, after))));
	uc.store_u32(mem_ptr(st, STATE_OFFSET(remaining)), left);
	uc.store_u32(mem_ptr(st, int32_t(offsetof(Context, pipe))), value);
}

// Jumps to the stub of resume point `index` among [first, last), which are in
// instruction order.
void BlockCompiler::emit_resume_dispatch(const Gp &index, size_t first, size_t last)
{
	if (last - first == 1)
	{
		uc.j(resume_points[first].stub);
		return;
	}

	size_t middle = first + (last - first) / 2;
	Label upper = uc.new_label();
	uc.j(upper, ucmp_ge(index, Imm(resume_points[middle].index)));
	emit_resume_dispatch(index, first, middle);
	uc.bind(upper);
	emit_resume_dispatch(index, middle, last);
}

// The length of the loop from instruction `head` to the delay slot `slot` of
// its backward branch if it only polls, else 0. A polling loop reads COP0
// registers other than the semaphore, loads from DMEM and masks, and ends in
// BEQ or BNE with an empty delay slot. No register carries a value from one
// iteration to the next, and what the loop reads from outside cannot change
// before the slice ends, since the CPU is stopped for the slice. So an
// iteration that follows a whole one repeats it. The length is a power of two.
unsigned BlockCompiler::polling_period(unsigned head, unsigned slot) const
{
	if (head > slot || words[slot] != 0)
		return 0;
	unsigned length = slot - head + 1;
	if (length < 3 || length > 16 || (length & (length - 1)))
		return 0;
	unsigned condition = words[slot - 1] >> 26;
	if (condition != 004 && condition != 005)
		return 0;

	uint32_t written = 0, inputs = 0;
	bool polls = false;
	for (unsigned n = head; n + 1 < slot; n++)
	{
		uint32_t instr = words[n];
		unsigned op = instr >> 26, rs = (instr >> 21) & 31, rt = (instr >> 16) & 31;
		if (!instr)
			continue;
		if ((instr >> 21) == (020u << 5) && ((instr >> 11) & 15) != CP0_REGISTER_SP_SEMAPHORE)
			polls = true;
		else if (op == 043 || (op >= 014 && op <= 016))
			inputs |= (1u << rs) & ~written;
		else
			return 0;
		if (rt)
			written |= 1u << rt;
	}
	return polls && !(written & inputs) ? length : 0;
}

// On the taken backward branch of a polling loop, whose delay slot is `i`.
// Two taken backedges in a row, one loop length of budget apart, prove that a
// whole iteration ran and came back to the same registers. All the whole
// iterations the budget still covers would do the same, so they are charged
// at once; the instructions left over run at their ordinary boundaries.
void BlockCompiler::emit_polling_repeat(unsigned i)
{
	unsigned head = (info[i - 1].target - base_pc) >> 2;
	unsigned period = polling_period(head, i);
	if (!period)
		return;

	Label note = uc.new_label();
	Gp issued = uc.new_gp32("issued");
	uc.j(note, cmp_ne(poll_head, Imm(head)));
	uc.sub(issued, poll_credit, credit);
	uc.j(note, cmp_ne(issued, Imm(period)));
	uc.and_(credit, credit, Imm(period - 1));
	uc.bind(note);
	uc.mov(poll_head, Imm(head));
	uc.mov(poll_credit, credit);
}

// Leaves the region from inside instruction `i` (BREAK, or a COP0 access that
// ends the time slice), with all state stored. The PC to resume at depends on
// whether `i` was a delay slot.
void BlockCompiler::emit_exit_dynamic(unsigned i, const Gp &mode)
{
	uint32_t next_pc = (((base_word + i) << 2) + 4) & 0xffc;
	Gp next = uc.new_gp32("next");

	charge_run(run_start, i);

	if (i == 0)
	{
		Gp pending = uc.new_gp32("pending");
		Label done = uc.new_label();
		uc.mov(next, Imm(next_pc));
		uc.load_u32(pending, mem_ptr(st, STATE_OFFSET(has_delay_slot)));
		uc.j(done, test_z(pending));
		uc.store_zero_u32(mem_ptr(st, STATE_OFFSET(has_delay_slot)));
		uc.load_u32(next, mem_ptr(st, STATE_OFFSET(branch_target)));
		uc.bind(done);
	}
	else
	{
		const Info &last = info[i - 1];
		if (!last.branch)
			uc.mov(next, Imm(next_pc));
		else
		{
			if (last.indirect)
				uc.mov(next, indirect);
			else
				uc.mov(next, Imm(last.target));

			if (last.conditional)
			{
				Gp fall = uc.new_gp32("fall");
				uc.mov(fall, Imm(next_pc));
				uc.select(next, next, fall, test_nz(cond));
			}
		}
	}

	uc.store_u32(mem_ptr(st, STATE_OFFSET(pc)), next);
	if (budgeted)
		uc.store_u32(mem_ptr(st, STATE_OFFSET(remaining)), credit);
	uc.ret(mode);
}

// Before a branch instruction overwrites `cond` and `indirect`: keep the
// pending branch's values if this instruction is its delay slot.
void BlockCompiler::save_impossible_delay_slot(unsigned i)
{
	if (i == 0)
		return;
	const Info &last = info[i - 1];
	if (last.branch && last.conditional)
		uc.mov(ill_cond, cond);
	if (last.branch && last.indirect)
		uc.mov(ill_indirect, indirect);
}

Gp BlockCompiler::dmem_address(const Gp &base, int32_t offset)
{
	Gp address = uc.new_gp32("address");
	uc.add(address, base, Imm(offset));
	uc.and_(address, address, Imm(0xfff));
	return address;
}

Mem BlockCompiler::dmem_ptr(const Gp &address)
{
	return mem_ptr(dmem, address.r64());
}

// DMEM holds big-endian words in host order, so a byte lives at address ^ 3
// and an aligned halfword at address ^ 2. Accesses that straddle a word, or
// wrap at the end of DMEM, go byte by byte on a cold path.
void BlockCompiler::emit_load(uint32_t instr, unsigned size, bool sign)
{
	unsigned rt = (instr >> 16) & 31;
	unsigned rs = (instr >> 21) & 31;
	if (rt == 0)
		return;

	Gp address = dmem_address(sr_read(rs), int16_t(instr));
	Gp value = uc.new_gp32("value");

	if (size == 1)
	{
		uc.xor_(address, address, Imm(3));
		if (sign)
			uc.load_i8(value, dmem_ptr(address));
		else
			uc.load_u8(value, dmem_ptr(address));
	}
	else
	{
		Label unaligned = uc.new_label();
		Label done = uc.new_label();
		uc.j(unaligned, test_nz(address, Imm(size - 1)));
		if (size == 2)
		{
			Gp flipped = uc.new_gp32("flipped");
			uc.xor_(flipped, address, Imm(2));
			if (sign)
				uc.load_i16(value, dmem_ptr(flipped));
			else
				uc.load_u16(value, dmem_ptr(flipped));
		}
		else
			uc.load_u32(value, dmem_ptr(address));
		uc.bind(done);

		deferred.push_back([this, unaligned, done, address, value, size, sign] {
			uc.bind(unaligned);
			Gp at = uc.new_gp32("at");
			Gp byte = uc.new_gp32("byte");
			for (unsigned n = 0; n < size; n++)
			{
				uc.add(at, address, Imm(n));
				uc.xor_(at, at, Imm(3));
				uc.and_(at, at, Imm(0xfff));
				if (n == 0)
				{
					if (sign)
						uc.load_i8(value, dmem_ptr(at));
					else
						uc.load_u8(value, dmem_ptr(at));
				}
				else
				{
					uc.load_u8(byte, dmem_ptr(at));
					uc.shl(value, value, Imm(8));
					uc.or_(value, value, byte);
				}
			}
			uc.j(done);
		});
	}

	Gp dst = sr_write(rt);
	uc.mov(dst, value);
}

void BlockCompiler::emit_store(uint32_t instr, unsigned size)
{
	unsigned rt = (instr >> 16) & 31;
	unsigned rs = (instr >> 21) & 31;

	Gp value = sr_read(rt);
	Gp address = dmem_address(sr_read(rs), int16_t(instr));

	if (size == 1)
	{
		uc.xor_(address, address, Imm(3));
		uc.store_u8(dmem_ptr(address), value);
		return;
	}

	Label unaligned = uc.new_label();
	Label done = uc.new_label();
	uc.j(unaligned, test_nz(address, Imm(size - 1)));
	if (size == 2)
	{
		Gp flipped = uc.new_gp32("flipped");
		uc.xor_(flipped, address, Imm(2));
		uc.store_u16(dmem_ptr(flipped), value);
	}
	else
		uc.store_u32(dmem_ptr(address), value);
	uc.bind(done);

	deferred.push_back([this, unaligned, done, address, value, size] {
		uc.bind(unaligned);
		Gp at = uc.new_gp32("at");
		Gp byte = uc.new_gp32("byte");
		for (unsigned n = 0; n < size; n++)
		{
			uc.add(at, address, Imm(n));
			uc.xor_(at, at, Imm(3));
			uc.and_(at, at, Imm(0xfff));
			uc.shr(byte, value, Imm(8 * (size - 1 - n)));
			uc.store_u8(dmem_ptr(at), byte);
		}
		uc.j(done);
	});
}

// MFC0 and MTC0 reach the rest of the machine (status, semaphore, DMA, the
// RDP command list) and can end the time slice, so they run in C with the
// complete state in memory.
void BlockCompiler::emit_cop0(unsigned i, uint32_t instr)
{
	unsigned rd = (instr >> 11) & 31;
	unsigned rs = (instr >> 21) & 31;
	unsigned rt = (instr >> 16) & 31;
	if (rs != 000 && rs != 004)
		return;

	// Under the instruction budget only the semaphore has a read side
	// effect (RSP_MFC0), and no read ends the slice. With stall timing the
	// DMA bits depend on the clock.
	if ((budgeted || timed) && rs == 000 && (rd & 15) != CP0_REGISTER_SP_SEMAPHORE)
	{
		if (rt != 0)
		{
			Gp reg = uc.new_gpz("cr");
			Gp value = uc.new_gp32("value");
			uc.load(reg, mem_ptr(st, int32_t(offsetof(CPUState, cp0) + offsetof(CP0, cr) + (rd & 15) * sizeof(uint32_t *))));
			uc.load_u32(value, mem_ptr(reg));
			if (timed && (rd & 15) >= CP0_REGISTER_SP_STATUS && (rd & 15) <= CP0_REGISTER_DMA_BUSY)
			{
				// The call changes no register of the RSP, so nothing is flushed.
				Label ask = uc.new_label(), asked = uc.new_label();
				Gp pending = uc.new_gp32("dma");
				uc.load_u8(pending, mem_ptr(st, STATE_OFFSET(dma_pending)));
				uc.j(ask, test_nz(pending));
				uc.bind(asked);
				deferred.push_back([this, ask, asked, value, rd] {
					uc.bind(ask);
					Gp bits = uc.new_gp32("bits");
					InvokeNode *node = invoke(reinterpret_cast<const void *>(RSP_DMA_BITS), FuncSignature::build<uint32_t, CPUState *, unsigned>());
					node->set_arg(0, st);
					node->set_arg(1, Imm(rd & 15));
					node->set_ret(0, bits);
					uc.or_(value, value, bits);
					uc.j(asked);
				});
			}
			uc.mov(sr_write(rt), value);
		}
		return;
	}

	flush_all();
	before_helper(i);

	Gp mode = uc.new_gp32("mode");
	InvokeNode *node;
	if (rs == 000)
	{
		node = invoke(reinterpret_cast<const void *>(RSP_MFC0), FuncSignature::build<int, CPUState *, unsigned, unsigned>());
		node->set_arg(0, st);
		node->set_arg(1, Imm(rt));
		node->set_arg(2, Imm(rd));
		// The helper wrote sr[rt].
		svalid &= ~(1u << rt);
	}
	else
	{
		node = invoke(reinterpret_cast<const void *>(RSP_MTC0), FuncSignature::build<int, CPUState *, unsigned, unsigned>());
		node->set_arg(0, st);
		node->set_arg(1, Imm(rd));
		node->set_arg(2, Imm(rt));
	}
	node->set_ret(0, mode);

	Label leave = uc.new_label();
	uc.j(leave, cmp_ne(mode, Imm(MODE_CONTINUE)));
	deferred.push_back([this, leave, mode, i] {
		uc.bind(leave);
		emit_exit_dynamic(i, mode);
	});
}

void BlockCompiler::emit_special(unsigned i, uint32_t instr)
{
	unsigned rd = (instr >> 11) & 31;
	unsigned rt = (instr >> 16) & 31;
	unsigned rs = (instr >> 21) & 31;
	unsigned shift = (instr >> 6) & 31;
	uint32_t pc = (base_word + i) << 2;

	switch (instr & 63)
	{
	case 000: // SLL
	case 002: // SRL
	case 003: // SRA
	{
		if (rd == 0)
			break;
		Gp src = sr_read(rt);
		Gp dst = sr_write(rd);
		switch (instr & 63)
		{
		case 000:
			uc.shl(dst, src, Imm(shift));
			break;
		case 002:
			uc.shr(dst, src, Imm(shift));
			break;
		default:
			uc.sar(dst, src, Imm(shift));
			break;
		}
		break;
	}

	case 004: // SLLV
	case 006: // SRLV
	case 007: // SRAV
	{
		if (rd == 0)
			break;
		Gp src = sr_read(rt);
		Gp amount = uc.new_gp32("amount");
		uc.and_(amount, sr_read(rs), Imm(31));
		Gp dst = sr_write(rd);
		switch (instr & 63)
		{
		case 004:
			uc.shl(dst, src, amount);
			break;
		case 006:
			uc.shr(dst, src, amount);
			break;
		default:
			uc.sar(dst, src, amount);
			break;
		}
		break;
	}

	case 010: // JR
		save_impossible_delay_slot(i);
		uc.mov(indirect, sr_read(rs));
		uc.mov(cond, Imm(info[i].conditional ? 1 : 0));
		break;

	case 011: // JALR
		save_impossible_delay_slot(i);
		uc.mov(indirect, sr_read(rs));
		if (rd != 0)
			uc.mov(sr_write(rd), Imm((pc + 8) & 0xffc));
		uc.mov(cond, Imm(info[i].conditional ? 1 : 0));
		break;

	case 015: // BREAK
	{
		flush_all();
		Gp mode = uc.new_gp32("mode");
		uc.mov(mode, Imm(MODE_BREAK));
		emit_exit_dynamic(i, mode);
		break;
	}

	case 040: // ADD
	case 041: // ADDU
	case 042: // SUB
	case 043: // SUBU
	case 044: // AND
	case 045: // OR
	case 046: // XOR
	case 047: // NOR
	case 052: // SLT
	case 053: // SLTU
	{
		if (rd == 0)
			break;
		Gp a = sr_read(rs);
		Gp b = sr_read(rt);
		Gp dst = sr_write(rd);
		switch (instr & 63)
		{
		case 040:
		case 041:
			uc.add(dst, a, b);
			break;
		case 042:
		case 043:
			uc.sub(dst, a, b);
			break;
		case 044:
			uc.and_(dst, a, b);
			break;
		case 045:
			uc.or_(dst, a, b);
			break;
		case 046:
			uc.xor_(dst, a, b);
			break;
		case 047:
			uc.or_(dst, a, b);
			uc.not_(dst, dst);
			break;
		case 052:
			set_bool(dst, scmp_lt(a, b));
			break;
		default:
			set_bool(dst, ucmp_lt(a, b));
			break;
		}
		break;
	}

	default:
		break;
	}
}

void BlockCompiler::emit_instruction(unsigned i)
{
	uint32_t instr = words[i];
	uint32_t pc = (base_word + i) << 2;
	unsigned rt = (instr >> 16) & 31;
	unsigned rs = (instr >> 21) & 31;
	int32_t simm = int16_t(instr);
	uint32_t zimm = uint16_t(instr);
	uint32_t link = (pc + 8) & 0xffc;

	if ((instr >> 25) == 0x25)
	{
		emit_vu(i, instr);
		return;
	}

	switch (instr >> 26)
	{
	case 000:
		emit_special(i, instr);
		break;

	case 001: // REGIMM
		switch (rt)
		{
		case 000: // BLTZ
		case 020: // BLTZAL
			save_impossible_delay_slot(i);
			set_bool(cond, scmp_lt(sr_read(rs), Imm(0)));
			// The link register is written after the condition is read.
			if (rt == 020)
				uc.mov(sr_write(31), Imm(link));
			break;

		case 001: // BGEZ
		case 021: // BGEZAL
			save_impossible_delay_slot(i);
			set_bool(cond, scmp_ge(sr_read(rs), Imm(0)));
			if (rt == 021)
				uc.mov(sr_write(31), Imm(link));
			break;

		default:
			break;
		}
		break;

	case 002: // J
		save_impossible_delay_slot(i);
		uc.mov(cond, Imm(info[i].conditional ? 1 : 0));
		break;

	case 003: // JAL
		save_impossible_delay_slot(i);
		uc.mov(sr_write(31), Imm(link));
		uc.mov(cond, Imm(info[i].conditional ? 1 : 0));
		break;

	case 004: // BEQ
	case 005: // BNE
	{
		save_impossible_delay_slot(i);
		Gp a = sr_read(rs);
		Gp b = sr_read(rt);
		set_bool(cond, (instr >> 26) == 004 ? cmp_eq(a, b) : cmp_ne(a, b));
		break;
	}

	case 006: // BLEZ
		save_impossible_delay_slot(i);
		if (rs != 0)
			set_bool(cond, scmp_le(sr_read(rs), Imm(0)));
		else
			uc.mov(cond, Imm(info[i].conditional ? 1 : 0));
		break;

	case 007: // BGTZ
		save_impossible_delay_slot(i);
		if (rs != 0)
			set_bool(cond, scmp_gt(sr_read(rs), Imm(0)));
		break;

	case 010: // ADDI
	case 011: // ADDIU
		if (rt == 0)
			break;
		if (rs == 0)
			uc.mov(sr_write(rt), Imm(simm));
		else
		{
			Gp src = sr_read(rs);
			uc.add(sr_write(rt), src, Imm(simm));
		}
		break;

	case 012: // SLTI
	case 013: // SLTIU; the immediate is sign-extended, the comparison unsigned
	{
		if (rt == 0)
			break;
		Gp src = sr_read(rs);
		Gp dst = sr_write(rt);
		set_bool(dst, (instr >> 26) == 012 ? scmp_lt(src, Imm(simm)) : ucmp_lt(src, Imm(simm)));
		break;
	}

	case 014: // ANDI
	case 015: // ORI
	case 016: // XORI
	{
		if (rt == 0)
			break;
		Gp src = sr_read(rs);
		Gp dst = sr_write(rt);
		switch (instr >> 26)
		{
		case 014:
			uc.and_(dst, src, Imm(zimm));
			break;
		case 015:
			uc.or_(dst, src, Imm(zimm));
			break;
		default:
			uc.xor_(dst, src, Imm(zimm));
			break;
		}
		break;
	}

	case 017: // LUI
		if (rt != 0)
			uc.mov(sr_write(rt), Imm(int32_t(zimm << 16)));
		break;

	case 020: // COP0
		emit_cop0(i, instr);
		break;

	case 022: // COP2
		emit_cop2(i, instr);
		break;

	case 040: // LB
		emit_load(instr, 1, true);
		break;
	case 041: // LH
		emit_load(instr, 2, true);
		break;
	case 043: // LW
	case 047: // LWU
		emit_load(instr, 4, false);
		break;
	case 044: // LBU
		emit_load(instr, 1, false);
		break;
	case 045: // LHU
		emit_load(instr, 2, false);
		break;

	case 050: // SB
		emit_store(instr, 1);
		break;
	case 051: // SH
		emit_store(instr, 2);
		break;
	case 053: // SW
		emit_store(instr, 4);
		break;

	case 062: // LWC2
		emit_lwc2(i, instr);
		break;
	case 072: // SWC2
		emit_swc2(i, instr);
		break;

	default:
		break;
	}
}
} // namespace JIT
} // namespace RSP
