# Hierarchical fill feasibility experiment

This directory implements stages of the approved 2026-10-31 design. It does **not**
switch ordinary fill, generate a production hierarchy outline, or qualify the
3-second cold / 100-ms interactive targets. Full acceptance remains deferred by
the user. Every focused report has `acceptance_complete: false`.

## Implemented stages

1. `canonical.py` folds recursively uniform Page subtrees. `canonical.cs` performs
   the equivalent uniform/mixed proof over compact four-child groups, including
   forward references, in bounded barrier-separated rounds. A borrowed-texture
   variant reads the formal renderer's head/tail buffers without copying inputs.
2. `regions.py` is a small CPU preparation model. It constructs exact source-edge
   intervals, contracts connected same-color cells inside each root, retains
   block-local maximum spanning forests and external edges, and builds a weighted
   merge tree. Threshold queries climb that tree; increasing and decreasing angle
   both work. Clipping rebuilds the allowed graph, including the clipped-seed
   exception. This version rebuilds the whole small view, not just dirty blocks.
3. `query.cs` selects cells by merge-tree Euler intervals, then derives contours
   from physical selected/unselected adjacency. An angle-rejected edge inside a
   component reached by another path is not a contour. Like the original CPU
   selector, a missing neighbor at an open mesh boundary produces no fill contour.
4. `ResidentProbe.hpp` and `production_probe.py` inspect real borrowed production
   compact data. They never construct a selector, leaf graph, or outline. The
   probe uses version checks, finite pending work, total production admission and
   a 32-MiB limit on additional GPU allocations. It owns only its scratch buffers.
5. `SelectorOracle.ipp` optionally exports real CPU bucket selection and contours
   after production Page compatibility materialization. `production_oracle.py`
   compares the complete canonical partition and query output, including GPU
   output, with that export. The export runs only under its explicit environment
   variable and refuses to overwrite an existing file.

## Numerical and topology contract

The synthetic geometry model normally computes normals/thresholds in double.
That is **not** the production float predicate at critical angles. The real CPU
regression includes a folded 45-degree case where these disagree. The index can
consume production scalar edge weights and an explicit production threshold;
the regression checks that those values preserve the original selection through
the CPU index and GPU query. Computing equivalent weights on the production GPU
is still unqualified. General float-plane clipping near zero is also unqualified.

The region model rejects missing, asymmetric, non-manifold or geometrically
inconsistent source topology rather than silently converting it into an
undirected graph. The independent geometry oracle respects directed source
links. Production handling of exceptional topology is still required, especially
for the large asset with non-manifold edges.

The small geometry oracle uses exact integer source coordinates and dyadic
subdivision through depth 16. Token-only canonical tests cover depth 31. The
candidate and small oracle share leaf-coordinate decoding; the real selector
export independently checks the partition of its exercised 834-leaf fixture.
None of these tests proves every imported 3MF partition or deep geometric case.

## Reproduce

Run from the repository root. Actual GPU/GUI commands are serial, refuse existing
user GUI processes, and use fresh outputs. Build the opt-in application and native
test with the existing configured Release build before the production commands.
Do not run these alongside another GPU gate.

```powershell
python -m unittest discover -s tests/gpu_surface_paint/page_hover
python tests/gpu_surface_paint/page_hover/hierarchy/run_gpu.py --output out/hierarchy-gpu-NEW --scale
python tests/gpu_surface_paint/page_hover/hierarchy/production_oracle.py --build-dir out/vscode-win-release/build --output out/hierarchy-oracle-NEW
python tests/gpu_surface_paint/page_hover/hierarchy/production_probe.py --application out/vscode-win-release/build/src/Release/CrealityPrint.exe --project "D:\tmp2\test-gpu-paint-3mf\test-840M-model-large-area-paint-new-save-8.3mf" --output out/hierarchy-probe-NEW
python tests/gpu_surface_paint/verification/run_gate.py --build-dir out/vscode-win-release/build --profile fast --output out/hierarchy-fast-NEW
```

