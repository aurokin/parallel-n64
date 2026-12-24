// SPDX-License-Identifier: MIT

#include "rdp_hires.hpp"
#include "rdp_renderer.hpp"
#include "rdp_hires_ci_palette_policy.hpp"
#include "rdp_hires_cutout_policy.hpp"
#include "rdp_hires_edge_fill.hpp"
#include "rdp_hires_mip_chain.hpp"
#include "rdp_hires_load_origin_policy.hpp"
#include "rdp_hires_runtime_policy.hpp"
#include "rdp_hires_tex_rect_policy.hpp"
#include "rdp_hires_texture_layout.hpp"
#include "texture_keying.hpp"
#include "texture_replacement.hpp"
#include "logging.hpp"
#include "timer.hpp"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace RDP
{
namespace detail
{
inline uint64_t compose_hires_checksum64(uint32_t texture_crc, uint32_t palette_crc)
{
	return (uint64_t(palette_crc) << 32) | uint64_t(texture_crc);
}

inline uint16_t clamp_hires_dimension_u16(uint32_t dim)
{
	return static_cast<uint16_t>(std::min<uint32_t>(dim, 0xffffu));
}

template <typename TileState>
inline void write_hires_lookup_tile_state(TileState &state,
                                          bool hit,
                                          uint64_t checksum64,
                                          uint64_t upload_checksum64,
                                          uint64_t selector_checksum64,
                                          uint16_t formatsize,
                                          uint32_t orig_w,
                                          uint32_t orig_h)
{
	state.valid = true;
	state.hit = hit;
	state.checksum64 = checksum64;
	state.upload_checksum64 = upload_checksum64;
	state.selector_checksum64 = selector_checksum64;
	state.formatsize = formatsize;
	state.orig_w = clamp_hires_dimension_u16(orig_w);
	state.orig_h = clamp_hires_dimension_u16(orig_h);
	state.key_w = state.orig_w;
	state.key_h = state.orig_h;
	state.key_tmem_stride = 0;
	state.keyed_per_view = false;
}

inline bool hires_rdram_view_valid(const void *cpu_rdram, size_t rdram_size)
{
	return cpu_rdram && rdram_size && ((rdram_size & (rdram_size - 1)) == 0);
}

inline bool should_update_tlut_shadow(bool rdram_view_ok, bool is_tlut_mode)
{
	return rdram_view_ok && is_tlut_mode;
}

inline bool should_run_hires_lookup(bool rdram_view_ok,
                                    bool has_replacement_provider,
                                    bool is_tlut_mode,
                                    uint32_t key_width_pixels,
                                    uint32_t key_height_pixels)
{
	return rdram_view_ok &&
	       has_replacement_provider &&
	       !is_tlut_mode &&
	       key_width_pixels > 0 &&
	       key_height_pixels > 0;
}

template <typename TileState, unsigned NumTiles>
inline void reset_hires_tracking_state(TileState (&tiles)[NumTiles],
                                       bool &tlut_shadow_valid,
                                       uint64_t &lookup_total,
                                       uint64_t &lookup_hits,
                                       uint64_t &lookup_misses)
{
	for (auto &tile : tiles)
		tile = {};
	tlut_shadow_valid = false;
	lookup_total = 0;
	lookup_hits = 0;
	lookup_misses = 0;
}

inline bool hires_provider_changed(const void *previous_provider, const void *next_provider)
{
	return previous_provider != next_provider;
}
}

namespace
{
static bool compute_hires_tile_size_pixels(const TileSize &size, uint32_t &width_pixels, uint32_t &height_pixels)
{
	const uint32_t sl = size.slo >> 2;
	const uint32_t sh = size.shi >> 2;
	const uint32_t tl = size.tlo >> 2;
	const uint32_t th = size.thi >> 2;
	if (sh < sl || th < tl)
		return false;

	width_pixels = ((sh - sl) + 1u) & 0xfffu;
	height_pixels = (th - tl) + 1u;
	return width_pixels != 0 && height_pixels != 0;
}

// GlideN64 sizes its texture-cache entries (the space hi-res replacements
// are authored in) from the rendering tile's SetTileSize extent clamped by
// the coordinate masks. This is also the window its Rice CRC hashes over.
static bool compute_hires_gliden64_display_dims(const TileMeta &meta, const TileSize &size,
                                                uint32_t &width_pixels, uint32_t &height_pixels)
{
	if (!compute_hires_tile_size_pixels(size, width_pixels, height_pixels))
		return false;
	if (meta.mask_s != 0)
		width_pixels = std::min(width_pixels, 1u << meta.mask_s);
	if (meta.mask_t != 0)
		height_pixels = std::min(height_pixels, 1u << meta.mask_t);
	return width_pixels != 0 && height_pixels != 0;
}

// Scan RDRAM CI texture data to find the maximum palette index used (GlideN64's "cimax").
// CI8: each byte is an index. CI4: each byte has two 4-bit indices.
static uint32_t scan_rdram_ci_max_index(
	const uint8_t *cpu_rdram, size_t rdram_size,
	uint32_t addr, uint32_t width, uint32_t height,
	uint32_t size_enum, uint32_t row_stride)
{
	uint32_t cimax = 0;
	const uint32_t limit = (size_enum == 0) ? 0x0fu : 0xffu;

	for (uint32_t y = 0; y < height && cimax < limit; y++)
	{
		const uint32_t row_addr = addr + y * row_stride;
		if (size_enum == 0)
		{
			// CI4: two indices per byte, width/2 bytes per row (round up)
			const uint32_t bytes_per_row = (width + 1) >> 1;
			for (uint32_t x = 0; x < bytes_per_row && cimax < limit; x++)
			{
				const uint8_t b = cpu_rdram[(row_addr + x) & (rdram_size - 1)];
				const uint32_t hi = (b >> 4) & 0x0f;
				const uint32_t lo = b & 0x0f;
				if (hi > cimax) cimax = hi;
				if (lo > cimax) cimax = lo;
			}
		}
		else
		{
			// CI8: one index per byte
			for (uint32_t x = 0; x < width && cimax < limit; x++)
			{
				const uint8_t idx = cpu_rdram[(row_addr + x) & (rdram_size - 1)];
				if (idx > cimax) cimax = idx;
			}
		}
	}
	return cimax;
}

// Compute the lazy draw key over the masked view and its tracked source layout.
// LoadTile uses source rows/crop, while LoadBlock preserves the line-based path.
// Optional bank-zero identity is diagnostic evidence for CI4 palette-role
// comparisons. It must not substitute for the current rendering tile's bank.
static uint64_t compute_gliden64_compat_checksum64(
	detail::HiresCI4PaletteKeys ci4_keys,
	const uint8_t *cpu_rdram, size_t rdram_size,
	const TileMeta &meta,
	const detail::HiresCompatView &view,
	const uint8_t *tlut_shadow,
	bool tlut_shadow_valid,
	uint32_t &palette_entries)
{
	palette_entries = 0;
	if (!cpu_rdram || rdram_size == 0)
		return 0;

	const uint32_t tile_width = view.width, tile_height = view.height;
	const uint32_t bpl = view.row_stride;
	const uint32_t rdram_load_addr = view.address;

	// GlideN64 uses the tile descriptor's size (meta.size), not SetTextureImage's size.
	// For IA textures, SetTextureImage.size may be 16bpp while tile.size is 8bpp.
	const uint32_t tile_size_enum = uint32_t(meta.size);

	uint32_t texture_crc = rice_crc32_wrapped(
		cpu_rdram, rdram_size, rdram_load_addr,
		tile_width, tile_height,
		tile_size_enum, bpl);

	// For CI textures, compute palette CRC matching GlideN64's checksum64 convention:
	// checksum64 = (palette_crc << 32) | texture_crc
	if (meta.fmt == TextureFormat::CI && tlut_shadow && tlut_shadow_valid)
	{
		palette_entries = scan_rdram_ci_max_index(
			cpu_rdram, rdram_size, rdram_load_addr,
			tile_width, tile_height, tile_size_enum, bpl) + 1;
		// A CI tile of 16 or 32 bits has no key of its own: it is keyed by its bank over every index its bytes name.
		const uint32_t palette_crc = meta.size == TextureSize::Bpp4 || meta.size == TextureSize::Bpp8 ?
			detail::compute_hires_ci_palette_crc_for_entries(
				ci4_keys, meta.size, meta.palette, tlut_shadow, 512, true, palette_entries) :
			rice_crc32_wrapped(tlut_shadow, 512, uint32_t(meta.palette) * 32u, palette_entries, 1, 2, 32);
		return detail::compose_hires_checksum64(texture_crc, palette_crc);
	}

	return uint64_t(texture_crc);
}

static uint16_t emulate_load_tlut_entry_word(const uint8_t *rdram, size_t rdram_size, uint32_t addr)
{
	const uint32_t mapped_addr = addr ^ 2u;
	const uint8_t b0 = wrapped_read_u8(rdram, rdram_size, mapped_addr + 0);
	const uint8_t b1 = wrapped_read_u8(rdram, rdram_size, mapped_addr + 1);
	return uint16_t(b1) | (uint16_t(b0) << 8);
}

static uint64_t hires_replacement_mip_chain_bytes(unsigned w, unsigned h)
{
	uint64_t total = 0;
	for (;;)
	{
		total += uint64_t(w) * uint64_t(h) * 4u;
		if (w == 1 && h == 1)
			break;
		w = std::max(w >> 1, 1u);
		h = std::max(h >> 1, 1u);
	}
	return total;
}

// How far a replacement may shrink when the budget is full: to an eighth of
// each side, and to a short side of no fewer texels than this.
constexpr unsigned HIRES_MAX_SKIPPED_LEVELS = 3;
constexpr uint32_t HIRES_MIN_REDUCED_SIDE = 64;

static bool should_alias_hires_tile_binding(const TileMeta &source_meta, const TileMeta &target_meta)
{
	return source_meta.offset == target_meta.offset &&
	       source_meta.stride == target_meta.stride &&
	       source_meta.fmt == target_meta.fmt &&
	       source_meta.size == target_meta.size &&
	       source_meta.palette == target_meta.palette;
}

static bool should_alias_hires_load_binding(const TileMeta &source_meta, const TileMeta &target_meta)
{
	return source_meta.offset == target_meta.offset;
}

static bool should_apply_hires_propagated_binding(const TileMeta &source_meta, const TileMeta &target_meta)
{
	return should_alias_hires_tile_binding(source_meta, target_meta) ||
	       should_alias_hires_load_binding(source_meta, target_meta);
}
}

HiresReplacement::HiresReplacement(TileInfo (&tiles_)[Limits::MaxNumTiles])
	: tiles(tiles_),
	  hires_loader(hires_residency_status,
	               { [this](uint32_t slot) { evict_hires_slot(slot); },
	                 [this](uint32_t slot) { bind_hires_slot(slot); },
	                 [this](uint32_t slot) { drop_hires_slot(slot); } },
	               [this](uint32_t slot, HiresDecodedImage &decoded) { return upload_hires_slot(slot, decoded); },
	               detail::hires_worker_count(std::thread::hardware_concurrency()))
{
}

void HiresReplacement::init(Vulkan::Device *device_, bool descriptor_indexing)
{
	device = device_;
	shader_supported = descriptor_indexing;
	if (const char *env = getenv("PARALLEL_RDP_DISABLE_HIRES_SHADER"))
	{
		if (strtol(env, nullptr, 0) != 0)
		{
			LOGW("Disabling hi-res replacement shader path due to PARALLEL_RDP_DISABLE_HIRES_SHADER.\n");
			shader_supported = false;
		}
	}

	// Loads and evictions rewrite pool slots that no pending command buffer
	// reads while earlier frames still execute with the same set.
	if (shader_supported && !device->get_device_features().vk12_features.descriptorBindingUpdateUnusedWhilePending)
	{
		LOGW("Disabling hi-res replacement shader path: descriptorBindingUpdateUnusedWhilePending is unsupported.\n");
		shader_supported = false;
	}
}

void HiresReplacement::set_rdram(const uint8_t *host_rdram, size_t size)
{
	cpu_rdram = host_rdram;
	rdram_size = size;
}

bool HiresReplacement::attach(const ReplacementProvider *provider)
{
	if (detail::hires_provider_changed(replacement_provider, provider))
	{
		// Decode jobs read the outgoing provider; the caller may clear or
		// reload it as soon as this returns.
		hires_loader.reset(0, 0, hires_load_policy);
		// The drain left nothing reserved; a new provider starts a new count.
		hires_settle = {};
		// The command ring has submitted the outgoing batches. Retire the
		// entire pool and its images through Granite's frame context. No
		// descriptor is rewritten, so in-flight readers need no idle wait.
		hires_resources = {};
	}

	replacement_provider = provider;
	detail::reset_hires_tracking_state(
			replacement_tiles, tlut_shadow_valid, hires_lookup_total, hires_lookup_hits, hires_lookup_misses);
	// The GPU-visible half of each binding goes with it: a slot index from the
	// previous pool may lie past the next one, or name a different image.
	for (unsigned i = 0; i < Limits::MaxNumTiles; i++)
		clear_hires_tile_binding(i);
	memset(tlut_shadow, 0, sizeof(tlut_shadow));
	memset(tlut_tmem_shadow, 0, sizeof(tlut_tmem_shadow));
	hires_descriptor_sampled_resolutions = 0;
	hires_descriptor_sampled_family_singleton_resolutions = 0;
	hires_descriptor_sampled_ordered_surface_singleton_resolutions = 0;
	hires_descriptor_sampled_exact_selector_resolutions = 0;
	hires_descriptor_native_checksum_resolutions = 0;
	hires_descriptor_native_checksum_exact_resolutions = 0;
	hires_descriptor_native_checksum_identity_assisted_resolutions = 0;
	hires_descriptor_native_checksum_generic_fallback_resolutions = 0;
	hires_descriptor_compat_resolutions = 0;
	for (auto &memo : hires_strong_memo)
		memo = {};
	hires_strong_read_memo = {};
	for (auto &memo : hires_rect_read_memo)
		memo = {};
	hires_strong_draw_hits = 0;
	hires_compat_draw_time_hits = 0;
	hires_compat_draw_time_ci_attempts = 0;
	hires_compat_draw_time_ci_hits = 0;
	hires_jabo_lane_enabled = provider && provider->has_jabo_entries();
	hires_jabo_draw_hits = 0;
	hires_jabo_draw_misses = 0;
	hires_jabo_md5_computations = 0;
	hires_jabo_memo_hits = 0;
	hires_jabo_memo.clear();
	rule_counters = {};

	bool ready = true;
	if (provider)
	{
		// A constant guard keeps residency deterministic across hosts. Refuse
		// unsupported frontend configurations rather than shortening GPU retirement.
		ready = shader_supported && device->get_num_frame_contexts() + 1 <= detail::HiresRetirementFrames;
		if (ready)
		{
			assert(device->get_num_frame_contexts() + 1 <= detail::HiresRetirementFrames);
			// The bindless layout holds at most VULKAN_NUM_BINDINGS_BINDLESS_VARYING
			// images (clamped to the device limit in DescriptorSetAllocator).
			const auto limit = std::min<uint32_t>(
					device->get_device_features().vk12_props.maxDescriptorSetUpdateAfterBindSampledImages,
					Vulkan::VULKAN_NUM_BINDINGS_BINDLESS_VARYING);
			ready = init_hires_resources(detail::hires_slot_capacity(provider->entry_count(), limit));
		}
		if (!ready)
		{
			LOGW("Hi-res resources unavailable (descriptor pool or frame-context limit).\n");
			replacement_provider = nullptr;
		}
	}

	return ready;
}

void HiresReplacement::begin_frame()
{
	if (replacement_provider)
	{
		hires_frame++;
		hires_residency_status.load_ms_frame = 0;
		const uint64_t start = Util::get_current_time_nsecs();
		const auto settle = hires_settle.boundary(hires_loader.residency_policy().reserved_count != 0);
		hires_loader.pump(hires_frame, hires_upload_bytes_per_frame);
		submit_hires_uploads();
		account_hires_load_time(start);
		if (!settle.settled)
			hires_residency_status.unsettled_frames++;
		else if (settle.unsettled_run)
			LOGI("Hi-res loading settled: frame=%llu unsettled_frames=%llu.\n",
			     (unsigned long long)(hires_frame - 1), (unsigned long long)settle.unsettled_run);
	}
}

void HiresReplacement::account_hires_load_time(uint64_t start_ns)
{
	auto &status = hires_residency_status;
	const double elapsed = double(Util::get_current_time_nsecs() - start_ns) * 1e-6;
	status.load_ms_total += elapsed;
	status.load_ms_frame += elapsed;
	status.load_ms_max_frame = std::max(status.load_ms_max_frame, status.load_ms_frame);
}

void HiresReplacement::bind(Vulkan::CommandBuffer &cmd) const
{
	if (shader_supported && hires_resources.bindless_pool)
		cmd.set_bindless(3, hires_resources.bindless_pool->get_descriptor_set());
}

void HiresReplacement::set_gliden64_compat_crc(bool enable)
{
	hires_gliden64_compat_crc_enabled = enable;
	if (enable)
		LOGI("Hi-res GlideN64-compat RDRAM CRC fallback enabled.\n");
}

void HiresReplacement::set_dump_sink(HiresDumpSink *sink)
{
	if (sink == hires_dump_sink)
		return;
	hires_dump_sink = sink;
	hires_dumped_keys.clear();
	hires_dump_counters = {};
	// Without a provider the load tracking was kept without the overlap and
	// re-point clears before a sink, and only for the dump while one was set.
	// Start either side from the power-on state. With a provider attached the
	// sink only observes, so nothing else changes.
	if (!replacement_provider)
	{
		for (unsigned i = 0; i < Limits::MaxNumTiles; i++)
		{
			replacement_tiles[i] = {};
			hires_rdram_load_addr[i] = 0;
			hires_load_tile_source[i] = {};
			clear_hires_tile_binding(i);
		}
		hires_resident_loads.clear();
	}
}

void HiresReplacement::offer_hires_dump(const TileMeta &meta, const detail::HiresCompatView &view,
                                        uint64_t checksum64, StaticRasterizationFlags raster_flags)
{
	const detail::HiresDumpKey key = { checksum64, formatsize_key(meta.fmt, meta.size) };
	if (!hires_dump_sink || hires_dumped_keys.count(key))
		return;
	if (hires_dumped_keys.size() >= detail::HiresDumpMaxKeys)
	{
		hires_dump_counters.over_limit++;
		return;
	}
	// Keys that can never be dumped are remembered too, so they cost one
	// check per draw rather than a decode. No file name carries a zero
	// texture CRC (hires_dump_file_name).
	if (uint32_t(checksum64) == 0)
	{
		hires_dumped_keys.insert(key);
		hires_dump_counters.unnamed++;
		return;
	}
	if (uint64_t(view.width) * view.height > detail::HiresDumpMaxTexels)
	{
		hires_dumped_keys.insert(key);
		hires_dump_counters.oversized++;
		return;
	}
	const auto palette = ReplacementPalette::from_tmem(
		tlut_shadow_valid && (raster_flags & RASTERIZATION_TLUT_BIT) ? tlut_tmem_shadow : nullptr,
		sizeof(tlut_tmem_shadow), meta.size == TextureSize::Bpp4, meta.palette,
		(raster_flags & RASTERIZATION_TLUT_TYPE_BIT) != 0);
	HiresDumpTexture texture;
	texture.checksum64 = checksum64;
	texture.formatsize = key.formatsize;
	texture.width = view.width;
	texture.height = view.height;
	if (!detail::decode_hires_dump_rgba8(cpu_rdram, rdram_size, view, meta.fmt, meta.size,
	                                     palette.count ? &palette : nullptr, texture.rgba8))
	{
		// Not remembered: a CI texture may be drawn with a TLUT later.
		hires_dump_counters.unsupported++;
		return;
	}
	if (!hires_dump_sink->submit(texture))
	{
		hires_dump_counters.deferred++;
		return;
	}
	hires_dumped_keys.insert(key);
	hires_dump_counters.submitted++;
}

void HiresReplacement::set_filter(unsigned mode)
{
	if (mode > 2)
		mode = 1;
	hires_filter_mode = mode;
	LOGI("Hi-res replacement filter mode: %u (0=nearest, 1=bilinear, 2=trilinear).\n", mode);
}

// Worker side of a load: builds the mip chain. Colours the pack stores under
// transparent texels are kept for draws that never read texture alpha, except
// right beside visible texels (rdp_hires_edge_fill.hpp).
// Level 0 reuses the decoded payload; lower levels use the alpha-weighted
// area reduce (rdp_hires_mip_chain.hpp), so cutout mips stay halo-free and
// odd sizes keep their last row and column.
bool HiresReplacement::build_hires_decoded_image(ReplacementImage &replacement, unsigned skip, bool fill_edges,
                                                 HiresDecodedImage &decoded)
{
	decoded.width = replacement.meta.repl_w;
	decoded.height = replacement.meta.repl_h;
	if (replacement.rgba8.size() != size_t(decoded.width) * decoded.height * 4u || replacement.rgba8.empty())
		return false;

	decoded.levels.resize(1);
	decoded.levels[0] = std::move(replacement.rgba8);
	if (fill_edges)
		detail::fill_hidden_edge_colours(decoded.levels[0], decoded.width, decoded.height);
	detail::build_replacement_mip_chain(decoded.levels, decoded.width, decoded.height);
	if (skip >= decoded.levels.size())
		return false;
	decoded.levels.erase(decoded.levels.begin(), decoded.levels.begin() + skip);
	for (; skip; skip--)
	{
		decoded.width = detail::hires_mip_next_dim(decoded.width);
		decoded.height = detail::hires_mip_next_dim(decoded.height);
	}
	return true;
}

// Drawing-thread side of a load: the staging copy and the descriptor write.
//
// The copy is recorded, not submitted: a frame's uploads go out together
// (submit_hires_uploads). They use the queue that samples them, so the order
// of submissions and one barrier are all the synchronisation they need. A
// submission of its own per image, with semaphores to other queues, cost the
// drawing thread more than the copy.
bool HiresReplacement::upload_hires_slot(uint32_t slot, HiresDecodedImage &decoded)
{
	std::vector<Vulkan::ImageInitialData> initial(decoded.levels.size());
	unsigned level_w = decoded.width, level_h = decoded.height;
	for (size_t level = 0; level < decoded.levels.size(); level++)
	{
		initial[level].data = decoded.levels[level].data();
		initial[level].row_length = level_w;
		initial[level].image_height = level_h;
		level_w = std::max(level_w >> 1, 1u);
		level_h = std::max(level_h >> 1, 1u);
	}

	auto info = Vulkan::ImageCreateInfo::immutable_2d_image(decoded.width, decoded.height, VK_FORMAT_R8G8B8A8_UNORM, false);
	info.levels = unsigned(decoded.levels.size());
	info.usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	info.misc |= Vulkan::IMAGE_MISC_CONCURRENT_QUEUE_ASYNC_COMPUTE_BIT;
	info.initial_layout = VK_IMAGE_LAYOUT_UNDEFINED;
	const auto staging = device->create_image_staging_buffer(info, initial.data());
	auto image = staging.buffer ? device->create_image(info) : Vulkan::ImageHandle();
	if (!image)
		return false;
	if (!hires_upload_cmd)
		hires_upload_cmd = device->request_command_buffer(Vulkan::CommandBuffer::Type::AsyncCompute);
	hires_upload_cmd->image_barrier(*image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                                VK_PIPELINE_STAGE_NONE, 0,
	                                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
	hires_upload_cmd->copy_buffer_to_image(*image, *staging.buffer, staging.blits.size(), staging.blits.data());
	hires_upload_cmd->image_barrier(*image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	                                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
	                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
	hires_resources.bindless_pool->set_texture(slot, image->get_view());
	hires_resources.images[slot].image = std::move(image);
	return true;
}

// Before any draw that can sample the images is submitted.
void HiresReplacement::submit_hires_uploads()
{
	if (hires_upload_cmd)
		device->submit(hires_upload_cmd);
	hires_upload_cmd.reset();
}

void HiresReplacement::configure_loading()
{
	hires_load_policy = detail::parse_hires_load_policy(getenv("PARALLEL_RDP_HIRES_LOAD"), detail::HiresDefaultLoadPolicy);
	hires_upload_bytes_per_frame = detail::HiresUploadBytesPerFrame;
	if (const char *env = getenv("PARALLEL_RDP_HIRES_UPLOAD_BUDGET_MB"))
	{
		char *end = nullptr;
		const auto mb = strtoull(env, &end, 0);
		if (*env && *env != '-' && end && !*end && mb && mb <= UINT64_MAX / (1024 * 1024))
			hires_upload_bytes_per_frame = mb * 1024 * 1024;
	}
	LOGI("Hi-res loading: policy=%s upload_bytes_per_frame=%llu pending_bytes_cap=%llu.\n",
	     detail::hires_load_policy_name(hires_load_policy),
	     (unsigned long long)hires_upload_bytes_per_frame, (unsigned long long)detail::HiresPendingBytesCap);
}

void HiresReplacement::configure_gpu_budget(unsigned option_mb)
{
	const auto gpu = device->get_physical_device();
	uint32_t count = 0;
	vkEnumerateDeviceExtensionProperties(gpu, nullptr, &count, nullptr);
	std::vector<VkExtensionProperties> extensions(count);
	vkEnumerateDeviceExtensionProperties(gpu, nullptr, &count, extensions.data());
	hires_memory_budget_supported = std::any_of(extensions.begin(), extensions.end(), [](const VkExtensionProperties &ext) {
		return strcmp(ext.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0;
	});
	const auto &memory = device->get_memory_properties();
	uint64_t heap_size = 0;
	for (unsigned i = 0; i < memory.memoryHeapCount; i++)
		if ((memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && memory.memoryHeaps[i].size > heap_size)
		{
			hires_heap_index = i;
			heap_size = memory.memoryHeaps[i].size;
		}
	VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT };
	if (hires_memory_budget_supported)
	{
		VkPhysicalDeviceMemoryProperties2 props = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2 };
		props.pNext = &budget;
		vkGetPhysicalDeviceMemoryProperties2(gpu, &props);
	}
#if defined(__ANDROID__) || defined(ANDROID) || defined(IOS)
	const auto device_class = detail::HiresDeviceClass::Mobile;
#else
	const auto device_class = device->get_gpu_properties().deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ?
	                          detail::HiresDeviceClass::Discrete : detail::HiresDeviceClass::Shared;
#endif
	hires_residency_status = {};
	hires_residency_status.budget = detail::hires_default_budget(device_class, heap_size,
	                                                         hires_memory_budget_supported, budget.heapBudget[hires_heap_index]);
	const char *basis = hires_memory_budget_supported ? "heapBudget" : "heap size";
	if (option_mb)
	{
		hires_residency_status.budget = uint64_t(option_mb) * 1024 * 1024;
		basis = "core option";
	}
	if (const char *env = getenv("PARALLEL_RDP_HIRES_GPU_BUDGET_MB"))
	{
		char *end = nullptr;
		const auto mb = strtoull(env, &end, 0);
		if (*env && *env != '-' && end && !*end && mb <= UINT64_MAX / (1024 * 1024))
		{
			hires_residency_status.budget = mb * 1024 * 1024;
			basis = "environment";
		}
	}
	LOGI("Hi-res memory budget: bytes=%llu basis=%s device_class=%u heap_size=%llu heap_budget=%llu.\n",
	     (unsigned long long)hires_residency_status.budget, basis, unsigned(device_class),
	     (unsigned long long)heap_size, (unsigned long long)budget.heapBudget[hires_heap_index]);
}

void HiresReplacement::log_summary() const
{
	emit_hires_summary("", true);
}

void HiresReplacement::log_summary_periodic(uint64_t frame) const
{
	char label[48];
	std::snprintf(label, sizeof(label), " (periodic, frame=%llu)", static_cast<unsigned long long>(frame));
	emit_hires_summary(label, false);
}

CoverageHiresTotals HiresReplacement::coverage_totals() const
{
	CoverageHiresTotals totals;
	totals.attached = replacement_provider != nullptr;
	totals.load_lookups = hires_lookup_total;
	totals.load_hits = hires_lookup_hits;
	totals.load_misses = hires_lookup_misses;
	totals.draw_compat_hits = hires_compat_draw_time_hits;
	totals.draw_compat_ci_hits = hires_compat_draw_time_ci_hits;
	totals.draw_strong_hits = hires_strong_draw_hits;
	totals.draw_jabo_hits = hires_jabo_draw_hits;
	totals.draw_jabo_misses = hires_jabo_draw_misses;
	totals.texrect_snap_lifts = rule_counters.texrect_snap_lifts;
	totals.cutout_surface_draws = rule_counters.cutout_surface_draws;
	return totals;
}

// label is inserted between the line name and its colon. The final summary
// passes "" so its format stays byte-identical for existing log parsers.
// Periodic snapshots skip the sampled-duplicate diagnostics: those describe the
// loaded pack rather than runtime traffic, and parsers count them per line.
void HiresReplacement::emit_hires_summary(const char *label, bool include_duplicate_diagnostics) const
{
	if (!replacement_provider)
		return;

	VkPhysicalDeviceMemoryBudgetPropertiesEXT heap = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT };
	if (hires_memory_budget_supported)
	{
		VkPhysicalDeviceMemoryProperties2 props = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2 };
		props.pNext = &heap;
		vkGetPhysicalDeviceMemoryProperties2(device->get_physical_device(), &props);
	}
	const auto &r = hires_residency_status;
	const auto &residency = hires_loader.residency_policy();
	// resident_bytes includes reservations; `pending` counts them. Fields after
	// heap_budget were added with the loader's wait policies (ADR-0029);
	// unsettled_frames is always zero under sync.
	LOGI("Hi-res residency summary%s: mode=%s budget=%llu resident=%u resident_bytes=%llu high_water_bytes=%llu uploads=%llu upload_bytes=%llu evictions=%llu refused_saturated=%llu refused_too_large=%llu refused_no_slot=%llu decode_failures=%llu upload_failures=%llu load_ms_total=%.3f load_ms_max_frame=%.3f heap_usage=%llu heap_budget=%llu pending=%u refused_deferred=%llu pending_frames_max=%llu load_ms_worker=%.3f unsettled_frames=%llu wait_ms_total=%.3f wait_ms_max=%.3f reduced=%llu enlarged=%llu.\n",
	     label, detail::hires_load_policy_name(hires_loader.load_policy()),
	     (unsigned long long)r.budget, residency.resident_count,
	     (unsigned long long)residency.resident_bytes, (unsigned long long)r.high_water_bytes,
	     (unsigned long long)r.uploads, (unsigned long long)r.upload_bytes, (unsigned long long)r.evictions,
	     (unsigned long long)r.refused_saturated, (unsigned long long)r.refused_too_large, (unsigned long long)r.refused_no_slot,
	     (unsigned long long)r.decode_failures, (unsigned long long)r.upload_failures,
	     r.load_ms_total, r.load_ms_max_frame,
	     (unsigned long long)heap.heapUsage[hires_heap_index], (unsigned long long)heap.heapBudget[hires_heap_index],
	     residency.reserved_count, (unsigned long long)r.refused_deferred,
	     (unsigned long long)r.pending_frames_max, r.load_ms_worker, (unsigned long long)r.unsettled_frames,
	     r.wait_ms_total, r.wait_ms_max, (unsigned long long)r.reduced,
	     (unsigned long long)r.enlarged);
	uint64_t strong_computations = 0, strong_memo_hits = 0;
	const auto add_strong = [&](const detail::HiresStrongHashMemo &memo) {
		strong_computations += memo.computations;
		strong_memo_hits += memo.hits;
	};
	for (const auto &memo : hires_strong_memo)
		add_strong(memo);
	add_strong(hires_strong_read_memo);
	LOGI("Hi-res strong-hash summary%s: draw_hits=%llu computations=%llu memo_hits=%llu.\n",
	     label, static_cast<unsigned long long>(hires_strong_draw_hits),
	     static_cast<unsigned long long>(strong_computations), static_cast<unsigned long long>(strong_memo_hits));
	ReplacementProviderStats provider_stats = replacement_provider->get_stats();
	LOGI("Hi-res keying summary%s: lookups=%llu hits=%llu misses=%llu compat_draw_hits=%llu compat_draw_ci_hits=%llu compat_draw_ci_attempts=%llu provider=on entries=%u native_sampled=%u compat=%u sampled_index=%u sampled_dupe_keys=%u sampled_dupe_entries=%u sampled_families=%u sources(phrb=%u) descriptor_paths(sampled=%llu native_checksum=%llu compat=%llu) sampled_detail(family_singleton=%llu ordered_surface_singleton=%llu exact_selector=%llu).\n",
	     label,
	     static_cast<unsigned long long>(hires_lookup_total),
	     static_cast<unsigned long long>(hires_lookup_hits),
	     static_cast<unsigned long long>(hires_lookup_misses),
	     static_cast<unsigned long long>(hires_compat_draw_time_hits),
	     static_cast<unsigned long long>(hires_compat_draw_time_ci_hits),
	     static_cast<unsigned long long>(hires_compat_draw_time_ci_attempts),
	     provider_stats.entry_count,
	     provider_stats.native_sampled_entry_count,
	     provider_stats.compat_entry_count,
	     provider_stats.sampled_index_count,
	     provider_stats.sampled_duplicate_key_count,
	     provider_stats.sampled_duplicate_entry_count,
	     provider_stats.sampled_family_count,
	     provider_stats.source_phrb_entry_count,
	     static_cast<unsigned long long>(hires_descriptor_sampled_resolutions),
	     static_cast<unsigned long long>(hires_descriptor_native_checksum_resolutions),
	     static_cast<unsigned long long>(hires_descriptor_compat_resolutions),
	     static_cast<unsigned long long>(hires_descriptor_sampled_family_singleton_resolutions),
	     static_cast<unsigned long long>(hires_descriptor_sampled_ordered_surface_singleton_resolutions),
	     static_cast<unsigned long long>(hires_descriptor_sampled_exact_selector_resolutions));
	LOGI("Hi-res native checksum detail%s: exact=%llu identity_assisted=%llu generic_fallback=%llu.\n",
	     label,
	     static_cast<unsigned long long>(hires_descriptor_native_checksum_exact_resolutions),
	     static_cast<unsigned long long>(hires_descriptor_native_checksum_identity_assisted_resolutions),
	     static_cast<unsigned long long>(hires_descriptor_native_checksum_generic_fallback_resolutions));
	// Machine-readable: every key, always, in this order. Parsed by
	// tools/regression/run_scenarios.py into a result record's hires.rules.
	const auto &c = rule_counters;
	const auto u = [](uint64_t value) { return static_cast<unsigned long long>(value); };
	LOGI("Hi-res rule counters%s: alpha_kill_draws=%llu "
	     "jabo_intensity_alpha_textures=%llu ci8_as_ci4_hits=%llu formatsize_mismatch_drops=%llu "
	     "view_exceeds_key_draws=%llu stale_binding_drops=%llu overlap_binding_drops=%llu "
	     "overlap_origin_drops=%llu tlut_image_base_loads=%llu texrect_snap_lifts=%llu "
	     "texrect_bottom_round_ups=%llu texrect_bottom_round_ups_unsnapped=%llu cutout_surface_draws=%llu "
	     "strong_crc_draw_hits=%llu load_origin_recoveries=%llu sampled_duplicate_reordered_keys=%llu "
	     "compat_lookups_unkeyed=%llu compat_lookups_after_miss=%llu compat_lookups_rekey=%llu "
	     "compat_rekey_confirmed=%llu compat_gate_skipped_misses=%llu compat_ci_live_palette_textures=%llu "
	     "repoint_origin_adoptions=%llu source_layout_retires=%llu compat_wildcard_hits=%llu stale_palette_retires=%llu "
	     "picture_draws=%llu texrect_filtered_placements=%llu compat_read_size_lookups=%llu compat_read_size_hits=%llu "
	     "compat_read_size_known_misses=%llu.\n",
	     label, u(c.alpha_kill_draws),
	     u(provider_stats.jabo_intensity_alpha_textures), u(c.ci8_as_ci4_hits), u(c.formatsize_mismatch_drops),
	     u(c.view_exceeds_key_draws), u(c.stale_binding_drops), u(c.overlap_binding_drops),
	     u(c.overlap_origin_drops), u(c.tlut_image_base_loads), u(c.texrect_snap_lifts),
	     u(c.texrect_bottom_round_ups), u(c.texrect_bottom_round_ups_unsnapped), u(c.cutout_surface_draws),
	     u(hires_strong_draw_hits), u(c.load_origin_recoveries), u(provider_stats.sampled_duplicate_reordered_keys),
	     u(c.compat_lookups_unkeyed), u(c.compat_lookups_after_miss), u(c.compat_lookups_rekey),
	     u(c.compat_rekey_confirmed), u(c.compat_gate_skipped_misses), u(provider_stats.compat_ci_live_palette_textures),
	     u(c.repoint_origin_adoptions), u(c.source_layout_retires), u(c.compat_wildcard_hits), u(c.stale_palette_retires),
	     u(c.picture_draws), u(c.texrect_filtered_placements), u(c.compat_read_size_lookups), u(c.compat_read_size_hits),
	     u(c.compat_read_size_known_misses));
	if (hires_jabo_lane_enabled)
		LOGI("Hi-res Jabo summary%s: entries=%u hits=%llu misses=%llu md5=%llu memo_hits=%llu.\n",
		     label,
		     provider_stats.jabo_entry_count,
		     static_cast<unsigned long long>(hires_jabo_draw_hits),
		     static_cast<unsigned long long>(hires_jabo_draw_misses),
		     static_cast<unsigned long long>(hires_jabo_md5_computations),
		     static_cast<unsigned long long>(hires_jabo_memo_hits));
	if (!include_duplicate_diagnostics)
		return;
	for (const auto &diag : replacement_provider->get_sampled_duplicate_diagnostics(10))
	{
		LOGI("Hi-res sampled duplicate: sampled_fmt=%u sampled_siz=%u tex_offset=%u stride=%u wh=%ux%u sampled_low32=%08x palette_crc=%08x fs=%u selector=%016llx total_entries=%u duplicate_entries=%u active_checksum=%016llx repl=%ux%u policy=%s replacement_id=%s sampled_object=%s source=%s.\n",
		     diag.sampled_fmt,
		     diag.sampled_siz,
		     diag.sampled_tex_offset,
		     diag.sampled_stride,
		     diag.sampled_width,
		     diag.sampled_height,
		     diag.sampled_low32,
		     diag.sampled_palette_crc,
		     diag.formatsize,
		     static_cast<unsigned long long>(diag.selector_checksum64),
		     diag.total_entry_count,
		     diag.duplicate_entry_count,
		     static_cast<unsigned long long>(diag.active_checksum64),
		     diag.active_repl_w,
		     diag.active_repl_h,
		     diag.active_policy_key.empty() ? "<none>" : diag.active_policy_key.c_str(),
		     diag.active_replacement_id.empty() ? "<none>" : diag.active_replacement_id.c_str(),
		     diag.active_sampled_object_id.empty() ? "<none>" : diag.active_sampled_object_id.c_str(),
		     diag.active_source_path.empty() ? "<none>" : diag.active_source_path.c_str());
	}
}

void HiresReplacement::tile_set(unsigned tile, const TileMeta &meta)
{
	texture_loads.tile_set(tile, tiles, meta.offset);
	// A tile re-pointed to a different TMEM offset must not keep serving a
	// replacement keyed against its old window, nor let the draw-time
	// compat lane CRC the old window's RDRAM address under the new
	// descriptor. Only the offset is a re-point: the load path binds the
	// render tile before its SetTile arrives (offset-equality propagation
	// against the stale meta), so stride/fmt/palette deltas here are the
	// NEW texture's own descriptor and the binding must survive them.
	// Hi-res-only state.
	if (keying_active() && tiles[tile].meta.offset != meta.offset)
	{
		replacement_tiles[tile] = {};
		clear_hires_tile_binding(tile);
		// The old load address describes the old window; adopt the address
		// of a load already resident at the new offset if one is tracked
		// (GlideN64's loadInfo is per-TMEM-address and survives re-points),
		// else zero so the compat lane cannot CRC the wrong RDRAM region. A
		// tile without an address adopts too: it may come back from an offset
		// inside a load, where none is tracked, to one loaded meanwhile.
		hires_rdram_load_addr[tile] = 0;
		hires_load_tile_source[tile] = {};
		for (unsigned other = 0; other < Limits::MaxNumTiles; other++)
		{
			if (other != tile && tiles[other].meta.offset == meta.offset &&
			    hires_rdram_load_addr[other] != 0)
			{
				hires_rdram_load_addr[tile] = hires_rdram_load_addr[other];
				hires_load_tile_source[tile] = hires_load_tile_source[other];
				rule_counters.repoint_origin_adoptions++;
				break;
			}
		}
		if (hires_rdram_load_addr[tile] == 0)
		{
			if (const auto *load = hires_resident_loads.find(meta.offset))
			{
				hires_rdram_load_addr[tile] = load->address;
				hires_load_tile_source[tile] = load->source;
				rule_counters.repoint_origin_adoptions++;
			}
		}
	}
}

void HiresReplacement::tmem_load_begin(unsigned tile)
{
	texture_loads.load_begin(tiles, tiles[tile & (Limits::MaxNumTiles - 1)].meta.offset);
	for (unsigned i = 0; i < Limits::MaxNumTiles; i++)
	{
		if (should_alias_hires_load_binding(tiles[tile & (Limits::MaxNumTiles - 1)].meta, tiles[i].meta))
		{
			replacement_tiles[i] = {};
			clear_hires_tile_binding(i);
		}
	}
}

HiresReplacement::ReplacementTileState HiresReplacement::key_texture_load(const TileMeta &meta, const LoadTileInfo &info,
                                                                       int32_t rdram_pitch)
{
	detail::TextureLoad load;
	load.info = info;
	const uint32_t key_width_pixels = load.width(), key_height_pixels = load.height();
	const uint32_t row_stride_bytes = uint32_t(rdram_pitch) << (unsigned(info.size) - 1);
	const uint32_t src_base_addr = load.source_address();

	before_host_read_rows(src_base_addr, key_width_pixels, key_height_pixels, info.size, row_stride_bytes);
	uint32_t texture_crc = rice_crc32_wrapped(cpu_rdram, rdram_size, src_base_addr,
	                                          key_width_pixels, key_height_pixels,
	                                          uint32_t(info.size), row_stride_bytes);
	uint32_t palette_crc = 0, palette_entries = 0;

	if (meta.fmt == TextureFormat::CI)
	{
		palette_entries = detail::compute_hires_ci_palette_entry_count(
				meta.size, cpu_rdram, rdram_size, src_base_addr,
				key_width_pixels, key_height_pixels, row_stride_bytes);
		palette_crc = detail::compute_hires_ci_palette_crc_for_entries(
				ci4_palette_keys(), meta.size, meta.palette, tlut_shadow, sizeof(tlut_shadow),
				tlut_shadow_valid, palette_entries);
	}

	const uint64_t checksum64 = detail::compose_hires_checksum64(texture_crc, palette_crc);
	uint64_t resolved_checksum64 = checksum64;
	uint64_t resolved_selector_checksum64 = 0;
	const uint16_t formatsize = formatsize_key(meta.fmt, meta.size);
	ReplacementMeta repl_meta = {};
	bool ci4_reinterpreted = false;
	ReplacementResolution resolution = {};
	bool hit = replacement_provider->resolve_upload_candidate(
		formatsize,
		uint32_t(meta.fmt),
		uint32_t(meta.size),
		meta.offset,
		row_stride_bytes,
		key_width_pixels,
		key_height_pixels,
		texture_crc,
		palette_crc,
		0,
		&resolution);
	if (hit)
	{
		repl_meta = resolution.meta;
		repl_meta.orig_w = key_width_pixels;
		repl_meta.orig_h = key_height_pixels;
		resolved_checksum64 = resolution.resolved_checksum64;
		resolved_selector_checksum64 = resolution.resolved_selector_checksum64;
	}
	// GlideN64 keys a CI texture in rendering-tile terms even when the
	// LoadTile descriptor is wider (Textures.cpp _loadHiresTexture:
	// width <<= info.size - _pTexture->size, palette bank and cimax from
	// the rendering tile's size). PM64 loads CI4 sprite sheets through
	// CI8-sized load tiles, so the as-loaded key hashes the palette with
	// CI8 extent over a 16-entry TLUT and can never match the pack.
	// Re-key the same load extent as CI4 texels with the 16-entry bank
	// palette and probe again; the texel CRC is byte-extent invariant.
	uint64_t lookup_checksum64 = checksum64;
	uint16_t lookup_formatsize = formatsize;
	uint32_t lookup_key_w = key_width_pixels;
	uint32_t lookup_key_h = key_height_pixels;
	if (!hit && meta.fmt == TextureFormat::CI && meta.size == TextureSize::Bpp8 && tlut_shadow_valid)
	{
		const uint32_t ci4_width = key_width_pixels * 2;
		const uint32_t ci4_entries = detail::compute_hires_ci_palette_entry_count(
				TextureSize::Bpp4,
				cpu_rdram,
				rdram_size,
				src_base_addr,
				ci4_width,
				key_height_pixels,
				row_stride_bytes);
		const uint32_t ci4_palette_crc = detail::compute_hires_ci_palette_crc_for_entries(
				ci4_palette_keys(), TextureSize::Bpp4,
				detail::hires_ci4_lookup_palette(meta.size, meta.palette),
				tlut_shadow,
				sizeof(tlut_shadow),
				tlut_shadow_valid,
				ci4_entries);
		const uint16_t ci4_formatsize = formatsize_key(TextureFormat::CI, TextureSize::Bpp4);
		ReplacementResolution ci4_resolution = {};
		if (ci4_palette_crc != 0 &&
		    replacement_provider->resolve_upload_candidate(
				ci4_formatsize,
				uint32_t(TextureFormat::CI),
				uint32_t(TextureSize::Bpp4),
				meta.offset,
				row_stride_bytes,
				ci4_width,
				key_height_pixels,
				texture_crc,
				ci4_palette_crc,
				0,
				&ci4_resolution))
		{
			ReplacementMeta ci4_meta = ci4_resolution.meta;
			ci4_meta.orig_w = ci4_width;
			ci4_meta.orig_h = key_height_pixels;
			hit = true;
			resolution = ci4_resolution;
			repl_meta = ci4_meta;
			resolved_checksum64 = ci4_resolution.resolved_checksum64;
			resolved_selector_checksum64 = ci4_resolution.resolved_selector_checksum64;
			ci4_reinterpreted = true;
			lookup_checksum64 = detail::compose_hires_checksum64(texture_crc, ci4_palette_crc);
			lookup_formatsize = ci4_formatsize;
			palette_entries = ci4_entries;
			lookup_key_w = ci4_width;
			lookup_key_h = key_height_pixels;
		}
	}
	// Residency cannot influence which candidate or selector wins.
	if (hit)
	{
		hit = resolve_hires_provider_resolution_descriptor(
			resolution,
			lookup_formatsize,
			lookup_key_w,
			lookup_key_h,
			repl_meta,
			&resolved_selector_checksum64);
		if (hit && ci4_reinterpreted)
			rule_counters.ci8_as_ci4_hits++;
		// Summary counters; a CI8-as-CI4 hit is not attributed to a sampled kind.
		if (hit && !ci4_reinterpreted)
		{
			if (resolution.kind == ReplacementResolutionKind::SampledFamilySingleton)
			{
				if (resolution.ordered_surface_singleton)
					hires_descriptor_sampled_ordered_surface_singleton_resolutions++;
				else
					hires_descriptor_sampled_family_singleton_resolutions++;
			}
			else if (resolution.kind == ReplacementResolutionKind::SampledExactSelector)
				hires_descriptor_sampled_exact_selector_resolutions++;
		}
	}
	ReplacementTileState repl_state;
	detail::write_hires_lookup_tile_state(
			repl_state,
			hit,
			resolved_checksum64,
			lookup_checksum64,
			resolved_selector_checksum64,
			lookup_formatsize,
			lookup_key_w,
			lookup_key_h);
	repl_state.jabo_source_hash = 0;
	repl_state.repl_w = static_cast<uint16_t>(repl_meta.repl_w);
	repl_state.repl_h = static_cast<uint16_t>(repl_meta.repl_h);
	repl_state.vk_image_index = repl_meta.vk_image_index;
	repl_state.keyed_rdram_addr = info.tex_addr;
	repl_state.source_layout_binding = false;
	repl_state.palette_entries = uint16_t(palette_entries);
	repl_state.tlut_serial = tlut_serial;
	repl_state.ci4_palette = detail::make_hires_ci4_palette_binding(
		lookup_formatsize, detail::hires_ci4_lookup_palette(meta.size, meta.palette));
	return repl_state;
}

detail::HiresLoadTileSource HiresReplacement::load_tile_source(const detail::TextureLoad &load) const
{
	detail::HiresLoadTileSource source;
	if (compat_keying_active() &&
	    detail::hires_load_tile_source_supported(load.info.mode == UploadMode::Tile, load.info.size, load.size, load.row_offset))
	{
		source.address = load.source_address();
		source.image_width = load.info.tex_width;
		source.row_stride = load.row_bytes();
		source.tmem_stride = load.stride;
		source.format = load.fmt;
		source.size = load.size;
		source.valid = true;
	}
	return source;
}

void HiresReplacement::tmem_load(unsigned tile, const LoadTileInfo &info, uint32_t tmem_offset,
                                 int32_t tmem_address, int32_t rdram_pitch)
{
	auto &meta = tiles[tile].meta;
	detail::TextureLoad load;
	load.info = info;
	load.offset = meta.offset;
	load.stride = meta.stride;
	load.fmt = meta.fmt;
	load.size = meta.size;
	load.palette = meta.palette;
	load.row_offset = tmem_offset;
	load.rdram_pitch = uint32_t(rdram_pitch);
	texture_loads.loaded(tile & (Limits::MaxNumTiles - 1), tiles, load);

	uint32_t key_width_pixels = 0;
	uint32_t key_height_pixels = 0;
	uint32_t key_start_x = 0;
	uint32_t key_start_y = 0;
	if (info.mode == UploadMode::Block)
	{
		key_width_pixels = (info.shi - info.slo + 1) & 0xfff;
		key_height_pixels = 1;
		key_start_x = info.slo;
		key_start_y = info.tlo;
	}
	else
	{
		key_width_pixels = (((info.shi >> 2) - (info.slo >> 2)) + 1) & 0xfff;
		key_height_pixels = ((info.thi >> 2) - (info.tlo >> 2)) + 1;
		key_start_x = info.slo >> 2;
		key_start_y = info.tlo >> 2;
	}

	const bool rdram_view_ok = detail::hires_rdram_view_valid(cpu_rdram, rdram_size);
	const bool is_tlut_mode = info.mode == UploadMode::TLUT;
	if (rdram_view_ok)
	{
		const uint32_t bpp_bytes = 1u << (unsigned(info.size) - 1);
		const uint32_t row_stride_bytes = rdram_pitch * bpp_bytes;
		const uint32_t src_base_addr = info.tex_addr + ((info.tex_width * key_start_y + key_start_x) << (unsigned(info.size) - 1));

		// Persist RDRAM load address for draw-time GlideN64-compat CRC computation.
		// Propagate to all tiles sharing the same TMEM offset, since the load tile
		// (e.g. tile 7) and render tile (e.g. tile 0) are typically different but
		// point to the same TMEM region.
		{
			const uint32_t load_tmem_offset = meta.offset;
			const detail::HiresLoadTileSource source = load_tile_source(load);
			hires_rdram_load_addr[tile & (Limits::MaxNumTiles - 1)] = info.tex_addr;
			hires_load_tile_source[tile & (Limits::MaxNumTiles - 1)] = source;
			hires_rect_read_memo[tile & (Limits::MaxNumTiles - 1)] = {};
			for (unsigned alias = 0; alias < Limits::MaxNumTiles; alias++)
			{
				if (alias == (tile & (Limits::MaxNumTiles - 1)))
					continue;
				if (tiles[alias].meta.offset == load_tmem_offset)
				{
					hires_rdram_load_addr[alias] = info.tex_addr;
					hires_load_tile_source[alias] = source;
					hires_rect_read_memo[alias] = {};
				}
			}
		}

		// The pre-upload clear invalidates bindings only on exact TMEM-offset
		// equality; a load whose write span covers a tile bound at a different
		// offset leaves that binding describing overwritten texels (the other
		// half of the kkj_13 stale-flame hole). Clear by byte-span overlap,
		// conservatively over-approximating both spans with row-stride
		// extents (over-clearing only costs a re-key on the next load).
		// LoadTlut quadricates each 16-bit entry across a full 8-byte TMEM
		// word, so its write span is 4x the source bytes. Spans are clamped
		// to the 4KB TMEM window and a wrapping load is tested as its two
		// segments.
		if (keying_active())
		{
			const uint32_t tmem_bytes = 0x1000;
			const uint32_t load_row_bytes = detail::compute_hires_texture_row_bytes(key_width_pixels, info.size);
			const uint32_t load_begin = uint32_t(std::max<int32_t>(tmem_address, 0)) & (tmem_bytes - 1);
			uint32_t load_bytes = key_height_pixels > 0 ?
				(key_height_pixels - 1) * meta.stride + load_row_bytes : load_row_bytes;
			if (is_tlut_mode)
				load_bytes = std::max<uint32_t>(load_bytes, key_width_pixels * key_height_pixels * bpp_bytes * 4u);
			load_bytes = std::min<uint32_t>(std::max<uint32_t>(load_bytes, 8u), tmem_bytes);
			hires_resident_loads.overwrite(load_begin, load_bytes, tmem_bytes);
			// 32-bit texels are split between the two halves of TMEM, which one
			// span does not describe: such a load only ends others.
			if (meta.size == TextureSize::Bpp32 || info.size == TextureSize::Bpp32)
				hires_resident_loads.overwrite(load_begin ^ (tmem_bytes / 2), load_bytes, tmem_bytes);
			else if (!is_tlut_mode && load_begin == meta.offset)
				hires_resident_loads.add(load_begin, load_bytes, info.tex_addr, hires_load_tile_source[tile & (Limits::MaxNumTiles - 1)]);
			for (unsigned i = 0; i < Limits::MaxNumTiles; i++)
			{
				if (i == (tile & (Limits::MaxNumTiles - 1)))
					continue;
				if (!replacement_tiles[i].valid && !replacement_tiles[i].hit && hires_rdram_load_addr[i] == 0)
					continue;
				const auto &t_meta = tiles[i].meta;
				if (t_meta.offset == meta.offset)
					continue; // handled by the pre-upload equality clear
				uint32_t t_rows = 1;
				uint32_t t_w = 0, t_h = 0;
				if (compute_hires_gliden64_display_dims(t_meta, tiles[i].size, t_w, t_h) && t_h > 0)
					t_rows = t_h;
				const uint32_t t_begin = t_meta.offset & (tmem_bytes - 1);
				const uint32_t t_bytes = std::min<uint32_t>(
						std::max<uint32_t>(t_rows * std::max<uint32_t>(t_meta.stride, 8u), 8u), tmem_bytes);
				// Wrap-aware overlap: split each span at the 4KB boundary.

				if (detail::hires_tmem_spans_overlap(load_begin, load_bytes, t_begin, t_bytes, tmem_bytes))
				{
					if (replacement_tiles[i].hit)
						rule_counters.overlap_binding_drops++;
					else if (hires_rdram_load_addr[i] != 0)
						rule_counters.overlap_origin_drops++;
					replacement_tiles[i] = {};
					clear_hires_tile_binding(i);
					// The tile's tracked load no longer describes its TMEM
					// window either; leaving it would let the draw-time
					// compat lane re-CRC the untouched RDRAM at the old
					// address and re-mint the binding this clear just
					// dropped (and set_tile adoption would spread it).
					hires_rdram_load_addr[i] = 0;
					hires_load_tile_source[i] = {};
				}
			}
		}
		else
			hires_resident_loads.clear();

		if (detail::should_update_tlut_shadow(rdram_view_ok, is_tlut_mode))
		{
			const uint32_t bytes = key_width_pixels * key_height_pixels * bpp_bytes;
			const uint32_t tlut_region_base = 256u << 3;
			uint32_t max_copy = 0;
			uint32_t tlut_shadow_offset = 0;

			if (tmem_address >= int32_t(tlut_region_base))
			{
				const uint32_t palette_entry_base = uint32_t(tmem_address - int32_t(tlut_region_base)) >> 3;
				tlut_shadow_offset = palette_entry_base << 1;
				if (!tlut_shadow_valid)
				{
					memset(tlut_shadow, 0, sizeof(tlut_shadow));
					memset(tlut_tmem_shadow, 0, sizeof(tlut_tmem_shadow));
				}
				if (tlut_shadow_offset < sizeof(tlut_shadow))
					max_copy = std::min<uint32_t>(bytes, uint32_t(sizeof(tlut_shadow)) - tlut_shadow_offset);

				before_host_read(src_base_addr & ~7u, bytes + 8);
				const uint32_t tlut_entry_count = bytes >> 1;
				for (uint32_t entry = 0; entry < tlut_entry_count; entry++)
				{
					const uint32_t tmem_entry = palette_entry_base + entry;
					const uint32_t tmem_byte_offset = tmem_entry * 8u;
					if (tmem_byte_offset + 8u > sizeof(tlut_tmem_shadow))
						break;

					const uint16_t word = emulate_load_tlut_entry_word(cpu_rdram, rdram_size, src_base_addr + entry * 2u);
					tlut_tmem_shadow[tmem_byte_offset + 0] = uint8_t(word & 0xff);
					tlut_tmem_shadow[tmem_byte_offset + 1] = uint8_t(word >> 8);
					memset(tlut_tmem_shadow + tmem_byte_offset + 2, 0, 6);
				}
			}

			// GlideN64 fills its keying palette (gDP.TexFilterPalette) from the texture
			// image base address, ignoring the load tile's uls/ult offset; the pack keys
			// were generated against that convention, so the keying shadow must match it.
			// The TMEM mirror above keeps the offset address (real LoadTlut semantics).
			before_host_read(info.tex_addr, max_copy);
			bool palette_changed = false;
			for (uint32_t i = 0; i < max_copy; i++)
			{
				const uint8_t value = wrapped_read_u8(cpu_rdram, rdram_size, info.tex_addr + i);
				uint8_t &shadow = tlut_shadow[tlut_shadow_offset + i];
				palette_changed = palette_changed || shadow != value;
				shadow = value;
			}
			tlut_serial += palette_changed || (!tlut_shadow_valid && max_copy > 0);
			tlut_shadow_valid = tlut_shadow_valid || (max_copy > 0);
			if (replacement_provider && max_copy > 0 && src_base_addr != info.tex_addr)
				rule_counters.tlut_image_base_loads++;

		}
		else if (detail::should_run_hires_lookup(
		             rdram_view_ok,
		             replacement_provider != nullptr,
		             is_tlut_mode,
		             key_width_pixels,
		             key_height_pixels))
		{
			auto &repl_state = replacement_tiles[tile & (Limits::MaxNumTiles - 1)];
			repl_state = key_texture_load(meta, info, rdram_pitch);
			apply_hires_tile_binding(tile & (Limits::MaxNumTiles - 1), repl_state);
			for (unsigned alias_tile = 0; alias_tile < Limits::MaxNumTiles; alias_tile++)
			{
				if (alias_tile == (tile & (Limits::MaxNumTiles - 1)))
					continue;
				if (!should_apply_hires_propagated_binding(
						    tiles[tile & (Limits::MaxNumTiles - 1)].meta,
						    tiles[alias_tile].meta))
					continue;
				replacement_tiles[alias_tile] = repl_state;
				apply_hires_tile_binding(alias_tile, replacement_tiles[alias_tile]);
			}

			hires_lookup_total++;
			if (repl_state.hit)
				hires_lookup_hits++;
			else
				hires_lookup_misses++;
		}
	}
}

HiresReplacement::PictureImage HiresReplacement::picture_image(const detail::HiresPictureCopy::Picture &picture)
{
	const uint16_t formatsize = formatsize_key(TextureFormat::RGBA, TextureSize::Bpp16);
	ReplacementMeta meta = {};
	if (!replaces_pictures() || !replacement_provider->lookup(picture.checksum, formatsize, &meta) ||
	    !resolve_hires_compat_replacement_descriptor(picture.checksum, formatsize, meta) ||
	    !detail::hires_descriptor_index_valid(meta.vk_image_index) || !meta.repl_w || !meta.repl_h)
		return {};

	const uint32_t slot = meta.vk_image_index;
	hires_loader.touch(slot, hires_frame);
	if (!hires_loader.resident(slot) || !hires_resources.images[slot].image)
		return {};

	rule_counters.picture_draws++;
	PictureImage image;
	image.view = &hires_resources.images[slot].image->get_view();
	image.width = meta.repl_w;
	image.height = meta.repl_h;
	return image;
}

// The packages' keys for one view of a tile's load, in GLideN64's order: the Rice
// key, a record that names only a part of it, then the strong hash.
// Jabo packages key by MD5 instead; try them only after the Rice key misses.
bool HiresReplacement::resolve_hires_draw_key(const TileMeta &meta, const detail::HiresCompatView &view,
                                              uint64_t checksum64, bool tlut_ia16, detail::HiresStrongHashMemo &strong_memo,
                                              HiresDrawKey &key)
{
	key = {};
	key.checksum64 = checksum64;
	const uint16_t formatsize = formatsize_key(meta.fmt, meta.size);
	const auto resolve = [&](uint64_t candidate) {
		return replacement_provider->resolve_upload_candidate(
			formatsize, uint32_t(meta.fmt), uint32_t(meta.size), meta.offset, meta.stride,
			0, 0, uint32_t(candidate), uint32_t(candidate >> 32), 0, &key.resolution);
	};
	const auto resolve_wildcard = [&](uint64_t candidate) {
		const bool found = replacement_provider->resolve_wildcard_candidate(candidate, formatsize, &key.resolution);
		rule_counters.compat_wildcard_hits += found;
		return found;
	};
	if ((checksum64 != 0 && resolve(checksum64)) || resolve_wildcard(checksum64))
		return true;

	size_t texture_bytes = 0;
	if (detail::pack_hires_strong_source(cpu_rdram, rdram_size, view, meta.fmt, meta.size,
	                                     tlut_shadow_valid ? tlut_shadow : nullptr, meta.palette,
	                                     hires_strong_scratch, texture_bytes))
	{
		const uint64_t strong = strong_memo.resolve(checksum64, hires_strong_scratch, texture_bytes);
		key.strong = resolve(strong) || resolve_wildcard(strong);
		if (key.strong)
		{
			key.checksum64 = strong;
			return true;
		}
	}
	key.jabo = hires_jabo_lane_enabled &&
	    resolve_hires_jabo_draw_candidate(meta, view, checksum64, tlut_ia16, &key.resolution, &key.jabo_source_hash);
	return key.jabo;
}

HiresDrawBinding HiresReplacement::prepare_draw(uint32_t tile, StaticRasterizationFlags raster_flags,
                                                const DepthBlendState &depth_blend, const detail::HiresRectRead &rect_read)
{
	const bool uses_texel0 = (raster_flags & RASTERIZATION_USES_TEXEL0_BIT) != 0;
	const bool uses_texel1 = (raster_flags & RASTERIZATION_USES_TEXEL1_BIT) != 0 ||
	                         (raster_flags & (RASTERIZATION_USES_PIPELINED_TEXEL1_BIT | RASTERIZATION_MULTI_CYCLE_BIT)) ==
	                         RASTERIZATION_USES_PIPELINED_TEXEL1_BIT;
	const unsigned base_tile = tile & 7u;
	const unsigned texel1_tile = (base_tile + 1u) & 7u;
	// Equal-offset load propagation preserves a pending render descriptor.
	// Once sampled, however, each CI4 tile must use the palette bank that
	// actually produced its replacement lookup, including the TEXEL1 peer.
	const unsigned sampled_tiles[2] = { base_tile, texel1_tile };
	const bool sampled_slots[2] = {
		uses_texel0 || (raster_flags & RASTERIZATION_COPY_BIT) != 0,
		uses_texel1 || (raster_flags & RASTERIZATION_TEX_LOD_ENABLE_BIT) != 0
	};
	if (keying_active())
	{
		for (unsigned slot = 0; slot < 2; slot++)
		{
			const unsigned t = sampled_tiles[slot];
			const auto &meta = tiles[t].meta;
			if (sampled_slots[slot] && hires_rdram_load_addr[t] == 0)
			{
				// Only final, matching draw views can recover a missing origin.
				// Overlapped writes retire address-only peers in the load path.
				detail::HiresLoadOrigin views[Limits::MaxNumTiles] = {};
				for (unsigned peer = 0; peer < Limits::MaxNumTiles; peer++)
				{
					const auto &peer_meta = tiles[peer].meta;
					auto &view = views[peer];
					view.format = peer_meta.fmt;
					view.size = peer_meta.size;
					view.offset = peer_meta.offset;
					view.stride = peer_meta.stride;
					compute_hires_gliden64_display_dims(peer_meta, tiles[peer].size, view.width, view.height);
					view.address = hires_rdram_load_addr[peer];
					view.source = hires_load_tile_source[peer];
				}
				const auto origin = detail::find_hires_load_origin_info(views[t], views, Limits::MaxNumTiles);
				hires_rdram_load_addr[t] = origin.address;
				hires_load_tile_source[t] = origin.source;
				if (origin.address != 0)
					rule_counters.load_origin_recoveries++;
			}
			const auto &state = replacement_tiles[t];
			if (sampled_slots[slot] && state.indexed_palette_hash != 0)
			{
				const auto palette = ReplacementPalette::from_tmem(
					tlut_shadow_valid ? tlut_tmem_shadow : nullptr, sizeof(tlut_tmem_shadow),
					meta.size == TextureSize::Bpp4, meta.palette,
					(raster_flags & RASTERIZATION_TLUT_TYPE_BIT) != 0);
				if (!(raster_flags & RASTERIZATION_TLUT_BIT) || state.indexed_palette_hash != palette.hash())
				{
					replacement_tiles[t] = {};
					clear_hires_tile_binding(t);
				}
			}
			if (state.hit && !detail::hires_ci4_binding_matches(
				state.ci4_palette, meta.fmt, meta.size, meta.palette, sampled_slots[slot]))
			{
				replacement_tiles[t] = {};
				clear_hires_tile_binding(t);
			}
		}
	}
	// GlideN64-compat RDRAM CRC fallback: if the upload path missed, try computing CRC
	// at draw time using the masked rendering view. LoadTile retains its source
	// crop/stride; LoadBlock keeps the existing TMEM-line/DXT convention.
	bool compat_gate_skipped_miss = false;
	// The part of each sampled tile this draw reads, where a texture rectangle
	// reads all but the last row or column of it (rdp_hires_rect_read.hpp).
	detail::HiresCompatView read_views[2];
	bool read_view_valid[2] = {};
	for (unsigned slot = 0; slot < 2; slot++)
	{
		if (!sampled_slots[slot])
			continue;
		const unsigned resolve_tile = sampled_tiles[slot];
		if (!hires_gliden64_compat_crc_enabled && replacement_provider &&
		    replacement_tiles[resolve_tile].valid && !replacement_tiles[resolve_tile].hit)
			compat_gate_skipped_miss = true;
		const auto &resolve_meta = tiles[resolve_tile].meta;
		const auto &resolve_size = tiles[resolve_tile].size;
		detail::HiresCompatView compat_view;
		const bool compat_view_valid = compat_keying_active() &&
		    keying_active() && cpu_rdram && rdram_size > 0 &&
		    hires_rdram_load_addr[resolve_tile] != 0 &&
		    detail::compute_hires_compat_view(resolve_meta, resolve_size,
		        hires_rdram_load_addr[resolve_tile], hires_load_tile_source[resolve_tile], compat_view);
		read_view_valid[slot] = compat_view_valid && replacement_provider &&
		    detail::hires_rect_read_view(rect_read, resolve_meta, resolve_size, compat_view, read_views[slot]);
		const auto &read_view = read_views[slot];
		auto &binding = replacement_tiles[resolve_tile];
		if (binding.hit && detail::hires_source_binding_must_retire(
		        binding.source_layout_binding, compat_view_valid, compat_view))
		{
			binding = {};
			clear_hires_tile_binding(resolve_tile);
			rule_counters.source_layout_retires++;
		}
		// The upload may have been keyed under the palette of an earlier texture,
		// or the palette replaced between two draws of one texture. GLideN64 keys
		// at the draw, so a hit found under another palette is looked up again.
		if (compat_view_valid && binding.hit && binding.tlut_serial != tlut_serial)
		{
			binding.tlut_serial = tlut_serial;
			if (detail::hires_palette_key_is_stale(ci4_palette_keys(), binding.upload_checksum64, binding.formatsize,
			        binding.palette_entries, binding.ci4_palette.palette,
			        tlut_shadow, sizeof(tlut_shadow), tlut_shadow_valid))
			{
				binding = {};
				clear_hires_tile_binding(resolve_tile);
				rule_counters.stale_palette_retires++;
			}
		}
		// A load matched at one size and then drawn at another is another texture to
		// a pack. What was bound stays for the views it covers if this one misses.
		const bool other_view = compat_view_valid && binding.hit &&
		    (binding.keyed_per_view ?
		         compat_view.width != binding.key_w || compat_view.height != binding.key_h :
		         !detail::hires_compat_key_serves_view(compat_view, binding.key_w, binding.key_h,
		             binding.key_tmem_stride, TextureSize(binding.formatsize >> 8), resolve_meta.stride));
		if (compat_view_valid &&
		    (!replacement_tiles[resolve_tile].hit || other_view ||
		     detail::hires_source_view_needs_rekey(compat_view,
		         replacement_tiles[resolve_tile].key_w, replacement_tiles[resolve_tile].key_h)))
		{
			// The view may reach past the load it came from, and the source may have
			// been drawn to since.
			before_host_read_rows(compat_view.address, compat_view.width, compat_view.height, resolve_meta.size,
			                      compat_view.row_stride);
			uint32_t compat_palette_entries = 0;
			const uint64_t compat_checksum64 = compute_gliden64_compat_checksum64(
				ci4_palette_keys(), cpu_rdram, rdram_size, resolve_meta, compat_view,
				tlut_shadow, tlut_shadow_valid,
				compat_palette_entries);
			if (!replacement_provider)
			{
				// Dump only: the key a pack would be asked for; nothing to look up or bind.
				offer_hires_dump(resolve_meta, compat_view, compat_checksum64, raster_flags);
				continue;
			}

			// An upload hit for the unmasked LoadTile region must not hide
			// the exact source-backed draw key. LoadBlock subview rebasing
			// retains its established behavior.
			auto &prior_state = replacement_tiles[resolve_tile];
			const bool tlut_ia16 = (raster_flags & RASTERIZATION_TLUT_TYPE_BIT) != 0;
			if (prior_state.hit && prior_state.checksum64 == compat_checksum64 &&
			    prior_state.formatsize == formatsize_key(resolve_meta.fmt, resolve_meta.size) &&
			    (prior_state.jabo_source_hash == 0 ||
			     prior_state.jabo_source_hash == hires_jabo_binding_hash(resolve_meta, compat_view, tlut_ia16)))
			{
				rule_counters.compat_rekey_confirmed++;
				continue;
			}
			// This load is already bound at the size the rectangle reads.
			auto &read_memo = hires_rect_read_memo[resolve_tile];
			const uint16_t compat_formatsize = formatsize_key(resolve_meta.fmt, resolve_meta.size);
			const bool read_known = read_view_valid[slot] &&
			    read_memo.matches(compat_checksum64, compat_formatsize, compat_view, read_view);
			if (read_known && read_memo.found() && prior_state.hit && prior_state.keyed_to_read &&
			    prior_state.jabo_source_hash == 0 &&
			    prior_state.key_w == read_view.width && prior_state.key_h == read_view.height)
			{
				rule_counters.compat_rekey_confirmed++;
				continue;
			}

			if (prior_state.hit)
			{
				rule_counters.compat_lookups_rekey++;
				if (!other_view)
				{
					prior_state = {};
					clear_hires_tile_binding(resolve_tile);
				}
			}
			else if (prior_state.valid)
				rule_counters.compat_lookups_after_miss++;
			else
				rule_counters.compat_lookups_unkeyed++;

			const bool is_ci_compat_texture = (compat_checksum64 >> 32) != 0;
			if (is_ci_compat_texture)
				hires_compat_draw_time_ci_attempts++;

			{
				HiresDrawKey draw_key;
				// What the key covers: the tile's view, or the part the rectangle reads.
				const detail::HiresCompatView *key_view = &compat_view;
				uint64_t rice_checksum64 = compat_checksum64;
				bool compat_hit = resolve_hires_draw_key(resolve_meta, compat_view, compat_checksum64, tlut_ia16,
				                                         hires_strong_memo[resolve_tile], draw_key);
				if (!compat_hit && read_view_valid[slot] && !(read_known && !read_memo.found()))
				{
					rule_counters.compat_read_size_lookups++;
					rice_checksum64 = compute_gliden64_compat_checksum64(
						ci4_palette_keys(), cpu_rdram, rdram_size, resolve_meta, read_view,
						tlut_shadow, tlut_shadow_valid, compat_palette_entries);
					compat_hit = resolve_hires_draw_key(resolve_meta, read_view, rice_checksum64, tlut_ia16,
					                                    hires_strong_read_memo, draw_key);
					read_memo.store(compat_checksum64, compat_formatsize, compat_view, read_view, compat_hit);
					if (compat_hit)
					{
						key_view = &read_view;
						rule_counters.compat_read_size_hits++;
					}
				}
				else if (!compat_hit && read_view_valid[slot])
					rule_counters.compat_read_size_known_misses++;
				// Decided on key resolution alone, before residency can refuse
				// the image, so what is dumped never depends on the budget.
				if (!compat_hit && hires_dump_sink)
					offer_hires_dump(resolve_meta, compat_view, compat_checksum64, raster_flags);

				if (compat_hit)
				{
					const uint32_t compat_w = key_view->width, compat_h = key_view->height;
					ReplacementMeta compat_repl_meta = draw_key.resolution.meta;
					compat_repl_meta.orig_w = compat_w;
					compat_repl_meta.orig_h = compat_h;

					const auto palette = ReplacementPalette::from_tmem(
						tlut_shadow_valid && (raster_flags & RASTERIZATION_TLUT_BIT) ? tlut_tmem_shadow : nullptr,
						sizeof(tlut_tmem_shadow), resolve_meta.size == TextureSize::Bpp4,
						resolve_meta.palette, tlut_ia16);
					compat_hit = resolve_hires_provider_resolution_descriptor(
						draw_key.resolution, compat_formatsize, compat_w, compat_h,
						compat_repl_meta, nullptr, palette.count ? &palette : nullptr);

					auto &repl_state = replacement_tiles[resolve_tile];
					detail::write_hires_lookup_tile_state(
						repl_state, compat_hit, draw_key.checksum64, rice_checksum64,
						0, compat_formatsize, compat_w, compat_h);
					repl_state.repl_w = static_cast<uint16_t>(compat_repl_meta.repl_w);
					repl_state.repl_h = static_cast<uint16_t>(compat_repl_meta.repl_h);
					repl_state.vk_image_index = compat_repl_meta.vk_image_index;
					repl_state.keyed_rdram_addr = hires_rdram_load_addr[resolve_tile];
					repl_state.ci4_palette = detail::make_hires_ci4_palette_binding(compat_formatsize, resolve_meta.palette);
					repl_state.source_layout_binding = compat_view.source_layout;
					repl_state.keyed_to_read = key_view == &read_view;
					repl_state.keyed_per_view = other_view || repl_state.keyed_to_read;
					repl_state.key_tmem_stride = compat_view.source_layout ? 0 : uint16_t(resolve_meta.stride);
					// A Jabo binding has its own check, jabo_source_hash.
					repl_state.palette_entries = draw_key.jabo ? 0 : uint16_t(compat_palette_entries);
					repl_state.tlut_serial = tlut_serial;
					repl_state.jabo_source_hash = draw_key.jabo ? draw_key.jabo_source_hash : 0;
					repl_state.indexed_palette_hash = draw_key.resolution.meta.indexed ? palette.hash() : 0;
					apply_hires_tile_binding(resolve_tile, repl_state);
					if (compat_hit)
					{
						if (draw_key.strong)
							hires_strong_draw_hits++;
						if (draw_key.jabo)
							hires_jabo_draw_hits++;
						else
						{
							hires_compat_draw_time_hits++;
							if (is_ci_compat_texture)
								hires_compat_draw_time_ci_hits++;
						}

					}
				}
			}
		}
	}
	if (compat_gate_skipped_miss)
		rule_counters.compat_gate_skipped_misses++;

	// Replacements are authored against GlideN64's texture-cache view: the
	// rendering tile's SetTileSize extent clamped by the coordinate masks.
	// The upload lane binds before the rendering tile is known and stores
	// the LOAD key window instead, which diverges for reshaped or mirrored
	// loads (e.g. an 8x16 LoadTile window rendered as a 16-wide mask-wrapped
	// tile) and skews the GPU ratio map. Rebase orig dims here, where the
	// rendering tile is known, for every bound texel tile.
	if (replacement_provider)
	{
		// texel1_tile participates only when the draw can actually sample it
		// (combiner TEXEL1 use, or tile-select LOD promoting base+1 into
		// TEXEL0). An unsampled neighbor tile is often mid-transition — its
		// binding was just propagated by a load while its render SetTile has
		// not arrived — and running the destructive guards over it would
		// wipe legitimate state the set_tile hygiene deliberately preserves.
		const bool texel1_live = uses_texel1 ||
		                         (raster_flags & RASTERIZATION_TEX_LOD_ENABLE_BIT) != 0;
		const unsigned rebase_tiles[2] = { base_tile, texel1_tile };
		for (unsigned slot = 0; slot < 2; slot++)
		{
			const unsigned t = rebase_tiles[slot];
			if (t == texel1_tile && t != base_tile && !texel1_live)
				continue;
			auto &repl_state = replacement_tiles[t];
			if (!repl_state.hit)
				continue;
			// Format-consistency guard: GlideN64's rice key folds the DRAW
			// tile's fmt/siz, so a binding keyed at a different formatsize
			// than the tile now sampling it can never be served by the
			// reference pipeline (its per-draw key would differ). Serving
			// across the reinterpretation is how a CI4-keyed sprite binding
			// leaked replacement pixels into PM64's RGBA16 sprite-shading
			// palette write. Drop it; the next load re-keys at the tile's
			// own identity.
			if (repl_state.formatsize != formatsize_key(tiles[t].meta.fmt, tiles[t].meta.size))
			{
				rule_counters.formatsize_mismatch_drops++;
				replacement_tiles[t] = {};
				clear_hires_tile_binding(t);
				continue;
			}
			// Stale-binding guard: the key must describe the load currently
			// resident in this tile's TMEM region; a differing last-load
			// address means the texels were overwritten since keying.
			// Expected-unreachable defense-in-depth: the load-path clears
			// and the set_tile re-point invalidation should keep the
			// keyed/load addresses in lockstep, so this firing indicates an
			// invalidation hole (stale_binding_drops is the diagnostic).
			if (repl_state.keyed_rdram_addr != 0 && hires_rdram_load_addr[t] != 0 &&
			    repl_state.keyed_rdram_addr != hires_rdram_load_addr[t])
			{
				rule_counters.stale_binding_drops++;
				replacement_tiles[t] = {};
				clear_hires_tile_binding(t);
				continue;
			}
			detail::HiresCompatView display_view;
			if (!detail::compute_hires_compat_view(tiles[t].meta, tiles[t].size,
			        hires_rdram_load_addr[t], hires_load_tile_source[t], display_view))
				continue;
			// The key covers what this rectangle reads, so that is what it shows.
			if (repl_state.keyed_to_read && read_view_valid[slot] &&
			    repl_state.key_w == read_views[slot].width && repl_state.key_h == read_views[slot].height)
				display_view = read_views[slot];
			const uint32_t display_w = display_view.width, display_h = display_view.height;
			if (repl_state.orig_w != display_w || repl_state.orig_h != display_h)
			{
				repl_state.orig_w = uint16_t(display_w);
				repl_state.orig_h = uint16_t(display_h);
				apply_hires_tile_binding(t, repl_state);
			}

			// GlideN64 keys its draw-time texture lookup over the rendering
			// tile's view, so a view that reads past this binding's keyed
			// window can never be served by the reference pipeline -- the
			// CRC over the longer window is a different key. It also samples
			// RDRAM the replacement was never authored against (PM64's
			// effect-compositing buffers: 32-row keyed windows rendered as
			// 56-row sprite-stencil views whose extra rows are other live
			// buffers; serving the static repaint there replaces the dynamic
			// stencil alpha and materializes the flash quad as a box). Drop
			// the binding for this draw; the next in-window view rebases and
			// rebinds. A draw-time hit keyed over this very view passes.
			if (!detail::hires_compat_key_serves_view(display_view, repl_state.key_w, repl_state.key_h,
			        repl_state.key_tmem_stride, TextureSize(repl_state.formatsize >> 8), tiles[t].meta.stride))
			{
				rule_counters.view_exceeds_key_draws++;
				clear_hires_tile_binding(t);
			}
			else if (detail::hires_descriptor_index_valid(hires_tile_slot(t)) &&
			         detail::hires_compat_binding_needs_source_layout(display_view,
			             repl_state.key_w, repl_state.key_h,
			             TextureSize(repl_state.formatsize >> 8), tiles[t].meta.stride))
			{
				// A raw upload admitted only through source-row padding proof
				// must retire if a later draw no longer has that qualified layout.
				repl_state.source_layout_binding = true;
			}
		}
	}

	const auto &texel0_state = replacement_tiles[base_tile];
	const auto &texel1_state = replacement_tiles[texel1_tile];
	// Effective GPU-visible bindings: a hit whose view exceeded the keyed
	// window above serves native this draw and must not carry replaced-draw
	// semantics (snap exemption, HLE alpha kill).
	const bool texel0_bound = texel0_state.hit &&
	                          detail::hires_descriptor_index_valid(tiles[base_tile].replacement.repl_desc_index);
	const bool texel1_bound = texel1_state.hit &&
	                          detail::hires_descriptor_index_valid(tiles[texel1_tile].replacement.repl_desc_index);

	HiresDrawBinding binding;
	binding.replacements_attached = replacement_provider != nullptr;
	binding.samples_replacement = (texel0_bound && sampled_slots[0]) || (texel1_bound && sampled_slots[1]);
	binding.blender_reads_alpha =
			detail::hires_blender_reads_alpha(depth_blend, (raster_flags & RASTERIZATION_MULTI_CYCLE_BIT) != 0);
	binding.rule_counters = &rule_counters;
	binding.lifts_tex_rect_snap = texel0_bound && (uses_texel0 || (raster_flags & RASTERIZATION_COPY_BIT) != 0);

	// HLE-alpha-kill eligibility: a draw that samples a replaced texture and
	// whose final blend cycle is one of the src-alpha-over-memory closures
	// (P*A_in + M*A_mem or P*A_in + M*(1-A_in)) composes to nothing in the
	// HLE renderers packs are authored on whenever combined alpha is ~0 --
	// those renderers blend with GL src-alpha unconditionally. The faithful
	// blender writes interior pixels unblended when force_blend is off,
	// materializing quads the pack expects to vanish (effect redraws
	// choreographed by shade alpha). Flag the draw so the shading stage can
	// kill ~0-alpha pixels. Triangle lane only; fill never samples and copy
	// keeps its raw alpha-bit transport semantics.
	if ((raster_flags & (RASTERIZATION_FILL_BIT | RASTERIZATION_COPY_BIT)) == 0 &&
	    ((texel0_bound && uses_texel0) ||
	     (texel1_bound && (raster_flags & RASTERIZATION_USES_TEXEL1_BIT) != 0)))
	{
		const auto &final_blend = depth_blend.blend_cycles[
				(raster_flags & RASTERIZATION_MULTI_CYCLE_BIT) != 0 ? 1 : 0];
		if (final_blend.blend_1b == BlendMode1B::PixelAlpha &&
		    final_blend.blend_2a == BlendMode2A::MemoryColor &&
		    (final_blend.blend_2b == BlendMode2B::MemoryAlpha ||
		     final_blend.blend_2b == BlendMode2B::InvPixelAlpha))
		{
			binding.alpha_kill = true;
			rule_counters.alpha_kill_draws++;
		}
	}

	// The draw's bindings are final: mark them used before it is queued.
	touch_bound_tiles();
	return binding;
}

// The mark lives in TriangleSetup::tile (see rdp_data_structures.hpp) and is
// only read by the replacement sampling path, so it is set only while a
// provider is attached; without one, queued setups stay upstream's.
void HiresDrawBinding::mark_tex_rect(TriangleSetup &queued_setup) const
{
	if (replacements_attached)
		queued_setup.tile |= TRIANGLE_SETUP_TILE_HIRES_TEX_RECT_BIT;
}

void HiresBindlessSet::set_texture(uint32_t slot, const Vulkan::ImageView &view)
{
	VkDescriptorImageInfo info = {
		VK_NULL_HANDLE,
		view.get_float_view(),
		view.get_image().get_layout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL),
	};

	VkWriteDescriptorSet write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
	write.dstSet = pool->get_descriptor_set();
	write.dstArrayElement = slot;
	write.descriptorCount = 1;
	write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
	write.pImageInfo = &info;
	device.get_device_table().vkUpdateDescriptorSets(device.get_device(), 1, &write, 0, nullptr);
}

