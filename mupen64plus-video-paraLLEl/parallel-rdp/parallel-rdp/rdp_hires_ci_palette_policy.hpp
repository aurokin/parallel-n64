// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "rdp_common.hpp"
#include "texture_keying.hpp"

namespace RDP
{
namespace detail
{
inline uint32_t compute_hires_ci_palette_entry_count(TextureSize size,
                                                     const uint8_t *cpu_rdram,
                                                     size_t rdram_size,
                                                     uint32_t src_base_addr,
                                                     uint32_t key_width_pixels,
                                                     uint32_t key_height_pixels,
                                                     uint32_t row_stride_bytes)
{
	if (!cpu_rdram || rdram_size == 0)
		return 0;

	if (size == TextureSize::Bpp8)
	{
		const uint32_t cimax = compute_ci8_max_index(cpu_rdram, rdram_size, src_base_addr,
		                                              key_width_pixels, key_height_pixels, row_stride_bytes);
		return std::min<uint32_t>(cimax + 1, 256u);
	}

	if (size == TextureSize::Bpp4)
	{
		const uint32_t cimax = compute_ci4_max_index(cpu_rdram, rdram_size, src_base_addr,
		                                              key_width_pixels, key_height_pixels, row_stride_bytes);
		return std::min<uint32_t>(cimax + 1, 16u);
	}

	return 0;
}

inline uint32_t compute_hires_ci_palette_crc_for_entries(HiresCI4PaletteKeys ci4_keys,
                                                         TextureSize size,
                                                         uint32_t palette,
                                                         const uint8_t *tlut_shadow,
                                                         size_t tlut_shadow_size,
                                                         bool tlut_shadow_valid,
                                                         uint32_t entries)
{
	if (!tlut_shadow_valid || !tlut_shadow || tlut_shadow_size < 512)
		return 0;

	if (size == TextureSize::Bpp8)
	{
		entries = std::min<uint32_t>(entries, 256u);
		if (entries == 0)
			return 0;
		return rice_crc32_wrapped(tlut_shadow, tlut_shadow_size, 0, entries, 1, 2, 512);
	}

	if (size == TextureSize::Bpp4)
	{
		entries = std::min<uint32_t>(entries, 16u);
		if (entries == 0)
			return 0;
		const uint32_t bank = std::min<uint32_t>(palette, 15u);
		if (ci4_keys == HiresCI4PaletteKeys::Alternative)
		{
			static const uint8_t past_the_palettes[32] = {};
			return bank < 8 ? rice_crc32_wrapped(tlut_shadow, tlut_shadow_size, bank * 64, entries, 1, 2, 32) :
			                  rice_crc32_wrapped(past_the_palettes, sizeof(past_the_palettes), 0, entries, 1, 2, 32);
		}
		return rice_crc32_wrapped(tlut_shadow, tlut_shadow_size, bank * 32, entries, 1, 2, 32);
	}

	return 0;
}

// Whether a checksum64 found under `entries` entries of a palette no longer
// names the palette in tlut_shadow. 0 entries: the key covers no palette.
inline bool hires_palette_key_is_stale(HiresCI4PaletteKeys ci4_keys, uint64_t checksum64, uint16_t formatsize, uint32_t entries,
                                       uint32_t ci4_bank, const uint8_t *tlut_shadow,
                                       size_t tlut_shadow_size, bool tlut_shadow_valid)
{
	if (entries == 0)
		return false;
	return uint32_t(checksum64 >> 32) != compute_hires_ci_palette_crc_for_entries(
			ci4_keys, TextureSize(formatsize >> 8), ci4_bank, tlut_shadow, tlut_shadow_size, tlut_shadow_valid, entries);
}
}
}
