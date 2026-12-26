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

#pragma once

#include <memory>
#include <thread>
#include <queue>
#include "device.hpp"
#include "video_interface.hpp"
#include "rdp_renderer.hpp"
#include "rdp_common.hpp"
#include "command_ring.hpp"
#include "worker_thread.hpp"
#include "hidden_rdram_pack.hpp"
#include "rdp_dump_write.hpp"

namespace RDP
{
struct RGBA
{
	uint8_t r, g, b, a;
};

enum CommandProcessorFlagBits
{
	COMMAND_PROCESSOR_FLAG_HOST_VISIBLE_HIDDEN_RDRAM_BIT = 1 << 0,
	COMMAND_PROCESSOR_FLAG_HOST_VISIBLE_TMEM_BIT = 1 << 1,
	COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT = 1 << 2,
	COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT = 1 << 3,
	COMMAND_PROCESSOR_FLAG_UPSCALING_8X_BIT = 1 << 4,
	COMMAND_PROCESSOR_FLAG_SUPER_SAMPLED_READ_BACK_BIT = 1 << 5,
	COMMAND_PROCESSOR_FLAG_SUPER_SAMPLED_DITHER_BIT = 1 << 6,
	// Process commands on the caller's thread, as PARALLEL_RDP_SINGLE_THREADED_COMMAND does.
	COMMAND_PROCESSOR_FLAG_SINGLE_THREADED_COMMANDS_BIT = 1 << 7
};
using CommandProcessorFlags = uint32_t;

struct CoherencyCopy
{
	size_t src_offset = 0;
	size_t mask_offset = 0;
	size_t dst_offset = 0;
	size_t size = 0;
	std::atomic_uint32_t *counter_base = nullptr;
	unsigned counters = 0;
};

struct CoherencyOperation
{
	Vulkan::Fence fence;
	uint64_t timeline_value = 0;

	uint8_t *dst = nullptr;
	const Vulkan::Buffer *src = nullptr;
	std::vector<CoherencyCopy> copies;
	std::atomic_uint32_t *unlock_cookie = nullptr;
};

// These options control various behavior when upscaling to workaround glitches which arise naturally as part of upscaling.
struct Quirks
{
	inline Quirks()
	{
		u.options.native_resolution_tex_rect = true;
		u.options.native_texture_lod = false;
	}

	inline void set_native_resolution_tex_rect(bool enable)
	{
		u.options.native_resolution_tex_rect = enable;
	}

	inline void set_native_texture_lod(bool enable)
	{
		u.options.native_texture_lod = enable;
	}

	union
	{
		struct Opts
		{
			// If true, force TEX_RECT and TEX_RECT_FLIP to render without upscaling.
			// Works around bilinear filtering bugs in Cycle1/Cycle2 mode where game assumed 1:1 pixel transfer.
			bool native_resolution_tex_rect;

			// Forces LOD to be computed as 1x upscale.
			// Fixes content which relies on LOD computation to select textures in clever ways.
			bool native_texture_lod;
		} options;
		uint32_t words[1];
	} u;
};

class CommandProcessor
{
public:
	// One processor per Vulkan device. Every command ring thread registers
	// Granite thread index 0, and Granite's per-index pools (descriptor sets,
	// command pools) take no lock, so two processors on one device race on
	// them. A second live processor on a device is refused
	// (device_is_supported() false) in debug builds (no NDEBUG) and builds
	// that define PARALLEL_RDP_REFUSE_SHARED_DEVICE (the test build); a
	// release build logs one warning per process and goes on. Checked at
	// construction only.
	CommandProcessor(Vulkan::Device &device,
	                 void *rdram_ptr,
	                 size_t rdram_offset,
	                 size_t rdram_size,
	                 size_t hidden_rdram_size,
	                 CommandProcessorFlags flags);

	~CommandProcessor();

	void set_validation_interface(ValidationInterface *iface);

	bool device_is_supported() const;
	// Why it is not: a smaller upscaling factor may still fit.
	bool out_of_memory() const;
	// The factor the renderer uses: the requested one, or lower where the
	// device's limits do not fit it.
	unsigned get_scaling_factor() const { return renderer.get_scaling_factor(); }

