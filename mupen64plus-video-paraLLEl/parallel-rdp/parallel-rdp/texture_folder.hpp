// SPDX-License-Identifier: MIT
#pragma once

// Finds the textures in a folder of pictures, the form many packs are published
// in. Their names are the Rice way's,
// <game>#<texture CRC>#<format>#<size>[#<palette CRC>]_<kind>, or, in a pack for
// Project64, the MD5 of the texture. Rules, order and keys are those of
// tools/hires_pack_loose_png.py and tools/hires_pack_jabo.py, so a folder gives
// the same textures here as after conversion. Only a damaged picture can differ:
// the converter then takes the next file of the same key, which this cannot do,
// as nothing but names is read.

#include "rdp_hires_runtime_policy.hpp"
#include "utf8_file.hpp"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace RDP
{
namespace detail
{
// Texture names are ASCII; other bytes compare as they are.
inline std::string folder_lower(std::string text)
{
	for (auto &c : text)
		if (c >= 'A' && c <= 'Z')
			c = char(c + ('a' - 'A'));
	return text;
}

struct RiceTextureName
{
	enum class Kind { Whole, Colour, Alpha, Indices };
	uint64_t checksum64 = 0;
	uint16_t formatsize = 0;
	Kind kind = Kind::Whole;
};

// `count` hex digits at `at`; moves `at` behind them.
inline bool parse_rice_hex(const std::string &text, size_t &at, unsigned count, uint32_t &value)
{
	if (text.size() - at < count)
		return false;
	value = 0;
	for (unsigned i = 0; i < count; i++, at++)
	{
		const char c = text[at];
		if (c >= '0' && c <= '9')
			value = value << 4 | uint32_t(c - '0');
		else if (c >= 'a' && c <= 'f')
			value = value << 4 | uint32_t(c - 'a' + 10);
		else
			return false;
	}
	return true;
}

// `tail` is what follows the game's name, in lower case: "#1234abcd#0#2_all.png".
inline bool parse_rice_texture_name(const std::string &tail, RiceTextureName &out)
{
	size_t at = 0;
	const auto take = [&](char c) { return at < tail.size() && tail[at] == c && ++at; };
	uint32_t texture = 0, format = 0, size = 0, palette = 0;
	if (!take('#'))
		return false;
	const bool any_texture = take('$');
	if (!any_texture && !parse_rice_hex(tail, at, 8, texture))
		return false;
	if (!take('#') || !parse_rice_hex(tail, at, 1, format) || !take('#') || !parse_rice_hex(tail, at, 1, size))
		return false;
	if (take('#'))
	{
		// "$" stands for any palette, which is a key without one.
		if ((any_texture || !take('$')) && !parse_rice_hex(tail, at, 8, palette))
			return false;
	}
	else if (any_texture)
		return false;
	if (!take('_') || (!any_texture && texture == 0))
		return false;

	const auto end = tail.substr(at);
	if (end == "all.png" || end == "allcibyrgba.png" || end == "cibyrgba.png")
		out.kind = RiceTextureName::Kind::Whole;
	else if (end == "rgb.png" || end == "rgb.bmp")
		out.kind = RiceTextureName::Kind::Colour;
	else if (end == "a.png" || end == "a.bmp")
		out.kind = RiceTextureName::Kind::Alpha;
	else if (end == "ci.bmp" && format == 2 && size <= 1)
		out.kind = RiceTextureName::Kind::Indices;
	else
		return false;
	out.checksum64 = any_texture ? palette : uint64_t(palette) << 32 | texture;
	out.formatsize = uint16_t(format | size << 8);
	return out.checksum64 != 0;
}

struct FolderTexture
{
	// For an MD5 name its two halves, as the draw-time key has them, and no format.
	bool is_jabo = false;
	uint64_t checksum64 = 0, selector_checksum64 = 0;
	uint16_t formatsize = 0;
	bool indexed = false;
	// Relative to the folder. `alpha` names the file whose red channel is the
	// alpha of a picture stored in two; `opaque` says such a picture has none.
	std::string file, alpha;
	bool opaque = false;
};

struct TextureFolder
{
	enum class Result { Found, Nothing, TooLarge, Cancelled };
	std::vector<FolderTexture> textures;
	// Over every name in walking order: tells whether files came, went or moved.
	uint32_t names_hash = 0x811c9dc5u;

	// The textures whose names start with `game` + "#", or, when there are none,
	// with the name most of the files have: who puts a folder in the game's place
	// means that game. Names that are an MD5 say no game; the folder is a
	// Project64 pack when it has more of them. Several textures of one key stay
	// in the order in which they are to be tried.
	Result scan(const std::string &root, const std::string &game, const std::atomic<bool> *cancel)
	{
		std::vector<Group> found;
		const Result result = walk(root, "", 0, found, cancel);
		if (result != Result::Found)
			return result;
		size_t rice_names = 0;
		for (const auto &group : found)
			rice_names += group.names.size();
		if (md5_textures.size() > rice_names)
		{
			textures = std::move(md5_textures);
			return Result::Found;
		}
		const auto wanted = folder_lower(game);
		std::map<std::string, size_t> games;
		for (const auto &group : found)
			for (const auto &name : group.names)
				games[name.second.substr(0, name.second.find('#'))]++;
		std::string chosen = wanted;
		if (!games.count(wanted) && !games.empty())
			chosen = std::max_element(games.begin(), games.end(),
			                          [](const std::pair<const std::string, size_t> &a, const std::pair<const std::string, size_t> &b) {
				                          return a.second < b.second;
			                          })->first;
		for (const auto &group : found)
			add_group(group, chosen);
		return textures.empty() ? Result::Nothing : Result::Found;
	}

private:
	static constexpr unsigned MaxDepth = 16;
	static constexpr size_t MaxNames = 1u << 20;

	// Neighbouring picture files of one directory: (name, lower-case name).
	// The files of a directory are split where one of its folders comes between.
	struct Group
	{
		std::string directory;
		std::vector<std::pair<std::string, std::string>> names;
		// All of the directory's names, for the other half of a picture.
		std::shared_ptr<std::unordered_map<std::string, std::string>> siblings;
	};
	size_t names_seen = 0;
	std::vector<FolderTexture> md5_textures;

	static bool ends_with(const std::string &text, const char *end)
	{
		const std::string suffix = end;
		return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
	}

	Result walk(const std::string &root, const std::string &directory, unsigned depth, std::vector<Group> &found,
	            const std::atomic<bool> *cancel)
	{
		if (cancel && *cancel)
			return Result::Cancelled;
		std::vector<std::string> names;
		utf8::list_directory(directory.empty() ? root : root + "/" + directory, names);
		names_seen += names.size();
		if (names_seen > MaxNames)
			return Result::TooLarge;
		std::vector<std::pair<std::string, std::string>> sorted;
		sorted.reserve(names.size());
		for (auto &name : names)
			if (name[0] != '.' && name.compare(0, 3, "~!~") != 0)
			{
				auto lower = folder_lower(name);
				sorted.push_back({ std::move(name), std::move(lower) });
			}
		// Upper case decides, as on the file systems the packs were made on:
		// '_' comes after the letters.
		std::sort(sorted.begin(), sorted.end(), [](const std::pair<std::string, std::string> &a, const std::pair<std::string, std::string> &b) {
			const auto upper = [](char c) { return uint8_t(c >= 'a' && c <= 'z' ? c - ('a' - 'A') : c); };
			const size_t common = std::min(a.second.size(), b.second.size());
			for (size_t i = 0; i < common; i++)
				if (a.second[i] != b.second[i])
					return upper(a.second[i]) < upper(b.second[i]);
			return a.second.size() != b.second.size() ? a.second.size() < b.second.size() : a.first < b.first;
		});

		auto siblings = std::make_shared<std::unordered_map<std::string, std::string>>();
		bool open = false;
		for (const auto &name : sorted)
		{
			const auto path = directory.empty() ? name.first : directory + "/" + name.first;
			uint8_t md5[16];
			if (hires_is_md5_texture_name(name.first, md5))
			{
				hash(path);
				FolderTexture texture;
				texture.is_jabo = true;
				for (unsigned i = 0; i < 16; i++)
					(i < 8 ? texture.checksum64 : texture.selector_checksum64) |= uint64_t(md5[i]) << (8 * (i & 7));
				texture.file = path;
				md5_textures.push_back(std::move(texture));
			}
			else if (ends_with(name.second, ".png") || ends_with(name.second, ".bmp"))
			{
				hash(path);
				if (name.second.find('#') == std::string::npos)
					continue;
				siblings->emplace(name.second, name.first);
				if (!open)
				{
					found.push_back({ directory, {}, siblings });
					open = true;
				}
				found.back().names.push_back(name);
			}
			else if (depth < MaxDepth && utf8::is_directory(root + "/" + path))
			{
				open = false;
				const Result result = walk(root, path, depth + 1, found, cancel);
				if (result != Result::Found)
					return result;
			}
		}
		return Result::Found;
	}

	void hash(const std::string &path)
	{
		for (char c : path)
			names_hash = (names_hash ^ uint8_t(c)) * 0x01000193u;
		names_hash = (names_hash ^ '\n') * 0x01000193u;
	}

	void add_group(const Group &group, const std::string &game)
	{
		const auto path = [&](const std::string &name) {
			return group.directory.empty() ? name : group.directory + "/" + name;
		};
		for (const auto &name : group.names)
		{
			RiceTextureName parsed;
			if (name.second.compare(0, game.size(), game) != 0 ||
			    !parse_rice_texture_name(name.second.substr(game.size()), parsed))
				continue;
			FolderTexture texture;
			texture.checksum64 = parsed.checksum64;
			texture.formatsize = parsed.formatsize;
			texture.indexed = parsed.kind == RiceTextureName::Kind::Indices;
			texture.file = path(name.first);
			if (parsed.kind == RiceTextureName::Kind::Colour || parsed.kind == RiceTextureName::Kind::Alpha)
			{
				const auto stem = name.second.substr(0, name.second.rfind('_'));
				const auto sibling = [&](const char *png, const char *bmp) -> std::string {
					for (const char *end : { png, bmp })
					{
						const auto it = group.siblings->find(stem + end);
						if (it != group.siblings->end())
							return path(it->second);
					}
					return {};
				};
				texture.file = sibling("_rgb.png", "_rgb.bmp");
				texture.alpha = sibling("_a.png", "_a.bmp");
				texture.opaque = texture.alpha.empty();
				if (texture.file.empty())
					continue;
			}
			textures.push_back(std::move(texture));
		}
	}
};
}
}