// See detail::lift_hires_tex_rect_snap for the rule and why it leaves the
// native pass alone. The bits are only consumed GPU-side, so patching the
// queued setup here, after the draw-time CRC fallback has resolved, stays
// coherent.
void HiresDrawBinding::lift_tex_rect_snap(TriangleSetup &queued_setup, unsigned upscaling) const
{
	if (!lifts_tex_rect_snap)
		return;

	const auto lift = detail::lift_hires_tex_rect_snap(queued_setup, upscaling);
	if (!rule_counters)
		return;
	if (lift.was_snapped && upscaling > 1)
		rule_counters->texrect_snap_lifts++;
	// Counted apart: a round-up without a snap needs a copy-mode rect queued
	// unsnapped, which build_texture_rectangle_policy no longer builds.
	if (lift.rounds_up_bottom)
		(lift.was_snapped ? rule_counters->texrect_bottom_round_ups : rule_counters->texrect_bottom_round_ups_unsnapped)++;
}

StaticRasterizationFlags HiresDrawBinding::raster_flags(const StaticRasterizationState &normalized,
                                                        const ConstantCombinerInputs (&constants)[2]) const
{
	StaticRasterizationFlags flags = 0;
	if (detail::hires_texture_alpha_unread(normalized, constants, blender_reads_alpha, replacements_attached))
	{
		flags |= RASTERIZATION_HIRES_CUTOUT_SURFACE_BIT;
		// The bit only matters where a replaced texel is sampled.
		if (rule_counters && samples_replacement)
			rule_counters->cutout_surface_draws++;
	}
	return flags;
}

