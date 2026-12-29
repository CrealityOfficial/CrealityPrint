# Page-native hover experiment

This directory contains Windows / OpenGL 4.3 experiments. `run.py` is the original
all-resident snapshot prototype. `production_gui.py` is the newer opt-in resident
resource experiment described below. Its small application hooks are compiled
only when GPU painting tests are enabled, and activated only by the explicit
test command. Ordinary painting behavior and the installed profile are unchanged.

## What executes

`hover.cs` resolves the source hit directly through production four-child Page
records, walks exact dyadic edge intervals across source half-edges, expands the
seeded same-color component, and writes boundary intervals to GPU buffers.
`contour.vs` reads those GPU boundary records directly. `pick.vs` tests a depth
buffered facet/barycentric picking pass. CPU scheduling reads four status words
per dispatch; no candidate CPU selector, CPU leaf graph or component labels are
needed. The independent CPU oracle is invoked after GPU execution for QA.

`reference.py` enumerates small Page trees and joins collinear world-space edge
intervals with integer arithmetic. It does not reuse the shader neighbor walk.
Tests compare the entire selected logical leaf set and normalized boundary
coverage, not just their counts. Offscreen line pixels are checked against an
independent reference draw with a one-pixel rasterization allowance; numerical
edge comparisons have no tolerance. Test camera coefficients are binary-exact,
so picking barycentric assertions need no relaxed tolerance for viewport snap.

The optional production fixture comes from two real GPU Brush transactions in
`BrushPageFillReplay.hpp`. A second opt-in fixture executes production Height8
then a same-color Capsule drag on three inclined source triangles, at unchanged
production precision and runtime budgets. Export uses the committed immutable
Page receipt, remaps physical addresses, and never exports a selector/leaf graph.
This export is fixture preparation and is **not** counted as hover execution.
The oracle currently accepts integer-coordinate source meshes only.

## Reproduce

Save and close CrealityPrint first. All GPU executions are serial and use the
same machine-wide mutex as the full acceptance gate. Tests own only their hidden
window/context and child processes. Software rendering is rejected.

From the repository root, choose new output directories for each run:

```powershell
cmake -S . -B out/vscode-win-release/build -DSLIC3R_BUILD_GPU_PAINT_TESTS=ON -DGPU_PAINT_ARCHIVE_GL_TESTS=ON
cmake --build out/vscode-win-release/build --config Release --target gpu_paint_working_page_cache_gl_tests --parallel 4
python tests/gpu_surface_paint/page_hover/export_production.py --build-dir out/vscode-win-release/build --output out/page-hover-inputs
python tests/gpu_surface_paint/page_hover/run.py --production-fixture out/page-hover-inputs/brush-page.json --height-fixture out/page-hover-inputs/height-drag-page.json --output out/page-hover-result
```

The export driver reuses the existing isolated native process runner and exact
shader staging. It retains the original native component report and fixture /
executable SHA256. `run.py` records shader/harness hashes, GPU identity, exact
counts, requested buffer peaks, status readback bytes and a contour PPM witness.
Times are CPU scheduling + GPU completion wall time, not GPU timer-query time or
complete GUI FPS. Requested allocation bytes are not physical VRAM measurement.

Without the fixture arguments, `run.py` runs only synthetic regression cases.
The negative control below must return nonzero (`boundary differs`):

```powershell
python tests/gpu_surface_paint/page_hover/run.py --mutate-no-boundaries --output out/page-hover-negative
```

During development, two additional regressions failed before their fixes:
invalid neighbor IDs were read by the angle gate before validation; depth-16
interior seeds were truncated to an adjacent cell by integer coordinate rounding.
Both now have explicit assertions. Other failures cover queue/hash/edge/work
budgets, missing pages, Page generations, stale requests, clipping, shared Page
aliases and a GL error immediately before publication. Failed candidates preserve
the previous GPU buffers; assertions read their bytes to verify this.

## Original `run.py` bounds and evidence limits

- All-resident snapshots, at most depth 16. There is no production Page streaming
  or cache eviction implementation. Missing pages reject the query, then a new
  immutable complete snapshot can be retried. They never become fake boundaries.
