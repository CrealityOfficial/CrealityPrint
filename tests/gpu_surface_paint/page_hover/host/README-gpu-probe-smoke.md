# Actual Probe stage regression

`test_cpu_page_gpu_probe_complete.cpp` exercises the real `CpuPageGpuProbe`
and real host-memory implementation in its own hidden WGL default framebuffer:
RGBA8 linear UNORM, D24S8, double buffered, four samples, 32 by 32 pixels.
Unsupported formats fail explicitly. It uses the actual resident shader and
the same production test program helper with TF configured at initial link.
One synthetic source triangle and one independently supplied reference line
exercise both actual draw TF captures, both source exports, and all four
before/after sample stages. The synthetic identity and reference binary do not
claim a current Page, model import, independent selector, GUI timing, or visual
correctness. This executable is a diagnostic stage regression, not acceptance.

From the repository root, compile into a fresh directory (CPU only):

```powershell
cmd /d /c tests\gpu_surface_paint\page_hover\host\build_cpu_page_gpu_probe_complete.cmd out\probe-smoke-build-fresh
```

The second shader argument is the exact vertex shader extracted from
`CpuPageReferenceRaster.hpp`. The closed regression retains that source as
`out/tf-reflection-repro/reference.vs`, SHA256
`2ca57902eb21dd53d9923044edcc63cc13b0a22868a677c34ede46692a6c42f6`.
Keep source/executable/shader hashes before and after every GPU run. Run GPU
tests serially, with no other test-owned GUI process active, retaining the
existing user's applications. On a supported desktop, with a fresh absolute
output directory:

```powershell
& .\out\probe-smoke-build-fresh\smoke.exe tests/gpu_surface_paint/page_hover/resident_contour.vs out/tf-reflection-repro/reference.vs E:/C3DSlicer_release/C3DSlicer/out/probe-smoke-run-fresh
```

Require exit zero; `smoke.json` and nested `probe` must both report `complete`;
both draws and all four stages must exist; final GL error, host used bytes,
pending retirement bytes/objects must be zero; transient deletion must be true.
Preserve all files even on failure. The probe keeps the existing 32 MiB added
GPU and 16 MiB joint CPU reservations. No geometry is rendered into substitute
multisample textures; the probe copies samples from the actual default FBO.

The 2026-11-04 regression is preserved under:

- `out/probe-complete-smoke-red-01/{stdout.json,run-binding.json}`: old probe
  fails `probe actual DrawEdge count/binding mismatch` although binding 2/5/6
  indexed size is zero and actual storage is 32/36/12 bytes; cleanup closes.
- `out/probe-complete-smoke-green-01/{stdout.json,run-binding.json}`: fixed
  probe completes all stages, GPU peak 81,944 bytes, clean GL/host/retirement.
- `out/tf-binding-repro-v3/{raw-binding.json,run-binding.json}` independently
  records indexed and actual-storage queries. Its resize case demonstrates
  that a positive indexed size does not prove a `glBindBufferRange` call.
  Its attempted zero-store row still reports 68 bytes, so hardware zero-storage
  behavior is not claimed; the pure CPU negative fixture rejects zero storage.

This retained C++ source is byte-identical to the GREEN witness's
`out/probe-complete-smoke-v2/main.cpp`. The v1 and v2 sources/executables and
their bindings remain separate. Original-model `--gpu-evidence` GUI runs remain
the production-path regression. Full acceptance still requires the current
`run_gate.ps1` full report with `acceptance_complete: true`.
