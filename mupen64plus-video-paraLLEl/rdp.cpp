#include "rdp.hpp"
#include "rdp_command_ingest.hpp"
#include "rdp_frame_mapping.hpp"
#include "rdp_init_policy.hpp"
#include "rdp_load_scissor.hpp"
#include "rdp_rdram_access.hpp"
#include "ri/rdram_guard.h"
#include "rdp/rdp_time.h"
#ifdef RDRAM_GUARD_TRAP
extern "C" {
#include "ri/rdram_guard_trap.h"
}
#endif
#include "savestate_timing.hpp"
#include "timeline_trace_file.hpp"
#include "rdp_hires_dump_writer.hpp"
#include "Gfx #1.3.h"
#include "parallel.h"
#include "z64.h"
#include "parallel-rdp/parallel-rdp/rdp_hires_runtime_policy.hpp"
#include "parallel-rdp/parallel-rdp/rdp_hires_capability_policy.hpp"
#include "parallel-rdp/parallel-rdp/utf8_file.hpp"
#include <assert.h>
#include <stdlib.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <chrono>
#include <future>
#include <cstdio>

using namespace Vulkan;
using namespace std;

extern retro_log_printf_t log_cb;
extern retro_environment_t environ_cb;

namespace RDP
{
const struct retro_hw_render_interface_vulkan *vulkan;

static int cmd_cur;
static int cmd_ptr;
static uint32_t cmd_data[0x00040000 >> 2];
static uint64_t pending_timeline_value, timeline_value;

static unique_ptr<Util::TimelineTraceFile> timeline_trace_file;
static detail::SaveTiming save_timing;

// Renderer state a load (or a power-on) gave while no renderer existed: before
// the first context reset, or between a context destroy and the next reset.
// The savestate hooks stay attached for the whole content session, so a save
// in that window reports this, and the next renderer starts from it.
static struct PendingRendererState
{
	bool has_noise = false;
	uint32_t noise = 0;
	bool has_vi = false;
	uint8_t vi[VIFrameState::savestate_size] = {};
	// The loaded state's VI registers, when the load gave them (has_vi_registers).
	bool has_vi_registers = false;
	uint32_t vi_registers[unsigned(VIRegister::Count)] = {};
	std::vector<uint8_t> live_rdp, texture_loads;
	std::vector<uint8_t> hidden; // packed; empty: power-on 3s
} pending_state;

// For the globals that own Vulkan objects: only deinit() releases them. The
// process can exit without it: RetroArch calls exit() from its signal handler
// when it is told twice to quit and has not, for instance because the core
// hangs. Destructors of globals would then run in reverse order of definition,
// the device's before the command processor's, which waits on the device; and
// they would take locks the interrupted thread may hold.
template <typename T>
static T &released_by_deinit()
{
	return *new T;
}

static unique_ptr<CommandProcessor> &frontend = released_by_deinit<unique_ptr<CommandProcessor>>();

// RDRAM each accepted command may access, marked in the core's guard so that
// later writers wait for it (ri/rdram_guard.h). Emulation thread only.
static detail::RdramAccessTracker rdram_access;

static detail::ScissorKeeper scissor_keeper;

// Set at init when hi-res keying runs on the emulation thread under the
// guard (COMMAND_PROCESSOR_FLAG_SINGLE_THREADED_COMMANDS_BIT).
static bool hires_keying_inline;

static void drain_accepted_commands()
{
	if (frontend)
		frontend->idle();
}

static int accepted_commands_reached(uint64_t timeline)
{
	return !frontend || frontend->timeline_reached(timeline);
}

static void wait_accepted_commands(uint64_t timeline)
{
	if (frontend)
		frontend->wait_for_timeline(timeline);
}

static void accepted_commands_released()
{
	if (frontend)
		frontend->release_scanout_memory();
}

// The timeline value the last frame signalled just before its scanout, and
// whether commands were accepted since.
static uint64_t timeline_before_scanout;
static bool accepted_since_scanout;

static void send_scissor(const uint32_t *words)
{
	if (!words || !frontend)
		return;
	rdram_access.observe(words, rdram_guard_generation(), [](uint32_t, uint32_t, detail::RdramAccess) {});
	accepted_since_scanout = true;
	frontend->enqueue_command(2, words);
}

static void finish_accepted_commands()
{
	if (!frontend)
		return;
	if (accepted_since_scanout)
		frontend->idle();
	else
		frontend->wait_for_timeline(timeline_before_scanout);
}

static const rdram_guard_renderer guard_renderer = {
	drain_accepted_commands, accepted_commands_reached, wait_accepted_commands, accepted_commands_released,
	finish_accepted_commands,
};

static void apply_pending_renderer_state()
{
	if (pending_state.has_noise)
		frontend->set_noise_state(pending_state.noise);
	if (pending_state.has_vi)
		frontend->set_vi_frame_state(VIFrameState::from_savestate(pending_state.vi),
		                             pending_state.has_vi_registers ? pending_state.vi_registers : nullptr);
	if (!pending_state.live_rdp.empty())
		frontend->load_live_state(pending_state.live_rdp.data(),
		                          pending_state.texture_loads.empty() ? nullptr : pending_state.texture_loads.data());
	if (!pending_state.hidden.empty())
		frontend->load_hidden_rdram(pending_state.hidden.data(), pending_state.hidden.size());
	pending_state = {};
}
static unique_ptr<Device> &device = released_by_deinit<unique_ptr<Device>>();
static unique_ptr<Context> &context = released_by_deinit<unique_ptr<Context>>();
// The device came from libretro negotiation v1, on which the backend enables
// no Vulkan 1.2 features (descriptor indexing included).
static bool legacy_negotiation;
// Starts as the text for a frontend that never got as far as init().
static const char *no_picture = detail::NoPictureVulkan;
// Set when the device is only there to show a message (make_message_device).
static const char *message_device_reason;
static QueryPoolHandle &begin_ts = released_by_deinit<QueryPoolHandle>();
static QueryPoolHandle &end_ts = released_by_deinit<QueryPoolHandle>();

static vector<retro_vulkan_image> &retro_images = released_by_deinit<vector<retro_vulkan_image>>();
static vector<ImageHandle> &retro_image_handles = released_by_deinit<vector<ImageHandle>>();
unsigned width, height;
unsigned overscan;
unsigned upscaling = 1;
unsigned downscaling_steps = 0;
bool native_texture_lod = false;
bool native_tex_rect = true;
bool divot_filter = true, gamma_dither = true;
bool vi_aa = true, vi_scale = true, dither_filter = true;
bool interlacing = true;
bool hires_textures = false;
unsigned hires_filter = 2;
unsigned hires_memory_mb = 0;
bool hires_dump = false;
bool commands_on_emulation_thread = false;
string hires_cache_path;
string hires_ident, hires_gliden_name;
static detail::HiresPackageSelection hires_selection;

static unsigned hires_messages_sent = 0;

enum HiresMessage { PackLoaded, NoPack, PackRejected, GPUUnsupported, BudgetFull, ReadErrors, PackOverlap, PackNeedsRestart, PackIndexing, PackUnmatched };

// Frames a loaded pack has been in use without one of its textures being asked
// for. Boot logos and menus are often missing from a pack, a whole minute of a
// game is not.
static unsigned hires_unmatched_frames = 0;
constexpr unsigned HiresUnmatchedFramesLimit = 60 * 60;

void reset_hires_messages()
{
	hires_messages_sent = 0;
	hires_unmatched_frames = 0;
}

// Packs are on by default, so most sessions have none and that is no news.
// Someone who turns the option on during a game gets an answer.
static bool hires_enabled_live;

static void show_message(const char *text)
{
	retro_message_ext extended = { text, 6000, 1, RETRO_LOG_INFO,
	                               RETRO_MESSAGE_TARGET_OSD, RETRO_MESSAGE_TYPE_NOTIFICATION, -1 };
	if (environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE_EXT, &extended))
		return;
	retro_message message = { text, 360 };
	environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
}

static void hires_message_once(HiresMessage event, const char *text)
{
	if (hires_messages_sent & (1u << event))
		return;
	hires_messages_sent |= 1u << event;
	// A report comes with the log, not with what was on the screen.
	log_cb(event == PackLoaded || event == PackIndexing ? RETRO_LOG_INFO : RETRO_LOG_WARN, "%s\n", text);
	show_message(text);
}

