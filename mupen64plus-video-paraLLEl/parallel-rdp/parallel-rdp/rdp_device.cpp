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

#include "rdp_device.hpp"
#include "hidden_rdram_pack.hpp"
#include "rdp_common.hpp"
#include "rdp_memory_path_policy.hpp"
#include "rdp_other_modes_policy.hpp"
#include "rdp_rect_setup_policy.hpp"
#include "rdp_scissor_policy.hpp"
#include "rdp_tex_rect_policy.hpp"
#include "rdp_triangle_setup_policy.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>

#ifdef __SSE2__
#include <emmintrin.h>
#endif

#ifndef PARALLEL_RDP_SHADER_DIR
#include "shaders/slangmosh.hpp"
#endif

using namespace Vulkan;

#define STATE_MASK(flag, cond, mask) do { \
    (flag) &= ~(mask); \
    if (cond) (flag) |= (mask); \
} while(0)

namespace RDP
{
namespace
{
// The one-processor-per-device contract (rdp_device.hpp, at the constructor):
// refused in debug and test builds, one warning in release.
constexpr bool refuse_shared_device =
#if !defined(NDEBUG) || defined(PARALLEL_RDP_REFUSE_SHARED_DEVICE)
		true;
#else
		false;
#endif

// Live processors per device, counted at construction and destruction only.
struct DeviceProcessorCount
{
	std::mutex lock;
	std::unordered_map<const Vulkan::Device *, unsigned> live;
	bool warned = false;
};

DeviceProcessorCount &device_processor_count()
{
	static DeviceProcessorCount count;
	return count;
}

// PARALLEL_RDP_TEST_DELAY_US=N holds back work handed to the GPU and each
// completed timeline signal by a varying 0..N microseconds, so a test can tell
// whether anything emulated depends on when the GPU runs. 0 or unset: off.
void test_delay()
{
	static const unsigned limit = [] {
		const char *env = getenv("PARALLEL_RDP_TEST_DELAY_US");
		return env ? unsigned(strtoul(env, nullptr, 0)) : 0u;
	}();
	if (!limit)
		return;
	thread_local std::minstd_rand random(std::random_device{}());
	std::this_thread::sleep_for(std::chrono::microseconds(random() % (limit + 1)));
}

// Counts a new processor on `device`. False when another one is live there,
// after logging: an error where the caller refuses, else one warning per
// process.
bool register_processor(const Vulkan::Device &device)
{
	auto &count = device_processor_count();
	std::lock_guard<std::mutex> holder{count.lock};
	const unsigned live = ++count.live[&device];
	if (live == 1)
		return true;
	if (refuse_shared_device)
		LOGE("CommandProcessor: %u live on one Vulkan device; refused (one processor per device).\n", live);
	else if (!count.warned)
	{
		LOGW("CommandProcessor: %u live on one Vulkan device; their command threads race in Granite's "
		     "per-thread pools (one processor per device).\n", live);
		count.warned = true;
	}
	return false;
}

void unregister_processor(const Vulkan::Device &device)
{
	auto &count = device_processor_count();
	std::lock_guard<std::mutex> holder{count.lock};
	auto it = count.live.find(&device);
	if (it != count.live.end() && --it->second == 0)
		count.live.erase(it);
}
} // namespace

CommandProcessor::CommandProcessor(Vulkan::Device &device_, void *rdram_ptr,
                                   size_t rdram_offset_, size_t rdram_size_, size_t hidden_rdram_size,
                                   CommandProcessorFlags flags_)
	: device(device_), rdram_offset(rdram_offset_), rdram_size(rdram_size_), flags(flags_), renderer(*this),
#ifdef PARALLEL_RDP_SHADER_DIR
	  timeline_worker(Granite::Global::create_thread_context(), FenceExecutor{&device, &thread_timeline_value})
#else
	  timeline_worker(FenceExecutor{&device, &thread_timeline_value})
#endif
{
	const bool shares_device = !register_processor(device);

	if (rdram_ptr)
		host_rdram = static_cast<uint8_t *>(rdram_ptr) + rdram_offset_;

	if (const char *env = getenv("PARALLEL_RDP_DUMP_PATH"))
	{
		dump_writer.reset(new RDPDumpWriter);
		if (!dump_writer->init(env, rdram_size, hidden_rdram_size))
		{
			LOGE("Failed to init RDP dump: %s.\n", env);
			dump_writer.reset();
		}
		else
		{
			LOGI("Dumping RDP commands to: %s.\n", env);
			flags |= COMMAND_PROCESSOR_FLAG_HOST_VISIBLE_HIDDEN_RDRAM_BIT;
		}
	}

	try
	{
		init_memory(rdram_ptr, hidden_rdram_size);
		init_renderer();
	}
	catch (const std::bad_alloc &)
	{
		LOGE("The device has no memory left for the renderer.\n");
		is_supported = false;
		is_out_of_memory = true;
	}
	if (shares_device && refuse_shared_device)
		is_supported = false;

	// Before the command ring's thread starts, which reads it.
	coverage = RdpCoverage::from_environment();
	if (coverage)
	{
		renderer.set_coverage(coverage);
		LOGI("RDP coverage counters on; writing %s.\n", coverage->path().c_str());
	}

	if (const char *env = getenv("PARALLEL_RDP_BENCH"))
	{
		measure_stall_time = strtol(env, nullptr, 0) > 0;
		if (measure_stall_time)
			LOGI("Will measure stall timings.\n");
	}

	if (const char *env = getenv("PARALLEL_RDP_SINGLE_THREADED_COMMAND"))
		single_threaded_processing = strtol(env, nullptr, 0) > 0;
	// The caller's requirement wins over the environment's preference.
	if (flags & COMMAND_PROCESSOR_FLAG_SINGLE_THREADED_COMMANDS_BIT)
		single_threaded_processing = true;
	if (single_threaded_processing)
		LOGI("Will use single threaded command processing.\n");

	if (!single_threaded_processing)
	{
		ring.init(
#ifdef PARALLEL_RDP_SHADER_DIR
				Granite::Global::create_thread_context(),
#endif
				this, 4 * 1024);
	}

	if (const char *env = getenv("PARALLEL_RDP_BENCH"))
		timestamp = strtol(env, nullptr, 0) > 0;

	// PARALLEL_RDP_VI_REUSE=0 draws every scanout, for comparisons.
	if (const char *env = getenv("PARALLEL_RDP_VI_REUSE"))
		vi.set_scanout_reuse(strtol(env, nullptr, 0) != 0);

	hires_summary_clock.interval =
		detail::parse_hires_summary_interval_frames(getenv("PARALLEL_RDP_HIRES_SUMMARY_INTERVAL_FRAMES"));
}

// Everything here is needed: throws std::bad_alloc for what cannot be had.
void CommandProcessor::init_memory(void *rdram_ptr, size_t hidden_rdram_size)
{
	BufferCreateInfo info = {};
	info.size = rdram_size;
	info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	info.domain = BufferDomain::CachedCoherentHostPreferCached;
	info.misc = BUFFER_MISC_ZERO_INITIALIZE_BIT;

	if (rdram_ptr)
	{
		const auto decision = detail::decide_rdram_memory_path(
				true,
				device.get_device_features().supports_external_memory_host,
				rdram_size,
				rdram_offset,
				device.get_device_features().host_memory_properties.minImportedHostPointerAlignment,
				getenv("PARALLEL_RDP_ALLOW_EXTERNAL_HOST"));

		if (decision.use_external_host_import)
		{
			// Imported buffers do not get Granite's default transfer usage.
			// Live disable copies native RDRAM into the upscaled reference.
			if (flags & (COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT | COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT |
			             COMMAND_PROCESSOR_FLAG_UPSCALING_8X_BIT))
				info.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
			info.size = decision.imported_size;
			rdram = device.create_imported_host_buffer(info, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, rdram_ptr);
			if (!rdram)
				LOGE("Failed to allocate RDRAM with VK_EXT_external_memory_host.\n");
		}

		if (!rdram)
		{
			LOGW("VK_EXT_external_memory_host not supported or failed, falling back to a slower path.\n");
			is_host_coherent = false;
			rdram_offset = 0;

			BufferCreateInfo device_rdram = {};
			device_rdram.size = rdram_size * 2; // Need twice the memory amount so we can also store a writemask.
			device_rdram.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT |
			                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
			                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;

			if (device.get_gpu_properties().deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
				device_rdram.domain = BufferDomain::CachedCoherentHostPreferCached;
			else
				device_rdram.domain = BufferDomain::Device;

			device_rdram.misc = BUFFER_MISC_ZERO_INITIALIZE_BIT;
			rdram = device.create_buffer(device_rdram);
		}
	}
	else
		rdram = device.create_buffer(info);
	require_allocation(rdram);

	info.size = hidden_rdram_size;
	// Should be CachedHost, but seeing some insane bug on incoherent Arm systems for time being,
	// so just forcing coherent memory here for now. Not sure what is going on.
	info.domain = (flags & COMMAND_PROCESSOR_FLAG_HOST_VISIBLE_HIDDEN_RDRAM_BIT) != 0 ?
	              BufferDomain::CachedCoherentHostPreferCoherent : BufferDomain::Device;
	info.misc = 0;
	hidden_rdram = require_allocation(device.create_buffer(info));

	info.size = 0x1000;
	info.domain = (flags & COMMAND_PROCESSOR_FLAG_HOST_VISIBLE_TMEM_BIT) != 0 ?
	              BufferDomain::CachedCoherentHostPreferCoherent : BufferDomain::Device;
	tmem = require_allocation(device.create_buffer(info));

	info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	info.domain = BufferDomain::CachedCoherentHostPreferCoherent;
	tmem_staging = require_allocation(device.create_buffer(info));

	if (!device.reserve_blocks())
		throw std::bad_alloc();

	clear_hidden_rdram();
	clear_tmem();
}

CommandProcessor::~CommandProcessor()
{
	idle();
	drain_command_ring();
	if (coverage)
		write_coverage(true);
	renderer.get_hires().log_summary();
	unregister_processor(device);
}

// Called only while the command ring is drained, so the renderer thread is
// not updating the counters.
void CommandProcessor::write_coverage(bool final)
{
	if (!coverage->write(renderer.get_hires().coverage_totals(), renderer.get_scaling_factor(), final))
		LOGW("Failed to write RDP coverage to %s.\n", coverage->path().c_str());
}

void CommandProcessor::begin_frame_context()
{
	flush();
	drain_command_ring();
	// The ring is drained here, so renderer counters are quiescent. Counters are
	// cumulative since the replacement provider was last attached (as in the
	// final summary); frame=K counts presented frames since this processor was
	// created and is never reset.
	if (hires_summary_clock.advance())
		renderer.get_hires().log_summary_periodic(hires_summary_clock.frames);
	if (coverage && coverage->record_frame())
		write_coverage(false);
	renderer.begin_frame_context();
	device.next_frame_context();
}

void CommandProcessor::init_renderer()
{
	renderer.set_device(&device);
	renderer.set_rdram(rdram.get(), host_rdram, rdram_offset, rdram_size, is_host_coherent);
	renderer.set_hidden_rdram(hidden_rdram.get());
	renderer.set_tmem(tmem.get());
	renderer.set_replacement_provider(nullptr);

	unsigned factor = 1;
	if (flags & COMMAND_PROCESSOR_FLAG_UPSCALING_8X_BIT)
		factor = 8;
	else if (flags & COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT)
		factor = 4;
	else if (flags & COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT)
		factor = 2;

	RendererOptions opts;
	opts.upscaling_factor = factor;
	opts.super_sampled_readback = (flags & COMMAND_PROCESSOR_FLAG_SUPER_SAMPLED_READ_BACK_BIT) != 0;
	opts.super_sampled_readback_dither = (flags & COMMAND_PROCESSOR_FLAG_SUPER_SAMPLED_DITHER_BIT) != 0;

	is_supported = renderer.init_renderer(opts);
	// The factor in use, which the renderer lowers where the device's limits
	// do not fit the requested one.
	if (renderer.get_scaling_factor() != 1)
		LOGI("Enabling upscaling: %ux.\n", renderer.get_scaling_factor());

	vi.set_device(&device);
	vi.set_rdram(rdram.get(), rdram_offset, rdram_size);
	vi.set_hidden_rdram(hidden_rdram.get());
	vi.set_host_rdram(is_host_coherent ? host_rdram : nullptr);
	vi.set_renderer(&renderer);

#ifndef PARALLEL_RDP_SHADER_DIR
	Vulkan::ResourceLayout layout;
	shader_bank.reset(new ShaderBank(device, layout, [&](const char *name, const char *define) -> int {
		if (strncmp(name, "vi_", 3) == 0)
			return vi.resolve_shader_define(name, define);
		else
			return renderer.resolve_shader_define(name, define);
	}));
	renderer.set_shader_bank(shader_bank.get());
	vi.set_shader_bank(shader_bank.get());
#endif
}

bool CommandProcessor::device_is_supported() const
{
	return is_supported;
}

bool CommandProcessor::out_of_memory() const
{
	return is_out_of_memory;
}

void CommandProcessor::set_validation_interface(ValidationInterface *iface)
{
	renderer.set_validation_interface(iface);
}

void CommandProcessor::clear_hidden_rdram()
{
	renderer.record_rdram_write_all();
	clear_buffer(*hidden_rdram, 0x03030303);
}

void CommandProcessor::clear_tmem()
{
	clear_buffer(*tmem, 0);
}

void CommandProcessor::clear_buffer(Vulkan::Buffer &buffer, uint32_t value)
{
	if (!buffer.get_allocation().is_host_allocation())
	{
		auto cmd = device.request_command_buffer();
		cmd->fill_buffer(buffer, value);
		Fence fence;
		device.submit(cmd, &fence);
		fence->wait();
	}
	else
	{
		auto *mapped = device.map_host_buffer(buffer, MEMORY_ACCESS_WRITE_BIT);
		memset(mapped, value & 0xff, buffer.get_create_info().size);
		device.unmap_host_buffer(buffer, MEMORY_ACCESS_WRITE_BIT);
	}
}

void CommandProcessor::op_sync_full(const uint32_t *)
{
	renderer.finish_picture_copy();
	renderer.flush_and_signal();
}

void CommandProcessor::decode_triangle_setup(TriangleSetup &setup, const uint32_t *words) const
{
	const bool copy_cycle = (static_state.flags & RASTERIZATION_COPY_BIT) != 0;
	detail::decode_triangle_setup_words(
			setup,
			words,
			copy_cycle,
			quirks.u.options.native_texture_lod);
}

static void decode_tex_setup(AttributeSetup &attr, const uint32_t *words)
{
	attr.s = (words[0] & 0xffff0000u) | ((words[4] >> 16) & 0x0000ffffu);
	attr.t = ((words[0] << 16) & 0xffff0000u) | (words[4] & 0x0000ffffu);
	attr.w = (words[1] & 0xffff0000u) | ((words[5] >> 16) & 0x0000ffffu);

	attr.dsdx = (words[2] & 0xffff0000u) | ((words[6] >> 16) & 0x0000ffffu);
	attr.dtdx = ((words[2] << 16) & 0xffff0000u) | (words[6] & 0x0000ffffu);
	attr.dwdx = (words[3] & 0xffff0000u) | ((words[7] >> 16) & 0x0000ffffu);

	attr.dsde = (words[8] & 0xffff0000u) | ((words[12] >> 16) & 0x0000ffffu);
	attr.dtde = ((words[8] << 16) & 0xffff0000u) | (words[12] & 0x0000ffffu);
	attr.dwde = (words[9] & 0xffff0000u) | ((words[13] >> 16) & 0x0000ffffu);

	attr.dsdy = (words[10] & 0xffff0000u) | ((words[14] >> 16) & 0x0000ffffu);
	attr.dtdy = ((words[10] << 16) & 0xffff0000u) | (words[14] & 0x0000ffffu);
	attr.dwdy = (words[11] & 0xffff0000u) | ((words[15] >> 16) & 0x0000ffffu);
}

static void decode_rgba_setup(AttributeSetup &attr, const uint32_t *words)
{
	attr.r = (words[0] & 0xffff0000u) | ((words[4] >> 16) & 0xffff);
	attr.g = (words[0] << 16) | (words[4] & 0xffff);
	attr.b = (words[1] & 0xffff0000u) | ((words[5] >> 16) & 0xffff);
	attr.a = (words[1] << 16) | (words[5] & 0xffff);

	attr.drdx = (words[2] & 0xffff0000u) | ((words[6] >> 16) & 0xffff);
	attr.dgdx = (words[2] << 16) | (words[6] & 0xffff);
	attr.dbdx = (words[3] & 0xffff0000u) | ((words[7] >> 16) & 0xffff);
	attr.dadx = (words[3] << 16) | (words[7] & 0xffff);

	attr.drde = (words[8] & 0xffff0000u) | ((words[12] >> 16) & 0xffff);
	attr.dgde = (words[8] << 16) | (words[12] & 0xffff);
	attr.dbde = (words[9] & 0xffff0000u) | ((words[13] >> 16) & 0xffff);
	attr.dade = (words[9] << 16) | (words[13] & 0xffff);

	attr.drdy = (words[10] & 0xffff0000u) | ((words[14] >> 16) & 0xffff);
	attr.dgdy = (words[10] << 16) | (words[14] & 0xffff);
	attr.dbdy = (words[11] & 0xffff0000u) | ((words[15] >> 16) & 0xffff);
	attr.dady = (words[11] << 16) | (words[15] & 0xffff);
}

static void decode_z_setup(AttributeSetup &attr, const uint32_t *words)
{
	attr.z = words[0];
	attr.dzdx = words[1];
	attr.dzde = words[2];
	attr.dzdy = words[3];
}

void CommandProcessor::op_fill_triangle(const uint32_t *words)
{
	TriangleSetup setup = {};
	decode_triangle_setup(setup, words);
	renderer.draw_flat_primitive(setup);
}

void CommandProcessor::op_shade_triangle(const uint32_t *words)
{
	TriangleSetup setup = {};
	AttributeSetup attr = {};
	decode_triangle_setup(setup, words);
	decode_rgba_setup(attr, words + 8);
	renderer.draw_shaded_primitive(setup, attr);
}

void CommandProcessor::op_shade_z_buffer_triangle(const uint32_t *words)
{
	TriangleSetup setup = {};
	AttributeSetup attr = {};
	decode_triangle_setup(setup, words);
	decode_rgba_setup(attr, words + 8);
	decode_z_setup(attr, words + 24);
	renderer.draw_shaded_primitive(setup, attr);
}

void CommandProcessor::op_shade_texture_z_buffer_triangle(const uint32_t *words)
{
	TriangleSetup setup = {};
	AttributeSetup attr = {};
	decode_triangle_setup(setup, words);
	decode_rgba_setup(attr, words + 8);
	decode_tex_setup(attr, words + 24);
	decode_z_setup(attr, words + 40);
	renderer.draw_shaded_primitive(setup, attr);
}

void CommandProcessor::op_fill_z_buffer_triangle(const uint32_t *words)
{
	TriangleSetup setup = {};
	AttributeSetup attr = {};
	decode_triangle_setup(setup, words);
	decode_z_setup(attr, words + 8);
	renderer.draw_shaded_primitive(setup, attr);
}

void CommandProcessor::op_texture_triangle(const uint32_t *words)
{
	TriangleSetup setup = {};
	AttributeSetup attr = {};
	decode_triangle_setup(setup, words);
	decode_tex_setup(attr, words + 8);
	renderer.draw_shaded_primitive(setup, attr);
}

void CommandProcessor::op_texture_z_buffer_triangle(const uint32_t *words)
{
	TriangleSetup setup = {};
	AttributeSetup attr = {};
	decode_triangle_setup(setup, words);
	decode_tex_setup(attr, words + 8);
	decode_z_setup(attr, words + 24);
	renderer.draw_shaded_primitive(setup, attr);
}

void CommandProcessor::op_shade_texture_triangle(const uint32_t *words)
{
	TriangleSetup setup = {};
	AttributeSetup attr = {};
	decode_triangle_setup(setup, words);
	decode_rgba_setup(attr, words + 8);
	decode_tex_setup(attr, words + 24);
	renderer.draw_shaded_primitive(setup, attr);
}

void CommandProcessor::op_set_color_image(const uint32_t *words)
{
	unsigned fmt = (words[0] >> 21) & 7;
	unsigned size = (words[0] >> 19) & 3;
	unsigned width = (words[0] & 1023) + 1;
	unsigned addr = words[1] & 0xffffff;

	FBFormat fbfmt;
	switch (size)
	{
	case 0:
		fbfmt = FBFormat::I4;
		break;

	case 1:
		fbfmt = FBFormat::I8;
		break;

	case 2:
		fbfmt = fmt ? FBFormat::IA88 : FBFormat::RGBA5551;
		break;

	case 3:
		fbfmt = FBFormat::RGBA8888;
		break;

	default:
		LOGE("Invalid pixel size %u.\n", size);
		return;
	}

	renderer.set_color_framebuffer(addr, width, fbfmt);
}

void CommandProcessor::op_set_mask_image(const uint32_t *words)
{
	unsigned addr = words[1] & 0xffffff;
	renderer.set_depth_framebuffer(addr);
}

void CommandProcessor::op_set_scissor(const uint32_t *words)
{
	detail::apply_set_scissor_words(scissor_state, static_state, words[0], words[1]);
	renderer.set_scissor_state(scissor_state);
	renderer.set_static_rasterization_state(static_state);
}

void CommandProcessor::op_set_other_modes(const uint32_t *words)
{
	const bool enable_primitive_depth = detail::apply_set_other_modes_words(
			static_state,
			depth_blend,
			words[0],
			words[1]);

	renderer.set_static_rasterization_state(static_state);
	renderer.set_depth_blend_state(depth_blend);
	renderer.set_enable_primitive_depth(enable_primitive_depth);
}

void CommandProcessor::op_set_texture_image(const uint32_t *words)
{
	auto fmt = TextureFormat((words[0] >> 21) & 7);
	auto size = TextureSize((words[0] >> 19) & 3);
	uint32_t width = (words[0] & 0x3ff) + 1;
	uint32_t addr = words[1] & 0x00ffffffu;

	texture_image.addr = addr;
	texture_image.width = width;
	texture_image.size = size;
	texture_image.fmt = fmt;
}

void CommandProcessor::op_set_tile(const uint32_t *words)
{
	uint32_t tile = (words[1] >> 24) & 7;

	TileMeta info = {};
	info.offset = ((words[0] >> 0) & 511) << 3;
	info.stride = ((words[0] >> 9) & 511) << 3;
	info.size = TextureSize((words[0] >> 19) & 3);
	info.fmt = TextureFormat((words[0] >> 21) & 7);

	info.palette = (words[1] >> 20) & 15;

	info.shift_s = (words[1] >> 0) & 15;
	info.mask_s = (words[1] >> 4) & 15;
	info.shift_t = (words[1] >> 10) & 15;
	info.mask_t = (words[1] >> 14) & 15;

	if (words[1] & (1 << 8))
		info.flags |= TILE_INFO_MIRROR_S_BIT;
	if (words[1] & (1 << 9))
		info.flags |= TILE_INFO_CLAMP_S_BIT;
	if (words[1] & (1 << 18))
		info.flags |= TILE_INFO_MIRROR_T_BIT;
	if (words[1] & (1 << 19))
		info.flags |= TILE_INFO_CLAMP_T_BIT;

	if (info.mask_s > 10)
		info.mask_s = 10;
	else if (info.mask_s == 0)
		info.flags |= TILE_INFO_CLAMP_S_BIT;

	if (info.mask_t > 10)
		info.mask_t = 10;
	else if (info.mask_t == 0)
		info.flags |= TILE_INFO_CLAMP_T_BIT;

	renderer.set_tile(tile, info);
}

void CommandProcessor::op_load_tile(const uint32_t *words)
{
	uint32_t tile = (words[1] >> 24) & 7;

	LoadTileInfo info = {};

	info.tex_addr = texture_image.addr;
	info.tex_width = texture_image.width;
	info.fmt = texture_image.fmt;
	info.size = texture_image.size;
	info.slo = (words[0] >> 12) & 0xfff;
	info.shi = (words[1] >> 12) & 0xfff;
	info.tlo = (words[0] >> 0) & 0xfff;
	info.thi = (words[1] >> 0) & 0xfff;
	info.mode = UploadMode::Tile;

	renderer.load_tile(tile, info);
}

void CommandProcessor::op_load_tlut(const uint32_t *words)
{
	uint32_t tile = (words[1] >> 24) & 7;

	LoadTileInfo info = {};

	info.tex_addr = texture_image.addr;
	info.tex_width = texture_image.width;
	info.fmt = texture_image.fmt;
	info.size = texture_image.size;
	info.slo = (words[0] >> 12) & 0xfff;
	info.shi = (words[1] >> 12) & 0xfff;
	info.tlo = (words[0] >> 0) & 0xfff;
	info.thi = (words[1] >> 0) & 0xfff;
	info.mode = UploadMode::TLUT;

	renderer.load_tile(tile, info);
}

void CommandProcessor::op_load_block(const uint32_t *words)
{
	uint32_t tile = (words[1] >> 24) & 7;

	LoadTileInfo info = {};

	info.tex_addr = texture_image.addr;
	info.tex_width = texture_image.width;
	info.fmt = texture_image.fmt;
	info.size = texture_image.size;
	info.slo = (words[0] >> 12) & 0xfff;
	info.shi = (words[1] >> 12) & 0xfff;
	info.tlo = (words[0] >> 0) & 0xfff;
	info.thi = (words[1] >> 0) & 0xfff;
	info.mode = UploadMode::Block;

	renderer.load_tile(tile, info);
}

void CommandProcessor::op_set_tile_size(const uint32_t *words)
{
	uint32_t tile = (words[1] >> 24) & 7;
	auto slo = (words[0] >> 12) & 0xfff;
	auto shi = (words[1] >> 12) & 0xfff;
	auto tlo = (words[0] >> 0) & 0xfff;
	auto thi = (words[1] >> 0) & 0xfff;
	renderer.set_tile_size(tile, slo, shi, tlo, thi);
}

void CommandProcessor::op_set_combine(const uint32_t *words)
{
	static_state.combiner[0].rgb.muladd = static_cast<RGBMulAdd>((words[0] >> 20) & 0xf);
	static_state.combiner[0].rgb.mul = static_cast<RGBMul>((words[0] >> 15) & 0x1f);
	static_state.combiner[0].rgb.mulsub = static_cast<RGBMulSub>((words[1] >> 28) & 0xf);
	static_state.combiner[0].rgb.add = static_cast<RGBAdd>(words[1] >> 15 & 0x7);

	static_state.combiner[0].alpha.muladd = static_cast<AlphaAddSub>((words[0] >> 12) & 0x7);
	static_state.combiner[0].alpha.mulsub = static_cast<AlphaAddSub>((words[1] >> 12) & 0x7);
	static_state.combiner[0].alpha.mul = static_cast<AlphaMul>((words[0] >> 9) & 0x7);
	static_state.combiner[0].alpha.add = static_cast<AlphaAddSub>((words[1] >> 9) & 0x7);

	static_state.combiner[1].rgb.muladd = static_cast<RGBMulAdd>((words[0] >> 5) & 0xf);
	static_state.combiner[1].rgb.mul = static_cast<RGBMul>((words[0] >> 0) & 0x1f);
	static_state.combiner[1].rgb.mulsub = static_cast<RGBMulSub>((words[1] >> 24) & 0xf);
	static_state.combiner[1].rgb.add = static_cast<RGBAdd>(words[1] >> 6 & 0x7);

	static_state.combiner[1].alpha.muladd = static_cast<AlphaAddSub>((words[1] >> 21) & 0x7);
	static_state.combiner[1].alpha.mulsub = static_cast<AlphaAddSub>((words[1] >> 3) & 0x7);
	static_state.combiner[1].alpha.mul = static_cast<AlphaMul>((words[1] >> 18) & 0x7);
	static_state.combiner[1].alpha.add = static_cast<AlphaAddSub>((words[1] >> 0) & 0x7);

	renderer.set_static_rasterization_state(static_state);
}

void CommandProcessor::op_set_blend_color(const uint32_t *words)
{
	renderer.set_blend_color(words[1]);
}

void CommandProcessor::op_set_env_color(const uint32_t *words)
{
	renderer.set_env_color(words[1]);
}

void CommandProcessor::op_set_fog_color(const uint32_t *words)
{
	renderer.set_fog_color(words[1]);
}

void CommandProcessor::op_set_prim_color(const uint32_t *words)
{
	uint8_t prim_min_level = (words[0] >> 8) & 31;
	uint8_t prim_level_frac = (words[0] >> 0) & 0xff;
	renderer.set_primitive_color(prim_min_level, prim_level_frac, words[1]);
}

void CommandProcessor::op_set_fill_color(const uint32_t *words)
{
	renderer.set_fill_color(words[1]);
}

void CommandProcessor::op_fill_rectangle(const uint32_t *words)
{
	auto rect = detail::decode_rectangle_coordinates(words[0], words[1]);
	rect = detail::apply_copy_fill_y_adjust(rect, static_state.flags);
	auto setup = detail::build_fill_rectangle_setup(rect);
	renderer.draw_flat_primitive(setup, CoverageShape::FillRectangle);
}

void CommandProcessor::op_texture_rectangle(const uint32_t *words)
{
	auto rect = detail::decode_rectangle_coordinates(words[0], words[1]);
	rect = detail::apply_copy_fill_y_adjust(rect, static_state.flags);

	detail::TextureRectanglePolicyInput input = {};
	input.rect = rect;
	input.word1 = words[1];
	input.word2 = words[2];
	input.word3 = words[3];
	input.raster_flags = static_state.flags;
	input.flip = false;
	input.native_resolution_tex_rect = quirks.u.options.native_resolution_tex_rect;
	input.native_texture_lod = quirks.u.options.native_texture_lod;

	auto policy = detail::build_texture_rectangle_policy(input);
	renderer.draw_shaded_primitive(policy.setup, policy.attr, HiresDrawClass::TexRect);
}

void CommandProcessor::op_texture_rectangle_flip(const uint32_t *words)
{
	auto rect = detail::decode_rectangle_coordinates(words[0], words[1]);
	rect = detail::apply_copy_fill_y_adjust(rect, static_state.flags);

	detail::TextureRectanglePolicyInput input = {};
	input.rect = rect;
	input.word1 = words[1];
	input.word2 = words[2];
	input.word3 = words[3];
	input.raster_flags = static_state.flags;
	input.flip = true;
	input.native_resolution_tex_rect = quirks.u.options.native_resolution_tex_rect;
	input.native_texture_lod = quirks.u.options.native_texture_lod;

	auto policy = detail::build_texture_rectangle_policy(input);
	renderer.draw_shaded_primitive(policy.setup, policy.attr, HiresDrawClass::TexRectFlip);
}

void CommandProcessor::op_set_prim_depth(const uint32_t *words)
{
	renderer.set_primitive_depth((words[1] >> 16) & 0xffff, words[1] & 0xffff);
}

void CommandProcessor::op_set_convert(const uint32_t *words)
{
	uint64_t merged = (uint64_t(words[0]) << 32) | words[1];

	uint16_t k5 = (merged >> 0) & 0x1ff;
	uint16_t k4 = (merged >> 9) & 0x1ff;
	uint16_t k3 = (merged >> 18) & 0x1ff;
	uint16_t k2 = (merged >> 27) & 0x1ff;
	uint16_t k1 = (merged >> 36) & 0x1ff;
	uint16_t k0 = (merged >> 45) & 0x1ff;
	renderer.set_convert(k0, k1, k2, k3, k4, k5);
}

void CommandProcessor::op_set_key_gb(const uint32_t *words)
{
	uint32_t g_width = (words[0] >> 12) & 0xfff;
	uint32_t b_width = (words[0] >> 0) & 0xfff;
	uint32_t g_center = (words[1] >> 24) & 0xff;
	uint32_t g_scale = (words[1] >> 16) & 0xff;
	uint32_t b_center = (words[1] >> 8) & 0xff;
	uint32_t b_scale = (words[1] >> 0) & 0xff;
	renderer.set_color_key(1, g_width, g_center, g_scale);
	renderer.set_color_key(2, b_width, b_center, b_scale);
}

void CommandProcessor::op_set_key_r(const uint32_t *words)
{
	uint32_t r_width = (words[1] >> 16) & 0xfff;
	uint32_t r_center = (words[1] >> 8) & 0xff;
	uint32_t r_scale = (words[1] >> 0) & 0xff;
	renderer.set_color_key(0, r_width, r_center, r_scale);
}

#define OP(x) void CommandProcessor::op_##x(const uint32_t *) {}
OP(sync_load) OP(sync_pipe)
OP(sync_tile)
#undef OP

void CommandProcessor::enqueue_command_inner(unsigned num_words, const uint32_t *words)
{
	if (single_threaded_processing)
		enqueue_command_direct(num_words, words);
	else
		ring.enqueue_command(num_words, words);
}

void CommandProcessor::enqueue_command(unsigned num_words, const uint32_t *words)
{
	if (dump_writer && !dump_in_command_list)
	{
		wait_for_timeline(signal_timeline());
		dump_writer->flush_dram(begin_read_rdram(), rdram_size);
		dump_writer->flush_hidden_dram(begin_read_hidden_rdram(), hidden_rdram->get_create_info().size);
		dump_in_command_list = true;
	}

	enqueue_command_inner(num_words, words);

	if (dump_writer)
	{
		uint32_t cmd_id = (words[0] >> 24) & 63;
		if (Op(cmd_id) == Op::SyncFull)
		{
			dump_writer->signal_complete();
			dump_in_command_list = false;
		}
		else
			dump_writer->emit_command(cmd_id, words, num_words);
	}
}

void CommandProcessor::enqueue_command_direct(unsigned, const uint32_t *words)
{
#define OP(x) &CommandProcessor::op_##x
	using CommandFunc = void (CommandProcessor::*)(const uint32_t *words);
	static const CommandFunc funcs[64] = {
		/* 0x00 */ nullptr, nullptr, nullptr, nullptr,
		/* 0x04 */ nullptr, nullptr, nullptr, nullptr,
		/* 0x08 */ OP(fill_triangle), OP(fill_z_buffer_triangle), OP(texture_triangle), OP(texture_z_buffer_triangle),
		/* 0x0c */ OP(shade_triangle), OP(shade_z_buffer_triangle), OP(shade_texture_triangle), OP(shade_texture_z_buffer_triangle),
		/* 0x10 */ nullptr, nullptr, nullptr, nullptr,
		/* 0x14 */ nullptr, nullptr, nullptr, nullptr,
		/* 0x18 */ nullptr, nullptr, nullptr, nullptr,
		/* 0x1c */ nullptr, nullptr, nullptr, nullptr,
		/* 0x20 */ nullptr, nullptr, nullptr, nullptr,
		/* 0x24 */ OP(texture_rectangle), OP(texture_rectangle_flip), OP(sync_load), OP(sync_pipe),
		/* 0x28 */ OP(sync_tile), OP(sync_full), OP(set_key_gb), OP(set_key_r),
		/* 0x2c */ OP(set_convert), OP(set_scissor), OP(set_prim_depth), OP(set_other_modes),
		/* 0x30 */ OP(load_tlut), nullptr, OP(set_tile_size), OP(load_block),
		/* 0x34 */ OP(load_tile), OP(set_tile), OP(fill_rectangle), OP(set_fill_color),
		/* 0x38 */ OP(set_fog_color), OP(set_blend_color), OP(set_prim_color), OP(set_env_color),
		/* 0x3c */ OP(set_combine), OP(set_texture_image), OP(set_mask_image), OP(set_color_image),
	};
#undef OP

	unsigned op = (words[0] >> 24) & 63;
	switch (Op(op))
	{
	case Op::MetaSignalTimeline:
	{
		// Late work: the commands since the last flush reach the GPU after it.
		if (!single_threaded_processing)
			test_delay();
		renderer.flush_and_signal();
		uint64_t val = words[1] | (uint64_t(words[2]) << 32);
		// Everything flushed so far completes with this signal.
		renderer.note_timeline_signal(val);
		CoherencyOperation signal_op;
		signal_op.timeline_value = val;
		timeline_worker.push(std::move(signal_op));
		break;
	}

	case Op::MetaFlush:
	{
		renderer.flush_and_signal();
		break;
	}

	case Op::MetaIdle:
	{
		renderer.notify_idle_command_thread();
		break;
	}

	case Op::MetaSetQuirks:
	{
		quirks.u.words[0] = words[1];
		break;
	}

	default:
		if (funcs[op])
			(this->*funcs[op])(words);
		break;
	}
}

void CommandProcessor::set_quirks(const Quirks &quirks_)
{
	const uint32_t words[2] = {
		uint32_t(Op::MetaSetQuirks) << 24u,
		quirks_.u.words[0],
	};
	enqueue_command_inner(2, words);
}

void CommandProcessor::set_hires_filter(unsigned mode)
{
	renderer.get_hires().set_filter(mode);
}

void CommandProcessor::set_hires_dump_sink(HiresDumpSink *sink)
{
	flush();
	drain_command_ring();
	renderer.get_hires().set_dump_sink(sink);
}

void CommandProcessor::configure_hires_replacement(bool enable, const std::vector<std::string> &cache_paths, unsigned budget_mb)
{
	apply_hires_packages(enable ? load_hires_packages(cache_paths) : HiresPackages{}, budget_mb);
}

void CommandProcessor::apply_hires_packages(HiresPackages packages, unsigned budget_mb)
{
	flush();
	drain_command_ring();
	if (renderer.get_hires().attached())
		vi.discard_scanout_history();
	// Detaching joins the outgoing provider's decode worker before releasing it.
	renderer.set_replacement_provider(nullptr);
	replacement_provider = std::move(packages.provider);
	hires_pack_status = std::move(packages.status);
	auto &hires = renderer.get_hires();
	hires.set_gliden64_compat_crc(false);
	if (hires_pack_status.state != HiresPackState::Disabled)
	{
		hires.configure_gpu_budget(budget_mb);
		hires.configure_loading();
	}
	if (!replacement_provider)
		return;

	if (!renderer.set_replacement_provider(replacement_provider.get()))
	{
		hires_pack_status.state = HiresPackState::Unsupported;
		hires_pack_status.entries = 0;
		replacement_provider.reset();
		return;
	}
	hires_pack_status.state = HiresPackState::Loaded;
	hires.set_gliden64_compat_crc(replacement_provider->has_phrb_compat_entries() ||
	                              replacement_provider->has_jabo_entries());
}

void CommandProcessor::set_vi_register(VIRegister reg, uint32_t value)
{
	vi.set_vi_register(reg, value);
	if (dump_writer)
		dump_writer->set_vi_register(uint32_t(reg), value);
}

void CommandProcessor::begin_vi_register_per_scanline(VideoInterface::PerScanlineRegisterFlags vi_flags)
{
	vi.begin_vi_register_per_scanline(vi_flags);
}

void CommandProcessor::set_vi_register_for_scanline(VideoInterface::PerScanlineRegisterBits reg, uint32_t value)
{
	vi.set_vi_register_for_scanline(reg, value);
}

void CommandProcessor::latch_vi_register_for_scanline(unsigned vi_line)
{
	vi.latch_vi_register_for_scanline(vi_line);
}

void CommandProcessor::end_vi_register_per_scanline()
{
	vi.end_vi_register_per_scanline();
}

void *CommandProcessor::begin_read_rdram()
{
	if (rdram)
		return device.map_host_buffer(*rdram, MEMORY_ACCESS_READ_BIT);
	else
		return nullptr;
}

void CommandProcessor::end_write_rdram()
{
	if (rdram)
		device.unmap_host_buffer(*rdram, MEMORY_ACCESS_WRITE_BIT);
}

void *CommandProcessor::begin_read_hidden_rdram()
{
	return device.map_host_buffer(*hidden_rdram, MEMORY_ACCESS_READ_BIT);
}

void CommandProcessor::end_write_hidden_rdram()
{
	device.unmap_host_buffer(*hidden_rdram, MEMORY_ACCESS_WRITE_BIT);
}

size_t CommandProcessor::get_rdram_size() const
{
	if (is_host_coherent)
		return rdram->get_create_info().size;
	else
		return rdram->get_create_info().size / 2;
}

size_t CommandProcessor::get_hidden_rdram_size() const
{
	return hidden_rdram->get_create_info().size;
}

void *CommandProcessor::get_tmem()
{
	return device.map_host_buffer(*tmem, MEMORY_ACCESS_READ_BIT);
}

// Canonical u32 slots avoid serializing host padding, shader caches or handles.
class RegisterFields
{
public:
	RegisterFields(uint8_t *output_, const uint8_t *input_) : output(output_), input(input_) {}
	template <typename T> void field(T &value)
	{
		if (input)
		{
			uint32_t word = uint32_t(input[0]) | uint32_t(input[1]) << 8 |
			                uint32_t(input[2]) << 16 | uint32_t(input[3]) << 24;
			value = static_cast<T>(word);
			input += 4;
		}
		else
		{
			uint32_t word = static_cast<uint32_t>(value);
			for (unsigned i = 0; i < 4; i++)
				*output++ = uint8_t(word >> (8 * i));
		}
	}
	void fields() {}
	template <typename T, typename... Tail> void fields(T &first, Tail &...tail)
	{
		field(first);
		fields(tail...);
	}
private:
	uint8_t *output;
	const uint8_t *input;
};

void CommandProcessor::save_live_state(uint8_t *payload)
{
	memset(payload, 0, live_state_size);
	idle();
	renderer.lock_command_processing();
	transfer_registers(payload, nullptr);
	const uint64_t writes = renderer.get_hidden_rdram_write_count();
	if (!tmem_cache.lookup(writes, 4 * tmem_size, payload + 1024))
	{
		read_back_for_state(writes);
		const void *mapped = device.map_host_buffer(*tmem_staging, MEMORY_ACCESS_READ_BIT);
		memcpy(payload + 1024, mapped, tmem_size);
		device.unmap_host_buffer(*tmem_staging, MEMORY_ACCESS_READ_BIT);
		tmem_cache.store(writes, payload + 1024, tmem_size, tmem_size);
	}
	renderer.unlock_command_processing();
}

void CommandProcessor::save_texture_loads(uint8_t *payload)
{
	idle();
	renderer.get_hires().save_texture_loads(payload);
}

void CommandProcessor::load_live_state(const uint8_t *payload, const uint8_t *loads)
{
	idle();
	renderer.lock_command_processing();
	transfer_registers(nullptr, payload);
	renderer.set_scissor_state(scissor_state);
	renderer.set_static_rasterization_state(static_state);
	renderer.set_depth_blend_state(depth_blend);
	renderer.get_hires().tmem_restored(payload + 1024, loads);
	renderer.forget_picture_copy();
	renderer.forget_fb_effect_tmem();

	void *mapped = device.map_host_buffer(*tmem_staging, MEMORY_ACCESS_WRITE_BIT);
	memcpy(mapped, payload + 1024, tmem_size);
	device.unmap_host_buffer(*tmem_staging, MEMORY_ACCESS_WRITE_BIT);
	auto cmd = device.request_command_buffer(Vulkan::CommandBuffer::Type::AsyncCompute);
	cmd->barrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
	             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
	cmd->copy_buffer(*tmem, 0, *tmem_staging, 0, tmem_size);
	cmd->barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
	             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
	Fence fence;
	device.submit(cmd, &fence);
	fence->wait();
	tmem_cache.store(renderer.get_hidden_rdram_write_count(), payload + 1024, tmem_size, tmem_size);
	renderer.unlock_command_processing();
}

// TMEM and hidden RDRAM, which a savestate asks for one after the other, in
// one submission: run-ahead saves a state every frame.
void CommandProcessor::read_back_for_state(uint64_t writes)
{
	auto cmd = device.request_command_buffer(Vulkan::CommandBuffer::Type::AsyncCompute);
	cmd->barrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
	             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
	cmd->copy_buffer(*tmem_staging, 0, *tmem, 0, tmem_size);
	if (hidden_staging && hidden_saved_size)
	{
		cmd->copy_buffer(*hidden_staging, 0, *hidden_rdram, 0, hidden_saved_size);
		hidden_staged_writes = writes;
		hidden_staged_size = hidden_saved_size;
	}
	cmd->barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
	             VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
	Fence fence;
	device.submit(cmd, &fence);
	fence->wait();
}

void CommandProcessor::reset_live_state()
{
	// Zeros are the power-on TMEM, but not every register's power-on value.
	static const uint8_t zeros[live_state_size] = {};
	load_live_state(zeros, nullptr);
	renderer.lock_command_processing();
	reset_registers();
	renderer.unlock_command_processing();
}

void CommandProcessor::reset_registers()
{
	scissor_state = {};
	static_state = {};
	depth_blend = {};
	texture_image = {};
	renderer.reset_registers();
}

void CommandProcessor::transfer_registers(uint8_t *output, const uint8_t *input)
{
	RegisterFields io(output, input);
	io.fields(scissor_state.xlo, scissor_state.ylo, scissor_state.xhi, scissor_state.yhi);
	for (auto &c : static_state.combiner)
	{
		io.fields(c.rgb.muladd, c.rgb.mulsub, c.rgb.mul, c.rgb.add);
		io.fields(c.alpha.muladd, c.alpha.mulsub, c.alpha.mul, c.alpha.add);
	}
	io.fields(static_state.flags, static_state.dither, static_state.texture_size, static_state.texture_fmt);
	for (auto &b : depth_blend.blend_cycles)
		io.fields(b.blend_1a, b.blend_1b, b.blend_2a, b.blend_2b);
	io.fields(depth_blend.flags, depth_blend.coverage_mode, depth_blend.z_mode);
	io.fields(texture_image.addr, texture_image.width, texture_image.fmt, texture_image.size);
	auto &fb = renderer.fb;
	io.fields(fb.addr, fb.depth_addr, fb.width, fb.deduced_height, fb.fmt);
	auto &c = renderer.constants;
	io.fields(c.blend_color, c.fog_color, c.env_color, c.primitive_color, c.fill_color);
	io.fields(c.min_level, c.prim_lod_frac, c.prim_depth, c.prim_dz, c.use_prim_depth);
	for (auto &v : c.convert) io.field(v);
	for (unsigned i = 0; i < 3; ++i) io.fields(c.key_width[i], c.key_center[i], c.key_scale[i]);
	for (auto &tile : renderer.tiles)
	{
		auto &s = tile.size;
		auto &m = tile.meta;
		io.fields(s.slo, s.shi, s.tlo, s.thi);
		io.fields(m.offset, m.stride, m.fmt, m.size, m.palette, m.mask_s, m.shift_s, m.mask_t, m.shift_t, m.flags);
		// SetTile keeps masks to 10 bits, and they are shifted by: a damaged
		// state must not exceed that.
		m.mask_s = std::min<uint8_t>(m.mask_s, 10);
		m.mask_t = std::min<uint8_t>(m.mask_t, 10);
	}
}

uint32_t CommandProcessor::get_noise_state()
{
	idle();
	return renderer.get_base_primitive_index();
}

void CommandProcessor::set_noise_state(uint32_t base_primitive_index)
{
	idle();
	renderer.set_base_primitive_index(base_primitive_index);
}

const VIFrameState &CommandProcessor::get_vi_frame_state() const
{
	return vi.get_frame_state();
}

void CommandProcessor::set_vi_frame_state(const VIFrameState &state, const uint32_t *loaded_vi_registers)
{
	vi.restore_frame_state(state, loaded_vi_registers);
}

void CommandProcessor::power_on()
{
	idle();
	renderer.lock_command_processing();
	reset_registers();

	// The fills go on the async compute queue, where the renderer writes and
	// the VI fetch reads these buffers, behind a barrier on everything before.
	auto cmd = device.request_command_buffer(Vulkan::CommandBuffer::Type::AsyncCompute);
	cmd->barrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
	             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
	const bool hidden_on_host = hidden_rdram->get_allocation().is_host_allocation();
	const bool tmem_on_host = tmem->get_allocation().is_host_allocation();
	renderer.record_rdram_write_all();
	if (!hidden_on_host)
		cmd->fill_buffer(*hidden_rdram, 0x03030303);
	if (!tmem_on_host)
		cmd->fill_buffer(*tmem, 0);
	renderer.power_on(*cmd);
	cmd->barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
	             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
	Fence fence;
	device.submit(cmd, &fence);
	fence->wait();
	if (hidden_on_host)
		clear_hidden_rdram();
	if (tmem_on_host)
		clear_tmem();
	renderer.unlock_command_processing();

	vi.restore_frame_state({});
	hidden_cache.invalidate();
	tmem_cache.invalidate();
	hidden_staged_size = 0;
}

// Null when there is no memory for the staging buffer.
Vulkan::Buffer *CommandProcessor::hidden_rdram_host_view()
{
	if (hidden_rdram->get_allocation().is_host_allocation())
		return hidden_rdram.get();
	if (!hidden_staging)
	{
		BufferCreateInfo info = {};
		info.size = hidden_rdram->get_create_info().size;
		info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		info.domain = BufferDomain::CachedHost;
		hidden_staging = device.create_buffer(info);
	}
	return hidden_staging.get();
}

static uint64_t elapsed_us(std::chrono::steady_clock::time_point since)
{
	return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
			std::chrono::steady_clock::now() - since).count());
}

