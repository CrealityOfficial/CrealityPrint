# Surface Paint Core Boundary

This directory owns the CPU/GPU-independent surface-paint model described by the redesign documents. Its versioned sparse hierarchy, structural transactions, compatibility Store, coverage contracts, compatibility materialization, and project-obligation core are implemented without a GUI or GL dependency.

## Ownership

Core modules own stable logical identifiers, sparse hierarchy topology, categorical paint state, deterministic coverage contracts, canonical snapshots, bounded structural history, compatibility materialization plans, and save/slice admission identities. These types remain meaningful without a window, Gizmo, renderer, or OpenGL context.

Production GPU strokes publish through the GUI runtime's Canonical Page receipt owner. This core provides exact logical snapshots, CPU structural history and compatibility/consumer projections through `SurfacePaintSparseStructuralStore`. `SurfacePaintStore` remains necessary for legacy annotation normalization and domain preflight; `TriangleSelector` and serialized annotations remain compatibility and persistence consumers. Physical GPU page slots, generations, fences and allocator state never enter these core logical values.

## Dependency Rule

Code in this directory may depend on `libslic3r` geometry and standard CPU utilities. It must not depend on:

- `slic3r/GUI`, Gizmo classes, wxWidgets, or application singletons;
- OpenGL types, buffer names, shader bindings, fences, or render-thread lifetime;
- physical GPU page slots as part of a persistent logical key;
- transient stroke/session objects or UI event ordering.

The GUI runtime may consume versioned core interfaces. The core layer must never include or call back into `GUI/GpuSurfacePaint`.

## Documentation Contract For New Modules

Every public header must state:

- the state it owns and the state it only observes;
- logical-key and revision lifetime rules;
- input/output units and coordinate spaces;
- deterministic failure, budget, and fallback behavior;
- serialization or CPU/GPU layout versioning requirements;
- thread-safety and mutation rules;
- explicit non-goals.

Placeholder classes must not be added merely to populate this directory. The first implementation file should arrive with its owning work package, tests, and a versioned behavioral contract.

## Retired Journal modules (2026-09-29)

`SurfacePaintJournal.*`, `SurfacePaintHierarchyJournalV2.*` and `SurfacePaintStoreJournal.cpp` moved to `src/slic3r/GUI/GpuSurfacePaint/depreciated/` and were removed from this directory's `sources.cmake`. The old GUI `CommitCoordinator` and `RootOverlay` had no remaining producer and were archived with them. `SurfacePaintStore::apply_journal`, its retired results, the unused snapshot publisher, and the unused Journal allocation category were removed from active declarations. Historical partial declarations are retained in `depreciated/CoreJournalIntegration.ipp`; none of those files are build inputs.

`SurfacePaintHierarchyTransaction`, `SurfacePaintSparseStructuralStore`, immutable validation receipts and bounded CPU structural history remain active. They are used by exact Page projections, CPU compatibility, persistence and history admission; they are not the retired GPU mutation-log backend.

Full diagnostic identity verification remains available through `CREALITY_PAINT_FULL_STORE_VERIFY`. The old `CREALITY_PAINT_FULL_JOURNAL_VERIFY` spelling is accepted only as a fallback environment-variable alias; it cannot enable journal production or replay. The default remains disabled.

See [runtime evidence and retirement audit](../../../doc/bugfixes/gpu-paint-core-journal-retirement-2026-09-29.md). Source-only checks were performed; no build or test execution was started by the agent.
