// SPDX-License-Identifier: MIT
//
// Draws that sample the game's own picture (ADR-0045), through the real
// renderer on lavapipe.
//
// A picture of slanted triangles is drawn into one colour image, loaded back
// in strips and drawn into a second image. Upscaled, the triangles' edges cross
// native pixels, so a copy that sampled native texels is blocky and a correct
// one is not. Each case states, for every upscaled sample of the copy, the
// sample of the picture it must equal.
//
// - One-to-one copies in copy mode, point sampled and bilinear, snapped and
//   unsnapped, through a mirroring tile, and as 8-bit texels through a palette.
// - The second combiner cycle's TEXEL1, which is the next pixel's TEXEL0.
// - A picture narrower than a screen, and pictures of 8-bit and 32-bit pixels.
// - A depth image, a strip loaded as one block, a strip drawn as a triangle,
//   and strips whose load and draw are in different submissions.
// - A savestate loaded between a strip's load and its draw brings its own TMEM:
//   the draw shows that, and nothing of the picture.
// - A picture magnified in strips equals the same picture magnified in taller
//   strips: no seams.
// - Pixels the CPU wrote after the picture was drawn are the native ones, and
//   only those.
// - PARALLEL_RDP_FB_EFFECTS=0 gives native texels everywhere.
// - RDRAM never depends on any of it.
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
#include <functional>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

using namespace RDP;

