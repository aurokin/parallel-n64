# MIT component scope

The renderer's [MIT license](../mupen64plus-video-paraLLEl/parallel-rdp/LICENSE)
covers paraLLEl-RDP and ParaLLEish's additions. The combined libretro core
remains GPLv2; see [LICENSES.md](../LICENSES.md). The GPL video integration
outside `mupen64plus-video-paraLLEl/parallel-rdp/` is outside this MIT scope.

## Renderer headers added by ParaLLEish

Paths below are relative to `mupen64plus-video-paraLLEl/parallel-rdp/`.
Each file was introduced by the listed local commit and is absent both from
the upstream tree and from all fetched upstream path history at paraLLEl-RDP
commit `1cecd042b2619bc505c12bfdc713808386f2b54d` (the vendored `COMMIT`;
standalone export `388d70f`).
This is the ownership basis for adding `SPDX-License-Identifier: MIT` to
these files. Existing upstream files keep their original headers, including
files that contain local modifications.

| File with a new MIT SPDX header | Local addition commit |
| --- | --- |
| `parallel-rdp/command_queue.hpp` | Command queue without a lock per command (2026-12-22) |
| `parallel-rdp/command_ring_policy.hpp` | `5aaa5e19` |
| `parallel-rdp/rdp_coverage.cpp` | RDP feature coverage counters (2026-12-12) |
| `parallel-rdp/rdp_coverage.hpp` | RDP feature coverage counters (2026-12-12) |
| `parallel-rdp/rdp_device_capability_policy.hpp` | `c09ded58` |
| `parallel-rdp/rdp_hires_capability_policy.hpp` | `444d8264` |
| `parallel-rdp/rdp_hires_cutout_policy.hpp` | Empty-texel combiner policy (2026-10-31; replaces MIT policy `e0d44cbd`) |
| `parallel-rdp/rdp_hires_ci_binding_policy.hpp` | `9e866127` |
| `parallel-rdp/rdp_hires.cpp` | Hi-res component extraction (2026-11-16) |
| `parallel-rdp/rdp_hires.hpp` | Hi-res component extraction (2026-11-16) |
| `parallel-rdp/rdp_hires_ci_palette_policy.hpp` | `3317ec66` |
| `parallel-rdp/rdp_hires_compat_view.hpp` | `9f134ee2` |
| `parallel-rdp/rdp_hires_dump.hpp` | Texture dump offer and decode (2026-12-16; ADR-0038) |
| `parallel-rdp/rdp_hires_jabo_key.hpp` | `6820a4b1` |
| `parallel-rdp/rdp_hires_load_origin_policy.hpp` | `9e866127` |
| `parallel-rdp/rdp_hires_loader.hpp` | Replacement loader with wait policies (2026-12-11; ADR-0029) |
| `parallel-rdp/rdp_hires_mip_chain.hpp` | Area mip chain for replacements (2026-12-16; ADR-0010 amendment) |
| `parallel-rdp/rdp_hires_pass_policy.hpp` | `553e4a27` |
| `parallel-rdp/rdp_hires_picture_copy.hpp` | Pictures copied to the screen in strips (2026-12-23; ADR-0040) |
| `parallel-rdp/rdp_hires_rect_read.hpp` | What a rectangle reads of its tile (2026-12-26; ADR-0006 amendment) |
| `parallel-rdp/rdp_hires_residency_policy.hpp` | Phase 1 residency replacement (2026-10-30; original MIT policy `2aece304`) |
| `parallel-rdp/rdp_hires_runtime_policy.hpp` | `94dd3e86` |
| `parallel-rdp/rdp_hires_strong_hash.hpp` | `65341153` |
| `parallel-rdp/rdp_hires_texture_layout.hpp` | `c2522872` |
| `parallel-rdp/rdp_hires_tile_levels.hpp` | Per-level replacement addressing table (2026-12-14; ADR-0033) |
| `parallel-rdp/rdp_memory_path_policy.hpp` | `31ff74e2` |
| `parallel-rdp/rdp_texture_loads.hpp` | Texture load history for savestates (2026-12-24; ADR-0019 amendment) |
| `parallel-rdp/rdp_other_modes_policy.hpp` | `ab6975a3` |
| `parallel-rdp/rdp_rect_setup_policy.hpp` | `71324b1f` |
| `parallel-rdp/rdp_scissor_policy.hpp` | `2d4ad38a` |
| `parallel-rdp/rdp_tex_rect_policy.hpp` | `d850a45d` |
| `parallel-rdp/rdp_triangle_setup_policy.hpp` | `cc320f8a` |
| `parallel-rdp/rdram_write_log.hpp` | VI scanout reuse (2026-12-16) |
| `parallel-rdp/shaders/hires_addressing.h` | `c6833754` |
| `parallel-rdp/shaders/hires_mip_filter.h` | `051ec699` |
| `parallel-rdp/shaders/picture_copy.comp` | Pictures copied to the screen in strips (2026-12-23; ADR-0040) |
| `parallel-rdp/texture_folder.hpp` | Packs that are folders of pictures (2026-12-24; ADR-0043) |
| `parallel-rdp/texture_image_file.hpp` | Packs that are folders of pictures (2026-12-24; ADR-0043) |
| `parallel-rdp/texture_jpeg_file.hpp` | Project64 packs (2026-12-24; ADR-0043) |
| `parallel-rdp/texture_keying.hpp` | `7b1e276f` |
| `parallel-rdp/texture_replacement.cpp` | `8d5f2d40` |
| `parallel-rdp/texture_replacement.hpp` | `8d5f2d40` |
| `parallel-rdp/utf8_file.cpp` | Files under UTF-8 paths (2026-12-24) |
| `parallel-rdp/utf8_file.hpp` | Files under UTF-8 paths (2026-12-24) |

The generated `parallel-rdp/shaders/slangmosh.hpp` is not an entirely local
source file; it embeds upstream and local shaders. It receives no new SPDX
header. Neither do imported Granite, Vulkan-Headers, volk or
BSD-2-Clause `parallel-rdp/xxhash.h`. Their original notices remain intact.
The GPL core also includes this BSD-2-Clause xxHash header for TLB code-page
fingerprints; the renderer does not depend on core headers.
A full Apache-2.0 license copy accompanies Vulkan-Headers. The renderer no
longer vendors SPIRV-Cross.

## Dependency boundary

A static scan of the vendored renderer's C/C++ and shader includes found no
includes of GPL repository headers, including Mupen64Plus headers. Renderer
logging goes through `util/logging.hpp`, which has no frontend dependency.

The renderer uses zlib for PHRB decompression. It does not use a PNG decoder;
PNG/JPEG/BMP input decoding is performed offline by the converter. No zlib or
libpng source is vendored; zlib is the system library. Optional
Granite/SDK includes and caller-configured volk headers are dependencies of
the configurations that enable them; this source scan does not validate every
external build configuration.

The [converter file list and dependency boundary](../tools/README.md#license)
cover the separately usable Python tooling and PHRB format. This inventory
records licensing scope, not a standalone renderer build or a binary
compatibility certification.
