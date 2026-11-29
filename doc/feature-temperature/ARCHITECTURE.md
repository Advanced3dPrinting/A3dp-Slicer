# Predictive feature-specific temperature control — Phase 1 architecture

Status: experimental, opt-in, offline-validated. No printer interaction, no
deployment. Branch `experimental/predictive-feature-temperature` (base
`3041db489323356d73004ba3a62f9b9146e0677d`), changes left **uncommitted** in
the durable worktree `/opt/data/projects/predictive-feature-temperature`.

## 1. What it does

When `feature_temperature_control = 1` (printer setting, default OFF), the
slicer schedules plain non-blocking `M104 S<temp>` commands ahead of
extrusion features (bridges, overhangs, supports, gap fill, ...) using
per-filament feature overrides and a per-printer thermal response profile.
Predictions are deterministic first-order estimates: the model is documented
and annotated in the G-code (`; FEATURE_TEMP` comments); the stream is not
verified against a real printer by Phase 1.

## 2. Data flow

```
GCodeGenerator (per layer gcode, post-processing modes resolved)
  └─ CoolingBuffer::process_layer            (unchanged)
       └─ parse_layer_gcode                  (+e_length per CoolingLine)
       └─ calculate_layer_slowdown           (unchanged; times are final)
       └─ apply_layer_cooldown
            └─ schedule_feature_temperatures (NEW)
                 ├─ fail-closed scope decision (once per print)
                 ├─ feature timeline from ;_EXTRUDETYPE_ role markers
                 │    + TYPE_SET_FAN_SPEED detection (dynamic overhang fan)
                 │    + support-material detection ("first layer above supports")
                 ├─ feature_temperature_schedule()  (pure, FeatureTemperature.cpp)
                 └─ insertions: M104 + diagnostics per line
            └─ splice insertions before their lines   (NEW, 6 lines)
```

Source files (all under `src/libslic3r/`):

| File | Change |
|---|---|
| `GCode/FeatureTemperature.hpp` | NEW: pure scheduler API (`FTProfile`, `FTSegment`, `FTResult`, `feature_temperature_schedule`, `ft_resolve_target`), no libslic3r deps |
| `GCode/FeatureTemperature.cpp` | NEW: pure scheduling implementation |
| `GCode/FeatureTemperaturePolicy.hpp` | NEW: dependency-free custom G-code eligibility check (deny-by-default line classifier, safe-command whitelist), shared by the scope decision and the unit tests |
| `GCode/CoolingBuffer.cpp` | `e_length` on CoolingLine (flow estimate), `m_gcodegen`/`m_writer` refs, `schedule_feature_temperatures()` + splice in `apply_layer_cooldown()` |
| `GCode/CoolingBuffer.hpp` | method + persistent `FeatureTemperatureState` (active target per tool, pending "first layer above supports" target) |
| `GCode/GCodeWriter.hpp/.cpp` | `set_temperature_unconditional()`: invalidates the M104 de-dup cache, then calls `set_temperature` (plain non-blocking `M104 S<temp>`) |
| `GCode.cpp` | generator-side heater re-assert suppression, `ft_custom_gcode_sources()` centralized emission-path inventory, `feature_temperature_evaluate_scope()` (once, in `_do_export`, before the first transition), start-script persistent-effects scan on the expanded `start_gcode` (final heater/bed state rule), fail-closed cached getter, header diagnostic |
| `GCode.hpp` | `friend class CoolingBuffer` (read-only access to spiral-vase / pressure-equalizer / wipe-tower mode flags for fail-closed scoping); `feature_temperature_evaluate_scope(const Print&)` declaration |
| `PrintConfig.hpp/.cpp` | 12 filament overrides `feature_temperature_*` (0 = inherit; legacy: > 0 = absolute, < 0 = offset; `feature_temperature_relative` = 1: signed offsets ±), the `feature_temperature_relative` mode switch, printer toggle `feature_temperature_control` + 13 printer thermal profile options `thermal_*` |
| `Preset.cpp` | overrides added to `filament_options` |
| `tests/libslic3r/test_feature_temperature.cpp` | NEW: 41 Catch2 cases, 201 assertions (34 scheduler + 4 signed-relative + 3 custom-code policy) |
| `tests/libslic3r/CMakeLists.txt` | test registered |

