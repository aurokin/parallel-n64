"""Which platforms get which default CPU engine (ADR-0032).

The core's Makefile sets BJIT_NATIVE_BACKEND where it builds a block JIT
backend that generates code, and that flag makes the block JIT the default
unless new_dynarec is built too (AArch64 Linux; r4300/bjit/bjit.h). The flag must follow the backend: a platform that builds
bjit_none.c runs block JIT blocks through the interpreter and keeps its old
default. emu_unit_cpu_core_default_test is built once per flag set below
(native, native_dynarec, dynarec, none); this checks that each platform gets
the set its variant stands for. Evaluates the Makefile only (make print-VAR); builds
nothing.
"""
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[3]

# platform, ARCH -> the unit test variant whose flags that build has
PLATFORMS = {
    ("unix", "x86_64"): "native",
    ("win", "x86_64"): "native",
    ("win64", "x86_64"): "native",  # tools/release/build.sh
    ("unix", "aarch64"): "native_dynarec",
    ("unix", "armv7"): "dynarec",
    ("unix", "i686"): "none",
}
VARIANT_FLAGS = {
    "native": {"BJIT_NATIVE_BACKEND", "DYNAREC"},
    "native_dynarec": {"BJIT_NATIVE_BACKEND", "DYNAREC", "NEW_DYNAREC=4"},
    "dynarec": {"DYNAREC"},
    "none": set(),
}


def make_var(name, platform, arch):
    out = subprocess.run(["make", "-s", "-C", str(ROOT), f"print-{name}",
                          f"platform={platform}", f"ARCH={arch}"],
                         check=True, capture_output=True, text=True).stdout
    prefix = f"{name}="
    lines = [line for line in out.splitlines() if line.startswith(prefix)]
    assert len(lines) == 1, out
    return lines[0][len(prefix):].split()


def main():
    for (platform, arch), variant in PLATFORMS.items():
        where = f"{platform}/{arch}"
        cflags = set(make_var("CFLAGS", platform, arch))
        cxxflags = set(make_var("CXXFLAGS", platform, arch))
        sources = make_var("SOURCES_CXX", platform, arch) + make_var("SOURCES_C", platform, arch)
        backends = {Path(s).name for s in sources if Path(s).name.startswith("bjit_")} - {"bjit.c"}
        assert len(backends) == 1, (where, backends)
        native = backends != {"bjit_none.c"}
        flags = {flag[2:] for flag in cflags if flag in ("-DBJIT_NATIVE_BACKEND", "-DDYNAREC", "-DNEW_DYNAREC=4")}
        assert ("-DBJIT_NATIVE_BACKEND" in cflags) == native, (where, backends)
        assert ("-DBJIT_NATIVE_BACKEND" in cxxflags) == native, (where, backends)
        assert flags == VARIANT_FLAGS[variant], (where, flags, variant)
        print(f"{where}: {backends.pop()}, {variant}")


if __name__ == "__main__":
    main()
