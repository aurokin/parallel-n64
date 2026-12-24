#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_hires_loader.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

using namespace RDP;
using namespace RDP::detail;

namespace
{
void check(bool condition, const char *message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << '\n';
		std::exit(1);
	}
}

struct Image
{
	uint32_t key = 0;
};

// Holds decode jobs on the worker until the test lets them through.
class Gate
{
public:
	void pass()
	{
		std::unique_lock<std::mutex> holder{lock};
		entered++;
		cond.notify_all();
		cond.wait(holder, [this]() { return open; });
	}

	void wait_entered(unsigned count)
	{
		std::unique_lock<std::mutex> holder{lock};
		check(cond.wait_for(holder, std::chrono::seconds(20), [&]() { return entered >= count; }),
		      "a decode job reaches the worker");
	}

	void release()
	{
		std::lock_guard<std::mutex> holder{lock};
		open = true;
		cond.notify_all();
	}

private:
	std::mutex lock;
	std::condition_variable cond;
	unsigned entered = 0;
	bool open = false;
};

using Loader = HiresLoader<uint32_t, std::hash<uint32_t>, Image>;

// A loader with the owner's side recorded: what was uploaded, bound, dropped
// and evicted, in order.
struct Rig
{
	HiresResidencyStatus status;
	std::vector<uint32_t> uploaded, bound, dropped, evicted;
	std::set<uint32_t> failing_uploads;
	// Keys in the order the worker decoded them.
	std::mutex decode_lock;
	std::vector<uint32_t> decoded;
	Loader loader;

	Rig(uint32_t capacity, uint64_t budget, HiresLoadPolicy policy, unsigned workers = 1)
		: loader(status,
		         { [this](uint32_t slot) { evicted.push_back(slot); },
		           [this](uint32_t slot) { bound.push_back(slot); },
		           [this](uint32_t slot) { dropped.push_back(slot); } },
		         [this](uint32_t slot, Image &image) {
			         if (failing_uploads.count(image.key))
				         return false;
			         uploaded.push_back(slot);
			         return true;
		         }, workers)
	{
		loader.reset(capacity, budget, policy);
	}

	Loader::Decode decode(uint32_t key, bool ok = true, Gate *gate = nullptr)
	{
		return [this, key, ok, gate](Image &image) {
			if (gate)
				gate->pass();
			std::lock_guard<std::mutex> holder{decode_lock};
			decoded.push_back(key);
			image.key = key;
			return ok;
		};
	}

	Loader::Request request(uint32_t key, uint64_t bytes, uint64_t frame, bool ok = true, Gate *gate = nullptr)
	{
		return loader.request(key, bytes, frame, decode(key, ok, gate));
	}

	// Pumps frame boundaries until the condition holds. The worker's pace
	// decides how many it takes, never whether it holds.
	template <typename Cond>
	void pump_until(uint64_t frame, uint64_t upload_budget, Cond cond, const char *what)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		for (;;)
		{
			loader.pump(frame, upload_budget);
			if (cond())
				return;
			check(std::chrono::steady_clock::now() < deadline, what);
			std::this_thread::sleep_for(std::chrono::microseconds(200));
		}
	}

	size_t decode_count()
	{
		std::lock_guard<std::mutex> holder{decode_lock};
		return decoded.size();
	}
};

constexpr uint64_t Unlimited = UINT64_MAX;

void test_policy_parsing()
{
	check(parse_hires_load_policy("sync", HiresLoadPolicy::Async) == HiresLoadPolicy::Sync, "sync is recognized");
	check(parse_hires_load_policy("async", HiresLoadPolicy::Sync) == HiresLoadPolicy::Async, "async is recognized");
	for (const char *text : { static_cast<const char *>(nullptr), "", "background", "SYNC", "1" })
		check(parse_hires_load_policy(text, HiresLoadPolicy::Async) == HiresLoadPolicy::Async &&
		      parse_hires_load_policy(text, HiresLoadPolicy::Sync) == HiresLoadPolicy::Sync,
		      "unrecognized text keeps the fallback policy");
}

// The regression lanes' policy: the image is resident when the request returns.
// Requests a key the way the renderer does: at the size the loader chooses.
// Returns that size.
unsigned load_sized(Rig &rig, uint32_t key, const std::vector<uint64_t> &sizes, uint64_t frame, Loader::Request *result = nullptr)
{
	const unsigned size = rig.loader.choose_size(key, sizes.data(), unsigned(sizes.size()), frame);
	const auto request = rig.request(key, sizes[size], frame);
	if (result)
		*result = request;
	return size;
}

void test_smaller_size_only_when_a_scene_does_not_fit()
{
	const std::vector<uint64_t> sizes = { 60, 15 };

	// A scene change: the old image holds its room for a few frames, the new one
	// waits for it and loads whole.
	Rig change(8, 100, HiresLoadPolicy::Sync);
	change.request(1, 60, 0);
	Loader::Request request = {};
	for (uint64_t frame = 1; frame < 8; frame++)
	{
		check(load_sized(change, 2, sizes, frame, &request) == 0 && request.slot == HiresInvalidSlot,
		      "no smaller size while the old scene may still hold the room");
	}
	check(load_sized(change, 2, sizes, 8, &request) == 0 && request.resident && !change.status.outgrown,
	      "the whole image loads once the old scene's has retired");

	// The first image stays on the screen: the second has to shrink.
	Rig full(8, 100, HiresLoadPolicy::Sync);
	full.request(1, 60, 0);
	for (uint64_t frame = 1; frame < 9; frame++)
	{
		full.loader.find(1, frame);
		check(load_sized(full, 2, sizes, frame, &request) == 0 && request.slot == HiresInvalidSlot, "the wait");
	}
	full.loader.find(1, 9);
	check(load_sized(full, 2, sizes, 9, &request) == 1 && request.resident && full.status.outgrown,
	      "a smaller size loads when the budget is full of what is drawn");

	// A slow animation draws its picture only now and then.
	Rig animation(8, 100, HiresLoadPolicy::Sync);
	animation.request(1, 60, 0);
	unsigned size = 0;
	for (uint64_t frame = 1; frame < 40; frame++)
	{
		animation.loader.find(1, frame);
		if (frame % 16 == 0)
			size = load_sized(animation, 2, sizes, frame, &request);
	}
	check(size == 1 && request.resident, "a picture drawn every sixteen frames shrinks too");

	// An old refusal says nothing about the scene of now.
	full.request(3, 60, 10);
	for (uint64_t frame = 11; frame < 100; frame++)
		full.loader.find(1, frame);
	check(load_sized(full, 3, sizes, 100, &request) == 0 && request.slot == HiresInvalidSlot,
	      "the wait starts again after a gap");

	Rig huge(8, 50, HiresLoadPolicy::Sync);
	check(load_sized(huge, 1, sizes, 0, &request) == 1 && request.resident && huge.status.outgrown,
	      "an image larger than the budget shrinks without waiting");
}