CommandProcessor::HiddenTransferTiming CommandProcessor::save_hidden_rdram(uint8_t *packed, size_t halfwords)
{
	HiddenTransferTiming timing;
	auto started = std::chrono::steady_clock::now();
	idle();
	timing.drain_us = elapsed_us(started);
	started = std::chrono::steady_clock::now();
	halfwords = std::min<size_t>(halfwords, hidden_rdram->get_create_info().size) & ~size_t(3);
	hidden_saved_size = halfwords;
	const uint64_t writes = renderer.get_hidden_rdram_write_count();
	if (hidden_cache.lookup(writes, halfwords, packed))
	{
		timing.cpu_us = elapsed_us(started);
		timing.cached = true;
		return timing;
	}
	auto *staging = hidden_rdram_host_view();
	if (!staging)
	{
		// The state gets what a write by the CPU leaves there.
		LOGE("No memory to save hidden RDRAM.\n");
		memset(packed, 0xff, halfwords / 4);
		return timing;
	}
	renderer.lock_command_processing();
	auto &view = *staging;
	const bool staged = hidden_staged_size >= halfwords && hidden_staged_writes == writes;
	if (&view != hidden_rdram.get() && !staged)
	{
		// The renderer writes hidden RDRAM on the async compute queue.
		auto cmd = device.request_command_buffer(Vulkan::CommandBuffer::Type::AsyncCompute);
		cmd->barrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
		             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
		cmd->copy_buffer(view, 0, *hidden_rdram, 0, halfwords);
		cmd->barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
		             VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
		Fence fence;
		device.submit(cmd, &fence);
		fence->wait();
	}
	timing.gpu_us = elapsed_us(started);
	started = std::chrono::steady_clock::now();
	auto *hidden = static_cast<const uint8_t *>(device.map_host_buffer(view, MEMORY_ACCESS_READ_BIT, 0, halfwords));
	detail::pack_hidden_rdram(hidden, halfwords, packed);
	device.unmap_host_buffer(view, MEMORY_ACCESS_READ_BIT, 0, halfwords);
	renderer.unlock_command_processing();
	hidden_cache.store(writes, packed, halfwords / 4, halfwords / 4);
	timing.cpu_us = elapsed_us(started);
	return timing;
}

