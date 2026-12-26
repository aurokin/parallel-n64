# Architecture Decision Records

An ADR holds one durable decision about the core, the renderer, verification
or tooling, with the evidence that justified it. Commands and current status
live in the root documentation; chronology lives in Git history.

## Changing a decision

- Do not rewrite an accepted record. Add a dated amendment to it, or write a
  new ADR that names what it supersedes, and update the status here and in the
  record.
- A new ADR takes the next free number.
- A decision that is no longer in force stays in the index with its status, so
  links and history keep working.

Status values:

- **Proposed** — drafted for a decision; not yet in force.
- **Accepted** — in force.
- **Accepted, amended** — in force with a later dated amendment in the same
  record; the amendment wins where the two differ.
- **Partially superseded** — a named part is no longer in force; the rest is.
- **Superseded** — replaced by the named ADR.
- **Historical** — explains the present architecture but no longer directs
  work.

## Index

| ADR | Decision | Status |
|-----|----------|--------|
| [0001](0001-reboot-and-prior-attempt-closure.md) | Close failed attempts and restart from explicit invariants | Historical |
| [0002](0002-protected-feature-off-property.md) | Feature-off remains upstream-grade | Accepted, amended |
| [0003](0003-architecture-boundaries.md) | Renderer and repository boundaries | Accepted, amended |
| [0004](0004-hires-on-validation-methodology.md) | Hi-res-on validation methodology | Accepted, amended |
| [0005](0005-gliden64-oracle-policy.md) | GlideN64 oracle policy | Accepted |
| [0006](0006-replacement-identity.md) | Rice-compatible draw-time identity | Accepted, amended |
| [0007](0007-pack-pipeline-phrb-only.md) | PHRB-only runtime pack pipeline | Superseded by 0043 |
| [0008](0008-fixture-and-evidence-authority.md) | Fixture and evidence authority | Partially superseded |
| [0009](0009-interactive-adapter-and-deterministic-play.md) | Bounded stdin control and paused stepping | Accepted, amended |
| [0010](0010-replacement-sampling-semantics.md) | Replacement sampling semantics | Accepted, amended |
| [0011](0011-texrect-rasterization-policy.md) | Replacement-aware texrect policy | Accepted |
| [0012](0012-gliden64-reference-rig-and-txdump.md) | Reference rig and txDump interpretation | Accepted, amended |
| [0013](0013-compat-keying-refinements.md) | Compat keying refinements | Partially superseded |
| [0014](0014-orig-dims-display-view-rebase.md) | Display-view original dimensions | Accepted |
| [0015](0015-pack-content-curation-boundary.md) | Miss taxonomy and pack-curation boundary | Accepted, amended |
| [0016](0016-test-surface-trim.md) | Behavior-backed test surface | Accepted, amended |
| [0017](0017-lab-repo-split.md) | Experimental session tooling stays external | Accepted, amended |
| [0018](0018-hires-composition-pack-contract.md) | HLE pack composition contract | Accepted, amended |
| [0019](0019-deterministic-emulation-state-gates.md) | Deterministic emulation-state gates | Accepted, amended |
| [0020](0020-replacement-stays-out-of-rdram.md) | Replacement stays out of RDRAM render targets | Accepted |
| [0021](0021-indexed-replacements-resolve-against-live-palette.md) | Indexed replacements resolve against the live palette | Accepted |
| [0022](0022-strong-hash-lookup-after-rice-miss.md) | Strong-hash lookup after a Rice miss | Accepted |
| [0023](0023-hires-residency-budget-and-descriptor-retirement.md) | Hi-res residency budget and descriptor retirement | Accepted, amended; runtime qualification pending |
| [0024](0024-pack-selection-identity.md) | Pack selection identity | Accepted, amended; runtime qualification pending |
| [0025](0025-tiered-verification-and-state-relations.md) | Tiered verification, observable expectations and state relations | Accepted, amended; tooling pending |
| [0026](0026-device-time-from-hardware-state.md) | Device time from hardware state, changed in one epoch | Proposed |
| [0027](0027-rdp-effects-at-acceptance.md) | RDP memory effects take place at acceptance | Proposed |
| [0028](0028-one-machine-two-outputs.md) | One machine, two outputs: technical strategy and order of work (its RSP scheduler was tried and dropped, 2026-12-23) | Proposed |
| [0029](0029-presented-pass-work-never-stalls-the-frame.md) | Presented-pass work never stalls the frame | Accepted, amended (`async` default); the long 4x pack-on session open |
| [0030](0030-drop-the-32-bit-x86-recompiler.md) | Drop the 32-bit x86 recompiler; i686 runs the cached interpreter | Accepted |
| [0031](0031-replacement-rasterizer-selection.md) | Select the replacement rasterizer per tile work list | Proposed |
| [0032](0032-block-jit-is-the-default-cpu-engine.md) | block_jit is the default CPU engine on x86-64 Linux and Windows and AArch64 Linux | Accepted |
| [0033](0033-replacement-addressing-constants-per-tile-level.md) | Precompute the replacement clamp tap and wrap period per tile and level | Proposed |
| [0035](0035-accurate-and-enhanced-are-conditions-of-the-factor.md) | Accurate and Enhanced are conditions of the upscale factor | Accepted, amended |
| [0036](0036-interlaced-modes-scan-progressively-above-1x.md) | Interlaced modes are scanned progressively above 1x | Accepted, amended |
| [0037](0037-provenance-masks-gate-upscaled-capture-movers.md) | Provenance masks gate the fixes that move upscaled captures | Accepted, amended |
| [0038](0038-core-owned-texture-dump.md) | The core dumps the textures its draw-time lookup misses, off by default, beside the packs | Proposed |
| [0039](0039-remove-the-x86-64-dynamic-recompiler.md) | Remove the x86-64 dynamic recompiler; AArch64 keeps `new_dynarec` until Android builds the block JIT | Accepted |
| [0040](0040-a-picture-copied-in-strips-is-replaced-whole.md) | A picture copied to the screen in strips is replaced whole, in the presented image | Accepted |
| [0041](0041-one-kind-of-ci4-palette-key-per-package.md) | A package has one kind of CI4 palette key, marked by the converter | Accepted |
| [0042](0042-a-frame-is-presented-when-the-game-has-configured-it.md) | A frame is presented when the game has configured it | Proposed |
| [0043](0043-packs-are-read-as-they-are-published.md) | The core reads packs as they are published, in the background | Accepted |
| [0045](0045-draws-of-the-games-own-picture-sample-its-upscaled-samples.md) | Draws of the game's own picture sample its upscaled samples | Proposed |