void test_reduced_image_is_loaded_larger_when_there_is_room()
{
	const uint64_t sizes[] = { 60, 15 };
	Gate gate;
	Rig rig(8, 100, HiresLoadPolicy::Async);
	const auto resident = [&](uint32_t slot) { return [&rig, slot]() { return rig.loader.resident(slot); }; };
	const uint32_t other = rig.request(1, 60, 0).slot;
	rig.pump_until(0, Unlimited, resident(other), "the other image loads");
	const uint32_t small = rig.request(2, 15, 1).slot;
	rig.pump_until(1, Unlimited, resident(small), "the reduced image loads");

	rig.loader.find(2, HiresEnlargeUnusedFrames - 1);
	check(rig.loader.choose_larger_size(2, sizes, 1, HiresEnlargeUnusedFrames - 1) == 1,
	      "an image drawn not long ago keeps its room");
	const uint64_t later = HiresEnlargeUnusedFrames;
	rig.loader.find(2, later);
	check(rig.loader.choose_larger_size(2, sizes, 1, later) == 0, "a long unused one gives it up");
	const auto larger = rig.loader.enlarge(2, sizes[0], later, rig.decode(2, true, &gate));
	check(larger.reserved_now && !larger.resident && larger.slot != small && rig.evicted == std::vector<uint32_t>({ other }),
	      "the larger copy takes a slot of its own");
	gate.wait_entered(1);
	rig.loader.pump(later, Unlimited);
	check(rig.loader.find(2, later + 1) == small && rig.loader.resident(small),
	      "draws keep the smaller copy while the larger one loads");
	check(rig.loader.choose_larger_size(2, sizes, 1, later + 1) == 1, "it is asked for once");
	gate.release();
	rig.pump_until(later + 1, Unlimited, resident(larger.slot), "the larger copy loads");
	check(rig.loader.find(2, later + 2) == larger.slot, "then draws use the larger one");

	// The smaller copy retires without taking the key with it.
	rig.loader.find(2, later + 20);
	check(rig.request(4, 40, later + 20).slot != HiresInvalidSlot && rig.evicted.back() == small &&
	      rig.loader.find(2, later + 20) == larger.slot, "the retired copy leaves the key alone");
}

void test_larger_copy_leaves_room_for_newcomers()
{
	Rig rig(8, 100, HiresLoadPolicy::Sync);
	const uint64_t sizes[] = { 30, 7 };
	rig.request(1, 62, 0);
	rig.request(2, 7, 0);
	rig.loader.find(1, 1000);
	rig.loader.find(2, 1000);
	check(rig.loader.choose_larger_size(2, sizes, 1, 1000) == 1, "no better copy when it would fill the budget");
	check(rig.request(3, 9, 1000).resident, "so an image that appears finds room");
}

void test_failed_larger_copy_leaves_the_smaller_one()
{
	Rig rig(8, 100, HiresLoadPolicy::Sync);
	const uint64_t sizes[] = { 60, 15 };
	const uint32_t small = rig.request(2, 15, 0).slot;
	const auto larger = rig.loader.enlarge(2, 60, 1, rig.decode(2, false));
	check(larger.slot == HiresInvalidSlot && rig.loader.find(2, 2) == small && rig.loader.resident(small),
	      "the smaller copy stays in use");
	check(rig.loader.choose_larger_size(2, sizes, 1, 3) == 1 && rig.loader.residency_policy().resident_bytes == 15,
	      "the failed load is not repeated and holds no room");
	check(rig.request(1, 100, 20).resident && rig.request(2, 15, 40).resident,
	      "once evicted, the key loads again at a size that works");

	Gate gate;
	Rig drained(8, 100, HiresLoadPolicy::Async);
	const uint32_t slot = drained.request(1, 15, 0).slot;
	drained.pump_until(0, Unlimited, [&]() { return drained.loader.resident(slot); }, "the reduced image loads");
	drained.loader.enlarge(1, 60, 1, drained.decode(1, true, &gate));
	gate.wait_entered(1);
	gate.release();
	drained.loader.drain();
	check(drained.loader.find(1, 2) == slot, "a drain returns the key to its smaller copy");
}

void test_sync_loads_inside_the_request()
{
	Rig rig(4, 1000, HiresLoadPolicy::Sync);
	check(!rig.status.matched, "nothing has been asked for yet");
	const auto first = rig.request(7, 100, 3);
	check(rig.status.matched, "the pack matched something");
	check(first.slot == 1 && first.resident && first.reserved_now, "a sync request returns a resident slot");
	check(rig.uploaded == std::vector<uint32_t>({ 1 }) && rig.bound == std::vector<uint32_t>({ 1 }),
	      "sync uploads and binds before the request returns");
	const auto &residency = rig.loader.residency_policy();
	check(residency.resident_bytes == 100 && residency.resident_count == 1 && residency.reserved_count == 0 &&
	      rig.loader.pending_bytes() == 0, "a sync load leaves no reservation behind");
	check(rig.status.uploads == 1 && rig.status.upload_bytes == 100 && rig.status.high_water_bytes == 100 &&
	      rig.status.pending_frames_max == 0, "sync load accounting");

	const auto again = rig.request(7, 100, 4);
	check(again.slot == 1 && again.resident && !again.reserved_now && rig.decode_count() == 1,
	      "a resident key is found without another decode");

	// The pending-bytes cap exists for images that wait; sync never waits.
	check(rig.request(8, HiresPendingBytesCap * 2, 4).reason == HiresAdmission::TooLarge,
	      "the residency budget still bounds a sync request");
	Rig unlimited(4, 0, HiresLoadPolicy::Sync);
	check(unlimited.request(1, HiresPendingBytesCap, 0).resident && unlimited.request(2, HiresPendingBytesCap, 0).resident,
	      "sync requests are never deferred");

	check(!rig.request(9, 100, 5, false).resident && rig.status.decode_failures == 1 &&
	      rig.request(9, 100, 5).reason == HiresAdmission::LoadFailed && rig.decode_count() == 2,
	      "a failed sync decode is reported in the call and not retried");
	check(residency.resident_bytes == 100 && residency.reserved_count == 0, "a failed sync decode releases its reservation");
}