CommandProcessor::HiddenTransferTiming CommandProcessor::load_hidden_rdram(const uint8_t *packed, size_t packed_size)
{
	HiddenTransferTiming timing;
	auto started = std::chrono::steady_clock::now();
	idle();
	timing.drain_us = elapsed_us(started);
	renderer.lock_command_processing();
	renderer.record_rdram_write_all();
	const size_t halfwords = hidden_rdram->get_create_info().size;
	auto *view = hidden_rdram_host_view();
	const bool staged = view != hidden_rdram.get();
	if (!view)
	{
		LOGE("No memory to load hidden RDRAM.\n");
		packed = nullptr;
	}
	hidden_staged_size = 0;
	auto cmd = device.request_command_buffer(Vulkan::CommandBuffer::Type::AsyncCompute);
	cmd->barrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
	             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
	if (!packed && staged)
		cmd->fill_buffer(*hidden_rdram, 0x03030303);
	else
	{
		started = std::chrono::steady_clock::now();
		auto *hidden = static_cast<uint8_t *>(device.map_host_buffer(*view, MEMORY_ACCESS_WRITE_BIT));
		detail::unpack_hidden_rdram(packed, packed ? packed_size : 0, hidden, halfwords);
		device.unmap_host_buffer(*view, MEMORY_ACCESS_WRITE_BIT);
		timing.cpu_us = elapsed_us(started);
		if (staged)
			cmd->copy_buffer(*hidden_rdram, 0, *view, 0, halfwords);
	}
	started = std::chrono::steady_clock::now();
	cmd->barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
	             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
	Fence fence;
	device.submit(cmd, &fence);
	fence->wait();
	renderer.unlock_command_processing();
	timing.gpu_us = elapsed_us(started);

	// What was just written is the cache: the payload, 3s past it.
	hidden_cache.store(renderer.get_hidden_rdram_write_count(), packed, packed ? packed_size : 0, halfwords / 4);
	return timing;
}

