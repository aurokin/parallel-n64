// What the recompiler charges for a block under stall timing
// (rsp/rsp_timing.h), and the table that remembers it. The dispatcher charges
// from the table; compiled regions charge themselves from copies of its
// entries (ChargeHead).
//
// The charge is a pure function of four things:
//
//   F(pc, branch key, IMEM words, pipeline state on entry)
//     -> the words in the block, how many of them a private run may issue,
//        and for every prefix of the block its clocks and the pipeline
//        state behind it
//
// BlockTiming::build computes F by running the timing model over the block.
// ChargeTable is a memo of F under a key that names each input exactly, so
// a hit is the value build would return and a missing entry is only a call
// to build:
//
//   - pc and the branch key are in the key as they are.
//   - The IMEM words are named by a window id. IMEM is 64 groups of 16
//     words, a block never leaves its group, and the model reads one word
//     past the last instruction it charges (the pair decision), so the 17
//     words from the group's first to the next group's first, wrapping at
//     the end of IMEM, are every word F can read.
//   - The entry state is named by a state id.
//
// Both ids come from tables that compare whole records (IdTable): two ids
// are equal exactly when the bytes are. Nothing is dropped when IMEM
// changes. The groups a changed code block touches lose their window id and
// get the id of their new content when next charged, so timings built for
// content that comes back, as microcode does between tasks, are found again.

#ifndef RSP_JIT_CHARGE_HPP__
#define RSP_JIT_CHARGE_HPP__

#include <memory>
#include <stdint.h>
#include <string.h>
#include <type_traits>

#include "state.hpp"
#include "../mupen64plus-core/src/rsp/rsp_timing.h"

namespace RSP
{
namespace JIT
{
using BlockFn = uint32_t (*)(void *context);

struct BlockTiming
{
	static constexpr unsigned width = 16;
	rsp_pipeline_state entry;
	unsigned count;
	unsigned private_count;
	unsigned clockless_count; // words before one that reads the DMA bits
	unsigned clocks[width];
	rsp_pipeline_state after[width];

	// `timing.state` is the entry state and is left as it was. `key` is the
	// rsp_timing_branch_key of the taken branch whose delay slot `pc` is, 0
	// when it is not one.
	void build(const uint32_t *imem, rsp_timing &timing, unsigned pc, unsigned key)
	{
		// The model reads a branch target only for its key.
		const uint32_t target = key == 2 ? 4 : 0;
		entry = timing.state;
		private_count = clockless_count = width;
		unsigned sum = 0;
		// A pending taken branch leaves after the first word. Otherwise
		// stop on the branch itself: only then is the slot's target known.
		// Align the other ends so slices converge on the same blocks.
		unsigned limit = key ? 1 : width - pc % width;
		for (unsigned i = 0; i < limit; i++)
		{
			sum += rsp_timing_cost(&timing, imem, (pc + i) << 2, key != 0, target);
			clocks[i] = sum;
			after[i] = timing.state;
			count = i + 1;

			// Visibility belongs to the issue (possibly a pair), but a
			// DMA can change the next word, so end at the actual MTC0. A
			// read of the clock needs all before it charged, and no more.
			const auto &op = timing.cache[pc + i];
			if (op.visible & RSP_TIMING_VISIBLE)
				private_count = i;
			if (op.visible & RSP_TIMING_CLOCK)
				clockless_count = i;
			if (op.alone.flags & (RSP_TIMING_VISIBLE | RSP_TIMING_CLOCK | RSP_TIMING_BRANCH))
				break;
		}
		timing.state = entry;
	}
};

// Gives each distinct value of a record an id from 1 up. A lookup compares
// the whole record, so equal ids mean equal bytes and the reverse. Ids are
// never reused: a full table is cleared by its owner, who then drops every
// id it handed out.
template <typename Record>
class IdTable
{
	static_assert(std::is_trivially_copyable<Record>::value && sizeof(Record) % sizeof(uint32_t) == 0,
	              "Records are hashed and compared as 32-bit words.");

public:
	static constexpr unsigned max_ids = 0xffff;