void test_async_reservation_is_neither_bound_nor_evictable()
{
	Gate gate;
	Rig rig(3, 100, HiresLoadPolicy::Async);
	const auto pending = rig.request(1, 60, 0, true, &gate);
	check(pending.slot == 1 && !pending.resident && pending.reserved_now, "an async request reserves without waiting");
	gate.wait_entered(1);
	rig.loader.pump(1, Unlimited);
	check(rig.uploaded.empty() && rig.bound.empty() && !rig.loader.resident(1),
	      "nothing is uploaded or bound while the decode runs");
	const auto &residency = rig.loader.residency_policy();
	check(residency.resident_bytes == 60 && residency.reserved_count == 1 && residency.resident_count == 0 &&
	      rig.loader.pending_bytes() == 60, "the reservation owns its bytes");

	const auto repeat = rig.request(1, 60, 2, true, &gate);
	check(repeat.slot == 1 && !repeat.resident && !repeat.reserved_now && rig.decode_count() == 0,
	      "a second request for a loading key joins its reservation");

	// Far past the retirement window, and still not a victim.
	check(rig.request(2, 60, 50).reason == HiresAdmission::Saturated && rig.evicted.empty(),
	      "a reservation is never evicted");

	gate.release();
	rig.pump_until(51, Unlimited, [&]() { return rig.loader.resident(1); }, "the decoded image becomes resident");
	check(rig.uploaded == std::vector<uint32_t>({ 1 }) && rig.bound == std::vector<uint32_t>({ 1 }),
	      "the slot is bound once, after its upload");
	check(residency.reserved_count == 0 && residency.resident_count == 1 && rig.loader.pending_bytes() == 0,
	      "upload turns the reservation into a resident image");
	check(rig.status.pending_frames_max == 51, "the wait is measured in frames");

	// Residency starts at the upload frame: the eight unused frames count from there.
	check(rig.request(2, 60, 58).reason == HiresAdmission::Saturated && rig.evicted.empty(),
	      "a freshly resident image keeps its retirement window");
	const auto next = rig.request(2, 60, 59);
	check(next.slot != HiresInvalidSlot && rig.evicted == std::vector<uint32_t>({ 1 }) && !rig.loader.resident(1),
	      "a resident image retires after eight unused frames");
}

void test_async_upload_budget_per_frame()
{
	Gate gate;
	Rig rig(8, 0, HiresLoadPolicy::Async);
	for (uint32_t key = 1; key <= 3; key++)
		rig.request(key, 40, 0);
	rig.request(4, 500, 0);
	// The single worker runs jobs in order: once the gated one has started,
	// the four before it are finished.
	rig.request(5, 40, 0, true, &gate);
	gate.wait_entered(1);

	rig.loader.pump(1, 100);
	check(rig.uploaded == std::vector<uint32_t>({ 1, 2 }), "a frame uploads what fits its byte budget, oldest first");
	rig.loader.pump(2, 100);
	check(rig.uploaded == std::vector<uint32_t>({ 1, 2, 3 }), "an image over the remaining budget waits for the next frame");
	rig.loader.pump(3, 100);
	check(rig.uploaded == std::vector<uint32_t>({ 1, 2, 3, 4 }), "the first image of a frame is uploaded whatever its size");
	check(rig.status.pending_frames_max == 3, "waiting frames are recorded per image");
	gate.release();
}

// After a jump to another place the textures drawn now come before those only
// the last place drew, however long those have waited.
void test_async_decodes_what_is_drawn_now_first()
{
	Gate gate;
	Rig rig(8, 0, HiresLoadPolicy::Async);
	rig.request(1, 10, 0, true, &gate);
	gate.wait_entered(1);
	for (uint32_t key = 2; key <= 4; key++)
		rig.request(key, 10, 0);
	rig.request(5, 10, 3);
	rig.loader.find(3, 3);
	gate.release();
	rig.pump_until(4, Unlimited, [&]() { return rig.uploaded.size() == 5; }, "everything asked for arrives");
	check(rig.decoded == std::vector<uint32_t>({ 1, 3, 5, 2, 4 }), "newest wanted first, oldest request first among equals");
}

void test_several_workers()
{
	Gate gate;
	Rig rig(8, 0, HiresLoadPolicy::Async, 3);
	for (uint32_t key = 1; key <= 3; key++)
		rig.request(key, 10, 0, true, &gate);
	gate.wait_entered(3);
	std::thread releaser([&]() {
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
		gate.release();
	});
	rig.loader.drain();
	releaser.join();
	check(rig.decode_count() == 3 && rig.dropped.size() == 3 && rig.uploaded.empty(),
	      "drain waits for every worker's decode and keeps none");
}

void test_async_pending_bytes_cap()
{
	Gate gate;
	Rig rig(8, 0, HiresLoadPolicy::Async);
	check(rig.request(1, HiresPendingBytesCap + 1, 0, true, &gate).slot == 1,
	      "one request is accepted when nothing is pending, whatever its size");
	const auto deferred = rig.request(2, 1, 0, true, &gate);
	check(deferred.slot == HiresInvalidSlot && deferred.reason == HiresAdmission::Deferred &&
	      rig.status.refused_deferred == 1, "a request past the pending-bytes cap is deferred");
	check(rig.loader.residency_policy().reserved_count == 1 && rig.decode_count() == 0,
	      "a deferred request reserves nothing and queues no decode");

	gate.release();
	rig.pump_until(1, Unlimited, [&]() { return rig.loader.resident(1); }, "the pending image becomes resident");
	const auto retried = rig.request(2, 1, 1);
	check(retried.slot == 2 && retried.reason == HiresAdmission::Admitted, "a deferred key is admitted when asked again");
}

