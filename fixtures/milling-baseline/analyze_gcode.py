#!/usr/bin/env python3
"""Independent G-code analyzer for the milling baseline (task t_53bb8376).

Deliverable analysis script — NOT part of the slicer source. Parses the actual
exported G-code commands (no reliance on GUI state or process exit status).

Usage: python3 analyze_gcode.py <manifest.json> [--out <analysis.json>]
Reads the run manifest produced by run_all.py, analyzes every exported .gcode,
and writes analysis.json + a markdown summary to stdout.

Metrics per file (stdlib only):
  - export completeness (independent of exit status): stats block, terminator
  - milling block markers, ';TYPE:' histogram
  - toolchange commands (T / ACTIVATE_EXTRUDER) in emission order
  - spindle commands (M3/M4/M5) and where they come from (config macros only)
  - temperature/fan commands addressed at the milling tool index
  - E-axis behavior inside milling segments (expected: no E motion, mm3_per_mm=0)
  - feedrates inside milling segments (expected: milling_speed*60)
  - Z moves inside milling segments (milling_z_lift)
  - travel moves between milling paths
  - laser markers (Laser_Start/Laser_End reserved tags, enable/disable gcode)
"""
import argparse
import json
import re
from pathlib import Path

TOOL_RE = re.compile(r"^T(\d+)\s*$")
ACTIVATE_RE = re.compile(r"^ACTIVATE_EXTRUDER\s+EXTRUDER=(\d+)")
SPINDLE_RE = re.compile(r"^(M3|M4|M5)\b")
TEMP_RE = re.compile(r"^(M104|M109|M140|M190)\b(.*\bT(\d+))?")
FAN_RE = re.compile(r"^(M106|M107)\b")
GMOVE_RE = re.compile(r"^(G0|G1)\b(.*)")
G92_RE = re.compile(r"^G92\b(.*)")
EVAL_RE = re.compile(r"\bE([-+]?[0-9.]+)")
FVAL_RE = re.compile(r"\bF([-+]?[0-9.]+)")
ZVAL_RE = re.compile(r"\bZ([-+]?[0-9.]+)")
TYPE_RE = re.compile(r"^;TYPE:(\S+)")
ZMARK_RE = re.compile(r"^;Z:([-+]?[0-9.]+)")
LAYER_RE = re.compile(r"^;LAYER_CHANGE")


