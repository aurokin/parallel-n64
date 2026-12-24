// SPDX-License-Identifier: MIT
//
// The replacement rasterizer through the real renderer, on lavapipe. A
// CommandProcessor loads a one-record PHRB pack and draws bilinear texture
// rectangles over a 32x32 RGBA16 ramp (R = s, G = t), once with the pack off
// and once with it on. The replacement holds the same ramp at 1x with B
// changed, so:
// - R and G must match the pack-off draw at every pixel. Bilinear taps on a
//   ramp that varies along one axis per channel give the same result in the
//   N64 3-tap filter and the replacement's 4-tap filter.
// - B must carry the replacement's value, which proves the draw sampled it.
//
// Replacements never reach native RDRAM (ADR-0028); at 1x they are drawn by
// the presented pass. So the test checks that RDRAM is identical with the pack
// on and off, and compares the two draws in the VI scanout.
//
// Two tiles: clamped (replacement clamp taps) and wrapping across the mask
// period (replacement wrap periods). Both depend on the per-tile, per-level
// table the renderer uploads beside the tile snapshots (ADR-0033), so this
// covers its fill, upload, descriptor binding and barrier, not only its math.
// Without the table bound or uploaded the shader reads zeros, every
// replacement tap lands on texel (0, 0), and R and G no longer match.
//
// The clamped tile is drawn once more in an opaque mode with an almost empty
// combined alpha. The console never looks at that alpha, so the replacement
// must be drawn whole (ADR-0018 rule 1).
//
// Those draws select sync loading, so the replacement is resident in the
// frame that binds it. A last case selects async, the player default, and
// draws frame after frame until the replacement settles: the settled-panel
// gate of the ADR-0029 amendment, checked on the real renderer.
//
// A colour-indexed texture's pack image depends on its palette. A second pack
// holds one image per palette for one CI8 texture, and the image drawn must be
// the live palette's however the palette came to change after the upload.
//
// A CI4 texture of bank 1 has two images, under the keys of banks 1 and 2. The
// pack's own mark decides which of them is drawn.
//
// Games end a rectangle's tile one texel too far. A pack that holds the texture at
// the size the rectangle reads is found there, after the tile's own size, and a
// texture the pack does not have is hashed at that size once for each load.
//
// A picture larger than TMEM is copied to the screen in strips, and a pack
// replaces it as one image. The presented image must hold the whole
// replacement or the whole native picture, what the game draws next stays on
// top, and native RDRAM holds the game's texels either way.
//
// Exit 77 (skip) when no lavapipe ICD is installed. The test never selects a
// hardware driver.
#include "rdp_device.hpp"
#include "texture_keying.hpp"
#include "context.hpp"
#include "device.hpp"
#include "logging.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace RDP;

