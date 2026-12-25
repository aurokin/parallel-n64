# ADR-0037: Provenance masks gate the fixes that move upscaled captures

- Status: Accepted (2026-12-16), amended 2026-12-16 (class E), 2026-12-20 (class P),
  2026-12-20 (class E after `disabled` is narrowed) and 2026-12-24 (classes F and G)
- Date: 2026-12-16

This record is not in force, and no landing may cite a mask rule from it,
until the taint variant, the classifier, the footprint table and the probe
that measures it are tracked in this repository
([ADR-0025](0025-tiered-verification-and-state-relations.md) decision 7).
None of them is in the tree at commit `3c2107010`.

Paths under the renderer omit the `mupen64plus-video-paraLLEl/` prefix; `P/`
stands for `parallel-rdp/parallel-rdp/`.

## Context

- Some fixes above 1x move captures by design: the replacement LOD
  correction, the texture edge clamp, rectangle unsnapping, framebuffer-effect
  tiles
  ([ADR-0035](0035-accurate-and-enhanced-are-conditions-of-the-factor.md)).
  Byte identity cannot gate them. A re-mint read by eye accepts whatever
  moved.
- ADR-0025 handles the same problem for machine state: a state-moving landing
  declares its difference classes and every differing byte is assigned to
  one. Captures have had no equivalent.
- A capture pixel is not a framebuffer sample. Between them are the VI
  filters, which mix neighbouring samples, the scanout's scale, crop and
  clamp, and the rows the VI leaves from the previous image. A mask has to be
  carried through all of them or it explains nothing.
- The first mask was built for the replacement LOD correction. It follows
  provenance: which samples a changed value reached. It therefore does not
  depend on how the fix moves a pixel (combiner, blender, alpha compare,
  coverage, depth or a later read of the framebuffer). This record states
  that mask as a general rule and reserves the classes the next fixes need.

## Decision

### 1. The rule

A landing that moves upscaled captures by design declares one or more
classes from section 3. For each capture that differs between the base build
and the fixed build:

- every differing pixel lies inside the capture's mask for a declared class,
  or the landing fails. The tolerance is zero pixels;
- at factor 1 there is no mask, and any 1x mover fails (ADR-0035 section 2).
  The one exception is class N with a pack attached (section 10);
- with the pack off there is no mask for class L, class N or class P
  (amendment of 2026-12-20), at any factor. Any pack-off mover fails a
  landing that declares only those;
- the landing reports, for each moved capture, the share of its pixels that
  the mask covers (section 8);
- the re-mint is read by hand on the movers themselves (section 8).

### 2. The taint variant

- A mask is written by a **taint variant** of the core: a build-time variant
  in which each upscaled framebuffer sample carries one extra bit per class.
- The taint code and its shader permutations are compiled only when the
  variant is selected. The shipping shader bank is generated without them and
  is byte-identical whether or not the variant's sources are in the tree.
- A taint variant never serves a reference capture, never ships and is never
  a landing candidate. It only writes masks.
- **Inertness is gated, not assumed.** In the re-mint, the variant with its
  switch unset is byte-identical to the build it was made from on every
  scenario: every capture and every end state. A comparison of the compiled
  shaders and a validation-layer run support that and do not replace it. If
  they disagree with the lanes, the mask result is blocked until the owner
  rules.
- **The run that writes a mask is gated too.** That run has the switch set.
  Each mask-writing run equals the build it was made from, in its captures
  and its end state, on every scenario it masks. A capture that differs has
  no mask and is listed as refused. If the end state of a scenario differs,
  every mask of that run for that scenario is refused. Without this the bits
  could describe a frame other than the one they are laid over.

### 3. Classes

A class is a condition on a write to an upscaled framebuffer sample. The
bit covers the sample as a whole: its colour, coverage and depth.

