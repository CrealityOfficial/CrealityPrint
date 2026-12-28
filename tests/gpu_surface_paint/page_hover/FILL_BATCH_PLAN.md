# Frozen multi-seed Page fill regression

2026-11-05: the manual queue 12 sealed two samples about 0.396 mm apart.
CpuPageFillQuery rejected anything except one sample; production Fill accepts
all sealed seeds and computes their region union. No selector materialization or
Host rejection caused this failure. Evidence: out/manual-fill-pause-20261105-01.

The test route now borrows the complete sealed input in one worker. One PageSource,
one existing 128 MiB scope and one existing 30-second preparation deadline cover
all seeds. Source cache, temporary components, merged keys and transferred region
share that quota. Same-component jitter is skipped after physical/canonical
coverage proof; target-colored seeds are no-ops. Other components are combined
without duplicate cells. Only the complete region is returned to the unchanged
production queue, preserving one publication and one Undo entry. Worker aliases
to the queue input are released on GUI after join. Cancellation, source/history
checks, low-memory protection and CPU fallback remain intact.

The Page fill observation now reports input_samples, queries, covered_seeds and
noop_seeds. selected counts unique cells that actually need a target change;
an all-target gesture therefore reports zero and follows production no_change.

Validation:

- Old executable actual GUI regression: cpu-page-fill-batch-red-20261105-01,
  sealed samples=2, rejected frozen intent unavailable, paused queue.
- CPU helper: 17 cases covering union, jitter, mixed/complete no-op, predicates,
  canonical/quantization rules, cancellation/version changes, quotas and release.
- GUI driver cpu_page_fill_batch_gui.py: original 8,461,756-facet project; real
  held-button micro-drag; two separate painted islands; full-cell union and whole
  Page comparison against independent single fills; real no-op and Undo/Redo.
- Existing lifecycle GUI must still pass; the fast gate remains feedback only.
  Full acceptance remains deferred by the user and cannot be claimed.

Implementation stays in the test directory behind the existing opt-in hooks.
The standard production Fill capture, publication, history and fallback are not
changed. Missing evidence or failed checks stay explicit in the reports.