	explicit IdTable(unsigned capacity_)
	{
		capacity = capacity_ < 1 ? 1 : capacity_ > max_ids ? max_ids : capacity_;
		unsigned slot_count = 4;
		while (slot_count < 2 * capacity)
			slot_count *= 2;
		mask = slot_count - 1;
		records.reset(new Record[capacity + 1]);
		slots.reset(new uint16_t[slot_count]());
	}

	const Record &operator[](unsigned id) const
	{
		return records[id];
	}

	unsigned size() const
	{
		return used;
	}

	void clear()
	{
		memset(slots.get(), 0, (size_t(mask) + 1) * sizeof(uint16_t));
		used = 0;
	}

	// The record's id, new if this value has none; 0 when it has none and
	// the table is full.
	unsigned intern(const Record &record)
	{
		unsigned slot = hash(record) & mask;
		while (unsigned id = slots[slot])
		{
			if (!memcmp(&records[id], &record, sizeof(Record)))
				return id;
			slot = (slot + 1) & mask;
		}
		if (used == capacity)
			return 0;
		records[++used] = record;
		slots[slot] = uint16_t(used);
		return used;
	}

private:
	static unsigned hash(const Record &record)
	{
		uint64_t h = 0x9e3779b97f4a7c15ull;
		for (size_t i = 0; i < sizeof(Record); i += sizeof(uint32_t))
		{
			uint32_t word;
			memcpy(&word, reinterpret_cast<const char *>(&record) + i, sizeof(word));
			h = (h ^ word) * 0xff51afd7ed558ccdull;
			h ^= h >> 32;
		}
		return unsigned(h);
	}

	std::unique_ptr<Record[]> records;
	std::unique_ptr<uint16_t[]> slots;
	unsigned capacity = 0;
	unsigned mask = 0;
	unsigned used = 0;
};

// One remembered charge: the whole block, or its first `count` words where
// a budget or a private run cuts it short. Two fit a cache line and a hit
// reads nothing else.
struct alignas(32) ChargeEntry
{
	uint64_t key;          // 0: empty
	BlockFn code;          // the compiled prefix; null until it first runs
	uint16_t after;        // state id behind the prefix
	uint16_t clocks;       // what the prefix costs
	uint8_t count;         // words in the prefix
	uint8_t private_count; // whole blocks: the words a private run may issue
	uint8_t clockless_count; // and those it may issue with CPUState::hold_clock
};
static_assert(sizeof(ChargeEntry) == 32, "Two entries to a cache line.");

// What the slow paths did. A hit counts nothing.
struct ChargeStats
{
	uint64_t blocks_built;     // whole-block timings simulated
	uint64_t prefixes_built;   // timings simulated again for a cut block
	uint64_t evictions;        // entries pushed out of a full bucket
	uint64_t states_interned;  // lookups of a pipeline state's id
	uint64_t windows_interned; // lookups of an IMEM group's id
	uint64_t state_resets;     // the state ids ran out
	uint64_t window_resets;    // the window ids ran out
	uint64_t code_resets;      // compiled code was flushed
	uint64_t region_runs;      // times the dispatcher entered a timed region
	uint64_t cells_filled;     // charges a region asked for
	uint64_t regions_compiled;
};

// One remembered charge inside a compiled region: from pipeline state `from`
// the run costs `clocks` and leaves state `after`. `from` 0 names no state,
// so a zeroed cell never hits.
struct ChargeCell
{
	uint16_t from;
	uint16_t after;
	uint32_t clocks;
};

// A region compiled for stall timing charges at its heads: the instructions
// where a straight run begins (BlockCompiler::is_head). Each head has a set
// of cells per branch key, picked by the low bits of the state's id, because
// the states a head is entered with are few and mostly the same ones. The
// generated code tests one cell (emit_charge_head); a miss leaves the region
// and the dispatcher fills the cell from the ChargeTable. So a cell is only
// ever a copy of what the table says, for the words the region was compiled
// from, and it dies with the table's state ids. The more runs one charge
// covers the better: what a run computes for the next one to overwrite has to
// be right at a head where the region can stop, and nowhere else.
struct ChargeHead
{
	static constexpr unsigned ways = 4;
	static constexpr unsigned keys = 3;
	ChargeCell cells[keys][ways];
	uint16_t index;   // the head's instruction in the region
	uint8_t count;    // words up to the next head: the run without a taken branch pending
	bool enter_clean; // control can start here with no branch pending
	bool guarded;     // a private run may have to stop in the run, so it stops here
	bool reads_clock; // the same with CPUState::hold_clock, for all the runs the head pays for
	// `guarded` for a delay slot whose branch is taken: nothing but the slot's
	// own word runs then, and it issues alone. What stands behind a loop that
	// waits is often an MTC0, and must not stop the loop on every turn.
	bool guarded_taken;
	// A charge may cover more than the head's own run, where control cannot
	// go anywhere else: the runs of the next `chain` heads, which follow by
	// falling through, and behind a delay slot with its branch taken those of
	// the target head, `taken` places from this one, and of its chain. 0: the
	// target charges for itself.
	uint8_t chain;
	int16_t taken;
};
static_assert(sizeof(ChargeCell) == 8, "Generated code scales by 8.");

// How much the table holds. Running out of any of the three only costs
// rebuilds.
struct ChargeLimits
{
	unsigned entries = 16384;
	unsigned states = 16384;
	unsigned windows = 2048;
};

class ChargeTable
{
public:
	static constexpr unsigned groups = IMEM_WORDS / BlockTiming::width;

