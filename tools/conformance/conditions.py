"""Run conditions of the conformance ROMs: a CPU engine, an RSP and a timing.

A condition is written `<engine>/<rsp>` on the default timing, e.g.
`pure_interpreter/parallel`, and `<engine>/<rsp>/accurate-timing` with the
core's accurate-timing option on (PI device time with the RSP time slice and
its stall timing, main/device_time.h). Default-timing conditions keep the form
they had before the timing axis existed, so every earlier record and
expectation still names its condition.

Known failures and expectations name conditions with patterns in which any
part may be `*`; `*` alone matches every condition. A pattern of two parts
names an engine and an RSP on either timing; a third part names the timing
(`default`, `accurate-timing` or `*`).
"""

from __future__ import annotations

import fnmatch
from typing import Any

ENGINES = ("dynamic_recompiler", "cached_interpreter", "pure_interpreter", "block_jit")
RSPS = ("cxd4", "parallel")
DEFAULT_TIMING = "default"
ACCURATE_TIMING = "accurate-timing"
TIMINGS = (DEFAULT_TIMING, ACCURATE_TIMING)
# The exactness reference, and the engines held to it: every result of an
# exact engine must equal the reference's in the same RSP and timing (engine_parity.py).
# The dynamic recompiler and the cached interpreter are not held to it.
REFERENCE = "pure_interpreter"
EXACT = ("block_jit",)
ALL = "*"


class ConditionError(ValueError):
    """A condition, or a record that does not state one."""


def condition(engine: str, rsp: str, accurate_timing: bool = False) -> str:
    if engine not in ENGINES or rsp not in RSPS:
        raise ConditionError(f"unknown condition {engine!r}/{rsp!r}")
    return f"{engine}/{rsp}/{ACCURATE_TIMING}" if accurate_timing else f"{engine}/{rsp}"


def parse(cond: str) -> tuple[str, str, str]:
    """A condition's engine, RSP and timing; a condition that is not well formed is refused."""
    parts = cond.split("/")
    if len(parts) == 2:
        engine, rsp, timing = *parts, DEFAULT_TIMING
    elif len(parts) == 3 and parts[2] == ACCURATE_TIMING:
        engine, rsp, timing = parts
    else:
        raise ConditionError(f"unknown condition {cond!r}")
    condition(engine, rsp)
    return engine, rsp, timing


def record_condition(record: dict[str, Any]) -> str:
    """The condition a run record states; a record that does not state both parts is refused.

    A record without `accurate_timing` ran on the default timing (records from
    before the axis existed have none)."""
    engine, rsp = record.get("cpucore"), record.get("rsp")
    if not engine or not rsp:
        missing = " and ".join(name for name, value in (("cpucore", engine), ("rsp", rsp)) if not value)
        raise ConditionError(f"record for {record.get('test', '?')} does not state its {missing}")
    return condition(engine, rsp, bool(record.get("accurate_timing")))


def valid_pattern(pattern: str) -> bool:
    if pattern == ALL:
        return True
    parts = pattern.split("/")
    if len(parts) not in (2, 3):
        return False
    return (parts[0] in (*ENGINES, ALL) and parts[1] in (*RSPS, ALL)
            and (len(parts) == 2 or parts[2] in (*TIMINGS, ALL)))


def matches(pattern: str, cond: str) -> bool:
    if pattern == ALL:
        return True
    engine, rsp, timing = parse(cond)
    parts = pattern.split("/")
    if len(parts) == 2:
        parts.append(ALL)
    return len(parts) == 3 and all(fnmatch.fnmatchcase(value, part)
                                   for value, part in zip((engine, rsp, timing), parts))
