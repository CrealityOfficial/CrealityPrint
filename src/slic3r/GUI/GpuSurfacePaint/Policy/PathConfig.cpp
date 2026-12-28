#include "PathConfig.hpp"

// Implements stable diagnostic names and compile-time resolver invariants.
// Runtime backend execution belongs to GpuPaintPhase0/GpuPaintStrokePipeline;
// this translation unit must remain free of GUI and OpenGL dependencies.

namespace Slic3r::GUI {

const char* gpu_paint_precision_mode_name(PrecisionMode value)
{
    switch (value) {
    case PrecisionMode::Legacy:  return "legacy";
    case PrecisionMode::Exact: return "exact";
    default:                     return "unknown";
    }
}

const char* gpu_paint_domain_backend_name(DomainBackend value)
{
    switch (value) {
    case DomainBackend::LegacyExplicit:  return "legacy_explicit";
    case DomainBackend::SparseHierarchy: return "sparse_hierarchy";
    default:                             return "unknown";
    }
}

const char* gpu_paint_topology_backend_name(TopologyBackend value)
{
    switch (value) {
    case TopologyBackend::LegacyCellBfs:  return "legacy_cell_bfs";
    case TopologyBackend::FacetEdge:       return "facet_edge";
    default:                               return "unknown";
    }
}

const char* gpu_paint_coverage_backend_name(CoverageBackend value)
{
    switch (value) {
    case CoverageBackend::LegacyWeighted: return "legacy_weighted";
    case CoverageBackend::AreaCoverage:   return "area_coverage";
    default:                              return "unknown";
    }
}

const char* gpu_paint_commit_backend_name(CommitBackend value)
{
    switch (value) {
    case CommitBackend::LegacySelector: return "legacy_selector";
    case CommitBackend::StructuralStore:   return "structural_store";
    default:                            return "unknown";
    }
}

const char* gpu_paint_readback_backend_name(ReadbackBackend value)
{
    switch (value) {
    case ReadbackBackend::Synchronous: return "synchronous";
    default:                           return "unknown";
    }
}

const char* gpu_paint_render_backend_name(RenderBackend value)
{
    switch (value) {
    case RenderBackend::LegacyOverlay: return "legacy_overlay";
    case RenderBackend::SparsePreview: return "sparse_preview";
    case RenderBackend::GpuPreview: return "gpu_preview";
    default:                           return "unknown";
    }
}

const char* gpu_paint_path_fallback_reason_name(GpuPaintPathFallbackReason value)
{
    switch (value) {
    case GpuPaintPathFallbackReason::None:                      return "none";
    case GpuPaintPathFallbackReason::GpuFirstDisabled:          return "gpu_first_disabled";
    case GpuPaintPathFallbackReason::GpuStrokeDisabled:         return "gpu_stroke_disabled";
    case GpuPaintPathFallbackReason::ContractVersionMismatch:   return "contract_version_mismatch";
    case GpuPaintPathFallbackReason::InvalidLegacyCombination:  return "invalid_legacy_combination";
    case GpuPaintPathFallbackReason::InvalidAuthorityCombination: return "invalid_authority_combination";
    case GpuPaintPathFallbackReason::SparseAdmissionFailed:      return "sparse_admission_failed";
    default:                                                    return "unknown";
    }
}

const char* gpu_paint_stroke_support_reason_name(GpuPaintStrokeSupportReason value)
{
    switch (value) {
    case GpuPaintStrokeSupportReason::Supported: return "supported_brush_left_circle_sphere";
    case GpuPaintStrokeSupportReason::UnsupportedButton: return "unsupported_button";
    case GpuPaintStrokeSupportReason::UnsupportedModifier: return "unsupported_modifier";
    case GpuPaintStrokeSupportReason::DisabledByConfig: return "disabled_by_config";
    case GpuPaintStrokeSupportReason::GpuFirstDisplayDisabledByConfig: return "gpu_first_display_disabled_by_config";
    case GpuPaintStrokeSupportReason::GpuFirstDisplayUnsupportedGL: return "gpu_first_display_unsupported_gl";
    case GpuPaintStrokeSupportReason::GpuFirstDisplayWrongTool: return "gpu_first_display_wrong_tool";
    case GpuPaintStrokeSupportReason::GpuFirstDisplayPointerCursor: return "gpu_first_display_pointer_cursor";
    case GpuPaintStrokeSupportReason::GpuFirstDisplayWrongShader: return "gpu_first_display_wrong_shader";
    case GpuPaintStrokeSupportReason::GpuFirstDisplayMissingMeshResources: return "gpu_first_display_missing_mesh_resources";
    case GpuPaintStrokeSupportReason::GpuFirstDisplayMixedSourceFacetFallback: return "gpu_first_display_mixed_source_facet_fallback";
    case GpuPaintStrokeSupportReason::GpuFirstDisplayRendererNotReady: return "gpu_first_display_renderer_not_ready";
    case GpuPaintStrokeSupportReason::OverhangOnly: return "paint_on_overhangs_only";
    case GpuPaintStrokeSupportReason::ClippingPlaneActive: return "clipping_plane_active";
    case GpuPaintStrokeSupportReason::PipelineUnavailable: return "pipeline_unavailable";
    case GpuPaintStrokeSupportReason::MeshNotReady: return "mesh_not_ready";
    case GpuPaintStrokeSupportReason::Unknown:
    default:
        return "unknown";
    }
}
namespace {
constexpr GpuPaintResolvedPath kDefaultPath = resolve_gpu_paint_path(GpuPaintPathConfig {}, true, true);
static_assert(kDefaultPath.precision == PrecisionMode::Legacy && kDefaultPath.gpu_preview_enabled && !kDefaultPath.downgraded);

constexpr GpuPaintResolvedPath kAuthorityPath = resolve_gpu_paint_path(gpu_paint_authority_path_config(), true, true);
static_assert(kAuthorityPath.precision == PrecisionMode::Exact && kAuthorityPath.gpu_preview_enabled &&
              !kAuthorityPath.downgraded && kAuthorityPath.commit == CommitBackend::StructuralStore);

constexpr GpuPaintPathConfig invalid_sparse_request()
{
    GpuPaintPathConfig config;
    config.domain = DomainBackend::SparseHierarchy;
    return config;
}
constexpr GpuPaintResolvedPath kInvalidSparsePath = resolve_gpu_paint_path(invalid_sparse_request(), true, true);
static_assert(kInvalidSparsePath.precision == PrecisionMode::Legacy && kInvalidSparsePath.downgraded &&
              kInvalidSparsePath.fallback_reason == GpuPaintPathFallbackReason::InvalidLegacyCombination);
static_assert(!resolve_gpu_paint_path(GpuPaintPathConfig {}, false, true).gpu_preview_enabled);
} // namespace

} // namespace Slic3r::GUI
