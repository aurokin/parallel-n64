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

#include "rdp_data_structures.hpp"
#include "rdp_coverage.hpp"
#include "rdp_hires.hpp"
#include "rdp_hires_pass_policy.hpp"
#include "rdp_fb_effects.hpp"
#include "rdp_upscaling_fit.hpp"
#include "device.hpp"
#include "rdp_common.hpp"
#include "worker_thread.hpp"
#include "rdram_write_log.hpp"
#include <mutex>
#include <unordered_set>

namespace RDP
{
struct CoherencyOperation;

struct SyncObject
{
	Vulkan::Fence fence;
};

class CommandProcessor;

struct RendererOptions
{
	unsigned upscaling_factor = 1;
	bool super_sampled_readback = false;
	bool super_sampled_readback_dither = false;
};

enum class ValidationError
{
	Fill4bpp,
	LoadTile4bpp,
	InvalidMultilineLoadTlut,
	FillDepthTest,
	FillDepthWrite,
	FillImageReadEnable,
	Copy32bpp
};

class ValidationInterface
{
public:
	virtual ~ValidationInterface() = default;
	// Validation errors may be called from a thread as errors are encountered.
	// Reports situations that would cause fatal error on a real RDP.
	// We only opt to report these situations rather than deliberately crashing the renderer.
	// Handling crashes is only relevant during development of N64 homebrew.
	virtual void report_rdp_crash(ValidationError err, const char *msg) = 0;
};

// Texture rectangles are marked for replacement point sampling. Non-flipped
// ones may also drop their native-resolution snap when a hi-res replacement
// is bound (see HiresDrawBinding::lifts_tex_rect_snap).
enum class HiresDrawClass : uint8_t
{
	Primitive = 0,
	TexRect,
	TexRectFlip
};

class Renderer : public Vulkan::DebugChannelInterface
{
	friend class CommandProcessor; // save/restore the architectural registers after draining the ring
public:
	explicit Renderer(CommandProcessor &processor);
	~Renderer();
	void set_device(Vulkan::Device *device);

	void set_validation_interface(ValidationInterface *iface);

	// If coherent is false, RDRAM is a buffer split into data in lower half and writemask state in upper half, each part being size large.
	// offset must be 0 in this case.
	void set_rdram(Vulkan::Buffer *buffer, uint8_t *host_rdram, size_t offset, size_t size, bool coherent);
	void set_hidden_rdram(Vulkan::Buffer *buffer);
	void set_tmem(Vulkan::Buffer *buffer);
	void set_shader_bank(const ShaderBank *bank);

	bool init_renderer(const RendererOptions &options);

	// setup may be mutated to apply various fixups to triangle setup.
	// `shape` only labels the primitive for RDP coverage; texture rectangles
	// are labeled by their draw class.
	void draw_flat_primitive(TriangleSetup &setup, CoverageShape shape = CoverageShape::Triangle);
	void draw_shaded_primitive(TriangleSetup &setup, const AttributeSetup &attr,
	                           HiresDrawClass draw_class = HiresDrawClass::Primitive,
	                           CoverageShape shape = CoverageShape::Triangle);
	// RDP feature coverage (rdp_coverage.hpp); null when it is off.
	void set_coverage(RdpCoverage *coverage_) { coverage = coverage_; }

	void set_color_framebuffer(uint32_t addr, uint32_t width, FBFormat fmt);
	void set_depth_framebuffer(uint32_t addr);

	void set_scissor_state(const ScissorState &state);
	void set_static_rasterization_state(const StaticRasterizationState &state);
	void set_depth_blend_state(const DepthBlendState &state);