namespace
{
#pragma pack(push, 1)
struct PHRBHeader
{
	char magic[4];
	uint32_t version;
	uint32_t record_count;
	uint32_t asset_count;
	uint32_t record_table_offset;
	uint32_t asset_table_offset;
	uint32_t string_table_offset;
	uint32_t blob_offset;
};

struct PHRBRecordV4
{
	uint32_t policy_key_offset;
	uint32_t sampled_object_id_offset;
	uint32_t record_flags;
	uint32_t fmt;
	uint32_t siz;
	uint32_t tex_offset;
	uint32_t stride;
	uint32_t width;
	uint32_t height;
	uint32_t formatsize;
	uint32_t sampled_low32;
	uint32_t sampled_entry_pcrc;
	uint32_t sampled_sparse_pcrc;
	uint32_t asset_candidate_count;
};

struct PHRBAssetV7
{
	uint32_t record_index;
	uint32_t replacement_id_offset;
	uint32_t legacy_source_path_offset;
	uint32_t rgba_rel_path_offset;
	uint32_t variant_group_id_offset;
	uint32_t width;
	uint32_t height;
	uint32_t format;
	uint32_t texture_format;
	uint32_t pixel_type;
	uint32_t legacy_formatsize;
	uint64_t selector_checksum64;
	uint64_t legacy_checksum64;
	uint64_t rgba_blob_offset;
	uint64_t rgba_blob_size;
};
#pragma pack(pop)

constexpr uint32_t GL_RGBA8 = 0x8058;
constexpr uint16_t GL_RGBA = 0x1908;
constexpr uint16_t GL_UNSIGNED_BYTE = 0x1401;
constexpr uint32_t PHRB_RECORD_FLAG_RUNTIME_READY = 1u << 0;
constexpr uint32_t PHRB_RECORD_FLAG_ALTERNATIVE_CI4_KEYS = 1u << 1;

constexpr size_t RDRAM_SIZE = 8 * 1024 * 1024;
constexpr uint32_t TEXTURE_ADDR = 0x100000;
constexpr unsigned TEX_DIM = 32;
constexpr unsigned FB_DIM = 64;    // the drawn rectangle
constexpr unsigned FB_WIDTH = 320; // the colour image, as the VI scans it
constexpr unsigned NATIVE_B = 16;  // 5-bit blue in the native texels
constexpr uint8_t REPLACEMENT_B = 0x42; // 8-bit blue in the replacement; 5-bit 8

unsigned failures;

void fail(const std::string &message)
{
	fprintf(stderr, "FAIL: %s\n", message.c_str());
	failures++;
}

uint16_t rgba16(unsigned r, unsigned g, unsigned b)
{
	return uint16_t((r << 11) | (g << 6) | (b << 1) | 1u);
}

uint8_t expand5(unsigned c)
{
	return uint8_t((c << 3) | (c >> 2));
}

// RDRAM holds big-endian halfwords in host-order 32-bit words.
void write16(uint8_t *rdram, uint32_t addr, uint16_t value)
{
	memcpy(rdram + (addr ^ 2u), &value, sizeof(value));
}

uint16_t read16(const uint8_t *rdram, uint32_t addr)
{
	uint16_t value;
	memcpy(&value, rdram + (addr ^ 2u), sizeof(value));
	return value;
}

std::string find_lavapipe_icd()
{
	if (const char *env = getenv("VK_LAVAPIPE_ICD"))
		if (access(env, R_OK) == 0)
			return env;
	for (const char *path : { "/usr/share/vulkan/icd.d/lvp_icd.json", "/usr/share/vulkan/icd.d/lvp_icd.x86_64.json",
	                          "/usr/share/vulkan/icd.d/lvp_icd.aarch64.json", "/etc/vulkan/icd.d/lvp_icd.json" })
		if (access(path, R_OK) == 0)
			return path;
	return {};
}

struct PackImage
{
	uint32_t palette_crc;
	std::vector<uint8_t> rgba;
	uint32_t width = TEX_DIM, height = TEX_DIM;
	uint32_t texture_crc = 0; // Starts a record for another texture.
};

// One record for each texture, one RGBA8 asset per image.
bool write_pack(const std::string &path, PHRBRecordV4 record, const std::vector<PackImage> &images)
{
	const std::string strings = std::string("policy") + '\0' + "replacement" + '\0' + "sampled" + '\0';
	record.sampled_object_id_offset = uint32_t(strlen("policy") + 1 + strlen("replacement") + 1);
	record.record_flags |= PHRB_RECORD_FLAG_RUNTIME_READY;
	record.asset_candidate_count = 0;
	std::vector<PHRBRecordV4> records = { record };
	std::vector<uint32_t> record_of;
	for (const PackImage &image : images)
	{
		if (image.texture_crc)
		{
			records.push_back(record);
			records.back().sampled_low32 = image.texture_crc;
		}
		records.back().asset_candidate_count++;
		record_of.push_back(uint32_t(records.size() - 1));
	}

	PHRBHeader header = {};
	memcpy(header.magic, "PHRB", 4);
	header.version = 7;
	header.record_count = uint32_t(records.size());
	header.asset_count = uint32_t(images.size());
	header.record_table_offset = sizeof(PHRBHeader);
	header.asset_table_offset = header.record_table_offset + header.record_count * sizeof(PHRBRecordV4);
	header.string_table_offset = header.asset_table_offset + header.asset_count * sizeof(PHRBAssetV7);
	header.blob_offset = header.string_table_offset + uint32_t(strings.size());

	std::ofstream file(path, std::ios::binary);
	file.write(reinterpret_cast<const char *>(&header), sizeof(header));
	file.write(reinterpret_cast<const char *>(records.data()), std::streamsize(records.size() * sizeof(PHRBRecordV4)));
	uint64_t blob_offset = 0;
	for (size_t i = 0; i < images.size(); i++)
	{
		const PackImage &image = images[i];
		PHRBAssetV7 asset = {};
		asset.record_index = record_of[i];
		asset.replacement_id_offset = uint32_t(strlen("policy") + 1);
		asset.width = image.width;
		asset.height = image.height;
		asset.format = GL_RGBA8;
		asset.texture_format = GL_RGBA;
		asset.pixel_type = GL_UNSIGNED_BYTE;
		asset.legacy_formatsize = record.formatsize;
		asset.legacy_checksum64 = (uint64_t(image.palette_crc) << 32) | records[record_of[i]].sampled_low32;
		asset.rgba_blob_offset = blob_offset;
		asset.rgba_blob_size = image.rgba.size();
		blob_offset += image.rgba.size();
		file.write(reinterpret_cast<const char *>(&asset), sizeof(asset));
	}
	file.write(strings.data(), std::streamsize(strings.size()));
	for (const PackImage &image : images)
		file.write(reinterpret_cast<const char *>(image.rgba.data()), std::streamsize(image.rgba.size()));
	return bool(file);
}

// Keyed as LoadTile keys a 32x32 RGBA16 load at TMEM 0.
PHRBRecordV4 rgba16_record(uint32_t texture_crc)
{
	PHRBRecordV4 record = {};
	record.fmt = uint32_t(TextureFormat::RGBA);
	record.siz = uint32_t(TextureSize::Bpp16);
	record.stride = TEX_DIM * 2;
	record.width = TEX_DIM;
	record.height = TEX_DIM;
	record.formatsize = formatsize_key(TextureFormat::RGBA, TextureSize::Bpp16);
	record.sampled_low32 = texture_crc;
	return record;
}

struct Draw
{
	const char *name;
	bool wrap;       // mask 5 (period 32), no clamp; otherwise clamp, mask 0
	unsigned s0_fp5; // texture rectangle origin
	bool faint_alpha = false; // an opaque mode under a combined alpha of about 4
};

// What a savestate holds of the RDP: registers, TMEM and the loads TMEM came from.
void save_state(CommandProcessor &cp, std::vector<uint8_t> &state)
{
	state.assign(CommandProcessor::live_state_size + CommandProcessor::texture_loads_size, 0xa5);
	cp.save_live_state(state.data());
	// The slot of the mark that parallel_get_live_rdp adds: no register uses it.
	for (size_t i = 1020; i < 1024; i++)
		if (state[i])
			fail("a register uses the PRRG mark's slot");
	cp.save_texture_loads(state.data() + CommandProcessor::live_state_size);
}

void load_state(CommandProcessor &cp, const std::vector<uint8_t> &state)
{
	cp.load_live_state(state.data(), state.data() + CommandProcessor::live_state_size);
}

void enqueue(CommandProcessor &cp, std::initializer_list<uint32_t> words)
{
	std::vector<uint32_t> w(words);
	cp.enqueue_command(unsigned(w.size()), w.data());
}

// Draws FB_DIM x FB_DIM pixels at 1/4 texel per pixel into the top-left
// corner of the colour image at fb_addr.
void draw(CommandProcessor &cp, const Draw &d, uint32_t fb_addr)
{
	const uint32_t rgba = 0, b16 = 2;
	const uint32_t line = TEX_DIM * 2 / 8;
	const uint32_t hi = (TEX_DIM - 1) << 2;
	enqueue(cp, { (0x3fu << 24) | (rgba << 21) | (b16 << 19) | (FB_WIDTH - 1), fb_addr });         // SetColorImage
	enqueue(cp, { (0x2du << 24), ((FB_DIM << 2) << 12) | (FB_DIM << 2) });                         // SetScissor
	// SetOtherModes: 1-cycle, bilinear, bi_lerp 0/1, no dither; blender passes the pixel through.
	const uint32_t blender = d.faint_alpha ? 0x0f0a4000u : 0u; // OPA_SURF: colour * 0 + colour * 1
	enqueue(cp, { (0x2fu << 24) | (1u << 13) | (1u << 11) | (1u << 10) | (3u << 6) | (3u << 4), blender });
	if (d.faint_alpha)
	{
		enqueue(cp, { 0x3au << 24, 4u });                                                             // SetPrimColor
		// SetCombine: colour = TEXEL0, alpha = TEXEL0 * PRIM in both cycles.
		enqueue(cp, { (0x3cu << 24) | (15u << 20) | (31u << 15) | (1u << 12) | (3u << 9) | (15u << 5) | 31u,
		              (15u << 28) | (15u << 24) | (1u << 21) | (3u << 18) | (1u << 15) | (7u << 12) | (7u << 9) |
		              (1u << 6) | (7u << 3) | 7u });
	}
	else
	{
		// SetCombine: colour and alpha = TEXEL0 in both cycles.
		enqueue(cp, { (0x3cu << 24) | (15u << 20) | (31u << 15) | (7u << 12) | (7u << 9) | (15u << 5) | 31u,
		              (15u << 28) | (15u << 24) | (7u << 21) | (7u << 18) | (1u << 15) | (7u << 12) | (1u << 9) |
		              (1u << 6) | (7u << 3) | 1u });
	}
	enqueue(cp, { (0x3du << 24) | (rgba << 21) | (b16 << 19) | (TEX_DIM - 1), TEXTURE_ADDR });     // SetTextureImage
	enqueue(cp, { (0x35u << 24) | (rgba << 21) | (b16 << 19) | (line << 9), 7u << 24 });            // SetTile 7
	enqueue(cp, { 0x31u << 24, 0 });                                                                // SyncLoad
	enqueue(cp, { 0x34u << 24, (7u << 24) | (hi << 12) | hi });                                     // LoadTile 7
	enqueue(cp, { 0x27u << 24, 0 });                                                                // SyncPipe
	const uint32_t addressing = d.wrap ? (5u << 14) | (5u << 4) : (1u << 19) | (1u << 9);
	enqueue(cp, { (0x35u << 24) | (rgba << 21) | (b16 << 19) | (line << 9), addressing });          // SetTile 0
	enqueue(cp, { 0x32u << 24, (hi << 12) | hi });                                                  // SetTileSize 0
	enqueue(cp, { 0x28u << 24, 0 });                                                                // SyncTile
	// TextureRectangle (0, 0)-(FB_DIM, FB_DIM), S/T origin s0, 1/4 texel per pixel (s5.10).
	enqueue(cp, { (0x24u << 24) | ((FB_DIM << 2) << 12) | (FB_DIM << 2), 0,
	              (d.s0_fp5 << 16) | 32u, (0x100u << 16) | 0x100u });
	enqueue(cp, { 0x29u << 24, 0 });                                                                // SyncFull
	cp.wait_for_timeline(cp.signal_timeline());
}

// The presented image of the colour image at fb_addr: NTSC 320x240 timing,
// RGBA5551, every VI filter off. With a pack loaded this reads the presented
// pass, which is where replacements are drawn.
std::vector<RGBA> scan(CommandProcessor &cp, uint32_t fb_addr, unsigned &width, unsigned &height)
{
	cp.set_vi_register(VIRegister::Control, VI_CONTROL_TYPE_RGBA5551_BIT | VI_CONTROL_AA_MODE_RESAMP_REPLICATE_BIT);
	cp.set_vi_register(VIRegister::Origin, fb_addr);
	cp.set_vi_register(VIRegister::Width, FB_WIDTH);
	cp.set_vi_register(VIRegister::VSync, 0x20d);
	cp.set_vi_register(VIRegister::HSync, 0xc15);
	cp.set_vi_register(VIRegister::Leap, 0x0c150c15);
	cp.set_vi_register(VIRegister::HStart, 0x006c02ec);
	cp.set_vi_register(VIRegister::VStart, 0x002501ff);
	cp.set_vi_register(VIRegister::VBurst, 0x000e0204);
	cp.set_vi_register(VIRegister::XScale, 0x200);
	cp.set_vi_register(VIRegister::YScale, 0x400);
	ScanoutOptions opts;
	opts.persist_frame_on_invalid_input = false;
	opts.blend_previous_frame = false;
	opts.vi.aa = false;
	opts.vi.scale = false;
	opts.vi.serrate = false;
	opts.vi.dither_filter = false;
	opts.vi.divot_filter = false;
	opts.vi.gamma_dither = false;
	std::vector<RGBA> colors;
	cp.scanout_sync(colors, width, height, opts);
	return colors;
}

// The player default (async, ADR-0029 amendment) on the real renderer. Under
// async a replacement becomes resident only at a frame boundary, so the frame
// that first binds it must present the native texture, whole. Each frame
// draws the same rectangle; begin_frame_context() ends it, and the renderer's
// unsettled_frames counter says whether a replacement was still loading at
// its end. The settled-panel gate: every frame presents either the native
// texture or the replacement, never a mix; a settled frame presents the
// replacement exactly as sync does; and a frame that presents native is
// counted unsettled.
void check_async_settles(CommandProcessor &cp, const Draw &d, uint32_t fb_addr, const std::string &pack)
{
	const uint8_t native_b = uint8_t(NATIVE_B << 3), replacement_b = uint8_t(REPLACEMENT_B & 0xf8);
	const uint32_t off_addr = fb_addr, on_addr = fb_addr + 0x10000;
	cp.configure_hires_replacement(false, {});
	draw(cp, d, off_addr);
	unsigned off_w = 0, off_h = 0;
	const std::vector<RGBA> off = scan(cp, off_addr, off_w, off_h);

	setenv("PARALLEL_RDP_HIRES_LOAD", "async", 1);
	cp.configure_hires_replacement(true, { pack });
	setenv("PARALLEL_RDP_HIRES_LOAD", "sync", 1);
	if (cp.get_hires_pack_status().state != HiresPackState::Loaded)
	{
		fail("async: pack did not load");
		return;
	}

	// 2000 frames 1 ms apart bound the wait for one 32x32 decode.
	const unsigned max_frames = 2000;
	unsigned frame = 0, native_frames = 0;
	bool replaced = false;
	for (; frame < max_frames && !replaced; frame++)
	{
		draw(cp, d, on_addr);
		unsigned w = 0, h = 0;
		const std::vector<RGBA> on = scan(cp, on_addr, w, h);
		if (w != off_w || h != off_h || on.empty())
		{
			fail("async: scanout sizes differ or are empty");
			return;
		}
		unsigned textured = 0, native = 0, replacement = 0, rg_diffs = 0;
		for (size_t i = 0; i < on.size(); i++)
		{
			rg_diffs += off[i].r != on[i].r || off[i].g != on[i].g;
			if (off[i].b != native_b)
				continue;
			textured++;
			native += on[i].b == native_b;
			replacement += on[i].b == replacement_b;
		}
		const uint64_t unsettled_before = cp.get_hires_residency_status().unsettled_frames;
		cp.begin_frame_context();
		const bool settled = cp.get_hires_residency_status().unsettled_frames == unsettled_before;

		const std::string at = "async frame " + std::to_string(frame) + ": ";
		if (rg_diffs || textured < FB_DIM * FB_DIM || (native != textured && replacement != textured))
		{
			fprintf(stderr, "%stextured %u native %u replacement %u R/G differences %u\n", at.c_str(), textured,
			        native, replacement, rg_diffs);
			fail(at + "presented neither the whole native texture nor the whole replacement");
			return;
		}
		if (native == textured)
		{
			native_frames++;
			if (settled)
				fail(at + "presented native while counted settled");
		}
		else
		{
			replaced = true;
			if (!frame)
				fail(at + "the replacement was resident before any frame boundary");
			if (!settled)
				fail(at + "presented the replacement but was counted unsettled");
		}
		if (!replaced)
			usleep(1000);
	}
	printf("async: %u native frame(s), then the replacement in frame %u\n", native_frames, frame - 1);
	if (!replaced)
		fail("async: the replacement never became resident");
	if (!native_frames)
		fail("async: no frame presented native before the replacement settled");
}

constexpr uint32_t CI_TEXTURE_ADDR = 0x110000, PALETTE_A_ADDR = 0x111000, PALETTE_B_ADDR = 0x112000;

void load_palette(CommandProcessor &cp, uint32_t addr)
{
	enqueue(cp, { (0x3du << 24) | (2u << 19) | 255u, addr });                 // SetTextureImage, RGBA16
	enqueue(cp, { (0x35u << 24) | 0x100u, 6u << 24 });                        // SetTile 6, upper TMEM
	enqueue(cp, { 0x31u << 24, 0 });                                          // SyncLoad
	enqueue(cp, { 0x30u << 24, (6u << 24) | ((255u << 2) << 12) });           // LoadTlut 6
}

void load_ci8_texture(CommandProcessor &cp)
{
	const uint32_t ci8 = (2u << 21) | (1u << 19), line = (TEX_DIM / 8) << 9, hi = (TEX_DIM - 1) << 2;
	enqueue(cp, { (0x3du << 24) | ci8 | (TEX_DIM - 1), CI_TEXTURE_ADDR });    // SetTextureImage
	enqueue(cp, { (0x35u << 24) | ci8 | line, 7u << 24 });                    // SetTile 7
	enqueue(cp, { 0x31u << 24, 0 });                                          // SyncLoad
	enqueue(cp, { 0x34u << 24, (7u << 24) | (hi << 12) | hi });               // LoadTile 7
	enqueue(cp, { 0x27u << 24, 0 });                                          // SyncPipe
	enqueue(cp, { (0x35u << 24) | ci8 | line, (1u << 19) | (1u << 9) });      // SetTile 0, clamped
	enqueue(cp, { 0x32u << 24, (hi << 12) | hi });                            // SetTileSize 0
}

// Draws tile 0 through the palette and expects one flat colour over the rectangle.
void expect_palette_image(CommandProcessor &cp, const char *name, uint32_t fb_addr, uint8_t red, uint8_t green)
{
	enqueue(cp, { 0x27u << 24, 0 });                                          // SyncPipe
	enqueue(cp, { (0x3fu << 24) | (2u << 19) | (FB_WIDTH - 1), fb_addr });    // SetColorImage, RGBA16
	enqueue(cp, { (0x2du << 24), ((FB_DIM << 2) << 12) | (FB_DIM << 2) });    // SetScissor
	// As in draw(), with the RGBA16 palette on.
	enqueue(cp, { (0x2fu << 24) | (1u << 15) | (1u << 13) | (1u << 11) | (1u << 10) | (3u << 6) | (3u << 4), 0 });
	enqueue(cp, { (0x3cu << 24) | (15u << 20) | (31u << 15) | (7u << 12) | (7u << 9) | (15u << 5) | 31u,
	              (15u << 28) | (15u << 24) | (7u << 21) | (7u << 18) | (1u << 15) | (7u << 12) | (1u << 9) |
	              (1u << 6) | (7u << 3) | 1u });
	enqueue(cp, { (0x24u << 24) | ((FB_DIM << 2) << 12) | (FB_DIM << 2), 0, (32u << 16) | 32u, (0x100u << 16) | 0x100u });
	enqueue(cp, { 0x29u << 24, 0 });                                          // SyncFull
	cp.wait_for_timeline(cp.signal_timeline());

	unsigned width = 0, height = 0, matching = 0;
	for (const RGBA &c : scan(cp, fb_addr, width, height))
		matching += c.r == (red & 0xf8) && c.g == (green & 0xf8) && c.b == (REPLACEMENT_B & 0xf8);
	printf("palette change, %s: %u pixels of the live palette's image\n", name, matching);
	if (matching < FB_DIM * FB_DIM)
		fail(std::string("palette change, ") + name + ": not the live palette's image");
}

std::vector<uint8_t> flat(uint8_t red, uint8_t green)
{
	std::vector<uint8_t> rgba;
	for (unsigned i = 0; i < TEX_DIM * TEX_DIM; i++)
		rgba.insert(rgba.end(), { red, green, REPLACEMENT_B, 0xff });
	return rgba;
}

// One CI8 texture with an image for palette A and one for any other palette.
void check_palette_change(CommandProcessor &cp, uint8_t *rdram, uint32_t fb_addr, const std::string &path)
{
	for (unsigned i = 0; i < TEX_DIM * TEX_DIM; i++)
		rdram[(CI_TEXTURE_ADDR + i) ^ 3u] = uint8_t(i);
	for (unsigned i = 0; i < 256; i++)
	{
		write16(rdram, PALETTE_A_ADDR + i * 2, rgba16(i & 31, 0, NATIVE_B));
		write16(rdram, PALETTE_B_ADDR + i * 2, rgba16(0, i & 31, NATIVE_B));
	}
	PHRBRecordV4 record = {};
	record.formatsize = formatsize_key(TextureFormat::CI, TextureSize::Bpp8);
	record.sampled_low32 = rice_crc32_wrapped(rdram, RDRAM_SIZE, CI_TEXTURE_ADDR, TEX_DIM, TEX_DIM,
	                                          uint32_t(TextureSize::Bpp8), TEX_DIM);
	const uint32_t palette_a = rice_crc32_wrapped(rdram, RDRAM_SIZE, PALETTE_A_ADDR, 256, 1, 2, 512);
	const uint8_t a = 0xf8, other = 0x80;
	if (!write_pack(path, record, { { palette_a, flat(a, 0) }, { 0, flat(0, other) } }))
	{
		fail("writing the palette pack");
		return;
	}
	cp.configure_hires_replacement(true, { path });
	if (cp.get_hires_pack_status().state != HiresPackState::Loaded)
	{
		fail("palette change: pack did not load");
		return;
	}

	load_palette(cp, PALETTE_A_ADDR);
	load_ci8_texture(cp);
	expect_palette_image(cp, "none", fb_addr, a, 0);
	load_ci8_texture(cp);
	load_palette(cp, PALETTE_B_ADDR);
	expect_palette_image(cp, "between upload and draw", fb_addr, 0, other);
	std::vector<uint8_t> state(CommandProcessor::live_state_size);
	save_state(cp, state);
	load_palette(cp, PALETTE_A_ADDR);
	expect_palette_image(cp, "between two draws", fb_addr, a, 0);
	load_state(cp, state);
	expect_palette_image(cp, "by a savestate", fb_addr, 0, other);
}

// One CI4 texture drawn with bank 1, with an image under bank 1's key and one under bank 2's.
void check_ci4_key_kind(CommandProcessor &cp, uint8_t *rdram, uint32_t fb_addr, const std::string &path)
{
	for (unsigned i = 0; i < TEX_DIM * TEX_DIM / 2; i++)
		rdram[(CI_TEXTURE_ADDR + i) ^ 3u] = uint8_t(i * 7);
	for (unsigned i = 0; i < 256; i++)
		write16(rdram, PALETTE_A_ADDR + i * 2, rgba16(i & 31, i >> 5, NATIVE_B));
	PHRBRecordV4 record = {};
	record.formatsize = formatsize_key(TextureFormat::CI, TextureSize::Bpp4);
	record.sampled_low32 = rice_crc32_wrapped(rdram, RDRAM_SIZE, CI_TEXTURE_ADDR, TEX_DIM, TEX_DIM,
	                                          uint32_t(TextureSize::Bpp4), TEX_DIM / 2);
	const auto bank_key = [&](unsigned bank) {
		return rice_crc32_wrapped(rdram, RDRAM_SIZE, PALETTE_A_ADDR + bank * 32, 16, 1, 2, 32);
	};
	const uint8_t one = 0x80, two = 0xf8;
	for (bool alternative : { false, true })
	{
		record.record_flags = alternative ? PHRB_RECORD_FLAG_ALTERNATIVE_CI4_KEYS : 0;
		const bool written = write_pack(path, record, { { bank_key(1), flat(0, one) }, { bank_key(2), flat(two, 0) } });
		cp.configure_hires_replacement(true, { path });
		if (!written || cp.get_hires_pack_status().state != HiresPackState::Loaded)
		{
			fail("CI4 key kind: the pack did not load");
			return;
		}
		// Loaded as CI8 of half the width and drawn as CI4, the way games load 4-bit textures.
		const uint32_t ci8 = (2u << 21) | (1u << 19), ci4 = 2u << 21, line = (TEX_DIM / 16) << 9, hi = (TEX_DIM - 1) << 2;
		load_palette(cp, PALETTE_A_ADDR);
		enqueue(cp, { (0x3du << 24) | ci8 | (TEX_DIM / 2 - 1), CI_TEXTURE_ADDR });        // SetTextureImage
		enqueue(cp, { (0x35u << 24) | ci8 | line, 7u << 24 });                             // SetTile 7
		enqueue(cp, { 0x31u << 24, 0 });                                                   // SyncLoad
		enqueue(cp, { 0x34u << 24, (7u << 24) | (((TEX_DIM / 2 - 1) << 2) << 12) | hi });  // LoadTile 7
		enqueue(cp, { 0x27u << 24, 0 });                                                   // SyncPipe
		enqueue(cp, { (0x35u << 24) | ci4 | line, (1u << 20) | (1u << 19) | (1u << 9) });  // SetTile 0, bank 1, clamped
		enqueue(cp, { 0x32u << 24, (hi << 12) | hi });                                     // SetTileSize 0
		expect_palette_image(cp, alternative ? "alternative CI4 keys" : "normal CI4 keys", fb_addr,
		                     alternative ? two : 0, alternative ? 0 : one);
	}
}

// A CI4 texture whose rows do not fill their 8-byte lines, loaded as one block:
// 12 bytes of texels in rows of 16.
void check_blocks(CommandProcessor &cp, uint8_t *rdram, uint32_t fb_addr, const std::string &path)
{
	constexpr unsigned width = 24, row_bytes = 16;
	for (unsigned i = 0; i < row_bytes * TEX_DIM; i++)
		rdram[(CI_TEXTURE_ADDR + i) ^ 3u] = uint8_t(i * 5);
	for (unsigned i = 0; i < 256; i++)
		write16(rdram, PALETTE_A_ADDR + i * 2, rgba16(i & 31, i >> 5, NATIVE_B));
	PHRBRecordV4 record = {};
	record.formatsize = formatsize_key(TextureFormat::CI, TextureSize::Bpp4);
	record.sampled_low32 = rice_crc32_wrapped(rdram, RDRAM_SIZE, CI_TEXTURE_ADDR, width, TEX_DIM,
	                                          uint32_t(TextureSize::Bpp4), row_bytes);
	const uint8_t green = 0xc0;
	const bool written = write_pack(path, record,
	                                { { rice_crc32_wrapped(rdram, RDRAM_SIZE, PALETTE_A_ADDR, 16, 1, 2, 32), flat(0, green) } });
	cp.configure_hires_replacement(true, { path });
	if (!written || cp.get_hires_pack_status().state != HiresPackState::Loaded)
	{
		fail("padded block: the pack did not load");
		return;
	}
	const uint32_t ci16 = (2u << 21) | (2u << 19), ci4 = 2u << 21, line = (row_bytes / 8) << 9;
	const uint32_t texels = row_bytes * TEX_DIM / 2, dxt = 2048 / (row_bytes / 8);
	const auto load_block = [&](uint32_t addr, unsigned tmem_line = 0) {
		enqueue(cp, { (0x3du << 24) | ci16, addr });                                       // SetTextureImage
		enqueue(cp, { (0x35u << 24) | ci16 | tmem_line, 7u << 24 });                       // SetTile 7
		enqueue(cp, { 0x31u << 24, 0 });                                                   // SyncLoad
		enqueue(cp, { 0x33u << 24, (7u << 24) | ((texels - 1) << 12) | dxt });             // LoadBlock 7
		enqueue(cp, { 0x27u << 24, 0 });                                                   // SyncPipe
	};
	const auto set_tile = [&](unsigned tmem_line) {
		enqueue(cp, { (0x35u << 24) | ci4 | line | tmem_line, (1u << 19) | (1u << 9) });   // SetTile 0, clamped
		enqueue(cp, { 0x32u << 24, (((width - 1) << 2) << 12) | ((TEX_DIM - 1) << 2) });   // SetTileSize 0
	};
	load_palette(cp, PALETTE_A_ADDR);
	load_block(CI_TEXTURE_ADDR);
	set_tile(0);
	expect_palette_image(cp, "padded block, first draw", fb_addr, 0, green);
	expect_palette_image(cp, "padded block, second draw", fb_addr, 0, green);

	// The tile moves inside another load, where no load begins, and back after
	// the texture was loaded again.
	load_block(TEXTURE_ADDR);
	set_tile(1);
	load_block(CI_TEXTURE_ADDR);
	set_tile(0);
	expect_palette_image(cp, "block loaded while the tile was elsewhere", fb_addr, 0, green);

	// Two loads side by side, as for a texture and its mask. The load tile has
	// moved on to the second when the tile is set to the first, so no other tile
	// describes it any more.
	load_block(CI_TEXTURE_ADDR, 64);
	load_block(TEXTURE_ADDR);
	set_tile(64);
	expect_palette_image(cp, "block no tile points at any more", fb_addr, 0, green);
}

// The end of the texture bytes keying announced since this was last cleared.
std::atomic<uint32_t> announced_end;

void announce_read(uint32_t address, uint32_t bytes)
{
	if (address >= CI_TEXTURE_ADDR && address < CI_TEXTURE_ADDR + TEX_DIM * TEX_DIM)
		announced_end = std::max(announced_end.load(), address + bytes);
}

// One CI4 load drawn at two heights, which a pack holds as two textures.
void check_two_views(CommandProcessor &cp, uint8_t *rdram, uint32_t fb_addr, const std::string &path)
{
	constexpr unsigned row_bytes = TEX_DIM / 2;
	for (unsigned i = 0; i < row_bytes * TEX_DIM; i++)
		rdram[(CI_TEXTURE_ADDR + i) ^ 3u] = uint8_t(i * 3 + 1);
	for (unsigned i = 0; i < 256; i++)
		write16(rdram, PALETTE_A_ADDR + i * 2, rgba16(i & 31, i >> 5, NATIVE_B));
	const auto texture_crc = [&](unsigned rows) {
		return rice_crc32_wrapped(rdram, RDRAM_SIZE, CI_TEXTURE_ADDR, TEX_DIM, rows, uint32_t(TextureSize::Bpp4), row_bytes);
	};
	PHRBRecordV4 record = {};
	record.formatsize = formatsize_key(TextureFormat::CI, TextureSize::Bpp4);
	record.sampled_low32 = texture_crc(TEX_DIM / 2);
	const uint32_t palette = rice_crc32_wrapped(rdram, RDRAM_SIZE, PALETTE_A_ADDR, 16, 1, 2, 32);
	const uint8_t half = 0xc0, whole = 0x80;
	const bool written = write_pack(path, record, { { palette, flat(half, 0) },
	                                { palette, flat(0, whole), TEX_DIM, TEX_DIM, texture_crc(TEX_DIM) } });
	cp.configure_hires_replacement(true, { path });
	if (!written || cp.get_hires_pack_status().state != HiresPackState::Loaded)
	{
		fail("two views: the pack did not load");
		return;
	}
	const uint32_t ci16 = (2u << 21) | (2u << 19), ci4 = 2u << 21;
	const auto set_rows = [&](unsigned rows) {
		enqueue(cp, { 0x27u << 24, 0 });                                                   // SyncPipe
		enqueue(cp, { 0x32u << 24, (((TEX_DIM - 1) << 2) << 12) | ((rows - 1) << 2) });    // SetTileSize 0
	};
	load_palette(cp, PALETTE_A_ADDR);
	enqueue(cp, { (0x3du << 24) | ci16, CI_TEXTURE_ADDR });                                // SetTextureImage
	enqueue(cp, { (0x35u << 24) | ci16, 7u << 24 });                                       // SetTile 7
	enqueue(cp, { 0x31u << 24, 0 });                                                       // SyncLoad
	enqueue(cp, { 0x33u << 24, (7u << 24) | ((row_bytes * TEX_DIM / 2 - 1) << 12) | (2048 / (row_bytes / 8)) }); // LoadBlock 7
	enqueue(cp, { 0x27u << 24, 0 });                                                       // SyncPipe
	enqueue(cp, { (0x35u << 24) | ci4 | ((row_bytes / 8) << 9), (1u << 19) | (1u << 9) }); // SetTile 0, clamped
	set_rows(TEX_DIM / 2);
	expect_palette_image(cp, "half of the load", fb_addr, half, 0);
	// The larger view is keyed at its draw, with no load to announce the read.
	announced_end = 0;
	cp.set_hires_host_read_hook(announce_read);
	set_rows(TEX_DIM);
	expect_palette_image(cp, "the whole load", fb_addr, 0, whole);
	if (announced_end < CI_TEXTURE_ADDR + row_bytes * TEX_DIM)
		fail("the whole load: keying read RDRAM without announcing it");
	cp.set_hires_host_read_hook(nullptr);
	set_rows(TEX_DIM / 2);
	expect_palette_image(cp, "half of the load again", fb_addr, half, 0);
}

// A strip of 32x6 texels whose tile ends one row, or one row and one column, too
// far: what follows it in memory is not part of the picture.
void check_strips(CommandProcessor &cp, uint8_t *rdram, uint32_t fb_addr, const std::string &path)
{
	constexpr unsigned rows = 6, pitch = TEX_DIM;
	constexpr uint32_t addr = 0x140000;
	// Away from the corner, which the VI crops.
	constexpr unsigned LEFT = 16, TOP = 16;
	for (unsigned i = 0; i < pitch * TEX_DIM; i++)
		write16(rdram, addr + i * 2, uint16_t((i * 2654435761u) >> 16) | 1u);
	const auto key = [&](unsigned w, unsigned h) {
		return rice_crc32_wrapped(rdram, RDRAM_SIZE, addr, w, h, uint32_t(TextureSize::Bpp16), pitch * 2);
	};
	struct Shape
	{
		const char *name;
		bool block;
		unsigned width, tile_width, tile_rows;
	};
	const Shape shapes[] = {
		{ "LoadTile, a row too long", false, 32, 32, 7 },
		{ "LoadBlock, a row too long", true, 32, 32, 7 },
		{ "LoadTile, a row and a column too long", false, 31, 32, 7 },
		{ "LoadBlock, a column too long", true, 31, 32, 6 },
	};
	const uint32_t rgba16_image = 2u << 19, line = (pitch * 2 / 8) << 9;
	for (const Shape &shape : shapes)
	{
		const auto load = [&]() {
			enqueue(cp, { (0x3du << 24) | rgba16_image | (pitch - 1), addr });                 // SetTextureImage
			enqueue(cp, { (0x35u << 24) | rgba16_image | line, 7u << 24 });                    // SetTile 7
			enqueue(cp, { 0x31u << 24, 0 });                                                   // SyncLoad
			if (shape.block)
				enqueue(cp, { 0x33u << 24, (7u << 24) | ((pitch * 7 - 1) << 12) | (2048 / (pitch * 2 / 8)) }); // LoadBlock 7
			else
				enqueue(cp, { 0x34u << 24, (7u << 24) | (((shape.tile_width - 1) << 2) << 12) | ((shape.tile_rows - 1) << 2) }); // LoadTile 7
			enqueue(cp, { 0x27u << 24, 0 });                                                   // SyncPipe
			enqueue(cp, { (0x35u << 24) | rgba16_image | line, (1u << 19) | (1u << 9) });      // SetTile 0, clamped
			enqueue(cp, { 0x32u << 24, (((shape.tile_width - 1) << 2) << 12) | ((shape.tile_rows - 1) << 2) }); // SetTileSize 0
		};
		const auto draw_rows = [&](unsigned first, unsigned count, unsigned width) {
			enqueue(cp, { (0x24u << 24) | (((LEFT + width) << 2) << 12) | ((TOP + first + count) << 2),
			              ((LEFT << 2) << 12) | ((TOP + first) << 2),
			              first << 5, (0x400u << 16) | 0x400u });                               // TextureRectangle, one to one
		};
		const auto begin = [&]() {
			enqueue(cp, { (0x3fu << 24) | rgba16_image | (FB_WIDTH - 1), fb_addr });           // SetColorImage
			enqueue(cp, { (0x2du << 24), ((FB_DIM << 2) << 12) | (FB_DIM << 2) });             // SetScissor
			enqueue(cp, { (0x2fu << 24) | (3u << 20), 0 });                                    // SetOtherModes: fill
			enqueue(cp, { 0x37u << 24, 0 });                                                   // SetFillColor
			enqueue(cp, { (0x36u << 24) | (((FB_DIM - 1) << 2) << 12) | ((FB_DIM - 1) << 2), 0 }); // FillRectangle
			enqueue(cp, { 0x27u << 24, 0 });                                                   // SyncPipe
			// 1-cycle, bilinear, no dither; colour and alpha = TEXEL0.
			enqueue(cp, { (0x2fu << 24) | (1u << 13) | (1u << 11) | (1u << 10) | (3u << 6) | (3u << 4), 0 });
			enqueue(cp, { (0x3cu << 24) | (15u << 20) | (31u << 15) | (7u << 12) | (7u << 9) | (15u << 5) | 31u,
			              (15u << 28) | (15u << 24) | (7u << 21) | (7u << 18) | (1u << 15) | (7u << 12) | (1u << 9) |
			              (1u << 6) | (7u << 3) | 1u });
		};
		const auto finish_draws = [&]() {
			enqueue(cp, { 0x29u << 24, 0 });                                                   // SyncFull
			cp.wait_for_timeline(cp.signal_timeline());
		};
		// How many pixels the presented image shows in this colour.
		const auto count = [&](uint8_t red, uint8_t green) {
			unsigned w = 0, h = 0, n = 0;
			for (const RGBA &p : scan(cp, fb_addr, w, h))
				n += p.r == red && p.g == green && p.b == (REPLACEMENT_B & 0xf8);
			return n / (w / FB_WIDTH);
		};
		const auto attach = [&](const std::vector<PackImage> &images) {
			PHRBRecordV4 record = {};
			record.formatsize = formatsize_key(TextureFormat::RGBA, TextureSize::Bpp16);
			record.sampled_low32 = images[0].texture_crc;
			std::vector<PackImage> pack = images;
			pack[0].texture_crc = 0;
			cp.configure_hires_replacement(false, {});
			const bool written = write_pack(path, record, pack);
			cp.configure_hires_replacement(true, { path });
			if (written && cp.get_hires_pack_status().state == HiresPackState::Loaded)
				return true;
			fail(std::string(shape.name) + ": the pack did not load");
			return false;
		};
		const auto image = [&](uint8_t red, uint8_t green, uint32_t crc) {
			PackImage out = { 0, flat(red, green) };
			out.texture_crc = crc;
			return out;
		};
		const uint32_t read_key = key(shape.width, rows), tile_key = key(shape.tile_width, shape.tile_rows);
		const unsigned pixels = shape.width * rows;
		const auto expect = [&](const char *what, unsigned got, unsigned want) {
			printf("strip, %s, %s: %u of %u\n", shape.name, what, got, want);
			if (got != want)
				fail(std::string("strip, ") + shape.name + ": " + what);
		};

		// Only the size read is in the pack. A draw of the whole tile has no
		// picture there and keeps the game's own, then the strip shows its again.
		if (!attach({ image(0xc0, 0, read_key) }))
			return;
		begin();
		load();
		draw_rows(0, rows, shape.width);
		finish_draws();
		expect("pixels from the pack at the size read", count(0xc0, 0), pixels);
		if (shape.tile_rows > rows)
		{
			draw_rows(0, shape.tile_rows, shape.tile_width);
			finish_draws();
			expect("pixels from the pack when the whole tile shows", count(0xc0, 0), 0);
		}
		draw_rows(0, rows, shape.width);
		draw_rows(0, rows, shape.width);
		finish_draws();
		expect("pixels from the pack after that", count(0xc0, 0), pixels);
		expect("lookups for one load", unsigned(cp.get_hires_rule_counters().compat_read_size_lookups), 1);

		// A savestate holds the same with and without the pack, and one loaded
		// after the texture was replaced shows the strip again.
		std::vector<uint8_t> state, without_pack;
		save_state(cp, state);
		const auto draw_black = [&]() {
			begin();
			enqueue(cp, { 0x29u << 24, 0 });                                                   // SyncFull
			cp.wait_for_timeline(cp.signal_timeline());
		};
		draw_black();
		expect("pixels before the savestate", count(0xc0, 0), 0);
		load_state(cp, state);
		draw_rows(0, rows, shape.width);
		finish_draws();
		expect("pixels from the pack after a savestate", count(0xc0, 0), pixels);
		if (!attach({ image(0xc0, 0, read_key) }))
			return;
		cp.power_on();
		begin();
		load();
		draw_rows(0, rows, shape.width);
		finish_draws();
		save_state(cp, state);
		cp.configure_hires_replacement(false, {});
		cp.power_on();
		begin();
		load();
		draw_rows(0, rows, shape.width);
		finish_draws();
		save_state(cp, without_pack);
		if (state != without_pack)
			fail(std::string("strip, ") + shape.name + ": the pack changes the savestate");
		if (!attach({ image(0xc0, 0, read_key) }))
			return;

		// Two rows short of the tile, or from its second row on: not this rule's.
		if (shape.tile_rows > rows)
		{
			begin();
			load();
			draw_rows(0, rows - 1, shape.width);
			draw_rows(1, rows, shape.width);
			finish_draws();
			expect("lookups for other parts of the tile", unsigned(cp.get_hires_rule_counters().compat_read_size_lookups), 0);
		}

		// Both sizes are in the pack: the tile's own size wins, as before.
		if (!attach({ image(0xc0, 0, read_key), image(0, 0x80, tile_key) }))
			return;
		begin();
		load();
		draw_rows(0, rows, shape.width);
		finish_draws();
		expect("pixels under the tile's own key", count(0, 0x80), pixels);
		expect("lookups beside a hit", unsigned(cp.get_hires_rule_counters().compat_read_size_lookups), 0);

		// Neither is: one lookup for each load, however often it is drawn.
		if (!attach({ image(0xc0, 0, read_key ^ 1u) }))
			return;
		begin();
		for (unsigned loads = 0; loads < 2; loads++)
		{
			load();
			for (unsigned draws = 0; draws < 5; draws++)
				draw_rows(0, rows, shape.width);
		}
		finish_draws();
		expect("lookups for two loads the pack does not have",
		       unsigned(cp.get_hires_rule_counters().compat_read_size_lookups), 2);
		expect("draws that knew", unsigned(cp.get_hires_rule_counters().compat_read_size_known_misses), 8);
	}
}

constexpr uint32_t PICTURE_ADDR = 0x300000, PICTURE_2_ADDR = 0x320000, PICTURE_IMAGE = 0x400000;
constexpr unsigned PICTURE_ROWS = 24, STRIP_ROWS = 6;

// A picture whose right quarter is transparent white, drawn without its alpha. The
// white is an exporter's leftover in a colour texture and may be data in an
// intensity one (rdp_hires_edge_fill.hpp).
void check_hidden_edge(CommandProcessor &cp, uint8_t *rdram, uint32_t fb_addr, const std::string &path,
                       const char *name, TextureFormat format, bool key_has_format, bool filled)
{
	for (unsigned i = 0; i < TEX_DIM * TEX_DIM; i++)
		write16(rdram, CI_TEXTURE_ADDR + i * 2, uint16_t(i * 77 + 1));
	std::vector<uint8_t> image = flat(0xc0, 0);
	for (unsigned i = 0; i < TEX_DIM * TEX_DIM; i++)
		if (i % TEX_DIM >= TEX_DIM * 3 / 4)
			std::copy_n("\xff\xff\xff\0", 4, &image[4 * i]);
	PHRBRecordV4 record = {};
	record.sampled_low32 = rice_crc32_wrapped(rdram, RDRAM_SIZE, CI_TEXTURE_ADDR, TEX_DIM, TEX_DIM,
	                                          uint32_t(TextureSize::Bpp16), TEX_DIM * 2);
	record.formatsize = key_has_format ? formatsize_key(format, TextureSize::Bpp16) : 0;
	const bool written = write_pack(path, record, { { 0, image } });
	cp.configure_hires_replacement(true, { path });
	if (!written || cp.get_hires_pack_status().state != HiresPackState::Loaded)
	{
		fail(std::string("hidden edge, ") + name + ": the pack did not load");
		return;
	}
	const uint32_t bits16 = (uint32_t(format) << 21) | (2u << 19), line = (TEX_DIM * 2 / 8) << 9;
	enqueue(cp, { 0x27u << 24, 0 });                                                        // SyncPipe
	enqueue(cp, { (0x3du << 24) | bits16, CI_TEXTURE_ADDR });                               // SetTextureImage
	enqueue(cp, { (0x35u << 24) | bits16, 7u << 24 });                                      // SetTile 7
	enqueue(cp, { 0x31u << 24, 0 });                                                        // SyncLoad
	enqueue(cp, { 0x33u << 24, (7u << 24) | ((TEX_DIM * TEX_DIM - 1) << 12) | (2048 / (TEX_DIM * 2 / 8)) }); // LoadBlock 7
	enqueue(cp, { 0x27u << 24, 0 });                                                        // SyncPipe
	enqueue(cp, { (0x35u << 24) | bits16 | line, (1u << 19) | (1u << 9) });                 // SetTile 0, clamped
	enqueue(cp, { 0x32u << 24, (((TEX_DIM - 1) << 2) << 12) | ((TEX_DIM - 1) << 2) });      // SetTileSize 0
	enqueue(cp, { (0x3fu << 24) | (2u << 19) | (FB_WIDTH - 1), fb_addr });                  // SetColorImage, RGBA16
	enqueue(cp, { (0x2du << 24), ((FB_DIM << 2) << 12) | (FB_DIM << 2) });                  // SetScissor
	enqueue(cp, { (0x2fu << 24) | (1u << 13) | (1u << 11) | (1u << 10) | (3u << 6) | (3u << 4), 0 }); // opaque, no palette
	// TEXEL0 for the colour, one for the alpha.
	enqueue(cp, { (0x3cu << 24) | (15u << 20) | (31u << 15) | (7u << 12) | (7u << 9) | (15u << 5) | 31u,
	              (15u << 28) | (15u << 24) | (7u << 21) | (7u << 18) | (1u << 15) | (7u << 12) | (6u << 9) |
	              (1u << 6) | (7u << 3) | 6u });
	// Half a texel per pixel: the whole texture, with the strip.
	enqueue(cp, { (0x24u << 24) | ((FB_DIM << 2) << 12) | (FB_DIM << 2), 0, (32u << 16) | 32u, (0x200u << 16) | 0x200u });
	enqueue(cp, { 0x29u << 24, 0 });                                                        // SyncFull
	cp.wait_for_timeline(cp.signal_timeline());

	unsigned width = 0, height = 0, white = 0, picture = 0;
	for (const RGBA &c : scan(cp, fb_addr, width, height))
	{
		white += c.r >= 0xf8 && c.g >= 0xf8 && c.b >= 0xf8;
		picture += c.r == 0xc0 && c.g == 0 && c.b == (REPLACEMENT_B & 0xf8);
	}
	printf("hidden edge, %s: %u pixels of the picture, %u white\n", name, picture, white);
	const bool right = filled ? white == 0 && picture >= FB_DIM * FB_DIM : white >= FB_DIM * FB_DIM / 8;
	if (!right || !picture)
		fail(std::string("hidden edge, ") + name + (filled ? ": the white shows" : ": the white was painted over"));
}

void set_color_image(CommandProcessor &cp, uint32_t addr, unsigned width)
{
	enqueue(cp, { 0x27u << 24, 0 });                                          // SyncPipe
	enqueue(cp, { (0x3fu << 24) | (2u << 19) | (width - 1), addr });          // SetColorImage, RGBA16
	enqueue(cp, { (0x2du << 24), ((width << 2) << 12) | (240u << 2) });       // SetScissor
}

// Copies `rows` rows of `width` texels to the colour image, from `row` on.
void copy_strip(CommandProcessor &cp, uint32_t source, unsigned width, unsigned row, unsigned rows, bool block,
                bool alpha_compare = false)
{
	const uint32_t rgba16_bits = 2u << 19;
	// Ocarina of Time leaves 24 bytes between the rows of a tile in TMEM.
	const uint32_t line = (width * 2 / 8 + (block ? 0 : 3)) << 9;
	enqueue(cp, { (0x2fu << 24) | (2u << 20), alpha_compare ? 1u : 0u });     // SetOtherModes: COPY
	enqueue(cp, { (0x3du << 24) | rgba16_bits | (width - 1), source });       // SetTextureImage
	enqueue(cp, { (0x35u << 24) | rgba16_bits | (block ? 0 : line), 7u << 24 }); // SetTile 7
	enqueue(cp, { 0x31u << 24, 0 });                                          // SyncLoad
	if (block)
		enqueue(cp, { 0x33u << 24, (7u << 24) | ((width * rows - 1) << 12) | (2048 / (width * 2 / 8)) });
	else
		enqueue(cp, { 0x34u << 24, (7u << 24) | (((width - 1) << 2) << 12) | ((rows - 1) << 2) });
	enqueue(cp, { 0x27u << 24, 0 });                                          // SyncPipe
	enqueue(cp, { (0x35u << 24) | rgba16_bits | line, 0 });                   // SetTile 0
	enqueue(cp, { 0x32u << 24, 0 });                                          // SetTileSize 0, as both games leave it
	enqueue(cp, { (0x24u << 24) | (((width - 1) << 2) << 12) | ((row + rows - 1) << 2), (row << 2), 0,
	              (4u << 26) | (1u << 10) });                                 // TextureRectangle
}

void copy_picture(CommandProcessor &cp, uint32_t source, unsigned first_row = 0, unsigned end_row = PICTURE_ROWS)
{
	for (unsigned row = first_row; row < end_row; row += STRIP_ROWS)
		copy_strip(cp, source + row * FB_WIDTH * 2, FB_WIDTH, row, STRIP_ROWS, false);
}

void finish(CommandProcessor &cp)
{
	enqueue(cp, { 0x29u << 24, 0 });                                          // SyncFull
	cp.wait_for_timeline(cp.signal_timeline());
}

// What the first `rows` rows present: every pixel must be one or the other.
enum class Shown { Native, Replacement, Mixed };
Shown shown(CommandProcessor &cp, uint32_t image, unsigned rows)
{
	unsigned width = 0, height = 0, native = 0, replacement = 0;
	const std::vector<RGBA> pixels = scan(cp, image, width, height);
	for (const RGBA &c : pixels)
	{
		native += c.b == NATIVE_B << 3;
		replacement += c.b == (REPLACEMENT_B & 0xf8);
	}
	if (native >= rows * FB_WIDTH && !replacement)
		return Shown::Native;
	if (replacement >= rows * FB_WIDTH && !native)
		return Shown::Replacement;
	fprintf(stderr, "picture: %u native and %u replacement pixels of %u\n", native, replacement, rows * FB_WIDTH);
	return Shown::Mixed;
}

void check_picture_copy(CommandProcessor &cp, uint8_t *rdram, const std::string &path)
{
	const auto texel = [](unsigned x, unsigned y) { return rgba16((x * 7 + y) & 31, (y * 5 + x / 32) & 31, NATIVE_B); };
	const auto fill_source = [&](uint32_t addr, unsigned shift) {
		for (unsigned y = 0; y < PICTURE_ROWS + 1; y++)
			for (unsigned x = 0; x < FB_WIDTH; x++)
				write16(rdram, addr + 2 * (y * FB_WIDTH + x), texel(x + shift, y));
	};
	fill_source(PICTURE_ADDR, 0);
	fill_source(PICTURE_2_ADDR, 3);
	const auto checksum = [&](uint32_t addr, unsigned rows) {
		return rice_crc32_wrapped(rdram, RDRAM_SIZE, addr, FB_WIDTH, rows, uint32_t(TextureSize::Bpp16), FB_WIDTH * 2);
	};
	std::vector<uint8_t> flat;
	for (unsigned i = 0; i < FB_WIDTH * PICTURE_ROWS; i++)
		flat.insert(flat.end(), { 0x80, 0x40, REPLACEMENT_B, 0xff });
	const auto load_pack = [&](uint32_t crc, unsigned rows) {
		PHRBRecordV4 record = {};
		record.formatsize = formatsize_key(TextureFormat::RGBA, TextureSize::Bpp16);
		record.sampled_low32 = crc;
		std::vector<uint8_t> image(flat.begin(), flat.begin() + 4 * FB_WIDTH * rows);
		if (!write_pack(path, record, { { 0, image, FB_WIDTH, rows } }))
			fail("picture: writing the pack");
		cp.configure_hires_replacement(false, {});
		cp.configure_hires_replacement(true, { path });
		if (cp.get_hires_pack_status().state != HiresPackState::Loaded)
			fail("picture: pack did not load");
	};
	uint32_t image = PICTURE_IMAGE;
	const auto next_image = [&] {
		image += 0x28000;
		memset(rdram + image, 0, 0x28000);
		set_color_image(cp, image, FB_WIDTH);
	};
	const auto expect_native_texels = [&](const char *name, uint32_t source, unsigned rows) {
		unsigned diffs = 0;
		for (uint32_t offset = 0; offset < rows * FB_WIDTH * 2; offset += 2)
			diffs += read16(rdram, image + offset) != read16(rdram, source + offset);
		if (diffs)
			fail(std::string("picture, ") + name + ": native RDRAM differs from the game's texels in " +
			     std::to_string(diffs) + " pixels");
	};
	const auto expect = [&](const char *name, Shown wanted, unsigned rows = PICTURE_ROWS) {
		const bool ok = shown(cp, image, rows) == wanted;
		printf("picture, %s: %s\n", name, ok ? (wanted == Shown::Native ? "native, whole" : "replaced, whole") : "WRONG");
		if (!ok)
			fail(std::string("picture, ") + name);
	};

	load_pack(checksum(PICTURE_ADDR, PICTURE_ROWS), PICTURE_ROWS);
	next_image();
	copy_picture(cp, PICTURE_ADDR);
	finish(cp);
	expect("ended by SyncFull", Shown::Replacement);
	expect_native_texels("ended by SyncFull", PICTURE_ADDR, PICTURE_ROWS);

	next_image();
	copy_picture(cp, PICTURE_ADDR);
	set_color_image(cp, 0x700000, FB_WIDTH);
	finish(cp);
	expect("ended by another colour image", Shown::Replacement);

	next_image();
	copy_picture(cp, PICTURE_ADDR);
	cp.wait_for_timeline(cp.signal_timeline());
	expect("ended by a scanout", Shown::Replacement);

	// Two cases where a part stays as drawn: compared with the pack off, which
	// pixels hold the replacement and which do not.
	const auto expect_over_native = [&](const char *name, const std::vector<RGBA> &off, const auto &replaced_when) {
		unsigned width = 0, height = 0, wrong = 0, replaced = 0, kept = 0;
		const std::vector<RGBA> on = scan(cp, image, width, height);
		for (size_t i = 0; i < on.size() && on.size() == off.size(); i++)
		{
			const bool want = off[i].b == NATIVE_B << 3 && replaced_when(unsigned(i % width), unsigned(i / width));
			const bool is = on[i].b == (REPLACEMENT_B & 0xf8);
			const bool same = on[i].r == off[i].r && on[i].g == off[i].g && on[i].b == off[i].b;
			wrong += want ? !is : !same;
			replaced += is;
			kept += same && (off[i].r || off[i].g || off[i].b);
		}
		printf("picture, %s: %u pixels replaced, %u as with the pack off, %u wrong\n", name, replaced, kept, wrong);
		if (on.empty() || on.size() != off.size() || wrong || !replaced || !kept)
			fail(std::string("picture, ") + name);
	};
	const auto fill_over_picture = [&] {
		next_image();
		copy_picture(cp, PICTURE_ADDR);
		enqueue(cp, { 0x27u << 24, 0 });
		enqueue(cp, { (0x2fu << 24) | (3u << 20), 0 });                       // SetOtherModes: FILL
		enqueue(cp, { 0x37u << 24, 0xf801f801u });                            // SetFillColor: red
		enqueue(cp, { (0x36u << 24) | ((63u << 2) << 12) | (11u << 2), 0 });  // FillRectangle
		finish(cp);
	};
	unsigned width = 0, height = 0;
	cp.configure_hires_replacement(false, {});
	fill_over_picture();
	const std::vector<RGBA> filled = scan(cp, image, width, height);
	cp.configure_hires_replacement(true, { path });
	fill_over_picture();
	expect_over_native("drawn over by the next draw", filled, [](unsigned, unsigned) { return true; });

	next_image();
	copy_picture(cp, PICTURE_ADDR, 0, PICTURE_ROWS - STRIP_ROWS);
	finish(cp);
	expect("stopped early", Shown::Native, PICTURE_ROWS - STRIP_ROWS);

	next_image();
	copy_picture(cp, PICTURE_ADDR + FB_WIDTH * 2);
	finish(cp);
	expect("scrolled by a row", Shown::Native);

	// Two pictures in one frame; the pack has the first.
	next_image();
	copy_picture(cp, PICTURE_ADDR);
	const uint32_t first = image;
	next_image();
	copy_picture(cp, PICTURE_2_ADDR);
	finish(cp);
	expect("the second of two in a frame", Shown::Native);
	expect_native_texels("the second of two in a frame", PICTURE_2_ADDR, PICTURE_ROWS);
	if (shown(cp, first, PICTURE_ROWS) != Shown::Replacement)
		fail("picture, the first of two in a frame");

	// A state saved after half of the strips, loaded before the other half.
	next_image();
	copy_picture(cp, PICTURE_ADDR, 0, PICTURE_ROWS / 2);
	std::vector<uint8_t> state(CommandProcessor::live_state_size);
	save_state(cp, state);
	load_state(cp, state);
	copy_picture(cp, PICTURE_ADDR, PICTURE_ROWS / 2, PICTURE_ROWS);
	finish(cp);
	expect("a savestate loaded between the strips", Shown::Native);
	expect_native_texels("a savestate loaded between the strips", PICTURE_ADDR, PICTURE_ROWS);

	// Saving alone changes nothing.
	next_image();
	copy_picture(cp, PICTURE_ADDR, 0, PICTURE_ROWS / 2);
	save_state(cp, state);
	copy_picture(cp, PICTURE_ADDR, PICTURE_ROWS / 2, PICTURE_ROWS);
	finish(cp);
	expect("a savestate saved between the strips", Shown::Replacement);

	// The game draws into its copy of the picture, then restores it.
	const uint16_t restored = read16(rdram, PICTURE_ADDR + 5000);
	write16(rdram, PICTURE_ADDR + 5000, uint16_t(restored ^ 0x0800));
	next_image();
	copy_picture(cp, PICTURE_ADDR);
	finish(cp);
	expect("source drawn into", Shown::Native);
	expect_native_texels("source drawn into", PICTURE_ADDR, PICTURE_ROWS);
	write16(rdram, PICTURE_ADDR + 5000, restored);
	next_image();
	copy_picture(cp, PICTURE_ADDR);
	finish(cp);
	expect("source restored", Shown::Replacement);

	// The RDP draws a red box and the game copies the picture at once, in the
	// same list or in the next. A box in the source shows, although it has not
	// landed in RDRAM yet; one right behind or right before it changes nothing.
	const uint32_t first_drawn_image = image;
	const uint32_t box_bytes = 12 * FB_WIDTH * 2;
	const struct
	{
		const char *name;
		uint32_t target;
		bool in_source;
	} boxes[] = {
		{ "in the source", PICTURE_ADDR, true },
		{ "right behind the source", PICTURE_ADDR + PICTURE_ROWS * FB_WIDTH * 2, false },
		{ "right before the source", PICTURE_ADDR - box_bytes, false },
	};
	for (const auto &box : boxes)
	{
		for (const bool next_list : { false, true })
		{
			image = first_drawn_image;
			fill_source(PICTURE_ADDR, 0);
			set_color_image(cp, box.target, FB_WIDTH);
			enqueue(cp, { (0x2fu << 24) | (3u << 20), 0 });                       // fill mode
			enqueue(cp, { 0x37u << 24, 0xf801f801u });
			enqueue(cp, { (0x36u << 24) | ((63u << 2) << 12) | (11u << 2), 0 });
			enqueue(cp, { 0x27u << 24, 0 });
			if (next_list)
			{
				enqueue(cp, { 0x29u << 24, 0 });
				cp.signal_timeline();
			}
			next_image();
			copy_picture(cp, PICTURE_ADDR);
			finish(cp);
			const std::string name = std::string("box ") + box.name + (next_list ? ", drawn by the list before" : ", same list");
			if (read16(rdram, box.target) != 0xf801)
				fail("picture, " + name + ": no box in RDRAM");
			if (!box.in_source)
			{
				expect(name.c_str(), Shown::Replacement);
				continue;
			}
			unsigned width = 0, height = 0, red = 0, replacement = 0;
			for (const RGBA &c : scan(cp, image, width, height))
			{
				red += c.r == 0xf8 && !c.g && !c.b;
				replacement += c.b == (REPLACEMENT_B & 0xf8);
			}
			printf("picture, %s: %u red, %u replacement pixels\n", name.c_str(), red, replacement);
			if (!red || replacement)
				fail("picture, " + name);
			expect_native_texels(name.c_str(), PICTURE_ADDR, PICTURE_ROWS);
		}
	}
	fill_source(PICTURE_ADDR, 0);
	image = first_drawn_image;

	// The bound depth image starts inside the source, but no draw writes depth.
	// The renderer flushes draws early when it is idle, which must not show.
	for (const bool flushed : { false, true })
	{
		enqueue(cp, { 0x3eu << 24, PICTURE_ADDR + 8 });
		set_color_image(cp, 0x700000, FB_WIDTH);
		enqueue(cp, { (0x2fu << 24) | (3u << 20), 0 });                           // fill mode
		enqueue(cp, { (0x36u << 24) | ((63u << 2) << 12) | (31u << 2), 0 });
		enqueue(cp, { 0x27u << 24, 0 });
		if (flushed)
			cp.flush();
		next_image();
		copy_picture(cp, PICTURE_ADDR);
		finish(cp);
		expect(flushed ? "source in an unwritten depth image, flushed" : "source in an unwritten depth image",
		       Shown::Replacement);
		image = first_drawn_image;
	}
	enqueue(cp, { 0x3eu << 24, 0 });

	// The screen the list before copied the picture to is copied on, unchanged.
	next_image();
	copy_picture(cp, PICTURE_ADDR);
	enqueue(cp, { 0x29u << 24, 0 });
	cp.signal_timeline();
	const uint32_t screen = image;
	next_image();
	copy_picture(cp, screen);
	finish(cp);
	expect("a copy of the last list's copy", Shown::Replacement);
	image = first_drawn_image;

	// The CPU rewrites the source once the strips are loaded: the texels that
	// were copied decide, and they are what native RDRAM shows.
	next_image();
	copy_picture(cp, PICTURE_ADDR);
	save_state(cp, state); // waits for the strips without ending the copy
	fill_source(PICTURE_ADDR, 9);
	finish(cp);
	expect("source rewritten after the copy", Shown::Replacement);
	fill_source(PICTURE_ADDR, 0);

	// Resident Evil 2's shape: LoadBlock strips through a view 512 wide. The
	// 9 rows copied are 14 rows of the image and a part of one.
	const unsigned block_rows = 14;
	const auto copy_blocks = [&] {
		next_image();
		set_color_image(cp, image, 512);
		for (unsigned row = 0; row < 9; row += 4)
			copy_strip(cp, PICTURE_ADDR + row * 1024, 512, row, std::min(4u, 9 - row), true);
		set_color_image(cp, image, FB_WIDTH);
		finish(cp);
	};
	cp.configure_hires_replacement(false, {});
	copy_blocks();
	const std::vector<RGBA> blocks = scan(cp, image, width, height);
	unsigned last_line = 0; // of the part row, the last that shows any texel
	for (size_t i = 0; i < blocks.size(); i++)
		if (blocks[i].b)
			last_line = unsigned(i / width);
	load_pack(checksum(PICTURE_ADDR, block_rows), block_rows);
	copy_blocks();
	expect_over_native("block strips 512 wide", blocks, [=](unsigned, unsigned y) { return y != last_line; });
	expect_native_texels("block strips 512 wide", PICTURE_ADDR, block_rows);

	// While the image loads the native picture shows, whole.
	setenv("PARALLEL_RDP_HIRES_LOAD", "async", 1);
	load_pack(checksum(PICTURE_ADDR, PICTURE_ROWS), PICTURE_ROWS);
	setenv("PARALLEL_RDP_HIRES_LOAD", "sync", 1);
	unsigned native_frames = 0;
	Shown now = Shown::Native;
	for (unsigned frame = 0; frame < 2000 && now == Shown::Native; frame++)
	{
		set_color_image(cp, image, FB_WIDTH);
		copy_picture(cp, PICTURE_ADDR);
		finish(cp);
		now = shown(cp, image, PICTURE_ROWS);
		native_frames += now == Shown::Native;
		cp.begin_frame_context();
		if (now == Shown::Native)
			usleep(1000);
	}
	printf("picture, still loading: %u native frame(s), then the replacement\n", native_frames);
	if (now != Shown::Replacement || !native_frames)
		fail("picture, still loading");
	cp.configure_hires_replacement(false, {});
}

// A savestate without RDP registers loads the ones a powered-on RDP has.
void check_live_state_reset(CommandProcessor &cp)
{
	std::vector<uint8_t> used(CommandProcessor::live_state_size), reset(used), fresh(used);
	load_palette(cp, PALETTE_A_ADDR);
	save_state(cp, used);
	cp.reset_live_state();
	save_state(cp, reset);
	cp.power_on();
	save_state(cp, fresh);
	const auto tmem = [](const std::vector<uint8_t> &s) { return std::vector<uint8_t>(s.begin() + 1024, s.end()); };
	if (used == fresh || tmem(used) == tmem(fresh))
		fail("live state reset: nothing to reset");
	if (reset != fresh)
		fail("live state reset: not a powered-on RDP's registers and TMEM");

	// A tile mask is a shift count: one from a damaged state comes back within SetTile's.
	const auto save_with_mask_t = [&](uint32_t mask, std::vector<uint8_t> &state) {
		enqueue(cp, { (0x35u << 24) | (4u << 21) | (1u << 19), (5u << 24) | (mask << 14) });
		save_state(cp, state);
	};
	save_with_mask_t(3, used);
	save_with_mask_t(4, reset);
	const size_t at = size_t(std::mismatch(used.begin(), used.end(), reset.begin()).first - used.begin());
	if (at >= 1024)
		fail("live state: a tile's mask is not in the state");
	else
	{
		used[at] = 200;
		load_state(cp, used);
		save_state(cp, reset);
		if (reset[at] != 10)
			fail("live state: a tile mask of 200 loads as " + std::to_string(reset[at]));
	}
	cp.power_on();
}

// The rectangle of expect_palette_image alone, with whatever registers and TMEM the RDP has.
void draw_with_current_state(CommandProcessor &cp)
{
	enqueue(cp, { (0x24u << 24) | ((FB_DIM << 2) << 12) | (FB_DIM << 2), 0, (32u << 16) | 32u, (0x100u << 16) | 0x100u });
	enqueue(cp, { 0x29u << 24, 0 });                                          // SyncFull
	cp.wait_for_timeline(cp.signal_timeline());
}

// A display list that uses what an earlier one set draws the same after a
// load as in a run without one, whatever was drawn between save and load.
void check_live_state_continues(CommandProcessor &cp, uint8_t *rdram, uint32_t fb_addr)
{
	constexpr size_t fb_bytes = 2 * FB_WIDTH * FB_DIM;
	const auto picture = [&] { return std::vector<uint8_t>(rdram + fb_addr, rdram + fb_addr + fb_bytes); };
	const auto clear = [&] { memset(rdram + fb_addr, 0, fb_bytes); return picture(); };
	cp.configure_hires_replacement(false, {});
	load_palette(cp, PALETTE_A_ADDR);
	load_ci8_texture(cp);
	enqueue(cp, { 0x27u << 24, 0 });                                          // SyncPipe
	enqueue(cp, { (0x3fu << 24) | (2u << 19) | (FB_WIDTH - 1), fb_addr });    // SetColorImage, RGBA16
	enqueue(cp, { (0x2du << 24), ((FB_DIM << 2) << 12) | (FB_DIM << 2) });    // SetScissor
	enqueue(cp, { (0x2fu << 24) | (1u << 15) | (1u << 13) | (1u << 11) | (1u << 10) | (3u << 6) | (3u << 4), 0 });
	enqueue(cp, { (0x3cu << 24) | (15u << 20) | (31u << 15) | (7u << 12) | (7u << 9) | (15u << 5) | 31u,
	              (15u << 28) | (15u << 24) | (7u << 21) | (7u << 18) | (1u << 15) | (7u << 12) | (1u << 9) |
	              (1u << 6) | (7u << 3) | 1u });
	const std::vector<uint8_t> blank = clear();
	draw_with_current_state(cp);

	std::vector<uint8_t> saved(CommandProcessor::live_state_size), again(saved);
	save_state(cp, saved);
	save_state(cp, again);
	if (again != saved)
		fail("live state: a second save without drawing differs");
	clear();
	draw_with_current_state(cp);
	const std::vector<uint8_t> uninterrupted = picture();
	if (uninterrupted == blank)
		fail("live state: the uninterrupted run drew nothing");

	// Something else: another palette over the texture's TMEM, elsewhere.
	const auto something_else = [&] {
		load_palette(cp, PALETTE_B_ADDR);
		enqueue(cp, { (0x3fu << 24) | (2u << 19) | (FB_WIDTH - 1), fb_addr + 0x10000 });
		enqueue(cp, { (0x2fu << 24) | (3u << 20), 0 });                       // fill mode
		enqueue(cp, { (0x32u << 24), 0 });                                    // SetTileSize 0
		draw_with_current_state(cp);
	};
	something_else();
	save_state(cp, again);
	if (std::equal(saved.begin(), saved.begin() + 1024, again.begin()) ||
	    std::equal(saved.begin() + 1024, saved.end(), again.begin() + 1024))
		fail("live state: a save after other drawing holds the old registers or TMEM");
	clear();
	load_state(cp, saved);
	save_state(cp, again);
	if (again != saved)
		fail("live state: a save after a load differs from what was loaded");
	draw_with_current_state(cp);
	if (picture() != uninterrupted)
		fail("live state: the picture after a load differs from an uninterrupted run's");
}

// A draw after a load, without a texture load of its own, shows the pack image
// of the texture in the state's TMEM, not the one bound before the load.
void check_pack_image_after_load(CommandProcessor &cp, uint8_t *rdram, uint32_t fb_addr, const std::string &path)
{
	const uint32_t addr[2] = { CI_TEXTURE_ADDR, CI_TEXTURE_ADDR + TEX_DIM * TEX_DIM };
	const std::vector<std::string> packs = { path + ".a.phrb", path + ".b.phrb" };
	const auto fill = [&](unsigned at, unsigned texture) {
		for (unsigned i = 0; i < TEX_DIM * TEX_DIM; i++)
			rdram[(addr[at] + i) ^ 3u] = uint8_t(i * (texture ? 7 : 13) + 5);
	};
	PHRBRecordV4 record = {};
	record.formatsize = formatsize_key(TextureFormat::I, TextureSize::Bpp8);
	for (unsigned t = 0; t < 2; t++)
	{
		fill(t, t);
		record.sampled_low32 = rice_crc32_wrapped(rdram, RDRAM_SIZE, addr[t], TEX_DIM, TEX_DIM,
		                                          uint32_t(TextureSize::Bpp8), TEX_DIM);
		if (!write_pack(packs[t], record, { { 0, t ? flat(0, 0xf8) : flat(0xf8, 0) } }))
			fail("pack image after a load: writing the pack");
	}
	const auto load = [&](unsigned t) {
		enqueue(cp, { 0x27u << 24, 0 });
		enqueue(cp, { (0x3du << 24) | (4u << 21) | (2u << 19), addr[t] });                       // SetTextureImage, I16
		enqueue(cp, { (0x35u << 24) | (4u << 21) | (2u << 19), 7u << 24 });
		enqueue(cp, { 0x33u << 24, (7u << 24) | ((TEX_DIM * TEX_DIM / 2 - 1) << 12) | (2048 / (TEX_DIM / 8)) }); // LoadBlock
	};
	const auto render_tile = [&](unsigned offset_words) {
		enqueue(cp, { 0x27u << 24, 0 });
		enqueue(cp, { (0x35u << 24) | (4u << 21) | (1u << 19) | ((TEX_DIM / 8) << 9) | offset_words, (1u << 19) | (1u << 9) });
		enqueue(cp, { 0x32u << 24, ((TEX_DIM - 1) << 14) | ((TEX_DIM - 1) << 2) });
	};
	enum { A, B, Native };
	const auto expect = [&](const char *when, int wanted) {
		enqueue(cp, { 0x27u << 24, 0 });
		enqueue(cp, { (0x3fu << 24) | (2u << 19) | (FB_WIDTH - 1), fb_addr });
		enqueue(cp, { 0x2du << 24, ((FB_DIM << 2) << 12) | (FB_DIM << 2) });
		enqueue(cp, { (0x2fu << 24) | (1u << 13) | (1u << 11) | (1u << 10) | (3u << 6) | (3u << 4), 0 });
		enqueue(cp, { (0x3cu << 24) | (15u << 20) | (31u << 15) | (7u << 12) | (6u << 9) | (15u << 5) | 31u,
		              (15u << 28) | (15u << 24) | (7u << 21) | (7u << 18) | (1u << 15) | (7u << 12) | (6u << 9) |
		              (1u << 6) | (7u << 3) | 6u });
		draw_with_current_state(cp);
		unsigned w = 0, h = 0, seen[2] = {};
		for (const RGBA &c : scan(cp, fb_addr, w, h))
		{
			seen[A] += c.r == 0xf8 && c.g == 0 && c.b == (REPLACEMENT_B & 0xf8);
			seen[B] += c.r == 0 && c.g == 0xf8 && c.b == (REPLACEMENT_B & 0xf8);
		}
		for (int t = A; t <= B; t++)
			if (wanted == t ? seen[t] < FB_DIM * FB_DIM : seen[t] != 0)
				fail(std::string("pack image after a load, ") + when + ": image " + "AB"[t] + " on " + std::to_string(seen[t]) + " pixels");
	};

	// The loads a state names are the same with and without a pack.
	std::vector<uint8_t> state, without_pack;
	cp.configure_hires_replacement(false, {});
	cp.power_on();
	load(0);
	render_tile(0);
	save_state(cp, without_pack);
	cp.power_on();
	cp.configure_hires_replacement(true, packs);
	load(0);
	render_tile(0);
	save_state(cp, state);
	if (state != without_pack)
		fail("pack image after a load: a pack changes the state");
	expect("A drawn", A);
	save_state(cp, state);

	load(1);
	render_tile(0);
	expect("B drawn", B);
	load_state(cp, state);
	expect("back to A", A);
	std::vector<uint8_t> again;
	load_state(cp, state);
	save_state(cp, again);
	if (again != state)
		fail("pack image after a load: a save after it differs");

	// Into a renderer that has drawn nothing.
	cp.power_on();
	load_state(cp, state);
	expect("in a new renderer", A);

	// A tile set only afterwards to where the texture lies.
	load(1);
	render_tile(0);
	load_state(cp, state);
	render_tile(0x100);
	expect("a tile moved off the texture", Native);

	// The game has put B where A came from: neither image is TMEM's for certain.
	fill(0, 1);
	load(1);
	render_tile(0);
	load_state(cp, state);
	expect("the source overwritten", Native);
	fill(0, 0);

	// A state from before: which loads is unknown.
	load(1);
	render_tile(0);
	cp.load_live_state(state.data(), nullptr);
	expect("a state without the loads", Native);
	load(0);
	render_tile(0);
	expect("the next load after it", A);
	cp.configure_hires_replacement(false, {});
	for (const auto &pack : packs)
		unlink(pack.c_str());
}

// texture_load_matches() against what the renderer puts into TMEM, for loads of
// every followed kind; one changed byte of the source is seen.
void check_texture_load_matches(CommandProcessor &cp, uint8_t *rdram)
{
	constexpr uint32_t SOURCE = 0x180000, SOURCE_BYTES = 0x20000;
	uint32_t seed = 0x2545f491;
	const auto random = [&](uint32_t below) {
		seed ^= seed << 13;
		seed ^= seed >> 17;
		seed ^= seed << 5;
		return seed % below;
	};
	for (uint32_t i = 0; i < SOURCE_BYTES; i++)
		rdram[SOURCE + i] = uint8_t(random(256));
	std::vector<uint8_t> state;
	unsigned seen_changes = 0, tried = 0, refused = 0;
	for (unsigned n = 0; n < 600; n++)
	{
		const uint32_t size = 1 + random(3), block = random(2), bytes = 1u << (size - 1);
		const uint32_t image_width = 8 * (1 + random(32));
		const uint32_t width = std::min(image_width, 1 + random(block ? 256 : 64)), height = block ? 1 : 1 + random(24);
		const uint32_t row_words = (width * bytes + 7) / 8;
		uint32_t line = random(4) ? (size == 3 ? (row_words + 1) / 2 : row_words) : random(row_words + 2);
		if (block)
			line = 0;
		const uint32_t s = random(2) ? 0 : random(image_width - width + 1), t = random(2) ? 0 : random(16);
		const uint32_t offset = random(512), dt = block ? (random(4) ? 2048 / (1 + random(16)) : 0) : 0;
		cp.power_on();
		enqueue(cp, { (0x3du << 24) | (size << 19) | (image_width - 1), SOURCE + 8 * random(64) });
		enqueue(cp, { (0x35u << 24) | (size << 19) | (line << 9) | offset, 3u << 24 });
		if (block)
			enqueue(cp, { (0x33u << 24) | (s << 12) | t, (3u << 24) | ((s + width - 1) << 12) | dt });
		else
			enqueue(cp, { (0x34u << 24) | (s << 14) | (t << 2), (3u << 24) | ((s + width - 1) << 14) | ((t + height - 1) << 2) });
		save_state(cp, state);
		detail::TextureLoads loads;
		loads.restore(state.data() + CommandProcessor::live_state_size);
		if (!loads.tile(3).bound)
			continue;
		const detail::TextureLoad &load = loads.tile(3).load;
		tried++;
		char name[160];
		snprintf(name, sizeof(name), "load %u (%s, %u bits, %ux%u at %u,%u of %u, line %u, offset %u, dt %u)", n,
		         block ? "block" : "tile", 8 * bytes, width, height, s, t, image_width, line, offset, dt);
		if (!detail::texture_load_matches(load, state.data() + 1024, rdram, RDRAM_SIZE))
		{
			// The renderer leaves out the half pair that ends some 32-bit blocks, and
			// keeps the first row of those that wrap around TMEM. Such a tile draws
			// the game's texture.
			if (size == 3 && (block ? row_words % 2 != 0 : height * line * 8 > 2048))
				refused++;
			else
				fail(std::string("RDRAM check: not what TMEM holds after ") + name);
			continue;
		}
		// The last row's first group is in TMEM whatever overlaps.
		uint8_t &byte = rdram[(load.source_address() + (load.height() - 1) * load.row_bytes() + random(8)) ^ 3u];
		byte ^= 0x10;
		const bool seen = !detail::texture_load_matches(load, state.data() + 1024, rdram, RDRAM_SIZE);
		byte ^= 0x10;
		seen_changes += seen;
		if (!seen && line >= row_words)
			fail(std::string("RDRAM check: a changed byte is missed after ") + name);
	}
	if (tried < 500 || refused > tried / 50 || seen_changes < tried * 3 / 4)
		fail("RDRAM check: " + std::to_string(tried) + " loads, " + std::to_string(refused) + " refused, " + std::to_string(seen_changes) + " changes seen");
}

// Counts the shader compiles this thread waits for.
struct CompileStalls : Util::LoggingInterface
{
	unsigned count = 0;
	bool log(const char *, const char *fmt, va_list) override
	{
		count += strstr(fmt, "Stalled compile") != nullptr;
		return false;
	}
	CompileStalls() { Util::set_thread_logging_interface(this); }
	~CompileStalls() override { Util::set_thread_logging_interface(nullptr); }
};

// At 2x with a pack image twice the picture's size every output pixel shows one
// texel of it. No frame waits for the picture's shader: the attach built it. Red and green repeat the native texel; blue tells the four texels
// of a native pixel apart. With alpha compare, a transparent texel leaves what
// the strips drew.
void check_picture_scaled(CommandProcessor &cp, uint8_t *rdram, const std::string &path)
{
	constexpr uint8_t BLUE[4] = { 0x48, 0x58, 0x68, 0x78 };
	const auto native = [](unsigned x, unsigned y) { return rgba16((x * 7 + y) & 31, (y * 5 + x / 32) & 31, NATIVE_B); };
	const auto transparent = [](unsigned x, unsigned y) { return (x / 3 + y) % 5 == 0; };
	std::vector<uint8_t> image;
	for (unsigned y = 0; y < PICTURE_ROWS * 2; y++)
		for (unsigned x = 0; x < FB_WIDTH * 2; x++)
		{
			const uint16_t texel = native(x / 2, y / 2);
			image.insert(image.end(), { uint8_t((texel >> 11) << 3), uint8_t(((texel >> 6) & 31) << 3),
			                            BLUE[(y & 1) * 2 + (x & 1)], uint8_t(transparent(x, y) ? 0 : 0xff) });
		}
	for (unsigned y = 0; y < PICTURE_ROWS; y++)
		for (unsigned x = 0; x < FB_WIDTH; x++)
			write16(rdram, PICTURE_ADDR + 2 * (y * FB_WIDTH + x), native(x, y));
	PHRBRecordV4 record = {};
	record.formatsize = formatsize_key(TextureFormat::RGBA, TextureSize::Bpp16);
	record.sampled_low32 = rice_crc32_wrapped(rdram, RDRAM_SIZE, PICTURE_ADDR, FB_WIDTH, PICTURE_ROWS,
	                                          uint32_t(TextureSize::Bpp16), FB_WIDTH * 2);
	if (!write_pack(path, record, { { 0, image, FB_WIDTH * 2, PICTURE_ROWS * 2 } }))
		fail("scaled picture: writing the pack");

	uint32_t target = PICTURE_IMAGE;
	const auto show = [&](bool alpha_compare, bool fill_first, unsigned &width, unsigned &height) {
		target += 0x28000;
		memset(rdram + target, 0, 0x28000);
		set_color_image(cp, target, FB_WIDTH);
		if (fill_first)
		{
			enqueue(cp, { (0x2fu << 24) | (3u << 20), 0 });                   // SetOtherModes: FILL
			enqueue(cp, { 0x37u << 24, 0xf801f801u });                        // SetFillColor: red
			enqueue(cp, { (0x36u << 24) | ((63u << 2) << 12) | (11u << 2), 0 }); // FillRectangle
			enqueue(cp, { 0x27u << 24, 0 });
		}
		for (unsigned row = 0; row < PICTURE_ROWS; row += STRIP_ROWS)
			copy_strip(cp, PICTURE_ADDR + row * FB_WIDTH * 2, FB_WIDTH, row, STRIP_ROWS, false, alpha_compare);
		finish(cp);
		return scan(cp, target, width, height);
	};
	const struct
	{
		const char *name;
		bool alpha_compare, fill_first;
	} cases[] = { { "opaque", false, false }, { "after another draw", false, true }, { "alpha compare", true, false } };
	for (const auto &c : cases)
	{
		unsigned width = 0, height = 0;
		cp.configure_hires_replacement(false, {});
		const std::vector<RGBA> off = show(c.alpha_compare, c.fill_first, width, height);
		cp.configure_hires_replacement(true, { path });
		std::vector<RGBA> on;
		{
			CompileStalls stalls;
			on = show(c.alpha_compare, c.fill_first, width, height);
			if (stalls.count)
				fail(std::string("picture at 2x, ") + c.name + ": the frame waited for " + std::to_string(stalls.count) +
				     " shader compile(s)");
		}
		const unsigned step = width / (FB_WIDTH * 2); // The VI repeats samples across.
		// The VI blanks some columns at the sides: look for the first line in the middle.
		unsigned wrong = 0, checked = 0, kept = 0;
		unsigned top = 0;
		while (step && top < height && !off[size_t(top) * width + width / 2].b)
			top++;
		for (unsigned y = 0; step && on.size() == off.size() && y < PICTURE_ROWS * 2 && top + y < height; y++)
			for (unsigned x = 0; x < FB_WIDTH * 2; x++)
			{
				const size_t i = size_t(top + y) * width + x * step;
				if (off[i].b != NATIVE_B << 3)
					continue; // outside the VI's active area
				const bool keeps = c.alpha_compare && transparent(x, y);
				const uint8_t blue = keeps ? uint8_t(NATIVE_B << 3) : BLUE[(y & 1) * 2 + (x & 1)];
				wrong += on[i].b != blue || on[i].r != off[i].r || on[i].g != off[i].g;
				kept += keeps;
				checked++;
			}
		printf("picture at 2x, %s: scanout %ux%u, first line %u, %u pixels checked, %u of them native, %u wrong\n", c.name,
		       width, height, top, checked, kept, wrong);
		if (wrong || checked < FB_WIDTH * PICTURE_ROWS * 3 || (kept != 0) != c.alpha_compare)
			fail(std::string("picture at 2x, ") + c.name);
	}
	cp.configure_hires_replacement(false, {});
}
}

