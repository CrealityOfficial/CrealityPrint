# Large cumulative parent Page reuse: test implementation

2026-11-05. User-authorized continuation of the existing parent Page optimization.

## Evidence and scope

Manual PID29612 reached 67663 cumulative replaced roots after six strokes. The
existing bounded scan admits at most 65536 entries across baseline and current,
so later fills could not earn parent reuse. Actual frames reported reuse=0 and
repeated parent block preparation/upload (up to 18.76 seconds / 17.52 GB per fill).
The input had one seed; no CPU selector construction or queue pause occurred.

The first original-model regression reached 134667 cumulative roots. Its exact
owner proof earned a real cache hit, but the same frame still read 2524 blocks
and uploaded 793895680 bytes: the parent sparse pass treated the origin-relative
cumulative manifest as this stroke's delta. Its 256-block/64-MiB work assertion
correctly failed. The test-only complete-owner condition must therefore gate the
whole parent prepare/probe/draw pass. Current COW dependency preparation, drawing
and fault probes remain required; a different checkpoint still takes the
conservative parent path. Native real-raster checks require zero actual parent
operations, positive current operations, fault-free queries, exact RGBA/depth,
and unchanged authority/history.

The complete-owner GUI run then exposed the terminal checkpoint handoff: its
same-owner frame skipped all parent work, but the next frame held P1 while the
cached image still represented P0. The old cap rejected that different archive,
causing 12244 block reads and 4004040480 upload bytes. P1 already carries the
producer's exact checkpoint_base and six checkpoint_changed_root_indices.
The test path now independently bounds and checks COW provider/root/directory
metadata relative to that exact ancestor, rejects omitted/unrelated changes,
and replays those complete changed roots (including default/uniform roots).
Unknown ancestry, changed old payload providers or the 65536-unit metadata bound
retain the conservative fallback. No Page payload scan or new per-facet table is
introduced.

The third fill after repaint additionally exercised physical slot recycling:
P0 had retired two blocks, and P1 wrote new data into those already dead slots.
The bounded proof permits only slots with no baseline provider, valid complete
reference/visit directories and both counters zero. Live baseline providers
still require exact shared ownership. A real brush -> whole-root default ->
partial new-color checkpoint regression checks the retirement and slot refill,
strict rendered color/depth, unchanged history and malformed-count rejection.

## Implementation order

1. Add a real published Page regression with at least 65537 actual mesh facets
   and changed roots. Watch the existing implementation reject the same immutable
   parent. Use one production HeightRange input, partitioned into bounded real
   root batches, to avoid the unrelated quadratic cost of one RegionCells
   descriptor per facet. Keep the original WORK deadline and Host limit, plus
   the existing malformed, sibling and different-origin negatives.
   GPU WORK/seal retain the production resampled global RAM policy; the 128-MiB
   private scope covers same-thread metadata proofs and fault copies only.
   Account ordinary fixture containers with a conservative 64-MiB reservation,
   and require the complete fixture's global Host ownership to return to its
   entry value. Do not mislabel a thread-local counter as a cross-thread quota.
2. Add a constant-work same-archive proof in PageParentReuse.hpp, retaining the
   authority receipt, semantic identity, origin, layout and container-shape checks.
   Published contents are immutable; identity does not authorize a modified copy.
   Different archives retain the existing bounded full relation check. Do not
   raise the metadata scan cap, remove validation or allocate per-facet tables.
3. Run actual consecutive strokes on the original 8461756-facet painted asset,
   supporting cumulative 32k/65k/120k thresholds; prioritize the 120k end-to-end
   case after the native 65537 proof. For each qualified fill record
   actual reuse/skipped-parent frame evidence, Page reads/uploads, preparation,
   sealed-to-commit wall time and first checked-ready time. Account separately
   for commit-to-ready and ready-to-first-capture Page work so a late broad
   replay cannot hide outside the commit interval. An enabled switch alone
   cannot pass. Repaint after the controlled comparison, require the current
   Page revision to advance, then verify another real fill and its Undo/Redo.
4. Compare the same source/input/view with reuse disabled/enabled, retaining full
   Page, Undo/Redo and rendered color/depth evidence. Model and depth scopes must
   be explicit; dynamic UI pixels cannot be called equal without verification.
   Prepare both sides symmetrically and require lower Page read/upload work,
   native commit duration and checked-ready duration in this diagnostic. This
   relative check does not approve a performance baseline or measure GUI FPS.
5. Run applicable component and fast gate checks. Full acceptance remains deferred
   by the user; performance baselines, budgets, cancellation and fallback stay
   unchanged. Report any unqualified checkpoint/different-archive path explicitly.

All implementation is confined to existing test hooks/modules. If the same-owner
proof does not cover the actual slow frames, diagnose the missing guard before
expanding to a separately bounded cross-checkpoint certificate. Do not silently
admit a common-origin sibling or use a manifest count/hash as a content proof.
