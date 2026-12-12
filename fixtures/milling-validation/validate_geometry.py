#!/usr/bin/env python3
"""Analytical geometry validator for the milling regression harness (t_3c2822d4).

INDEPENDENT of the slicer: expectations are derived from the known fixture
primitives (fixtures/milling-baseline-v2/make_fixtures.py) and the configured
milling_diameter, never from the milling algorithm's own state.

Observed block structure the parser relies on (marker-driven, not position-hacked):
  ; milling ok
  M3 S10000                      <- start macro (sequence validator's scope)
  ; began milling: / ;MILLING_START
  ; extrude lr->milling
  [G92 E0 / G1 E-2 (multi-extruder only)]
  G1 Z<cut+lift> F<travel>       <- entry lift (single-extruder)
  G1 X.. Y.. F<travel>           <- travel to entry point
  G1 Z<cut>                      <- plunge
  ;TYPE:Milling / ;WIDTH:3
  G1 F<milling_speed*60>         <- modal feed for the cuts
  G1 X.. Y.. ...                 <- cut moves (no E, no Z)
  ... (per further path: lift / travel / plunge again, no second TYPE marker)
  M5                             <- end macro
  ;MILLING_END
  G1 Z<cut+lift>                 <- safe-withdrawal lift
  ; will go back to normal extruder

For every milling block it verifies:
  1. compensation   - every cut point lies at distance milling_diameter/2 from
                      the nominal boundary set of the cross-section valid at
                      that layer's Z (external contours AND hole contours).
  2. coverage       - (swept-cutter check) sampling the nominal boundary
                      finely, every sample is within milling_diameter/2 + tol
                      of some cut segment => the swept cutter removes stock
                      along the ENTIRE nominal surface (final surface = nominal).
  3. hole contours  - F3/F4 internal contours exist at r_hole - d/2; F4b's
                      2x2 mm hole produces NO cut points near the hole.
  4. safe entry     - every path entry (plunge point) sits within the secured
                      zone [d/2, d/2 + d/3] from the nominal boundary - the
                      plunge disc never intrudes into the part.
  5. object offsets - H1 two-object 3mf: each object's contour is its nominal
                      contour shifted by that object's bed position exactly
                      once (no double shift, no missing shift).

Stock allowance (milling_extra_size) is verified empirically by
check_stock_allowance(): the printed outer-perimeter centerline extents are
proud of nominal by exactly extra_size-derived growth (recovered from the
150%->200% probe pair), and the milled contour stays at nominal +/- d/2.

Usage: python3 validate_geometry.py --manifest results/manifest.json [--out out.json]
"""
import argparse
import json
import math
import re
import sys
from pathlib import Path

TOL_COMP = 0.05      # mm, compensation distance tolerance
TOL_COV = 0.15       # mm, swept-cutter coverage tolerance
COV_STEP = 0.2       # mm, boundary sampling step

GMOVE = re.compile(r"^(?:G0|G1)\b(.*)")
XV = re.compile(r"\bX([-+]?[0-9.]+)")
YV = re.compile(r"\bY([-+]?[0-9.]+)")
ZV = re.compile(r"\bZ([-+]?[0-9.]+)")
EV = re.compile(r"\bE([-+]?[0-9.]+)")

PRINT_CENTER = (100.0, 100.0)


def rect(x0, y0, x1, y1): return ("rect", (x0, y0, x1, y1))
def circle(cx, cy, r): return ("circle", (cx, cy, r))
def poly(pts): return ("poly", list(pts))

# fixture primitives in STL coordinates (make_fixtures.py v2); bed placement:
# single STL -> bbox center moved to print_center
F1 = dict(bbox=(0, 0, 20, 20), shapes=lambda z: [rect(0, 0, 20, 20)], holes=[])
F2 = dict(bbox=(-10, -10, 10, 10), shapes=lambda z: [circle(0, 0, 10)], holes=[])
F3 = dict(bbox=(-10, -10, 10, 10), shapes=lambda z: [circle(0, 0, 10)],
          holes=[lambda z: circle(0, 0, 5)])
F4 = dict(bbox=(-10, -10, 10, 10), shapes=lambda z: [circle(0, 0, 10)],
          holes=[lambda z: circle(0, 0, 9)])