void test_async_failures_release_and_suppress_retries()
{
	Rig rig(4, 1000, HiresLoadPolicy::Async);
	const auto bad_decode = rig.request(1, 100, 0, false);
	check(bad_decode.slot == 1 && !bad_decode.resident, "the request cannot know the decode will fail");
	rig.pump_until(1, Unlimited, [&]() { return !rig.dropped.empty(); }, "a failed decode drops its reservation");
	check(rig.dropped == std::vector<uint32_t>({ 1 }) && rig.bound.empty() && rig.uploaded.empty(),
	      "a failed decode never reaches a descriptor");
	const auto &residency = rig.loader.residency_policy();
	check(residency.resident_bytes == 0 && residency.reserved_count == 0 && rig.loader.pending_bytes() == 0 &&
	      rig.status.decode_failures == 1, "a failed decode releases its slot and bytes");
	check(rig.request(1, 100, 1).reason == HiresAdmission::LoadFailed && rig.decode_count() == 1,
	      "a failed key is not decoded again");

	rig.failing_uploads.insert(2);
	rig.request(2, 100, 1);
	rig.pump_until(2, Unlimited, [&]() { return rig.dropped.size() == 2; }, "a failed upload drops its reservation");
	check(residency.resident_bytes == 0 && residency.reserved_count == 0 && rig.loader.pending_bytes() == 0 &&
	      rig.status.upload_failures == 1 && rig.bound.empty(), "a failed upload releases its slot and bytes");
	check(rig.request(2, 100, 2).reason == HiresAdmission::LoadFailed, "a key whose upload failed is not retried");

	const auto good = rig.request(3, 100, 2);
	rig.pump_until(3, Unlimited, [&]() { return rig.loader.resident(good.slot); }, "a released slot serves a later key");
	check(good.slot == 1 || good.slot == 2, "failed reservations return their slots");
}

// Detaching or replacing the provider: the worker must be done with the old
// provider's records before the caller frees them.
void test_drain_with_jobs_in_flight()
{
	Gate gate;
	Rig rig(8, 0, HiresLoadPolicy::Async);
	const auto kept = rig.request(1, 10, 0);
	rig.pump_until(1, Unlimited, [&]() { return rig.loader.resident(kept.slot); }, "the first image becomes resident");

	std::atomic<bool> in_flight_done{ false };
	const auto in_flight = rig.loader.request(2, 10, 1, [&](Image &) {
		gate.pass();
		in_flight_done = true;
		return true;
	});
	const auto queued = rig.request(3, 10, 1);
	gate.wait_entered(1);

	std::thread releaser([&]() {
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
		gate.release();
	});
	rig.loader.drain();
	check(in_flight_done, "drain waits for the decode in flight");
	releaser.join();

	check(rig.dropped == std::vector<uint32_t>({ in_flight.slot, queued.slot }),
	      "drain drops every reservation that is not resident");
	check(rig.uploaded == std::vector<uint32_t>({ kept.slot }) && rig.bound == std::vector<uint32_t>({ kept.slot }),
	      "a drained job is never uploaded or bound");
	const auto &residency = rig.loader.residency_policy();
	check(residency.resident_bytes == 10 && residency.reserved_count == 0 && rig.loader.pending_bytes() == 0,
	      "drain releases the reservations' bytes");
	check(rig.loader.resident(kept.slot) && rig.loader.find(1, 2) == kept.slot, "drain keeps resident images");
	check(rig.status.decode_failures == 0, "an abandoned decode is not a failure");

	const size_t decodes = rig.decode_count();
	rig.loader.pump(2, Unlimited);
	check(rig.uploaded.size() == 1 && rig.decode_count() == decodes, "nothing from before the drain arrives after it");

	const auto after = rig.request(3, 10, 2);
	rig.pump_until(3, Unlimited, [&]() { return rig.loader.resident(after.slot); }, "the loader works after a drain");

	rig.loader.reset(8, 0, HiresLoadPolicy::Async);
	check(rig.loader.find(1, 3) == HiresInvalidSlot && rig.loader.residency_policy().resident_bytes == 0,
	      "reset forgets resident keys too");
}

