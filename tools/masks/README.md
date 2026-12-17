# Mask classifiers

These tools decide whether an upscaled capture that a fix moves is explained by a provenance mask
([ADR-0037](../../docs/adr/0037-provenance-masks-gate-upscaled-capture-movers.md)). The masks come from a taint
variant ([../taint-variants](../taint-variants)). The lane runs that feed them are not in this repository.

| File | What |
|---|---|
| `edge_classify.py` | class E: the edge clamp and copy mode's native-line T. Builds masks from an `edge` variant run (`PARALLEL_RDP_HIRES_X=0x600`) and classifies movers against them. |
| `lod_classify.py` | class L's tool. `edge_classify.py` imports it for sidecars (dump decoding, the VI mapping and its footprint table `VI_FOOTPRINT`), the driver identity check and the hand-read crops. |
| `test_edge_classify.py` | the class E rules (ADR-0037 sections 1, 5 and 9, the class E amendment). |
| `test_lod_classify.py` | class L's tests; `test_edge_classify.py` uses its run-directory fixture. |
| `edge_classify_mutants.py` | mutation check: six mutants of `edge_classify.py`, each must fail a test. |
| `run_tests.py` | runs a test module or the mutants check for ctest; see its docstring for `MASKS_PYTHON` and `MASKS_HOSTENV_DIR`. |

The tests live beside the tools because each test module loads the tool beside itself, and the files are kept
byte-for-byte as validated. They need numpy and Pillow:

```sh
uv run --no-project --with numpy --with pillow python3 tools/masks/run_tests.py test_edge_classify
uv run --no-project --with numpy --with pillow python3 tools/masks/edge_classify_mutants.py
```

ctest runs them as `tools.masks.edge_classify`, `tools.masks.edge_classify_mutants` and
`tools.masks.lod_classify`, in the emu-required profile. Each skips (77) where numpy or Pillow can't be imported.
Their label, `optional-deps`, lets the emu-required gate name that skip instead of failing the run; a landing that
cites class E or L must show a run on a host with numpy where its classifier's tests passed. All three go through
`run_tests.py`, so `MASKS_PYTHON` picks their interpreter (the gates set it to their own venv) and
`MASKS_HOSTENV_DIR` supplies `hostenv.py`; the gate fails a run in which any test skipped inside them.

`lod_classify.py` checks the driver and kernel identity of the two runs it compares with `hostenv.py`. That module
belongs to the lane infrastructure and is not in this repository. Without it, the check is skipped with a warning,
and the two tests of the check skip. Put `hostenv.py` beside the tool to run all 47.