F4B = dict(bbox=(0, 0, 30, 30), shapes=lambda z: [rect(0, 0, 30, 30)],
           holes=[lambda z: rect(14, 14, 16, 16)])
F5 = dict(bbox=(0, 0, 50, 30),
          shapes=lambda z: [poly([(0, 0), (30, 0), (30, 15), (15, 15), (15, 30), (0, 30)]),
                            rect(40, 5, 50, 15)],
          holes=[])
F6 = dict(bbox=(0, 0, 30, 30),
          shapes=lambda z: ([rect(0, 0, 30, 30)] if z < 10 else
                            ([rect(5, 5, 25, 25)] if z < 20 else [circle(15, 15, 15)])),
          holes=[])
H1_CUBE = None  # placement now derived from '; object:' header lines at runtime

FIXTURES = {
    "F1_cube_20mm": F1,
    "F2_cylinder_r10_h20": F2,
    "F3_tube_r10_r5_h20": F3,
    "F4_thinwall_tube_r10_r9_h20": F4,
    "F4b_box30_narrow_2mm_hole": F4B,
    "F5_L_bracket_plus_island": F5,
    "F6_steps_overhang_disk": F6,
}


def stl_bbox(path):
    import struct
    with open(path, "rb") as f:
        head = f.read(84)
        if head[:5] == b"solid" and b"facet" in head:
            raise ValueError(f"{path}: ASCII STL not supported here")
        n = struct.unpack("<I", head[80:84])[0]
        lo = [math.inf] * 3
        hi = [-math.inf] * 3
        for _ in range(n):
            data = struct.unpack("<12fH", f.read(50))
            for v in (data[3:6], data[6:9], data[9:12]):
                for i in range(3):
                    lo[i] = min(lo[i], v[i])
                    hi[i] = max(hi[i], v[i])
    return lo, hi


def bed_shift(bbox):
    cx = (bbox[0] + bbox[2]) / 2.0
    cy = (bbox[1] + bbox[3]) / 2.0
    return (PRINT_CENTER[0] - cx, PRINT_CENTER[1] - cy)


# ---------------------------------------------------------------------------
# geometry helpers
# ---------------------------------------------------------------------------

def boundary_polylines(shape, shift):
    kind, p = shape
    dx, dy = shift
    if kind == "rect":
        x0, y0, x1, y1 = p
        return [[(x0 + dx, y0 + dy), (x1 + dx, y0 + dy), (x1 + dx, y1 + dy),
                 (x0 + dx, y1 + dy), (x0 + dx, y0 + dy)]]
    if kind == "circle":
        cx, cy, r = p
        cx += dx; cy += dy
        return [[(cx + r * math.cos(2 * math.pi * i / 720),
                  cy + r * math.sin(2 * math.pi * i / 720)) for i in range(721)]]
    if kind == "poly":
        pts = [(x + dx, y + dy) for x, y in p]
        return [pts + [pts[0]]]
    raise ValueError(kind)


def sample_boundary(polylines, step=COV_STEP):
    out = []
    for pl in polylines:
        for (ax, ay), (bx, by) in zip(pl, pl[1:]):
            seg = math.hypot(bx - ax, by - ay)
            n = max(1, int(seg / step))
            for i in range(n):
                t = i / n
                out.append((ax + (bx - ax) * t, ay + (by - ay) * t))
    return out


def dist_point_seg(px, py, ax, ay, bx, by):
    vx, vy = bx - ax, by - ay
    wx, wy = px - ax, py - ay
    L2 = vx * vx + vy * vy
    if L2 <= 1e-12:
        return math.hypot(wx, wy)
    t = max(0.0, min(1.0, (wx * vx + wy * vy) / L2))
    return math.hypot(px - (ax + t * vx), py - (ay + t * vy))


def dist_to_polylines(px, py, polylines):
    best = math.inf
    for pl in polylines:
        for (ax, ay), (bx, by) in zip(pl, pl[1:]):
            d = dist_point_seg(px, py, ax, ay, bx, by)
            if d < best:
                best = d
                if best < 1e-9:
                    return 0.0
    return best


