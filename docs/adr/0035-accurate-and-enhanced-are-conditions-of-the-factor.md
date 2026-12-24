# ADR-0035: Accurate and Enhanced are conditions of the upscale factor

- Status: Accepted (2026-12-16), amended 2026-12-16 (section 5 step 1),
  2026-12-20 (section 6, the texture LOD default), 2026-12-20 (replaced rectangles),
  2026-12-20 (section 5 step 2, `disabled` narrowed), 2026-12-21 (section 5
  step 3: the seam check fails, so unsnapping stays an opt-in), 2026-12-22
  (the shipped factor is chosen by device) and 2026-12-24 (snapped draws take
  the native span; flat screen triangles end on native pixels)
- Date: 2026-12-16

Code references are `file:line` at commit `3c2107010`. Paths under the
renderer omit the `mupen64plus-video-paraLLEl/` prefix; `P/` stands for
`parallel-rdp/parallel-rdp/`.

## Context

The owner decided on 2026-12-12 that presentation is Enhanced when upscaling
is on and Accurate otherwise. That says when each applies. Nothing says what
each contains.

- The VI filters, the crop, the factor, Downsampling, native texture LOD and
  native texture rectangles are separate core options today
  (`libretro/libretro.c:274-293`). The handling of interlaced modes, the size
  of the scanned frame and framebuffer effects are not options.
- Rendering above 1x differs from the 1x image in more than resolution. Read
  from the code and measured (Evidence): rectangles are snapped to native
  pixels; the frame is 640·N wide whatever the framebuffer's width, so a
  320-wide title has every second column blended; interlaced fields were
  woven one upscaled row apart; texture LOD is computed over output pixels by
  default; effects built from a framebuffer copy show native content.
- Each of these has or will have a fix. Without a contents list every fix
  would argue again whether it belongs to the default at 1x, above 1x or
  neither, and a "1x never changes" rule would have nothing to attach to.

## Decision

### 1. Accurate and Enhanced are conditions, not options

- **Accurate** is the renderer running at factor 1. **Enhanced** is the
  renderer running at factor 2, 4 or 8.
- The factor is the renderer's active factor. It is fixed when the renderer
  starts (the option is marked "restart", `libretro/libretro.c:286-287`, and
  is consumed at `rdp.cpp:582-604`). A stored option value that has not taken
  effect yet does not count.
- This record adds no preset option, renames no option and changes no stored
  setting. There is nothing to migrate.
- The tables below give what the renderer does under each condition with
  every other option at its shipped default.
- **User overrides.** Every existing option keeps working. An explicit value
  wins over a default, and a condition never rewrites a stored value.

  | Option | Acts at factor 1 | Acts above 1 |
  |---|---|---|
  | five VI filter options, crop | yes | yes |
  | hi-res textures, their filter and memory budget (`libretro/libretro.c:294-299`) | yes | yes |
  | native texture LOD | no (`P/shaders/shading.h:220-223`) | yes |
  | native texture rectangles | no (`P/shaders/shading.h:45-52`) | yes |
  | Downsampling | no (`P/video_interface.cpp:1013`) | yes |

  An option that acts only above 1 has one shipped default, and that default
  is the Enhanced content, with one dated exception: texture LOD, whose
  Enhanced value is `enabled` ahead of its shipped default (section 6). No
  option has a default that differs between the two conditions. Behaviour
  with no option (interlaced scan, frame size, fetch-bug emulation) follows
  the factor alone and has no override.

### 2. The 1x-unchanged rule

A landing of Enhanced content moves no 1x capture. Enhanced content is
anything in section 4's table, anything
[ADR-0036](0036-interlaced-modes-scan-progressively-above-1x.md) decides, and
any fix gated under
[ADR-0037](0037-provenance-masks-gate-upscaled-capture-movers.md). For such a
landing, a 1x capture taken with options O equals the previous build's 1x
capture taken with the same O, pack off and on, on every driver, for every
option combination, not only the defaults.

A landing that changes the 1x image on purpose is an accuracy change. It is
outside this record and follows
[ADR-0002](0002-protected-feature-off-property.md) and
[ADR-0025](0025-tiered-verification-and-state-relations.md) decision 2: the
divergence is deliberate, attributable and tested, and the capture hashes
change with a justification naming the change.

- For a landing of Enhanced content the gate lanes run the shipped defaults
  with the pack off and on, and one lane with every VI filter option
  disabled.
- **One exception, with a pack attached.** A fix to the replacement content
  itself changes what a pack shows at every factor, 1 included, and it is
  gated under ADR-0037. Such a fix may move a 1x capture taken with a pack
  attached, and only inside its mask, where ADR-0037 section 10 names the
  fix. With a pack attached the 1x image is the presented pass and not the
  hardware image (section 3), so this breaks no promise about Accurate
  without a pack. A 1x capture with the pack off never moves.
- No Enhanced content is keyed on "a presented pass exists". At factor 1 a
  presented pass exists whenever a pack is attached
  (`P/rdp_hires_pass_policy.hpp:26-29`,
  [ADR-0020](0020-replacement-stays-out-of-rdram.md) decision 2). Every
  Enhanced content is keyed on the factor being above 1.

### 3. Accurate

With no pack attached, Accurate's output is the hardware image and nothing
else. With a pack attached it is the presented pass at factor 1: replaced
textures, everything else as hardware.

