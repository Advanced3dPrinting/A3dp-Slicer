# Predictive feature-temperature Phase 1 — RESULTS (offline validation)

Date: 2026-11-26 · Branch `experimental/predictive-feature-temperature` · base
`3041db489323356d73004ba3a62f9b9146e0677d` · **changes left uncommitted in the
durable worktree** `/opt/data/projects/predictive-feature-temperature` (no
commit, no push, no deployment).

## 1. Delivered implementation (source paths)

- `src/libslic3r/GCode/FeatureTemperature.hpp` / `.cpp` — NEW pure thermal
  scheduler (no libslic3r deps; policy documented in the header).
- `src/libslic3r/GCode/CoolingBuffer.hpp` / `.cpp` — feature timeline from the
  existing `;_EXTRUDETYPE_` role markers + per-line post-slowdown times,
  `e_length` per line (flow estimates), `schedule_feature_temperatures()`,
  insertion splice in `apply_layer_cooldown()`, persistent per-tool state
  (active target, pending first-layer-above-supports target).
- `src/libslic3r/GCode/GCodeWriter.hpp` / `.cpp` — `set_temperature_unconditional()`
  (invalidates the M104 de-dup cache; emits plain non-blocking `M104 S<temp>`).
- `src/libslic3r/GCode.hpp` — `friend class CoolingBuffer` (fail-closed scope
  flags only).
- `src/libslic3r/PrintConfig.hpp` / `.cpp` — 12 filament overrides
  `feature_temperature_*` (0 = inherit, > 0 absolute, < 0 offset), printer
  toggle `feature_temperature_control`, 13 printer options `thermal_*`.
- `src/libslic3r/Preset.cpp` — overrides in `filament_options`.
- `src/libslic3r/CMakeLists.txt`, `tests/libslic3r/CMakeLists.txt` — new
  source + test registered.
- `tests/libslic3r/test_feature_temperature.cpp` — NEW (24 cases / 73 assertions).
- `doc/feature-temperature/ARCHITECTURE.md` — data flow, policy, guards, limits.
- `experiments/feature-temperature/` — config profiles, run matrix script,
  stream analyzer (this validation).

## 2. Build + unit tests (isolated .232 host, nothing shared touched)

- Candidate CLI built at `omarchy:/home/rob/ft-temps/build/bin/a3dp-slicer`
  (SLIC3R_GUI=OFF, gcc-15, Boost 1.82, CGAL 5.6.1 — same flags as the
  proven `cz-baseline-build.sh` recipe; build logs `~/ft-temps/build.log`,
  `cli-build.log`, `rebuild.log`). `BUILD_EXIT=0`, zero compile errors from
  the feature sources.
- Baseline binary: `omarchy:/home/rob/cz-baseline/build/bin/a3dp-slicer`
  (pristine 3041db4893, sha256 `db51e046e1c1420bfc12c5ccb40a7ca94e556cafbf
  3abbd1bf16882ddb6fcfba`).
- Feature scheduler unit tests: `g++ -std=c++17 -DCATCH_CONFIG_MAIN
  -I src tests/libslic3r/test_feature_temperature.cpp
  src/libslic3r/GCode/FeatureTemperature.cpp` → **All tests passed (73
  assertions in 24 test cases)**.

### Pre-existing breakage found in the fork's libslic3r test suite (NOT fixed here)

At pristine base 3041db4893 the suite does not compile: `test_data.cpp`
(3 errors: `min_object_distance` signature, `InfiniteBed`/`ArrangeParams`
namespace drift — proven by `-fsyntax-only` against the untouched
`cz-baseline` tree), `test_geometry.cpp` (69 errors), `test_region_expansion.cpp`
(12 errors), plus further API drift in test_astar/test_triangulation/
test_config/test_voronoi/test_emboss/test_arachne (hundreds of errors,
all protected-member / namespace drift). The fork evidently never builds
`SLIC3R_BUILD_TESTS=ON`. To run ANY suite binary I applied **local-only**
fixes on the .232 copy (not part of the worktree diff): 3-line `test_data.cpp`
re-expression + exclusion of `test_geometry.cpp` / `test_region_expansion.cpp`;
the remaining files still do not compile, so the full suite cannot run at
base — the feature unit tests therefore run standalone, and behavioral
regressions are covered by the byte-parity exports below.