namespace
{
constexpr size_t RDRAM_SIZE = 8 * 1024 * 1024;
constexpr unsigned FB_WIDTH = 320, FB_HEIGHT = 240;
constexpr uint32_t FB_BYTES = FB_WIDTH * FB_HEIGHT * 2;
constexpr uint32_t PICTURE = 0x100000, COPY = 0x180000, MARKER = 0x200000, TLUT = 0x280000;
constexpr uint32_t NARROW = 0x2a0000, BYTES = 0x2c0000, DEPTH = 0x300000, WIDE = 0x340000;
constexpr uint32_t RGBA = 0, CI = 2, I = 4, B8 = 1, B16 = 2, B32 = 3;
constexpr unsigned TMEM_BYTES = 4096;
constexpr uint16_t STATE_TEXEL = 0x5b5b; // fills the TMEM of Way::LoadedState's savestate
constexpr unsigned STRIP = 6; // 320 16-bit texels a line: six lines fill 3840 bytes of TMEM

unsigned failures;

void fail(const std::string &message)
{
	fprintf(stderr, "FAIL: %s\n", message.c_str());
	failures++;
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

struct Rdp
{
	CommandProcessor &cp;
	void operator()(std::initializer_list<uint32_t> words) const
	{
		std::vector<uint32_t> w(words);
		cp.enqueue_command(unsigned(w.size()), w.data());
	}
	void wait() const
	{
		(*this)({ 0x29u << 24, 0 }); // SyncFull
		cp.wait_for_timeline(cp.signal_timeline());
	}
};

enum class Cycle : uint32_t { One = 0, Two = 1, Copy = 2, Fill = 3 };

struct Image
{
	uint32_t addr = PICTURE;
	uint32_t width = FB_WIDTH;
	uint32_t size = B16;
};

void set_target(const Rdp &rdp, const Image &image)
{
	rdp({ 0x27u << 24, 0 });
	rdp({ (0x3fu << 24) | ((image.size == B8 ? I : RGBA) << 21) | (image.size << 19) | (image.width - 1), image.addr });
	rdp({ 0x2du << 24, (image.width << 14) | (FB_HEIGHT << 2) });
}

void set_modes(const Rdp &rdp, Cycle cycle, bool bilinear, bool tlut, uint32_t blend_and_depth = 0)
{
	rdp({ 0x27u << 24, 0 });
	rdp({ (0x2fu << 24) | (uint32_t(cycle) << 20) | (tlut ? 1u << 15 : 0u) | (bilinear ? 1u << 13 : 0u) |
	      (1u << 11) | (1u << 10) | (3u << 6) | (3u << 4), blend_and_depth });
}

// Both cycles output one combiner input: TEXEL0 (1), TEXEL1 (2) or PRIMITIVE (3).
void set_combine(const Rdp &rdp, uint32_t input)
{
	rdp({ (0x3cu << 24) | (15u << 20) | (31u << 15) | (7u << 12) | (7u << 9) | (15u << 5) | 31u,
	      (15u << 28) | (15u << 24) | (7u << 21) | (7u << 18) | (input << 15) | (7u << 12) | (input << 9) |
	      (input << 6) | (7u << 3) | input });
}

void clear(const Rdp &rdp, const Image &image, uint32_t color = 0x00010001)
{
	set_target(rdp, image);
	set_modes(rdp, Cycle::Fill, false, false);
	rdp({ 0x37u << 24, image.size == B16 ? color : 0u });
	rdp({ (0x36u << 24) | ((image.width - 1) << 14) | ((FB_HEIGHT - 1) << 2), 0 });
}

void draw_picture(const Rdp &rdp, const Image &image, bool with_depth = false)
{
	if (with_depth)
	{
		clear(rdp, { DEPTH }, 0xfffcfffc);
		rdp({ 0x3eu << 24, DEPTH });
	}
	clear(rdp, image);
	// Each triangle writes one depth, and none is tested.
	constexpr uint32_t DEPTH_WRITE = 1u << 5, PRIMITIVE_DEPTH = 1u << 2;
	set_modes(rdp, Cycle::One, false, false, with_depth ? DEPTH_WRITE | PRIMITIVE_DEPTH : 0);
	set_combine(rdp, 3);
	const auto fp = [](double v) { return uint32_t(int32_t(v * 65536.0)); };
	for (unsigned i = 0; i < 24; i++)
	{
		rdp({ 0x27u << 24, 0 });
		rdp({ 0x3au << 24, ((40 + i * 8) << 24) | ((255 - i * 9) << 16) | ((i * 53 % 256) << 8) | 0xff });
		if (with_depth)
			rdp({ 0x2eu << 24, (0x7000 - i * 0x400) << 16 });
		// Left-major, one straight right edge.
		const double x = 4 + i * 12.3;
		const uint32_t top = 4 * (4 + i * 3) + (i & 3), bottom = 4 * (200 + i);
		rdp({ (0x08u << 24) | (1u << 23) | bottom, (bottom << 16) | top, fp(x), 0, fp(x), fp(0.071 + i * 0.013),
		      fp(x), fp(0.123 + i * 0.011) });
	}
}

// How a strip gets from the picture into the copy.
enum class Way
{
	Rectangle,
	Triangle,       // one that covers the strip
	Block,          // loaded with LoadBlock
	OtherSubmission, // the load is submitted before the draw is recorded
	LoadedState      // a savestate replaces TMEM between the load and the draw
};

struct Copy
{
	Cycle cycle = Cycle::Copy;
	bool bilinear = false;
	unsigned zoom = 1;      // output pixels per texel
	unsigned strip = STRIP; // texel lines a strip draws
	unsigned overlap = 0;   // texel lines it loads past them, for the filter
	bool palette = false;   // 8-bit texels, two a pixel, through a palette
	bool mirror = false;    // the second half of a period of 32
	Image source = {};
	Way way = Way::Rectangle;
};

void copy_picture(const Rdp &rdp, const Copy &c)
{
	clear(rdp, { COPY });
	set_modes(rdp, c.cycle, c.bilinear, c.palette);
	// The second cycle's TEXEL1 is the next pixel's TEXEL0.
	set_combine(rdp, c.cycle == Cycle::Two ? 2 : 1);
	if (c.palette)
	{
		rdp({ (0x3du << 24) | (RGBA << 21) | (B16 << 19), TLUT });
		rdp({ (0x35u << 24) | 0x100, 6u << 24 });
		rdp({ 0x26u << 24, 0 });
		rdp({ 0x30u << 24, (6u << 24) | (255u << 14) });
	}
	// Texels of the picture a line loads.
	const unsigned width = c.palette || c.mirror || c.source.size == B32 ? 32 : c.source.width;
	const bool bytes = c.source.size == B8;
	const uint32_t line = width * (bytes ? 1 : 2) / 8;
	const uint32_t load_size = c.source.size, tile_size = c.palette ? B8 : load_size;
	const uint32_t fmt = c.palette ? CI : bytes ? I : RGBA;
	const unsigned strips = FB_HEIGHT / c.zoom / c.strip;
	for (unsigned i = 0; i < strips; i++)
	{
		const unsigned first = i * c.strip, last = first + c.strip - 1 + c.overlap;
		if (last >= FB_HEIGHT)
			break;
		rdp({ 0x27u << 24, 0 });
		// A block starts at the image's address, and the load tile's line would
		// come on top of the one its dxt makes.
		const bool block = c.way == Way::Block;
		const uint32_t skipped = block ? first * line * 8 : 0, load_line = block ? 0 : line;
		rdp({ (0x3du << 24) | (RGBA << 21) | (load_size << 19) | (c.source.width - 1), c.source.addr + skipped });
		rdp({ (0x35u << 24) | (RGBA << 21) | (load_size << 19) | (load_line << 9), 7u << 24 });
		rdp({ 0x26u << 24, 0 });
		if (block)
			rdp({ 0x33u << 24, (7u << 24) | ((width * (last - first + 1) - 1) << 12) | (2048 / line) });
		else
			rdp({ (0x34u << 24) | (first << 2), (7u << 24) | ((width - 1) << 14) | (last << 2) });
		const uint32_t wrap = c.mirror ? (1u << 8) | (5u << 4) : (1u << 9) | (1u << 19);
		rdp({ (0x35u << 24) | (fmt << 21) | (tile_size << 19) | (line << 9), wrap });
		const unsigned texels = c.palette ? width * 2 : width;
		rdp({ (0x32u << 24) | (first << 2), ((texels - 1) << 14) | (last << 2) });
		if (c.way == Way::OtherSubmission)
			rdp.wait();
		if (c.way == Way::LoadedState)
		{
			std::vector<uint8_t> state(CommandProcessor::live_state_size);
			rdp.cp.save_live_state(state.data());
			std::fill(state.end() - TMEM_BYTES, state.end(), STATE_TEXEL & 0xff);
			rdp.cp.load_live_state(state.data(), nullptr);
		}
		if (c.way == Way::Triangle)
		{
			// Both edges upright. S and T are s10.5 in the upper halves; T grows
			// down the major edge.
			const uint32_t bottom = (first + c.strip) * 4, one = 1u << 5;
			rdp({ (0x0au << 24) | (1u << 23) | bottom, (bottom << 16) | (first * 4), width << 16, 0, 0, 0, width << 16, 0,
			      first << 5, 0, one << 16, 0, 0, 0, 0, 0, one, 0, one, 0, 0, 0, 0, 0 });
			continue;
		}
		const bool whole = c.cycle == Cycle::Copy; // copy rectangles include their last pixel
		const unsigned xl = width - whole;
		const unsigned yl = (first + c.strip) * c.zoom - whole;
		const uint32_t s = c.mirror ? 32u << 5 : 0u;
		const uint32_t dsdx = (whole ? 4096 : 1024) * (c.palette ? 2 : 1) / c.zoom;
		rdp({ (0x24u << 24) | (xl << 14) | (yl << 2), first * c.zoom << 2, (s << 16) | (first << 5),
		      (dsdx << 16) | (1024 / c.zoom) });
	}
	rdp.wait();
}

struct Samples
{
	unsigned scale = 1;
	std::vector<RDP::RGBA> px;
	const RDP::RGBA &at(unsigned x, unsigned y) const { return px[size_t(y) * FB_WIDTH * scale + x]; }
};

bool same(const RDP::RGBA &a, const RDP::RGBA &b)
{
	return a.r == b.r && a.g == b.g && a.b == b.b;
}

// Scan a colour image out with every VI filter off: NTSC 320x240 timing, each
// sample in two output columns.
std::vector<RDP::RGBA> scan(CommandProcessor &cp, uint32_t addr, unsigned &width, unsigned &height)
{
	cp.set_vi_register(VIRegister::Control, VI_CONTROL_TYPE_RGBA5551_BIT | VI_CONTROL_AA_MODE_RESAMP_REPLICATE_BIT);
	cp.set_vi_register(VIRegister::Origin, addr);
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
	std::vector<RDP::RGBA> colors;
	cp.scanout_sync(colors, width, height, opts);
	return colors;
}

int origin_x, origin_y; // the output pixel of sample (0, 0) at 1x

// Samples the scanout does not show are black; no case looks at them.
Samples read_samples(CommandProcessor &cp, uint32_t addr, unsigned scale)
{
	Samples out;
	out.scale = scale;
	out.px.assign(size_t(FB_WIDTH) * scale * FB_HEIGHT * scale, RDP::RGBA{});
	unsigned w = 0, h = 0;
	const auto colors = scan(cp, addr, w, h);
	for (int y = 0; y < int(FB_HEIGHT * scale); y++)
		for (int x = 0; x < int(FB_WIDTH * scale); x++)
		{
			const int cx = 2 * x + origin_x * int(scale), cy = y + origin_y * int(scale);
			if (cx >= 0 && cy >= 0 && cx < int(w) && cy < int(h))
				out.px[size_t(y) * FB_WIDTH * scale + x] = colors[size_t(cy) * w + cx];
		}
	return out;
}

// The picture's sample that sample (x, y) of a copy must show.
using Source = std::function<RDP::RGBA(int x, int y)>;

unsigned compare(const Samples &got, unsigned x_end, unsigned y_end, const Source &want)
{
	unsigned wrong = 0;
	const unsigned k = got.scale;
	// The scanout cuts a few columns and rows off at the borders.
	for (unsigned y = 4 * k; y < (y_end - 4) * k; y++)
		for (unsigned x = 10 * k; x < (x_end == FB_WIDTH ? x_end - 10 : x_end) * k; x++)
		{
			const RDP::RGBA is = got.at(x, y), wanted = want(int(x), int(y));
			if (same(is, wanted))
				continue;
			if (!wrong++)
				printf("first difference at sample %u, %u: %02x%02x%02x, not %02x%02x%02x\n", x, y, is.r, is.g, is.b,
				       wanted.r, wanted.g, wanted.b);
		}
	return wrong;
}

void expect_same(const std::string &name, unsigned wrong)
{
	printf("%s: %u samples differ\n", name.c_str(), wrong);
	if (wrong)
		fail(name + ": " + std::to_string(wrong) + " samples differ");
}

unsigned count_detail(const Samples &s, unsigned x_end)
{
	unsigned detail = 0;
	for (unsigned y = 4 * s.scale; y < 200 * s.scale; y++)
		for (unsigned x = 10 * s.scale; x < x_end * s.scale; x++)
			detail += !same(s.at(x, y), s.at(x - x % s.scale, y - y % s.scale));
	return detail;
}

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
		return {};
	gpu->device.set_context(gpu->context);
	return gpu;
}

std::vector<uint8_t> copy_in_rdram(const uint8_t *rdram)
{
	return { rdram + COPY, rdram + COPY + FB_BYTES };
}

struct NamedCopy
{
	const char *name;
	Copy copy;
	unsigned width;
};

const NamedCopy copies[] = {
	{ "copy mode", { Cycle::Copy }, FB_WIDTH },
	{ "point", { Cycle::One }, FB_WIDTH },
	{ "bilinear", { Cycle::One, true }, FB_WIDTH },
	{ "mirrored", { Cycle::One, false, 1, STRIP, 0, false, true }, 32 },
	{ "palette", { Cycle::One, false, 1, STRIP, 0, true }, 32 },
	{ "narrow picture", { Cycle::One, false, 1, STRIP, 0, false, false, { NARROW, 64, B16 } }, 64 },
	{ "8-bit picture", { Cycle::One, false, 1, STRIP, 0, false, false, { BYTES, FB_WIDTH, B8 } }, FB_WIDTH },
	{ "32-bit picture", { Cycle::One, false, 1, STRIP, 0, false, false, { WIDE, FB_WIDTH, B32 } }, 32 },
	{ "depth image", { Cycle::One, false, 1, STRIP, 0, false, false, { DEPTH } }, FB_WIDTH },
	{ "block", { Cycle::One, false, 1, STRIP, 0, false, false, { NARROW, 64, B16 }, Way::Block }, 64 },
	{ "triangle", { Cycle::One, false, 1, STRIP, 0, false, false, {}, Way::Triangle }, FB_WIDTH },
	{ "other submission", { Cycle::One, false, 1, STRIP, 0, false, false, {}, Way::OtherSubmission }, FB_WIDTH },
	{ "loaded state", { Cycle::One, false, 1, STRIP, 0, false, false, {}, Way::LoadedState }, FB_WIDTH },
	{ "next pixel", { Cycle::Two }, FB_WIDTH },
	{ "next pixel, triangle", { Cycle::Two, false, 1, STRIP, 0, false, false, {}, Way::Triangle }, FB_WIDTH },
	{ "magnified", { Cycle::One, true, 4, 4, 1 }, FB_WIDTH },
};

// A 5-bit colour as scanned out.
uint8_t from_5_bits(unsigned c) { return uint8_t(c << 3); }

// The palette turns a texel's byte into itself, in red and green.
uint16_t palette_entry(unsigned i) { return uint16_t(((i >> 3) << 11) | ((i & 31) << 6) | 1); }

void run(uint8_t *rdram, unsigned scale, CommandProcessorFlags flags, bool effects, bool native_tex_rect,
         std::vector<std::vector<uint8_t>> &native_rdram)
{
	setenv("PARALLEL_RDP_FB_EFFECTS", effects ? "1" : "0", 1);
	const std::unique_ptr<Gpu> gpu = make_gpu();
	if (!gpu)
		return fail("lavapipe device creation failed");
	CommandProcessor cp(gpu->device, rdram, 0, RDRAM_SIZE, RDRAM_SIZE / 2, flags);
	Quirks quirks;
	quirks.set_native_resolution_tex_rect(native_tex_rect);
	cp.set_quirks(quirks);
	const Rdp rdp{ cp };
	const std::string at = " " + std::to_string(scale) + "x" + (native_tex_rect ? " snapped" : "") +
	                       (effects ? "" : " off");

	// The renderer lowers a scale that the device's limits do not fit. Lavapipe
	// keeps 8x only with the test build's fit override, which the .8x test sets.
	if (cp.get_scaling_factor() != scale)
		return fail("the device renders at " + std::to_string(cp.get_scaling_factor()) + "x, not at" + at);

	if (scale == 1)
	{
		clear(rdp, { MARKER });
		rdp({ 0x37u << 24, 0xffffffff });
		rdp({ (0x36u << 24) | (299u << 14) | (199u << 2), (40u << 14) | (40u << 2) });
		rdp.wait();
		unsigned w = 0, h = 0;
		const auto colors = scan(cp, MARKER, w, h);
		size_t p = 0;
		while (p < colors.size() && !colors[p].r)
			p++;
		if (p == colors.size())
			return fail("the marker is not in the scanout");
		origin_x = int(p % w) - 80;
		origin_y = int(p / w) - 40;
	}

	// The same triangles, cut off at 64 pixels, in 32 bits, and as bytes: red in
	// even columns, green in odd ones.
	draw_picture(rdp, { NARROW, 64, B16 });
	draw_picture(rdp, { BYTES, FB_WIDTH, B8 });
	draw_picture(rdp, { WIDE, FB_WIDTH, B32 });
	draw_picture(rdp, {}, true);
	rdp.wait();
	const Samples picture = read_samples(cp, PICTURE, scale);
	if (scale > 1 && count_detail(picture, FB_WIDTH - 10) < 1000)
		fail("the picture has no detail between native pixels" + at);
	const Samples depth = read_samples(cp, DEPTH, scale);
	if (scale > 1 && count_detail(depth, FB_WIDTH - 10) < 1000)
		fail("the depth image has no detail between native pixels" + at);

	size_t index = 0;
	const auto check_rdram = [&](const std::string &name) {
		auto bytes = copy_in_rdram(rdram);
		if (scale == 1)
			native_rdram.push_back(std::move(bytes));
		else if (bytes != native_rdram[index])
			fail(name + at + ": RDRAM differs from 1x");
		index++;
	};

	const int k = int(scale);
	for (const auto &c : copies)
	{
		copy_picture(rdp, c.copy);
		check_rdram(c.name);
		if (scale == 1)
			continue;
		const Samples got = read_samples(cp, COPY, scale);
		if (!effects)
		{
			// Point-sampled one-to-one copies are the 1x picture, pixel by pixel. A triangle's next
			// pixel is an output one: only its last column in a native pixel shows the next texel.
			const bool output_step = c.copy.cycle == Cycle::Two && c.copy.way == Way::Triangle;
			if (c.copy.zoom == 1)
				expect_same(c.name + at + " against native pixels", compare(got, c.width, 200, [&](int x, int y) {
					if (output_step)
						return picture.at((x + 1) / k * k, y - y % k);
					return got.at(x - x % k, y - y % k);
				}));
			continue;
		}
		if (c.copy.zoom > 1)
		{
			if (count_detail(got, FB_WIDTH - 10) < 1000)
				fail(c.name + at + ": no detail");
			Copy taller = c.copy;
			taller.strip = 5;
			copy_picture(rdp, taller);
			const Samples other = read_samples(cp, COPY, scale);
			expect_same(c.name + at + " in other strips",
			            compare(got, FB_WIDTH, 200, [&](int x, int y) { return other.at(x, y); }));
			continue;
		}
		expect_same(c.name + at, compare(got, c.width, 200, [&](int x, int y) {
			if (c.copy.way == Way::LoadedState)
				return RDP::RGBA{ from_5_bits(STATE_TEXEL >> 11), from_5_bits((STATE_TEXEL >> 6) & 31),
				                  from_5_bits((STATE_TEXEL >> 1) & 31), 0xff };
			if (c.copy.mirror)
				return picture.at(32 * k - 1 - x, y);
			// At the same subsample: a rectangle's next pixel is a native one, a triangle's an output one.
			const int next = c.copy.cycle != Cycle::Two ? 0 : c.copy.way == Way::Triangle ? 1 : k;
			RDP::RGBA p = (c.copy.source.addr == DEPTH ? depth : picture).at(x + next, y);
			if (c.copy.source.size == B8)
				p.r = p.g = p.b = (x / k) & 1 ? p.g : p.r; // the byte each column stores
			if (c.copy.palette)
			{
				const unsigned high = (p.r & 0xf8u) | (p.g >> 5); // the pixel's first byte
				const unsigned entry = palette_entry(high);
				p.r = from_5_bits(entry >> 11);
				p.g = from_5_bits((entry >> 6) & 31);
				p.b = 0;
			}
			return p;
		}));
	}

	// The CPU draws a block into the finished picture, and touches up single
	// pixels beside it: their neighbours keep their upscaled samples.
	const auto cpu_color = [](unsigned x, unsigned y) { return uint16_t(((x * 7 + y * 3) & 0x7fff) << 1 | 1); };
	for (unsigned y = 50; y < 90; y++)
		for (unsigned x = 60; x < 140; x++)
			write16(rdram, PICTURE + 2 * (y * FB_WIDTH + x), cpu_color(x, y));
	const auto cpu_wrote = [](int x, int y) {
		return y >= 50 && y < 90 && ((x >= 60 && x < 140) || (x >= 160 && x < 240 && x % 4 == y % 4));
	};
	for (unsigned y = 50; y < 90; y++)
		for (unsigned x = 160; x < 240; x++)
			if (cpu_wrote(x, y))
				write16(rdram, PICTURE + 2 * (y * FB_WIDTH + x), cpu_color(x, y));
	cp.end_write_rdram();
	copy_picture(rdp, copies[1].copy);
	check_rdram("CPU block");
	if (scale == 1)
		return;
	const Samples got = read_samples(cp, COPY, scale);
	expect_same("CPU block" + at, compare(got, FB_WIDTH, 200, [&](int x, int y) {
		const int px = x / k, py = y / k;
		if (cpu_wrote(px, py))
		{
			const unsigned v = cpu_color(px, py);
			return RDP::RGBA{ from_5_bits(v >> 11), from_5_bits((v >> 6) & 31), from_5_bits((v >> 1) & 31), 0xff };
		}
		return effects ? picture.at(x, y) : picture.at(px * k, py * k);
	}));
}
}

