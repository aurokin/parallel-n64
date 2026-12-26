# Release Checklist

The Makefile builds three platforms: `unix` (the default on Linux; x86-64 is
the tested configuration), `osx` and `win` (MinGW, for example
`make platform=win64`). Android builds with `ndk-build` from `jni/`; CI builds
it and runs the CPU tests built with the NDK, but it is not released. There is
no separate release mode; `DEBUG=0` is the default.

Publish every binary under GPLv3. The Mupen64Plus sources are "GPLv2 or any
later version", and GPLv3, unlike GPLv2, can be combined with the Apache-2.0
Vulkan headers ([LICENSES.md](../LICENSES.md)). A new source file limited to
GPLv2 must not go into the core.

paraLLEl-RSP is in every default x86-64 Linux build (`HAVE_PARALLEL_RSP`
resolves to 1 there) and in any build with `HAVE_PARALLEL_RSP=1`; its license
and CEN64's, whose code it carries, go into the `licenses/` directory of those archives. All three platforms
contain the CPU recompiler and with it asmjit; `package.py` refuses a core that
lacks them.

[`tools/release/build.sh`](../tools/release/build.sh) builds a platform as it
ships and [`package.py`](../tools/release/package.py) packs it; CI runs both on
every push. The manual **Draft release** workflow
(`.github/workflows/release.yml`) builds and tests a revision and creates a
draft release with the archives, their checksums and
[`NOTES.md`](../tools/release/NOTES.md). It never publishes: the owner reviews
the draft and publishes it by hand.

Before any long test of a draft, start its Windows core with several games at
full and at N64 speed; Wine will do. That core has only the CXD4 RSP, which
Linux on x86-64 uses at full speed only when chosen, and CI builds the Windows
core without running a game. A 0.4.0 draft crashed there within a second of the
start while every Linux test passed.

A change to how saves are found, created or written needs the games it reaches to be
played: with a new save, through a save the game makes itself, and once more after a
restart. The sweep does not replace that. It counted Waialae Country Club as running on a
0.4.0 draft on which the game could not be played with a new save. Its pictures already
showed players without names, which was overlooked.

When you edit a draft through GitHub's API, send `tag_name` with every change. An edit
without it replaced the draft's `v0.4.0` with an `untagged-…` name; published like that,
the release would not have had its tag. Before publishing, check that the draft shows
the version as its tag, the tested commit as its target and the tested files.

The version is one line, in
[`libretro/core_version.h`](../libretro/core_version.h). The core reports it
with its commit, and the workflow's version must be the same with a `v` in
front; packaging stops otherwise. Raise it after publishing a release.
Every build reports it with `-dev` behind it, except the release workflow's,
which are made with `PARALLEISH_RELEASE=1`.

`NOTES.md` is written as changes land. Text for a change that has not landed
waits there in an HTML comment (`<!-- -->`); the release workflow refuses notes
that still have one. The 409-title results come from the automatic sweep. It calls
a title "frozen" when its last pictures are all the same, which a menu waiting for
a button also is: look at each one before naming it.

Then compare the sweep of the candidate's own core with the last release's, once at full
speed and once at N64 speed:

```sh
python3 tools/sweep/check_changes.py RESULTS/new --reference RESULTS/last-release \
  --causes causes.tsv --sheets RESULTS/changed
```

Publish only when it exits 0 at both speeds. 1 means that a changed game has no line in
`causes.tsv` yet: look at both pictures and name the commit and the run that shows it.
2 means that something was not compared, such as a game that did not run. A line holds for
the two cores it was written for, so a new candidate needs its own. Keep the release's
records, saves included: they are the reference for the next one.
[tools/sweep/README.md](../tools/sweep/README.md#games-that-changed) has the details.

`NOTES.md`, `INSTALL.md` and the README say what was tested on each platform.
Update all three when that changes.

Every published core archive contains, next to the core binary:

- `paralleish_libretro.info`, from which RetroArch takes the core's name and
  the games it plays;
- `LICENSE-GPLv3` (the binary's license), `LICENSE` (GPLv2, which the source
  files refer to) and `LICENSES.md`;
- a `licenses/` directory with the license text of every component compiled
  into that binary: paraLLEl-RDP (MIT), the Vulkan headers (Apache-2.0,
  with their notices), volk (MIT), xxHash (BSD-2-Clause), CXD4 RSP
  (CC0), libretro-common, asmjit (Zlib), for ARM sse2neon (MIT), and, for
  Windows, the statically linked zlib, mingw-w64 and GCC runtimes;
- a pointer to the exact source revision (GPLv3 section 6).

The hi-res renderer and the pack converter are also published separately under
MIT ([MIT components](MIT_COMPONENTS.md), [converter](../tools/README.md#license)).