- 128 MiB requested GPU memory ceiling includes retained previous buffers and
  offscreen textures before allocating the new candidate. Output capacities and
  per-edge work/dispatch limits are separately bounded. This test ceiling neither
  changes nor relaxes the application's budgets.
- Physical Page aliases touched under different logical nodes are rejected by
  GPU ownership checks. No lock/spin publication protocol or probabilistic hash
  equality is used for leaf identity.
- Exceptional source topology is rejected by the production fixture exporter;
  the prototype does not claim legacy semantics for non-manifold/duplicate faces.
- No original 8,461,756-facet Height8 + drag hover replay, GUI integration, Metal
  backend, actual mouse lifecycle, production performance or full acceptance is
  established by this experiment. An all-resident representation is unsuitable
  for certifying the large-model memory problem; bounded streaming is still work.

A successful diagnostic report deliberately says `passed_prototype_only` and
`acceptance_complete: false`. This optional experiment is outside the approved
component catalog; it does not silently change that inventory. Production-system
acceptance remains `tests/gpu_surface_paint/run_gate.ps1 -Profile full` with all
mandatory evidence, final hashes and `acceptance_complete: true`.

## Production-resource experiment

`Native.hpp` borrows the real painter's position/index buffers and shared
`GpuPaintPagedStoreResidency`. It does not upload another model or create a CPU
paint selector. The original source adjacency is read through the existing
selector's immutable `get_neighbors()` accessor; a bounded, eight-way cache sends
only requested source neighborhoods to GPU. This CPU activity is mesh metadata
preparation, not a CPU same-color graph walk.

`production_shader.py` extracts the current formal shader's lookup functions
verbatim. The query variant adds only logical path observation. The resident
traversal supports 31 levels, the production 24-bit seed quantizer, rotated child
2, 62-bit logical paths and exact 31-bit dyadic edge geometry. Fragment, compute
and compact-lookup regressions compare identical binary32 barycentric inputs.
This does not prove that a pixel-centre CPU ray and MSAA centroid interpolation
produce identical inputs; that remains a production picking integration limit.

`resident_hover.cs` deliberately uses one GPU invocation. Missing metadata or
Page residency suspends the current leaf. A dry traversal of all three edges
precedes writes, so resumption cannot duplicate half a boundary. The host reads
32 status bytes after an asynchronous fence, admits requested root dependencies
through the actual working cache, and reacquires its GL view before dispatch.
Page demand currently uses the production cache's whole-root dependency API;
it is not a new individual-Page I/O system. Logical visited keys survive physical
slot reuse. A separate bounded DFS work stack preserves the complete selected
set while favoring local traversal. The contour reads GPU edge records directly
into the real frame.

Real mouse motion, seed changes, tool eligibility, camera hits, clipping, immutable
Page revision and mesh-buffer identity control publication. Leaving the mesh or
closing the gizmo cancels the request. Real painting commands relinquish test
pins before the production producer runs. Default click-to-fill still uses its
existing path. The explicit experiment also bypasses legacy fill prewarming;
the GUI driver rejects any legacy selector-preflight call during the hover case.

The current candidate has 262,144 leaf slots, 524,288 edge slots and 30,410,848 bytes (about 29 MiB) of GPU
scratch, admitted against the existing residency and host budgets. It preserves
the 60-second diagnostic deadline. Exhaustion, unavailable capabilities, invalid
Pages or cancellation never publish a partial contour or alter original paint.
This deadline is a diagnostic bound, not an interactive latency target.

```powershell
cmake --build out/vscode-win-release/build --config Release --target gpu_paint_application --parallel 4
python tests/gpu_surface_paint/page_hover/test_production_shader.py
python tests/gpu_surface_paint/page_hover/resident_validation.py --brush out/page-hover-inputs/brush-page.json --height out/page-hover-inputs/height-drag-page.json --output out/page-hover-resident
python tests/gpu_surface_paint/page_hover/production_gui.py --application out/vscode-win-release/build/src/Release/CrealityPrint.exe --project 'D:\tmp2\test-gpu-paint-3mf\test-840M-model-large-area-paint-new-save-8.3mf' --output out/page-hover-production
```

