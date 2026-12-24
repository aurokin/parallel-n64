// SPDX-License-Identifier: MIT
//
// VI scanout reuse on lavapipe: a scanout that returns the previous image
// must return exactly what drawing it would.
//
// Two renderers run the same sequence of RDP draws, CPU writes and scanouts:
// one with scanout reuse (the default), one with it off, each on its own
// Vulkan device (one CommandProcessor per device, rdp_device.hpp). After every
// step the two images must be byte-identical, and the reusing renderer's
// counters must show the expected outcome: reused, drawn, or drawn because the
// GPU or the CPU wrote the scanned range or because no copy of the range had
// been kept (the first repeat after a spell without one). The renderer without
// reuse must never reuse.
//
// Cases, at 1x and 4x (VI_REUSE_2X=1 adds 2x), with the core's scanout options
// (every VI filter on, previous-frame blending on):
//   unchanged frame; CPU write inside and outside the scanned range; GPU
//   write inside it, into the next buffer's first rows (inside the range's
//   filter border) and elsewhere; register change; a buffer swap with a
//   repeat (a 30 Hz title); serrated modes (field alternation of one buffer,
//   two fields half a line apart, and the 1x weave); gamma-dither noise, on
//   and masked off by the option; a hidden RDRAM load; a VI state restore;
//   a scanout while the GPU write to the range may still be in flight; a
//   title that never repeats a frame (60 Hz double buffering) stops copying;
//   a scanned range the caller holds unwritten (the RDRAM guard): reused with
//   the GPU write still in flight, and compared with the bytes as they were
//   when the caller let go; a CPU write into the scanned range right after a
//   drain.
// The in-flight step runs in rounds (VI_REUSE_ROUNDS, default 8), each drawing
// another colour: each renderer's scanout taken before the wait must equal
// its scanout after it, and after the wait the two renderers' host RDRAM must
// be identical. That last check sees native RDRAM, which an upscaled scanout
// does not read, so it covers 2x and 4x.
// Exit 0 on success, 1 on any failure, 77 without lavapipe.
#include "rdp_device.hpp"
#include "context.hpp"
#include "device.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

using namespace RDP;