	void set_tile(uint32_t tile, const TileMeta &info);
	void set_tile_size(uint32_t tile, uint32_t slo, uint32_t shi, uint32_t tlo, uint32_t thi);
	void load_tile(uint32_t tile, const LoadTileInfo &info);
	void load_tile_iteration(uint32_t tile, const LoadTileInfo &info, uint32_t tmem_offset);
	bool prepare_hires_pipeline(bool background);
	bool set_replacement_provider(const ReplacementProvider *provider);
	void begin_frame_context();
	// Ends a picture copy: where the pack replaces the picture, draws it whole
	// over the strips, in the presented image only. Runs before anything is
	// drawn over the picture, at SyncFull, when the colour image changes and
	// before a scanout. A timeline signal shows nothing and does not end it:
	// the host may wait for RDRAM between two strips.
	void finish_picture_copy();
	// Forgets the strips of a picture copy seen so far (HiresPictureCopy).
	void forget_picture_copy() { picture_copy.forget(); }
	// TMEM was replaced from outside: its picture texels are native ones now.
	void forget_fb_effect_tmem();
	// Running primitive count that offsets every primitive's noise seed. It is
	// carried in savestates so a loaded state continues the saving run's noise.
	uint32_t get_base_primitive_index() const { return base_primitive_index; }
	void set_base_primitive_index(uint32_t index) { base_primitive_index = index; }
	// The RDP registers a renderer starts with. The queues must be idle.
	void reset_registers();
	// The renderer's half of CommandProcessor::power_on(): resets its RDP state
	// and records the fills of its upscaled RDRAM copies into `cmd`. The queues
	// must be idle.
	void power_on(Vulkan::CommandBuffer &cmd);
	// Counts the submissions that can write native hidden RDRAM (every flush
	// that renders); a savestate reuses its last readback while it is unchanged.
	uint64_t get_hidden_rdram_write_count() const { return hidden_rdram_writes.load(); }
	// GPU writes to RDRAM and its copies, by native byte range, for VI scanout
	// reuse (rdram_write_log.hpp). The command thread records them; the
	// scanout thread queries and retires them.
	RdramWriteLog::Overlap query_rdram_writes(uint32_t begin, uint32_t end, uint64_t since) const;
	// Drops the writes that have landed in host-visible RDRAM, then queries:
	// latest_tag is non-zero while a write to [begin, end) is in flight.
	RdramWriteLog::Overlap query_rdram_writes_in_flight(uint32_t begin, uint32_t end);
	// Whether a write with this tag (Overlap::latest_tag) has landed.
	bool rdram_writes_landed(uint64_t tag) const;
	void retire_rdram_writes();
	// Timeline values signalled from now on wait for `fence` too: work outside
	// the renderer that reads RDRAM (the scanout). Any thread.
	void order_timeline_after(Vulkan::Fence fence);
	// Any write the renderer does not see as a draw: power-on fills, hidden
	// RDRAM loads, upscaled copies allocated, cleared or reseeded.
	void record_rdram_write_all();
	// The command thread processed the timeline signal `value`.
	void note_timeline_signal(uint64_t value);
	// Statistics: command buffers submitted to the GPU queue.
	uint64_t get_queue_submit_count() const { return queue_submits.load(std::memory_order_relaxed); }
	HiresReplacement &get_hires() { return hires; }
	const HiresReplacement &get_hires() const { return hires; }

	void set_blend_color(uint32_t color);
	void set_fog_color(uint32_t color);
	void set_env_color(uint32_t color);
	void set_primitive_color(uint8_t min_level, uint8_t prim_lod_frac, uint32_t color);
	void set_fill_color(uint32_t color);
	void set_primitive_depth(uint16_t prim_depth, uint16_t prim_dz);
	void set_enable_primitive_depth(bool enable);
	void set_convert(uint16_t k0, uint16_t k1, uint16_t k2, uint16_t k3, uint16_t k4, uint16_t k5);
	void set_color_key(unsigned component, uint32_t width, uint32_t center, uint32_t scale);

	// Called when the command thread has not seen any activity in a given period of time.
	// This is useful so we don't needlessly queue up work when we might as well kick it to the GPU.
	void notify_idle_command_thread();
	void flush_and_signal();

	int resolve_shader_define(const char *name, const char *define) const;

