# ADR-0008: Fixture And Evidence Authority

- Status: Partially superseded 2026-11-16 (fixture YAML, authority graph and remints); the bundle and input-identity rules remain accepted
- Date: 2026-06-10; retirement amendment 2026-11-16

## Context

Live frontend state, global save directories, temporary scripts, and
machine-local assumptions do not produce reproducible renderer evidence.

## Decision

Each tracked fixture defines:

- ROM identity;
- state identity and authority lineage;
- configuration and pack identity;
- settle and capture points;
- required semantic and renderer evidence.

The steady-state path is authoritative state → settle three frames → capture.
Controller scripts bootstrap or remint authorities; they do not replace them.

Each run writes a bundle containing the resolved inputs, final capture, logs,
hit/fallback evidence, and available semantic traces.

## Consequences

- Fixture YAML and the authority graph are the machine-readable authority.
- Large inputs and outputs stay outside Git.
- Remints promote only after the feature-off authority check succeeds.

## Evidence

- [regression scenarios](../../tools/regression/README.md);
- [scenario contract](../../tools/scenarios/);

## Amendment (2026-11-16)

The legacy YAML authority graph and remint scripts are retired. Runtime
qualification now uses the regression runner pre-merge lanes and explicit blobs.
Scenario identity is defined by
[ADR-0019](0019-deterministic-emulation-state-gates.md) and gating by
[ADR-0025](0025-tiered-verification-and-state-relations.md).
