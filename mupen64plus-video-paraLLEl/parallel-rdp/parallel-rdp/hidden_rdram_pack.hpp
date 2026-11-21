// SPDX-License-Identifier: MIT

#pragma once

#include <stddef.h>
#include <stdint.h>

// RDRAM's hidden ("ninth") bits as savestates store them.
//
// The renderer keeps one byte per 16-bit RDRAM halfword, of which only bits
// 1:0 are used: the hidden bits of the halfword's two bytes, which the RDP
// writes as coverage (or as 3, or a copy of the low colour bit) and reads back
// when it blends over memory. Every writer masks to those two bits, so packing
// four halfwords per byte, halfword 0 in bits 1:0, loses nothing.

namespace RDP
{
namespace detail
{
// Packed bytes for `rdram_bytes` of RDRAM: two bits per halfword.
constexpr size_t hidden_rdram_packed_size(size_t rdram_bytes)
{
	return rdram_bytes / 8;
}

// `halfwords` is a multiple of 4.
inline void pack_hidden_rdram(const uint8_t *hidden, size_t halfwords, uint8_t *packed)
{
	for (size_t i = 0; i < halfwords; i += 4)
		packed[i / 4] = uint8_t((hidden[i] & 3u) | ((hidden[i + 1] & 3u) << 2) |
		                        ((hidden[i + 2] & 3u) << 4) | ((hidden[i + 3] & 3u) << 6));
}

// Fills `halfwords` bytes of `hidden` from `packed_size` packed bytes; halfwords
// the packed data does not cover (a state saved with less RDRAM) get 3, the
// value hidden RDRAM has at power-on.
inline void unpack_hidden_rdram(const uint8_t *packed, size_t packed_size, uint8_t *hidden, size_t halfwords)
{
	for (size_t i = 0; i < halfwords; i++)
		hidden[i] = i / 4 < packed_size ? uint8_t((packed[i / 4] >> (2 * (i & 3))) & 3u) : uint8_t(3);
}
}
}
