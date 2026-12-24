#include "worker_thread.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace
{
struct WorkItem
{
	int id = -1;
};

struct WorkState
{
	std::mutex lock;
	std::vector<int> performed;
	std::vector<int> notified;
	std::atomic_uint32_t notified_count = {0};
	std::atomic_bool begun = {false};
	std::atomic_bool hold = {false};
};

struct Executor
{
	std::shared_ptr<WorkState> state;

	bool is_sentinel(const WorkItem &item) const
	{
		return item.id < 0;
	}

	void perform_work(WorkItem &item)
	{
		state->begun = true;
		while (state->hold)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		std::lock_guard<std::mutex> holder{state->lock};
		state->performed.push_back(item.id);
	}

	void notify_work_locked(const WorkItem &item)
	{
		std::lock_guard<std::mutex> holder{state->lock};
		state->notified.push_back(item.id);
		state->notified_count++;
	}
};

static void check(bool condition, const char *message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << std::endl;
		std::exit(1);
	}
}
}

int main()
{
	auto state = std::make_shared<WorkState>();

	{
		RDP::WorkerThread<WorkItem, Executor> worker(Executor{ state });
		worker.push(WorkItem{ 1 });
		worker.push(WorkItem{ 2 });
		worker.push(WorkItem{ 3 });
		worker.wait([&]() {
			return state->notified_count.load() == 3u;
		});
	}

	{
		std::lock_guard<std::mutex> holder{state->lock};
		check(state->performed.size() == 3u, "performed size mismatch");
		check(state->notified.size() == 3u, "notified size mismatch");
		check(state->performed[0] == 1 && state->performed[1] == 2 && state->performed[2] == 3,
		      "perform_work order mismatch");
		check(state->notified[0] == 1 && state->notified[1] == 2 && state->notified[2] == 3,
		      "notify_work_locked order mismatch");
	}

	// An owner that needs none of the queued work waits only for the item in hand.
	{
		auto held = std::make_shared<WorkState>();
		held->hold = true;
		{
			RDP::WorkerThread<WorkItem, Executor> worker(Executor{ held });
			for (int i = 1; i <= 100; i++)
				worker.push(WorkItem{ i });
			while (!held->begun)
				std::this_thread::yield();
			worker.discard_queued();
			held->hold = false;
		}
		check(held->performed == std::vector<int>{ 1 }, "discarded work was performed");
	}

	// Ensure clean shutdown when no work is queued.
	{
		RDP::WorkerThread<WorkItem, Executor> worker(Executor{ std::make_shared<WorkState>() });
	}

	// Two threads wait for different items, the later item's first. Each item
	// must wake the thread that waits for it: here the second is pushed only
	// once the first has arrived.
	{
		auto pair = std::make_shared<WorkState>();
		RDP::WorkerThread<WorkItem, Executor> worker(Executor{ pair });
		// Counted under the lock a notification takes, so a thread that has
		// looked once is waiting by the time an item arrives.
		std::atomic_uint32_t looked = {0};
		const auto wait_for = [&](uint32_t count) {
			worker.wait([&, count]() {
				looked++;
				return pair->notified_count.load() >= count;
			});
		};
		auto later = std::async(std::launch::async, [&]() { wait_for(2); });
		while (looked.load() < 1)
			std::this_thread::yield();
		auto earlier = std::async(std::launch::async, [&]() {
			wait_for(1);
			worker.push(WorkItem{ 2 });
		});
		while (looked.load() < 2)
			std::this_thread::yield();
		worker.push(WorkItem{ 1 });
		if (later.wait_for(std::chrono::seconds(20)) != std::future_status::ready)
		{
			std::cerr << "FAIL: a thread slept through the item it waits for" << std::endl;
			std::_Exit(1);
		}
		earlier.get();
	}

	std::cout << "emu_unit_worker_thread_test: PASS" << std::endl;
	return 0;
}