// `normalized` are the draw's final static flags, with raster_flags() added.
// Both reasons imply a bound replacement, so draws without one keep zero.
uint8_t HiresDrawBinding::instance_flags(StaticRasterizationFlags normalized) const
{
	const bool texture_alpha_consumed = samples_replacement && detail::HiresCutout::samples_through_combiner(normalized) &&
	                                    (normalized & RASTERIZATION_HIRES_CUTOUT_SURFACE_BIT) == 0;
	return alpha_kill || texture_alpha_consumed ? INSTANCE_HIRES_ALPHA_KILL_BIT : uint8_t(0);
}

void HiresReplacement::touch_bound_tiles()
{
	for (unsigned i = 0; i < 8; i++)
	{
		if (replacement_provider && detail::hires_descriptor_index_valid(tiles[i].replacement.repl_desc_index))
			hires_loader.touch(tiles[i].replacement.repl_desc_index, hires_frame);
	}
}

bool HiresReplacement::init_hires_resources(unsigned requested_capacity)
{
	if (!device || requested_capacity == 0 || !device->get_device_features().vk12_features.descriptorIndexing)
		return false;

	if (hires_resources.bindless_pool && hires_resources.capacity >= requested_capacity)
		return true;

	auto pool_handle = device->create_bindless_descriptor_pool(Vulkan::BindlessResourceType::Image, 1, requested_capacity);
	if (!pool_handle || !pool_handle->allocate_descriptors(requested_capacity))
		return false;
	auto pool = std::unique_ptr<HiresBindlessSet>(new HiresBindlessSet(*device, std::move(pool_handle)));

	const uint8_t white_pixel[] = { 255, 255, 255, 255 };
	Vulkan::ImageInitialData initial = {};
	initial.data = white_pixel;
	initial.row_length = 1;
	initial.image_height = 1;

	auto info = Vulkan::ImageCreateInfo::immutable_2d_image(1, 1, VK_FORMAT_R8G8B8A8_UNORM, false);
	info.misc |= Vulkan::IMAGE_MISC_CONCURRENT_QUEUE_GRAPHICS_BIT |
	             Vulkan::IMAGE_MISC_CONCURRENT_QUEUE_ASYNC_COMPUTE_BIT;
	auto fallback = device->create_image(info, &initial);
	if (!fallback)
		return false;

	pool->set_texture(0, fallback->get_view());
	// Replace the live resources only after all allocations succeed. The
	// loader goes first: it drops reservations against the outgoing slots.
	hires_loader.reset(requested_capacity, hires_residency_status.budget, hires_load_policy);
	if (!hires_loader.has_workers())
		LOGW("Hi-res textures are not shown: the system could not start a thread to load them.\n");
	hires_resources = {};
	hires_resources.capacity = requested_capacity;
	hires_resources.images.resize(requested_capacity);
	hires_resources.fallback_image = std::move(fallback);
	hires_resources.bindless_pool = std::move(pool);
	return true;
}