| Class | A write sets the bit when | Fix it gates |
|---|---|---|
| L | a replaced texel whose LOD level or fraction differs between the base and the fixed build contributed to the write | replacement LOD correction |
| N | a replaced-texel read of the write touches a mip level rebuilt from an odd-sided level: a level below one whose width or height is odd and above 1 | area mips for replacements with odd-sided levels (section 10) |
| E | at least one texture tap of the write, before any clamp, lies outside its primitive's native footprint | texture edge clamp |
| S | the write comes from a rectangle command that the base build snaps to native pixels | rectangle unsnapping |
| F | the write's tile was loaded from a live colour image | framebuffer-effect tiles ([ADR-0028](0028-one-machine-two-outputs.md) decision 10) |
| R | the write is the resync that overwrites the sample from native RDRAM | framebuffer-effect tiles; pixels the CPU draws |

- **Native footprint** (class E): the set of texels the primitive's taps read
  at factor 1, bilinear neighbours included. With that definition E is empty
  at factor 1 by construction. A non-empty E at factor 1 is a fault in the
  variant.
- **Class E is narrowed by the clamp's landing.** As reserved, E marks any
  write with a tap outside its primitive's native footprint. The edge clamp
  acts only on unreplaced texture rectangles in 1-cycle or 2-cycle mode
  that are drawn unsnapped (ADR-0035 section 5). A mask wider than the
  fix's reach excuses movers on draws the fix never touches, so the clamp's
  landing narrows E's condition to the clamp's scope, by a dated amendment
  to this section, before it cites the class.
- **Class L** is defined in this record and nowhere else. It is the class
  already built and validated (Evidence). The landing of the LOD correction
  cites this record, and confirms the condition above in its landing record
  or amends this section with a dated amendment.
- **Class N** is built for one fix and has its own rule at factor 1
  (section 10).
- **Classes E, S, F and R are reserved.** No variant computes them yet. The
  landing that first uses one adds its implementation, the test that plants a
  mover inside and outside the bit (section 9), and any change to the
  condition above as a dated amendment.
- A class a write discards still counts. A write that meets a class's
  condition and is then killed by a test marks the sample, because the other
  build may keep it.

### 4. Propagation

Within the frame, per sample and per class:

- **A write that reads the sample keeps or spreads the bit.** A write that
  reads the depth, coverage or colour stored at a marked sample leaves the
  sample marked, whether or not the write passes its tests. That covers
  blends, coverage-dependent writes and depth compares.
- **A write that reads nothing clears it.** A write that reads no stored
  value at the sample, and does not meet the class's own condition, clears
  the bit.
- **Texture loads.** Above 1x a texture load reads native RDRAM, which
  presentation never changes (ADR-0035 section 10), so a load carries no bit.
  The exception is a tile copied from the presented framebuffer (ADR-0028
  decision 10): every write drawn from such a tile takes the bits of the
  samples the tile was copied from.
- **Uncleared frames.** A sample no write touches keeps its bit into the next
  frame, as it keeps its colour.

### 5. From samples to capture pixels

The mask of a capture is computed at the capture's own scanout, by a tracked
tool, in this order:

1. **Which build.** The mask is the union of the bits under the base build's
   behaviour and under the fixed build's, at the same capture point. A fix
   that changes coverage needs both. A variant may produce both in one run,
   as class L's does by evaluating both LOD values for each texel; otherwise
   a variant of each build is run and the two planes are joined.
2. **VI filters.** Each plane is grown by the footprint of the VI filters
   that scanout has on (section 6), read from the scanout's `VI_CONTROL`
   bits after the options have masked them
   (`P/video_interface.cpp:1236-1256`).
3. **Geometry.** Each pixel of the core's frame maps to the framebuffer
   sample it shows, through that scanout's registers exactly as the scanout
   derives it: origin, X and Y scale and offset, the horizontal and vertical
   clamp, the crop. Nothing is assumed about the ratio of frame columns to
   samples, so the mapping holds before and after the scanout landing of
   ADR-0035 section 7.
4. **Rows the VI did not draw.** Where the scanout draws nothing and the
   previous image shows through (`P/video_interface.cpp:924-930`), the pixel
   takes the previous scanout's mask, grown by that scanout's own footprint.
5. **Captures that are not the core's frame.** ADR-0035 section 9 defines a
   capture as the core's frame. This step is for the adapters' viewport
   captures, which the lanes take until a tool for core-frame captures is
   tracked. A viewport capture that is a whole-number reduction of the frame
   is in the mask at a pixel when any frame pixel of its block is. Any other
   resample is refused.

