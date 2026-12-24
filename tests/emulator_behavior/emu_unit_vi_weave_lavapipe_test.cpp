// SPDX-License-Identifier: MIT
//
// Interlaced (serrated) scanout at every upscale factor, on lavapipe.
//
// At N > 1 the VI scans an interlaced mode progressively (VideoInterface,
// SerratedField0): every scanout draws every output row, and a field-1 scanout
// of the buffer the previous field-0 scanout read is drawn with that
// scanout's registers. At 1x the weave is unchanged.
//
// The framebuffer is drawn by the RDP in the upscaled pass, so its upscaled
// rows are told apart: shaded rectangles, 1-cycle, dither off, whose red grows
// 8 per native line, one 32-line band per green step. Upscaled row v holds
// 8 * v / N (red the low eight bits, green above). The ramp is first read back
// through non-serrated scanouts; only then are serrated scanouts read.
//
// For each field register pair (from interlaced titles' saved machine states
// and VI mode tables) at N = 2, 4 and 8, every VI filter off:
//   1. going down a column the framebuffer row shown never decreases;
//   2. it grows by exactly one per output row with YScale 0x800, by at most
//      one with a smaller YScale, so every row in range is shown; only the
//      last row the mode reads may repeat, at the window's end;
//   3. every output row shows the row the scan arithmetic gives;
//   4. consecutive scanouts (field 0, field 1, ...) of one buffer are identical,
//      the first after a mode change included;
//   5. with the VI scale filter on (a ramp of one red step per two native
//      lines), 1 and 4 still hold;
//   6. with that filter on, the rows under the last line show nothing of the
//      framebuffer lines that neither field reads at 1x (run_unread_lines).
// At 1x the weave's rows are checked against the weave arithmetic. Two buffers
// read by alternating fields each show only their own buffer and count as
// own-register scanouts. A buffer swap between the fields (field 0 of A, then
// field 1, field 0 and field 1 of B), on one pair of each row of ADR-0036
// decision 6's table at every factor: every output row of every scanout is
// checked against the scan arithmetic of the registers it uses, or against the
// previous image where it draws nothing; B's first field 1 is counted exactly
// once (above 1x); its rows equal B's field 0's on the rows both draw in the
// modes of offset 0 and differ on at least one in the others. A save after any
// scanout, loaded into a fresh renderer with the loaded VI registers, continues
// with the images of the run that saved; loaded without the registers, the
// count of differing scanouts is reported, not checked.
//
// A non-serrated picture that moves up and down ends at V_END and leaves nothing
// of the previous picture (run_shaken, every factor).
//
// Only one renderer exists at a time (Processor waits for its release). The
// ctest runs 1x, 2x and 4x, about 1.6 GB at peak on lavapipe. VI_WEAVE_8X=1
// adds 8x everywhere; VI_WEAVE_SCALES=8 runs every case at 8x alone. An 8x
// renderer alone holds about 3.5 GB (tile buffers sized by the factor squared)
// and the 8x cases peak at about 5.4 GB, so 8x runs in the heavy tier
// (emu.unit.vi_weave_lavapipe.8x), under its 8 GB cap. VI_WEAVE_SCALES (digits, e.g. 24) and VI_WEAVE_PAIRS (names,
// comma-separated) narrow a run; VI_WEAVE_MEM=1 prints resident and peak
// memory after each case. With VI_WEAVE_OUT set to an existing directory, the
// 1x serrated scanouts and every non-serrated readback are written there as
// raw RGBA (<case>-<width>x<height>.rgba), to compare two builds byte for byte.
// Exit 0 on success, 1 on any failure, 77 without lavapipe.
#include "rdp_device.hpp"
#include "context.hpp"
#include "device.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace RDP;

