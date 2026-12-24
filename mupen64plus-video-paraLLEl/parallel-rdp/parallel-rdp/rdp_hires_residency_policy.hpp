// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <limits>
#include <vector>

namespace RDP
{
namespace detail
{
constexpr uint32_t HiresInvalidSlot = 0xffffffffu;
constexpr uint64_t HiresRetirementFrames = 8;
// How long an image must be unused before a better copy of another may take its
// room: long enough to look away and back without losing what was there.
constexpr uint64_t HiresEnlargeUnusedFrames = 240;
// The part of the budget a better copy must leave free for images yet to come.
constexpr uint64_t HiresEnlargeFreeShare = 8;

// How much of a pack may be loaded before the game asks for it. A pack that does
// not fit as a whole is not started: which part of it the next scene needs is
// unknown. An eighth stays free for textures that a draw needs in a second form.
// Memory that the system and the game share is left alone more.
inline uint64_t hires_ahead_limit(uint64_t budget, bool own_memory)
{
	return own_memory ? budget - budget / 8 : budget / 2;
}
// Refusals of a key further apart than this may belong to different scenes.
constexpr uint64_t HiresRefusalGapFrames = 30;

// Call only after GPU readers have retired; keep the descriptor valid before
// releasing its image, including when a subsequent upload fails.
template <typename Resources>
inline void clear_hires_resident_image(uint32_t slot, Resources &resources)
{
	auto &resident = resources.images[slot];
	if (resident.image)
	{
		assert(resources.bindless_pool && resources.fallback_image);
		resources.bindless_pool->set_texture(slot, resources.fallback_image->get_view());
	}
	resident = {};
}

// Keep lookup identity/selector provenance while removing GPU availability.
template <typename TileState, typename TileBinding>
inline void clear_hires_evicted_binding(uint32_t slot, TileState &state, TileBinding &binding)
{
	if (state.vk_image_index == slot || binding.repl_desc_index == slot)
	{
		state.hit = false;
		state.vk_image_index = HiresInvalidSlot;
		binding = {};
	}
}

inline uint32_t hires_slot_capacity(uint64_t entry_count, uint32_t device_limit)
{
	return uint32_t(std::min(std::min(entry_count, uint64_t(65535)) + 1, uint64_t(device_limit)));
}

enum class HiresDeviceClass { Discrete, Shared, Mobile };

inline uint64_t hires_default_budget(HiresDeviceClass device_class, uint64_t heap_size,
                                    bool has_memory_budget, uint64_t heap_budget)
{
	constexpr uint64_t MiB = 1024 * 1024;
	const uint64_t available = has_memory_budget ? heap_budget : heap_size;
	if (device_class == HiresDeviceClass::Discrete)
		return std::max(512 * MiB, std::min(available / 2, 4096 * MiB));
	return std::max(256 * MiB, std::min(available / 4,
	                                  (device_class == HiresDeviceClass::Mobile ? 1024 : 2048) * MiB));
}

// Deferred: the loader already holds its cap of reserved bytes that are not
// uploaded yet. Nothing is reserved; the next draw that resolves the key asks
// again.
enum class HiresAdmission { Admitted, TooLarge, Saturated, NoSlot, LoadFailed, Deferred };

struct HiresAdmissionResult
{
	HiresAdmissionResult(uint32_t slot_, HiresAdmission reason_) : slot(slot_), reason(reason_) {}
	uint32_t slot;
	HiresAdmission reason;
};

// Slot zero is the fallback. Every other slot is free, reserved or resident.
// A reserved slot owns its bytes while its image is decoded and uploaded: it is
// outside the LRU, so it cannot be evicted, and commit() makes it resident.
// Preflight the whole eviction set so a refusal never disturbs resident images.
class HiresResidencyPolicy
{
public:
	void reset(uint32_t capacity, uint64_t budget)
	{
		slots.assign(capacity, {});
		budget_bytes = budget;
		resident_bytes = 0;
		resident_count = 0;
		reserved_count = 0;
		head = tail = 0;
		free_head = capacity > 1 ? 1 : 0;
		for (uint32_t i = 1; i < capacity; i++)
			slots[i].next_free = i + 1 < capacity ? i + 1 : 0;
	}

	// Whether reserve() would admit this many bytes now, by evicting only images
	// unused for `unused_frames`. Changes nothing.
	bool fits(uint64_t bytes, uint64_t frame, uint64_t unused_frames = HiresRetirementFrames) const
	{
		if (bytes == 0 || (budget_bytes && bytes > budget_bytes))
			return false;
		const uint64_t limit = budget_bytes ? budget_bytes : std::numeric_limits<uint64_t>::max();
		uint64_t remaining = resident_bytes;
		bool slot_free = free_head != 0;
		for (uint32_t candidate = head; remaining > limit - bytes || !slot_free; candidate = slots[candidate].next)
		{
			if (!candidate || frame - slots[candidate].last_used_frame < unused_frames)
				return false;
			remaining -= slots[candidate].bytes;
			slot_free = true;
		}
		return true;
	}

	// Whether reserve() would admit this many bytes now without evicting anything.
	bool has_free(uint64_t bytes) const
	{
		return bytes && free_head && (!budget_bytes || (bytes <= budget_bytes && resident_bytes <= budget_bytes - bytes));
	}

