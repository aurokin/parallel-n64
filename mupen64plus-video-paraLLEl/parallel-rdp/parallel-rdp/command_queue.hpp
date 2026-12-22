// SPDX-License-Identifier: MIT

#pragma once

#include "command_ring_policy.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdint.h>
#include <vector>

namespace RDP
{
namespace detail
{
// Commands from one producer thread to one worker thread, in order.
//
// They pass through the counters alone. The mutex and the condition variables are only
// for going to sleep and for waking the other side: before a side sleeps it says so and
// then looks at the other side's counter; the other side moves its counter and then looks
// whether anyone sleeps. These accesses are sequentially consistent, so one of the two
// always sees the other, and no wake is lost.
//
// A sleeping worker is not woken for every command: a trickle of commands (the RSP running
// in time slices makes one) would cost a pair of thread switches each. It wakes for
// WakeWords of them, for a command the producer marks, when the producer waits, and
// otherwise when its timeout ends.
class CommandQueue
{
public:
	enum { WakeWords = 256 };
	enum class Next { Command, Idle };

	// Before the worker starts. The size is a power of two.
	void reset(size_t size)
	{
		ring.assign(size, 0);
		write_count = 0;
		read_count = 0;
		completed_count = 0;
		read_seen = 0;
		worker_count = 0;
	}

	// Producer. wake_now: somebody is going to wait for this command.
	void enqueue(unsigned num_words, const uint32_t *words, bool wake_now)
	{
		uint64_t count = write_count.load(std::memory_order_relaxed);
		if (!can_enqueue_ring_words(count, read_seen, ring.size(), num_words))
		{
			read_seen = read_count.load(std::memory_order_acquire);
			if (!can_enqueue_ring_words(count, read_seen, ring.size(), num_words))
			{
				// Full: sleep until half of it is done, not once per command.
				wait_completed(count - ring.size() / 2);
				read_seen = read_count.load(std::memory_order_acquire);
			}
		}

		write_ring_command(ring.data(), ring.size() - 1, count, num_words, words);
		write_count.store(count);

		if (worker_sleeps.load() &&
		    (wake_now || count - read_count.load(std::memory_order_relaxed) >= WakeWords))
		{
			// Taking the lock puts the wake after the worker's last look at the counter.
			{ std::lock_guard<std::mutex> holder{lock}; }
			worker_cond.notify_one();
		}
	}

	// Producer: until every command so far has been executed, not only read.
	void drain()
	{
		wait_completed(write_count.load(std::memory_order_relaxed));
	}

	// Worker: the next command, or Idle when none came within the timeout.
	Next next(std::vector<uint32_t> &words, std::chrono::microseconds timeout)
	{
		if (write_count.load(std::memory_order_acquire) == worker_count)
		{
			std::unique_lock<std::mutex> holder{lock};
			worker_sleeps.store(true);
			const bool have = worker_cond.wait_for(holder, timeout, [this]() { return write_count.load() != worker_count; });
			worker_sleeps.store(false);
			(have ? wakes : idle_timeouts).fetch_add(1, std::memory_order_relaxed);
			if (!have)
				return Next::Idle;
		}
		read_ring_command(ring.data(), ring.size() - 1, worker_count, words);
		read_count.store(worker_count, std::memory_order_release);
		return Next::Command;
	}

	// Worker: the command that next() gave has been executed.
	void complete()
	{
		completed_count.store(worker_count);
		if (worker_count >= producer_target.load())
		{
			{ std::lock_guard<std::mutex> holder{lock}; }
			producer_cond.notify_one();
		}
	}

	// How often the worker slept on an empty ring until commands came, and its timeouts.
	uint64_t get_wakes() const { return wakes.load(std::memory_order_relaxed); }
	uint64_t get_idle_timeouts() const { return idle_timeouts.load(std::memory_order_relaxed); }

private:
	static constexpr uint64_t NoTarget = UINT64_MAX;

	std::vector<uint32_t> ring;
	// The padding keeps what each side writes off the other's cache line. (alignas would ask the
	// same of every object that holds a queue, and of its allocator.)
	char producer_line[64];
	std::atomic<uint64_t> write_count{0};
	uint64_t read_seen = 0; // The producer's last look at read_count.
	char worker_line[64];
	std::atomic<uint64_t> read_count{0};
	std::atomic<uint64_t> completed_count{0};
	uint64_t worker_count = 0; // read_count, as the worker knows it.
	char sleep_line[64];
	std::atomic<bool> worker_sleeps{false};
	std::atomic<uint64_t> producer_target{NoTarget}; // The completed_count that wakes the producer.
	std::mutex lock;
	std::condition_variable worker_cond, producer_cond;
	std::atomic<uint64_t> wakes{0};
	std::atomic<uint64_t> idle_timeouts{0};

	void wait_completed(uint64_t target)
	{
		if (completed_count.load() >= target)
			return;
		std::unique_lock<std::mutex> holder{lock};
		producer_target.store(target);
		// It may sleep on fewer words than it is woken for.
		if (worker_sleeps.load())
			worker_cond.notify_one();
		producer_cond.wait(holder, [this, target]() { return completed_count.load() >= target; });
		producer_target.store(NoTarget);
	}
};
}
}
