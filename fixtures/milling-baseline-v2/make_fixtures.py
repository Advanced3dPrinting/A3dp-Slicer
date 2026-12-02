#!/usr/bin/env python3
"""Generate deterministic binary STL fixtures for the milling baseline (task t_53bb8376).

Stdlib only. All shapes are manifold closed solids; multi-shell files (islands)
are plain concatenations of separate closed shells (no CSG).

Each fixture writes: vertices bbox printed to stderr for sanity + a fixed
triangle count. Deterministic: fixed segment counts, fixed ordering.
"""
import math
import struct
import sys
from pathlib import Path

OUT = Path(__file__).resolve().parent / "stl"
OUT.mkdir(exist_ok=True)


def tri(n, a, b, c):
    ax, ay, az = a; bx, by, bz = b; cx, cy, cz = c
    ux, uy, uz = bx - ax, by - ay, bz - az
    vx, vy, vz = cx - ax, cy - ay, cz - az
    nx, ny, nz = uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx
    ln = math.sqrt(nx * nx + ny * ny + nz * nz) or 1.0
    n.append(((nx / ln, ny / ln, nz / ln), (a, b, c)))


def write_stl(path, tris):
    with open(path, "wb") as f:
        f.write(b"A3dp milling baseline fixture (generated, deterministic)".ljust(80, b" "))
        f.write(struct.pack("<I", len(tris)))
        for nrm, (a, b, c) in tris:
            f.write(struct.pack("<12fH", *nrm, *a, *b, *c, 0))


def prism(points_ccw, z0, z1, tris, holes=()):
    """Extrude a CCW simple polygon from z0 to z1. holes: list of CW polygons
    (rect-with-rect-hole only supported via corner-bridge caps)."""
    # bottom cap (normal -z) + top cap (normal +z)
    ear_clip(points_ccw, z0, tris, down=True)
    ear_clip(points_ccw, z1, tris, down=False)
    pts = list(points_ccw)
    for i in range(len(pts)):
        a, b = pts[i], pts[(i + 1) % len(pts)]
        tri(tris, (b[0], b[1], z1), (a[0], a[1], z1), (a[0], a[1], z0))
        tri(tris, (b[0], b[1], z1), (a[0], a[1], z0), (b[0], b[1], z0))
    for hole in holes:
        hp = list(hole)
        for i in range(len(hp)):
            a, b = hp[i], hp[(i + 1) % len(hp)]
            tri(tris, (a[0], a[1], z0), (b[0], b[1], z0), (b[0], b[1], z1))
            tri(tris, (a[0], a[1], z0), (b[0], b[1], z1), (a[0], a[1], z1))


def ear_clip(poly, z, tris, down):
    """Triangulate a simple polygon (no holes) by ear clipping. Winding is
    fixed by `down`: bottom caps face -z, top caps face +z."""
    pts = [(x, y) for x, y in poly]
    area2 = 0.0
    for i in range(len(pts)):
        x1, y1 = pts[i]; x2, y2 = pts[(i + 1) % len(pts)]
        area2 += x1 * y2 - x2 * y1
    if area2 < 0:  # enforce CCW in input list order
        pts.reverse()
    idx = list(range(len(pts)))
    guard = 0
    while len(idx) > 3 and guard < 10000:
        guard += 1
        clipped = False
        for k in range(len(idx)):
            i0, i1, i2 = idx[k - 1], idx[k], idx[(k + 1) % len(idx)]
            a, b, c = pts[i0], pts[i1], pts[i2]
            cross = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0])
            if cross <= 1e-12:
                continue  # reflex
            # no other point inside ear
            inside = False
            for j in idx:
                if j in (i0, i1, i2):
                    continue
                p = pts[j]
                d1 = (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0])
                d2 = (c[0] - b[0]) * (p[1] - b[1]) - (c[1] - b[1]) * (p[0] - b[0])
                d3 = (a[0] - c[0]) * (p[1] - c[1]) - (a[1] - c[1]) * (p[0] - c[0])
                if d1 >= 0 and d2 >= 0 and d3 >= 0:
                    inside = True
                    break
            if inside:
                continue
            if down:
                tri(tris, (a[0], a[1], z), (c[0], c[1], z), (b[0], b[1], z))
            else:
                tri(tris, (a[0], a[1], z), (b[0], b[1], z), (c[0], c[1], z))
            idx.pop(k)
            clipped = True
            break
        if not clipped:
            break  # degenerate; avoid infinite loop
    if len(idx) == 3:
        a, b, c = (pts[i] for i in idx)
        if down:
            tri(tris, (a[0], a[1], z), (c[0], c[1], z), (b[0], b[1], z))
        else:
            tri(tris, (a[0], a[1], z), (b[0], b[1], z), (c[0], c[1], z))