	// Statistics for diagnostics: render passes with work, queue submissions,
	// commands that woke the worker thread from an empty ring, the worker's
	// idle timeouts (zero when commands run on the caller's thread), and
	// interlaced scanouts at an upscaled factor drawn from their own field's
	// registers (VideoInterface::get_serrated_own_register_scanouts()), and
	// scanout reuse (VideoInterface::ReuseStatistics).
	struct Statistics
	{
		uint64_t render_passes, queue_submits, worker_wakes, worker_idle_timeouts;
		uint64_t serrated_own_register_scanouts;
		uint64_t reused_scanouts, reuse_gpu_written, reuse_cpu_written, reuse_cold;
	};
	Statistics get_statistics() const;
	// Scanout reuse is on unless PARALLEL_RDP_VI_REUSE=0
	// (VideoInterface::set_scanout_reuse).
	void set_vi_scanout_reuse(bool enable) { vi.set_scanout_reuse(enable); }

	// Synchronization.
	void flush();
	uint64_t signal_timeline();
	void wait_for_timeline(uint64_t index);
	// True once the work signalled up to `index` has completed; never blocks.
	bool timeline_reached(uint64_t index);
	void idle();
	// Both drain the command ring first so the renderer thread is quiescent.
	uint32_t get_noise_state();
	void set_noise_state(uint32_t base_primitive_index);
	// VI scanout state (gamma-dither frame counter, blank history), owned by the
	// thread that calls scanout(); see VideoInterface::restore_frame_state(),
	// which also takes the loaded state's VI registers (or null).
	const VIFrameState &get_vi_frame_state() const;
	void set_vi_frame_state(const VIFrameState &state, const uint32_t *loaded_vi_registers = nullptr);
	// Returns the RDP and VI to the state a freshly constructed processor has:
	// RDP registers, tiles, TMEM, hidden RDRAM, the noise count, the upscaled
	// copies of RDRAM and the VI frame state with its previous image. Options,
	// shaders and hi-res residency (a cache) are kept. For a hard reset.
	void power_on();
	// Hidden RDRAM for savestates, packed two bits per halfword
	// (hidden_rdram_pack.hpp). Both drain the command ring and wait for the
	// GPU first, so the bits are those of the RDRAM the same save writes.
	// save covers the first `halfwords` halfwords; load fills every halfword,
	// from `packed` (nullptr: 3, the power-on value) and 3 past its end.
	// Both return how long their three steps took (for PARALLEL_N64_SAVE_TIMING).
	struct HiddenTransferTiming
	{
		uint64_t drain_us = 0; // idle(): ring flushed, timeline waited for
		uint64_t gpu_us = 0;   // the copy (or fill) on the GPU and the fence wait
		uint64_t cpu_us = 0;   // packing or unpacking (or, cached, the copy)
		bool cached = false;   // the last readback was reused
	};
	HiddenTransferTiming save_hidden_rdram(uint8_t *packed, size_t halfwords);
	HiddenTransferTiming load_hidden_rdram(const uint8_t *packed, size_t packed_size);
	void begin_frame_context();

	// Queues up state and drawing commands.
	void enqueue_command(unsigned num_words, const uint32_t *words);
	void enqueue_command_direct(unsigned num_words, const uint32_t *words);

	void set_quirks(const Quirks &quirks);
	void configure_hires_replacement(bool enable, const std::vector<std::string> &cache_paths, unsigned budget_mb = 0);
	// Poll only at a drained frame boundary.
	bool prepare_live_hires() { return renderer.prepare_hires_pipeline(true); }
	void apply_hires_packages(HiresPackages packages, unsigned budget_mb);
	const HiresPackStatus &get_hires_pack_status() const { return hires_pack_status; }
	// See HiresReplacement::set_host_read_hook. Set it before commands run.
	void set_hires_host_read_hook(HiresReplacement::HostReadHook hook) { renderer.get_hires().set_host_read_hook(hook); }
	const HiresResidencyStatus &get_hires_residency_status() const { return renderer.get_hires().residency_status(); }
	void set_hires_filter(unsigned mode);
	// Drains queued work, then hands the renderer the dump sink (or nullptr).
	// The sink must outlive its use: unset it before destroying it.
	void set_hires_dump_sink(HiresDumpSink *sink);
	// Read at a drained frame boundary or after set_hires_dump_sink.
	const HiresRuleCounters &get_hires_rule_counters() const { return renderer.get_hires().rules(); }
	const HiresDumpCounters &get_hires_dump_counters() const { return renderer.get_hires().dump_counters(); }
	// Whether the draw-time (compat) key runs for the attached pack; set by
	// apply_hires_packages, which drains first.
	bool get_hires_draw_time_keying() const { return renderer.get_hires().gliden64_compat_crc_enabled(); }

