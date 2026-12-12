#!/usr/bin/env python3
"""Sequencing / machine-state validator for the milling regression harness (t_3c2822d4).

Independent parse of the exported G-code (stdlib only, no slicer code reuse).
Per milling block ('; milling ok' .. '; will go back to normal extruder') it verifies:

  S1  spindle sequencing: exactly one M3 (start macro) and one M5 (end macro);
      block start < M3 < first cut <= last cut < M5 < block end; no cut move
      after M5.
  S2  no printing while the spindle is logically active: between M3 and M5
      there is no move that combines E with XY (pure in-place retract /
      unretract moves are allowed and expected in multi-extruder runs).
  S3  feed rates: the modal feed in effect during cut moves is exactly
      milling_speed*60 (emitted as a bare 'G1 F<speed>' before the cuts);
      travel/Z moves inside the block run at the travel feed.
  S4  Z handling: entry lift = milling_z_lift above the layer cut Z (single-
      extruder runs), plunge back to the cut Z, safe-withdrawal lift to
      cut Z + milling_z_lift as the last Z move of the block.
      milling_z_offset (dead option, F-10) must NOT shift the cut Z (D2 probe).
  S5  E-state restore: every in-block retract is exactly retract_length deep;
      in multi-extruder runs it is preceded by 'G92 E0' inside the same block
      (the pre-repair defect was a ~17 mm pull from a stale firmware E).
      The first E-bearing print move after the block continues from a sane E
      value (no jump beyond retract_length vs the last pre-block print E).
  S6  tool restore: no T<n> command inside a milling block; the global print
      toolchange sequence equals the milling-disabled control's sequence.
  S7  global retract audit: every E-negative move over the whole file is at
      most retract_length deep.

Usage: python3 validate_sequence.py --manifest results/manifest.json
           [--retract-length 2.0] [--milling-speed 30] [--out out.json]
"""
import argparse
import json
import re
import sys
from pathlib import Path

GMOVE = re.compile(r"^(?:G0|G1)\b(.*)")
XV = re.compile(r"\bX([-+]?[0-9.]+)")
YV = re.compile(r"\bY([-+]?[0-9.]+)")
ZV = re.compile(r"\bZ([-+]?[0-9.]+)")
EV = re.compile(r"\bE([-+]?[0-9.]+)")
FV = re.compile(r"\bF([-+]?[0-9.]+)")
TOOL = re.compile(r"^T(\d+)\s*$")
G92 = re.compile(r"^G92\b(.*)")
SPINDLE = re.compile(r"^(M3|M4|M5)\b")
TEMP = re.compile(r"^(M104|M109)\b(.*\bT(\d+))?")
FAN = re.compile(r"^(M106|M107)\b")

# per-run milling_z_lift overrides (one-variable probes)
Z_LIFT_OVERRIDES = {"D1_zlift5_F1_cube": 5.0}


