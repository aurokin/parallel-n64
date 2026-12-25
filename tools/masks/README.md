# Mask classifiers

These tools decide whether an upscaled capture that a fix moves is explained by a provenance mask
([ADR-0037](../../docs/adr/0037-provenance-masks-gate-upscaled-capture-movers.md)). The masks come from a taint
variant ([../taint-variants](../taint-variants)). The lane runs that feed them are not in this repository.

| File | What |
|---|---|
| `edge_classify.py` | class E: the edge clamp and copy mode's native-line T. Builds masks from an `edge` variant run (`PARALLEL_RDP_HIRES_X=0x600`) and classifies movers against them. |
| `rrect_classify.py` | class P: the footprint clamp of replaced texture rectangles. Builds masks from an `rrect` variant run (`PARALLEL_RDP_HIRES_X=0xa00`), pack-on lanes above 1x only, and classifies movers against them. |
| `nspan_classify.py` | class G: the native span rules. Builds masks from an `nspan` variant run (`PARALLEL_RDP_HIRES_X=0x1200`), lanes above 1x only, against the candidate's captures, and classifies movers against them. |
| `lod_classify.py` | Class L, the replacement LOD denominator fix. From an `lod` variant run (`PARALLEL_RDP_HIRES_X=512`) it makes the taint sidecars, the masks, the movers report and the hand-read crops of tainted movers. Its docstring has the usage. `edge_classify.py` imports it for sidecars (dump decoding, the VI mapping and its footprint table `VI_FOOTPRINT`), the driver identity check and the hand-read crops. |
| `test_edge_classify.py` | the class E rules (ADR-0037 sections 1, 5 and 9, the class E amendment). |
| `test_rrect_classify.py` | the class P rules (ADR-0037, the class P amendment). |
| `test_nspan_classify.py` | the class G rules (ADR-0037, the class G amendment). |
| `test_lod_classify.py` | class L's tests; the other test modules use its run-directory fixture. |
| `edge_classify_mutants.py` | mutation check: six mutants of `edge_classify.py`, each must fail a test. |
| `rrect_classify_mutants.py` | mutation check: six mutants of `rrect_classify.py`, each must fail a test. |
| `nspan_classify_mutants.py` | mutation check: twelve mutants of `nspan_classify.py`, each must fail a test. |
| `vifp_analyse.py` | Turns the `lod` variant's VI footprint probe records into the footprint per VI filter state, and compares it with `lod_classify.py`'s `VI_FOOTPRINT`. |
| `run_tests.py` | runs a test module or the mutants check for ctest; see its docstring for `MASKS_PYTHON` and `MASKS_HOSTENV_DIR`. |

The tests live beside the tools because each test module loads the tool beside itself, and the files are kept
byte-for-byte as validated. They need numpy and Pillow:

```sh
uv run --no-project --with numpy --with pillow python3 tools/masks/run_tests.py test_edge_classify
uv run --no-project --with numpy --with pillow python3 tools/masks/edge_classify_mutants.py
```

ctest runs them as `tools.masks.edge_classify`, `tools.masks.edge_classify_mutants`, `tools.masks.rrect_classify`,
`tools.masks.rrect_classify_mutants`, `tools.masks.nspan_classify`, `tools.masks.nspan_classify_mutants` and `tools.masks.lod_classify`, in the emu-required profile. Each skips (77) where numpy or Pillow can't be imported.
Their label, `optional-deps`, lets the emu-required gate name that skip instead of failing the run; a landing that
cites class E, G, P or L must show a run on a host with numpy where its classifier's tests passed. All of them go through
`run_tests.py`, so `MASKS_PYTHON` picks their interpreter (the gates set it to their own venv) and
`MASKS_HOSTENV_DIR` supplies `hostenv.py`; the gate fails a run in which any test skipped inside them.

`lod_classify.py` checks the driver and kernel identity of the two runs it compares with `hostenv.py`. That module
belongs to the lane infrastructure and is not in this repository. Without it, the check is skipped with a warning,
and the two tests of the check skip. Put `hostenv.py` beside the tool to run all 47.

## Measuring the VI footprint

The sidecars dilate the taint by the footprint of the VI filters that are on. `VI_FOOTPRINT` is measured on
lavapipe, not read from the code. To measure it again:

1. In an `lod` variant tree, build the probe.
2. Run it once per factor and VI type, each run under a memory cap:

   ```sh
   VI_FOOTPRINT_OUT=DIR VI_FOOTPRINT_SCALES=4 VI_FOOTPRINT_FORMATS=2 VI_FOOTPRINT_ROUNDS=3 \
       build/ctest/tests/emulator_behavior/emu_unit_vi_footprint_lavapipe_test
   ```

   At 2x and above, `VI_FOOTPRINT_SINGLE=1` plants single samples instead of whole native pixels.
3. Compare the records with the table:

   ```sh
   uv run --no-project --with numpy --with pillow python3 tools/masks/vifp_analyse.py DIR [--per-factor] [--json OUT]
   ```

   It exits 1 when the measured box differs from `VI_FOOTPRINT` in either direction:

   - a measured spread beyond the box is a mover that class L would miss;
   - a box wider than measured is growth that nothing measured asks for.

The classifier refuses a scanout above 4x with any VI filter on. 8x alone measured narrower than the table.

**The limit of class L:** a mover passes as class L whenever all its moved pixels lie inside the taint, even if an
unrelated regression moved them. So the re-mint hand-read looks at the tainted movers themselves
(`lod_classify.py sample`), not only at their count.