// What a request names and whether it is admitted must not depend on the wait
// policy or on how fast the worker runs; only when the image appears may.
// This holds without memory pressure. Under pressure a reservation cannot be
// evicted, so a slow load can refuse a request that a finished one would admit.
void test_resolution_is_independent_of_policy_and_timing()
{
	struct Step { uint32_t key; uint64_t bytes; uint64_t frame; bool ok; };
	const std::vector<Step> script = {
		{ 10, 64, 0, true }, { 11, 32, 0, true }, { 10, 64, 0, true }, { 12, 16, 1, false },
		{ 13, 0, 1, true }, { 11, 32, 2, true }, { 12, 16, 3, true }, { 14, 128, 3, true },
		{ 15, 2000, 4, true }, { 10, 64, 20, true }, { 16, 64, 20, true },
	};

	struct Outcome
	{
		// Per step: whether the key held a slot when the request returned.
		std::vector<bool> held;
		std::vector<HiresAdmission> reasons;
		std::vector<uint32_t> decoded;
		std::set<uint32_t> resident_keys;
	};

	enum class Pace { Sync, AsyncPrompt, AsyncStalled };
	const auto run = [&](Pace pace) {
		Gate gate;
		Rig rig(8, 1000, pace == Pace::Sync ? HiresLoadPolicy::Sync : HiresLoadPolicy::Async);
		Outcome outcome;
		std::vector<std::pair<uint32_t, uint32_t>> slots;
		uint64_t frame = 0;
		for (size_t i = 0; i < script.size(); i++)
		{
			const auto &step = script[i];
			frame = step.frame;
			const auto request = rig.request(step.key, step.bytes, step.frame, step.ok,
			                                 pace == Pace::AsyncStalled ? &gate : nullptr);
			outcome.held.push_back(request.slot != HiresInvalidSlot);
			outcome.reasons.push_back(request.reason);
			if (request.reserved_now)
				slots.emplace_back(step.key, request.slot);
			// The prompt worker finishes every job before the next request;
			// the stalled one finishes none until the script is over.
			if (pace == Pace::AsyncPrompt)
				rig.pump_until(step.frame, Unlimited, [&]() { return rig.loader.pending_bytes() == 0; }, "prompt settle");
		}
		gate.release();
		rig.pump_until(frame + 1, Unlimited, [&]() { return rig.loader.pending_bytes() == 0; }, "final settle");
		outcome.decoded = rig.decoded;
		for (const auto &slot : slots)
			if (rig.loader.find(slot.first, frame + 1) == slot.second && rig.loader.resident(slot.second))
				outcome.resident_keys.insert(slot.first);
		return outcome;
	};

	const auto sync = run(Pace::Sync);
	const auto prompt = run(Pace::AsyncPrompt);
	auto stalled = run(Pace::AsyncStalled);

	check(sync.resident_keys == std::set<uint32_t>({ 10, 11, 14, 16 }), "the script's settled images under sync");
	check(prompt.resident_keys == sync.resident_keys && stalled.resident_keys == sync.resident_keys,
	      "the settled resident set is the same under both policies and any worker pace");
	check(prompt.decoded == sync.decoded, "the same records are decoded, in the same order");
	// A stalled worker takes the latest frame's jobs first.
	std::sort(stalled.decoded.begin(), stalled.decoded.end());
	auto any_order = sync.decoded;
	std::sort(any_order.begin(), any_order.end());
	check(stalled.decoded == any_order, "a stalled worker decodes the same records");
	// A decode failure is known inside a sync request but only later under
	// async, so compare the steps that do not ask for the failing key again.
	for (size_t i = 0; i < script.size(); i++)
	{
		if (script[i].key == 12)
			continue;
		check(prompt.held[i] == sync.held[i] && stalled.held[i] == sync.held[i] &&
		      prompt.reasons[i] == sync.reasons[i] && stalled.reasons[i] == sync.reasons[i],
		      "admission of a request is the same under both policies and any worker pace");
	}
	check(!sync.held[3] && sync.reasons[6] == HiresAdmission::LoadFailed &&
	      prompt.held[3] && prompt.reasons[6] == HiresAdmission::LoadFailed &&
	      stalled.held[3] && stalled.held[6],
	      "a failing key holds its reservation only until its decode has failed");
}

// Images loaded before a draw asks for them must never cost a draw anything.
void test_ahead_yields_to_draws()
{
	for (const unsigned workers : { 1u, 3u })
	{
		Gate gate;
		Rig rig(16, 0, HiresLoadPolicy::Async, workers);
		const unsigned most = std::max(workers, 2u) - 1;
		for (uint32_t key = 1; key <= 4; key++)
			check(rig.loader.load_ahead(key, 10, 1, rig.decode(key, true, &gate)) != HiresInvalidSlot, "room to load ahead");
		gate.wait_entered(most);
		check(rig.loader.idle() && rig.loader.awaited() == 0 && !rig.status.matched, "no draw waits for these images");
		if (workers > 1)
		{
			// Every worker that may load ahead is stuck; one is left for the draw.
			const auto drawn = rig.request(100, 10, 2);
			rig.pump_until(2, Unlimited, [&]() { return rig.loader.resident(drawn.slot); }, "a draw's image finds a free worker");
			check(rig.status.uploads == 1 && rig.status.loaded_ahead == 0, "the draw's image came first");
		}
		const auto drawn = rig.request(101, 10, 3);
		// The last of the queue, now wanted by a draw.
		const uint32_t promoted = rig.loader.find(4, 3);
		check(rig.loader.awaited() >= 1 && !rig.loader.idle() && rig.status.matched, "draws wait now");
		gate.release();
		rig.pump_until(4, Unlimited, [&]() { return rig.loader.pending_bytes() == 0; }, "everything arrives");
		const auto place = [&](uint32_t key) { return std::find(rig.decoded.begin(), rig.decoded.end(), key) - rig.decoded.begin(); };
		if (workers == 1)
			check(place(101) < place(2) && place(4) < place(2) && place(101) < place(3) && place(4) < place(3),
			      "a worker takes what draws want before the rest");
		check(rig.status.loaded_ahead == 3, "an image that a draw asked for in time is not counted as loaded ahead");
		check(std::count(rig.bound.begin(), rig.bound.end(), promoted) == 1 &&
		      std::count(rig.bound.begin(), rig.bound.end(), drawn.slot) == 1 && rig.bound.size() == (workers == 1 ? 2 : 3),
		      "only images that a draw asked for are bound");
		check(rig.loader.find(2, 5) != HiresInvalidSlot && rig.loader.resident(rig.loader.find(2, 5)), "the rest are there for later draws");
	}
}

void test_ahead_uploads_wait_for_draws()
{
	Rig rig(16, 0, HiresLoadPolicy::Async);
	for (uint32_t key = 1; key <= HiresAheadUploadsPerFrame + 2; key++)
		rig.loader.load_ahead(key, 10, 1, rig.decode(key));
	const auto drawn = rig.request(100, 10, 1);
	while (rig.decode_count() < HiresAheadUploadsPerFrame + 3)
		std::this_thread::sleep_for(std::chrono::microseconds(200));
	// With one worker all but the last are handed over by now.
	rig.pump_until(2, Unlimited, [&]() { return rig.loader.resident(drawn.slot); }, "the draw's image arrives");
	const auto uploads = rig.status.uploads;
	const uint32_t decoded = rig.loader.find(2, 3);
	check(!rig.loader.resident(decoded) && rig.loader.awaited() == 1, "a draw wants an image that is still to be uploaded");
	rig.pump_until(3, Unlimited, [&]() { return rig.loader.resident(decoded); }, "it comes before the others");
	check(rig.status.uploads == uploads + 1 && rig.loader.awaited() == 0, "and alone in its frame");
	const auto before = rig.status.uploads;
	rig.loader.pump(4, Unlimited);
	check(rig.status.uploads <= before + HiresAheadUploadsPerFrame, "a quiet frame uploads a few");
	rig.pump_until(5, Unlimited, [&]() { return rig.loader.pending_bytes() == 0; }, "and the next ones the rest");
}

