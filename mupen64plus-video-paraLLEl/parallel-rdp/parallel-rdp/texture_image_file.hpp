// SPDX-License-Identifier: MIT
#pragma once

// Decodes the picture files of texture packs to RGBA8: PNG in every form the
// format has, the uncompressed BMPs of old Rice packs, and the DDS and JPEG
// files of Project64 packs. The files come from strangers: sizes are checked
// against what the file can hold before anything is allocated, and a file with
// a fault is refused as a whole.

#include "texture_jpeg_file.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>
#include <zlib.h>

namespace RDP
{
namespace detail
{
// What a file is by its content; names in packs are sometimes wrong.
enum class ImageFileFormat { Png, Bmp, Dds, Jpeg };

struct ImageFileInfo
{
	ImageFileFormat format = ImageFileFormat::Png;
	uint32_t width = 0, height = 0;
	// One palette index per texel (a Rice "_ci.bmp"), not a colour.
	bool indexed = false;
};

constexpr uint32_t IMAGE_FILE_MAX_SIDE = 16384;
constexpr uint64_t IMAGE_FILE_MAX_PIXELS = 1ull << 26;
// What read_image_file_info() needs from the start of a file, but for a JPEG,
// whose size can stand anywhere.
constexpr size_t IMAGE_FILE_HEADER_BYTES = 128;

inline uint32_t image_file_be32(const uint8_t *p)
{
	return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

inline uint32_t image_file_le32(const uint8_t *p)
{
	return uint32_t(p[3]) << 24 | uint32_t(p[2]) << 16 | uint32_t(p[1]) << 8 | p[0];
}

inline bool image_file_size_ok(uint32_t width, uint32_t height)
{
	return width && height && width <= IMAGE_FILE_MAX_SIDE && height <= IMAGE_FILE_MAX_SIDE &&
	       uint64_t(width) * height <= IMAGE_FILE_MAX_PIXELS;
}

struct PngHeader
{
	uint32_t width = 0, height = 0;
	unsigned depth = 0, colour = 0, channels = 0;
	bool interlaced = false;
};

inline bool read_png_header(const uint8_t *data, size_t size, PngHeader &out)
{
	static const uint8_t start[16] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R' };
	if (size < 33 || memcmp(data, start, sizeof(start)) != 0)
		return false;
	out.width = image_file_be32(data + 16);
	out.height = image_file_be32(data + 20);
	out.depth = data[24];
	out.colour = data[25];
	out.interlaced = data[28] == 1;
	if (!image_file_size_ok(out.width, out.height) || data[26] != 0 || data[27] != 0 || data[28] > 1)
		return false;
	const unsigned d = out.depth;
	switch (out.colour)
	{
	case 0: out.channels = 1; return d == 1 || d == 2 || d == 4 || d == 8 || d == 16;
	case 2: out.channels = 3; return d == 8 || d == 16;
	case 3: out.channels = 1; return d == 1 || d == 2 || d == 4 || d == 8;
	case 4: out.channels = 2; return d == 8 || d == 16;
	case 6: out.channels = 4; return d == 8 || d == 16;
	default: return false;
	}
}

struct BmpHeader
{
	uint32_t width = 0, height = 0, pixels = 0;
	unsigned bits = 0;
	bool bottom_up = true;
};

inline bool read_bmp_header(const uint8_t *data, size_t size, BmpHeader &out)
{
	if (size < 54 || data[0] != 'B' || data[1] != 'M')
		return false;
	const uint32_t info_size = image_file_le32(data + 14);
	const int64_t height = int32_t(image_file_le32(data + 22));
	out.pixels = image_file_le32(data + 10);
	out.width = image_file_le32(data + 18);
	out.height = uint32_t(height < 0 ? -height : height);
	out.bottom_up = height > 0;
	out.bits = unsigned(data[28]) | unsigned(data[29]) << 8;
	const bool one_plane = data[26] == 1 && data[27] == 0, uncompressed = image_file_le32(data + 30) == 0;
	return info_size >= 40 && uint64_t(out.pixels) >= 14 + uint64_t(info_size) && one_plane && uncompressed &&
	       (out.bits == 4 || out.bits == 8 || out.bits == 24 || out.bits == 32) &&
	       image_file_size_ok(out.width, out.height);
}

// The largest picture of a DDS file: DXT1, DXT3, DXT5 or 32-bit colour.
struct DdsHeader
{
	uint32_t width = 0, height = 0, pitch = 0;
	unsigned dxt = 0;
	uint32_t masks[4] = {};
};

inline bool read_dds_header(const uint8_t *data, size_t size, DdsHeader &out)
{
	if (size < 128 || memcmp(data, "DDS ", 4) != 0 || image_file_le32(data + 4) != 124)
		return false;
	out.height = image_file_le32(data + 12);
	out.width = image_file_le32(data + 16);
	if (!image_file_size_ok(out.width, out.height))
		return false;
	const uint32_t flags = image_file_le32(data + 80);
	if (flags & 4)
	{
		out.dxt = memcmp(data + 84, "DXT", 3) == 0 ? data[87] - unsigned('0') : 0;
		return out.dxt == 1 || out.dxt == 3 || out.dxt == 5;
	}
	if (!(flags & 0x40) || image_file_le32(data + 88) != 32)
		return false;
	for (unsigned i = 0; i < 4; i++)
		out.masks[i] = i < 3 || (flags & 1) ? image_file_le32(data + 92 + 4 * i) : 0;
	const uint32_t given = image_file_le32(data + 8) & 8 ? image_file_le32(data + 20) : 0;
	out.pitch = given ? given : out.width * 4;
	return out.pitch >= out.width * 4;
}

// From the first IMAGE_FILE_HEADER_BYTES of a file, or all of a shorter one.
inline bool read_image_file_info(const uint8_t *data, size_t size, ImageFileInfo &out)
{
	PngHeader png;
	BmpHeader bmp;
	if (read_png_header(data, size, png))
	{
		out.width = png.width;
		out.height = png.height;
		out.format = ImageFileFormat::Png;
		out.indexed = false;
		return true;
	}
	if (read_bmp_header(data, size, bmp))
	{
		out.width = bmp.width;
		out.height = bmp.height;
		out.format = ImageFileFormat::Bmp;
		out.indexed = bmp.bits <= 8;
		return true;
	}
	DdsHeader dds;
	if (read_dds_header(data, size, dds))
	{
		out.width = dds.width;
		out.height = dds.height;
		out.format = ImageFileFormat::Dds;
		out.indexed = false;
		return true;
	}
	if (JpegDecoder::read_size(data, size, out.width, out.height))
	{
		out.format = ImageFileFormat::Jpeg;
		out.indexed = false;
		return true;
	}
	return false;
}

inline uint8_t png_paeth(int a, int b, int c)
{
	const int p = b - c, q = a - c;
	const int pa = p < 0 ? -p : p, pb = q < 0 ? -q : q, pc = p + q < 0 ? -(p + q) : p + q;
	return uint8_t(pa <= pb && pa <= pc ? a : pb <= pc ? b : c);
}

// Undoes one row's filter in place. `above` is the previous row or null.
inline bool png_unfilter(unsigned filter, uint8_t *row, const uint8_t *above, size_t bytes, size_t bpp)
{
	switch (filter)
	{
	case 0:
		return true;
	case 1:
		for (size_t i = bpp; i < bytes; i++)
			row[i] = uint8_t(row[i] + row[i - bpp]);
		return true;
	case 2:
		for (size_t i = 0; above && i < bytes; i++)
			row[i] = uint8_t(row[i] + above[i]);
		return true;
	case 3:
		for (size_t i = 0; i < bytes; i++)
			row[i] = uint8_t(row[i] + (((i >= bpp ? row[i - bpp] : 0) + (above ? above[i] : 0)) >> 1));
		return true;
	case 4:
		for (size_t i = 0; i < bytes; i++)
		{
			const int left = i >= bpp ? row[i - bpp] : 0, up = above ? above[i] : 0;
			const int corner = above && i >= bpp ? above[i - bpp] : 0;
			row[i] = uint8_t(row[i] + png_paeth(left, up, corner));
		}
		return true;
	default:
		return false;
	}
}

class PngDecoder
{
public:
	// `rgba` gets width x height x 4 bytes, rows from the top.
	static bool decode(const uint8_t *data, size_t size, PngHeader &header, std::vector<uint8_t> &rgba)
	{
		PngDecoder decoder;
		if (!read_png_header(data, size, decoder.header) || !decoder.read_chunks(data, size) || !decoder.inflate_rows())
			return false;
		header = decoder.header;
		return decoder.expand(rgba);
	}

private:
	struct Pass { uint32_t x0, y0, dx, dy, width, height; size_t row_bytes; };

	PngHeader header;
	std::vector<std::pair<const uint8_t *, uint32_t>> parts;
	uint64_t compressed = 0;
	uint8_t palette[256][4];
	unsigned palette_size = 0;
	bool has_key = false;
	uint16_t key[3] = {};
	std::vector<Pass> passes;
	std::vector<uint8_t> raw;

	bool read_chunks(const uint8_t *data, size_t size)
	{
		for (unsigned i = 0; i < 256; i++)
		{
			palette[i][0] = palette[i][1] = palette[i][2] = 0;
			palette[i][3] = 255;
		}
		size_t at = 33;
		while (size - at >= 12)
		{
			const uint32_t length = image_file_be32(data + at);
			const uint8_t *type = data + at + 4, *body = data + at + 8;
			if (length > size - at - 12)
				return false;
			if (memcmp(type, "IEND", 4) == 0)
				break;
			if (memcmp(type, "IDAT", 4) == 0)
			{
				parts.push_back({ body, length });
				compressed += length;
			}
			else if (memcmp(type, "PLTE", 4) == 0)
			{
				if (length == 0 || length % 3 || length > 768)
					return false;
				palette_size = length / 3;
				for (unsigned i = 0; i < palette_size; i++)
					memcpy(palette[i], body + 3 * i, 3);
			}
			else if (memcmp(type, "tRNS", 4) == 0)
			{
				if (header.colour == 3)
				{
					if (length > 256)
						return false;
					for (unsigned i = 0; i < length; i++)
						palette[i][3] = body[i];
				}
				else if ((header.colour == 0 && length == 2) || (header.colour == 2 && length == 6))
				{
					has_key = true;
					for (unsigned i = 0; i < length / 2; i++)
						key[i] = uint16_t(body[2 * i] << 8 | body[2 * i + 1]);
				}
			}
			at += size_t(length) + 12;
		}
		return !parts.empty() && (header.colour != 3 || palette_size);
	}

	bool inflate_rows()
	{
		static const uint8_t adam7[7][4] = { { 0, 0, 8, 8 }, { 4, 0, 8, 8 }, { 0, 4, 4, 8 }, { 2, 0, 4, 4 },
		                                     { 0, 2, 2, 4 }, { 1, 0, 2, 2 }, { 0, 1, 1, 2 } };
		static const uint8_t whole[1][4] = { { 0, 0, 1, 1 } };
		const unsigned bits = header.depth * header.channels;
		uint64_t total = 0;
		for (unsigned i = 0; i < (header.interlaced ? 7u : 1u); i++)
		{
			const uint8_t *p = header.interlaced ? adam7[i] : whole[i];
			if (header.width <= p[0] || header.height <= p[1])
				continue;
			Pass pass = { p[0], p[1], p[2], p[3], (header.width - p[0] + p[2] - 1) / p[2],
			              (header.height - p[1] + p[3] - 1) / p[3], 0 };
			pass.row_bytes = (size_t(pass.width) * bits + 7) / 8;
			total += (uint64_t(pass.row_bytes) + 1) * pass.height;
			passes.push_back(pass);
		}
		// Deflate shrinks at most about 1,030 times; a file that promises more
		// is damaged, and is refused before its memory is reserved.
		if (total > compressed * 1040 || total > SIZE_MAX / 2)
			return false;
		raw.resize(size_t(total));

		z_stream stream = {};
		if (inflateInit(&stream) != Z_OK)
			return false;
		size_t written = 0;
		bool ended = false, good = true;
		for (const auto &part : parts)
		{
			stream.next_in = const_cast<uint8_t *>(part.first);
			stream.avail_in = part.second;
			while (good && !ended && stream.avail_in)
			{
				// Once the rows are complete only the stream's end may follow.
				uint8_t excess;
				const size_t left = raw.size() - written;
				const uInt room = left ? uInt(std::min<size_t>(left, 1u << 30)) : 1;
				stream.next_out = left ? raw.data() + written : &excess;
				stream.avail_out = room;
				const int result = inflate(&stream, Z_NO_FLUSH);
				const size_t got = room - stream.avail_out;
				good = (result == Z_OK || result == Z_STREAM_END) && got <= left;
				ended = result == Z_STREAM_END;
				written += got;
			}
		}
		inflateEnd(&stream);
		return good && ended && written == raw.size();
	}

	uint16_t sample(const uint8_t *row, size_t index) const
	{
		switch (header.depth)
		{
		case 8: return row[index];
		case 16: return uint16_t(row[2 * index] << 8 | row[2 * index + 1]);
		default:
		{
			const unsigned per_byte = 8 / header.depth;
			const unsigned shift = 8 - header.depth * (unsigned(index % per_byte) + 1);
			return uint16_t(row[index / per_byte] >> shift & ((1u << header.depth) - 1));
		}
		}
	}

	uint8_t level(uint16_t value) const
	{
		return header.depth == 16 ? uint8_t(value >> 8) :
		       header.depth == 8 ? uint8_t(value) : uint8_t(value * 255u / ((1u << header.depth) - 1));
	}

	void expand_texel(const uint8_t *row, size_t x, uint8_t *out) const
	{
		const size_t at = x * header.channels;
		switch (header.colour)
		{
		case 0:
		{
			const uint16_t v = sample(row, at);
			out[0] = out[1] = out[2] = level(v);
			out[3] = has_key && v == key[0] ? 0 : 255;
			break;
		}
		case 2:
		{
			const uint16_t v[3] = { sample(row, at), sample(row, at + 1), sample(row, at + 2) };
			for (unsigned c = 0; c < 3; c++)
				out[c] = level(v[c]);
			out[3] = has_key && v[0] == key[0] && v[1] == key[1] && v[2] == key[2] ? 0 : 255;
			break;
		}
		case 3:
			memcpy(out, palette[sample(row, at)], 4);
			break;
		case 4:
			out[0] = out[1] = out[2] = level(sample(row, at));
			out[3] = level(sample(row, at + 1));
			break;
		default:
			for (unsigned c = 0; c < 4; c++)
				out[c] = level(sample(row, at + c));
			break;
		}
	}

	bool expand(std::vector<uint8_t> &rgba)
	{
		rgba.resize(size_t(header.width) * header.height * 4);
		const size_t bpp = std::max<size_t>(1, header.depth * header.channels / 8);
		uint8_t *at = raw.data();
		for (const auto &pass : passes)
		{
			const uint8_t *above = nullptr;
			for (uint32_t y = 0; y < pass.height; y++)
			{
				uint8_t *row = at + 1;
				if (!png_unfilter(at[0], row, above, pass.row_bytes, bpp))
					return false;
				uint8_t *out = rgba.data() + (size_t(pass.y0 + y * pass.dy) * header.width + pass.x0) * 4;
				if (header.depth == 8 && header.colour == 6 && pass.dx == 1)
					memcpy(out, row, pass.row_bytes);
				else
					for (uint32_t x = 0; x < pass.width; x++, out += size_t(pass.dx) * 4)
						expand_texel(row, x, out);
				above = row;
				at += pass.row_bytes + 1;
			}
		}
		return true;
	}
};

// Colour BMPs become RGBA8, opaque; 4- and 8-bit ones stay indices, one byte each.
inline bool decode_bmp(const uint8_t *data, size_t size, BmpHeader &header, std::vector<uint8_t> &out)
{
	if (!read_bmp_header(data, size, header))
		return false;
	const size_t stride = (size_t(header.width) * header.bits + 31) / 32 * 4;
	if (header.pixels > size || uint64_t(stride) * header.height > size - header.pixels)
		return false;
	out.resize(size_t(header.width) * header.height * (header.bits <= 8 ? 1 : 4));
	uint8_t *to = out.data();
	for (uint32_t y = 0; y < header.height; y++)
	{
		const uint8_t *row = data + header.pixels + stride * (header.bottom_up ? header.height - 1 - y : y);
		for (uint32_t x = 0; x < header.width; x++)
		{
			if (header.bits == 4)
				*to++ = uint8_t(row[x / 2] >> (x % 2 ? 0 : 4) & 15);
			else if (header.bits == 8)
				*to++ = row[x];
			else
			{
				const uint8_t *texel = row + size_t(x) * header.bits / 8;
				*to++ = texel[2];
				*to++ = texel[1];
				*to++ = texel[0];
				*to++ = 255;
			}
		}
	}
	return true;
}

// The four colours of a block, as red, green, blue and alpha. Without
// `four_colours` the order of the first two says whether the last is transparent.
inline void read_dxt_colours(const uint8_t *block, bool four_colours, uint8_t colours[4][4])
{
	const unsigned ends[2] = { unsigned(block[0] | block[1] << 8), unsigned(block[2] | block[3] << 8) };
	for (unsigned i = 0; i < 2; i++)
	{
		const unsigned red = ends[i] >> 11, green = ends[i] >> 5 & 63, blue = ends[i] & 31;
		colours[i][0] = uint8_t(red << 3 | red >> 2);
		colours[i][1] = uint8_t(green << 2 | green >> 4);
		colours[i][2] = uint8_t(blue << 3 | blue >> 2);
	}
	const bool all_opaque = four_colours || ends[0] > ends[1];
	for (unsigned c = 0; c < 3; c++)
	{
		const unsigned a = colours[0][c], b = colours[1][c];
		colours[2][c] = uint8_t(all_opaque ? (2 * a + b + 1) / 3 : (a + b) / 2);
		colours[3][c] = uint8_t(all_opaque ? (a + 2 * b + 1) / 3 : 0);
	}
	for (unsigned i = 0; i < 4; i++)
		colours[i][3] = i < 3 || all_opaque ? 255 : 0;
}

// The arithmetic is that of tools/hires_pack_jabo.py.
inline bool decode_dds(const uint8_t *data, size_t size, DdsHeader &header, std::vector<uint8_t> &out)
{
	if (!read_dds_header(data, size, header))
		return false;
	const uint8_t *from = data + 128;
	const uint64_t left = size - 128;
	const uint32_t width = header.width, height = header.height;
	if (!header.dxt)
	{
		if (left < uint64_t(header.pitch) * (height - 1) + uint64_t(width) * 4)
			return false;
		out.resize(size_t(width) * height * 4);
		uint8_t *to = out.data();
		for (uint32_t y = 0; y < height; y++)
			for (uint32_t x = 0; x < width; x++)
			{
				const uint32_t value = image_file_le32(from + size_t(header.pitch) * y + size_t(x) * 4);
				for (const uint32_t mask : header.masks)
				{
					// The mask's lowest bit divides both down to the channel's own range.
					const uint32_t unit = mask & (0u - mask);
					*to++ = mask ? uint8_t(uint64_t((value & mask) / unit) * 255 / (mask / unit)) : 255;
				}
			}
		return true;
	}

	const uint32_t blocks_x = (width + 3) / 4, blocks_y = (height + 3) / 4;
	const unsigned block_bytes = header.dxt == 1 ? 8 : 16;
	if (left < uint64_t(blocks_x) * blocks_y * block_bytes)
		return false;
	out.resize(size_t(width) * height * 4);
	for (uint32_t by = 0; by < blocks_y; by++)
		for (uint32_t bx = 0; bx < blocks_x; bx++, from += block_bytes)
		{
			uint8_t colours[4][4], levels[8] = {};
			const uint8_t *colour = from + block_bytes - 8;
			read_dxt_colours(colour, header.dxt != 1, colours);
			const uint32_t indices = image_file_le32(colour + 4);
			uint64_t alpha = 0;
			if (header.dxt != 1)
				for (unsigned i = 0; i < 8; i++)
					alpha |= uint64_t(from[i]) << (8 * i);
			if (header.dxt == 5)
			{
				const unsigned a = from[0], b = from[1];
				levels[0] = uint8_t(a);
				levels[1] = uint8_t(b);
				levels[7] = 255;
				for (unsigned i = 0; i < (a > b ? 6u : 4u); i++)
					levels[2 + i] = uint8_t(a > b ? ((6 - i) * a + (1 + i) * b + 3) / 7 : ((4 - i) * a + (1 + i) * b + 2) / 5);
			}
			for (unsigned i = 0; i < 16; i++)
			{
				const uint32_t x = bx * 4 + i % 4, y = by * 4 + i / 4;
				if (x >= width || y >= height)
					continue;
				uint8_t *to = out.data() + (size_t(y) * width + x) * 4;
				memcpy(to, colours[indices >> (2 * i) & 3], 4);
				if (header.dxt == 3)
					to[3] = uint8_t((alpha >> (4 * i) & 15) * 17);
				else if (header.dxt == 5)
					to[3] = levels[alpha >> (16 + 3 * i) & 7];
			}
		}
	return true;
}

inline bool decode_image_file(const std::vector<uint8_t> &file, ImageFileInfo &info, std::vector<uint8_t> &out)
{
	if (!read_image_file_info(file.data(), file.size(), info))
		return false;
	PngHeader png;
	BmpHeader bmp;
	DdsHeader dds;
	switch (info.format)
	{
	case ImageFileFormat::Bmp: return decode_bmp(file.data(), file.size(), bmp, out);
	case ImageFileFormat::Dds: return decode_dds(file.data(), file.size(), dds, out);
	case ImageFileFormat::Jpeg: return JpegDecoder::decode(file.data(), file.size(), out);
	default: return PngDecoder::decode(file.data(), file.size(), png, out);
	}
}
}
}