void HiresReplacement::evict_hires_slot(uint32_t slot)
{
	// Eight unused frames cover the admitted frame-context count plus one.
	// Granite has waited those contexts' fences; no submitted or buffered draw
	// can still read this UPDATE_AFTER_BIND slot. Rewrite only at retirement,
	// not when selecting an eviction victim: earlier writes could change an
	// in-flight draw. The fallback avoids descriptors naming destroyed views.
	detail::clear_hires_resident_image(slot, hires_resources);
	for (unsigned i = 0; i < Limits::MaxNumTiles; i++)
		detail::clear_hires_evicted_binding(slot, replacement_tiles[i], tiles[i].replacement);
	hires_residency_status.evictions++;
}

// The slot's image is uploaded and its descriptor written: the tiles that
// resolved to it while it was loading start sampling it with their next draw.
void HiresReplacement::bind_hires_slot(uint32_t slot)
{
	for (unsigned i = 0; i < Limits::MaxNumTiles; i++)
		detail::promote_hires_waiting_binding(slot, tiles[i].replacement, pending_bindings[i]);
}

// The slot's load failed or was abandoned before any descriptor named it.
void HiresReplacement::drop_hires_slot(uint32_t slot)
{
	hires_resources.images[slot] = {};
	for (unsigned i = 0; i < Limits::MaxNumTiles; i++)
		detail::clear_hires_evicted_binding(slot, replacement_tiles[i], pending_bindings[i]);
}