// The files below a pack directory, which may hold a whole extracted archive.
// Its texture folders can have tens of thousands of files that no rule names
// one by one, so of the pictures only the first of each sort is kept: one of
// this game, one of another game, one of a Project64 pack, one that is no game
// texture.
static void read_hires_directory(const string &root, const string &below, unsigned depth, const string &game,
                                 vector<string> &files, const std::atomic<bool> *cancel)
{
	vector<string> names;
	utf8::list_directory(root + "/" + below, names);
	bool seen[4] = {};
	for (const auto &name : names)
	{
		if (cancel && *cancel)
			return;
		if (name[0] == '.')
			continue;
		const bool pack = detail::hires_has_suffix(name, ".phrb") || detail::hires_has_suffix(name, ".hts") ||
		                  detail::hires_has_suffix(name, ".htc") || detail::hires_is_archive(name);
		const bool md5 = detail::hires_is_md5_texture_name(name);
		const bool texture = detail::hires_has_suffix(name, ".png") || detail::hires_has_suffix(name, ".dds") ||
		                     detail::hires_has_suffix(name, ".bmp") || md5;
		const unsigned sort = md5 ? 3 : !detail::hires_is_texture_name(name) ? 2 : detail::hires_is_texture_name(name, game) ? 0 : 1;
		if (texture && seen[sort])
			continue;
		utf8::FileInfo info;
		if (!utf8::file_info(root + "/" + below + name, info))
			continue;
		if (info.kind == utf8::FileInfo::Kind::Directory && depth > 1)
			read_hires_directory(root, below + name + "/", depth - 1, game, files, cancel);
		else if (info.kind == utf8::FileInfo::Kind::File && (pack || texture))
		{
			files.push_back(below + name);
			seen[sort] = seen[sort] || texture;
		}
	}
}

// All matching and ordering decisions remain in the MIT policy.
static void read_hires_listing(const string &root, const string &gliden_name, vector<detail::HiresListingEntry> &listing,
                               const std::atomic<bool> *cancel)
{
	vector<string> entries;
	utf8::list_directory(root, entries);
	for (const auto &entry : entries)
	{
		if (entry[0] == '.')
			continue;
		const string path = root + "/" + entry;
		utf8::FileInfo info;
		if (!utf8::file_info(path, info) || info.kind == utf8::FileInfo::Kind::Other)
			continue;
		detail::HiresListingEntry item;
		item.path = path;
		item.directory = info.kind == utf8::FileInfo::Kind::Directory;
		if (item.directory)
			read_hires_directory(path, "", detail::HIRES_LISTING_DEPTH, detail::hires_ascii_fold(gliden_name), item.files, cancel);
		listing.push_back(std::move(item));
	}
}

struct PackageSearch
{
	detail::HiresPackageSelection selection;
	HiresPackages packages;
};

// Which files belong to this game; reads directories, not packages.
static detail::HiresPackageSelection select_hires_files(const string &system_dir, const string &ident,
                                                        const string &gliden_name, const string &override_path,
                                                        const std::atomic<bool> *cancel = nullptr)
{
	auto selection = detail::resolve_hires_cache_path(true, system_dir, ident,
	                                             gliden_name, override_path.c_str(), {});
	if (selection.paths.empty() && !system_dir.empty() && !ident.empty())
	{
		vector<detail::HiresListingEntry> listing;
		read_hires_listing(system_dir + "/parallel-n64/hires", gliden_name, listing, cancel);
		selection = detail::resolve_hires_cache_path(true, system_dir, ident,
		                                             gliden_name, override_path.c_str(), listing);
		for (const auto &source : detail::hires_legacy_sources(system_dir, gliden_name))
		{
			if (source.directory ? utf8::is_directory(source.path) : utf8::is_file(source.path))
			{
				const bool readable = !detail::hires_ident_is_shared(ident, gliden_name);
				(readable && selection.paths.empty() ? selection.paths : selection.unconverted).push_back(source.path);
			}
		}
	}
	return selection;
}

static PackageSearch find_hires_packages(string system_dir, string ident, string gliden_name, string override_path,
                                         const std::atomic<bool> *cancel = nullptr, std::atomic<bool> *found = nullptr)
{
	PackageSearch result;
	result.selection = select_hires_files(system_dir, ident, gliden_name, override_path, cancel);
	if (found)
		*found = !result.selection.paths.empty();
	result.packages = load_hires_packages(result.selection.paths, cancel, gliden_name);
	return result;
}

static void note_hires_dump_scope();

static void apply_hires_search(PackageSearch result)
{
	hires_selection = std::move(result.selection);
	for (const auto &path : hires_selection.different_game)
		log_cb(RETRO_LOG_WARN, "Hi-res pack for a different game (not loaded): %s; expected ident=%s.\n", path.c_str(), hires_ident.c_str());
	for (const auto &path : hires_selection.near_misses)
		log_cb(RETRO_LOG_WARN, "Hi-res near miss (not loaded): %s; expected ident=%s.\n", path.c_str(), hires_ident.c_str());
	for (const auto &path : hires_selection.unconverted)
		log_cb(RETRO_LOG_INFO, "Hi-res unconverted pack: %s.\n", path.c_str());
	for (const auto &path : hires_selection.archives)
		log_cb(RETRO_LOG_INFO, "Hi-res pack still in an archive: %s.\n", path.c_str());
	hires_unmatched_frames = 0;
	frontend->apply_hires_packages(std::move(result.packages), hires_memory_mb);
	if (frontend->get_hires_pack_status().state == HiresPackState::Loaded)
		log_cb(RETRO_LOG_INFO, "Hi-res textures enabled (path=%s, filter=%u).\n",
		       hires_selection.paths.front().c_str(), hires_filter);
	note_hires_dump_scope();
}

static void show_hires_status()
{
	if (!hires_textures || !frontend)
		return;
	const auto &pack = frontend->get_hires_pack_status();
	const auto &residency = frontend->get_hires_residency_status();
	char message[1024];
	if (!pack.rejected_path.empty())
	{
		std::snprintf(message, sizeof(message), "Hi-res textures: %s not loaded (%s)",
		              detail::hires_path_filename(pack.rejected_path).c_str(),
		              pack.load_error == ReplacementLoadStatus::UnsupportedVersion ?
		                  "unsupported PHRB version; reconvert the pack or use a newer core" :
		              pack.rejected_reason.empty() ? "unreadable or damaged" : pack.rejected_reason.c_str());
		hires_message_once(PackRejected, message);
	}
	if (pack.state == HiresPackState::Loaded)
	{
		const string budget = residency.budget ?
		    std::to_string(residency.budget / (1024 * 1024)) + " MB memory budget" : "unlimited memory budget";
		const auto count = pack.packages.size();
		const auto folder = pack.loaded_path.substr(0, pack.loaded_path.find_last_of("/\\"));
		const auto others = count > 1 ? " and " + std::to_string(count - 1) + " more" : string();
		std::snprintf(message, sizeof(message), "Hi-res textures: \"%s\"%s from folder \"%s\" - %zu texture%s, %s",
		              detail::hires_path_filename(pack.loaded_path).c_str(), others.c_str(),
		              detail::hires_path_filename(folder).c_str(), pack.entries,
		              pack.entries == 1 ? "" : "s", budget.c_str());
		hires_message_once(PackLoaded, message);
		for (const auto &package : pack.packages)
			if (package.mostly_hidden())
			{
				const auto hider = package.multiple_hiders ? string("later packs") :
				                   "\"" + detail::hires_path_filename(package.hidden_by) + "\"";
				std::snprintf(message, sizeof(message), "Hi-res textures: \"%s\" is mostly hidden by %s. Later names win. Remove one, or rename to change the order.",
				              detail::hires_path_filename(package.path).c_str(), hider.c_str());
				hires_message_once(PackOverlap, message);
				break;
			}
		if (!residency.any_match() && ++hires_unmatched_frames == HiresUnmatchedFramesLimit)
		{
			std::snprintf(message, sizeof(message), "Hi-res textures: none of the textures in \"%s\" has matched this game yet. The pack may be for another game or version.",
			              detail::hires_path_filename(pack.loaded_path).c_str());
			hires_message_once(PackUnmatched, message);
			log_cb(RETRO_LOG_WARN, "Hi-res pack in use for %u frames without a match: %s.\n", hires_unmatched_frames, pack.loaded_path.c_str());
		}
	}
	else if (pack.state == HiresPackState::NotFound)
	{
		const char *override_path = getenv("PARALLEL_RDP_HIRES_CACHE_PATH");
		const bool set_up = (override_path && *override_path) || !hires_selection.different_game.empty() ||
		                    !hires_selection.near_misses.empty() || !hires_selection.unconverted.empty() ||
		                    !hires_selection.archives.empty() || !hires_selection.unnamed.empty();
		if (!set_up && !hires_enabled_live)
			return;
		if (override_path && *override_path)
			std::snprintf(message, sizeof(message), "Hi-res textures: no pack in %s", override_path);
		else if (!hires_selection.different_game.empty())
			std::snprintf(message, sizeof(message), "Hi-res textures: \"%s\" contains a pack for a different game. This game's ident is \"%s\".",
			              detail::hires_path_filename(hires_selection.different_game.front()).c_str(), hires_ident.c_str());
		else if (!hires_selection.near_misses.empty())
			std::snprintf(message, sizeof(message), "Hi-res textures: \"%s\" was not loaded. This game's folder must be named \"%s\".",
			              detail::hires_path_filename(hires_selection.near_misses.front()).c_str(), hires_ident.c_str());
		else if (!hires_selection.unconverted.empty())
			std::snprintf(message, sizeof(message), "Hi-res textures: \"%s\" is in a form this core cannot read yet. If the pack also comes as .hts, .htc or picture files, use those; tools/hts2phrb.py converts others.",
			              detail::hires_path_filename(hires_selection.unconverted.front()).c_str());
		// Before the archives: one of them may be what this folder came out of.
		else if (!hires_selection.unnamed.empty())
			std::snprintf(message, sizeof(message), "Hi-res textures: \"%s\" does not say which game it is for. If it is for this one, name its folder \"%s\".",
			              detail::hires_path_filename(hires_selection.unnamed.front()).c_str(), hires_ident.c_str());
		else if (!hires_selection.archives.empty())
			std::snprintf(message, sizeof(message), "Hi-res textures: \"%s\" is still an archive. Extract it where it is and start the game again.",
			              detail::hires_path_filename(hires_selection.archives.front()).c_str());
		else if (hires_ident.empty())
			std::snprintf(message, sizeof(message), "Hi-res textures: this ROM has no name or game code in its header.");
		else
			std::snprintf(message, sizeof(message), "Hi-res textures: no pack for \"%s\" in system/parallel-n64/hires/",
			              hires_ident.c_str());
		hires_message_once(NoPack, message);
	}
	else if (pack.state == HiresPackState::Unsupported)
		hires_message_once(GPUUnsupported, "Hi-res textures: the graphics card cannot show them. It has too little free memory or lacks a feature they need.");
	if (residency.outgrown)
	{
		std::snprintf(message, sizeof(message), "Hi-res textures exceed the %llu MB memory budget; some show in lower or original resolution. Raise \"Texture Pack Memory\".",
		              (unsigned long long)(residency.budget / (1024 * 1024)));
		hires_message_once(BudgetFull, message);
	}
	if (residency.decode_failures)
	{
		std::snprintf(message, sizeof(message), "Hi-res textures: %llu texture%s could not be read; the pack may be damaged",
		              (unsigned long long)residency.decode_failures, residency.decode_failures == 1 ? "" : "s");
		hires_message_once(ReadErrors, message);
	}
}

