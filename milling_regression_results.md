# Milling Phase 5 — independent G-code validation harness + regression results

Task `t_3c2822d4` · branch `wt/t_3c2822d4` (tip: `39bc87ff3f` = Phase 3 repaired code + harness commit) · 2026-12-02

## What was built

An independent validation harness in `fixtures/milling-validation/`:

| File | Role |
|---|---|
| `run_regression.py` | Orchestrator: runs the 33-run matrix through the slicer CLI, imports the Phase 2 analyzer (`milling-baseline/analyze_gcode.py`), drives both validators, byte-compares against the Phase 2 baseline exports, checks determinism, writes `regression_report.json` (and `--gcode-only` re-validation mode → `regression_report_reval.json`). |
| `validate_sequence.py` | G-code state machine (stdlib only): S1 spindle sequencing, S2 no extrusion while spindle logically active, S3 feed rates, S4 Z lift/plunge/withdrawal, S5 E-state restore + in-block retracts, S7 global retract census, toolchange census, label balance. |
| `validate_geometry.py` | Analytical geometry: cutter-compensation band, swept-cutter coverage, hole contours, per-object offsets (H1), stock-allowance probe — expectations derived from the fixture primitives and `milling_diameter`, never from slicer state. |
| `configs/` | One-variable probes: `probe_extra_size200.ini` (D3), `labels_gcode.ini` (octoprint labels for H1). |

Method rules honored: analytical expectations only (`make_fixtures.py` primitives + configured cutter diameter); marker-driven block parsing (`; milling ok` … `; will go back to normal extruder`); export completeness judged from the G-code itself (`; filament used` stats + `M84` present) and recorded separately from process exit; reuses Phase 2 fixtures and analyzer without duplication.

## Environment and isolation (important)

- Phase 4 work **landed in the shared `~/A3dp-Slicer` tree on .232 during this run** (uncommitted edits to `GCode.cpp`, `MillingPostProcess.cpp`, `Layer.cpp`, `PrintConfig.*`; the shared binary was relinked mid-run). To validate the REPAIRED core only, a **separate worktree was built on .232 at `8ed8de12a2`** (= repaired tip `39bc87ff3f` + the harness commit) and used via an isolated binary copy `~/benchroot5/bin/bench-slicer5` (md5 `0cd4d911c22dc32762db79a25013491b`). No Phase 4 code is in these results.
- "Before" G-code = the **Phase 2 baseline exports** (`~/milling-baseline-t53bb8376/results/gcode`, produced by the pre-repair binary during t_53bb8376). The old repaired binary (`7530f5c3…`) was overwritten by the sibling relink before this phase, so before/after comparison is Phase 2 exports vs Phase 3 repaired exports — which is exactly the intended regression axis.

## CLI matrix results — 33 runs

Full matrix: 7 milling fixtures (F1 cube, F2 cylinder, F3 tube, F4 thinwall, F4b narrow hole, F5 L+islands, F6 steps/overhang) × {classic, Arachne, multi-extruder, laser+mill} + 7 milling-disabled controls + IDEX-representative multi-extruder controls + 3 one-variable probes (D1 z-lift 5, D2 z-offset 1, D3 extra-size 200%) + determinism repeat (R1) + two-object label project (H1). IDEX/toolchanger regression coverage = the multi-extruder variant (Phase 2 had no dedicated IDEX config; nothing duplicated).

**Exit vs export:** 33/33 exit code 0, 33/33 exports complete (stats + M84 present) in both the live run and the `--gcode-only` re-validation.

### Sequence validation (S1–S7): PASS — all 33 runs, 0 errors

