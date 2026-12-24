// SPDX-License-Identifier: MIT

#pragma once

// Hi-res texture replacement for the RDP renderer.
//
// The renderer owns one HiresReplacement and reports RDP texture-memory events
// to it: SetTile, each TMEM load, and each draw. The component keys loads and
// draw views against the attached ReplacementProvider, keeps the replacement
// images resident in a bindless pool, and writes the GPU-visible part of a
// binding into the renderer's TileInfo::replacement so the rasterizer can
// sample it. Everything else about a binding stays here.
//
// Images are decoded by the loader's worker thread (rdp_hires_loader.hpp). A
// tile whose image is still on its way keeps its resolved identity here and
// renders with the game's texture until the image is resident.
//
// An optional dump sink (rdp_hires_dump.hpp, ADR-0038) receives the textures
// the draw-time lookup keys and no replacement serves. With a sink and no
// provider the keying state runs without lookups, so the dump sees the keys a
// pack would be asked for; nothing GPU-visible changes either way.

#include "rdp_common.hpp"
#include "rdp_coverage.hpp"
#include "rdp_data_structures.hpp"
#include "rdp_hires_ci_binding_policy.hpp"
#include "rdp_hires_compat_view.hpp"
#include "rdp_hires_rect_read.hpp"
#include "rdp_hires_dump.hpp"
#include "rdp_hires_jabo_key.hpp"
#include "rdp_hires_load_origin_policy.hpp"
#include "rdp_texture_loads.hpp"
#include "rdp_hires_loader.hpp"
#include "rdp_hires_picture_copy.hpp"
#include "rdp_hires_residency_policy.hpp"
#include "rdp_hires_strong_hash.hpp"
#include "texture_replacement.hpp"
#include "device.hpp"
#include <array>
#include <cstdlib>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace RDP
{
namespace detail
{
// Parses PARALLEL_RDP_HIRES_SUMMARY_INTERVAL_FRAMES. Unset, non-numeric, zero,
// and negative values disable periodic summaries; oversized values saturate.
inline uint32_t parse_hires_summary_interval_frames(const char *env)
{
	if (!env)
		return 0;

	const long long value = strtoll(env, nullptr, 0);
	if (value <= 0)
		return 0;
	if (static_cast<unsigned long long>(value) > UINT32_MAX)
		return UINT32_MAX;
	return uint32_t(value);
}

// Counts presented frames and decides when a periodic hi-res summary is due.
// With interval == 0 the clock is inert: it never counts and never fires, so the
// per-frame cost of the disabled path is a single compare.
struct HiresSummaryIntervalClock
{
	uint32_t interval = 0;
	// Presented frames observed since the clock was armed. Reported as frame=K.
	uint64_t frames = 0;

	// Records one presented frame. Returns true on every interval-th frame.
	bool advance()
	{
		if (interval == 0)
			return false;
		frames++;
		return frames % interval == 0;
	}
};
}

// How often each special-case replacement rule changed an outcome since the
// provider was last attached. Each counter is bumped only where its rule alters
// a binding, key, texel or raster decision, never where it is merely evaluated,
// so a rule whose counter stays at zero across the regression suite never fired.
// Renderer-thread only; the summary reads them after the command ring drains.
// Emitted, with the provider's load- and decode-time counters, as the
// "Hi-res rule counters" summary line (see emit_hires_summary for key order).
struct HiresRuleCounters
{
	// Draws flagged for the shading stage's HLE-style ~0-alpha kill.
	uint64_t alpha_kill_draws = 0;
	// Uploaded replacement images with nonzero RGB under a zero-alpha texel.
	// Upload-time hits found only by re-keying a CI8 load as CI4.
	uint64_t ci8_as_ci4_hits = 0;
	// Draw slots whose hit was dropped for a tile format/size mismatch.
	uint64_t formatsize_mismatch_drops = 0;
	// Draw slots served native because the view reads past the keyed window.
	uint64_t view_exceeds_key_draws = 0;
	// Draw slots whose hit was dropped by the stale-binding (load address) guard.
	uint64_t stale_binding_drops = 0;
	// Tiles at another TMEM offset invalidated by an overlapping load: hits
	// dropped, and (separately) tracked load origins dropped without a hit.
	uint64_t overlap_binding_drops = 0;
	uint64_t overlap_origin_drops = 0;
	// TLUT loads whose keying palette was read from the texture image base
	// rather than the load tile's offset address (the two differ).
	uint64_t tlut_image_base_loads = 0;
	// Texrects whose native-resolution snap was lifted at upscale > 1, and
	// the presented-pass bottom-edge round-up, split by whether a snap was
	// present (without one, only copy-mode rects round up).
	uint64_t texrect_snap_lifts = 0;
	uint64_t texrect_bottom_round_ups = 0;
	uint64_t texrect_bottom_round_ups_unsnapped = 0;
	// Draws sampling a replacement whose empty texels keep the surface.
	uint64_t cutout_surface_draws = 0;
	// Draw slots whose missing load origin was recovered from a peer tile.
	uint64_t load_origin_recoveries = 0;
	// Tiles re-pointed by SetTile that adopted another tile's tracked load.
	uint64_t repoint_origin_adoptions = 0;
	// Draw slots whose source-layout-qualified hit retired with its layout.
	uint64_t source_layout_retires = 0;
	// Draw-time compat lookups by why they ran: the tile had no keyed state,
	// had a miss, or had a hit whose source view re-keyed to a different key.
	// compat_rekey_confirmed counts re-keys that matched the existing hit, so
	// no lookup ran.
	uint64_t compat_lookups_unkeyed = 0;
	uint64_t compat_lookups_after_miss = 0;
	uint64_t compat_lookups_rekey = 0;
	uint64_t compat_rekey_confirmed = 0;
	// Draws with an upload miss on a sampled tile that skipped the compat lane
	// only because no loaded pack has compat or Jabo entries.
	uint64_t compat_gate_skipped_misses = 0;
	// Draw-time lookups served by a record that names only the palette or only
	// the texels of a CI texture.
	uint64_t compat_wildcard_hits = 0;
	// Hits found under a palette that was replaced before the draw.
	uint64_t stale_palette_retires = 0;
	// Pictures copied in strips and drawn whole from the pack.
	uint64_t picture_draws = 0;
	// Filtered texture rectangles that sample a replacement above 1x: the draws
	// hires_filtered_rectangle_offset() places (ADR-0010).
	uint64_t texrect_filtered_placements = 0;
	// Draw slots of texture rectangles missed at their tile's size and looked up
	// at the size they read, those found so, and those skipped because the same
	// load was already missed (rdp_hires_rect_read.hpp).
	uint64_t compat_read_size_lookups = 0;
	uint64_t compat_read_size_hits = 0;
	uint64_t compat_read_size_known_misses = 0;
};

// The hi-res bindless set. The backend's BindlessDescriptorPool only writes a
// set's descriptors in order from slot 0 (push_texture()/update()); residency
// reuses individual slots, so this writes one slot at a time.
class HiresBindlessSet
{
public:
	HiresBindlessSet(Vulkan::Device &device, Vulkan::BindlessDescriptorPoolHandle pool)
		: device(device), pool(std::move(pool))
	{
	}

	VkDescriptorSet get_descriptor_set() const
	{
		return pool->get_descriptor_set();
	}

	void set_texture(uint32_t slot, const Vulkan::ImageView &view);

private:
	Vulkan::Device &device;
	Vulkan::BindlessDescriptorPoolHandle pool;
};

// What a draw's replacement bindings ask of the renderer.
struct HiresDrawBinding
{
	// TEXEL0 is replaced and sampled (or copied): a texrect may drop its
	// native-resolution snap so the replacement rasterizes at full scale.
	bool lifts_tex_rect_snap = false;
	// A replaced texel feeds a src-alpha-over-memory final blend: the shading
	// stage kills ~0-alpha pixels as the HLE renderers packs target do.
	bool alpha_kill = false;
	bool replacements_attached = false;
	// A sampled tile of this draw has a GPU-visible replacement.
	bool samples_replacement = false;
	// The draw's blender weighs a colour by the combined alpha.
	bool blender_reads_alpha = false;
	// The component's counters, for rules decided after prepare_draw returns.
	HiresRuleCounters *rule_counters = nullptr;

	// For any texture rectangle: marks its queued setup so the shading stage
	// reconstructs replacement point samples as rectangle samples.
	void mark_tex_rect(TriangleSetup &queued_setup) const;
	// The draw's InstanceIndices::hires_flags: the alpha-kill mark (ADR-0018).
	uint8_t instance_flags(StaticRasterizationFlags normalized) const;
	// For a non-flipped texture rectangle: patches its queued setup.
	void lift_tex_rect_snap(TriangleSetup &queued_setup, unsigned upscaling) const;
	// Hi-res bits to add to the draw's normalized static raster state.
	StaticRasterizationFlags raster_flags(const StaticRasterizationState &normalized,
	                                      const ConstantCombinerInputs (&constants)[2]) const;
};

class HiresReplacement
{
public:
	explicit HiresReplacement(TileInfo (&tiles)[Limits::MaxNumTiles]);

	// Device support is fixed at initialization. Only a provider needs set 3.
	void init(Vulkan::Device *device, bool descriptor_indexing);
	void set_rdram(const uint8_t *host_rdram, size_t size);
	const uint8_t *host_rdram() const { return cpu_rdram; }
	// Called before keying reads host RDRAM, on the thread that processes
	// commands. A host that lets commands run ahead of earlier GPU work waits
	// here for output in [address, address + bytes). Null: nothing to wait for.
	using HostReadHook = void (*)(uint32_t address, uint32_t bytes);
	void set_host_read_hook(HostReadHook hook) { host_read_hook = hook; }
	// Attaching (or detaching, with nullptr) resets all bindings and counters.
	// Returns false when resources for the provider are unavailable; the
	// provider is then left detached.
	bool attach(const ReplacementProvider *provider);
	bool supported() const { return shader_supported; }
	bool attached() const { return replacement_provider != nullptr; }
	const HiresRuleCounters &rules() const { return rule_counters; }
	// Frame boundary, with no draw buffered. Uploads the images the worker has
	// finished, within the per-frame budget, and binds the tiles waiting on them.
	void begin_frame();

	// Configuration. These survive attach().
	void configure_gpu_budget(unsigned option_mb);
	// Selects the loader's wait policy for the next attach: the built-in
	// default (async), or PARALLEL_RDP_HIRES_LOAD=sync|async.
	void configure_loading();
	const HiresResidencyStatus &residency_status() const { return hires_residency_status; }
	void set_gliden64_compat_crc(bool enable);
	bool gliden64_compat_crc_enabled() const { return hires_gliden64_compat_crc_enabled; }
	// The frontend's dump sink, or nullptr. Survives attach(). Keys already
	// accepted are not offered again until the sink changes.
	void set_dump_sink(HiresDumpSink *sink);
	const HiresDumpCounters &dump_counters() const { return hires_dump_counters; }
	void set_filter(unsigned mode);
	// 0 = nearest, 1 = bilinear, 2 = trilinear (see HIRES_FILTER_* in shaders).
	unsigned filter_mode() const { return hires_filter_mode; }

	// Final summary, emitted once at teardown. Its line format is parsed by
	// tools/regression/run_scenarios.py and must stay stable.
	void log_summary() const;
	// Cumulative snapshot of the same counters, labelled with the presented
	// frame count so log parsers can tell it apart from the final summary.
	void log_summary_periodic(uint64_t frame) const;
	// The lookup and hit counters the summaries report, for RDP coverage.
	CoverageHiresTotals coverage_totals() const;

	// RDP texture-memory events, in command order.
	// SetTile, before the renderer stores the new descriptor.
	void tile_set(unsigned tile, const TileMeta &meta);
	// Forgets what each tile and the TLUT were loaded from, as at power-on.
	// Resident images and lookup counters are a cache and statistics and stay.
	void power_on();
	// A savestate replaced the 4 KB of TMEM: take over its palette, and find the
	// images of its textures again by the loads they came from. Null: the state
	// does not name them, and each tile draws the game's texture until its next
	// load.
	void tmem_restored(const uint8_t *tmem, const uint8_t *loads);
	void save_texture_loads(uint8_t *out) const { texture_loads.save(out); }
	// Start of one TMEM load iteration, before it is decomposed for upload.
	void tmem_load_begin(unsigned tile);
	// The same iteration once decomposed: tmem_address is where it writes TMEM
	// and rdram_pitch the RDRAM row pitch in texels the RDP walks.
	// The renderer splits a LoadTile whose TMEM span exceeds one wrap into
	// row-aligned iterations: 4 KiB, or 2 KiB for YUV, which writes both TMEM
	// halves at once. tmem_offset is an iteration's byte offset (first row
	// times the tile stride) within the load, 0 for the first or only one.
	// Each iteration is keyed over its own rows and replaces the tile's
	// binding, so a split load ends up keyed over its last iteration.
	void tmem_load(unsigned tile, const LoadTileInfo &info, uint32_t tmem_offset,
	               int32_t tmem_address, int32_t rdram_pitch);

	// A draw sampling tile `tile` (and its TEXEL1 peer) with these raster flags,
	// after the renderer has deduced its texture state. Settles the draw's
	// bindings in the tiles' TileInfo::replacement and marks them used.
	// rect_read is what a texture rectangle reads, invalid for other draws.
	HiresDrawBinding prepare_draw(uint32_t tile, StaticRasterizationFlags raster_flags,
	                              const DepthBlendState &depth_blend, const detail::HiresRectRead &rect_read);
	// Whether pictures copied in strips can have replacements.
	bool replaces_pictures() const
	{
		return replacement_provider && replacement_provider->has_picture_entries();
	}
	// Which palette bytes the loaded packages' CI4 keys cover.
	detail::HiresCI4PaletteKeys ci4_palette_keys() const
	{
		return replacement_provider ? replacement_provider->ci4_palette_keys() : detail::HiresCI4PaletteKeys::Normal;
	}
	// The replacement of a whole picture, named by the checksum of its rows.
	// The view is null when the pack has none or it is still loading. It is
	// valid until the next frame context.
	struct PictureImage
	{
		const Vulkan::ImageView *view = nullptr;
		uint32_t width = 0, height = 0;
	};
	PictureImage picture_image(const detail::HiresPictureCopy::Picture &picture);

	// Binds the replacement descriptor set for a rasterization pass.
	void bind(Vulkan::CommandBuffer &cmd) const;

private:
	struct ReplacementTileState;
	void emit_hires_summary(const char *label, bool include_duplicate_diagnostics) const;
	void touch_bound_tiles();

	bool init_hires_resources(unsigned requested_capacity);
	enum class HiresNativeChecksumDetailClass : uint8_t
	{
		Exact = 0,
		IdentityAssisted,
		GenericFallback
	};
	struct HiresKey;
	template <typename Decode>
	bool load_hires_descriptor(HiresKey key, uint16_t drawn_formatsize, ReplacementMeta &meta, Decode decode);
	// A decoded replacement: RGBA8 mip levels, level 0 first. Built by the
	// worker; the drawing thread only uploads it.
	struct HiresDecodedImage
	{
		unsigned width = 0, height = 0;
		std::vector<std::vector<uint8_t>> levels;
	};
	// Leaves out the `skip` largest levels.
	static bool build_hires_decoded_image(ReplacementImage &replacement, unsigned skip, bool fill_edges, HiresDecodedImage &decoded);
	// Loader callbacks, on the drawing thread.
	bool upload_hires_slot(uint32_t slot, HiresDecodedImage &decoded);
	void submit_hires_uploads();
	void evict_hires_slot(uint32_t slot);
	void bind_hires_slot(uint32_t slot);
	void drop_hires_slot(uint32_t slot);
	void account_hires_load_time(uint64_t start_ns);
	// The slot a tile is bound to or waiting on, else the invalid index.
	uint32_t hires_tile_slot(unsigned tile) const;
	bool resolve_hires_compat_replacement_descriptor(uint64_t checksum64, uint16_t formatsize, ReplacementMeta &meta);
	bool resolve_hires_compat_replacement_descriptor(uint64_t checksum64, uint16_t formatsize, uint64_t selector_checksum64, ReplacementMeta &meta, const ReplacementPalette *palette = nullptr);
	bool resolve_hires_jabo_replacement_descriptor(uint64_t key_lo, uint64_t key_hi, uint16_t formatsize, ReplacementMeta &meta);
	bool resolve_hires_jabo_draw_candidate(const TileMeta &tile_meta, const detail::HiresCompatView &view,
	                                       uint64_t rice_checksum64, bool tlut_ia16, ReplacementResolution *out,
	                                       uint64_t *source_hash);
	// What the packages hold for one view of a tile's load.
	struct HiresDrawKey
	{
		ReplacementResolution resolution = {};
		// The key it was found under, the strong one if `strong`.
		uint64_t checksum64 = 0;
		uint64_t jabo_source_hash = 0;
		bool strong = false;
		bool jabo = false;
	};
	bool resolve_hires_draw_key(const TileMeta &meta, const detail::HiresCompatView &view, uint64_t checksum64,
	                            bool tlut_ia16, detail::HiresStrongHashMemo &strong_memo, HiresDrawKey &key);
	uint64_t hires_jabo_binding_hash(const TileMeta &tile_meta, const detail::HiresCompatView &view, bool tlut_ia16) const;
	bool resolve_hires_native_checksum_replacement_descriptor(uint64_t checksum64, uint16_t formatsize, uint64_t selector_checksum64, ReplacementMeta &meta, HiresNativeChecksumDetailClass detail_class = HiresNativeChecksumDetailClass::Exact);
	bool resolve_hires_sampled_replacement_descriptor(uint32_t sampled_fmt,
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
	                                                 ReplacementMeta &meta);
	bool resolve_hires_provider_resolution_descriptor(const ::RDP::ReplacementResolution &resolution,
	                                                  uint16_t formatsize,
	                                                  uint32_t orig_w,
	                                                  uint32_t orig_h,
	                                                  ReplacementMeta &meta,
	                                                  uint64_t *resolved_selector_checksum64 = nullptr,
	                                                  const ReplacementPalette *palette = nullptr);
	void apply_hires_tile_binding(unsigned tile, const ReplacementTileState &state);
	// Keys the texels of one load, as they are in RDRAM now, and looks them up.
	ReplacementTileState key_texture_load(const TileMeta &meta, const LoadTileInfo &info, int32_t rdram_pitch);
	detail::HiresLoadTileSource load_tile_source(const detail::TextureLoad &load) const;
	// Load-origin and source tracking and the draw-time key run for a provider
	// or a dump sink; lookups and bindings need the provider.
	bool keying_active() const { return replacement_provider != nullptr || hires_dump_sink != nullptr; }
	bool dump_only() const { return replacement_provider == nullptr && hires_dump_sink != nullptr; }
	bool compat_keying_active() const { return hires_gliden64_compat_crc_enabled || dump_only(); }
	void offer_hires_dump(const TileMeta &meta, const detail::HiresCompatView &view, uint64_t checksum64,
	                      StaticRasterizationFlags raster_flags);
	void clear_hires_tile_binding(unsigned tile);

	TileInfo (&tiles)[Limits::MaxNumTiles];
	Vulkan::Device *device = nullptr;
	const uint8_t *cpu_rdram = nullptr;
	size_t rdram_size = 0;
	HostReadHook host_read_hook = nullptr;
	void before_host_read(uint32_t address, uint32_t bytes) const
	{
		if (host_read_hook)
			host_read_hook(address, bytes);
	}
	// The rows a key hashes, each at least row_stride bytes apart.
	void before_host_read_rows(uint32_t address, uint32_t width, uint32_t height, TextureSize size, uint32_t row_stride) const
	{
		const uint32_t row_bytes = std::max(detail::compute_hires_texture_row_bytes(width, size), row_stride);
		if (height)
			before_host_read(address, row_stride * (height - 1) + row_bytes);
	}
	bool shader_supported = false;
	const ReplacementProvider *replacement_provider = nullptr;
	bool hires_gliden64_compat_crc_enabled = false;
	HiresDumpSink *hires_dump_sink = nullptr;
	std::unordered_set<detail::HiresDumpKey, detail::HiresDumpKeyHash> hires_dumped_keys;
	HiresDumpCounters hires_dump_counters;
	unsigned hires_filter_mode = 2;

	struct ReplacementTileState
	{
		uint64_t checksum64 = 0;
		uint64_t upload_checksum64 = 0;
		uint64_t selector_checksum64 = 0;
		uint16_t formatsize = 0;
		uint16_t orig_w = 0;
		uint16_t orig_h = 0;
		// Dimensions the checksum key was computed over (orig_w/orig_h get
		// rebased to the rendering view at draw time; these do not).
		uint16_t key_w = 0;
		uint16_t key_h = 0;
		// TMEM bytes per row of a key made at the draw, 0 for one made at the upload
		// or over LoadTile source rows.
		uint16_t key_tmem_stride = 0;
		uint16_t repl_w = 0;
		uint16_t repl_h = 0;
		uint32_t vk_image_index = 0xffffffffu;
		// RDRAM texture-image base the key was computed against. Serving is
		// only legitimate while the tile's TMEM region still holds a load
		// from this address; a differing hires_rdram_load_addr means the
		// binding describes overwritten texels (stale-binding guard).
		uint32_t keyed_rdram_addr = 0;
		// Nonzero for a Jabo binding: hires_jabo_source_hash of the texels and
		// palette its MD5 was computed from. The binding is kept only while
		// that hash still matches, since the Rice key does not cover them all.
		uint64_t jabo_source_hash = 0;
		uint64_t indexed_palette_hash = 0;
		// The palette entries upload_checksum64 covers, 0 for a key without a
		// palette, and the tlut_serial it was last known to match.
		uint32_t tlut_serial = 0;
		uint16_t palette_entries = 0;
		detail::HiresCI4PaletteBinding ci4_palette;
		// Found for a view larger than the load's first key, so each other view of
		// the load is looked up under its own key too.
		bool keyed_per_view = false;
		// Found at the size a texture rectangle reads, not the tile's.
		bool keyed_to_read = false;
		// The key or live admission depended on qualified LoadTile source rows.
		bool source_layout_binding = false;
		bool valid = false;
		bool hit = false;
	};
	ReplacementTileState replacement_tiles[Limits::MaxNumTiles] = {};
	// What TileInfo::replacement will hold once the tile's image is resident.
	// At most one of the two is set for a tile; under the sync policy this one
	// never is.
	TileReplacementMeta pending_bindings[Limits::MaxNumTiles] = {};
	uint32_t hires_rdram_load_addr[Limits::MaxNumTiles] = {};
	detail::HiresLoadTileSource hires_load_tile_source[Limits::MaxNumTiles] = {};
	// Kept only while keying is active.
	detail::HiresResidentLoads hires_resident_loads;
	// The same history for a savestate, whatever keys: see TextureLoads.
	detail::TextureLoads texture_loads;
	uint8_t tlut_shadow[512] = {};
	uint8_t tlut_tmem_shadow[2048] = {};
	bool tlut_shadow_valid = false;
	// Counts the changes of tlut_shadow's contents.
	uint32_t tlut_serial = 0;
	uint64_t hires_lookup_total = 0;
	uint64_t hires_lookup_hits = 0;
	uint64_t hires_lookup_misses = 0;
	uint64_t hires_descriptor_sampled_resolutions = 0;
	uint64_t hires_descriptor_sampled_family_singleton_resolutions = 0;
	uint64_t hires_descriptor_sampled_ordered_surface_singleton_resolutions = 0;
	uint64_t hires_descriptor_sampled_exact_selector_resolutions = 0;
	uint64_t hires_descriptor_native_checksum_resolutions = 0;
	uint64_t hires_descriptor_native_checksum_exact_resolutions = 0;
	uint64_t hires_descriptor_native_checksum_identity_assisted_resolutions = 0;
	uint64_t hires_descriptor_native_checksum_generic_fallback_resolutions = 0;
	uint64_t hires_descriptor_compat_resolutions = 0;
	detail::HiresStrongHashMemo hires_strong_memo[Limits::MaxNumTiles];
	detail::HiresStrongHashMemo hires_strong_read_memo;
	detail::HiresRectReadMemo hires_rect_read_memo[Limits::MaxNumTiles];
	std::vector<uint8_t> hires_strong_scratch;
	uint64_t hires_strong_draw_hits = 0;
	uint64_t hires_compat_draw_time_hits = 0;
	uint64_t hires_compat_draw_time_ci_attempts = 0;
	uint64_t hires_compat_draw_time_ci_hits = 0;
	// Jabo MD5 lane: runs after a draw-time Rice miss, only for packages with
	// Jabo records. The memo maps draw views to MD5s and is bounded by clearing.
	bool hires_jabo_lane_enabled = false;
	uint64_t hires_jabo_draw_hits = 0;
	uint64_t hires_jabo_draw_misses = 0;
	uint64_t hires_jabo_md5_computations = 0;
	uint64_t hires_jabo_memo_hits = 0;
	HiresRuleCounters rule_counters;
	std::unordered_map<detail::HiresJaboMemoKey, std::array<uint8_t, 16>, detail::HiresJaboMemoKeyHash> hires_jabo_memo;
	std::vector<uint8_t> hires_jabo_scratch;
	enum class HiresKeySource : uint8_t
	{
		Generic = 0,
		NativeSampled = 1,
		Compat = 2,
		NativeChecksum = 3,
		GenericNative = 4,
		GenericCompat = 5,
		Jabo = 6
	};

	struct HiresKey
	{
		uint64_t checksum64 = 0;
		uint16_t formatsize = 0;
		uint64_t selector_checksum64 = 0;
		uint64_t indexed_palette_hash = 0;
		HiresKeySource source = HiresKeySource::Generic;
		uint32_t sampled_fmt = 0;
		uint32_t sampled_siz = 0;
		uint32_t sampled_tex_offset = 0;
		uint32_t sampled_stride = 0;
		uint32_t sampled_width = 0;
		uint32_t sampled_height = 0;
		uint32_t sampled_low32 = 0;
		uint32_t sampled_palette_crc = 0;
		// From the format drawn: a pack's own key may carry none.
		bool fill_edges = false;

		bool operator==(const HiresKey &other) const
		{
			return checksum64 == other.checksum64 && formatsize == other.formatsize &&
			       selector_checksum64 == other.selector_checksum64 &&
			       indexed_palette_hash == other.indexed_palette_hash &&
			       source == other.source &&
			       sampled_fmt == other.sampled_fmt &&
			       sampled_siz == other.sampled_siz &&
			       sampled_tex_offset == other.sampled_tex_offset &&
			       sampled_stride == other.sampled_stride &&
			       sampled_width == other.sampled_width &&
			       sampled_height == other.sampled_height &&
			       sampled_low32 == other.sampled_low32 &&
			       sampled_palette_crc == other.sampled_palette_crc &&
			       fill_edges == other.fill_edges;
		}
	};

	struct HiresKeyHasher
	{
		size_t operator()(const HiresKey &key) const
		{
			return size_t(key.checksum64 ^ (uint64_t(key.formatsize) << 48) ^
			              key.selector_checksum64 ^ key.indexed_palette_hash ^ (uint64_t(key.source) << 60) ^
			              (uint64_t(key.sampled_fmt) << 2) ^
			              (uint64_t(key.sampled_siz) << 6) ^
			              (uint64_t(key.sampled_tex_offset) << 10) ^
			              (uint64_t(key.sampled_stride) << 14) ^
			              (uint64_t(key.sampled_width) << 18) ^
			              (uint64_t(key.sampled_height) << 22) ^
			              (uint64_t(key.sampled_low32) << 26) ^
			              (uint64_t(key.sampled_palette_crc) << 30));
		}
	};

	// Per slot. The dimensions are known from reservation; the image is set
	// while the slot is resident.
	struct HiresSlotImage
	{
		Vulkan::ImageHandle image;
		uint16_t repl_w = 0;
		uint16_t repl_h = 0;
		// How many of the replacement's largest levels were left out.
		uint8_t skipped = 0;
	};

	struct HiresResources
	{
		std::unique_ptr<HiresBindlessSet> bindless_pool;
		Vulkan::ImageHandle fallback_image;
		std::vector<HiresSlotImage> images;
		unsigned capacity = 0;
	} hires_resources;
	// Configuration survives provider/cache resets.
	HiresResidencyStatus hires_residency_status;
	detail::HiresLoadPolicy hires_load_policy = detail::HiresDefaultLoadPolicy;
	uint64_t hires_upload_bytes_per_frame = detail::HiresUploadBytesPerFrame;
	uint64_t hires_frame = 0;
	detail::HiresSettleTracker hires_settle;
	// The uploads recorded since the last submission, if any.
	Vulkan::CommandBufferHandle hires_upload_cmd;
	unsigned hires_heap_index = 0;
	bool hires_memory_budget_supported = false;
	// Owns the slot table, the residency accounting and the decode workers.
	// Declared last: its destructor waits for the workers, whose jobs read the
	// provider but nothing else of this object.
	detail::HiresLoader<HiresKey, HiresKeyHasher, HiresDecodedImage> hires_loader;
};
}