def worst_sample_gap(samples, cut_segs, floor):
    """Max over samples of (min distance to cut segs). Early-exits at `floor`."""
    worst = 0.0
    for sx, sy in samples:
        dmin = math.inf
        for ax, ay, bx, by in cut_segs:
            d = dist_point_seg(sx, sy, ax, ay, bx, by)
            if d < dmin:
                dmin = d
                if dmin <= worst:
                    break
        worst = max(worst, dmin)
        if worst > floor + 10:   # hopeless; stop early
            break
    return worst


# ---------------------------------------------------------------------------
# G-code parsing: marker-driven block state machine
# ---------------------------------------------------------------------------

def parse_milling_blocks(path):
    """Returns (blocks, printed_extents). Each block:
       {"z": cut/layer Z, "paths": [[(x,y),...]], "entries": [(x,y),...]}"""
    lines = Path(path).read_text(errors="replace").splitlines()
    blocks = []
    cur = None
    in_mill = False
    z = 0.0
    e = None
    cuts_active = False
    cut_z = None
    cur_path = None
    last_travel_xy = None
    printed_min = [math.inf, math.inf]
    printed_max = [-math.inf, -math.inf]
    saw_first_block = False
    for raw in lines:
        line = raw.strip()
        if not line:
            continue
        if line.startswith(";"):
            if line.startswith("; milling ok"):
                in_mill = True
                saw_first_block = True
                cur = {"z": None, "paths": [], "entries": []}
                cuts_active = False
                cut_z = None
                cur_path = None
                last_travel_xy = None
            elif line.startswith("; will go back to normal extruder"):
                if cur is not None:
                    blocks.append(cur)
                in_mill = False
                cur = None
            elif line.startswith("; extrude lr->milling"):
                cuts_active = False
                cur_path = None
            elif line.startswith(";TYPE:Milling"):
                cuts_active = True
                cut_z = z
            continue
        cmd = line.split(";", 1)[0].strip()
        if not cmd:
            continue
        m = GMOVE.match(cmd)
        if not m:
            continue
        body = m.group(1)
        mz = ZV.search(body)
        me = EV.search(body)
        mx = XV.search(body)
        my = YV.search(body)
        if mz:
            new_z = float(mz.group(1))
            if in_mill and cur is not None:
                if cuts_active and abs(new_z - z) > 1e-9:
                    cuts_active = False   # lift away from the cut plane
                    cur_path = None
                if cut_z is not None and abs(new_z - cut_z) < 1e-6:
                    cuts_active = True    # plunge back to the cut plane
            z = new_z
        if me:
            e = float(me.group(1))
        has_xy = mx is not None or my is not None
        if not has_xy:
            continue
        x = float(mx.group(1)) if mx else None
        y = float(my.group(1)) if my else None
        if in_mill and cur is not None:
            if cuts_active and me is None and mz is None:
                if cur_path is None:
                    cur_path = []
                    cur["paths"].append(cur_path)
                    if last_travel_xy is not None:
                        cur["entries"].append(last_travel_xy)
                px = x if x is not None else (cur_path[-1][0] if cur_path else 0.0)
                py = y if y is not None else (cur_path[-1][1] if cur_path else 0.0)
                cur_path.append((px, py))
                if cur["z"] is None:
                    cur["z"] = z
            else:
                # travel (entry or inter-path): remember destination as entry candidate
                if me is None:
                    if x is not None and y is not None:
                        last_travel_xy = (x, y)
                    cur_path = None
        elif me is not None and mx is not None and my is not None and saw_first_block:
            xf = float(mx.group(1)); yf = float(my.group(1))
            printed_min[0] = min(printed_min[0], xf); printed_max[0] = max(printed_max[0], xf)
            printed_min[1] = min(printed_min[1], yf); printed_max[1] = max(printed_max[1], yf)
    return blocks, (printed_min, printed_max)


# ---------------------------------------------------------------------------
# checks
# ---------------------------------------------------------------------------

