# asmjit

The machine-code emitter for the generated-code engines (the RSP vector JIT
and the CPU block JIT).

| | |
|---|---|
| Upstream | https://github.com/asmjit/asmjit |
| Commit | `c5e044a02494a0f01c2399940b7cd50e59880d67` (2026-11-25), library version 1.25.0 |
| Licence | Zlib ([LICENSE.md](LICENSE.md)) |

## What is here

`asmjit/` is upstream's `asmjit/` directory, unmodified, without:

- the unit tests (`*_test.cpp`) and their private headers
  (`core/api_build_test_p.h`, `core/assembler_test_p.h`,
  `core/compiler_test_p.h`);
- `asmjit.natvis`.

Upstream's `asmjit-testing/`, `db/`, `tools/` and CMake files are not
imported.

## Building

- [`asmjit.mk`](asmjit.mk) for the Makefile, [`asmjit.cmake`](asmjit.cmake)
  for the unit tests. Both build one static configuration:
  `ASMJIT_STATIC` and `ASMJIT_NO_FOREIGN` (only the backend of the target
  architecture is compiled).
- asmjit needs C++20. Its sources, and every source file that includes an
  asmjit header, are compiled with `-std=c++20`; the rest of the tree keeps
  its own standard.
- Compile asmjit with the same RTTI setting as the files that derive from
  its classes (`ErrorHandler`, `Logger`). Both fragments use the compiler
  default.

## Updating

Replace `asmjit/` with upstream's directory at the new commit, delete the
files listed above, update the commit in this file, and run the unit suite.
Do not edit files under `asmjit/`; a local change is recorded here with its
reason.