	void resolve_coherency_external(unsigned offset, unsigned length);
	void submit_update_upscaled_domain_external(Vulkan::CommandBuffer &cmd,
	                                            unsigned addr, unsigned pixels, unsigned pixel_size_log2);
	unsigned get_scaling_factor() const;
	// True when framebuffers keep a presented copy that VI scans out: always when
	// upscaling, and at 1x while hi-res replacement needs a separate presented pass.
	bool has_upscaled_domain() const;

	const Vulkan::Buffer *get_upscaled_rdram_buffer() const;
	const Vulkan::Buffer *get_upscaled_hidden_rdram_buffer() const;

	void lock_command_processing();
	void unlock_command_processing();

private:
	CommandProcessor &processor;
	Vulkan::Device *device = nullptr;
	Vulkan::Buffer *rdram = nullptr;
	ValidationInterface *validation_iface = nullptr;

	Vulkan::BufferHandle upscaling_reference_rdram;
	Vulkan::BufferHandle upscaling_multisampled_rdram;
	Vulkan::BufferHandle upscaling_multisampled_hidden_rdram;

	void validate_draw_state() const;

	struct
	{
		uint8_t *host_rdram = nullptr;
		Vulkan::BufferHandle staging_rdram;
		Vulkan::BufferHandle staging_readback;
		std::unique_ptr<std::atomic_uint32_t[]> pending_writes_for_page;
		std::vector<uint32_t> page_to_direct_copy;
		std::vector<uint32_t> page_to_masked_copy;
		std::vector<uint32_t> page_to_pending_readback;
		unsigned num_pages = 0;
		unsigned staging_readback_pages = 0;
		unsigned staging_readback_index = 0; // Ringbuffer the readbacks.
	} incoherent;

	size_t rdram_offset = 0;
	size_t rdram_size = 0;
	bool is_host_coherent = false;
	Vulkan::Buffer *hidden_rdram = nullptr;
	Vulkan::Buffer *tmem = nullptr;
	const ShaderBank *shader_bank = nullptr;
	// A pipeline built before its first use, so that no frame waits for it.
	struct PreparedPipeline
	{
		Vulkan::Program *program = nullptr;
		Util::Hash hash = 0;
	};
	PreparedPipeline hires_rasterizer;
	PreparedPipeline picture_pipeline;

	// Draws that sample the game's own picture, in the upscaled pass
	// (ADR-0045). Off at 1x, with the ubershader and with super-sampled
	// readback, and off for every draw until both programs are built.
	struct
	{
		detail::FBEffectTracker tracker;
		PreparedPipeline rasterizer;
		PreparedPipeline tmem_update;
		Vulkan::BufferHandle instances; // per TMEM instance: native, mask, samples
		Vulkan::BufferHandle state;     // mask and samples after the last batch
		bool supported = false;
		bool requested = false;
		// The tracker held live words when the batch began, so the batches
		// before it kept `state` up to date.
		bool state_valid = false;
		// Of the current batch.
		bool any_draw = false;
		bool instance0_sampled = false;
	} fb_effects;
	void init_fb_effects();
	bool fb_effects_ready();
	void set_fb_effect_tmem_pipeline(Vulkan::CommandBuffer &cmd) const;
	bool mark_fb_effect_draw(unsigned tile);
	int32_t track_fb_effect_load(const UploadInfo &upload, uint32_t tile_stride);
	void submit_fb_effect_tmem(Vulkan::CommandBuffer &cmd, const Vulkan::Buffer &native_instances);
	// Compiles what is set on `cmd`, which is then discarded. In the
	// background, returns false until the pipeline is there.
	bool prepare_pipeline(PreparedPipeline &prepared, Vulkan::CommandBufferHandle &cmd, bool background);
	bool prepare_hires_rasterizer(bool background);
	bool prepare_picture_pipeline(bool background);
	void set_picture_pipeline(Vulkan::CommandBuffer &cmd) const;

