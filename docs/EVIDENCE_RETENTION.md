# Reproducible renderer evidence

Keep what reproduces a case and lets someone judge it. Keep states and save
files. A full recording is inspection material: extract what matters from it,
then delete it.

## What a retained case records

- The symptom, the renderer class, the property that was expected, and the
  source or control that supports that expectation. Say whether it is an
  observation, a reproduced defect or a qualified fix.
- Identities: source commit and core binary hash, frontend and adapter, ROM
  hash, source and converted pack, the options that matter, graphics backend,
  driver and output size. Refer to shared inputs by identity; do not copy them
  into the case.
- The start: power-on with empty saves, an in-game save, or a savestate with
  its hash, origin and producing build. A state is not assumed to load on
  another core or build; GlideN64 comparisons convert states with
  `tools/savestate_bridge.py` and record both identities.
- The exact inputs, frame steps and load sequence, the cues that mark start
  and stop, and a script that runs them. Say whether power-on is repeatable,
  random, or only a way to find the event.
- A few original full-resolution PNGs of the before, active and after phases
  and of the controls, plus the diagnostics that support the cause.
- The fix commit and build, replay results, who reviewed the image, the
  regression controls, and what is still uncertain or uncovered.

A state with a vague scene name is not a case. A case that should gate becomes
a regression scenario
([ADR-0019](adr/0019-deterministic-emulation-state-gates.md),
[ADR-0025](adr/0025-tiered-verification-and-state-relations.md)); this document
does not define gates.

## Captures

Default to screenshots and event states. Record short video only when motion,
ordering or a transient fault cannot be judged from stills. A full loop may be
recorded for first-pass alignment with a stated byte budget.

Before deleting a recording, extract the frames and event states that matter
(or note why a power-on recipe is enough), check that the retained files and
references are intact, and replay actionable cases from cold on the named
build. Then delete the master, trimmed copies and display proxies together.
Keep a clip only for a named unresolved motion case, with the condition for
removing it.

Aim for at most 100 MiB per retained case, excluding shared ROMs, packs and
runtimes; give a reason above 250 MiB. These are storage budgets, not
correctness gates. Check free space before large writes.

## Interpreting comparisons

GLideN64 supplies replacement-content and key evidence. Native ParaLLEl
controls establish RDP composition and sampling expectations. Whole-frame
similarity and replacement-hit counts qualify nothing
([ADR-0004](adr/0004-hires-on-validation-methodology.md),
[ADR-0005](adr/0005-gliden64-oracle-policy.md)). Compare aligned surfaces and
semantic classes, and record intentional pack curation, scripted lighting,
camera differences and random demo variants.

A clean automatic demo is bounded coverage. Choose the next run for a missing
renderer class or a reproducible lead, not to accumulate playtime, recordings
or packs.