## 3. Offline slicer export matrix (all runs `--threads=1`, see §5)

Configs in `experiments/feature-temperature/config/`: `ft-printer.ini`
(strict controlled printer, klipper flavor, autoemit off), `ft-filament.ini`
(200 °C base, overrides −10…−25 °C, thermal profile),
`ft-fil-gaponly.ini` (only gap-fill −20), `ft-fil-base.ini` (no FT keys),
`ft-comments.ini` (gcode_comments on), `ft-print-on.ini`
(`feature_temperature_control = 1`).

| run | binary | fixture | feature | result |
|---|---|---|---|---|
| organic-on | candidate | overhang-organic (organic supports) | ON | **2 M104** (S190 at support-layer tail = first-layer-above-supports, S200 recovery); 1 scheduled transition; 105 skips, all guards |
| organic-off | candidate | overhang-organic | OFF | byte-parity vs baseline (below) |
| organic-base | baseline | overhang-organic | n/a | reference |
| organic-cand-noftruns | candidate | overhang-organic | keys absent | byte-parity vs baseline (below) |
| gapfill-on | candidate | gapslits | ON | **0 M104**: all 56 gap-fill groups skipped (trailing-recovery guard) — fail-closed demo |
| gapfill-base / -cand-noftruns | baseline / candidate | gapslits | n/a / absent | byte-parity |
| curved-long-on | candidate | curvecorners ×3 (54 mm) | ON | **456 M104** (S180↔S200 pairs per layer around long infill); 454 scheduled transitions; 442 skips (guards) |
| curved-long-off | candidate | curvecorners ×3 | OFF | reference for insertion-only check |

### Parity (the safety core)

Streams normalized only for the generation timestamp and the 1 s
print-time-estimate rounding:

- **candidate (no FT keys) vs baseline: byte-identical** (organic + gapfill).
- **candidate (FT keys present, feature OFF) vs baseline: identical** modulo
  the config-dump comment lines for the new option names and the filament
  notes/settings-id provenance strings — no G-code commands differ.
- **ON vs OFF (curved-long): purely additive** — diff contains ONLY inserted
  `M104` lines + `; FEATURE_TEMP` comments; **0 deleted lines, 0 modified
  lines, no reordering**. Example placement (curved-long-on):
  `M104 S180` fires inside the final perimeters ≈ max_deviation-budget lead
  before `;TYPE:Solid infill` (duration 225.9 s), recovery `M104 S200` fires
  immediately after the infill ends, before the next perimeters.

### Skip reasons observed in the streams (guards exercised)

`insufficient lookahead in this buffer`, `feature too short for the temperature
transition`, `feature below the minimum useful duration`, `recovery to the
subsequent extrusion temperature cannot be guaranteed`. The gap-fill run
demonstrates that a configured override that cannot be applied safely produces
**zero** G-code changes.

## 4. What the G-code annotations mean

Every inserted M104 is preceded/followed (when `gcode_comments = 1`) by
`; FEATURE_TEMP ...` lines. These are **model predictions, not measurements**:
`(predicted)` marks deterministic first-order estimates from the configured
thermal rates. No statement in the streams has been verified against a real
printer in this task.

## 5. Pre-existing fork issues discovered (out of scope, recorded)

1. **Parallel slicing nondeterminism**: same binary, same config, two
   multi-threaded runs of gapslits differ by 7934 lines (perimeter blocks
   appear/disappear — data race in parallel path generation). Evidence in the
   review bundle (`evidence/nondet-{1,2}.gcode` + diff). Single-threaded runs
   are byte-reproducible; the matrix pins `--threads=1`.
2. libslic3r test suite does not compile at base (§2).
3. `wipe_tower_extruder=0` CLI segfault (known from the consistent-Z card).
4. The `estimated printing time` footer can differ by ±1 s between otherwise
   identical runs (rounding in the time estimator).

## 6. Blockers

None for Phase 1 offline delivery. The feature is complete and exercised as
specified; what remains is physical validation (§7), which requires the
operator.

## 7. Physical validation plan (NOT executed — requires operator approval)

**No physical print, printer connection, or firmware interaction happened in
this task.** The plan below is staged A→D; each step starts only after the
operator (Rob) explicitly approves the previous step's evidence. Thermal rates
in the example profiles are placeholders until step B measures them.

