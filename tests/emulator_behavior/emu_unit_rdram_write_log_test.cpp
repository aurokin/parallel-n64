// SPDX-License-Identifier: MIT
//
// RdramWriteLog (parallel-rdp/rdram_write_log.hpp): the GPU write ranges the
// VI's scanout reuse asks about. Overlap and "since" queries, word widening,
// wrap-around, timeline tags, retirement and the overflow collapse.
#include "rdram_write_log.hpp"
#include <cstdio>
#include <string>

using namespace RDP;

namespace
{
unsigned failures = 0;

void check(bool ok, const std::string &what)
{
	if (!ok)
	{
		fprintf(stderr, "FAIL: %s\n", what.c_str());
		failures++;
	}
}

constexpr uint32_t RDRAM_SIZE = 8u << 20;

void overlap_and_since()
{
	RdramWriteLog log(RDRAM_SIZE);
	const uint64_t start = log.sequence();
	log.record(0x100000, 0x1000);
	check(log.query(0x100000, 0x101000, start).written_since, "a write inside the range is seen");
	check(log.query(0x100fff & ~3u, 0x102000, start).written_since, "a write overlapping the start is seen");
	check(!log.query(0x101000, 0x102000, start).written_since, "a write ending at the range start is not");
	check(!log.query(0x0ff000, 0x100000, start).written_since, "a write starting at the range end is not");

	const uint64_t later = log.query(0, 4, 0).sequence;
	check(later == log.sequence(), "a query reports the current sequence");
	check(!log.query(0x100000, 0x101000, later).written_since, "a write before `since` is not written since");
	check(log.query(0x100000, 0x101000, later).latest_tag != 0, "but it is still in the log");
	log.record(0x100800, 4);
	check(log.query(0x100000, 0x101000, later).written_since, "a write after `since` is");
}

void word_widening()
{
	RdramWriteLog log(RDRAM_SIZE);
	// Byte 0x2001 lives in the host word [0x2000, 0x2004).
	log.record(0x2001, 1);
	check(log.query(0x2000, 0x2004, 0).written_since, "a byte write covers its whole word");
	check(!log.query(0x2004, 0x2008, 0).written_since, "but not the next word");
	log.record(0x3002, 4);
	check(log.query(0x3004, 0x3008, 0).written_since, "a write crossing a word boundary covers both words");
}

void wrap_and_all()
{
	RdramWriteLog log(RDRAM_SIZE);
	log.record(RDRAM_SIZE - 8, 16);
	check(log.query(0, 4, 0).written_since, "a write past the end of RDRAM counts as all of RDRAM");
	RdramWriteLog log2(RDRAM_SIZE);
	log2.record(RDRAM_SIZE + 64, 4);
	check(log2.query(0x400000, 0x400004, 0).written_since, "a write starting past RDRAM counts as all of it");
	RdramWriteLog log3(RDRAM_SIZE);
	log3.record_all();
	check(log3.query(RDRAM_SIZE - 4, RDRAM_SIZE, 0).written_since, "record_all covers the last word");
	check(log3.query(0x1000, 0x1004, 0).latest_tag == 1 && log3.query(0x1000, 0x1004, 0).latest_native_tag == 0,
	      "record_all leaves native RDRAM alone");
	check(log.query(0x1000, 0x1004, 0).latest_native_tag == 1, "a wrapped write does not");
	RdramWriteLog copies(RDRAM_SIZE);
	copies.record_copies(0x1000, 4);
	check(copies.query(0x1000, 0x1004, 0).latest_tag == 1 && copies.query(0x1000, 0x1004, 0).latest_native_tag == 0 &&
	          !copies.query(0x1004, 0x1008, 0).written_since,
	      "record_copies covers its range, and not native RDRAM");
	RdramWriteLog log4(RDRAM_SIZE);
	log4.record(0x1000, 0);
	check(log4.size() == 0, "an empty write is not recorded");
}

void tags_and_retire()
{
	RdramWriteLog log(RDRAM_SIZE);
	log.record(0x1000, 4); // lands with signal 1
	log.signal(1);
	log.record(0x2000, 4); // lands with signal 2
	log.record(0x3000, 4); // also 2
	log.signal(2);
	log.record(0x4000, 4); // 3
	check(log.query(0x1000, 0x1004, 0).latest_tag == 1, "a write before the first signal lands with it");
	check(log.query(0x2000, 0x3004, 0).latest_tag == 2, "writes between signals 1 and 2 land with 2");
	check(log.query(0x4000, 0x4004, 0).latest_tag == 3, "a write after signal 2 lands with 3");
	check(log.query(0x0, 0x5000, 0).latest_tag == 3, "the latest tag of several overlaps is the largest");

	uint64_t completed = 2;
	unsigned asked = 0;
	log.retire([&](uint64_t tag) {
		asked++;
		return tag <= completed;
	});
	check(log.size() == 1, "retire drops the landed writes");
	check(asked == 3, "retire asks once per distinct tag up to the first incomplete one");
	check(log.query(0x1000, 0x3004, 0).latest_tag == 0, "landed writes are gone");
	check(log.query(0x4000, 0x4004, 0).latest_tag == 3, "the incomplete write stays");

	completed = 3;
	log.retire([&](uint64_t tag) { return tag <= completed; });
	check(log.size() == 0, "the last write retires once its signal completes");
}

void overflow_collapses()
{
	RdramWriteLog log(RDRAM_SIZE);
	const uint64_t start = log.sequence();
	for (uint32_t i = 0; i < 5000; i++)
		log.record(0x100000 + 16 * i, 4);
	check(log.size() < 5000, "the log is bounded");
	check(log.query(RDRAM_SIZE - 4, RDRAM_SIZE, start).written_since,
	      "after the collapse every range counts as written");
}
} // namespace

int main()
{
	overlap_and_since();
	word_widening();
	wrap_and_all();
	tags_and_retire();
	overflow_collapses();
	printf("RDRAM write log: %u failures\n", failures);
	return failures ? 1 : 0;
}
