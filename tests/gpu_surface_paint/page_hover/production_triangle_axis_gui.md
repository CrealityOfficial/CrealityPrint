# Triangle drag direction and live preview regression

`production_triangle_axis_gui.py` drives the real MMU Triangle tool with CPU
acceleration disabled and with GPU acceleration enabled, in serial isolated
application processes. Close user application instances before running it.

```powershell
python tests/gpu_surface_paint/page_hover/production_triangle_axis_gui.py `
  --exe out/vscode-win-release/build/src/Release/CrealityPrint.exe `
  --output out/triangle-axis-gui
```

Use a new output directory under `out` for each run. The test creates its own
closed, consistently oriented grid box and does not edit installed settings.

The actual Vertical/Horizontal checkboxes receive mouse clicks. Identical
diagonal drag input must produce a narrow column, a narrow row, or a diagonal
when neither checkbox is selected. Assertions inspect both rendered red pixels
and the color annotations and geometry in saved 3MF files. A policy-only test
cannot satisfy these assertions.

Before releasing the mouse, two checkpoints inspect the actual framebuffer.
Paint must grow along the captured path; Shift erase must progressively remove
it. GPU authority must stay at its pre-stroke identity while input remains
captured. A second imported fixture has mixed blue/green depth-3 leaves inside
large source triangles; its held preview must match the committed painted area
within 5%, catching accidental whole-source-facet previews. The 5% tolerance
covers cursor/edge rasterization, not selection membership. Each run binds the
production executable, DLL, shader and changed source hashes in its report.

Each direction also covers Shift erase and paint/erase Undo, paint Redo, and
matching button release. GPU cases additionally cover a panel release and
lost-Up recovery, plus Undo while a Triangle stroke is still captured. The
last check verifies that delayed worker results cannot resurrect cancelled
colors. Production profile receipts must show GPU Triangle Page
resolution without a materialized legacy selector in GPU mode, and no GPU
Triangle queue operation in CPU mode. Test-owned child cleanup and GPU lifetime
checks come from the shared GUI harness.

This is a focused input/rendering/history/persistence regression. It does not
certify the full GPU gate, benchmark complete GUI FPS, or cover every painter
and model. The existing `gpu_paint_axis_constrained_brush_input` native test
covers the shared Circle/Sphere constraint policy, including freezing direction,
misses, zero/negative coordinates, and anchor reset.