void CommandProcessor::idle()
{
	flush();
	wait_for_timeline(signal_timeline());
}

void CommandProcessor::flush()
{
	const uint32_t words[1] = {
		uint32_t(Op::MetaFlush) << 24,
	};
	enqueue_command_inner(1, words);
}

CommandProcessor::Statistics CommandProcessor::get_statistics() const
{
	Statistics stats = {};
	stats.render_passes = renderer.get_hidden_rdram_write_count();
	stats.queue_submits = renderer.get_queue_submit_count();
	if (!single_threaded_processing)
	{
		stats.worker_wakes = ring.get_wakes();
		stats.worker_idle_timeouts = ring.get_idle_timeouts();
	}
	stats.serrated_own_register_scanouts = vi.get_serrated_own_register_scanouts();
	const auto &reuse = vi.get_reuse_statistics();
	stats.reused_scanouts = reuse.reused;
	stats.reuse_gpu_written = reuse.gpu_written;
	stats.reuse_cpu_written = reuse.cpu_written;
	stats.reuse_cold = reuse.cold;
	return stats;
}

uint64_t CommandProcessor::signal_timeline()
{
	timeline_value++;

	const uint32_t words[3] = {
		uint32_t(Op::MetaSignalTimeline) << 24,
		uint32_t(timeline_value),
		uint32_t(timeline_value >> 32),
	};
	enqueue_command_inner(3, words);

	return timeline_value;
}

