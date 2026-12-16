// SPDX-License-Identifier: MIT
//
// The edge clamp of upscaled texture rectangles (tex_rect_edge_clamp.h),
// through the real renderer on lavapipe.
//
// The texture is a 16x16 RGBA16 tile whose texels 2..9 on both axes are the
// "art" (a ramp, blue 0) and every other texel is a white marker. Each case
// draws a bilinear texture rectangle whose native samples read only art
// texels, into its own 32-bit colour image, and scans it out with every VI
// filter off, at 1x and upscaled.
//
// - 1x: every pixel is the art texel the console samples there.
// - Upscaled with native texture rectangles off (unsnapped), the clamp holds:
//   no sample shows marker blue; the native samples equal the 1x pixels; and
//   every sample past the last native sample of a row or column (or before the
//   first, for a fractional edge) equals the native sample it is clamped to.
//   Without the clamp, the sub-samples of the last native pixel filter the
//   marker texel next to the art and fail the first check.
// - The scissor is not part of the footprint: sub-samples next to it keep
//   filtering towards the next art texel.
// - Point sampling and snapped rectangles (the default) are unchanged: each
//   native pixel's N x N samples equal the 1x pixel.
//
// Exit 77 (skip) when no lavapipe ICD is installed. The test never selects a
// hardware driver.
#include "rdp_device.hpp"
#include "context.hpp"
#include "device.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

using namespace RDP;