| Setting | Accurate |
|---|---|
| Frame | 640 wide; 240 or 480 rows (NTSC), 288 or 576 (PAL); less the crop option, default 0 (`P/rdp_common.hpp:393-395`, `P/video_interface.cpp:733-736,757-775`) |
| VI AA, divot, dither filter, bilinear, gamma dither | each follows the title's `VI_CONTROL` bits; an option (default enabled) can only turn one off (`P/video_interface.cpp:1239-1256`) |
| VI vertical fetch-bug emulation | emulated (`P/video_interface.cpp:398-403`) |
| Interlaced modes | each field drawn into its own rows over the previous image |
| Rectangles | hardware rules; the snap is not read at factor 1 |
| Texture LOD | hardware rules; the LOD option is not read at factor 1 |
| Framebuffer effects | native content; tiles ([ADR-0028](0028-one-machine-two-outputs.md) decision 10) never apply |
| Downsampling | ignored |

### 4. Enhanced

| Setting | Before the landings named here | Enhanced | Arrives with |
|---|---|---|---|
| Frame width | 640·N for every title | framebuffer sample density where section 7's conditions hold, else 640·N | the scanout landing |
| Frame height | 240·N or 480·N (NTSC), 288·N or 576·N (PAL) | unchanged | — |
| Interlaced modes | fields woven one upscaled row apart | progressive scan of the upscaled frame | [ADR-0036](0036-interlaced-modes-scan-progressively-above-1x.md) |
| Rectangles | section 5, first table | section 5 | the edge clamp, then the seam check |
| Texture LOD | shipped default: over output pixels | over native pixels (section 6) | the default's own landing |
| VI AA, divot, dither filter, gamma dither | follow `VI_CONTROL`, at upscaled sample pitch | unchanged | — |
| VI bilinear | follows `VI_CONTROL` | unchanged; the scanout landing may not change it | — |
| VI vertical fetch-bug emulation | not emulated above 1x | unchanged | — |
| Framebuffer effects | native content | the tile switch of ADR-0028 decision 10 stays; its default is off until the tile landing's own record states its pass criterion and that criterion is met, then on | the tile landing |
| Downsampling | off | off; not part of Enhanced (section 8) | — |

**The vertical fetch bug is emulated at factor 1 only, by decision.**

- *What it is.* When a mode's Y step is below one framebuffer line a row,
  two output rows can read the same framebuffer line. On the last such row
  the hardware's vertical filter takes its lower line from a wrongly
  filtered copy of it (`P/shaders/vi_scale.frag:117-132`,
  `P/shaders/vi_fetch.frag:92-122`).
- *At factor 1* Accurate is the hardware image, so the fault is reproduced
  (`P/video_interface.cpp:398-403`).
- *Above 1x* the renderer has never emulated it, and Enhanced keeps that.
  The fault belongs to native lines: on the upscaled grid the same test
  would fire on upscaled rows, a pattern the hardware never draws, so there
  is no hardware behaviour to be faithful to. And Enhanced is not bound to
  the hardware image, so it has no reason to add a visible fault.
- This is an explicit exception to "the same pipeline at scale N"
  (Relation to other records).

### 5. Rectangles

The snap to native pixels is decided per RDP command, not per cycle type
(`P/rdp_rect_setup_policy.hpp:45`, `P/rdp_tex_rect_policy.hpp:44-45`,
`P/rdp_hires.cpp:1530`). At factor N above 1 with the default options:

| Primitive | No replacement bound | TEXEL0 replacement bound |
|---|---|---|
| Fill Rectangle, any cycle type | snapped | snapped |
| Texture Rectangle Flip | snapped | snapped ([ADR-0011](0011-texrect-rasterization-policy.md) decision 3) |
| Texture Rectangle, copy mode | snapped | unsnapped (ADR-0011 decision 2) |
| Texture Rectangle, 1-cycle or 2-cycle | snapped | unsnapped (ADR-0011 decision 1) |

- ADR-0011's decisions stay in force. In this record **unsnapping** means
  only the first column of the last row: unreplaced, non-flip Texture
  Rectangle commands in 1-cycle or 2-cycle mode. Every other snapped cell
  stays snapped under both conditions.
- **The option.** The opt-in is the existing
  `parallel-n64-parallel-rdp-native-tex-rect`
  (`libretro/libretro.c:292-293,931-936`); `enabled`, which is snapped, stays
  the shipped default. Today `disabled` also unsnaps unreplaced copy-mode
  texture rectangles and applies no edge clamp
  (`P/rdp_tex_rect_policy.hpp:44`).