- S1: every block exactly `M3 S10000` … cut … `M5`, strictly inside the block, cuts inside the M3–M5 window (97 blocks per h=20 fixture, 122 for F6; first block at Z 0.9 = the `milling_after_z` 200% gate).
- S2: no E+XY move between M3 and M5 in any block; no T command, no temp/fan command inside any milling block. Printing cannot resume while the spindle is logically active (end marker `; will go back to normal extruder` precedes any print E move; E-state restore checked vs pre-block value).
- S3: cut moves all at modal `F1800` = milling_speed 30 mm/s × 60; in-block travels only at 7800 = travel_speed 130 × 60.
- S4: entry lift = cut Z + `milling_z_lift` (2 mm; 5 mm for D1), final withdrawal lift matches, cut Z unshifted. D2 (`milling_z_offset = 1`, documented-dead F-10) produces **byte-identical output to C1** except the config-dump line echoing the option itself → confirmed dead, does not shift the cut Z.
- S5: in-block retracts exactly `retract_length` (2.0) deep, each starting from the E=0 reference (G92 E0 at block start or the preceding unretract). Contour-to-contour retracts in multi-extruder blocks legitimately repeat without a second G92.
- S7: global retract-depth histograms are **identical to the Phase 2 baseline for every compared run** (including all controls) → no E-state drift.

### Geometry validation (analytical): PASS — all runs

Representative numbers (C1 F1 cube, all 97 blocks checked): compensation overcut max **0.0006 mm**, band excess max 0.7501 mm (loop-close/entry points sit exactly on the secured-zone edge `d/2 + d/3`), swept-cutter coverage worst gap **0.0 mm**, entry distance 2.2498 mm (safe-entry zone edge `0.75 d`).

- F3/F4 hole contours at `r_hole − d/2`; F4b's 2 mm hole (< cutter) produces **zero cut points** — skipped, not silently approximated.
- F5 coverage worst gap 0.6213 mm = the **inherent concave-corner limit** `d/2·(√2−1)` of a round cutter at the L-bracket's inner corner; convex boundaries covered exactly. The check allows exactly this bound.
- H1 (two-object 3mf): cube contour at d/2 from its nominal boundary (overcut 0.0006, coverage 0.0); the unmillable 2 mm pillar (per-object `milling_post_process = 0`) has **zero cut points inside it**; 97 blocks = cube only.
- Stock allowance probe (C1 150% vs D3 200% `milling_extra_size`): printed centerline extent 9.842 → 9.859 mm, spacing-vs-width recovered 0.034 mm, growth 0.051/0.068 mm — consistent, positive, allowance_ok.

### Diagnostics — loud, never silent