namespace
{
constexpr size_t RDRAM_SIZE = 4 * 1024 * 1024;
constexpr uint32_t FB_A = 0x100000;
constexpr uint32_t FB_B = 0x280000;
constexpr unsigned FB_ROWS = 512;
constexpr unsigned BLUE_A = 0x40;
constexpr unsigned BLUE_B = 0xc0;
constexpr int BLANK = -1;
constexpr int OTHER_BUFFER = -2;
constexpr int OFF_GRID = -3;

unsigned failures = 0;

void fail(const std::string &what)
{
	fprintf(stderr, "FAIL: %s\n", what.c_str());
	failures++;
}

// With VI_WEAVE_MEM=1, the process's resident and peak memory after each case.
void mem_note(const std::string &what)
{
	const char *on = getenv("VI_WEAVE_MEM");
	if (!on || strcmp(on, "1") != 0)
		return;
	FILE *f = fopen("/proc/self/status", "r");
	if (!f)
		return;
	char line[256];
	long rss = -1, hwm = -1;
	while (fgets(line, sizeof(line), f))
	{
		if (!strncmp(line, "VmRSS:", 6))
			rss = strtol(line + 6, nullptr, 10);
		else if (!strncmp(line, "VmHWM:", 6))
			hwm = strtol(line + 6, nullptr, 10);
	}
	fclose(f);
	printf("mem %-48s rss %6ld MB peak %6ld MB\n", what.c_str(), rss / 1024, hwm / 1024);
	fflush(stdout);
}

struct Field
{
	unsigned origin_line; // in framebuffer lines from the buffer's base
	uint32_t v_start, y_scale;
};

struct Pair
{
	const char *name;
	uint32_t status, width, h_start, x_scale;
	Field field[2];
	bool field_bit_held; // every scanout reports field 0
};

// Registers as the titles program them; the probe forces RGBA8888 and gamma off.
const Pair pairs[] = {
	{ "w640-y800-ystart200", 0x00013056, 640, 0x006c02ec, 0x400,
	  { { 1, 0x002301fd, 0x02000800 }, { 2, 0x002501ff, 0x02000800 } }, false },
	{ "w596-y800", 0x00003242, 596, 0x007d02d8, 0x400,
	  { { 1, 0x003901ed, 0x00000800 }, { 2, 0x003b01ef, 0x00000800 } }, false },
	{ "w392-y600", 0x00003242, 392, 0x007802d9, 0x2a0,
	  { { 1, 0x003b01ef, 0x00000600 }, { 2, 0x003d01f1, 0x00000600 } }, false },
	{ "w412-y500", 0x00003242, 412, 0x007902d1, 0x2cc,
	  { { 1, 0x003e01e7, 0x00000500 }, { 2, 0x004001e9, 0x00000500 } }, false },
	{ "w376-y500", 0x00003242, 376, 0x007802cc, 0x293,
	  { { 1, 0x003f01e9, 0x00000500 }, { 2, 0x004101eb, 0x00000500 } }, false },
	// Monopoly: one origin, the fields half a line apart in Y offset.
	{ "monopoly-w320", 0x00013056, 320, 0x006c02ec, 0x200,
	  { { 1, 0x002301fd, 0x01000400 }, { 1, 0x002501ff, 0x03000400 } }, false },
	// n64-systemtest: the same registers every scanout.
	{ "same-regs-field-alternating", 0x0000324e, 320, 0x006c02ec, 0x200,
	  { { 0, 0x002501ff, 0x00000400 }, { 0, 0x002501ff, 0x00000400 } }, false },
	{ "same-regs-field-held-0", 0x0000324e, 320, 0x006c02ec, 0x200,
	  { { 0, 0x002501ff, 0x00000400 }, { 0, 0x002501ff, 0x00000400 } }, true },
	// Turok 2: an odd YScale step, which has no exact half.
	{ "turok2-w480-y68b", 0x00003246, 480, 0x008b02d1, 0x34c,
	  { { 0, 0x003a01ef, 0x0200068b }, { 1, 0x003c01f1, 0x0200068b } }, false },
};

// GoldenEye 007 in an explosion, from saved machine states. Not interlaced: these are not two fields, but
// the highest and the lowest position of the shaken picture.
const Pair shaken = { "shaken", 0x00013016, 320, 0x006c02ec, 0x200,
	                  { { 0, 0x001701f1, 0x400 }, { 0, 0x0033020d, 0x400 } }, true };

std::string find_lavapipe_icd()
{
	if (const char *env = getenv("VK_LAVAPIPE_ICD"))
		return env;
	for (const char *path : { "/usr/share/vulkan/icd.d/lvp_icd.x86_64.json", "/usr/share/vulkan/icd.d/lvp_icd.json" })
		if (FILE *f = fopen(path, "r"))
		{
			fclose(f);
			return path;
		}
	return {};
}

// One renderer. Its buffers are released only when the device's frame contexts
// recycle, so the destructor waits for the device to go idle: otherwise the next
// renderer's buffers are allocated while these still exist (an 8x renderer's are
// about 3.5 GB on lavapipe, mostly tile buffers sized by the factor squared).
struct Processor
{
	Vulkan::Device *device = nullptr;
	uint8_t *rdram = nullptr;
	std::unique_ptr<CommandProcessor> cp;
	~Processor()
	{
		cp.reset();
		if (device)
			device->wait_idle();
		free(rdram);
	}
};

bool make(Vulkan::Device &device, unsigned k, Processor &p)
{
	CommandProcessorFlags flags = 0;
	if (k == 2)
		flags = COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT;
	else if (k == 4)
		flags = COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT;
	else if (k == 8)
	{
		flags = COMMAND_PROCESSOR_FLAG_UPSCALING_8X_BIT;
		// 8x binds more than lavapipe's 128 MiB storage range, so the renderer
		// would lower it to 4x. The test build's fit override keeps 8x.
		setenv("PARALLEL_RDP_TEST_UPSCALING_FIT", "off", 1);
	}
	p.device = &device;
	p.rdram = static_cast<uint8_t *>(aligned_alloc(64 * 1024, RDRAM_SIZE));
	memset(p.rdram, 0, RDRAM_SIZE);
	p.cp.reset(new CommandProcessor(device, p.rdram, 0, RDRAM_SIZE, RDRAM_SIZE / 2, flags));
	if (p.cp->get_scaling_factor() != k)
	{
		fail("the renderer runs at " + std::to_string(p.cp->get_scaling_factor()) + "x, not the " +
		     std::to_string(k) + "x asked for");
		return false;
	}
	return p.cp->device_is_supported();
}

void enqueue(CommandProcessor &cp, const std::vector<uint32_t> &w)
{
	cp.enqueue_command(unsigned(w.size()), w.data());
}

// A shaded RDP triangle covering columns [0, width) and rows [y0, y1): colour
// (r + dr * (y - y0), g, b, 255), with r and dr in 1/65536 and no X gradient.
void shade_rect(CommandProcessor &cp, unsigned width, unsigned y0, unsigned y1, uint32_t r, uint32_t dr, uint32_t g,
                uint32_t b)
{
	const uint32_t x_right = width << 16;
	const uint32_t rgba[4] = { r, g << 16, b << 16, 255u << 16 };
	const uint32_t de[4] = { dr, 0, 0, 0 };
	const auto ints = [](const uint32_t *v, unsigned i) { return (v[i] & 0xffff0000u) | (v[i + 1] >> 16); };
	const auto fracs = [](const uint32_t *v, unsigned i) { return (v[i] << 16) | (v[i + 1] & 0xffffu); };
	enqueue(cp, {
		// Shade triangle, major edge (H) on the left; YL, then YM and YH, in s11.2.
		(0x0cu << 24) | (1u << 23) | (y1 << 2), ((y1 << 2) << 16) | (y0 << 2),
		x_right, 0, 0, 0, x_right, 0, // XL, DxLDy, XH, DxHDy, XM, DxMDy
		ints(rgba, 0), ints(rgba, 2), 0, 0, fracs(rgba, 0), fracs(rgba, 2), 0, 0,
		ints(de, 0), ints(de, 2), ints(de, 0), ints(de, 2), // d/de and d/dy are equal: vertical edges
		fracs(de, 0), fracs(de, 2), fracs(de, 0), fracs(de, 2),
	});
}

// Draws the ramp into the RGBA8888 colour image at fb (width pixels wide).
// fine: red 8 per line in 32-line bands, green the band. coarse: red one per
// two lines, green 0.
void draw_ramp(CommandProcessor &cp, uint32_t fb, unsigned width, unsigned blue, bool fine)
{
	enqueue(cp, { (0x3fu << 24) | (0u << 21) | (3u << 19) | (width - 1), fb });       // SetColorImage, RGBA32
	enqueue(cp, { 0x2du << 24, ((width << 2) << 12) | (FB_ROWS << 2) });              // SetScissor
	enqueue(cp, { (0x2fu << 24) | (3u << 6) | (3u << 4), 0 });                        // SetOtherModes: 1-cycle, no dither
	// SetCombine: colour = SHADE, alpha = 1, both cycles.
	enqueue(cp, { (0x3cu << 24) | (15u << 20) | (31u << 15) | (7u << 12) | (7u << 9) | (15u << 5) | 31u,
	              (15u << 28) | (15u << 24) | (7u << 21) | (7u << 18) | (4u << 15) | (7u << 12) | (6u << 9) |
	              (4u << 6) | (7u << 3) | 6u });
	if (fine)
		for (unsigned band = 0; band < FB_ROWS / 32; band++)
			shade_rect(cp, width, band * 32, band * 32 + 32, 0, 8u << 16, band, blue);
	else
		shade_rect(cp, width, 0, FB_ROWS, 0, 0x8000, 0, blue);
	enqueue(cp, { 0x29u << 24, 0 }); // SyncFull
	cp.wait_for_timeline(cp.signal_timeline());
}

struct Image
{
	std::vector<RGBA> pixels;
	unsigned width = 0, height = 0;