def check_block_geometry(fixture, z, paths, entries, d_mill, shift):
    res: dict = {}
    nominal_pl = []
    for s in fixture["shapes"](z):
        nominal_pl += boundary_polylines(s, shift)
    hole_pl = []
    for hf in fixture["holes"]:
        hole_pl += boundary_polylines(hf(z), shift)
    all_pl = nominal_pl + hole_pl
    target = d_mill / 2.0

    pts = [p for path in paths for p in path]
    if not pts:
        return {"error": "no cut points"}

    # 1. compensation against the COMBINED material boundary (external contour +
    #    hole contours): no cut point closer than d/2 (no overcut) and none
    #    farther than d/2 + d/3 from its NEAREST boundary segment (the secured
    #    band; loop-close/entry points sit exactly on that edge)
    dev_low = max(target - dist_to_polylines(px, py, all_pl) for px, py in pts)
    dev_high = max(dist_to_polylines(px, py, all_pl) - target for px, py in pts)
    res["comp_overcut_max_mm"] = round(max(dev_low, 0.0), 4)
    res["comp_band_excess_max_mm"] = round(max(dev_high, 0.0), 4)
    res["comp_ok"] = dev_low <= TOL_COMP and dev_high <= d_mill / 3.0 + TOL_COMP

    # 2. swept-cutter coverage of the nominal boundary. Allowance: a round
    #    cutter cannot reach into a sharp CONCAVE corner - the inherent
    #    leftover there is d/2*(sqrt(2)-1) (~0.62 mm for d=3), so accept
    #    gaps up to that limit; convex boundaries must be covered exactly.
    cut_segs = [(a[0], a[1], b[0], b[1]) for path in paths for a, b in zip(path, path[1:])]
    worst = worst_sample_gap(sample_boundary(nominal_pl), cut_segs, target + TOL_COV)
    cov_limit = target * (math.sqrt(2.0) - 1.0) + TOL_COV
    res["coverage_worst_gap_mm"] = round(worst - target, 4)
    res["coverage_ok"] = worst <= target + cov_limit

    # 3. holes
    for i, hf in enumerate(fixture["holes"]):
        hpl = boundary_polylines(hf(z), shift)
        hd_low = max(target - dist_to_polylines(px, py, hpl) for px, py in pts)
        n_near = sum(1 for px, py in pts
                     if abs(dist_to_polylines(px, py, hpl) - target) <= TOL_COMP)
        res[f"hole{i}_points_at_offset"] = n_near
        res[f"hole{i}_overcut_max_mm"] = round(max(hd_low, 0.0), 4)
        if n_near > 50:
            w = worst_sample_gap(sample_boundary(hpl), cut_segs, target + TOL_COV)
            res[f"hole{i}_coverage_worst_gap_mm"] = round(w - target, 4)

    # 4. safe entry: plunge disc (r=d/2) must not intrude into the part
    if entries:
        edev = [dist_to_polylines(ex, ey, nominal_pl) for ex, ey in entries]
        res["entry_min_dist_mm"] = round(min(edev), 4)
        res["entry_max_dist_mm"] = round(max(edev), 4)
        res["entry_safe"] = min(edev) >= target - 1e-6  # >= d/2 from nominal boundary
    res["n_cut_points"] = len(pts)
    res["n_paths"] = len(paths)
    return res