	// The model, with the pipeline state in the form the plugin exchanges
	// and the savestate keeps. `timing.state` is the RSP's state whenever
	// the dispatcher is not running. Inside a run the state is `current`,
	// an id, and `timing.state` is scratch; `current` 0 means the state is
	// in `timing.state` and has no id yet.
	rsp_timing timing = {};
	ChargeStats stats = {};

	explicit ChargeTable(const ChargeLimits &limits = ChargeLimits())
	    : states(limits.states < 2 ? 2 : limits.states)
	    , windows(limits.windows)
	{
		unsigned buckets = 1;
		while (2 * buckets < limits.entries)
			buckets *= 2;
		bucket_mask = buckets - 1;
		entries.reset(new ChargeEntry[2 * buckets]());
		prefixes.reset(new PrefixClocks[2 * buckets]);
	}

	// The dispatcher starts: `timing.state` may have been replaced since
	// it last ran (a state load, a wait cut short).
	void enter()
	{
		if (current && memcmp(&states[current], &timing.state, sizeof(timing.state)))
			current = 0;
	}

	// The dispatcher returns.
	void leave()
	{
		if (current)
			timing.state = states[current];
	}

	const rsp_pipeline_state &state() const
	{
		return current ? states[current] : timing.state;
	}

	// Moves the state into `timing.state`, for a change the table does not
	// make itself.
	rsp_timing &settle()
	{
		leave();
		current = 0;
		return timing;
	}

	// `prefix` 0 is the whole block. A state or window without an id gives
	// a key no entry has.
	uint64_t key_of(unsigned pc, unsigned branch, unsigned prefix) const
	{
		return (uint64_t(1) << 63) | (uint64_t(prefix) << 44) | (uint64_t(branch) << 42) | (uint64_t(pc) << 32) |
		       (uint64_t(window_id[pc / BlockTiming::width]) << 16) | current;
	}

	ChargeEntry *find(uint64_t key) const
	{
		ChargeEntry *way = bucket(key);
		return way[0].key == key ? way : way[1].key == key ? way + 1 : nullptr;
	}