- **A — Calibration (heated hotend, no print, no G-code from this feature):**
  from a stabilized 200 °C nozzle, issue `M104 S180` / `M104 S200` and log
  actual nozzle temperature at ~2 Hz via Moonraker; derive measured
  heating/cooling rates and heater lag. Update `thermal_heating_rate`,
  `thermal_passive_cooling_rate`, `thermal_response_time` in the experimental
  profile. Approval gate: operator confirms the measured values.
- **B — Stream review on the target printer (no extrusion):** load the
  generated experimental G-code in the printer UI/gcodeviewer, confirm the
  M104 positions land where the `; FEATURE_TEMP` comments claim, confirm no
  M109/waits were introduced, confirm the printer accepts the stream.
  Approval gate: operator signs off the annotated stream.
- **C — Supervised single-feature print:** print the curvecorners fixture
  with `feature_temperature_control = 1` and conservative overrides
  (±10 °C), operator supervising the first layers; verify no thermal faults,
  no waits, warping/quality unchanged at the ±10 °C deviation.
  Approval gate: operator confirms the print.
- **D — A/B physical comparison:** same fixture printed twice (feature OFF vs
  ON, final overrides −20 °C on bridges/overhangs/supports), same filament
  batch; operator compares bridge/overhang quality and records which is
  better. Only this step produces *physical* evidence about whether the
  predictions deliver value; A–C only validate safety and calibration.

## 8. Rollback

- Runtime: set `feature_temperature_control = 0` (default) — output is
  byte-identical to the baseline build (proven in §3). The option can also be
  removed from any preset; unknown keys are ignored by older builds.
- Source: all changes are uncommitted on the isolated worktree
  `experimental/predictive-feature-temperature` — `git checkout -- .` (or
  deleting the worktree/branch) removes them entirely. Nothing was pushed,
  merged, deployed, or installed.


## 9. Remediation round after independent review t_db7a8ec8 (this task)

Review comment 965 (t_db7a8ec8) rejected the candidate for physical testing
with four findings. All four were remediated on the same uncommitted tree
(branch `experimental/predictive-feature-temperature`, base `3041db4893`,
still nothing committed/pushed/merged/deployed). Predicted numbers are marked
**(predicted)**, executed-command evidence **(measured)**.

### 9.1 P1 flow cap: fail-closed recovery (was FeatureTemperature.cpp:199-202)

- The scheduler now evaluates the low-temperature flow cap **per group**:
  `over_cap[gi] = groups[gi].max_flow > profile.max_flow` (only when
  `thermal_max_flow_at_target > 0`). A group that would extrude above the cap
  below the normal extrusion temperature is **upgraded to the normal
  temperature** (its override is not applied), and the recovery into it is
  **mandatory**: never skipped, never delayed behind a colder feature.
  Scheduler regression tests cover exactly the compiled repro from the review
  (high-flow normal group previously left at the cold target).
- **Measured CLI proof**: `bridge-long-flowcap.gcode` (infill 120 mm/s x 0.45
  mm x 0.24 mm = 13.0 mm3/s >> cap 5.0 mm3/s; bridge 4.3 mm3/s < cap) contains
  **exactly one M104 (initial S200) and zero cold commands** — no extrusion
  below 200 °C anywhere in the 1223 s stream. Analyzer:
  `experiments/analyze_bridge.py`.

### 9.2 P1 chronology: heater-model sync + spatial FAS scoping

- Generator-side suppression: while the feature owns the nozzle temperature on
  layers above the first, the generator's own `set_temperature` calls
  (support chain GCode.cpp:3923-3930, region chain, second-layer transition)
  are suppressed, so the writer cache dedup cannot be broken by unconditional
  M104s. Defense in depth: CoolingBuffer also synchronizes the persistent
  model with every generator-emitted heater command it can track (Patch B),
  and disables the feature (fail closed) on untrackable heater macros
  (layer G-code / custom G-code with heater tokens).
- `first_layer_above_supports` is scoped **spatially**: the pending context is
  armed only by a buffer that actually extruded support material and is
  consumed only by a buffer that actually extrudes object material
  (`object_seen`), so support-bearing buffers no longer receive it.
