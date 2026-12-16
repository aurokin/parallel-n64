// The hi-res texture dump through the real renderer on lavapipe (ADR-0038),
// driven in two phases by support/emu_hires_dump_roundtrip.sh:
//
//   dump ROOT       Draw a 32x32 RGBA16 ramp with the dump off, then on with no
//                   pack. The dump-on draw must leave RDRAM and the presented
//                   image byte-identical, and write exactly one PNG, named with
//                   the key the draw-time lookup computes, holding the ramp.
//                   Drawing again writes nothing more.
//   load PACK DIR   The script has edited that PNG (blue channel) and converted
//                   it with tools/hts2phrb.py. Attach the package: the draw must
//                   sample the edited replacement, and dumping into DIR must
//                   neither change the presented image nor write the texture
//                   the pack now serves.
//
// Exit 77 (skip) when no lavapipe ICD is installed. Never selects a hardware driver.
#include "rdp_device.hpp"
#include "texture_keying.hpp"
#include "context.hpp"
#include "device.hpp"
#include "mupen64plus-video-paraLLEl/rdp_hires_dump_writer.hpp"
#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_hires_runtime_policy.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

using namespace RDP;

namespace
{
constexpr size_t RDRAM_SIZE = 8 * 1024 * 1024;
constexpr uint32_t TEXTURE_ADDR = 0x100000;
constexpr unsigned TEX_DIM = 32;
constexpr unsigned FB_DIM = 64;
constexpr unsigned FB_WIDTH = 320;
constexpr unsigned NATIVE_B = 16;
// The blue the round-trip script paints into the dumped PNG.
constexpr uint8_t EDITED_B = 0x42;
const char *const IDENT = "DUMPTEST";

unsigned failures;

void fail(const std::string &message)
{
	fprintf(stderr, "FAIL: %s\n", message.c_str());
	failures++;
}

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

// A clamped 32x32 RGBA16 texture rectangle over FB_DIM pixels, as in
// emu_unit_hires_renderer_lavapipe_test.cpp.
void draw(CommandProcessor &cp, uint32_t fb_addr)
{
	const uint32_t rgba = 0, b16 = 2;
	const uint32_t line = TEX_DIM * 2 / 8;
	const uint32_t hi = (TEX_DIM - 1) << 2;
	enqueue(cp, { (0x3fu << 24) | (rgba << 21) | (b16 << 19) | (FB_WIDTH - 1), fb_addr });
	enqueue(cp, { (0x2du << 24), ((FB_DIM << 2) << 12) | (FB_DIM << 2) });
	enqueue(cp, { (0x2fu << 24) | (1u << 13) | (1u << 11) | (1u << 10) | (3u << 6) | (3u << 4), 0 });
	enqueue(cp, { (0x3cu << 24) | (15u << 20) | (31u << 15) | (7u << 12) | (7u << 9) | (15u << 5) | 31u,
	              (15u << 28) | (15u << 24) | (7u << 21) | (7u << 18) | (1u << 15) | (7u << 12) | (1u << 9) |
	              (1u << 6) | (7u << 3) | 1u });
	enqueue(cp, { (0x3du << 24) | (rgba << 21) | (b16 << 19) | (TEX_DIM - 1), TEXTURE_ADDR });
	enqueue(cp, { (0x35u << 24) | (rgba << 21) | (b16 << 19) | (line << 9), 7u << 24 });
	enqueue(cp, { 0x31u << 24, 0 });
	enqueue(cp, { 0x34u << 24, (7u << 24) | (hi << 12) | hi });
	enqueue(cp, { 0x27u << 24, 0 });
	enqueue(cp, { (0x35u << 24) | (rgba << 21) | (b16 << 19) | (line << 9), (1u << 19) | (1u << 9) });
	enqueue(cp, { 0x32u << 24, (hi << 12) | hi });
	enqueue(cp, { 0x28u << 24, 0 });
	enqueue(cp, { (0x24u << 24) | ((FB_DIM << 2) << 12) | (FB_DIM << 2), 0, (32u << 16) | 32u, (0x100u << 16) | 0x100u });
	enqueue(cp, { 0x29u << 24, 0 });
	cp.wait_for_timeline(cp.signal_timeline());
}

std::vector<RGBA> scan(CommandProcessor &cp, uint32_t fb_addr)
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
	unsigned width = 0, height = 0;
	cp.scanout_sync(colors, width, height, opts);
	return colors;
}

bool same_image(const std::vector<RGBA> &a, const std::vector<RGBA> &b)
{
	return a.size() == b.size() && !a.empty() &&
	       !memcmp(a.data(), b.data(), a.size() * sizeof(RGBA));
}

// The colour image rows the draw wrote, as RDRAM bytes.
std::vector<uint8_t> drawn_rdram(const uint8_t *rdram, uint32_t fb_addr)
{
	std::vector<uint8_t> bytes;
	for (unsigned y = 0; y < FB_DIM; y++)
	{
		const uint8_t *row = rdram + fb_addr + 2 * y * FB_WIDTH;
		bytes.insert(bytes.end(), row, row + 2 * FB_DIM);
	}
	return bytes;
}

// The key the draw-time lookup computes for this draw: the Rice checksum over
// the clamped 32x32 view of the LoadTile source (ADR-0006).
uint64_t lookup_key(const uint8_t *rdram)
{
	return rice_crc32_wrapped(rdram, RDRAM_SIZE, TEXTURE_ADDR, TEX_DIM, TEX_DIM,
	                          uint32_t(TextureSize::Bpp16), TEX_DIM * 2);
}