void test_ahead_takes_only_free_room()
{
	Rig rig(16, 100, HiresLoadPolicy::Async);
	const auto drawn = rig.request(1, 60, 1);
	rig.pump_until(1, Unlimited, [&]() { return rig.loader.resident(drawn.slot); }, "a drawn image");
	check(rig.loader.load_ahead(2, 50, 1000, rig.decode(2)) == HiresInvalidSlot && rig.evicted.empty() && rig.loader.resident(drawn.slot),
	      "nothing is evicted for an image that no draw asked for");
	check(rig.loader.load_ahead(1, 10, 1000, rig.decode(1)) == HiresInvalidSlot, "an image that is there is not loaded again");
	const uint32_t ahead = rig.loader.load_ahead(3, 40, 1000, rig.decode(3));
	rig.pump_until(1000, Unlimited, [&]() { return rig.loader.resident(ahead); }, "one that fits is loaded");
	const auto needed = rig.request(4, 40, 1000 + HiresRetirementFrames + 1);
	check(needed.slot != HiresInvalidSlot && !rig.evicted.empty(), "and makes room when a draw needs it");

	Rig small(3, 0, HiresLoadPolicy::Async);
	check(small.loader.load_ahead(1, 1, 1, small.decode(1)) != HiresInvalidSlot &&
	      small.loader.load_ahead(2, 1, 1, small.decode(2)) != HiresInvalidSlot &&
	      small.loader.load_ahead(3, 1, 1, small.decode(3)) == HiresInvalidSlot, "nor is it taken without a free slot");
}

void test_ahead_limits_and_end()
{
	Gate gate;
	Rig rig(64, 0, HiresLoadPolicy::Async);
	check(rig.loader.has_room_ahead(HiresAheadPendingBytesCap * 2), "one image may be larger than the cap");
	uint32_t key = 1;
	for (; rig.loader.has_room_ahead(10); key++)
		rig.loader.load_ahead(key, 10, 1, rig.decode(key, key != 2, &gate));
	check(key == HiresAheadPendingCap + 1 && !rig.loader.has_room_ahead(1), "a bounded number is under way");
	gate.release();
	rig.pump_until(2, Unlimited, [&]() { return rig.loader.pending_bytes() == 0; }, "all are dealt with");
	check(rig.status.loaded_ahead == HiresAheadPendingCap - 1 && rig.status.decode_failures == 1 && rig.loader.has_room_ahead(10),
	      "a failed one gives its place back");
	check(rig.loader.load_ahead(2, 10, 3, rig.decode(2)) == HiresInvalidSlot, "and is not tried again");

	Gate held;
	rig.loader.load_ahead(50, 10, 3, rig.decode(50, true, &held));
	rig.loader.load_ahead(51, 10, 3, rig.decode(51, true, &held));
	held.wait_entered(1);
	std::thread opener([&]() { held.release(); });
	rig.loader.drain();
	opener.join();
	check(rig.loader.pending_bytes() == 0 && rig.loader.awaited() == 0 && rig.loader.idle() &&
	      rig.loader.residency_policy().reserved_count == 0 && rig.loader.has_room_ahead(HiresAheadPendingBytesCap),
	      "the pack can go while images are loaded ahead");
	rig.loader.reset(8, 0, HiresLoadPolicy::Sync);
	check(!rig.loader.has_room_ahead(1), "sync loads nothing ahead");
}

// What a player gets when no harness selects a policy.
void test_default_policy_is_async()
{
	check(HiresDefaultLoadPolicy == HiresLoadPolicy::Async, "the built-in wait policy is async");
	check(parse_hires_load_policy(nullptr, HiresDefaultLoadPolicy) == HiresLoadPolicy::Async &&
	      parse_hires_load_policy("", HiresDefaultLoadPolicy) == HiresLoadPolicy::Async,
	      "an unset PARALLEL_RDP_HIRES_LOAD gives async");
	check(parse_hires_load_policy("sync", HiresDefaultLoadPolicy) == HiresLoadPolicy::Sync,
	      "a harness still selects sync explicitly");
}

// The settled-panel gate, end to end on the drawing thread's side: the real
// loader, the real visible/waiting split and the real settle tracker, with
// images whose every texel is checked. A draw "presents" what its tile's
// visible binding names: the uploaded image, or the game's texture when none.
constexpr unsigned PanelTiles = 8;
constexpr unsigned PanelTexels = 64;
constexpr uint64_t PanelImageBytes = PanelTexels * 4;

uint32_t panel_texel(uint32_t key, unsigned i)
{
	return key * 1000 + i + 1;
}

std::vector<uint32_t> panel_image(uint32_t key)
{
	std::vector<uint32_t> texels(PanelTexels);
	for (unsigned i = 0; i < PanelTexels; i++)
		texels[i] = panel_texel(key, i);
	return texels;
}

struct PanelImage
{
	uint32_t key = 0;
	std::vector<uint32_t> texels;
};

// Stands in for TileReplacementMeta: the split and promotion read only the slot.
struct PanelBinding
{
	uint32_t repl_desc_index = HiresInvalidSlot;
	uint32_t key = 0;
};

using PanelLoader = HiresLoader<uint32_t, std::hash<uint32_t>, PanelImage>;

struct PanelRig
{
	HiresResidencyStatus status;
	PanelBinding visible[PanelTiles], waiting[PanelTiles];
	// What each slot's descriptor shows; empty until an upload writes it.
	std::vector<std::vector<uint32_t>> gpu;
	std::set<uint32_t> failing_uploads, failing_decodes;
	// Decodes of these keys stop half-written until the gate opens.
	std::set<uint32_t> gated;
	Gate gate;
	unsigned uploads = 0, reservations = 0;
	// Decodes the worker has finished, failed ones included.
	std::atomic<unsigned> decodes_done{ 0 };
	HiresSettleTracker settle;
	PanelLoader loader;

