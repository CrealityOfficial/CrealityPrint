#ifndef slic3r_GUI_GpuPaintPathConfig_hpp_
#define slic3r_GUI_GpuPaintPathConfig_hpp_

// Module contract:
// This context-free module is the single authority for selecting a coherent GPU
// surface-paint backend bundle. It owns no runtime state and performs no OpenGL
// work. Callers may mutate GpuPaintPathConfig between strokes, but must resolve
// and copy GpuPaintResolvedPath exactly once at stroke start. Illegal or unknown
// combinations are never composed implicitly; they produce a versioned Legacy
// downgrade with a diagnostic reason.

#include <cstdint>
#include "HierarchyRollout.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintAnnotationTarget.hpp"

namespace Slic3r::GUI {

// Version of the behavioral contract shared by path selection, stroke snapshots,
// diagnostics, and future persisted GPU-paint metadata. Bump this value whenever
// backend semantics change in a way that makes two snapshots incomparable.
inline constexpr uint32_t kGpuPaintContractVersion = 5;

// Backend labels describe coherent CPU, GPU-preview, and hierarchy-authority
// paths, not independent toggles.
enum class PrecisionMode : uint8_t { Legacy = 0, Exact };
enum class DomainBackend : uint8_t { LegacyExplicit = 0, SparseHierarchy };
enum class TopologyBackend : uint8_t { LegacyCellBfs = 0, FacetEdge };
enum class CoverageBackend : uint8_t { LegacyWeighted = 0, AreaCoverage };
enum class CommitBackend : uint8_t { LegacySelector = 0, StructuralStore };
enum class ReadbackBackend : uint8_t { Synchronous = 0 };
enum class RenderBackend : uint8_t {
    LegacyOverlay = 0,
    SparsePreview,
    // GPU coverage over the explicit legacy domain. It uses the dedicated
    // paint shader but never enters the persistent hierarchy renderer.
    GpuPreview
};

// Explains why the requested path could not be used. Kill-switch reasons disable
// GPU preview; contract and combination errors explicitly downgrade to Legacy.
enum class GpuPaintPathFallbackReason : uint8_t {
    None = 0,
    GpuFirstDisabled,
    GpuStrokeDisabled,
    ContractVersionMismatch,
    InvalidLegacyCombination,
    InvalidAuthorityCombination,
    SparseAdmissionFailed
};

// Explains why the gizmo cannot start or continue a GPU paint stroke. This is
// GPU-paint policy state rather than a GLGizmoPainterBase implementation detail,
// so it is kept with the other stable diagnostic enums for the path contract.
enum class GpuPaintStrokeSupportReason : uint8_t {
    Unknown = 0,
    Supported,
    UnsupportedButton,
    UnsupportedModifier,
    DisabledByConfig,
    GpuFirstDisplayDisabledByConfig,
    GpuFirstDisplayUnsupportedGL,
    GpuFirstDisplayWrongTool,
    GpuFirstDisplayPointerCursor,
    GpuFirstDisplayWrongShader,
    GpuFirstDisplayMissingMeshResources,
    GpuFirstDisplayMixedSourceFacetFallback,
    GpuFirstDisplayRendererNotReady,
    OverhangOnly,
    ClippingPlaneActive,
    PipelineUnavailable,
    MeshNotReady
};
// Mutable application-level request. Defaults intentionally describe the current
// production behavior so merely introducing this object cannot enable new code.
struct GpuPaintPathConfig {
    PrecisionMode   precision = PrecisionMode::Legacy;
    DomainBackend   domain = DomainBackend::LegacyExplicit;
    TopologyBackend topology = TopologyBackend::LegacyCellBfs;
    CoverageBackend coverage = CoverageBackend::LegacyWeighted;
    CommitBackend   commit = CommitBackend::LegacySelector;
    ReadbackBackend readback = ReadbackBackend::Synchronous;
    RenderBackend   render = RenderBackend::LegacyOverlay;
    GpuPaintHierarchyRolloutStage rollout_stage = GpuPaintHierarchyRolloutStage::Disabled;
    uint32_t        contract_version = kGpuPaintContractVersion;
    SurfacePaintAnnotationTarget annotation_target = SurfacePaintAnnotationTarget::MmuSegmentation;
};

// Immutable value selected at stroke start. A copy is stored in the stroke
// session, preventing configuration changes from mixing backends mid-stroke.
struct GpuPaintResolvedPath {
    PrecisionMode   precision = PrecisionMode::Legacy;
    DomainBackend   domain = DomainBackend::LegacyExplicit;
    TopologyBackend topology = TopologyBackend::LegacyCellBfs;
    CoverageBackend coverage = CoverageBackend::LegacyWeighted;
    CommitBackend   commit = CommitBackend::LegacySelector;
    ReadbackBackend readback = ReadbackBackend::Synchronous;
    RenderBackend   render = RenderBackend::LegacyOverlay;
    GpuPaintHierarchyRolloutStage rollout_stage = GpuPaintHierarchyRolloutStage::Disabled;
    uint32_t        contract_version = kGpuPaintContractVersion;
    SurfacePaintAnnotationTarget annotation_target = SurfacePaintAnnotationTarget::MmuSegmentation;
    bool            gpu_preview_enabled = false;
    bool            downgraded = false;
    GpuPaintPathFallbackReason fallback_reason = GpuPaintPathFallbackReason::None;
};

// Returns the inert Legacy record used as the downgrade base. Preview enablement
// is intentionally false until resolve_gpu_paint_path() applies both kill switches.
constexpr GpuPaintResolvedPath gpu_paint_legacy_resolved_path()
{
    return {};
}

// GPU work publishes only through the exact structural Store. Scope and GL
// capability checks run before this bundle is frozen into the session.
constexpr GpuPaintPathConfig gpu_paint_authority_path_config()
{
    GpuPaintPathConfig config;
    config.rollout_stage = GpuPaintHierarchyRolloutStage::HierarchyAuthority;
    config.precision = PrecisionMode::Exact;
    config.domain = DomainBackend::SparseHierarchy;
    config.topology = TopologyBackend::FacetEdge;
    config.coverage = CoverageBackend::AreaCoverage;
    config.commit = CommitBackend::StructuralStore;
    config.render = RenderBackend::SparsePreview;
    return config;
}

// Generic painter tools use GPU coverage for preview while TriangleSelector
// remains the commit authority. This bundle cannot publish sparse hierarchy state.
constexpr GpuPaintPathConfig gpu_paint_preview_path_config()
{
    GpuPaintPathConfig config;
    config.render = RenderBackend::GpuPreview;
    return config;
}

constexpr bool gpu_paint_resolved_path_is_legal(const GpuPaintResolvedPath& path)
{
    const bool cpu =
        path.rollout_stage == GpuPaintHierarchyRolloutStage::Disabled &&
        path.precision == PrecisionMode::Legacy &&
        path.domain == DomainBackend::LegacyExplicit &&
        path.topology == TopologyBackend::LegacyCellBfs &&
        path.coverage == CoverageBackend::LegacyWeighted &&
        path.commit == CommitBackend::LegacySelector &&
        path.render == RenderBackend::LegacyOverlay;
    const bool authority =
        path.rollout_stage == GpuPaintHierarchyRolloutStage::HierarchyAuthority &&
        path.precision == PrecisionMode::Exact &&
        path.domain == DomainBackend::SparseHierarchy &&
        path.topology == TopologyBackend::FacetEdge &&
        path.coverage == CoverageBackend::AreaCoverage &&
        path.commit == CommitBackend::StructuralStore &&
        path.render == RenderBackend::SparsePreview;
    const bool preview =
        path.rollout_stage == GpuPaintHierarchyRolloutStage::Disabled &&
        path.precision == PrecisionMode::Legacy &&
        path.domain == DomainBackend::LegacyExplicit &&
        path.topology == TopologyBackend::LegacyCellBfs &&
        path.coverage == CoverageBackend::LegacyWeighted &&
        path.commit == CommitBackend::LegacySelector &&
        path.render == RenderBackend::GpuPreview;
    return path.contract_version == kGpuPaintContractVersion &&
        surface_paint_annotation_target_valid(path.annotation_target) &&
        path.readback == ReadbackBackend::Synchronous && (cpu || authority || preview);
}

// Resolves one immutable stroke path. The two booleans are product-level kill
// switches and take precedence over requested backends. The function is pure,
// deterministic, thread-safe, and allocation-free. Its result always contains
// either a legal executable bundle or a disabled Legacy bundle with an explicit
// fallback reason; callers must not reconstruct or modify the returned fields.
constexpr GpuPaintResolvedPath resolve_gpu_paint_path(
    const GpuPaintPathConfig& requested,
    bool                      gpu_first_enabled,
    bool                      gpu_stroke_enabled)
{
    GpuPaintResolvedPath resolved;
    resolved.precision = requested.precision;
    resolved.domain = requested.domain;
    resolved.topology = requested.topology;
    resolved.coverage = requested.coverage;
    resolved.commit = requested.commit;
    resolved.readback = requested.readback;
    resolved.render = requested.render;
    resolved.rollout_stage = requested.rollout_stage;
    resolved.contract_version = requested.contract_version;
    resolved.annotation_target = requested.annotation_target;
    resolved.gpu_preview_enabled = true;

    if (!gpu_first_enabled) {
        resolved = gpu_paint_legacy_resolved_path();
        resolved.annotation_target = requested.annotation_target;
        resolved.fallback_reason = GpuPaintPathFallbackReason::GpuFirstDisabled;
        return resolved;
    }
    if (!gpu_stroke_enabled) {
        resolved = gpu_paint_legacy_resolved_path();
        resolved.annotation_target = requested.annotation_target;
        resolved.fallback_reason = GpuPaintPathFallbackReason::GpuStrokeDisabled;
        return resolved;
    }
    if (requested.contract_version != kGpuPaintContractVersion) {
        resolved = gpu_paint_legacy_resolved_path();
        resolved.annotation_target = requested.annotation_target;
        resolved.gpu_preview_enabled = true;
        resolved.downgraded = true;
        resolved.fallback_reason = GpuPaintPathFallbackReason::ContractVersionMismatch;
        return resolved;
    }
    if (gpu_paint_resolved_path_is_legal(resolved))
        return resolved;

    resolved = gpu_paint_legacy_resolved_path();
    resolved.annotation_target = requested.annotation_target;
    resolved.gpu_preview_enabled = true;
    resolved.downgraded = true;
    resolved.fallback_reason = requested.rollout_stage == GpuPaintHierarchyRolloutStage::Disabled ?
        GpuPaintPathFallbackReason::InvalidLegacyCombination :
        GpuPaintPathFallbackReason::InvalidAuthorityCombination;
    return resolved;
}

// Applies the whole-volume sparse resource gate after the context-specific GL
// admission result is known. An unavailable hierarchy volume is replaced by one
// complete Legacy bundle; individual samples must never mix sparse and Legacy
// domain state. This pure helper owns no resources and is safe on any thread.
constexpr GpuPaintResolvedPath apply_gpu_paint_sparse_admission(
    const GpuPaintResolvedPath& resolved,
    bool                        sparse_volume_available)
{
    const bool needs_sparse_volume =
        resolved.domain == DomainBackend::SparseHierarchy ||
        resolved.render == RenderBackend::SparsePreview;
    if (!needs_sparse_volume || sparse_volume_available)
        return resolved;

    GpuPaintResolvedPath fallback = gpu_paint_legacy_resolved_path();
    fallback.annotation_target = resolved.annotation_target;
    fallback.gpu_preview_enabled = resolved.gpu_preview_enabled;
    fallback.downgraded = true;
    fallback.fallback_reason = GpuPaintPathFallbackReason::SparseAdmissionFailed;
    return fallback;
}

constexpr bool gpu_paint_path_uses_page_authority(const GpuPaintResolvedPath& path)
{
    return path.rollout_stage == GpuPaintHierarchyRolloutStage::HierarchyAuthority &&
        path.commit == CommitBackend::StructuralStore;
}

// Page working owns a different physical ABI from the optional P3 Shadow pool.
// Neither layout may qualify the other's admission, even during a mode change.
constexpr GpuPaintResolvedPath apply_gpu_paint_stroke_resource_admission(
    const GpuPaintResolvedPath& resolved,
    bool legacy_sparse_available,
    bool page_resources_available)
{
    return apply_gpu_paint_sparse_admission(resolved,
        gpu_paint_path_uses_page_authority(resolved) ?
            page_resources_available : legacy_sparse_available);
}

// Stable lowercase diagnostic names. They are intended for logs and snapshots;
// they are not localized UI strings and do not transfer state ownership.
const char* gpu_paint_precision_mode_name(PrecisionMode value);
const char* gpu_paint_domain_backend_name(DomainBackend value);
const char* gpu_paint_topology_backend_name(TopologyBackend value);
const char* gpu_paint_coverage_backend_name(CoverageBackend value);
const char* gpu_paint_commit_backend_name(CommitBackend value);
const char* gpu_paint_readback_backend_name(ReadbackBackend value);
const char* gpu_paint_render_backend_name(RenderBackend value);
const char* gpu_paint_path_fallback_reason_name(GpuPaintPathFallbackReason value);
const char* gpu_paint_stroke_support_reason_name(GpuPaintStrokeSupportReason value);

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintPathConfig_hpp_
