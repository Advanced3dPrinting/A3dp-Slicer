#!/usr/bin/env python3
"""Phase 5 milling regression orchestrator (task t_3c2822d4).

Runs the full Phase 2 matrix (Phase 2 configs + v2 winding-corrected fixtures +
H1 label fixture + one new stock-allowance probe) against a slicer binary,
then:
  1. runs the Phase 2 independent analyzer (analyze_gcode.py, imported),
  2. runs validate_sequence.py checks (sequencing / machine state),
  3. runs validate_geometry.py checks (analytical + swept-cutter geometry),
  4. byte-compares every control run and every unchanged-geometry milling run
     against the Phase 2 "before" baseline exports (header timestamp excluded),
  5. verifies determinism (repeat run byte-identical modulo header),
  6. writes regression_report.json with per-check pass/fail.

Export completeness is judged from the G-code itself and recorded separately
from process exit status (a post-export crash must not read as a bad export).

Usage (on the slicer host):
  python3 run_regression.py --slicer ~/A3dp-Slicer/build/bin/a3dp-slicer \
      --repo-fixtures . --out results [--baseline-gcode-dir ~/milling-baseline-t53bb8376/results/gcode]
"""
import argparse
import hashlib
import json
import re
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "milling-baseline"))
import analyze_gcode  # Phase 2 independent analyzer (reused, not duplicated)
sys.path.insert(0, str(HERE))
import validate_geometry
import validate_sequence

