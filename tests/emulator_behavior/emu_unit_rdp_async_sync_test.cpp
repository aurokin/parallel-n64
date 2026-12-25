// Asynchronous SyncFull under the RDRAM guard, end to end on the emulation
// thread's side: the core's command ingest, the renderer integration's
// tracker and the guard, wired as mupen64plus-video-paraLLEl/rdp.cpp wires
// them, with a scripted GPU that runs accepted commands either at once
// ("early") or only when something waits for it ("late"). SyncFull raises the
// DP interrupt without waiting in both, and every emulated observation must
// match between them: when the interrupt is raised, what the CPU reads from
// the framebuffer, what survives a CPU write into it, which texture bytes the
// RDP loaded, and that a second frame's SyncFull waits for the first frame.
#include <cstdio>
#include <cstring>
#include <functional>
#include <vector>

#include "rdp_command_ingest.hpp"
#include "rdp_rdram_access.hpp"
#include "ri/rdram_guard.h"

using namespace RDP::detail;

static int failures;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

static uint32_t ram[0x800000 / 4];
static uint8_t dmem[0x1000];
static uint32_t cmd_data[CommandIngestCapacity * 2];

// ---- scripted GPU ----
struct Gpu
{
	bool early = true;
	std::vector<std::function<void()>> queue; // accepted, not yet run
	uint64_t signalled = 0, completed = 0;
	std::vector<uint64_t> queue_timeline;     // timeline each queued op belongs to
	unsigned waits = 0;

	void run_until(uint64_t timeline)
	{
		size_t n = 0;
		while (n < queue.size() && queue_timeline[n] <= timeline)
			queue[n++]();
		queue.erase(queue.begin(), queue.begin() + long(n));
		queue_timeline.erase(queue_timeline.begin(), queue_timeline.begin() + long(n));
		if (timeline > completed)
			completed = timeline;
	}
	void accept(std::function<void()> op)
	{
		queue.push_back(std::move(op));
		queue_timeline.push_back(signalled + 1);
		if (early)
			run_until(signalled + 1);
	}
} gpu;

static void gpu_drain() { gpu.signalled++; gpu.run_until(gpu.signalled); }
static int gpu_reached(uint64_t t) { return gpu.completed >= t; }
static void gpu_wait(uint64_t t) { gpu.waits++; gpu.run_until(t); }
static const rdram_guard_renderer renderer = { gpu_drain, gpu_reached, gpu_wait };

// What the RDP did, as the emulated machine could observe it.
static uint32_t texture_loaded;
static uint32_t fill_color, color_image, texture_image;

static RdramAccessTracker tracker;
static unsigned dp_interrupts;

static void enqueue(void *, unsigned, const uint32_t *words)
{
	if (rdram_guard_enabled())
		tracker.observe(words, rdram_guard_generation(), [](uint32_t a, uint32_t l, RdramAccess access) {
			if (access == RdramAccess::Write)
				rdram_guard_mark_output(a, l);
			else
				rdram_guard_mark(a, l);
		});
	const uint32_t w0 = words[0], w1 = words[1];
	switch ((w0 >> 24) & 63)
	{
	case 0x37: fill_color = w1; break;
	case 0x3f: color_image = w1 & 0xffffff; break;
	case 0x3d: texture_image = w1 & 0xffffff; break;
	case 0x36:
	{
		const uint32_t at = color_image, value = fill_color;
		gpu.accept([at, value] { ram[at / 4] = value; ram[at / 4 + 1] = value; });
		break;
	}
	case 0x33:
	{
		const uint32_t at = texture_image;
		gpu.accept([at] { texture_loaded = ram[at / 4]; });
		break;
	}
	default:
		break;
	}
}

static uint64_t signal(void *) { return ++gpu.signalled; }

// rdp.cpp's SyncFull under the guard: close the epoch, do not wait.
static void close_epoch(void *, uint64_t timeline) { rdram_guard_close_epoch(timeline); }
static void raise_dp(void *) { ++dp_interrupts; }

// Writes a command list at `base` and hands it to the ingest, as a DPC_END
// write does.
static void submit(uint32_t base, const std::vector<uint32_t> &words)
{
	std::memcpy(reinterpret_cast<uint8_t *>(ram) + base, words.data(), words.size() * 4);
	CommandIngestState state;
	state.cmd_data = cmd_data;
	CommandIngestHooks hooks;
	hooks.frontend_available = true;
	hooks.enqueue_command = enqueue;
	hooks.signal_timeline = signal;
	hooks.wait_for_timeline = close_epoch;
	hooks.raise_dp_interrupt = raise_dp;
	uint32_t start = base, end = base + uint32_t(words.size() * 4), current = base, status = 0;
	process_command_ingest(state, reinterpret_cast<const uint8_t *>(ram), dmem, start, end, current, status, hooks);
}