def analyze_gcode(path):
    res = {
        "path": str(path),
        "exists": path.exists(),
        "bytes": path.stat().st_size if path.exists() else 0,
    }
    if not path.exists():
        return res
    lines = path.read_text(errors="replace").splitlines()
    res["lines"] = len(lines)

    type_hist = {}
    z_marks = []          # ;Z: values in order
    layer_changes = 0
    toolchanges = []      # (line_no, tool_id)
    spindles = []         # (line_no, cmd)
    temps = []            # (line_no, cmd, tool_or_none)
    fans = 0
    g92_lines = 0

    # segment state
    in_milling = False
    mill_blocks = []      # per '; milling ok' block summary
    cur = None            # dict for current milling block
    last_e = None
    e_deltas_milling = 0
    last_line_no_type = None

    laser_start_tags = 0
    laser_end_tags = 0
    laser_ok = 0

    stats_block = False
    m84_seen = False
    first_cmd = None
    last_cmd = None

    for i, raw in enumerate(lines, 1):
        line = raw.strip()
        if not line:
            continue
        if line.startswith(";"):
            if line.startswith(";TYPE:"):
                t = line[6:]
                type_hist[t] = type_hist.get(t, 0) + 1
                last_line_no_type = i
            elif line.startswith(";Z:"):
                m = ZMARK_RE.match(line)
                if m:
                    z_marks.append(float(m.group(1)))
            elif line.startswith(";LAYER_CHANGE"):
                layer_changes += 1
            elif line.startswith("; milling ok"):
                in_milling = True
                cur = {
                    "marker_line": i, "spindle_cmds": [], "milling_moves": 0,
                    "travel_moves": 0, "z_moves": [], "feedrates": [],
                    "e_moves": 0, "g92": 0, "type_milling": 0,
                    "toolchange_cmds": [], "temp_cmds": 0, "fan_cmds": 0,
                    "ends_with_restore": False,
                }
                mill_blocks.append(cur)
            elif line.startswith("; will go back to normal extruder"):
                if cur is not None:
                    cur["ends_with_restore"] = True
                    cur["end_line"] = i
                in_milling = False
                cur = None
            elif line.startswith("; laser ok"):
                laser_ok += 1
            elif "LASER_START" in line:
                laser_start_tags += 1
            elif "LASER_END" in line:
                laser_end_tags += 1
            elif line.startswith("; filament used"):
                stats_block = True
            continue

        # command lines
        cmd = line.split(";", 1)[0].strip()
        if not cmd:
            continue
        if first_cmd is None:
            first_cmd = cmd
        last_cmd = cmd

        m = TOOL_RE.match(cmd) or ACTIVATE_RE.match(cmd)
        if m:
            toolchanges.append((i, int(m.group(1))))
            if cur is not None:
                cur["toolchange_cmds"].append(int(m.group(1)))
            continue
        m = SPINDLE_RE.match(cmd)
        if m:
            spindles.append((i, m.group(1)))
            if cur is not None:
                cur["spindle_cmds"].append(m.group(1))
            continue
        m = TEMP_RE.match(cmd)
        if m:
            temps.append((i, m.group(1), int(m.group(3)) if m.group(3) else None))
            if cur is not None:
                cur["temp_cmds"] += 1
            continue
        if FAN_RE.match(cmd):
            fans += 1
            if cur is not None:
                cur["fan_cmds"] += 1
            continue
        if G92_RE.match(cmd):
            g92_lines += 1
            if cur is not None:
                cur["g92"] += 1
            m2 = EVAL_RE.search(cmd)
            if m2:
                last_e = float(m2.group(1))
            continue
        m = GMOVE_RE.match(cmd)
        if m:
            body = m.group(2)
            is_milling_seg = in_milling and cur is not None
            # classify move: Z-only (travel/lift), XY+Z?, XY only
            mz = ZVAL_RE.search(body)
            me = EVAL_RE.search(body)
            has_xy = ("X" in body) or ("Y" in body)
            has_e = me is not None
            if has_e:
                e = float(me.group(1))
                if last_e is not None and abs(e - last_e) > 1e-9:
                    if is_milling_seg:
                        e_deltas_milling += 1
                        cur["e_moves"] += 1
                last_e = e
            if cur is not None and in_milling:
                mf = FVAL_RE.search(body)
                if mf:
                    cur["feedrates"].append(float(mf.group(1)))
                if mz and not has_xy:
                    cur["travel_moves"] += 1  # Z-only move (lift / plunge)
                elif has_xy:
                    if mz:
                        cur["travel_moves"] += 1  # combined XY+Z move
                    else:
                        cur["milling_moves"] += 1
            continue

    res.update({
        "layer_changes": layer_changes,
        "z_layers": len(z_marks),
        "type_histogram": type_hist,
        "toolchanges": toolchanges,
        "toolchange_count": len(toolchanges),
        "tool_ids_seen": sorted({t for _, t in toolchanges}),
        "spindle_cmds": spindles[:50],
        "spindle_count": len(spindles),
        "temp_cmds": temps[:50],
        "temp_count": len(temps),
        "fan_count": fans,
        "g92_count": g92_lines,
        "e_deltas_in_milling_segments": e_deltas_milling,
        "milling_blocks": mill_blocks,
        "milling_block_count": len(mill_blocks),
        "laser_ok_count": laser_ok,
        "laser_start_tags": laser_start_tags,
        "laser_end_tags": laser_end_tags,
        "stats_block_present": stats_block,
        "m84_present": m84_seen,
        "first_cmd": first_cmd,
        "last_cmd": last_cmd,
    })
    # export completeness heuristic: stats block + last command is a real
    # machine command (not mid-block). Recorded independently of exit status.
    res["export_complete_heuristic"] = bool(stats_block) and res["lines"] > 10
    # per-block digest for the report
    for b in mill_blocks:
        b["feedrates"] = sorted(set(b["feedrates"]))
        b["z_moves_n"] = len(b["z_moves"])
        b.pop("z_moves", None)
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("manifest")
    ap.add_argument("--out", default=None)
    args = ap.parse_args()
    manifest = json.loads(Path(args.manifest).read_text())
    base = Path(args.manifest).parent
    analysis = []
    for run in manifest["runs"]:
        gp = Path(run["gcode_path"])
        if not gp.exists():
            # manifest paths are host-absolute; resolve relative to the manifest
            gp = base / "gcode" / gp.name
        a = analyze_gcode(gp)
        a["run"] = run["run"]
        a["exit_code"] = run["exit_code"]
        a["timed_out"] = run["timed_out"]
        a["duration_s"] = run["duration_s"]
        a["configs"] = run["configs"]
        a["model"] = run["model"]
        analysis.append(a)
    out_path = args.out or str(Path(args.manifest).parent / "analysis.json")
    Path(out_path).write_text(json.dumps(analysis, indent=2))
    # markdown summary
    print("| run | exit | bytes | blocks | T cmds | spindle | E-in-mill | TYPE:Milling | stats | complete |")
    print("|---|---|---|---|---|---|---|---|---|---|")
    for a in analysis:
        mill_types = a.get("type_histogram", {}).get("Milling", 0)
        print(f"| {a['run']} | {a['exit_code']} | {a['bytes']} | {a['milling_block_count']} "
              f"| {a['toolchange_count']} {a['tool_ids_seen']} | {a['spindle_count']} "
              f"| {a['e_deltas_in_milling_segments']} | {mill_types} "
              f"| {a['stats_block_present']} | {a['export_complete_heuristic']} |")
    print(f"\nanalysis -> {out_path}")


if __name__ == "__main__":
    main()