int main(int argc, char **argv)
{
	std::string scales = "24";
	if (argc == 3 && strcmp(argv[1], "--scales") == 0)
		scales = argv[2];
	const std::string icd = find_lavapipe_icd();
	if (icd.empty())
	{
		printf("SKIP: no lavapipe ICD (set VK_LAVAPIPE_ICD to override).\n");
		return 77;
	}
	// Only lavapipe: this test must never take a hardware GPU.
	setenv("VK_DRIVER_FILES", icd.c_str(), 1);
	setenv("VK_ICD_FILENAMES", icd.c_str(), 1);
	// The first effect draw must not depend on a pipeline built in the background.
	setenv("PARALLEL_RDP_FORCE_SYNC_SHADER", "1", 1);
	if (!Vulkan::Context::init_loader(nullptr) || !make_gpu())
	{
		printf("SKIP: no Vulkan device on lavapipe.\n");
		return 77;
	}

	auto *rdram = static_cast<uint8_t *>(aligned_alloc(64 * 1024, RDRAM_SIZE));
	memset(rdram, 0, RDRAM_SIZE);
	for (unsigned i = 0; i < 256; i++)
		write16(rdram, TLUT + 2 * i, palette_entry(i));

	std::vector<std::vector<uint8_t>> native_rdram;
	run(rdram, 1, CommandProcessorFlags(0), true, false, native_rdram);
	for (const char digit : scales)
	{
		const unsigned scale = unsigned(digit - '0');
		const auto flags = scale == 2 ? COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT :
		                   scale == 4 ? COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT : COMMAND_PROCESSOR_FLAG_UPSCALING_8X_BIT;
		run(rdram, scale, flags, true, false, native_rdram);
		if (scale == 4)
			run(rdram, scale, flags, true, true, native_rdram);
		if (scale == 2)
			run(rdram, scale, flags, false, true, native_rdram);
	}
	free(rdram);
	if (failures)
	{
		fprintf(stderr, "%u failures\n", failures);
		return 1;
	}
	return 0;
}