The final command is the documented Python equivalent of `run_gate.ps1`. Fast
feedback cannot certify complete acceptance. The focused GPU driver explicitly
reports CPU preparation, packing/upload and native submit-to-completion timing.
Validation readback is separate. These are not GUI latency or FPS measurements.

## Capacity decision and remaining work

The current forest retains every local region and a binary-lifting table. Its
block-local forests remove redundant edges, but do **not** yet provide the
compressed block/portal hierarchy needed by the design. Even one added uint32 per
source root of the 8,461,756-face model requires 33,847,024 bytes, exceeding the
32-MiB incremental GPU budget before hierarchy, contour or staging allocations.

Thus the whole-model representation is not qualified. Required next stages are
bounded sparse block/portal summaries with local expansion, production-compatible
numerical predicates and exceptional topology, incremental clipping/paint/history
invalidation, then actual Moving/Ctrl-wheel/Alt-wheel and outline publication.
The warm synthetic kernel result must not be substituted for those stages.

The actual probe starts after the application's normal project import and paint
conversion; its short timing does not include those costs, nor preparation of a
complete region index. Raw application protocol and process memory samples retain
the earlier work. No preparation is certified as fitting the hover deadline.

Final measurements and report paths for this iteration are recorded below after
verification; implementation decisions and RED/GREEN history are retained in
`out/page-hover-hierarchy-progress.md`.

## Bounded block construction experiment

The subsequent block-budget experiment is separate from the CPU-prepared
`regions.py`/`query.cs` baseline. `run_blocks.py` currently implements only
`blocks` (small hardware fixtures), `scan` (read-only original-asset construction)
and `budget` (real allocation, failure-retention and rearm diagnostics).
It does not implement a resident block cache, complete large-component query,
white contour, native wheel scheduler or actual presented-response qualification.
The independent `timeline.py` tests validate a trace evaluator, not a GUI trace.

`BlockSource` borrows current production compact/root/mesh data and prepares only
bounded source adjacency and original float normal-dot values on the CPU.
The GPU enumerates canonical leaves into deterministic root ranges, visits
canonical subtrees touching each edge, constructs a maximum spanning forest,
prunes nonterminal branches and suppresses degree-two nonterminals. Packed
summaries retain source ranges, canonical keys/materials and threshold links.
Small reconstruction tests include internal islands and clipped bridges; the
native source scanner is currently **unclipped** and rejects exceptional directed
source topology. It does not certify production clipping or source-hit ties.

The common workspace has32768leaves/98304edges. Overfull root ranges are bisected
in a bounded4096-entry directory; a single root still exceeding the leaf/work
limit is explicitly unsupported. A single28672-leaf fixture checks contacts,
materials and packed connectivity against independent geometry. Borrowed buffer
inventory changes fail closed; experiment-induced production growth accounting
and incremental cache invalidation are not implemented.

GPU leases include candidate and pending-retirement storage. Canonical-only
failure and high-budget-to32MiB rearm are exercised by `budget`; fences precede
buffer deletion and reuse of allowance. The ledger measures requested OpenGL
storage, not physical VRAM. The scan streams and discards summaries: cumulative
packed bytes are **not** simultaneous residency, and scan time is **not** hover
latency. CPU source work, upload and GPU intervals are reported separately.

```powershell
python tests/gpu_surface_paint/page_hover/hierarchy/run_blocks.py --stage blocks --output out/block-kernels-NEW
python tests/gpu_surface_paint/page_hover/hierarchy/run_blocks.py --stage scan --application out/vscode-win-release/build/src/Release/CrealityPrint.exe --project "D:\tmp2\test-gpu-paint-3mf\test-840M-model-large-area-paint-new-save-8.3mf" --budgets 32 64 128 --block-roots 256 --output out/block-scan-NEW
python tests/gpu_surface_paint/page_hover/hierarchy/run_blocks.py --stage budget --application out/vscode-win-release/build/src/Release/CrealityPrint.exe --project "D:\tmp2\test-gpu-paint-3mf\test-840M-model-large-area-paint-new-save-8.3mf" --budgets 32 64 128 --output out/block-budget-NEW
```