uint32_t HiresReplacement::hires_tile_slot(unsigned tile) const
{
	const uint32_t bound = tiles[tile].replacement.repl_desc_index;
	return detail::hires_descriptor_index_valid(bound) ? bound : pending_bindings[tile].repl_desc_index;
}

// Metadata is already selected by the resolver; pressure must not re-key it.
// `decode` runs on the loader's worker and must own what it reads. Returns
// true with meta.vk_image_index set when the key holds a slot, resident or
// still loading; apply_hires_tile_binding() tells the two apart.
template <typename Decode>
bool HiresReplacement::load_hires_descriptor(HiresKey key, uint16_t drawn_formatsize, ReplacementMeta &meta, Decode decode)
{
	key.fill_edges = detail::hires_edge_fill_applies(TextureFormat(drawn_formatsize & 0xffu));
	if (!hires_resources.bindless_pool)
		return false;
	uint32_t slot = hires_loader.find(key, hires_frame);
	const bool known = detail::hires_descriptor_index_valid(slot);
	const unsigned held = known ? hires_resources.images[slot].skipped : 0;
	if (!known || (held && hires_loader.idle()))
	{
		const auto max_dimension = device->get_gpu_properties().limits.maxImageDimension2D;
		const bool loadable = meta.repl_w && meta.repl_h && meta.repl_w <= max_dimension && meta.repl_h <= max_dimension;
		const uint32_t repl_w = meta.repl_w, repl_h = meta.repl_h;
		// The sizes it can be loaded at: with the budget full of images that are
		// on the screen, a smaller copy of the replacement is closer to the pack
		// than the game's own texture. Zero bytes refuses the key as too large,
		// before any decode.
		uint32_t widths[HIRES_MAX_SKIPPED_LEVELS + 1] = { repl_w }, heights[HIRES_MAX_SKIPPED_LEVELS + 1] = { repl_h };
		uint64_t bytes[HIRES_MAX_SKIPPED_LEVELS + 1] = { loadable ? hires_replacement_mip_chain_bytes(repl_w, repl_h) : 0 };
		unsigned sizes = 1;
		while (loadable && sizes <= HIRES_MAX_SKIPPED_LEVELS)
		{
			const uint32_t w = detail::hires_mip_next_dim(widths[sizes - 1]), h = detail::hires_mip_next_dim(heights[sizes - 1]);
			if (std::min(w, h) < HIRES_MIN_REDUCED_SIDE || w < meta.orig_w || h < meta.orig_h)
				break;
			widths[sizes] = w;
			heights[sizes] = h;
			bytes[sizes++] = hires_replacement_mip_chain_bytes(w, h);
		}
		const unsigned larger = std::min(held, sizes);
		const unsigned skip = known ? hires_loader.choose_larger_size(key, bytes, larger, hires_frame) :
		                              hires_loader.choose_size(key, bytes, sizes, hires_frame);
		if (!known || skip < larger)
		{
			const uint64_t start = Util::get_current_time_nsecs();
			const bool fill_edges = key.fill_edges;
			const auto load = [decode, fill_edges, repl_w, repl_h, skip](HiresDecodedImage &decoded) {
				ReplacementImage replacement = {};
				return decode(replacement) &&
				       replacement.meta.repl_w == repl_w && replacement.meta.repl_h == repl_h &&
				       build_hires_decoded_image(replacement, skip, fill_edges, decoded);
			};
			const auto request = known ? hires_loader.enlarge(key, bytes[skip], hires_frame, load) :
			                             hires_loader.request(key, bytes[skip], hires_frame, load);
			// Under the sync policy the request has uploaded the image.
			submit_hires_uploads();
			account_hires_load_time(start);
			if (detail::hires_descriptor_index_valid(request.slot))
			{
				auto &image = hires_resources.images[request.slot];
				image.repl_w = uint16_t(widths[skip]);
				image.repl_h = uint16_t(heights[skip]);
				image.skipped = uint8_t(skip);
				(known ? hires_residency_status.enlarged : hires_residency_status.reduced) += known || skip != 0;
			}
			// Until a larger copy is resident the draw keeps the smaller one.
			if (!known || request.resident)
				slot = request.slot;
			if (!detail::hires_descriptor_index_valid(slot))
				return false;
		}
	}
	meta.vk_image_index = slot;
	meta.repl_w = hires_resources.images[slot].repl_w;
	meta.repl_h = hires_resources.images[slot].repl_h;
	return true;
}

