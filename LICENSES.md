# Component Licenses And Provenance

The combined ParaLLEish libretro core is under the GPL because it contains the
Mupen64Plus core. **Every binary we distribute is under GPLv3**
([text](tools/release/GPL-3.0.txt)), on every platform. The core also contains
Apache-2.0 material (the Vulkan headers below), which GPLv3 can be combined
with and GPLv2 cannot.

The sources allow this. Every file compiled into the released cores that names
the GPL says "version 2 of the License, or (at your option) any later version";
none is limited to version 2. The source files keep those terms, and
[LICENSE](LICENSE) is the GPLv2 text they refer to. Five inherited files carry
no notice of their own and fall under their project's declaration:
`mupen64plus.ini.h`, `safe_rdram.h`, `assem_arm64.h`, `libretro.c` and
`libretro_memory.h`.

The hi-res renderer (paraLLEl-RDP plus our replacement additions) and the pack
converter, including the PHRB format, are MIT and may be used separately from
the GPL core. Their third-party dependencies retain their own licenses; see
the [MIT file inventory](docs/MIT_COMPONENTS.md) and
[converter scope](tools/README.md#license).

| Component | Existing declaration |
|-----------|----------------------|
| Mupen64Plus core | [`mupen64plus-core/LICENSES`](mupen64plus-core/LICENSES): GNU GPL version 2; the source files add "or (at your option) any later version". Separately identified bundled components |
| Embedded Mupen64Plus ROM catalog | [`mupen64plus.ini.h`](mupen64plus-core/src/main/mupen64plus.ini.h), imported from libretro/parallel-n64 `a467ddaf`, under the core's GPLv2 declaration above; compiled into every platform's core through `rom.c`, with no external runtime data file |
| CXD4 RSP | [`mupen64plus-rsp-cxd4/COPYING`](mupen64plus-rsp-cxd4/COPYING): CC0 1.0 Universal |
| sse2neon (CXD4 on ARM) | MIT; contributors and full notice in [`SSE2NEON.h`](mupen64plus-rsp-cxd4/sse2neon/SSE2NEON.h) |
| ParaLLEl RSP | [`mupen64plus-rsp-paraLLEl/LICENSE`](mupen64plus-rsp-paraLLEl/LICENSE): dual MIT or LGPLv3. Its vector instructions derive from CEN64, Tyler J. Stachecki, BSD-3-Clause: [`LICENSE.CEN64`](mupen64plus-rsp-paraLLEl/LICENSE.CEN64) |
| asmjit 1.25.0 (code emitter of the generated-code engines) | [`third_party/asmjit/LICENSE.md`](third_party/asmjit/LICENSE.md): Zlib, Petr Kobalicek; pin and import notes in [`UPSTREAM.md`](third_party/asmjit/UPSTREAM.md). Compiled only when an engine sets `HAVE_ASMJIT`; the CPU recompiler (`r4300/bjit`) and paraLLEl-RSP do |
| Vendored paraLLEl-RDP project-owned code | [`mupen64plus-video-paraLLEl/parallel-rdp/LICENSE`](mupen64plus-video-paraLLEl/parallel-rdp/LICENSE): MIT; imported headers and third-party code retain their own notices, including Apache-2.0 Vulkan material and MIT-licensed volk |
| Hi-res pack converter and PHRB format | [`tools/LICENSE-hires-converter`](tools/LICENSE-hires-converter): MIT; covered files are listed in [`tools/README.md`](tools/README.md#license) |
| Granite runtime/util imports in paraLLEl-RDP | MIT; copyright and permission notices retained in [`util/`](mupen64plus-video-paraLLEl/parallel-rdp/util/) and [`vulkan/`](mupen64plus-video-paraLLEl/parallel-rdp/vulkan/) |
| xxHash 0.8.4 (renderer and core) | [`xxhash.LICENSE`](mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/xxhash.LICENSE) and [`xxhash.h`](mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/xxhash.h): BSD-2-Clause, Yann Collet |
| Vulkan-Headers | [`vulkan-headers/LICENSE.txt`](mupen64plus-video-paraLLEl/parallel-rdp/vulkan-headers/LICENSE.txt): Apache-2.0 in these pinned headers, with per-file notices retained |
| volk | MIT, Arseny Kapoulkine; full notice in [`volk.h`](mupen64plus-video-paraLLEl/parallel-rdp/volk/volk.h) |
| libretro-common and libretro API | Primarily MIT, with per-file declarations in [`libretro-common/`](libretro-common/); the [`libretro.h`](libretro-common/include/libretro.h) API header is MIT |
| libco | Public domain, as declared in [`libco.c`](libretro-common/libco/libco.c) and its implementation files |
| zlib (system library, linked for PHRB decompression) | zlib license; not vendored. The unused compatibility header [`libretro-common/include/compat/zlib.h`](libretro-common/include/compat/zlib.h) carries the notice |
| Mupen64Plus bundled MD5 and CIC helpers | zlib-style and BSD-style terms respectively; see [`md5.c`](mupen64plus-core/src/main/md5.c) and [`n64_cic_nus_6105.c`](mupen64plus-core/src/si/n64_cic_nus_6105.c) |
| Python and Pillow (external converter dependencies) | Python/PSF terms and Pillow's MIT-CMU license respectively; not vendored. Redistributed interpreters, Pillow builds and their codecs retain their own notices |

The fork lineage is
[libretro/parallel-n64](https://github.com/libretro/parallel-n64) followed by
the [Parallel Launcher edition](https://gitlab.com/parallel-launcher/parallel-n64)
and this renderer-focused fork.

This table is a navigation aid, not a complete software-bill-of-materials.
Files may carry narrower or different headers than their containing directory.
Resolve per-file provenance before making a tree-wide licensing claim or
redistributing a binary.

The [September 29 component provenance record](docs/COMPONENT_PROVENANCE.md)
identifies imports, removed notices, byte matches and unresolved exceptions.
Notice restoration preserves existing upstream declarations. The release split
does not replace those declarations or settle binary license compatibility for
every optional build, including Apache-2.0 material.

## Retained build payloads

Generated shader source is tracked in `slangmosh.hpp`; its size alone does not
make it a game asset. ROMs, texture packs, save states and runtime captures are
operator-supplied inputs and are not part of the source-only build.
