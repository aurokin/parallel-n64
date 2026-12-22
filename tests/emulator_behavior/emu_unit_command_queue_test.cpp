// The queue between the emulation thread and parallel-rdp's worker: order, content, waiting and waking.

#include "command_queue.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <random>
#include <thread>
#include <vector>

using RDP::detail::CommandQueue;
using namespace std::chrono;

namespace
{
void check(bool condition, const char *message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << std::endl;
		std::exit(1);
	}
}

// Command n has a length and words that follow from n, so the worker can check each one alone.
unsigned length_of(uint32_t n, unsigned longest) { return 1 + (n * 2654435761u >> 16) % longest; }
uint32_t word_of(uint32_t n, unsigned i) { return n * 31u + i * 7919u; }

// Executes commands until an empty one. The timeout is the queue's safety net: with an hour, a wake
// that the queue owes and does not give hangs the test.
struct Worker
{
	CommandQueue &queue;
	unsigned longest;
	std::atomic<uint32_t> executed{0};
	std::thread thread;

	Worker(CommandQueue &queue_, unsigned longest_, microseconds timeout, microseconds pause = microseconds(0))
		: queue(queue_), longest(longest_), thread([this, timeout, pause] {
			std::vector<uint32_t> words;
			for (uint32_t n = 0;;)
			{
				if (queue.next(words, timeout) == CommandQueue::Next::Idle)
					continue;
				if (words.empty())
					break;
				check(words.size() == length_of(n, longest), "a command's length changed");
				for (unsigned i = 0; i < words.size(); i++)
					check(words[i] == word_of(n, i), "a command's words changed or came out of order");
				if (pause.count() && n % 64 == 0)
					std::this_thread::sleep_for(pause);
				executed.store(++n);
				queue.complete();
			}
			queue.complete();
		})
	{
	}

	void send(uint32_t n, bool wake_now)
	{
		uint32_t words[64];
		const unsigned count = length_of(n, longest);
		for (unsigned i = 0; i < count; i++)
			words[i] = word_of(n, i);
		queue.enqueue(count, words, wake_now);
	}

	bool reaches(uint32_t n)
	{
		const auto end = steady_clock::now() + seconds(20);
		while (executed.load() < n)
		{
			if (steady_clock::now() > end)
				return false;
			std::this_thread::sleep_for(microseconds(100));
		}
		return true;
	}

	~Worker()
	{
		queue.enqueue(0, nullptr, true);
		thread.join();
	}
};

// Everything at once, on a ring small enough to be full most of the time or large enough never to be.
void stress(size_t size, unsigned longest, uint32_t commands, microseconds worker_pause, unsigned seed)
{
	CommandQueue queue;
	queue.reset(size);
	Worker worker(queue, longest, hours(1), worker_pause);
	std::mt19937 random(seed);
	for (uint32_t n = 0; n < commands; n++)
	{
		worker.send(n, random() % 16 == 0);
		const unsigned what = random() % 256;
		if (what < 8)
		{
			queue.drain();
			check(worker.executed.load() == n + 1, "drain returned before every command was executed");
		}
		else if (what < 10)
			std::this_thread::sleep_for(microseconds(random() % 80)); // Lets the worker fall asleep.
	}
	queue.drain();
	check(worker.executed.load() == commands, "commands are missing at the end");
}
}

int main()
{
	stress(64, 8, 60000, microseconds(0), 1);
	stress(64, 24, 60000, microseconds(0), 2);
	stress(4096, 44, 200000, microseconds(0), 3);
	stress(4096, 44, 60000, microseconds(50), 4);

	{
		// One-word commands take two words of the ring each.
		CommandQueue queue;
		queue.reset(4096);
		Worker worker(queue, 1, hours(1));
		uint32_t n = 0;

		worker.send(n++, true);
		check(worker.reaches(n), "a marked command did not wake the worker");

		std::this_thread::sleep_for(milliseconds(50));
		const uint64_t before = queue.get_wakes();
		for (int i = 0; i < 100; i++)
		{
			worker.send(n++, false);
			std::this_thread::sleep_for(microseconds(200)); // Time to fall asleep again, had it woken.
		}
		check(queue.get_wakes() <= before + 1, "a trickle of commands woke the worker again and again");

		for (int i = 0; i < 100; i++)
			worker.send(n++, false);
		check(worker.reaches(CommandQueue::WakeWords / 2), "a full batch did not wake the worker");

		worker.send(n++, false);
		worker.send(n++, true);
		check(worker.reaches(n), "a marked command did not take the unmarked ones before it along");
	}

	{
		// The worker has read the command long before it is done with it.
		CommandQueue queue;
		queue.reset(4096);
		Worker worker(queue, 1, hours(1), milliseconds(60));
		worker.send(0, true);
		std::this_thread::sleep_for(milliseconds(20));
		queue.drain();
		check(worker.executed.load() == 1, "drain returned while a command was being executed");
	}

	{
		// One marked command at a time, sent just as the worker falls asleep, and nothing after it
		// that would make up for a lost wake. The delay seeks that moment: shorter when the last
		// command found the worker asleep, longer when it did not.
		CommandQueue queue;
		queue.reset(4096);
		Worker worker(queue, 1, hours(1));
		unsigned delay = 100;
		uint64_t wakes = queue.get_wakes();
		for (uint32_t n = 0; n < 200000; n++)
		{
			for (volatile unsigned spin = delay + n % 8; spin; spin = spin - 1)
				;
			worker.send(n, true);
			const auto start = steady_clock::now();
			for (unsigned spins = 0; worker.executed.load(std::memory_order_relaxed) != n + 1; spins++)
				if (spins % 1024 == 1023)
					check(steady_clock::now() - start < seconds(5), "a wake was lost");
			const uint64_t now = queue.get_wakes();
			if (now == wakes)
				delay++;
			else if (delay)
				delay--;
			wakes = now;
		}
	}

	{
		CommandQueue queue;
		queue.reset(4096);
		Worker worker(queue, 1, microseconds(500));
		std::this_thread::sleep_for(milliseconds(20));
		check(queue.get_idle_timeouts() > 0, "an idle worker did not say so");
		worker.send(0, false);
		check(worker.reaches(1), "the timeout did not take up a command that woke nobody");
	}

	std::cout << "emu_unit_command_queue_test: PASS" << std::endl;
	return 0;
}
