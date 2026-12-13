# RDP feature coverage counters

`PARALLEL_RDP_COVERAGE=<path>` makes the renderer count which RDP features a
session's command stream uses and write the counts as one JSON document. The
regression runner sets it per scenario with `--rdp-coverage`, and
[`tools/regression/rdp_coverage.py`](../tools/regression/rdp_coverage.py)
turns a run's files into per-scenario data and a summary. The purpose is a
coverage map of the scenario corpus: which features each scenario exercises,
and which features no scenario exercises.

Code: [`rdp_coverage.hpp`](../mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_coverage.hpp)
and `rdp_coverage.cpp` beside it; tests:
`tests/emulator_behavior/emu_unit_rdp_coverage_test.cpp` and
`support/emu_regression_rdp_coverage_contract.py`.

## What a count means

Every counter is decided on the CPU, from the command stream and the
renderer's decoded state at the moment a primitive is queued or a texture load
runs. The CPU does not know which pixels a primitive covers, which texels it
samples or which pixels pass a test. So a primitive counter means
**"primitives whose state enables X"**, not "pixels where X happened": an
alpha-compare primitive may reject no pixel, an LOD primitive may never leave
level 0, a primitive may cover no pixel at all. Use the counts to find out
whether a feature is reached and how often, not how much of the image it
shaped.