	bool init_caps();
	void init_blender_lut();
	void init_buffers(const RendererOptions &options);
	detail::UpscalingBufferInputs upscaling_buffer_inputs(bool super_sampled_readback) const;
	bool init_internal_upscaling_factor(const RendererOptions &options);
	void allocate_upscaled_domain(unsigned factor);
	void clear_upscaled_domain(Vulkan::CommandBuffer &cmd);
	void update_hires_presented_pass(bool was_attached);
	void reseed_upscaled_domain();

	struct
	{
		uint32_t addr = 0;
		uint32_t depth_addr = 0;
		uint32_t width = 0;
		uint32_t deduced_height = 0;
		FBFormat fmt = FBFormat::I8;
		bool depth_write_pending = false;
		// deduced_height of the draws that write depth.
		uint32_t depth_written_height = 0;
		bool color_write_pending = false;
	} fb;

	struct StreamCaches
	{
		ScissorState scissor_state = {};
		StaticRasterizationState static_raster_state = {};
		DepthBlendState depth_blend_state = {};

		detail::HiresRasterBatches hires_batches;
		StateCache<DepthBlendState, Limits::MaxDepthBlendStates> depth_blend_state_cache;

		StreamCache<TriangleSetup, Limits::MaxPrimitives> triangle_setup;
		StreamCache<ScissorState, Limits::MaxPrimitives> scissor_setup;
		StreamCache<AttributeSetup, Limits::MaxPrimitives> attribute_setup;
		StreamCache<DerivedSetup, Limits::MaxPrimitives> derived_setup;
		StreamCache<InstanceIndices, Limits::MaxPrimitives> state_indices;
		StreamCache<SpanInfoOffsets, Limits::MaxPrimitives> span_info_offsets;
		StreamCache<SpanInterpolationJob, Limits::MaxSpanSetups> span_info_jobs;

		std::vector<UploadInfo> tmem_upload_infos;
		unsigned max_shaded_tiles = 0;
		Vulkan::CommandBufferHandle cmd;
	} stream;

	void ensure_command_buffer();

	TileInfo tiles[Limits::MaxNumTiles];
	Vulkan::BufferHandle tmem_instances;
	Vulkan::BufferHandle span_setups;
	Vulkan::BufferHandle blender_divider_lut_buffer;
	Vulkan::BufferViewHandle blender_divider_buffer;

	Vulkan::BufferHandle tile_binning_buffer;
	Vulkan::BufferHandle tile_binning_buffer_coarse;

	Vulkan::BufferHandle indirect_dispatch_buffer;
	bool indirect_dispatch_cleared = false;
	Vulkan::BufferHandle tile_work_list;
	Vulkan::BufferHandle per_tile_offsets;
	Vulkan::BufferHandle per_tile_shaded_color;
	Vulkan::BufferHandle per_tile_shaded_depth;
	Vulkan::BufferHandle per_tile_shaded_shaded_alpha;
	Vulkan::BufferHandle per_tile_shaded_coverage;

	struct MappedBuffer
	{
		Vulkan::BufferHandle buffer;
		bool is_host = false;
	};

	struct RenderBuffers
	{
		void init(Vulkan::Device &device, Vulkan::BufferDomain domain, RenderBuffers *borrow);
		static MappedBuffer create_buffer(Vulkan::Device &device, Vulkan::BufferDomain domain, VkDeviceSize size, MappedBuffer *borrow);

		MappedBuffer triangle_setup;
		MappedBuffer attribute_setup;
		MappedBuffer derived_setup;
		MappedBuffer scissor_setup;

		MappedBuffer static_raster_state;
		MappedBuffer depth_blend_state;
		MappedBuffer tile_info_state;
		MappedBuffer hires_tile_levels;

		MappedBuffer state_indices;
		MappedBuffer span_info_offsets;

		MappedBuffer span_info_jobs;
		Vulkan::BufferViewHandle span_info_jobs_view;
	};

	struct RenderBuffersUpdater
	{
		void init(Vulkan::Device &device);
		void upload(Vulkan::Device &device, const StreamCaches &caches, Vulkan::CommandBuffer &cmd);

