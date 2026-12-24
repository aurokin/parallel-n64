// SPDX-License-Identifier: MIT

#include "texture_replacement.hpp"
#include "rdp_hires_picture_copy.hpp"
#include "rdp_hires_runtime_policy.hpp"
#include "texture_folder.hpp"
#include "texture_image_file.hpp"
#include "utf8_file.hpp"
#include "logging.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <iterator>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <new>
#include <set>
#include <system_error>
#include <thread>
#include <tuple>
#include <zlib.h>

namespace RDP
{
namespace
{
constexpr uint32_t GL_TEXFMT_GZ = 0x80000000u;
constexpr uint32_t GL_RGBA8 = 0x8058;
constexpr uint32_t GL_COLOR_INDEX8_EXT = 0x80e5;

constexpr uint16_t GL_COLOR_INDEX = 0x1900;
constexpr uint16_t GL_RGB = 0x1907;
constexpr uint16_t GL_RGBA = 0x1908;
constexpr uint16_t GL_LUMINANCE = 0x1909;

constexpr uint16_t GL_UNSIGNED_BYTE = 0x1401;
constexpr uint16_t GL_UNSIGNED_SHORT_4_4_4_4 = 0x8033;
constexpr uint16_t GL_UNSIGNED_SHORT_5_5_5_1 = 0x8034;
constexpr uint16_t GL_UNSIGNED_SHORT_5_6_5 = 0x8363;

constexpr uint64_t ORDERED_SURFACE_SELECTOR_TAG = 0x5352464300000000ull;
constexpr uint64_t ORDERED_SURFACE_SELECTOR_MASK = 0xffffffff00000000ull;

inline bool is_ordered_surface_selector(uint64_t selector_checksum64)
{
	return (selector_checksum64 & ORDERED_SURFACE_SELECTOR_MASK) == ORDERED_SURFACE_SELECTOR_TAG;
}

inline uint64_t compose_hires_checksum64(uint32_t texture_crc, uint32_t palette_crc)
{
	return (uint64_t(palette_crc) << 32) | uint64_t(texture_crc);
}

// Package limits (tools/PHRB_FORMAT.md). The largest converted pack has 51,211
// assets, 16 MB of tables and a 10240-pixel side. At these limits a crafted
// package can make the loader hold about 400 MB of entries.
constexpr uint32_t PHRB_MAX_RECORDS = 1u << 18;
constexpr uint32_t PHRB_MAX_ASSETS = 1u << 18;
constexpr uint64_t PHRB_MAX_TABLE_BYTES = 128ull << 20;
constexpr uint32_t PHRB_MAX_DIMENSION = 16384;
// 256 MiB once decoded to RGBA8.
constexpr uint64_t PHRB_MAX_PIXELS = 1ull << 26;

// Stored bytes per pixel of the pixel encodings the decoder supports; 0 if unsupported.
inline uint32_t encoded_bytes_per_pixel(uint32_t texture_format, uint32_t pixel_type)
{
	switch (texture_format)
	{
	case GL_COLOR_INDEX:
	case GL_LUMINANCE:
		return pixel_type == GL_UNSIGNED_BYTE ? 1 : 0;
	case GL_RGB:
		return pixel_type == GL_UNSIGNED_BYTE ? 3 : pixel_type == GL_UNSIGNED_SHORT_5_6_5 ? 2 : 0;
	case GL_RGBA:
		if (pixel_type == GL_UNSIGNED_BYTE)
			return 4;
		return pixel_type == GL_UNSIGNED_SHORT_4_4_4_4 || pixel_type == GL_UNSIGNED_SHORT_5_5_5_1 ? 2 : 0;
	default:
		return 0;
	}
}

template <typename... Args>
std::string format_reason(const char *format, Args... args)
{
	char buffer[256];
	std::snprintf(buffer, sizeof(buffer), format, args...);
	return buffer;
}

#pragma pack(push, 1)

struct PHRBHeader
{
	char magic[4] = {};
	uint32_t version = 0;
	uint32_t record_count = 0;
	uint32_t asset_count = 0;
	uint32_t record_table_offset = 0;
	uint32_t asset_table_offset = 0;
	uint32_t string_table_offset = 0;
	uint32_t blob_offset = 0;
};

struct PHRBRecordV4
{
	uint32_t policy_key_offset = 0;
	uint32_t sampled_object_id_offset = 0;
	uint32_t record_flags = 0;
	uint32_t fmt = 0;
	uint32_t siz = 0;
	uint32_t tex_offset = 0;
	uint32_t stride = 0;
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t formatsize = 0;
	uint32_t sampled_low32 = 0;
	uint32_t sampled_entry_pcrc = 0;
	uint32_t sampled_sparse_pcrc = 0;
	uint32_t asset_candidate_count = 0;
};

// Version 8 appends a record key: Rice (the V4 identity fields) or a Jabo MD5.
struct PHRBRecordV8
{
	PHRBRecordV4 v4;
	uint32_t key_kind = 0;
	uint8_t key[16] = {};
};

constexpr uint32_t PHRB_RECORD_FLAG_RUNTIME_READY = 1u << 0;
constexpr uint32_t PHRB_RECORD_FLAG_ALTERNATIVE_CI4_KEYS = 1u << 1;
constexpr uint32_t PHRB_KEY_KIND_RICE = 0;
constexpr uint32_t PHRB_KEY_KIND_JABO_MD5 = 1;

struct PHRBAssetV7
{
	uint32_t record_index = 0;
	uint32_t replacement_id_offset = 0;
	uint32_t legacy_source_path_offset = 0;
	uint32_t rgba_rel_path_offset = 0;
	uint32_t variant_group_id_offset = 0;
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t format = 0;
	uint32_t texture_format = 0;
	uint32_t pixel_type = 0;
	uint32_t legacy_formatsize = 0;
	uint64_t selector_checksum64 = 0;
	uint64_t legacy_checksum64 = 0;
	uint64_t rgba_blob_offset = 0;
	uint64_t rgba_blob_size = 0;
};

#pragma pack(pop)

static_assert(sizeof(PHRBHeader) == 32, "PHRBHeader must stay packed on disk.");
static_assert(sizeof(PHRBRecordV4) == 56, "PHRBRecordV4 must stay packed on disk.");
static_assert(sizeof(PHRBRecordV8) == 76, "PHRBRecordV8 must stay packed on disk.");
static_assert(sizeof(PHRBAssetV7) == 76, "PHRBAssetV7 must stay packed on disk.");

inline bool phrb_magic_ok(const char magic[4])
{
	return magic[0] == 'P' && magic[1] == 'H' && magic[2] == 'R' && magic[3] == 'B';
}

template <typename T>
inline bool read_pod_from_blob(const std::vector<uint8_t> &blob, size_t offset, T &value)
{
	if (offset + sizeof(T) > blob.size())
		return false;
	std::memcpy(&value, blob.data() + offset, sizeof(T));
	return true;
}

template <typename T>
inline bool read_exact(std::ifstream &file, T &value)
{
	file.read(reinterpret_cast<char *>(&value), sizeof(value));
	return file.good();
}

inline bool read_exact(std::ifstream &file, std::vector<uint8_t> &blob)
{
	if (blob.empty())
		return true;
	file.read(reinterpret_cast<char *>(blob.data()), static_cast<std::streamsize>(blob.size()));
	return file.good();
}

inline bool has_suffix(const std::string &name, const char *suffix)
{
	const size_t name_len = name.size();
	const size_t suffix_len = std::strlen(suffix);
	if (name_len < suffix_len)
		return false;

	for (size_t i = 0; i < suffix_len; i++)
	{
		char a = name[name_len - suffix_len + i];
		char b = suffix[i];
		if (a >= 'A' && a <= 'Z')
			a = char(a - 'A' + 'a');
		if (b >= 'A' && b <= 'Z')
			b = char(b - 'A' + 'a');
		if (a != b)
			return false;
	}

	return true;
}

inline bool is_phrb_cache_path(const std::string &name)
{
	return has_suffix(name, ".phrb");
}

// A GLideN64 texture storage file, which the core reads as it is.
inline bool is_hts_cache_path(const std::string &name)
{
	return has_suffix(name, ".hts");
}

inline bool is_htc_cache_path(const std::string &name)
{
	return has_suffix(name, ".htc");
}

inline bool is_package_path(const std::string &name)
{
	return is_phrb_cache_path(name) || is_hts_cache_path(name) || is_htc_cache_path(name);
}

// Records of a .htc are read from its unpacked copy; everything a player sees
// names the pack.
constexpr char HTC_UNPACKED_SUFFIX[] = ".unpacked";

inline std::string pack_of_source(const std::string &source)
{
	return has_suffix(source, HTC_UNPACKED_SUFFIX) ? source.substr(0, source.size() - (sizeof(HTC_UNPACKED_SUFFIX) - 1)) : source;
}

// FNV-1a over the distinct CI4 keys, sorted, each as eight little-endian bytes,
// of the packs whose CI4 keys are GLideN64's alternative ones. The converter
// knows the same packs (tools/hires_pack_ci4_keys.py, which names them); every
// other pack has the usual keys. PHRB packages carry the answer in a flag.
constexpr uint64_t HTS_ALTERNATIVE_CI4_KEY_PACKS[] = {
	0x86ea1515cc74de63ull, 0x4e381ca7d4b3b0dfull, 0x31df7c7726308747ull,
};

inline uint64_t ci4_key_fingerprint(std::vector<uint64_t> keys)
{
	std::sort(keys.begin(), keys.end());
	keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
	uint64_t hash = 0xcbf29ce484222325ull;
	for (uint64_t key : keys)
		for (unsigned i = 0; i < 8; i++)
			hash = (hash ^ uint8_t(key >> (8 * i))) * 0x100000001b3ull;
	return hash;
}

// What an extraction that failed leaves behind.
constexpr const char *EMPTY_PACK_FILE = "the file is empty; extract the pack again";

// Images a pack stores under another texture's key; the game's own texture
// shows instead. tools/hires_pack_known_bad.py has the evidence for each. The
// picture is part of the match, so a corrected release keeps its own.
struct KnownBadImage
{
	uint64_t checksum64;
	uint32_t width, height, rgba8_crc32;
};
// A change here must raise HTS_INDEX_VERSION.
constexpr KnownBadImage KNOWN_BAD_IMAGES[] = {
	{ 0x35b459bdull, 40, 40, 0xcc04ed57u },
};

inline uint8_t expand_4_to_8(uint32_t v)
{
	return static_cast<uint8_t>((v << 4) | v);
}

inline uint8_t expand_5_to_8(uint32_t v)
{
	return static_cast<uint8_t>((v << 3) | (v >> 2));
}

inline uint8_t expand_6_to_8(uint32_t v)
{
	return static_cast<uint8_t>((v << 2) | (v >> 4));
}

template <typename T>
inline void hash_combine(size_t &seed, const T &value)
{
	seed ^= std::hash<T>{}(value) + 0x9e3779b97f4a7c15ull + (seed << 6u) + (seed >> 2u);
}
}

bool ReplacementProvider::enabled() const
{
	return enabled_;
}

void ReplacementProvider::set_enabled(bool enable)
{
	enabled_ = enable;
}

size_t ReplacementProvider::SampledLookupKeyHash::operator()(const SampledLookupKey &key) const
{
	size_t seed = 0;
	hash_combine(seed, key.sampled_fmt);
	hash_combine(seed, key.sampled_siz);
	hash_combine(seed, key.sampled_tex_offset);
	hash_combine(seed, key.sampled_stride);
	hash_combine(seed, key.sampled_width);
	hash_combine(seed, key.sampled_height);
	hash_combine(seed, key.sampled_low32);
	hash_combine(seed, key.sampled_palette_crc);
	hash_combine(seed, key.formatsize);
	hash_combine(seed, key.selector_checksum64);
	return seed;
}

size_t ReplacementProvider::SampledFamilyLookupKeyHash::operator()(const SampledFamilyLookupKey &key) const
{
	size_t seed = 0;
	hash_combine(seed, key.sampled_fmt);
	hash_combine(seed, key.sampled_siz);
	hash_combine(seed, key.sampled_tex_offset);
	hash_combine(seed, key.sampled_stride);
	hash_combine(seed, key.sampled_width);
	hash_combine(seed, key.sampled_height);
	hash_combine(seed, key.sampled_low32);
	hash_combine(seed, key.sampled_palette_crc);
	hash_combine(seed, key.formatsize);
	return seed;
}

size_t ReplacementProvider::ChecksumLookupKeyHash::operator()(const ChecksumLookupKey &key) const
{
	size_t seed = 0;
	hash_combine(seed, key.checksum64);
	hash_combine(seed, key.selector_checksum64);
	hash_combine(seed, key.formatsize);
	return seed;
}

ReplacementProvider::SampledLookupKey ReplacementProvider::make_sampled_lookup_key(uint32_t sampled_fmt,
                                                                                    uint32_t sampled_siz,
                                                                                    uint32_t sampled_tex_offset,
                                                                                    uint32_t sampled_stride,
                                                                                    uint32_t sampled_width,
                                                                                    uint32_t sampled_height,
                                                                                    uint32_t sampled_low32,
                                                                                    uint32_t sampled_palette_crc,
                                                                                    uint16_t formatsize,
                                                                                    uint64_t selector_checksum64)
{
	SampledLookupKey key = {};
	key.sampled_fmt = sampled_fmt;
	key.sampled_siz = sampled_siz;
	key.sampled_tex_offset = sampled_tex_offset;
	key.sampled_stride = sampled_stride;
	key.sampled_width = sampled_width;
	key.sampled_height = sampled_height;
	key.sampled_low32 = sampled_low32;
	key.sampled_palette_crc = sampled_palette_crc;
	key.formatsize = formatsize;
	key.selector_checksum64 = selector_checksum64;
	return key;
}

ReplacementProvider::SampledFamilyLookupKey ReplacementProvider::make_sampled_family_lookup_key(uint32_t sampled_fmt,
                                                                                                 uint32_t sampled_siz,
                                                                                                 uint32_t sampled_tex_offset,
                                                                                                 uint32_t sampled_stride,
                                                                                                 uint32_t sampled_width,
                                                                                                 uint32_t sampled_height,
                                                                                                 uint32_t sampled_low32,
                                                                                                 uint32_t sampled_palette_crc,
                                                                                                 uint16_t formatsize)
{
	SampledFamilyLookupKey key = {};
	key.sampled_fmt = sampled_fmt;
	key.sampled_siz = sampled_siz;
	key.sampled_tex_offset = sampled_tex_offset;
	key.sampled_stride = sampled_stride;
	key.sampled_width = sampled_width;
	key.sampled_height = sampled_height;
	key.sampled_low32 = sampled_low32;
	key.sampled_palette_crc = sampled_palette_crc;
	key.formatsize = formatsize;
	return key;
}

bool ReplacementProvider::prefer_sampled_duplicate_candidate(const Entry &active, const Entry &candidate)
{
	// Byte order, as std::string comparison gave; entries never hold embedded NULs.
	auto compare_string_pref = [](const char *a, const char *b) -> int {
		const bool a_empty = *a == '\0';
		const bool b_empty = *b == '\0';
		if (a_empty != b_empty)
			return a_empty ? 1 : -1;
		const int cmp = std::strcmp(a, b);
		return cmp < 0 ? -1 : cmp > 0 ? 1 : 0;
	};

	auto compare_uint32 = [](uint32_t a, uint32_t b) -> int {
		if (a < b)
			return -1;
		if (a > b)
			return 1;
		return 0;
	};

	int cmp = compare_string_pref(candidate.phrb_replacement_id, active.phrb_replacement_id);
	if (cmp != 0)
		return cmp < 0;

	cmp = compare_string_pref(candidate.source_path.c_str(), active.source_path.c_str());
	if (cmp != 0)
		return cmp < 0;

	cmp = compare_uint32(candidate.width, active.width);
	if (cmp != 0)
		return cmp < 0;

	cmp = compare_uint32(candidate.height, active.height);
	if (cmp != 0)
		return cmp < 0;

	cmp = compare_uint32(candidate.data_size, active.data_size);
	if (cmp != 0)
		return cmp < 0;

	return false;
}

void ReplacementProvider::add_entry(Entry &&entry)
{
	const size_t index = entries_.size();
	entries_.push_back(std::move(entry));
	const Entry &stored = entries_.back();
	if (stored.is_jabo)
	{
		// Like the checksum indices, a later package's entry wins.
		jabo_index_[JaboKey{ stored.checksum64, stored.selector_checksum64 }] = index;
		return;
	}
	if (!stored.has_native_sampled_identity && stored.width >= detail::HIRES_PICTURE_MIN_WIDTH &&
	    (stored.formatsize == formatsize_key(TextureFormat::RGBA, TextureSize::Bpp16) || !stored.formatsize))
		has_picture_entries_ = true;
	auto &checksum_index = stored.has_native_sampled_identity ? native_checksum_index_ : compat_checksum_index_;
	checksum_index.latest[stored.checksum64] = index;
	checksum_index.exact[ChecksumLookupKey{ stored.checksum64, stored.selector_checksum64, stored.formatsize }] = index;
	if (stored.has_native_sampled_identity)
	{
		auto sampled_key = make_sampled_lookup_key(
			stored.sampled_fmt,
			stored.sampled_siz,
			stored.sampled_tex_offset,
			stored.sampled_stride,
			stored.sampled_width,
			stored.sampled_height,
			stored.sampled_low32,
			stored.sampled_palette_crc,
			stored.formatsize,
			stored.selector_checksum64);
		auto duplicate_it = sampled_index_.find(sampled_key);
		if (duplicate_it != sampled_index_.end())
		{
			auto inserted = sampled_duplicate_index_.emplace(sampled_key, 1u);
			if (!inserted.second)
				inserted.first->second++;
			if (prefer_sampled_duplicate_candidate(entries_[duplicate_it->second], stored))
			{
				duplicate_it->second = index;
				sampled_duplicate_reordered_.insert(sampled_key);
			}
		}
		else
			sampled_index_[sampled_key] = index;

		auto sampled_family_key = make_sampled_family_lookup_key(
			stored.sampled_fmt,
			stored.sampled_siz,
			stored.sampled_tex_offset,
			stored.sampled_stride,
			stored.sampled_width,
			stored.sampled_height,
			stored.sampled_low32,
			stored.sampled_palette_crc,
			stored.formatsize);
		SampledFamilySelectors first;
		first.selector_checksum64 = stored.selector_checksum64;
		auto family = sampled_family_index_.emplace(sampled_family_key, first);
		if (!family.second && family.first->second.selector_checksum64 != stored.selector_checksum64)
			family.first->second.mixed = true;
	}
}

void ReplacementProvider::clear()
{
	load_error_ = ReplacementLoadStatus::NotFound;
	rejected_path_.clear();
	rejected_reason_.clear();
	loaded_path_.clear();
	entries_.clear();
	has_picture_entries_ = false;
	ci4_palette_keys_ = detail::HiresCI4PaletteKeys::Normal;
	string_tables_.clear();
	native_checksum_index_.clear();
	compat_checksum_index_.clear();
	sampled_index_.clear();
	sampled_duplicate_index_.clear();
	sampled_family_index_.clear();
	jabo_index_.clear();
	sampled_duplicate_reordered_.clear();
	jabo_intensity_alpha_decodes_ = 0;
	compat_ci_live_palette_decodes_ = 0;
}

size_t ReplacementProvider::entry_count() const
{
	return entries_.size();
}

bool ReplacementProvider::load_cache_dir(const std::string &path, bool append, const std::atomic<bool> *cancel)
{
	if (!append)
		clear();
	const auto previous_entries = entries_.size();

	std::vector<std::string> files;
	std::vector<std::string> names;
	if (utf8::list_directory(path, names))
	{
		for (const auto &name : names)
			if (name[0] != '.' && is_package_path(name))
				files.push_back(path + "/" + name);
	}
	else if (is_package_path(path))
	{
		files.push_back(path);
	}
	else
	{
		return false;
	}
	if (files.empty())
		files.push_back(path);

	// As in the system directory: a cache beside a package is most likely what
	// the package was made from.
	// Of its two forms the .hts can be read where it is.
	for (const auto form : { is_phrb_cache_path, is_hts_cache_path })
		if (std::any_of(files.begin(), files.end(), form))
			files.erase(std::remove_if(files.begin(), files.end(), [form](const std::string &file) { return !form(file); }),
			            files.end());
	std::sort(files.begin(), files.end());

	for (const auto &file : files)
	{
		if (cancel && *cancel)
			return false;
		std::string reason;
		const auto status = load_package(file, cancel, reason);
		if (status == ReplacementLoadStatus::Loaded)
		{
			if (loaded_path_.empty())
				loaded_path_ = file;
		}
		else if (status != ReplacementLoadStatus::NotFound && rejected_path_.empty())
		{
			load_error_ = status;
			rejected_path_ = file;
			rejected_reason_ = std::move(reason);
		}
	}

	return entries_.size() > previous_entries;
}

std::vector<ReplacementPackageStats> ReplacementProvider::package_stats() const
{
	std::vector<ReplacementPackageStats> packages;
	std::map<std::string, size_t> package_ids;
	for (const auto &entry : entries_)
		if (package_ids.emplace(entry.source_path, packages.size()).second)
		{
			ReplacementPackageStats stats;
			stats.path = pack_of_source(entry.source_path);
			packages.push_back(std::move(stats));
		}

	// The winner stays fixed while walking backwards. last_seen deduplicates
	// repeated keys within a package (each package's entries are contiguous).
	using Key = std::tuple<bool, uint64_t, uint16_t, uint64_t>;
	struct Owner { size_t winner, last_seen; };
	std::map<Key, Owner> owners;
	for (auto it = entries_.rbegin(); it != entries_.rend(); ++it)
	{
		const auto id = package_ids.at(it->source_path);
		const Key key(it->is_jabo, it->checksum64, it->is_jabo ? 0 : it->formatsize, it->selector_checksum64);
		auto inserted = owners.emplace(key, Owner{ id, id });
		auto &owner = inserted.first->second;
		if (!inserted.second && owner.last_seen == id)
			continue;
		auto &stats = packages[id];
		stats.records++;
		if (owner.winner != id)
		{
			stats.hidden_by_later++;
			const auto &winner = packages[owner.winner].path;
			if (stats.hidden_by.empty())
				stats.hidden_by = winner;
			else if (stats.hidden_by != winner)
				stats.multiple_hiders = true;
		}
		owner.last_seen = id;
	}
	return packages;
}

bool ReplacementProvider::has_phrb_compat_entries() const
{
	for (const auto &entry : entries_)
	{
		if (!entry.has_native_sampled_identity && !entry.is_jabo)
			return true;
	}

	return false;
}

bool ReplacementProvider::has_jabo_entries() const
{
	return !jabo_index_.empty();
}

std::vector<ReplacementImageName> ReplacementProvider::list_images(uint64_t most_pixels) const
{
	uint64_t pixels = 0;
	std::vector<const Entry *> found;
	for (const auto &entry : entries_)
	{
		// A record without a format serves draws of any, so its key is not known.
		if (entry.texture_format == GL_COLOR_INDEX || entry.has_native_sampled_identity || (!entry.is_jabo && !entry.formatsize))
			continue;
		pixels += uint64_t(entry.width) * entry.height;
		if (pixels > most_pixels)
			return {};
		// Not one that a later package or record hides.
		if (&entry == (entry.is_jabo ? find_jabo_entry(entry.checksum64, entry.selector_checksum64) :
		                               find_compat_entry(entry.checksum64, entry.formatsize, entry.selector_checksum64)))
			found.push_back(&entry);
	}
	std::stable_sort(found.begin(), found.end(), [](const Entry *a, const Entry *b) {
		const int order = a->source_path.compare(b->source_path);
		return order ? order < 0 : a->data_offset < b->data_offset;
	});
	std::vector<ReplacementImageName> names;
	names.reserve(found.size());
	for (const auto *entry : found)
	{
		ReplacementImageName name;
		name.checksum64 = entry->checksum64;
		name.selector_checksum64 = entry->selector_checksum64;
		name.formatsize = entry->formatsize;
		name.is_jabo = entry->is_jabo;
		name.width = entry->width;
		name.height = entry->height;
		names.push_back(name);
	}
	return names;
}

const ReplacementProvider::Entry *ReplacementProvider::find_jabo_entry(uint64_t key_lo, uint64_t key_hi) const
{
	auto it = jabo_index_.find(JaboKey{ key_lo, key_hi });
	return it != jabo_index_.end() ? &entries_[it->second] : nullptr;
}

bool ReplacementProvider::resolve_jabo_candidate(const uint8_t md5[16], ReplacementResolution *out) const
{
	if (!enabled_ || !out || jabo_index_.empty())
		return false;

	JaboKey key = {};
	for (unsigned i = 0; i < 16; i++)
		key[i >> 3] |= uint64_t(md5[i]) << (8 * (i & 7));
	return populate_resolution_from_entry(find_jabo_entry(key[0], key[1]), ReplacementResolutionKind::JaboMd5, false, out);
}

bool ReplacementProvider::decode_rgba8_jabo(uint64_t key_lo, uint64_t key_hi, uint32_t native_format, ReplacementImage *out) const
{
	if (!enabled_ || !out)
		return false;

	const Entry *entry = find_jabo_entry(key_lo, key_hi);
	if (!entry || !decode_entry_rgba8(*entry, out))
		return false;

	// Rice's I import treats alpha 254/255 as opaque for an intensity mask.
	// Apply this only in the Jabo namespace: its MD5 has no format metadata,
	// so the converter cannot decide which interpretation a draw needs.
	// IA has independent alpha; alpha below 254 preserves the entire image.
	if (native_format == 4)
	{
		bool opaque = true;
		for (size_t i = 3; i < out->rgba8.size(); i += 4)
			opaque = opaque && out->rgba8[i] >= 254;
		if (opaque)
		{
			bool changed = false;
			for (size_t i = 0; i < out->rgba8.size(); i += 4)
			{
				const uint8_t alpha = uint8_t((unsigned(out->rgba8[i]) + out->rgba8[i + 1] + out->rgba8[i + 2]) / 3);
				changed = changed || alpha != out->rgba8[i + 3];
				out->rgba8[i + 3] = alpha;
			}
			jabo_intensity_alpha_decodes_ += changed;
		}
	}
	return true;
}

const ReplacementProvider::Entry *ReplacementProvider::find_any_entry(uint64_t checksum64, uint16_t formatsize, uint64_t selector_checksum64) const
{
	if (const auto *native = find_native_entry(checksum64, formatsize, selector_checksum64))
		return native;
	return find_compat_entry(checksum64, formatsize, selector_checksum64);
}

const ReplacementProvider::Entry *ReplacementProvider::find_indexed_entry(const ChecksumIndex &index,
                                                                          uint64_t checksum64,
                                                                          uint16_t formatsize,
                                                                          uint64_t selector_checksum64) const
{
	auto latest = index.latest.find(checksum64);
	if (latest == index.latest.end())
		return nullptr;

	auto find_matching = [&](uint16_t candidate_formatsize, uint64_t candidate_selector) -> const ReplacementProvider::Entry * {
		auto it = index.exact.find(ChecksumLookupKey{ checksum64, candidate_selector, candidate_formatsize });
		return it != index.exact.end() ? &entries_[it->second] : nullptr;
	};

	if (selector_checksum64 != 0)
	{
		if (const auto *entry = find_matching(formatsize, selector_checksum64))
			return entry;
		if (const auto *entry = find_matching(0, selector_checksum64))
			return entry;
	}

	if (const auto *entry = find_matching(formatsize, 0))
		return entry;
	if (const auto *entry = find_matching(0, 0))
		return entry;

	if (selector_checksum64 == 0 && formatsize == 0)
		return &entries_[latest->second];

	return nullptr;
}

const ReplacementProvider::Entry *ReplacementProvider::find_native_entry(uint64_t checksum64, uint16_t formatsize, uint64_t selector_checksum64) const
{
	return find_indexed_entry(native_checksum_index_, checksum64, formatsize, selector_checksum64);
}

const ReplacementProvider::Entry *ReplacementProvider::find_compat_entry(uint64_t checksum64, uint16_t formatsize, uint64_t selector_checksum64,
                                                                        bool *live_palette_fallback) const
{
	if (live_palette_fallback)
		*live_palette_fallback = false;
	if (const auto *entry = find_indexed_entry(compat_checksum_index_, checksum64, formatsize, selector_checksum64))
		return entry;
	// Rice _ci.bmp names without PALCRC intentionally use the draw's live palette.
	// Keep the existing exact-checksum policy for pre-coloured assets.
	if ((formatsize == 2 || formatsize == 258) && (checksum64 >> 32) != 0)
	{
		const auto *entry = find_indexed_entry(compat_checksum_index_, uint32_t(checksum64), formatsize, selector_checksum64);
		if (entry && entry->texture_format == GL_COLOR_INDEX)
		{
			if (live_palette_fallback)
				*live_palette_fallback = true;
			return entry;
		}
	}
	return nullptr;
}

const ReplacementProvider::Entry *ReplacementProvider::find_sampled_entry(uint32_t sampled_fmt,
                                                                          uint32_t sampled_siz,
                                                                          uint32_t sampled_tex_offset,
                                                                          uint32_t sampled_stride,
                                                                          uint32_t sampled_width,
                                                                          uint32_t sampled_height,
                                                                          uint32_t sampled_low32,
                                                                          uint32_t palette_crc,
                                                                          uint16_t formatsize,
                                                                          uint64_t selector_checksum64) const
{
	auto find_matching = [&](uint16_t candidate_formatsize, uint64_t candidate_selector) -> const Entry * {
		auto key = make_sampled_lookup_key(
			sampled_fmt,
			sampled_siz,
			sampled_tex_offset,
			sampled_stride,
			sampled_width,
			sampled_height,
			sampled_low32,
			palette_crc,
			candidate_formatsize,
			candidate_selector);
		auto it = sampled_index_.find(key);
		if (it == sampled_index_.end())
			return nullptr;
		return &entries_[it->second];
	};

	if (selector_checksum64 != 0)
	{
		if (const Entry *entry = find_matching(formatsize, selector_checksum64))
			return entry;
		if (const Entry *entry = find_matching(0, selector_checksum64))
			return entry;
	}

	if (const Entry *entry = find_matching(formatsize, 0))
		return entry;
	if (const Entry *entry = find_matching(0, 0))
		return entry;

	return nullptr;
}

const ReplacementProvider::Entry *ReplacementProvider::find_unique_sampled_family_entry(uint32_t sampled_fmt,
                                                                                        uint32_t sampled_siz,
                                                                                        uint32_t sampled_tex_offset,
                                                                                        uint32_t sampled_stride,
                                                                                        uint32_t sampled_width,
                                                                                        uint32_t sampled_height,
                                                                                        uint32_t sampled_low32,
                                                                                        uint32_t palette_crc,
                                                                                        uint16_t formatsize,
                                                                                        uint64_t *resolved_selector_checksum64) const
{
	return find_singleton_sampled_family_entry(
		sampled_fmt,
		sampled_siz,
		sampled_tex_offset,
		sampled_stride,
		sampled_width,
		sampled_height,
		sampled_low32,
		palette_crc,
		formatsize,
		false,
		resolved_selector_checksum64,
		nullptr);
}

const ReplacementProvider::Entry *ReplacementProvider::find_singleton_sampled_family_entry(uint32_t sampled_fmt,
                                                                                            uint32_t sampled_siz,
                                                                                            uint32_t sampled_tex_offset,
                                                                                            uint32_t sampled_stride,
                                                                                            uint32_t sampled_width,
                                                                                            uint32_t sampled_height,
                                                                                            uint32_t sampled_low32,
                                                                                            uint32_t palette_crc,
                                                                                            uint16_t formatsize,
                                                                                            bool allow_ordered_surface_selectors,
                                                                                            uint64_t *resolved_selector_checksum64,
                                                                                            bool *resolved_ordered_surface_singleton) const
{
	auto find_family = [&](uint16_t candidate_formatsize) -> const SampledFamilySelectors * {
		auto key = make_sampled_family_lookup_key(
			sampled_fmt,
			sampled_siz,
			sampled_tex_offset,
			sampled_stride,
			sampled_width,
			sampled_height,
			sampled_low32,
			palette_crc,
			candidate_formatsize);
		auto it = sampled_family_index_.find(key);
		if (it == sampled_family_index_.end())
			return nullptr;
		return &it->second;
	};

	const SampledFamilySelectors *exact_family = find_family(formatsize);
	const SampledFamilySelectors *generic_family = find_family(0);
	if (!exact_family && !generic_family)
		return nullptr;

	const SampledFamilySelectors &active_family = exact_family ? *exact_family : *generic_family;
	if (active_family.mixed)
		return nullptr;

	const uint64_t selected_selector_checksum64 = active_family.selector_checksum64;
	const bool ordered_surface_singleton =
		selected_selector_checksum64 != 0 && is_ordered_surface_selector(selected_selector_checksum64);
	if (ordered_surface_singleton && !allow_ordered_surface_selectors)
		return nullptr;

	const Entry *entry = find_sampled_entry(
		sampled_fmt,
		sampled_siz,
		sampled_tex_offset,
		sampled_stride,
		sampled_width,
		sampled_height,
		sampled_low32,
		palette_crc,
		formatsize,
		selected_selector_checksum64);
	if (!entry)
		return nullptr;

	if (resolved_selector_checksum64)
		*resolved_selector_checksum64 = selected_selector_checksum64;
	if (resolved_ordered_surface_singleton)
		*resolved_ordered_surface_singleton = ordered_surface_singleton;
	return entry;
}

ReplacementPalette ReplacementPalette::from_tmem(const uint8_t *tmem, size_t size, bool ci4, unsigned bank, bool ia16)
{
	ReplacementPalette palette;
	const unsigned first = ci4 ? (bank & 15u) * 16u : 0u;
	const unsigned count = ci4 ? 16u : 256u;
	if (!tmem || size < (first + count) * 8u)
		return palette;
	palette.count = count;
	palette.ia16 = ia16;
	for (unsigned i = 0; i < count; i++)
	{
		const auto *entry = tmem + (first + i) * 8u;
		// The identity mirror stores emulate_load_tlut_entry_word() byte pairs.
		// Native vram16 reads the RDRAM halfword little-endian before TMEM upload.
		palette.words[i] = uint16_t(entry[1]) | (uint16_t(entry[0]) << 8);
	}
	return palette;
}

uint64_t ReplacementPalette::hash() const
{
	if (count != 16 && count != 256)
		return 0;
	uint64_t hash = 0xcbf29ce484222325ull;
	auto add = [&](uint8_t byte) { hash = (hash ^ byte) * 0x100000001b3ull; };
	add(ia16 ? 1 : 0);
	add(count == 16 ? 4 : 8);
	for (unsigned i = 0; i < count; i++)
	{
		add(uint8_t(words[i]));
		add(uint8_t(words[i] >> 8));
	}
	return hash ? hash : 1;
}

void ReplacementProvider::populate_meta_from_entry(const Entry &entry, ReplacementMeta *out) const
{
	if (!out)
		return;

	out->repl_w = entry.width;
	out->repl_h = entry.height;
	out->orig_w = 0;
	out->orig_h = 0;
	out->vk_image_index = 0xffffffffu;
	out->has_mips = false;
	out->srgb = false;
	out->indexed = entry.texture_format == GL_COLOR_INDEX;
}

void ReplacementProvider::populate_identity_from_entry(const Entry &entry, NativeSampledIdentity *out) const
{
	if (!out)
		return;

	out->valid = entry.has_native_sampled_identity;
	out->sampled_fmt = entry.sampled_fmt;
	out->sampled_siz = entry.sampled_siz;
	out->sampled_tex_offset = entry.sampled_tex_offset;
	out->sampled_stride = entry.sampled_stride;
	out->sampled_width = entry.sampled_width;
	out->sampled_height = entry.sampled_height;
	out->sampled_low32 = entry.sampled_low32;
	out->sampled_palette_crc = entry.sampled_palette_crc;
	out->formatsize = entry.formatsize;
	out->selector_checksum64 = entry.selector_checksum64;
}

bool ReplacementProvider::populate_resolution_from_entry(const Entry *entry,
                                                         ReplacementResolutionKind kind,
                                                         bool ordered_surface_singleton,
                                                         ReplacementResolution *out) const
{
	if (!entry || !out)
		return false;

	out->available = true;
	out->kind = kind;
	populate_meta_from_entry(*entry, &out->meta);
	populate_identity_from_entry(*entry, &out->identity);
	out->source_class = entry->has_native_sampled_identity ? ResolvedEntrySourceClass::Native : ResolvedEntrySourceClass::Compat;
	out->resolved_checksum64 = entry->checksum64;
	out->resolved_selector_checksum64 = entry->selector_checksum64;
	out->ordered_surface_singleton = ordered_surface_singleton;
	return true;
}

bool ReplacementProvider::lookup(uint64_t checksum64, uint16_t formatsize, ReplacementMeta *out) const
{
	return lookup_with_selector(checksum64, formatsize, 0, out);
}

uint64_t ReplacementProvider::ordered_surface_slot_selector_checksum64(uint32_t slot_index)
{
	return ORDERED_SURFACE_SELECTOR_TAG | uint64_t(slot_index);
}

bool ReplacementProvider::lookup_with_selector(uint64_t checksum64, uint16_t formatsize, uint64_t selector_checksum64, ReplacementMeta *out) const
{
	if (!enabled_ || !out)
		return false;

	const Entry *entry = find_any_entry(checksum64, formatsize, selector_checksum64);
	if (!entry)
		return false;

	populate_meta_from_entry(*entry, out);
	return true;
}

bool ReplacementProvider::resolve_upload_candidate(uint16_t formatsize,
                                                   uint32_t sampled_fmt,
                                                   uint32_t sampled_siz,
                                                   uint32_t sampled_tex_offset,
                                                   uint32_t sampled_stride,
                                                   uint32_t sampled_width,
                                                   uint32_t sampled_height,
                                                   uint32_t sampled_low32,
                                                   uint32_t palette_crc,
                                                   uint64_t selector_checksum64,
                                                   ReplacementResolution *out) const
{
	if (!enabled_ || !out)
		return false;

	bool ordered_surface_singleton = false;
	const Entry *family_entry = find_singleton_sampled_family_entry(
		sampled_fmt,
		sampled_siz,
		sampled_tex_offset,
		sampled_stride,
		sampled_width,
		sampled_height,
		sampled_low32,
		palette_crc,
		formatsize,
		true,
		nullptr,
		&ordered_surface_singleton);
	if (family_entry)
		return populate_resolution_from_entry(
			family_entry,
			ReplacementResolutionKind::SampledFamilySingleton,
			ordered_surface_singleton,
			out);

	const Entry *sampled_entry = find_sampled_entry(
		sampled_fmt, sampled_siz, sampled_tex_offset, sampled_stride,
		sampled_width, sampled_height, sampled_low32, palette_crc,
		formatsize, selector_checksum64);
	if (sampled_entry)
		return populate_resolution_from_entry(
			sampled_entry,
			ReplacementResolutionKind::SampledExactSelector,
			false,
			out);

	// Steps 3-4 (native-checksum, compat) need checksum64 — derive from sampled fields.
	const uint64_t checksum64 = compose_hires_checksum64(sampled_low32, palette_crc);

	const Entry *native_entry = find_native_entry(checksum64, formatsize, selector_checksum64);
	if (native_entry)
		return populate_resolution_from_entry(
			native_entry,
			ReplacementResolutionKind::ExactNativeSampled,
			false,
			out);

	const Entry *compat_entry = find_compat_entry(checksum64, formatsize, selector_checksum64);
	if (!compat_entry)
		return false;
	return populate_resolution_from_entry(compat_entry, ReplacementResolutionKind::GenericCompat, false, out);
}

bool ReplacementProvider::resolve_wildcard_candidate(uint64_t checksum64, uint16_t formatsize, ReplacementResolution *out) const
{
	const uint32_t texture_crc = uint32_t(checksum64), palette_crc = uint32_t(checksum64 >> 32);
	const bool ci = formatsize == 2 || formatsize == 258;
	if (!enabled_ || !out || !ci || palette_crc == 0)
		return false;

	// GLideNHQ's order: the palette alone, then the texture alone.
	for (const uint32_t key : { palette_crc, texture_crc })
		if (const Entry *entry = key ? find_compat_entry(key, formatsize, 0) : nullptr)
			return populate_resolution_from_entry(entry, ReplacementResolutionKind::GenericCompat, false, out);
	return false;
}

bool ReplacementProvider::lookup_sampled_with_selector(uint32_t sampled_fmt,
                                                       uint32_t sampled_siz,
                                                       uint32_t sampled_tex_offset,
                                                       uint32_t sampled_stride,
                                                       uint32_t sampled_width,
                                                       uint32_t sampled_height,
                                                       uint32_t sampled_low32,
                                                       uint32_t palette_crc,
                                                       uint16_t formatsize,
                                                       uint64_t selector_checksum64,
                                                       ReplacementMeta *out,
                                                       uint64_t *resolved_checksum64) const
{
	if (!enabled_ || !out)
		return false;

	const Entry *entry = find_sampled_entry(
		sampled_fmt,
		sampled_siz,
		sampled_tex_offset,
		sampled_stride,
		sampled_width,
		sampled_height,
		sampled_low32,
		palette_crc,
		formatsize,
		selector_checksum64);
	if (!entry)
		return false;

	populate_meta_from_entry(*entry, out);
	if (resolved_checksum64)
		*resolved_checksum64 = entry->checksum64;
	return true;
}

bool ReplacementProvider::lookup_sampled_family_unique(uint32_t sampled_fmt,
                                                       uint32_t sampled_siz,
                                                       uint32_t sampled_tex_offset,
                                                       uint32_t sampled_stride,
                                                       uint32_t sampled_width,
                                                       uint32_t sampled_height,
                                                       uint32_t sampled_low32,
                                                       uint32_t palette_crc,
                                                       uint16_t formatsize,
                                                       ReplacementMeta *out,
                                                       uint64_t *resolved_checksum64,
                                                       uint64_t *resolved_selector_checksum64) const
{
	if (!enabled_ || !out)
		return false;

	const Entry *entry = find_unique_sampled_family_entry(
		sampled_fmt,
		sampled_siz,
		sampled_tex_offset,
		sampled_stride,
		sampled_width,
		sampled_height,
		sampled_low32,
		palette_crc,
		formatsize,
		resolved_selector_checksum64);
	if (!entry)
		return false;

	populate_meta_from_entry(*entry, out);
	if (resolved_checksum64)
		*resolved_checksum64 = entry->checksum64;
	return true;
}

bool ReplacementProvider::lookup_sampled_family_singleton(uint32_t sampled_fmt,
                                                          uint32_t sampled_siz,
                                                          uint32_t sampled_tex_offset,
                                                          uint32_t sampled_stride,
                                                          uint32_t sampled_width,
                                                          uint32_t sampled_height,
                                                          uint32_t sampled_low32,
                                                          uint32_t palette_crc,
                                                          uint16_t formatsize,
                                                          ReplacementMeta *out,
                                                          uint64_t *resolved_checksum64,
                                                          uint64_t *resolved_selector_checksum64,
                                                          bool *resolved_ordered_surface_singleton) const
{
	if (!enabled_ || !out)
		return false;

	const Entry *entry = find_singleton_sampled_family_entry(
		sampled_fmt,
		sampled_siz,
		sampled_tex_offset,
		sampled_stride,
		sampled_width,
		sampled_height,
		sampled_low32,
		palette_crc,
		formatsize,
		true,
		resolved_selector_checksum64,
		resolved_ordered_surface_singleton);
	if (!entry)
		return false;

	populate_meta_from_entry(*entry, out);
	if (resolved_checksum64)
		*resolved_checksum64 = entry->checksum64;
	return true;
}

bool ReplacementProvider::decode_sampled_rgba8_with_selector(uint32_t sampled_fmt,
                                                             uint32_t sampled_siz,
                                                             uint32_t sampled_tex_offset,
                                                             uint32_t sampled_stride,
                                                             uint32_t sampled_width,
                                                             uint32_t sampled_height,
                                                             uint32_t sampled_low32,
                                                             uint32_t palette_crc,
                                                             uint16_t formatsize,
                                                             uint64_t selector_checksum64,
                                                             ReplacementImage *out,
                                                             uint64_t *resolved_checksum64) const
{
	if (!enabled_ || !out)
		return false;

	const Entry *entry = find_sampled_entry(
		sampled_fmt,
		sampled_siz,
		sampled_tex_offset,
		sampled_stride,
		sampled_width,
		sampled_height,
		sampled_low32,
		palette_crc,
		formatsize,
		selector_checksum64);
	if (!entry)
		return false;

	if (!decode_entry_rgba8(*entry, out))
		return false;

	if (resolved_checksum64)
		*resolved_checksum64 = entry->checksum64;
	return true;
}

uint32_t ReplacementProvider::expected_decoded_size(const Entry &entry)
{
	const uint64_t bpp = encoded_bytes_per_pixel(entry.texture_format, entry.pixel_type);
	const uint64_t pixels = uint64_t(entry.width) * uint64_t(entry.height);
	if (bpp == 0 || pixels > PHRB_MAX_PIXELS)
		return 0;
	return static_cast<uint32_t>(pixels * bpp);
}

bool ReplacementProvider::decompress_if_needed(const Entry &entry, const std::vector<uint8_t> &blob, std::vector<uint8_t> &pixel_data)
{
	if ((entry.format & GL_TEXFMT_GZ) == 0)
	{
		pixel_data = blob;
		return true;
	}

	const uint32_t expected_size = expected_decoded_size(entry);
	if (expected_size == 0)
		return false;

	pixel_data.resize(expected_size);
	uLongf dst_len = expected_size;
	// A stream that would exceed expected_size fails with Z_BUF_ERROR.
	const int ret = uncompress(pixel_data.data(), &dst_len, blob.data(), static_cast<uLong>(blob.size()));
	return ret == Z_OK && dst_len == expected_size;
}

bool ReplacementProvider::decode_pixels_rgba8(const Entry &entry, const std::vector<uint8_t> &pixel_data, std::vector<uint8_t> &rgba8)
{
	// Check the payload covers the image before allocating the image.
	const uint64_t pixel_count = uint64_t(entry.width) * uint64_t(entry.height);
	const uint32_t bytes_per_pixel = encoded_bytes_per_pixel(entry.texture_format, entry.pixel_type);
	if (pixel_count == 0 || pixel_count > PHRB_MAX_PIXELS || bytes_per_pixel == 0 ||
	    pixel_data.size() < pixel_count * bytes_per_pixel)
		return false;

	rgba8.resize(static_cast<size_t>(pixel_count) * 4);

	if (entry.texture_format == GL_RGBA && entry.pixel_type == GL_UNSIGNED_BYTE)
	{
		std::copy(pixel_data.begin(), pixel_data.begin() + ptrdiff_t(rgba8.size()), rgba8.begin());
		return true;
	}

	if (entry.texture_format == GL_RGB && entry.pixel_type == GL_UNSIGNED_BYTE)
	{
		for (size_t i = 0; i < size_t(pixel_count); i++)
		{
			rgba8[4 * i + 0] = pixel_data[3 * i + 0];
			rgba8[4 * i + 1] = pixel_data[3 * i + 1];
			rgba8[4 * i + 2] = pixel_data[3 * i + 2];
			rgba8[4 * i + 3] = 255;
		}
		return true;
	}

	if (entry.texture_format == GL_RGB && entry.pixel_type == GL_UNSIGNED_SHORT_5_6_5)
	{
		for (size_t i = 0; i < size_t(pixel_count); i++)
		{
			const uint16_t v = uint16_t(pixel_data[2 * i + 0]) | (uint16_t(pixel_data[2 * i + 1]) << 8);
			rgba8[4 * i + 0] = expand_5_to_8((v >> 11) & 0x1f);
			rgba8[4 * i + 1] = expand_6_to_8((v >> 5) & 0x3f);
			rgba8[4 * i + 2] = expand_5_to_8(v & 0x1f);
			rgba8[4 * i + 3] = 255;
		}
		return true;
	}

	if (entry.texture_format == GL_RGBA && entry.pixel_type == GL_UNSIGNED_SHORT_5_5_5_1)
	{
		for (size_t i = 0; i < size_t(pixel_count); i++)
		{
			const uint16_t v = uint16_t(pixel_data[2 * i + 0]) | (uint16_t(pixel_data[2 * i + 1]) << 8);
			rgba8[4 * i + 0] = expand_5_to_8((v >> 11) & 0x1f);
			rgba8[4 * i + 1] = expand_5_to_8((v >> 6) & 0x1f);
			rgba8[4 * i + 2] = expand_5_to_8((v >> 1) & 0x1f);
			rgba8[4 * i + 3] = (v & 1) ? 255 : 0;
		}
		return true;
	}

	if (entry.texture_format == GL_RGBA && entry.pixel_type == GL_UNSIGNED_SHORT_4_4_4_4)
	{
		for (size_t i = 0; i < size_t(pixel_count); i++)
		{
			const uint16_t v = uint16_t(pixel_data[2 * i + 0]) | (uint16_t(pixel_data[2 * i + 1]) << 8);
			rgba8[4 * i + 0] = expand_4_to_8((v >> 12) & 0x0f);
			rgba8[4 * i + 1] = expand_4_to_8((v >> 8) & 0x0f);
			rgba8[4 * i + 2] = expand_4_to_8((v >> 4) & 0x0f);
			rgba8[4 * i + 3] = expand_4_to_8(v & 0x0f);
		}
		return true;
	}

	if (entry.texture_format == GL_LUMINANCE && entry.pixel_type == GL_UNSIGNED_BYTE)
	{
		for (size_t i = 0; i < size_t(pixel_count); i++)
		{
			const uint8_t l = pixel_data[i];
			rgba8[4 * i + 0] = l;
			rgba8[4 * i + 1] = l;
			rgba8[4 * i + 2] = l;
			rgba8[4 * i + 3] = 255;
		}
		return true;
	}

	return false;
}

bool ReplacementProvider::read_blob(const Entry &entry, std::vector<uint8_t> &blob)
{
	if (entry.file)
		return read_folder_texture(entry, blob);
	std::ifstream file = utf8::open_input(entry.source_path);
	if (!file.good())
		return false;

	file.seekg(static_cast<std::streamoff>(entry.data_offset), std::ifstream::beg);
	if (!file.good())
		return false;

	blob.resize(entry.data_size);
	return read_exact(file, blob);
}

bool ReplacementProvider::decode_rgba8(uint64_t checksum64, uint16_t formatsize, ReplacementImage *out) const
{
	return decode_rgba8_with_selector(checksum64, formatsize, 0, out);
}

bool ReplacementProvider::decode_rgba8_with_selector(uint64_t checksum64, uint16_t formatsize, uint64_t selector_checksum64, ReplacementImage *out) const
{
	if (!enabled_ || !out)
		return false;

	const Entry *entry = find_any_entry(checksum64, formatsize, selector_checksum64);
	if (!entry)
		return false;

	return decode_entry_rgba8(*entry, out);
}

bool ReplacementProvider::decode_rgba8_native_with_selector(uint64_t checksum64, uint16_t formatsize, uint64_t selector_checksum64, ReplacementImage *out) const
{
	if (!enabled_ || !out)
		return false;

	const Entry *entry = find_native_entry(checksum64, formatsize, selector_checksum64);
	if (!entry)
		return false;

	return decode_entry_rgba8(*entry, out);
}

bool ReplacementProvider::decode_rgba8_compat_with_selector(uint64_t checksum64, uint16_t formatsize, uint64_t selector_checksum64, ReplacementImage *out, const ReplacementPalette *palette) const
{
	if (!enabled_ || !out)
		return false;

	bool live_palette_fallback = false;
	const Entry *entry = find_compat_entry(checksum64, formatsize, selector_checksum64, &live_palette_fallback);
	if (!entry || !decode_entry_rgba8(*entry, out, palette))
		return false;
	compat_ci_live_palette_decodes_ += live_palette_fallback;
	return true;
}

bool ReplacementProvider::decode_entry_rgba8(const Entry &entry, ReplacementImage *out, const ReplacementPalette *palette) const
{
	if (!out)
		return false;

	std::vector<uint8_t> blob;
	if (!read_blob(entry, blob))
		return false;

	ReplacementImage image;
	image.meta.repl_w = entry.width;
	image.meta.repl_h = entry.height;
	image.meta.vk_image_index = 0xffffffffu;
	const uint64_t pixel_count = uint64_t(entry.width) * uint64_t(entry.height);
	// Only exact raw RGBA can reuse the blob without retaining an oversized allocation.
	if ((entry.format & GL_TEXFMT_GZ) == 0 &&
	    entry.texture_format == GL_RGBA && entry.pixel_type == GL_UNSIGNED_BYTE &&
	    pixel_count != 0 && pixel_count <= SIZE_MAX / 4 && blob.size() == size_t(pixel_count) * 4)
	{
		image.rgba8 = std::move(blob);
		*out = std::move(image);
		return true;
	}

	std::vector<uint8_t> pixels;
	if (!decompress_if_needed(entry, blob, pixels))
		return false;

	if (entry.texture_format == GL_COLOR_INDEX)
	{
		const bool ci4 = entry.formatsize == 2;
		const uint32_t count = ci4 ? 16u : 256u;
		const uint64_t pixel_count = uint64_t(entry.width) * entry.height;
		if (!palette || palette->count != count || entry.pixel_type != GL_UNSIGNED_BYTE ||
			(entry.formatsize != 2 && entry.formatsize != 258) ||
			pixels.size() != pixel_count || pixel_count > SIZE_MAX / 4)
			return false;
		image.meta.indexed = true;
		image.rgba8.resize(size_t(pixel_count) * 4);
		for (size_t i = 0; i < pixels.size(); i++)
		{
			if (pixels[i] >= count)
				return false;
			const uint16_t word = palette->words[pixels[i]];
			auto *rgba = image.rgba8.data() + i * 4;
			if (palette->ia16)
			{
				rgba[0] = rgba[1] = rgba[2] = uint8_t(word >> 8);
				rgba[3] = uint8_t(word);
			}
			else
			{
				rgba[0] = expand_5_to_8((word >> 11) & 31);
				rgba[1] = expand_5_to_8((word >> 6) & 31);
				rgba[2] = expand_5_to_8((word >> 1) & 31);
				rgba[3] = (word & 1) ? 255 : 0;
			}
		}
	}
	else if (!decode_pixels_rgba8(entry, pixels, image.rgba8))
		return false;

	*out = std::move(image);
	return true;
}

ReplacementProviderStats ReplacementProvider::get_stats() const
{
	ReplacementProviderStats stats = {};
	stats.entry_count = uint32_t(entries_.size());
	stats.sampled_index_count = uint32_t(sampled_index_.size());
	stats.sampled_duplicate_key_count = uint32_t(sampled_duplicate_index_.size());
	stats.sampled_family_count = uint32_t(sampled_family_index_.size());
	stats.sampled_duplicate_reordered_keys = uint32_t(sampled_duplicate_reordered_.size());
	stats.jabo_intensity_alpha_textures = jabo_intensity_alpha_decodes_;
	stats.compat_ci_live_palette_textures = compat_ci_live_palette_decodes_;
	for (const auto &it : sampled_duplicate_index_)
		stats.sampled_duplicate_entry_count += it.second;

	for (const auto &entry : entries_)
	{
		if (entry.is_jabo)
			stats.jabo_entry_count++;
		else if (entry.has_native_sampled_identity)
			stats.native_sampled_entry_count++;
		else
			stats.compat_entry_count++;

		if (entry.source_path.find(".phrb") != std::string::npos)
			stats.source_phrb_entry_count++;
	}

	return stats;
}

std::vector<SampledDuplicateDiagnostics> ReplacementProvider::get_sampled_duplicate_diagnostics(size_t limit) const
{
	std::vector<SampledDuplicateDiagnostics> diagnostics;
	diagnostics.reserve(sampled_duplicate_index_.size());
	for (const auto &it : sampled_duplicate_index_)
	{
		const auto active_it = sampled_index_.find(it.first);
		if (active_it == sampled_index_.end())
			continue;

		const Entry &active_entry = entries_[active_it->second];
		SampledDuplicateDiagnostics diag = {};
		diag.sampled_fmt = it.first.sampled_fmt;
		diag.sampled_siz = it.first.sampled_siz;
		diag.sampled_tex_offset = it.first.sampled_tex_offset;
		diag.sampled_stride = it.first.sampled_stride;
		diag.sampled_width = it.first.sampled_width;
		diag.sampled_height = it.first.sampled_height;
		diag.sampled_low32 = it.first.sampled_low32;
		diag.sampled_palette_crc = it.first.sampled_palette_crc;
		diag.formatsize = it.first.formatsize;
		diag.selector_checksum64 = it.first.selector_checksum64;
		diag.total_entry_count = 1u + it.second;
		diag.duplicate_entry_count = it.second;
		diag.active_checksum64 = active_entry.checksum64;
		diag.active_repl_w = active_entry.width;
		diag.active_repl_h = active_entry.height;
		diag.active_source_path = active_entry.source_path;
		diag.active_policy_key = active_entry.phrb_policy_key;
		diag.active_replacement_id = active_entry.phrb_replacement_id;
		diag.active_sampled_object_id = active_entry.phrb_sampled_object_id;
		diagnostics.push_back(std::move(diag));
	}

	std::sort(diagnostics.begin(), diagnostics.end(), [](const SampledDuplicateDiagnostics &a, const SampledDuplicateDiagnostics &b) {
		if (a.duplicate_entry_count != b.duplicate_entry_count)
			return a.duplicate_entry_count > b.duplicate_entry_count;
		if (a.sampled_low32 != b.sampled_low32)
			return a.sampled_low32 < b.sampled_low32;
		if (a.sampled_palette_crc != b.sampled_palette_crc)
			return a.sampled_palette_crc < b.sampled_palette_crc;
		if (a.formatsize != b.formatsize)
			return a.formatsize < b.formatsize;
		return a.selector_checksum64 < b.selector_checksum64;
	});

	if (limit != 0 && diagnostics.size() > limit)
		diagnostics.resize(limit);

	return diagnostics;
}

// A .htc is the same records in one gzip stream, so nothing in it can be read
// without everything before it. GLideN64 unpacks it into memory at every start;
// here it is unpacked once, into a file beside it that has the .hts form. The
// end of that file says which state of which pack it was made from. It is
// written under another name and renamed, and can be deleted at any time.
namespace
{
#pragma pack(push, 1)
struct HtcUnpackedMark
{
	char magic[4];
	uint32_t version;
	uint64_t pack_size;
	int64_t pack_time;
};
#pragma pack(pop)
static_assert(sizeof(HtcUnpackedMark) == 24, "The unpacked file's mark is fixed.");
constexpr uint32_t HTC_UNPACKED_VERSION = 1;
// What must stay free on the disk while a pack is unpacked.
constexpr uint64_t HTC_KEEP_FREE_BYTES = 1ull << 30;

std::string htc_unpacked_path(const std::string &pack)
{
	return pack + HTC_UNPACKED_SUFFIX;
}

// A game closed by force while its pack was unpacked leaves gigabytes under a
// temporary name. One written to in the last hour may belong to another game
// that is running now.
void remove_abandoned_copies(const std::string &unpacked)
{
	const size_t slash = unpacked.find_last_of("/\\");
	const std::string folder = slash == std::string::npos ? "." : unpacked.substr(0, slash);
	const std::string prefix = unpacked.substr(slash == std::string::npos ? 0 : slash + 1) + ".";
	std::vector<std::string> names;
	utf8::list_directory(folder, names);
	for (const auto &name : names)
	{
		utf8::FileInfo info;
		if (name.compare(0, prefix.size(), prefix) == 0 && has_suffix(name, ".tmp") &&
		    utf8::file_info(folder + "/" + name, info) && info.kind == utf8::FileInfo::Kind::File &&
		    info.modified < int64_t(time(nullptr)) - 3600)
			utf8::remove_file(folder + "/" + name);
	}
}

// Removes the file however the unpacking ends; once renamed there is none.
struct TemporaryFile
{
	const std::string path;