	// The entry for the first `prefix` words of the block at `pc`, built
	// when the table lacks it. It stays valid until the next resolve or
	// reset.
	ChargeEntry *resolve(const uint32_t *imem, unsigned pc, unsigned branch, unsigned prefix)
	{
		for (;;)
		{
			if (!current)
				current = uint16_t(intern_state(timing.state));
			uint16_t &window = window_id[pc / BlockTiming::width];
			if (!window)
				window = uint16_t(intern_window(imem, pc / BlockTiming::width));
			const uint64_t key = key_of(pc, branch, prefix);
			if (ChargeEntry *entry = find(key))
				return entry;

			timing.state = states[current];
			scratch.build(imem, timing, pc, branch);
			const unsigned count = prefix ? prefix : scratch.count;
			const uint32_t before = resets;
			const unsigned after = intern_state(scratch.after[count - 1]);
			if (resets != before)
			{
				// The state ids ran out and were given out afresh.
				// build left the entry state in `timing.state`.
				current = 0;
				continue;
			}

			++(prefix ? stats.prefixes_built : stats.blocks_built);
			ChargeEntry *entry = insert(key);
			entry->after = uint16_t(after);
			entry->clocks = uint16_t(scratch.clocks[count - 1]);
			entry->count = uint8_t(count);
			entry->private_count = uint8_t(scratch.private_count);
			entry->clockless_count = uint8_t(scratch.clockless_count);
			if (!prefix)
				for (unsigned i = 0; i < count; i++)
					prefixes[entry - entries.get()].clocks[i] = uint16_t(scratch.clocks[i]);
			return entry;
		}
	}

	// One run of a charge that covers several.
	struct Run
	{
		uint16_t pc;
		uint8_t branch;
		uint8_t count; // as resolve's prefix
	};

	// The charge for `count` runs in a row from the state as it stands,
	// which stays the state. Never fails: when the ids run out on the way,
	// the two states a cell names get new ones.
	ChargeCell resolve_runs(const uint32_t *imem, const Run *runs, unsigned count)
	{
		const rsp_pipeline_state from = state();
		name_state();
		uint32_t before = resets;
		unsigned start = current;
		uint32_t clocks = 0;
		for (unsigned i = 0; i < count; i++)
		{
			const ChargeEntry *entry = resolve(imem, runs[i].pc, runs[i].branch, runs[i].count);
			clocks += entry->clocks;
			take(entry);
		}
		unsigned after = current;
		while (resets != before)
		{
			const rsp_pipeline_state to = states[after];
			before = resets;
			start = intern_state(from);
			after = intern_state(to);
		}
		current = uint16_t(start);
		return { uint16_t(start), uint16_t(after), clocks };
	}

	// A whole block's cumulative clocks, word by word.
	const uint16_t *prefix_clocks(const ChargeEntry *entry) const
	{
		return prefixes[entry - entries.get()].clocks;
	}

	// The state's id, as the regions keep it; 0: it has none yet.
	uint16_t id() const
	{
		return current;
	}

	void set_id(uint32_t id)
	{
		current = uint16_t(id);
	}

	// Gives the state its id if it has none.
	void name_state()
	{
		if (!current)
			current = uint16_t(intern_state(timing.state));
	}

	void take(const ChargeEntry *entry)
	{
		current = entry->after;
	}

	// IMEM words changed in these code blocks. A group's window also holds
	// the first word of the next group, so the group before a changed
	// block is stale too, across the wrap as well.
	void imem_changed(uint32_t dirty_blocks)
	{
		const unsigned per_block = CODE_BLOCK_WORDS / BlockTiming::width;
		for (unsigned block = 0; block < CODE_BLOCKS; block++)
		{
			if (!(dirty_blocks & (1u << block)))
				continue;
			for (unsigned i = 0; i < per_block; i++)
				window_id[block * per_block + i] = 0;
			window_id[(block * per_block + groups - 1) % groups] = 0;
		}
	}

	// Compiled code was flushed: every entry's code pointer is dead.
	void code_flushed()
	{
		++stats.code_resets;
		drop_entries();
	}

	// Changes whenever the entries are dropped. A pointer to an entry is
	// dead once it has.
	uint32_t generation() const
	{
		return resets;
	}