bool HiresReplacement::resolve_hires_compat_replacement_descriptor(uint64_t checksum64, uint16_t formatsize, ReplacementMeta &meta)
{
	return resolve_hires_compat_replacement_descriptor(checksum64, formatsize, 0, meta);
}

bool HiresReplacement::resolve_hires_sampled_replacement_descriptor(uint32_t sampled_fmt,
                                                            uint32_t sampled_siz,
                                                            uint32_t sampled_tex_offset,
                                                            uint32_t sampled_stride,
                                                            uint32_t sampled_width,
                                                            uint32_t sampled_height,
                                                            uint32_t sampled_low32,
                                                            uint32_t palette_crc,
                                                            uint16_t formatsize,
                                                            uint16_t drawn_formatsize,
                                                            uint64_t resolved_checksum64,
                                                            uint64_t selector_checksum64,
                                                            ReplacementMeta &meta)
{
	meta.vk_image_index = detail::hires_invalid_descriptor_index();

	if (!replacement_provider || !shader_supported)
		return false;

	HiresKey key = {};
	key.checksum64 = 0; // Redundant for NativeSampled — sampled_low32 + sampled_palette_crc determine identity.
	key.formatsize = formatsize;
	key.selector_checksum64 = selector_checksum64;
	key.source = HiresKeySource::NativeSampled;
	key.sampled_fmt = sampled_fmt;
	key.sampled_siz = sampled_siz;
	key.sampled_tex_offset = sampled_tex_offset;
	key.sampled_stride = sampled_stride;
	key.sampled_width = sampled_width;
	key.sampled_height = sampled_height;
	key.sampled_low32 = sampled_low32;
	key.sampled_palette_crc = palette_crc;
	const ReplacementProvider *provider = replacement_provider;
	if (!load_hires_descriptor(key, drawn_formatsize, meta, [=](ReplacementImage &replacement) {
		return provider->decode_sampled_rgba8_with_selector(
			sampled_fmt, sampled_siz, sampled_tex_offset, sampled_stride, sampled_width, sampled_height,
			sampled_low32, palette_crc, formatsize, selector_checksum64, &replacement);
	}))
		return false;
	hires_descriptor_sampled_resolutions++;
	return true;
}