	~TemporaryFile()
	{
		utf8::remove_file(path);
	}
};

class GzipReader
{
public:
	explicit GzipReader(const std::string &path)
		: file(utf8::open_input(path)), in(1u << 18)
	{
		open = file.good() && inflateInit2(&stream, 15 + 16) == Z_OK;
	}

	~GzipReader()
	{
		if (open)
			inflateEnd(&stream);
	}

	GzipReader(const GzipReader &) = delete;
	void operator=(const GzipReader &) = delete;

	// How much there was; less than `size` only at the end of the stream or
	// at damage, which `ended_well` tells apart.
	size_t read(uint8_t *out, size_t size)
	{
		if (!open || done)
			return 0;
		stream.next_out = out;
		stream.avail_out = uInt(size);
		while (stream.avail_out != 0)
		{
			if (stream.avail_in == 0)
			{
				file.read(reinterpret_cast<char *>(in.data()), std::streamsize(in.size()));
				stream.next_in = in.data();
				stream.avail_in = uInt(file.gcount());
				if (stream.avail_in == 0)
				{
					done = true;
					break;
				}
			}
			const int result = inflate(&stream, Z_NO_FLUSH);
			if (result == Z_STREAM_END)
				ended_well = true;
			if (result != Z_OK)
			{
				done = true;
				break;
			}
		}
		return size - stream.avail_out;
	}

