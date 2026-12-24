// SPDX-License-Identifier: MIT

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vector>

// The RDRAM ranges the renderer has written on the GPU, for the VI's scanout
// reuse (VideoInterface::scanout). A range is in native RDRAM bytes and stands
// for every copy of those bytes the GPU keeps: native RDRAM, hidden RDRAM and
// the upscaled and reference copies.
//
// Each write carries a sequence number, so the VI can ask whether a range was
// written since its previous scanout, and a timeline tag: the timeline value
// (CommandProcessor::signal_timeline) whose completion means the write has
// landed in host-visible RDRAM. A write recorded after the signal of value T
// was processed lands with signal T + 1, which is the next one the command
// thread processes.
//
// Not thread-safe; the renderer serializes access.
namespace RDP
{
class RdramWriteLog
{
public:
	explicit RdramWriteLog(uint32_t rdram_size_ = 0) : rdram_size(rdram_size_) {}

	void set_rdram_size(uint32_t size) { rdram_size = size; }

	// A GPU write of `bytes` bytes at `addr`, widened to whole 32-bit words
	// (RDRAM is held word-swapped on the host). Addresses wrap at the RDRAM
	// size on the GPU, so a range that crosses the end is recorded as all of
	// RDRAM.
	void record(uint32_t addr, uint32_t bytes) { record(addr, bytes, true); }

	// The same for a write that may leave native RDRAM as it was.
	void record_copies(uint32_t addr, uint32_t bytes) { record(addr, bytes, false); }

	// A write to all of the copies, but not to native RDRAM: a power-on fill, a
	// hidden RDRAM load, an upscaled copy allocated, cleared or reseeded.
	void record_all() { push(0, UINT32_MAX, false); }

	// The command thread processed the timeline signal `value`.
	void signal(uint64_t value) { signalled = value; }

	// The last signal processed. A write with a larger tag has none to wait for yet.
	uint64_t last_signal() const { return signalled; }

	// The sequence number the next write gets; writes "since s" are those
	// recorded after sequence() returned s.
	uint64_t sequence() const { return next_sequence; }

	struct Overlap
	{
		// A write overlapping the range was recorded at or after `since`.
		bool written_since = false;
		// The largest tag of the overlapping writes still in the log, 0 if none.
		uint64_t latest_tag = 0;
		// The same for the writes that change native RDRAM.
		uint64_t latest_native_tag = 0;
		// sequence() at the time of the query: a later query "since" this
		// value sees every write this one did not.
		uint64_t sequence = 0;
	};

	Overlap query(uint32_t begin, uint32_t end, uint64_t since) const
	{
		Overlap overlap;
		overlap.sequence = next_sequence;
		for (auto &write : writes)
		{
			if (write.end <= begin || write.begin >= end)
				continue;
			if (write.sequence >= since)
				overlap.written_since = true;
			if (write.tag > overlap.latest_tag)
				overlap.latest_tag = write.tag;
			if (write.native && write.tag > overlap.latest_native_tag)
				overlap.latest_native_tag = write.tag;
		}
		return overlap;
	}

	// Drops the writes whose tag `reached` reports complete. Tags never
	// decrease along the log, so this stops at the first incomplete one.
	template <typename Reached>
	void retire(Reached &&reached)
	{
		size_t complete = 0;
		uint64_t known_reached = 0;
		while (complete < writes.size())
		{
			const uint64_t tag = writes[complete].tag;
			if (tag != known_reached)
			{
				if (!reached(tag))
					break;
				known_reached = tag;
			}
			complete++;
		}
		writes.erase(writes.begin(), writes.begin() + ptrdiff_t(complete));
	}

	size_t size() const { return writes.size(); }

private:
	struct Write
	{
		uint32_t begin, end;
		uint64_t sequence;
		uint64_t tag;
		bool native;
	};
	std::vector<Write> writes;
	uint32_t rdram_size;
	uint64_t next_sequence = 1;
	uint64_t signalled = 0;

	// More writes than this between two scanouts (or in flight) collapse into
	// one write of all RDRAM; a scanout then just does not reuse.
	static constexpr size_t max_writes = 4096;

	void record(uint32_t addr, uint32_t bytes, bool native)
	{
		if (bytes == 0)
			return;
		if (addr >= rdram_size || bytes > rdram_size - addr)
			push(0, UINT32_MAX, native);
		else
			push(addr & ~3u, uint32_t((uint64_t(addr) + bytes + 3) & ~uint64_t(3)), native);
	}

	void push(uint32_t begin, uint32_t end, bool native)
	{
		const uint64_t tag = signalled + 1;
		if (writes.size() >= max_writes)
		{
			writes.clear();
			begin = 0;
			end = UINT32_MAX;
			native = true;
		}
		writes.push_back({ begin, end, next_sequence++, tag, native });
	}
};
}