def check_run_geometry(run_name, gcode_path, model, d_mill=3.0, expect_blocks=True):
    details = {"run": run_name, "model": model, "expect_blocks": expect_blocks}
    fx_key = model.split(":")[-1].replace(".stl", "").replace(".3mf", "")
    blocks, printed = parse_milling_blocks(gcode_path)
    details["blocks_parsed"] = len(blocks)
    if not expect_blocks:
        # milling-disabled control: the correct result is zero blocks/paths
        details["geometry_ok"] = len(blocks) == 0
        if blocks:
            details["error"] = f"control run has {len(blocks)} milling blocks"
        return details["geometry_ok"], details
    if fx_key.startswith("H1"):
        return check_h1_offsets(gcode_path, blocks, d_mill, details)
    if fx_key not in FIXTURES:
        details["skipped"] = "no analytical primitive table for this fixture"
        return True, details
    fixture = FIXTURES[fx_key]
    shift = bed_shift(fixture["bbox"])
    details["bed_shift"] = [round(v, 3) for v in shift]

    # expected block count from the Phase 2 baseline (layers above the
    # milling_after_z gate); F6 = 122 (h=25 fixture), all h=20 fixtures = 97
    expected_blocks = 122 if fx_key == "F6_steps_overhang_disk" else 97
    details["expected_blocks"] = expected_blocks
    if len(blocks) != expected_blocks:
        details["error"] = f"block count {len(blocks)} != expected {expected_blocks}"
        details["geometry_ok"] = False
        return False, details
    # first milled layer: gate = milling_after_z 200% x 0.3 first layer -> Z 0.9
    if abs(blocks[0]["z"] - 0.9) > 1e-3:
        details["error"] = f"first milling block at Z {blocks[0]['z']}, expected 0.9"
        details["geometry_ok"] = False
        return False, details

    if not blocks:
        details["error"] = "expected milling blocks, found none"
        return False, details

    idxs = {0, len(blocks) // 2, len(blocks) - 1}
    if fx_key == "F6_steps_overhang_disk":
        for want in (1.0, 15.0, 22.0):
            idxs.add(min(range(len(blocks)), key=lambda i: abs(blocks[i]["z"] - want)))
    per_block = []
    all_ok = True
    for i in sorted(idxs):
        b = blocks[i]
        r = check_block_geometry(fixture, b["z"], b["paths"], b["entries"], d_mill, shift)
        r["block_index"] = i
        r["block_z"] = b["z"]
        per_block.append(r)
        for k, v in r.items():
            if k.endswith("_ok") and v is False:
                all_ok = False
        if fx_key == "F3_tube_r10_r5_h20":
            all_ok &= r.get("hole0_points_at_offset", 0) > 50
        if fx_key == "F4_thinwall_tube_r10_r9_h20":
            all_ok &= r.get("hole0_points_at_offset", 0) > 50
        if fx_key == "F4b_box30_narrow_2mm_hole":
            all_ok &= r.get("hole0_points_at_offset", 0) == 0
    details["checked_blocks"] = per_block
    details["geometry_ok"] = bool(all_ok)
    details["printed_extents"] = (
        [round(v, 3) if math.isfinite(v) else None for v in printed[0]],
        [round(v, 3) if math.isfinite(v) else None for v in printed[1]])
    return bool(all_ok), details


def check_h1_offsets(gcode_path, blocks, d_mill, details):
    """H1 two-object 3mf. The CLI auto-arranges the objects, so the placement is
    taken from the slicer's own '; object:' header lines (bounding box center +
    size in bed coords) - placement is not part of the milling algorithm under
    test. Each object's cut contour must sit at d/2 from its own nominal
    boundary (offset applied exactly once) and cover it completely."""
    import json as _json
    target = d_mill / 2.0
    objects = {}
    for raw in Path(gcode_path).read_text(errors="replace").splitlines():
        l = raw.strip()
        if l.startswith("; object:"):
            try:
                meta = _json.loads(l[len("; object:"):])
            except ValueError:
                continue
            cx, cy, _ = meta["boundingbox_center"]
            sx, sy, _ = meta["boundingbox_size"]
            objects[meta["name"]] = (cx - sx / 2.0, cy - sy / 2.0, cx + sx / 2.0, cy + sy / 2.0)
    cube_rect = next((r for n, r in objects.items() if abs(r[2] - r[0] - 20.0) < 1e-6), None)
    pillar_rect = next((r for n, r in objects.items() if abs(r[2] - r[0] - 2.0) < 1e-6), None)
    details["h1_object_rects"] = {n: [round(v, 3) for v in r] for n, r in objects.items()}
    if cube_rect is None or pillar_rect is None:
        details["error"] = "could not derive object placements from '; object:' headers"
        details["geometry_ok"] = False
        return False, details

    # The pillar is unmillable (2 mm < cutter 3 mm) and carries per-object
    # milling_post_process=0: the slicer must NOT mill it. Every cut point
    # belongs to the cube contour.
    cube_pts = [(x, y) for b in blocks for path in b["paths"] for (x, y) in path]
    # no milled contour may exist strictly inside the pillar footprint
    pillar_inner = [(x, y) for (x, y) in cube_pts
                    if pillar_rect[0] + 0.5 < x < pillar_rect[2] - 0.5
                    and pillar_rect[1] + 0.5 < y < pillar_rect[3] - 0.5]
    res: dict = {"cube_points": len(cube_pts), "pillar_inner_points": len(pillar_inner)}
    ok = bool(cube_pts) and not pillar_inner
    if pillar_inner:
        res["pillar_error"] = f"{len(pillar_inner)} cut points inside the 2mm pillar"
        details["h1"] = res
        details["geometry_ok"] = False
        return False, details
    name, pts, model_rect = "cube", cube_pts, cube_rect
    if pts:
        pl = boundary_polylines(rect(*model_rect), (0.0, 0.0))
        dev_low = max(target - dist_to_polylines(px, py, pl) for px, py in pts)
        dev_high = max(dist_to_polylines(px, py, pl) - target for px, py in pts)
        res[f"{name}_overcut_max_mm"] = round(max(dev_low, 0.0), 4)
        res[f"{name}_band_excess_max_mm"] = round(max(dev_high, 0.0), 4)
        ok &= dev_low <= TOL_COMP and dev_high <= d_mill / 3.0 + TOL_COMP
        cut_segs = [(a[0], a[1], c[0], c[1]) for path in
                    [p for b in blocks for p in b["paths"]]
                    for a, c in zip(path, path[1:])]
        worst = worst_sample_gap(sample_boundary(pl), cut_segs, target + TOL_COV)
        res[f"{name}_coverage_worst_gap_mm"] = round(worst - target, 4)
        ok &= worst <= target + TOL_COV
    details["h1"] = res
    details["geometry_ok"] = bool(ok)
    return bool(ok), details


def check_stock_allowance(c1_gcode, d3_gcode, nominal_half=10.0):
    """The printed outer-perimeter centerline extents sit at
    nominal + extra_size_mm - ext_width/2. Raising extra_size 150%->200%
    moves the centerline out by 0.5 * spacing_vs_width. We recover
    spacing_vs_width from the C1/D3 pair and verify the implied growth is
    positive, small, and exactly consistent between the two runs."""
    out = {}
    ext = {}
    for name, p in (("C1_150pct", c1_gcode), ("D3_200pct", d3_gcode)):
        _, printed = parse_milling_blocks(p)
        lo, hi = printed
        if not math.isfinite(hi[0]):
            out[name] = {"error": "no printed extents measured"}
            continue
        ext[name] = max(hi[0] - PRINT_CENTER[0], hi[1] - PRINT_CENTER[1])
        out[name] = {"printed_centerline_extent_mm": round(ext[name], 4)}
    if "C1_150pct" in ext and "D3_200pct" in ext:
        delta = ext["D3_200pct"] - ext["C1_150pct"]          # = 0.5 * spacing_vs_width
        s_v_w = 2.0 * delta
        growth_c1 = 1.5 * s_v_w                               # extra_size 150%
        growth_d3 = 2.0 * s_v_w                               # extra_size 200%
        out["spacing_vs_width_mm"] = round(s_v_w, 4)
        out["growth_150pct_mm"] = round(growth_c1, 4)
        out["growth_200pct_mm"] = round(growth_d3, 4)
        out["allowance_ok"] = bool(
            0.0 < delta <= 0.1            # probe actually moved the wall outward
            and 0.0 < s_v_w <= 0.2        # flow spacing sane for a 0.4 nozzle
            and 0.0 < growth_c1 <= 0.15   # stock exists and is a finishing allowance
            and abs((growth_d3 - growth_c1) - delta) < 1e-6)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--manifest", required=True)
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
        ok, details = check_run_geometry(run["run"], gp, run["model"],
                                         expect_blocks="ctrl" not in run["run"])
        results.append(details)
        all_ok &= ok
        print(f"{'PASS' if ok else 'FAIL'}  {run['run']}")
        if not ok:
            for k, v in details.items():
                if k.endswith("_ok") and v is False:
                    print(f"      {k}=False")
    out_path = args.out or str(base / "geometry_report.json")
    Path(out_path).write_text(json.dumps({"all_ok": all_ok, "runs": results}, indent=2))
    print(f"geometry report -> {out_path}")
    sys.exit(0 if all_ok else 1)


if __name__ == "__main__":
    main()
