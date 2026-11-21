"""Run conditions of the conformance ROMs: a CPU engine and an RSP.

A condition is written `<engine>/<rsp>`, e.g. `pure_interpreter/parallel`.
Known failures and expectations name conditions with patterns in which either
part may be `*`; `*` alone matches every condition.
"""

from __future__ import annotations

import fnmatch
from typing import Any

ENGINES = ("dynamic_recompiler", "cached_interpreter", "pure_interpreter")
RSPS = ("cxd4", "parallel")
ALL = "*"


class ConditionError(ValueError):
    """A condition, or a record that does not state one."""


def condition(engine: str, rsp: str) -> str:
    if engine not in ENGINES or rsp not in RSPS:
        raise ConditionError(f"unknown condition {engine!r}/{rsp!r}")
    return f"{engine}/{rsp}"


def record_condition(record: dict[str, Any]) -> str:
    """The condition a run record states; a record that does not state both parts is refused."""
    engine, rsp = record.get("cpucore"), record.get("rsp")
    if not engine or not rsp:
        missing = " and ".join(name for name, value in (("cpucore", engine), ("rsp", rsp)) if not value)
        raise ConditionError(f"record for {record.get('test', '?')} does not state its {missing}")
    return condition(engine, rsp)


def valid_pattern(pattern: str) -> bool:
    if pattern == ALL:
        return True
    engine, sep, rsp = pattern.partition("/")
    return bool(sep) and engine in (*ENGINES, ALL) and rsp in (*RSPS, ALL)


def matches(pattern: str, cond: str) -> bool:
    return pattern == ALL or fnmatch.fnmatchcase(cond, pattern)
