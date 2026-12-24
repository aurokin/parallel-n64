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
// Under Async an image can also be loaded before any draw asks for it
// (load_ahead()). Such a job runs only when no draw waits for a worker, takes
// only room that is free, and becomes an ordinary one once a draw wants it.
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

// What load_ahead() may have under way, and what pump() uploads of it in a
// frame that uploads nothing a draw asked for: about a millisecond's work.
constexpr uint64_t HiresAheadPendingBytesCap = 32ull * 1024 * 1024;
constexpr uint32_t HiresAheadPendingCap = 16;
constexpr uint64_t HiresAheadUploadBytesPerFrame = 4ull * 1024 * 1024;
constexpr uint32_t HiresAheadUploadsPerFrame = 4;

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
// (ADR-0029, settled-panel gate): no slot that a draw waits for was reserved at
// its end, before the boundary's uploads. Only pump() and drain() release a reservation, and both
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
		failed_larger.clear();
	}

	HiresLoadPolicy load_policy() const { return policy; }
	const HiresResidencyPolicy &residency_policy() const { return residency; }
	uint64_t pending_bytes() const { return pending; }
	// Whether no draw waits for an image.
	bool idle() const { return pending == ahead_pending; }
	// Slots reserved for images that a draw waits for.
	uint32_t awaited() const { return residency.reserved_count - ahead_count; }

	bool resident(uint32_t slot) const
	{
		return slot < slots.size() && slots[slot].state == State::Resident;
	}

	void touch(uint32_t slot, uint64_t frame) { residency.touch(slot, frame); }

	// The slot a known key holds, resident or reserved, marked used. While
	// enlarge() loads a larger copy, that is still the resident smaller one.
	uint32_t find(const Key &key, uint64_t frame)
	{
		status.matched = true;
		auto itr = slot_by_key.find(key);
		if (itr == slot_by_key.end())
			return HiresInvalidSlot;
		want(itr->second, frame);
		const uint32_t smaller = slots[itr->second].smaller_copy;
		const uint32_t slot = smaller != HiresInvalidSlot ? smaller : itr->second;
		residency.touch(slot, frame);
		return slot;
	}

	// Which size to request an unknown key at. `bytes` lists the sizes it can be
	// loaded at, largest first; the result indexes it. The images of a scene
	// that has just ended hold their room for HiresRetirementFrames, so memory
	// counts as full only for a key that was refused for that long: what still
	// fills the budget then is on the screen.
	unsigned choose_size(const Key &key, const uint64_t *bytes, unsigned count, uint64_t frame)
	{
		unsigned size = 0;
		// Waiting makes no room for an image larger than the whole budget.
		while (size + 1 < count && residency.budget_bytes && bytes[size] > residency.budget_bytes)
			size++;
		status.outgrown = status.outgrown || size != 0;
		if (residency.fits(bytes[size], frame))
			return size;
		const auto refusal = refused_saturated.find(key);
		if (refusal == refused_saturated.end() || !refusal->second.lasted(frame))
			return size;
		status.outgrown = true;
		for (unsigned next = size + 1; next < count; next++)
			if (residency.fits(bytes[next], frame))
				return next;
		return size;
	}

	// The largest size there is room for now that beats `held`, the size a known
	// key was loaded at; else `held`. Only while nothing else loads, and only
	// when a share of the budget stays free, so that a better copy does not shut
	// out an image that is not there yet.
	unsigned choose_larger_size(const Key &key, const uint64_t *bytes, unsigned held, uint64_t frame) const
	{
		const uint64_t kept_free = residency.budget_bytes / HiresEnlargeFreeShare;
		if (idle() && !failed_larger.count(key))
			for (unsigned size = 0; size < held; size++)
				if (residency.fits(bytes[size] + kept_free, frame, HiresEnlargeUnusedFrames))
					return size;
		return held;
	}

	// Loads a resident key again, at a larger size. find() keeps returning the
	// smaller copy until the larger one is resident, so no draw goes without; the
	// smaller one then ages out of the budget like any image nothing draws.
	Request enlarge(const Key &key, uint64_t bytes, uint64_t frame, Decode decode)
	{
		// find() marks the smaller copy used: it is not evicted to make this room.
		const uint32_t smaller = find(key, frame);
		assert(resident(smaller) && slot_by_key.find(key)->second == smaller);
		return admit(key, bytes, frame, std::move(decode), smaller);
	}

	// `bytes` is the image's full mip-chain size; zero refuses the key for good.
	Request request(const Key &key, uint64_t bytes, uint64_t frame, Decode decode)
	{
		assert(decode);
		const uint32_t known = find(key, frame);
		if (known != HiresInvalidSlot)
			return { known, HiresAdmission::Admitted, resident(known), false };
		return admit(key, bytes, frame, std::move(decode), HiresInvalidSlot);
	}

	// Whether load_ahead() would take an image of this size now.
	bool has_room_ahead(uint64_t bytes) const
	{
		return policy == HiresLoadPolicy::Async && ahead_count < HiresAheadPendingCap &&
		       (!ahead_pending || ahead_pending + bytes <= HiresAheadPendingBytesCap);
	}

	// Loads an image that no draw has asked for, if it needs no other's room.
	// Returns the slot it gets, if any.
	uint32_t load_ahead(const Key &key, uint64_t bytes, uint64_t frame, Decode decode)
	{
		if (slot_by_key.count(key) || failed.count(key) || !residency.has_free(bytes))
			return HiresInvalidSlot;
		const auto admission = residency.reserve(bytes, frame, [](uint32_t) { assert(false); });
		start_job(admission.slot, key, bytes, frame, std::move(decode), HiresInvalidSlot, true);
		return admission.slot;
	}

	// Frame boundary, with no draw buffered: uploads finished images, oldest
	// first, until the next one would pass the byte budget.
	void pump(uint64_t frame, uint64_t upload_budget)
	{
		collect(false);
		if (upload_ready(ready, frame, upload_budget, std::numeric_limits<uint32_t>::max()) == 0)
			upload_ready(ready_ahead, frame, HiresAheadUploadBytesPerFrame, HiresAheadUploadsPerFrame);
	}

	// Waits for the worker to let go of its jobs, then drops every reservation.
	// Resident slots stay. Call before the jobs' inputs change or go away.
	void drain()
	{
		abandon_jobs();
		ready.clear();
		ready_ahead.clear();
		for (uint32_t slot = 0; slot < slots.size(); slot++)
			if (slots[slot].state == State::Queued || slots[slot].state == State::Decoded)
				drop(slot, false);
	}

