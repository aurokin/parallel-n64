// Hidden RDRAM goes into savestates packed two bits per halfword
// (hidden_rdram_pack.hpp). Packing and unpacking must give back every
// halfword's bits, the first and the last included, a payload saved with less
// RDRAM must leave the rest at the power-on value 3, and the fast
// formulations (wide-word, SSE2) must give the plain one's bytes exactly.
#include "hidden_rdram_pack.hpp"

#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <vector>

using namespace RDP::detail;

namespace
{
// The renderer's layout: one byte per halfword, values 0..3.
std::vector<uint8_t> pattern(size_t halfwords, unsigned kind)
{
	std::vector<uint8_t> hidden(halfwords);
	uint32_t x = 0x12345678u;
	for (size_t i = 0; i < halfwords; i++)
	{
		x = x * 1664525u + 1013904223u;
		switch (kind)
		{
		case 0: hidden[i] = 3; break;                       // power-on
		case 1: hidden[i] = uint8_t(i & 3); break;          // every value in every lane
		case 2: hidden[i] = uint8_t(x >> 30); break;        // pseudo-random
		default: hidden[i] = i + 1 == halfwords || i == 0 ? 1 : 3; break; // only the ends differ
		}
	}
	return hidden;
}
}

int main()
{
	const size_t rdram_8mb = 8u << 20, rdram_4mb = 4u << 20;
	assert(hidden_rdram_packed_size(rdram_8mb) == 1u << 20);
	assert(hidden_rdram_packed_size(rdram_4mb) == 512u << 10);

	const size_t halfwords = rdram_8mb / 2;
	for (unsigned kind = 0; kind < 4; kind++)
	{
		auto hidden = pattern(halfwords, kind);
		std::vector<uint8_t> packed(hidden_rdram_packed_size(rdram_8mb), 0xa5);
		pack_hidden_rdram(hidden.data(), halfwords, packed.data());
		std::vector<uint8_t> back(halfwords, 0xee);
		unpack_hidden_rdram(packed.data(), packed.size(), back.data(), halfwords);
		assert(back == hidden);
		if (kind == 0)
			for (auto b : packed)
				assert(b == 0xff);
	}

	// Lane order: halfword 0 in bits 1:0, halfword 3 in bits 7:6.
	{
		const uint8_t hidden[4] = { 1, 2, 3, 0 };
		uint8_t packed = 0;
		pack_hidden_rdram(hidden, 4, &packed);
		assert(packed == (1 | 2 << 2 | 3 << 4 | 0 << 6));
	}

	// A 4 MiB state into 8 MiB hidden RDRAM: the upper half is power-on 3s.
	{
		auto hidden = pattern(rdram_4mb / 2, 2);
		std::vector<uint8_t> packed(hidden_rdram_packed_size(rdram_4mb));
		pack_hidden_rdram(hidden.data(), hidden.size(), packed.data());
		std::vector<uint8_t> back(halfwords, 0);
		unpack_hidden_rdram(packed.data(), packed.size(), back.data(), halfwords);
		for (size_t i = 0; i < halfwords; i++)
			assert(back[i] == (i < hidden.size() ? hidden[i] : 3));
	}

	// The fast formulations give the reference's bytes: random hidden bytes
	// (only bits 1:0 matter; the rest must be ignored) at every length up to a
	// few SSE2 steps past one, so every tail is covered, and at full size; and
	// back, for packed payloads shorter than, equal to and longer than the
	// halfwords to fill.
	{
		uint32_t x = 0x9E3779B9u;
		auto next = [&x]() { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x; };
		std::vector<size_t> lengths;
		for (size_t n = 0; n <= 160; n += 4)
			lengths.push_back(n);
		lengths.push_back(4096 + 28);
		lengths.push_back(halfwords);
		for (size_t n : lengths)
		{
			std::vector<uint8_t> hidden(n);
			for (auto &b : hidden)
				b = uint8_t(next());
			std::vector<uint8_t> ref(n / 4 + 1, 0xa5), fast(n / 4 + 1, 0xa5), wide(n / 4 + 1, 0xa5);
			pack_hidden_rdram_reference(hidden.data(), n, ref.data());
			pack_hidden_rdram(hidden.data(), n, fast.data());
			pack_hidden_rdram_wide(hidden.data(), n, wide.data());
			assert(fast == ref && wide == ref);   // including the untouched byte after
#if defined(__SSE2__) || defined(_M_X64)
			std::vector<uint8_t> sse2(n / 4 + 1, 0xa5);
			pack_hidden_rdram_sse2(hidden.data(), n, sse2.data());
			assert(sse2 == ref);
#endif
			for (size_t packed_size : { n / 4, n / 4 > 3 ? n / 4 - 3 : size_t(0), n / 4 + 1 })
			{
				for (size_t fill : { n, n > 5 ? n - 5 : size_t(0) })
				{
					std::vector<uint8_t> back_ref(fill + 1, 0xee), back_fast(fill + 1, 0xee), back_wide(fill + 1, 0xee);
					unpack_hidden_rdram_reference(ref.data(), packed_size, back_ref.data(), fill);
					unpack_hidden_rdram(ref.data(), packed_size, back_fast.data(), fill);
					unpack_hidden_rdram_wide(ref.data(), packed_size, back_wide.data(), fill);
					assert(back_fast == back_ref && back_wide == back_ref);
#if defined(__SSE2__) || defined(_M_X64)
					std::vector<uint8_t> back_sse2(fill + 1, 0xee);
					unpack_hidden_rdram_sse2(ref.data(), packed_size, back_sse2.data(), fill);
					assert(back_sse2 == back_ref);
#endif
				}
			}
		}
	}

	// The readback cache stands for hidden RDRAM only while the renderer's
	// count of hidden-writing submissions is unchanged.
	{
		HiddenReadbackCache cache;
		uint8_t out[8] = {}, data[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
		assert(!cache.lookup(0, 32, out));                 // nothing read back yet
		cache.store(7, data, 8, 8);                        // a readback at count 7
		assert(cache.lookup(7, 32, out) && memcmp(out, data, 8) == 0);
		assert(cache.lookup(7, 16, out) && memcmp(out, data, 4) == 0);   // fewer halfwords: a prefix
		assert(!cache.lookup(7, 36, out));                 // more than it holds
		assert(!cache.lookup(8, 32, out));                 // the renderer has rendered since
		cache.invalidate();                                 // a power-on
		assert(!cache.lookup(7, 32, out));
		cache.store(9, data, 3, 8);                        // a load of a shorter payload
		assert(cache.lookup(9, 32, out));
		assert(out[2] == 3 && out[3] == 0xff && out[7] == 0xff);
		cache.store(9, nullptr, 0, 8);                     // a load without PRHR: all 3s
		assert(cache.lookup(9, 32, out) && out[0] == 0xff && out[7] == 0xff);
	}

	// No payload: everything is 3.
	{
		std::vector<uint8_t> back(64, 0);
		unpack_hidden_rdram(nullptr, 0, back.data(), back.size());
		for (auto b : back)
			assert(b == 3);
	}
	return 0;
}
