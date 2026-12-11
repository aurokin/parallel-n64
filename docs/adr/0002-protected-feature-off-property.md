# ADR-0002: Feature-Off Remains Upstream-Grade

- Status: Accepted, amended
- Date: reaffirmed 2026-06-10; gate-scope amendment 2026-12-11

## Context

Enhancement work can accidentally alter the stable renderer even when the
feature is disabled.

## Decision

With hi-res replacement and scaling disabled, preserve upstream-grade behavior.
Any divergence must be deliberate, attributable, and covered by a focused
test.

Screenshot digest equality is a valid gate only for:

- feature-off parity;
- authority remint verification.

Fixture manifests own the expected identities. Hi-res-on behavior follows
[ADR-0004](0004-hires-on-validation-methodology.md).

Amendment (2026-12-11): the protected property is unchanged. The list of
valid equality gates above is no longer complete. Authority remints are
retired ([ADR-0008](0008-fixture-and-evidence-authority.md)). Exact gates now
also cover emulation state and RAM cues
([ADR-0019](0019-deterministic-emulation-state-gates.md)) and hi-res-on
regression capture hashes ([ADR-0004](0004-hires-on-validation-methodology.md)
amendment), organised by
[ADR-0025](0025-tiered-verification-and-state-relations.md).

## Consequences

- Enhancement gates should make the disabled path inert by construction.
- Hashes identify ROMs, packs, states, and captures; outside the two cases above
  they do not prove runtime correctness.

## Evidence

The required and runtime test profiles continuously exercise the protected
path; renderer commits record their focused verification.