# (run_name, [config inis - "B:" = baseline configs dir, "V:" = this dir], model path suffix)
# models live in fixtures/milling-baseline-v2/stl unless prefixed "L:" (labels) 
MATRIX = [
    ("C1_mill_classic_F1_cube",        ["B:base_milling_classic.ini"], "F1_cube_20mm.stl"),
    ("C1_mill_classic_F2_cyl",         ["B:base_milling_classic.ini"], "F2_cylinder_r10_h20.stl"),
    ("C1_mill_classic_F3_tube",        ["B:base_milling_classic.ini"], "F3_tube_r10_r5_h20.stl"),
    ("C1_mill_classic_F4_thinwall",    ["B:base_milling_classic.ini"], "F4_thinwall_tube_r10_r9_h20.stl"),
    ("C1_mill_classic_F4b_narrowhole", ["B:base_milling_classic.ini"], "F4b_box30_narrow_2mm_hole.stl"),
    ("C1_mill_classic_F5_L_islands",   ["B:base_milling_classic.ini"], "F5_L_bracket_plus_island.stl"),
    ("C1_mill_classic_F6_overhang",    ["B:base_milling_classic.ini"], "F6_steps_overhang_disk.stl"),
    ("C1c_ctrl_classic_F1_cube",        ["B:base_milling_classic.ini", "B:control_classic.ini"], "F1_cube_20mm.stl"),
    ("C1c_ctrl_classic_F2_cyl",         ["B:base_milling_classic.ini", "B:control_classic.ini"], "F2_cylinder_r10_h20.stl"),
    ("C1c_ctrl_classic_F3_tube",        ["B:base_milling_classic.ini", "B:control_classic.ini"], "F3_tube_r10_r5_h20.stl"),
    ("C1c_ctrl_classic_F4_thinwall",    ["B:base_milling_classic.ini", "B:control_classic.ini"], "F4_thinwall_tube_r10_r9_h20.stl"),
    ("C1c_ctrl_classic_F4b_narrowhole", ["B:base_milling_classic.ini", "B:control_classic.ini"], "F4b_box30_narrow_2mm_hole.stl"),
    ("C1c_ctrl_classic_F5_L_islands",   ["B:base_milling_classic.ini", "B:control_classic.ini"], "F5_L_bracket_plus_island.stl"),
    ("C1c_ctrl_classic_F6_overhang",    ["B:base_milling_classic.ini", "B:control_classic.ini"], "F6_steps_overhang_disk.stl"),
    ("C2_mill_arachne_F1_cube",        ["B:base_milling_classic.ini", "B:milling_arachne.ini"], "F1_cube_20mm.stl"),
    ("C2_mill_arachne_F2_cyl",         ["B:base_milling_classic.ini", "B:milling_arachne.ini"], "F2_cylinder_r10_h20.stl"),
    ("C2_mill_arachne_F3_tube",        ["B:base_milling_classic.ini", "B:milling_arachne.ini"], "F3_tube_r10_r5_h20.stl"),
    ("C2c_ctrl_arachne_F1_cube",        ["B:base_milling_classic.ini", "B:control_arachne.ini"], "F1_cube_20mm.stl"),
    ("C2c_ctrl_arachne_F2_cyl",         ["B:base_milling_classic.ini", "B:control_arachne.ini"], "F2_cylinder_r10_h20.stl"),
    ("C2c_ctrl_arachne_F3_tube",        ["B:base_milling_classic.ini", "B:control_arachne.ini"], "F3_tube_r10_r5_h20.stl"),
    ("C3_mill_multiextr_F1_cube",      ["B:base_milling_classic.ini", "B:milling_multiextruder.ini"], "F1_cube_20mm.stl"),
    ("C3_mill_multiextr_F3_tube",      ["B:base_milling_classic.ini", "B:milling_multiextruder.ini"], "F3_tube_r10_r5_h20.stl"),
    ("C3c_ctrl_multiextr_F1_cube",      ["B:base_milling_classic.ini", "B:control_multiextruder.ini"], "F1_cube_20mm.stl"),
    ("C3c_ctrl_multiextr_F3_tube",      ["B:base_milling_classic.ini", "B:control_multiextruder.ini"], "F3_tube_r10_r5_h20.stl"),
    ("C4_mill_laser_F3_tube",          ["B:base_milling_classic.ini", "B:milling_laser.ini"], "F3_tube_r10_r5_h20.stl"),
    ("C4b_mill_laser_F6_overhang",     ["B:base_milling_classic.ini", "B:milling_laser.ini"], "F6_steps_overhang_disk.stl"),
    ("C4c_ctrl_no_laser_F3_tube",       ["B:base_milling_classic.ini", "B:control_laser_off.ini"], "F3_tube_r10_r5_h20.stl"),
    ("C4d_ctrl_no_laser_F6_overhang",   ["B:base_milling_classic.ini", "B:control_laser_off.ini"], "F6_steps_overhang_disk.stl"),
    ("D1_zlift5_F1_cube",              ["B:base_milling_classic.ini", "B:probe_zlift5.ini"], "F1_cube_20mm.stl"),
    ("D2_zoffset1_F1_cube",            ["B:base_milling_classic.ini", "B:probe_zoffset1.ini"], "F1_cube_20mm.stl"),
    ("D3_extrasize200_F1_cube",        ["B:base_milling_classic.ini", "V:probe_extra_size200.ini"], "F1_cube_20mm.stl"),
    ("R1_repeat_C1_F1_cube",           ["B:base_milling_classic.ini"], "F1_cube_20mm.stl"),
    ("H1_labels_twoobj_3mf",           ["L:base_milling_classic.ini", "V:labels_gcode.ini"], "L:H1_twoobj_labelplate.3mf"),
]

# config dir prefix -> directory (resolved in main())
CFG_DIRS = {"B": "milling-baseline/configs", "L": "milling-labels/configs",
            "V": "milling-validation/configs"}

HEADER_RE = re.compile(r"^; generated by\b.*\b\d{4}-\d{2}-\d{2}\b")


def export_complete(gcode_path):
    """Independent of exit status: stats block present AND M84 terminator
    anywhere in the file (the file ends with the slicer config dump after M84)."""
    if not gcode_path.exists() or gcode_path.stat().st_size == 0:
        return False, "missing or empty"
    text = gcode_path.read_text(errors="replace")
    has_stats = "; filament used" in text
    has_m84 = "\nM84" in text or text.startswith("M84")
    return has_stats and has_m84, f"stats={has_stats} M84={has_m84}"


