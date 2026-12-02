#!/usr/bin/env python3
"""Run the milling baseline fixture matrix on the .232 host (task t_53bb8376).

Usage (on .232): python3 run_all.py --slicer ~/A3dp-Slicer/build/bin/a3dp-slicer \
                  --fixtures <this dir> --out <out dir>
Writes <out>/manifest.json with exit status + export completeness per run,
kept strictly separate (a SIGSEGV after a complete export is recorded as such).
"""
import argparse
import hashlib
import json
import subprocess
import time
from pathlib import Path

# (run_name, [config inis in load order], model stl)
MATRIX = [
    ("C1_mill_classic_F1_cube",        ["base_milling_classic.ini"], "F1_cube_20mm.stl"),
    ("C1_mill_classic_F2_cyl",         ["base_milling_classic.ini"], "F2_cylinder_r10_h20.stl"),
    ("C1_mill_classic_F3_tube",        ["base_milling_classic.ini"], "F3_tube_r10_r5_h20.stl"),
    ("C1_mill_classic_F4_thinwall",    ["base_milling_classic.ini"], "F4_thinwall_tube_r10_r9_h20.stl"),
    ("C1_mill_classic_F4b_narrowhole", ["base_milling_classic.ini"], "F4b_box30_narrow_2mm_hole.stl"),
    ("C1_mill_classic_F5_L_islands",   ["base_milling_classic.ini"], "F5_L_bracket_plus_island.stl"),
    ("C1_mill_classic_F6_overhang",    ["base_milling_classic.ini"], "F6_steps_overhang_disk.stl"),
    ("C1c_ctrl_classic_F1_cube",        ["base_milling_classic.ini", "control_classic.ini"], "F1_cube_20mm.stl"),
    ("C1c_ctrl_classic_F2_cyl",         ["base_milling_classic.ini", "control_classic.ini"], "F2_cylinder_r10_h20.stl"),
    ("C1c_ctrl_classic_F3_tube",        ["base_milling_classic.ini", "control_classic.ini"], "F3_tube_r10_r5_h20.stl"),
    ("C1c_ctrl_classic_F4_thinwall",    ["base_milling_classic.ini", "control_classic.ini"], "F4_thinwall_tube_r10_r9_h20.stl"),
    ("C1c_ctrl_classic_F4b_narrowhole", ["base_milling_classic.ini", "control_classic.ini"], "F4b_box30_narrow_2mm_hole.stl"),
    ("C1c_ctrl_classic_F5_L_islands",   ["base_milling_classic.ini", "control_classic.ini"], "F5_L_bracket_plus_island.stl"),
    ("C1c_ctrl_classic_F6_overhang",    ["base_milling_classic.ini", "control_classic.ini"], "F6_steps_overhang_disk.stl"),
    ("C2_mill_arachne_F1_cube",        ["base_milling_classic.ini", "milling_arachne.ini"], "F1_cube_20mm.stl"),
    ("C2_mill_arachne_F2_cyl",         ["base_milling_classic.ini", "milling_arachne.ini"], "F2_cylinder_r10_h20.stl"),
    ("C2_mill_arachne_F3_tube",        ["base_milling_classic.ini", "milling_arachne.ini"], "F3_tube_r10_r5_h20.stl"),
    ("C2c_ctrl_arachne_F1_cube",        ["base_milling_classic.ini", "control_arachne.ini"], "F1_cube_20mm.stl"),
    ("C2c_ctrl_arachne_F2_cyl",         ["base_milling_classic.ini", "control_arachne.ini"], "F2_cylinder_r10_h20.stl"),
    ("C2c_ctrl_arachne_F3_tube",        ["base_milling_classic.ini", "control_arachne.ini"], "F3_tube_r10_r5_h20.stl"),
    ("C3_mill_multiextr_F1_cube",      ["base_milling_classic.ini", "milling_multiextruder.ini"], "F1_cube_20mm.stl"),
    ("C3_mill_multiextr_F3_tube",      ["base_milling_classic.ini", "milling_multiextruder.ini"], "F3_tube_r10_r5_h20.stl"),
    ("C3c_ctrl_multiextr_F1_cube",      ["base_milling_classic.ini", "control_multiextruder.ini"], "F1_cube_20mm.stl"),
    ("C3c_ctrl_multiextr_F3_tube",      ["base_milling_classic.ini", "control_multiextruder.ini"], "F3_tube_r10_r5_h20.stl"),
    ("C4_mill_laser_F3_tube",          ["base_milling_classic.ini", "milling_laser.ini"], "F3_tube_r10_r5_h20.stl"),
    ("C4c_ctrl_no_laser_F3_tube",       ["base_milling_classic.ini", "control_laser_off.ini"], "F3_tube_r10_r5_h20.stl"),
]

# determinism probe: identical repeat of one run
DETERMINISM_REPEAT = ("C1_mill_classic_F1_cube", ["base_milling_classic.ini"], "F1_cube_20mm.stl", "C1_mill_classic_F1_cube_REPEAT")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--slicer", required=True)
    ap.add_argument("--fixtures", required=True)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    fx = Path(args.fixtures).resolve()
    out = Path(args.out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    gcode_dir = out / "gcode"
    gcode_dir.mkdir(exist_ok=True)
    log_dir = out / "logs"
    log_dir.mkdir(exist_ok=True)

    runs = [(n, c, m) for n, c, m in MATRIX]
    runs.append((DETERMINISM_REPEAT[3], DETERMINISM_REPEAT[1], DETERMINISM_REPEAT[2]))

    manifest = {"slicer": str(Path(args.slicer).resolve()), "runs": []}
    for name, cfgs, model in runs:
        gcode_path = gcode_dir / f"{name}.gcode"
        cmd = [args.slicer, "--threads", "1", "--loglevel", "2", "--datadir", str(out / "datadir")]
        for c in cfgs:
            cmd += ["--load", str(fx / "configs" / c)]
        cmd += ["--export-gcode", "-o", str(gcode_path), str(fx / "stl" / model)]
        t0 = time.time()
        try:
            proc = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
            exit_code = proc.returncode
            stdout, stderr = proc.stdout, proc.stderr
            timed_out = False
        except subprocess.TimeoutExpired as e:
            exit_code, stdout, stderr, timed_out = -99, "", str(e), True
        dt = time.time() - t0
        gcode_bytes = gcode_path.stat().st_size if gcode_path.exists() else 0
        md5 = hashlib.md5(gcode_path.read_bytes()).hexdigest() if gcode_bytes else None
        (log_dir / f"{name}.stdout").write_text(stdout or "")
        (log_dir / f"{name}.stderr").write_text(stderr or "")
        manifest["runs"].append({
            "run": name, "configs": cfgs, "model": model,
            "exit_code": exit_code, "timed_out": timed_out,
            "duration_s": round(dt, 2),
            "gcode_path": str(gcode_path), "gcode_bytes": gcode_bytes, "gcode_md5": md5,
            "stderr_tail": (stderr or "")[-2000:],
        })
        print(f"{name}: exit={exit_code} bytes={gcode_bytes} {dt:.1f}s")
    (out / "manifest.json").write_text(json.dumps(manifest, indent=2))
    print(f"manifest -> {out / 'manifest.json'}")


if __name__ == "__main__":
    main()