def circle(cx, cy, r, seg=64, ccw=True):
    return [(cx + r * math.cos(2 * math.pi * i / seg),
             cy + r * math.sin(2 * math.pi * i / seg)) for i in range(seg)] if ccw \
        else [(cx + r * math.cos(-2 * math.pi * i / seg),
               cy + r * math.sin(-2 * math.pi * i / seg)) for i in range(seg)]


def tube_tris(tris, outer_r, inner_r, z0, z1, seg=64):
    """Annulus prism: ring caps + outer/inner walls.

    V2 winding fix (t_cf7d79f6): v1 wrote half the triangles with inverted
    winding AND paired outer vertices with index-shifted inner vertices
    (inner circle is CW, so inner[i] sits at angle -2*pi*i/seg while
    outer[i] sits at +2*pi*i/seg), making the cap quads bowties. The mesh
    was manifold by edge pairing but orientation-inconsistent, and the
    slicer resolved the hole as solid material. This version pairs
    same-angle vertices and winds all eight triangles consistently:
    outer wall outward, inner wall toward the axis (into the hole),
    top cap +z, bottom cap -z.
    """
    outer = circle(0, 0, outer_r, seg, ccw=True)   # outer[i] at angle +2*pi*i/seg
    inner = circle(0, 0, inner_r, seg, ccw=False)  # inner[j] at angle -2*pi*j/seg

    def inner_at(i):
        # inner vertex at the SAME angle as outer[i]
        return inner[(seg - i) % seg]

    for i in range(seg):
        o0, o1 = outer[i], outer[(i + 1) % seg]
        i0, i1 = inner_at(i), inner_at((i + 1) % seg)
        # top ring cap (normal +z)
        tri(tris, (o0[0], o0[1], z1), (o1[0], o1[1], z1), (i1[0], i1[1], z1))
        tri(tris, (o0[0], o0[1], z1), (i1[0], i1[1], z1), (i0[0], i0[1], z1))
        # bottom ring cap (normal -z)
        tri(tris, (o0[0], o0[1], z0), (i1[0], i1[1], z0), (o1[0], o1[1], z0))
        tri(tris, (o0[0], o0[1], z0), (i0[0], i0[1], z0), (i1[0], i1[1], z0))
        # outer wall (normal outward)
        tri(tris, (o1[0], o1[1], z1), (o0[0], o0[1], z1), (o0[0], o0[1], z0))
        tri(tris, (o1[0], o1[1], z1), (o0[0], o0[1], z0), (o1[0], o1[1], z0))
        # inner wall (normal toward the axis: out of the material, into the hole)
        tri(tris, (i1[0], i1[1], z0), (i0[0], i0[1], z0), (i0[0], i0[1], z1))
        tri(tris, (i1[0], i1[1], z0), (i0[0], i0[1], z1), (i1[0], i1[1], z1))


def validate_solid(tris, name):
    """Manifold + consistently oriented: every directed edge (a->b) appears
    exactly once and its reverse (b->a) exactly once (closed orientable)."""
    from collections import Counter
    directed = Counter()
    for _, (a, b, c) in tris:
        for u, v in ((a, b), (b, c), (c, a)):
            directed[(u, v)] += 1
    bad = 0
    for (u, v), n in directed.items():
        if n != 1 or directed.get((v, u), 0) != 1:
            bad += 1
    if bad:
        raise RuntimeError(f"{name}: {bad} directed edges fail the orientable-manifold check")
    print(f"{name}: {len(tris)} tris, all directed edges consistently paired OK")


def orient_outward(tris):
    """Ensure positive signed volume (outward-facing solid): if the winding
    yields negative volume, reverse every triangle (and its normal)."""
    vol = 0.0
    for _, (a, b, c) in tris:
        vol += (a[0] * (b[1] * c[2] - b[2] * c[1])
                - a[1] * (b[0] * c[2] - b[2] * c[0])
                + a[2] * (b[0] * c[1] - b[1] * c[0])) / 6.0
    if vol < 0:
        return [((-n[0], -n[1], -n[2]), (a, c, b)) for n, (a, b, c) in tris]
    return tris