int phase_dump(CommandProcessor &cp, uint8_t *rdram, const std::string &root)
{
	const std::string dir = detail::resolve_hires_dump_directory(root, IDENT, nullptr);
	const uint16_t formatsize = formatsize_key(TextureFormat::RGBA, TextureSize::Bpp16);
	const std::string name = detail::hires_dump_file_name(IDENT, lookup_key(rdram), formatsize);

	draw(cp, 0x200000);
	const auto off = scan(cp, 0x200000);
	if (detail::hires_dump_is_directory(root + "/parallel-n64"))
		fail("the dump-off draw created the dump directory");

	{
		HiresDumpWriter writer(dir, IDENT);
		cp.set_hires_dump_sink(&writer);
		draw(cp, 0x210000);
		const auto on = scan(cp, 0x210000);
		draw(cp, 0x220000);
		const auto counters = cp.get_hires_dump_counters();
		cp.set_hires_dump_sink(nullptr);
		writer.wait_idle();
		const auto stats = writer.stats();

		if (drawn_rdram(rdram, 0x200000) != drawn_rdram(rdram, 0x210000))
			fail("dumping changed what the draw wrote to RDRAM");
		if (!same_image(off, on))
			fail("dumping changed the presented image");
		printf("dump: %llu submitted, %llu deferred, %llu unsupported; %llu written, %llu existing, %llu failed\n",
		       (unsigned long long)counters.submitted, (unsigned long long)counters.deferred,
		       (unsigned long long)counters.unsupported, (unsigned long long)stats.written,
		       (unsigned long long)stats.existing, (unsigned long long)stats.failed);
		if (counters.submitted != 1 || stats.written != 1 || stats.failed != 0)
			fail("expected exactly one texture dumped for two identical draws");
	}
	const std::string path = dir + "/" + name;
	if (access(path.c_str(), R_OK) != 0)
		fail("no dump named with the lookup key: " + path);
	else
		printf("DUMPED %s\n", path.c_str());
	return 0;
}

int phase_load(CommandProcessor &cp, uint8_t *rdram, const std::string &pack, const std::string &second_dump)
{
	draw(cp, 0x200000);
	const auto off = scan(cp, 0x200000);
	cp.configure_hires_replacement(true, { pack });
	if (cp.get_hires_pack_status().state != HiresPackState::Loaded)
	{
		fail("the converted dump did not load as a pack");
		return 0;
	}
	draw(cp, 0x210000);
	const auto on = scan(cp, 0x210000);

	HiresDumpWriter writer(second_dump, IDENT);
	cp.set_hires_dump_sink(&writer);
	draw(cp, 0x220000);
	const auto on_dumping = scan(cp, 0x220000);
	const auto counters = cp.get_hires_dump_counters();
	cp.set_hires_dump_sink(nullptr);
	writer.wait_idle();

	if (drawn_rdram(rdram, 0x200000) != drawn_rdram(rdram, 0x210000))
		fail("a replacement reached native RDRAM");
	if (!same_image(on, on_dumping))
		fail("dumping changed the presented image with a pack attached");
	if (counters.submitted != 0 || writer.stats().written != 0)
		fail("the texture the pack serves was dumped again");

	// Every pixel the native texture coloured carries the edited blue.
	const uint8_t native_b = uint8_t(NATIVE_B << 3), edited_b = uint8_t(EDITED_B & 0xf8);
	unsigned textured = 0, misses = 0;
	for (size_t i = 0; i < off.size() && i < on.size(); i++)
		if (off[i].b == native_b)
		{
			textured++;
			misses += on[i].b != edited_b;
		}
	printf("load: %u textured pixels, %u without the edited blue\n", textured, misses);
	if (textured < FB_DIM * FB_DIM || misses)
		fail("the reloaded dump was not selected for the draw");
	return 0;
}
}

int main(int argc, char **argv)
{
	const bool dump = argc == 3 && !strcmp(argv[1], "dump");
	const bool load = argc == 4 && !strcmp(argv[1], "load");
	if (!dump && !load)
	{
		fprintf(stderr, "usage: %s dump ROOT | load PACK DUMP_DIR\n", argv[0]);
		return 2;
	}
	const std::string icd = find_lavapipe_icd();
	if (icd.empty())
	{
		printf("SKIP: no lavapipe ICD (set VK_LAVAPIPE_ICD to override).\n");
		return 77;
	}
	setenv("VK_DRIVER_FILES", icd.c_str(), 1);
	setenv("VK_ICD_FILENAMES", icd.c_str(), 1);
	// The reloaded dump is checked in the frame that first binds it, which
	// only sync loading makes resident in time; the player default (async)
	// would show native until a later frame boundary.
	setenv("PARALLEL_RDP_HIRES_LOAD", "sync", 1);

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

	auto *rdram = static_cast<uint8_t *>(aligned_alloc(64 * 1024, RDRAM_SIZE));
	memset(rdram, 0, RDRAM_SIZE);
	for (unsigned t = 0; t < TEX_DIM; t++)
		for (unsigned s = 0; s < TEX_DIM; s++)
			write16(rdram, TEXTURE_ADDR + 2 * (t * TEX_DIM + s),
			        uint16_t((s << 11) | (t << 6) | (NATIVE_B << 1) | 1u));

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
			status = dump ? phase_dump(*cp, rdram, argv[2]) : phase_load(*cp, rdram, argv[2], argv[3]);
		}
	}
	free(rdram);
	if (status)
		return status;
	return failures ? 1 : 0;
}
