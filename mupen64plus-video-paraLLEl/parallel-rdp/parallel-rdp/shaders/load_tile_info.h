/* Copyright (c) 2020 Themaister
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
 * CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#ifndef LOAD_TILE_INFO_H_
#define LOAD_TILE_INFO_H_

// A tile record (TileInfoMem, 44 bytes) is read as eleven aligned 32-bit
// words through the includer's `tile_info_words` view of the tile-info buffer,
// and its 8- and 16-bit fields are unpacked with shifts. Word map
// (little-endian, TileInfoMem field order; the host struct is RDP::TileInfo):
//   0-5  slo, shi, tlo, thi, offset, stride
//   6    fmt | size << 8 | palette << 16 | mask_s << 24
//   7    shift_s | mask_t << 8 | shift_t << 16 | flags << 24
//   8    repl_orig_w | repl_orig_h << 16
//   9    repl_w | repl_h << 16
//   10   repl_desc_index
// The index is the same in every lane, so each word can be fetched once per
// thread. Reading the narrow fields as struct members instead lets compilers
// merge them into unaligned loads that some drivers (Intel's) issue per lane.
TileInfo load_tile_info(uint index)
{
	uint base = index * 11u;
	uint fmt_size_palette_mask_s = tile_info_words.words[base + 6u];
	uint shift_s_mask_t_shift_t_flags = tile_info_words.words[base + 7u];
	uint repl_orig_wh = tile_info_words.words[base + 8u];
	uint repl_wh = tile_info_words.words[base + 9u];
	return TileInfo(
			tile_info_words.words[base], tile_info_words.words[base + 1u],
			tile_info_words.words[base + 2u], tile_info_words.words[base + 3u],
			tile_info_words.words[base + 4u], tile_info_words.words[base + 5u],
			u8(fmt_size_palette_mask_s & 0xffu), u8((fmt_size_palette_mask_s >> 8) & 0xffu),
			u8((fmt_size_palette_mask_s >> 16) & 0xffu), u8(fmt_size_palette_mask_s >> 24),
			u8(shift_s_mask_t_shift_t_flags & 0xffu), u8((shift_s_mask_t_shift_t_flags >> 8) & 0xffu),
			u8((shift_s_mask_t_shift_t_flags >> 16) & 0xffu), u8(shift_s_mask_t_shift_t_flags >> 24),
			u16(repl_orig_wh & 0xffffu), u16(repl_orig_wh >> 16),
			u16(repl_wh & 0xffffu), u16(repl_wh >> 16),
			tile_info_words.words[base + 10u]);
}

#endif