	uint64_t hash() const
	{
		uint64_t h = 1469598103934665603ull;
		const auto *bytes = reinterpret_cast<const uint8_t *>(pixels.data());
		for (size_t i = 0; i < pixels.size() * sizeof(RGBA); i++)
			h = (h ^ bytes[i]) * 1099511628211ull;
		return h ^ (uint64_t(width) << 32) ^ height;
	}
};

uint32_t vi_status(const Pair &pair, bool serrated)
{
	uint32_t status = pair.status & ~uint32_t(VI_CONTROL_TYPE_MASK | VI_CONTROL_GAMMA_ENABLE_BIT);
	status |= VI_CONTROL_TYPE_RGBA8888_BIT;
	if (!serrated)
		status &= ~uint32_t(VI_CONTROL_SERRATE_BIT);
	return status;
}

// The VI registers of one scanout, in VIRegister order.
struct Registers
{
	uint32_t r[unsigned(VIRegister::Count)] = {};
};

Registers registers(const Pair &pair, uint32_t fb, const Field &field, uint32_t field_bit, bool serrated)
{
	Registers regs;
	auto set = [&](VIRegister reg, uint32_t value) { regs.r[unsigned(reg)] = value; };
	set(VIRegister::Control, vi_status(pair, serrated));
	set(VIRegister::Origin, fb + field.origin_line * pair.width * 4);
	set(VIRegister::Width, pair.width);
	set(VIRegister::Intr, 2);
	set(VIRegister::VCurrentLine, field_bit);
	set(VIRegister::Timing, 0x03e52239);
	set(VIRegister::VSync, 0x20c);
	set(VIRegister::HSync, 0xc15);
	set(VIRegister::Leap, 0x0c150c15);
	set(VIRegister::HStart, pair.h_start);
	set(VIRegister::VStart, field.v_start);
	set(VIRegister::VBurst, 0x000e0204);
	set(VIRegister::XScale, pair.x_scale);
	set(VIRegister::YScale, field.y_scale);
	return regs;
}

Image scan(CommandProcessor &cp, const Registers &regs, bool scale_filter)
{
	for (unsigned i = 0; i < unsigned(VIRegister::Count); i++)
		cp.set_vi_register(VIRegister(i), regs.r[i]);

	// The core's scanout options (rdp_frame_mapping.hpp), with every filter
	// that would disturb the ramp off.
	ScanoutOptions opts;
	opts.persist_frame_on_invalid_input = true;
	opts.blend_previous_frame = true;
	opts.vi.serrate = true;
	opts.vi.aa = false;
	opts.vi.scale = scale_filter;
	opts.vi.dither_filter = false;
	opts.vi.divot_filter = false;
	opts.vi.gamma_dither = false;
	Image image;
	cp.scanout_sync(image.pixels, image.width, image.height, opts);
	return image;
}

// Where two images of one size differ: pixel count and the row range.
std::string difference(const Image &a, const Image &b)
{
	if (a.width != b.width || a.height != b.height)
		return "size " + std::to_string(a.width) + "x" + std::to_string(a.height) + " against " +
		       std::to_string(b.width) + "x" + std::to_string(b.height);
	size_t count = 0;
	int first = -1, last = -1, x0 = -1;
	for (unsigned y = 0; y < a.height; y++)
		for (unsigned x = 0; x < a.width; x++)
			if (memcmp(&a.pixels[y * a.width + x], &b.pixels[y * a.width + x], sizeof(RGBA)) != 0)
			{
				if (first < 0)
				{
					first = int(y);
					x0 = int(x);
				}
				last = int(y);
				count++;
			}
	if (!count)
		return "identical";
	const RGBA &pa = a.pixels[first * a.width + x0], &pb = b.pixels[first * a.width + x0];
	char buf[256];
	snprintf(buf, sizeof(buf), "%zu pixels in rows %d-%d; first (%d, %d): %02x%02x%02x%02x against %02x%02x%02x%02x",
	         count, first, last, x0, first, pa.r, pa.g, pa.b, pa.a, pb.r, pb.g, pb.b, pb.a);
	return buf;
}

bool image_ok(const Image &image, const std::string &what)
{
	if (image.pixels.empty() || image.pixels.size() != size_t(image.width) * image.height)
	{
		fail(what + ": scanout failed");
		return false;
	}
	return true;
}

void dump(const Image &image, const std::string &name)
{
	const char *dir = getenv("VI_WEAVE_OUT");
	if (!dir || !*dir)
		return;
	const std::string path = std::string(dir) + "/" + name + "-" + std::to_string(image.width) + "x" +
	                         std::to_string(image.height) + ".rgba";
	FILE *f = fopen(path.c_str(), "wb");
	if (!f || fwrite(image.pixels.data(), sizeof(RGBA), image.pixels.size(), f) != image.pixels.size())
		fail("cannot write " + path);
	if (f)
		fclose(f);
}

// The upscaled framebuffer row a fine-ramp pixel shows, or BLANK, OTHER_BUFFER, OFF_GRID.
int fine_row(const RGBA &p, unsigned k, unsigned blue)
{
	if (p.b != blue)
		return p.b == BLUE_A || p.b == BLUE_B ? OTHER_BUFFER : BLANK;
	const int value = int(p.g) * 256 + int(p.r);
	const int step = 8 / int(k);
	return value % step ? OFF_GRID : value / step;
}

struct Columns
{
	unsigned x[3];
};

Columns columns(const Pair &pair, unsigned k)
{
	const int h0 = int((pair.h_start >> 16) & 0x3ff) - int(VI_H_OFFSET_NTSC) + 8;
	const int h1 = std::min(int(pair.h_start & 0x3ff) - int(VI_H_OFFSET_NTSC), int(VI_SCANOUT_WIDTH)) - 7;
	Columns c;
	for (unsigned q = 0; q < 3; q++)
		c.x[q] = unsigned(h0 + (h1 - h0) * int(q + 1) / 4) * k;
	return c;
}

// The rows of one column, after checking the other two columns agree.
std::vector<int> column_rows(const Image &image, const Pair &pair, unsigned k, unsigned blue, const std::string &what)
{
	const Columns cols = columns(pair, k);
	std::vector<int> rows[3];
	for (unsigned q = 0; q < 3; q++)
	{
		rows[q].resize(image.height);
		for (unsigned y = 0; y < image.height; y++)
			rows[q][y] = fine_row(image.pixels[y * image.width + cols.x[q]], k, blue);
	}
	if (rows[0] != rows[1] || rows[0] != rows[2])
		fail(what + ": columns disagree");
	return rows[0];
}

// A field's scan as VideoInterface decodes it, NTSC.
struct Scan
{
	int top, rows; // output rows [top, top + rows) at factor k
	int origin_line, y_start, y_add;
};

Scan field_scan(const Field &field, unsigned k, int select, bool weave)
{
	const int v_start_reg = int((field.v_start >> 16) & 0x3ff);
	const int v_end = int(field.v_start & 0x3ff);
	const int vs = (v_start_reg - int(VI_V_OFFSET_NTSC)) / 2;
	Scan s;
	s.rows = 2 * int(k) * ((v_end - v_start_reg) >> 1);
	s.top = weave ? 2 * int(k) * vs : int(k) * (2 * vs + select);
	s.origin_line = int(field.origin_line);
	s.y_start = int((field.y_scale >> 16) & 0xfff);
	s.y_add = int(field.y_scale & 0xfff);
	return s;
}

// Rows below the origin that a progressive scan never passes: those of the
// framebuffer line the last output line lies in, which is this field's last or, for
// field 0, the other field's, half a step further down. Without the scale filter.
int limit_row(const Scan &s, unsigned k, int select)
{
	const int last_line = (s.y_start + (s.rows / (2 * int(k)) - 1) * s.y_add + (select ? s.y_add >> 1 : 0)) >> 10;
	return (last_line + 1) * int(k) - 1;
}

// The framebuffer row output row u shows (progressive at k > 1, the weave at 1x),
// or BLANK where this scanout draws nothing.
int model_row(const Scan &s, unsigned k, int select, bool weave, int u)
{
	const int c = u - s.top;
	if (c < 0 || c >= s.rows)
		return BLANK;
	if (weave)
	{
		if ((c & 1) != select)
			return BLANK;
		return s.origin_line + (((c >> 1) * s.y_add + s.y_start) >> 10);
	}
	return s.origin_line * int(k) +
	       std::min((((c * s.y_add) >> 1) + s.y_start * int(k)) >> 10, limit_row(s, k, select));
}

// Assertions 1 to 3 for one scanout drawn with `field`'s registers.
void check_scan(const std::vector<int> &rows, const Field &field, unsigned k, int select, const std::string &what)
{
	const bool weave = k == 1;
	const Scan s = field_scan(field, k, select, weave);
	int prev = BLANK;
	unsigned wrong = 0, back = 0, skipped = 0;
	int first_wrong = -1;
	for (int u = std::max(0, s.top); u < std::min(int(rows.size()), s.top + s.rows); u++)
	{
		const int expect = model_row(s, k, select, weave, u);
		if (expect == BLANK)
			continue;
		if (rows[u] != expect)
		{
			if (!wrong++)
				first_wrong = u;
		}
		if (prev != BLANK && rows[u] >= 0)
		{
			if (rows[u] < prev)
				back++;
			// At 1x the weave's own rows step y_add / 1024 per field line.
			// The scan's limit row, and only that one, repeats to the window's end.
			else if (!weave && (s.y_add == 0x800 ? rows[u] != prev + 1 : rows[u] > prev + 1) &&
			         !(rows[u] == prev && prev == s.origin_line * int(k) + limit_row(s, k, select)))
				skipped++;
		}
		if (rows[u] >= 0)
			prev = rows[u];
	}
	if (wrong)
		fail(what + ": " + std::to_string(wrong) + " rows differ from the scan arithmetic, first at output row " +
		     std::to_string(first_wrong) + " (shown " + std::to_string(rows[first_wrong]) + ", expected " +
		     std::to_string(model_row(s, k, select, weave, first_wrong)) + ")");
	if (back)
		fail(what + ": " + std::to_string(back) + " back-steps");
	if (skipped)
		fail(what + ": " + std::to_string(skipped) + " rows skipped or repeated against YScale");
}

// The ramp read back through non-serrated scanouts from three origins.
bool check_ramp(CommandProcessor &cp, const Pair &pair, uint32_t fb, unsigned blue, unsigned k, const std::string &tag)
{
	bool ok = true;
	for (unsigned origin_line : { 0u, 200u, 400u })
	{
		const Field readback = { origin_line, 0x002501ff, 0x400 };
		const Image image = scan(cp, registers(pair, fb, readback, 0, false), false);
		const std::string what = tag + " readback from line " + std::to_string(origin_line);
		if (!image_ok(image, what))
			return false;
		dump(image, tag + "-readback-" + std::to_string(origin_line));
		const auto rows = column_rows(image, pair, k, blue, what);
		unsigned wrong = 0;
		// VStart 0x25 puts field line 0 at output line 1, YScale 0x400 one framebuffer line per field line.
		for (unsigned u = k; u < (1 + 237) * k && u < rows.size(); u++)
		{
			const int expect = int(origin_line * k + (u - k));
			if (expect < int(FB_ROWS * k) && rows[u] != expect)
				wrong++;
		}
		if (wrong)
		{
			fail(what + ": " + std::to_string(wrong) + " rows do not hold the ramp");
			ok = false;
		}
	}
	return ok;
}

// The field each scanout of a sequence reports, and the registers it is drawn with.
uint32_t field_bit(const Pair &pair, unsigned i)
{
	return pair.field_bit_held ? 0 : (i & 1);
}

// With the scale filter on, a mode that steps more than one framebuffer line shows
// nothing of the lines under the last one its two fields read at 1x. Those lines
// have another blue here. Each field is scanned with its own registers. At 1x this
// checks the test's own idea of the last line.
void run_unread_lines(Vulkan::Device &device, const Pair &pair, unsigned k)
{
	if ((pair.field[0].y_scale & 0xfff) <= 0x400)
		return;
	const std::string tag = std::string(pair.name) + "-unread-lines-" + std::to_string(k) + "x";
	int first_unread = 0;
	for (const Field &field : pair.field)
	{
		const Scan s = field_scan(field, 1, 0, true);
		const int y = s.y_start + (s.rows / 2 - 1) * s.y_add;
		first_unread = std::max(first_unread, s.origin_line + (y >> 10) + int(((y >> 5) & 31) != 0) + 1);
	}
	Processor p;
	if (!make(device, k, p))
	{
		fail(tag + ": lavapipe does not support the renderer");
		return;
	}
	auto &cp = *p.cp;
	draw_ramp(cp, FB_A, pair.width, BLUE_A, false);
	shade_rect(cp, pair.width, unsigned(first_unread), FB_ROWS, 0, 0, 0, BLUE_B);
	enqueue(cp, { 0x29u << 24, 0 }); // SyncFull
	cp.wait_for_timeline(cp.signal_timeline());

	const Columns cols = columns(pair, k);
	for (unsigned bit = 0; bit < 2; bit++)
	{
		// A scanout in between, so that field 1 has no field 0 to follow.
		scan(cp, registers(pair, FB_A, { 0, 0x002501ff, 0x400 }, 0, false), true);
		device.next_frame_context();
		const Image image = scan(cp, registers(pair, FB_A, pair.field[bit], bit, true), true);
		device.next_frame_context();
		const std::string what = tag + " field " + std::to_string(bit);
		if (!image_ok(image, what))
			return;
		for (unsigned y = 0; y < image.height; y++)
		{
			const unsigned blue = image.pixels[y * image.width + cols.x[1]].b;
			if (blue == 0 || blue == BLUE_A)
				continue;
			fail(what + ": output row " + std::to_string(y) + " shows framebuffer lines from " +
			     std::to_string(first_unread) + " on, which no field reads at 1x (blue " + std::to_string(blue) + ")");
			break;
		}
	}
	printf("%-28s %ux: unread lines checked\n", pair.name, k);
	fflush(stdout);
}

// A picture that is moved up and down, as GoldenEye 007 does while an explosion
// shakes the screen: the framebuffer lines above the visible area are cut off, the
// picture ends at V_END, and what it leaves uncovered is black, though the picture
// before it was drawn there.
void run_shaken(Vulkan::Device &device, unsigned k)
{
	Processor p;
	if (!make(device, k, p))
	{
		fail("shaken: lavapipe does not support the renderer");
		return;
	}
	draw_ramp(*p.cp, FB_A, shaken.width, BLUE_A, true);
	for (const Field &field : { shaken.field[0], shaken.field[1], shaken.field[0] })
	{
		const std::string what = "shaken-" + std::to_string(k) + "x V_START " + std::to_string(field.v_start >> 16);
		const Image image = scan(*p.cp, registers(shaken, FB_A, field, 0, false), false);
		device.next_frame_context();
		if (!image_ok(image, what))
			return;
		const Scan s = field_scan(field, k, 0, false);
		const int top = s.top / 2, end = top + s.rows / 2; // 240 output lines, not 480
		const auto rows = column_rows(image, shaken, k, BLUE_A, what);
		for (int u = 0; u < int(rows.size()); u++)
		{
			const int expect = u >= top && u < end ? u - top : BLANK;
			if (rows[u] == expect)
				continue;
			fail(what + ": output row " + std::to_string(u) + " shows framebuffer row " + std::to_string(rows[u]) +
			     ", expected " + std::to_string(expect));
			break;
		}
	}
	printf("%-28s %ux: checked\n", shaken.name, k);
	fflush(stdout);
}

// Assertions for one pair at factor k, same buffer for both fields.
void run_pair(Vulkan::Device &device, const Pair &pair, unsigned k)
{
	const std::string tag = std::string(pair.name) + "-" + std::to_string(k) + "x";
	Processor p;
	if (!make(device, k, p))
	{
		fail(tag + ": lavapipe does not support the renderer");
		return;
	}
	auto &cp = *p.cp;
	mem_note(tag + " renderer made");
	draw_ramp(cp, FB_A, pair.width, BLUE_A, true);
	device.next_frame_context();
	if (!check_ramp(cp, pair, FB_A, BLUE_A, k, tag))
		return;
	mem_note(tag + " readback done");

	// Fields 0, 1, 0, 1 of one buffer.
	uint64_t first_hash = 0;
	Image first;
	for (unsigned i = 0; i < 4; i++)
	{
		const uint32_t bit = field_bit(pair, i);
		const Image image = scan(cp, registers(pair, FB_A, pair.field[bit], bit, true), false);
		device.next_frame_context();
		const std::string what = tag + " scanout " + std::to_string(i) + " (field " + std::to_string(bit) + ")";
		if (!image_ok(image, what))
			return;
		if (k == 1)
		{
			dump(image, tag + "-serrated-" + std::to_string(i));
			// The weave: each field drawn with its own registers on its own rows.
			check_scan(column_rows(image, pair, k, BLUE_A, what), pair.field[bit], k, int(bit == 0), what);
			continue;
		}
		// Progressive: both fields drawn with field 0's registers (rule 1).
		check_scan(column_rows(image, pair, k, BLUE_A, what), pair.field[0], k, 1, what);
		// Scanout 0 follows the non-serrated readback, whose image has another
		// size, so nothing of it may show in the undrawn rows either.
		if (i == 0)
		{
			first_hash = image.hash();
			first = image;
		}
		else if (image.hash() != first_hash)
			fail(what + ": differs from scanout 0: " + difference(image, first));
	}

	mem_note(tag + " serrated done");
	if (k > 1)
	{
		const auto stats = cp.get_statistics();
		if (stats.serrated_own_register_scanouts != 0)
			fail(tag + ": " + std::to_string(stats.serrated_own_register_scanouts) +
			     " own-register scanouts for one buffer");

		// Assertion 5: the scale filter on, a ramp that stays ordered under interpolation.
		draw_ramp(cp, FB_A, pair.width, BLUE_A, false);
		const Columns cols = columns(pair, k);
		for (unsigned i = 0; i < 4; i++)
		{
			const uint32_t bit = field_bit(pair, i);
			const Image image = scan(cp, registers(pair, FB_A, pair.field[bit], bit, true), true);
			device.next_frame_context();
			const std::string what = tag + " scale filter scanout " + std::to_string(i);
			if (!image_ok(image, what))
				return;
			const Scan s = field_scan(pair.field[0], k, 1, false);
			unsigned back = 0;
			int prev = -1;
			for (int u = s.top; u < std::min(int(image.height), s.top + s.rows); u++)
			{
				const RGBA &px = image.pixels[u * image.width + cols.x[1]];
				if (px.b == 0)
					continue;
				if (px.r < prev)
					back++;
				prev = px.r;
			}
			if (back)
				fail(what + ": " + std::to_string(back) + " back-steps");
			if (i == 1)
				first_hash = image.hash();
			else if (i > 1 && image.hash() != first_hash)
				fail(what + ": differs from scanout 1");
		}
	}
	mem_note(tag + " scale filter done");
	printf("%-28s %ux: checked\n", pair.name, k);
	fflush(stdout);
}

// Field 0 from buffer A, field 1 from buffer B: each scanout shows only its own buffer.
void run_alternate_buffers(Vulkan::Device &device, const Pair &pair, unsigned k)
{
	const std::string tag = std::string(pair.name) + "-alternate-" + std::to_string(k) + "x";
	Processor p;
	if (!make(device, k, p))
	{
		fail(tag + ": lavapipe does not support the renderer");
		return;
	}
	auto &cp = *p.cp;
	draw_ramp(cp, FB_A, pair.width, BLUE_A, true);
	draw_ramp(cp, FB_B, pair.width, BLUE_B, true);
	device.next_frame_context();
	if (!check_ramp(cp, pair, FB_B, BLUE_B, k, tag))
		return;
	for (unsigned i = 0; i < 4; i++)
	{
		const uint32_t bit = i & 1;
		const uint32_t fb = bit ? FB_B : FB_A;
		const unsigned blue = bit ? BLUE_B : BLUE_A;
		const Image image = scan(cp, registers(pair, fb, pair.field[bit], bit, true), false);
		device.next_frame_context();
		const std::string what = tag + " scanout " + std::to_string(i) + " (field " + std::to_string(bit) + ")";
		if (!image_ok(image, what))
			return;
		const auto rows = column_rows(image, pair, k, blue, what);
		// Rule 2: the field's own registers and its own field select.
		check_scan(rows, pair.field[bit], k, int(bit == 0), what);
		const Scan s = field_scan(pair.field[bit], k, int(bit == 0), false);
		unsigned foreign = 0;
		for (int u = s.top; u < std::min(int(rows.size()), s.top + s.rows); u++)
			if (rows[u] < 0)
				foreign++;
		if (foreign)
			fail(what + ": " + std::to_string(foreign) + " drawn rows do not show this field's buffer");
	}
	const auto stats = cp.get_statistics();
	if (stats.serrated_own_register_scanouts != 2)
		fail(tag + ": " + std::to_string(stats.serrated_own_register_scanouts) +
		     " own-register scanouts, expected 2");
	mem_note(tag + " done");
	printf("%-28s %ux: alternate buffers checked\n", pair.name, k);
	fflush(stdout);
}

// Every output row of one scanout drawn with `field`'s registers from the buffer
// whose ramp is `blue`, at the three checked columns: a row the scan draws shows
// the framebuffer row the scan arithmetic gives (the weave's at 1x); any other
// row keeps the previous image's colour for one scanout. Returns the rows shown.
std::vector<int> check_every_row(const Image &image, const Image &prev, const Pair &pair, const Field &field,
                                 unsigned k, int select, unsigned blue, const std::string &what)
{
	const bool weave = k == 1;
	const Scan s = field_scan(field, k, select, weave);
	const auto rows = column_rows(image, pair, k, blue, what);
	if (prev.width != image.width || prev.height != image.height)
	{
		fail(what + ": previous image is " + std::to_string(prev.width) + "x" + std::to_string(prev.height));
		return rows;
	}
	const Columns cols = columns(pair, k);
	unsigned wrong = 0, kept_wrong = 0;
	int first_wrong = -1, first_kept_wrong = -1;
	for (int u = 0; u < int(image.height); u++)
	{
		const int expect = model_row(s, k, select, weave, u);
		if (expect != BLANK)
		{
			if (rows[u] != expect && !wrong++)
				first_wrong = u;
			continue;
		}
		for (unsigned x : cols.x)
		{
			// vi_blend_fields: the previous pixel's colour times its alpha, alpha
			// 0, so a kept pixel lasts one scanout. The ramp's pixels are opaque.
			const RGBA &was = prev.pixels[u * image.width + x];
			RGBA kept = {};
			if (was.a == 0xff)
				kept = { was.r, was.g, was.b, 0 };
			else if (was.a != 0)
				fail(what + ": previous image has alpha " + std::to_string(was.a) + " at row " + std::to_string(u));
			if (memcmp(&image.pixels[u * image.width + x], &kept, sizeof(RGBA)) != 0)
			{
				if (!kept_wrong++)
					first_kept_wrong = u;
				break;
			}
		}
	}
	if (wrong)
		fail(what + ": " + std::to_string(wrong) + " drawn rows differ from the scan arithmetic, first at output row " +
		     std::to_string(first_wrong) + " (shown " + std::to_string(rows[first_wrong]) + ", expected " +
		     std::to_string(model_row(s, k, select, weave, first_wrong)) + ")");
	if (kept_wrong)
		fail(what + ": " + std::to_string(kept_wrong) + " undrawn rows do not keep the previous image, first at row " +
		     std::to_string(first_kept_wrong));
	return rows;
}

// A buffer swap between the fields (ADR-0036 decision 6): field 0 of buffer A,
// then field 1 and field 0 of buffer B, then field 1 of B again. Field 1 of B
// follows a field-0 scanout of another buffer, so above 1x it is drawn from its
// own registers and counted, once; field 0 of B is remembered again, so the
// last field 1 is drawn with its registers and not counted. Above 1x the
// field-1 and field-0 scanouts of B read the same framebuffer rows on the rows
// both draw when `same_picture` (YScale 0x800 one line apart, Monopoly's
// half-line pair), and different ones otherwise (offsets N/4, 3N/8 and N/2
// upscaled rows; rows are compared one by one, never as a shift).
void run_swap(Vulkan::Device &device, const Pair &pair, unsigned k, bool same_picture)
{
	const std::string tag = std::string(pair.name) + "-swap-" + std::to_string(k) + "x";
	Processor p;
	if (!make(device, k, p))
	{
		fail(tag + ": lavapipe does not support the renderer");
		return;
	}
	auto &cp = *p.cp;
	draw_ramp(cp, FB_A, pair.width, BLUE_A, true);
	draw_ramp(cp, FB_B, pair.width, BLUE_B, true);
	device.next_frame_context();
	// Buffer A's ramp is read back in run_pair.
	if (!check_ramp(cp, pair, FB_B, BLUE_B, k, tag))
		return;

	// A field-0 scanout of A first, so the checked scanouts follow a serrated image of their own size.
	Image prev = scan(cp, registers(pair, FB_A, pair.field[0], 0, true), false);
	device.next_frame_context();
	if (!image_ok(prev, tag + " first scanout"))
		return;

	struct Step
	{
		uint32_t fb, bit;
		unsigned blue;
		const char *name;
	};
	const Step steps[] = {
		{ FB_A, 0, BLUE_A, "A field 0" },
		{ FB_B, 1, BLUE_B, "B field 1" },
		{ FB_B, 0, BLUE_B, "B field 0" },
		{ FB_B, 1, BLUE_B, "B field 1 again" },
	};
	const bool progressive = k > 1;
	const uint64_t start_count = cp.get_statistics().serrated_own_register_scanouts;
	std::vector<int> rows[4];
	Scan scans[4];
	int selects[4];
	for (unsigned i = 0; i < 4; i++)
	{
		const Step &st = steps[i];
		const Image image = scan(cp, registers(pair, st.fb, pair.field[st.bit], st.bit, true), false);
		device.next_frame_context();
		const std::string what = tag + " " + st.name;
		if (!image_ok(image, what))
			return;
		// Above 1x the last field 1 is drawn with B's field-0 registers; every
		// other scanout with its own. At 1x each field is woven from its own.
		const bool remembered = progressive && i == 3;
		const Field &field = pair.field[remembered ? 0 : st.bit];
		selects[i] = remembered ? 1 : int(st.bit == 0);
		scans[i] = field_scan(field, k, selects[i], !progressive);
		rows[i] = check_every_row(image, prev, pair, field, k, selects[i], st.blue, what);

		// The own-register count: B's first field 1 only, and only above 1x.
		const uint64_t count = cp.get_statistics().serrated_own_register_scanouts - start_count;
		const uint64_t expect = progressive && i >= 1 ? 1 : 0;
		if (count != expect)
			fail(what + ": own-register count " + std::to_string(count) + ", expected " + std::to_string(expect));
		prev = image;
	}

	// B's own-register field 1 (scanout 1) against B's field 0 (scanout 2), on
	// the output rows both draw. At 1x the weave's fields draw no common row.
	unsigned shared = 0, differ = 0, model_differ = 0;
	if (progressive)
	{
		for (int u = 0; u < int(rows[1].size()) && u < int(rows[2].size()); u++)
		{
			const int m1 = model_row(scans[1], k, selects[1], false, u);
			const int m2 = model_row(scans[2], k, selects[2], false, u);
			if (m1 == BLANK || m2 == BLANK)
				continue;
			shared++;
			if (m1 != m2)
				model_differ++;
			if (rows[1][u] != rows[2][u])
				differ++;
		}
		// The scan arithmetic itself against decision 6's table.
		if (!shared || (model_differ == 0) != same_picture)
			fail(tag + ": the scan arithmetic gives " + std::to_string(model_differ) + " of " +
			     std::to_string(shared) + " shared rows differing, against the mode's offset");
		if (same_picture && differ)
			fail(tag + ": B's own-register field 1 and its field 0 read different rows on " + std::to_string(differ) +
			     " of " + std::to_string(shared) + " shared rows; this mode's offset is 0");
		if (!same_picture && !differ)
			fail(tag + ": B's own-register field 1 and its field 0 read the same rows on all " +
			     std::to_string(shared) + " shared rows; this mode's offset is not 0");
	}
	mem_note(tag + " done");
	printf("%-28s %ux: swap checked, field 1 and field 0 of B differ on %u of %u shared rows\n", pair.name, k,
	       differ, shared);
	fflush(stdout);
}

// Save after scanout `save_after` of a six-scanout run, load into a fresh
// renderer that has scanned something else, and continue: the images must be
// those of the run that saved. Returns the number of differing scanouts when
// loading without the VI registers (reported, not checked).
unsigned run_save_load(Vulkan::Device &device, const Pair &pair, unsigned k, unsigned save_after)
{
	const std::string tag = std::string(pair.name) + "-saveload-" + std::to_string(k) + "x-after-" +
	                        std::to_string(save_after);
	constexpr unsigned SCANS = 6;
	std::vector<Registers> regs(SCANS);
	for (unsigned i = 0; i < SCANS; i++)
	{
		const uint32_t bit = field_bit(pair, i);
		regs[i] = registers(pair, FB_A, pair.field[bit], bit, true);
	}

	std::vector<uint64_t> hashes(SCANS);
	VIFrameState saved;
	{
		Processor p;
		if (!make(device, k, p))
		{
			fail(tag + ": lavapipe does not support the renderer");
			return 0;
		}
		draw_ramp(*p.cp, FB_A, pair.width, BLUE_A, true);
		for (unsigned i = 0; i < SCANS; i++)
		{
			const Image image = scan(*p.cp, regs[i], false);
			device.next_frame_context();
			if (!image_ok(image, tag))
				return 0;
			hashes[i] = image.hash();
			if (i == save_after)
				saved = p.cp->get_vi_frame_state();
		}
	}

	unsigned differing_without = 0;
	for (bool with_registers : { true, false })
	{
		Processor q;
		if (!make(device, k, q))
			return 0;
		draw_ramp(*q.cp, FB_A, pair.width, BLUE_A, true);
		draw_ramp(*q.cp, FB_B, pair.width, BLUE_B, true);
		// History the load must replace: a field-0 scanout of another buffer.
		Image other = scan(*q.cp, registers(pair, FB_B, pair.field[0], 0, true), false);
		device.next_frame_context();
		if (!image_ok(other, tag))
			return 0;

		// The core holds the registers of its last scanout when it saves.
		q.cp->set_vi_frame_state(saved, with_registers ? regs[save_after].r : nullptr);
		for (unsigned i = save_after + 1; i < SCANS; i++)
		{
			const Image image = scan(*q.cp, regs[i], false);
			device.next_frame_context();
			if (!image_ok(image, tag))
				return 0;
			if (image.hash() == hashes[i])
				continue;
			if (with_registers)
				fail(tag + ": scanout " + std::to_string(i) + " after the load differs from the saving run");
			else
				differing_without++;
		}
	}
	mem_note(tag + " done");
	return differing_without;
}
} // namespace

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

	const char *full = getenv("VI_WEAVE_8X");
	std::vector<unsigned> scales = { 1, 2, 4 };
	if (full && strcmp(full, "1") == 0)
		scales.push_back(8);
	if (const char *only = getenv("VI_WEAVE_SCALES"))
	{
		scales.clear();
		for (const char *c = only; *c; c++)
			if (*c == '1' || *c == '2' || *c == '4' || *c == '8')
				scales.push_back(unsigned(*c - '0'));
	}
	const char *only_pairs = getenv("VI_WEAVE_PAIRS");
	const auto selected = [&](const Pair &pair) {
		if (!only_pairs)
			return true;
		const std::string list = std::string(",") + only_pairs + ",";
		return list.find(std::string(",") + pair.name + ",") != std::string::npos;
	};
	if (scales.empty() || (std::none_of(std::begin(pairs), std::end(pairs), selected) && !selected(shaken)))
	{
		fail("VI_WEAVE_SCALES or VI_WEAVE_PAIRS selects nothing");
		return 1;
	}
	std::vector<unsigned> upscaled;
	for (unsigned k : scales)
		if (k > 1)
			upscaled.push_back(k);

	if (selected(shaken))
		for (unsigned k : scales)
			run_shaken(device, k);

	for (const Pair &pair : pairs)
	{
		if (!selected(pair))
			continue;
		for (unsigned k : scales)
		{
			run_pair(device, pair, k);
			run_unread_lines(device, pair, k);
		}
	}

	for (unsigned k : upscaled)
	{
		if (selected(pairs[0]))
			run_alternate_buffers(device, pairs[0], k); // own registers equal field 0's mapping
		if (selected(pairs[2]))
			run_alternate_buffers(device, pairs[2], k); // they do not (YScale 0x600)
	}

	// One pair of each row of ADR-0036 decision 6's table, at every factor.
	struct SwapCase
	{
		unsigned pair;
		bool same_picture;
	};
	const SwapCase swaps[] = {
		{ 0, true },  // YScale 0x800 one line apart: offset 0
		{ 5, true },  // Monopoly, one origin half a line apart: offset 0
		{ 2, false }, // YScale 0x600: N/4
		{ 3, false }, // YScale 0x500: 3N/8
		{ 6, false }, // identical registers, field alternating: N/2
		{ 8, false }, // Turok 2's odd step
	};
	for (unsigned k : scales)
		for (const SwapCase &sc : swaps)
			if (selected(pairs[sc.pair]))
				run_swap(device, pairs[sc.pair], k, sc.same_picture);

	for (const Pair &pair : pairs)
	{
		if (!selected(pair))
			continue;
		for (unsigned k : upscaled)
			for (unsigned save_after : { 2u, 3u })
			{
				const unsigned without = run_save_load(device, pair, k, save_after);
				printf("%-28s %ux save after scanout %u: loaded without registers, %u of %u later scanouts differ\n",
				       pair.name, k, save_after, without, 5 - save_after);
				fflush(stdout);
			}
	}

	printf("VI serrated scanout probe: %u failures\n", failures);
	return failures ? 1 : 0;
}