## Reserved Numbers

Reserve a number here on `parallelish-reboot` before writing a new record, so that
records written on parallel branches cannot collide. The change that lands the
record replaces its reservation with the index row above.

| Number | Reserved for |
|--------|--------------|
| 0034 | Replacement LOD: single logarithm and fraction table |

## Reading Map

Read the records for the area being changed.

| Area | Records |
|------|---------|
| Strategy and order of work | [0028](0028-one-machine-two-outputs.md), [0035](0035-accurate-and-enhanced-are-conditions-of-the-factor.md) |
| What must never regress | [0002](0002-protected-feature-off-property.md), [0020](0020-replacement-stays-out-of-rdram.md), [0003](0003-architecture-boundaries.md) |
| Verification and gates | [0025](0025-tiered-verification-and-state-relations.md), [0037](0037-provenance-masks-gate-upscaled-capture-movers.md), [0019](0019-deterministic-emulation-state-gates.md), [0016](0016-test-surface-trim.md), [0004](0004-hires-on-validation-methodology.md) |
| Emulation accuracy and timing | [0028](0028-one-machine-two-outputs.md), [0026](0026-device-time-from-hardware-state.md), [0027](0027-rdp-effects-at-acceptance.md), [0036](0036-interlaced-modes-scan-progressively-above-1x.md), [0042](0042-a-frame-is-presented-when-the-game-has-configured-it.md) |
| CPU engines and platforms | [0028](0028-one-machine-two-outputs.md), [0032](0032-block-jit-is-the-default-cpu-engine.md), [0030](0030-drop-the-32-bit-x86-recompiler.md), [0039](0039-remove-the-x86-64-dynamic-recompiler.md) |
| Replacement identity and lookup | [0006](0006-replacement-identity.md), [0013](0013-compat-keying-refinements.md), [0021](0021-indexed-replacements-resolve-against-live-palette.md), [0022](0022-strong-hash-lookup-after-rice-miss.md), [0041](0041-one-kind-of-ci4-palette-key-per-package.md) |
| Replacement sampling and composition | [0010](0010-replacement-sampling-semantics.md), [0011](0011-texrect-rasterization-policy.md), [0014](0014-orig-dims-display-view-rebase.md), [0018](0018-hires-composition-pack-contract.md), [0031](0031-replacement-rasterizer-selection.md), [0033](0033-replacement-addressing-constants-per-tile-level.md), [0040](0040-a-picture-copied-in-strips-is-replaced-whole.md) |
| Packs | [0043](0043-packs-are-read-as-they-are-published.md), [0007](0007-pack-pipeline-phrb-only.md), [0015](0015-pack-content-curation-boundary.md), [0023](0023-hires-residency-budget-and-descriptor-retirement.md), [0024](0024-pack-selection-identity.md), [0029](0029-presented-pass-work-never-stalls-the-frame.md) |
| GlideN64 as a reference | [0005](0005-gliden64-oracle-policy.md), [0012](0012-gliden64-reference-rig-and-txdump.md) |
| Frontend control and tooling boundaries | [0009](0009-interactive-adapter-and-deterministic-play.md), [0017](0017-lab-repo-split.md), [0008](0008-fixture-and-evidence-authority.md) |
| Background | [0001](0001-reboot-and-prior-attempt-closure.md) |