	static void read_window(const uint32_t *imem, unsigned group, uint32_t words[BlockTiming::width + 1])
	{
		memcpy(words, imem + group * BlockTiming::width, BlockTiming::width * sizeof(uint32_t));
		words[BlockTiming::width] = imem[((group + 1) % groups) * BlockTiming::width];
	}

	// For the tests: the state as it stands, to put back after a look at
	// the model from another state. Good until the state ids are reset,
	// which only resolve does.
	struct Mark
	{
		rsp_pipeline_state state;
		uint16_t current;
	};

	Mark mark() const
	{
		return { timing.state, current };
	}

	void restore(const Mark &mark)
	{
		timing.state = mark.state;
		current = mark.current;
	}

	// For the tests: whether the group's id still names what IMEM holds.
	bool window_current(const uint32_t *imem, unsigned group) const
	{
		Window now;
		read_window(imem, group, now.words);
		return !window_id[group] || !memcmp(&windows[window_id[group]], &now, sizeof(now));
	}

private:
	struct Window
	{
		uint32_t words[BlockTiming::width + 1];
	};

	struct PrefixClocks
	{
		uint16_t clocks[BlockTiming::width];
	};

	// An issue waits less than RSP_TIMING_VECTOR_LATENCY clocks.
	static_assert(BlockTiming::width * RSP_TIMING_VECTOR_LATENCY <= 0xffff, "A block's clocks fit an entry.");
	static_assert(IMEM_WORDS <= 1 << 10 && BlockTiming::width < 1 << 5, "The key packs pc and prefix.");

	// Every part of the key has to move the bucket. A bit of a product
	// depends only on the bits of the key at or below it, and pc, the
	// branch key and the prefix sit in the key's high half: taken from the
	// middle of the product, the bucket saw one bit of the prefix, and a
	// block and its cuts of the same parity shared two entries. So the high
	// half is folded into the low one first, and the bucket comes from
	// product bits that all 32 folded bits reach.
	ChargeEntry *bucket(uint64_t key) const
	{
		return &entries[2 * (uint32_t(((key ^ (key >> 32)) * 0x9e3779b97f4a7c15ull) >> 40) & bucket_mask)];
	}

	// The newest entry of a bucket is its first; a third pushes out the
	// oldest.
	ChargeEntry *insert(uint64_t key)
	{
		ChargeEntry *way = bucket(key);
		if (way[0].key)
		{
			if (way[1].key)
				++stats.evictions;
			way[1] = way[0];
			prefixes[way + 1 - entries.get()] = prefixes[way - entries.get()];
		}
		way[0] = {};
		way[0].key = key;
		return way;
	}

	void drop_entries()
	{
		memset(static_cast<void *>(entries.get()), 0, 2 * (size_t(bucket_mask) + 1) * sizeof(ChargeEntry));
		++resets;
	}

	unsigned intern_state(const rsp_pipeline_state &state)
	{
		++stats.states_interned;
		unsigned id = states.intern(state);
		if (!id)
		{
			// Every state id is dropped with the entries that hold one.
			++stats.state_resets;
			states.clear();
			drop_entries();
			id = states.intern(state);
		}
		return id;
	}

	unsigned intern_window(const uint32_t *imem, unsigned group)
	{
		Window window;
		read_window(imem, group, window.words);
		++stats.windows_interned;
		unsigned id = windows.intern(window);
		if (!id)
		{
			++stats.window_resets;
			windows.clear();
			memset(window_id, 0, sizeof(window_id));
			drop_entries();
			id = windows.intern(window);
		}
		return id;
	}

	IdTable<rsp_pipeline_state> states;
	IdTable<Window> windows;
	std::unique_ptr<ChargeEntry[]> entries;
	std::unique_ptr<PrefixClocks[]> prefixes;
	BlockTiming scratch;
	uint32_t bucket_mask = 0;
	uint32_t resets = 0;
	uint16_t current = 0;
	// 0: the group's words have changed since they last had an id.
	uint16_t window_id[groups] = {};
};
} // namespace JIT
} // namespace RSP

#endif