def box_with_hole_tris(tris, w, d, h, hx, hy, hw, hd):
    """Axis-aligned box (0..w, 0..d, 0..h) with an axis-aligned rectangular
    through-hole (hx..hx+hw, hy..hy+hd). Corner-bridge cap triangulation."""
    outer = [(0, 0), (w, 0), (w, d), (0, d)]
    hole = [(hx + hw, hy), (hx + hw, hy + hd), (hx, hy + hd), (hx, hy)]  # CW
    for z, down in ((0, True), (h, False)):
        # four quads: outer edge i bridged to hole edge i
        for i in range(4):
            a, b = outer[i], outer[(i + 1) % 4]
            c, dpt = hole[i], hole[(i + 1) % 4]
            if down:
                tri(tris, (a[0], a[1], z), (dpt[0], dpt[1], z), (c[0], c[1], z))
                tri(tris, (a[0], a[1], z), (b[0], b[1], z), (dpt[0], dpt[1], z))
            else:
                tri(tris, (a[0], a[1], z), (c[0], c[1], z), (dpt[0], dpt[1], z))
                tri(tris, (a[0], a[1], z), (dpt[0], dpt[1], z), (b[0], b[1], z))
    # outer walls
    for i in range(4):
        a, b = outer[i], outer[(i + 1) % 4]
        tri(tris, (a[0], a[1], h), (b[0], b[1], h), (b[0], b[1], 0))
        tri(tris, (a[0], a[1], h), (b[0], b[1], 0), (a[0], a[1], 0))
    # hole walls
    for i in range(4):
        a, b = hole[i], hole[(i + 1) % 4]
        tri(tris, (a[0], a[1], 0), (b[0], b[1], 0), (b[0], b[1], h))
        tri(tris, (a[0], a[1], 0), (b[0], b[1], h), (a[0], a[1], h))


def cube_tris(tris, x, y, z, w, d, h):
    prism([(x, y), (x + w, y), (x + w, y + d), (x, y + d)], z, z + h, tris)


def main():
    made = []

    # F1: simple cube 20^3 at origin
    t = []
    cube_tris(t, 0, 0, 0, 20, 20, 20)
    validate_solid(t, "F1_cube_20mm")
    write_stl(OUT / "F1_cube_20mm.stl", t); made.append("F1_cube_20mm.stl")

    # F2: external cylinder r=10 h=20
    t = []
    prism(circle(0, 0, 10, 64), 0, 20, t)
    validate_solid(t, "F2_cylinder_r10_h20")
    write_stl(OUT / "F2_cylinder_r10_h20.stl", t); made.append("F2_cylinder_r10_h20.stl")

    # F3: cylinder with internal hole (tube) r10/r5 h20
    t = []
    tube_tris(t, 10, 5, 0, 20, 64)
    validate_solid(t, "F3_tube_r10_r5_h20")
    write_stl(OUT / "F3_tube_r10_r5_h20.stl", t); made.append("F3_tube_r10_r5_h20.stl")

    # F4: thin-wall tube (1 mm wall < 3 mm cutter) r10/r9 h20
    t = []
    tube_tris(t, 10, 9, 0, 20, 96)
    validate_solid(t, "F4_thinwall_tube_r10_r9_h20")
    write_stl(OUT / "F4_thinwall_tube_r10_r9_h20.stl", t); made.append("F4_thinwall_tube_r10_r9_h20.stl")

    # F4b: box with 2x2 mm internal through-hole (< cutter diameter 3 mm)
    t = []
    box_with_hole_tris(t, 30, 30, 20, 14, 14, 2, 2)
    t = orient_outward(t)
    validate_solid(t, "F4b_box30_narrow_2mm_hole")
    write_stl(OUT / "F4b_box30_narrow_2mm_hole.stl", t); made.append("F4b_box30_narrow_2mm_hole.stl")

    # F5: L-bracket (concave corners) + separate box (disconnected islands)
    t = []
    L = [(0, 0), (30, 0), (30, 15), (15, 15), (15, 30), (0, 30)]
    prism(L, 0, 20, t)
    cube_tris(t, 40, 5, 0, 10, 10, 20)
    validate_solid(t, "F5_L_bracket_plus_island")
    write_stl(OUT / "F5_L_bracket_plus_island.stl", t); made.append("F5_L_bracket_plus_island.stl")

    # F6: changing cross-sections + overhang (stepped tower with wider disk on top)
    t = []
    cube_tris(t, 0, 0, 0, 30, 30, 10)
    cube_tris(t, 5, 5, 10, 20, 20, 10)
    prism(circle(15, 15, 15, 64), 20, 25, t)  # overhang: disk wider than step below
    validate_solid(t, "F6_steps_overhang_disk")
    write_stl(OUT / "F6_steps_overhang_disk.stl", t); made.append("F6_steps_overhang_disk.stl")

    for m in made:
        p = OUT / m
        print(f"{m}: {p.stat().st_size} bytes")
    print(f"{len(made)} fixtures written to {OUT}")


if __name__ == "__main__":
    sys.exit(main())