	PanelRig(HiresLoadPolicy policy)
		: gpu(16),
		  loader(status,
		         { [this](uint32_t slot) {
			           gpu[slot].clear();
			           for (unsigned t = 0; t < PanelTiles; t++)
				           if (visible[t].repl_desc_index == slot)
					           visible[t] = {};
		           },
		           [this](uint32_t slot) {
			           for (unsigned t = 0; t < PanelTiles; t++)
				           promote_hires_waiting_binding(slot, visible[t], waiting[t]);
		           },
		           [this](uint32_t slot) {
			           for (unsigned t = 0; t < PanelTiles; t++)
				           if (waiting[t].repl_desc_index == slot)
					           waiting[t] = {};
		           } },
		         [this](uint32_t slot, PanelImage &image) {
			         check(image.texels == panel_image(image.key), "only a complete image is ever uploaded");
			         if (failing_uploads.count(image.key))
				         return false;
			         gpu[slot] = image.texels;
			         uploads++;
			         return true;
		         })
	{
		loader.reset(16, 0, policy);
	}

	PanelLoader::Decode decode(uint32_t key)
	{
		const bool ok = !failing_decodes.count(key);
		Gate *hold = gated.count(key) ? &gate : nullptr;
		std::atomic<unsigned> *done = &decodes_done;
		return [key, ok, hold, done](PanelImage &image) {
			image.key = key;
			image.texels.assign(PanelTexels, 0);
			for (unsigned i = 0; i < PanelTexels / 2; i++)
				image.texels[i] = panel_texel(key, i);
			if (hold)
				hold->pass();
			for (unsigned i = PanelTexels / 2; i < PanelTexels; i++)
				image.texels[i] = panel_texel(key, i);
			done->fetch_add(1);
			return ok;
		};
	}

	// One draw on `tile` sampling `key`, as HiresReplacement resolves and binds
	// it. Returns what the draw presents: the replacement's texels or, for the
	// game's texture, nothing.
	std::vector<uint32_t> draw(unsigned tile, uint32_t key, uint64_t frame)
	{
		uint32_t slot = loader.find(key, frame);
		if (slot == HiresInvalidSlot)
		{
			const auto request = loader.request(key, PanelImageBytes, frame, decode(key));
			slot = request.slot;
			reservations += request.reserved_now;
		}
		if (slot == HiresInvalidSlot)
			visible[tile] = waiting[tile] = {};
		else
		{
			PanelBinding binding;
			binding.repl_desc_index = slot;
			binding.key = key;
			split_hires_tile_binding(binding, loader.resident(slot), visible[tile], waiting[tile]);
		}
		return present(tile);
	}

	// A draw on `tile` with its binding as it stands.
	std::vector<uint32_t> present(unsigned tile) const
	{
		check_visible();
		return visible[tile].repl_desc_index == HiresInvalidSlot ? std::vector<uint32_t>() : gpu[visible[tile].repl_desc_index];
	}

	// Frame boundary, as HiresReplacement::begin_frame runs it. Returns whether
	// the frame that just ended was settled.
	bool boundary(uint64_t frame, uint64_t upload_budget)
	{
		const bool settled = settle.boundary(loader.residency_policy().reserved_count != 0).settled;
		loader.pump(frame, upload_budget);
		check_visible();
		return settled;
	}

	// The invariant the gate rests on: a visible binding names a resident
	// slot whose descriptor shows the whole image of the key it was bound for.
	void check_visible() const
	{
		for (unsigned t = 0; t < PanelTiles; t++)
		{
			const auto slot = visible[t].repl_desc_index;
			check(visible[t].repl_desc_index == HiresInvalidSlot || waiting[t].repl_desc_index == HiresInvalidSlot,
			      "a tile is never both visible and waiting");
			if (slot == HiresInvalidSlot)
				continue;
			check(loader.resident(slot), "only a resident slot is visible");
			check(gpu[slot] == panel_image(visible[t].key), "a visible slot shows its whole image");
		}
	}
};

void test_pending_replacement_is_never_shown_partially()
{
	PanelRig rig(HiresLoadPolicy::Async);
	rig.gated.insert(1);
	check(rig.draw(0, 1, 0).empty(), "the first draw of a loading key presents the game's texture");
	rig.gate.wait_entered(1);
	// The worker holds key 1 half-written for as many frames as the host is slow.
	for (uint64_t frame = 1; frame <= 6; frame++)
	{
		check(!rig.boundary(frame, Unlimited), "a frame with a load outstanding is not settled");
		check(rig.draw(0, 1, frame).empty() && rig.uploads == 0 && rig.waiting[0].key == 1,
		      "a half-decoded image is neither uploaded nor shown; its binding waits");
	}
	rig.gate.release();
	uint64_t frame = 7;
	const uint32_t slot = rig.waiting[0].repl_desc_index;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (!rig.loader.resident(slot))
	{
		rig.boundary(frame++, Unlimited);
		check(std::chrono::steady_clock::now() < deadline, "the gated image becomes resident");
		std::this_thread::sleep_for(std::chrono::microseconds(200));
	}
	check(rig.draw(0, 1, frame) == panel_image(1), "once resident the draw presents the whole image");

	// Decoded but over this frame's upload budget: still the game's texture.
	rig.draw(1, 2, frame);
	rig.draw(2, 3, frame);
	const auto deadline_decoded = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (rig.decodes_done < 3)
	{
		check(std::chrono::steady_clock::now() < deadline_decoded, "keys 2 and 3 are decoded");
		std::this_thread::sleep_for(std::chrono::microseconds(200));
	}
	rig.boundary(++frame, PanelImageBytes);
	check(rig.draw(1, 2, frame) == panel_image(2) && rig.draw(2, 3, frame).empty(),
	      "an image left for the next frame's upload budget is not shown");
	rig.boundary(++frame, PanelImageBytes);
	check(rig.draw(2, 3, frame) == panel_image(3), "it is shown after its upload");

	// A failed upload or decode never reaches a draw, and its binding is dropped.
	rig.failing_uploads.insert(5);
	rig.failing_decodes.insert(6);
	rig.draw(4, 5, frame);
	rig.draw(5, 6, frame);
	for (unsigned i = 0; i < 20000 && (rig.waiting[4].key || rig.waiting[5].key); i++)
	{
		rig.boundary(++frame, Unlimited);
		std::this_thread::sleep_for(std::chrono::microseconds(200));
	}
	check(rig.status.upload_failures == 1 && rig.status.decode_failures == 1, "both failures are counted");
	check(rig.draw(4, 5, frame).empty() && rig.draw(5, 6, frame).empty() &&
	      rig.waiting[4].repl_desc_index == HiresInvalidSlot && rig.waiting[5].repl_desc_index == HiresInvalidSlot,
	      "a failed load presents the game's texture and leaves nothing waiting");
}