	// Interact with memory.
	void *begin_read_rdram();
	void end_write_rdram();
	void *begin_read_hidden_rdram();
	void end_write_hidden_rdram();
	size_t get_rdram_size() const;
	size_t get_hidden_rdram_size() const;
	// A slice may stop between any two RDP commands, including textured draws.
	static constexpr size_t tmem_size = 4096;
	static constexpr size_t live_state_size = 1024 + tmem_size;
	void save_live_state(uint8_t *payload);
	// `loads`: what save_texture_loads() gave with it, or null.
	void load_live_state(const uint8_t *payload, const uint8_t *loads);
	// Which texture loads TMEM came from, the same with and without a pack.
	static constexpr size_t texture_loads_size = detail::TextureLoads::savestate_size;
	void save_texture_loads(uint8_t *payload);
	// The registers and TMEM of a powered-on RDP.
	void reset_live_state();
	void *get_tmem();

	// Sets VI register
	void set_vi_register(VIRegister reg, uint32_t value);

	Vulkan::ImageHandle scanout(const ScanoutOptions &opts = {});
	// The RDRAM the next scanout reads with the VI registers set so far. The
	// offset may lie before RDRAM (huge, unsigned); the reads wrap.
	void scanout_memory_range(unsigned &offset, unsigned &length) const { vi.scanout_memory_range(offset, length); }
	// VideoInterface::hold_scanout_memory and release_scanout_memory.
	void hold_scanout_memory(unsigned offset, unsigned length) { vi.hold_scanout_memory(offset, length); }
	void release_scanout_memory() { vi.release_scanout_memory(); }
	// VideoInterface::set_scanout_ordered.
	void set_scanout_ordered(bool enable) { vi.set_scanout_ordered(enable); }
	void scanout_sync(std::vector<RGBA> &colors, unsigned &width, unsigned &height, const ScanoutOptions &opts = {});
	void scanout_async_buffer(VIScanoutBuffer &buffer, const ScanoutOptions &opts = {});

	// Support for modifying certain registers per-scanline.
	// The idea is that before we scanout(), we use set_vi_register() to
	// set frame-global VI register state.
	// While scanning out, we can support changing some state, in particular HStart and XStart
	// which allows various raster effects ala HDMA.
	// For sanity's sake, scanout() reads all memory at once. A fully beam-raced implementation
	// would render out images every scanline, but that would cripple performance and it's questionable
	// how this is useful, especially on a 3D console. The only failure case of this style of implementation
	// would be if a demo attempted to modify VRAM *after* it has been scanned out, i.e. a write-after-read
	// hazard.

	// Latch registers are initialized to the values in set_vi_register() for each respective register.
	// After scanout(), the flags state is cleared to 0.
	void begin_vi_register_per_scanline(VideoInterface::PerScanlineRegisterFlags flags);
	void set_vi_register_for_scanline(VideoInterface::PerScanlineRegisterBits reg, uint32_t value);

	// Between begin_vi_register_per_scanline() and scanout(), line must be monotonically increasing,
	// or the call is ignored. Initial value for the line counter is 0
	// (to set parameters for line 0, use global VI register state).
	// Currently set registers in set_vi_register_for_scanline() are considered to be the active VI register
	// values starting with VI line "vi_line", until the bottom of the frame or a new vi_line is set.
	// Register state is assumed to have been fixed from the last latched scanline up until vi_line.
	//
	// The units used for this value matches the hardware YStart registers,
	// i.e. the first active scanline is not 0, but VI_H_OFFSET_{NTSC,PAL}.
	// For every scanned line, vi_line should increment by 2.
	// vi_line must be less than VI_V_END_MAX (really, VI_V_END_{NTSC,PAL}), or it is ignored.
	void latch_vi_register_for_scanline(unsigned vi_line);

	// Assumes that scanline register state does not change until end of frame.
	// Must be called before scanout(), or all per-scanline register state is ignored for the scanout.
	void end_vi_register_per_scanline();

	// Intended flow is something like:
	// set_vi_register(reg, value0) // value0 used for line [0, 99]
	// begin_vi_register_per_scanline(flags);
	// set_vi_register_for_scanline(reg, value1); // value1 used for line [100, 199]
	// latch_vi_register_for_scanline(100);
	// set_vi_register_for_scanline(reg, value2);
	// latch_vi_register_for_scanline(200); // value2 used for line [200, VBlank]
	// end_vi_register_per_scanline();
	// scanout();

private:
	Vulkan::Device &device;
	Vulkan::BufferHandle rdram;
	Vulkan::BufferHandle hidden_rdram;
	Vulkan::BufferHandle tmem;
	size_t rdram_offset;
	size_t rdram_size;
	CommandProcessorFlags flags;
#ifndef PARALLEL_RDP_SHADER_DIR
	std::unique_ptr<ShaderBank> shader_bank;
#endif

