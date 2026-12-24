// SPDX-License-Identifier: MIT
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_hires_runtime_policy.hpp"

namespace
{
void check(bool condition, const char *message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << '\n';
		std::exit(1);
	}
}
}

int main(int argc, char **argv)
{
	using namespace RDP::detail;
	if (argc == 2)
	{
		const std::string hex = argv[1];
		check(hex.size() == 128, "ident probe takes a 64-byte header in hex");
		uint8_t header[64];
		for (unsigned i = 0; i < 64; i++)
			header[i] = uint8_t(std::stoul(hex.substr(i * 2, 2), nullptr, 16));
		std::cout << hires_game_ident(header) << '\n';
		return 0;
	}
	using Paths = std::vector<std::string>;
	const std::vector<HiresListingEntry> listing = {
		{ "/hires/super mario 64", true, { "z.phrb", ".hidden.phrb", "A.PHRB", "loose.png" } },
		{ "/hires/SUPER MARIO 64", true, { "second.phrb", "first.phrb" } },
		{ "/hires/super mario 64.phrb", false, {} },
		{ "/hires/SUPER MARIO 64.PHRB", false, {} },
		{ "/hires/.SUPER MARIO 64.phrb", false, {} },
		{ "/hires/OTHER GAME", true, { "wrong.phrb" } },
	};
	const auto selected = select_hires_packages("SUPER MARIO 64", "SUPER MARIO 64", listing);
	check(selected.paths == Paths{ "/hires/SUPER MARIO 64.PHRB", "/hires/super mario 64.phrb",
	                               "/hires/SUPER MARIO 64/first.phrb", "/hires/SUPER MARIO 64/second.phrb",
	                               "/hires/super mario 64/A.PHRB", "/hires/super mario 64/z.phrb" },
	      "case-insensitive matches load files first, then directories, in byte order; dotfiles are skipped");
	check(selected.near_misses.empty() && selected.unconverted.empty(), "exact packages are not hints");
	const auto mario = select_hires_packages("MARIOKART64", "MARIOKART64", {
		{ "/hires/Mario Kart 64", true, { "wrong.phrb" } },
	});
	check(mario.paths.empty() && mario.near_misses == Paths{ "/hires/Mario Kart 64" },
	      "a punctuation/space near miss is reported, never loaded");
	const auto fzero = select_hires_packages("F-ZERO X", "F-ZERO X", {
		{ "/hires/FZEROX.phrb", false, {} },
	});
	check(fzero.paths.empty() && fzero.near_misses == Paths{ "/hires/FZEROX.phrb" },
	      "the FZEROX patched header must never alias to retail");
	for (const auto &code : { "CPSJ", "CP2J" })
	{
		const auto stadium = select_hires_packages(code, "POKEMON STADIUM 2", {
			{ "/hires/POKEMON STADIUM 2", true, { "western.phrb" } },
		});
		check(stadium.paths.empty() && stadium.near_misses.empty() &&
		      stadium.different_game == Paths{ "/hires/POKEMON STADIUM 2" },
		      "a shared Western Stadium name identifies a different game, never rename advice");
		const Paths loose = { "/hires/POKEMON STADIUM 2_HIRESTEXTURES.hts" };
		const auto unclear = select_hires_packages(code, "POKEMON STADIUM 2", { { loose[0], false, {} } });
		check(unclear.paths.empty() && unclear.different_game == loose, "nor does a cache with the shared name load");
		const auto root = std::string("/hires/") + code;
		const auto own = select_hires_packages(code, "POKEMON STADIUM 2", {
			{ root, true, { "POKEMON STADIUM 2_HIRESTEXTURES.hts" } },
		});
		check(own.paths == Paths{ root + "/POKEMON STADIUM 2_HIRESTEXTURES.hts" } && own.different_game.empty(),
		      "unless it lies in this game's own directory");
	}
	for (const auto &name : { std::string("INVALID*NAME"), std::string("\xb6\xc0\xb6\xc5") })
	{
		const auto path = "/hires/" + name;
		const auto fallback = select_hires_packages("ABCD", name, { { path, true, { "pack.phrb" } } });
		check(fallback.paths.empty() && fallback.different_game.empty() && fallback.near_misses == Paths{ path },
		      "unusable GLideN64 names retain rename advice for the code identity");
	}
	const auto blank = select_hires_packages("ABCD", "", { { "/hires/A B C D", true, { "pack.phrb" } } });
	check(blank.near_misses == Paths{ "/hires/A B C D" } && blank.different_game.empty(),
	      "blank names retain code near-miss advice");
	check(select_hires_packages("", "", listing).paths.empty(), "no identity selects nothing");

	// GLideN64 caches: by the file name wherever it was extracted, by any name
	// in the game's own folder, and only without a package.
	const auto cache_paths = [](const std::vector<HiresListingEntry> &entries) {
		return select_hires_packages("PAPER MARIO", "PAPER MARIO", entries).paths;
	};
	const HiresListingEntry loose = { "/hires/Paper Mario_HIRESTEXTURES.HTS", false, {} };
	const HiresListingEntry extracted = { "/hires/My Pack v2", true, { "readme.png", "cache/PAPER MARIO_HIRESTEXTURES.hts", "cache/ZELDA_HIRESTEXTURES.hts" } };
	const HiresListingEntry named = { "/hires/PAPER MARIO", true, { "any name.hts", "deeper/other.hts" } };
	check(cache_paths({ loose, extracted, named }) ==
	      Paths{ "/hires/My Pack v2/cache/PAPER MARIO_HIRESTEXTURES.hts", "/hires/PAPER MARIO/any name.hts", loose.path },
	      "caches of this game load in byte order; those of other games do not");
	check(cache_paths({ loose, extracted, { "/hires/PAPER MARIO", true, { "any name.hts", "pack.phrb" } } }) ==
	      Paths{ "/hires/PAPER MARIO/pack.phrb" }, "a package keeps every cache out");
	check(select_hires_packages("PAPER MARIO", "PAPER MARIO", { extracted }).near_misses.empty(),
	      "a folder that gave a cache gets no rename advice");
	const HiresListingEntry compressed = { "/hires/Paper Mario_HIRESTEXTURES.htc", false, {} };
	const HiresListingEntry any_compressed = { "/hires/PAPER MARIO", true, { "pack.HTC" } };
	check(cache_paths({ compressed, any_compressed }) == Paths{ "/hires/PAPER MARIO/pack.HTC", compressed.path } &&
	      cache_paths({ compressed, any_compressed, loose }) == Paths{ loose.path },
	      "a .htc loads when the game has no .hts");
	// Folders of pictures come last, and need the game's name in the file names
	// or in the folder's.
	const HiresListingEntry pictures = { "/hires/HD Pack", true, { "Paper Mario/Goombario/PAPER MARIO#0123ABCD#0#2_all.png" } };
	const HiresListingEntry other_pictures = { "/hires/Other", true, { "ZELDA#0123ABCD#0#2_all.png" } };
	const HiresListingEntry renamed_pictures = { "/hires/PAPER MARIO", true, { "Mario Story#0123ABCD#0#2_all.png" } };
	check(cache_paths({ pictures, other_pictures, renamed_pictures }) == Paths{ "/hires/HD Pack", "/hires/PAPER MARIO" },
	      "folders of this game's pictures load; those of other games do not");
	check(cache_paths({ pictures, compressed }) == Paths{ compressed.path } && cache_paths({ pictures, loose }) == Paths{ loose.path },
	      "a cache is taken before a folder of pictures");
	const auto stadium_pictures = select_hires_packages("CP2J", "POKEMON STADIUM 2", {
		{ "/hires/Stadium", true, { "POKEMON STADIUM 2#0123ABCD#0#2_all.png" } } });
	check(stadium_pictures.paths.empty() && stadium_pictures.different_game.size() == 1,
	      "pictures under a name two games share are reported, never loaded for the Japanese one");
	// Project64 packs: the ROM's name is on a folder, in the archive or given by the player.
	const std::string md5 = "0123456789abcdef0123456789ABCDEF";
	const HiresListingEntry project64 = { "/hires/HD textures v2", true, { "Paper Mario/Maps/" + md5 + ".png", "Paper Mario/Menu/" + md5 + ".JPG" } };
	const HiresListingEntry unnamed_project64 = { "/hires/HD textures v3", true, { "Maps/" + md5 + ".png" } };
	const HiresListingEntry placed_project64 = { "/hires/PAPER MARIO", true, { "HD textures v3/Maps/" + md5 + ".dds" } };
	check(cache_paths({ project64, unnamed_project64, placed_project64 }) == Paths{ "/hires/HD textures v2/Paper Mario", "/hires/PAPER MARIO" },
	      "a folder with the game's name and MD5-named pictures loads wherever it lies");
	check(cache_paths({ { "/hires/PAPER MARIO", true, { md5 + " - Copy.png", md5 + "0.png", md5 + ".bmp" } } }).empty(),
	      "other names are no textures");
	const auto unnamed_packs = [](const std::vector<HiresListingEntry> &entries) {
		return select_hires_packages("PAPER MARIO", "PAPER MARIO", entries).unnamed;
	};
	check(unnamed_packs({ unnamed_project64 }) == Paths{ unnamed_project64.path } && unnamed_packs({ project64 }).empty() &&
	      unnamed_packs({ unnamed_project64, other_pictures }).empty() && unnamed_packs({ unnamed_project64, loose }).empty(),
	      "one that names no game is pointed out where no other pack is installed");
	check(unnamed_packs({ unnamed_project64, { "/hires/HD textures v3.zip", false, {} }, { "/hires/Paper Mario HD.7z", false, {} },
	                      { "/hires/readme.txt", false, {} }, { "/hires/notes", true, { "readme.txt" } } }) == Paths{ unnamed_project64.path },
	      "the archive it came from and other files are no packs");
	check(unnamed_packs({ unnamed_project64, { "/hires/other.phrb", false, {} } }).empty() &&
	      unnamed_packs({ unnamed_project64, { "/hires/ZELDA", true, { "pack.phrb" } } }).empty(), "packages are");
	const auto stadium_project64 = select_hires_packages("CP2J", "POKEMON STADIUM 2", {
		{ "/hires/pack", true, { "POKEMON STADIUM 2/" + md5 + ".png" } } });
	check(stadium_project64.paths.empty() && stadium_project64.different_game.size() == 1,
	      "a folder under a name two games share is reported, never loaded for the Japanese one");
	const auto other_stadium = select_hires_packages("CP2J", "POKEMON STADIUM 2", {
		{ "/hires/POKEMON STADIUM 2_HIRESTEXTURES.hts", false, {} } });
	check(other_stadium.paths.empty() && other_stadium.different_game.size() == 1,
	      "a cache under a name two games share is reported, never loaded for the Japanese one");

	// An archive is pointed out where it was probably meant for this game.
	const auto archives = [](const std::vector<HiresListingEntry> &files) {
		return select_hires_packages("SUPER MARIO 64", "SUPER MARIO 64", files).archives;
	};
	const HiresListingEntry named_archive = { "/hires/Super-Mario-64 HD.7z", false, {} };
	const HiresListingEntry unnamed = { "/hires/sm64-hts.zip", false, {} };
	const HiresListingEntry other_pack = { "/hires/ZELDA", true, { "pack.phrb" } };
	check(archives({ named_archive, unnamed, other_pack }) == Paths{ named_archive.path }, "an archive with the game's name is meant for it");
	check(archives({ { "/hires/SUPER MARIO 64", true, { "pack.rar" } }, unnamed }) == Paths{ "/hires/SUPER MARIO 64/pack.rar" },
	      "so is one in the game's folder");
	check(archives({ unnamed }) == Paths{ unnamed.path } && archives({ unnamed, other_pack }).empty(),
	      "another name says nothing once packs have been extracted there");
	check(archives({ named_archive, { "/hires/SUPER MARIO 64_HIRESTEXTURES.hts", false, {} } }).empty(), "a pack that loads needs no hint");

	// Forms that cannot be read are pointed out, using the GLideN64 name.
	for (const auto &hint : std::vector<HiresListingEntry>{
		{ "/hires/pokemon stadium 2", true, { "pack.HTC" } },
		{ "/hires/pokemon stadium 2", true, { "texture.PNG" } },
		{ "/hires/pokemon stadium 2", true, { "texture.dds" } },
	})
	{
		const auto result = select_hires_packages("CP2J", "POKEMON STADIUM 2", { hint });
		check(result.paths.empty() && result.unconverted == Paths{ hint.path }, "each unconverted source location is reported");
	}
	const auto legacy = hires_legacy_sources("/system", "POKEMON STADIUM 2");
	check(legacy.size() == 3 &&
	      legacy[0].path == "/system/Mupen64plus/cache/POKEMON STADIUM 2_HIRESTEXTURES.hts" && !legacy[0].directory &&
	      legacy[1].path == "/system/Mupen64plus/cache/POKEMON STADIUM 2_HIRESTEXTURES.htc" && !legacy[1].directory &&
	      legacy[2].path == "/system/Mupen64plus/hires_texture/POKEMON STADIUM 2" && legacy[2].directory,
	      "legacy hints probe only the exact named files and texture directory");
	check(hires_legacy_sources("/system", "").empty(), "blank GLideN64 names do not probe legacy roots");
	const auto overridden = resolve_hires_cache_path(true, "/system", "SUPER MARIO 64", "SUPER MARIO 64",
	                                                  "/override", { { "/hires/SUPER MARIO 64.phrb", false, {} },
	                                                                 { "/hires/SuperMario64", true, {} },
	                                                                 { "/hires/SUPER MARIO 64_HIRESTEXTURES.hts", false, {} } });
	check(overridden.paths == Paths{ "/override" } && overridden.near_misses.empty() &&
	      overridden.different_game.empty() && overridden.unconverted.empty(),
	      "the explicit override supersedes discovery and all its hints");
	check(resolve_hires_cache_path(true, "", "", "", "/override", listing).paths == Paths{ "/override" },
	      "the override requires neither a system directory nor an identity");
	check(resolve_hires_cache_path(false, "/system", "SUPER MARIO 64", "SUPER MARIO 64",
	                               "/override", listing).paths.empty(), "hi-res off suppresses the override and discovery");
	for (const auto *override_path : { static_cast<const char *>(nullptr), "" })
		check(resolve_hires_cache_path(true, "/system", "SUPER MARIO 64", "SUPER MARIO 64",
		                               override_path, listing).paths == selected.paths,
		      "unset and empty overrides retain normal discovery");
	const auto converted = select_hires_packages("MARIOKART64", "MARIOKART64", {
		{ "/hires/MARIOKART64", true, { "pack.phrb", "texture.png" } },
		{ "/hires/OTHER_HIRESTEXTURES.hts", false, {} },
		{ "/hires/MARIOKART64_MEMORYCACHE.htc", false, {} },
	});
	check(converted.unconverted.empty(), "converted directories, other games and enhancement caches are not hints");
	return 0;
}