	// Admission runs before decode, on the full mip-chain size.
	template <typename Evict>
	HiresAdmissionResult reserve(uint64_t bytes, uint64_t frame, Evict evict)
	{
		if (bytes == 0 || (budget_bytes && bytes > budget_bytes))
			return { HiresInvalidSlot, HiresAdmission::TooLarge };
		uint64_t remaining = resident_bytes;
		uint32_t candidate = head;
		uint32_t evict_count = 0;
		const uint64_t limit = budget_bytes ? budget_bytes : std::numeric_limits<uint64_t>::max();
		while (remaining > limit - bytes || (!free_head && evict_count == 0))
		{
			if (!candidate || frame - slots[candidate].last_used_frame < HiresRetirementFrames)
				return { HiresInvalidSlot, remaining > limit - bytes ? HiresAdmission::Saturated : HiresAdmission::NoSlot };
			remaining -= slots[candidate].bytes;
			candidate = slots[candidate].next;
			evict_count++;
		}
		while (evict_count)
		{
			evict_count--;
			const uint32_t slot = head;
			evict(slot);
			release(slot);
		}
		const uint32_t slot = free_head;
		if (!slot)
			return { HiresInvalidSlot, HiresAdmission::NoSlot };
		free_head = slots[slot].next_free;
		slots[slot].bytes = bytes;
		slots[slot].reserved = true;
		resident_bytes += bytes;
		reserved_count++;
		return { slot, HiresAdmission::Admitted };
	}

	// The image is uploaded: the slot joins the LRU as used in `frame`.
	void commit(uint32_t slot, uint64_t frame)
	{
		if (!reserved(slot)) return;
		slots[slot].reserved = false;
		slots[slot].last_used_frame = frame;
		append(slot);
		reserved_count--;
		resident_count++;
	}

	bool reserved(uint32_t slot) const
	{
		return slot != 0 && slot < slots.size() && slots[slot].reserved;
	}

	uint64_t bytes(uint32_t slot) const
	{
		return slot < slots.size() ? slots[slot].bytes : 0;
	}

	void touch(uint32_t slot, uint64_t frame)
	{
		if (slot == 0 || slot >= slots.size() || !slots[slot].bytes || slots[slot].reserved) return;
		if (slots[slot].last_used_frame == frame)
			return;
		slots[slot].last_used_frame = frame;
		unlink(slot);
		append(slot);
	}

	// Frees a resident slot or drops a reservation.
	void release(uint32_t slot)
	{
		if (slot == 0 || slot >= slots.size() || !slots[slot].bytes) return;
		resident_bytes -= slots[slot].bytes;
		if (slots[slot].reserved)
			reserved_count--;
		else
		{
			resident_count--;
			unlink(slot);
		}
		slots[slot] = {};
		slots[slot].next_free = free_head;
		free_head = slot;
	}

	// Bytes of resident images and reservations together; the budget bounds both.
	uint64_t resident_bytes = 0;
	uint64_t budget_bytes = 0;
	uint32_t resident_count = 0;
	uint32_t reserved_count = 0;

private:
	struct Slot
	{
		uint64_t bytes = 0, last_used_frame = 0;
		uint32_t prev = 0, next = 0, next_free = 0;
		bool reserved = false;
	};
	std::vector<Slot> slots;
	uint32_t head = 0, tail = 0, free_head = 0;

	void unlink(uint32_t slot)
	{
		if (slots[slot].prev) slots[slots[slot].prev].next = slots[slot].next;
		else head = slots[slot].next;
		if (slots[slot].next) slots[slots[slot].next].prev = slots[slot].prev;
		else tail = slots[slot].prev;
	}

	void append(uint32_t slot)
	{
		slots[slot].prev = tail;
		slots[slot].next = 0;
		if (tail) slots[tail].next = slot;
		else head = slot;
		tail = slot;
	}
};
}

// Read by frontend glue only after the command ring has drained.
struct HiresResidencyStatus
{
	uint64_t budget = 0, high_water_bytes = 0, uploads = 0, upload_bytes = 0;
	uint64_t evictions = 0, refused_saturated = 0, refused_too_large = 0, refused_no_slot = 0;
	uint64_t decode_failures = 0, upload_failures = 0;
	// Requests turned away at the loader's pending-bytes cap, and the longest a
	// reservation waited for its image, in frames (both zero when loads wait).
	uint64_t refused_deferred = 0, pending_frames_max = 0;
	// Frames that were not settled (HiresSettleTracker): a draw in them may
	// have shown the game's texture where Sync shows a replacement.
	uint64_t unsettled_frames = 0;
	// Time from the first request to the upload, over all uploads.
	double wait_ms_total = 0, wait_ms_max = 0;
	// Images loaded before any draw asked for them. `uploads` counts them too;
	// the waiting times do not.
	uint64_t loaded_ahead = 0;
	// Images loaded without their largest levels because the budget was full,
	// and those among them loaded again larger once there was room.
	uint64_t reduced = 0, enlarged = 0;
	// What one scene draws did not fit the budget. A refusal alone does not say
	// so: after a change of scene the old one's images still hold their room.
	bool outgrown = false;
	// Time the drawing thread spent loading: the whole load when it waits,
	// reservation and upload otherwise. load_ms_worker sums the workers' decodes.
	double load_ms_total = 0, load_ms_frame = 0, load_ms_max_frame = 0, load_ms_worker = 0;

	// Whether a draw ever asked for an image of the pack, with whatever result.
	bool matched = false;
};
}