namespace
{
constexpr size_t RDRAM_SIZE = 8 * 1024 * 1024;
constexpr uint32_t TEXTURE_ADDR = 0x100000;
constexpr unsigned TEX_DIM = 16;
constexpr unsigned ART_LO = 2, ART_HI = 9; // art texels on both axes
constexpr unsigned FB_WIDTH = 320;
constexpr unsigned FB_HEIGHT = 240;
constexpr uint32_t FB_BYTES = FB_WIDTH * FB_HEIGHT * 4;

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

bool is_art(unsigned s, unsigned t)
{
	return s >= ART_LO && s <= ART_HI && t >= ART_LO && t <= ART_HI;
}

// The art ramp never reaches 0, so a drawn pixel is never black.
unsigned art_r5(unsigned s) { return 3 + 4 * (s - ART_LO); }
unsigned art_g5(unsigned t) { return 3 + 4 * (t - ART_LO); }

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

void enqueue(CommandProcessor &cp, std::initializer_list<uint32_t> words)
{
	std::vector<uint32_t> w(words);
	cp.enqueue_command(unsigned(w.size()), w.data());
}

struct Case
{
	const char *name;
	// Rectangle edges and scissor right edge, in quarter pixels (u10.2).
	unsigned xh, yh, xl, yl, scissor_xl;
	unsigned s0, t0;     // s10.5
	uint16_t dsdx, dtdy; // s5.10
	bool bilinear;
	bool two_cycle;
	// The native pixels the 1x pass shades (anti-aliasing off) and the texel each samples.
	unsigned x_first, x_last, y_first, y_last;
	int s_first, ds; // texel at x_first, texels per pixel
	int t_first;
	// The rectangle's native footprint ends at its edges (not the scissor).
	bool scissored;
};

constexpr uint16_t ONE = 0x400, TWO = 0x800, MINUS_ONE = 0xfc00;

const Case cases[] = {
	// 8x8 pixels over art texels 2..9.
	{ "1:1", 32, 32, 64, 64, 1280, 2 << 5, 2 << 5, ONE, ONE, true, false, 8, 15, 8, 15, 2, 1, 2, false },
	{ "1:1 2-cycle", 32, 32, 64, 64, 1280, 2 << 5, 2 << 5, ONE, ONE, true, true, 8, 15, 8, 15, 2, 1, 2, false },
	// S runs backwards: the last native pixel samples texel 2, its sub-samples reach texel 1.
	{ "negative dsdx", 32, 32, 64, 64, 1280, 9 << 5, 2 << 5, MINUS_ONE, ONE, true, false, 8, 15, 8, 15, 9, -1, 2,
	  false },
	// Two texels per pixel: native S 2, 4, 6, 8; sub-samples of the last reach texel 10.
	{ "minified", 32, 32, 48, 64, 1280, 2 << 5, 2 << 5, TWO, ONE, true, false, 8, 11, 8, 15, 2, 2, 2, false },
	// Edges at 8.5 and 16.5: the 1x pass shades pixels 9..16, which sample texels 2..9.
	// Upscaled samples in pixel 8 (right of 8.5) reach texel 1, those in pixel 16 texel 10.
	{ "fractional edges", 34, 34, 66, 66, 1280, 48, 1 << 5, ONE, ONE, true, false, 9, 16, 9, 16, 2, 1, 2, false },
	// The scissor stops the rectangle after texel 5; the footprint still runs to texel 9.
	{ "scissored", 32, 32, 64, 64, 48, 2 << 5, 2 << 5, ONE, ONE, true, false, 8, 11, 8, 15, 2, 1, 2, true },
	{ "point", 32, 32, 64, 64, 1280, 2 << 5, 2 << 5, ONE, ONE, false, false, 8, 15, 8, 15, 2, 1, 2, false },
};

void draw(CommandProcessor &cp, const Case &c, uint32_t fb_addr)
{
	const uint32_t rgba = 0, b16 = 2, b32 = 3;
	const uint32_t line = TEX_DIM * 2 / 8;
	const uint32_t hi = (TEX_DIM - 1) << 2;
	enqueue(cp, { (0x3fu << 24) | (rgba << 21) | (b32 << 19) | (FB_WIDTH - 1), fb_addr });             // SetColorImage
	enqueue(cp, { (0x2du << 24), (c.scissor_xl << 12) | (FB_HEIGHT << 2) });                           // SetScissor
	// SetOtherModes: 1- or 2-cycle, bilinear or point, bi_lerp 0/1, no dither; blender passes the pixel through.
	enqueue(cp, { (0x2fu << 24) | (c.two_cycle ? 1u << 20 : 0u) | (c.bilinear ? 1u << 13 : 0u) | (1u << 11) |
	              (1u << 10) | (3u << 6) | (3u << 4), 0 });
	// SetCombine: colour and alpha = TEXEL0 in both cycles (in the second cycle that is the texel of tile + 1).
	enqueue(cp, { (0x3cu << 24) | (15u << 20) | (31u << 15) | (7u << 12) | (7u << 9) | (15u << 5) | 31u,
	              (15u << 28) | (15u << 24) | (7u << 21) | (7u << 18) | (1u << 15) | (7u << 12) | (1u << 9) |
	              (1u << 6) | (7u << 3) | 1u });
	enqueue(cp, { (0x3du << 24) | (rgba << 21) | (b16 << 19) | (TEX_DIM - 1), TEXTURE_ADDR });          // SetTextureImage
	enqueue(cp, { (0x35u << 24) | (rgba << 21) | (b16 << 19) | (line << 9), 7u << 24 });                 // SetTile 7
	enqueue(cp, { 0x31u << 24, 0 });                                                                     // SyncLoad
	enqueue(cp, { 0x34u << 24, (7u << 24) | (hi << 12) | hi });                                          // LoadTile 7
	enqueue(cp, { 0x27u << 24, 0 });                                                                     // SyncPipe
	// Tiles 0 and 1: the same texels, wrapping with a 16-texel period on both axes.
	const uint32_t wrap = (4u << 14) | (4u << 4);
	for (uint32_t tile : { 0u, 1u })
	{
		enqueue(cp, { (0x35u << 24) | (rgba << 21) | (b16 << 19) | (line << 9), (tile << 24) | wrap });   // SetTile
		enqueue(cp, { 0x32u << 24, (tile << 24) | (hi << 12) | hi });                                    // SetTileSize
	}
	enqueue(cp, { 0x28u << 24, 0 });                                                                     // SyncTile
	enqueue(cp, { (0x24u << 24) | (c.xl << 12) | c.yl, (c.xh << 12) | c.yh, (c.s0 << 16) | c.t0,
	              (uint32_t(c.dsdx) << 16) | c.dtdy });                                                  // TextureRectangle
	enqueue(cp, { 0x29u << 24, 0 });                                                                     // SyncFull
	cp.wait_for_timeline(cp.signal_timeline());
}

// The scanout of the colour image at fb_addr: NTSC 320x240 timing, RGBA8888,
// every VI filter off. Each colour-image sample appears in two output columns.
std::vector<RGBA> scan(CommandProcessor &cp, uint32_t fb_addr, unsigned &width, unsigned &height)
{
	cp.set_vi_register(VIRegister::Control, VI_CONTROL_TYPE_RGBA8888_BIT | VI_CONTROL_AA_MODE_RESAMP_REPLICATE_BIT);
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

// The colour image's upscaled samples, read back from the scanout. The
// origin of the mapping is found from the 1x scanout of the same image size.
struct Samples
{
	unsigned scale = 1;
	unsigned width = 0, height = 0;
	std::vector<RGBA> px;
	const RGBA &at(int x, int y) const { return px[size_t(y) * width + size_t(x)]; }
	bool drawn(int x, int y) const
	{
		if (x < 0 || y < 0 || unsigned(x) >= width || unsigned(y) >= height)
			return false;
		const RGBA &p = at(x, y);
		return p.r || p.g || p.b;
	}
};

bool same(const RGBA &a, const RGBA &b)
{
	return a.r == b.r && a.g == b.g && a.b == b.b;
}

// Output column 2X + ox and row Y + oy show sample (X, Y); with every filter
// off both columns of a pair are equal. ox and oy scale with the image.
bool read_samples(CommandProcessor &cp, uint32_t fb_addr, unsigned scale, int ox1, int oy1, Samples &out)
{
	unsigned w = 0, h = 0;
	const std::vector<RGBA> colors = scan(cp, fb_addr, w, h);
	if (w != 640 * scale || h != 240 * scale || colors.size() != size_t(w) * h)
	{
		fail("scanout size " + std::to_string(w) + "x" + std::to_string(h) + " at " + std::to_string(scale) + "x");
		return false;
	}
	out.scale = scale;
	out.width = FB_WIDTH * scale;
	out.height = FB_HEIGHT * scale;
	out.px.assign(size_t(out.width) * out.height, RGBA{});
	const int ox = ox1 * int(scale), oy = oy1 * int(scale);
	unsigned pair_diffs = 0;
	for (unsigned y = 0; y < out.height; y++)
		for (unsigned x = 0; x < out.width; x++)
		{
			const int cx = 2 * int(x) + ox, cy = int(y) + oy;
			if (cx < 0 || cy < 0 || cx + 1 >= int(w) || cy >= int(h))
				continue;
			const RGBA &a = colors[size_t(cy) * w + size_t(cx)];
			const RGBA &b = colors[size_t(cy) * w + size_t(cx) + 1];
			pair_diffs += !same(a, b);
			out.px[size_t(y) * out.width + x] = a;
		}
	if (pair_diffs)
		fail("scanout column pairs differ at " + std::to_string(scale) + "x: the mapping is wrong");
	return true;
}

RGBA texel(int s, int t)
{
	const unsigned ws = unsigned(s) & (TEX_DIM - 1), wt = unsigned(t) & (TEX_DIM - 1);
	if (!is_art(ws, wt))
		return { 0xff, 0xff, 0xff, 0xff };
	return { expand5(art_r5(ws)), expand5(art_g5(wt)), 0, 0xff };
}

std::string where(const Case &c, unsigned scale, int x, int y)
{
	return std::string(c.name) + " " + std::to_string(scale) + "x (" + std::to_string(x) + ", " + std::to_string(y) + ")";
}

// The 1x image: exactly the art texels the console samples, nothing else drawn.
void check_native(const Case &c, const Samples &n)
{
	unsigned wrong = 0, stray = 0;
	for (int y = 0; y < int(n.height); y++)
		for (int x = 0; x < int(n.width); x++)
		{
			const bool inside = x >= int(c.x_first) && x <= int(c.x_last) && y >= int(c.y_first) && y <= int(c.y_last);
			if (!inside)
			{
				stray += n.drawn(x, y);
				continue;
			}
			const RGBA want = texel(c.s_first + c.ds * (x - int(c.x_first)), c.t_first + (y - int(c.y_first)));
			if (!same(n.at(x, y), want))
			{
				if (!wrong)
					fprintf(stderr, "%s: %02x%02x%02x, want %02x%02x%02x\n", where(c, 1, x, y).c_str(), n.at(x, y).r,
					        n.at(x, y).g, n.at(x, y).b, want.r, want.g, want.b);
				wrong++;
			}
		}
	if (wrong)
		fail(std::string(c.name) + " 1x: " + std::to_string(wrong) + " pixels are not the sampled texel");
	if (stray)
		fail(std::string(c.name) + " 1x: " + std::to_string(stray) + " pixels drawn outside the rectangle");
}

// Each native pixel's N x N samples equal the 1x pixel.
unsigned count_unreplicated(const Case &c, const Samples &n, const Samples &u)
{
	const int k = int(u.scale);
	unsigned wrong = 0;
	for (int y = int(c.y_first); y <= int(c.y_last); y++)
		for (int x = int(c.x_first); x <= int(c.x_last); x++)
			for (int sy = 0; sy < k; sy++)
				for (int sx = 0; sx < k; sx++)
					wrong += !same(u.at(k * x + sx, k * y + sy), n.at(x, y));
	return wrong;
}

// The clamp's properties on an unsnapped bilinear rectangle.
void check_clamped(const Case &c, const Samples &n, const Samples &u)
{
	const int k = int(u.scale);
	const int lo_x = k * int(c.x_first), hi_x = k * int(c.x_last);
	const int lo_y = k * int(c.y_first), hi_y = k * int(c.y_last);
	unsigned drawn = 0, marker = 0, native_moved = 0, unclamped = 0, scissor_clamped = 0, scissor_rows = 0;
	for (int y = 0; y < int(u.height); y++)
		for (int x = 0; x < int(u.width); x++)
		{
			if (!u.drawn(x, y))
				continue;
			drawn++;
			const RGBA &p = u.at(x, y);
			if (p.b)
			{
				if (!marker)
					fprintf(stderr, "%s: marker texel filtered in (%02x%02x%02x)\n", where(c, u.scale, x, y).c_str(), p.r,
					        p.g, p.b);
				marker++;
			}
			if (x % k == 0 && y % k == 0 && x >= lo_x && x <= hi_x && y >= lo_y && y <= hi_y)
				native_moved += !same(p, n.at(x / k, y / k));
			// Outside the native sample box a sample takes the nearest native sample's coordinates on that axis.
			const int cx = std::clamp(x, lo_x, c.scissored ? int(u.width) : hi_x);
			const int cy = std::clamp(y, lo_y, hi_y);
			if ((cx != x || cy != y) && !same(p, u.at(cx, cy)))
			{
				if (!unclamped)
					fprintf(stderr, "%s: %02x%02x%02x, its clamp target (%d, %d) is %02x%02x%02x\n",
					        where(c, u.scale, x, y).c_str(), p.r, p.g, p.b, cx, cy, u.at(cx, cy).r, u.at(cx, cy).g,
					        u.at(cx, cy).b);
				unclamped++;
			}
		}
	if (c.scissored)
	{
		// The last column the scissor lets through still filters towards the next art texel.
		const int last = k * int(c.x_last);
		for (int y = lo_y; y <= hi_y; y++)
		{
			scissor_rows++;
			scissor_clamped += u.at(last + k - 1, y).r <= u.at(last, y).r;
		}
	}
	printf("%s %ux: %u samples drawn, %u marker, %u native moved, %u not at their clamp target\n", c.name, u.scale, drawn,
	       marker, native_moved, unclamped);
	if (drawn < unsigned(k * k) * (c.x_last - c.x_first + 1) * (c.y_last - c.y_first + 1))
		fail(where(c, u.scale, 0, 0) + ": fewer samples drawn than the native pixels cover");
	if (marker)
		fail(std::string(c.name) + " " + std::to_string(u.scale) + "x: " + std::to_string(marker) +
		     " samples filtered a texel outside the native footprint");
	if (native_moved)
		fail(std::string(c.name) + " " + std::to_string(u.scale) + "x: " + std::to_string(native_moved) +
		     " native samples differ from the 1x pixel");
	if (unclamped)
		fail(std::string(c.name) + " " + std::to_string(u.scale) + "x: " + std::to_string(unclamped) +
		     " samples outside the native box differ from their clamp target");
	if (scissor_clamped)
		fail(std::string(c.name) + " " + std::to_string(u.scale) + "x: " + std::to_string(scissor_clamped) + " of " +
		     std::to_string(scissor_rows) + " rows clamped at the scissor");
}
}

// A Vulkan device per run: lavapipe keeps the compiled pipelines of every
// factor a device has used, so a shared device holds them all at once.
struct Gpu
{
	Vulkan::Context context;
	Vulkan::Device device;
};

std::unique_ptr<Gpu> make_gpu()
{
	std::unique_ptr<Gpu> gpu(new Gpu);
	gpu->context.set_system_handles({});
	if (!gpu->context.init_instance_and_device(nullptr, 0, nullptr, 0))
		return nullptr;
	gpu->device.set_context(gpu->context);
	return gpu;
}

int main(int argc, char **argv)
{
	// --scales DIGITS (from 2, 4 and 8) runs only those factors after the 1x
	// baseline; the default is 24. 4 includes the snapped 4x run.
	std::string scales = "24";
	if (argc == 3 && strcmp(argv[1], "--scales") == 0)
		scales = argv[2];
	else if (argc != 1)
	{
		fprintf(stderr, "usage: %s [--scales DIGITS]\n", argv[0]);
		return 2;
	}
	if (scales.empty() || scales.find_first_not_of("248") != std::string::npos)
	{
		fprintf(stderr, "--scales %s: give digits from 2, 4 and 8\n", scales.c_str());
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

	if (!Vulkan::Context::init_loader(nullptr))
	{
		printf("SKIP: no Vulkan loader.\n");
		return 77;
	}
	{
		const std::unique_ptr<Gpu> gpu = make_gpu();
		if (!gpu)
		{
			printf("SKIP: lavapipe device creation failed.\n");
			return 77;
		}
		printf("device %s\n", gpu->context.get_gpu_props().deviceName);
	}

	auto *rdram = static_cast<uint8_t *>(aligned_alloc(64 * 1024, RDRAM_SIZE));
	memset(rdram, 0, RDRAM_SIZE);
	for (unsigned t = 0; t < TEX_DIM; t++)
		for (unsigned s = 0; s < TEX_DIM; s++)
			write16(rdram, TEXTURE_ADDR + 2 * (t * TEX_DIM + s),
			        is_art(s, t) ? rgba16(art_r5(s), art_g5(t), 0) : rgba16(31, 31, 31));

	struct Run
	{
		unsigned scale;
		CommandProcessorFlags flags;
		bool native_tex_rect;
	};
	// An 8x renderer on lavapipe needs more than the default suite's 4 GB
	// cap, even on a device of its own: 8x runs alone, in the heavy tier.
	std::vector<Run> runs = { { 1, CommandProcessorFlags(0), false } };
	if (scales.find('2') != std::string::npos)
		runs.push_back({ 2, COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT, false });
	if (scales.find('4') != std::string::npos)
	{
		runs.push_back({ 4, COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT, false });
		runs.push_back({ 4, COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT, true });
	}
	if (scales.find('8') != std::string::npos)
		runs.push_back({ 8, COMMAND_PROCESSOR_FLAG_UPSCALING_8X_BIT, false });

	// Output (2X + ox, Y + oy) shows sample (X, Y) at 1x; found from the first case at 1x.
	int ox1 = 0, oy1 = 0;
	std::vector<Samples> native(std::size(cases));
	int status = 0;
	for (const Run &run : runs)
	{
		const std::unique_ptr<Gpu> gpu = make_gpu();
		if (!gpu)
		{
			fail(std::to_string(run.scale) + "x: lavapipe device creation failed");
			break;
		}
		std::unique_ptr<CommandProcessor> cp(new CommandProcessor(gpu->device, rdram, 0, RDRAM_SIZE, RDRAM_SIZE / 2, run.flags));
		if (!cp->device_is_supported())
		{
			printf("SKIP: lavapipe does not support the renderer.\n");
			status = 77;
			break;
		}
		Quirks quirks;
		quirks.set_native_resolution_tex_rect(run.native_tex_rect);
		cp->set_quirks(quirks);
		for (size_t i = 0; i < std::size(cases); i++)
		{
			const Case &c = cases[i];
			const uint32_t fb = 0x200000 + uint32_t(i) * ((FB_BYTES + 0xffff) & ~0xffffu);
			memset(rdram + fb, 0, FB_BYTES);
			draw(*cp, c, fb);
			if (run.scale == 1 && i == 0)
			{
				// The rectangle's top-left pixel (8, 8) is the first drawn output pixel.
				unsigned w = 0, h = 0;
				const std::vector<RGBA> colors = scan(*cp, fb, w, h);
				int first = -1;
				for (size_t p = 0; p < colors.size() && first < 0; p++)
					if (colors[p].r || colors[p].g || colors[p].b)
						first = int(p);
				if (first < 0 || w == 0)
				{
					fail("1x: the first rectangle is not in the scanout");
					break;
				}
				ox1 = first % int(w) - 2 * int(c.x_first);
				oy1 = first / int(w) - int(c.y_first);
				printf("1x mapping: column 2X%+d, row Y%+d\n", ox1, oy1);
			}
			Samples s;
			if (!read_samples(*cp, fb, run.scale, ox1, oy1, s))
				continue;
			if (run.scale == 1)
			{
				check_native(c, s);
				native[i] = std::move(s);
				continue;
			}
			const Samples &n = native[i];
			if (run.native_tex_rect || !c.bilinear)
			{
				const unsigned wrong = count_unreplicated(c, n, s);
				printf("%s %ux%s: %u samples differ from their 1x pixel\n", c.name, run.scale,
				       run.native_tex_rect ? " snapped" : "", wrong);
				if (wrong)
					fail(std::string(c.name) + " " + std::to_string(run.scale) + "x" +
					     (run.native_tex_rect ? " snapped" : " point") + ": samples differ from the 1x pixel");
			}
			else
				check_clamped(c, n, s);
		}
	}
	free(rdram);
	if (status)
		return status;
	if (failures)
	{
		fprintf(stderr, "%u failures\n", failures);
		return 1;
	}
	printf("texture rectangle edge clamp on lavapipe: %zu cases at 1x and --scales %s (4 includes snapped 4x)\n",
	       std::size(cases), scales.c_str());
	return 0;
}