	// The renderer keeps a pointer to the provider, so it must outlive it.
	std::unique_ptr<ReplacementProvider> replacement_provider;

	// Tear-down order is important here.
	Renderer renderer;
	VideoInterface vi;
	CommandRing ring;

	// Host copy of hidden RDRAM for savestates when the buffer is device-local.
	Vulkan::BufferHandle hidden_staging;
	// The last packed readback, reused while nothing has written hidden RDRAM.
	detail::HiddenReadbackCache hidden_cache;
	Vulkan::Buffer *hidden_rdram_host_view();

	void clear_hidden_rdram();
	Vulkan::BufferHandle tmem_staging;
	// TMEM's last readback or load, under the same count: a flush that uploads
	// to TMEM counts as one that writes hidden RDRAM.
	detail::HiddenReadbackCache tmem_cache;
	// What the last save asked of hidden RDRAM, and what hidden_staging holds
	// for one: its size (0: nothing) and the write count it was read at.
	size_t hidden_saved_size = 0;
	size_t hidden_staged_size = 0;
	uint64_t hidden_staged_writes = 0;
	void read_back_for_state(uint64_t writes);
	void transfer_registers(uint8_t *output, const uint8_t *input);
	void reset_registers();
	void clear_tmem();
	void clear_buffer(Vulkan::Buffer &buffer, uint32_t value);
	void init_renderer();
	void enqueue_command_inner(unsigned num_words, const uint32_t *words);

	Vulkan::ImageHandle scanout(const ScanoutOptions &opts, VkImageLayout target_layout);

#define OP(x) void op_##x(const uint32_t *words)
	OP(fill_triangle); OP(fill_z_buffer_triangle); OP(texture_triangle); OP(texture_z_buffer_triangle);
	OP(shade_triangle); OP(shade_z_buffer_triangle); OP(shade_texture_triangle); OP(shade_texture_z_buffer_triangle);
	OP(texture_rectangle); OP(texture_rectangle_flip); OP(sync_load); OP(sync_pipe);
	OP(sync_tile); OP(sync_full); OP(set_key_gb); OP(set_key_r);
	OP(set_convert); OP(set_scissor); OP(set_prim_depth); OP(set_other_modes);
	OP(load_tlut); OP(set_tile_size); OP(load_block);
	OP(load_tile); OP(set_tile); OP(fill_rectangle); OP(set_fill_color);
	OP(set_fog_color); OP(set_blend_color); OP(set_prim_color); OP(set_env_color);
	OP(set_combine); OP(set_texture_image); OP(set_mask_image); OP(set_color_image);
#undef OP

	ScissorState scissor_state = {};
	StaticRasterizationState static_state = {};
	DepthBlendState depth_blend = {};

	struct
	{
		uint32_t addr;
		uint32_t width;
		TextureFormat fmt;
		TextureSize size;
	} texture_image = {};

	uint64_t timeline_value = 0;
	uint64_t thread_timeline_value = 0;

	struct FenceExecutor
	{
		explicit inline FenceExecutor(Vulkan::Device *device_, uint64_t *ptr)
			: device(device_), value(ptr)
		{
		}

		Vulkan::Device *device;
		uint64_t *value;
		bool is_sentinel(const CoherencyOperation &work) const;
		void perform_work(CoherencyOperation &work);
		void notify_work_locked(const CoherencyOperation &work);
	};
	WorkerThread<CoherencyOperation, FenceExecutor> timeline_worker;

	uint8_t *host_rdram = nullptr;
	bool measure_stall_time = false;
	bool single_threaded_processing = false;
	bool is_supported = false;
	bool is_out_of_memory = false;
	void init_memory(void *rdram_ptr, size_t hidden_rdram_size);
	bool is_host_coherent = true;
	bool timestamp = false;
	detail::HiresSummaryIntervalClock hires_summary_clock = {};
	HiresPackStatus hires_pack_status;
	// RDP feature coverage (PARALLEL_RDP_COVERAGE); null when it is off.
	RdpCoverage *coverage = nullptr;
	void write_coverage(bool final);

	friend class Renderer;

	void enqueue_coherency_operation(CoherencyOperation &&op);
	void drain_command_ring();
	void decode_triangle_setup(TriangleSetup &setup, const uint32_t *words) const;

	Quirks quirks;

	std::unique_ptr<RDPDumpWriter> dump_writer;
	bool dump_in_command_list = false;
};
}
