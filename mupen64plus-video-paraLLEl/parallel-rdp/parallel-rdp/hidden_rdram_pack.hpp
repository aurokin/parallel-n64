// SPDX-License-Identifier: MIT

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <vector>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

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

// The plain formulation; the reference the fast ones are tested against, and
// what they use for the last few bytes. `halfwords` is a multiple of 4.
inline void pack_hidden_rdram_reference(const uint8_t *hidden, size_t halfwords, uint8_t *packed)
{
	for (size_t i = 0; i < halfwords; i += 4)
		packed[i / 4] = uint8_t((hidden[i] & 3u) | ((hidden[i + 1] & 3u) << 2) |
		                        ((hidden[i + 2] & 3u) << 4) | ((hidden[i + 3] & 3u) << 6));
}

// Fills `halfwords` bytes of `hidden` from `packed_size` packed bytes; halfwords
// the packed data does not cover (a state saved with less RDRAM) get 3, the
// value hidden RDRAM has at power-on.
inline void unpack_hidden_rdram_reference(const uint8_t *packed, size_t packed_size, uint8_t *hidden, size_t halfwords)
{
	for (size_t i = 0; i < halfwords; i++)
		hidden[i] = i / 4 < packed_size ? uint8_t((packed[i / 4] >> (2 * (i & 3))) & 3u) : uint8_t(3);
}

// Eight halfwords (bytes b0..b7, little-endian in `v`) to two packed bytes:
// fold b(2k+1) onto b(2k) two bits up, then each pair onto the one below it
// four bits up; packed byte 0 ends in bits 7:0, byte 1 in bits 39:32.
inline uint64_t pack_hidden_word(uint64_t v)
{
	v &= UINT64_C(0x0303030303030303);
	v = (v | (v >> 6)) & UINT64_C(0x000F000F000F000F);
	return (v | (v >> 12)) & UINT64_C(0x000000FF000000FF);
}

// The inverse: packed bytes in bits 7:0 and 39:32 to eight halfwords.
inline uint64_t unpack_hidden_word(uint64_t v)
{
	v = (v | (v << 12)) & UINT64_C(0x000F000F000F000F);
	return (v | (v << 6)) & UINT64_C(0x0303030303030303);
}

// Byte 0 in bits 7:0 on every host (one load or store, swapped on big-endian).
inline uint64_t load_le64(const uint8_t *p)
{
	uint64_t v;
	memcpy(&v, p, 8);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	v = __builtin_bswap64(v);
#endif
	return v;
}

inline void store_le64(uint8_t *p, uint64_t v)
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	v = __builtin_bswap64(v);
#endif
	memcpy(p, &v, 8);
}

// Portable fast path, eight halfwords per step.
inline void pack_hidden_rdram_wide(const uint8_t *hidden, size_t halfwords, uint8_t *packed)
{
	size_t i = 0;
	for (; i + 8 <= halfwords; i += 8)
	{
		uint64_t v = pack_hidden_word(load_le64(hidden + i));
		packed[i / 4] = uint8_t(v);
		packed[i / 4 + 1] = uint8_t(v >> 32);
	}
	pack_hidden_rdram_reference(hidden + i, halfwords - i, packed + i / 4);
}

inline void unpack_hidden_rdram_wide(const uint8_t *packed, size_t packed_size, uint8_t *hidden, size_t halfwords)
{
	size_t covered = halfwords < 4 * packed_size ? halfwords : 4 * packed_size;
	size_t i = 0;
	for (; i + 8 <= covered; i += 8)
		store_le64(hidden + i, unpack_hidden_word(uint64_t(packed[i / 4]) | (uint64_t(packed[i / 4 + 1]) << 32)));
	unpack_hidden_rdram_reference(packed + i / 4, packed_size - i / 4, hidden + i, halfwords - i);
}

