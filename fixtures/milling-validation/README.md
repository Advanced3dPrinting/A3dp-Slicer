# milling-validation: Phase 5 independent G-code validation harness (t_3c2822d4)

Independent validation of the Phase 3 milling repair (branch tip `39bc87ff3f`).
Reuses the Phase 2 fixtures (`../milling-baseline/configs`), the winding-corrected
v2 fixtures (`../milling-baseline-v2/stl`), the label fixture
(`../milling-labels/stl/H1_twoobj_labelplate.3mf`) and the Phase 2 analyzer
(`../milling-baseline/analyze_gcode.py`). Nothing here links against slicer code.

## Files
| File | Purpose |
|---|---|
| `run_regression.py` | Orchestrator: runs the matrix on the slicer binary, invokes the Phase 2 analyzer + both validators, byte-compares against the Phase 2 baseline ("before") exports, writes `regression_report.json` |
| `validate_sequence.py` | Independent parse of each milling block: spindle sequencing, no extrusion while spindle active, toolchange/E-state restore, feed rates, Z lift/withdrawal values, G92 E0 retract correctness, determinism/label scans |
| `validate_geometry.py` | ANALYTICAL geometry checks from fixture primitives (never from slicer output): cutter compensation = milling_diameter/2 from the nominal boundary, swept-cutter coverage of the full nominal boundary, hole contours, stock-allowance probe, object-offset-applied-once |
| `configs/probe_extra_size200.ini` | One-variable probe: `milling_extra_size = 200%` (stock allowance responds to config) |
| `configs/labels_gcode.ini` | `gcode_label_objects = octoprint` for the H1 label-balance run |

## Run (on .232)
```bash
cd ~/milling-validation-t3c2822d4
python3 run_regression.py --slicer ~/A3dp-Slicer/build/bin/a3dp-slicer \
    --repo-fixtures . --out results
```
`--repo-fixtures` is the repo root containing `fixtures/` (the harness resolves
`fixtures/milling-baseline*`, `fixtures/milling-labels` relative to it).

## Method rules honoured
- Geometry expectations are computed analytically from the known fixture
  primitives (cube 90..110 after bed centering, circles r10/r5/r9, L-polygon,
  30-box with 2x2 hole) — output is never validated against the algorithm
  that produced it.
- Export completeness is judged from the G-code itself (stats block, `M84`
  terminator); process exit status is recorded separately.
- Known pre-existing/unrelated failures (e.g. the historical post-export
  SIGSEGV in `Print::export_gcode`) are documented, not silently folded into
  pass/fail.