The original asset is fixed at 163,589,588 bytes and SHA256
`3393bf8896dce45551634a3e63a2d16e88e1a3ee05567a3856054145e3c2af5e`.
It is read-only. Each GUI run owns its process and isolated data and records the
original 8,461,756 facets, deferred selector state, borrowed GL names, Page
demands/evictions, pixel/depth artifacts, request lifecycle and unchanged paint.
GPU timestamp duration, CPU cache preparation and end-to-end query time are
separate observations; none of them claims complete GUI FPS or physical VRAM.

Component reports say `passed_component_only`. A GUI report may say
`passed_stage_only` only after its actual query, pixel and lifecycle assertions
pass. Inspect `remaining` for missing scope. Both always retain
`acceptance_complete: false`; neither replaces the final full gate. Earlier
large-model timeouts are retained under `out/page-hover-production-*` and are
not passing evidence.

## Failure regression and current execution scope

`fault_probes.py` exercises an actual outstanding compute dispatch followed by
rejection, and a one-shot allocation failure after real GL buffer creation.
Rejection must clear the fence and pins and stay terminal until new input.
Allocation publishes its reusable sentinel only after every host/GL resource is
ready; a failed candidate must leave zero retained scratch and permit a later
request. These controls first failed in the owned large-model GUI before fixes.

`host/test_seed.cpp` covers ordinary, thin, rotated, degenerate and nonfinite
source triangles. Dominant-axis projection in double precision avoids the
float Gram determinant cancellation reproduced on valid thin triangles.

The GUI driver restores `--view` after entering paint mode, since the existing
application test helper selects the front view on entry. Use `--view right
--seed-color orange` for the original orange-region investigation; preserve
front-blue timeouts as distinct evidence. `--fault-probes-only` exercises
resource failure paths and does not certify a successful contour lifecycle.

On 2026-10-30 the user explicitly deferred the final full gate for this work.
Only the focused validations are run. No A4 asset is requested and no full
acceptance claim is made; all experiment reports remain
`acceptance_complete: false`.

## Previous serial result, 2026-10-30

In the serial baseline, the real large-model contour
case did **not pass**. Do not describe this as a production hover fix.

| Area | Observed result | Remaining limit |
| --- | --- | --- |
| Production residency | Real 8,461,756-facet project borrows position/index/Page buffers; no second mesh or precise CPU paint selector | Opt-in experiment only |
| Demand/resume | Two-slot GPU regression equals complete independent leaf/edge oracle after 12 demands and 10 evictions; real cache demand/eviction exercised | Whole-root dependency granularity; excessive repeated transfers on large regions |
| Leaf rule | Production shader functions reused; fragment/compute/compact ties, depth 31, generation and high-path cases pass | Identical-input equivalence does not certify CPU-ray/MSAA-centroid input equivalence |
| Mouse/contour lifetime | Native mouse query, rejection cleanup, allocation failure/recovery, pending deadline, hidden output and retained painting observed | Large query never reached Ready; successful native white contour, tool/camera/clip/history/reentry sequence and Ready-after-deadline control remain unexecuted |

Final large-model run:
`out/page-hover-production-right-orange-final-20261030/report.json`.
The right-view orange height band hit the unchanged 60-second bound after
65,105 processed / 74,505 selected leaves and 33,403 candidate edges.
It made 3,567 Page demands and 6,319 evictions, uploading 2,072,576,000 bytes
cumulatively through the 192-block cache (this is transfer volume, not live VRAM).
GPU compute timestamps total 15,696 ms; request wall time is 60,003 ms.
GPU errors are zero, but `ready=false`, `draws=0` and the report correctly says
`failed`. Original painting and deferred selector state were preserved;
no stale white pixels or depth changes remained after rejection. The owned app
exited naturally with code zero; the regression driver returned failure.

The same final application run passed its injected outstanding-dispatch,
allocation rollback/retry and pending-deadline checks (`fault-probes.json`).
Source/executable/shader inputs remained unchanged during execution.
Final component reports:
- `out/page-hover-resident-source-final-20261030/report.json`: 16 cases passed.
- `out/page-hover-original-source-final-20261030/report.json`: 55 cases passed.
- Host CTest: 1 passed; production-source binding: 2 passed;
  image-assertion controls: 4 passed.

