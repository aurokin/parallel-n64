#include "rdp_data_structures.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>

using namespace RDP;

namespace
{
static void check(bool condition, const char *message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << std::endl;
		std::exit(1);
	}
}

// The rasterizer, ubershader and depth_blend read a tile record as eleven
// 32-bit words and unpack the narrow fields with shifts (load_tile_info.h).
// This decodes the host record the same way, word for word and shift for
// shift, so a field moved or resized on either side breaks the match.
static TileInfo decode_tile_info_words(const uint32_t (&w)[11])
{
	TileInfo t;
	t.size = { w[0], w[1], w[2], w[3] };
	t.meta.offset = w[4];
	t.meta.stride = w[5];
	t.meta.fmt = TextureFormat(w[6] & 0xffu);
	t.meta.size = TextureSize((w[6] >> 8) & 0xffu);
	t.meta.palette = uint8_t((w[6] >> 16) & 0xffu);
	t.meta.mask_s = uint8_t(w[6] >> 24);
	t.meta.shift_s = uint8_t(w[7] & 0xffu);
	t.meta.mask_t = uint8_t((w[7] >> 8) & 0xffu);
	t.meta.shift_t = uint8_t((w[7] >> 16) & 0xffu);
	t.meta.flags = uint8_t(w[7] >> 24);
	t.replacement.repl_orig_w = uint16_t(w[8] & 0xffffu);
	t.replacement.repl_orig_h = uint16_t(w[8] >> 16);
	t.replacement.repl_w = uint16_t(w[9] & 0xffffu);
	t.replacement.repl_h = uint16_t(w[9] >> 16);
	t.replacement.repl_desc_index = w[10];
	return t;
}

static void check_tile_info_word_read()
{
	// Every field distinct, with its top bit set where it has one, so a wrong
	// word, shift or mask shows as a mismatch.
	TileInfo t;
	t.size = { 0x80000011u, 0x80000022u, 0x80000033u, 0x80000044u };
	t.meta.offset = 0x80000055u;
	t.meta.stride = 0x80000066u;
	t.meta.fmt = TextureFormat(0x81);
	t.meta.size = TextureSize(0x82);
	t.meta.palette = 0x83;
	t.meta.mask_s = 0x84;
	t.meta.shift_s = 0x85;
	t.meta.mask_t = 0x86;
	t.meta.shift_t = 0x87;
	t.meta.flags = 0x88;
	t.replacement.repl_orig_w = 0x8091;
	t.replacement.repl_orig_h = 0x80a2;
	t.replacement.repl_w = 0x80b3;
	t.replacement.repl_h = 0x80c4;
	t.replacement.repl_desc_index = 0x800000d5u;

	uint32_t words[11];
	static_assert(sizeof(words) == sizeof(TileInfo), "a tile record is eleven words");
	memcpy(words, &t, sizeof(words));
	const TileInfo d = decode_tile_info_words(words);
	check(memcmp(&d, &t, sizeof(TileInfo)) == 0, "tile record word read does not reconstruct the record");
}
}

int main()
{
	check(sizeof(StaticRasterizationState) == 32u, "StaticRasterizationState size mismatch");
	check(sizeof(DepthBlendState) == 16u, "DepthBlendState size mismatch");
	check(sizeof(DerivedSetup) == 56u, "DerivedSetup size mismatch");
	check((sizeof(InstanceIndices) & 15u) == 0u, "InstanceIndices alignment mismatch");
	check((sizeof(UploadInfo) & 15u) == 0u, "UploadInfo alignment mismatch");
	check((sizeof(SpanSetup) & 15u) == 0u, "SpanSetup alignment mismatch");

	check_tile_info_word_read();

	check(Limits::MaxNumTiles == 8u, "MaxNumTiles mismatch");
	check(ImplementationConstants::TileWidth == 8u, "TileWidth mismatch");
	check(ImplementationConstants::TileHeight == 8u, "TileHeight mismatch");

	StateCache<uint32_t, 4> state_cache;
	check(state_cache.empty(), "StateCache should begin empty");
	check(state_cache.add(10u) == 0u, "StateCache first index mismatch");
	check(state_cache.add(20u) == 1u, "StateCache second index mismatch");
	check(state_cache.size() == 2u, "StateCache size mismatch after inserts");
	check(state_cache.add(10u) == 0u, "StateCache dedup lookup mismatch");
	check(state_cache.size() == 2u, "StateCache size should not grow on dedup");
	check(state_cache.byte_size() == 2u * sizeof(uint32_t), "StateCache byte_size mismatch");
	check(!state_cache.full(), "StateCache should not be full");
	state_cache.add(30u);
	state_cache.add(40u);
	check(state_cache.full(), "StateCache full() mismatch");
	state_cache.reset();
	check(state_cache.empty(), "StateCache reset should clear data");

	StreamCache<uint16_t, 3> stream_cache;
	check(stream_cache.empty(), "StreamCache should begin empty");
	stream_cache.add(1u);
	stream_cache.add(2u);
	check(stream_cache.size() == 2u, "StreamCache size mismatch");
	check(stream_cache.byte_size() == 2u * sizeof(uint16_t), "StreamCache byte_size mismatch");
	stream_cache.add(3u);
	check(stream_cache.full(), "StreamCache full() mismatch");
	check(stream_cache.data()[0] == 1u && stream_cache.data()[2] == 3u, "StreamCache data mismatch");
	stream_cache.reset();
	check(stream_cache.empty(), "StreamCache reset should clear data");

	std::cout << "emu_unit_rdp_data_structures_test: PASS" << std::endl;
	return 0;
}