- **Order.**
  1. *The edge clamp lands.* An unsnapped rectangle then cannot sample a
     texel outside the footprint it reads at 1x.
     - **Scope.** The clamp acts only on unreplaced texture rectangles in
       1-cycle or 2-cycle mode that are drawn unsnapped: the draws the
       option unsnaps. Copy-mode, fill and flipped rectangles never reach
       it. Replaced rectangles keep their replacement addressing. A clamp
       wider than this adds a row to section 4 first.
     - **At the shipped defaults it moves no capture**, because no such draw
       exists there. Its landing shows that: every default-option capture
       at every factor is byte-identical.
     - **Its mask rule** (class E,
       [ADR-0037](0037-provenance-masks-gate-upscaled-capture-movers.md))
       runs on a lane with the option disabled, which the adapters can set
       (`tools/adapters/retroarch_interactive_session.sh:714`). A mask run
       on the default lanes would be empty and prove nothing.
     - The clamp's landing adds its own dated amendment to ADR-0011 that
       states the clamp. This record does not amend ADR-0011.
     - The same landing narrows class E in ADR-0037 to the clamp's scope,
       by a dated amendment there. Class E as reserved marks any write with
       a tap outside its primitive's native footprint, which is wider than
       the clamp reaches; a mask wider than the fix would excuse movers on
       draws the clamp never touches.
  2. *`disabled` is narrowed.* From this step `disabled` unsnaps only what
     this record calls unsnapping. A user who stored `disabled` sees
     unreplaced copy strips snap again. Nothing is migrated: nothing before
     the first release owes backward compatibility. The landing declares
     the change and re-mints any capture taken with the option disabled.
     This is part of the edge clamp's landing or a landing of its own after
     it; step 3 does not start before it.
  3. *The seam check passes.* On 2D-heavy titles, with the option disabled,
     no rectangle seam appears that the snapped image does not have. The
     check includes a census of rectangle commands over more titles than the
     four measured so far (Evidence). This is not yet a gate: it names no
     titles, no scenes and no detector. The landing that changes the default
     amends this record first with the seam check's titles, its scenes, how
     a seam is detected and where the result is written.
  4. *The shipped default becomes `disabled`.* Only then is unsnapping part
     of Enhanced. Until then it is a user's opt-in. Mask class S gates this
     landing, beside the seam check.
- **Accurate never unsnaps.** The snap bit is read only above 1x, so this
  holds by construction.

### 6. Texture LOD

- Enhanced computes texture LOD over native pixels at scale: the option
  `parallel-n64-parallel-rdp-native-texture-lod` at `enabled`. The bit it
  sets (`P/rdp_triangle_setup_policy.hpp:22`,
  `P/rdp_tex_rect_policy.hpp:46-47`) multiplies the texture interpolation
  step by the factor, so LOD derivatives span one native pixel
  (`P/shaders/shading.h:220-223`). LOD is computed from derivatives one
  native pixel wide, taken at the upscaled sample's own position, so under
  perspective a sample can select a slightly different level than the 1x
  pixel that contains it.
- The shipped default is `disabled` today (`libretro/libretro.c:290-291,
  924-929`): LOD is computed over output pixels.
- The capture adapters pin `enabled`
  (`tools/adapters/retroarch_interactive_session.sh:726`,
  `tools/adapters/retroarch_stdin_session.sh:418`). So the upscaled lanes
  already gate the Enhanced value, and a player at the defaults gets the
  other one.
- Changing the shipped default to `enabled` is its own landing, after the
  landing that corrects replacement LOD at upscaled factors. Its gates: the
  1x-unchanged rule; the state relation of section 10; and, with the adapters
  no longer pinning the option, every upscaled capture equal to its existing
  reference. No capture is re-minted, because the references were taken with
  `enabled`.
- **Until that landing** the lanes gate a value no player at the defaults
  runs. A fix gated under ADR-0037 that lands in that time also runs its
  mask rule on one lane at the shipped value, `disabled`, or its record says
  the shipped value is unverified.
- **Lanes run shipped values.** Once that landing is in, a gate lane that
  pins any option to a value other than its shipped default names the value
  in its condition and is not evidence for Enhanced.

### 7. Scanning out at framebuffer sample density

Above 1x the frame is 640·N wide for every title. A 320-wide framebuffer has
320·N samples a row, so every second column of the frame is a blend of two
samples, and a frontend that shows the frame at 320·N columns must choose
between a sample and a blend at every pixel (Evidence).

- **Conditions.** The scanout landing reduces a frame's width only when all
  of these hold:
  1. every scanned line has the same X add and X start. This core feeds no
     per-line VI registers today, so they always do
     (`P/video_interface.cpp:249-296`; `begin_vi_register_per_scanline` has
     no caller outside the vendored renderer);
  2. 1024 divided by the X add is a whole number R above 1;
  3. the scaled X start, N times the register's value, is a whole multiple of
     1024. Output column c of the active area is then a pure framebuffer
     sample exactly when c is a multiple of R (`P/shaders/vi_scale.frag:
     112-114,136,145`);
  4. the scaled left edge and both scaled clamp edges of the active area are
     multiples of R. For R = 2 this always holds: the edges are whole native
     columns times the factor, and every factor above 1 is even.

  Any other frame is scanned at 640·N as today. A whole-number ratio alone is
  not enough.
- **What is kept.** The new frame is 640·N / R wide. Its pixel at column x is
  the old frame's pixel at column R·x, gamma-dither noise included: the noise
  keeps its 640·N-grid seed, so new column x is seeded as old column R·x was
  (`P/shaders/vi_scale.frag:109-110`, `P/shaders/noise.h:29-36`).
- **Height is not touched.** A vertical ratio that is not a whole number
  keeps the VI's vertical filter. The crop option keeps its meaning, applied
  to the new frame.
- **Check, exact, per factor and per driver.** With `old` the previous
  build's capture and `new` the landing's, same options, crop 0:
  `new(x, y) == old(R·x, y)` for every pixel; `new` is byte-identical across
  drivers; a frame outside the conditions is byte-identical to `old`.