namespace
{
constexpr size_t RDRAM_SIZE = 4 * 1024 * 1024;
constexpr unsigned WIDTH = 320;
constexpr unsigned ROWS = 240;
constexpr uint32_t FB_BYTES = WIDTH * ROWS * 2;
// Two framebuffers back to back, as titles lay them out, and one far away.
constexpr uint32_t FB_A = 0x100000;
constexpr uint32_t FB_B = FB_A + FB_BYTES;
constexpr uint32_t FB_FAR = 0x300000;
// A 640-wide buffer for the serrated modes.
constexpr uint32_t FB_WIDE = 0x200000;
constexpr unsigned WIDE = 640;
constexpr unsigned WIDE_ROWS = 480;

unsigned failures = 0;
// Rounds of the in-flight GPU write step (VI_REUSE_ROUNDS).
unsigned rounds = 8;

void fail(const std::string &what)
{
	fprintf(stderr, "FAIL: %s\n", what.c_str());
	failures++;
}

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

struct Processor
{
	uint8_t *rdram = nullptr;
	std::unique_ptr<CommandProcessor> cp;
	~Processor()
	{
		cp.reset();
		free(rdram);
	}
};

bool make(Vulkan::Device &device, unsigned k, bool reuse, Processor &p)
{
	CommandProcessorFlags flags = 0;
	if (k == 2)
		flags = COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT;
	else if (k == 4)
		flags = COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT;
	p.rdram = static_cast<uint8_t *>(aligned_alloc(64 * 1024, RDRAM_SIZE));
	memset(p.rdram, 0, RDRAM_SIZE);
	p.cp.reset(new CommandProcessor(device, p.rdram, 0, RDRAM_SIZE, RDRAM_SIZE / 2, flags));
	if (!p.cp->device_is_supported())
		return false;
	p.cp->set_vi_scanout_reuse(reuse);
	return true;
}

void enqueue(CommandProcessor &cp, const std::vector<uint32_t> &w)
{
	cp.enqueue_command(unsigned(w.size()), w.data());
}

// Binds a 16-bit colour image at fb and draws, in 1-cycle mode with dither
// off, a shaded rectangle over columns [0, width) and rows [y0, y1): red
// grows by dr (1/65536 per line), green and blue fixed.
void draw(CommandProcessor &cp, uint32_t fb, unsigned width, unsigned y0, unsigned y1, uint32_t r, uint32_t dr,
          uint32_t g, uint32_t b)
{
	enqueue(cp, { (0x3fu << 24) | (0u << 21) | (2u << 19) | (width - 1), fb }); // SetColorImage, RGBA16
	enqueue(cp, { 0x2du << 24, ((width << 2) << 12) | (y1 << 2) });            // SetScissor
	enqueue(cp, { (0x2fu << 24) | (3u << 6) | (3u << 4), 0 });                 // SetOtherModes: 1-cycle, no dither
	// SetCombine: colour = SHADE, alpha = 1, both cycles.
	enqueue(cp, { (0x3cu << 24) | (15u << 20) | (31u << 15) | (7u << 12) | (7u << 9) | (15u << 5) | 31u,
	              (15u << 28) | (15u << 24) | (7u << 21) | (7u << 18) | (4u << 15) | (7u << 12) | (6u << 9) |
	              (4u << 6) | (7u << 3) | 6u });
	const uint32_t x_right = width << 16;
	const uint32_t rgba[4] = { r, g << 16, b << 16, 255u << 16 };
	const uint32_t de[4] = { dr, 0, 0, 0 };
	const auto ints = [](const uint32_t *v, unsigned i) { return (v[i] & 0xffff0000u) | (v[i + 1] >> 16); };
	const auto fracs = [](const uint32_t *v, unsigned i) { return (v[i] << 16) | (v[i + 1] & 0xffffu); };
	enqueue(cp, {
		(0x0cu << 24) | (1u << 23) | (y1 << 2), ((y1 << 2) << 16) | (y0 << 2),
		x_right, 0, 0, 0, x_right, 0,
		ints(rgba, 0), ints(rgba, 2), 0, 0, fracs(rgba, 0), fracs(rgba, 2), 0, 0,
		ints(de, 0), ints(de, 2), ints(de, 0), ints(de, 2),
		fracs(de, 0), fracs(de, 2), fracs(de, 0), fracs(de, 2),
	});
	enqueue(cp, { 0x29u << 24, 0 }); // SyncFull
}

struct Registers
{
	uint32_t r[unsigned(VIRegister::Count)] = {};
	void set(VIRegister reg, uint32_t value) { r[unsigned(reg)] = value; }
};

// NTSC 320x240, 16-bit, AA and resample, divot on, gamma and gamma dither off.
Registers lan1(uint32_t origin)
{
	Registers regs;
	regs.set(VIRegister::Control, 0x00003112);
	regs.set(VIRegister::Origin, origin);
	regs.set(VIRegister::Width, WIDTH);
	regs.set(VIRegister::Intr, 2);
	regs.set(VIRegister::VCurrentLine, 0);
	regs.set(VIRegister::Timing, 0x03e52239);
	regs.set(VIRegister::VSync, 0x20d);
	regs.set(VIRegister::HSync, 0xc15);
	regs.set(VIRegister::Leap, 0x0c150c15);
	regs.set(VIRegister::HStart, 0x006c02ec);
	regs.set(VIRegister::VStart, 0x002501ff);
	regs.set(VIRegister::VBurst, 0x000e0204);
	regs.set(VIRegister::XScale, 0x200);
	regs.set(VIRegister::YScale, 0x400);
	return regs;
}

// An interlaced 640-wide mode: serrate on, the two fields' VStart, YScale and
// origin line as given, field bit `field`.
Registers interlaced(uint32_t v_start, uint32_t y_scale, unsigned origin_line, uint32_t field)
{
	Registers regs = lan1(FB_WIDE + origin_line * WIDE * 2);
	regs.set(VIRegister::Control, 0x00013052);
	regs.set(VIRegister::Width, WIDE);
	regs.set(VIRegister::XScale, 0x400);
	regs.set(VIRegister::VSync, 0x20c);
	regs.set(VIRegister::VStart, v_start);
	regs.set(VIRegister::YScale, y_scale);
	regs.set(VIRegister::VCurrentLine, field);
	return regs;
}

// The core's options (rdp_frame_mapping.hpp) with its defaults: every VI
// filter on, previous-frame blending (interlacing) on.
ScanoutOptions core_options(bool gamma_dither = true)
{
	ScanoutOptions opts;
	opts.persist_frame_on_invalid_input = true;
	opts.blend_previous_frame = true;
	opts.vi.gamma_dither = gamma_dither;
	return opts;
}

struct Image
{
	std::vector<RGBA> pixels;
	unsigned width = 0, height = 0;
};

bool same_image(const Image &a, const Image &b)
{
	return a.width == b.width && a.height == b.height &&
	       memcmp(a.pixels.data(), b.pixels.data(), a.pixels.size() * sizeof(RGBA)) == 0;
}

std::string difference(const Image &a, const Image &b)
{
	if (a.width != b.width || a.height != b.height)
		return "size " + std::to_string(a.width) + "x" + std::to_string(a.height) + " against " +
		       std::to_string(b.width) + "x" + std::to_string(b.height);
	size_t count = 0;
	long first = -1;
	for (size_t i = 0; i < a.pixels.size(); i++)
		if (memcmp(&a.pixels[i], &b.pixels[i], sizeof(RGBA)) != 0)
		{
			if (first < 0)
				first = long(i);
			count++;
		}
	return std::to_string(count) + " pixels differ, first at row " + std::to_string(first / long(a.width));
}

enum class Expect
{
	Reused,     // the previous image came back
	Drawn,      // drawn, the inputs differ or reuse does not apply
	GpuWritten, // drawn: same inputs, the GPU wrote the range
	CpuWritten, // drawn: same inputs, RDRAM bytes in the range changed
	Cold,       // drawn: same inputs, no GPU write, but no copy was kept
	Any         // not checked (timing-dependent)
};

const char *name(Expect e)
{
	switch (e)
	{
	case Expect::Reused: return "reused";
	case Expect::Drawn: return "drawn";
	case Expect::GpuWritten: return "drawn after a GPU write";
	case Expect::CpuWritten: return "drawn after a CPU write";
	case Expect::Cold: return "drawn with no copy kept";
	default: return "any";
	}
}

using Devices = Vulkan::Device *const[2];
using Images = std::array<Image, 2>;

// One renderer with reuse, one without, each on its own device, driven in
// lockstep.
class Rig
{
public:
	Rig(Devices &devices_, unsigned k_, const char *case_name)
		: devices{ devices_[0], devices_[1] }, k(k_), tag(std::string(case_name) + "-" + std::to_string(k_) + "x")
	{
		ok = make(*devices[0], k, true, with) && make(*devices[1], k, false, without);
		if (!ok)
			fail(tag + ": lavapipe does not support the renderer");
	}

