# Release Checklist

The Makefile builds three platforms: `unix` (the default on Linux; x86-64 is
the tested configuration), `osx` and `win` (MinGW, for example
`make platform=win64`). Android builds with `ndk-build` from `jni/`. There is
no separate release mode; `DEBUG=0` is the default.

paraLLEl-RSP is in every default x86-64 Linux build (`HAVE_PARALLEL_RSP`
resolves to 1 there) and in any build with `HAVE_PARALLEL_RSP=1`. The
Mupen64Plus sources in this tree are licensed "GPLv2 or any later version", so
GPLv3 is always allowed. Publish such a binary
under GPLv3, the safe choice while [LICENSES.md](../LICENSES.md) leaves the
binary compatibility of its Apache-2.0 material unsettled, and add the
paraLLEl-RSP license to its `licenses/` directory. A binary built without it
stays GPLv2. All three platforms contain the CPU recompiler and with it asmjit;
`package.py` refuses a core that lacks them.

[`tools/release/build.sh`](../tools/release/build.sh) builds a platform as it
ships and [`package.py`](../tools/release/package.py) packs it; CI runs both on
every push. The manual **Draft release** workflow
(`.github/workflows/release.yml`) builds and tests a revision and creates a
draft release with the archives, their checksums and
[`NOTES.md`](../tools/release/NOTES.md). It never publishes: the owner reviews
the draft and publishes it by hand.

Every published core archive contains, next to the core binary:

- `LICENSE` (GPLv2, the combined core; GPLv3 text as well when paraLLEl-RSP is
  included) and `LICENSES.md`;
- a `licenses/` directory with the license text of every component compiled
  into that binary: paraLLEl-RDP (MIT), the Vulkan headers (Apache-2.0,
  with their notices), volk (MIT), xxHash (BSD-2-Clause), CXD4 RSP
  (CC0), libretro-common, asmjit (Zlib), and, for Windows, the statically
  linked zlib, mingw-w64 and GCC runtimes;
- a pointer to the exact source revision (GPLv2 section 3).

The hi-res renderer and the pack converter are also published separately under
MIT ([MIT components](MIT_COMPONENTS.md), [converter](../tools/README.md#license)).
