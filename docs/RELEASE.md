# Release Checklist

The Makefile builds three platforms: `unix` (the default on Linux; x86-64 is
the tested configuration), `osx` and `win` (MinGW, for example
`make platform=win64`). Android builds with `ndk-build` from `jni/`. There is
no separate release mode; `DEBUG=0` is the default.

paraLLEl-RSP, which bundles GNU Lightning (LGPLv3 or later), is in every
default x86-64 Linux build (`HAVE_PARALLEL_RSP` resolves to 1 there) and in any
build with `HAVE_PARALLEL_RSP=1`. The Mupen64Plus sources in this tree are licensed "GPLv2 or any later
version", so such a binary is a GPLv3 combination: publish it under GPLv3, and
add Lightning's `COPYING` and `COPYING.LESSER` and the paraLLEl-RSP license to
its `licenses/` directory. A binary built without it stays GPLv2.

Every published core archive contains, next to the core binary:

- `LICENSE` (GPLv2, the combined core; GPLv3 text as well when paraLLEl-RSP is
  included) and `LICENSES.md`;
- a `licenses/` directory with the license text of every component compiled
  into that binary: paraLLEl-RDP (MIT), the Vulkan headers (Apache-2.0,
  with their notices), volk (MIT), xxHash (BSD-2-Clause), CXD4 RSP
  (CC0), libretro-common, and zlib when it is linked statically;
- a pointer to the exact source revision (GPLv2 section 3).

The hi-res renderer and the pack converter are also published separately under
MIT ([MIT components](MIT_COMPONENTS.md), [converter](../tools/README.md#license)).