bool HiresReplacement::resolve_hires_native_checksum_replacement_descriptor(uint64_t checksum64, uint16_t formatsize, uint64_t selector_checksum64, ReplacementMeta &meta, HiresNativeChecksumDetailClass detail_class)
{
	meta.vk_image_index = detail::hires_invalid_descriptor_index();

	if (!replacement_provider || !shader_supported)
		return false;

	auto record_native_checksum_detail = [&]() {
		hires_descriptor_native_checksum_resolutions++;
		switch (detail_class)
		{
		case HiresNativeChecksumDetailClass::Exact:
			hires_descriptor_native_checksum_exact_resolutions++;
			break;
		case HiresNativeChecksumDetailClass::IdentityAssisted:
			hires_descriptor_native_checksum_identity_assisted_resolutions++;
			break;
		case HiresNativeChecksumDetailClass::GenericFallback:
			hires_descriptor_native_checksum_generic_fallback_resolutions++;
			break;
		}
	};

	HiresKey key = {};
	key.checksum64 = checksum64;
	key.formatsize = formatsize;
	key.selector_checksum64 = selector_checksum64;
	key.source = HiresKeySource::NativeChecksum;
	const ReplacementProvider *provider = replacement_provider;
	if (!load_hires_descriptor(key, formatsize, meta, [=](ReplacementImage &replacement) {
		return provider->decode_rgba8_native_with_selector(checksum64, formatsize, selector_checksum64, &replacement);
	}))
		return false;
	record_native_checksum_detail();
	return true;
}

