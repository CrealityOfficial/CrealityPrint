# CPU Page test session lifecycle

User-authorized test implementation, 2026-11-05. The existing Page-authoritative,
C++ on-demand selection and GPU commit/render design remains the basis.

- [ ] Reproduce exit/reentry losing the opt-in on the existing executable.
- [ ] Add explicit `persistent_session` to CPU Page arm only. Preserve ordinary
  arm/disarm semantics and the production default. Store bounded configuration
  separately from Experiment resources; do not retain old mesh/Page owners.
- [ ] Keep routing guards enabled while detached. Recreate query objects through
  existing GL-thread hooks, and expose attachment/release/error evidence. Failed
  recreation must report rejection, never silently start a full selector.
- [ ] Run actual GUI regression: arm before first entry, change tools repeatedly,
  exit/reenter, change Page through brush and history, then hover and fill using
  current data. Check resource release, Page identity, deferred selectors, and
  absence of exact-selector preparation/paused queues.
- [ ] Run appropriate host checks and `run_gate.ps1 -Profile fast`. Full acceptance
  remains incomplete: the user deferred the long full gate in this session.
- [ ] Start a separately owned, physically interactive manual instance using a
  project copy; retain it for the user without automatic close or ongoing polling.

All implementation stays under tests/gpu_surface_paint/page_hover and uses the
existing compile-time test hooks. Cancellation, capability checks, source-version
checks, hard memory accounting and explicit CPU fallback/disarm remain intact.
Preserved configuration contains settings only, not a selected region or source.