The next algorithm work is to reduce Page fault round trips/cache churn and
replace the serial GPU traversal before claiming interactive large-area hover.
No query budget, capacity assertion or baseline was relaxed to obtain a pass.
Full acceptance was not run at the user's explicit request.


## Parallel / certified compact experiment

`parallel_hover.cs` uses a bounded 128-input frontier, concurrent visited-key
insertion without spin waits, batched missing-root requests and a GPU exact
membership probe for reuse of a completed component. Peers consume newly
inserted keys only after the next host GL memory barrier. Optional local work
reads only the invocation's own private keys and retains the same work limit.
Overflow or a failed Page/metadata dependency never publishes a partial contour.

Working-Page runs still timed out at 60 seconds and accumulated 8--9 GB of
transfers. The `--page-source compact` branch therefore borrows the renderer's
already resident labels, mixed-root pairs and group TBOs. A bounded 2 MiB GPU
hash index maps source facets to those immutable pairs; no root ordering is
assumed. This asset has 195,087 mixed roots / 321,924 groups, about 6.4 MiB
combined, plus its existing one-byte-per-source-root labels. The new scratch
allocation remains below 32 MiB, and renderer/history/frame allocations are
included in conservative peak admission.

`CompactCertificate.ipp` is a test-only bridge included under
`GPU_PAINT_PAGE_HOVER_TESTS` in `MeshResources.cpp`. Initial Store projections
are renderer-eligible but lack a Page-history key, and use a compatibility hash
in their GL view. The bridge calls the SAME complete coverage predicate as the
formal draw, checks the current owner/baseline tuple, and keeps the strict
history certificate for Page-authoritative values. It does not compare hashes
from different identity domains. Production default behavior is unchanged.

`compact_lookup.py` adapts token access to the existing formal Page traversal.
Production compact deduplication preserves branch levels. Tests compare exact
leaf keys and normalized boundaries, including clipping, shared groups, reversed
root entries, split group buffers, formal fragment boundary ties and depth 31.
An earlier exploratory encoder incorrectly collapsed same-color branches; its
component-1 result is superseded by the 26-case corrected component suite.

```powershell
python tests/gpu_surface_paint/page_hover/parallel_validation.py --brush out/page-hover-inputs/brush-page.json --height out/page-hover-inputs/height-drag-page.json --output out/page-hover-parallel
python tests/gpu_surface_paint/page_hover/production_gui.py --application out/vscode-win-release/build/src/Release/CrealityPrint.exe --project 'D:\tmp2\test-gpu-paint-3mf\test-840M-model-large-area-paint-new-save-8.3mf' --output out/page-hover-compact --view right --seed-color orange --engine parallel --page-source compact --local-steps 1
```

Cold query and warm membership are separate measurements. The native experiment
only draws after the selected frontier is complete. It does not certify the
production click-to-fill path, full GUI FPS or full-gate acceptance. The real
right-orange case is a height band; it is not the small brush mark from the
original screenshot. Brush / mixed Height8+drag correctness also has the small
production transaction fixtures.

The diagnostic GUI-2 run reached Ready with 137,147 cells / 56,345 boundary
records in 29.168 seconds and drew 319 new white pixels without changing material
or depth. Page transfers were zero, but the run correctly failed because the UI
transition triggered legacy selector prewarming. GUI-3 suppressed that transition:
local_steps=8 took 28.217 seconds (GPU 9.047 seconds versus 3.893 in GUI-2), so
local expansion did not solve cold latency. One same-component motion reused the
result in 8.058 ms with the same geometry. Its initial hover had zero selector
preflight calls; the overall run still failed when fault-test disarm/arm allowed
a default-fill frame between cases. The harness now uses an atomic test-only
rearm; ordinary disarm retains normal application behavior. Historical failures
remain failed and are retained in their original output directories.


### Final focused result for this iteration

`out/page-hover-compact-gui-5/report.json` is `passed_stage_only`, bound to the
current test/source/shader/application hashes (`inputs_unchanged=true`). On the
original 8,461,756-face project's right-view orange height band:

