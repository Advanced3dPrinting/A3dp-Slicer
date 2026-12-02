#!/usr/bin/env python3
"""Two-object label fixture for the milling label-balance check (t_cf7d79f6 round 2).

G1_cube_20mm.stl : 20 mm cube  -> top-layer milling, produces millings()
G2_pillar_2x2x20.stl : 2x2x20 mm pillar -> narrower than 2x cutter (3 mm),
    no millings on any layer, but present (with regions) on every layer
    where the cube mills -> exercises the 'instance with no millings' path
    in emit_milling_commands' label loop.

Stdlib only, deterministic, outward-correct winding (manifold).
"""
import struct
import sys
from pathlib import Path

OUT = Path(__file__).resolve().parent / "stl"
OUT.mkdir(exist_ok=True)


def box_tris(x0, x1, y0, y1, z0, z1):
    """12 triangles of an axis-aligned box, outward normals, CCW from outside."""
    v = [(x0, y0, z0), (x1, y0, z0), (x1, y1, z0), (x0, y1, z0),
         (x0, y0, z1), (x1, y0, z1), (x1, y1, z1), (x0, y1, z1)]
    # quads as (a,b,c,d) with outward normal (CCW seen from outside)
    quads = [
        (0, 3, 2, 1),  # bottom (-z)
        (4, 5, 6, 7),  # top (+z)
        (0, 1, 5, 4),  # front (-y)
        (1, 2, 6, 5),  # right (+x)
        (2, 3, 7, 6),  # back (+y)
        (3, 0, 4, 7),  # left (-x)
    ]
    tris = []
    for a, b, c, d in quads:
        for p, q, r in ((a, b, c), (a, c, d)):
            ax, ay, az = v[p]; bx, by, bz = v[q]; cx, cy, cz = v[r]
            ux, uy, uz = bx - ax, by - ay, bz - az
            vx, vy, vz = cx - ax, cy - ay, cz - az
            nx, ny, nz = uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx
            ln = (nx * nx + ny * ny + nz * nz) ** 0.5 or 1.0
            tris.append(((nx / ln, ny / ln, nz / ln), (v[p], v[q], v[r])))
    return tris


def write_stl(path, tris):
    with open(path, "wb") as f:
        f.write(b"A3dp milling label fixture (generated, deterministic)".ljust(80, b" "))
        f.write(struct.pack("<I", len(tris)))
        for nrm, (a, b, c) in tris:
            f.write(struct.pack("<12fH", *nrm, *a, *b, *c, 0))
    print(f"{path.name}: {len(tris)} triangles")


write_stl(OUT / "G1_cube_20mm.stl", box_tris(20, 40, 20, 40, 0, 20))
write_stl(OUT / "G2_pillar_2x2x20.stl", box_tris(120, 122, 120, 122, 0, 20))
