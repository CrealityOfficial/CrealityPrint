> 2026-11-05 integration: the converter now lives in `src/libslic3r/SurfacePaint/SurfacePaintLegacyApprox.*`; these tests call that production implementation. The historical results below do not certify the new GUI entry/history integration. `production_entry_gui.py` exercises the actual confirmation and Undo/Redo path.

> Historical prototype plan. Production integration and the automatic entry regression are described in [README.md](README.md).

# Legacy paint approximation diagnostic plan

User-approved scope: implement and evaluate an exact-first, controlled-approximation prototype under `tests/gpu_surface_paint`, using the original `D:/tmp2/test-gpu-paint-3mf/菜狗.3mf`. Production editing defaults are unchanged.

## Approach and constraints

- Keep the current working checkout and all existing user edits. The user explicitly named this test directory; isolate new implementation in `legacy_approx/` and optional test targets.
- Preserve the original file and annotation. Produce an owned converted project and explicit approximation report; never certify approximate data as equivalent to the original.
- Keep exact four-child or provably uniform regions; adaptively subdivide mixed legacy regions. Use physical triangle size as the termination tolerance, area-majority discrete states, and report mismatch and per-state losses.
- Default trial tolerance is 0.05 mm, a prototype setting rather than an accepted product threshold. Enforce depth, node, scratch, time and cancellation limits; reject unmet precision instead of silently relaxing it.
- Validate the actual production strict importer on original and converted annotations.
- Run GPU and GUI diagnostics serially in independent processes/data directories. Never terminate the existing user's application or edit their configuration.
- A converted-project GPU diagnostic is distinct from transparently enabling the unchanged original project's production entry. Full acceptance still requires the repository's current complete `full` gate and its evidence.

## Tasks

- [x] Add failing tests for exact partial normalization, genuinely approximate boundaries, metrics and atomic limits; implement the converter and run red/green verification.
- [x] Add an arbitrary-3MF CPU asset diagnostic using production loading/import. Export a separate converted 3MF and conversion metrics, including unchanged input and geometry witnesses.
- [ ] Verify real GPU entry and a real brush commit through native or owned GUI production paths, including history and lifecycle where available.
- [x] Independently review geometric accuracy, resource limits and scope; fix findings and rerun relevant checks.
- [ ] Run the required gate, retain actual results and document any incomplete acceptance separately from focused diagnostic results.

## Files

- `LegacyApprox.hpp/.cpp`: test-only bounded normalization.
- `test_legacy_approx.cpp`: minimal regression fixtures and error/limit cases.
- `test_legacy_approx_asset_probe.cpp`: production 3MF load and strict-import diagnostic.
- `run_cabbage_gpu.py`: owned GUI comparison of original and converted projects.
- Parent `CMakeLists.txt`: optional diagnostic targets only; no production target or shader changes.

## Progress

- Initial evidence: original annotation fails at source facet 513, paint record 141, code 6; reconstructed counters match historical actual entry failure (141 completed roots, 162 nodes).
- Implementation and checks in progress. No completion or product acceptance claimed.

- RED observed: gpu_paint_legacy_approx_tests exit 1, exact 0886 conversion must succeed (out/legacy-approx-20261104/unit-red.log).
- New optional CMake targets added; CPU asset and native GPU harnesses implemented, compiling. Converter implementation and GUI runner offline checks delegated; no GPU executed yet.
- Input SHA pinned: 8c5a7641da94b44440629136fecc77c1723ad5280538cc4f156bac5adea9a451. Output root out/legacy-approx-20261104. Native compile retry log build-native-retry.log.

- Converter final GREEN: 38 conversion checks (5 groups), reserve-specific memory test included; independent review found no remaining must-fix algorithm defects.
- CPU02 PASS: all 4 source volumes strict-rejected originally (141 roots/162 nodes), converted imported_complete287496canonicalnodes; exactroots51663, approxroots1043, maxapproxcell0.0499372143mm, mismatch0.4213104318mm2 perobject; geometry/allchannels verified through3MF reload. Only staged legacy empty single-nozzle mapping filled1,1,1,1.
- Native01/02 defaultpipeline FAILED publish_program_unavailable. Native02 unchanged-forward capture proves WORK111803 bytes matchesresource but publish receives10garbagebytes beforedriver (resource10927). Failure retained; no production patch. Separate explicit direct-page-control nowbuilding to isolate converter/GPUcore.
- GUI01 failed testwrapper ret/envelope bug (fixed, now15 offline tests). GUI02 refused externalGPU mutex and saw concurrent sourcechanges. GUI03 original selectedobjects3/2 butrequested0; converted toolbaractivated then production preparation_rejected beforeimport. Ownedprocessesclosed naturally forGUI03. Object-index3 retry being prepared; provenance remains strict.
- Concurrent unrelated page-parent-reuse task edits MeshResources.cpp and page_hover files; never stop its process. Check gpu_exclusive beforeeach actualGPU/GUIrun. Full gate pending after focusedtests; existing map out/page-hover-asset-map-20261030.json has STL+cone, pinnedA4 file not located.

- Final canonical RED/GREEN: actual production deferred-selector exposed explicit-default roots; fixed by omitting all-default roots and merging used-state flags only for retained roots. 43 conversion checks/6groups pass. Empty output uses explicit empty-value import and default selector equality, because defer_deserialize intentionally rejects empty mappings.
- CPU03 PASS (current converted artifact): all4 objects strict-import and actual deferred GUI-format admission pass. Canonical roots52668, canonical nodes287496; logical conversion nodes306014 include omitted default roots. Exactroots51663/approxroots1043; maxcell0.049937214255mm, numeric mismatch0.421310431763mm2/object; elapsed1476-1574ms/object, counted peak1118976bytes. Export/reload geometry+allchannels pass. Binding input/source/exe unchanged duringrun. Explicit-zero XML roots0.
- GUI driver final offline17tests pass. Object3 configuration and mainDLL/shader/source freeze reviewed; no new GPU run. Prior native02 and GUI03 failures retained, not promoted to final-source passes. Direct-page-control compiled but not GPU executed.
- Full-gate01 attempted: incomplete, acceptance_complete=false, existingGUI40368 preflight refusal. User explicitly replied to retain that window and provide completed results; no external process terminated, further actual GPU/GUI work deferred accordingly. Full acceptance and corrected-project GPU stroke/history/cold-reopen remain unverified. See RESULTS.md for concrete artifacts and continuation.
