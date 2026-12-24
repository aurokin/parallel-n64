// SPDX-License-Identifier: MIT
#pragma once

// Decodes the JPEG files of texture packs to RGBA8: 8-bit Huffman-coded
// pictures, sequential or progressive, grey or three colours, as described in
// ITU-T T.81 and the JFIF and Adobe conventions for colour. The files come from
// strangers: every table, count and position is checked, memory is bounded by
// the file's size before it is reserved, and a file with a fault is refused as
// a whole. All arithmetic is on integers, so every machine gives one result.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace RDP
{
namespace detail
{
class JpegDecoder
{
public:
	static bool is_jpeg(const uint8_t *data, size_t size)
	{
		return size >= 3 && data[0] == 0xff && data[1] == 0xd8 && data[2] == 0xff;
	}

	// Only up to the frame header, which may stand behind other segments of any size.
	static bool read_size(const uint8_t *data, size_t size, uint32_t &width, uint32_t &height)
	{
		JpegDecoder decoder(data, size);
		if (!decoder.read(true))
			return false;
		width = decoder.width;
		height = decoder.height;
		return true;
	}

	// `rgba` gets width x height x 4 bytes, rows from the top.
	static bool decode(const uint8_t *data, size_t size, std::vector<uint8_t> &rgba)
	{
		JpegDecoder decoder(data, size);
		if (!decoder.read(false))
			return false;
		decoder.expand(rgba);
		return true;
	}

private:
	static constexpr unsigned FastBits = 9;
	// A scan can cover a whole picture with a few bytes, so their number bounds the time a small file can take.
	static constexpr unsigned MaxScans = 64;

	struct Huffman
	{
		bool set = false;
		uint16_t fast[1u << FastBits];
		uint32_t limit[17];
		int32_t offset[17];
		uint8_t symbols[256];
	};

	struct Component
	{
		uint8_t id = 0, table = 0;
		unsigned h = 1, v = 1;
		// Texels of its own plane, and blocks including those that fill up the last units.
		uint32_t width = 0, height = 0, blocks_x = 0, blocks_y = 0;
		bool seen = false;
		uint16_t quant[64];
		int prediction = 0;
		const Huffman *dc = nullptr, *ac = nullptr;
		std::vector<int16_t> coefficients;
		std::vector<uint8_t> plane;
	};

	const uint8_t *data;
	size_t size, at = 2;
	uint32_t width = 0, height = 0;
	unsigned count = 0, max_h = 1, max_v = 1, restart = 0, scans = 0;
	bool progressive = false, jfif = false, adobe = false, bad = false;
	uint8_t adobe_transform = 0;
	Component components[3];
	Huffman huffman[2][4];
	bool quant_set[4] = {};
	uint16_t quant[4][64];

	// The bits of the running scan. Past its end come zeros, which are counted.
	uint64_t held = 0;
	unsigned held_bits = 0, made_up = 0, end_of_band = 0;

	JpegDecoder(const uint8_t *data_, size_t size_)
		: data(data_), size(size_)
	{
	}

	static const uint8_t *zigzag()
	{
		static const uint8_t order[64] = { 0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
			                               41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
			                               30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };
		return order;
	}

	static unsigned be16(const uint8_t *p)
	{
		return unsigned(p[0]) << 8 | p[1];
	}

	// The next marker's code, skipping whatever stands before it; 0 at the end.
	unsigned next_marker()
	{
		for (; size - at >= 2; at++)
			if (data[at] == 0xff && data[at + 1] != 0 && data[at + 1] != 0xff)
			{
				at += 2;
				return data[at - 1];
			}
		return 0;
	}

	bool read(bool only_size)
	{
		if (!is_jpeg(data, size))
			return false;
		for (;;)
		{
			const unsigned marker = next_marker();
			if (marker == 0xd9) // EOI
				return !only_size && complete();
			if (marker == 1 || (marker >= 0xd0 && marker <= 0xd7))
				continue;
			if (marker == 0 || marker == 0xd8 || size - at < 2)
				return false;
			const size_t length = be16(data + at);
			if (length < 2 || length > size - at)
				return false;
			const uint8_t *body = data + at + 2;
			const size_t left = length - 2;
			at += length;
			switch (marker)
			{
			case 0xc0:
			case 0xc1:
			case 0xc2:
				if (!read_frame(body, left, marker == 0xc2))
					return false;
				if (only_size)
					return true;
				break;
			case 0xc4:
				if (!read_huffman(body, left))
					return false;
				break;
			case 0xda:
				if (!read_scan(body, left))
					return false;
				break;
			case 0xdb:
				if (!read_quant(body, left))
					return false;
				break;
			case 0xdd:
				if (left < 2)
					return false;
				restart = be16(body);
				break;
			case 0xe0:
				jfif = jfif || (left >= 5 && memcmp(body, "JFIF", 5) == 0);
				break;
			case 0xee:
				if (left >= 12 && memcmp(body, "Adobe", 5) == 0)
				{
					adobe = true;
					adobe_transform = body[11];
				}
				break;
			default:
				// Arithmetic coding, lossless and hierarchical pictures.
				if (marker >= 0xc3 && marker <= 0xcf)
					return false;
				break;
			}
		}
	}

	bool complete() const
	{
		for (unsigned i = 0; i < count; i++)
			if (!components[i].seen)
				return false;
		return count != 0;
	}

	bool read_frame(const uint8_t *body, size_t left, bool is_progressive)
	{
		if (count || left < 6 || body[0] != 8)
			return false;
		height = be16(body + 1);
		width = be16(body + 3);
		const unsigned channels = body[5];
		if ((channels != 1 && channels != 3) || left < 6 + 3 * channels || !width || !height || width > 16384 ||
		    height > 16384 || uint64_t(width) * height > (1ull << 26))
			return false;
		progressive = is_progressive;
		for (unsigned i = 0; i < channels; i++)
		{
			auto &component = components[i];
			component.id = body[6 + 3 * i];
			// A single component is stored without interleaving, whatever its factors say.
			component.h = channels == 1 ? 1 : body[7 + 3 * i] >> 4;
			component.v = channels == 1 ? 1 : body[7 + 3 * i] & 15;
			component.table = body[8 + 3 * i];
			if (component.h < 1 || component.h > 4 || component.v < 1 || component.v > 4 || component.table > 3)
				return false;
			max_h = std::max(max_h, component.h);
			max_v = std::max(max_v, component.v);
		}
		uint64_t blocks = 0;
		for (unsigned i = 0; i < channels; i++)
		{
			auto &component = components[i];
			if (max_h % component.h || max_v % component.v)
				return false;
			component.width = (width * component.h + max_h - 1) / max_h;
			component.height = (height * component.v + max_v - 1) / max_v;
			component.blocks_x = (width + 8 * max_h - 1) / (8 * max_h) * component.h;
			component.blocks_y = (height + 8 * max_v - 1) / (8 * max_v) * component.v;
			blocks += uint64_t(component.blocks_x) * component.blocks_y;
		}
		count = channels;
		return true;
	}

	bool read_quant(const uint8_t *body, size_t left)
	{
		while (left)
		{
			const unsigned wide = body[0] >> 4, id = body[0] & 15;
			const size_t bytes = 1 + (wide ? 128 : 64);
			if (wide > 1 || id > 3 || left < bytes)
				return false;
			for (unsigned i = 0; i < 64; i++)
				quant[id][zigzag()[i]] = uint16_t(wide ? be16(body + 1 + 2 * i) : body[1 + i]);
			quant_set[id] = true;
			body += bytes;
			left -= bytes;
		}
		return true;
	}

	bool read_huffman(const uint8_t *body, size_t left)
	{
		while (left)
		{
			if (left < 17 || body[0] >> 4 > 1 || (body[0] & 15) > 3)
				return false;
			auto &table = huffman[body[0] >> 4][body[0] & 15];
			unsigned total = 0;
			for (unsigned i = 1; i <= 16; i++)
				total += body[i];
			if (total > 256 || left < 17 + total)
				return false;
			memset(table.fast, 0, sizeof(table.fast));
			memset(table.symbols, 0, sizeof(table.symbols));
			memcpy(table.symbols, body + 17, total);
			uint32_t code = 0;
			unsigned next = 0;
			for (unsigned length = 1; length <= 16; length++)
			{
				table.offset[length] = int32_t(next) - int32_t(code);
				for (unsigned i = 0; i < body[length]; i++, code++, next++)
				{
					if (code >> length)
						return false;
					if (length <= FastBits)
						std::fill_n(table.fast + (code << (FastBits - length)), size_t(1) << (FastBits - length),
						            uint16_t(length << 8 | table.symbols[next]));
				}
				table.limit[length] = code << (16 - length);
				code <<= 1;
			}
			table.set = true;
			body += 17 + total;
			left -= 17 + total;
		}
		return true;
	}

	void fill()
	{
		while (held_bits <= 56)
		{
			uint8_t byte = 0;
			if (at < size && (data[at] != 0xff || (size - at >= 2 && data[at + 1] == 0)))
			{
				byte = data[at];
				at += byte == 0xff ? 2 : 1;
			}
			else
				made_up += 8;
			held = held << 8 | byte;
			held_bits += 8;
		}
	}

	unsigned bits(unsigned wanted)
	{
		if (!wanted)
			return 0;
		if (held_bits < wanted)
			fill();
		held_bits -= wanted;
		return unsigned(held >> held_bits) & ((1u << wanted) - 1);
	}

	// A number of `length` bits in the sign convention of T.81, F.2.2.1.
	int number(unsigned length)
	{
		const int value = int(bits(length));
		return length && value < 1 << (length - 1) ? value - (1 << length) + 1 : value;
	}

	unsigned symbol(const Huffman &table)
	{
		if (held_bits < 16)
			fill();
		const unsigned ahead = unsigned(held >> (held_bits - 16)) & 0xffff;
		if (const unsigned found = table.fast[ahead >> (16 - FastBits)])
		{
			held_bits -= found >> 8;
			return found & 255;
		}
		for (unsigned length = FastBits + 1; length <= 16; length++)
			if (ahead < table.limit[length])
			{
				held_bits -= length;
				return table.symbols[unsigned(int32_t(ahead >> (16 - length)) + table.offset[length]) & 255];
			}
		bad = true;
		return 0;
	}

	struct Band { unsigned first, last, high, low; };

	void read_dc(Component &component, int16_t *block, const Band &band)
	{
		if (band.high)
		{
			if (bits(1))
				block[0] = int16_t(block[0] | 1 << band.low);
			return;
		}
		const unsigned length = symbol(*component.dc);
		if (length > 15)
		{
			bad = true;
			return;
		}
		component.prediction = int16_t(component.prediction + number(length));
		block[0] = int16_t(component.prediction * (1 << band.low));
	}

	void read_ac(const Huffman &table, int16_t *block, const Band &band)
	{
		if (end_of_band)
		{
			end_of_band--;
			return;
		}
		for (unsigned k = band.first; k <= band.last; k++)
		{
			const unsigned value = symbol(table), run = value >> 4, length = value & 15;
			if (!length && run < 15)
			{
				// Only progressive scans have runs of finished blocks.
				if (run && !progressive)
					bad = true;
				end_of_band = (1u << run) - 1 + bits(run);
				return;
			}
			k += run;
			if (!length)
				continue;
			if (k > band.last)
			{
				bad = true;
				return;
			}
			block[zigzag()[k]] = int16_t(number(length) * (1 << band.low));
		}
	}

	// One more bit for the coefficients that have a value, and the first for some that had none.
	void refine_ac(const Huffman &table, int16_t *block, const Band &band)
	{
		const int step = 1 << band.low;
		const auto refine = [&](int16_t &value) {
			if (bits(1) && !(value & step))
				value = int16_t(value + (value > 0 ? step : -step));
		};
		unsigned k = band.first;
		if (!end_of_band)
			for (; k <= band.last; k++)
			{
				const unsigned value = symbol(table), length = value & 15;
				unsigned run = value >> 4;
				int fresh = 0;
				if (length > 1)
				{
					bad = true;
					return;
				}
				if (length)
					fresh = bits(1) ? step : -step;
				else if (run < 15)
				{
					end_of_band = (1u << run) + bits(run);
					break;
				}
				for (; k <= band.last; k++)
				{
					auto &coefficient = block[zigzag()[k]];
					if (coefficient)
						refine(coefficient);
					else if (run-- == 0)
					{
						coefficient = int16_t(fresh);
						break;
					}
				}
			}
		if (end_of_band)
		{
			for (; k <= band.last; k++)
				if (block[zigzag()[k]])
					refine(block[zigzag()[k]]);
			end_of_band--;
		}
	}

	void read_block(Component &component, uint32_t x, uint32_t y, const Band &band)
	{
		int16_t *block = component.coefficients.data() + (size_t(y) * component.blocks_x + x) * 64;
		if (band.first == 0)
			read_dc(component, block, band);
		if (band.last == 0)
			return;
		const Band ac = { std::max(band.first, 1u), band.last, band.high, band.low };
		if (band.high)
			refine_ac(*component.ac, block, ac);
		else
			read_ac(*component.ac, block, ac);
	}

	bool read_scan(const uint8_t *body, size_t left)
	{
		if (!count || ++scans > MaxScans || left < 1)
			return false;
		const unsigned used = body[0];
		if (used < 1 || used > count || left < 4 + 2 * size_t(used))
			return false;
		const uint8_t *tail = body + 1 + 2 * used;
		const Band band = { tail[0], tail[1], unsigned(tail[2] >> 4), tail[2] & 15u };
		if (progressive ? band.first > band.last || band.last > 63 || (band.first == 0) != (band.last == 0) ||
		                      (band.first && used != 1) || band.low > 13 || (band.high && band.high != band.low + 1) :
		                  band.first != 0 || band.last != 63 || band.high || band.low)
			return false;

		// Every block takes at least one bit of its first scan; a file that promises
		// more than it can hold is refused before its memory is reserved.
		uint64_t blocks = 0;
		for (unsigned i = 0; i < count; i++)
			blocks += uint64_t(components[i].blocks_x) * components[i].blocks_y;
		if (blocks > uint64_t(size) * 8)
			return false;

		Component *scan[3] = {};
		for (unsigned i = 0; i < used; i++)
		{
			for (unsigned c = 0; c < count; c++)
				if (components[c].id == body[1 + 2 * i] && std::find(scan, scan + i, &components[c]) == scan + i)
				{
					scan[i] = &components[c];
					break;
				}
			const unsigned dc = body[2 + 2 * i] >> 4, ac = body[2 + 2 * i] & 15;
			if (!scan[i] || dc > 3 || ac > 3)
				return false;
			auto &component = *scan[i];
			component.dc = &huffman[0][dc];
			component.ac = &huffman[1][ac];
			if ((band.first == 0 && !band.high && !component.dc->set) || (band.last && !component.ac->set))
				return false;
			if (component.seen)
			{
				if (!progressive)
					return false;
				continue;
			}
			// The brightness of the blocks comes first, or there is nothing to refine.
			if (band.first || band.high || !quant_set[component.table])
				return false;
			memcpy(component.quant, quant[component.table], sizeof(component.quant));
			component.coefficients.assign(size_t(component.blocks_x) * component.blocks_y * 64, 0);
			component.seen = true;
		}

		// One component alone comes block by block and without the filling ones.
		const bool alone = used == 1;
		const uint32_t units_x = alone ? (scan[0]->width + 7) / 8 : components[0].blocks_x / components[0].h;
		const uint32_t units_y = alone ? (scan[0]->height + 7) / 8 : components[0].blocks_y / components[0].v;
		unsigned until_restart = restart, restarts = 0;
		start_interval(scan, used);
		for (uint32_t y = 0; y < units_y; y++)
			for (uint32_t x = 0; x < units_x; x++)
			{
				if (restart && until_restart-- == 0)
				{
					if (!end_interval() || next_marker() != 0xd0 + (restarts++ & 7))
						return false;
					start_interval(scan, used);
					until_restart = restart - 1;
				}
				for (unsigned i = 0; i < used; i++)
					for (unsigned v = 0; v < (alone ? 1 : scan[i]->v); v++)
						for (unsigned h = 0; h < (alone ? 1 : scan[i]->h); h++)
							read_block(*scan[i], alone ? x : x * scan[i]->h + h, alone ? y : y * scan[i]->v + v, band);
				if (bad || ran_out())
					return false;
			}
		return end_interval();
	}

	void start_interval(Component **scan, unsigned used)
	{
		held = 0;
		held_bits = made_up = end_of_band = 0;
		for (unsigned i = 0; i < used; i++)
			scan[i]->prediction = 0;
	}

	bool ran_out() const
	{
		return held_bits < made_up;
	}

	bool end_interval() const
	{
		return !bad && !ran_out();
	}

	// 8192 times cos((2 x + 1) u pi / 16) / 2, and / sqrt(8) for u = 0, by position and frequency.
	static const int16_t (&basis())[8][8]
	{
		static const int16_t table[8][8] = {
			{ 2896, 4017, 3784, 3406, 2896, 2276, 1567, 799 },
			{ 2896, 3406, 1567, -799, -2896, -4017, -3784, -2276 },
			{ 2896, 2276, -1567, -4017, -2896, 799, 3784, 3406 },
			{ 2896, 799, -3784, -2276, 2896, 3406, -1567, -4017 },
			{ 2896, -799, -3784, 2276, 2896, -3406, -1567, 4017 },
			{ 2896, -2276, -1567, 4017, -2896, -799, 3784, -3406 },
			{ 2896, -3406, 1567, 799, -2896, 4017, -3784, 2276 },
			{ 2896, -4017, 3784, -3406, 2896, -2276, 1567, -799 },
		};
		return table;
	}

	static int clamp(int value, int low, int high)
	{
		return value < low ? low : value > high ? high : value;
	}

	// The limits are beyond what a real picture reaches and keep both sums within 32 bits.
	static void transform(const int16_t *block, const uint16_t *quant, uint8_t *out, size_t stride)
	{
		int columns[8][8] = {};
		for (unsigned v = 0; v < 8; v++)
			for (unsigned u = 0; u < 8; u++)
				if (block[8 * v + u])
				{
					const int value = clamp(int(block[8 * v + u]) * int(quant[8 * v + u]), -32767, 32767);
					for (unsigned y = 0; y < 8; y++)
						columns[y][u] += value * basis()[y][v];
				}
		for (unsigned y = 0; y < 8; y++)
		{
			int row[8];
			for (unsigned u = 0; u < 8; u++)
				row[u] = clamp((columns[y][u] + 512) >> 10, -65535, 65535);
			for (unsigned x = 0; x < 8; x++)
			{
				int sum = 1 << 15;
				for (unsigned u = 0; u < 8; u++)
					sum += row[u] * basis()[x][u];
				out[y * stride + x] = uint8_t(clamp((sum >> 16) + 128, 0, 255));
			}
		}
	}

	// One row of a component in the picture's size. Colour stored at half the
	// size is interpolated: three parts of the nearer texel, one of the farther.
	void sample_row(const Component &component, uint32_t y, uint8_t *out) const
	{
		const unsigned step_x = max_h / component.h, step_y = max_v / component.v;
		const size_t stride = size_t(component.blocks_x) * 8;
		const uint32_t own_y = y / step_y;
		const bool lower = y % 2 != 0;
		const uint32_t other_y = step_y != 2 ? own_y : lower ? std::min(own_y + 1, component.height - 1) : own_y ? own_y - 1 : 0;
		const uint8_t *own_row = component.plane.data() + own_y * stride, *other_row = component.plane.data() + other_y * stride;
		if (step_x != 2 && step_y != 2)
		{
			for (uint32_t x = 0; x < width; x++)
				out[x] = own_row[x / step_x];
			return;
		}
		const auto column = [&](uint32_t x) { return 3u * own_row[x] + other_row[x]; };
		for (uint32_t x = 0; x < width; x++)
		{
			const uint32_t own_x = x / step_x;
			const bool right = x % 2 != 0;
			const uint32_t other_x = step_x != 2 ? own_x : right ? std::min(own_x + 1, component.width - 1) : own_x ? own_x - 1 : 0;
			// Halves are rounded up and down in turn, so that no brightness is gained.
			const unsigned half = step_x == 2 && step_y == 2 ? (right ? 7 : 8) : (step_x == 2 ? right : lower) ? 8 : 4;
			out[x] = uint8_t((3 * column(own_x) + column(other_x) + half) >> 4);
		}
	}

	void expand(std::vector<uint8_t> &rgba)
	{
		for (unsigned i = 0; i < count; i++)
		{
			auto &component = components[i];
			const size_t stride = size_t(component.blocks_x) * 8;
			component.plane.resize(stride * component.blocks_y * 8);
			for (uint32_t y = 0; y < component.blocks_y; y++)
				for (uint32_t x = 0; x < component.blocks_x; x++)
					transform(component.coefficients.data() + (size_t(y) * component.blocks_x + x) * 64, component.quant,
					          component.plane.data() + y * 8 * stride + x * 8, stride);
			std::vector<int16_t>().swap(component.coefficients);
		}

		const bool rgb = count == 3 && !jfif &&
		                 (adobe ? adobe_transform == 0 :
		                          components[0].id == 'R' && components[1].id == 'G' && components[2].id == 'B');
		rgba.resize(size_t(width) * height * 4);
		std::vector<uint8_t> rows[3];
		for (unsigned i = 0; i < count; i++)
			rows[i].resize(width);
		uint8_t *out = rgba.data();
		for (uint32_t y = 0; y < height; y++)
		{
			for (unsigned i = 0; i < count; i++)
				sample_row(components[i], y, rows[i].data());
			for (uint32_t x = 0; x < width; x++, out += 4)
			{
				const int first = rows[0][x];
				if (count == 1)
					out[0] = out[1] = out[2] = uint8_t(first);
				else if (rgb)
				{
					out[0] = uint8_t(first);
					out[1] = rows[1][x];
					out[2] = rows[2][x];
				}
				else
				{
					// The JFIF conversion in 16.16 fixed point.
					const int blue = rows[1][x] - 128, red = rows[2][x] - 128;
					out[0] = uint8_t(clamp(first + ((91881 * red + 32768) >> 16), 0, 255));
					out[1] = uint8_t(clamp(first + ((-22554 * blue - 46802 * red + 32768) >> 16), 0, 255));
					out[2] = uint8_t(clamp(first + ((116130 * blue + 32768) >> 16), 0, 255));
				}
				out[3] = 255;
			}
		}
	}
};
}
}