int main()
{
	const std::string icd = find_lavapipe_icd();
	if (icd.empty())
	{
		printf("SKIP: no lavapipe ICD (set VK_LAVAPIPE_ICD to override).\n");
		return 77;
	}
	// Only lavapipe: this test must never take a hardware GPU.
	setenv("VK_DRIVER_FILES", icd.c_str(), 1);
	setenv("VK_ICD_FILENAMES", icd.c_str(), 1);
	// Each pack-on draw is checked in the frame that first binds the
	// replacement, which only sync loading makes resident in time; the
	// player default (async) would show native until a later frame boundary.
	setenv("PARALLEL_RDP_HIRES_LOAD", "sync", 1);

	const char *tmp_root = getenv("TMPDIR");
	std::string dir_template = std::string(tmp_root && *tmp_root ? tmp_root : "/tmp") + "/emu-hires-renderer-XXXXXX";
	std::vector<char> dir_buf(dir_template.begin(), dir_template.end());
	dir_buf.push_back('\0');
	const char *dir = mkdtemp(dir_buf.data());
	if (!dir)
	{
		fail("mkdtemp");
		return 1;
	}

	Vulkan::Context context;
	Vulkan::Device device;
	if (!Vulkan::Context::init_loader(nullptr))
	{
		printf("SKIP: no Vulkan loader.\n");
		return 77;
	}
	context.set_system_handles({});
	if (!context.init_instance_and_device(nullptr, 0, nullptr, 0))
	{
		printf("SKIP: lavapipe device creation failed.\n");
		return 77;
	}
	device.set_context(context);
	printf("device %s\n", context.get_gpu_props().deviceName);

	auto *rdram = static_cast<uint8_t *>(aligned_alloc(64 * 1024, RDRAM_SIZE));
	memset(rdram, 0, RDRAM_SIZE);
	for (unsigned t = 0; t < TEX_DIM; t++)
		for (unsigned s = 0; s < TEX_DIM; s++)
			write16(rdram, TEXTURE_ADDR + 2 * (t * TEX_DIM + s), rgba16(s, t, NATIVE_B));

	std::vector<uint8_t> rgba(4 * TEX_DIM * TEX_DIM);
	for (unsigned t = 0; t < TEX_DIM; t++)
		for (unsigned s = 0; s < TEX_DIM; s++)
		{
			uint8_t *p = &rgba[4 * (t * TEX_DIM + s)];
			p[0] = expand5(s);
			p[1] = expand5(t);
			p[2] = REPLACEMENT_B;
			p[3] = 0xff;
		}
	const uint32_t crc = rice_crc32_wrapped(rdram, RDRAM_SIZE, TEXTURE_ADDR, TEX_DIM, TEX_DIM,
	                                        uint32_t(TextureSize::Bpp16), TEX_DIM * 2);
	const std::string pack = std::string(dir) + "/test.phrb";
	if (!write_pack(pack, rgba16_record(crc), { { 0, rgba } }))
	{
		fail("writing the pack");
		return 1;
	}

	int status = 0;
	{
		std::unique_ptr<CommandProcessor> cp(new CommandProcessor(device, rdram, 0, RDRAM_SIZE, RDRAM_SIZE / 2,
		                                                          CommandProcessorFlags(0)));
		if (!cp->device_is_supported())
		{
			printf("SKIP: lavapipe does not support the renderer.\n");
			status = 77;
		}
		else
		{
			cp->set_hires_filter(1);
			const Draw draws[] = {
				{ "clamped", false, 32 },  // texels 1 to 17, inside the clamped tile
				{ "wrapping", true, 24 * 32 }, // texels 24 to 40, across the 32-texel period
				{ "opaque", false, 32, true }, // ADR-0018: nothing reads this alpha, so it must not cut
			};
			uint32_t fb = 0x200000;
			for (const Draw &d : draws)
			{
				const uint32_t off_addr = fb, on_addr = fb + 0x10000;
				fb += 0x20000;
				cp->configure_hires_replacement(false, {});
				draw(*cp, d, off_addr);
				unsigned off_w = 0, off_h = 0;
				const std::vector<RGBA> off = scan(*cp, off_addr, off_w, off_h);
				cp->configure_hires_replacement(true, { pack });
				if (cp->get_hires_pack_status().state != HiresPackState::Loaded)
				{
					fail(std::string(d.name) + ": pack did not load");
					continue;
				}
				draw(*cp, d, on_addr);
				unsigned on_w = 0, on_h = 0;
				const std::vector<RGBA> on = scan(*cp, on_addr, on_w, on_h);

				// Native RDRAM never holds replacements (ADR-0028): the pack-on draw
				// must leave the same words there as the pack-off one.
				unsigned rdram_diffs = 0, b_native = 0;
				for (unsigned y = 0; y < FB_DIM; y++)
					for (unsigned x = 0; x < FB_DIM; x++)
					{
						const uint32_t offset = 2 * (y * FB_WIDTH + x);
						const uint16_t native = read16(rdram, off_addr + offset);
						rdram_diffs += native != read16(rdram, on_addr + offset);
						b_native += ((native >> 1) & 31u) != NATIVE_B;
					}
				if (b_native)
					fail(std::string(d.name) + ": the pack-off draw did not sample the native texture");
				if (rdram_diffs)
					fail(std::string(d.name) + ": a replacement reached native RDRAM");

				// The presented images: R and G equal everywhere, and every pixel
				// the native texture coloured carries the replacement's B instead.
				if (on_w != off_w || on_h != off_h || on.empty())
				{
					fail(std::string(d.name) + ": scanout sizes differ or are empty");
					continue;
				}
				// The VI widens 5-bit channels without replicating the high bits.
				const uint8_t native_b = uint8_t(NATIVE_B << 3), replacement_b = uint8_t(REPLACEMENT_B & 0xf8);
				unsigned rg_diffs = 0, textured = 0, b_misses = 0;
				for (size_t i = 0; i < on.size(); i++)
				{
					if (off[i].r != on[i].r || off[i].g != on[i].g)
					{
						if (!rg_diffs)
							fprintf(stderr, "%s: first R/G difference at (%u, %u): off %02x%02x on %02x%02x\n", d.name,
							        unsigned(i % on_w), unsigned(i / on_w), off[i].r, off[i].g, on[i].r, on[i].g);
						rg_diffs++;
					}
					if (off[i].b == native_b)
					{
						textured++;
						b_misses += on[i].b != replacement_b;
					}
				}
				printf("%s: scanout %ux%u, %u textured pixels, %u without the replacement's B, %u R/G differences\n",
				       d.name, on_w, on_h, textured, b_misses, rg_diffs);
				if (textured < FB_DIM * FB_DIM)
					fail(std::string(d.name) + ": the scanout does not show the drawn rectangle");
				if (b_misses)
					fail(std::string(d.name) + ": the presented draw did not sample the replacement everywhere");
				if (rg_diffs)
					fail(std::string(d.name) + ": replacement addressing differs from native addressing");
			}
			if (!failures)
				check_async_settles(*cp, draws[0], fb, pack);
			check_palette_change(*cp, rdram, fb, pack);
			check_ci4_key_kind(*cp, rdram, fb, pack);
			check_blocks(*cp, rdram, fb, pack);
			check_two_views(*cp, rdram, fb, pack);
			check_strips(*cp, rdram, fb, pack);
			check_hidden_edge(*cp, rdram, fb, pack, "RGBA16", TextureFormat::RGBA, true, true);
			check_hidden_edge(*cp, rdram, fb, pack, "IA16", TextureFormat::IA, true, false);
			check_hidden_edge(*cp, rdram, fb, pack, "IA16 keyed without a format", TextureFormat::IA, false, false);
			check_picture_copy(*cp, rdram, pack);
			check_live_state_continues(*cp, rdram, fb + 0x20000);
			check_live_state_reset(*cp);
			check_pack_image_after_load(*cp, rdram, fb + 0x20000, pack);
			check_texture_load_matches(*cp, rdram);
		}
	}
	if (!status)
	{
		// One device serves one scale.
		Vulkan::Context context_2x;
		Vulkan::Device device_2x;
		context_2x.set_system_handles({});
		if (!context_2x.init_instance_and_device(nullptr, 0, nullptr, 0))
			fail("a device for 2x");
		else
		{
			device_2x.set_context(context_2x);
			// Draws run on this thread, where CompileStalls listens.
			CommandProcessor cp(device_2x, rdram, 0, RDRAM_SIZE, RDRAM_SIZE / 2,
			                    COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT | COMMAND_PROCESSOR_FLAG_SINGLE_THREADED_COMMANDS_BIT);
			if (!cp.device_is_supported())
				fail("the renderer at 2x");
			else
				check_picture_scaled(cp, rdram, pack);
		}
	}
	free(rdram);
	unlink(pack.c_str());
	rmdir(dir);
	if (status)
		return status;
	if (failures)
		return 1;
	printf("hires renderer on lavapipe: clamped and wrapping replacement draws match native addressing, "
	       "a palette change selects its own image, the pack's mark selects its CI4 keys, and a picture copied in strips is replaced whole\n");
	return 0;
}
