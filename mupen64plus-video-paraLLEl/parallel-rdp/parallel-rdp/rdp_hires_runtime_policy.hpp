// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace RDP
{
namespace detail
{
enum class HiresConfigureOutcome
{
	Disabled,
	MissingPath,
	LoadFailed,
	LoadSucceeded
};

// Header bytes are in canonical (big-endian ROM) order. This is an identity
// convention, not a ROM binding: regions and hacks retaining a Name share packs.
inline std::string hires_gliden_ident(const uint8_t *header64)
{
	std::string name;
	for (unsigned i = 0x20; i < 0x34 && header64[i]; i++)
		name += char(header64[i]);
	while (!name.empty() && name.back() == ' ')
		name.pop_back();
	for (auto &c : name)
		if (c == ':' || c == '/')
			c = '-';
	return name;
}

inline std::string hires_game_ident(const uint8_t *header64)
{
	const auto name = hires_gliden_ident(header64);
	const std::string code(reinterpret_cast<const char *>(header64 + 0x3b), 4);
	const bool usable_name = !name.empty() && std::all_of(name.begin(), name.end(), [](unsigned char c) {
		return c >= 0x20 && c <= 0x7e && std::string("<>\"\\|?*").find(char(c)) == std::string::npos;
	});
	if (usable_name && code != "CPSJ" && code != "CP2J")
		return name;
	return std::all_of(code.begin(), code.end(), [](unsigned char c) { return c >= 0x20 && c <= 0x7e; }) ?
	       code : std::string();
}

inline std::string hires_ascii_fold(std::string name, bool alphanumeric_only = false)
{
	std::string result;
	for (unsigned char c : name)
	{
		if (c >= 'A' && c <= 'Z')
			c += 'a' - 'A';
		if (!alphanumeric_only || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
			result += char(c);
	}
	return result;
}

inline bool hires_has_suffix(const std::string &name, const std::string &suffix)
{
	return name.size() >= suffix.size() &&
	       hires_ascii_fold(name.substr(name.size() - suffix.size())) == suffix;
}

inline std::string hires_path_filename(const std::string &path)
{
	return path.substr(path.find_last_of("/\\") + 1);
}

// A picture named the Rice way, <game>#<texture CRC>#..., of any game or of the
// one given (in lower case). Whether the rest of the name is right shows when
// the folder is read.
inline bool hires_is_texture_name(const std::string &file, const std::string &game = {})
{
	const size_t mark = file.find('#');
	return mark != std::string::npos && (hires_has_suffix(file, ".png") || hires_has_suffix(file, ".bmp")) &&
	       (game.empty() || hires_ascii_fold(file.substr(0, mark)) == game);
}

// A texture of a Project64 pack: the 32 hex digits of an MD5 and nothing else
// before the extension. `md5` gets its 16 bytes.
inline bool hires_is_md5_texture_name(const std::string &file, uint8_t *md5 = nullptr)
{
	if (file.size() < 36 || file[32] != '.')
		return false;
	const auto lower = hires_ascii_fold(file);
	const auto extension = lower.substr(33);
	if (extension != "png" && extension != "dds" && extension != "jpg" && extension != "jpeg")
		return false;
	for (unsigned i = 0; i < 32; i++)
	{
		const char c = lower[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
			return false;
		const auto digit = uint8_t(c <= '9' ? c - '0' : c - 'a' + 10);
		if (md5)
			md5[i / 2] = i % 2 ? uint8_t(md5[i / 2] | digit) : uint8_t(digit << 4);
	}
	return true;
}

// I/O supplies existing regular files/directories and the regular files below
// each directory, named relative to it ("cache/x.hts"), HIRES_LISTING_DEPTH
// levels down. No filesystem operations occur in the selection policy.
constexpr unsigned HIRES_LISTING_DEPTH = 6;
struct HiresListingEntry
{
	std::string path;
	bool directory;
	std::vector<std::string> files;
};

struct HiresPackageSelection
{
	std::vector<std::string> paths;
	std::vector<std::string> near_misses;
	std::vector<std::string> different_game;
	std::vector<std::string> unconverted;
	std::vector<std::string> archives;
	// Project64 packs without a game's name on any folder, where no other pack is installed.
	std::vector<std::string> unnamed;
};

// Packs are published in archives, which the core does not open.
inline bool hires_is_archive(const std::string &file)
{
	return hires_has_suffix(file, ".zip") || hires_has_suffix(file, ".7z") || hires_has_suffix(file, ".rar");
}

// Archives a player probably meant to extract for this game: in its directory,
// with its name in theirs, or lying in a root that holds nothing else.
inline std::vector<std::string> hires_unopened_archives(const std::string &ident, const std::string &gliden_ident,
                                                        const std::vector<HiresListingEntry> &listing)
{
	const auto exact = hires_ascii_fold(ident), gliden = hires_ascii_fold(gliden_ident);
	const auto folded = hires_ascii_fold(ident, true), folded_gliden = hires_ascii_fold(gliden_ident, true);
	std::vector<std::string> result;
	bool only_archives = true;
	for (const auto &entry : listing)
	{
		const auto name = hires_path_filename(entry.path);
		if (name.empty() || name[0] == '.')
			continue;
		only_archives = only_archives && !entry.directory && hires_is_archive(name);
		const auto lower = hires_ascii_fold(name);
		const auto stem = hires_ascii_fold(name, true);
		if (entry.directory && (lower == exact || lower == gliden))
		{
			for (const auto &file : entry.files)
				if (hires_is_archive(file))
					result.push_back(entry.path + "/" + file);
		}
		else if (!entry.directory && hires_is_archive(name) &&
		         ((!folded.empty() && stem.find(folded) != std::string::npos) ||
		          (!folded_gliden.empty() && stem.find(folded_gliden) != std::string::npos)))
			result.push_back(entry.path);
	}
	if (result.empty() && only_archives)
		for (const auto &entry : listing)
			if (hires_is_archive(entry.path) && hires_path_filename(entry.path)[0] != '.')
				result.push_back(entry.path);
	std::sort(result.begin(), result.end());
	return result;
}

// These two Japanese games have a western game's name in their header, so a pack
// named after it is for the other game unless it lies in this one's directory.
inline bool hires_ident_is_shared(const std::string &ident, const std::string &gliden_ident)
{
	return (ident == "CPSJ" || ident == "CP2J") && hires_ascii_fold(gliden_ident) != hires_ascii_fold(ident);
}

// Which files are this game's packs, in load order: a later one wins a key.
//
// A .phrb belongs to a game by its own name or its directory's, <ident>. A
// GLideN64 cache carries the game's name in the file name GLideN64 gives it,
// <GLideN64 name>_HIRESTEXTURES.hts, so it counts wherever it was extracted
// below the root; in the game's directory any .hts counts. Caches load only
// when the game has no .phrb: a package may be a curated copy of a cache lying
// beside it, whose left-out pictures must not come back. The same goes for the
// .htc form, which loads only when there is no .hts: packs come with both, and
// a .htc has to be unpacked first. Without any of them a folder of pictures
// loads whose names start with <GLideN64 name>#, or which has the game's name
// itself and holds pictures named that way for some game. The pictures of a
// Project64 pack do not name their game, but Project64 wants them in a folder
// with the ROM's name, so such a folder counts wherever it was extracted.
inline HiresPackageSelection select_hires_packages(const std::string &ident, const std::string &gliden_ident,
                                                   const std::vector<HiresListingEntry> &listing)
{
	HiresPackageSelection result;
	if (ident.empty())
		return result;
	const auto exact = hires_ascii_fold(ident);
	const auto gliden = hires_ascii_fold(gliden_ident);
	const auto folded = hires_ascii_fold(ident, true);
	const auto folded_gliden = hires_ascii_fold(gliden_ident, true);
	const auto cache_stem = gliden + "_hirestextures";
	const bool shared_name = hires_ident_is_shared(ident, gliden_ident);
	std::vector<std::string> directory_packages, caches, compressed_caches, folders;
	size_t installed = 0;
	const auto is_cache = [](const std::string &file) {
		return hires_has_suffix(file, ".hts") || hires_has_suffix(file, ".htc");
	};
	const auto is_named_cache = [&](const std::string &lower) {
		return !gliden.empty() && (lower == cache_stem + ".hts" || lower == cache_stem + ".htc");
	};
	const auto cache_list = [&](const std::string &path) -> std::vector<std::string> & {
		return hires_has_suffix(path, ".htc") ? compressed_caches : caches;
	};
	for (const auto &entry : listing)
	{
		const auto name = hires_path_filename(entry.path);
		if (name.empty() || name[0] == '.')
			continue;
		const auto lower = hires_ascii_fold(name);
		const bool phrb = !entry.directory && hires_has_suffix(name, ".phrb");
		const auto label = hires_ascii_fold(phrb ? name.substr(0, name.size() - 5) : name);
		const bool match = label == exact;

		const auto add_cache = [&](const std::string &path) {
			// The name fits two games; lying in this game's directory settles it.
			if (shared_name && !match)
				result.different_game.push_back(path);
			else
				cache_list(path).push_back(path);
		};
		if (!entry.directory && is_named_cache(lower))
			add_cache(entry.path);

		bool has_package = false, has_source = false, has_named_cache = false, has_textures = false, has_own_textures = false, has_md5_textures = false, has_other_package = false;
		for (const auto &file : entry.files)
		{
			const auto base = hires_path_filename(file);
			if (base.empty() || file[0] == '.')
				continue;
			const bool top_level = base.size() == file.size();
			if (match && top_level && hires_has_suffix(base, ".phrb"))
			{
				directory_packages.push_back(entry.path + "/" + file);
				has_package = true;
			}
			else if (is_named_cache(hires_ascii_fold(base)))
			{
				add_cache(entry.path + "/" + file);
				has_named_cache = true;
			}
			else if (match && top_level && is_cache(base))
			{
				cache_list(file).push_back(entry.path + "/" + file);
				has_package = true;
			}
			else if (hires_is_md5_texture_name(base))
			{
				has_textures = has_md5_textures = true;
				size_t end = 0;
				while (!match && label != gliden && (end = file.find('/', end + 1)) != std::string::npos)
				{
					const auto folder = hires_ascii_fold(hires_path_filename(file.substr(0, end)));
					if (folder != exact && (gliden.empty() || folder != gliden))
						continue;
					const auto path = entry.path + "/" + file.substr(0, end);
					auto &list = shared_name && folder != exact ? result.different_game : folders;
					if (std::find(list.begin(), list.end(), path) == list.end())
						list.push_back(path);
					has_named_cache = true;
					break;
				}
			}
			else if (hires_is_texture_name(base))
			{
				has_textures = true;
				has_own_textures = has_own_textures || hires_is_texture_name(base, gliden);
			}
			else
				has_source = has_source || is_cache(base) || hires_has_suffix(base, ".png") || hires_has_suffix(base, ".dds");
			has_other_package = has_other_package || is_cache(base) || hires_has_suffix(base, ".phrb");
		}
		installed += has_textures || has_other_package || phrb || (!entry.directory && is_cache(name));

		if (match && phrb)
			result.paths.push_back(entry.path);
		if (has_own_textures && shared_name)
			result.different_game.push_back(entry.path);
		else if (has_own_textures || (has_textures && (match || (!gliden.empty() && label == gliden && !shared_name))))
		{
			folders.push_back(entry.path);
			has_named_cache = true;
		}
		if (has_md5_textures && !has_package && !has_named_cache && label != gliden)
			result.unnamed.push_back(entry.path);
		if (!match && !has_named_cache && (entry.directory || phrb))
		{
			const auto folded_near = hires_ascii_fold(label, true);
			if (shared_name && !gliden.empty() &&
			    (label == gliden || (!folded_near.empty() && folded_near == folded_gliden)))
				result.different_game.push_back(entry.path);
			else if ((!folded_near.empty() && (folded_near == folded || folded_near == folded_gliden)) ||
			         (!gliden.empty() && label == gliden))
				result.near_misses.push_back(entry.path);
		}
		if (entry.directory && !gliden.empty() && label == gliden && !has_package && !has_named_cache && has_source)
			result.unconverted.push_back(entry.path);
	}
	std::sort(result.paths.begin(), result.paths.end());
	std::sort(directory_packages.begin(), directory_packages.end());
	std::sort(caches.begin(), caches.end());
	std::sort(compressed_caches.begin(), compressed_caches.end());
	std::sort(folders.begin(), folders.end());
	result.paths.insert(result.paths.end(), directory_packages.begin(), directory_packages.end());
	if (result.paths.empty())
		result.paths = std::move(!caches.empty() ? caches : !compressed_caches.empty() ? compressed_caches : folders);
	// Beside other packs it is more likely for another game than for this one.
	if (!result.paths.empty() || result.unnamed.size() != installed)
		result.unnamed.clear();
	if (result.paths.empty())
		result.archives = hires_unopened_archives(ident, gliden_ident, listing);
	std::sort(result.near_misses.begin(), result.near_misses.end());
	std::sort(result.different_game.begin(), result.different_game.end());
	std::sort(result.unconverted.begin(), result.unconverted.end());
	return result;
}

// Where Mupen64Plus and other cores keep a game's pack: exact paths, never a
// directory scan. The first that is there loads when the hires directory has
// nothing for the game. The expected type lets the adapter reject unrelated
// objects.
inline std::vector<HiresListingEntry> hires_legacy_sources(const std::string &system_dir,
                                                         const std::string &gliden_ident)
{
	if (system_dir.empty() || gliden_ident.empty())
		return {};
	const auto cache = system_dir + "/Mupen64plus/cache/" + gliden_ident + "_HIRESTEXTURES";
	return { { cache + ".hts", false, {} }, { cache + ".htc", false, {} },
	         { system_dir + "/Mupen64plus/hires_texture/" + gliden_ident, true, {} } };
}

inline HiresPackageSelection resolve_hires_cache_path(bool enable, const std::string &system_dir,
                                                      const std::string &ident, const std::string &gliden_ident,
                                                      const char *env_path,
                                                      const std::vector<HiresListingEntry> &listing)
{
	if (!enable)
		return {};
	if (env_path && *env_path)
		return { { env_path }, {}, {}, {}, {}, {} };
	if (system_dir.empty())
		return {};
	return select_hires_packages(ident, gliden_ident, listing);
}

// The texture dump (ADR-0038) goes beside the pack root, never inside it, so
// the pack listing never sees it: <system>/parallel-n64/hires-dump/<GLideN64
// ROM name>/, the name dumped files carry as their prefix. An override is the
// exact directory. Empty when there is no name to write under or nowhere to
// write.
inline std::string resolve_hires_dump_directory(const std::string &system_dir, const std::string &gliden_ident,
                                                const char *env_path)
{
	if (gliden_ident.empty())
		return {};
	if (env_path && *env_path)
		return env_path;
	if (system_dir.empty())
		return {};
	return system_dir + "/parallel-n64/hires-dump/" + gliden_ident;
}

// The dump hooks the draw-time key. With a pack attached that key runs only
// when the pack has compat or Jabo entries, so a pack keyed for the upload
// lane alone leaves nothing to dump. The frontend feeds this every time the
// dump or the pack changes and logs what it returns: one line each time that
// state begins, nothing otherwise.
struct HiresDumpScopeNotice
{
	bool blocked = false;

	const char *update(bool dumping, bool pack_attached, bool pack_has_draw_time_keys)
	{
		const bool was_blocked = blocked;
		blocked = dumping && pack_attached && !pack_has_draw_time_keys;
		if (!blocked || was_blocked)
			return nullptr;
		return "Hi-res texture dump: the attached pack has no compat or Jabo entries, so the draw-time key the "
		       "dump uses never runs; nothing will be dumped while it is attached.\n";
	}
};

inline HiresConfigureOutcome classify_hires_configure_outcome(bool enable, const char *cache_path, bool load_ok)
{
	if (!enable)
		return HiresConfigureOutcome::Disabled;
	if (!cache_path || !*cache_path)
		return HiresConfigureOutcome::MissingPath;
	return load_ok ? HiresConfigureOutcome::LoadSucceeded : HiresConfigureOutcome::LoadFailed;
}

inline bool should_attach_hires_provider(HiresConfigureOutcome outcome)
{
	return outcome == HiresConfigureOutcome::LoadSucceeded;
}

inline constexpr uint32_t hires_invalid_descriptor_index()
{
	return 0xffffffffu;
}

inline bool hires_descriptor_index_valid(uint32_t index)
{
	return index != hires_invalid_descriptor_index();
}
}
}
