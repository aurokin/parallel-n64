#!/usr/bin/env python3
"""The compiled RDP shaders need no more of a graphics driver than the core checks.

Reads the SPIR-V in slangmosh.hpp: every capability a module declares must be
one that Vulkan 1.1 guarantees, one that rdp_device_capability_policy.hpp
requires, or one the renderer asks for before it picks that module.
"""
from pathlib import Path
import re
import sys
import unittest

ROOT = Path(sys.argv.pop(1)) if len(sys.argv) > 1 else Path(__file__).resolve().parents[3]
RDP = ROOT / "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
MAGIC = 0x07230203
GUARANTEED = {1: "Shader", 46: "SampledBuffer"}
REQUIRED = {4433: "StorageBuffer16BitAccess", 4448: "StorageBuffer8BitAccess"}
CHECKED_BEFORE_USE = {
    22: "Int16", 39: "Int8",  # SMALL_TYPES
    61: "GroupNonUniform", 62: "GroupNonUniformVote", 63: "GroupNonUniformArithmetic", 64: "GroupNonUniformBallot",  # SUBGROUP
    5301: "ShaderNonUniform", 5302: "RuntimeDescriptorArray", 5307: "SampledImageArrayNonUniformIndexing",  # replacements
}


def modules():
    """(capabilities, storage buffers) of each module in the bank."""
    text = (RDP / "shaders/slangmosh.hpp").read_text()
    bank = text[text.index("spirv_bank[]"):]
    words = [int(word, 16) for word in re.findall(r"0x([0-9a-f]+)u", bank[:bank.index("};")])]
    starts = [i for i, word in enumerate(words) if word == MAGIC] + [len(words)]
    for start, end in zip(starts, starts[1:]):
        capabilities, blocks, pointers, variables = set(), set(), {}, {}
        sets, bindings = {}, {}
        at = start + 5
        while at < end:
            size, op = words[at] >> 16, words[at] & 0xffff
            args = words[at + 1:at + size]
            if op == 17:  # OpCapability
                capabilities.add(args[0])
            elif op == 71 and args[1] == 3:  # OpDecorate BufferBlock
                blocks.add(args[0])
            elif op == 71 and args[1] == 33:  # OpDecorate Binding
                bindings[args[0]] = args[2]
            elif op == 71 and args[1] == 34:  # OpDecorate DescriptorSet
                sets[args[0]] = args[2]
            elif op == 32:  # OpTypePointer
                pointers[args[0]] = (args[1], args[2])
            elif op == 59:  # OpVariable
                variables[args[1]] = args[0]
            at += size
        buffers = set()  # by binding: one may be declared in 8, 16 and 32 bits
        for variable in bindings.keys() & variables.keys():
            storage, kind = pointers[variables[variable]]
            if storage == 12 or (storage == 2 and kind in blocks):
                buffers.add((sets[variable], bindings[variable]))
        yield capabilities, len(buffers)


class ShaderRequirements(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.modules = list(modules())

    def test_capabilities(self):
        self.assertGreater(len(self.modules), 30)
        known = GUARANTEED | REQUIRED | CHECKED_BEFORE_USE
        self.assertEqual(set().union(*(c for c, _ in self.modules)) - known.keys(), set())
        for capability in REQUIRED:
            self.assertTrue(any(capability in c for c, _ in self.modules), REQUIRED[capability])

    def test_storage_buffers(self):
        policy = (RDP / "rdp_device_capability_policy.hpp").read_text()
        required = int(re.search(r"RequiredStageStorageBuffers = (\d+);", policy)[1])
        counts = sorted({buffers for _, buffers in self.modules})
        # Above it only the ubershader, which PARALLEL_RDP_UBERSHADER turns on:
        # one module for each combination of subgroups and small types.
        self.assertIn(required, counts)
        self.assertEqual([c for c in counts if c > required], [20])
        self.assertEqual(sum(buffers == 20 for _, buffers in self.modules), 4)


if __name__ == "__main__":
    unittest.main()
