# Page-native GPU hover prototype plan and scope

Authorized scope: implement and verify an isolated test prototype under
`tests/gpu_surface_paint`; preserve all existing user changes and production paths.

- [x] Real hardware context, standalone Python diagnostic entry point and GLSL query.
- [x] Page seed lookup, exact neighbor traversal, bounded GPU frontier and contour output.
- [x] Independent integer CPU oracle, coarse/fine boundaries, disconnected/occluded
  components, reversed half-edges, clipping and depth-16 seeds.
- [x] Offscreen GPU picking and direct boundary drawing with numerical/pixel checks.
- [x] Missing/stale/overflow/cancellation/alias/pre-publication-error rejection with
  retained previous output bytes checked.
- [x] Existing production Brush Page export and production Height8 + Capsule fixture.
- [x] Production-fixture test execution (Brush, Height8 band, Capsule, background).
- [ ] Full acceptance entry point; outcome is recorded in the external gate report.
- [ ] Original large-model hover replay and bounded Page streaming (not implemented;
  no large-model or production GUI acceptance claim).

Implementation adjustment: the test driver is dependency-free Windows Python
ctypes/WGL rather than a new C++ executable, allowing isolated kernel iterations.
The existing C++ native test is only extended by opt-in fixture-export hooks.
The accepted production regression catalog and application source are unchanged.

Independent review identified depth-16 seed quantization, peak accounting,
pre-publication GL checks and physical Page alias identity. Regression cases were
added for each. Details, commands and evidence boundaries are in README.md.