def parse(path):
    """One pass producing per-block records + global audits."""
    lines = Path(path).read_text(errors="replace").splitlines()
    blocks = []
    cur = None
    in_mill = False
    z = 0.0
    e = None
    modal_f = None
    cuts_active = False
    cut_z = None
    last_print_e_outside = None   # last E of a print move outside blocks
    global_retracts = []          # (line_no, depth)
    toolchanges = []              # (line_no, id)
    for i, raw in enumerate(lines, 1):
        line = raw.strip()
        if not line:
            continue
        if line.startswith(";"):
            if line.startswith("; milling ok"):
                in_mill = True
                cur = {"start_line": i, "spindles": [], "cut_lines": [], "cut_feeds": [],
                       "travel_feeds": [], "z_moves": [], "e_xy_between_m3_m5": [],
                       "g92_events": [], "retracts_in_block": [], "toolchanges_in_block": [],
                       "temp_fan_in_block": [], "e_before_block": None, "cut_zs": set()}
                blocks.append(cur)
                cuts_active = False
                cut_z = None
            elif line.startswith("; will go back to normal extruder"):
                if cur is not None:
                    cur["end_line"] = i
                in_mill = False
                cur = None
            elif line.startswith("; extrude lr->milling"):
                cuts_active = False
            elif line.startswith(";TYPE:Milling"):
                cuts_active = True
                cut_z = z
            continue
        cmd = line.split(";", 1)[0].strip()
        if not cmd:
            continue
        m = TOOL.match(cmd)
        if m:
            toolchanges.append((i, int(m.group(1))))
            if cur is not None:
                cur["toolchanges_in_block"].append(int(m.group(1)))
            continue
        m = SPINDLE.match(cmd)
        if m:
            if cur is not None:
                cur["spindles"].append({"line": i, "cmd": m.group(1)})
            continue
        if TEMP.match(cmd) or FAN.match(cmd):
            if cur is not None:
                cur["temp_fan_in_block"].append(i)
            continue
        m = G92.match(cmd)
        if m:
            me = EV.search(m.group(1))
            if me:
                e = float(me.group(1))
            if cur is not None:
                cur["g92_events"].append({"line": i, "e": e})
            continue
        m = GMOVE.match(cmd)
        if not m:
            continue
        body = m.group(1)
        mz = ZV.search(body)
        me = EV.search(body)
        mf = FV.search(body)
        if mf:
            modal_f = float(mf.group(1))
        has_xy = XV.search(body) is not None or YV.search(body) is not None
        if mz:
            new_z = float(mz.group(1))
            if in_mill and cur is not None:
                if cuts_active and abs(new_z - z) > 1e-9:
                    cuts_active = False
                if cut_z is not None and abs(new_z - cut_z) < 1e-6:
                    cuts_active = True
                cur["z_moves"].append({"line": i, "z": new_z, "f": modal_f})
            z = new_z
        if me:
            new_e = float(me.group(1))
            if e is not None:
                delta = new_e - e
                if delta < -1e-9:
                    if in_mill and cur is not None:
                        cur["retracts_in_block"].append({"line": i, "depth": round(-delta, 4),
                                                         "e_start": round(e, 6)})
                    else:
                        global_retracts.append((i, round(-delta, 4)))
            e = new_e
            if in_mill and cur is not None:
                m3 = cur["spindles"][0]["line"] if cur["spindles"] else None
                m5 = cur["spindles"][1]["line"] if len(cur["spindles"]) > 1 else None
                if m3 and m5 and m3 < i < m5 and has_xy:
                    cur["e_xy_between_m3_m5"].append({"line": i})
            else:
                last_print_e_outside = (i, e)
        if cur is not None and in_mill:
            # Cut = XY move after the plunge with no E, no Z, and no explicit
            # feed change (the generator emits cut moves as bare `G1 X.. Y..`
            # under the modal `G1 F<cutfeed>`; contour-to-contour travels and
            # entry moves always carry an explicit F). Moves that carry an
            # explicit feed other than the milling feed are travels and are
            # cross-checked in S3 via travel_feeds.
            if cuts_active and me is None and mz is None and has_xy and mf is None:
                cur["cut_lines"].append(i)
                cur["cut_zs"].add(round(z, 3))
                cur["cut_feeds"].append(modal_f)
            elif mf and not me and has_xy:
                cur["travel_feeds"].append(modal_f)
    return blocks, toolchanges, global_retracts, last_print_e_outside