// A frame the tracker calls settled presents exactly what sync presents for
// the same draws; any other frame differs only by showing the game's texture
// where sync shows a replacement.
void test_settled_frames_present_what_sync_presents()
{
	// Key zero draws with the tile's binding as it stands, without a new load.
	struct Draw { unsigned tile; uint32_t key; };
	// Two areas, a revisit of the first and a decode failure, as a game enters
	// and leaves rooms. Tile 6 is loaded once, in frame 0, and drawn in every
	// frame after it, as TMEM that a game never reloads: only the loader's
	// promotion of its waiting binding can show its replacement. Frames run 0..23.
	const auto scene = [](uint64_t frame) {
		std::vector<Draw> draws;
		if (frame < 6 || (frame >= 14 && frame < 18))
			draws = { { 0, 1 }, { 1, 2 }, { 2, 3 }, { 3, 4 } };
		else
			draws = { { 0, 5 }, { 1, 6 }, { 2, 7 }, { 3, 8 }, { 4, 1 }, { 5, 9 } };
		draws.push_back({ 6, frame == 0 ? 10u : 0u });
		return draws;
	};
	constexpr uint64_t Frames = 24;

	struct Run
	{
		std::vector<std::vector<std::vector<uint32_t>>> presented;
		std::vector<bool> settled;
	};
	enum class Pace { Sync, AsyncPrompt, AsyncStalled };
	const auto run = [&](Pace pace) {
		PanelRig rig(pace == Pace::Sync ? HiresLoadPolicy::Sync : HiresLoadPolicy::Async);
		rig.failing_decodes.insert(9);
		// The stalled worker holds the first area's loads behind a half-decoded
		// image until frame 3, and one image is uploaded per frame. Otherwise
		// both workers finish every job before the next boundary, so the
		// frames that settle do not depend on the host.
		if (pace == Pace::AsyncStalled)
			rig.gated = { 1 };
		Run out;
		for (uint64_t frame = 0; frame <= Frames; frame++)
		{
			if (frame)
				out.settled.push_back(rig.boundary(frame, pace == Pace::AsyncStalled ? PanelImageBytes : Unlimited));
			if (frame == Frames)
				break;
			const bool stalled = pace == Pace::AsyncStalled && frame < 3;
			if (pace == Pace::AsyncStalled && frame == 3)
				rig.gate.release();
			std::vector<std::vector<uint32_t>> panel;
			for (const auto &d : scene(frame))
				panel.push_back(d.key ? rig.draw(d.tile, d.key, frame) : rig.present(d.tile));
			out.presented.push_back(std::move(panel));
			if (pace != Pace::Sync && !stalled)
			{
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
				while (rig.decodes_done < rig.reservations)
				{
					check(std::chrono::steady_clock::now() < deadline, "the prompt worker finishes its jobs");
					std::this_thread::sleep_for(std::chrono::microseconds(200));
				}
			}
		}
		if (pace == Pace::AsyncStalled)
			rig.gate.release();
		return out;
	};

	const auto sync = run(Pace::Sync);
	check(std::all_of(sync.settled.begin(), sync.settled.end(), [](bool s) { return s; }),
	      "under sync every frame is settled");
	for (const auto pace : { Pace::AsyncPrompt, Pace::AsyncStalled })
	{
		const auto async = run(pace);
		unsigned settled = 0, differing = 0;
		for (uint64_t frame = 0; frame < Frames; frame++)
		{
			const auto &mine = async.presented[frame], &theirs = sync.presented[frame];
			for (size_t d = 0; d < mine.size(); d++)
				check(mine[d] == theirs[d] || mine[d].empty(),
				      "an unsettled draw shows sync's replacement or the game's texture, nothing else");
			if (async.settled[frame])
			{
				settled++;
				check(mine == theirs, "a settled frame presents exactly what sync presents");
			}
			differing += mine != theirs;
		}
		// Prompt: only frames 0 and 6 request loads. Stalled: frame 0's five
		// images and frame 6's four upload one per boundary from boundary 4,
		// the last at boundary 12, so frames 12 to 23 are settled.
		const unsigned expected = pace == Pace::AsyncPrompt ? 22 : 12;
		check(!async.settled[0] && async.settled[Frames - 1] && settled == expected,
		      "frames that request a new area are unsettled; the scene settles once loads finish");
		check(differing > 0, "the comparison has teeth: some unsettled frame shows the game's texture");
	}
}
}

int main()
{
	test_policy_parsing();
	test_smaller_size_only_when_a_scene_does_not_fit();
	test_reduced_image_is_loaded_larger_when_there_is_room();
	test_larger_copy_leaves_room_for_newcomers();
	test_failed_larger_copy_leaves_the_smaller_one();
	test_sync_loads_inside_the_request();
	test_async_reservation_is_neither_bound_nor_evictable();
	test_async_upload_budget_per_frame();
	test_async_decodes_what_is_drawn_now_first();
	test_several_workers();
	test_async_pending_bytes_cap();
	test_async_failures_release_and_suppress_retries();
	test_drain_with_jobs_in_flight();
	test_resolution_is_independent_of_policy_and_timing();
	test_ahead_yields_to_draws();
	test_ahead_uploads_wait_for_draws();
	test_ahead_takes_only_free_room();
	test_ahead_limits_and_end();
	test_default_policy_is_async();
	test_pending_replacement_is_never_shown_partially();
	test_settled_frames_present_what_sync_presents();
	std::cout << "emu_unit_hires_loader_test: PASS\n";
}