void process_commands()
{
	detail::CommandIngestState state = {};
	state.cmd_cur = cmd_cur;
	state.cmd_ptr = cmd_ptr;
	state.cmd_data = cmd_data;

	detail::CommandIngestHooks hooks = {};
	hooks.frontend_available = bool(frontend);

	struct CallbackState
	{
		CommandProcessor *frontend = nullptr;
	} cb_state;
	cb_state.frontend = frontend.get();
	hooks.userdata = &cb_state;

	hooks.enqueue_command = [](void *userdata, unsigned num_words, const uint32_t *words) {
		auto *cb = static_cast<CallbackState *>(userdata);
		// Mark before handing over: from here on the renderer may access
		// these bytes at any host time until a retire.
		if (rdram_guard_enabled())
			rdram_access.observe(words, rdram_guard_generation(), [](uint32_t address, uint32_t length, detail::RdramAccess access) {
				if (access == detail::RdramAccess::Write)
				{
#ifdef RDRAM_GUARD_TRAP
					if (rdram_guard_trap_checks_writes())
						rdram_guard_trap_may_write(address, length);
#endif
					rdram_guard_mark_output(address, length);
				}
				else
				{
					// Hi-res keying reads a load's source on this thread as soon
					// as the command is handed over; RDP output still in flight
					// there (a texture rendered last frame) must be complete.
					if (hires_keying_inline && access == detail::RdramAccess::Load)
						rdram_guard_before_dma_read(address, length);
					rdram_guard_mark(address, length);
				}
			});
		scissor_keeper.observe(words);
		accepted_since_scanout = true;
		cb->frontend->enqueue_command(num_words, words);
	};
	hooks.signal_timeline = [](void *userdata) -> uint64_t {
		auto *cb = static_cast<CallbackState *>(userdata);
		return cb->frontend->signal_timeline();
	};
	hooks.wait_for_timeline = [](void *userdata, uint64_t timeline) {
		auto *cb = static_cast<CallbackState *>(userdata);
		// SyncFull. Under the RDRAM guard the DP interrupt is raised without
		// waiting: the guard orders every later access to the accepted work's
		// RDRAM against it (rdram_guard_close_epoch). Without the guard
		// nothing would, so finish the work first.
		if (rdram_guard_enabled())
			rdram_guard_close_epoch(timeline);
		else
		{
			cb->frontend->wait_for_timeline(timeline);
			rdram_guard_retire();
		}
	};
	const bool timed = rdp_time_enabled();
	if (timed)
		hooks.observe_command = [](void *, const uint32_t *words) { rdp_time_command(words); };
	hooks.raise_dp_interrupt = [](void *) {
		if (rdp_time_enabled())
		{
			rdp_time_sync_full();
			return;
		}
		*gfx_info.MI_INTR_REG |= DP_INTERRUPT;
		gfx_info.CheckInterrupts();
	};

	// The ingest reads the command list from RDRAM (unless it comes over the
	// XBUS from DMEM); a list in RDRAM the RDP may still be writing waits.
	if (rdram_guard_enabled() && !(*GET_GFX_INFO(DPC_STATUS_REG) & DP_STATUS_XBUS_DMA))
	{
		const uint32_t current = *GET_GFX_INFO(DPC_CURRENT_REG) & 0x00fffff8;
		const uint32_t end = *GET_GFX_INFO(DPC_END_REG) & 0x00fffff8;
		if (end > current)
			rdram_guard_before_dma_read(current, end - current);
	}
#ifdef RDRAM_GUARD_TRAP
	const bool check_writes = frontend && rdram_guard_trap_checks_writes();
	if (check_writes)
	{
		frontend->idle();
		rdram_guard_retire();
		rdram_guard_trap_begin_writes();
	}
#endif
	detail::process_command_ingest(
			state,
			DRAM,
			SP_DMEM,
			*GET_GFX_INFO(DPC_START_REG),
			*GET_GFX_INFO(DPC_END_REG),
			*GET_GFX_INFO(DPC_CURRENT_REG),
			*GET_GFX_INFO(DPC_STATUS_REG),
			hooks);

	cmd_cur = state.cmd_cur;
	cmd_ptr = state.cmd_ptr;
	if (timed)
		rdp_time_list_end();
#ifdef RDRAM_GUARD_TRAP
	if (check_writes)
	{
		frontend->idle();
		rdram_guard_retire();
		rdram_guard_trap_end_writes();
	}
#endif
	rdram_guard_end_ingest();
}

static QueryPoolHandle &refresh_begin_ts = released_by_deinit<QueryPoolHandle>();

void profile_refresh_begin()
{
	if (device)
		refresh_begin_ts = device->write_calibrated_timestamp();
}

void profile_refresh_end()
{
	if (device)
	{
		device->register_time_interval("Emulation", refresh_begin_ts, device->write_calibrated_timestamp(), "refresh");
		refresh_begin_ts.reset();
	}
}

static void update_live_hires();
static bool configured_hires_dump;
static void configure_hires_dump();

void begin_frame()
{
	unsigned mask = vulkan->get_sync_index_mask(vulkan->handle);
	unsigned num_frames = detail::sync_mask_to_num_frames(mask);

	if (num_frames != retro_images.size())
	{
		retro_images.resize(num_frames);
		retro_image_handles.resize(num_frames);
	}

	vulkan->wait_sync_index(vulkan->handle);
	if (frontend)
	{
		update_live_hires();
		if (configured_hires_dump != hires_dump)
			configure_hires_dump();
	}
	if (!begin_ts)
		begin_ts = device->write_calibrated_timestamp();

	//frontend->wait_for_timeline(pending_timeline_value);
	//pending_timeline_value = timeline_value;
}

static bool configured_hires_textures;

// A search owns its inputs and never touches the renderer. Keep at most one in
// flight, even if the option changes again before it completes. Setting
// `cancel_search` makes the one in flight end soon, for a close that must wait
// for it.
static future<PackageSearch> pending_search;
static std::atomic<bool> cancel_search{false};
// The search in flight has files for this game and is reading them.
static std::atomic<bool> search_found_pack{false};
static bool discard_search;
static unique_ptr<PackageSearch> indexed_pack;

// How long a starting game waits for its pack. Most packs are ready well
// within it and show from the first frame; the first start with a large .hts
// on a slow disk plays on and gets its textures when they are ready.
constexpr auto HiresStartupWait = chrono::milliseconds(250);