- `C1c…F4b` (2 mm hole): 97 × "narrower than the milling cutter" (one per layer) + zero hole cut points.
- `C3` multi-extruder runs: 97 × "no tool with id 2 is registered" (the documented F-8 mill-id derivation mismatch — Rob's pending decision), yet **zero `T2` lines emitted** (toolchange census `[0, 1]` = print extruders only; the 50 `T0/T1` lines are normal print toolchanges).
- No run with unsafe geometry fell back to silent behavior.

### Before/after vs Phase 2 baseline (modulo header timestamp)

- **9/14 control runs byte-identical** to baseline (F1, F2, F4b, F5, F6 across classic/Arachne/multi-extruder/no-laser). **The 5 differing controls are all F3/F4 tube-family**, and the cause is the **fixture, not the code**: Phase 3's v2 fixtures fixed an inverted-winding/bowtie-triangle bug in v1's `tube_tris` ("the slicer resolved the hole as solid material" — v2 `make_fixtures.py` docstring; same 512 triangles, different winding). All other fixtures' STLs are byte-identical v1→v2, and their controls match byte-for-byte.
- All milling-enabled runs differ from baseline **by design** — the Phase 3 repair changes output: e.g. C3 multi-extruder `G92 E0` count 1112 → 1209 = **+97, exactly one per milling block** (matches Phase 3's finding; single-extruder C1 count unchanged at 854). Retract-depth histograms remain equal to baseline everywhere.

### Determinism: PASS

`R1_repeat_C1_F1_cube` vs `C1_mill_classic_F1_cube`: byte-identical after excluding the `; generated by … on <date> at <time>` header line (0 differing lines).

### Labels (H1): PASS

`gcode_label_objects = octoprint`: 297 `; printing object` / 297 `; stop printing object`, strict depth-matched scan → 0 ends-without-begin, 0 unmatched.

## GUI tests (headless Xvfb :96, same isolated binary)

**Preset save-and-reopen: PASS.** The Milling page appears in Printer Settings per milling head (`milling_count` derives from the `milling_diameter` vector; setting `milling_diameter = 3` in the printer preset yields "Milling 1" with Milling diameter / Tool z lift / two toolchange G-code fields — the tooltip documents "The slicer NEVER emits a built-in T command for the milling tool"). Edited **Tool z lift 2 → 4 in the GUI**, saved via the preset save dialog ("Save preset modifications to existing user profile" → OK): on-disk ini then contains `milling_z_lift = 4`. After a full app restart the Milling 1 page shows **4 mm** and the preset name is clean (no "(modified)").

**Project .3mf round-trip: PASS.** Loaded `H1_twoobj_labelplate.3mf` as a project in the GUI, **Save Project As** → `h1-rt.3mf`. The saved archive contains `milling_diameter = 3`, `milling_z_lift = 4` (the GUI-edited value), `milling_extra_size = 150%`, `milling_after_z = 200%`, `milling_speed = 30`, empty toolchange G-code (`Metadata/Slic3r.config`), and the **per-object override `milling_post_process = 0` on the pillar** (`Metadata/Slic3r_model.config`). Reopening `h1-rt.3mf` through the GUI ("Open as project") restores the project and the Milling 1 page shows diameter 3 / z lift 4.

**Config-import tolerance:** the bench datadir carries `feature_temperature_*` keys from the predictive-temps feature branch, which this repaired branch does not know; the app showed the standard "some configuration values were not recognized" dialog and continued (documented unrelated-to-milling behavior, consistent with Phase 2).

## Checklist vs task requirements

| Requirement | Result |
|---|---|
| Milling paths when expected / absent when disabled | PASS (97/122 blocks incl. first-block Z 0.9 gate; controls 0 blocks) |
| Expected tool changes; no extrusion during milling | PASS (in-block T census empty; no E+XY between M3/M5) |
| Spindle sequencing; no print-resume while spindle active | PASS (S1/S2 all blocks) |
| Printing tool + extrusion state restored | PASS (E restore vs pre-block; retract histograms equal baseline) |
| Cutter compensation + stock allowance | PASS (≤0.0006 mm overcut; allowance probe consistent) |
| Feed rates + units; offsets applied once | PASS (F1800 modal; single compensated contour per boundary) |
| Unsafe geometry explicit, never silent | PASS (97 loud diagnostics per affected run; zero cut points for the 2 mm hole) |
| Settings survive GUI preset save/reopen AND .3mf round-trip | PASS (both, incl. per-object override) |
| Repeated exports deterministic | PASS (0 diff lines modulo header) |
| Printing/laser/IDEX/toolchanger no-regression | PASS (controls byte-identical mod header for all fixtures whose STLs did not change; tube-family diffs traced to the v1→v2 fixture winding fix; laser runs' milling blocks pass all sequence/geometry checks) |

## Files

- Harness: `fixtures/milling-validation/` (this branch)
- Machine-readable results: `fixtures/milling-validation/results/regression_report.json` (live run) and `regression_report_reval.json` (post-fix re-validation; the authoritative per-check state)
- Before/after G-code exports: `fixtures/milling-validation/results/gcode/` (after) vs Phase 2 `fixtures/milling-baseline/results/gcode/` (before, from t_53bb8376)
- Raw runs live on .232 under `~/milling-validation-t3c2822d4/results/` (gcode/, logs/, reports)

## Known pre-existing / unrelated observations

- Absolute-E layer-change retracts (`G1 E-2` in absolute mode) produce variable depths up to ~35 mm on dense layers — pre-existing behavior, byte-identical distribution vs Phase 2 baseline; not a milling regression.
- The F-8 mill-id derivation mismatch (97 loud refusals per multi-extruder milling run) and the dead `milling_z_offset`/`milling_offset` options (F-10) remain Rob's pending design decisions from Phase 3.
- Phase 4 changes landed in the shared .232 tree during this task; they are **excluded** from these results (isolated worktree build). Re-running this harness after Phase 4 merges is a one-command operation: `run_regression.py` against the new binary.
