# Cross-platform GPU painting

The production implementation selects OpenGL compute on Windows/Linux and Metal
compute on macOS. Painting, Page publication, undo/redo, compatibility
materialization and 3MF persistence continue through the existing shared code.
This document describes the implementation and verification procedure; it does
not certify platform acceptance.

| Platform | GPU requirements | Fallback |
| --- | --- | --- |
| Windows | Hardware OpenGL 4.3 plus existing SSBO/TBO/workgroup limits | Existing CPU painting |
| Linux | Hardware OpenGL 4.3 plus existing limits; native test also needs EGL | Existing CPU painting |
| macOS | macOS 15+, SDK 15+/Xcode 16+, Metal with MSL 3.2, accelerated OpenGL core context | Existing CPU painting if capability or kernel compilation fails |

macOS uses MSL 3.2 because the production kernels contain noncollective device
memory fences in divergent branches. Substituting a threadgroup barrier can
deadlock; the generated kernels preserve the device fence. See
[Apple's MSL 3.2 availability](https://developer.apple.com/documentation/metal/mtllanguageversion/version3_2)
and the pinned
[SPIRV-Cross fence translation](https://github.com/KhronosGroup/SPIRV-Cross/blob/300681bbcb8365a8d1eacdacdbdd0249bbf1d6b1/spirv_msl.cpp#L10506).
Building against an older SDK remains a CPU-only configuration for painting.

## Implementation boundaries

- `Compute/ComputeBackend.hpp` is local to painting. Windows/Linux delegate to
  existing GL entry points; the application's global GL dispatch table is intact.
- `Compute/ComputeMetal.mm` uses real Metal command buffers, compute pipelines,
  direct/indirect dispatch and completion fences. Kernels are generated from the
  same production GLSL sources, including the diagnostic ABI variant. Fast math
  is disabled. This preserves the algorithm but still requires device parity tests.
- Metal shared buffers and GL display mirrors are separate allocations. The
  physical admission ledger charges both (including Metal row-alignment padding),
  charges upload staging, and retains
  in-flight charges through completion even after cancellation/deletion. Shared
  Metal allocations also enter the existing host ledger. Admission failure
  preserves the previous buffer; failed private candidates are not published.
- Normal working results reach GL only after their completion fence. The existing
  cold archive-directory display API (working modes 12/13) has no outer completion
  poll, so its first GL handoff may wait for that setup command. Explicit legacy
  buffer readback may also wait. Large cold-cache latency needs macOS measurement.
- The Apple core context uses declaration adaptation for the existing render
  shaders, core-compatible GUI state restoration and dashed cursor geometry.
  Rendering math, depth rules and serialized paint formats are unchanged.
- GL timer queries do not measure Metal compute. The Metal path uses the existing
  conservative untimed work schedule; native timings cannot certify GUI FPS.

## Jenkins / local execution

First provision the normal application dependencies and configure a build cache
using this repository's existing platform build instructions. Do not share that
cache between jobs or platforms. Keep the working tree and shader resources
immutable for the duration of verification.

From the repository root on Linux/macOS:

```sh
python3 tests/gpu_surface_paint/run_cross_platform.py \
  --build-dir build_Release --output out/gpu-paint-cross-platform/run-001
```

The driver enables `SLIC3R_BUILD_GPU_PAINT_TESTS`, builds the portable
`gpu_paint_application` and `gpu_paint_compute_backend_tests` targets, then runs
the native test serially. Each output directory must be new. Use `--build-only`
on a compile-only worker; that report says `build_passed`, not `native_passed`.

`Jenkinsfile.gpu-paint-cross-platform` supplies worker/build-directory parameters,
serial job execution, build logs, JSON provenance and JUnit artifacts. Create a
Linux job and a macOS job using dedicated workers. `disableConcurrentBuilds`
serializes a job, not every job on a machine: reserve the GPU worker for one GPU
test at a time and close applications manually before running. The harness never
terminates unrelated processes or changes installed application configuration.

Linux native execution requires a driver-backed EGL/OpenGL display and access to
the GPU. Software renderers are rejected. macOS needs an available logged-in
desktop capable of creating an accelerated CGL context and a compatible Metal
device. A missing context, unsupported OS or shader compilation failure fails
the native test; it is not converted into a successful CPU run.

Equivalent native command after building:

```sh
ctest --test-dir build_Release -C Release -R '^gpu_paint_compute_backend$' \
  -j 1 --no-tests=error --output-on-failure
```

The test checks production working ABI/control layouts, exact state-filtered
fill, direct/indirect dispatch, READY/FAILED publication, archive-only directory
dispatch, immediate CPU display patch, GL consumer bytes and five production
core render programs. Metal additionally checks hard host-budget rejection and
last-good buffer retention and actual context-destruction lease cleanup. These assertions do not exercise complete GUI
history, save/reload, application exit or performance acceptance.

## Generated kernel maintenance

Normal builds need no shader translator or network access. CMake verifies the
checked-in source/generator/generated-header SHA256 binding on every GUI build.
Stale generated code fails the build. After intentionally changing a kernel:

```sh
python3 tools/gpu_surface_paint/generate_metal.py \
  --glslang /path/to/glslang --spirv-cross /path/to/spirv-cross
python3 tools/gpu_surface_paint/generate_metal.py --check
python3 tests/gpu_surface_paint/test_metal_kernel_binding.py
```

Use glslang **16.6.0** and SPIRV-Cross commit
**300681bbcb8365a8d1eacdacdbdd0249bbf1d6b1**. Commit both generated files together
with the GLSL/generator changes. Changing the kernel requires fresh hardware
regression; a successful hash check alone proves no GPU behavior.

## Acceptance

The existing acceptance entry remains:

```powershell
./tests/gpu_surface_paint/run_gate.ps1 -BuildDirectory <configured-build> `
  -Profile full -OutputDirectory <fresh-workspace-out-directory>
```

That full GUI automation currently targets Windows. Its budgets, exact output,
history, persistence, lifecycle and performance requirements remain in force.
The cross-platform driver always records `acceptance_complete=false`. Linux/macOS
compilation, native parity and corresponding GUI/history/save/exit/performance
evidence must be collected on those systems before cross-platform completion can
be claimed. A Windows full report cannot certify the Metal implementation.
