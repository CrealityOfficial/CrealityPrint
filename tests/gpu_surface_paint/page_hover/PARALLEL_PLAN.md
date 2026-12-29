# Bounded parallel Page hover experiment

> Use executing-plans inline; one independent review after implementation.

Goal: test whether parallel, batched traversal and exact result reuse improve
the real 8,461,756-face hover case while retaining exact component semantics.
Spec: the user-approved revised route in this conversation, 2026-10-30.
Tech: existing OpenGL 4.3 test context, extracted production GLSL, native opt-in
GUI seam, Python hardware oracles. No additional dependency.

Ruling: continue in the user-named test directory/current feature checkout;
preserve unrelated edits, no commits. Full gate remains explicitly deferred.

## Architecture

Preserve the serial implementation as a comparator. A new kernel evaluates a
bounded batch of pending leaves concurrently. Exact logical keys remain immutable
after publication. Hash insertion never spins: keys inserted during the current
dispatch are deferred until the next GL memory barrier before comparison.
Each worker first validates residency, then inserts neighbors, then commits its
boundary once; an incomplete worker cannot publish a partial contour.

Collect bounded (leaf, missing-root) requests together. The host deduplicates and
admits dependencies using the real cache budgets. Retain the oldest blocked
leaf's admitted roots until that leaf progresses; optional prefetch must never
starve it. Reuse the original mesh and Page owner.

Once complete, retain the selected-key table/edges. A GPU seed probe checks
exact membership in that result. Reuse only under the same Page/mesh revision,
source buffers and clipping state. A different same-color component must miss.
Painting, Undo/Redo and publication can split components: revision changes
invalidate the complete result, not only the changed leaf.

Coarse uniform-region summaries are a further experiment after the parallel
baseline establishes cost. They require exact boundary equivalence and must not
merge disconnected same-color islands. Do not claim them implemented implicitly.

## Constraints

- Keep 32 MiB GPU scratch ceiling, existing output capacities, 60 sec query
  deadline, bounded frame work, production memory/capability admission.
- No precise CPU paint selector, complete CPU leaf graph, duplicate full mesh,
  installed profile edits, user-process termination or fabricated FPS.
- GPU/GUI runs serial. Retain original paint and no candidate draw on failure.
- Stage reports bind current sources/shaders/executable and remain
  acceptance_complete=false. Preserve failures and cold versus warm timings.

## Tasks

- [x] 1. Add hardware regressions for concurrent frontiers, collision deferral,
  duplicate neighbors, batched missing roots and exact cached membership.
  Run against serial baseline to observe missing parallel/cache capability.
- [x] 2. Implement parallel_shader.py + parallel_hover.cs and a test harness.
  Reuse the production lookup and exact dyadic edge walker. Run all existing
  resident leaf/edge oracles plus new concurrency/failure cases.
- [x] 3. Add opt-in parallel mode to Native.hpp and production_gui.py. Reuse
  production resources; batch/deduplicate/admit requests; check borrowed input
  identities and paint preservation. Compare actual cold query to serial report.
- [ ] 4. Add exact GPU membership probing and native same-component result
  reuse. Check same/different component, high path bits, clipping/revision
  invalidation, changed color splits and deadline/cancellation behavior.
- [x] 5. Use measured results to decide whether uniform-region compaction is
  needed; implement a bounded proof if it is. Re-run focused tests, document
  measured latency and remaining limits, obtain independent code review.

## Review focus

1. Concurrent hash publication must never read an incompletely written key or spin.
2. Capacity/edge overflow must reject without out-of-bounds writes or Ready.
3. Repeated cache eviction must retain progress without deadlocking one leaf.
4. Cached contours must not survive changed Page identity, split, clip or mesh.
5. Ready must require every selected leaf complete and all boundaries committed.

Ledger: out/page-hover-parallel-progress.md. Tests: parallel_validation.py with
production brush/height fixtures; resident_validation.py; host CTest; source and
pixel controls; production_gui.py --engine parallel on the fixed original 3MF.

## Measured adjustment

The 128-worker working-Page route timed out twice on the original asset. Larger
root batches did not cure repeated eviction. The next opt-in branch borrows
production compact labels/root pairs/group TBOs, with a bounded GPU root index.
Production compact deduplicates identical four-token groups while retaining
levels; the test encoder must do the same. Root-wide uniform labels are already
part of the production exact display, not a new approximation.

Store-origin displays and Page-history values use distinct identity domains.
The test-only CompactCertificate.ipp bridge calls the formal renderer's complete
coverage predicate for current Store projections; Page-history values retain the
existing stricter history certificate. Both bind the current immutable owner,
archive, revisions and resource identities. No certificate is bypassed.

Review corrections: include all retained renderer/compact/history allocations
in conservative admission; compare exact leaf keys in compact tests; add clipped,
formal fragment tie and depth-31 compact membership cases. The component suite
has 26 cases. Large-model compact Ready/lifecycle remains pending measurement.

Final GUI-5 focused stage passed (exact hashes unchanged). Cold 26.633 sec;
one warm membership sample 52.310 ms. Large-model white pixels, no Page I/O,
no selector preflight, cancellation/tool/camera/clip/history/reentry and failure
controls passed. Cold interactive performance is NOT achieved. Task 4's current
Page/history invalidation is covered; an independent adversarial GUI split away
from the seed and repeated warm latency percentiles remain additional coverage.
Full gate remains explicitly deferred; no production integration claim.
