# Native adaptive import and historical conversion tests

Current GPU entry imports native two-, three- and four-child paint trees exactly,
subject to the existing depth and resource limits. Valid adaptive 3MF annotations
do not need approximate conversion or a conversion Undo step. Failure retains
the original painting and CPU fallback.

Current production GUI regressions (run serially with an available desktop):

```powershell
python tests/gpu_surface_paint/legacy_approx/production_node_budget_gui.py --exe build_Release/src/Release/CrealityPrint.exe --output out/native-entry-next
python tests/gpu_surface_paint/page_hover/production_adaptive_subdivision_gui.py --exe build_Release/src/Release/CrealityPrint.exe --output out/adaptive-gui-next
```

The first uses a generated single-volume 3MF with more than two million source
nodes. It verifies native preparation cancellation, unchanged annotations and
history, successful reentry, GPU painting and brush Undo/Redo. The second verifies
adaptive preview, fill, CPU/GPU switching and production save/cold reopen.

`production_entry_gui.py`, `large_conversion_gui.py` and `run_cabbage_gpu.py` are
historical diagnostics for binaries from before native adaptive import. Their
required conversion workers, annotation replacement, conversion Undo steps and
original-file refusal no longer describe current native entry. In particular,
`cancel-second` covers the old multi-volume conversion adoption sequence; the
current generated cancellation regression above covers one volume. Preserve the
old assertions for historical comparisons; do not report them as current
acceptance. Direct converter unit/asset tests still test the explicit converter.

The remainder describes that explicit converter and historical evidence.

The converter reads the original old paint tree, retains exact representable
partitions, and refines the remaining color boundaries into four-child cells.
At the requested physical cell size it selects the material with the largest
clipped coverage area. Reported mismatch is the area assigned to another
material, including per-source-state loss. Tiny features and connectivity can
change. Area calculations use floating point and are explicitly qualified in
the report; they are not an exact-equivalence certificate for the original.

The approximate converter default remains 0.05 mm (GPU height painting uses 0.1 mm). Node, depth, scratch,
time and cancellation limits reject the candidate atomically. Reported scratch
counts vector payload capacities, including transient reallocation overlap,
and a recursion allowance; it excludes allocator bookkeeping and the source
model/application's other memory. Shared annotations with different instance
physical metrics are rejected by the asset diagnostic.

Historical measured results and their verification limits: [RESULTS.md](RESULTS.md).

## Build and component checks

Use the configured Windows build with its existing dependencies:

```powershell
cmake --build out/vscode-win-release/build --config Release --target gpu_paint_legacy_approx_tests gpu_paint_legacy_approx_asset_probe gpu_paint_legacy_approx_gpu
$env:PATH = "$PWD/out/vscode-win-release/build/src/Release;$PWD/dep_Release/usr/local/bin;$env:PATH"
& out/vscode-win-release/build/tests/gpu_surface_paint/Release/gpu_paint_legacy_approx_tests.exe
python -B -m unittest discover -s tests/gpu_surface_paint/legacy_approx -p test_run_cabbage_gpu.py -v
```

The optional executables are deliberately not registered as new production
acceptance cases. Existing `regression_catalog.json` counts remain unchanged.

## Original file and converted staging copy

Run with fresh output/report paths. The native probe uses the production BBS
3MF loader, tests strict production import before/after conversion and actual deferred
selector admission (canonical empty values use the explicit default route), exports a
separate copy, and verifies reload geometry and all annotation channels. It
does not preserve unloaded auxiliary thumbnails as a document-fidelity claim.

```powershell
& out/vscode-win-release/build/tests/gpu_surface_paint/Release/gpu_paint_legacy_approx_asset_probe.exe resources 'D:/tmp2/test-gpu-paint-3mf/菜狗.3mf' out/legacy-approx-20261104/cpu-next/converted.3mf out/legacy-approx-20261104/cpu-next/conversion.json 0.05
```

The original remains unchanged. Acceptance of the converted annotation proves
that annotation can enter the strict GPU system, not that it equals the old
source. The converted file is an explicit staging artifact. Current production entry
handles supported native adaptive partitions through exact import.

## Real GPU and GUI evidence

Run GPU diagnostics serially using the repository's
`verification.gate_support.gpu_exclusive()` guard. The native probe takes
`resources converted.3mf metrics.json`, executes a real Sphere with production
Page bootstrap and kernels, and requires a receipt, current-value Undo/Redo
and release of owned GL resources. The recorded default run failed bootstrap;
this description is the assertion contract, not a passing result. It is not a
GUI/FPS test. The separate `--direct-page-control` mode loads exact shader file
bytes via the production text API and stages Page directly to isolate the core;
it cannot certify the normal production pipeline and has not been GPU-run.

The owned GUI driver opens the original and converted project in separate
application processes, selects one actual cabbage object through canvas
events, and checks Sphere commit, fallback, history, publication, reentry,
save and cold reopen. It never controls another window or copies user presets.

```powershell
python -B tests/gpu_surface_paint/legacy_approx/run_cabbage_gpu.py --original 'D:/tmp2/test-gpu-paint-3mf/菜狗.3mf' --converted out/legacy-approx-20261104/cpu-03/converted.3mf --conversion-report out/legacy-approx-20261104/cpu-03/conversion.json --application out/vscode-win-release/build/src/Release/CrealityPrint.exe --output out/legacy-approx-20261104/gui-next --object-index 3
```

The pinned cabbage SHA256 is
`8c5a7641da94b44440629136fecc77c1723ad5280538cc4f156bac5adea9a451`.
Directories must be new on every run. Outputs bind original/converted bytes,
source, application/shaders, protocol, PID and actual native commit receipts.
Focused results always retain `acceptance_complete: false`.

Full production acceptance remains the root `AGENTS.md` contract and the
current complete `tests/gpu_surface_paint/run_gate.ps1 -Profile full` report.
Neither component success nor a focused native/GUI result substitutes for it.