- **With a crop the check does not apply.** The crop is computed from the
  frame's shape (`P/video_interface.cpp:757-775`), so a reduced frame is
  cropped differently from the 640·N frame and the relation above does not
  hold pixel for pixel. The scanout landing states what a crop does to the
  reduced frame and adds a check for it, or records cropped frames as
  unverified.
- 1x is not reduced: Accurate keeps the 640-wide frame.

### 8. Downsampling

- Downsampling is ignored at factor 1 (`P/video_interface.cpp:1013`), so it
  cannot move an Accurate capture.
- An upscaled frame downsampled to 1x size is Enhanced, not Accurate: it
  follows the scanout reduction and the progressive scan.
- Each 2:1 step is a linear blit whose rounding Vulkan leaves to the driver
  (`P/video_interface.cpp:1026-1031,1058-1061`). With Downsampling on, the
  output is covered by no gate and no cross-driver claim. No gate lane and no
  recorded run sets the option. No fix is planned.

### 9. Captures

- In this record a **capture** is the core's presented frame at its own size,
  before any frontend scaling.
- The adapters in the tree capture the frontend's viewport, at a size that
  the adapters or the capture profile set
  (`tools/adapters/retroarch_interactive_session.sh:681-689`). A viewport
  capture of an upscaled frame is a resample of it. Viewport
  captures keep gating what they gate today.
- Every check this record and ADR-0036 name is on captures as defined here.
  The tool that takes them is tracked in this repository before the first
  landing that cites such a check
  ([ADR-0025](0025-tiered-verification-and-state-relations.md) decision 7).
- Capture size follows the frame: after the scanout landing it differs by
  title and can change inside a session when a title changes mode.

### 10. Determinism

- A condition and every option in it are presentation. They never change
  machine state: the end state at any factor equals the 1x end state
  (ADR-0025 decision 3), a state saved under one condition loads under the
  other, and netplay peers and run-ahead instances may differ in condition.
- No landing named here adds a savestate field. The `PRVI` chunk
  (`docs/SAVESTATE_FORMAT.md:322-343`) is unchanged.
- Anything a fix remembers between frames is display persistence: never
  saved, and on a load either dropped or rebuilt from the loaded machine
  state.
- Each landing runs the 1x-and-N state relation.

## Relation to other records

- **[ADR-0028](0028-one-machine-two-outputs.md) decision 11.** This record
  does not amend ADR-0028.
  - It relies on two clauses. "The 1x VI output is the hardware image" is
    this record's Accurate with no pack attached. The down-filtered
    comparison at scale N being "a diagnostic for review, never a gate" is
    kept as it is.
  - It conflicts with one clause: "The image at scale N is the same pipeline
    on the N-times sample grid". Under this record and ADR-0036 three things
    in the VI differ from the 1x pipeline by decision:
    - the frame width, once the scanout landing is in (section 7);
    - the scan of interlaced modes (ADR-0036);
    - the vertical fetch-bug emulation, which runs at factor 1 only. It is
      in force today and is an explicit 1x-only exception, with its reason
      in section 4.

    Rectangle snapping above 1x is a renderer difference of the same kind:
    a snapped rectangle is drawn on the native grid, not the N-times grid.
    It is in force today, under ADR-0011, and section 5 later removes it for
    one class of draw.
  - ADR-0028 is itself Proposed, so the clause is edited there to name
    these exceptions; no amendment record is needed. This record is
    Accepted with that edit or after it, not before.
  - It depends on one more: "Scanout receives the register writes of a field
    with their lines and renders one band per change". When that feeds
    per-line registers, section 7's first condition decides per frame.
- **ADR-0028 decision 10.** The tile switch stays, with the off state it
  requires. This record sets its default under Enhanced and adds that tiles
  never apply at factor 1. As written, decision 10 says "the presented pass
  copies that rectangle", and with a pack attached a presented pass exists
  at factor 1, so it would apply tiles there. Decision 10 is edited with
  decision 11 to say tiles apply only above factor 1.
- **[ADR-0011](0011-texrect-rasterization-policy.md).** Its decisions are
  unchanged. Section 5 covers only what ADR-0011 leaves snapped. The edge
  clamp's landing amends ADR-0011 itself.
- **[ADR-0002](0002-protected-feature-off-property.md),
  [ADR-0020](0020-replacement-stays-out-of-rdram.md),
  [ADR-0025](0025-tiered-verification-and-state-relations.md).** Unchanged.
  For landings of Enhanced content, section 2 applies ADR-0002's property to
  every option combination at factor 1. A deliberate 1x change stays under
  ADR-0002 and ADR-0025 decision 2.
- **[ADR-0036](0036-interlaced-modes-scan-progressively-above-1x.md)** holds
  the interlaced scan.
- **[ADR-0037](0037-provenance-masks-gate-upscaled-capture-movers.md)**
  holds the masks that gate the fixes which move upscaled captures.

## Consequences

- "Accurate" becomes a testable statement: no Enhanced landing moves a 1x
  capture, under any option combination. Accuracy landings still change the
  1x image, under their own records.
- A frontend sees the frame width change between titles and inside a session
  once the scanout landing is in. The reported aspect ratio does not change
  (`libretro/libretro.c:715-721`), so the displayed shape is the same;
  shaders, recordings and integer scaling see the new size.
- Until the LOD default's landing, the shipped default and Enhanced differ in
  one setting that moves upscaled pixels. The lanes gate Enhanced, and a
  mask-gated fix that lands in that time runs one lane at the shipped value
  or says it did not (section 6).