static void start_hires_search(const char *override_path)
{
	cancel_search = false;
	search_found_pack = false;
	// Where no thread can be started the search runs when it is asked for,
	// which is why a search that is not timed out counts as ready below.
	pending_search = std::async(std::launch::async | std::launch::deferred, find_hires_packages, hires_cache_path, hires_ident,
	                            hires_gliden_name, string(override_path ? override_path : ""), &cancel_search, &search_found_pack);
}

static void stop_hires_search()
{
	cancel_search = true;
	pending_search = {};
	discard_search = false;
	indexed_pack.reset();
}

static void configure_hires(bool startup)
{
	configured_hires_textures = hires_textures;
	const auto &features = device->get_device_features();
	detail::HiresDescriptorFeatureSupport hires_support = {};
	hires_support.descriptor_indexing = features.vk12_features.descriptorIndexing;
	hires_support.runtime_descriptor_array = features.vk12_features.runtimeDescriptorArray;
	hires_support.sampled_image_array_non_uniform_indexing =
			features.vk12_features.shaderSampledImageArrayNonUniformIndexing;
	hires_support.descriptor_binding_variable_descriptor_count =
			features.vk12_features.descriptorBindingVariableDescriptorCount;
	hires_support.descriptor_binding_partially_bound =
			features.vk12_features.descriptorBindingPartiallyBound;
	hires_support.descriptor_binding_update_after_bind =
			features.vk12_features.descriptorBindingSampledImageUpdateAfterBind;
	hires_support.descriptor_binding_update_unused_while_pending =
			features.vk12_features.descriptorBindingUpdateUnusedWhilePending;
	const uint32_t max_hires_update_after_bind_sampled_images =
			features.vk12_props.maxDescriptorSetUpdateAfterBindSampledImages;
	const detail::HiresDescriptorRequirement hires_requirement =
			detail::validate_hires_descriptor_support(
					hires_support,
					max_hires_update_after_bind_sampled_images);
	const bool hires_capabilities_ok = detail::should_enable_hires_after_capability_check(
			hires_textures,
			hires_requirement);

	const char *override_path = getenv("PARALLEL_RDP_HIRES_CACHE_PATH");
	if (hires_textures)
	{
		log_cb(RETRO_LOG_INFO,
		       "Hi-res capability check: descriptor_indexing=%u runtime_descriptor_array=%u sampled_image_array_non_uniform_indexing=%u descriptor_binding_variable_descriptor_count=%u descriptor_binding_partially_bound=%u descriptor_binding_update_after_bind=%u descriptor_binding_update_unused_while_pending=%u maxDescriptorSetUpdateAfterBindSampledImages=%u cache_path=%s.\n",
		       hires_support.descriptor_indexing ? 1u : 0u,
		       hires_support.runtime_descriptor_array ? 1u : 0u,
		       hires_support.sampled_image_array_non_uniform_indexing ? 1u : 0u,
		       hires_support.descriptor_binding_variable_descriptor_count ? 1u : 0u,
		       hires_support.descriptor_binding_partially_bound ? 1u : 0u,
		       hires_support.descriptor_binding_update_after_bind ? 1u : 0u,
		       hires_support.descriptor_binding_update_unused_while_pending ? 1u : 0u,
		       max_hires_update_after_bind_sampled_images,
		       override_path ? override_path : "<auto>");
	}

	if (hires_textures && !hires_capabilities_ok)
	{
		// Only news to someone who has a pack for this game or just asked.
		if (!startup || !select_hires_files(hires_cache_path, hires_ident, hires_gliden_name,
		                                    override_path ? override_path : "").paths.empty())
			hires_message_once(GPUUnsupported, legacy_negotiation ?
			                   "Hi-res textures unavailable: the frontend lacks Vulkan context negotiation v2" :
			                   "Hi-res textures unavailable: this GPU lacks descriptor indexing");
		log_cb(RETRO_LOG_WARN,
		       "Hi-res textures requested, but disabled: %s (maxDescriptorSetUpdateAfterBindSampledImages=%u, required>=%u).\n",
		       detail::describe_hires_descriptor_requirement(hires_requirement),
		       max_hires_update_after_bind_sampled_images,
		       detail::hires_min_update_after_bind_sampled_images());
	}

	// How the pack is found decides what a run proves: an override path skips
	// the shipped system-directory lookup. The runners' options gate reads this.
	if (hires_textures && hires_capabilities_ok)
		log_cb(RETRO_LOG_INFO, "Hi-res pack lookup: %s.\n",
		       override_path && *override_path ? "override (PARALLEL_RDP_HIRES_CACHE_PATH)" : "system-directory");

	if (!hires_capabilities_ok)
	{
		discard_search = pending_search.valid();
		cancel_search = true;
		indexed_pack.reset();
		frontend->apply_hires_packages({}, hires_memory_mb);
		note_hires_dump_scope();
	}
	else if (startup)
	{
		start_hires_search(override_path);
		// A synchronous run must show the same textures on the same frames
		// every time, so there the pack is always complete at the start.
		const bool wait = detail::parse_hires_load_policy(getenv("PARALLEL_RDP_HIRES_LOAD"),
		                                                  detail::HiresDefaultLoadPolicy) == detail::HiresLoadPolicy::Sync;
		if (wait || pending_search.wait_for(HiresStartupWait) != future_status::timeout)
			apply_hires_search(pending_search.get());
		else
			log_cb(RETRO_LOG_INFO, "Hi-res pack search continues in the background.\n");
	}
	else if (!pending_search.valid())
		start_hires_search(override_path);
	frontend->set_hires_filter(hires_filter);
}

static void update_live_hires()
{
	// Apply an option transition at a frame boundary. The command processor
	// drains queued work before changing providers on the existing device.
	if (configured_hires_textures != hires_textures)
	{
		hires_enabled_live = hires_textures;
		configure_hires(false);
	}
	if (pending_search.valid() && pending_search.wait_for(chrono::seconds(0)) != future_status::timeout)
	{
		auto result = pending_search.get();
		if (discard_search)
		{
			// A disable invalidated this directory snapshot. Serialize the
			// retry so a rapid re-enable never joins or reuses the old job.
			discard_search = false;
			if (hires_textures)
				configure_hires(false);
		}
		else
			indexed_pack.reset(new PackageSearch(std::move(result)));
	}
	else if (pending_search.valid() && !discard_search && search_found_pack)
		hires_message_once(PackIndexing, "Hi-res textures: reading the pack. The textures appear when that is done.");
	// Keying under the RDRAM guard needs the emulation thread, and which thread
	// processes commands is settled when the renderer starts.
	if (indexed_pack && indexed_pack->packages.provider && rdram_guard_enabled() && !hires_keying_inline)
	{
		hires_message_once(PackNeedsRestart, "Hi-res textures: restart the game to use this pack at N64 speed");
		log_cb(RETRO_LOG_WARN, "Hi-res pack found during the session under the RDRAM guard; it loads at the next start.\n");
		indexed_pack.reset();
	}
	if (indexed_pack && (!indexed_pack->packages.provider || frontend->prepare_live_hires()))
	{
		apply_hires_search(std::move(*indexed_pack));
		indexed_pack.reset();
	}
}

static unique_ptr<HiresDumpWriter> hires_dump_writer;
static detail::HiresDumpScopeNotice hires_dump_scope_notice;

// Called whenever the dump or the attached pack changes; off, it logs nothing.
static void note_hires_dump_scope()
{
	if (!frontend)
		return;
	const char *line = hires_dump_scope_notice.update(
	    hires_dump_writer != nullptr,
	    frontend->get_hires_pack_status().state == HiresPackState::Loaded,
	    frontend->get_hires_draw_time_keying());
	if (line && log_cb)
		log_cb(RETRO_LOG_WARN, "%s", line);
}

static void stop_hires_dump()
{
	if (!hires_dump_writer)
		return;
	if (frontend)
		frontend->set_hires_dump_sink(nullptr);
	const auto offered = frontend ? frontend->get_hires_dump_counters() : HiresDumpCounters();
	// Nothing more can arrive: write everything accepted, then report.
	hires_dump_writer->wait_idle();
	const auto written = hires_dump_writer->stats();
	if (log_cb)
		log_cb(RETRO_LOG_INFO, "Hi-res texture dump: %llu written, %llu already present, %llu failed; "
		       "%llu draws deferred, %llu unsupported draws, %llu unnamed, %llu oversized, "
		       "%llu over the key limit (%s).\n",
		       (unsigned long long)written.written, (unsigned long long)written.existing,
		       (unsigned long long)written.failed, (unsigned long long)offered.deferred,
		       (unsigned long long)offered.unsupported, (unsigned long long)offered.unnamed,
		       (unsigned long long)offered.oversized, (unsigned long long)offered.over_limit,
		       hires_dump_writer->directory().c_str());
	hires_dump_writer.reset();
}