#if defined(__SSE2__) || defined(_M_X64)
// The same folds on two 64-bit lanes at a time, 32 halfwords per step.
inline void pack_hidden_rdram_sse2(const uint8_t *hidden, size_t halfwords, uint8_t *packed)
{
	const __m128i two_bits = _mm_set1_epi8(3);
	const __m128i nibbles = _mm_set1_epi32(0x000F000F);
	const __m128i bytes = _mm_set1_epi32(0x000000FF);
	size_t i = 0;
	for (; i + 32 <= halfwords; i += 32)
	{
		__m128i a = _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i *>(hidden + i)), two_bits);
		__m128i b = _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i *>(hidden + i + 16)), two_bits);
		a = _mm_and_si128(_mm_or_si128(a, _mm_srli_epi64(a, 6)), nibbles);
		b = _mm_and_si128(_mm_or_si128(b, _mm_srli_epi64(b, 6)), nibbles);
		a = _mm_and_si128(_mm_or_si128(a, _mm_srli_epi64(a, 12)), bytes);
		b = _mm_and_si128(_mm_or_si128(b, _mm_srli_epi64(b, 12)), bytes);
		// Each 32-bit lane now holds one packed byte: narrow 8 lanes to 8 bytes.
		__m128i words = _mm_packs_epi32(a, b);
		_mm_storel_epi64(reinterpret_cast<__m128i *>(packed + i / 4), _mm_packus_epi16(words, words));
	}
	pack_hidden_rdram_wide(hidden + i, halfwords - i, packed + i / 4);
}

inline void unpack_hidden_rdram_sse2(const uint8_t *packed, size_t packed_size, uint8_t *hidden, size_t halfwords)
{
	const __m128i zero = _mm_setzero_si128();
	const __m128i nibbles = _mm_set1_epi32(0x000F000F);
	const __m128i two_bits = _mm_set1_epi8(3);
	size_t covered = halfwords < 4 * packed_size ? halfwords : 4 * packed_size;
	size_t i = 0;
	for (; i + 16 <= covered; i += 16)
	{
		int four;
		memcpy(&four, packed + i / 4, 4);
		// One packed byte per 32-bit lane, then the wide-word spreads per 64-bit lane.
		__m128i v = _mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128(four), zero), zero);
		v = _mm_and_si128(_mm_or_si128(v, _mm_slli_epi64(v, 12)), nibbles);
		v = _mm_and_si128(_mm_or_si128(v, _mm_slli_epi64(v, 6)), two_bits);
		_mm_storeu_si128(reinterpret_cast<__m128i *>(hidden + i), v);
	}
	unpack_hidden_rdram_wide(packed + i / 4, packed_size - i / 4, hidden + i, halfwords - i);
}
#endif

// What the renderer uses: SSE2 where the target has it, else the wide-word path.
inline void pack_hidden_rdram(const uint8_t *hidden, size_t halfwords, uint8_t *packed)
{
#if defined(__SSE2__) || defined(_M_X64)
	pack_hidden_rdram_sse2(hidden, halfwords, packed);
#else
	pack_hidden_rdram_wide(hidden, halfwords, packed);
#endif
}

inline void unpack_hidden_rdram(const uint8_t *packed, size_t packed_size, uint8_t *hidden, size_t halfwords)
{
#if defined(__SSE2__) || defined(_M_X64)
	unpack_hidden_rdram_sse2(packed, packed_size, hidden, halfwords);
#else
	unpack_hidden_rdram_wide(packed, packed_size, hidden, halfwords);
#endif
}

// The last packed hidden RDRAM a savestate read back, or what the last load
// wrote, for its first packed.size() * 4 halfwords. It stands for hidden RDRAM
// while the renderer has made no submission that can write it since
// (`writes`, the renderer's count), so a save can reuse it instead of a GPU
// readback. A power-on (or anything else that writes hidden RDRAM outside a
// renderer submission) invalidates it.
struct HiddenReadbackCache
{
	std::vector<uint8_t> packed;
	uint64_t writes = 0;
	bool valid = false;

	// Copies the first halfwords / 4 packed bytes into `out` if they are current.
	bool lookup(uint64_t current_writes, size_t halfwords, uint8_t *out) const
	{
		if (!valid || writes != current_writes || packed.size() < halfwords / 4)
			return false;
		memcpy(out, packed.data(), halfwords / 4);
		return true;
	}

	// `bytes` packed bytes as hidden RDRAM now holds them, padded with 0xFF
	// (3s) to `total` bytes.
	void store(uint64_t current_writes, const uint8_t *data, size_t bytes, size_t total)
	{
		packed.assign(total, 0xff);
		if (data)
			memcpy(packed.data(), data, bytes < total ? bytes : total);
		writes = current_writes;
		valid = true;
	}

	void invalidate() { valid = false; }
};
}
}