def retract_histogram(path):
    from validate_sequence import parse
    _, _, global_retracts, _ = parse(path)
    return sorted({round(d, 1) for _, d in global_retracts})


def diff_modulo_header(a_path, b_path):
    """Byte-level comparison excluding the '; generated by ... at <date>' header line.
    Returns (identical, n_diff_lines, first_diffs)."""
    if not a_path.exists() or not b_path.exists():
        return False, -1, ["missing file"]
    a = [l for l in a_path.read_text(errors="replace").splitlines() if not HEADER_RE.match(l)]
    b = [l for l in b_path.read_text(errors="replace").splitlines() if not HEADER_RE.match(l)]
    if a == b:
        return True, 0, []
    diffs = [f"line {i+1}: A={a[i]!r} B={b[i]!r}" for i in range(min(len(a), len(b)))
             if a[i] != b[i]][:5]
    if len(a) != len(b):
        diffs.append(f"line count A={len(a)} B={len(b)}")
    return False, sum(1 for i in range(min(len(a), len(b))) if a[i] != b[i]) + abs(len(a) - len(b)), diffs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--slicer", required=True)
    ap.add_argument("--repo-fixtures", required=True, help="repo root containing fixtures/")
    ap.add_argument("--out", required=True)
    ap.add_argument("--baseline-gcode-dir", default=None,
                    help="Phase 2 baseline gcode dir for before/after comparison")
    ap.add_argument("--only", default=None, help="comma-separated run-name filter for smoke tests")
    ap.add_argument("--gcode-only", action="store_true",
                    help="re-validate existing gcode/logs in --out without re-slicing; "
                         "writes regression_report_reval.json")
    args = ap.parse_args()

    fxroot = Path(args.repo_fixtures).resolve()
    base_cfg = fxroot / "milling-baseline" / "configs"
    v2_stl = fxroot / "milling-baseline-v2" / "stl"
    labels_stl = fxroot / "milling-labels" / "stl"
    out = Path(args.out).resolve()
    gcode_dir = out / "gcode"; gcode_dir.mkdir(parents=True, exist_ok=True)
    log_dir = out / "logs"; log_dir.mkdir(exist_ok=True)

    baseline_dir = Path(args.baseline_gcode_dir) if args.baseline_gcode_dir else None

    # D1/D2 one-variable probe configs (Phase 2 ran them as extra --load lines;
    # they were not committed with the Phase 2 configs, so materialize them here)
    for probe, line in (("probe_zlift5.ini", "milling_z_lift = 5"),
                        ("probe_zoffset1.ini", "milling_z_offset = 1")):
        p = base_cfg / probe
        if not p.exists():
            p.write_text(f"# milling-validation: Phase 2 one-variable probe\n{line}\n")

    matrix = MATRIX
    if args.only:
        want = set(args.only.split(","))
        matrix = [m for m in MATRIX if m[0] in want]
    manifest = {"slicer": str(Path(args.slicer).resolve()), "runs": []}
    for name, cfgs, model in matrix:
        gcode_path = gcode_dir / f"{name}.gcode"
        if args.gcode_only:
            if not gcode_path.exists():
                continue
            complete, why = export_complete(gcode_path)
            manifest["runs"].append({"run": name, "config": cfgs, "model": model,
                                     "gcode_path": str(gcode_path), "exit_code": 0,
                                     "timed_out": False, "seconds": None, "reused": True,
                                     "export_complete": complete, "export_detail": why})
            continue
        cmd = [args.slicer, "--threads", "1", "--loglevel", "2",
               "--datadir", str(out / "datadir")]
        for c in cfgs:
            d, fn = c.split(":", 1)
            p = fxroot / CFG_DIRS[d] / fn
            cmd += ["--load", str(p)]
        mpath = labels_stl / model[2:] if model.startswith("L:") else v2_stl / model
        cmd += ["--export-gcode", "-o", str(gcode_path), str(mpath)]
        t0 = time.time()
        try:
            proc = subprocess.run(cmd, capture_output=True, text=True, timeout=900)
            exit_code, stdout, stderr, timed_out = proc.returncode, proc.stdout, proc.stderr, False
        except subprocess.TimeoutExpired as e:
            exit_code, stdout, stderr, timed_out = -99, "", str(e), True
        dt = time.time() - t0
        (log_dir / f"{name}.stdout").write_text(stdout or "")
        (log_dir / f"{name}.stderr").write_text(stderr or "")
        complete, why = export_complete(gcode_path)
        manifest["runs"].append({
            "run": name, "configs": cfgs, "model": model,
            "exit_code": exit_code, "timed_out": timed_out,
            "duration_s": round(dt, 2),
            "gcode_path": str(gcode_path),
            "gcode_bytes": gcode_path.stat().st_size if gcode_path.exists() else 0,
            "gcode_md5": hashlib.md5(gcode_path.read_bytes()).hexdigest() if gcode_path.exists() else None,
            "export_complete": complete, "export_detail": why,
            "stderr_tail": (stderr or "")[-1500:],
        })
        print(f"{name}: exit={exit_code} complete={complete} bytes={manifest['runs'][-1]['gcode_bytes']} {dt:.1f}s")
    (out / "manifest.json").write_text(json.dumps(manifest, indent=2))

    # ---- D1/D2 probe configs: Phase 2 kept them in its configs dir; if absent, write them
    for probe, line in (("probe_zlift5.ini", "milling_z_lift = 5"),
                        ("probe_zoffset1.ini", "milling_z_offset = 1")):
        p = base_cfg / probe
        if not p.exists():
            p.write_text(f"# milling-validation: Phase 2 one-variable probe\n{line}\n")

    # ---- 1. Phase 2 analyzer
    analysis = []
    for run in manifest["runs"]:
        gp = Path(run["gcode_path"])
        a = analyze_gcode.analyze_gcode(gp)
        a["run"] = run["run"]; a["exit_code"] = run["exit_code"]
        analysis.append(a)
    (out / "analysis.json").write_text(json.dumps(analysis, indent=2))

    # ---- 2. sequence validation
    seq_ok = True
    seq_results = []
    label_balance = None
    for run in manifest["runs"]:
        gp = Path(run["gcode_path"])
        if run["exit_code"] != 0 or not gp.exists():
            continue
        r = validate_sequence.check_run(run["run"], gp, retract_length=2.0, milling_speed=30.0)
        seq_results.append(r)
        seq_ok &= not r["errors"]
        if run["run"].startswith("H1"):
            label_balance = validate_sequence.check_label_balance(gp)
            seq_ok &= not label_balance["problems"]

    # ---- 3. geometry validation
    geo_ok = True
    geo_results = []
    for run in manifest["runs"]:
        gp = Path(run["gcode_path"])
        if run["exit_code"] != 0 or not gp.exists():
            continue
        ok, details = validate_geometry.check_run_geometry(run["run"], gp, run["model"],
                                                           expect_blocks="ctrl" not in run["run"])
        geo_results.append(details)
        geo_ok &= ok

    # stock allowance probe
    g1 = gcode_dir / "C1_mill_classic_F1_cube.gcode"
    g3 = gcode_dir / "D3_extrasize200_F1_cube.gcode"
    allowance = validate_geometry.check_stock_allowance(g1, g3) if g3.exists() else {}

    # ---- 4. before/after byte comparison vs Phase 2 baseline
    comparisons = []
    if baseline_dir and baseline_dir.exists():
        for run in manifest["runs"]:
            after = Path(run["gcode_path"])
            before = baseline_dir / after.name
            if not before.exists():
                comparisons.append({"run": run["run"], "before": "absent-in-baseline"})
                continue
            identical, ndiff, first = diff_modulo_header(before, after)
            entry = {"run": run["run"], "identical_mod_header": identical,
                     "n_diff_lines": ndiff, "first_diffs": first}
            # retract-depth census must match the baseline exactly (pre-existing
            # absolute-E layer-change retract behavior must not drift)
            if not identical:
                try:
                    ha = retract_histogram(after)
                    hb = retract_histogram(before)
                    entry["retract_histogram_equal"] = ha == hb
                    if ha != hb:
                        entry["retract_hist_after"] = ha
                        entry["retract_hist_before"] = hb
                except Exception as e:  # pragma: no cover
                    entry["retract_histogram_equal"] = f"error: {e}"
            comparisons.append(entry)

    # ---- 5. determinism (R1 vs C1 modulo header)
    determinism = None
    c1 = gcode_dir / "C1_mill_classic_F1_cube.gcode"
    r1 = gcode_dir / "R1_repeat_C1_F1_cube.gcode"
    if c1.exists() and r1.exists():
        identical, ndiff, first = diff_modulo_header(c1, r1)
        determinism = {"identical_mod_header": identical, "n_diff_lines": ndiff, "first_diffs": first}

    # dead-option probe: milling_z_offset is documented dead (F-10) — output
    # must be byte-identical to C1 modulo header
    dead_opt = None
    d2 = gcode_dir / "D2_zoffset1_F1_cube.gcode"
    if c1.exists() and d2.exists():
        identical, ndiff, first = diff_modulo_header(c1, d2)
        dead_opt = {"probe": "milling_z_offset = 1", "identical_to_C1_mod_header": identical,
                    "n_diff_lines": ndiff, "first_diffs": first}

    # ---- diagnostics scan (unsafe geometry must be loud, never silent)
    diag = {}
    for run in manifest["runs"]:
        txt = ""
        for stream in ("stderr", "stdout"):
            sd = log_dir / f"{run['run']}.{stream}"
            if sd.exists():
                txt += sd.read_text() + "\n"
        hits = {
            "narrower_than_cutter": txt.count("narrower than the milling cutter"),
            "no_safe_entry": txt.count("no safe entry point could be established"),
            "no_tool_with_id": txt.count("no tool with id"),
            "macro_empty_warning": txt.count("milling_toolchange_start_gcode is empty"),
        }
        if any(hits.values()):
            diag[run["run"]] = hits

    report = {
        "slicer": manifest["slicer"],
        "n_runs": len(manifest["runs"]),
        "exit_vs_export": [
            {"run": r["run"], "exit_code": r["exit_code"], "timed_out": r["timed_out"],
             "export_complete": r["export_complete"], "detail": r["export_detail"]}
            for r in manifest["runs"]],
        "sequence_all_ok": seq_ok, "sequence": seq_results,
        "label_balance_H1": label_balance,
        "geometry_all_ok": geo_ok, "geometry": geo_results,
        "stock_allowance": allowance,
        "determinism": determinism,
        "dead_option_probe": dead_opt,
        "baseline_comparisons": comparisons,
        "stderr_diagnostics": diag,
    }
    report_path = out / ("regression_report_reval.json" if args.gcode_only
                         else "regression_report.json")
    (out / report_path.name).write_text(json.dumps(report, indent=2))

    # ---- console summary
    print("\n=== summary ===")
    print(f"runs: {len(manifest['runs'])}")
    bad = [r for r in manifest["runs"] if r["exit_code"] != 0 or not r["export_complete"]]
    print(f"exit!=0 or export incomplete: {len(bad)}")
    for r in bad:
        print(f"  {r['run']}: exit={r['exit_code']} complete={r['export_complete']}")
    print(f"sequence_all_ok={seq_ok}  geometry_all_ok={geo_ok}")
    print(f"allowance={json.dumps(allowance)}")
    print(f"determinism={json.dumps(determinism)}")
    if comparisons:
        n_ident = sum(1 for c in comparisons if c.get("identical_mod_header"))
        print(f"baseline-identical runs (mod header): {n_ident}/{len(comparisons)}")
        for c in comparisons:
            if not c.get("identical_mod_header") and "n_diff_lines" in c:
                print(f"  differs: {c['run']} ({c['n_diff_lines']} diff lines)")
    print(f"report -> {report_path}")


if __name__ == "__main__":
    main()
