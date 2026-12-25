# Documentation

- [Playing: the details](PLAYING.md) — Transfer Pak, N64 speed, moving saves.
- [Building and testing](DEVELOPMENT.md) — build, tests, runtime inputs and the
  repository map.

## Architecture

- [Architecture decisions](adr/README.md) — durable decisions with their
  status, and a reading map by area.
- [Texture pack tracking](../assets/TEXTURE_PACKS.md) — source, format, and
  conversion provenance.
- [Component provenance](COMPONENT_PROVENANCE.md) — recovered import notices
  and unresolved source/distribution questions; see also [LICENSES.md](../LICENSES.md).
- [Release checklist](RELEASE.md) — release build flags and the license files
  every published core archive carries.

## Verification

- [Emulator testing](EMU_TESTING.md) — test profiles and runtime
  prerequisites.
- [Verification tiers](adr/0025-tiered-verification-and-state-relations.md) —
  what gates a commit, a landing and a release candidate.
- [Technical issues](ISSUE_LOG.md) — open issues first, then resolved root
  causes that the ADRs link to.
- [Evidence retention](EVIDENCE_RETENTION.md) — what a reproducible renderer
  case keeps, and what to delete.
- [RDP coverage counters](RDP_COVERAGE.md) — which RDP features a scenario's
  command stream uses (`PARALLEL_RDP_COVERAGE`), and the per-scenario map.

## Operational Components

- [Reference capture tools](../tools/scenarios/)
- [Adapters](../tools/adapters/)
- [Regression scenario runner](../tools/regression/)
- [Throughput benchmark](../tools/benchmark/)
- [Conformance test ROMs](../tools/conformance/)
- [CPU timing instrument](CPU_TIMING_INSTRUMENT.md) — diagnostic cache and
  stall model in the pure interpreter, its evidence and decision rule.
- [RDP time](RDP_TIME.md) — what the accurate-timing option charges for
  drawing, and how far each constant is from a measurement.
- [Library boot sweep](../tools/sweep/)
- [GlideN64 txDump patch](../tools/gliden64-txdump-patch/)
- [Savestate bridge to mupen64plus-next](../tools/savestate_bridge.py) and
  [savestate trailers](SAVESTATE_FORMAT.md)
- [Shader toolchain](../tools/parallel-rdp-toolchain-patches/)
- [Generated artifacts](../artifacts/)

Completed plans, experiment notebooks, private topology and generated
evidence are not documentation here. Git history keeps the chronology; ADRs
keep the conclusions still in force.