private:
	Request admit(const Key &key, uint64_t bytes, uint64_t frame, Decode decode, uint32_t smaller_copy)
	{
		if (failed.count(key))
			return { HiresInvalidSlot, HiresAdmission::LoadFailed, false, false };
		if (policy == HiresLoadPolicy::Async && pending && bytes > HiresPendingBytesCap - std::min(pending, HiresPendingBytesCap))
		{
			status.refused_deferred++;
			return { HiresInvalidSlot, HiresAdmission::Deferred, false, false };
		}

		const auto admission = residency.reserve(bytes, frame, [this](uint32_t slot) {
			forget(slot);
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
		{
			const auto refusal = refused_saturated.emplace(key, Refusal{ frame, frame });
			status.refused_saturated += refusal.second;
			refusal.first->second.repeat(frame);
			return { HiresInvalidSlot, admission.reason, false, false };
		}
		default:
			status.refused_no_slot += refused_no_slot.insert(key).second;
			return { HiresInvalidSlot, admission.reason, false, false };
		}

		const uint32_t slot = admission.slot;
		start_job(slot, key, bytes, frame, std::move(decode), smaller_copy, false);
		if (policy == HiresLoadPolicy::Sync)
		{
			while (slots[slot].state == State::Queued)
				collect(true);
			upload_ready(ready, frame, std::numeric_limits<uint64_t>::max(), std::numeric_limits<uint32_t>::max());
			if (!resident(slot))
				return { HiresInvalidSlot, HiresAdmission::LoadFailed, false, false };
		}
		return { slot, HiresAdmission::Admitted, resident(slot), true };
	}

	void start_job(uint32_t slot, const Key &key, uint64_t bytes, uint64_t frame, Decode decode, uint32_t smaller_copy, bool ahead)
	{
		slots[slot].key = key;
		slots[slot].state = State::Queued;
		slots[slot].ahead = ahead;
		slots[slot].requested_frame = slots[slot].wanted_frame = frame;
		slots[slot].requested_at = std::chrono::steady_clock::now();
		slots[slot].smaller_copy = smaller_copy;
		slot_by_key[key] = slot;
		pending += bytes;
		if (ahead)
		{
			ahead_pending += bytes;
			ahead_count++;
		}
		push_job(slot, std::move(decode));
	}

	// The image is there, gone, or wanted by a draw now.
	void end_ahead(uint32_t slot)
	{
		if (!slots[slot].ahead)
			return;
		slots[slot].ahead = false;
		ahead_pending -= residency.bytes(slot);
		ahead_count--;
	}

	enum class State : uint8_t { Free, Queued, Decoded, Resident };

	struct Slot
	{
		Key key = {};
		State state = State::Free;
		// Loaded by load_ahead(), and no draw has asked for it yet.
		bool ahead = false;
		uint64_t requested_frame = 0;
		// Last frame a draw asked for the key while its job was queued.
		uint64_t wanted_frame = 0;
		std::chrono::steady_clock::time_point requested_at;
		// The resident slot that serves the key until this one is resident.
		uint32_t smaller_copy = HiresInvalidSlot;
		Image image = {};
	};

	// The run of frames in which draws of a key were refused for lack of room.
	// An image drawn only now and then, as in a slow animation, has one too.
	struct Refusal
	{
		uint64_t since, last;

		void repeat(uint64_t frame)
		{
			if (frame - last > HiresRefusalGapFrames)
				since = frame;
			last = frame;
		}

		bool lasted(uint64_t frame) const
		{
			return frame - last <= HiresRefusalGapFrames && frame - since >= HiresRetirementFrames;
		}
	};

	struct Job
	{
		Decode decode;
		Image image = {};
		uint32_t slot = 0;
		uint64_t wanted_frame = 0;
		double decode_ms = 0;
		bool decoded = false;
		bool ahead = false;
	};
	using JobQueue = std::vector<Job>;

	// What the latest frame drew is decoded first: a job no draw has asked for
	// since is off the screen, and waits behind the others. Among jobs wanted by
	// the same frame the oldest goes first. A job that no draw asked for at all
	// comes last and leaves one worker free, if there is more than one, so that
	// the next draw's image need not wait for it.
	typename JobQueue::iterator next_job()
	{
		const auto next = std::max_element(queued.begin(), queued.end(), [](const Job &a, const Job &b) {
			return a.ahead != b.ahead ? a.ahead : a.wanted_frame < b.wanted_frame;
		});
		return next != queued.end() && next->ahead && running_ahead >= std::max(worker_count, 2u) - 1 ? queued.end() : next;
	}

	// Runs on each worker.
	void work()
	{
		// Avoid benign errors in logging; the index itself is not used.
		Util::register_thread_index(0);
		std::unique_lock<std::mutex> holder{lock};
		for (;;)
		{
			auto next = queued.end();
			job_queued.wait(holder, [&]() { return stopping || (next = next_job()) != queued.end(); });
			if (stopping)
				return;
			Job job = std::move(*next);
			queued.erase(next);
			running_ahead += job.ahead;
			holder.unlock();
			const auto start = std::chrono::steady_clock::now();
			job.decoded = job.decode(job.image);
			job.decode = nullptr;
			job.decode_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			holder.lock();
			running_ahead -= job.ahead;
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
		job.ahead = slots[slot].ahead;
		outstanding++;
		{
			std::lock_guard<std::mutex> holder{lock};
			queued.push_back(std::move(job));
		}
		job_queued.notify_one();
	}

	// A draw asked for a key whose job may still be queued.
	void want(uint32_t slot, uint64_t frame)
	{
		const bool was_ahead = slots[slot].ahead;
		if (was_ahead)
		{
			end_ahead(slot);
			slots[slot].requested_frame = frame;
			slots[slot].requested_at = std::chrono::steady_clock::now();
			if (slots[slot].state == State::Decoded)
			{
				ready_ahead.erase(std::find(ready_ahead.begin(), ready_ahead.end(), slot));
				ready.push_back(slot);
			}
		}
		if (slots[slot].state != State::Queued || (!was_ahead && slots[slot].wanted_frame == frame))
			return;
		slots[slot].wanted_frame = frame;
		{
			std::lock_guard<std::mutex> holder{lock};
			for (auto &job : queued)
				if (job.slot == slot)
				{
					job.wanted_frame = frame;
					job.ahead = false;
				}
		}
		if (was_ahead)
			job_queued.notify_one();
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
			(slots[job.slot].ahead ? ready_ahead : ready).push_back(job.slot);
		}
	}

	// Returns how many images it took.
	uint32_t upload_ready(std::deque<uint32_t> &from, uint64_t frame, uint64_t upload_budget, uint32_t most)
	{
		uint64_t uploaded = 0;
		uint32_t taken = 0;
		while (!from.empty() && taken < most)
		{
			const uint32_t slot = from.front();
			const uint64_t bytes = residency.bytes(slot);
			if (uploaded && bytes > upload_budget - std::min(uploaded, upload_budget))
				break;
			from.pop_front();
			uploaded += bytes;
			taken++;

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
			slots[slot].smaller_copy = HiresInvalidSlot;
			status.uploads++;
			status.upload_bytes += bytes;
			status.high_water_bytes = std::max(status.high_water_bytes, residency.resident_bytes);
			if (slots[slot].ahead)
			{
				// Nobody waited for it, and no tile can be bound to it.
				end_ahead(slot);
				status.loaded_ahead++;
				continue;
			}
			status.pending_frames_max = std::max(status.pending_frames_max, frame - slots[slot].requested_frame);
			const double waited = std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - slots[slot].requested_at).count();
			status.wait_ms_total += waited;
			status.wait_ms_max = std::max(status.wait_ms_max, waited);
			host.resident(slot);
		}
		return taken;
	}

	// Releases a reservation. A failed key is not retried until reset().
	void drop(uint32_t slot, bool failure)
	{
		end_ahead(slot);
		pending -= residency.bytes(slot);
		const Key key = slots[slot].key;
		const uint32_t smaller = slots[slot].smaller_copy;
		// A larger copy that fails says nothing about loading the key again at the
		// size it had.
		if (failure)
			(smaller != HiresInvalidSlot ? failed_larger : failed).insert(key);
		forget(slot);
		if (smaller != HiresInvalidSlot)
			slot_by_key[key] = smaller;
		residency.release(slot);
		host.dropped(slot);
	}

	// The key may meanwhile belong to a larger copy, which stays.
	void forget(uint32_t slot)
	{
		const auto itr = slot_by_key.find(slots[slot].key);
		if (itr != slot_by_key.end())
		{
			if (itr->second == slot)
				slot_by_key.erase(itr);
			else if (slots[itr->second].smaller_copy == slot)
				slots[itr->second].smaller_copy = HiresInvalidSlot;
		}
		slots[slot] = {};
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
	std::unordered_set<Key, KeyHash> failed, failed_larger;
	// Keys already counted in the status as refused for lack of room.
	std::unordered_map<Key, Refusal, KeyHash> refused_saturated;
	std::unordered_set<Key, KeyHash> refused_no_slot;
	// Decoded slots in the order the worker finished them.
	std::deque<uint32_t> ready, ready_ahead;
	// Reserved mip-chain bytes that are not resident yet, and the part and
	// number of them that no draw has asked for.
	uint64_t pending = 0, ahead_pending = 0;
	uint32_t ahead_count = 0;
	// Jobs pushed whose result has not been collected. Drawing thread only.
	size_t outstanding = 0;
	const unsigned worker_count;
	std::vector<std::thread> workers;
	// Guards the members below it.
	std::mutex lock;
	std::condition_variable job_queued, job_finished;
	JobQueue queued, finished;
	unsigned running_ahead = 0;
	bool stopping = false;
};
}
}
