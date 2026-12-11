// SPDX-License-Identifier: MIT
#ifndef PARALLEL_RDP_RDRAM_ACCESS_HPP
#define PARALLEL_RDP_RDRAM_ACCESS_HPP

#include <cstdint>

namespace RDP
{
namespace detail
{
// RDRAM a command may read or write once the renderer has accepted it. The
// emulation thread works this out as each command is handed over, so that
// later RDRAM writers can be ordered against it (ri/rdram_guard.h). Spans may
// cover more than the renderer touches; a span that is too large only costs
// waiting time, while one that is too small would let host timing leak into
// emulated state.
constexpr uint32_t RdramAccessAll = 0x800000;

struct RdramSpan
{
	uint32_t address;
	uint32_t length;
};

// The bytes LoadBlock (0x33), LoadTile (0x34) and LoadTLUT (0x30) read: one
// contiguous span from the first to the last texel, inner row padding
// included, as Renderer::load_tile marks pages for its copied-RDRAM path.
// Loads the renderer skips read nothing. 4-bit loads are counted as 8-bit.
inline RdramSpan texture_load_span(unsigned op, uint32_t w0, uint32_t w1,
                                   uint32_t tex_addr, uint32_t tex_width, uint32_t tex_size)
{
	const uint32_t slo = (w0 >> 12) & 0xfff, tlo = w0 & 0xfff;
	const uint32_t shi = (w1 >> 12) & 0xfff, thi = w1 & 0xfff;
	uint32_t pixel_count, offset_pixels;

	if (op == 0x33)
	{
		pixel_count = (shi - slo + 1) & 0xfff;
		if (!pixel_count || pixel_count > 2048)
			return RdramSpan{ 0, 0 };
		offset_pixels = slo + tex_width * tlo;
	}
	else
	{
		if ((thi >> 2) < (tlo >> 2))
			return RdramSpan{ 0, 0 };
		const uint32_t max_x = ((shi >> 2) - (slo >> 2)) & 0xfff;
		if (((max_x + 1) & 0xfff) == 0)
			return RdramSpan{ 0, 0 };
		const uint32_t max_y = (thi >> 2) - (tlo >> 2);
		pixel_count = max_y * tex_width + max_x + 1;
		offset_pixels = (slo >> 2) + tex_width * (tlo >> 2);
	}

	const unsigned shift = tex_size ? tex_size - 1 : 0;
	const uint64_t first = uint64_t(tex_addr) + (uint64_t(offset_pixels) << shift);
	const uint64_t last = first + (uint64_t(pixel_count) << shift);
	const uint64_t start = first & ~uint64_t(7);
	const uint64_t end = (last + 7) & ~uint64_t(7);
	if (end - start >= RdramAccessAll)
		return RdramSpan{ 0, RdramAccessAll };
	return RdramSpan{ uint32_t(start), uint32_t(end - start) };
}

// Rows [0, bottom) of an image `width` pixels wide whose rows are `stride`
// bytes, where bottom is the scissor's lower edge (10.2). The renderer reads
// and writes back the colour and depth images over its deduced height, which
// the scissor bounds.
inline RdramSpan image_span(uint32_t address, uint32_t stride, uint32_t scissor_yhi)
{
	const uint64_t rows = (uint64_t(scissor_yhi) + 3) >> 2;
	const uint64_t length = rows * stride;
	if (!length)
		return RdramSpan{ 0, 0 };
	if (length >= RdramAccessAll)
		return RdramSpan{ 0, RdramAccessAll };
	return RdramSpan{ address & ~7u, uint32_t((length + (address & 7) + 7) & ~uint64_t(7)) };
}

// paraLLEl-RDP stores an I4 colour image one byte a pixel, as I8.
inline uint32_t color_stride(uint32_t width, uint32_t size)
{
	return size ? width << (size - 1) : width;
}

// Follows the commands that decide which RDRAM later commands access. State
// it has not seen (after power-on, or a savestate without renderer registers)
// is unknown, and a command that depends on it marks all of RDRAM.
class RdramAccessTracker
{
public:
	// `mark(address, length, output)` receives every span, `output` set for
	// spans the command may write; `generation` is the guard's retire count,
	// so image spans are marked again once retired.
	template <typename Mark>
	void observe(const uint32_t *words, uint32_t generation, Mark &&mark)
	{
		const uint32_t w0 = words[0], w1 = words[1];
		const unsigned op = (w0 >> 24) & 63;
		switch (op)
		{
		case 0x3d: // SetTextureImage
			tex_addr = w1 & 0xffffff;
			tex_width = (w0 & 0x3ff) + 1;
			tex_size = (w0 >> 19) & 3;
			known |= KnownTexture;
			break;

		case 0x3f: // SetColorImage
			color_addr = w1 & 0xffffff;
			color_width = (w0 & 0x3ff) + 1;
			color_size = (w0 >> 19) & 3;
			known |= KnownColor;
			images_marked = false;
			break;

		case 0x3e: // SetMaskImage
			depth_addr = w1 & 0xffffff;
			known |= KnownDepth;
			images_marked = false;
			break;

		case 0x2d: // SetScissor
			scissor_yhi = w1 & 0xfff;
			known |= KnownScissor;
			images_marked = false;
			break;

		case 0x2f: // SetOtherModes: Z compare or Z update
			depth_used = (w1 & 0x30) != 0;
			known |= KnownModes;
			images_marked = false;
			break;

		case 0x30: case 0x33: case 0x34: // LoadTLUT, LoadBlock, LoadTile
			if (!(known & KnownTexture))
				mark(0u, RdramAccessAll, false);
			else
			{
				const RdramSpan span = texture_load_span(op, w0, w1, tex_addr, tex_width, tex_size);
				if (span.length)
					mark(span.address, span.length, false);
			}
			break;

		case 0x08: case 0x09: case 0x0a: case 0x0b: // triangles
		case 0x0c: case 0x0d: case 0x0e: case 0x0f:
		case 0x24: case 0x25: case 0x36: // rectangles
			if (!images_marked || marked_generation != generation)
			{
				mark_images(mark);
				images_marked = true;
				marked_generation = generation;
			}
			break;

		default:
			break;
		}
	}