The tool refuses, and so gives no mask for:

- a capture whose mask-writing run does not reproduce the masked build's
  capture (section 2);
- interlaced scanouts at factor 1 (section 7); above 1x an interlaced scanout
  is unattributable (section 7);
- any VI filter on at factor 8 (section 7);
- at factor 1, a scanout whose Y step is below one line a row with a
  neighbour-reading VI filter on. The VI takes the fetch-bug path there
  (ADR-0035 section 4) and the footprint probe did not measure it. This
  matters only where a mask exists at factor 1 (section 10);
- Downsampling on (ADR-0035 section 8);
- a degenerate frame, and a resample that is not a whole-number reduction;
- a capture taken before the core dumped any scanout (a boot frame before the
  game's first RDP frame): sidecars writes it a refusal record and goes on,
  and the mask gives it a refused row, never an empty mask.

A refused capture is never counted as explained.

### 6. The VI footprint

The footprint is a box in upscaled samples: how far from a changed sample a
changed frame pixel can lie. It is a table in the repository, one row per
combination of filters, and it is measured, not derived (Evidence).

| Filters on | Columns | Rows |
|---|---|---|
| none; gamma; gamma dither; divot alone | 0..0 | 0..0 |
| dither filter | −1..+1 | −1..+1 |
| bilinear | 0..+1 | 0..+1 |
| bilinear, dither filter | −1..+2 | −1..+2 |
| AA; AA, dither filter | −2..+2 | −1..+1 |
| AA, divot; AA, divot, dither filter | −3..+3 | −1..+1 |
| AA, bilinear; AA, bilinear, dither filter | −2..+3 | −1..+2 |
| AA, bilinear, divot; all four | −3..+4 | −1..+2 |

- Divot without AA adds nothing to any row: it acts only where coverage is
  not full, and without AA the renderer forces coverage to full.
- The table is valid for factors 1, 2 and 4, for both framebuffer depths.
- The table may never be wider than measured. A wider box lets more movers
  through, so it is not the safe side. The probe fails when the table is
  narrower or wider than what it measures.
- A change to a VI filter, or a new factor, re-runs the probe before any mask
  is used.

### 7. Where there is no mask

**Factor 8 with a VI filter on.** The footprint measured at 8x alone was one
column narrower than the table in 8 of 44 rows, so the table is not the 8x
footprint and no 8x table is tracked. Until one is measured and tracked, a
landing that declares a class states its 8x check as:

1. the rule of section 1 on 8x captures taken with every VI filter option
   disabled, where the footprint is zero at every factor;
2. on 8x captures with filters on, no mover outside the bit grown by the
   widest row of the table. A capture that fails this fails the landing. A
   capture that passes it is **not** thereby explained: the landing records
   8x with filters on as unverified by mask, and those captures are re-minted
   and read by hand.

A landing that cannot run both says so in its record, names the check it ran
instead and records 8x as unverified, before it lands.

**Interlaced scanouts.** Above 1x they are scanned progressively
([ADR-0036](0036-interlaced-modes-scan-progressively-above-1x.md)), and the
mapping of step 3 has no form for that scan. Interlaced ≥2x scanouts are
unattributable by design after weavefix; lanes contain none per the weavefix
declaration. The tool does not model them: such a capture gets an empty taint
sidecar that names the reason, so a mover on it is explained by no class and
goes to the zero-class bisect, never to a pass (test_lod_classify, with two
mutants of the guard). The stamp's `upscale_deinterlacing` slot is always 0
since bob deinterlacing was removed; the variants write a constant 0 there
and keep the stamp's layout. At factor 1 the tool refuses an interlaced
scanout, as before.

**Downsampling on.** No gate of any kind (ADR-0035 section 8).

**The scanout landing and the interlaced scan** change the frame's size or
its rows. No per-pixel mask applies to them. Each carries its own exact check
(ADR-0035 section 7, ADR-0036 Verification).

### 8. What a mask cannot see, and what is done about it

- A mask guarantees only that nothing moved outside it. An unrelated
  regression whose moved pixels all lie inside the mask passes. With VI
  filters on, "inside" is up to one footprint away from a marked sample.
- **Hand read.** A re-mint that relies on a mask includes a read of movers
  that lie inside it: crops of the base capture, the fixed capture and the
  mask, sampled per scenario from the places with the most masked movers.
  Counting movers is not a read.
- **Size.** A large mask is still a gate: nothing may move outside it. It
  is never set aside because of its size. What a large mask weakens is the
  inside, so a mask above a threshold forces a hand read of the movers
  inside it: all of them, not a sample.
  - The threshold comes from the observed distribution of mask shares, not
    from a guess. The distribution is the share that section 1 makes every
    landing report for every moved capture, per class, starting with the
    class-L re-mint of the LOD correction.
  - No threshold is set in this record, because no share has been recorded
    yet. It is set by a dated amendment here once the first re-mint's shares
    exist. The amendment states the distribution it used and the threshold
    chosen from it.
  - Until it is set, the per-scenario read above applies to every capture,
    and each scenario's read includes its capture with the largest share.

### 9. The classifier's own tests

The tool that applies section 1 is tracked with tests that show it fails:

- a mover planted one pixel outside the mask is reported, and the same mover
  planted inside is not (the limit of section 8, shown on purpose);
- each refusal of section 5 refuses, the mask-writing run that differs from
  its build included;
- a footprint table one column narrower, and one column wider, than measured
  fails the probe.

Each classifier also proves what ran. Every subcommand first prints one
stderr line, `masks-tools: {...}`, naming each classifier module the run
loaded (the classifier, and the lod_classify it loads) with its resolved
path and the sha256 of the bytes that ran. A gate that admits movers by a
class checks that line in the classify log against the tool copies it
declares (orchestrator, 2026-12-20).

### 10. Factor 1 with a pack attached: the area-mip fix (class N)

- **The fix.** The mip levels of a replacement are rebuilt by an exact area
  reduction that keeps the last row and column of an odd-sided level, which
  the earlier reduction dropped. Levels below an odd-sided level change;
  a replacement whose levels are all even-sided, or one texel, is
  byte-identical. The reduction itself is stated in the amendment the fix
  adds to [ADR-0010](0010-replacement-sampling-semantics.md).
- **Why it is different.** Every other fix in this record acts on the
  upscaled pass. This one changes replacement content, so it changes what a
  pack shows at every factor, 1 included.
- **The rule, for this fix only:**
  - with a pack attached, a mover is allowed inside the class-N mask at
    every factor, **factor 1 included**;
  - a 1x mover with a pack attached that lies outside the mask fails the
    landing, as it does above 1x;
  - with the pack off nothing moves at any factor. A pack-off mover fails.
- **Why this does not break the 1x rule.** ADR-0035 section 3 already says
  it: with a pack attached the 1x image is the presented pass with replaced
  textures, not the hardware image. A fix to the replaced textures is
  expected to show there. The hardware image, which is 1x with no pack, does
  not move, and ADR-0035 section 2 names this exception.
- **The mask is predicted, and the prediction is checked.** Which mip level
  a read touches and which levels of a replacement are rebuilt both follow
  from the replacement's sizes and the read's LOD, so the bit can be
  predicted without the variant. The variant's bit must equal the
  prediction in the fix's own test, and the lanes use the variant's bit.
- **Everything else in this record applies:** the union of section 5, the
  footprint of section 6 (the table holds at factor 1), the refusals, both
  gates of section 2, the reported shares and the hand read.
- **No other class has a mask at factor 1.** A later fix to replacement
  content that needs the same rule is added here by a dated amendment that
  names it.

## Consequences

- A fix that moves upscaled captures has a gate that is not a person's eye:
  nothing may move where the fix's cause did not reach.
- The gate is one-sided. It bounds where a fix acts and says nothing about
  whether the fix is right there. The hand read and the fix's own tests carry
  that.
- The taint variant is a build configuration to maintain, and each new class
  adds shader permutations to it. Its masks are only as good as the gate that
  the variant renders like its base.
- A capture-moving landing runs more lanes than base and fixed: the variant
  with its switch set, to write the masks, and with it unset. Both are
  compared with the build they were made from. A class that needs a variant
  of each build doubles both.
- Factor 8 with filters on, interlaced modes and Downsampling are outside the
  masks. The first two are named as unverified in each landing until their
  conditions in section 7 are met.

## Verification

This record is Accepted when:

- the taint variant, the classifier, the footprint table and its probe are
  tracked, with the tests of section 9;
- the shipping shader bank is shown byte-identical with and without the
  variant's sources.

The LOD correction's landing then cites it, and confirms class L's condition
in its landing record or amends section 3 with a dated amendment. Acceptance
does not wait for that landing.

Each landing that cites a mask states: its classes; both results of section
2, for the switch unset and for the mask-writing run; per capture, movers
inside, movers outside (which must be zero) and the mask's share; the
captures refused and why; its 8x check; and the hand read.

## Evidence

The footprint and the first three items below are for class L. Class N has
one item of its own. Nothing has been measured for E, S, F or R.

- **The footprint.** A probe on a software Vulkan driver (Mesa llvmpipe) ran
  two renderers in step over the same random framebuffer, half of its pixels
  at full coverage. Each round it changed single pixels in one of them, in
  colour, coverage or both, and recorded every frame pixel that differed.
  Each was mapped back to the sample it shows, and the footprint is the
  smallest box that reaches a changed sample from every changed pixel. It
  covered both framebuffer depths, factors 1, 2, 4 and 8, three VI scale
  settings, all 16 combinations of AA, divot, dither filter and bilinear, and
  gamma and gamma dither: 1,936 records, 658,768 planted changes, 25.5
  million changed frame pixels. No changed pixel was left unattributed. Both
  depths gave the same box in every row. As measured: the dither filter is
  3×3; AA reaches two columns and one row either side and divot after it one
  more column; divot alone spreads nothing; AA and the dither filter act on
  different pixels, so together they take the larger box, not the sum;
  bilinear adds one column and one row.
- **Per factor.** With single-sample changes, 4x alone equals the table in
  all 44 rows (two depths by 22 filter states). 8x alone is one column
  narrower in 8 of the 44.
- **The bit against the change.** In a renderer test on the software driver
  the class-L bit equalled the set of changed samples exactly at 2x, 4x and
  8x (64,684, 255,656 and 868,272 samples, none missed and none extra) and
  was empty at 1x.
- **Class L on one scene.** One Paper Mario scene at 4x with a pack, base
  against the LOD correction, at four capture points, each capture a 2:1
  reduction of the core's frame. With the VI filters off, no moved pixel lay
  outside the mask at any of the four. With all four filters on and the table
  above, none did either; with no footprint applied, between 6,657 and 7,930
  moved pixels a capture lay outside. The mask-writing runs, with the switch
  set, reproduced every base capture and the end state, and the classifier
  as built refuses to make a mask from a run that does not.
- **The limit, shown.** A change of one level planted at the unmasked pixel
  nearest the centre of a capture was reported as outside. The same change at
  a masked, unmoved pixel was not reported.
- **Class N on synthetic packs.** A renderer test on the software driver
  drew flat bands at several texture scales from three packs: one 64×64,
  whose levels are all even-sided, and two with odd-sided levels, 46×64 and
  64×33. At 1x, 2x and 4x the variant's bit equalled the prediction with
  none missed and none extra, and was empty for the 64×64 pack. The fixed
  build differed from its base only inside the bit: at 4x, 33,792 of 49,152
  marked samples moved for one pack and 105,984 of 147,456 for the other,
  and none outside. The 64×64 pack did not move at any factor. The bit is a
  superset of the movers because some rebuilt-level reads round to the same
  byte. No lane and no title has run, and 8x was not tested.
- **Not verified.**
  - One scene and one factor for class L. No interlaced scene, no 8x capture,
    no second title. The inertness lanes of section 2, the variant with its
    switch unset against its base on every scenario, have not been run.
  - The build-time form of the variant in section 2. The variant measured
    here was a branch that is not in the repository, switched at run time.
  - The mask's share of the captures above was not recorded for this record,
    which is why section 8 sets no threshold.
  - The propagation rule for tiles copied from the presented framebuffer
    (section 4) is stated ahead of any implementation.

## Relation to other records

- **[ADR-0025](0025-tiered-verification-and-state-relations.md).** Decision 3
  gates machine state by declared difference classes. This record is the same
  idea for captures. Decision 7 is why this record is not in force until its
  tools are tracked. ADR-0025's own consequence applies here too: a declared
  class can hide an unrelated change to the same pixels.
- **[ADR-0002](0002-protected-feature-off-property.md).** Unchanged. A mask
  never excuses a mover at factor 1 or, for class L, with the pack off.
- **[ADR-0035](0035-accurate-and-enhanced-are-conditions-of-the-factor.md).**
  Names the fixes these classes gate, defines a capture, and sets the
  1x-unchanged rule this record relies on.
- **[ADR-0036](0036-interlaced-modes-scan-progressively-above-1x.md).** Gated
  by its own checks. Interlaced captures have no mask until section 7's
  condition is met.
- **[ADR-0028](0028-one-machine-two-outputs.md) decision 10.** Classes F and
  R are reserved for its tiles.

## Amendment 2026-12-16: class E, the edge clamp's landing

The texture rectangle edge clamp's landing narrows class E as section 3
requires, and adds to it the landing's second change: copy mode's T at the
native line (ADR-0035 section 5, amendment of 2026-12-16).

- **Class E's condition is now: the landing's change alters a sampled
  texel.** A write sets E when, above 1x, on an unsnapped texture rectangle
  with no replacement bound to the tile it reads:
  - the edge clamp would change a texel that its TEXEL0 or TEXEL1 samples,
    bilinear weights included; or
  - copy mode's native-line T would change the texel it copies.

  This replaces the E row of section 3's table ("at least one texture tap of
  the write, before any clamp, lies outside its primitive's native
  footprint") and the native footprint bullet.
- **Why not the footprint.** The footprint counts bilinear neighbours, so it
  is not the fix's reach. At 1x the last sample of a row at S = 9.0 reads
  texels 9 and 10, weight zero on 10; unclamped at 4x a sample at S = 9.25
  reads the same two texels, weight a quarter on 10. Every tap is inside the
  footprint, so E as reserved is clear, yet the clamp changes the pixel. A
  condition on the changed texel is exactly what the landing changes.
- **Copy-T movers are class E**, not a class of their own. Both changes land
  together, act on the same draws, run on the same lanes under the same
  switch, and the taint variant marks both. A mover from either change that
  E does not cover blocks the landing (section 1).
- **Factor 1.** Both changes act only above 1x, so E is empty at factor 1 by
  construction, and any 1x mover fails (section 1).
- **The taint variant** is the clamp's landing plus diagnostic commits that
  never land, switched at run time: `PARALLEL_RDP_HIRES_X=0x600` (provenance
  plus E). Upscaled passes render without both changes, as the base does, and
  seed E where either would change a sampled or copied texel.
  - A copy write takes its own seed as its taint instead of clearing it. A
    fill, and every write in class L mode, has no seed and still clears it.
  - Only the rasterizer path seeds E. The ubershader, which no lane enables,
    seeds nothing.
  - Its log line names both changes. The classifier refuses a run of a
    variant whose line names the clamp alone, and mask directories of that
    variant's schema.
- **Tests, as section 9 asks of a class.**
  - The variant's E test draws seven 1- and 2-cycle rectangles and one copy
    rectangle with a fractional T origin. Each is drawn at 1x, 2x and 4x
    unsnapped and at 4x snapped, with the switch off and on. E equals the
    samples that differ, exactly, and is empty at 1x and when snapped.
  - With the copy seed removed, or a copy write clearing the taint, the copy
    rectangle fails at 2x and 4x.
  - The classifier's tests pass, and each of six mutants fails at least one
    of them. Among the mutants: a classifier that accepts the clamp-only
    line, and one that accepts the old schema.
- **Not shown.**
  - 8x: the E test runs at 1x, 2x and 4x only.
  - Section 7's 8x checks.
- **Tracked since.** The variant (`tools/taint-variants/edge.patch`) and the
  classifier with its tests and mutants (`tools/masks`) are in this
  repository, as the preamble of this record asks before a landing cites a
  mask rule.

## Amendment 2026-12-20: class P, the footprint clamp of replaced rectangles

The footprint clamp of replaced texture rectangles (ADR-0011 and ADR-0010,
amendments of 2026-12-20) moves pack-on captures above 1x. None of the
classes of section 3 covers it: E is narrowed to rectangles with no
replacement bound (amendment of 2026-12-16), and L and N mark LOD and mip
changes. A new class is added rather than widening E, because the two
changes act on disjoint draws and have different factor and pack rules: E
acts with the pack off, P never does.

- **Class P's condition.** A write sets P when, above 1x, on an unsnapped
  1- or 2-cycle texture rectangle whose tile samples a replacement, the
  footprint clamp would change a texel that its TEXEL0, or a TEXEL1 that is
  not pipelined, samples, filter weights included. Pipelined TEXEL1 reads the
  next pixel and is not clamped, so it seeds nothing.
- **Rules.** Like class L: there is no mask at factor 1 and none with the
  pack off, at any factor. Any 1x mover and any pack-off mover fails a
  landing that declares P (section 1's pack-off bullet now names L, N and P).
  At factor 1 the clamp is off by construction, and without a pack no tile is
  replaced.
- **The taint variant** is the landing plus `tools/taint-variants/rrect.patch`,
  never landing, switched at run time: `PARALLEL_RDP_HIRES_X=0xa00`
  (provenance 0x200 plus P 0x800, carried in bit 4 of the pass's replacement
  word). Upscaled passes render replaced rectangles without the clamp, as the
  base does, fetch each replaced texel a second time with the clamp, and seed
  P where the two differ. The second fetch restores the cutout and LOD flags
  it may set, so the switch changes no rendering.
  - Propagation, dumps and sidecars are class L's. A fill or copy clears the
    taint: neither samples a replaced rectangle's clamp.
  - Only the rasterizer path seeds P. The ubershader, which no lane enables,
    seeds nothing.
  - The edge clamp and copy mode's T stay as the landing has them, so a P
    mask holds no class E mover.
- **Tests, as section 9 asks of a class.**
  - The variant's P test draws the twelve rectangles of the landing's own
    test, an atlas and a wrapping tile, pack off and on, at 1x, 2x and 4x,
    with the switch off and on. P equals the samples that differ, exactly; it
    is empty at 1x and with the pack off; and at 4x every pack-on rectangle
    differs, so the switch-on render is the base's.
  - The classifier (`tools/masks/rrect_classify.py`) refuses masks for 1x and
    pack-off lanes, taint runs under the L or E switch or without the P line,
    and L and E mask directories; it fails every 1x and pack-off mover. Its
    tests pass, and each of six mutants fails at least one of them.
  - `emu.support.taint_variant_rrect` checks that the patch applies to the
    shipped tree, and in the variant that the tree is exactly the patch
    applied.
- **Not shown.**
  - 8x: the P test runs at 1x, 2x and 4x only.
  - Section 7's 8x checks.
- **Tracked since.** The variant and the classifier with its tests and
  mutants are in this repository, as the preamble of this record asks before
  a landing cites a mask rule.

## Amendment 2026-12-20: class E after `disabled` is narrowed

ADR-0035 section 5 step 2 (its amendment of 2026-12-20) snaps every
copy-mode texture rectangle under either value of the option. That landing
cites no class: it moves nothing at the shipped default, where its lanes
run.

- **Class E's copy half marks nothing now.** Its condition needs an
  unsnapped copy rectangle with no replacement bound, and none is drawn. The
  condition and the variant's seed stay as the class E amendment states
  them. They mark the clamp alone.
- **The `edge` variant's test.** Its copy rectangle is now snapped under
  both option values. The test checks that the switch neither changes nor
  taints it at any factor, as for the snapped runs. It no longer shows a
  copy-T seed, so the two mutants the class E amendment names for the copy
  rectangle (the copy seed removed, a copy write clearing the taint) are no
  longer caught by it. They change only a seed that no draw reaches.
- **A class for the narrowing itself.** None of L, N, E or P covers a
  change of snap. A lane that gated the narrowing with the option disabled
  would need one: a sample marked where the snapped and unsnapped draws of a
  copy rectangle differ in coverage or in the texel copied. Section 3
  reserves S for the reverse change (step 4: the rectangles the base build
  snaps). The narrowing defines no such class, and runs no such lane.

## Amendment 2026-12-24: class G, the native span rules

Three landings move edges on the native grid above 1x: snapped rectangles
take their native line's span, replaced rectangles cover the native pixels of
their snapped draw, and flat screen triangles end on native pixels
([ADR-0035](0035-accurate-and-enhanced-are-conditions-of-the-factor.md) and
[ADR-0011](0011-texrect-rasterization-policy.md), amendments of 2026-12-24).
They change which samples are drawn, not a sampled texel, so none of the
existing classes covers them. One class covers all three: they act through the
same span setup, and a draw is under at most one of them.

- **Class G's condition.** A native pixel sets G when it lies in a native
  column or row that holds an edge one of the rules can change:
  - a fractional edge of a snapped 1- or 2-cycle rectangle. Its left and top
    edge count with anti-aliasing only; without it neither draw covers those
    pixels. Its right and bottom edge always count: the stored coverage
    changes there, which the VI reads;
  - a fractional left or top edge of a fill rectangle;
  - a fractional edge of a replaced rectangle, and all of a replaced copy
    whose left edge is fractional, because S steps from that edge;
  - the last column of these rectangles when they read the next pixel's texel;
  - the right column and the bottom row of a screen triangle's bounding box.
    Where its slanted side is on the right, also the column before, and with a
    slope of more than a pixel per line the three native lines at its right end.

  An edge that the scissor makes counts as an edge.
- **The mask is computed on the CPU** from the draw commands
  (`tools/taint-variants/nspan.patch`, `PARALLEL_RDP_HIRES_X=0x1200`). The
  rules act on whole native pixels that the command alone determines, so no
  shader has to find them. The variant changes no shader and no draw. It
  therefore renders as the landing, and `mask` requires that it reproduces the
  **candidate's** captures and end states, where the other classes require the
  base's (section 2).
- **Propagation is coarser than section 1's.** A mark stays until an opaque
  rectangle on the native grid covers the pixel. Draws that use depth take the
  marks of their colour and their depth image over to each other, over the
  whole area they are clipped to. A mask can only be too large.
- **So its size is bounded.** A mask over more than a tenth of its capture
  decides nothing: the classifier reports `G-WIDE`, which blocks. The bound was
  set before any mask was computed.
- **Rules.** There is no mask at factor 1 and any 1x mover fails. Both pack
  modes can move: only the replaced rectangles need a pack.
- **Limit.** Marks do not pass through texture loads. TMEM is loaded from
  native RDRAM, which the rules never change. A tree that loads textures from
  the upscaled picture needs the marks extended first.
- **Tests, as section 9 asks of a class.**
  - `emu.unit.native_span_taint`, in the variant, checks the marks of single
    draws, how opaque rectangles remove them and how depth carries them.
  - The classifier (`tools/masks/nspan_classify.py`) refuses masks for 1x
    lanes, taint runs under another class's switch or without the G line, and
    other classes' mask directories. Each of its mutants fails at least one of
    its tests.
  - `emu.support.taint_variant_nspan` checks that the patch applies to the
    shipped tree and touches no shader, and in the variant that the tree is
    exactly the patch applied.
- **Not shown.** 8x, as section 7 asks of every class.

## Amendment 2026-12-24: what a tile of the game's own picture is

[ADR-0045](0045-draws-of-the-games-own-picture-sample-its-upscaled-samples.md)
replaces the copied tiles of ADR-0028 decision 10. Class F and the exception in
section 4 read on accordingly: a write is of class F when at least one of its
texture taps took an upscaled sample of a picture, and it takes the bits of the
samples it read. Class F stays reserved. No variant computes it: that landing is
judged by the native end state, which does not change, and by the scenes that
read their own picture.