Use fresh output directories and run GPU sessions serially. Each scan has a180s
source-ready deadline inside an owned600s application session. Construction
stops remain in the report; a collected diagnostic is not an accelerated pass.
The supplementary implementation ledger is `out/page-hover-block-progress.md`.

## Native short-window driver without the application GUI

`run_native_blocks.py` uses the existing `gpu_paint_imported_scene_display_probe`
hidden Windows GL context. It does not start the main frame, Plater or painter
gizmo. It imports the pinned original painted 3MF through production restore,
Page bootstrap and exact compact rendering, then borrows those buffers and the
existing facet topology for the same block constructor. The initial source keeps
its `StoreProjection` provenance; this is not a live Page-edit lifecycle test.

```powershell
cmake --build out/vscode-win-release/build --config Release --target gpu_paint_imported_scene_display_probe
python -X utf8 tests/gpu_surface_paint/page_hover/hierarchy/run_native_blocks.py --build-dir out/vscode-win-release/build --output out/native-block-window-NEW
```

The default window is source roots `[0,256)`, 32 MiB additional GPU storage,
at most 64 accepted blocks and 30 seconds after source readiness. Options
`--root-begin`, `--root-count`, `--max-blocks`, `--deadline-ms`, `--block-roots`
and `--budget-mib 32|64|128` select independent diagnostics. Import and cleanup
remain inside a single 600-second owned-process deadline. Outputs must be fresh
directories under `out`; active user applications are refused and never closed.
Production shaders are exported as exact readable bytes into that isolated
directory and hash-bound, following the existing regression runner's workaround
for source encryption in Windows workspaces. Other resource directories are
referenced read-only through junctions; installed application settings are unused.

Reports distinguish a complete requested window from a partial bounded stop.
Actual positive block/root progress, unchanged paint/source buffers, natural exit,
memory guards, frozen inputs and completed scratch retirement are required.
Construction errors and zero progress fail while preserving their evidence.
`complete_scan` is false for partial source ranges. This driver does not query a
complete component or draw its white outline, replay real mouse/wheel requests,
measure GUI FPS, or certify the three-second hover target. Every report retains
`acceptance_complete=false`; the full acceptance gate remains separate.

CPU-only executable modes `--block-self-test` and `--block-config-check config.json`
validate the borrowed topology and strict configuration before creating GL.
`test_native_blocks.py` enables these integration checks when
`GPU_FILL_NATIVE_PROBE` and `GPU_FILL_NATIVE_BUILD` name the built probe and build
directory respectively.

The separate native component experiment is launched with:

```powershell
python -X utf8 tests/gpu_surface_paint/page_hover/hierarchy/run_native_component.py `
  --build-dir out/vscode-win-release/build --output out/native-component-new
```

It uses the fixed saved orange seed `(1141818,0,0,0)`, material4,
same-color mode, inactive clipping and a32MiB requested-buffer limit. It builds
demanded fine graphs and component labels without dispatching the weighted
forest. GPU claims, exact physical contacts, persistent visited bits and actual
port-cache buffers drive cross-block closure. Unsupported topology or a capacity
limit rejects the result; partial contours cannot publish.

`--deadline-ms` can lower the60-second diagnostic ceiling. The user's cold
target remains3seconds. Source-only snapshot files are streamed after the query
and hashed after native exit; a separate bounded CPU traversal computes the
reference without candidate answers. The runner compares every canonical member
and normalized boundary record, retaining selected and neighboring root identity
and contour multiplicity. Source export and reference time are separate from
query time. A complete native result does not certify mouse picking, visible
white outlines, Ctrl/Alt wheel interaction, edge detection, clipping or GUI FPS.
Full acceptance remains separate and `acceptance_complete=false`.

An explicitly authorized other-project application can remain running for a
separate diagnostic using `--coexist-with-pid <PID>`. The exact external process
identity is recorded and checked; unexpected instances still reject the run.
This option retains the global GPU-test mutex and all correctness/memory checks.
Its shared-GPU timings do not qualify the latency target or formal acceptance.
The default runner and formal gate continue to require no running user GUI.
