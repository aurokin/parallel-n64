#!/usr/bin/env python3
"""Pack one built core into the archive a release publishes (docs/RELEASE.md).

The archive holds the core, its RetroArch info file, how to install it, LICENSE-GPLv3 (the binary's
license), LICENSE (the GPLv2 its sources refer to), LICENSES.md, the license
text of every component compiled into that binary, and SOURCE.txt with the
exact revision. It is reproducible: the same inputs give the same bytes.

  package.py --platform linux-x86_64 --core paralleish_libretro.so --version v0.3.0 --out dist
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
REPOSITORY = "https://github.com/aurokin/parallel-n64"
RDP = "mupen64plus-video-paraLLEl/parallel-rdp"

# Platforms whose default build includes paraLLEl-RSP (Makefile, HAVE_PARALLEL_RSP=auto).
WITH_PARALLEL_RSP = {"linux-x86_64"}
PARALLEL_RSP_MARK = b"Starting RSP: paraLLEl-RSP"
PLATFORMS = {"linux-x86_64": "so", "linux-aarch64": "so", "windows-x86_64": "dll"}

# Archive name under licenses/ -> file that is itself the license text.
LICENSE_FILES = {
    "mupen64plus-core.txt": "mupen64plus-core/LICENSES",
    "paraLLEl-RDP.txt": f"{RDP}/LICENSE",
    "vulkan-headers.txt": f"{RDP}/vulkan-headers/LICENSE.txt",
    "xxHash.txt": f"{RDP}/parallel-rdp/xxhash.LICENSE",
    "cxd4-rsp.txt": "mupen64plus-rsp-cxd4/COPYING",
    "asmjit.md": "third_party/asmjit/LICENSE.md",
}
PARALLEL_RSP_FILES = {
    "paraLLEl-RSP.txt": "mupen64plus-rsp-paraLLEl/LICENSE",
    "paraLLEl-RSP-MIT.txt": "mupen64plus-rsp-paraLLEl/LICENSE.MIT",
    "CEN64.txt": "mupen64plus-rsp-paraLLEl/LICENSE.CEN64",
}
# Components whose notice exists only as a comment in the source: (file, first
# words of the comment that holds it).
LICENSE_COMMENTS = {
    "granite.txt": (f"{RDP}/util/logging.hpp", "Copyright (c) 2017-2023 Hans-Kristian Arntzen"),
    "volk.txt": (f"{RDP}/volk/volk.h", "Copyright (c) 2018-2023 Arseny Kapoulkine"),
    "libretro-common.txt": ("libretro-common/include/libretro.h", "Copyright (C) 2010-2018 The RetroArch team"),
    "md5.txt": ("mupen64plus-core/src/main/md5.c", "Copyright (C) 1999, 2000, 2002 Aladdin Enterprises"),
    "n64-cic-nus-6105.txt": ("mupen64plus-core/src/si/n64_cic_nus_6105.c", "Copyright 2011 X-Scale"),
}
# CXD4's vector unit is written for SSE2 and reaches NEON through sse2neon.
AARCH64_COMMENTS = {
    "sse2neon.txt": ("mupen64plus-rsp-cxd4/sse2neon/SSE2NEON.h", "sse2neon is freely redistributable under the MIT"),
}
# Libraries the MinGW link puts into the DLL, from the build host's packages.
WINDOWS_STATIC = {
    "zlib.txt": "/usr/share/doc/libz-mingw-w64-dev/copyright",
    "mingw-w64-runtime.txt": "/usr/share/doc/mingw-w64-x86-64-dev/copyright",
    "gcc-runtime.txt": "/usr/share/doc/gcc-mingw-w64-x86-64-posix-runtime/copyright",
}


def comment_starting(path: str, start: str) -> str:
    """The C comment of path that begins with start, without its comment marks."""
    for chunk in (ROOT / path).read_text(encoding="utf-8", errors="replace").split("/*")[1:]:
        lines = [line.strip().removeprefix("*").rstrip() for line in chunk.split("*/")[0].splitlines()]
        text = "\n".join(line[1:] if line.startswith(" ") else line for line in lines).strip()
        if text.startswith(start):
            return text + "\n"
    raise SystemExit(f"package.py: {path} has no comment starting {start!r}")


def license_texts(platform: str) -> dict[str, bytes]:
    files = dict(LICENSE_FILES)
    if platform in WITH_PARALLEL_RSP:
        files |= PARALLEL_RSP_FILES
    texts = {name: (ROOT / path).read_bytes() for name, path in files.items()}
    comments = LICENSE_COMMENTS | (AARCH64_COMMENTS if platform.endswith("-aarch64") else {})
    texts |= {name: comment_starting(*where).encode() for name, where in comments.items()}
    if platform.startswith("windows-"):
        for name, path in WINDOWS_STATIC.items():
            if not Path(path).is_file():
                raise SystemExit(f"package.py: {path} is missing; package on the host that built the DLL")
            texts[name] = Path(path).read_bytes()
    return texts


def source_text(platform: str, commit: str, version: str, release: bool) -> str:
    build = "PARALLEISH_RELEASE=1 " if release else ""
    return (f"ParaLLEish {version}, {platform}\n\n"
            "This core is distributed under the GNU GPL version 3 (LICENSE-GPLv3).\n"
            "The Mupen64Plus sources in it are GPL version 2 or any later version\n"
            "(LICENSE); LICENSES.md lists every component.\n\n"
            f"The complete source of this exact binary is revision\n{commit}\nof {REPOSITORY}\n\n"
            f"  {REPOSITORY}/archive/{commit}.tar.gz\n\n"
            f"Build it with: {build}tools/release/build.sh {platform}\n")


def source_version() -> str:
    """The version in libretro/core_version.h. The core reports it, with "-dev" unless it is a release, and its commit."""
    match = re.search(r'^#define PARALLEISH_VERSION "([^"]+)"$', (ROOT / "libretro/core_version.h").read_text(), re.M)
    if not match:
        raise SystemExit("package.py: libretro/core_version.h does not define PARALLEISH_VERSION")
    return match[1]


def git(*args: str) -> str:
    return subprocess.run(["git", "-C", str(ROOT), *args], check=True, stdout=subprocess.PIPE, text=True).stdout.strip()


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--platform", choices=PLATFORMS, required=True)
    p.add_argument("--core", type=Path, required=True)
    p.add_argument("--version", required=True, help="the release tag, or dev-NAME for a build that is no release")
    p.add_argument("--out", type=Path, required=True)
    args = p.parse_args()

    version = source_version()
    release = args.version == f"v{version}"
    if not release and not args.version.startswith("dev-"):
        raise SystemExit(f"package.py: this source is v{version} (libretro/core_version.h), not {args.version}")
    if not release:
        version += "-dev"
    commit = git("rev-parse", "HEAD")
    if git("status", "--porcelain", "--untracked-files=no"):
        raise SystemExit("package.py: tracked files are modified, so no revision is this binary's source")
    core = args.core.read_bytes()
    if f"\0{version} {commit[:8]}\0".encode() not in core:
        raise SystemExit(f"package.py: {args.core} does not report version {version} {commit[:8]}")
    # The CPU recompiler brings asmjit in. A build that misses it still runs, but slowly.
    if b"asmjit" not in core:
        raise SystemExit(f"package.py: {args.core} was built without the CPU recompiler")
    # paraLLEl-RSP's own license files are packed exactly when it is in the binary.
    if (PARALLEL_RSP_MARK in core) != (args.platform in WITH_PARALLEL_RSP):
        raise SystemExit(f"package.py: {args.core} does not have the RSPs {args.platform} is packaged with")

    members = {
        f"paralleish_libretro.{PLATFORMS[args.platform]}": core,
        "paralleish_libretro.info": (HERE / "paralleish_libretro.info").read_bytes()
        + f'display_version = "{version}"\n'.encode(),
        "INSTALL.md": (HERE / "INSTALL.md").read_bytes(),
        "LICENSE": (ROOT / "LICENSE").read_bytes(),
        "LICENSE-GPLv3": (HERE / "GPL-3.0.txt").read_bytes(),
        "LICENSES.md": (ROOT / "LICENSES.md").read_bytes(),
        "SOURCE.txt": source_text(args.platform, commit, args.version, release).encode(),
    }
    members |= {f"licenses/{name}": text for name, text in license_texts(args.platform).items()}

    folder = f"paralleish-{args.version}-{args.platform}"
    args.out.mkdir(parents=True, exist_ok=True)
    archive = args.out / f"{folder}.zip"
    with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as out:
        for name in sorted(members):
            info = zipfile.ZipInfo(f"{folder}/{name}")  # the fixed 1980 date
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            out.writestr(info, members[name])
    print(archive)


if __name__ == "__main__":
    sys.exit(main())