- Cold query: **26,633.273 ms**, GPU timestamps **4,383.093 ms**;
  137,147 selected / processed cells, 56,345 boundary records.
- Page demands, evictions and uploads: **zero**. Existing mesh, labels and compact
  buffers were borrowed. No precise CPU selector preflight occurred.
- Actual frame: **319** new white pixels, **zero** wrong-material or changed-depth
  pixels. Large-model pixel checks establish visible material-consistent output,
  not an independent exhaustive oracle for every large-model boundary.
- One same-component move: **52.310 ms**, one exact GPU membership cache hit,
  unchanged selected set/count/edges, and passing actual white/depth checks.
  Earlier 8 ms observations used an older picking-cache implementation; do not
  substitute them for this final sample or treat one sample as a latency percentile.
- Real lifecycle passed: leaving, supersession, tool switch, stationary-pointer
  camera change/return, clipping clear/return, an actual GPU brush with Undo/Redo,
  gizmo close/resource release and reentry. Painting was restored; the application
  exited naturally with code zero and no process-memory guard failure.
- Actual outstanding-dispatch rejection, allocation rollback/retry, pending
  deadline and completed-result retention after the deadline also passed.

The stationary-pointer camera regression first failed because the legacy raycast
cache keys screen coordinates alone. While the test is armed, its production
source raycast is now refreshed; ordinary application cache behavior is unchanged.
This is a correctness seam, not the final optimized picking cache design.

**Cold hover is still not interactive.** Parallel traversal, compact reuse and
completed-component reuse are now validated experimentally, but increasing local
work from 1 to 8 did not materially improve cold latency. The 60-second bound is
a diagnostic timeout, not a performance acceptance criterion. No native timing,
frame screenshot HUD or single warm sample certifies complete GUI FPS. Default
production fill/click paths are not switched to this prototype. The full gate is
still deferred at the user's request; `acceptance_complete` remains false.

## CPU Page predicates and real wheel diagnostic

The opt-in `cpu_page` experiment now has a separate predicate driver:

```powershell
python tests/gpu_surface_paint/page_hover/cpu_page_predicate_gui.py --application out/vscode-win-release/build/src/Release/CrealityPrint.exe --output out/cpu-page-predicates-new
```

Use a fresh output directory and the test-enabled build. The driver creates its
own small cube and profile, then uses real GPU strokes, owned wx mouse/wheel
events, the production raycast, actual Painter swaps and independent snapshots.
It does not change the installed application's configuration. An explicitly
authorized other-project instance can be identified with `--coexist-with-pid`;
that run is diagnostic and cannot qualify isolated performance.

Edge detection preserves seed material and compares adjacent source normals.
Active clipping rejects an entering leaf if any production float vertex lies
outside, while retaining the production seed exception. Filtered selection first
finds the complete member set, then derives boundaries from that final set.
Angle, actual local plane, clip ratio, camera/transform and Page/history identity
invalidate old requests. Workers retain the existing immutable source mesh.

Small-scene semantic cases compare every member and normalized boundary with a
separately materialized production TriangleSelector, after the measured endpoint.
The candidate never consumes those oracle members. Exact dyadic fixture geometry
keeps this comparison bounded; it does not qualify arbitrary legacy partitions
or large-model contour coordinate precision. Native predicate fixtures also
exercise recursive float midpoints, coarse/fine contacts and redundant Page
splits through production compatibility materialization.
Before a predicate result can publish, each touched Page root must fold to
canonical depth at most16 and remain inside the production physical decoder's
depth30 domain. Redundant deeper physical splits may collapse into legal
canonical roots. Arbitrary legacy or genuinely deeper partitions are rejected.

The 10/20 Hz wheel streams retain actual native event-start times and handler
durations. Matching current draws are checked against both independently
qualified alternating states. Native draw latency, successful swap/pixel checks
and complete GUI FPS remain distinct evidence. A stretched input stream, missed
100 ms latency or 200 ms update gap remains a failed target, even when functional
parity passes. This bounded diagnostic does not certify the original large-model
interactive target or replace `run_gate.ps1`; full acceptance remains incomplete.
