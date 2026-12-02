# Milling baseline fixtures v2 (winding-corrected)

Companion to `fixtures/milling-baseline/` (Phase 2, task t_53bb8376). Same
seven shapes, same deterministic generation — one bug fixed in `tube_tris()`.

## Why v2 exists

The Phase 1 audit (t_65014201) could not explain baseline finding B7's F3
case: the Ø10 hole of `F3_tube_r10_r5_h20.stl` never produced a milling path
*and* never produced a diagnostic. Phase 3 traced this upstream of milling:

* The v1 tube generator wrote the top cap quad B, the bottom cap quad A and
  BOTH inner-wall triangles with inverted winding, and paired outer vertices
  with index-shifted inner vertices (the inner circle is CW, so `inner[i]`
  sits at angle −2πi/seg while `outer[i]` sits at +2πi/seg — the cap quads
  were bowties). The mesh is manifold by edge pairing but
  orientation-inconsistent.
* The slicer resolves such a mesh as a solid: `lslices` contain **no hole**
  for F3/F4 (verified with an instrumented build: `ls_holes=0` on every
  layer), so the hole never reaches the milling post-processor. Normal
  printing is affected too — the v1 F3 control G-code is indistinguishable
  from the solid-cylinder F2 control.
* Mesh facts (verified by direct STL analysis): v1 F3/F4 facet normals on the
  inner walls point radially outward (into the material); vertex-winding
  cross-sections are annuli. I.e. the file contradicts itself; slicers that
  orient by facet normals see a solid.

## What changed

`make_fixtures.py` (`tube_tris` only): consistent winding for all eight
triangles per segment and same-angle vertex pairing for the ring caps. Added
`validate_solid()`: every directed edge must appear exactly once and its
reverse exactly once (closed orientable surface) — v1 F3/F4 fail this check,
v1's edge-pairing-only check passed them.

Non-tube fixtures (F1, F2, F4b, F5, F6) are byte-identical to v1.

## Validation (t_cf7d79f6, build 4c757026d6 on .232)

* 27-run suite re-run with v2 STLs: all exit 0, complete export,
  determinism verified (REPEAT run byte-identical modulo header).
* Every run whose STL is unchanged is byte-identical to the repair-suite
  output (no regressions). Only F3/F4 differ — including their controls,
  which now print the actual tube (internal perimeter at r≈5.1–5.96 for F3).
* Milling: F3 emits outer contour + full hole circle (67 pts, r≈3.5 =
  5 − cutter radius 1.5); F4 emits outer + hole (99 pts, r≈7.5 = 9 − 1.5).
  Cutter-radius compensation now verified on internal contours.
* F4b (2 mm hole < cutter) still skipped with the explicit per-layer
  warning (97 warnings, one per layer). F3 produces no warnings.

## Impact on Phase 2 conclusions

* B7's "F3 dia-10 hole silently skipped" was a fixture artifact, not a
  slicer bug. The real confirmed B7 case is F4b (hole narrower than the
  cutter) — now covered by the new diagnostic.
* B7's "F4 internal contour IS milled (101 vs 69 moves)" was a
  misattribution: the 101 vs 69 delta is contour vertex count (96 vs 64
  segments), not an inner loop. v1 milled outer contours only, everywhere.