## 3. Thermal policy (Phase 1, first-order constant-rate model)

For a feature group with target `T`, active target `A`, duration `d`, starting
at time `s`:

- `t_needed = |T − A| / rate + response_time − dispatch_lead`
- cooling transition inserted at `max(s − t_needed, prev_end − max_deviation/cooling_rate)`
  → the preceding feature is pre-conditioned at most `max_deviation` below its
  own target.
- heating (recovery) transition inserted at `max(s − t_needed, prev_end)`
  → recovery never re-heats inside a colder feature; it may complete during
  the following feature (documented transient, **no waits are added**).
- rate = heating_rate (T > A) or passive_cooling_rate (T < A).

Guards (each one independently skips or clamps):

- duration < `min_feature_duration` → skip
- `t_needed` > feature duration and transition cannot fit → skip
- `|T − A|` < `min_temperature_change` → skip
- insertion point would fall before buffer start → skip
- two transitions closer than `min_time_between_changes` → skip
- dynamic overhang fan active inside the group (`enable_dynamic_fan_speeds`,
  overhang fan overrides) → skip
- estimated volumetric flow > `thermal_max_flow_at_target` → skip (cold melt cap)
- resolved target clamped to `±max_offset_from_normal`, then
  `thermal_target_min/max` (printer floors/ceilings)
- trailing override at buffer end without verifiable recovery → skipped unless
  within `max_deviation` of base

Fail-closed scope (auto-disable for the whole print, logged once):

- spiral vase, pressure equalizer, wipe tower, Prusa XL printer
  (Bambu-inherited `M104 P` backtrace), generator print temperature overrides,
- ANY executable custom G-code with unknown heater side effects on ANY
  emission path (see §3b),
- any buffer containing a tool change (that layer keeps normal temps and the
  active target is forgotten),
- layer 0 (first-layer temperature logic owns the nozzle),
- non-positive heating or cooling rate.

## 3b. Custom G-code policy (Phase 1: no trusted-macro mechanism)

Architecture decision: there is **no** trusted/declared macro mechanism in
Phase 1. User hooks are preserved verbatim; if executable custom code cannot
be accounted for anywhere in the job, predictive scheduling is disabled for
the whole job **before the first transition**, with a diagnostic (log line +
`; FEATURE_TEMP predictive scheduling disabled: <reason>` in the G-code
header).

Provenance and eligibility are centralized: the single inventory
`ft_custom_gcode_sources()` (GCode.cpp) collects the raw text of every
user-writable emission path, and the single eligibility check
`FeatureTemperaturePolicy.hpp` (deny-by-default: a line is safe only if
empty, a comment, or a whitelisted command with no heater side effects)
scans it. `GCodeGenerator::feature_temperature_evaluate_scope(print)` runs
once in `_do_export` before any layer is processed; the argument-less
`feature_temperature_disabled_reason()` only reads the cached decision and
fails closed when it has not run. Covered paths:

| Path | Level |
|---|---|
| `layer_gcode`, `before_layer_gcode`, `between_objects_gcode`, `feature_gcode`, `pause_print_gcode`, `toolchange_gcode`, `color_change_gcode`, `template_custom_gcode`, `start_filament_gcode[]`, `end_filament_gcode[]` | global |
| `region_gcode` — print default region config + every effective PrintRegion + every object default region config | per region |
| `object_gcode` — every PrintObject | per object |
| project custom events — `Custom` items carry raw user G-code; `PausePrint` messages are checked for line-break injection (they are emitted as `M117 <msg>`) | project model |
| `milling_toolchange_start/end_gcode`, `laser_toolchange_start/end_gcode`, `laser_enable_gcode`, `laser_disable_gcode` | global (empty for FFF) |
| `gcode_substitutions` (any non-empty entry) | post-processing |
| `post_process` (any non-empty entry) | post-processing |