struct Observed
{
	unsigned dp_after_frame1, dp_after_frame2;
	uint32_t cpu_read_fb, fb_after_cpu_write, texture_seen, texture_seen2;
	bool operator==(const Observed &o) const { return std::memcmp(this, &o, sizeof(*this)) == 0; }
};

static void cpu_store(uint32_t address, uint32_t value)
{
	rdram_guard_before_cpu_store(address, 4, value);
	ram[address / 4] = value;
}

static uint32_t cpu_load(uint32_t address)
{
	rdram_guard_before_cpu_load(address, 4);
	return ram[address / 4];
}

// How often the CPU waited for the GPU between frame 2's and frame 3's
// SyncFull: host behaviour, kept out of the comparison.
static unsigned frame2_waits;

static Observed run(bool early)
{
	Observed o = {};
	std::memset(ram, 0, sizeof(ram));
	gpu = Gpu();
	gpu.early = early;
	tracker.forget();
	dp_interrupts = 0;
	texture_loaded = 0;
	rdram_guard_set_renderer(&renderer);
	rdram_guard_set_memory(ram);
	rdram_guard_set_enabled(1);

	const uint32_t FB = 0x200000, TEX = 0x300000;
	ram[TEX / 4] = 0x0a0a0a0a; // texture texel as the CPU left it

	// Frame 1: colour image, scissor, a fill, a texture load, SyncFull.
	submit(0x100000, {
		0x3f100000u | (320 - 1), FB,          // SetColorImage 16-bit, 320 wide
		0x2d000000u, (320u << 14) | (240u << 2), // SetScissor
		0x2f000000u, 0,                       // SetOtherModes: no Z
		0x37000000u, 0xf00df00du,             // SetFillColor
		0x36000000u | (319u << 14) | (239u << 2), 0, // FillRectangle
		0x3d100000u | (64 - 1), TEX,          // SetTextureImage 16-bit
		0x33000000u, 0x07000000u | (63u << 12), // LoadBlock 64 texels
		0x29000000u, 0,                       // SyncFull
	});
	o.dp_after_frame1 = dp_interrupts;

	// The CPU, after the DP interrupt, reads the framebuffer the RDP was
	// filling, then changes the texture and overwrites the framebuffer. Each
	// access alone has to wait in the late case.
	o.cpu_read_fb = cpu_load(FB);
	if (!early)
		CHECK(gpu.completed == 1);
	cpu_store(TEX, 0x0b0b0b0b);
	cpu_store(FB + 4, 0x12345678);
	o.texture_seen = texture_loaded;

	// Frame 2 reuses the texture; its SyncFull and a third must not get more
	// than one frame ahead of the GPU.
	const unsigned waits_before = gpu.waits;
	submit(0x101000, {
		0x3d100000u | (64 - 1), TEX,
		0x33000000u, 0x07000000u | (63u << 12),
		0x29000000u, 0,
	});
	submit(0x102000, {
		0x37000000u, 0x1u,
		0x36000000u | (319u << 14) | (239u << 2), 0,
		0x29000000u, 0,
	});
	o.dp_after_frame2 = dp_interrupts;
	frame2_waits = gpu.waits - waits_before;
	rdram_guard_drain(); // the frontend boundary
	o.texture_seen2 = texture_loaded;
	o.fb_after_cpu_write = ram[(FB + 4) / 4];
	rdram_guard_set_enabled(0);
	return o;
}

int main()
{
	const Observed early = run(true);
	const Observed late = run(false);
	const unsigned late_waits = frame2_waits;
	CHECK(early.dp_after_frame1 == 1 && early.dp_after_frame2 == 3);
	CHECK(early.cpu_read_fb == 0xf00df00du);
	CHECK(early.texture_seen == 0x0a0a0a0au && early.texture_seen2 == 0x0b0b0b0bu);
	CHECK(early.fb_after_cpu_write == 0x1u);   // frame 2's fill overwrote it
	CHECK(late.dp_after_frame1 == 1);           // no wait before the interrupt
	CHECK(late_waits >= 1);                     // the third SyncFull waited
	if (!(early == late))
	{
		std::printf("FAIL early and late GPU disagree: dp %u/%u vs %u/%u, fb read %08x vs %08x, "
		            "fb %08x vs %08x, texture %08x/%08x vs %08x/%08x\n",
		            early.dp_after_frame1, early.dp_after_frame2, late.dp_after_frame1, late.dp_after_frame2,
		            early.cpu_read_fb, late.cpu_read_fb, early.fb_after_cpu_write, late.fb_after_cpu_write,
		            early.texture_seen, early.texture_seen2, late.texture_seen, late.texture_seen2);
		++failures;
	}
	std::printf("%s\n", failures ? "FAILED" : "ok");
	return failures ? 1 : 0;
}