bool HiresReplacement::resolve_hires_provider_resolution_descriptor(const ::RDP::ReplacementResolution &resolution,
                                                            uint16_t formatsize,
                                                            uint32_t orig_w,
                                                            uint32_t orig_h,
                                                            ReplacementMeta &meta,
                                                            uint64_t *resolved_selector_checksum64,
                                                            const ReplacementPalette *palette)
{
	meta.vk_image_index = detail::hires_invalid_descriptor_index();
	if (resolved_selector_checksum64)
		*resolved_selector_checksum64 = resolution.resolved_selector_checksum64;

	if (!replacement_provider || !shader_supported || !resolution.available)
		return false;

	// Indexed assets must be coloured with the rendering tile, never the load tile.
	if (resolution.meta.indexed && !palette)
		return false;
	ReplacementMeta resolved_meta = resolution.meta;
	resolved_meta.orig_w = orig_w;
	resolved_meta.orig_h = orig_h;

	auto finalize = [&](uint64_t selector_checksum64) {
		meta = resolved_meta;
		if (resolved_selector_checksum64)
			*resolved_selector_checksum64 = selector_checksum64;
		return true;
	};
	auto try_sampled = [&](uint64_t selector_checksum64) {
		if (!resolution.identity.valid)
			return false;
		if (!resolve_hires_sampled_replacement_descriptor(
			    resolution.identity.sampled_fmt,
			    resolution.identity.sampled_siz,
			    resolution.identity.sampled_tex_offset,
			    resolution.identity.sampled_stride,
			    resolution.identity.sampled_width,
			    resolution.identity.sampled_height,
			    resolution.identity.sampled_low32,
			    resolution.identity.sampled_palette_crc,
			    resolution.identity.formatsize,
			    formatsize,
			    resolution.resolved_checksum64,
			    selector_checksum64,
			    resolved_meta))
			return false;
		return finalize(selector_checksum64);
	};
	auto try_native_checksum = [&](uint64_t selector_checksum64, HiresNativeChecksumDetailClass detail_class) {
		if (!resolve_hires_native_checksum_replacement_descriptor(
			    resolution.resolved_checksum64,
			    formatsize,
			    selector_checksum64,
			    resolved_meta,
			    detail_class))
			return false;
		resolved_meta.orig_w = orig_w;
		resolved_meta.orig_h = orig_h;
		return finalize(selector_checksum64);
	};
	auto try_jabo = [&]() {
		if (!resolve_hires_jabo_replacement_descriptor(
			    resolution.resolved_checksum64,
			    resolution.resolved_selector_checksum64,
			    formatsize,
			    resolved_meta))
			return false;
		resolved_meta.orig_w = orig_w;
		resolved_meta.orig_h = orig_h;
		return finalize(resolution.resolved_selector_checksum64);
	};
	auto try_compat = [&](uint64_t selector_checksum64) {
		if (!resolve_hires_compat_replacement_descriptor(
			    resolution.resolved_checksum64,
			    formatsize,
			    selector_checksum64,
			    resolved_meta, resolution.meta.indexed ? palette : nullptr))
			return false;
		resolved_meta.orig_w = orig_w;
		resolved_meta.orig_h = orig_h;
		return finalize(selector_checksum64);
	};

	switch (resolution.kind)
	{
	case ReplacementResolutionKind::SampledExactSelector:
	case ReplacementResolutionKind::SampledFamilySingleton:
		return try_sampled(resolution.resolved_selector_checksum64);

	case ReplacementResolutionKind::ExactNativeSampled:
		if (!resolution.identity.valid)
			return false;
		return try_sampled(resolution.identity.selector_checksum64) ||
		       try_native_checksum(resolution.identity.selector_checksum64, HiresNativeChecksumDetailClass::Exact);

	case ReplacementResolutionKind::GenericNativeIdentity:
		if (!resolution.identity.valid)
			return false;
		return try_sampled(resolution.identity.selector_checksum64) ||
		       try_native_checksum(resolution.identity.selector_checksum64, HiresNativeChecksumDetailClass::IdentityAssisted);

	case ReplacementResolutionKind::GenericNativeChecksum:
		return try_native_checksum(resolution.resolved_selector_checksum64, HiresNativeChecksumDetailClass::GenericFallback);

	case ReplacementResolutionKind::GenericCompat:
		return try_compat(resolution.resolved_selector_checksum64);

	case ReplacementResolutionKind::JaboMd5:
		return try_jabo();

	case ReplacementResolutionKind::None:
		return false;
	}

	return false;
}

bool HiresReplacement::resolve_hires_compat_replacement_descriptor(uint64_t checksum64, uint16_t formatsize, uint64_t selector_checksum64, ReplacementMeta &meta, const ReplacementPalette *palette)
{
	meta.vk_image_index = detail::hires_invalid_descriptor_index();

	if (!replacement_provider || !shader_supported)
		return false;

	HiresKey key = {};
	key.checksum64 = checksum64;
	key.formatsize = formatsize;
	key.selector_checksum64 = selector_checksum64;
	key.source = HiresKeySource::Compat;
	key.indexed_palette_hash = palette ? palette->hash() : 0;
	// The job colours an indexed record with the palette of this draw, not
	// with whatever the TLUT holds when the worker gets to it.
	const ReplacementProvider *provider = replacement_provider;
	const bool indexed = palette != nullptr;
	const ReplacementPalette draw_palette = indexed ? *palette : ReplacementPalette();
	if (!load_hires_descriptor(key, formatsize, meta, [=](ReplacementImage &replacement) {
		return provider->decode_rgba8_compat_with_selector(checksum64, formatsize, selector_checksum64, &replacement,
		                                                   indexed ? &draw_palette : nullptr);
	}))
		return false;
	hires_descriptor_compat_resolutions++;
	return true;
}

bool HiresReplacement::resolve_hires_jabo_replacement_descriptor(uint64_t key_lo, uint64_t key_hi, uint16_t formatsize, ReplacementMeta &meta)
{
	meta.vk_image_index = detail::hires_invalid_descriptor_index();

	if (!replacement_provider || !shader_supported)
		return false;

	HiresKey key = {};
	key.checksum64 = key_lo;
	key.selector_checksum64 = key_hi;
	key.source = HiresKeySource::Jabo;
	// One MD5 can be drawn as I or a format with independent alpha.
	// Keep their decoded mip chains and resident descriptors distinct.
	key.formatsize = formatsize;
	const ReplacementProvider *provider = replacement_provider;
	if (!load_hires_descriptor(key, formatsize, meta, [=](ReplacementImage &replacement) {
		return provider->decode_rgba8_jabo(key_lo, key_hi, formatsize & 0xffu, &replacement);
	}))
		return false;

	return true;
}

// Keys the draw view the way Jabo named its texture dump and looks the MD5 up.
// The Rice key computed for the same view gates the memo, so repeated draws of
// unchanged texels hash once.
uint64_t HiresReplacement::hires_jabo_binding_hash(const TileMeta &tile_meta, const detail::HiresCompatView &view,
                                           bool tlut_ia16) const
{
	const bool ci = tile_meta.fmt == TextureFormat::CI;
	const uint32_t palette_hash =
	    ci ? detail::hires_jabo_palette_hash(tlut_tmem_shadow, tile_meta.size, tile_meta.palette) : 0;
	return detail::hires_jabo_source_hash(cpu_rdram, rdram_size, view, tile_meta.size, palette_hash, ci && tlut_ia16);
}

bool HiresReplacement::resolve_hires_jabo_draw_candidate(const TileMeta &tile_meta, const detail::HiresCompatView &view,
                                                 uint64_t rice_checksum64, bool tlut_ia16, ReplacementResolution *out,
                                                 uint64_t *source_hash)
{
	const bool ci = tile_meta.fmt == TextureFormat::CI;
	if (ci && !tlut_shadow_valid)
		return false;

	detail::HiresJaboMemoKey memo_key;
	memo_key.source_hash = *source_hash = hires_jabo_binding_hash(tile_meta, view, tlut_ia16);
	memo_key.address = view.address;
	memo_key.width = view.width;
	memo_key.height = view.height;
	memo_key.row_stride = view.row_stride;
	memo_key.formatsize = formatsize_key(tile_meta.fmt, tile_meta.size);
	if (ci)
	{
		memo_key.palette_bank = tile_meta.palette;
		memo_key.tlut_ia16 = tlut_ia16;
		memo_key.palette_hash = detail::hires_jabo_palette_hash(tlut_tmem_shadow, tile_meta.size, tile_meta.palette);
	}

	std::array<uint8_t, 16> md5;
	auto memo = hires_jabo_memo.find(memo_key);
	if (memo != hires_jabo_memo.end())
	{
		md5 = memo->second;
		hires_jabo_memo_hits++;
	}
	else
	{
		if (!detail::compute_hires_jabo_key(cpu_rdram, rdram_size, view, tile_meta.fmt, tile_meta.size,
		                                   ci ? tlut_tmem_shadow : nullptr, tile_meta.palette, tlut_ia16,
		                                   hires_jabo_scratch, md5.data()))
			return false;
		hires_jabo_md5_computations++;
		if (hires_jabo_memo.size() >= detail::HIRES_JABO_MEMO_LIMIT)
			hires_jabo_memo.clear();
		hires_jabo_memo.emplace(memo_key, md5);
	}

	const bool hit = replacement_provider->resolve_jabo_candidate(md5.data(), out);
	if (!hit)
		hires_jabo_draw_misses++;
	return hit;
}

void HiresReplacement::power_on()
{
	for (unsigned i = 0; i < Limits::MaxNumTiles; i++)
	{
		replacement_tiles[i] = {};
		hires_rdram_load_addr[i] = 0;
		hires_load_tile_source[i] = {};
		hires_rect_read_memo[i] = {};
		clear_hires_tile_binding(i);
	}
	hires_resident_loads.clear();
	texture_loads.clear();
	memset(tlut_shadow, 0, sizeof(tlut_shadow));
	memset(tlut_tmem_shadow, 0, sizeof(tlut_tmem_shadow));
	tlut_shadow_valid = false;
}

void HiresReplacement::tmem_restored(const uint8_t *tmem, const uint8_t *loads)
{
	// The renderer keeps TMEM as host-order halfwords and LoadTlut writes an
	// entry to all four of its 8-byte word. An entry that is already tracked
	// stays: its keying copy may come from the image base (see tmem_load).
	bool changed = false;
	for (unsigned i = 0; i < 256; i++)
	{
		const uint8_t *entry = tmem + 2048 + i * 8;
		uint8_t *tracked = tlut_tmem_shadow + i * 8;
		if (tracked[0] == entry[1] && tracked[1] == entry[0])
			continue;
		tracked[0] = entry[1];
		tracked[1] = entry[0];
		tlut_shadow[(i * 2) ^ 2] = entry[0];
		tlut_shadow[((i * 2) ^ 2) + 1] = entry[1];
		changed = true;
	}
	tlut_shadow_valid = tlut_shadow_valid || changed;
	tlut_serial += changed;

	texture_loads.restore(loads);
	hires_resident_loads.clear();
	if (keying_active())
	{
		for (unsigned i = 0; i < texture_loads.resident_count(); i++)
		{
			const auto &load = texture_loads.resident(i);
			hires_resident_loads.add(load.offset, load.span_bytes(), load.info.tex_addr, load_tile_source(load));
		}
	}
	for (unsigned i = 0; i < Limits::MaxNumTiles; i++)
	{
		const auto &tile = texture_loads.tile(i);
		replacement_tiles[i] = {};
		hires_rect_read_memo[i] = {};
		clear_hires_tile_binding(i);
		hires_rdram_load_addr[i] = tile.known ? tile.load.info.tex_addr : 0;
		hires_load_tile_source[i] = tile.known ? load_tile_source(tile.load) : detail::HiresLoadTileSource();
		if (!tile.bound || !replacement_provider || !detail::hires_rdram_view_valid(cpu_rdram, rdram_size))
			continue;
		before_host_read_rows(tile.load.source_address(), tile.load.width(), tile.load.height(), tile.load.info.size,
		                      tile.load.row_bytes());
		if (detail::texture_load_matches(tile.load, tmem, cpu_rdram, rdram_size))
		{
			replacement_tiles[i] = key_texture_load(tile.load.meta(), tile.load.info, int32_t(tile.load.rdram_pitch));
			apply_hires_tile_binding(i, replacement_tiles[i]);
		}
		else
		{
			// Whatever RDRAM holds there now, a draw must not key it either.
			hires_rdram_load_addr[i] = 0;
			hires_load_tile_source[i] = {};
		}
	}
	submit_hires_uploads();
}

void HiresReplacement::clear_hires_tile_binding(unsigned tile)
{
	tiles[tile].replacement = {};
	pending_bindings[tile] = {};
}

void HiresReplacement::apply_hires_tile_binding(unsigned tile, const ReplacementTileState &state)
{
	if (!state.hit || !detail::hires_descriptor_index_valid(state.vk_image_index) ||
	    state.orig_w == 0 || state.orig_h == 0 || state.repl_w == 0 || state.repl_h == 0)
	{
		clear_hires_tile_binding(tile);
		return;
	}

	hires_loader.touch(state.vk_image_index, hires_frame);
	TileReplacementMeta binding;
	binding.repl_orig_w = state.orig_w;
	binding.repl_orig_h = state.orig_h;
	binding.repl_w = state.repl_w;
	binding.repl_h = state.repl_h;
	binding.repl_desc_index = state.vk_image_index;
	// Only a resident image may reach the rasterizer. Until then the binding
	// waits here and the tile draws with the game's texture.
	detail::split_hires_tile_binding(binding, hires_loader.resident(state.vk_image_index),
	                                 tiles[tile].replacement, pending_bindings[tile]);
}
}