Deliberate exclusion, replaced in t_21e1a0ef by an explicit rule: `start_gcode`
was previously excluded because it runs outside the buffered layers, but
re-asserting the layer-0 temperature alone does NOT rule out its persistent
effects (fan, print speed, extrusion flow, pressure advance, unknown macros
all persist into every scheduled buffer). The start script is now scanned in
`_do_export` on its **expanded** text (placeholder parser applied, so
`M109 S[first_layer_temperature]` is checked as the literal value it becomes)
with a stricter classifier (`first_unsafe_start_gcode_line`,
FeatureTemperaturePolicy.hpp): every executable line must be provably inert
for the thermal/time model (motion/homing, unit & positioning mode, extrusion
mode, display messages, dwell, pause, motors off) or be a heater/bed command
(`M104`/`M109`/`M140`/`M190`) whose **final** target equals exactly the state
the model assumes at layer 1 (first layer temperature, else the normal
extrusion temperature; bed: first layer bed temperature). Resetting the
temperature alone is insufficient: a persistent `M106`/`M107` fan, `M220`
speed or `M221` flow override denies even with a matching final `M109`.
`end_gcode` needs no scan: it runs after the last buffered layer and no
scheduled extrusion follows it, so its persistent effects are ruled out by
position (later postprocessors are denied separately). Placeholder expansion
cannot synthesize a command word not literally present in the scanned source
text, so raw-text scanning is sound for command detection.

Deny semantics: a literal `M104`/`M109` in a *buffered-layer hook* is denied —
it is an explicit user heater instruction the thermal model cannot own (the
model would no longer be authoritative); whitelisted commands (`M105 M106 M107
M117 M118 M400 M600 M601 M25 M226 M0 M1 M84 M18 G4`) are accepted. The start
script follows the stricter rule above: heater commands are allowed there only
when the script leaves exactly the assumed initial state.

## 4. Known limitations (Phase 1)

- Predictions, not measurements: heating/cooling rates are user-supplied
  estimates; the scheduler never observes actual nozzle temperature.
- No reordering, no waits, no post-print compensation: a transiently deviant
  feature boundary is possible by design when recovery cannot fit.
- Bed temperature and chamber effects are not modeled; passive cooling rate
  is a constant.
- `;_EXTRUDETYPE_` markers do not distinguish external-bridge vs internal
  bridge *inside* organic support interfaces (they map to their roles), and
  roles without an override (skirt, ironing, thin wall, wipe tower, custom)
  always run at the normal temperature.
- "First layer above supports" is a layer context: the target is scheduled at
  the tail of the support layer's buffer and applies to the next buffer's
  base-temperature groups (see FeatureTemperature.hpp header comment).
- Sequential printing (`complete_objects`): feature scheduling operates per
  buffer; tool changes remain fail-closed.
- Signed relative offsets (`feature_temperature_relative`, added in
  t_21e1a0ef) are a per-filament global mode, not per-role: when enabled,
  EVERY non-zero override value is a signed offset from the normal
  temperature (+ hotter, - colder, 0 inherits), which is the only unambiguous
  way to express a positive offset. Mixing absolute and relative values
  across roles requires the legacy mode (positive = absolute, negative =
  offset). Existing experimental profiles are unaffected (default off).
- Start-script eligibility is deliberately conservative: persistent fan
  (`M106`/`M107`), speed (`M220`), flow (`M221`), pressure-advance and any
  unknown macro in `start_gcode` deny the whole job even when the script ends
  with a matching `M109`; heater/bed parameters are matched case-sensitively
  (lowercase `s270` denies); `M104 P` multi-heater forms deny. Ordinary
  motion/setup blocks and a final heater state equal to the assumed layer-1
  temperature stay enabled.
- `end_gcode` is not scanned: it runs after the last scheduled extrusion, so
  its persistent effects are ruled out by position (not by content).
- The `feature_temperature_relative` UI entry is a single checkbox on the
  filament tab (Signed relative offsets); the per-role value fields keep
  their numeric editors.

## 5. Verification (offline only)

- Unit: `tests/libslic3r/test_feature_temperature.cpp` (24 cases / 73
  assertions) — run in the libslic3r test binary on the isolated .232 build.
- Parity: candidate binary with the feature disabled produces byte-identical
  G-code to the pristine baseline binary `3041db4893` (modulo the generation
  timestamp) on the same fixture/config set — see
  `experiments/feature-temperature/run_experiments.sh` and RESULTS.md.
- Behavior: overhang-organic fixture with supports (applied transitions +
  skips + first-layer-above-supports context) and gapslits (gap-fill groups
  skipped). Generated streams carry `; FEATURE_TEMP` annotations with
  `(predicted)` markers.
