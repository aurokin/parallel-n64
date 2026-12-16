// SPDX-License-Identifier: MIT
//
// Replacement trilinear LOD against the native LOD, through the real renderer
// on lavapipe.
//
// At upscale k with a k-times pack, one output pixel covers as many
// replacement texels as one native pixel covers native texels. So the
// replacement LOD must equal the native LOD the RDP computes for the same
// primitive at 1x: log2(delta / 32), delta being the native ST step per
// native pixel in 1/32 texels. LOD 0 at delta 32 and LOD 1 at delta 64.
//
// Each case draws a point-sampled perspective triangle (a rectangle) over a
// 32x32 tile whose replacement is k x 32 square, with one-texel stripes in R
// (255, 0, 255, ...), G = 255 and B = 0. Level 1 of the CPU-built mip chain
// is uniform R = 127.5, so a pixel's R is
//   127.5 + (1 - f) * (level-0 sample - 127.5)
// for LOD f in [0, 1], and uniform at LOD 1 or above. S also advances slowly
// down the rows, so a column sees every replacement subtexel phase, including
// one on a texel, where the level-0 sample is 0 or 255. The largest
// |R - 127.5| in a column window is therefore (1 - f) * 127.5, and
// f = 1 - max |R - 127.5| / 127.5.
//
// Cases, each at 1x, 2x, 4x and 8x with a pack of the same factor:
// - affine (constant W): delta 32 (LOD exactly 0), 36 (just above 0),
//   60 (just below 1) and 64 (LOD exactly 1);
// - perspective: W falls by sqrt(2) across the triangle, so delta rises from
//   32 to 64 and the native LOD from 0 to 1; checked in windows along it.
//
// --scales LIST (digits, e.g. 124 or 8) runs only those factors; with no
// argument every factor runs. The ctest entry runs 1x, 2x and 4x (peak about
// 1.5 GB). 8x alone peaks at about 4.8 GB, over the default suite's 4 GB cap,
// so its own entry is in the heavy tier (run-tests.sh --profile emu-heavy).
//
// Exit 77 (skip) when no lavapipe ICD is installed. The test never selects a
// hardware driver.
#include "rdp_device.hpp"
#include "texture_keying.hpp"
#include "context.hpp"
#include "device.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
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

constexpr size_t RDRAM_SIZE = 8 * 1024 * 1024;
constexpr uint32_t TEXTURE_ADDR = 0x100000;
constexpr uint32_t FB_ADDR = 0x200000;
constexpr unsigned TEX_DIM = 32;
constexpr unsigned FB_WIDTH = 320;
constexpr unsigned FB_HEIGHT = 240;
constexpr unsigned BAND_X = 16;   // left edge of every triangle, native pixels
constexpr unsigned BAND_W = 64;   // triangle width, native pixels
constexpr unsigned BAND_H = 32;   // triangle height, native rows
constexpr unsigned BAND_GAP = 8;
constexpr double W0 = 32767.0;    // W at the left edge; st = S there (s1.15 W of 1)
constexpr double DS_DY = 1.0;     // S per native row: sweeps a whole texel of subtexel phase down a column at 1x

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

