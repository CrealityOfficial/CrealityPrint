# Production-resource hover validation

Spec: user-approved four-stage proposal in the conversation, 2026-10-30.
Asset: test-840M-model-large-area-paint-new-save-8.3mf, 163589588 bytes,
SHA256 3393bf8896dce45551634a3e63a2d16e88e1a3ee05567a3856054145e3c2af5e.

1. Borrow production mesh buffers and immutable Page residency in an owned GUI;
   do not prepare a second mesh, complete selector, or model-sized leaf graph.
2. Execute the production GLSL leaf lookup; compare renderer and query seed
   behavior including ties, depth, generation checks and missing residency.
3. Exercise bounded Page demand, eviction and resumption. Missing pages are
   Pending, never a completed boundary. Logical visited identities survive reuse.
4. Route real canvas motion through the experimental query and draw output in
   the real painter frame. Verify cancellation, leave/tool/camera/value changes,
   retained painting, and actual visible contour pixels.

Implementation stays primarily here. Minimal opt-in hooks may be added to the
application; the default route and click-to-fill remain unchanged. No commits,
asset edits, user profile edits, baseline approvals or assertion reductions.

Ruling: continue in the user's named existing feature checkout and test directory;
the previous prototype is untracked and the build is already configured here.
Preserve unrelated modifications instead of relocating or resetting them.

Pre-flight: resource borrowing and Page demand share one GL-thread owner; neither
may retain raw views across publication. Lookup and traversal must share child
orientation and precision. Mouse publication is conditional on the original
immutable value and latest request. Existing small independent CPU oracles stay.

Evidence: fresh stage reports bind asset, source, executable and shader hashes.
Stage reports remain acceptance_complete=false. Final certification requires
run_gate.ps1 full with acceptance_complete=true. Known prior MSAA visibility
failure is not waived. GPU and GUI executions are serial, owned processes only.

Progress is recorded in out/page-hover-production-progress.md.

User steering 2026-10-30: do not run the final full gate in this task. Continue
the four focused validations and report their actual scope, with
acceptance_complete=false. Do not seek the missing A4 asset again.

Focused outcome: implementation and regressions added for all four areas.
Large-model positive contour still fails its 60-second bound. Residency,
streaming correctness, leaf-rule equivalence and failure cleanup have evidence;
Ready contour and downstream tool/camera/clip/history/reentry success remain
unverified. See README focused result and final-source reports; no full claim.
