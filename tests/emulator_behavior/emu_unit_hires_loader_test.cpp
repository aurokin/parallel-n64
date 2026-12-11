#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_hires_loader.hpp"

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

	Rig(uint32_t capacity, uint64_t budget, HiresLoadPolicy policy)
		: loader(status,
		         { [this](uint32_t slot) { evicted.push_back(slot); },
		           [this](uint32_t slot) { bound.push_back(slot); },
		           [this](uint32_t slot) { dropped.push_back(slot); } },
		         [this](uint32_t slot, Image &image) {
			         if (failing_uploads.count(image.key))
				         return false;
			         uploaded.push_back(slot);
			         return true;
		         })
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
void test_sync_loads_inside_the_request()
{
	Rig rig(4, 1000, HiresLoadPolicy::Sync);
	const auto first = rig.request(7, 100, 3);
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
	const auto stalled = run(Pace::AsyncStalled);

	check(sync.resident_keys == std::set<uint32_t>({ 10, 11, 14, 16 }), "the script's settled images under sync");
	check(prompt.resident_keys == sync.resident_keys && stalled.resident_keys == sync.resident_keys,
	      "the settled resident set is the same under both policies and any worker pace");
	check(prompt.decoded == sync.decoded && stalled.decoded == sync.decoded,
	      "the same records are decoded, in the same order");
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
}

int main()
{
	test_policy_parsing();
	test_sync_loads_inside_the_request();
	test_async_reservation_is_neither_bound_nor_evictable();
	test_async_upload_budget_per_frame();
	test_async_pending_bytes_cap();
	test_async_failures_release_and_suppress_retries();
	test_drain_with_jobs_in_flight();
	test_resolution_is_independent_of_policy_and_timing();
	std::cout << "emu_unit_hires_loader_test: PASS\n";
}