bool CommandProcessor::timeline_reached(uint64_t index)
{
	return timeline_worker.poll([this, index]() -> bool {
		return thread_timeline_value >= index;
	});
}

void CommandProcessor::wait_for_timeline(uint64_t index)
{
	Vulkan::QueryPoolHandle start_ts, end_ts;
	if (measure_stall_time)
		start_ts = device.write_calibrated_timestamp();
	timeline_worker.wait([this, index]() -> bool {
		return thread_timeline_value >= index;
	});
	if (measure_stall_time)
	{
		end_ts = device.write_calibrated_timestamp();
		device.register_time_interval("RDP CPU", std::move(start_ts), std::move(end_ts), "wait-for-timeline");
	}
}

Vulkan::ImageHandle CommandProcessor::scanout(const ScanoutOptions &opts, VkImageLayout target_layout)
{
	Vulkan::QueryPoolHandle start_ts, end_ts;
	drain_command_ring();

	if (dump_writer)
	{
		wait_for_timeline(signal_timeline());
		dump_writer->flush_dram(begin_read_rdram(), rdram_size);
		dump_writer->flush_hidden_dram(begin_read_hidden_rdram(), hidden_rdram->get_create_info().size);
		dump_writer->end_frame();
	}

	// Block idle callbacks triggering while we're doing this.
	renderer.lock_command_processing();
	{
		renderer.finish_picture_copy();
		renderer.flush_and_signal();
		if (!is_host_coherent)
		{
			unsigned offset, length;
			vi.scanout_memory_range(offset, length);
			renderer.resolve_coherency_external(offset, length);
		}
	}
	renderer.unlock_command_processing();

	auto scanout = vi.scanout(target_layout, opts, renderer.get_scaling_factor());
	// The next scanout asks only about writes after this one, and about
	// writes still in flight.
	renderer.retire_rdram_writes();
	return scanout;
}