- A user who set native texture rectangles to `disabled` loses unsnapped copy
  strips when `disabled` is narrowed (section 5, step 2).
- Enhanced carries one opt-in that is not part of it (unsnapping). The seam
  check of section 5 step 3 failed, so the order stops after step 2 and step 4
  does not land (amendment 2026-12-21).

## Verification

Each landing named here states which of these it ran:

- the 1x-unchanged lanes of section 2, on every driver;
- the 1x-and-N state relation;
- the landing's own check: section 7 for the scanout landing, ADR-0036's
  gates for the interlaced scan, a mask of ADR-0037 for the edge clamp,
  unsnapping and framebuffer-effect tiles;
- for a landing gated by a mask, its 8x check and what it leaves unverified
  at 8x and on interlaced scenes (ADR-0037 section 7);
- upscaled captures byte-identical across drivers after the landing.

## Evidence

- **Frame width and the frontend's choice.** One 320-wide scene at 4x, pack
  off, two frames, on two Mesa drivers (RADV and ANV). The core's frame was
  2560×960 and byte-identical on both. In the frontend's 1280×960 viewport
  capture, each of 1,228,800 pixels equalled one of the two frame columns it
  covers. Of the 594,896 pairs whose columns differ, one driver showed the
  blended odd column in 120,021, always in the same 238 of 1,280 columns
  (every fifth); the other showed it in 260,612, varying by row in 946
  columns. So the viewport capture differs by driver while the core's frame
  does not. One scene and one factor; 2x and 8x were not measured.
- **Rectangles.** RDP command dumps of four titles (16 dumps, 4,804 frames),
  counting pixels touched after the scissor. Outside fill mode, unreplaced
  1-cycle and 2-cycle texture rectangles were about 9% of rectangle pixels in
  Mario Kart 64 and 32% in Majora's Mask, half of the latter minified with
  bilinear filtering. In the Paper Mario and Super Mario 64 dumps every
  texture rectangle was copy mode. Four titles are not the library, which is
  why the seam check carries a wider census.
- **Texture LOD, snapping, Downsampling, the options.** Read from the code at
  the lines cited. Not run.
- **Interlaced modes.** See ADR-0036.
- **Not verified.** The scanout reduction is not designed or built: section 7
  states its conditions and its check, nothing more. Cross-driver identity of
  upscaled captures has been shown on one scene at 4x only. No tool in the
  tree takes a capture as section 9 defines it. The edge clamp's scope in
  section 5 is read from the clamp as implemented, which is not landed and
  was not run for this record; the narrowing of `disabled` in step 2 is not
  implemented.

## Amendment 2026-12-16: section 5 step 1, the edge clamp's landing

Step 1 lands with the texture rectangle edge clamp (ADR-0011, amendments of
2026-12-16). Section 5 stands except where this amendment says otherwise.

- **The landing also changes copy-mode rectangles.** Step 1's scope says
  copy-mode rectangles never reach the clamp, and they still do not. A test
  of the copy path under `disabled` found something else: an unsnapped copy
  rectangle with a fractional T origin showed, at 2x and 4x, a texel row its
  1x image never shows. Copy mode took S once per native pixel but T at
  every upscaled row. The same landing makes it take T at its native line,
  under the clamp's conditions: above 1x, unsnapped, no replacement bound.
- **What `disabled` does from this landing**, at factor N above 1, for draws
  with no TEXEL0 replacement bound:

  | Primitive | `disabled` before | `disabled` from this landing |
  |---|---|---|
  | Texture Rectangle, 1-cycle or 2-cycle | unsnapped, no clamp | unsnapped, edge clamp |
  | Texture Rectangle, copy mode | unsnapped; S per native pixel, T per upscaled row | unsnapped; S per native pixel, T per native line |
  | Fill Rectangle; Texture Rectangle Flip | snapped | snapped |

  - A copy rectangle's edges are placed exactly where they were. Its S still
    advances one texel step per native pixel width, counted from the
    rectangle's left edge. Its T is the native pass's T for the line.
  - No sample shows a texel outside the rectangle's 1x texel range, and
    every sample shows its native line's T: at 2x and 4x, nine copy
    rectangles with fractional edges and fractional S and T origins
    (`emu.unit.tex_rect_copy_bleed_lavapipe`). 8x was not run for copy mode.
  - The option keeps its meaning: `disabled` unsnaps the same rectangles as
    before, and `enabled` snaps them all. No option is added.
- **Replaced rectangles are unchanged** in every row, including a replaced
  copy rectangle, which keeps the upscaled row's T for the replacement path
  (ADR-0011 decisions 1 and 2). Clamping replaced rectangles is a separate,
  queued change.
- **At the shipped defaults the landing moves no capture.** Snapped
  rectangles reach neither change. The copy test pins its snapped 4x images
  to digests the renderer drew before the landing, and they match on the
  shader banks before and after it.
- **Class E covers both changes** ([ADR-0037](0037-provenance-masks-gate-upscaled-capture-movers.md),
  amendment of 2026-12-16).
- **Step 2 is not part of this landing**, and this amendment does not change
  it. Until step 2 lands, `disabled` keeps unreplaced copy rectangles
  unsnapped, as in the table above.
