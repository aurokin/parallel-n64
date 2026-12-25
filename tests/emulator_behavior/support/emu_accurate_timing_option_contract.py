"""The accurate-timing core option as the frontend sees it (libretro/core_options.h).

The option must stay off by default, state its cost and what it covers, and be
read only at content load, through the resolver that
emu.unit.accurate_timing_option tests (main/device_time.h).
"""
import re
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
SOURCE = (REPO / "libretro" / "libretro.c").read_text()
TABLE = (REPO / "libretro" / "core_options.h").read_text()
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
    def declaration(self) -> str:
        entry = re.search(rf'^   \{{\n      "{KEY}",\n(.*?)^   \}},$', TABLE, re.S | re.M)
        self.assertIsNotNone(entry, f"{KEY} is not declared in core_options.h")
        return re.sub(r'"\s*\n\s*"', "", entry.group(1))  # adjacent literals

    def test_off_by_default_and_named_as_a_choice_of_speed(self):
        entry = self.declaration()
        self.assertEqual(re.findall(r'\{ "([^"]*)", "([^"]*)" \}', entry),
                         [("disabled", "Full speed"), ("enabled", "N64 speed")])
        self.assertRegex(entry, r'\},\n      "disabled"\n$')

    def test_text_states_restart_cost_and_coverage(self):
        entry = self.declaration()
        self.assertIn("(Restart)", entry.splitlines()[0])
        # A round figure: it differs by title and host. ADR-0026 has the numbers.
        self.assertIn("about twice the CPU work", entry)
        self.assertIn("Heavy games may drop frames on slower devices.", entry)
        self.assertIn("Not everything is timed yet", entry)
        # A frontend without v2 shows raw values, so its label carries both.
        self.assertIn('return "N64 speed (restart, about twice the CPU work)";', TABLE)

    def test_read_once_at_content_load_through_the_resolver(self):
        self.assertEqual(SOURCE.count(f'"{KEY}"'), 1, "read once")
        apply = function_body("apply_machine_time_switches")
        self.assertIn(f'"{KEY}"', apply)
        self.assertIn("accurate_timing_switches(accurate_timing_enabled(", apply)
        self.assertIn("machine_time_apply(&g_dev, &sw)", apply)
        # It decides the size of a state, so it belongs to content load as well.
        self.assertLess(apply.index("machine_time_apply("), apply.index("machine_time_full_speed(&g_dev, ROM_PARAMS.full_speed_rdp_time)"))
        self.assertLess(apply.index("machine_time_full_speed("), apply.index("if (!log_cb)"))
        # A load under the other setting is reported, not silent (main/savestates.c).
        self.assertIn("savestate_warning = report_savestate_warning;", apply)
        self.assertIn("RETRO_LOG_WARN", function_body_args("report_savestate_warning"))
        self.assertIn("show_warning(player);", function_body_args("report_savestate_warning"))
        load = re.search(r"^bool retro_load_game\(.*?^\}", SOURCE, re.S | re.M).group(0)
        # What the option resolves to also decides the CPU cost model.
        self.assertIn("apply_cpu_time_switch(apply_machine_time_switches());", load)

    def test_full_speed_runs_without_the_rdram_guard(self):
        # emu.unit.rdram_guard tests the rule; here, that content load uses it and nothing else turns the guard on.
        load = re.search(r"^bool retro_load_game\(.*?^\}", SOURCE, re.S | re.M).group(0)
        self.assertIn("const bool on = rdram_guard_for_session(g_dev.sp.timeslice, "
                      'getenv("PARALLEL_N64_RDRAM_GUARD"));', load)
        self.assertLess(load.index("apply_machine_time_switches()"), load.index("rdram_guard_for_session("))
        self.assertEqual(re.findall(r"rdram_guard_set_enabled\((.*?)\);", SOURCE), ["on", "0"])
        self.assertIn('on && !g_dev.sp.timeslice ? " (development switch)" : ""', load)


if __name__ == "__main__":
    unittest.main()