		template <typename Cache>
		void upload(Vulkan::CommandBuffer &cmd, Vulkan::Device &device,
		            const MappedBuffer &gpu, const MappedBuffer &cpu, const Cache &cache, bool &did_upload);

		RenderBuffers cpu, gpu;
	};

	struct InternalSynchronization
	{
		Vulkan::Fence fence;
	};

	struct Constants
	{
		uint32_t blend_color = 0;
		uint32_t fog_color = 0;
		uint32_t env_color = 0;
		uint32_t primitive_color = 0;
		uint32_t fill_color = 0;
		uint8_t min_level = 0;
		uint8_t prim_lod_frac = 0;
		int32_t prim_depth = 0;
		uint16_t prim_dz = 0;
		uint16_t convert[6] = {};

		uint16_t key_width[3] = {};
		uint8_t key_center[3] = {};
		uint8_t key_scale[3] = {};

		bool use_prim_depth = false;
	} constants;

	RenderBuffersUpdater buffer_instances[Limits::NumSyncStates];
	InternalSynchronization internal_sync[Limits::NumSyncStates];
	uint32_t sync_indices_needs_flush = 0;
	unsigned buffer_instance = 0;
	uint32_t base_primitive_index = 0;
	std::atomic<uint64_t> hidden_rdram_writes{0};
	RdramWriteLog rdram_writes;
	mutable std::mutex rdram_writes_lock;
	std::atomic<uint64_t> queue_submits{0};
	unsigned pending_render_passes = 0;
	unsigned pending_render_passes_upscaled = 0;
	unsigned pending_primitives = 0;
	unsigned pending_primitives_upscaled = 0;

	bool tmem_upload_needs_flush(uint32_t addr) const;
	bool rdram_holds_draws(uint32_t addr, uint32_t bytes);

	bool render_pass_is_upscaled() const;
	bool should_render_upscaled() const;

	// A replacement picture, written over the presented image by a pass of its
	// own (picture_copy.comp). RDRAM and the game's primitives never see it.
	struct PictureDraw
	{
		HiresReplacement::PictureImage image;
		uint32_t first_pixel = 0, width = 0, height = 0;
		uint32_t num_pixels = 0; // past the last row where the strips went further
		bool alpha_test = false;
		// The buffered draws are the picture's strips and it hides them all:
		// the presented image does not need them.
		bool covers_batch = false;
	};

	// Draws what is buffered, and then the picture, if any.
	void flush_queues(const PictureDraw *picture = nullptr);
	bool draw_picture(const detail::HiresPictureCopy::Picture &picture);
	void submit_picture(Vulkan::CommandBuffer &cmd, const PictureDraw &draw);
	detail::HiresPictureCopy picture_copy;
	// The current copy's strips among the buffered draws.
	uint32_t picture_strips_buffered = 0;
	void submit_render_pass(Vulkan::CommandBuffer &cmd);
	void submit_render_pass_upscaled(Vulkan::CommandBuffer &cmd);
	void submit_render_pass_end(Vulkan::CommandBuffer &cmd);
	void submit_to_queue();
	void begin_new_context();
	void reset_context();
	bool need_flush() const;
	void maintain_queues();
	void maintain_queues_idle();
	void update_tmem_instances(Vulkan::CommandBuffer &cmd);
	void submit_span_setup_jobs(Vulkan::CommandBuffer &cmd, bool upscaled);
	uint32_t drawn_height(const TriangleSetup &setup) const;
	void submit_tile_binning_combined(Vulkan::CommandBuffer &cmd, bool upscaled);
	void clear_indirect_buffer(Vulkan::CommandBuffer &cmd);
	void submit_rasterization(Vulkan::CommandBuffer &cmd, Vulkan::Buffer &tmem, bool upscaled);
	void submit_depth_blend(Vulkan::CommandBuffer &cmd, Vulkan::Buffer &tmem, bool upscaled, bool force_write_mask);

