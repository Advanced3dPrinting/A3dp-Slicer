#!/usr/bin/env python3
"""Two-object 3MF fixture for the milling label-balance check (t_cf7d79f6 round 2).

Objects:
  id 1  G1_cube_20mm   : 20 mm cube, milling_post_process default (1) -> millings() on every layer
  id 2  G2_pillar_2x2x20 : 2x2x20 mm pillar, per-object override milling_post_process=0
        -> regions present on every layer, millings() always empty
        -> exercises the 'instance with no milling paths' branch of the
           emit_milling_commands per-instance label loop.

Stdlib only, deterministic, outward-correct winding (manifold).
"""
import struct
import zipfile
from pathlib import Path

OUT = Path(__file__).resolve().parent / "stl"
OUT.mkdir(exist_ok=True)


def box_tris(x0, x1, y0, y1, z0, z1):
    v = [(x0, y0, z0), (x1, y0, z0), (x1, y1, z0), (x0, y1, z0),
         (x0, y0, z1), (x1, y0, z1), (x1, y1, z1), (x0, y1, z1)]
    quads = [(0, 3, 2, 1), (4, 5, 6, 7), (0, 1, 5, 4),
             (1, 2, 6, 5), (2, 3, 7, 6), (3, 0, 4, 7)]
    tris = []
    for a, b, c, d in quads:
        for p, q, r in ((a, b, c), (a, c, d)):
            ax, ay, az = v[p]; bx, by, bz = v[q]; cx, cy, cz = v[r]
            ux, uy, uz = bx - ax, by - ay, bz - az
            vx, vy, vz = cx - ax, cy - ay, cz - az
            nx, ny, nz = uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx
            ln = (nx * nx + ny * ny + nz * nz) ** 0.5 or 1.0
            tris.append((p, q, r))
    return v, tris


def obj_xml(oid, name, verts, tris):
    parts = [f'    <object id="{oid}" name="{name}" type="model">', "     <mesh>", "      <vertices>"]
    for x, y, z in verts:
        parts.append(f'       <vertex x="{x}" y="{y}" z="{z}"/>')
    parts.append("      </vertices>")
    parts.append("      <triangles>")
    for a, b, c in tris:
        parts.append(f'       <triangle v1="{a}" v2="{b}" v3="{c}"/>')
    parts.append("      </triangles>")
    parts.append("     </mesh>")
    parts.append("    </object>")
    return "\n".join(parts)


def main():
    cube_v, cube_t = box_tris(20, 40, 20, 40, 0, 20)
    pill_v, pill_t = box_tris(120, 122, 120, 122, 0, 20)

    model = "\n".join([
        '<?xml version="1.0" encoding="UTF-8"?>',
        '<model unit="millimeter" xml:lang="en-US" '
        'xmlns="http://schemas.microsoft.com/3dmanufacturing/core/2015/02">',
        " <resources>",
        obj_xml(1, "G1_cube_20mm", cube_v, cube_t),
        obj_xml(2, "G2_pillar_2x2x20", pill_v, pill_t),
        " </resources>",
        " <build>",
        '  <item objectid="1"/>',
        '  <item objectid="2"/>',
        " </build>",
        "</model>",
        "",
    ])

    model_config = "\n".join([
        '<?xml version="1.0" encoding="UTF-8"?>',
        '<config>',
        ' <object id="1">',
        '  <metadata type="object" key="name" value="G1_cube_20mm"/>',
        '  <metadata type="volume" key="matrix" value="1 0 0 0 0 1 0 0 0 0 1 0 0 0 0 1"/>',
        '  <metadata type="volume" key="volume_type" value="1"/>',
        '  <volume firstid="0" lastid="11"/>',
        ' </object>',
        ' <object id="2">',
        '  <metadata type="object" key="name" value="G2_pillar_2x2x20"/>',
        '  <metadata type="object" key="milling_post_process" value="0"/>',
        '  <metadata type="volume" key="matrix" value="1 0 0 0 0 1 0 0 0 0 1 0 0 0 0 1"/>',
        '  <metadata type="volume" key="volume_type" value="1"/>',
        '  <volume firstid="0" lastid="11"/>',
        ' </object>',
        '</config>',
        "",
    ])

    content_types = "\n".join([
        '<?xml version="1.0" encoding="UTF-8"?>',
        '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">',
        ' <Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>',
        ' <Default Extension="model" ContentType="application/vnd.ms-package.3dmanufacturing-3dmodel+xml"/>',
        ' <Default Extension="config" ContentType="application/xml"/>',
        '</Types>',
        "",
    ])

    rels = "\n".join([
        '<?xml version="1.0" encoding="UTF-8"?>',
        '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">',
        ' <Relationship Target="/3D/3dmodel.model" Id="rel0" '
        'Type="http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel"/>',
        '</Relationships>',
        "",
    ])

    path = OUT / "H1_twoobj_labelplate.3mf"
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("[Content_Types].xml", content_types)
        z.writestr("_rels/.rels", rels)
        z.writestr("3D/3dmodel.model", model)
        z.writestr("Metadata/Slic3r_model.config", model_config)
    print(f"{path}: cube {len(cube_t)} tris, pillar {len(pill_t)} tris")


if __name__ == "__main__":
    main()