	bool ok = false;

	// Runs f on both renderers, then waits for their RDP work.
	void both(const std::function<void(CommandProcessor &, uint8_t *)> &f, bool wait = true)
	{
		for (Processor *p : { &with, &without })
		{
			f(*p->cp, p->rdram);
			if (wait)
				p->cp->wait_for_timeline(p->cp->signal_timeline());
		}
	}

	// Scans both out as the core does (a timeline signal, then the scanout),
	// checks the images agree and the reusing renderer did what was expected.
	// Returns the images, the reusing renderer's first.
	Images scan(const Registers &regs, const ScanoutOptions &opts, Expect expect, const std::string &what,
	            bool held = false)
	{
		Images images;
		CommandProcessor::Statistics before[2], after[2];
		Processor *ps[2] = { &with, &without };
		for (unsigned i = 0; i < 2; i++)
		{
			auto &cp = *ps[i]->cp;
			before[i] = cp.get_statistics();
			for (unsigned r = 0; r < unsigned(VIRegister::Count); r++)
				cp.set_vi_register(VIRegister(r), regs.r[r]);
			cp.signal_timeline();
			if (held)
			{
				unsigned offset = 0, length = 0;
				cp.scanout_memory_range(offset, length);
				// Whole doublewords, as the core marks them.
				cp.hold_scanout_memory(offset & ~7u, (length + (offset & 7u) + 7u) & ~7u);
			}
			cp.scanout_sync(images[i].pixels, images[i].width, images[i].height, opts);
			after[i] = cp.get_statistics();
		}
		for (Vulkan::Device *device : devices)
			device->next_frame_context();

		const std::string where = tag + ": " + what;
		if (images[0].pixels.empty())
			fail(where + ": scanout failed");
		if (!same_image(images[0], images[1]))
			fail(where + ": reuse on and off differ: " + difference(images[0], images[1]));
		if (after[1].reused_scanouts != before[1].reused_scanouts ||
		    after[1].reuse_gpu_written != before[1].reuse_gpu_written ||
		    after[1].reuse_cpu_written != before[1].reuse_cpu_written ||
		    after[1].reuse_cold != before[1].reuse_cold)
			fail(where + ": the renderer without reuse counted reuse");

		const uint64_t reused = after[0].reused_scanouts - before[0].reused_scanouts;
		const uint64_t gpu = after[0].reuse_gpu_written - before[0].reuse_gpu_written;
		const uint64_t cpu = after[0].reuse_cpu_written - before[0].reuse_cpu_written;
		const uint64_t cold = after[0].reuse_cold - before[0].reuse_cold;
		Expect got = Expect::Drawn;
		if (reused + gpu + cpu + cold > 1)
			fail(where + ": more than one reuse outcome counted");
		else if (reused)
			got = Expect::Reused;
		else if (gpu)
			got = Expect::GpuWritten;
		else if (cpu)
			got = Expect::CpuWritten;
		else if (cold)
			got = Expect::Cold;
		if (expect != Expect::Any && got != expect)
			fail(where + ": " + name(got) + ", expected " + name(expect));
		total_reused += reused;
		return images;
	}