- A blanket "apply at buffer start" M104 for the pending context was removed:
  the scheduler applies the context to the buffer's base-temperature groups
  and emits the command at the exact point it takes effect. This removes the
  S190-then-S180 redundant pairs the fresh export showed during remediation.
- **Measured** (`organic-on/overhang-organic.gcode`, the organic support
  fixture): 69 M104 commands total (review's build: 454 added in curved-long);
  **every** M104 carries a matching `; FEATURE_TEMP ... target=X scheduled`
  marker with X equal to the S value (checked programmatically, zero
  mismatches); minimum spacing between consecutive M104s **14.72 s**
  (measured), i.e. above `thermal_min_time_between_changes = 10 s`.

### 9.3 Bridge fixtures (regenerated, real bridges — not gapfill stand-ins)

Two new fixtures (`experiments/fixtures/bridge-short.stl`,
`bridge-long.stl`): two towers with a slab resting on top (z 8..12) so the
bridge layer is mid-print and the trailing guard does not swallow it.

- **Measured** `bridge-long-on`: the 26.9 s internal bridge decision is
  `applied: already at target` (the model had carried 180 °C from the same
  layer's cold solid infill), the layer after it recovers with M104 S200 —
  cold bridge extrusion + recovery, 5 M104 total, min spacing 39.0 s.
- **Measured** `bridge-short-on`: the 1.5 s bridge is skipped
  ("below the minimum useful duration"); only 3 M104 total, min spacing 19.2 s.
- Scheduler rule added this round: a cold first group of a buffer ramps from
  the buffer start (nothing precedes it), later groups without lookahead room
  are skipped fail-closed ("insufficient lookahead in this buffer"); a buffer
  may end below the normal temperature and the following scheduled buffer owns
  the recovery (no boundary tail command, which only produced redundant M104
  pairs at the seam).

### 9.4 Disabled parity and timing

- **Measured**, non-comment G-code streams byte-identical between the
  candidate with the feature off and the pristine baseline build
  (3041db4893) for: bridge-long, bridge-short and the organic fixture
  (`diff <(grep -v '^;' off) <(grep -v '^;' base)` empty in all three).
- Feature-on vs feature-off streams differ **only** by M104 lines and the
  `; FEATURE_TEMP` comment lines (checked for bridge-long and bridge-short).
- No M109/G4 waits are introduced anywhere; all M104 spacings measured above.

### 9.5 GUI / preset usability

- `resources/ui_layout/default/filament.ui`: new "Feature temperature
  overrides (experimental)" group with the 12 per-filament fields.
- `resources/ui_layout/default/printer_fff.ui`: `feature_temperature_control`
  toggle plus all 13 thermal values (heating/cooling rates, response time,
  transition tolerance, min change, min feature duration, min time between
  changes, max deviation, max offset from normal, target min/max, dispatch
  lead, max flow at target).
- Key lists: the 12 override keys in `m_extruder_option_keys` and
  `s_Preset_filament_options`; the toggle and 13 thermal keys in
  `s_Preset_printer_options` (thermal keys are `coFloats`,
  `is_vector_extruder = true`, hence also in the extruder list).
- **Measured** round trip: a config carrying all 26 keys with distinct values
  was loaded and re-saved with the candidate CLI
  (`--load /tmp/ft-roundtrip.ini --save /tmp/ft-roundtrip-out.ini`, exit 0);
  all 26 keys reappear in the saved file with byte-identical values.
- Positive-offset representation is documented in every override tooltip
  (> 0 = absolute °C, < 0 = offset from the normal temperature) and
  `thermal_transition_tolerance` is used by the scheduler's transition
  completion band (previously unused).

### 9.6 Candidate identification

- Binary: `/home/rob/ft-temps/build/bin/a3dp-slicer` (.232, isolated;
  baseline build at `/home/rob/cz-baseline` untouched)
  sha256 `44bde8d15ebc8853860ab8ce759fb8d258d0d88211af0d6c146298c5f808a8e2`.
- Tests: 31 cases / 118 assertions, all passing (Catch2, standalone runner
  because the full test suite has pre-existing GCC-15 failures in unrelated
  test files).
- Still nothing committed, pushed, merged, deployed, or printed; no printer
  interaction of any kind.
