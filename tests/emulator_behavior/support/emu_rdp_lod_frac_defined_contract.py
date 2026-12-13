"""Check that the RDP shaders never leave LOD_FRACTION uninitialised.

The rasterizer computes `lod_frac` only when RASTERIZATION_USES_LOD_BIT is
set. In 1-cycle mode without TEX_LOD_EN the bit is clear, but the combiner can
still select LOD_FRACTION (krom_rdp's Cycle1TextureRectangle ROMs do). GLSL
leaves an uninitialised local undefined, so the output then depended on the
driver. The renderer defines it as 0 in that case; see shading.h.

This is a source check: there is no display-free way to run the shaders here.
It proves every function-local `lod_frac` in the shader sources has an
initialiser and that the rasterizer's is 0. It does not prove the committed
shader bank (slangmosh.hpp) was regenerated from these sources, nor what the
hardware returns.
"""
from pathlib import Path
import re
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]
SHADERS = REPO / "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/shaders"
SHADER_SUFFIXES = {".h", ".comp", ".frag", ".vert"}

COMMENT = re.compile(r"//[^\n]*|/\*.*?\*/", re.S)
# A declaration statement of lod_frac, with or without an initialiser. Function
# parameters (`out i16 lod_frac,`) end in `,` or `)` and do not match.
DECLARATION = re.compile(r"\bi16\s+lod_frac\s*(=\s*(?P<init>[^;]+))?;")


def strip_comments(text):
    # Keep newlines so offsets still map to the right line.
    return COMMENT.sub(lambda m: re.sub(r"[^\n]", " ", m.group(0)), text)


def brace_scopes(text):
    """Map each `{` offset to its matching `}` and whether it opens a function body.

    A brace opens a function body when it is at file scope and the code before
    it ends with `)`. Struct bodies and nested blocks are not function bodies.
    """
    scopes = []
    stack = []
    for index, char in enumerate(text):
        if char == "{":
            head = text[:index].rstrip()
            is_function = not stack and head.endswith(")")
            stack.append((index, is_function))
        elif char == "}":
            start, is_function = stack.pop()
            scopes.append((start, index, is_function))
    if stack:
        raise AssertionError("unbalanced braces")
    return scopes


def local_declarations(path):
    """Yield (line, initialiser or None) for each function-local lod_frac declaration."""
    text = strip_comments(path.read_text())
    functions = [(start, end) for start, end, is_function in brace_scopes(text) if is_function]
    for match in DECLARATION.finditer(text):
        if any(start < match.start() < end for start, end in functions):
            line = text.count("\n", 0, match.start()) + 1
            init = match.group("init")
            yield line, init.strip() if init else None


class LodFracDefinedTest(unittest.TestCase):
    def test_every_local_lod_frac_is_initialised(self):
        found = []
        for path in sorted(SHADERS.iterdir()):
            if path.suffix not in SHADER_SUFFIXES:
                continue
            for line, init in local_declarations(path):
                found.append(f"{path.name}:{line}")
                self.assertIsNotNone(
                    init, f"{path.name}:{line}: lod_frac is declared without a value; "
                          "the combiner can read it when the LOD is not computed")
        # The rasterizer's declaration must be found, or this test checks nothing.
        self.assertTrue(any(name.startswith("shading.h:") for name in found), found)

    def test_rasterizer_lod_frac_defaults_to_zero(self):
        inits = [init for _, init in local_declarations(SHADERS / "shading.h")]
        self.assertEqual(len(inits), 1, inits)
        self.assertIsNotNone(inits[0])
        self.assertRegex(inits[0], r"^i16\(\s*0\s*\)$")

    def test_struct_members_and_parameters_are_not_declarations(self):
        source = (
            "struct CombinerInputs\n{\n\ti16 lod_frac;\n};\n"
            "void f(out i16 lod_frac, int x)\n{\n\tlod_frac = i16(0);\n}\n"
            "void g()\n{\n\ti16 lod_frac;\n\tif (true)\n\t{\n\t\ti16 lod_frac = i16(1);\n\t}\n}\n"
        )
        path = Path(self._tmp_shader(source))
        self.assertEqual(list(local_declarations(path)), [(11, None), (14, "i16(1)")])

    def _tmp_shader(self, source):
        handle = tempfile.NamedTemporaryFile("w", suffix=".h", delete=False)
        self.addCleanup(Path(handle.name).unlink)
        with handle:
            handle.write(source)
        return handle.name


if __name__ == "__main__":
    unittest.main()
