#!/usr/bin/env python3
"""Turn Thar0's N64-CPU-Tests into ROMs that report like Dillon's.

Each upstream file holds a program, the memory it starts from and the memory a
console ended with (a few thousand random operands per instruction, all 64 bits
of each register). The ROM made here loads the three parts, calls the program,
compares the result and leaves -1 in r30, or 1 + the index of the first word
that differs. The boot code is ours and does not set up RDRAM, so the ROMs run
in an emulator but not on a console.

The data is CC-BY-SA 4.0 and is fetched from the pinned commit, not kept here.
"""

from __future__ import annotations

import argparse
import struct
import urllib.request
from pathlib import Path

COMMIT = "fca9f40600f3bad680235b55d5a6ada486094418"
SOURCE = f"https://raw.githubusercontent.com/Thar0/N64-CPU-Tests/{COMMIT}/"
NAMES = ("addu ddiv ddivu div divu dmult dmultu dsll dsll32 dsllv dsra dsra32 dsrav dsrl dsrl32 dsrlv ldl ldr link lui "
         "lwl lwr mult multu sll sllv sra srav srl srlv").split()
EXPECTED = 0x80100000   # where the console's result is loaded; no test uses it
PARTS = 0x1000          # ROM offset of the first part, behind the boot code

ZERO, T0, T1, T2, T3, T4, T9, SP, S8, RA = 0, 8, 9, 10, 11, 12, 25, 29, 30, 31


def i_type(op: int, rs: int, rt: int, imm: int) -> int:
    return op << 26 | rs << 21 | rt << 16 | imm & 0xFFFF


def load(reg: int, value: int) -> list[int]:
    return [i_type(0x0F, 0, reg, value >> 16), i_type(0x0D, reg, reg, value)]   # lui, ori


def copy(ram: int, rom: int, size: int) -> list[int]:
    """A PI DMA of SIZE bytes to RAM, waited for."""
    store = [word for offset, value in ((0x00, ram & 0x1FFFFFFF), (0x04, 0x10000000 | rom), (0x0C, size - 1))
             for word in [*load(T1, value), i_type(0x2B, T0, T1, offset)]]                          # sw t1, offset(t0)
    return store + [i_type(0x23, T0, T1, 0x10), i_type(0x0C, T1, T1, 3), i_type(0x05, T1, 0, -3), 0]   # lw, andi, bnez, nop


def rom(data: bytes) -> bytes:
    code_at, code_size, start_at, end_at, size, code_ram, data_ram, _ = struct.unpack(">8I", data[:32])
    image, parts = bytearray(PARTS), []
    for offset, length in ((code_at, code_size), (start_at, size), (end_at, size)):
        parts.append(len(image))
        image += data[offset:offset + length]
        image += bytes(-len(image) % 16)
    boot = [
        *load(T0, 0xA4600000),
        *copy(code_ram, parts[0], (code_size + 1) & ~1), *copy(data_ram, parts[1], size), *copy(EXPECTED, parts[2], size),
        *load(SP, 0x803FFFF0), *load(T9, code_ram), T9 << 21 | RA << 11 | 0x09, 0,                   # jalr t9
        *load(T0, data_ram), *load(T1, EXPECTED), *load(T2, data_ram + size),
        i_type(0x23, T0, T3, 0), i_type(0x23, T1, T4, 0),                                            # lw, lw
        i_type(0x05, T3, T4, 7), i_type(0x09, T0, T0, 4),                                            # bne -> differs
        i_type(0x05, T0, T2, -5), i_type(0x09, T1, T1, 4),                                           # bne -> next word
        i_type(0x09, 0, S8, -1), i_type(0x04, 0, 0, -1), 0,                                          # passed: r30 = -1
        0,
        *load(T2, data_ram), T0 << 21 | T2 << 16 | S8 << 11 | 0x23, S8 << 16 | S8 << 11 | 2 << 6 | 2,   # differs: subu, srl
        i_type(0x04, 0, 0, -1), 0,
    ]
    header = struct.pack(">4I", 0x80371240, 0x0000000F, 0x80000400, 0x00001449)
    image[:0x10] = header
    image[0x20:0x34] = b"THAR0 CPU TEST".ljust(20)
    image[0x40:0x40 + 4 * len(boot)] = struct.pack(f">{len(boot)}I", *boot)
    return bytes(image) + bytes(-len(image) % 0x100000)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--source", type=Path, help="a checkout of the upstream repository (default: download)")
    parser.add_argument("--dest", type=Path, required=True)
    args = parser.parse_args()
    args.dest.mkdir(parents=True, exist_ok=True)
    for name in NAMES:
        file = f"{name}_data.bin"
        data = (args.source / file).read_bytes() if args.source else urllib.request.urlopen(SOURCE + file).read()
        (args.dest / f"{name}.z64").write_bytes(rom(data))


if __name__ == "__main__":
    main()