	enum class ResolveStage { Pre, Post, SSAAResolve };
	void submit_update_upscaled_domain(Vulkan::CommandBuffer &cmd, ResolveStage stage);
	void submit_update_upscaled_domain(Vulkan::CommandBuffer &cmd, ResolveStage stage,
	                                   unsigned addr, unsigned depth_addr,
	                                   unsigned width, unsigned height,
	                                   unsigned pixel_size_log2);
	void submit_clear_super_sample_write_mask(Vulkan::CommandBuffer &cmd, unsigned width, unsigned height);

	SpanInfoOffsets allocate_span_jobs(const TriangleSetup &setup);

	DerivedSetup build_derived_attributes(const AttributeSetup &attr) const;
	void build_combiner_constants(DerivedSetup &setup, unsigned cycle) const;
	int filter_debug_channel_x = -1;
	int filter_debug_channel_y = -1;
	bool debug_channel = false;

	void message(const std::string &tag, uint32_t code,
	             uint32_t x, uint32_t y, uint32_t z,
	             uint32_t num_words, const Vulkan::DebugChannelInterface::Word *words) override;

	bool can_support_minimum_subgroup_size(unsigned size) const;
	bool supports_subgroup_size_control(uint32_t minimum_size, uint32_t maximum_size) const;

	std::unordered_set<Util::Hash> pending_async_pipelines;

	unsigned compute_conservative_max_num_tiles(const TriangleSetup &setup, bool native_footprint) const;

	void deduce_static_texture_state(unsigned tile, unsigned max_lod_level);
	void deduce_noise_state();
	static StaticRasterizationState normalize_static_state(StaticRasterizationState state);
	void fixup_triangle_setup(TriangleSetup &setup) const;

	struct Caps
	{
		int timestamp = 0;
		bool force_sync = false;
		bool force_generic = false;
		bool ubershader = false;
		bool supports_small_integer_arithmetic = false;
		bool subgroup_tile_binning = false;
		bool subgroup_depth_blend = false;
		bool super_sample_readback = false;
		bool super_sample_readback_dither = false;
		unsigned upscaling = 1;
		// Framebuffers have an upscaled-domain copy rendered by a second, presented pass.
		bool upscaled_domain = false;
		unsigned max_num_tile_instances = Limits::MaxTileInstances;
		unsigned max_tiles_x = ImplementationConstants::MaxTilesX;
		unsigned max_tiles_y = ImplementationConstants::MaxTilesY;
		unsigned max_width = Limits::MaxWidth;
		unsigned max_height = Limits::MaxHeight;
	} caps;

	struct PipelineExecutor
	{
		Vulkan::Device *device;
		bool is_sentinel(const Vulkan::DeferredPipelineCompile &compile) const;
		void perform_work(const Vulkan::DeferredPipelineCompile &compile) const;
		void notify_work_locked(const Vulkan::DeferredPipelineCompile &compile) const;
	};

	std::unique_ptr<WorkerThread<Vulkan::DeferredPipelineCompile, PipelineExecutor>> pipeline_worker;

	HiresReplacement hires{tiles};

	RdpCoverage *coverage = nullptr;
	RDP_COVERAGE_HOOK void record_primitive_coverage(const TriangleSetup &setup, const HiresDrawBinding &binding,
	                                                 HiresDrawClass draw_class, CoverageShape shape);
	RDP_COVERAGE_HOOK void record_load_coverage(const LoadTileInfo &info, bool coherency_flush);

	void resolve_coherency_host_to_gpu(Vulkan::CommandBuffer &cmd);
	void resolve_coherency_gpu_to_host(CoherencyOperation &op, Vulkan::CommandBuffer &cmd);
	uint32_t get_byte_size_for_bound_color_framebuffer() const;
	uint32_t get_byte_size_for_bound_depth_framebuffer() const;
	void mark_pages_for_gpu_read(uint32_t base_addr, uint32_t byte_count);
	void lock_pages_for_gpu_write(uint32_t base_addr, uint32_t byte_count);

	std::atomic_uint32_t active_submissions;
	void enqueue_fence_wait(Vulkan::Fence fence);
	uint64_t last_submit_ns = 0;

	std::mutex idle_lock;
};
}