// SPDX-License-Identifier: MIT

#pragma once

#include "rdp_common.hpp"
#include "rdp_hires_compat_view.hpp"
#include "texture_keying.hpp"
#include "texture_replacement.hpp"
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

// Texture dump for pack authors (ADR-0038). The renderer offers each texture
// its draw-time lookup keyed and no replacement served, once per key, already
// decoded and named; it never touches files. The frontend owns the sink and
// decides where, and whether, anything is written.
namespace RDP
{
struct HiresDumpTexture
{
	// The Rice key the draw-time lookup used: palette CRC << 32 | texture CRC.
	uint64_t checksum64 = 0;
	// The rendering tile's siz << 8 | fmt.
	uint16_t formatsize = 0;
	uint32_t width = 0;
	uint32_t height = 0;
	// Row-major RGBA8, width * height * 4 bytes.
	std::vector<uint8_t> rgba8;
};

class HiresDumpSink
{
public:
	virtual ~HiresDumpSink() = default;
	// Called on the rendering thread. Takes the pixels when it accepts the
	// texture. Returns false when it cannot take more now; the renderer then
	// offers the key again on a later draw.
	virtual bool submit(HiresDumpTexture &texture) = 0;
};

// What the renderer did with the textures it could have offered. submitted,
// unnamed and oversized count keys; the rest count draws, since those keys
// stay eligible and come back.
struct HiresDumpCounters
{
	uint64_t submitted = 0;
	// The sink was full.
	uint64_t deferred = 0;
	// No Rice file name can carry the key (a zero texture CRC).
	uint64_t unnamed = 0;
	// Formats the dump cannot decode, or a CI texture drawn without a TLUT.
	uint64_t unsupported = 0;
	uint64_t oversized = 0;
	// The per-session key limit was reached.
	uint64_t over_limit = 0;
};

namespace detail
{
// Bounds on the dump's memory and I/O. A view larger than this is no TMEM
// texture a pack would key; the key limit bounds the dedup set and the files
// one session can write.
constexpr uint32_t HiresDumpMaxTexels = 1u << 20;
constexpr size_t HiresDumpMaxKeys = size_t(1) << 16;

struct HiresDumpKey
{
	uint64_t checksum64;
	uint16_t formatsize;
	bool operator==(const HiresDumpKey &other) const
	{
		return checksum64 == other.checksum64 && formatsize == other.formatsize;
	}
};

struct HiresDumpKeyHash
{
	size_t operator()(const HiresDumpKey &key) const
	{
		return size_t(key.checksum64 ^ (uint64_t(key.formatsize) * 0x9e3779b97f4a7c15ull));
	}
};

// The Rice/GLideNHQ loose-PNG name the converter parses back to the same key
// (tools/hires_pack_loose_png.py): <ident>#<TEXCRC>#<fmt>#<siz>[#<PALCRC>]_all.png.
// The palette field is present exactly when the key carries a palette CRC, so
// the parsed key (PALCRC << 32 | TEXCRC) equals checksum64. Empty when no name
// can carry the key: the converter rejects a zero texture CRC.
inline std::string hires_dump_file_name(const std::string &ident, uint64_t checksum64, uint16_t formatsize)
{
	const uint32_t texture_crc = uint32_t(checksum64);
	const uint32_t palette_crc = uint32_t(checksum64 >> 32);
	const unsigned fmt = formatsize & 0xffu, siz = formatsize >> 8;
	if (ident.empty() || texture_crc == 0 || fmt > 0xfu || siz > 0xfu)
		return {};
	char tail[48];
	if (palette_crc)
		snprintf(tail, sizeof(tail), "#%08X#%X#%X#%08X_all.png", texture_crc, fmt, siz, palette_crc);
	else
		snprintf(tail, sizeof(tail), "#%08X#%X#%X_all.png", texture_crc, fmt, siz);
	return ident + tail;
}

// RDRAM holds big-endian bytes in host-order 32-bit words.
inline uint8_t hires_dump_rdram_byte(const uint8_t *rdram, size_t rdram_size, uint32_t address)
{
	return wrapped_read_u8(rdram, rdram_size, address ^ 3u);
}

inline uint8_t hires_dump_expand3(uint32_t v)
{
	return uint8_t((v << 5) | (v << 2) | (v >> 1));
}

inline uint8_t hires_dump_expand4(uint32_t v)
{
	return uint8_t((v << 4) | v);
}

inline uint8_t hires_dump_expand5(uint32_t v)
{
	return uint8_t((v << 3) | (v >> 2));
}

inline void hires_dump_store(uint8_t *out, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
	out[0] = r;
	out[1] = g;
	out[2] = b;
	out[3] = a;
}

inline void hires_dump_store_rgba5551(uint8_t *out, uint16_t word)
{
	hires_dump_store(out, hires_dump_expand5((word >> 11) & 31u), hires_dump_expand5((word >> 6) & 31u),
	                 hires_dump_expand5((word >> 1) & 31u), (word & 1u) ? 255 : 0);
}

inline void hires_dump_store_palette(uint8_t *out, const ReplacementPalette &palette, uint32_t index)
{
	const uint16_t word = palette.words[index];
	if (palette.ia16)
		hires_dump_store(out, uint8_t(word >> 8), uint8_t(word >> 8), uint8_t(word >> 8), uint8_t(word));
	else
		hires_dump_store_rgba5551(out, word);
}

// Decodes the view the draw-time key hashed into RGBA8, texel for texel, the
// way the texture unit expands each format: I sets alpha to intensity, IA4 has
// a 1-bit alpha, CI goes through the live TLUT (RGBA16 or IA16 entries; for CI4
// the palette holds the tile's 16-entry bank). Returns false for formats the
// dump does not decode (YUV and the sizes no game keys: RGBA 4/8-bit, IA/I
// 32-bit, CI 16/32-bit) and for CI without a palette.
inline bool decode_hires_dump_rgba8(const uint8_t *rdram, size_t rdram_size, const HiresCompatView &view,
                                    TextureFormat fmt, TextureSize siz, const ReplacementPalette *palette,
                                    std::vector<uint8_t> &rgba8)
{
	if (!rdram || !rdram_size || !view.width || !view.height)
		return false;
	const bool ci = fmt == TextureFormat::CI;
	if (ci && (!palette || palette->count != (siz == TextureSize::Bpp4 ? 16u : 256u)))
		return false;
	const bool supported =
	    (fmt == TextureFormat::RGBA && (siz == TextureSize::Bpp16 || siz == TextureSize::Bpp32)) ||
	    (ci && (siz == TextureSize::Bpp4 || siz == TextureSize::Bpp8)) ||
	    (fmt == TextureFormat::IA && siz != TextureSize::Bpp32) ||
	    (fmt == TextureFormat::I && (siz == TextureSize::Bpp4 || siz == TextureSize::Bpp8));
	if (!supported)
		return false;

	rgba8.resize(size_t(view.width) * view.height * 4);
	auto byte = [&](uint32_t address) { return hires_dump_rdram_byte(rdram, rdram_size, address); };
	for (uint32_t y = 0; y < view.height; y++)
	{
		const uint32_t row = view.address + y * view.row_stride;
		for (uint32_t x = 0; x < view.width; x++)
		{
			uint8_t *out = rgba8.data() + (size_t(y) * view.width + x) * 4;
			switch (siz)
			{
			case TextureSize::Bpp4:
			{
				const uint8_t pair = byte(row + x / 2);
				const uint32_t n = (x & 1) ? (pair & 15u) : (pair >> 4);
				if (ci)
					hires_dump_store_palette(out, *palette, n);
				else if (fmt == TextureFormat::IA)
				{
					const uint8_t i = hires_dump_expand3(n >> 1);
					hires_dump_store(out, i, i, i, (n & 1u) ? 255 : 0);
				}
				else
				{
					const uint8_t i = hires_dump_expand4(n);
					hires_dump_store(out, i, i, i, i);
				}
				break;
			}
			case TextureSize::Bpp8:
			{
				const uint8_t b = byte(row + x);
				if (ci)
					hires_dump_store_palette(out, *palette, b);
				else if (fmt == TextureFormat::IA)
				{
					const uint8_t i = hires_dump_expand4(b >> 4);
					hires_dump_store(out, i, i, i, hires_dump_expand4(b & 15u));
				}
				else
					hires_dump_store(out, b, b, b, b);
				break;
			}
			case TextureSize::Bpp16:
			{
				const uint8_t hi = byte(row + 2 * x), lo = byte(row + 2 * x + 1);
				if (fmt == TextureFormat::IA)
					hires_dump_store(out, hi, hi, hi, lo);
				else
					hires_dump_store_rgba5551(out, uint16_t((hi << 8) | lo));
				break;
			}
			case TextureSize::Bpp32:
				hires_dump_store(out, byte(row + 4 * x), byte(row + 4 * x + 1), byte(row + 4 * x + 2),
				                 byte(row + 4 * x + 3));
				break;
			}
		}
	}
	return true;
}
}
}