Vulkan::ImageHandle CommandProcessor::scanout(const ScanoutOptions &opts)
{
	return scanout(opts, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

void CommandProcessor::drain_command_ring()
{
	Vulkan::QueryPoolHandle start_ts, end_ts;
	if (timestamp)
		start_ts = device.write_calibrated_timestamp();
	ring.drain();
	if (timestamp)
	{
		end_ts = device.write_calibrated_timestamp();
		device.register_time_interval("RDP CPU", std::move(start_ts), std::move(end_ts), "drain-command-ring");
	}
}

void CommandProcessor::scanout_async_buffer(VIScanoutBuffer &buffer, const ScanoutOptions &opts)
{
	auto handle = scanout(opts, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
	if (!handle)
	{
		buffer.width = 0;
		buffer.height = 0;
		buffer.fence.reset();
		return;
	}

	buffer.width = handle->get_width();
	buffer.height = handle->get_height();

	Vulkan::BufferCreateInfo info = {};
	info.size = buffer.width * buffer.height * sizeof(uint32_t);
	info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	info.domain = Vulkan::BufferDomain::CachedHost;
	if (!buffer.buffer || buffer.buffer->get_create_info().size < info.size)
		buffer.buffer = device.create_buffer(info);

	auto cmd = device.request_command_buffer();
	cmd->copy_image_to_buffer(*buffer.buffer, *handle, 0, {}, { buffer.width, buffer.height, 1 }, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 });
	cmd->barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
	             VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);

	buffer.fence.reset();
	device.submit(cmd, &buffer.fence);
}

void CommandProcessor::scanout_sync(std::vector<RGBA> &colors, unsigned &width, unsigned &height,
                                    const ScanoutOptions &opts)
{
	VIScanoutBuffer scanout;
	scanout_async_buffer(scanout, opts);

	if (!scanout.width || !scanout.height)
	{
		width = 0;
		height = 0;
		colors.clear();
		return;
	}

	width = scanout.width;
	height = scanout.height;
	colors.resize(width * height);

	scanout.fence->wait();
	memcpy(colors.data(), device.map_host_buffer(*scanout.buffer, Vulkan::MEMORY_ACCESS_READ_BIT),
	       width * height * sizeof(uint32_t));
	device.unmap_host_buffer(*scanout.buffer, Vulkan::MEMORY_ACCESS_READ_BIT);
}

void CommandProcessor::FenceExecutor::notify_work_locked(const CoherencyOperation &work)
{
	if (work.timeline_value)
		*value = work.timeline_value;
}

bool CommandProcessor::FenceExecutor::is_sentinel(const CoherencyOperation &work) const
{
	return !work.fence && !work.timeline_value;
}

static void masked_memcpy(uint8_t * __restrict dst,
                          const uint8_t * __restrict data_src,
                          const uint8_t * __restrict masked_src,
                          size_t size)
{
#if defined(__SSE2__)
	for (size_t i = 0; i < size; i += 16)
	{
		__m128i data = _mm_loadu_si128(reinterpret_cast<const __m128i *>(data_src + i));
		__m128i mask = _mm_loadu_si128(reinterpret_cast<const __m128i *>(masked_src + i));
		_mm_maskmoveu_si128(data, mask, reinterpret_cast<char *>(dst + i));
	}
#else
	auto * __restrict data32 = reinterpret_cast<const uint32_t *>(data_src);
	auto * __restrict mask32 = reinterpret_cast<const uint32_t *>(masked_src);
	auto * __restrict dst32 = reinterpret_cast<uint32_t *>(dst);
	auto size32 = size >> 2;

	for (size_t i = 0; i < size32; i++)
	{
		auto mask = mask32[i];
		if (mask == ~0u)
		{
			dst32[i] = data32[i];
		}
		else if (mask)
		{
			// Fairly rare path.
			for (unsigned j = 0; j < 4; j++)
				if (masked_src[4 * i + j])
					dst[4 * i + j] = data_src[4 * i + j];
		}
	}
#endif
}

void CommandProcessor::FenceExecutor::perform_work(CoherencyOperation &work)
{
	if (work.fence)
		work.fence->wait();
	else if (!work.src)
		test_delay(); // a late timeline signal

	if (work.unlock_cookie)
		work.unlock_cookie->fetch_sub(1, std::memory_order_relaxed);

	if (work.src)
	{
		for (auto &copy : work.copies)
		{
			auto *mapped_data = static_cast<uint8_t *>(device->map_host_buffer(*work.src, MEMORY_ACCESS_READ_BIT, copy.src_offset, copy.size));
			auto *mapped_mask = static_cast<uint8_t *>(device->map_host_buffer(*work.src, MEMORY_ACCESS_READ_BIT, copy.mask_offset, copy.size));
			masked_memcpy(work.dst + copy.dst_offset, mapped_data, mapped_mask, copy.size);
			for (unsigned i = 0; i < copy.counters; i++)
			{
				unsigned val = copy.counter_base[i].fetch_sub(1, std::memory_order_release);
				(void)val;
				assert(val > 0);
			}
		}

#ifdef __SSE2__
		_mm_mfence();
#endif
	}
}

void CommandProcessor::enqueue_coherency_operation(CoherencyOperation &&op)
{
	timeline_worker.push(std::move(op));
}
}