	bool ended_well = false;

private:
	std::ifstream file;
	std::vector<uint8_t> in;
	z_stream stream = {};
	bool open = false, done = false;
};
}

ReplacementLoadStatus ReplacementProvider::unpack_htc(const std::string &path, const std::atomic<bool> *cancel,
                                                      std::string &reason)
{
	utf8::FileInfo pack;
	if (!utf8::file_info(path, pack))
		return ReplacementLoadStatus::NotFound;
	if (pack.size == 0)
	{
		reason = EMPTY_PACK_FILE;
		return ReplacementLoadStatus::Invalid;
	}
	const std::string unpacked = htc_unpacked_path(path);
	{
		std::ifstream file = utf8::open_input(unpacked);
		HtcUnpackedMark mark = {};
		if (file && file.seekg(-std::streamoff(sizeof(mark)), std::ios::end) && read_exact(file, mark) &&
		    memcmp(mark.magic, "HTCX", 4) == 0 && mark.version == HTC_UNPACKED_VERSION &&
		    mark.pack_size == pack.size && mark.pack_time == pack.modified)
			return ReplacementLoadStatus::Loaded;
	}

	remove_abandoned_copies(unpacked);
	// Declared before the stream, so that the stream is closed when the file is removed.
	const TemporaryFile temporary = {
		unpacked + "." + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".tmp"
	};
	std::ofstream file = utf8::open_output(temporary.path);
	const auto give_up = [&](const char *why) {
		reason = why;
		return ReplacementLoadStatus::Invalid;
	};
	if (!file)
		return give_up("its folder cannot be written, which a .htc pack needs once to be unpacked; "
		               "use the pack's .hts file");
	const char *const no_space = "there is not enough free disk space to unpack it; use the pack's .hts file";
	const char *const incomplete = "the file is incomplete or damaged";

	GzipReader reader(path);
	std::vector<uint8_t> chunk(1u << 20);
	uint32_t version = 0;
	if (reader.read(chunk.data(), 4) != 4)
		return give_up("it is not a texture pack");
	memcpy(&version, chunk.data(), 4);
	const bool has_formatsize = version == 0x08000000u;
	if (has_formatsize && reader.read(chunk.data(), 4) != 4)
		return give_up(incomplete);

	const auto write = [&file](const void *data, size_t size) {
		file.write(static_cast<const char *>(data), std::streamsize(size));
	};
	const uint32_t header[4] = { 0x08000000u, 0, 0, 0 };
	write(header, sizeof(header));
	uint64_t offset = sizeof(header), checked_space = 0;
	std::vector<uint8_t> index;
	uint32_t count = 0;
	for (;;)
	{
		if (cancel && *cancel)
		{
			give_up("");
			return ReplacementLoadStatus::NotFound;
		}
		uint8_t key[8], record[23] = {};
		const size_t got = reader.read(key, sizeof(key));
		if (got == 0 && reader.ended_well)
			break;
		const size_t fixed = has_formatsize ? 19 : 17;
		if (got != sizeof(key) || reader.read(record, fixed) != fixed || reader.read(record + 19, 4) != 4)
			return give_up(incomplete);
		if (++count > PHRB_MAX_ASSETS)
			return give_up("it has more textures than a pack can have");
		uint16_t formatsize = 0;
		uint32_t left = 0;
		memcpy(&formatsize, record + 17, 2);
		memcpy(&left, record + 19, 4);
		if (left > PHRB_MAX_PIXELS * 4)
			return give_up(incomplete);
		write(record, sizeof(record));
		const uint64_t packed = offset | uint64_t(formatsize) << 48;
		index.insert(index.end(), key, key + sizeof(key));
		index.insert(index.end(), reinterpret_cast<const uint8_t *>(&packed), reinterpret_cast<const uint8_t *>(&packed + 1));
		offset += sizeof(record) + left;
		while (left)
		{
			const uint32_t part = std::min<uint32_t>(left, uint32_t(chunk.size()));
			if (reader.read(chunk.data(), part) != part)
				return give_up(incomplete);
			write(chunk.data(), part);
			left -= part;
		}
		if (!file)
			return give_up(no_space);
		if (offset >= checked_space)
		{
			uint64_t free = 0;
			if (utf8::free_space(temporary.path, free) && free < HTC_KEEP_FREE_BYTES)
				return give_up(no_space);
			checked_space = offset + HTC_KEEP_FREE_BYTES / 4;
		}
	}
	if (!count)
		return give_up("it has no textures");

	write(&count, sizeof(count));
	write(index.data(), index.size());
	HtcUnpackedMark mark = { { 'H', 'T', 'C', 'X' }, HTC_UNPACKED_VERSION, pack.size, pack.modified };
	write(&mark, sizeof(mark));
	file.seekp(8);
	write(&offset, sizeof(offset));
	file.close();
	if (!file)
		return give_up(no_space);
	if (!utf8::rename_file(temporary.path, unpacked))
		return give_up("its old unpacked copy cannot be replaced; close other games that use the pack");
	return ReplacementLoadStatus::Loaded;
}

// Publishes a package only after its parser accepted all of it, so a rejected
// package leaves the provider exactly as it was.
ReplacementLoadStatus ReplacementProvider::load_package(const std::string &path, const std::atomic<bool> *cancel,
                                                        std::string &reason)
{
	ParsedPackage package;
	ReplacementLoadStatus status = ReplacementLoadStatus::Invalid;
	try
	{
		if (is_htc_cache_path(path))
		{
			status = unpack_htc(path, cancel, package.reason);
			if (status == ReplacementLoadStatus::Loaded)
				status = parse_hts(htc_unpacked_path(path), cancel, package);
		}
		else if (is_hts_cache_path(path))
			status = parse_hts(path, cancel, package);
		else if (is_phrb_cache_path(path) || !utf8::is_directory(path))
			status = parse_phrb(path, package);
		else
			status = parse_folder(path, game_name_, cancel, package);
	}
	catch (const std::bad_alloc &)
	{
		package.reason = "there is not enough memory to read its tables";
	}
	// A key of one kind must never be looked up among keys of the other, where it could match by accident.
	if (status == ReplacementLoadStatus::Loaded && !entries_.empty() && package.ci4_palette_keys != ci4_palette_keys_)
	{
		package.reason = "its CI4 palette keys are not of the kind that the packages loaded before it use";
		status = ReplacementLoadStatus::Invalid;
	}
	reason = std::move(package.reason);
	if (status != ReplacementLoadStatus::Loaded)
	{
		if (status == ReplacementLoadStatus::Invalid)
			LOGW("Hi-res pack %s rejected: %s.\n", path.c_str(), reason.c_str());
		return status;
	}

	try
	{
		entries_.reserve(entries_.size() + package.entries.size());
		string_tables_.push_back(std::move(package.strings));
		ci4_palette_keys_ = package.ci4_palette_keys;
		for (auto &entry : package.entries)
			add_entry(std::move(entry));
	}
	catch (const std::bad_alloc &)
	{
		// Indices may be half-updated; drop every package rather than keep a partial one.
		clear();
		reason = "there is not enough memory to index its entries, so all packages were unloaded";
		LOGW("Hi-res pack %s rejected: %s.\n", path.c_str(), reason.c_str());
		return ReplacementLoadStatus::Invalid;
	}
	return ReplacementLoadStatus::Loaded;
}

// Reads the header and tables in one pass and checks every count, offset and
// size against the file and the PHRB_MAX_* limits before using it. Payloads stay
// on disk. Layout and rules are documented in tools/PHRB_FORMAT.md.
ReplacementLoadStatus ReplacementProvider::parse_phrb(const std::string &path, ParsedPackage &out)
{
	auto reject = [&](std::string reason) -> ReplacementLoadStatus {
		out.reason = std::move(reason);
		return ReplacementLoadStatus::Invalid;
	};

	std::ifstream file = utf8::open_input(path);
	if (!file)
		return errno == ENOENT ? ReplacementLoadStatus::NotFound : reject("the file cannot be opened");

	file.seekg(0, std::ios::end);
	const std::streamoff end = file.tellg();
	if (end < std::streamoff(sizeof(PHRBHeader)))
		return reject("it is shorter than the 32-byte header");
	const uint64_t file_size = uint64_t(end);

	PHRBHeader header = {};
	file.seekg(0, std::ios::beg);
	if (!read_exact(file, header))
		return reject("its header cannot be read");
	if (!phrb_magic_ok(header.magic))
		return reject("it does not start with the PHRB magic");
	// hts2phrb writes version 7, or 8 when a record carries a Jabo MD5.
	if (header.version < 7 || header.version > 8)
	{
		LOGW("Hi-res PHRB %s is version %u; this core reads versions 7 and 8.%s\n", path.c_str(), header.version,
		     header.version < 7 ? " Reconvert the source pack with tools/hts2phrb.py." : "");
		out.reason = format_reason("version %u is not supported", header.version);
		return ReplacementLoadStatus::UnsupportedVersion;
	}

	const bool version8 = header.version == 8;
	const uint64_t record_size = version8 ? sizeof(PHRBRecordV8) : sizeof(PHRBRecordV4);
	if (header.record_count > PHRB_MAX_RECORDS)
		return reject(format_reason("its record count %u exceeds the limit of %u", header.record_count, PHRB_MAX_RECORDS));
	if (header.asset_count > PHRB_MAX_ASSETS)
		return reject(format_reason("its asset count %u exceeds the limit of %u", header.asset_count, PHRB_MAX_ASSETS));

	// The tables follow the header back to back, so no section can overlap another.
	const uint64_t asset_table_offset = sizeof(PHRBHeader) + uint64_t(header.record_count) * record_size;
	const uint64_t string_table_offset = asset_table_offset + uint64_t(header.asset_count) * sizeof(PHRBAssetV7);
	if (header.record_table_offset != sizeof(PHRBHeader))
		return reject(format_reason("its record table offset %u is not 32, the end of the header",
		                            header.record_table_offset));
	if (header.asset_table_offset != asset_table_offset)
		return reject(format_reason("its asset table offset %u is not %llu, the end of the record table",
		                            header.asset_table_offset, (unsigned long long)asset_table_offset));
	if (header.string_table_offset != string_table_offset)
		return reject(format_reason("its string table offset %u is not %llu, the end of the asset table",
		                            header.string_table_offset, (unsigned long long)string_table_offset));
	if (header.blob_offset < header.string_table_offset)
		return reject(format_reason("its payload offset %u precedes the string table at %u",
		                            header.blob_offset, header.string_table_offset));
	if (header.blob_offset > PHRB_MAX_TABLE_BYTES)
		return reject(format_reason("its tables span %u bytes, over the limit of %llu",
		                            header.blob_offset, (unsigned long long)PHRB_MAX_TABLE_BYTES));
	if (header.blob_offset > file_size)
		return reject(format_reason("its tables end at byte %u, past the end of the %llu-byte file",
		                            header.blob_offset, (unsigned long long)file_size));

	std::vector<uint8_t> tables(header.blob_offset);
	file.seekg(0, std::ios::beg);
	if (!read_exact(file, tables))
		return reject("its tables cannot be read");

	out.strings.reset(new std::string(tables.begin() + header.string_table_offset, tables.end()));
	const std::string &strings = *out.strings;
	if (!strings.empty() && strings.back() != '\0')
		return reject("its string table does not end with a NUL byte");
	// The final NUL terminates every string that starts inside the table.
	auto string_at = [&](uint32_t offset, const char *&value) -> bool {
		if (offset >= strings.size())
			return false;
		value = strings.data() + offset;
		return true;
	};

	const uint64_t payload_bytes = file_size - header.blob_offset;
	out.entries.reserve(header.asset_count);
	uint64_t asset_index = 0;
	for (uint32_t record_index = 0; record_index < header.record_count; record_index++)
	{
		const size_t record_offset = size_t(sizeof(PHRBHeader) + record_index * record_size);
		PHRBRecordV4 record = {};
		uint32_t key_kind = PHRB_KEY_KIND_RICE;
		uint8_t record_key[16] = {};
		if (version8)
		{
			PHRBRecordV8 record_v8 = {};
			if (!read_pod_from_blob(tables, record_offset, record_v8))
				return reject(format_reason("record %u lies outside its table", record_index));
			record = record_v8.v4;
			key_kind = record_v8.key_kind;
			memcpy(record_key, record_v8.key, sizeof(record_key));
		}
		else if (!read_pod_from_blob(tables, record_offset, record))
			return reject(format_reason("record %u lies outside its table", record_index));

		const char *policy_key = nullptr;
		const char *sampled_object_id = nullptr;
		if (!string_at(record.policy_key_offset, policy_key) ||
		    !string_at(record.sampled_object_id_offset, sampled_object_id))
			return reject(format_reason("record %u has a string offset outside the %llu-byte string table",
			                            record_index, (unsigned long long)strings.size()));
		if (record.formatsize > UINT16_MAX)
			return reject(format_reason("record %u formatsize %u does not fit 16 bits", record_index, record.formatsize));
		if (record.asset_candidate_count > header.asset_count - asset_index)
			return reject(format_reason("record %u claims %u assets, but only %llu of the header's %u remain",
			                            record_index, record.asset_candidate_count,
			                            (unsigned long long)(header.asset_count - asset_index), header.asset_count));

		const auto ci4_keys = (record.record_flags & PHRB_RECORD_FLAG_ALTERNATIVE_CI4_KEYS) != 0 ?
			detail::HiresCI4PaletteKeys::Alternative : detail::HiresCI4PaletteKeys::Normal;
		if (record_index == 0)
			out.ci4_palette_keys = ci4_keys;
		else if (ci4_keys != out.ci4_palette_keys)
			return reject(format_reason("record %u has CI4 palette keys of another kind than record 0", record_index));

		// Unknown key kinds come from a newer converter; their keys cannot match.
		const bool loadable = (record.record_flags & PHRB_RECORD_FLAG_RUNTIME_READY) != 0 &&
		                      (key_kind == PHRB_KEY_KIND_RICE || key_kind == PHRB_KEY_KIND_JABO_MD5);
		const bool family_runtime_record =
			record.fmt == 0 &&
			record.siz == 0 &&
			record.tex_offset == 0 &&
			record.stride == 0 &&
			record.width == 0 &&
			record.height == 0;

		for (uint32_t ai = 0; ai < record.asset_candidate_count; ai++, asset_index++)
		{
			PHRBAssetV7 asset = {};
			if (!read_pod_from_blob(tables, size_t(header.asset_table_offset + asset_index * sizeof(PHRBAssetV7)), asset))
				return reject(format_reason("asset %llu lies outside its table", (unsigned long long)asset_index));
			if (asset.record_index != record_index)
				return reject(format_reason("asset %llu names record %u but belongs to record %u",
				                            (unsigned long long)asset_index, asset.record_index, record_index));
			const char *replacement_id = nullptr;
			const char *unused = nullptr;
			if (!string_at(asset.replacement_id_offset, replacement_id) ||
			    !string_at(asset.legacy_source_path_offset, unused) ||
			    !string_at(asset.rgba_rel_path_offset, unused) ||
			    !string_at(asset.variant_group_id_offset, unused))
				return reject(format_reason("asset %llu has a string offset outside the %llu-byte string table",
				                            (unsigned long long)asset_index, (unsigned long long)strings.size()));
			if (asset.rgba_blob_offset > payload_bytes || asset.rgba_blob_size > payload_bytes - asset.rgba_blob_offset)
				return reject(format_reason("asset %llu payload of %llu bytes at %llu lies outside the %llu-byte payload section",
				                            (unsigned long long)asset_index, (unsigned long long)asset.rgba_blob_size,
				                            (unsigned long long)asset.rgba_blob_offset, (unsigned long long)payload_bytes));
			if (!loadable)
				continue;

			if (asset.legacy_formatsize > UINT16_MAX)
				return reject(format_reason("asset %llu formatsize %u does not fit 16 bits",
				                            (unsigned long long)asset_index, asset.legacy_formatsize));
			if (asset.width == 0 || asset.height == 0 || asset.width > PHRB_MAX_DIMENSION || asset.height > PHRB_MAX_DIMENSION)
				return reject(format_reason("asset %llu is %ux%u; each side must be 1 to %u",
				                            (unsigned long long)asset_index, asset.width, asset.height, PHRB_MAX_DIMENSION));
			const uint64_t pixels = uint64_t(asset.width) * asset.height;
			if (pixels > PHRB_MAX_PIXELS)
				return reject(format_reason("asset %llu has %llu pixels, over the limit of %llu",
				                            (unsigned long long)asset_index, (unsigned long long)pixels,
				                            (unsigned long long)PHRB_MAX_PIXELS));
			const uint32_t bytes_per_pixel = encoded_bytes_per_pixel(asset.texture_format, asset.pixel_type);
			if (bytes_per_pixel == 0)
				return reject(format_reason("asset %llu uses unsupported pixel encoding 0x%x/0x%x",
				                            (unsigned long long)asset_index, asset.texture_format, asset.pixel_type));
			const uint64_t decoded_bytes = pixels * bytes_per_pixel;
			if (asset.format & GL_TEXFMT_GZ)
			{
				if (asset.rgba_blob_size == 0 || asset.rgba_blob_size > compressBound(uLong(decoded_bytes)))
					return reject(format_reason("asset %llu stores %llu compressed bytes for %llu decoded bytes",
					                            (unsigned long long)asset_index, (unsigned long long)asset.rgba_blob_size,
					                            (unsigned long long)decoded_bytes));
			}
			else if (asset.rgba_blob_size != decoded_bytes)
				return reject(format_reason("asset %llu stores %llu bytes, but %ux%u at %u bytes per pixel is %llu",
				                            (unsigned long long)asset_index, (unsigned long long)asset.rgba_blob_size,
				                            asset.width, asset.height, bytes_per_pixel, (unsigned long long)decoded_bytes));

			auto make_entry = [&]() -> Entry {
				Entry entry = {};
				entry.source_path = path;
				entry.phrb_policy_key = policy_key;
				entry.phrb_replacement_id = replacement_id;
				entry.phrb_sampled_object_id = sampled_object_id;
				entry.data_offset = uint64_t(header.blob_offset) + asset.rgba_blob_offset;
				entry.data_size = uint32_t(asset.rgba_blob_size);
				entry.width = asset.width;
				entry.height = asset.height;
				entry.format = asset.format;
				entry.texture_format = uint16_t(asset.texture_format);
				entry.pixel_type = uint16_t(asset.pixel_type);
				return entry;
			};

			if (key_kind == PHRB_KEY_KIND_JABO_MD5)
			{
				Entry entry = make_entry();
				for (unsigned i = 0; i < 16; i++)
					(i < 8 ? entry.checksum64 : entry.selector_checksum64) |= uint64_t(record_key[i]) << (8 * (i & 7));
				entry.is_jabo = true;
				out.entries.push_back(std::move(entry));
				continue;
			}

			if (family_runtime_record)
			{
				if (asset.legacy_checksum64 == 0)
					continue;
				Entry entry = make_entry();
				const uint16_t legacy_formatsize = uint16_t(asset.legacy_formatsize);
				entry.checksum64 = asset.legacy_checksum64;
				entry.formatsize = legacy_formatsize != 0 ? legacy_formatsize : uint16_t(record.formatsize);
				entry.selector_checksum64 = asset.selector_checksum64;
				entry.sampled_low32 = record.sampled_low32;
				entry.sampled_palette_crc = uint32_t(asset.legacy_checksum64 >> 32u);
				entry.sampled_entry_pcrc = record.sampled_entry_pcrc;
				entry.sampled_sparse_pcrc = record.sampled_sparse_pcrc;
				entry.is_runtime_family_compat = true;
				out.entries.push_back(std::move(entry));
				continue;
			}

			// One entry per distinct nonzero palette CRC, or one with palette 0.
			auto add_sampled_entry = [&](uint32_t palette_crc) {
				Entry entry = make_entry();
				entry.checksum64 = compose_hires_checksum64(record.sampled_low32, palette_crc);
				entry.formatsize = uint16_t(record.formatsize);
				entry.selector_checksum64 = asset.selector_checksum64;
				entry.sampled_fmt = record.fmt;
				entry.sampled_siz = record.siz;
				entry.sampled_tex_offset = record.tex_offset;
				entry.sampled_stride = record.stride;
				entry.sampled_width = record.width;
				entry.sampled_height = record.height;
				entry.sampled_low32 = record.sampled_low32;
				entry.sampled_palette_crc = palette_crc;
				entry.sampled_entry_pcrc = record.sampled_entry_pcrc;
				entry.sampled_sparse_pcrc = record.sampled_sparse_pcrc;
				entry.has_native_sampled_identity = true;
				out.entries.push_back(std::move(entry));
			};
			if (record.sampled_sparse_pcrc != 0)
				add_sampled_entry(record.sampled_sparse_pcrc);
			if (record.sampled_entry_pcrc != 0 && record.sampled_entry_pcrc != record.sampled_sparse_pcrc)
				add_sampled_entry(record.sampled_entry_pcrc);
			if (record.sampled_sparse_pcrc == 0 && record.sampled_entry_pcrc == 0)
				add_sampled_entry(0);
		}
	}

	if (asset_index != header.asset_count)
		return reject(format_reason("its records claim %llu assets, but the header declares %u",
		                            (unsigned long long)asset_index, header.asset_count));
	if (out.entries.empty())
		return reject("it holds no runtime-ready assets");
	return ReplacementLoadStatus::Loaded;
}

bool ReplacementProvider::is_known_bad_image(const Entry &entry)
{
	for (const auto &bad : KNOWN_BAD_IMAGES)
	{
		if (entry.checksum64 != bad.checksum64 || entry.width != bad.width || entry.height != bad.height)
			continue;
		std::vector<uint8_t> blob, pixels, rgba8;
		return read_blob(entry, blob) && decompress_if_needed(entry, blob, pixels) &&
		       decode_pixels_rgba8(entry, pixels, rgba8) &&
		       crc32(0, rgba8.data(), uInt(rgba8.size())) == bad.rgba8_crc32;
	}
	return false;
}

// The checks a texture's description must pass before anything uses it. All
// fields come from a file, so sizes are bounded before they are multiplied.
bool ReplacementProvider::is_usable_hts_entry(const Entry &entry, uint64_t file_size)
{
	if (entry.checksum64 == 0 || entry.width == 0 || entry.height == 0 ||
	    entry.width > PHRB_MAX_DIMENSION || entry.height > PHRB_MAX_DIMENSION)
		return false;
	const uint64_t pixels = uint64_t(entry.width) * entry.height;
	const uint32_t bytes_per_pixel = encoded_bytes_per_pixel(entry.texture_format, entry.pixel_type);
	if (pixels > PHRB_MAX_PIXELS || bytes_per_pixel == 0)
		return false;
	const uint64_t decoded_bytes = pixels * bytes_per_pixel;
	if (entry.data_offset > file_size || entry.data_size > file_size - entry.data_offset)
		return false;
	return (entry.format & GL_TEXFMT_GZ) ?
	       entry.data_size != 0 && entry.data_size <= compressBound(uLong(decoded_bytes)) :
	       entry.data_size == decoded_bytes;
}

// The index file: what a .hts says about its textures, gathered from all over
// the pack into one place, so that later starts need one short read instead of
// one per texture. It is only a copy: it is used while size, time and index of
// the pack are the ones it was made from, and can be deleted at any time.
namespace
{
#pragma pack(push, 1)
struct HtsIndexHeader
{
	char magic[4];
	uint32_t version;
	uint64_t pack_size;
	int64_t pack_time;
	uint32_t pack_index_crc32;
	uint32_t count;
	uint32_t left_out;
	uint32_t records_crc32;
};

struct HtsIndexRecord
{
	uint64_t checksum64;
	uint64_t data_offset;
	uint32_t data_size, width, height, format;
	uint16_t texture_format, pixel_type, formatsize, reserved;
};
#pragma pack(pop)
static_assert(sizeof(HtsIndexHeader) == 40 && sizeof(HtsIndexRecord) == 40, "The index file's layout is fixed.");

// Raise it when the layout, is_usable_hts_entry() or KNOWN_BAD_IMAGES changes:
// an index holds what those let through when it was written.
constexpr uint32_t HTS_INDEX_VERSION = 1;
// Below this an index file saves nothing a player would notice.
constexpr double HTS_INDEX_WORTH_MS = 200.0;
// Header reads wait for the disk, not for the CPU.
constexpr unsigned HTS_READ_THREADS = 8;

std::string pack_index_path(const std::string &pack)
{
	return pack + ".index";
}
}

bool ReplacementProvider::read_hts_index(const std::string &path, const HtsIdentity &pack, std::vector<Entry> &entries,
                                         size_t &left_out)
{
	std::ifstream file = utf8::open_input(pack_index_path(path));
	HtsIndexHeader header = {};
	if (!file || !read_exact(file, header) || memcmp(header.magic, "HTSX", 4) != 0 ||
	    header.version != HTS_INDEX_VERSION || header.pack_size != pack.size || header.pack_time != pack.time ||
	    header.pack_index_crc32 != pack.index_crc32 || header.count == 0 || header.count > PHRB_MAX_ASSETS)
		return false;
	std::vector<uint8_t> records(size_t(header.count) * sizeof(HtsIndexRecord));
	if (!read_exact(file, records) || crc32(0, records.data(), uInt(records.size())) != header.records_crc32)
		return false;
	std::vector<Entry> read(header.count);
	for (size_t i = 0; i < read.size(); i++)
	{
		HtsIndexRecord record = {};
		read_pod_from_blob(records, i * sizeof(record), record);
		Entry &entry = read[i];
		entry.checksum64 = record.checksum64;
		entry.data_offset = record.data_offset;
		entry.data_size = record.data_size;
		entry.width = record.width;
		entry.height = record.height;
		entry.format = record.format;
		entry.texture_format = record.texture_format;
		entry.pixel_type = record.pixel_type;
		entry.formatsize = record.formatsize;
		if (!is_usable_hts_entry(entry, pack.size))
			return false;
	}
	entries = std::move(read);
	left_out = header.left_out;
	return true;
}

namespace
{
// Written under another name and renamed, so a reader never sees half a file.
// Any failure, a folder that cannot be written among them, costs only the time
// to index the pack again.
void write_beside_pack(const std::string &path, const void *header, size_t header_size, const void *records, size_t records_size)
{
	const std::string temporary =
		path + "." + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".tmp";
	std::ofstream file = utf8::open_output(temporary);
	if (!file)
		return;
	file.write(static_cast<const char *>(header), std::streamsize(header_size));
	file.write(static_cast<const char *>(records), std::streamsize(records_size));
	file.close();
	if (!file.good() || !utf8::rename_file(temporary, path))
		utf8::remove_file(temporary);
}

// Runs work(0) to work(HTS_READ_THREADS - 1), each to do every
// HTS_READ_THREADS-th of `count` items. Waiting for a disk or a network share
// is most of the work, so the number does not depend on the processor.
template <typename Work>
void read_on_threads(size_t count, const Work &work)
{
	std::vector<std::thread> threads;
	size_t inline_from = 0;
	try
	{
		for (; inline_from + 1 < std::min<size_t>(HTS_READ_THREADS, count); inline_from++)
			threads.emplace_back(std::cref(work), inline_from);
	}
	catch (const std::system_error &)
	{
		// Fewer threads than wanted: this one does their share.
	}
	for (; inline_from < HTS_READ_THREADS; inline_from++)
		work(inline_from);
	for (auto &thread : threads)
		thread.join();
}
}

void ReplacementProvider::write_hts_index(const std::string &path, const HtsIdentity &pack,
                                          const std::vector<Entry> &entries, size_t left_out)
{
	std::vector<uint8_t> records(entries.size() * sizeof(HtsIndexRecord));
	for (size_t i = 0; i < entries.size(); i++)
	{
		const Entry &entry = entries[i];
		const HtsIndexRecord record = { entry.checksum64, entry.data_offset, entry.data_size, entry.width, entry.height,
		                                entry.format, entry.texture_format, entry.pixel_type, entry.formatsize, 0 };
		memcpy(records.data() + i * sizeof(record), &record, sizeof(record));
	}
	const HtsIndexHeader header = { { 'H', 'T', 'S', 'X' }, HTS_INDEX_VERSION, pack.size, pack.time, pack.index_crc32,
	                                uint32_t(entries.size()), uint32_t(left_out),
	                                uint32_t(crc32(0, records.data(), uInt(records.size()))) };
	write_beside_pack(pack_index_path(path), &header, sizeof(header), records.data(), records.size());
}

// Indexes a GLideN64 texture storage file, the form most packs are published
// in. Its keys, sizes and pixel encodings are the ones a PHRB family record
// holds, so an entry here equals the one its conversion would give.
//
//   header   i32 version; if it is 0x08000000: i32 settings, i64 index offset;
//            otherwise the older form, whose i64 index offset is at byte 4
//   index    i32 count, then per texture u64 checksum and
//            u64 record offset (low 48 bits) with the formatsize above it
//   record   u32 width, height, format; u16 texture format, pixel type;
//            u8 is_hires; u16 formatsize (newer form only); u32 size; pixels
//
// Files come from many tools and hands, so one record that cannot be used is
// left out and counted rather than losing the pack.
ReplacementLoadStatus ReplacementProvider::parse_hts(const std::string &path, const std::atomic<bool> *cancel,
                                                     ParsedPackage &out)
{
	auto reject = [&](std::string reason) -> ReplacementLoadStatus {
		out.reason = std::move(reason);
		return ReplacementLoadStatus::Invalid;
	};

	const auto start = std::chrono::steady_clock::now();
	std::ifstream file = utf8::open_input(path);
	if (!file)
		return errno == ENOENT ? ReplacementLoadStatus::NotFound : reject("the file cannot be opened");
	file.seekg(0, std::ios::end);
	const std::streamoff end = file.tellg();
	if (end == 0)
		return reject(EMPTY_PACK_FILE);
	std::vector<uint8_t> header(16);
	file.seekg(0, std::ios::beg);
	if (end < 16 || !read_exact(file, header))
		return reject("it is shorter than its header");
	const uint64_t file_size = uint64_t(end);

	uint32_t version = 0;
	uint64_t index_offset = 0;
	read_pod_from_blob(header, 0, version);
	const bool has_record_formatsize = version == 0x08000000u;
	read_pod_from_blob(header, has_record_formatsize ? 8 : 4, index_offset);
	if (index_offset < 12 || index_offset > file_size - 4)
		return reject("its index is missing; the file is incomplete or not a texture pack");

	uint32_t count = 0;
	file.seekg(std::streamoff(index_offset), std::ios::beg);
	if (!read_exact(file, count) || count == 0)
		return reject("its index is empty");
	if (count > PHRB_MAX_ASSETS)
		return reject(format_reason("its texture count %u exceeds the limit of %u", count, PHRB_MAX_ASSETS));
	if (uint64_t(count) * 16 > file_size - index_offset - 4)
		return reject("its index is cut off; the file is incomplete");
	std::vector<uint8_t> index(size_t(count) * 16);
	if (!read_exact(file, index))
		return reject("its index cannot be read");

	HtsIdentity pack;
	pack.size = file_size;
	utf8::FileInfo info;
	if (utf8::file_info(path, info))
		pack.time = info.modified;
	pack.index_crc32 = uint32_t(crc32(crc32(0, header.data(), uInt(header.size())), index.data(), uInt(index.size())));

	std::vector<Entry> entries;
	size_t left_out = 0;
	if (!read_hts_index(path, pack, entries, left_out))
	{
		struct Item
		{
			uint64_t checksum64, offset;
			uint32_t position;
			uint16_t formatsize;
		};
		std::vector<Item> items(count);
		for (uint32_t i = 0; i < count; i++)
		{
			uint64_t packed = 0;
			read_pod_from_blob(index, size_t(i) * 16, items[i].checksum64);
			read_pod_from_blob(index, size_t(i) * 16 + 8, packed);
			items[i].offset = packed & 0xffffffffffffull;
			items[i].formatsize = uint16_t(packed >> 48);
			items[i].position = i;
		}
		// In file order, which is what a disk with a head reads fastest.
		std::sort(items.begin(), items.end(), [](const Item &a, const Item &b) { return a.offset < b.offset; });

		// An entry left without a size could not be used.
		std::vector<Entry> read(count);
		const size_t record_size = has_record_formatsize ? 23 : 21;
		std::atomic<bool> stop{false}, failed{false};
		const auto read_records = [&](size_t first) {
			try
			{
				std::ifstream records = utf8::open_input(path);
				std::vector<uint8_t> record(record_size);
				for (size_t i = first; i < items.size() && !stop; i += HTS_READ_THREADS)
				{
					if (cancel && *cancel)
						return;
					const Item &item = items[i];
					if (item.offset + record_size > file_size)
						continue;
					records.seekg(std::streamoff(item.offset), std::ios::beg);
					if (!read_exact(records, record))
					{
						failed = stop = true;
						return;
					}
					Entry entry = {};
					read_pod_from_blob(record, 0, entry.width);
					read_pod_from_blob(record, 4, entry.height);
					read_pod_from_blob(record, 8, entry.format);
					read_pod_from_blob(record, 12, entry.texture_format);
					read_pod_from_blob(record, 14, entry.pixel_type);
					entry.formatsize = item.formatsize;
					if (has_record_formatsize && entry.formatsize == 0)
						read_pod_from_blob(record, 17, entry.formatsize);
					read_pod_from_blob(record, record_size - 4, entry.data_size);
					entry.data_offset = item.offset + record_size;
					entry.checksum64 = item.checksum64;
					entry.source_path = path;
					if (is_usable_hts_entry(entry, file_size) && !is_known_bad_image(entry))
						read[item.position] = std::move(entry);
				}
			}
			catch (...)
			{
				failed = stop = true;
			}
		};
		read_on_threads(count, read_records);
		if (cancel && *cancel)
			return ReplacementLoadStatus::NotFound;
		if (failed)
			return reject("its textures cannot be read");

		entries.reserve(count);
		for (auto &entry : read)
			if (entry.width != 0)
				entries.push_back(std::move(entry));
		left_out = count - entries.size();
		if (entries.empty())
			return reject("none of its textures can be used");
		if (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() > HTS_INDEX_WORTH_MS)
			write_hts_index(path, pack, entries, left_out);
	}
	if (left_out)
		LOGW("Hi-res HTS %s: %zu of %u textures left out.\n", path.c_str(), left_out, count);
	out.strings.reset(new std::string);
	finish_cache_entries(path, std::move(entries), out);
	return ReplacementLoadStatus::Loaded;
}

void ReplacementProvider::finish_cache_entries(const std::string &path, std::vector<Entry> entries, ParsedPackage &out)
{
	std::vector<uint64_t> ci4_keys;
	for (auto &entry : entries)
	{
		entry.source_path = path;
		if (entry.is_jabo)
			continue;
		entry.sampled_low32 = uint32_t(entry.checksum64);
		entry.sampled_palette_crc = uint32_t(entry.checksum64 >> 32u);
		entry.is_runtime_family_compat = true;
		if (entry.formatsize == 2)
			ci4_keys.push_back(entry.checksum64);
	}
	const uint64_t fingerprint = ci4_key_fingerprint(std::move(ci4_keys));
	if (std::count(std::begin(HTS_ALTERNATIVE_CI4_KEY_PACKS), std::end(HTS_ALTERNATIVE_CI4_KEY_PACKS), fingerprint))
		out.ci4_palette_keys = detail::HiresCI4PaletteKeys::Alternative;
	out.entries = std::move(entries);
}

// The sizes of a folder pack's pictures, which stand in every file's header.
// Kept beside the folder like the index of a .hts and under the same rules. It
// belongs to the files by name; one replaced under its old name by a picture of
// another size is noticed when it is decoded (read_folder_texture), and those
// that could not be used are read again at every start.
namespace
{
#pragma pack(push, 1)
struct FolderIndexHeader
{
	char magic[4];
	uint32_t version, count, names_hash, records_crc32;
};
struct FolderIndexRecord
{
	uint32_t width, height;
};
#pragma pack(pop)
constexpr uint32_t FOLDER_INDEX_VERSION = 1;
constexpr uint64_t FOLDER_MAX_FILE_BYTES = 256ull << 20;

bool read_file(const std::string &path, size_t most, std::vector<uint8_t> &out)
{
	utf8::FileInfo info;
	if (!utf8::file_info(path, info) || info.kind != utf8::FileInfo::Kind::File || info.size > FOLDER_MAX_FILE_BYTES)
		return false;
	std::ifstream file = utf8::open_input(path);
	out.resize(size_t(std::min<uint64_t>(info.size, most)));
	return file && read_exact(file, out);
}

bool read_picture_size(const std::string &path, detail::ImageFileInfo &info)
{
	std::vector<uint8_t> start;
	if (!read_file(path, detail::IMAGE_FILE_HEADER_BYTES, start))
		return false;
	return detail::read_image_file_info(start.data(), start.size(), info) ||
	       (detail::JpegDecoder::is_jpeg(start.data(), start.size()) && read_file(path, SIZE_MAX, start) &&
	        detail::read_image_file_info(start.data(), start.size(), info));
}

// Whether a picture is of a kind the converter takes under such a name too.
bool is_picture_of_its_pack(const detail::ImageFileInfo &info, bool is_jabo, bool indexed)
{
	using Format = detail::ImageFileFormat;
	return info.indexed == indexed &&
	       (is_jabo ? info.format != Format::Bmp : info.format == Format::Png || info.format == Format::Bmp);
}

// No size for a picture that cannot be used.
FolderIndexRecord read_folder_texture_size(const std::string &root, const detail::FolderTexture &texture)
{
	detail::ImageFileInfo picture, alpha;
	if (!read_picture_size(root + "/" + texture.file, picture) ||
	    !is_picture_of_its_pack(picture, texture.is_jabo, texture.indexed) ||
	    (!texture.is_jabo && uint64_t(picture.width) * picture.height < 4))
		return {};
	if (!texture.alpha.empty() &&
	    (!read_picture_size(root + "/" + texture.alpha, alpha) || !is_picture_of_its_pack(alpha, false, false) ||
	     alpha.width != picture.width || alpha.height != picture.height))
		return {};
	return { picture.width, picture.height };
}

bool read_folder_index(const std::string &path, const detail::TextureFolder &folder, std::vector<FolderIndexRecord> &sizes)
{
	std::ifstream file = utf8::open_input(path);
	FolderIndexHeader header = {};
	if (!file || !read_exact(file, header) || memcmp(header.magic, "PNGX", 4) != 0 ||
	    header.version != FOLDER_INDEX_VERSION || header.count != folder.textures.size() ||
	    header.names_hash != folder.names_hash)
		return false;
	std::vector<uint8_t> records(sizes.size() * sizeof(FolderIndexRecord));
	if (!read_exact(file, records) || crc32(0, records.data(), uInt(records.size())) != header.records_crc32)
		return false;
	memcpy(sizes.data(), records.data(), records.size());
	return std::all_of(sizes.begin(), sizes.end(), [](const FolderIndexRecord &size) {
		return (!size.width && !size.height) || detail::image_file_size_ok(size.width, size.height);
	});
}
}

ReplacementLoadStatus ReplacementProvider::parse_folder(const std::string &path, const std::string &game,
                                                        const std::atomic<bool> *cancel, ParsedPackage &out)
{
	const auto start = std::chrono::steady_clock::now();
	detail::TextureFolder folder;
	switch (folder.scan(path, game, cancel))
	{
	case detail::TextureFolder::Result::Found:
		break;
	case detail::TextureFolder::Result::TooLarge:
		out.reason = "it has more files than a pack can have";
		return ReplacementLoadStatus::Invalid;
	default:
		return ReplacementLoadStatus::NotFound;
	}
	if (folder.textures.size() > PHRB_MAX_ASSETS)
	{
		out.reason = format_reason("its texture count %zu exceeds the limit of %u", folder.textures.size(), PHRB_MAX_ASSETS);
		return ReplacementLoadStatus::Invalid;
	}

	std::vector<FolderIndexRecord> sizes(folder.textures.size());
	const auto index_path = pack_index_path(path);
	const bool indexed = read_folder_index(index_path, folder, sizes);
	// A picture that could not be used is looked at again: it may have been repaired under its name.
	std::vector<size_t> unread;
	for (size_t i = 0; i < sizes.size(); i++)
		if (!indexed || !sizes[i].width)
			unread.push_back(i);
	if (!unread.empty())
	{
		std::atomic<bool> failed{false}, repaired{false};
		read_on_threads(unread.size(), [&](size_t first) {
			try
			{
				for (size_t i = first; i < unread.size() && !failed && !(cancel && *cancel); i += HTS_READ_THREADS)
				{
					auto &size = sizes[unread[i]];
					size = read_folder_texture_size(path, folder.textures[unread[i]]);
					if (size.width)
						repaired = true;
				}
			}
			catch (...)
			{
				failed = true;
			}
		});
		if (cancel && *cancel)
			return ReplacementLoadStatus::NotFound;
		if (failed)
		{
			out.reason = "its textures cannot be read";
			return ReplacementLoadStatus::Invalid;
		}
		const std::chrono::duration<double, std::milli> taken = std::chrono::steady_clock::now() - start;
		if (indexed ? repaired.load() : taken.count() > HTS_INDEX_WORTH_MS)
		{
			const FolderIndexHeader header = { { 'P', 'N', 'G', 'X' }, FOLDER_INDEX_VERSION, uint32_t(sizes.size()), folder.names_hash,
			                                   uint32_t(crc32(0, reinterpret_cast<const Bytef *>(sizes.data()),
			                                                  uInt(sizes.size() * sizeof(sizes[0])))) };
			write_beside_pack(index_path, &header, sizeof(header), sizes.data(), sizes.size() * sizeof(sizes[0]));
		}
	}

	std::vector<Entry> entries;
	std::vector<std::array<size_t, 2>> names;
	std::set<std::tuple<uint64_t, uint64_t, uint16_t>> taken;
	out.strings.reset(new std::string);
	for (size_t i = 0; i < sizes.size(); i++)
	{
		const auto &texture = folder.textures[i];
		// The first usable picture of a key counts.
		if (!sizes[i].width || !taken.insert(std::make_tuple(texture.checksum64, texture.selector_checksum64, texture.formatsize)).second)
			continue;
		Entry entry = {};
		entry.source_path = path;
		entry.is_jabo = texture.is_jabo;
		entry.checksum64 = texture.checksum64;
		entry.selector_checksum64 = texture.selector_checksum64;
		entry.formatsize = texture.formatsize;
		entry.width = sizes[i].width;
		entry.height = sizes[i].height;
		entry.format = texture.indexed ? GL_COLOR_INDEX8_EXT : GL_RGBA8;
		entry.texture_format = texture.indexed ? GL_COLOR_INDEX : GL_RGBA;
		entry.pixel_type = GL_UNSIGNED_BYTE;
		entry.opaque = texture.opaque;
		names.push_back({ { out.strings->size(), 0 } });
		out.strings->append(texture.file.c_str(), texture.file.size() + 1);
		if (!texture.alpha.empty())
		{
			names.back()[1] = out.strings->size();
			out.strings->append(texture.alpha.c_str(), texture.alpha.size() + 1);
		}
		entries.push_back(std::move(entry));
	}
	for (size_t i = 0; i < entries.size(); i++)
	{
		entries[i].file = out.strings->data() + names[i][0];
		entries[i].alpha_file = names[i][1] ? out.strings->data() + names[i][1] : nullptr;
	}
	entries.erase(std::remove_if(entries.begin(), entries.end(), is_known_bad_image), entries.end());
	if (entries.empty())
	{
		out.reason = "none of its textures can be used";
		return ReplacementLoadStatus::Invalid;
	}
	finish_cache_entries(path, std::move(entries), out);
	return ReplacementLoadStatus::Loaded;
}

// The pixels a conversion of the folder would have stored: RGBA8, or indices.
bool ReplacementProvider::read_folder_texture(const Entry &entry, std::vector<uint8_t> &pixels)
{
	std::vector<uint8_t> file;
	detail::ImageFileInfo info;
	if (!read_file(entry.source_path + "/" + entry.file, SIZE_MAX, file) || !detail::decode_image_file(file, info, pixels))
		return false;
	if (info.width != entry.width || info.height != entry.height ||
	    !is_picture_of_its_pack(info, entry.is_jabo, entry.texture_format == GL_COLOR_INDEX))
	{
		// Replaced under its old name since the sizes were noted: the next start reads them again.
		utf8::remove_file(pack_index_path(entry.source_path));
		return false;
	}
	if (info.indexed)
		return true;
	if (entry.alpha_file)
	{
		std::vector<uint8_t> alpha;
		if (!read_file(entry.source_path + "/" + entry.alpha_file, SIZE_MAX, file) ||
		    !detail::decode_image_file(file, info, alpha) || alpha.size() != pixels.size())
			return false;
		for (size_t i = 0; i < pixels.size(); i += 4)
			pixels[i + 3] = alpha[i];
	}
	else if (entry.opaque)
		for (size_t i = 3; i < pixels.size(); i += 4)
			pixels[i] = 255;

	// An intensity texture's alpha is its brightness; most tools save it opaque.
	bool plain = (entry.formatsize & 0xff) == 4;
	for (size_t i = 3; plain && i < pixels.size(); i += 4)
		plain = pixels[i] >= 0xfe;
	for (size_t i = 0; plain && i < pixels.size(); i += 4)
		pixels[i + 3] = uint8_t((pixels[i] + pixels[i + 1] + pixels[i + 2]) / 3);
	return true;
}

HiresPackages load_hires_packages(const std::vector<std::string> &cache_paths, const std::atomic<bool> *cancel,
                                  const std::string &game_name)
{
	HiresPackages packages;
	auto &status = packages.status;
	status.state = HiresPackState::NotFound;
	const char *first_path = cache_paths.empty() ? nullptr : cache_paths.front().c_str();
	if (detail::classify_hires_configure_outcome(true, first_path, false) == detail::HiresConfigureOutcome::MissingPath)
	{
		LOGW("Hi-res replacement enabled, but cache path is empty.\n");
		return packages;
	}

	packages.provider.reset(new ReplacementProvider);
	auto &provider = *packages.provider;
	provider.set_enabled(true);
	provider.set_game_name(game_name);
	for (const auto &path : cache_paths)
	{
		const auto previous_entries = provider.entry_count();
		if (provider.load_cache_dir(path, true, cancel))
			LOGI("Hi-res replacement cache loaded: %zu entries from %s\n",
			     provider.entry_count() - previous_entries, path.c_str());
		else if (!provider.rejected_path().empty())
			LOGW("Hi-res replacement cache load failed for path: %s\n", path.c_str());
	}
	status.packages = provider.package_stats();
	for (const auto &pack : status.packages)
		LOGI("Hi-res package: path=%s records=%zu hidden_by_later=%zu.\n",
		     pack.path.c_str(), pack.records, pack.hidden_by_later);
	status.loaded_path = provider.loaded_path();
	status.rejected_path = provider.rejected_path();
	status.load_error = provider.load_error();
	status.rejected_reason = provider.rejected_reason();
	if (!status.rejected_path.empty())
		status.state = HiresPackState::Rejected;
	const auto outcome = detail::classify_hires_configure_outcome(true, first_path, provider.entry_count() != 0);
	if (!detail::should_attach_hires_provider(outcome))
	{
		LOGI("Hi-res replacement disabled: no entries in checked paths.\n");
		packages.provider.reset();
	}
	else
		status.entries = provider.entry_count();
	return packages;
}
}