// RDRAM holds big-endian halfwords in host-order 32-bit words.
void write16(uint8_t *rdram, uint32_t addr, uint16_t value)
{
	memcpy(rdram + (addr ^ 2u), &value, sizeof(value));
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

// One record keyed as LoadTile keys a 32x32 RGBA16 load at TMEM 0, one RGBA8 asset.
bool write_pack(const std::string &path, uint32_t texture_crc, unsigned dim, const std::vector<uint8_t> &rgba)
{
	const std::string strings = std::string("policy") + '\0' + "replacement" + '\0' + "sampled" + '\0';
	PHRBHeader header = {};
	memcpy(header.magic, "PHRB", 4);
	header.version = 7;
	header.record_count = 1;
	header.asset_count = 1;
	header.record_table_offset = sizeof(PHRBHeader);
	header.asset_table_offset = header.record_table_offset + sizeof(PHRBRecordV4);
	header.string_table_offset = header.asset_table_offset + sizeof(PHRBAssetV7);
	header.blob_offset = header.string_table_offset + uint32_t(strings.size());

	const uint16_t formatsize = formatsize_key(TextureFormat::RGBA, TextureSize::Bpp16);
	PHRBRecordV4 record = {};
	record.sampled_object_id_offset = uint32_t(strlen("policy") + 1 + strlen("replacement") + 1);
	record.record_flags = PHRB_RECORD_FLAG_RUNTIME_READY;
	record.fmt = uint32_t(TextureFormat::RGBA);
	record.siz = uint32_t(TextureSize::Bpp16);
	record.stride = TEX_DIM * 2;
	record.width = TEX_DIM;
	record.height = TEX_DIM;
	record.formatsize = formatsize;
	record.sampled_low32 = texture_crc;
	record.asset_candidate_count = 1;

	PHRBAssetV7 asset = {};
	asset.replacement_id_offset = uint32_t(strlen("policy") + 1);
	asset.width = dim;
	asset.height = dim;
	asset.format = GL_RGBA8;
	asset.texture_format = GL_RGBA;
	asset.pixel_type = GL_UNSIGNED_BYTE;
	asset.legacy_formatsize = formatsize;
	asset.legacy_checksum64 = texture_crc;
	asset.rgba_blob_size = rgba.size();

	std::ofstream file(path, std::ios::binary);
	file.write(reinterpret_cast<const char *>(&header), sizeof(header));
	file.write(reinterpret_cast<const char *>(&record), sizeof(record));
	file.write(reinterpret_cast<const char *>(&asset), sizeof(asset));
	file.write(strings.data(), std::streamsize(strings.size()));
	file.write(reinterpret_cast<const char *>(rgba.data()), std::streamsize(rgba.size()));
	return bool(file);
}

// One-texel R stripes along S; level 1 of the mip chain is uniform.
std::vector<uint8_t> stripes(unsigned dim)
{
	std::vector<uint8_t> rgba(4 * dim * dim);
	for (unsigned t = 0; t < dim; t++)
		for (unsigned s = 0; s < dim; s++)
		{
			uint8_t *p = &rgba[4 * (t * dim + s)];
			p[0] = (s & 1) ? 0 : 255;
			p[1] = 255;
			p[2] = 0;
			p[3] = 255;
		}
	return rgba;
}

struct Case
{
	const char *name;
	double ds_dx; // S per native pixel at the left edge (st = S where W = W0)
	double w_end; // W at the right edge
};

// Native continuous ST (1/32 texels) at native x offset u from the left edge.
double native_st(const Case &c, double u)
{
	const double w = W0 + (c.w_end - W0) * u / BAND_W;
	return c.ds_dx * u * 32768.0 / w;
}

// The replacement LOD the shader must reach for an integer ST step per output
// pixel, with a pack of the upscale factor: log2(step * k / 32), in [0, 1].
double lod_for_step(double step, unsigned k)
{
	const double lod = step > 0.0 ? std::log2(step * k / 32.0) : 0.0;
	return std::min(std::max(lod, 0.0), 1.0);
}

int32_t fixed16(double v)
{
	return int32_t(std::llround(v * 65536.0));
}

void enqueue(CommandProcessor &cp, std::initializer_list<uint32_t> words)
{
	std::vector<uint32_t> w(words);
	cp.enqueue_command(unsigned(w.size()), w.data());
}

// Texture triangle (0x0a), left-major, as a rectangle BAND_W x BAND_H at
// (BAND_X, y0). S starts at 0 on the left edge, T is 0 everywhere.
void triangle(CommandProcessor &cp, const Case &c, unsigned y0)
{
	const uint32_t yh = y0 << 2, yl = (y0 + BAND_H) << 2;
	const uint32_t xl = (BAND_X + BAND_W) << 16, xh = BAND_X << 16;
	const auto hi = [](int32_t v) { return uint32_t(v) >> 16; };
	const auto lo = [](int32_t v) { return uint32_t(v) & 0xffffu; };
	const int32_t s = 0, t = 0, w = fixed16(W0);
	const int32_t dsdx = fixed16(c.ds_dx), dtdx = 0, dwdx = fixed16((c.w_end - W0) / BAND_W);
	const int32_t dsde = fixed16(DS_DY), dtde = 0, dwde = 0; // the major edge is vertical: de == dy
	const int32_t dsdy = dsde, dtdy = 0, dwdy = 0;
	const uint32_t words[24] = {
		(0x0au << 24) | (1u << 23) | (yl & 0x3fffu), ((yl & 0x3fffu) << 16) | (yh & 0x3fffu),
		xl, 0, xh, 0, xl, 0,
		(hi(s) << 16) | hi(t), hi(w) << 16, (hi(dsdx) << 16) | hi(dtdx), hi(dwdx) << 16,
		(lo(s) << 16) | lo(t), lo(w) << 16, (lo(dsdx) << 16) | lo(dtdx), lo(dwdx) << 16,
		(hi(dsde) << 16) | hi(dtde), hi(dwde) << 16, (hi(dsdy) << 16) | hi(dtdy), hi(dwdy) << 16,
		(lo(dsde) << 16) | lo(dtde), lo(dwde) << 16, (lo(dsdy) << 16) | lo(dtdy), lo(dwdy) << 16,
	};
	cp.enqueue_command(24, words);
}

void draw(CommandProcessor &cp, const std::vector<Case> &cases)
{
	const uint32_t rgba = 0, b16 = 2, b32 = 3;
	const uint32_t line = TEX_DIM * 2 / 8;
	const uint32_t hi = (TEX_DIM - 1) << 2;
	enqueue(cp, { (0x3fu << 24) | (rgba << 21) | (b32 << 19) | (FB_WIDTH - 1), FB_ADDR });         // SetColorImage
	enqueue(cp, { (0x2du << 24), ((FB_WIDTH << 2) << 12) | (FB_HEIGHT << 2) });                     // SetScissor
	// Fill the colour image with opaque blue, which no case draws.
	enqueue(cp, { (0x2fu << 24) | (3u << 20), 0 });                                                 // SetOtherModes: fill
	enqueue(cp, { 0x37u << 24, 0x0000ffffu });                                                      // SetFillColor
	enqueue(cp, { (0x36u << 24) | (((FB_WIDTH - 1) << 2) << 12) | ((FB_HEIGHT - 1) << 2), 0 });    // FillRectangle
	enqueue(cp, { 0x27u << 24, 0 });                                                                // SyncPipe
	enqueue(cp, { (0x3du << 24) | (rgba << 21) | (b16 << 19) | (TEX_DIM - 1), TEXTURE_ADDR });     // SetTextureImage
	enqueue(cp, { (0x35u << 24) | (rgba << 21) | (b16 << 19) | (line << 9), 7u << 24 });            // SetTile 7
	enqueue(cp, { 0x31u << 24, 0 });                                                                // SyncLoad
	enqueue(cp, { 0x34u << 24, (7u << 24) | (hi << 12) | hi });                                     // LoadTile 7
	enqueue(cp, { 0x27u << 24, 0 });                                                                // SyncPipe
	// SetTile 0: mask 5 on S and T (wrap every 32 texels), no clamp or mirror.
	enqueue(cp, { (0x35u << 24) | (rgba << 21) | (b16 << 19) | (line << 9), (5u << 14) | (5u << 4) });
	enqueue(cp, { 0x32u << 24, (hi << 12) | hi });                                                  // SetTileSize 0
	enqueue(cp, { 0x28u << 24, 0 });                                                                // SyncTile
	// SetOtherModes: 1-cycle, perspective correction, point sampling, bi_lerp 0/1
	// (without them the texture unit colour-converts), no dither; the blender
	// passes the pixel through.
	enqueue(cp, { (0x2fu << 24) | (1u << 19) | (1u << 11) | (1u << 10) | (3u << 6) | (3u << 4), 0 });
	// SetCombine: colour and alpha = TEXEL0 in both cycles.
	enqueue(cp, { (0x3cu << 24) | (15u << 20) | (31u << 15) | (7u << 12) | (7u << 9) | (15u << 5) | 31u,
	              (15u << 28) | (15u << 24) | (7u << 21) | (7u << 18) | (1u << 15) | (7u << 12) | (1u << 9) |
	              (1u << 6) | (7u << 3) | 1u });
	for (size_t i = 0; i < cases.size(); i++)
		triangle(cp, cases[i], BAND_GAP + unsigned(i) * (BAND_H + BAND_GAP));
	enqueue(cp, { 0x29u << 24, 0 });                                                                // SyncFull
	cp.wait_for_timeline(cp.signal_timeline());
}

// The presented image: NTSC 320x240 timing, RGBA8888, every VI filter off.
std::vector<RGBA> scan(CommandProcessor &cp, unsigned &width, unsigned &height)
{
	cp.set_vi_register(VIRegister::Control, VI_CONTROL_TYPE_RGBA8888_BIT | VI_CONTROL_AA_MODE_RESAMP_REPLICATE_BIT);
	cp.set_vi_register(VIRegister::Origin, FB_ADDR);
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

bool drawn(const RGBA &c)
{
	return c.g >= 0xf0 && c.b <= 0x10;
}

// A band of scanout rows showing one triangle, and its horizontal extent.
struct Band
{
	unsigned y0, y1, x0, x1; // inclusive
};

std::vector<Band> find_bands(const std::vector<RGBA> &img, unsigned width, unsigned height)
{
	std::vector<Band> bands;
	bool open = false;
	for (unsigned y = 0; y <= height; y++)
	{
		unsigned x0 = width, x1 = 0;
		if (y < height)
			for (unsigned x = 0; x < width; x++)
				if (drawn(img[y * width + x]))
				{
					x0 = std::min(x0, x);
					x1 = std::max(x1, x);
				}
		const bool row = x0 <= x1;
		if (row && !open)
		{
			bands.push_back({ y, y, x0, x1 });
			open = true;
		}
		else if (row)
		{
			Band &b = bands.back();
			b.y1 = y;
			b.x0 = std::min(b.x0, x0);
			b.x1 = std::max(b.x1, x1);
		}
		else
			open = false;
	}
	return bands;
}

// LOD decoded from the largest stripe contrast in native columns [u0, u1)
// of a band, over all of its rows but the outermost.
double decoded_lod(const std::vector<RGBA> &img, unsigned width, const Band &b, double u0, double u1)
{
	const double cols = double(b.x1 - b.x0 + 1) / BAND_W;
	const unsigned xa = b.x0 + unsigned(std::ceil(u0 * cols));
	const unsigned xb = b.x0 + unsigned(std::floor(u1 * cols));
	double contrast = 0.0;
	for (unsigned y = b.y0 + 1; y < b.y1; y++)
		for (unsigned x = xa; x < xb; x++)
			contrast = std::max(contrast, std::fabs(double(img[y * width + x].r) - 127.5));
	return 1.0 - contrast / 127.5;
}

// Resident and peak memory of this process, from /proc/self/status, in MiB.
void print_memory(const char *what)
{
	std::ifstream status("/proc/self/status");
	std::string line;
	long rss = -1, hwm = -1;
	while (std::getline(status, line))
	{
		if (line.rfind("VmRSS:", 0) == 0)
			rss = std::atol(line.c_str() + 6) / 1024;
		else if (line.rfind("VmHWM:", 0) == 0)
			hwm = std::atol(line.c_str() + 6) / 1024;
	}
	printf("MEM %s rss %ld MiB peak %ld MiB\n", what, rss, hwm);
}

struct Scale
{
	unsigned k;
	CommandProcessorFlags flags;
};

void run_scale(Vulkan::Device &device, uint8_t *rdram, const std::string &dir, uint32_t crc, const Scale &scale,
               const std::vector<Case> &cases)
{
	const unsigned dim = TEX_DIM * scale.k;
	const std::string pack = dir + "/lod-" + std::to_string(scale.k) + "x.phrb";
	if (!write_pack(pack, crc, dim, stripes(dim)))
	{
		fail("writing the pack");
		return;
	}

	std::unique_ptr<CommandProcessor> cp(
			new CommandProcessor(device, rdram, 0, RDRAM_SIZE, RDRAM_SIZE / 2, scale.flags));
	if (!cp->device_is_supported())
	{
		fail("lavapipe does not support the renderer");
		unlink(pack.c_str());
		return;
	}
	cp->set_hires_filter(2); // trilinear
	cp->configure_hires_replacement(true, { pack });
	if (cp->get_hires_pack_status().state != HiresPackState::Loaded)
	{
		fail(std::to_string(scale.k) + "x: pack did not load");
		unlink(pack.c_str());
		return;
	}
	draw(*cp, cases);
	unsigned width = 0, height = 0;
	const std::vector<RGBA> img = scan(*cp, width, height);
	unlink(pack.c_str());

	const std::vector<Band> bands = find_bands(img, width, height);
	printf("%ux: scanout %ux%u, %zu bands\n", scale.k, width, height, bands.size());
	if (bands.size() != cases.size())
	{
		// Show what the scanout holds instead: a few rows of samples.
		for (unsigned y = 0; y < height; y += height / 12)
		{
			printf("  row %4u:", y);
			for (unsigned x = 0; x < width; x += width / 10)
			{
				const RGBA &c = img[y * width + x];
				printf(" %02x%02x%02x%02x", c.r, c.g, c.b, c.a);
			}
			printf("\n");
		}
		fail(std::to_string(scale.k) + "x: expected one drawn band per case");
		return;
	}

	// Windows two native pixels wide, inside the triangle's outer pixels.
	const double tolerance = 0.04;
	for (size_t i = 0; i < cases.size(); i++)
	{
		const Case &c = cases[i];
		unsigned windows = 0, mismatches = 0;
		double lowest = 1.0, highest = 0.0;
		for (double u = 2.0; u + 2.0 <= BAND_W - 2.0; u += 4.0, windows++)
		{
			// The integer ST step between neighbouring output pixels lies between
			// the floor of the smallest and the ceiling of the largest continuous
			// step in the window; ST rises monotonically along the triangle.
			const double step_lo = native_st(c, u + 1.0 / scale.k) - native_st(c, u);
			const double step_hi = native_st(c, u + 2.0) - native_st(c, u + 2.0 - 1.0 / scale.k);
			const double lod_lo = lod_for_step(std::floor(step_lo + 1e-9), scale.k);
			const double lod_hi = lod_for_step(std::ceil(step_hi - 1e-9), scale.k);
			const double native_exact = lod_for_step(native_st(c, u + 2.0) - native_st(c, u + 1.0), 1);
			const double candidate = decoded_lod(img, width, bands[i], u, u + 2.0);
			const bool ok = candidate >= lod_lo - tolerance && candidate <= lod_hi + tolerance;
			if (!ok || u == 2.0 || u + 2.0 > BAND_W - 6.0)
				printf("  %ux %-14s u=%4.1f native-exact %.3f expected [%.3f, %.3f] candidate %.3f%s\n", scale.k,
				       c.name, u, native_exact, lod_lo, lod_hi, candidate, ok ? "" : "  MISMATCH");
			lowest = std::min(lowest, candidate);
			highest = std::max(highest, candidate);
			mismatches += !ok;
		}
		printf("RESULT %ux %-12s %s  %2u/%u windows off  candidate LOD %.3f..%.3f\n", scale.k, c.name,
		       mismatches ? "FAIL" : "pass", mismatches, windows, lowest, highest);
		if (mismatches)
			fail(std::to_string(scale.k) + "x " + c.name + ": replacement LOD differs from the native LOD");
	}
}
}

int main(int argc, char **argv)
{
	// The factors to run, as digits; every factor by default.
	std::string only = "1248";
	if (argc == 3 && strcmp(argv[1], "--scales") == 0)
		only = argv[2];
	else if (argc != 1)
	{
		fprintf(stderr, "usage: %s [--scales DIGITS]\n", argv[0]);
		return 2;
	}

	const std::string icd = find_lavapipe_icd();
	if (icd.empty())
	{
		printf("SKIP: no lavapipe ICD (set VK_LAVAPIPE_ICD to override).\n");
		return 77;
	}
	// Only lavapipe: this test must never take a hardware GPU.
	setenv("VK_DRIVER_FILES", icd.c_str(), 1);
	setenv("VK_ICD_FILENAMES", icd.c_str(), 1);
	// The replacement's LOD is read in the frame that first binds it, which
	// only sync loading makes resident in time; the player default (async)
	// would sample native until a later frame boundary.
	setenv("PARALLEL_RDP_HIRES_LOAD", "sync", 1);

	const char *tmp_root = getenv("TMPDIR");
	std::string dir_template = std::string(tmp_root && *tmp_root ? tmp_root : "/tmp") + "/emu-hires-lod-XXXXXX";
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
			write16(rdram, TEXTURE_ADDR + 2 * (t * TEX_DIM + s), rgba16((s & 1) ? 0 : 31, 31, 0));
	const uint32_t crc = rice_crc32_wrapped(rdram, RDRAM_SIZE, TEXTURE_ADDR, TEX_DIM, TEX_DIM,
	                                        uint32_t(TextureSize::Bpp16), TEX_DIM * 2);

	const std::vector<Case> cases = {
		{ "affine-lod0", 32.0, W0 },  // native LOD exactly 0
		{ "affine-0+", 36.0, W0 },    // just above 0: log2(36/32) = 0.17
		{ "affine-1-", 60.0, W0 },    // just below 1: log2(60/32) = 0.91
		{ "affine-lod1", 64.0, W0 },  // native LOD exactly 1
		{ "perspective", 32.0, W0 / std::sqrt(2.0) }, // native LOD 0 at the left, 1 at the right
	};
	const Scale all_scales[] = {
		{ 1, CommandProcessorFlags(0) },
		{ 2, CommandProcessorFlags(COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT) },
		{ 4, CommandProcessorFlags(COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT) },
		{ 8, CommandProcessorFlags(COMMAND_PROCESSOR_FLAG_UPSCALING_8X_BIT) },
	};
	std::vector<Scale> scales;
	std::string ran;
	for (const Scale &scale : all_scales)
	{
		if (only.find(char('0' + scale.k)) == std::string::npos)
			continue;
		scales.push_back(scale);
		ran += (ran.empty() ? "" : ", ") + std::to_string(scale.k) + "x";
	}
	// Every digit must name a factor, and a selection of nothing fails.
	if (scales.empty() || only.find_first_not_of("1248") != std::string::npos)
	{
		fprintf(stderr, "--scales %s: give digits from 1, 2, 4 and 8\n", only.c_str());
		return 2;
	}
	for (const Scale &scale : scales)
	{
		memset(rdram + FB_ADDR, 0, FB_WIDTH * FB_HEIGHT * 4);
		run_scale(device, rdram, dir, crc, scale, cases);
		// The device defers destroying a released buffer or image until its
		// frame context cycles, and nothing here cycles one: without wait_idle
		// every renderer's upscaled buffers stay allocated until exit, and the
		// 8x renderer lands on top of the 1x, 2x and 4x ones.
		device.wait_idle();
		print_memory((std::to_string(scale.k) + "x").c_str());
	}

	free(rdram);
	rmdir(dir);
	if (failures)
		return 1;
	printf("hires LOD on lavapipe: replacement LOD matches the native LOD at %s\n", ran.c_str());
	return 0;
}