// The dump is the frontend's: the renderer only offers textures to a sink.
// Nothing is created or written unless the option is on.
static void configure_hires_dump()
{
	configured_hires_dump = hires_dump;
	const string directory = hires_dump ?
	    detail::resolve_hires_dump_directory(hires_cache_path, hires_gliden_name,
	                                         getenv("PARALLEL_RDP_HIRES_DUMP_PATH")) : string();
	if (hires_dump_writer && hires_dump_writer->directory() != directory)
		stop_hires_dump();
	if (hires_dump && directory.empty())
		log_cb(RETRO_LOG_WARN, "Hi-res texture dump: no ROM name or system directory; not dumping.\n");
	if (!directory.empty() && !hires_dump_writer)
	{
		hires_dump_writer.reset(new HiresDumpWriter(directory, hires_gliden_name));
		frontend->set_hires_dump_sink(hires_dump_writer.get());
		log_cb(RETRO_LOG_INFO, "Hi-res texture dump: writing to %s.\n", directory.c_str());
	}
	note_hires_dump_scope();
}

const char *init_failure()
{
	return no_picture;
}

bool init()
{
	no_picture = message_device_reason ? message_device_reason : detail::NoPictureVulkan;
	const char *timing_env = getenv("PARALLEL_N64_SAVE_TIMING");
	save_timing.enabled = timing_env && *timing_env && strcmp(timing_env, "0") != 0;

	if (!detail::init_prerequisites_met(context.get(), context && context->get_device() != VK_NULL_HANDLE, vulkan))
		return false;

	unsigned mask = vulkan->get_sync_index_mask(vulkan->handle);
	const detail::SyncFrameCounts sync_counts = detail::compute_sync_frame_counts(mask);
	const unsigned num_frames = sync_counts.num_frames;
	const unsigned num_sync_frames = sync_counts.num_sync_frames;

	retro_images.resize(num_frames);
	retro_image_handles.resize(num_frames);

	device.reset(new Device);
	device->set_context(*context);
	device->init_frame_contexts(num_sync_frames);
	log_cb(RETRO_LOG_INFO, "Using %u sync frames for parallel-RDP.\n", num_sync_frames);
	device->set_queue_lock(
			[]() { vulkan->lock_queue(vulkan->handle); },
			[]() { vulkan->unlock_queue(vulkan->handle); });

	const auto &features = device->get_device_features();
	// Before anything is allocated, so that it cannot be taken for a lack of memory.
	const auto &gpu_properties = device->get_gpu_properties();
	const detail::DeviceSupportRequirement missing = detail::validate_device_support_requirements(
			features.vk11_features.storageBuffer16BitAccess,
			features.vk12_features.storageBuffer8BitAccess,
			gpu_properties.limits.maxPerStageDescriptorStorageBuffers);
	if (missing != detail::DeviceSupportRequirement::Supported)
	{
		no_picture = detail::no_picture_message(missing);
		log_cb(RETRO_LOG_ERROR, "The graphics driver lacks %s, which paraLLEl-RDP needs: %s, Vulkan %u.%u.%u, driver version 0x%x. "
		       "A newer driver may have it; some older graphics chips never do.\n",
		       detail::device_support_requirement_name(missing), gpu_properties.deviceName,
		       VK_VERSION_MAJOR(gpu_properties.apiVersion), VK_VERSION_MINOR(gpu_properties.apiVersion),
		       VK_VERSION_PATCH(gpu_properties.apiVersion), gpu_properties.driverVersion);
		return false;
	}
	detail::HostMemoryImportPlan host_mem_plan = detail::plan_host_memory_import(
			reinterpret_cast<uintptr_t>(gfx_info.RDRAM),
			features.supports_external_memory_host,
			features.host_memory_properties.minImportedHostPointerAlignment);

	uintptr_t aligned_rdram = host_mem_plan.aligned_rdram;
	uintptr_t offset = host_mem_plan.offset;

	if (!features.supports_external_memory_host)
		log_cb(RETRO_LOG_WARN, "VK_EXT_external_memory_host is not supported by this device. Application might run slower because of this.\n");

	CommandProcessorFlags flags = 0;
	// Hi-res keying reads RDRAM while processing a draw; under the RDRAM guard
	// it must do so on the emulation thread (ADR-0020 keeps the result out of
	// RDRAM). Otherwise the core option chooses. PARALLEL_RDP_SINGLE_THREADED_COMMAND
	// can still ask the command processor for the emulation thread.
	// Only a session with a pack or the texture dump needs that: the option is
	// on by default, and without either nothing is keyed.
	const char *hires_override = getenv("PARALLEL_RDP_HIRES_CACHE_PATH");
	hires_keying_inline = rdram_guard_enabled() && (hires_dump || (hires_textures &&
	                      !select_hires_files(hires_cache_path, hires_ident, hires_gliden_name,
	                                          hires_override ? hires_override : "").paths.empty()));
	hires_enabled_live = false;
	const detail::CommandThreadChoice command_thread =
			detail::choose_command_thread(commands_on_emulation_thread, hires_keying_inline);
	if (command_thread.thread == detail::CommandThread::Emulation)
	{
		flags |= COMMAND_PROCESSOR_FLAG_SINGLE_THREADED_COMMANDS_BIT;
		log_cb(RETRO_LOG_INFO, "Processing RDP commands on the emulation thread (%s).\n", command_thread.reason);
	}
	unsigned factor = upscaling;
	if (!factor)
	{
		const auto &memory = device->get_memory_properties();
		uint64_t heap = 0;
		for (uint32_t i = 0; i < memory.memoryHeapCount; i++)
			if (memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
				heap = std::max<uint64_t>(heap, memory.memoryHeaps[i].size);
		const auto &gpu = device->get_gpu_properties();
		const detail::GpuKind kind =
				gpu.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? detail::GpuKind::Discrete :
				gpu.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? detail::GpuKind::Integrated :
				gpu.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? detail::GpuKind::Software : detail::GpuKind::Other;
		factor = detail::choose_auto_upscaling(kind, heap);
		log_cb(RETRO_LOG_INFO, "Upscaling: auto picks %ux (%s, device type %u, %llu MiB device-local).\n", factor,
		       gpu.deviceName, unsigned(gpu.deviceType), (unsigned long long)(heap / (1024 * 1024)));
	}
	const auto scale_flag = [](unsigned scale) -> CommandProcessorFlags {
		return scale == 8 ? COMMAND_PROCESSOR_FLAG_UPSCALING_8X_BIT :
		       scale == 4 ? COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT :
		       scale == 2 ? COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT : 0;
	};
	const unsigned wanted_factor = factor;
	for (;; factor /= 2)
	{
		frontend.reset(new CommandProcessor(*device, reinterpret_cast<void *>(aligned_rdram),
					offset, 8 * 1024 * 1024, 4 * 1024 * 1024, flags | scale_flag(factor)));
		if (!frontend->out_of_memory() || factor < 2)
			break;
		log_cb(RETRO_LOG_WARN, "Not enough video memory for %ux upscaling; trying %ux.\n", factor, factor / 2);
		frontend.reset();
		// Frees what the failed attempt had allocated.
		device->wait_idle();
	}
	/* The scale the renderer uses, which is lower than the option where the
	 * device's limits do not fit it (the renderer logs which limit). Logged
	 * at 1x too: the regression runner checks the scale a session used. */
	log_cb(RETRO_LOG_INFO, "Using %ux upscaling!\n", frontend->get_scaling_factor());

	const bool out_of_memory = frontend->out_of_memory();
	if (!detail::ensure_frontend_device_supported(frontend))
	{
		if (out_of_memory)
			no_picture = detail::NoPictureMemory;
		log_cb(RETRO_LOG_ERROR, out_of_memory ? "Not enough video memory for the renderer.\n" :
				"The renderer did not start.\n");
		return false;
	}

	// A key may read more than its load marked, or read it at a later draw.
	if (hires_keying_inline)
		frontend->set_hires_host_read_hook(rdram_guard_before_renderer_read);

	RDP::Quirks quirks;
	quirks.set_native_texture_lod(native_texture_lod);
	quirks.set_native_resolution_tex_rect(native_tex_rect);
	frontend->set_quirks(quirks);

	if (factor < wanted_factor)
	{
		char message[128];
		std::snprintf(message, sizeof(message), "Not enough video memory for %ux upscaling. Using %ux.",
		              wanted_factor, frontend->get_scaling_factor());
		show_message(message);
	}

	configure_hires(true);
	show_hires_status();
	configure_hires_dump();

	timeline_value = 0;
	pending_timeline_value = 0;
	timeline_before_scanout = 0;
	accepted_since_scanout = true;
	width = 0;
	height = 0;
	send_scissor(scissor_keeper.for_new_renderer());
	apply_pending_renderer_state();
	rdram_guard_set_renderer(&guard_renderer);
	no_picture = nullptr;
	return true;
}

void deinit()
{
	if (frontend && log_cb)
	{
		const auto stats = frontend->get_statistics();
		log_cb(RETRO_LOG_INFO, "RDP: %llu render passes, %llu queue submissions, %llu worker wakes, "
		       "%llu worker idle timeouts.\n",
		       (unsigned long long)stats.render_passes, (unsigned long long)stats.queue_submits,
		       (unsigned long long)stats.worker_wakes, (unsigned long long)stats.worker_idle_timeouts);
		// Field-1 scanouts of an upscaled interlaced mode drawn from their own
		// registers (VideoInterface::get_serrated_own_register_scanouts): a buffer
		// swap between the fields, a mode entered on field 1. Logged at every
		// shutdown, zero included, so a log without this line is never read as
		// a count of zero.
		log_cb(RETRO_LOG_INFO, "RDP: %llu upscaled interlaced scanouts used their own field's registers.\n",
		       (unsigned long long)stats.serrated_own_register_scanouts);
		// Scanout reuse (VideoInterface::set_scanout_reuse): scanouts that
		// returned the previous image, and those with the same inputs that
		// drew because the GPU or the CPU had written the scanned range, or
		// because no copy of the range had been kept yet.
		log_cb(RETRO_LOG_INFO,
		       "RDP: %llu VI scanouts reused; %llu not, after a GPU write; %llu not, after a CPU write; %llu not, with no copy kept.\n",
		       (unsigned long long)stats.reused_scanouts, (unsigned long long)stats.reuse_gpu_written,
		       (unsigned long long)stats.reuse_cpu_written, (unsigned long long)stats.reuse_cold);
	}
	// The renderer's outstanding work goes away with it.
	rdram_guard_drain();
	rdram_guard_set_renderer(nullptr);
	stop_hires_dump();
	hires_dump_scope_notice = {};
	stop_hires_search();
	auto timing = save_timing.report();
	if (!timing.empty())
	{
		fputs(timing.c_str(), stderr);
		fflush(stderr);
	}
	save_timing.clear();
	refresh_begin_ts.reset();
	detail::clear_deinit_state(begin_ts, end_ts, retro_image_handles, retro_images, frontend, device, context);
	timeline_trace_file.reset();
	// The next start may fail before it reaches init().
	if (!no_picture)
		no_picture = detail::NoPictureVulkan;
}

static void complete_frame_error()
{
	static const char error_tex[] =
		"ooooooooooooooooooooooooo"
		"ooXXXXXoooXXXXXoooXXXXXoo"
		"ooXXooooooXoooXoooXoooXoo"
		"ooXXXXXoooXXXXXoooXXXXXoo"
		"ooXXXXXoooXoXoooooXoXoooo"
		"ooXXooooooXooXooooXooXooo"
		"ooXXXXXoooXoooXoooXoooXoo"
		"ooooooooooooooooooooooooo";

	auto info = Vulkan::ImageCreateInfo::immutable_2d_image(50, 16, VK_FORMAT_R8G8B8A8_UNORM, false);
	info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	info.misc = IMAGE_MISC_MUTABLE_SRGB_BIT;

	Vulkan::ImageInitialData data = {};

	uint32_t tex_data[16][50];
	for (unsigned y = 0; y < 16; y++)
		for (unsigned x = 0; x < 50; x++)
			tex_data[y][x] = error_tex[25 * (y >> 1) + (x >> 1)] != 'o' ? 0xffffffffu : 0u;
	data.data = tex_data;
	auto image = device->create_image(info, &data);
	if (!image)
		return;

	unsigned index = vulkan->get_sync_index(vulkan->handle);
	assert(index < retro_images.size());

	retro_images[index].image_view = image->get_view().get_view();
	retro_images[index].image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

	retro_images[index].create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	retro_images[index].create_info.image = image->get_image();
	retro_images[index].create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
	retro_images[index].create_info.format = VK_FORMAT_R8G8B8A8_UNORM;
	retro_images[index].create_info.subresourceRange.baseMipLevel = 0;
	retro_images[index].create_info.subresourceRange.baseArrayLayer = 0;
	retro_images[index].create_info.subresourceRange.levelCount = 1;
	retro_images[index].create_info.subresourceRange.layerCount = 1;
	retro_images[index].create_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	retro_images[index].create_info.components.r = VK_COMPONENT_SWIZZLE_R;
	retro_images[index].create_info.components.g = VK_COMPONENT_SWIZZLE_G;
	retro_images[index].create_info.components.b = VK_COMPONENT_SWIZZLE_B;
	retro_images[index].create_info.components.a = VK_COMPONENT_SWIZZLE_A;

	vulkan->set_image(vulkan->handle, &retro_images[index], 0, nullptr, VK_QUEUE_FAMILY_IGNORED);
	width = image->get_width();
	height = image->get_height();
	retro_image_handles[index] = image;

	device->flush_frame();
}

void complete_frame()
{
	if (!frontend)
	{
		complete_frame_error();
		device->next_frame_context();
		return;
	}

	timeline_value = frontend->signal_timeline();
	timeline_before_scanout = timeline_value;
	accepted_since_scanout = false;

	detail::forward_vi_registers(
			[&](VIRegister reg, uint32_t value) {
				frontend->set_vi_register(reg, value);
			},
			gfx_info);

	ScanoutOptions opts = detail::make_scanout_options(
			vi_aa, vi_scale, dither_filter, divot_filter, gamma_dither, interlacing, downscaling_steps, overscan);
	// The GPU reads the scanned-out image after this returns. Later RDRAM
	// writers wait for it as they do for a command's input, which also tells
	// the VI that a repeated frame's memory is unchanged. Without the guard
	// nothing waits for the scanout, and SyncFull must not start to.
	frontend->set_scanout_ordered(rdram_guard_enabled());
	if (rdram_guard_enabled())
	{
		unsigned offset = 0, length = 0;
		frontend->scanout_memory_range(offset, length);
		rdram_guard_mark(offset & ~7u, length + (offset & 7u));
		if (rdram_guard_holds_cpu_writes())
			frontend->hold_scanout_memory(offset & ~7u, (length + (offset & 7u) + 7u) & ~7u);
	}
	auto image = frontend->scanout(opts);
	unsigned index = vulkan->get_sync_index(vulkan->handle);

	if (!image)
	{
		auto info = Vulkan::ImageCreateInfo::immutable_2d_image(1, 1, VK_FORMAT_R8G8B8A8_UNORM);
		info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
			VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		info.misc = IMAGE_MISC_MUTABLE_SRGB_BIT;
		info.initial_layout = VK_IMAGE_LAYOUT_UNDEFINED;
		image = device->create_image(info);
		if (!image)
		{
			// Not even that fits: the frontend keeps showing the last frame.
			log_cb(RETRO_LOG_ERROR, "No video memory left for a frame.\n");
			frontend->begin_frame_context();
			return;
		}

		auto cmd = device->request_command_buffer();
		cmd->image_barrier(*image,
				VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
				VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
		cmd->clear_image(*image, {});
		cmd->image_barrier(*image,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
				VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
		device->submit(cmd);
	}

	assert(index < retro_images.size());

	retro_images[index].image_view = image->get_view().get_view();
	retro_images[index].image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

	retro_images[index].create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	retro_images[index].create_info.image = image->get_image();
	retro_images[index].create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
	retro_images[index].create_info.format = VK_FORMAT_R8G8B8A8_UNORM;
	retro_images[index].create_info.subresourceRange.baseMipLevel = 0;
	retro_images[index].create_info.subresourceRange.baseArrayLayer = 0;
	retro_images[index].create_info.subresourceRange.levelCount = 1;
	retro_images[index].create_info.subresourceRange.layerCount = 1;
	retro_images[index].create_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	retro_images[index].create_info.components.r = VK_COMPONENT_SWIZZLE_R;
	retro_images[index].create_info.components.g = VK_COMPONENT_SWIZZLE_G;
	retro_images[index].create_info.components.b = VK_COMPONENT_SWIZZLE_B;
	retro_images[index].create_info.components.a = VK_COMPONENT_SWIZZLE_A;

	vulkan->set_image(vulkan->handle, &retro_images[index], 0, nullptr, VK_QUEUE_FAMILY_IGNORED);
	width = image->get_width();
	height = image->get_height();
	retro_image_handles[index] = image;

	end_ts = device->write_calibrated_timestamp();
	device->register_time_interval("Emulation", begin_ts, end_ts, "frame");
	begin_ts.reset();
	end_ts.reset();

	RDP::Quirks quirks;
	quirks.set_native_texture_lod(native_texture_lod);
	quirks.set_native_resolution_tex_rect(native_tex_rect);
	frontend->set_quirks(quirks);

	frontend->begin_frame_context();

	show_hires_status();
}
}

// Creates the Context every negotiation path starts from.
static bool create_context(PFN_vkGetInstanceProcAddr get_instance_proc_addr)
{
	if (!Vulkan::Context::init_loader(get_instance_proc_addr))
		return false;

	::RDP::context.reset(new Vulkan::Context);
	::RDP::message_device_reason = nullptr;

	::Vulkan::Context::SystemHandles handles;

	if (const char *env = getenv("PARALLEL_RDP_TIMELINE_TRACE"))
	{
		::RDP::timeline_trace_file.reset(new Util::TimelineTraceFile(env));
		handles.timeline_trace_file = ::RDP::timeline_trace_file.get();
	}

	::RDP::context->set_system_handles(handles);
	return true;
}

static void hand_device_to_frontend(struct retro_vulkan_context *frontend_context)
{
	frontend_context->gpu = ::RDP::context->get_gpu();
	frontend_context->device = ::RDP::context->get_device();
	frontend_context->queue = ::RDP::context->get_queue_info().queues[Vulkan::QUEUE_INDEX_GRAPHICS];
	frontend_context->queue_family_index = ::RDP::context->get_queue_info().family_indices[Vulkan::QUEUE_INDEX_GRAPHICS];
	frontend_context->presentation_queue = ::RDP::context->get_queue_info().queues[Vulkan::QUEUE_INDEX_GRAPHICS];
	frontend_context->presentation_queue_family_index = ::RDP::context->get_queue_info().family_indices[Vulkan::QUEUE_INDEX_GRAPHICS];

	// Frontend owns the device.
	::RDP::context->release_device();
}

// A device without anything the renderer needs, for a graphics driver the
// renderer cannot use at all. RetroArch closes when it gets no device (seen in
// 1.22.2); with one it runs on and can show the player why there is no picture.
static bool make_message_device(struct retro_vulkan_context *frontend_context, VkInstance instance, VkSurfaceKHR surface,
                                retro_vulkan_create_device_wrapper_t create_device_wrapper, void *opaque)
{
	uint32_t count = 0;
	if (vkEnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS || !count)
		return false;
	std::vector<VkPhysicalDevice> gpus(count);
	if (vkEnumeratePhysicalDevices(instance, &count, gpus.data()) < 0)
		return false;
	gpus.resize(count);

	for (VkPhysicalDevice gpu : gpus)
	{
		uint32_t families = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(gpu, &families, nullptr);
		std::vector<VkQueueFamilyProperties> properties(families);
		vkGetPhysicalDeviceQueueFamilyProperties(gpu, &families, properties.data());
		for (uint32_t family = 0; family < families; family++)
		{
			VkBool32 presents = VK_TRUE;
			if (surface != VK_NULL_HANDLE &&
			    vkGetPhysicalDeviceSurfaceSupportKHR(gpu, family, surface, &presents) != VK_SUCCESS)
				presents = VK_FALSE;
			if (!(properties[family].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !presents)
				continue;

			const float priority = 1.0f;
			VkDeviceQueueCreateInfo queue = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
			queue.queueFamilyIndex = family;
			queue.queueCount = 1;
			queue.pQueuePriorities = &priority;
			VkDeviceCreateInfo info = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
			info.queueCreateInfoCount = 1;
			info.pQueueCreateInfos = &queue;
			VkDevice device = create_device_wrapper(gpu, opaque, &info);
			if (device == VK_NULL_HANDLE)
				break;

			VkPhysicalDeviceProperties gpu_properties = {};
			vkGetPhysicalDeviceProperties(gpu, &gpu_properties);
			const bool old = gpu_properties.apiVersion < VK_API_VERSION_1_1;
			::RDP::message_device_reason = old ? ::RDP::detail::NoPictureVulkan11 : ::RDP::detail::NoPictureVulkan;
			if (::log_cb)
				::log_cb(RETRO_LOG_ERROR, "The graphics driver %s paraLLEl-RDP needs: %s, Vulkan %u.%u.%u, driver version 0x%x.\n",
				         old ? "lacks Vulkan 1.1, which" : "lacks something", gpu_properties.deviceName,
				         VK_VERSION_MAJOR(gpu_properties.apiVersion), VK_VERSION_MINOR(gpu_properties.apiVersion),
				         VK_VERSION_PATCH(gpu_properties.apiVersion), gpu_properties.driverVersion);

			frontend_context->gpu = gpu;
			frontend_context->device = device;
			vkGetDeviceQueue(device, family, 0, &frontend_context->queue);
			frontend_context->queue_family_index = family;
			frontend_context->presentation_queue = frontend_context->queue;
			frontend_context->presentation_queue_family_index = family;
			return true;
		}
	}
	return false;
}

// Negotiation v1: the frontend created the instance itself, so the backend
// can only assume Vulkan 1.1 core and enables no Vulkan 1.2/1.3 features.
bool parallel_create_device(struct retro_vulkan_context *frontend_context, VkInstance instance, VkPhysicalDevice gpu,
                            VkSurfaceKHR surface, PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                            const char **required_device_extensions, unsigned num_required_device_extensions,
                            const char **required_device_layers, unsigned num_required_device_layers,
                            const VkPhysicalDeviceFeatures *required_features)
{
	if (!create_context(get_instance_proc_addr))
		return false;

	if (!::RDP::context->init_device_from_instance(
				instance, gpu, surface, required_device_extensions, num_required_device_extensions,
				required_features))
	{
		::RDP::context.reset();
		return false;
	}

	::RDP::legacy_negotiation = true;
	hand_device_to_frontend(frontend_context);
	return true;
}

// Negotiation v2: the backend creates the instance and device through the
// frontend's wrappers, which add what the frontend needs, so it knows the
// instance version and enables the device's Vulkan 1.2/1.3 features.
VkInstance parallel_create_instance(PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                                    const VkApplicationInfo *app,
                                    retro_vulkan_create_instance_wrapper_t create_instance_wrapper,
                                    void *opaque)
{
	if (!create_context(get_instance_proc_addr))
		return VK_NULL_HANDLE;

	struct Factory final : Vulkan::InstanceFactory
	{
		VkInstance create_instance(const VkInstanceCreateInfo *info) override
		{
			return wrapper(opaque, info);
		}

		retro_vulkan_create_instance_wrapper_t wrapper = nullptr;
		void *opaque = nullptr;
	} factory;

	factory.wrapper = create_instance_wrapper;
	factory.opaque = opaque;

	::RDP::context->set_application_info(app);
	::RDP::context->set_instance_factory(&factory);
	bool created = ::RDP::context->init_instance(nullptr, 0);
	::RDP::context->set_instance_factory(nullptr);

	if (!created)
	{
		::RDP::context.reset();
		return VK_NULL_HANDLE;
	}

	// Frontend owns the instance.
	::RDP::context->release_instance();
	return ::RDP::context->get_instance();
}

bool parallel_create_device2(struct retro_vulkan_context *frontend_context, VkInstance instance, VkPhysicalDevice gpu,
                             VkSurfaceKHR surface, PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                             retro_vulkan_create_device_wrapper_t create_device_wrapper, void *opaque)
{
	// The frontend calls create_instance first. A failed call keeps the
	// context: the frontend may retry with gpu == VK_NULL_HANDLE.
	if (!::RDP::context || ::RDP::context->get_instance() != instance ||
	    Vulkan::Context::get_instance_proc_addr() != get_instance_proc_addr)
		return false;

	struct Factory final : Vulkan::DeviceFactory
	{
		VkDevice create_device(VkPhysicalDevice physical_device, const VkDeviceCreateInfo *info) override
		{
			return wrapper(physical_device, opaque, info);
		}

		retro_vulkan_create_device_wrapper_t wrapper = nullptr;
		void *opaque = nullptr;
	} factory;

	factory.wrapper = create_device_wrapper;
	factory.opaque = opaque;

	::RDP::context->set_device_factory(&factory);
	bool created = ::RDP::context->init_device(gpu, surface, nullptr, 0);
	::RDP::context->set_device_factory(nullptr);

	if (!created)
	{
		if (gpu == VK_NULL_HANDLE &&
		    make_message_device(frontend_context, instance, surface, create_device_wrapper, opaque))
			return true;

		// The last attempt. RetroArch crashes after it (seen in 1.22.2), so
		// the log is the only place left to say what happened.
		if (gpu == VK_NULL_HANDLE && ::log_cb)
			::log_cb(RETRO_LOG_ERROR,
			         "ParaLLEish got no Vulkan device, so there will be no picture and RetroArch may close. "
			         "Update the graphics driver. If the lines above say that a device extension is missing, "
			         "RetroArch itself asks for it: RetroArch 1.22.0 to 1.22.2 for Windows need "
			         "VK_EXT_full_screen_exclusive, 1.21.0 does not.\n");
		return false;
	}

	::RDP::legacy_negotiation = false;
	hand_device_to_frontend(frontend_context);
	return true;
}

static const VkApplicationInfo parallel_app_info = {
	VK_STRUCTURE_TYPE_APPLICATION_INFO,
	nullptr,
	"paraLLEl-RDP",
	0,
	"Granite",
	0,
	VK_API_VERSION_1_1,
};

const VkApplicationInfo *parallel_get_application_info(void)
{
	return &parallel_app_info;
}

extern "C" uint32_t parallel_get_noise_state(void)
{
	if (RDP::frontend)
		return RDP::frontend->get_noise_state();
	return RDP::pending_state.has_noise ? RDP::pending_state.noise : 0;
}

extern "C" void parallel_set_noise_state(uint32_t base_primitive_index)
{
	if (RDP::frontend)
		RDP::frontend->set_noise_state(base_primitive_index);
	else
	{
		RDP::pending_state.has_noise = true;
		RDP::pending_state.noise = base_primitive_index;
	}
}

static_assert(PARALLEL_VI_STATE_SIZE == RDP::VIFrameState::savestate_size, "PRVI payload size");

extern "C" void parallel_get_vi_state(unsigned char *out)
{
	if (RDP::frontend)
		RDP::frontend->get_vi_frame_state().encode(out);
	else if (RDP::pending_state.has_vi)
		memcpy(out, RDP::pending_state.vi, sizeof(RDP::pending_state.vi));
	else
		RDP::VIFrameState{}.encode(out);
}

extern "C" void parallel_power_on(void)
{
	// A command split across DPC_END writes would otherwise continue into the
	// next program's first command.
	RDP::cmd_cur = 0;
	RDP::cmd_ptr = 0;
	if (RDP::frontend)
		RDP::frontend->power_on();
	else
		RDP::pending_state = {};
	// power_on completed the accepted work and reset the registers.
	rdram_guard_retire();
	RDP::scissor_keeper.power_on();
	RDP::rdram_access.forget();
}

static_assert(PARALLEL_DP_INGEST_STATE_SIZE == RDP::detail::CommandIngestSavestateSize, "PRDC payload size");

static_assert(PARALLEL_SAVE_TIMING_SAVE_CALL == RDP::detail::SaveTimingSaveCall &&
              PARALLEL_SAVE_TIMING_LOAD_CALL == RDP::detail::SaveTimingLoadCall, "timing metrics");

extern "C" uint64_t parallel_save_timing_now_us(void)
{
	if (!RDP::save_timing.enabled)
		return 0;
	return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count());
}

extern "C" void parallel_save_timing_note(int metric, uint64_t started_us)
{
	if (RDP::save_timing.enabled)
		RDP::save_timing.note(unsigned(metric), parallel_save_timing_now_us() - started_us);
}

extern "C" void parallel_get_live_rdp(unsigned char *payload)
{
	static_assert(RDP::CommandProcessor::live_state_size == 5120, "PRRG v1");
	if (RDP::frontend)
	{
		uint64_t started = parallel_save_timing_now_us();
		RDP::frontend->save_live_state(payload);
		parallel_save_timing_note(RDP::detail::SaveTimingRdpSave, started);
	}
	else if (!RDP::pending_state.live_rdp.empty())
		memcpy(payload, RDP::pending_state.live_rdp.data(), RDP::CommandProcessor::live_state_size);
	else
		memset(payload, 0, RDP::CommandProcessor::live_state_size);
}

extern "C" void parallel_get_texture_loads(unsigned char *payload)
{
	static_assert(RDP::CommandProcessor::texture_loads_size == 1280, "PRTL v1");
	if (RDP::frontend)
		RDP::frontend->save_texture_loads(payload);
	else if (!RDP::pending_state.texture_loads.empty())
		memcpy(payload, RDP::pending_state.texture_loads.data(), RDP::CommandProcessor::texture_loads_size);
	else
		memset(payload, 0, RDP::CommandProcessor::texture_loads_size);
}

extern "C" void parallel_set_live_rdp(const unsigned char *payload, const unsigned char *loads)
{
	RDP::scissor_keeper.registers_loaded(payload, loads != nullptr);
	if (payload)
		RDP::rdram_access.restore(payload);
	else
		RDP::rdram_access.forget();
	if (!payload)
	{
		// The registers and TMEM the RDP powers on with, not what ran before the load.
		RDP::pending_state.live_rdp.clear();
		RDP::pending_state.texture_loads.clear();
		if (RDP::frontend)
			RDP::frontend->reset_live_state();
	}
	else if (RDP::frontend)
		RDP::frontend->load_live_state(payload, loads);
	else
	{
		RDP::pending_state.live_rdp.assign(payload, payload + RDP::CommandProcessor::live_state_size);
		RDP::pending_state.texture_loads.assign(loads, loads ? loads + RDP::CommandProcessor::texture_loads_size : loads);
	}
}

extern "C" void parallel_savestate_sync(void)
{
	uint64_t started = parallel_save_timing_now_us();
	if (RDP::frontend)
		RDP::frontend->idle();
	rdram_guard_retire();
	parallel_save_timing_note(RDP::detail::SaveTimingSync, started);
}

extern "C" int parallel_get_dp_ingest(unsigned char *out)
{
	RDP::detail::CommandIngestState state;
	state.cmd_cur = RDP::cmd_cur;
	state.cmd_ptr = RDP::cmd_ptr;
	state.cmd_data = RDP::cmd_data;
	return RDP::detail::encode_command_ingest(state, out);
}

extern "C" void parallel_set_dp_ingest(const unsigned char *in)
{
	RDP::detail::CommandIngestState state;
	state.cmd_data = RDP::cmd_data;
	if (in)
		RDP::detail::decode_command_ingest(state, in);
	RDP::cmd_cur = state.cmd_cur;
	RDP::cmd_ptr = state.cmd_ptr;
}

extern "C" void parallel_get_hidden_rdram(unsigned char *packed, size_t packed_size)
{
	if (RDP::frontend)
	{
		auto t = RDP::frontend->save_hidden_rdram(packed, packed_size * 4);
		RDP::save_timing.note(RDP::detail::SaveTimingHiddenSaveDrain, t.drain_us);
		if (t.cached)
			RDP::save_timing.note(RDP::detail::SaveTimingHiddenSaveCached, t.cpu_us);
		else
		{
			RDP::save_timing.note(RDP::detail::SaveTimingHiddenSaveCopy, t.gpu_us);
			RDP::save_timing.note(RDP::detail::SaveTimingHiddenSavePack, t.cpu_us);
		}
	}
	else
	{
		const auto &kept = RDP::pending_state.hidden;
		size_t copied = std::min(kept.size(), packed_size);
		std::copy_n(kept.data(), copied, packed);
		memset(packed + copied, 0xff, packed_size - copied);
	}
}

extern "C" void parallel_set_hidden_rdram(const unsigned char *packed, size_t packed_size)
{
	if (RDP::frontend)
	{
		auto t = RDP::frontend->load_hidden_rdram(packed, packed_size);
		RDP::save_timing.note(RDP::detail::SaveTimingHiddenLoadDrain, t.drain_us);
		RDP::save_timing.note(RDP::detail::SaveTimingHiddenLoadUnpack, t.cpu_us);
		RDP::save_timing.note(RDP::detail::SaveTimingHiddenLoadUpload, t.gpu_us);
	}
	else if (packed)
		RDP::pending_state.hidden.assign(packed, packed + packed_size);
	else
		RDP::pending_state.hidden.clear();
}

// Called once the core has loaded its VI registers, so they are the loaded
// state's: the renderer rebuilds its field-0 scan registers from them.
extern "C" void parallel_set_vi_state(const unsigned char *in)
{
	auto state = RDP::VIFrameState::from_savestate(in);
	uint32_t registers[unsigned(RDP::VIRegister::Count)] = {};
	const bool have_registers = gfx_info.VI_STATUS_REG != nullptr;
	if (have_registers)
		RDP::detail::forward_vi_registers(
				[&](RDP::VIRegister reg, uint32_t value) { registers[unsigned(reg)] = value; }, gfx_info);

	if (RDP::frontend)
		RDP::frontend->set_vi_frame_state(state, have_registers ? registers : nullptr);
	else
	{
		RDP::pending_state.has_vi = true;
		state.encode(RDP::pending_state.vi);
		RDP::pending_state.has_vi_registers = have_registers;
		memcpy(RDP::pending_state.vi_registers, registers, sizeof(registers));
	}

	// Every load comes here, after parallel_set_live_rdp if it calls that.
	if (have_registers)
	{
		const auto reg = [&registers](RDP::VIRegister which) { return registers[unsigned(which)]; };
		RDP::send_scissor(RDP::scissor_keeper.loaded(RDP::detail::ViPicture{
				reg(RDP::VIRegister::Width), reg(RDP::VIRegister::HStart), reg(RDP::VIRegister::VStart),
				reg(RDP::VIRegister::XScale), reg(RDP::VIRegister::YScale) }));
	}
}