Combiner selectors count as read when they appear in any of the A, B, C or D
inputs of a cycle that runs, whatever the other inputs are (the renderer's own
test for texture use). The 1-cycle pipeline runs the second combiner cycle
(SetCombine's `*_1` fields) and the first blender cycle; 2-cycle runs both
of each. Copy and fill primitives have none of the 1/2-cycle features.

Counts start when the first renderer is created in the process and accumulate
over every renderer instance until the process exits (one scenario = one
RetroArch process). The hi-res totals restart when a replacement provider is
attached, which the core does once at load.

## Counters

Names are the keys of the document's `counts` object.

### Primitives

| Counter | Counts |
|---|---|
| `prim.total` | Primitives queued: triangles, fill rectangles, texture rectangles (flipped or not). |
| `prim.<shape>.<cycle>` | Primitives by command and cycle type. Shapes: `triangle`, `fill_rect` (FillRectangle), `tex_rect` (TextureRectangle), `tex_rect_flip`. Cycles: `cycle1`, `cycle2`, `copy`, `fill`. A copy rectangle is `prim.tex_rect.copy` or `prim.tex_rect_flip.copy`; a fill-mode fill is `prim.fill_rect.fill`. |
| `shape.<shape>`, `cycle.<cycle>` | The sums of the above over cycles and over shapes. |

### Texturing (1/2-cycle primitives that read TEXEL0 or TEXEL1)

| Counter | The primitive's state |
|---|---|
| `tex.sampled` | a running combiner cycle reads TEXEL0 or TEXEL1 (colour or alpha). All other `tex.*` counters below require it, except the TLUT ones, which also count copy primitives. |
| `tex.lod` | `tex_lod_en`. |
| `tex.detail`, `tex.sharpen` | `tex_lod_en` and `detail_tex_en` / `sharpen_tex_en`. Either bit without `tex_lod_en` is not counted. |
| `tex.perspective` | `persp_tex_en`. |
| `tex.tlut_rgba16`, `tex.tlut_ia16` | `tlut_en` with `tlut_type` 0 / 1 (also copy primitives). |
| `tex.bilinear`, `tex.point` | `sample_type` 1 / 0. |
| `tex.mid_texel` | `mid_texel` with bilinear sampling. |
| `tex.convert_texel0` | `bi_lerp_0` clear: texel 0 goes through YUV conversion instead of the filter. |
| `tex.convert_one` | 2-cycle with `convert_one`. |
| `texfmt.<fmt><bits>` | The base tile's format and size, for every texture-reading primitive and every copy primitive (`rgba16`, `ci4`, `ia8`, `yuv16`, ...); `texfmt.invalid` for formats 5-7. Not every pair is valid RDP use. |

### Texel pipelining in the combiner

The RDP's texture unit runs one pixel ahead of the combiner (n64brew, RDP
commands, colour combiner notes RH#001 and RH#002). These counters name what
the combiner selector actually delivers:

| Counter | Mode and selector | Delivers |
|---|---|---|
| `combiner.cycle1_texel1_next_pixel` | 1-cycle, combiner reads TEXEL1 | the **next** pixel's TEXEL0 |
| `combiner.cycle2_c1_texel0` | 2-cycle, first cycle reads TEXEL0 | this pixel's TEXEL0 (ordinary) |
| `combiner.cycle2_c1_texel1` | 2-cycle, first cycle reads TEXEL1 | this pixel's TEXEL1, tile + 1 (ordinary multitexture) |
| `combiner.cycle2_c2_texel0_is_texel1` | 2-cycle, second cycle reads TEXEL0 | this pixel's **TEXEL1** |
| `combiner.cycle2_c2_texel1_next_pixel` | 2-cycle, second cycle reads TEXEL1 | the **next** pixel's TEXEL0. paraLLEl-RDP gives this pixel's TEXEL0 instead (`shading.h`); a scenario here exercises that approximation. |
| `combiner.cycle2_c2_shade_alpha_next_pixel` | 2-cycle, second cycle reads SHADE_ALPHA | the next pixel's shade alpha on hardware |
| `combiner.lod_frac` | a running cycle reads LOD_FRAC | |
| `combiner.noise` | a running cycle reads NOISE (RGB A input) | |

### Alpha compare and coverage

Alpha compare and the coverage paths are counted separately: compare rejects a
pixel on its combined alpha; the coverage paths fold alpha into coverage, which
can then reject or fade the pixel without any compare.

| Counter | The primitive's state |
|---|---|
| `alpha.compare_threshold` | 1/2-cycle, `alpha_compare_en` with `dither_alpha_en` clear (threshold = blend colour alpha). |
| `alpha.compare_dither` | 1/2-cycle, `alpha_compare_en` with `dither_alpha_en` (random threshold). |
| `alpha.compare_cycle2` | `alpha_compare_en` in 2-cycle mode (compares the next pixel's first-cycle output on hardware). |
| `alpha.compare_copy` | copy mode with `alpha_compare_en` (copy's alpha-bit test). |
| `cvg.cvg_times_alpha` | `cvg_x_alpha`: coverage multiplied by combined alpha. |
| `cvg.alpha_cvg_select` | `alpha_cvg_sel`: the blender's alpha is coverage (times alpha with `cvg_x_alpha`). |
| `cvg.cvg_times_alpha_and_select` | both. |
| `cvg.dest_clamp`, `_wrap`, `_zap`, `_save` | `cvg_dest`. |

### Blender, depth, dither, target

| Counter | The primitive's state (1/2-cycle unless noted) |
|---|---|
| `blend.antialias`, `blend.force_blend`, `blend.image_read`, `blend.color_on_cvg` | the other-modes bit. |
| `blend.cycle2_c1_memory` | 2-cycle, the first blender cycle reads memory colour or memory alpha (the previous pixel's on hardware). |
| `blend.fog` | a running blender cycle reads fog colour or fog alpha. |
| `depth.test`, `depth.update` | `z_compare_en`, `z_update_en`. |
| `depth.prim_z` | `z_source_sel` (primitive depth) with depth test or update. |
| `depth.mode_<mode>` | `z_mode` (`opaque`, `interpenetrating`, `transparent`, `decal`) with depth test. |
| `dither.rgb_<mode>`, `dither.alpha_<mode>` | `rgb_dither_sel` (`magic`, `bayer`, `noise`) and `alpha_dither_sel` (`pattern`, `inv_pattern`, `noise`); "off" is not counted. |
| `raster.interlace` | SetScissor's interlace field (all cycle types). |
| `fb.<format>` | the colour image format: `i4`, `i8`, `rgba16`, `ia16`, `rgba32` (all cycle types). |

### Texture loads and framebuffer reads

| Counter | Counts |
|---|---|
| `load.tile`, `load.block`, `load.tlut` | LoadTile, LoadBlock and LoadTLUT commands the renderer executes (the no-ops it drops are not counted). |
| `fbread.color_current` | loads whose source range overlaps the current colour image's drawn extent. |
| `fbread.color_recent` | loads whose source range overlaps a recent colour image other than the current one. |
| `fbread.depth_current`, `fbread.depth_recent` | the same for depth images. |
| `fbread.any`, `fbread.tile`, `fbread.block`, `fbread.tlut` | loads with any of the four overlaps, in total and by command. |
| `fbread.renderer_coherency_flush` | loads for which the renderer's own check (`tmem_upload_needs_flush`: the load starts inside a colour or depth image with pending writes) flushed queued rendering. |

The framebuffer-read heuristic:

- A **load's source range** is a half-open RDRAM byte range. LoadTile and
  LoadTLUT: from the first texel of the first row to the last texel of the
  last row of the SetTextureImage image (rows `tl..th`, columns `sl..sh`),
  including the bytes between rows. LoadBlock: `sh - sl + 1` texels from
  texel `sl` of row `tl`. 4-bit sizes round outward to whole bytes.
- An **image's drawn extent** is `[address, address + width × (lowest line
  drawn + 1) × bytes per pixel)`. The lowest line is the bottom of each
  primitive drawn into the image, clipped to the scissor, as the renderer's
  `update_deduced_height()` takes it. I4 images count as 8-bit, as the
  renderer stores them. A depth image is tracked only from primitives with
  depth test or update, at the colour image's width and 16 bits per pixel.
- The **current** image is the one the last primitive drew into. When a
  primitive draws into another address, width or format, the previous image
  is **retired**. A retired image stays **recent** for two presented frames
  after it was last drawn (`RdpCoverage::RecentFrames`); the 16 most recently
  retired distinct addresses are kept.
- Limits: the source range is a bounding range, so a load can overlap an
  image without reading any of its pixels (row gaps), and the drawn extent
  assumes every line above the lowest one was drawn. Images written by the
  CPU, or by draws older than the recent window, are not detected; nor are
  reads of RDRAM regions the VI scans out but no primitive drew.

### Hi-res replacement

Always present; zero without a pack.

| Counter | Counts |
|---|---|
| `hires.lookups.<path>` | primitives drawn with a replacement provider attached that read a texture, by path: `triangle`, `tex_rect` (1/2-cycle TextureRectangle), `tex_rect_flip`, `copy_rect` (either texture rectangle in copy mode). |
| `hires.hits.<path>` | those whose sampled tiles had a replacement bound (`HiresDrawBinding::samples_replacement`). |
| `hires.alpha_kill_draws` | those flagged for the HLE alpha kill. |
| `hires.load_lookups`, `hires.load_hits`, `hires.load_misses` | texture-load keying lookups (the keying summary's `lookups`, `hits`, `misses`). |
| `hires.draw_compat_hits`, `hires.draw_compat_ci_hits`, `hires.draw_strong_hits`, `hires.draw_jabo_hits`, `hires.draw_jabo_misses` | draw-time re-key paths, as in the hi-res summaries. |
| `hires.texrect_snap_lifts`, `hires.cutout_surface_draws` | the rule counters of the same names. |

### Distinct states

| Counter | Counts |
|---|---|
| `distinct.other_modes` | distinct (combiner, SetOtherModes raster bits, dither, blender, depth and coverage modes) states among queued primitives. |
| `distinct.combiners` | distinct SetCombine states among queued primitives. |
| `distinct.texture_tiles` | distinct base-tile descriptors (SetTile fields) among texture-reading and copy primitives. |

These are 64-bit FNV-1a hashes in a set, so a collision could undercount by
one; it does not matter at these sizes.

## Output

```json
{
  "schema": "parallelish-rdp-coverage",
  "version": 1,
  "final": true,
  "core": {"renderer": "paraLLEl-RDP", "git_version": "abc12345"},
  "upscaling": 1,
  "hires_attached": false,
  "frames": 3600,
  "counts": {"prim.total": 123456, "...": 0}
}
```

- The renderer writes the document when it is destroyed (core unload),
  with `"final": true`, and every `PARALLEL_RDP_COVERAGE_INTERVAL_FRAMES`
  presented frames when that is positive, with `"final": false`, so a forced
  stop still leaves counts. Each write goes to `<path>.tmp` and is renamed
  over the path.
- `frames` counts presented frames (`begin_frame_context`).
- `git_version` is the build's `GIT_VERSION`, empty when it was not set.
- Every counter is always present. A new counter is added with a version
  bump.

## Cost and invariants

- Off (the variable unset): the renderer's coverage pointer is null. Each
  queued primitive and each executed texture load tests it once; the
  recording functions are out of line and marked cold. Each presented frame
  tests it once. There is no allocation, atomic or lock, and the coherency
  flush decision in `load_tile` is the same call kept in a local.
- On: the counters are plain integers updated on the renderer's command
  thread. The emulator thread reads them only after draining the command
  ring (frame start, teardown). The hooks read renderer state and write only
  the counters: no pixel, RDRAM, TMEM or emulated state changes.

## Runner and tool

```sh
tools/regression/run_scenarios.py ... --rdp-coverage [--rdp-coverage-interval 600]
tools/regression/rdp_coverage.py RUN_DIR [RUN_DIR ...] --out DIR [--top 5]
```

The runner points each session at `<bundle>/rdp-coverage.json` and records
`"rdp_coverage": "rdp-coverage.json"` in the result. Coverage is not part of
the condition, so `--resume` treats a run recorded without coverage as done.

The tool writes `DIR/scenarios.jsonl`, one line per covered run:

```json
{"schema": "parallelish-rdp-coverage-scenario/1", "scenario": "...", "mode": "on",
 "condition": "on:linux-radv-headless-vk-1x", "runtime_class": "...", "upscaling": 1,
 "core_sha256": "...", "core_git_version": "...", "rom_sha256": "...", "pack_sha256": "...",
 "exit_class": "clean", "frames_run": 1200, "frames": 1201, "final": true,
 "hires_attached": true, "run": "RUN_DIR", "counts": {"...": 0}}
```

and `DIR/summary.json` / `summary.md`: per counter, the runs exercising it
(count above zero) overall and by mode, the total and the top runs; the
counters no run exercises, overall and per mode; and the runs that left no
usable coverage file.