	// After both renderers' work has landed, their host RDRAM must agree.
	void check_rdram(const std::string &what)
	{
		const auto *a = reinterpret_cast<const uint16_t *>(with.rdram);
		const auto *b = reinterpret_cast<const uint16_t *>(without.rdram);
		size_t count = 0, first = 0;
		for (size_t i = 0; i < RDRAM_SIZE / 2; i++)
			if (a[i] != b[i] && count++ == 0)
				first = i * 2;
		if (count)
		{
			char addr[16];
			snprintf(addr, sizeof(addr), "0x%06zx", first);
			fail(tag + ": " + what + ": host RDRAM differs: " + std::to_string(count) + " halfwords, first at " + addr);
		}
	}

	const std::string &label() const { return tag; }
	uint64_t total_reused = 0;

private:
	Vulkan::Device *devices[2];
	unsigned k;
	std::string tag;
	Processor with, without;
};

// Both renderers' framebuffers: A and B back to back, a far one, the wide one.
void draw_scene(Rig &rig)
{
	rig.both([](CommandProcessor &cp, uint8_t *) {
		draw(cp, FB_A, WIDTH, 0, ROWS, 0x100000, 0x8000, 0x40, 0x20);
		draw(cp, FB_B, WIDTH, 0, ROWS, 0x400000, 0x6000, 0x10, 0x60);
		draw(cp, FB_FAR, WIDTH, 0, ROWS, 0, 0x4000, 0x80, 0x80);
		draw(cp, FB_WIDE, WIDE, 0, WIDE_ROWS, 0x80000, 0x3000, 0x30, 0x50);
	});
}

// Writes one RDRAM word at `addr` (an N64 address) on both renderers' hosts.
void cpu_write(Rig &rig, uint32_t addr, uint32_t value)
{
	rig.both([&](CommandProcessor &, uint8_t *rdram) { memcpy(rdram + (addr & ~3u), &value, 4); }, false);
}

void run_progressive(Devices &devices, unsigned k)
{
	Rig rig(devices, k, "progressive");
	if (!rig.ok)
		return;
	draw_scene(rig);
	const auto opts = core_options();
	const Registers a = lan1(FB_A);

	rig.scan(a, opts, Expect::Drawn, "first scanout");
	// The first repeat finds no copy kept (the title had not repeated yet);
	// from then on, drawn scanouts keep one.
	rig.scan(a, opts, Expect::Cold, "unchanged, first repeat");
	rig.scan(a, opts, Expect::Reused, "unchanged");
	rig.scan(a, opts, Expect::Reused, "unchanged again");

	// CPU writes: a word in the middle of the shown buffer, then one far away.
	cpu_write(rig, FB_A + (120 * WIDTH + 160) * 2, 0xf801f801u);
	rig.scan(a, opts, Expect::CpuWritten, "CPU write inside the range");
	rig.scan(a, opts, Expect::Reused, "after the CPU write");
	cpu_write(rig, 0x3f0000, 0x12345678u);
	rig.scan(a, opts, Expect::Reused, "CPU write outside the range");
	// The same bytes written again: nothing the scanout reads changed.
	cpu_write(rig, FB_A + (120 * WIDTH + 160) * 2, 0xf801f801u);
	rig.scan(a, opts, Expect::Reused, "CPU write of the same bytes");

	// GPU writes: into the shown buffer, into the next buffer's first two
	// rows (inside the border the fetch reads past the last line), and far
	// away.
	rig.both([](CommandProcessor &cp, uint8_t *) { draw(cp, FB_A, WIDTH, 100, 140, 0, 0, 0xf0, 0xf0); });
	rig.scan(a, opts, Expect::GpuWritten, "GPU write inside the range");
	rig.scan(a, opts, Expect::Reused, "after the GPU write");
	rig.both([](CommandProcessor &cp, uint8_t *) { draw(cp, FB_B, WIDTH, 0, 2, 0xff0000, 0, 0, 0); });
	rig.scan(a, opts, Expect::GpuWritten, "GPU write into the next buffer's first rows");
	rig.both([](CommandProcessor &cp, uint8_t *) { draw(cp, FB_FAR, WIDTH, 0, ROWS, 0, 0, 0xff, 0); });
	rig.scan(a, opts, Expect::Reused, "GPU write elsewhere");

	// A register change draws; the next repeat reuses.
	Registers a2 = a;
	a2.set(VIRegister::XScale, 0x1e0);
	rig.scan(a2, opts, Expect::Drawn, "XScale change");
	// Undrawn pixels still hold the previous mode's: the next one draws.
	rig.scan(a2, opts, Expect::Drawn, "first repeat after the change (previous image of another mode)");
	rig.scan(a2, opts, Expect::Reused, "second repeat after the change");

	// A 30 Hz title: B, B, A, A, B, B.
	const Registers b = lan1(FB_B);
	rig.scan(a, opts, Expect::Drawn, "back to the first mode");
	rig.scan(a, opts, Expect::Drawn, "settle");
	for (unsigned round = 0; round < 3; round++)
	{
		const Registers &shown = (round & 1) ? a : b;
		rig.scan(shown, opts, Expect::Drawn, "swap " + std::to_string(round));
		rig.scan(shown, opts, Expect::Reused, "repeat " + std::to_string(round));
	}

	// The VI field bit of a non-serrated mode is not an input.
	Registers odd = a;
	odd.set(VIRegister::VCurrentLine, 1);
	rig.scan(a, opts, Expect::Drawn, "swap back to A");
	rig.scan(odd, opts, Expect::Reused, "field bit 1 without serrate");

	// A hidden RDRAM load counts as a write of all RDRAM. It lands with the
	// next timeline signal; waiting for one keeps the next copy settled.
	rig.both([](CommandProcessor &cp, uint8_t *) { cp.load_hidden_rdram(nullptr, 0); });
	rig.scan(a, opts, Expect::GpuWritten, "hidden RDRAM load");
	rig.scan(a, opts, Expect::Reused, "after the hidden RDRAM load");

	// A VI state restore (a savestate load) drops the previous image.
	rig.both([](CommandProcessor &cp, uint8_t *) { cp.set_vi_frame_state(cp.get_vi_frame_state()); }, false);
	rig.scan(a, opts, Expect::Drawn, "after a VI state restore");
	rig.scan(a, opts, Expect::Reused, "repeat after the restore");

	// A GPU write that may still be running when the scanout takes its copy:
	// whatever is decided, the images must agree, and each renderer's image
	// must be the one it shows once the write has landed. Each round draws
	// another colour, so a lost or misdirected draw shows.
	for (unsigned round = 0; round < rounds; round++)
	{
		const uint32_t g = (0x20 + 5 * round) & 0xff, b2 = (0x10 + 3 * round) & 0xff;
		const std::string r = round ? " (round " + std::to_string(round) + ")" : "";
		rig.both([&](CommandProcessor &cp, uint8_t *) { draw(cp, FB_A, WIDTH, 0, ROWS, 0x200000, 0x7000, g, b2); },
		         false);
		const Images unwaited = rig.scan(a, opts, Expect::GpuWritten, "GPU write, not waited for" + r);
		rig.scan(a, opts, Expect::Any, "repeat while it may be in flight" + r);
		rig.both([](CommandProcessor &, uint8_t *) {});
		const Images landed = rig.scan(a, opts, Expect::Any, "repeat once it has landed" + r);
		for (unsigned i = 0; i < 2; i++)
			if (!same_image(unwaited[i], landed[i]))
				fail(rig.label() + ": reuse " + (i ? "off" : "on") + ": GPU write, not waited for" + r +
				     ": differs from the image once it has landed: " + difference(unwaited[i], landed[i]));
		rig.check_rdram("GPU write, once it has landed" + r);
	}
	rig.scan(a, opts, Expect::Reused, "and again");

	// A 60 Hz title, A and B alternating: no scanout repeats the one before,
	// so after a while drawn scanouts stop copying their range, and the next
	// repeat finds no copy.
	for (unsigned i = 0; i < 24; i++)
		rig.scan((i & 1) ? a : b, opts, Expect::Drawn, "60 Hz swap " + std::to_string(i));
	rig.scan(a, opts, Expect::Cold, "first repeat after 60 Hz");
	rig.scan(a, opts, Expect::Reused, "second repeat after 60 Hz");

	printf("progressive %ux: checked, %llu reused\n", k, (unsigned long long)rig.total_reused);
	fflush(stdout);
}

// The caller holds the scanned range, as the core's RDRAM guard does: no CPU
// write reaches it between a held scanout and the release.
void run_held(Devices &devices, unsigned k)
{
	Rig rig(devices, k, "held");
	if (!rig.ok)
		return;
	draw_scene(rig);
	const auto opts = core_options();
	const Registers a = lan1(FB_A), b = lan1(FB_B);
	const auto release = [&](bool wait = true) {
		rig.both([](CommandProcessor &, uint8_t *) {}, wait);
		rig.both([](CommandProcessor &cp, uint8_t *) { cp.release_scanout_memory(); }, false);
	};
	const uint32_t word = FB_A + (120 * WIDTH + 160) * 2;

	// No copy exists yet, and none is needed.
	rig.scan(a, opts, Expect::Drawn, "first scanout", true);
	rig.scan(a, opts, Expect::Reused, "first repeat", true);
	for (unsigned round = 0; round < rounds; round++)
	{
		const std::string r = " (round " + std::to_string(round) + ")";
		const uint32_t g = (0x20 + 5 * round) & 0xff;
		const auto redraw = [&](uint32_t blue) {
			rig.both([&](CommandProcessor &cp, uint8_t *) { draw(cp, FB_A, WIDTH, 0, ROWS, 0x200000, 0x7000, g, blue); },
			         false);
		};
		// The write may still be in flight at the scanout and its repeats.
		redraw(0x10);
		rig.scan(a, opts, Expect::GpuWritten, "GPU write, not waited for" + r, true);
		rig.scan(a, opts, Expect::Reused, "repeat in flight" + r, true);
		rig.scan(a, opts, Expect::Reused, "second repeat in flight" + r, true);
		release();
		rig.scan(a, opts, Expect::Reused, "released, unchanged" + r);

		// The CPU writes only after the release.
		redraw(0x30);
		rig.scan(a, opts, Expect::GpuWritten, "second GPU write" + r, true);
		release();
		cpu_write(rig, word, 0xf801f801u + round);
		rig.scan(a, opts, Expect::CpuWritten, "CPU write after the release" + r, true);
		release();

		// The GPU writes the range again while it is held, before or after
		// the release looks.
		rig.scan(a, opts, Expect::Reused, "settle" + r, true);
		redraw(0x50);
		rig.scan(a, opts, Expect::GpuWritten, "GPU write while held" + r, true);
		redraw(0x70);
		release();
		rig.scan(a, opts, Expect::GpuWritten, "GPU write while held, then released" + r, true);

		// Released too early: whatever is decided, the images agree.
		redraw(0x90);
		rig.scan(a, opts, Expect::GpuWritten, "third GPU write" + r, true);
		release(false);
		rig.scan(a, opts, Expect::Any, "released before the write landed" + r);
		release();
	}

	// The promise covers one scanout, and only one that lies inside it.
	rig.scan(b, opts, Expect::Drawn, "swap, held", true);
	rig.scan(a, opts, Expect::Drawn, "swap, not held");
	cpu_write(rig, word, 0x12341234u);
	rig.scan(a, opts, Expect::CpuWritten, "CPU write, not held");
	rig.both([](CommandProcessor &cp, uint8_t *) { cp.hold_scanout_memory(FB_B, FB_BYTES); }, false);
	rig.scan(b, opts, Expect::Drawn, "range not covered by the promise");
	cpu_write(rig, FB_B + (4 * WIDTH + 160) * 2, 0x43214321u);
	rig.scan(b, opts, Expect::CpuWritten, "CPU write, range not covered");

	// A title that never repeats takes no copies at the release either.
	for (unsigned i = 0; i < 24; i++)
	{
		rig.scan((i & 1) ? b : a, opts, Expect::Drawn, "60 Hz swap " + std::to_string(i), true);
		release();
	}
	rig.scan(b, opts, Expect::Cold, "first repeat after 60 Hz, released", true);
	release();
	rig.scan(b, opts, Expect::Reused, "second repeat after 60 Hz, released", true);

	printf("held %ux: checked, %llu reused\n", k, (unsigned long long)rig.total_reused);
	fflush(stdout);
}

// The guard's drain (CommandProcessor::idle) must cover the scanout's read of
// RDRAM: a write into the scanned range right after it may not show. No RDP
// work lies between the scanout and the drain. A drain that misses the read
// fails only when the write wins the race, a few rounds in 40 on lavapipe.
void run_write_after_drain(Devices &devices, unsigned k)
{
	const std::string tag = "write-after-drain-" + std::to_string(k) + "x";
	Vulkan::Device &device = *devices[0];
	Processor p;
	if (!make(device, k, false, p))
	{
		fail(tag + ": lavapipe does not support the renderer");
		return;
	}
	auto &cp = *p.cp;
	const Registers regs = lan1(FB_A);
	const auto shown = [&](bool write) {
		draw(cp, FB_A, WIDTH, 0, ROWS, 0x100000, 0x8000, 0x40, 0x20);
		cp.wait_for_timeline(cp.signal_timeline());
		for (unsigned r = 0; r < unsigned(VIRegister::Count); r++)
			cp.set_vi_register(VIRegister(r), regs.r[r]);
		cp.signal_timeline();
		VIScanoutBuffer buffer;
		cp.scanout_async_buffer(buffer, core_options());
		if (write)
		{
			cp.idle();
			memset(p.rdram + FB_A, 0xff, FB_BYTES);
		}
		Image image;
		image.width = buffer.width;
		image.height = buffer.height;
		image.pixels.resize(buffer.width * buffer.height);
		buffer.fence->wait();
		memcpy(image.pixels.data(), device.map_host_buffer(*buffer.buffer, Vulkan::MEMORY_ACCESS_READ_BIT),
		       image.pixels.size() * sizeof(RGBA));
		device.unmap_host_buffer(*buffer.buffer, Vulkan::MEMORY_ACCESS_READ_BIT);
		device.next_frame_context();
		return image;
	};
	shown(false);
	const Image expected = shown(false);
	unsigned torn = 0;
	std::string first;
	for (unsigned round = 0; round < 5 * rounds; round++)
	{
		const Image image = shown(true);
		if (!same_image(expected, image) && torn++ == 0)
			first = difference(expected, image);
	}
	if (torn)
		fail(tag + ": " + std::to_string(torn) + " of " + std::to_string(5 * rounds) + " images show the write: " + first);
	printf("write after drain %ux: checked\n", k);
	fflush(stdout);
}

void run_noise(Devices &devices, unsigned k)
{
	Rig rig(devices, k, "noise");
	if (!rig.ok)
		return;
	draw_scene(rig);
	Registers noisy = lan1(FB_A);
	noisy.set(VIRegister::Control, 0x00003112 | VI_CONTROL_GAMMA_DITHER_ENABLE_BIT);

	// Gamma dither on: a new seed every frame, never reused.
	const auto opts = core_options(true);
	const Image first = rig.scan(noisy, opts, Expect::Drawn, "gamma dither, first")[0];
	const Image second = rig.scan(noisy, opts, Expect::Drawn, "gamma dither, second")[0];
	rig.scan(noisy, opts, Expect::Drawn, "gamma dither, third");
	if (same_image(first, second))
		fail("noise-" + std::to_string(k) + "x: consecutive gamma-dithered images are identical");

	// The option off masks the bit: reused.
	const auto quiet = core_options(false);
	rig.scan(noisy, quiet, Expect::Drawn, "gamma dither masked by the option");
	rig.scan(noisy, quiet, Expect::Drawn, "masked, settle");
	rig.scan(noisy, quiet, Expect::Cold, "masked, first repeat");
	rig.scan(noisy, quiet, Expect::Reused, "masked, repeat");
	printf("noise %ux: checked\n", k);
	fflush(stdout);
}

void run_serrated(Devices &devices, unsigned k)
{
	Rig rig(devices, k, "serrated");
	if (!rig.ok)
		return;
	draw_scene(rig);
	const auto opts = core_options();

	// One buffer, the same registers, the field bit alternating (as
	// n64-systemtest). At N > 1 field 1 is drawn with field 0's registers, so
	// it reuses; at 1x the weave alternates and never does.
	const Expect field1 = k > 1 ? Expect::Reused : Expect::Drawn;
	for (unsigned i = 0; i < 6; i++)
	{
		const uint32_t bit = i & 1;
		const Registers regs = interlaced(0x002501ff, 0x00000800, 0, bit);
		Expect expect = Expect::Drawn;
		if (i >= 3)
			expect = field1;
		rig.scan(regs, opts, i >= 3 ? expect : Expect::Any, "same registers, scanout " + std::to_string(i));
	}

	// Fields half a line apart in Y offset (as Monopoly).
	for (unsigned i = 0; i < 6; i++)
	{
		const uint32_t bit = i & 1;
		const Registers regs = bit ? interlaced(0x002501ff, 0x03000800, 1, 1) : interlaced(0x002301fd, 0x01000800, 1, 0);
		rig.scan(regs, opts, i >= 3 ? field1 : Expect::Any, "half-line pair, scanout " + std::to_string(i));
	}

	// A CPU write into the buffer between the fields.
	cpu_write(rig, FB_WIDE + (200 * WIDE + 320) * 2, 0x07c007c0u);
	rig.scan(interlaced(0x002301fd, 0x01000800, 1, 0), opts, k > 1 ? Expect::CpuWritten : Expect::Drawn,
	         "half-line pair, CPU write");
	printf("serrated %ux: checked, %llu reused\n", k, (unsigned long long)rig.total_reused);
	fflush(stdout);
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

	if (!Vulkan::Context::init_loader(nullptr))
	{
		printf("SKIP: no Vulkan loader.\n");
		return 77;
	}
	// A device per renderer: two CommandProcessors on one device race in
	// Granite's per-thread pools (rdp_device.hpp). Devices die before their
	// contexts.
	Vulkan::Context contexts[2];
	Vulkan::Device device_storage[2];
	for (unsigned i = 0; i < 2; i++)
	{
		contexts[i].set_system_handles({});
		if (!contexts[i].init_instance_and_device(nullptr, 0, nullptr, 0))
		{
			printf("SKIP: lavapipe device creation failed.\n");
			return 77;
		}
		device_storage[i].set_context(contexts[i]);
	}
	Devices devices = { &device_storage[0], &device_storage[1] };
	printf("device %s\n", contexts[0].get_gpu_props().deviceName);

	if (const char *env = getenv("VI_REUSE_ROUNDS"))
		rounds = std::max(1u, unsigned(strtoul(env, nullptr, 0)));

	std::vector<unsigned> factors = { 1, 4 };
	if (const char *env = getenv("VI_REUSE_2X"))
		if (strcmp(env, "1") == 0)
			factors.push_back(2);

	// Each case's two renderers are gone when it returns, but a device frees
	// their memory only once it is idle; wait, so cases do not pile up.
	for (unsigned k : factors)
		for (auto run : { run_progressive, run_held, run_write_after_drain, run_noise, run_serrated })
		{
			run(devices, k);
			for (Vulkan::Device *device : devices)
				device->wait_idle();
		}

	printf("VI scanout reuse: %u failures\n", failures);
	return failures ? 1 : 0;
}
