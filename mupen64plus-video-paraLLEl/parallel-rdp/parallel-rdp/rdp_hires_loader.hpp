// SPDX-License-Identifier: MIT

#pragma once

// Loads hi-res replacement images off the thread that draws (ADR-0029).
//
// The drawing thread requests a key. A key it has not seen reserves a slot and
// its bytes in the residency policy and queues a decode job for a few worker
// threads. The slot stays reserved, and out of every descriptor, until the
// drawing thread has uploaded the decoded image; only then is it resident.
// The wait policy decides where the drawing thread spends that time:
//
//   Sync   the request waits for its job and uploads inside the call, so the
//          draw that first needs an image samples it.
//   Async  the request returns at once and the draw keeps the game's texture;
//          pump() uploads finished images at the frame boundary, within a byte
//          budget, and the owner then binds the tiles that were waiting.
//
// The policy and the worker's speed decide when a slot becomes resident, never
// which key a request names. Under memory pressure they can also decide
// whether a request is admitted, because a reservation cannot be evicted.
//
// Everything here runs on the drawing thread except a job's decode function.
// This header has no Vulkan dependency so the state machine can be unit tested.

#include "rdp_hires_residency_policy.hpp"
#include "thread_id.hpp"
#ifdef PARALLEL_RDP_SHADER_DIR
#include "global_managers.hpp"
#endif
#include <algorithm>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace RDP
{
namespace detail
{
enum class HiresLoadPolicy { Sync, Async };

// What a player gets (ADR-0029, 2026-12-16 amendment): no frame waits for a
// replacement. Every harness run selects Sync explicitly, so this default never
// reaches a gating capture.
constexpr HiresLoadPolicy HiresDefaultLoadPolicy = HiresLoadPolicy::Async;

// Mip-chain bytes that may be reserved but not yet uploaded under Async. One
// request is always accepted when nothing is pending, whatever its size.
constexpr uint64_t HiresPendingBytesCap = 256ull * 1024 * 1024;

// Mip-chain bytes pump() uploads per frame under Async. The first image of a
// frame is uploaded whatever its size.
constexpr uint64_t HiresUploadBytesPerFrame = 8ull * 1024 * 1024;

// Decode threads. The emulation and command threads and the driver's own keep
// theirs; past four, uploads and not decodes set the pace.
inline unsigned hires_worker_count(unsigned hardware_threads)
{
	return std::max(1u, std::min(4u, hardware_threads / 2));
}

// PARALLEL_RDP_HIRES_LOAD. Unset or unrecognized text keeps the fallback.
inline HiresLoadPolicy parse_hires_load_policy(const char *text, HiresLoadPolicy fallback)
{
	if (text && strcmp(text, "sync") == 0)
		return HiresLoadPolicy::Sync;
	if (text && strcmp(text, "async") == 0)
		return HiresLoadPolicy::Async;
	return fallback;
}

inline const char *hires_load_policy_name(HiresLoadPolicy policy)
{
	return policy == HiresLoadPolicy::Async ? "async" : "sync";
}

// The owner keeps each tile's binding in two halves: `visible`, which the
// rasterizer reads, and `waiting`, which holds a binding whose slot is
// reserved but not resident yet. At most one of the two is set. A slot reaches
// `visible` only once resident, that is with its whole mip chain uploaded and
// its descriptor written, so a draw samples either the game's texture or the
// complete replacement, never a partial one.
template <typename Binding>
inline void split_hires_tile_binding(const Binding &binding, bool resident, Binding &visible, Binding &waiting)
{
	visible = resident ? binding : Binding();
	waiting = resident ? Binding() : binding;
}

// The loader made `slot` resident: a binding waiting for it becomes visible.
template <typename Binding>
inline void promote_hires_waiting_binding(uint32_t slot, Binding &visible, Binding &waiting)
{
	if (waiting.repl_desc_index == slot)
	{
		visible = waiting;
		waiting = Binding();
	}
}

// Tells, at each frame boundary, whether the frame that just ended was settled
// (ADR-0029, settled-panel gate): no slot was reserved at its end, before the
// boundary's uploads. Only pump() and drain() release a reservation, and both
// run between frames, so none at the end means none at any point in the frame:
// every replacement its draws resolved was already resident, no binding was
// waiting, and the frame presents what Sync presents for the same draws. Under
// Sync no request returns with its slot still reserved, so every frame is
// settled.
class HiresSettleTracker
{
public:
	struct Boundary
	{
		bool settled;
		// Unsettled frames just before this settled one; zero otherwise.
		uint64_t unsettled_run;
	};

	Boundary boundary(bool reserved_at_frame_end)
	{
		if (reserved_at_frame_end)
		{
			run++;
			return { false, 0 };
		}
		const uint64_t ended = run;
		run = 0;
		return { true, ended };
	}

private:
	uint64_t run = 0;
};

// Called on the drawing thread while a request, pump() or drain() runs.
struct HiresLoaderHost
{
	// A resident slot retires to make room: release its image and bindings.
	std::function<void(uint32_t slot)> evict;
	// The slot is resident: bind what was waiting for it.
	std::function<void(uint32_t slot)> resident;
	// The slot's reservation is gone before it became resident (decode or
	// upload failure, or a drain): forget what was waiting for it.
	std::function<void(uint32_t slot)> dropped;
};

template <typename Key, typename KeyHash, typename Image>
class HiresLoader
{
public:
	// Runs on a worker thread, beside other decodes. It must own everything it
	// reads: nothing the emulated machine or the drawing thread can change while
	// the job waits.
	using Decode = std::function<bool(Image &)>;
	// Creates the GPU image for a slot and points its descriptor at it.
	using Upload = std::function<bool(uint32_t slot, Image &image)>;

	struct Request
	{
		// HiresInvalidSlot unless the key is resident or reserved.
		uint32_t slot;
		HiresAdmission reason;
		// False while the slot is reserved: nothing may sample it yet.
		bool resident;
		// This call made the reservation.
		bool reserved_now;
	};

	HiresLoader(HiresResidencyStatus &status_, HiresLoaderHost host_, Upload upload_, unsigned worker_count_ = 1)
		: status(status_), host(std::move(host_)), upload(std::move(upload_)), worker_count(worker_count_)
	{
	}

	~HiresLoader()
	{
		abandon_jobs();
		{
			std::lock_guard<std::mutex> holder{lock};
			stopping = true;
		}
		job_queued.notify_all();
		for (auto &worker : workers)
			worker.join();
	}

	// Forgets every key. The owner releases resident images itself.
	void reset(uint32_t capacity, uint64_t budget, HiresLoadPolicy policy_)
	{
		drain();
		policy = policy_;
		residency.reset(capacity, budget);
		slots.assign(capacity, {});
		slot_by_key.clear();
		failed.clear();
		refused_saturated.clear();
		refused_no_slot.clear();
	}

	HiresLoadPolicy load_policy() const { return policy; }
	const HiresResidencyPolicy &residency_policy() const { return residency; }
	uint64_t pending_bytes() const { return pending; }

	bool resident(uint32_t slot) const
	{
		return slot < slots.size() && slots[slot].state == State::Resident;
	}

	void touch(uint32_t slot, uint64_t frame) { residency.touch(slot, frame); }

	// The slot a known key holds, resident or reserved, marked used.
	uint32_t find(const Key &key, uint64_t frame)
	{
		auto itr = slot_by_key.find(key);
		if (itr == slot_by_key.end())
			return HiresInvalidSlot;
		residency.touch(itr->second, frame);
		want(itr->second, frame);
		return itr->second;
	}

	// `bytes` is the image's full mip-chain size; zero refuses the key for good.
	Request request(const Key &key, uint64_t bytes, uint64_t frame, Decode decode)
	{
		assert(decode);
		const uint32_t known = find(key, frame);
		if (known != HiresInvalidSlot)
			return { known, HiresAdmission::Admitted, resident(known), false };
		if (failed.count(key))
			return { HiresInvalidSlot, HiresAdmission::LoadFailed, false, false };
		if (policy == HiresLoadPolicy::Async && pending && bytes > HiresPendingBytesCap - std::min(pending, HiresPendingBytesCap))
		{
			status.refused_deferred++;
			return { HiresInvalidSlot, HiresAdmission::Deferred, false, false };
		}

		const auto admission = residency.reserve(bytes, frame, [this](uint32_t slot) {
			slot_by_key.erase(slots[slot].key);
			slots[slot] = {};
			host.evict(slot);
		});
		switch (admission.reason)
		{
		case HiresAdmission::Admitted:
			break;
		case HiresAdmission::TooLarge:
			status.refused_too_large++;
			failed.insert(key);
			return { HiresInvalidSlot, admission.reason, false, false };
		case HiresAdmission::Saturated:
			status.refused_saturated += refused_saturated.insert(key).second;
			return { HiresInvalidSlot, admission.reason, false, false };
		default:
			status.refused_no_slot += refused_no_slot.insert(key).second;
			return { HiresInvalidSlot, admission.reason, false, false };
		}

		const uint32_t slot = admission.slot;
		slots[slot].key = key;
		slots[slot].state = State::Queued;
		slots[slot].requested_frame = slots[slot].wanted_frame = frame;
		slots[slot].requested_at = std::chrono::steady_clock::now();
		slot_by_key.emplace(key, slot);
		pending += bytes;
		push_job(slot, std::move(decode));

		if (policy == HiresLoadPolicy::Sync)
		{
			while (slots[slot].state == State::Queued)
				collect(true);
			upload_ready(frame, std::numeric_limits<uint64_t>::max());
			if (!resident(slot))
				return { HiresInvalidSlot, HiresAdmission::LoadFailed, false, false };
		}
		return { slot, HiresAdmission::Admitted, resident(slot), true };
	}

	// Frame boundary, with no draw buffered: uploads finished images, oldest
	// first, until the next one would pass the byte budget.
	void pump(uint64_t frame, uint64_t upload_budget)
	{
		collect(false);
		upload_ready(frame, upload_budget);
	}

	// Waits for the worker to let go of its jobs, then drops every reservation.
	// Resident slots stay. Call before the jobs' inputs change or go away.
	void drain()
	{
		abandon_jobs();
		ready.clear();
		for (uint32_t slot = 0; slot < slots.size(); slot++)
			if (slots[slot].state == State::Queued || slots[slot].state == State::Decoded)
				drop(slot, false);
	}

private:
	enum class State : uint8_t { Free, Queued, Decoded, Resident };

	struct Slot
	{
		Key key = {};
		State state = State::Free;
		uint64_t requested_frame = 0;
		// Last frame a draw asked for the key while its job was queued.
		uint64_t wanted_frame = 0;
		std::chrono::steady_clock::time_point requested_at;
		Image image = {};
	};

	struct Job
	{
		Decode decode;
		Image image = {};
		uint32_t slot = 0;
		uint64_t wanted_frame = 0;
		double decode_ms = 0;
		bool decoded = false;
	};

	// Runs on each worker. What the latest frame drew is decoded first: a job no
	// draw has asked for since is off the screen, and waits behind the others.
	// Among jobs wanted by the same frame the oldest goes first.
	void work()
	{
		// Avoid benign errors in logging; the index itself is not used.
		Util::register_thread_index(0);
		std::unique_lock<std::mutex> holder{lock};
		for (;;)
		{
			job_queued.wait(holder, [this]() { return stopping || !queued.empty(); });
			if (stopping)
				return;
			auto next = std::max_element(queued.begin(), queued.end(), [](const Job &a, const Job &b) {
				return a.wanted_frame < b.wanted_frame;
			});
			Job job = std::move(*next);
			queued.erase(next);
			holder.unlock();
			const auto start = std::chrono::steady_clock::now();
			job.decoded = job.decode(job.image);
			job.decode = nullptr;
			job.decode_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			holder.lock();
			finished.push_back(std::move(job));
			job_finished.notify_one();
		}
	}

	void push_job(uint32_t slot, Decode decode)
	{
		while (workers.size() < worker_count)
		{
#ifdef PARALLEL_RDP_SHADER_DIR
			std::shared_ptr<Granite::Global::GlobalManagersHandle> globals(
				new Granite::Global::GlobalManagersHandle(Granite::Global::create_thread_context()));
			workers.emplace_back([this, globals]() {
				Granite::Global::set_thread_context(**globals);
				globals->reset();
				work();
			});
#else
			workers.emplace_back([this]() { work(); });
#endif
		}
		Job job;
		job.decode = std::move(decode);
		job.slot = slot;
		job.wanted_frame = slots[slot].wanted_frame;
		outstanding++;
		{
			std::lock_guard<std::mutex> holder{lock};
			queued.push_back(std::move(job));
		}
		job_queued.notify_one();
	}

	// A draw asked again for a key whose job may still be queued.
	void want(uint32_t slot, uint64_t frame)
	{
		if (slots[slot].state != State::Queued || slots[slot].wanted_frame == frame)
			return;
		slots[slot].wanted_frame = frame;
		std::lock_guard<std::mutex> holder{lock};
		for (auto &job : queued)
			if (job.slot == slot)
				job.wanted_frame = frame;
	}

	// Takes the jobs the workers have finished. `block` waits for at least one.
	void collect(bool block)
	{
		if (!outstanding)
			return;
		std::vector<Job> done;
		{
			std::unique_lock<std::mutex> holder{lock};
			if (block)
				job_finished.wait(holder, [this]() { return !finished.empty(); });
			done.swap(finished);
		}
		outstanding -= done.size();
		for (auto &job : done)
		{
			status.load_ms_worker += job.decode_ms;
			if (!job.decoded)
			{
				status.decode_failures++;
				drop(job.slot, true);
				continue;
			}
			slots[job.slot].image = std::move(job.image);
			slots[job.slot].state = State::Decoded;
			ready.push_back(job.slot);
		}
	}

	void upload_ready(uint64_t frame, uint64_t upload_budget)
	{
		uint64_t uploaded = 0;
		while (!ready.empty())
		{
			const uint32_t slot = ready.front();
			const uint64_t bytes = residency.bytes(slot);
			if (uploaded && bytes > upload_budget - std::min(uploaded, upload_budget))
				break;
			ready.pop_front();
			uploaded += bytes;

			Image image = std::move(slots[slot].image);
			slots[slot].image = {};
			if (!upload(slot, image))
			{
				status.upload_failures++;
				drop(slot, true);
				continue;
			}
			pending -= bytes;
			residency.commit(slot, frame);
			slots[slot].state = State::Resident;
			status.uploads++;
			status.upload_bytes += bytes;
			status.high_water_bytes = std::max(status.high_water_bytes, residency.resident_bytes);
			status.pending_frames_max = std::max(status.pending_frames_max, frame - slots[slot].requested_frame);
			const double waited = std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - slots[slot].requested_at).count();
			status.wait_ms_total += waited;
			status.wait_ms_max = std::max(status.wait_ms_max, waited);
			host.resident(slot);
		}
	}

	// Releases a reservation. A failed key is not retried until reset().
	void drop(uint32_t slot, bool failure)
	{
		pending -= residency.bytes(slot);
		if (failure)
			failed.insert(slots[slot].key);
		slot_by_key.erase(slots[slot].key);
		slots[slot] = {};
		residency.release(slot);
		host.dropped(slot);
	}

	// Forgets the queued jobs and waits for the ones in flight.
	void abandon_jobs()
	{
		if (!outstanding)
			return;
		std::unique_lock<std::mutex> holder{lock};
		outstanding -= queued.size();
		queued.clear();
		job_finished.wait(holder, [this]() { return finished.size() == outstanding; });
		finished.clear();
		outstanding = 0;
	}

	HiresResidencyStatus &status;
	HiresLoaderHost host;
	Upload upload;
	HiresLoadPolicy policy = HiresDefaultLoadPolicy;
	HiresResidencyPolicy residency;
	std::vector<Slot> slots;
	std::unordered_map<Key, uint32_t, KeyHash> slot_by_key;
	// Keys whose load failed for a reason a retry cannot fix.
	std::unordered_set<Key, KeyHash> failed;
	// Keys already counted in the status as refused for lack of room.
	std::unordered_set<Key, KeyHash> refused_saturated, refused_no_slot;
	// Decoded slots in the order the worker finished them.
	std::deque<uint32_t> ready;
	// Reserved mip-chain bytes that are not resident yet.
	uint64_t pending = 0;
	// Jobs pushed whose result has not been collected. Drawing thread only.
	size_t outstanding = 0;
	const unsigned worker_count;
	std::vector<std::thread> workers;
	// Guards the four members below it.
	std::mutex lock;
	std::condition_variable job_queued, job_finished;
	std::vector<Job> queued, finished;
	bool stopping = false;
};
}
}