- **Out of scope:** with the option `enabled`, a copy rectangle with a
  fractional top or left edge is drawn at upscale one native pixel late, and
  loses its first row or column, against its 1x image. That is a fault of the
  snapped path, observed by the same test, and is left to its own change.

## Amendment 2026-12-20: section 6, the texture LOD default's landing

The shipped default of `parallel-n64-parallel-rdp-native-texture-lod` is now
`enabled`: it is the first value the core declares, and the value the core
uses when the frontend reports none. Section 1's one dated exception ends
here. No option now has an Enhanced value that differs from its shipped
default.

- **The gated configuration and the shipped default now match.** The capture
  adapters and the benchmark runner no longer pin the option, so lanes and
  fps runs take the core's default, the value a player at the defaults gets.
  Section 6's rule that a lane pinning another value names it in its
  condition applies from this landing.
- **What a player sees.** Above 1x, LOD is computed over native pixels, as on
  the console: mipmapped surfaces select the level their 1x pixel selects,
  give or take the perspective difference section 6 describes, instead of a
  level finer by log2 of the factor. At 1x the option does not act, so 1x
  output and emulated state are unchanged by construction.
- **Expected movers: none.** Every upscaled reference was taken with the
  option pinned `enabled`, so with the pin removed each upscaled capture
  equals its reference. No capture is re-minted.
- **Older cores under the new runner** take their own default, `disabled`. A
  comparison that runs a core from before this landing with the current
  adapters or benchmark runner names that difference.

## Amendment 2026-12-20: replaced rectangles