	void forget()
	{
		known = 0;
		images_marked = false;
	}

	// Takes the texture image, framebuffer, scissor and depth modes from a
	// PRRG register payload (CommandProcessor::transfer_live_state order).
	void restore(const uint8_t *payload)
	{
		auto slot = [payload](unsigned index) {
			const uint8_t *p = payload + 4 * index;
			return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
		};
		scissor_yhi = slot(3);
		depth_used = (slot(32) & 3) != 0; // depth test, depth update
		tex_addr = slot(35);
		tex_width = slot(36);
		tex_size = slot(38);
		color_addr = slot(39);
		depth_addr = slot(40);
		color_width = slot(41);
		static const uint32_t fb_size[] = { 0, 1, 2, 2, 3 }; // FBFormat I4..RGBA8888
		const uint32_t fmt = slot(43);
		color_size = fmt < 5 ? fb_size[fmt] : 3;
		known = KnownTexture | KnownColor | KnownDepth | KnownScissor | KnownModes;
		images_marked = false;
	}

private:
	enum : unsigned
	{
		KnownTexture = 1, KnownColor = 2, KnownDepth = 4, KnownScissor = 8, KnownModes = 16
	};

	template <typename Mark>
	void mark_images(Mark &mark)
	{
		const bool depth = !(known & KnownModes) || depth_used;
		if (!(known & KnownScissor) || !(known & KnownColor) || (depth && !(known & KnownDepth)))
		{
			mark(0u, RdramAccessAll, true);
			return;
		}
		RdramSpan span = image_span(color_addr, color_stride(color_width, color_size), scissor_yhi);
		if (span.length)
			mark(span.address, span.length, true);
		if (depth)
		{
			span = image_span(depth_addr, color_width * 2, scissor_yhi);
			if (span.length)
				mark(span.address, span.length, true);
		}
	}

	unsigned known = 0;
	uint32_t tex_addr = 0, tex_width = 0, tex_size = 0;
	uint32_t color_addr = 0, color_width = 0, color_size = 0;
	uint32_t depth_addr = 0;
	uint32_t scissor_yhi = 0;
	bool depth_used = false;
	bool images_marked = false;
	uint32_t marked_generation = 0;
};
}
}

#endif
