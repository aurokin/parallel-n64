"""The accurate-timing core option as the frontend sees it (libretro/libretro.c).

The option must stay off by default, state its cost in its label, and be read
only at content load, through the resolver that emu.unit.accurate_timing_option
tests (main/device_time.h). A frontend lists a v0 option's values in the
order declared and uses the first as the default.
"""
import re
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
SOURCE = (REPO / "libretro" / "libretro.c").read_text()
KEY = "parallel-n64-accurate-timing"


def function_body(name: str) -> str:
    """The text of a C function from its signature line to its closing brace at column 0."""
    match = re.search(rf"^[^\n;]*\b{name}\(void\)\n\{{\n(.*?)^\}}", SOURCE, re.S | re.M)
    if not match:
        raise AssertionError(f"{name} not found in libretro.c")
    return match.group(1)


def function_body_args(name: str) -> str:
    """The text of a static C function taking arguments, to its closing brace at column 0."""
    match = re.search(rf"^static [^\n;]*\b{name}\([^)]+\)\n\{{\n(.*?)^\}}", SOURCE, re.S | re.M)
    if not match:
        raise AssertionError(f"{name} not found in libretro.c")
    return match.group(1)


class AccurateTimingOptionContract(unittest.TestCase):
    def declaration(self) -> tuple[str, list[str]]:
        # The option table is at file scope (the core logs its option set from it).
        table = SOURCE.split("core_option_definitions[] = {", 1)[1].split("\n};", 1)[0]
        match = re.search(rf'\{{\s*"{KEY}",\s*"([^"]*)"\s*\}}', table)
        self.assertIsNotNone(match, f"{KEY} is not declared in core_option_definitions")
        label, sep, values = match.group(1).partition("; ")
        self.assertTrue(sep, "a v0 option is 'Label; value|value'")
        self.assertNotIn(";", label, "a ';' in the label would cut it short in the frontend")
        return label, values.split("|")

    def test_off_by_default(self):
        _, values = self.declaration()
        self.assertEqual(values, ["disabled", "enabled"])

    def test_label_states_restart_and_cost(self):
        label, _ = self.declaration()
        self.assertIn("restart", label)
        # A range, not one figure: the same core reads differently from day to
        # day. Frontends truncate long labels, so the average, the worst title
        # and the host class live in ADR-0026, not here.
        self.assertRegex(label, r"about \d\.\d-\d\.\dx slower")
        self.assertLessEqual(len(label), 60, label)

    def test_read_once_at_content_load_through_the_resolver(self):
        self.assertEqual(SOURCE.count(f'"{KEY}"'), 2, "declared once and read once")
        apply = function_body("apply_machine_time_switches")
        self.assertIn(f'"{KEY}"', apply)
        self.assertIn("accurate_timing_switches(accurate_timing_enabled(", apply)
        self.assertIn("machine_time_apply(&g_dev, &sw)", apply)
        # A load under the other setting is reported, not silent (main/savestates.c).
        self.assertIn("savestate_warning = log_savestate_warning;", apply)
        self.assertIn("RETRO_LOG_WARN", function_body_args("log_savestate_warning"))
        load = re.search(r"^bool retro_load_game\(.*?^\}", SOURCE, re.S | re.M).group(0)
        self.assertIn("apply_machine_time_switches();", load)


if __name__ == "__main__":
    unittest.main()