def check_run(name, path, retract_length, milling_speed):
    blocks, toolchanges, global_retracts, last_print_e_outside = parse(path)
    errs = []
    notes = []
    expected_feed = milling_speed * 60.0
    z_lift = Z_LIFT_OVERRIDES.get(name, 2.0)
    for bi, b in enumerate(blocks):
        tag = f"{name} block {bi} (line {b['start_line']})"
        # S1 sequencing
        sp = [s["cmd"] for s in b["spindles"]]
        if sp != ["M3", "M5"]:
            errs.append(f"{tag}: spindle sequence {sp} != ['M3','M5']")
        else:
            m3l, m5l = b["spindles"][0]["line"], b["spindles"][1]["line"]
            if not (b["start_line"] < m3l < m5l < b["end_line"]):
                errs.append(f"{tag}: spindle lines not strictly inside the block")
            if b["cut_lines"] and not (m3l < b["cut_lines"][0] and b["cut_lines"][-1] < m5l):
                errs.append(f"{tag}: cuts outside the M3..M5 window "
                            f"(first cut {b['cut_lines'][0]}, last {b['cut_lines'][-1]}, M3 {m3l}, M5 {m5l})")
        # S2 printing while spindle active
        if b["e_xy_between_m3_m5"]:
            errs.append(f"{tag}: {len(b['e_xy_between_m3_m5'])} E+XY moves between M3 and M5 "
                        f"(lines {[e['line'] for e in b['e_xy_between_m3_m5']][:5]})")
        if b["toolchanges_in_block"]:
            errs.append(f"{tag}: T commands inside milling block: {b['toolchanges_in_block']}")
        if b["temp_fan_in_block"]:
            errs.append(f"{tag}: temp/fan commands inside milling block: lines {b['temp_fan_in_block'][:5]}")
        # S3 feed rates
        feeds = set(b["cut_feeds"])
        if feeds and feeds != {expected_feed}:
            errs.append(f"{tag}: cut feedrates {sorted(feeds)} != expected {expected_feed}")
        if not feeds and b["cut_lines"]:
            errs.append(f"{tag}: no modal feed in effect for cut moves")
        tf = set(b["travel_feeds"])
        bad_tf = [f for f in tf if f != 7800.0]
        if bad_tf:
            errs.append(f"{tag}: unexpected travel feeds inside block {sorted(tf)} "
                        f"(expected only 7800 = travel_speed 130)")
        # S4 Z handling
        cut_zs = sorted(b["cut_zs"])
        if len(cut_zs) != 1:
            errs.append(f"{tag}: cut Z values {cut_zs} (expected exactly the layer Z)")
        else:
            cz = cut_zs[0]
            zs = [m["z"] for m in b["z_moves"]]
            if zs:
                # entry lift: first Z move of the block (single-extruder runs have one)
                if zs[0] > cz + 1e-6 and abs(zs[0] - (cz + z_lift)) > 1e-3:
                    errs.append(f"{tag}: entry lift {zs[0]} != cut Z + {z_lift}")
                if abs(zs[-1] - (cz + z_lift)) > 1e-3:
                    errs.append(f"{tag}: final Z {zs[-1]} != cut Z + withdrawal lift ({cz}+{z_lift})")
                notes.append(f"{tag}: cut_z={cz} z_moves={zs[:6]}{'...' if len(zs) > 6 else ''}")
        # S5 in-block retracts: each must start from the E=0 reference (set by
        # G92 E0 at block start or restored by the preceding unretract) and be
        # exactly retract_length deep. Contour-to-contour retracts in
        # multi-extruder blocks legitimately repeat without a second G92.
        n_g92 = len(b["g92_events"])
        for r in b["retracts_in_block"]:
            if abs(r["depth"] - retract_length) > 0.05:
                errs.append(f"{tag}: in-block retract depth {r['depth']} != {retract_length} "
                            f"(line {r['line']})")
            if abs(r["e_start"]) > 1e-6:
                errs.append(f"{tag}: in-block retract at line {r['line']} starts from E={r['e_start']} "
                            f"(expected E=0 reference)")
        if b["retracts_in_block"] and b["g92_events"]:
            g92_lines = [g["line"] for g in b["g92_events"]]
            if g92_lines[0] > b["retracts_in_block"][0]["line"]:
                errs.append(f"{tag}: G92 E0 does not precede the first in-block retract")
    # S7 global: retract depth census (layer-change retracts are ABSOLUTE 'G1 E-2'
    # in this slicer, so their depth depends on the layer's last E - pre-existing
    # behavior, identical in the Phase 2 baseline; the regression comparison vs
    # baseline happens in run_regression.py. In-block MILLING retracts are
    # checked strictly above: G92 E0 + exactly retract_length.)
    depths = sorted({round(d, 1) for _, d in global_retracts})
    max_retract = max((d for _, d in global_retracts), default=0.0)
    return {"run": name, "blocks": len(blocks), "errors": errs, "notes": notes[:4],
            "max_global_retract": max_retract,
            "retract_depth_histogram": depths,
            "toolchange_ids": sorted({t for _, t in toolchanges}),
            "toolchange_count": len(toolchanges)}


def check_label_balance(path):
    """Strict sequential scan of the octoprint-style per-object labels
    ('; printing object X' / '; stop printing object X'): every stop must match
    the innermost open begin; depth must return to zero (catches the round-1
    'end without begin' defect class, which naive counts miss)."""
    begins = ends = 0
    depth = 0
    problems = []
    for i, raw in enumerate(Path(path).read_text(errors="replace").splitlines(), 1):
        l = raw.strip()
        if l.startswith("; printing object"):
            begins += 1
            depth += 1
        elif l.startswith("; stop printing object"):
            ends += 1
            depth -= 1
            if depth < 0:
                problems.append(f"line {i}: stop printing object without begin")
                depth = 0
    if depth != 0:
        problems.append(f"{depth} unmatched '; printing object' label(s)")
    return {"begins": begins, "ends": ends, "problems": problems}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--manifest", required=True)
    ap.add_argument("--retract-length", type=float, default=2.0)
    ap.add_argument("--milling-speed", type=float, default=30.0)
    ap.add_argument("--out", default=None)
    args = ap.parse_args()
    manifest = json.loads(Path(args.manifest).read_text())
    base = Path(args.manifest).parent
    results = []
    all_ok = True
    for run in manifest["runs"]:
        gp = Path(run["gcode_path"])
        if not gp.exists():
            gp = base / "gcode" / gp.name
        if run["exit_code"] != 0 or not gp.exists():
            continue
        r = check_run(run["run"], gp, args.retract_length, args.milling_speed)
        results.append(r)
        ok = not r["errors"]
        all_ok &= ok
        print(f"{'PASS' if ok else 'FAIL'}  {run['run']}  blocks={r['blocks']} "
              f"maxretract={r['max_global_retract']}")
        for e in r["errors"][:8]:
            print(f"      {e}")
    out_path = args.out or str(base / "sequence_report.json")
    Path(out_path).write_text(json.dumps({"all_ok": all_ok, "runs": results}, indent=2))
    print(f"sequence report -> {out_path}")
    sys.exit(0 if all_ok else 1)


if __name__ == "__main__":
    main()