The queued clamp for replaced rectangles (amendment of 2026-12-16, "Replaced
rectangles are unchanged") lands as ADR-0011's amendment of 2026-12-20.

- **At factor N above 1, pack on,** a replaced, unsnapped 1- or 2-cycle texture
  rectangle no longer filters replacement texels outside its native footprint.
  The clamp acts on replacement taps, not on the sample position, so the
  replacement detail inside the footprint stays.
- **It moves pack-on captures at the shipped defaults.** Replaced 1- and
  2-cycle rectangles are unsnapped with `native_resolution_tex_rect` on
  (ADR-0011 decision 1), so the default options reach it at 2x, 4x and 8x.
- **Factor 1 and pack off do not move** (section 2): the clamp runs only above
  1x, on replaced tiles, in the replacement shader variants.
- **Its mask class is P** ([ADR-0037](0037-provenance-masks-gate-upscaled-capture-movers.md),
  amendment of 2026-12-20).
- The table of the 2026-12-16 amendment is for draws with no replacement bound
  and does not change.

## Amendment 2026-12-20: section 5 step 2, `disabled` is narrowed

Step 2 lands on its own, after the edge clamp and before the seam check. From
this landing `disabled` unsnaps only what section 5 calls unsnapping:
unreplaced, non-flip texture rectangles in 1-cycle or 2-cycle mode.

- **The change.** `P/rdp_tex_rect_policy.hpp` sets the snap on every
  copy-mode texture rectangle, whatever the option. Before, it set the snap
  on flipped rectangles and, with the option `enabled`, on every rectangle.
  No shader changes, so the shader bank is the same.
- **At factor N above 1, for draws with no TEXEL0 replacement bound**, the
  2026-12-16 table becomes:

  | Primitive | `enabled` (default) | `disabled` before | `disabled` from this landing |
  |---|---|---|---|
  | Texture Rectangle, 1-cycle or 2-cycle | snapped | unsnapped, edge clamp | unsnapped, edge clamp |
  | Texture Rectangle, copy mode | snapped | unsnapped; S per native pixel, T per native line | snapped |
  | Fill Rectangle; Texture Rectangle Flip | snapped | snapped | snapped |

  - A snapped copy rectangle takes its span and its first S from the native
    line, so it draws its 1x image scaled. That is the snapped path as it
    stands, not a new one: a copy rectangle under `disabled` now draws what
    it draws under `enabled`.
  - Copy mode's T at the native line (amendment of 2026-12-16) acted only
    on unsnapped copy rectangles with no replacement. None is drawn now. Its
    code stays, so the shader bank is unchanged, but it no longer acts.
- **Replaced rectangles are unchanged.** A copy rectangle whose TEXEL0
  replacement is bound has its snap lifted under either value, as before
  (ADR-0011 decision 2), and its fractional bottom edge is rounded up, as
  before. The renderer's diagnostic counters count it differently under
  `disabled`: as a lifted snap (`texrect_snap_lifts`, and a snapped
  round-up), not as an unsnapped copy round-up.
- **Where it changes nothing:**
  - with the option `enabled`, which is the shipped default: every
    rectangle is snapped there, before and after;
  - at 1x: the snap is read only above 1x;
  - in RDRAM and emulated state at any factor: the native pass of an
    upscaled run does not read the snap (ADR-0020).
- **Captures.** No capture taken at the shipped defaults moves. Above 1x
  under `disabled`, unreplaced copy-mode rectangles move. No reference
  capture is held with the option disabled. The lanes that set it, those of
  the batch that landed the edge clamp, ran the base and the candidate side
  by side, and no golden was taken from them. So nothing is re-minted.
- **Evidence.**
  - `emu.unit.rdp_tex_rect_policy` checks the snap for every cycle type,
    flip and option value: only a non-flip 1-cycle, 2-cycle or fill
    rectangle with the option disabled is unsnapped.
  - `emu.unit.hires_tex_rect_lift` checks that a replaced copy rectangle
    reports a lifted snap under both values.
  - `emu.unit.tex_rect_copy_snap_lavapipe` checks that, with the option
    disabled, every copy-mode and flip case at 2x and 4x equals its 1x image
    scaled. The cases have fractional edges, and one has a fractional T
    origin.
  - `emu.unit.tex_rect_copy_bleed_lavapipe` checks that its nine copy
    rectangles at 2x and 4x with the option disabled equal their 1x image
    scaled. That is stronger than the bleed property it checked while they
    were unsnapped.
  - 8x is not run for copy mode.
- **No mask class is cited.** The lanes run at the shipped default, where
  this landing changes nothing, so a mover there fails the landing. Gating
  the `disabled` change on game captures would need a class for a change of
  snap. ADR-0037 reserves S for that, for step 4, and does not implement it.
  Step 3's seam check takes its `disabled` captures from this build.

## Amendment 2026-12-21: section 5 step 3, the seam check fails

The seam check ran once, and it failed. Unsnapping does not join Enhanced:
step 4 does not land, the shipped default stays `enabled`, and `disabled`
stays a user's opt-in with the narrowed meaning of step 2.

- **What ran.** The check took every censused scenario that draws textured
  1-cycle or 2-cycle rectangles. That is 131 scenes, where a scene is a
  selection and a scenario. It captured each scene with the option `enabled`
  (E) and `disabled` (D) at 1x, 2x and 4x, pack off, on RADV, with the core
  built from `46b86f0fe` (the build of step 2). n came from the measured VI
  scale of each scene's 1x capture. A seam is a connected run of pixels where
  D leaves the hull of E and of the 1x capture scaled by n. 8x was not run.
- **Result.** There were 456 valid pairs and 0 invalid, and the check found
  885 seams in 39 scenes: 415 distinct features. Each is one-sided: none
  appears with E tested against D. By kind there were 492 on text, 250 on
  HUD and menu icons and 143 on menu panels and pictures. They span Ocarina
  of Time, Majora's Mask, Paper Mario, Mario Kart 64, Pokemon Stadium 2 and
  the play corpus. Six titles had none.
- **What the seams are.** Two things were seen by eye in the enlarged E, D and
  1x triplets.
  - **Broken rectangle joins.** These are the seams step 3 is about. Examples
    are the top row of Mario Kart 64's game-select text boxes, the joins
    between course-thumbnail strips, the bottom edge of a Paper Mario menu
    picture, the joins between Pokemon Stadium 2 panels, and the edges of
    Ocarina of Time's minimap and rupee icon.
  - **Bright halos around glyphs and icons.**
- **Mechanism.** Unsnapped, an affected rectangle is sampled per upscaled
  sample instead of per native pixel. Bilinear filtering of alpha textures at
  sub-texel positions makes the halos. Rectangles placed edge to edge stop
  meeting on the upscaled grid. In one Pokemon Stadium 2 scene this changed
  1.09M of 1.23M pixels. The halo mechanism is inferred from the captures.
- **Detector.** Detecting again from the stored captures reproduced all 885
  seams, and E against itself gave none. The detector is not specific to
  rectangle edges: two factors of E against each other give seams too. So the
  ruling rests on what the triplets show, not on the count.
- **No narrower flip.** Every component class has seams D adds, so no class
  can be unsnapped alone. A rule the renderer could state, such as unsnapping
  only point-sampled rectangles or only rectangles that touch no other,
  would need a census per draw. That census is not run.
- **Not reviewed.** The GoldenEye scenes (VI horizontal scale 2.909) and the
  Resident Evil 2 scene with mixed framebuffer widths could not be checked
  from their geometry. Their pairs went to review by eye. They were not
  reviewed, because the check had already failed.
- **Record.** The contact sheet of the 20 worst seams and 5 random ones has
  sha256 `747ff9caf2f93508ae86a32feb399476cb8a0dabc0ec6225abbe0888901f3631`.
  The sheet of the unreviewed pairs has sha256
  `315e56c099c5f4b226ef58b0188501f3428a15253935e7fb8b615f2bc897db27`. Both
  are kept with the integration records, not in this repository.
- **The opt-in.** The description of `native-tex-rect=disabled` gains a
  warning that it may add halos or seams on text and HUD at 2x and above.
  That text lands with a later core change, not with this record.

## Amendment (2026-12-22): the shipped factor is chosen by device

The shipped default of the factor was 1x, so a player at the defaults got
Accurate. It becomes `auto`, resolved once when the renderer starts:

| Device | Factor | Condition |
|---|---|---|
| discrete GPU with 3.5 GiB of device-local memory or more | 4x | Enhanced |
| integrated GPU, smaller discrete GPU, any other type | 2x | Enhanced |
| software renderer (CPU device) | 1x | Accurate |

- **Why not one factor.** A factor must hold full speed with room to spare,
  and no single one suits both kinds of device. Unthrottled frames per second
  on a 2-CU integrated GPU (RADV, dynamic recompiler, paraLLEl-RSP, one scene
  per game, median of 2 runs of 600 frames):

  | Scene | 1x | 2x | 4x |
  |---|---|---|---|
  | Ocarina of Time | 323 | 238 | 91 |
  | Majora's Mask | 266 | 294 | 107 |
  | Super Mario 64 | 426 | 211 | 59 |
  | Mario Kart 64 | 337 | 226 | 72 |
  | Banjo-Kazooie | 356 | 212 | 73 |
  | Conker's Bad Fur Day | 281 | 193 | 71 |
  | Perfect Dark | 303 | 163 | 50 |
  | Paper Mario | 264 | 192 | 71 |
  | Paper Mario with a pack | 211 | 141 | 51 |

  At 4x three of nine rows miss 60; at 2x the slowest run was 138. A discrete
  mid-range card ran 4x at about 170 to 280 in earlier measurements. 2x was
  not measured on any other integrated GPU.
- **Unchanged.** Accurate and Enhanced stay conditions of the active factor,
  not options. `1x` is Accurate, one choice away. An explicit factor always
  wins, and the fit to the device's limits still lowers a factor that does not
  fit. The core logs what `auto` picked and from what.
- **The memory limit is a judgement**, not a measurement: it keeps old
  low-end cards at 2x. No card near it was measured.
- **Hi-res replacement ships enabled.** Without a pack for the game nothing is
  attached, so the output is that of the option off, and a missing pack is
  only logged. Its cost is within the noise of the measurement: 251 against
  258 frames per second (Ocarina of Time), 212 against 211 (Super Mario 64) and
  228 against 227 (Mario Kart 64) at 2x, median of 4. A pack attaches the presented pass as before.
- **Runs name both.** These two defaults depend on the host, so the runners,
  the adapters, the benchmark, conformance and the sweep always write a scale
  and a hi-res setting (`Declaration.pin_presentation`). No lane or golden
  changed what it runs.

## Amendment (2026-12-24): snapped draws take the native span

- **The fault.** A snapped draw is shaded once per native pixel, at the
  pixel's first upscaled sample. Only copy-mode rectangles took their span
  from the native line. The others evaluated it on the upscaled grid, where a
  fractional left or top edge lies past that first sample, so the native
  column or row that contains the edge was not drawn. With anti-aliasing the
  hardware draws it: any covered sample counts. Small stars and sparks at
  fractional positions lost a column, a row, or everything.
- **The rule.** Every snapped draw takes coverage, row validity, span ends and
  the length its LOD and next texel depend on from its native line. Above 1x
  it is its 1x image scaled, whatever the cycle type and the anti-aliasing.
- **Scope.** Rectangles that section 5 keeps snapped. Unsnapped rectangles and
  triangles do not change, and 1x does not evaluate the snap.
- **Check.** `emu.unit.tex_rect_copy_snap_lavapipe` compares 2x and 4x with the
  pinned 1x image for 1- and 2-cycle anti-aliased rectangles, flipped ones and
  ones thinner than a pixel.

## Amendment (2026-12-24): flat screen triangles end on native pixels

- **The fault.** Games also draw bars and panels as two right triangles whose
  legs run along the screen axes, with corners at quarter pixels. Without
  anti-aliasing the hardware draws a pixel when its first sample is covered, and
  draws it whole, so a right or bottom edge reaches the end of its pixel. Above
  1x the rectangles beside such a bar stay on the native grid (section 5), but
  the triangles ended at their fractional corner and left a strip of background
  up to three quarters of a native pixel wide.
- **The rule.** Above 1x such a triangle also fills the rest of the native
  pixels in its right column and bottom row, but only of those whose first
  sample it covers itself. The span setup finds them with the native pass's own
  arithmetic. Two triangles that form a bar fill its whole edge between them. One
  drawn alone, such as the head of an arrow, gets nothing the console does not
  draw: filling its whole box would cut its tip off square. On a native line
  whose right column it draws, it is filled from its slanted edge to the end of
  that column. With a slope of several pixels per line, that line of a single half
  looks as it does at 1x.
- **Edges only move outwards.** A left or top edge between pixels starts one
  native pixel later at 1x. Moving it in would open a gap to a neighbour that
  shares the edge and is not selected. So the result is not the 1x image scaled:
  left and top edges keep their upscaled position.
- **Which draws.** `P/rdp_screen_triangle_policy.hpp` selects them from the
  command and the modes: one horizontal, one vertical and one slanted side, 1-
  or 2-cycle, and nothing the added part could show wrongly: no anti-aliasing,
  texture, alpha test, depth test or update, no blending with the picture, and
  no shade that changes (it would run on past its last value and wrap).
- **Not solved: a neighbour that is not selected** and starts at the bar's
  right or bottom edge. Both draw the pixels that the bar now fills. If the
  neighbour is see-through and drawn later, it blends with the bar there instead
  of the background. If it is drawn before the bar, it loses up to three quarters
  of a native pixel, which can be most of a thin line. At 1x the bar owns those
  pixels too, in both cases.
- **Not solved: the top corner of a few bars about a pixel wide.** If the top
  edge lies between lines, the strip beside the rows above the first whole line
  can stay empty, because no half both draws the right column at 1x and reaches it
  in those rows. 1x does not draw these rows at all.
- **Scope.** All other triangles keep the upscaled grid. 1x does not evaluate
  the rule.
- **Check.** `emu.unit.rdp_screen_triangle_policy` (the selection) and
  `emu.unit.screen_triangle_footprint_lavapipe`: edges at 2x and 4x, and at 8x in
  the heavy tier; bars beside other shapes without a gap; single halves against
  1x; and anti-aliased, blended, shaded, textured and very thin bars that do not
  change.
