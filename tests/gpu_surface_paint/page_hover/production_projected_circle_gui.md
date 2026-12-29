# Orthographic Circle on a sloping face (#19260)

Run on a Windows desktop with a GPU-capable test build and the existing
`page_hover` Python dependencies, including Pillow. Close other Creality
Print instances first. Choose a new output directory for each run.

```powershell
python -B tests/gpu_surface_paint/page_hover/production_projected_circle_gui.py --exe build_Release/src/Release/CrealityPrint.exe --output build_Release/projected-circle-01
```

The script generates a closed 12-triangle frustum with a 345 mm base and
an 86.25 mm top. The sides match the slope of the reported object. The
surface starts blank so both ends of a fuzzy stroke must visibly change.
The isolated process uses an orthographic right view tilted down about
18 degrees and a Circle brush near 3.16 mm. It performs three gestures.

1. Drag across the sharp edge from the broad front to the grazing side.
2. Pan horizontally, then repeat the same surface path.
3. Start and finish entirely on the grazing side with the camera still panned.

Each gesture is followed by one Undo. The checks require a fresh native
GPU commit, changed pixels at both ends, and restoration of the initial
Page visible hash, undo position and endpoint pixels. The harness also
checks settled rendering, warnings, process exit and GL buffer lifetimes.

The depth gradient confirms that the last sample lands on the expected
side. The script uses the actual projection and depth to check the old
camera-position calculation. Its dot product is negative before the pan
and positive after the pan, while the orthographic ray stays front-facing.
An affected build should fail the second gesture. A missing sign change
or an unexpected view means the setup did not exercise this regression.

A second isolated process uses a 26 mm box with one reversed triangle
on the +X face. A stroke entirely on that triangle must leave the Page
and history unchanged. A stroke crossing from the visible half must commit
and report a partial skip. A subsequent normal stroke must commit and clear
the notice. Both warnings must offer a location hint.
The test clicks the first link and checks that the marker covers the
rejected sample and disappears without changing the view, tool or history. These are the only
two expected skips. The frustum session must have none.

`report.json` contains the projected points, camera matrices, dot products,
stroke records, pixel counts and a separate `flipped` result. The `run` and
`run-flipped` directories retain independent protocols, paint profiles and
framebuffer captures. This focused test does not require the original 3MF
or cover its dense annotation history.
