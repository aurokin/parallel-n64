# ADR-0016: Behavior-Backed Test Surface

- Status: Accepted, amended
- Date: 2026-06-10; tier amendment 2026-12-11

## Context

The earlier test registry overfit script shape and metadata counters, while
silent skips hid missing prerequisites.

## Decision

- `emu-required` is the display-free change gate: behavior-focused
  unit/support tests and static conformance.
- `emu-runtime-conformance` is the heavy authority lane and runs when
  runtime-facing behavior or release confidence requires it.
- Compatibility breadth remains explicit and opt-in.
- Once a gating runtime lane is enabled, missing prerequisites fail loudly.
- Runtime assertions use class-level semantics, never exact counts or
  hi-res-on capture digests.

Amendment (2026-12-11): runtime qualification is tiered by
[ADR-0025](0025-tiered-verification-and-state-relations.md) (commit, landing,
deep), each with a host-time cap. `emu-required` remains the display-free
change gate.

## Consequences

Tests are added for observable behavior or a durable guardrail. Runtime work is
serial and separate from the ordinary required gate.

## Evidence

- `run-tests.sh` profiles;
- [Emulator Testing](../EMU_TESTING.md);
- support and conformance tests under `tests/emulator_behavior/`.
