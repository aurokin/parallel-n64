// Hidden RDRAM goes into savestates packed two bits per halfword
// (hidden_rdram_pack.hpp). Packing and unpacking must give back every
// halfword's bits, the first and the last included, and a payload saved with
// less RDRAM must leave the rest at the power-on value 3.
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

	// No payload: everything is 3.
	{
		std::vector<uint8_t> back(64, 0);
		unpack_hidden_rdram(nullptr, 0, back.data(), back.size());
		for (auto b : back)
			assert(b == 3);
	}
	return 0;
}
