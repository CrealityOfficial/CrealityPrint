// Implements persistent overlay resource creation, state upload, visibility
// instrumentation, and drawing. Every GL call in this file assumes the GUI render
// thread has made the application context current. Failure keeps resources
// non-ready so the host can select the legacy renderer.
#include "../Compute/ComputeBackend.hpp"
#include "MeshResources.hpp"
#include "DisplayCache.hpp"
#include "../Diagnostics/MemoryDiagnostics.hpp"
#include "../Policy/MemoryBudget.hpp"
#include "../Authority/SparseHierarchyStoreBridge.hpp"
#include "PagedStoreResidency.hpp"
#include "../Archive/WorkingPageCache.hpp"
#include "../Archive/CanonicalPageSource.hpp"
#include "PendingPreviewBounds.hpp"
#include "PageRecoveryPolicy.hpp"
#include "FrameCacheDepthPolicy.hpp"
#include "CompactDisplayPreparationPolicy.hpp"
#ifdef __APPLE__
#include "MetalCompactBudget.hpp"
#endif
#include "CompactGroupDedup.hpp"
#include "CompactDisplayCompile.hpp"
#include "HeightCompactRecipePolicy.hpp"
#include "GapPreviewFormat.hpp"
#include "PageParentReuse.hpp"
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
#include "tests/gpu_surface_paint/page_hover/Hooks.hpp"
#include "tests/gpu_surface_paint/page_hover/PageParentReuse.hpp"
#endif

#include "../Geometry/DomainBuilder.hpp"
#include "../Operations/HeightRange.hpp"
#include "../Policy/HierarchyRollout.hpp"
#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/GLShader.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "libslic3r/SurfacePaint/PaintBVH.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <iomanip>
#include <limits>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

namespace Slic3r::GUI {

// Created only from an exact compact height draw; publication seals the target
// separately. Weak dependencies never retain the predecessor's raw pages.
class GpuPaintHeightCompactRecipe {
public:
    GpuPaintHeightCompactRecipe(const GpuPaintHeightRangePreview& input,
        const GpuPaintCompactDisplayValueKey& predecessor,
        const std::shared_ptr<GpuPaintRootDisplayProjection>& geometry,
        uint64_t lookup_faults)
        : m_predecessor(predecessor), m_geometry(geometry), m_lookup_faults(lookup_faults)
    {
        if (input.bands.empty() || input.bands.size() >
                (kHeightCompactRecipeBandBudgetBytes - 32u) / sizeof(input.bands[0]) ||
            !input.z_row.allFinite()) throw std::bad_alloc();
        for (const auto& band : input.bands)
            if (!std::isfinite(band[0]) || !std::isfinite(band[1]) || band[0] > band[1])
                throw std::bad_alloc();
        m_band_charge = input.bands.size() * sizeof(input.bands[0]) + 32u;
        surface_paint_host_memory().acquire(size_t(m_band_charge), SurfacePaintHostMemoryKind::Directory);
        try {
            m_preview = input;
            const uint64_t actual = m_preview.bands.capacity() * sizeof(input.bands[0]) + 32u;
            if (actual > kHeightCompactRecipeBandBudgetBytes) throw std::bad_alloc();
            if (actual > m_band_charge)
                surface_paint_host_memory().acquire(size_t(actual - m_band_charge),
                    SurfacePaintHostMemoryKind::Directory);
            else if (actual < m_band_charge)
                surface_paint_host_memory().release(size_t(m_band_charge - actual),
                    SurfacePaintHostMemoryKind::Directory);
            m_band_charge = actual;
        } catch (...) {
            surface_paint_host_memory().release(size_t(m_band_charge), SurfacePaintHostMemoryKind::Directory);
            throw;
        }
    }
    GpuPaintHeightCompactRecipe(const GpuPaintHeightCompactRecipe&) = delete;
    GpuPaintHeightCompactRecipe& operator=(const GpuPaintHeightCompactRecipe&) = delete;
    ~GpuPaintHeightCompactRecipe()
    {
        std::vector<std::array<float, 2>>().swap(m_preview.bands);
        surface_paint_host_memory().release(size_t(m_band_charge), SurfacePaintHostMemoryKind::Directory);
    }
    bool same_input(const GpuPaintHeightRangePreview& input) const noexcept
    {
        return input.stroke_id == m_preview.stroke_id && input.revision == m_preview.revision &&
            input.target_state == m_preview.target_state && input.bands.size() == m_preview.bands.size() &&
            std::memcmp(input.z_row.data(), m_preview.z_row.data(), 3u * sizeof(float)) == 0 &&
            std::memcmp(input.bands.data(), m_preview.bands.data(),
                input.bands.size() * sizeof(input.bands[0])) == 0;
    }
    uint64_t retained_bytes() const noexcept { return sizeof(*this) + 64u + m_band_charge; }
    const GpuPaintHeightRangePreview& preview() const noexcept { return m_preview; }
    const GpuPaintCompactDisplayValueKey& predecessor() const noexcept { return m_predecessor; }
    const GpuPaintCompactDisplayValueKey& target() const noexcept { return m_target; }
    std::shared_ptr<GpuPaintRootDisplayProjection> geometry() const noexcept { return m_geometry.lock(); }
    uint64_t lookup_faults() const noexcept { return m_lookup_faults; }
    bool armed() const noexcept { return m_target.valid; }
private:
    friend class GpuPaintRenderer;
    // This is the original local-coordinate predicate. Camera/model redraw
    // never derives another Z row from the new view.
    GpuPaintHeightRangePreview m_preview;
    GpuPaintCompactDisplayValueKey m_predecessor, m_target;
    std::weak_ptr<GpuPaintRootDisplayProjection> m_geometry;
    uint64_t m_lookup_faults = 0u, m_band_charge = 0u;
};

namespace {

#ifdef __APPLE__
void set_paint_repair_viewport(GLShaderProgram* shader)
{
    GLint viewport[4]{};
    ::glGetIntegerv(GL_VIEWPORT, viewport);
    shader->set_uniform("gpu_paint_viewport", std::array<float, 4>{
        float(viewport[0]), float(viewport[1]), float(viewport[2]), float(viewport[3])});
}
#endif

constexpr float kLegacyFacetOverlayOffset = 0.001f;
// Bias only rasterized depth for the source-buffer overlay. Moving vertices
// along per-facet normals splits shared edges on curved/sliver-heavy meshes.
constexpr float kFacetOverlayPolygonOffsetFactor = -1.0f;
constexpr float kFacetOverlayPolygonOffsetUnits = -1.0f;
constexpr GLuint kHeightPaintBandTextureUnit = 6;
constexpr GLuint kFacetStateTextureUnit = 7;
constexpr GLuint kDomainFacetDescTextureUnit = 8;
constexpr GLuint kDomainCellStateTextureUnit = 9;
constexpr GLuint kSourcePositionTextureUnit = 10;
constexpr GLuint kSourceFacetIndexTextureUnit = 11;
constexpr GLuint kPersistentHierarchyRootTextureUnit = 12;
constexpr GLuint kPersistentHierarchyChildTextureUnit = 13;
constexpr GLuint kPersistentHierarchySlotTextureUnit = 14;
constexpr GLuint kPersistentHierarchyCowOverrideTextureUnit = 15;
constexpr GLuint kSourceFacetNormalTextureUnit = 16;
constexpr GLuint kPersistentHierarchyCowParentOverrideTextureUnit = 17;
constexpr GLuint kCommittedActiveRootTextureUnit = 18;
constexpr GLuint kRootDisplayTextureUnit = 19;
constexpr GLuint kCompactMixedGroupTextureUnit = 20;
constexpr GLuint kCompactMixedGroupTailTextureUnit = 21;
constexpr GLuint kGapPreviewTextureUnit = 22;
constexpr uint32_t kCompactBranchBit = 0x80000000u;
// Bound the worker's private candidate while the accurate Page renderer and
// prior authority are still alive. Over-budget candidates keep the P2 path.
constexpr size_t kCompactGroupSegmentWordLimit = size_t(128u) << 20u;
constexpr size_t kCompactGroupWordLimit = 2u * kCompactGroupSegmentWordLimit;

void prepare_indexed_source_visibility(const indexed_triangle_set& mesh,
    GpuPaintIndexedSourceVisibility& index)
{
    const uint64_t started = PaintProfiling::timestamp_us();
    const bool ready = gpu_paint_build_indexed_source_visibility(mesh, index);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_source_visibility result=" << (ready ? "ready" : "full_draw_fallback")
            << " source_facets=" << mesh.indices.size() << " segments=" << index.segments.size()
            << " directory_bytes=" << index.allocated_bytes()
            << " build_us=" << PaintProfiling::timestamp_us() - started
            << " source_visibility_policy=indexed_original_ranges_v1";
    });
}

GpuPaintIndexedSourceDrawPlan indexed_source_visibility_plan(
    const GpuPaintMeshResources& src, GLShaderProgram* program,
    const Transform3d& model_view, const Transform3d& projection_matrix)
{
    if (!program || !src.indexed_source_visibility.valid() ||
        src.indexed_source_visibility.source_facets != src.source_facet_count ||
        program->get_uniform_location("gpu_paint_source_facet_base") < 0)
        return {};
    GpuPaintIndexedSourceVisibilityQuery query;
    // Match the actual float uniforms. Include the multiplication error
    // bound so CPU clipping remains conservative relative to GLSL.
    const Eigen::Matrix4d mv = model_view.matrix().cast<float>().cast<double>();
    const Eigen::Matrix4d p = projection_matrix.matrix().cast<float>().cast<double>();
    query.local_to_clip = p * mv;
    query.clip_coefficient_error = p.cwiseAbs() * mv.cwiseAbs() *
        (32. * std::numeric_limits<float>::epsilon());
    GLint cull_mode = GL_BACK, winding = GL_CCW;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_CULL_FACE_MODE, &cull_mode);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_FRONT_FACE, &winding);
    const bool perspective = p(3, 0) == 0. && p(3, 1) == 0. &&
        p(3, 2) == -1. && p(3, 3) == 0. && p(0, 3) == 0. && p(1, 3) == 0.;
    const bool orthographic = p(3, 0) == 0. && p(3, 1) == 0. &&
        p(3, 2) == 0. && p(3, 3) == 1. && p(0, 2) == 0. && p(1, 2) == 0.;
    const bool standard_projection = (perspective || orthographic) &&
        p(0, 0) > 0. && p(1, 1) > 0. && p(0, 1) == 0. && p(1, 0) == 0.;
    const Eigen::Matrix3d linear = mv.block<3, 3>(0, 0);
    const double determinant = linear.determinant();
    if (standard_projection && mv.allFinite() && std::isfinite(determinant) &&
        std::abs(determinant) > 1e-15 && ::glIsEnabled(GL_CULL_FACE) &&
        cull_mode == GL_BACK && winding == (determinant < 0. ? GL_CW : GL_CCW)) {
        const Eigen::Matrix3d inverse = linear.inverse();
        // Ill-conditioned transforms keep all facing ranges visible.
        if (inverse.allFinite() && linear.norm() * inverse.norm() < 100.) {
            query.perspective = perspective;
            if (perspective) query.local_to_camera = -inverse * mv.block<3, 1>(0, 3);
            else query.local_to_camera = inverse * Vec3d::UnitZ();
            query.allow_backface = true;
        }
    }
    return gpu_paint_plan_indexed_source_visibility(src.indexed_source_visibility, query);
}

bool opaque_compact_replacement_blend()
{
    if (::glIsEnabled(GL_BLEND) != GL_TRUE) return true;
    GLint src_rgb = 0, dst_rgb = 0, src_alpha = 0, dst_alpha = 0;
    GLint equation_rgb = 0, equation_alpha = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_BLEND_SRC_RGB, &src_rgb);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_BLEND_DST_RGB, &dst_rgb);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_BLEND_SRC_ALPHA, &src_alpha);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_BLEND_DST_ALPHA, &dst_alpha);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_BLEND_EQUATION_RGB, &equation_rgb);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_BLEND_EQUATION_ALPHA, &equation_alpha);
    const auto overwrites = [](GLint src, GLint dst) {
        return (src == GL_ONE || src == GL_SRC_ALPHA) &&
            (dst == GL_ZERO || dst == GL_ONE_MINUS_SRC_ALPHA);
    };
    return equation_rgb == GL_FUNC_ADD && equation_alpha == GL_FUNC_ADD &&
        overwrites(src_rgb, dst_rgb) && overwrites(src_alpha, dst_alpha);
}

void draw_indexed_source_ranges(const GpuPaintMeshResources& src,
    GLShaderProgram* program, const GpuPaintIndexedSourceDrawPlan& plan)
{
    if (plan.enabled) {
        for (uint32_t range_idx = 0u; range_idx < plan.range_count; ++range_idx) {
            const auto& range = plan.ranges[range_idx];
            program->set_uniform("gpu_paint_source_facet_base", int(range.first_facet));
            ::Slic3r::GUI::paint_compute::DrawElements(GL_TRIANGLES, GLsizei(range.facet_count * 3u), GL_UNSIGNED_INT,
                reinterpret_cast<const void*>(uintptr_t(range.first_facet) * 3u * sizeof(uint32_t)));
        }
    } else {
        program->set_uniform("gpu_paint_source_facet_base", 0);
        ::Slic3r::GUI::paint_compute::DrawElements(GL_TRIANGLES, src.index_count, GL_UNSIGNED_INT, nullptr);
    }
    program->set_uniform("gpu_paint_source_facet_base", 0);
    program->set_uniform("gpu_paint_compact_replacement_shade_skip", false);
}

void release_compact_mixed_projection(const GpuPaintMeshResources& src)
{
    if (src.compact_mixed_root_texture)
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &src.compact_mixed_root_texture);
    if (src.compact_mixed_group_texture)
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &src.compact_mixed_group_texture);
    if (src.compact_mixed_group_tail_texture)
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &src.compact_mixed_group_tail_texture);
    if (src.compact_mixed_root_buffer) {
        gpu_paint_track_buffer_retirement(src.compact_mixed_root_buffer);
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &src.compact_mixed_root_buffer);
    }
    if (src.compact_mixed_group_buffer) {
        gpu_paint_track_buffer_retirement(src.compact_mixed_group_buffer);
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &src.compact_mixed_group_buffer);
    }
    if (src.compact_mixed_group_tail_buffer) {
        gpu_paint_track_buffer_retirement(src.compact_mixed_group_tail_buffer);
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &src.compact_mixed_group_tail_buffer);
    }
    src.compact_mixed_root_texture = 0u;
    src.compact_mixed_group_texture = 0u;
    src.compact_mixed_group_tail_texture = 0u;
    src.compact_mixed_root_buffer = 0u;
    src.compact_mixed_group_buffer = 0u;
    src.compact_mixed_group_tail_buffer = 0u;
    src.compact_mixed_publication_serial = 0u;
    src.compact_mixed_working_revision = 0u;
    src.compact_mixed_logical_hash = 0u;
    src.compact_mixed_uploaded_bytes = 0u;
    src.compact_mixed_roots_uploaded_bytes = 0u;
    src.compact_mixed_group_split_bytes = 0u;
    src.compact_mixed_ready = false;
}

void release_root_display_upload(const GpuPaintMeshResources& src)
{
    if (src.root_display_texture)
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &src.root_display_texture);
    if (src.root_display_buffer) {
        gpu_paint_track_buffer_retirement(src.root_display_buffer);
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &src.root_display_buffer);
    }
    src.root_display_buffer = src.root_display_texture = 0u;
    src.root_display_uploaded_bytes = 0u;
    src.root_display_publication_serial = 0u;
    src.root_display_working_revision = 0u;
    src.root_display_logical_hash = 0u;
}

void release_compact_history_entry(GpuPaintCompactDisplayCacheEntry& entry)
{
    const std::array<GLuint, 4> textures {entry.root_display_texture,
        entry.mixed_root_texture, entry.mixed_group_texture, entry.mixed_tail_texture};
    const std::array<GLuint, 4> buffers {entry.root_display_buffer,
        entry.mixed_root_buffer, entry.mixed_group_buffer, entry.mixed_tail_buffer};
    for (GLuint texture : textures)
        if (texture) ::Slic3r::GUI::paint_compute::DeleteTextures(1, &texture);
    for (GLuint buffer : buffers) {
        if (!buffer) continue;
        gpu_paint_track_buffer_retirement(buffer);
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &buffer);
    }
    entry = {};
}

uint64_t compact_history_retained_bytes(const GpuPaintMeshResources& src)
{
    const auto& cache = src.compact_display_history_cache;
    uint64_t bytes = cache.empty() ? 0u :
        uint64_t(cache.capacity() - cache.size()) * sizeof(GpuPaintCompactDisplayCacheEntry);
    if (src.height_compact_recipe)
        bytes = gpu_paint_memory_add(bytes, src.height_compact_recipe->retained_bytes());
    for (const auto& entry : cache)
        bytes = gpu_paint_memory_add(bytes, entry.retained_bytes);
    return bytes;
}

void trim_compact_display_history(const GpuPaintMeshResources& src,
    uint64_t active_bytes, bool keep_history)
{
    auto& cache = src.compact_display_history_cache;
    while (!cache.empty() && (!keep_history || !gpu_paint_compact_history_fits(
        active_bytes, compact_history_retained_bytes(src), cache.size()))) {
        auto& oldest = cache.front();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_compact_history_cache result=evicted"
                << " mesh_idx=" << src.mesh_idx
                << " commit_revision=" << oldest.key.revision.commit_revision
                << " bytes=" << oldest.retained_bytes
                << " active_bytes=" << active_bytes
                << " budget_bytes=" << kCompactHistoryBudgetBytes
                << " reason=" << (keep_history ? "total_budget" : "pressure_or_teardown");
        });
        release_compact_history_entry(oldest);
        cache.erase(cache.begin());
    }
}

bool compact_value_key_live(const GpuPaintCompactDisplayValueKey& key,
    const GpuPaintMeshResources& src)
{
    return key.valid && key.mesh_idx == src.mesh_idx &&
        key.revision.mesh_revision == src.mesh_revision &&
        key.revision.domain_revision == src.domain_revision &&
        key.root_count == src.source_facet_count && !key.archive.expired() &&
        !key.receipt.expired() && !key.canonical_source.expired();
}

bool compact_value_key_matches(const GpuPaintCompactDisplayValueKey& key,
    const GpuPaintCanonicalPageBaseline& baseline,
    const GpuPaintMeshResources& src)
{
    return gpu_paint_compact_display_value_matches(key, baseline, src.mesh_idx,
        src.mesh_revision, src.domain_revision, src.source_facet_count);
}

GpuPaintCanonicalPageBaseline compact_current_page_baseline(
    const GpuPaintMeshResources& src,
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
    const GpuPaintPersistentHierarchyGlView& view)
{
    const auto residency = src.paged_store_residency;
    if (!residency || residency->status() != GpuPaintPagedStoreResidencyStatus::Ready ||
        !view.resident || !view.publication_verified || view.root_count != src.source_facet_count ||
        view.cow_root_override_count != 0u || !view.cow_parent_page_cache ||
        view.cow_parent_page_cache->archive != archive)
        return {};
    const auto baseline = residency->page_baseline();
    const auto owner = residency->canonical_store_owner();
    if (!owner || owner->page_authority_circuit_broken()) return {};
    const auto current = owner->current_page_baseline();
    // An exact implicit-default / Store origin is a legal history target.
    // It does not enter the Page cache itself, but crossing it must preserve
    // still-owned painted values for the following Redo operations.
    if (!baseline.valid() || !current.valid() || baseline.archive != archive ||
        baseline.revision != current.revision ||
        baseline.semantic_identity != current.semantic_identity ||
        baseline.receipt != current.receipt || baseline.archive != current.archive ||
        baseline.canonical_source != current.canonical_source ||
        baseline.default_state != SurfacePaintState::Unpainted ||
        baseline.default_state != current.default_state ||
        baseline.root_count != src.source_facet_count || baseline.root_count != current.root_count ||
        baseline.page_authority != current.page_authority ||
        baseline.revision.mesh_revision != src.mesh_revision ||
        baseline.revision.domain_revision != src.domain_revision ||
        baseline.revision.commit_revision != view.working_revision ||
        baseline.semantic_identity.visible_hash != view.logical_hash ||
        !residency->matches(baseline.revision, baseline.semantic_identity))
        return {};
    const auto current_view = residency->view();
    if (current_view.publication_serial != view.publication_serial ||
        current_view.working_revision != view.working_revision ||
        current_view.logical_hash != view.logical_hash)
        return {};
    return baseline;
}

GpuPaintCompactDisplayValueKey compact_value_key(
    const GpuPaintCanonicalPageBaseline& baseline, int mesh_idx)
{
    GpuPaintCompactDisplayValueKey key;
    if (!baseline.valid() || !baseline.page_authority || !baseline.receipt)
        return key;
    key.archive = baseline.archive;
    key.receipt = baseline.receipt;
    key.canonical_source = baseline.canonical_source;
    key.revision = baseline.revision;
    key.identity = baseline.semantic_identity;
    key.root_count = baseline.root_count;
    key.default_state = baseline.default_state;
    key.mesh_idx = mesh_idx;
    key.valid = true;
    return key;
}

const SurfacePaintHostVector<uint32_t>& compact_projection_words(const GpuPaintRootDisplayProjection& candidate)
{
    return candidate.compact_reuse ? candidate.compact_reuse->words() : candidate.compact_group_words;
}
const SurfacePaintHostVector<std::array<uint32_t, 2>>& compact_projection_roots(const GpuPaintRootDisplayProjection& candidate)
{
    return candidate.compact_reuse ? candidate.compact_reuse->roots() : candidate.compact_mixed_roots;
}

uint64_t compact_projection_host_bytes(const GpuPaintRootDisplayProjection& candidate)
{
    return sizeof(candidate) + uint64_t(candidate.mixed_ranges.capacity()) * 8u +
        uint64_t(candidate.labels.capacity()) +
        uint64_t(candidate.compact_mixed_roots.capacity()) * 8u +
        uint64_t(candidate.compact_group_words.capacity()) * 4u +
        (candidate.compact_reuse ? candidate.compact_reuse->retained_bytes() : 0u) +
        (candidate.compact_reuse_baseline ? candidate.compact_reuse_baseline->retained_bytes() : 0u);
}

bool compact_value_draw_coverage_complete(const GpuPaintMeshResources& src,
    const GpuPaintWorkingPageArchive& archive, const GpuPaintPersistentHierarchyGlView& view,
    uint64_t drawn_mixed_roots) noexcept
{
    const auto candidate = src.root_display_projection;
    return candidate && candidate->archive.get() == &archive && archive.page_semantic_tree &&
        view.resident && view.publication_verified && view.cow_root_override_count == 0u &&
        view.root_count == archive.source_root_count && archive.source_root_count == src.source_facet_count &&
        view.cow_parent_page_cache && view.cow_parent_page_cache->archive.get() == &archive &&
        candidate->publication_serial == view.publication_serial &&
        candidate->working_revision == view.working_revision && candidate->logical_hash == view.logical_hash &&
        candidate->ready.load(std::memory_order_acquire) &&
        !candidate->failed.load(std::memory_order_acquire) &&
        !candidate->cancelled.load(std::memory_order_relaxed) &&
        candidate->compact_build_complete && !candidate->compact_build_failed &&
        candidate->uniform_roots == candidate->coverage.uniform_roots &&
        candidate->mixed_roots == candidate->coverage.mixed_roots &&
        candidate->compact_build_actual_groups == candidate->coverage.groups &&
        candidate->compact_build_actual_mixed_roots == candidate->coverage.mixed_roots &&
        src.compact_mixed_ready && src.root_display_buffer && src.root_display_texture &&
        (candidate->coverage.mixed_roots == 0u ||
            (src.compact_mixed_root_buffer && src.compact_mixed_root_texture &&
             src.compact_mixed_group_buffer && src.compact_mixed_group_texture)) &&
        src.compact_mixed_group_split_bytes <= src.compact_mixed_uploaded_bytes &&
        src.compact_mixed_group_split_bytes % 16u == 0u &&
        (src.compact_mixed_group_split_bytes == src.compact_mixed_uploaded_bytes ||
            (src.compact_mixed_group_tail_buffer && src.compact_mixed_group_tail_texture)) &&
        src.root_display_publication_serial == candidate->publication_serial &&
        src.root_display_working_revision == candidate->working_revision &&
        src.root_display_logical_hash == candidate->logical_hash &&
        src.compact_mixed_publication_serial == candidate->publication_serial &&
        src.compact_mixed_working_revision == candidate->working_revision &&
        src.compact_mixed_logical_hash == candidate->logical_hash &&
        candidate->labels.empty() && candidate->compact_mixed_roots.empty() &&
        candidate->compact_group_words.empty() &&
        candidate->coverage.covers_draw(archive.page_semantic_tree->identity,
            archive.source_root_count, drawn_mixed_roots, src.root_display_uploaded_bytes,
            src.compact_mixed_roots_uploaded_bytes, src.compact_mixed_uploaded_bytes);
}

bool compact_history_payload_complete(const GpuPaintCompactDisplayCacheEntry& entry)
{
    const auto candidate = entry.projection;
    if (!entry.key.valid || !candidate || !candidate->ready.load(std::memory_order_acquire) ||
        candidate->failed.load(std::memory_order_acquire) ||
        candidate->cancelled.load(std::memory_order_relaxed) ||
        !candidate->compact_build_complete || candidate->compact_build_failed ||
        candidate->working_revision != entry.key.revision.commit_revision ||
        candidate->logical_hash != entry.key.identity.visible_hash ||
        candidate->uniform_roots != candidate->coverage.uniform_roots ||
        candidate->mixed_roots != candidate->coverage.mixed_roots ||
        candidate->compact_build_actual_groups != candidate->coverage.groups ||
        candidate->compact_build_actual_mixed_roots != candidate->coverage.mixed_roots ||
        !candidate->labels.empty() || !candidate->compact_mixed_roots.empty() ||
        !candidate->compact_group_words.empty() ||
        !candidate->coverage.covers_draw(entry.key.identity, entry.key.root_count,
            candidate->mixed_roots, entry.root_display_bytes, entry.mixed_root_bytes,
            entry.mixed_group_bytes) ||
        !entry.root_display_buffer || !entry.root_display_texture ||
        (candidate->mixed_roots != 0u &&
            (!entry.mixed_root_buffer || !entry.mixed_root_texture ||
             !entry.mixed_group_buffer || !entry.mixed_group_texture)) ||
        entry.mixed_group_split_bytes > entry.mixed_group_bytes ||
        entry.mixed_group_split_bytes % 16u != 0u ||
        (entry.mixed_group_split_bytes != entry.mixed_group_bytes &&
            (!entry.mixed_tail_buffer || !entry.mixed_tail_texture)))
        return false;
    for (GLuint buffer : {entry.root_display_buffer, entry.mixed_root_buffer,
            entry.mixed_group_buffer, entry.mixed_tail_buffer})
        if (buffer && ::glIsBuffer(buffer) != GL_TRUE) return false;
    for (GLuint texture : {entry.root_display_texture, entry.mixed_root_texture,
            entry.mixed_group_texture, entry.mixed_tail_texture})
        if (texture && ::glIsTexture(texture) != GL_TRUE) return false;
    return true;
}

const GpuPaintCompactDisplayCacheEntry* height_recipe_geometry(
    const GpuPaintMeshResources& src, const GpuPaintHeightCompactRecipe& recipe)
{
    if (!compact_value_key_live(recipe.predecessor(), src)) return nullptr;
    const auto predecessor = GpuPaintCanonicalPageBaseline::from_receipt(
        recipe.predecessor().receipt.lock(), recipe.predecessor().revision);
    if (!compact_value_key_matches(recipe.predecessor(), predecessor, src)) return nullptr;
    const auto geometry = recipe.geometry();
    if (!geometry) return nullptr;
    for (const auto& entry : src.compact_display_history_cache)
        if (entry.projection == geometry && compact_value_key_matches(entry.key, predecessor, src) &&
            !entry.projection->archive && compact_history_payload_complete(entry))
            return &entry;
    return nullptr;
}

bool park_complete_compact_display(const GpuPaintMeshResources& src)
{
    const auto candidate = src.root_display_projection;
    if (!candidate || !candidate->ready.load(std::memory_order_acquire) ||
        candidate->failed.load(std::memory_order_acquire) ||
        candidate->cancelled.load(std::memory_order_relaxed) ||
        !candidate->compact_build_complete || candidate->compact_build_failed ||
        !compact_value_key_live(src.compact_display_value_key, src) ||
        candidate->archive != src.compact_display_value_key.archive.lock() ||
        !src.compact_mixed_ready || !src.root_display_buffer || !src.root_display_texture ||
        src.root_display_uploaded_bytes != src.source_facet_count ||
        src.root_display_publication_serial != candidate->publication_serial ||
        src.root_display_working_revision != candidate->working_revision ||
        src.root_display_logical_hash != candidate->logical_hash ||
        src.compact_mixed_publication_serial != candidate->publication_serial ||
        src.compact_mixed_working_revision != candidate->working_revision ||
        src.compact_mixed_logical_hash != candidate->logical_hash ||
        !candidate->labels.empty() || !candidate->compact_mixed_roots.empty() ||
        !candidate->compact_group_words.empty())
        return false;
    GpuPaintCompactDisplayCacheEntry entry;
    entry.key = src.compact_display_value_key;
    entry.projection = candidate;
    entry.root_display_buffer = src.root_display_buffer;
    entry.root_display_texture = src.root_display_texture;
    entry.mixed_root_buffer = src.compact_mixed_root_buffer;
    entry.mixed_root_texture = src.compact_mixed_root_texture;
    entry.mixed_group_buffer = src.compact_mixed_group_buffer;
    entry.mixed_group_texture = src.compact_mixed_group_texture;
    entry.mixed_tail_buffer = src.compact_mixed_group_tail_buffer;
    entry.mixed_tail_texture = src.compact_mixed_group_tail_texture;
    entry.root_display_bytes = src.root_display_uploaded_bytes;
    entry.mixed_root_bytes = src.compact_mixed_roots_uploaded_bytes;
    entry.mixed_group_bytes = src.compact_mixed_uploaded_bytes;
    entry.mixed_group_split_bytes = src.compact_mixed_group_split_bytes;
    entry.retained_bytes = gpu_paint_memory_add(
        gpu_paint_memory_add(entry.root_display_bytes, entry.mixed_root_bytes),
        gpu_paint_memory_add(entry.mixed_group_bytes,
            sizeof(entry) + compact_projection_host_bytes(*candidate)));
    if (entry.retained_bytes > kCompactHistoryBudgetBytes ||
        !compact_history_payload_complete(entry))
        return false;
    try {
        auto& cache = src.compact_display_history_cache;
        if (cache.capacity() < kCompactHistoryEntryLimit)
            cache.reserve(kCompactHistoryEntryLimit);
        GpuPaintCanonicalPageBaseline parked_value;
        parked_value.revision = entry.key.revision;
        parked_value.semantic_identity = entry.key.identity;
        parked_value.root_count = entry.key.root_count;
        parked_value.default_state = entry.key.default_state;
        parked_value.archive = entry.key.archive.lock();
        parked_value.receipt = entry.key.receipt.lock();
        parked_value.canonical_source = entry.key.canonical_source.lock();
        for (size_t i = 0u; i < cache.size();) {
            if (!compact_value_key_matches(cache[i].key, parked_value, src)) { ++i; continue; }
            release_compact_history_entry(cache[i]);
            cache.erase(cache.begin() + i);
        }
        if (cache.size() == kCompactHistoryEntryLimit) {
            release_compact_history_entry(cache.front());
            cache.erase(cache.begin());
        }
        cache.push_back(std::move(entry));
    } catch (...) {
        return false;
    }
    // No worker is running once ready is observed. Inactive descriptors keep
    // neither archive payloads nor an old framebuffer's adoption receipt.
    candidate->archive.reset();
    candidate->compact_reuse.reset();
    std::vector<std::array<uint32_t, 2>>().swap(candidate->mixed_ranges);
    candidate->mixed_ranges_complete = false;
    // Retire the now-unused physical directory capacity from real accounting.
    src.compact_display_history_cache.back().retained_bytes = gpu_paint_memory_add(
        gpu_paint_memory_add(src.root_display_uploaded_bytes, src.compact_mixed_roots_uploaded_bytes),
        gpu_paint_memory_add(src.compact_mixed_uploaded_bytes,
            sizeof(GpuPaintCompactDisplayCacheEntry) + compact_projection_host_bytes(*candidate)));
    src.root_display_projection.reset();
    src.root_display_buffer = src.root_display_texture = 0u;
    src.root_display_uploaded_bytes = 0u;
    src.root_display_publication_serial = src.root_display_working_revision =
        src.root_display_logical_hash = 0u;
    src.compact_mixed_root_buffer = src.compact_mixed_root_texture = 0u;
    src.compact_mixed_group_buffer = src.compact_mixed_group_texture = 0u;
    src.compact_mixed_group_tail_buffer = src.compact_mixed_group_tail_texture = 0u;
    src.compact_mixed_uploaded_bytes = src.compact_mixed_roots_uploaded_bytes =
        src.compact_mixed_group_split_bytes = 0u;
    src.compact_mixed_publication_serial = src.compact_mixed_working_revision =
        src.compact_mixed_logical_hash = 0u;
    src.compact_mixed_ready = false;
    src.compact_display_value_key = {};
    return true;
}

bool compact_history_headroom(const GpuPaintMemoryTelemetry& telemetry)
{
    return telemetry.host_available_valid && telemetry.gpu_available_valid &&
        telemetry.source != GpuPaintMemorySource::Unavailable &&
        telemetry.host_available_bytes >= std::max<uint64_t>(
            512ull << 20u, telemetry.host_total_bytes / 16u) &&
        telemetry.gpu_available_bytes >= std::max<uint64_t>(
            256ull << 20u, telemetry.gpu_available_bytes / 4u);
}

bool switch_compact_display_value(const GpuPaintMeshResources& src,
    const GpuPaintCanonicalPageBaseline& baseline,
    const GpuPaintPersistentHierarchyGlView& view)
{
    auto& cache = src.compact_display_history_cache;
    for (size_t i = 0u; i < cache.size();) {
        if (compact_value_key_live(cache[i].key, src)) { ++i; continue; }
        release_compact_history_entry(cache[i]);
        cache.erase(cache.begin() + i);
    }
    const auto telemetry = gpu_paint_query_memory_budget(0u).telemetry;
    const bool keep_history = compact_history_headroom(telemetry);
    if (!keep_history) trim_compact_display_history(src, 0u, false);
    GpuPaintCompactDisplayCacheEntry target;
    if (keep_history) {
        for (size_t i = 0u; i < cache.size(); ++i) {
            if (!compact_value_key_matches(cache[i].key, baseline, src)) continue;
            if (!cache[i].projection || cache[i].projection->archive || !compact_history_payload_complete(cache[i])) {
                release_compact_history_entry(cache[i]);
                cache.erase(cache.begin() + i);
                break;
            }
            target = std::move(cache[i]);
            cache.erase(cache.begin() + i);
            break;
        }
    }
    // A raw tree bound says nothing about the shared GPU representation.
    // Keep only already-budgeted entries until the exact output is known;
    // worker admission and the final upload still charge every retained byte.
    uint64_t incoming_bytes = target.projection ? target.retained_bytes : 0u;
    if (!keep_history || !park_complete_compact_display(src)) {
        if (src.root_display_projection)
            src.root_display_projection->cancelled.store(true, std::memory_order_relaxed);
        src.root_display_projection.reset();
        release_root_display_upload(src);
        release_compact_mixed_projection(src);
    }
    if (!target.projection && keep_history) {
        for (size_t i = 0u; i < cache.size(); ++i) {
            if (!compact_value_key_matches(cache[i].key, baseline, src)) continue;
            if (!cache[i].projection || cache[i].projection->archive || !compact_history_payload_complete(cache[i])) {
                release_compact_history_entry(cache[i]);
                cache.erase(cache.begin() + i);
                break;
            }
            target = std::move(cache[i]);
            cache.erase(cache.begin() + i);
            break;
        }
    }
    if (target.projection) incoming_bytes = target.retained_bytes;
    trim_compact_display_history(src, incoming_bytes, keep_history);
    src.compact_display_value_key = compact_value_key(baseline, src.mesh_idx);
    if (!target.projection) return false;
    src.root_display_projection = target.projection;
    target.projection->archive = baseline.archive;
    target.projection->publication_serial = view.publication_serial;
    target.projection->working_revision = view.working_revision;
    target.projection->logical_hash = view.logical_hash;
    src.root_display_buffer = target.root_display_buffer;
    src.root_display_texture = target.root_display_texture;
    src.root_display_uploaded_bytes = target.root_display_bytes;
    src.root_display_publication_serial = view.publication_serial;
    src.root_display_working_revision = view.working_revision;
    src.root_display_logical_hash = view.logical_hash;
    src.compact_mixed_root_buffer = target.mixed_root_buffer;
    src.compact_mixed_root_texture = target.mixed_root_texture;
    src.compact_mixed_group_buffer = target.mixed_group_buffer;
    src.compact_mixed_group_texture = target.mixed_group_texture;
    src.compact_mixed_group_tail_buffer = target.mixed_tail_buffer;
    src.compact_mixed_group_tail_texture = target.mixed_tail_texture;
    src.compact_mixed_uploaded_bytes = target.mixed_group_bytes;
    src.compact_mixed_roots_uploaded_bytes = target.mixed_root_bytes;
    src.compact_mixed_group_split_bytes = target.mixed_group_split_bytes;
    src.compact_mixed_publication_serial = view.publication_serial;
    src.compact_mixed_working_revision = view.working_revision;
    src.compact_mixed_logical_hash = view.logical_hash;
    src.compact_mixed_ready = true;
    src.hover_frame_cache_valid = false;
    src.clear_color_certificate();
    src.hover_frame_cache_archive_complete = false;
    src.hover_frame_cache_adoption_receipt = {};
    src.pending_color_cache.valid = false;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_compact_history_cache result=hit"
            << " mesh_idx=" << src.mesh_idx << " commit_revision=" << view.working_revision
            << " publication_serial=" << view.publication_serial
            << " logical_hash=" << view.logical_hash << " active_bytes=" << target.retained_bytes
            << " inactive_bytes=" << compact_history_retained_bytes(src)
            << " budget_bytes=" << kCompactHistoryBudgetBytes
            << " cpu_build_us=0 upload_bytes=0 frame_proof_reused=0";
    });
    return true;
}

ColorRGBA gpu_palette_color(const std::vector<ColorRGBA>& palette, int idx);

bool upload_height_paint_bands(const GpuPaintMeshResources& src, const GpuPaintHeightRangePreview& preview)
{
    if (preview.bands.empty() || preview.stroke_id == 0u || preview.revision == 0u || !preview.z_row.allFinite())
        return false;
    if (src.height_paint_band_texture != 0u && src.height_paint_uploaded_stroke == preview.stroke_id &&
        src.height_paint_uploaded_revision == preview.revision)
        return true;
    GLint maximum_texels = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &maximum_texels);
    if (maximum_texels <= 0 || preview.bands.size() > size_t(maximum_texels))
        return false;
    GLint active_texture = 0, previous_texture = 0, previous_buffer = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ACTIVE_TEXTURE, &active_texture);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BUFFER_BINDING, &previous_buffer);
    ::glActiveTexture(GL_TEXTURE0 + kHeightPaintBandTextureUnit);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BINDING_BUFFER, &previous_texture);
    if (src.height_paint_band_buffer == 0u)
        ::glGenBuffers(1, &src.height_paint_band_buffer);
    if (src.height_paint_band_texture == 0u)
        ::glGenTextures(1, &src.height_paint_band_texture);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, src.height_paint_band_buffer);
    static_assert(sizeof(std::array<float, 2>) == 2u * sizeof(float));
    ::Slic3r::GUI::paint_compute::BufferData(GL_TEXTURE_BUFFER, GLsizeiptr(preview.bands.size() * sizeof(preview.bands.front())),
                   preview.bands.data(), GL_STREAM_DRAW);
    ::glBindTexture(GL_TEXTURE_BUFFER, src.height_paint_band_texture);
    ::Slic3r::GUI::paint_compute::TexBuffer(GL_TEXTURE_BUFFER, GL_RG32F, src.height_paint_band_buffer);
    const bool uploaded = src.height_paint_band_buffer != 0u && src.height_paint_band_texture != 0u &&
        ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, GLuint(previous_buffer));
    ::glBindTexture(GL_TEXTURE_BUFFER, GLuint(previous_texture));
    ::glActiveTexture(GLenum(active_texture));
    src.height_paint_uploaded_stroke = uploaded ? preview.stroke_id : 0u;
    src.height_paint_uploaded_revision = uploaded ? preview.revision : 0u;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_height_immediate_preview stroke_id=" << preview.stroke_id
            << " revision=" << preview.revision << " intervals=" << preview.bands.size()
            << " target_state=" << preview.target_state
            << " result=" << (uploaded ? "uploaded" : "upload_failed")
            << " authoritative_state_changed=0";
    });
    return uploaded;
}

// Unit 6 is outside Phase-0's 7..18 mesh bindings. Restore the caller's texture
// and disable the display-only uniforms on every exit, including failed draws.
class HeightPaintPreviewBinding {
public:
    HeightPaintPreviewBinding(GLShaderProgram* shader, GLuint texture,
                              const GpuPaintHeightRangePreview* preview,
                              const std::vector<ColorRGBA>& palette) : m_shader(shader)
    {
        m_shader->set_uniform("gpu_height_paint_enabled", preview != nullptr);
        m_shader->set_uniform("gpu_height_paint_bands", int(kHeightPaintBandTextureUnit));
        if (preview == nullptr)
            return;
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ACTIVE_TEXTURE, &m_active_texture);
        ::glActiveTexture(GL_TEXTURE0 + kHeightPaintBandTextureUnit);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BINDING_BUFFER, &m_previous_texture);
        ::glBindTexture(GL_TEXTURE_BUFFER, texture);
        ::glActiveTexture(GLenum(m_active_texture));
        m_bound = true;
        m_shader->set_uniform("gpu_height_paint_band_count", int(preview->bands.size()));
        m_shader->set_uniform("gpu_height_paint_z_row", preview->z_row);
        // The caller already uses this palette for exact hierarchy colors.
        m_shader->set_uniform("gpu_height_paint_color", gpu_palette_color(palette, int(preview->target_state)));
    }
    ~HeightPaintPreviewBinding()
    {
        m_shader->set_uniform("gpu_height_paint_enabled", false);
        if (m_bound) {
            ::glActiveTexture(GL_TEXTURE0 + kHeightPaintBandTextureUnit);
            ::glBindTexture(GL_TEXTURE_BUFFER, GLuint(m_previous_texture));
            ::glActiveTexture(GLenum(m_active_texture));
        }
    }
private:
    GLShaderProgram* m_shader;
    GLint m_active_texture = GL_TEXTURE0;
    GLint m_previous_texture = 0;
    bool m_bound = false;
};

// Unit 5 is reserved for ordered input waiting behind the current GPU stroke.
// This is a display cache, never a replacement for the committed hierarchy.
class PendingPaintPreviewBinding {
public:
    PendingPaintPreviewBinding(GLShaderProgram* shader, const GpuPaintMeshResources& src,
        bool suppress = false) : shader(shader) {
        shader->set_uniform("gpu_pending_paint_count", 0);
        shader->set_uniform("gpu_pending_paint_first", 0);
        shader->set_uniform("gpu_pending_paint_buffer", 5);
        if (suppress || src.pending_input_words.empty() || src.pending_input_upload_failed) return;
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ACTIVE_TEXTURE, &active);
        ::glActiveTexture(GL_TEXTURE0 + 5);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BINDING_BUFFER, &texture);
        GLint buffer = 0; ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BUFFER_BINDING, &buffer);
        if (src.pending_input_uploaded_revision != src.pending_input_revision || !src.pending_input_texture) {
            if (!src.pending_input_buffer) ::glGenBuffers(1, &src.pending_input_buffer);
            if (!src.pending_input_texture) ::glGenTextures(1, &src.pending_input_texture);
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, src.pending_input_buffer);
            ::Slic3r::GUI::paint_compute::BufferData(GL_TEXTURE_BUFFER, GLsizeiptr(src.pending_input_words.size() * sizeof(src.pending_input_words.front())), src.pending_input_words.data(), GL_STREAM_DRAW);
            ::glBindTexture(GL_TEXTURE_BUFFER, src.pending_input_texture);
            ::Slic3r::GUI::paint_compute::TexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32F, src.pending_input_buffer);
            src.pending_input_upload_failed = ::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR;
            if (!src.pending_input_upload_failed) src.pending_input_uploaded_revision = src.pending_input_revision;
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, GLuint(buffer));
        }
        ::glBindTexture(GL_TEXTURE_BUFFER, src.pending_input_texture);
        ::glActiveTexture(GLenum(active)); bound = true;
        shader->set_uniform("gpu_pending_paint_buffer", 5);
        if (src.pending_input_uploaded_revision == src.pending_input_revision)
            shader->set_uniform("gpu_pending_paint_count", int(src.pending_input_words.size() / kGpuPaintPendingRecordTexels));
    }
    void restore_count(const GpuPaintMeshResources& src) {
        shader->set_uniform("gpu_pending_paint_count", bound && !src.pending_input_upload_failed ?
            int(src.pending_input_words.size() / kGpuPaintPendingRecordTexels) : 0);
    }
    ~PendingPaintPreviewBinding() {
        shader->set_uniform("gpu_pending_paint_count", 0);
        shader->set_uniform("gpu_pending_paint_first", 0);
        if (bound) {
            ::glActiveTexture(GL_TEXTURE0 + 5); ::glBindTexture(GL_TEXTURE_BUFFER, GLuint(texture));
            ::glActiveTexture(GLenum(active));
        }
    }
private:
    GLShaderProgram* shader;
    GLint active = GL_TEXTURE0, texture = 0;
    bool bound = false;
};

// The session owns this immutable table. Binding it must not acquire storage,
// change paint authority, or leak a texture unit into another painter.
class GapPaintPreviewBinding {
public:
    GapPaintPreviewBinding(GLShaderProgram* shader, const GpuPaintMeshResources& src,
        bool suppress) : m_shader(shader)
    {
        shader->set_uniform("gpu_gap_preview_buffer", int(kGapPreviewTextureUnit));
        shader->set_uniform("gpu_gap_preview_count", 0);
        if (suppress || !src.gap_preview_active || src.gap_preview_count == 0u) return;
        GLint units = 0, fragment_units = 0, max_texels = 0;
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &units);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &fragment_units);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_texels);
        if (units <= GLint(kGapPreviewTextureUnit) || fragment_units < 13 || max_texels <= 0 ||
            !gpu_paint_gap_preview_fits(src.gap_preview_count, uint32_t(max_texels)) ||
            src.gap_preview_texture == 0u || src.gap_preview_buffer == 0u ||
            shader->get_uniform_location("gpu_gap_preview_buffer") < 0 ||
            shader->get_uniform_location("gpu_gap_preview_count") < 0)
            return;
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ACTIVE_TEXTURE, &m_active);
        ::glActiveTexture(GL_TEXTURE0 + kGapPreviewTextureUnit);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BINDING_BUFFER, &m_texture);
        ::glBindTexture(GL_TEXTURE_BUFFER, src.gap_preview_texture);
        ::glActiveTexture(GLenum(m_active));
        m_bound = true;
        shader->set_uniform("gpu_gap_preview_count", int(src.gap_preview_count));
    }
    ~GapPaintPreviewBinding()
    {
        m_shader->set_uniform("gpu_gap_preview_count", 0);
        if (m_bound) {
            ::glActiveTexture(GL_TEXTURE0 + kGapPreviewTextureUnit);
            ::glBindTexture(GL_TEXTURE_BUFFER, GLuint(m_texture));
            ::glActiveTexture(GLenum(m_active));
        }
    }
    bool bound() const noexcept { return m_bound; }
    GapPaintPreviewBinding(const GapPaintPreviewBinding&) = delete;
    GapPaintPreviewBinding& operator=(const GapPaintPreviewBinding&) = delete;
private:
    GLShaderProgram* m_shader;
    GLint m_active = GL_TEXTURE0, m_texture = 0;
    bool m_bound = false;
};

// The mesh, normal and depth inputs stay resident. Only admitted source IDs
// for new samples are appended; no readback or hierarchy READY gate is needed.
bool upload_pending_reachable_facets(const GpuPaintMeshResources& src)
{
    const auto& entries = src.pending_reachable_entries;
    if (!src.pending_reachable_complete || entries.empty()) return false;
    if (src.pending_reachable_uploaded_count == entries.size() &&
        src.pending_reachable_texture != 0u) return true;
    GLint max_texels = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_texels);
    if (max_texels <= 0 || entries.size() > size_t(max_texels) ||
        entries.size() > kGpuPaintPendingReachableBudgetBytes / sizeof(entries.front()))
        return false;
    GLint old_active = 0, old_texture = 0, old_buffer = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ACTIVE_TEXTURE, &old_active);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BUFFER_BINDING, &old_buffer);
    ::glActiveTexture(GL_TEXTURE0 + kCommittedActiveRootTextureUnit);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BINDING_BUFFER, &old_texture);
    if (!src.pending_reachable_buffer)
        ::glGenBuffers(1, &src.pending_reachable_buffer);
    if (!src.pending_reachable_texture)
        ::glGenTextures(1, &src.pending_reachable_texture);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, src.pending_reachable_buffer);
    bool grew = entries.size() > src.pending_reachable_gpu_capacity;
    size_t capacity = src.pending_reachable_gpu_capacity;
    if (grew) {
        capacity = std::max(entries.size(), std::min(size_t(max_texels),
            std::max(size_t(1), capacity) * 2u));
        capacity = std::min(capacity,
            kGpuPaintPendingReachableBudgetBytes / sizeof(entries.front()));
        ::Slic3r::GUI::paint_compute::BufferData(GL_TEXTURE_BUFFER,
            GLsizeiptr(capacity * sizeof(entries.front())), nullptr,
            GL_STREAM_DRAW);
    }
    const size_t begin = grew ? 0u : src.pending_reachable_uploaded_count;
    if (begin < entries.size())
        ::Slic3r::GUI::paint_compute::BufferSubData(GL_TEXTURE_BUFFER,
            GLintptr(begin * sizeof(entries.front())),
            GLsizeiptr((entries.size() - begin) * sizeof(entries.front())),
            entries.data() + begin);
    ::glBindTexture(GL_TEXTURE_BUFFER, src.pending_reachable_texture);
    if (grew || begin == 0u)
        ::Slic3r::GUI::paint_compute::TexBuffer(GL_TEXTURE_BUFFER, GL_RG32UI,
            src.pending_reachable_buffer);
    const bool okay = src.pending_reachable_buffer != 0u &&
        src.pending_reachable_texture != 0u && ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
    ::glBindTexture(GL_TEXTURE_BUFFER, GLuint(old_texture));
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, GLuint(old_buffer));
    ::glActiveTexture(GLenum(old_active));
    if (okay) {
        src.pending_reachable_gpu_capacity = capacity;
        src.pending_reachable_uploaded_count = entries.size();
    }
    return okay;
}
// Keep in sync with FACET_STATE_COLOR_CAPACITY in gpu_paint_gouraud.fs.
constexpr int kFacetStateColorCapacity = int(kSurfacePaintMaterialCount) + 1;
static_assert(kSurfacePaintMaterialCount == 127u,
    "Update gpu_paint_gouraud and hierarchy work/publish shader material limits together");
// The explicit micro-cell compatibility domain is intentionally capped below
// the 1.74M and 19M acceptance models. Larger meshes retain the Legacy
// authoritative route through SourceFacetImplicit without cell/neighbour arrays.
constexpr size_t kFullMicroCellMaxSourceFacets = 1000000u;
constexpr uint64_t kFullMicroCellMaxEstimatedCells = 4000000ull;
constexpr uint64_t kFullMicroCellMaxEstimatedCpuBytes = 1536ull * 1024ull * 1024ull;
constexpr uint64_t kFullMicroCellMaxEstimatedGpuBytes = 1024ull * 1024ull * 1024ull;
constexpr size_t kDomainPreflightSampleCount = 65536u;
// Keep inexpensive legacy meshes on their ordinary coherent draw path. A
// canonical Store may contain millions of refined nodes despite few source
// facets; that accumulated size also admits the verified baseline cache below.
constexpr size_t kLargeOverlayFrameBudgetSourceFacetThreshold = 1000000u;
constexpr uint64_t kLargeOverlayWarmupFrames = 8u;
constexpr uint64_t kLargeOverlayIdleStride = 2u;
constexpr bool kAllowLargeOverlayEmptyFrameSkip = false;
// Emergency fallback: force paint-only even when no stable frame cache exists.
// When false, a cache hit still skips the full model body and composites sparse
// COW roots over the cached committed image; only a cache miss draws the body.
constexpr bool kHideLargeModelBodyDuringLiveHierarchyStroke = false;
constexpr size_t kRenderVisibilitySampleSourceFacetThreshold = 2000000u;
constexpr uint64_t kRenderVisibilityWarmupFrames = 3u;
constexpr uint64_t kRenderVisibilitySampleStride = 60u;
struct GpuPaintVertex {
    float position[3];
    float barycentric[3];
    float source_facet;
};

struct GpuPaintFacetNeighborRecord {
    int32_t neighbor[4] = { -1, -1, -1, -1 };
};

struct GpuPaintDomainStats {
    uint32_t min_subdivision = 0;
    uint32_t max_subdivision = 0;
    uint32_t p95_subdivision = 0;
    uint32_t p99_subdivision = 0;
    double   avg_subdivision = 0.0;
};

struct GpuPaintDomainPreflight {
    size_t             source_facets = 0;
    size_t             source_vertices = 0;
    size_t             sampled_facets = 0;
    float              mesh_extent = 0.0f;
    float              avg_edge_sample = 0.0f;
    float              target_cell_size_ws = 0.0f;
    uint64_t           estimated_micro_cells = 0;
    uint32_t           estimated_subdivision_p95 = 0;
    uint32_t           estimated_subdivision_p99 = 0;
    uint32_t           estimated_subdivision_max = 0;
    uint64_t           estimated_domain_cpu_bytes = 0;
    uint64_t           estimated_domain_gpu_bytes = 0;
    GpuPaintDomainMode selected_domain_mode = GpuPaintDomainMode::Disabled;
    const char*        selected_reason = "unknown";
};
// Renderer selection is deliberately all-or-nothing for one mesh. A verified
// candidate represents an explicitly published in-stroke working image and is
// preferred over committed state; otherwise the last verified committed image
// remains visible. A non-resident view is never partially combined with legacy
// facet/domain labels, because doing so would expose physical page timing as a
// visible paint seam.
bool overlay_geometry_is_ready(const GpuPaintMeshResources& src)
{
    const bool overlay_ready = src.lightweight_overlay ?
        (src.source_position_buffer != 0 &&
         src.source_position_tbo_texture != 0 &&
         src.source_facet_index_buffer != 0 &&
         src.source_facet_index_tbo_texture != 0 &&
         src.source_facet_normal_ssbo != 0 &&
         src.source_facet_normal_tbo_texture != 0 &&
         src.index_count > 0) :
        (src.vertex_vbo != 0 && src.index_ibo != 0 && src.index_count > 0);
    return src.initialized && src.enabled_for_mesh && overlay_ready;
}
GpuPaintPersistentHierarchyGlView persistent_hierarchy_preview_view(
    const GpuPaintMeshResources& src)
{
    if (src.paged_store_residency)
        return src.paged_store_residency->view();
    GpuPaintPersistentHierarchyGlView view =
        gpu_paint_persistent_hierarchy_candidate_view(src.persistent_hierarchy);
    if (!view.resident)
        view = gpu_paint_persistent_hierarchy_committed_view(
            src.persistent_hierarchy);
    return view;
}

bool persistent_hierarchy_preview_requested()
{
    return gpu_paint_hierarchy_authority_enabled(gpu_paint_requested_hierarchy_rollout_stage());
}
bool persistent_hierarchy_lod_heatmap_requested()
{
    static const bool enabled = [] {
        const char* value = std::getenv(
            "CREALITY_GPU_PAINT_HIERARCHY_LOD_HEATMAP");
        return value != nullptr && std::string(value) == "1";
    }();
    return enabled;
}

bool persistent_hierarchy_error_color_requested()
{
    static const bool enabled = [] {
        const char* value = std::getenv(
            "CREALITY_GPU_PAINT_HIERARCHY_ERROR_COLOR");
        return value != nullptr && std::string(value) == "1";
    }();
    return enabled;
}
// Called only from the display eligibility/render frame boundary. Poll uses a
// zero timeout and reads the fixed header only after the fence is signaled.
// Promotion swaps CPU-side residency handles for the exact verified tuple; it
// does not publish logical Store state. Pending preserves old committed pages,
// while any rejected publication forces whole-mesh Legacy fallback this frame.
bool prepare_persistent_hierarchy_renderer_residency(
    const GpuPaintMeshResources& src)
{
    if (src.paged_store_residency)
        return src.paged_store_residency->poll() !=
            GpuPaintPagedStoreResidencyStatus::Rejected;
    if (!src.persistent_hierarchy.candidate_valid)
        return true;

    GpuPaintPersistentHierarchyRuntimeStatus status =
        GpuPaintPersistentHierarchyRuntimeStatus::Success;
    GpuPaintPersistentHierarchyRuntimeReport report;
    if (!src.persistent_hierarchy.candidate.publication_verified) {
        status = gpu_paint_persistent_hierarchy_poll_candidate(
            src.persistent_hierarchy, report);
    }
    if (status == GpuPaintPersistentHierarchyRuntimeStatus::Pending)
        return true;
    if (status != GpuPaintPersistentHierarchyRuntimeStatus::Success)
        return false;

    const GpuPaintPersistentHierarchyGlView ready_candidate =
        gpu_paint_persistent_hierarchy_candidate_view(
            src.persistent_hierarchy);
    if (!ready_candidate.resident)
        return false;
    GpuPaintPersistentHierarchyRuntimeReport promote_report;
    return gpu_paint_persistent_hierarchy_promote_candidate(
               src.persistent_hierarchy,
               ready_candidate.allocator_epoch,
               ready_candidate.working_revision,
               ready_candidate.logical_hash,
               promote_report) ==
           GpuPaintPersistentHierarchyRuntimeStatus::Success;
}
uint64_t elapsed_us_since(const std::chrono::steady_clock::time_point& start)
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start).count());
}

uint64_t elapsed_us_between(
    const std::chrono::steady_clock::time_point& start,
    const std::chrono::steady_clock::time_point& end)
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(end - start).count());
}

void hover_frame_cache_hash_bytes(uint64_t& hash, const void* data, size_t byte_count)
{
    constexpr uint64_t kFnvOffset = 1469598103934665603ull;
    constexpr uint64_t kFnvPrime = 1099511628211ull;
    if (hash == 0u)
        hash = kFnvOffset;
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (size_t idx = 0; idx < byte_count; ++idx) {
        hash ^= static_cast<uint64_t>(bytes[idx]);
        hash *= kFnvPrime;
    }
}

template <class T>
void hover_frame_cache_hash_value(uint64_t& hash, const T& value)
{
    hover_frame_cache_hash_bytes(hash, &value, sizeof(value));
}

// A compact snapshot of framebuffer-affecting state at the paint renderer
// boundary. These values are read only during an active pointer stroke. They
// deliberately exclude texture bindings, which the renderer owns locally, and
// include the caller's program/VAO only as a route/order diagnostic.
struct GpuPaintLiveRenderGlState {
    GLint draw_framebuffer = 0;
    GLint read_framebuffer = 0;
    GLint draw_buffer = 0;
    GLint read_buffer = 0;
    GLint framebuffer_status = 0;
    std::array<GLint, 4> viewport {{0, 0, 0, 0}};
    GLboolean scissor_test = GL_FALSE;
    std::array<GLint, 4> scissor_box {{0, 0, 0, 0}};
    GLboolean depth_test = GL_FALSE;
    GLint depth_func = GL_LESS;
    GLboolean depth_write = GL_TRUE;
    std::array<GLfloat, 2> depth_range {{0.0f, 1.0f}};
    GLboolean stencil_test = GL_FALSE;
    GLint stencil_func = GL_ALWAYS;
    GLint stencil_ref = 0;
    GLint stencil_value_mask = -1;
    GLint stencil_write_mask = -1;
    GLboolean blend = GL_FALSE;
    GLint blend_src_rgb = GL_ONE;
    GLint blend_dst_rgb = GL_ZERO;
    GLint blend_src_alpha = GL_ONE;
    GLint blend_dst_alpha = GL_ZERO;
    GLint blend_equation_rgb = GL_FUNC_ADD;
    GLint blend_equation_alpha = GL_FUNC_ADD;
    GLboolean cull_face = GL_FALSE;
    GLint cull_face_mode = GL_BACK;
    GLint front_face = GL_CCW;
    std::array<GLint, 2> polygon_mode {{GL_FILL, GL_FILL}};
    GLboolean polygon_offset_fill = GL_FALSE;
    GLfloat polygon_offset_factor = 0.0f;
    GLfloat polygon_offset_units = 0.0f;
    GLboolean multisample = GL_FALSE;
    GLboolean sample_alpha_to_coverage = GL_FALSE;
    GLboolean framebuffer_srgb = GL_FALSE;
    GLboolean dither = GL_FALSE;
    std::array<GLboolean, 4> color_mask {{GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE}};
    GLint samples = 0;
    GLint current_program = 0;
    GLint vertex_array = 0;
};

GpuPaintLiveRenderGlState capture_live_render_gl_state()
{
    GpuPaintLiveRenderGlState state;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &state.draw_framebuffer);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &state.read_framebuffer);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DRAW_BUFFER, &state.draw_buffer);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_READ_BUFFER, &state.read_buffer);
    state.framebuffer_status =
        static_cast<GLint>(::glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER));
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_VIEWPORT, state.viewport.data());
    state.scissor_test = ::glIsEnabled(GL_SCISSOR_TEST);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_SCISSOR_BOX, state.scissor_box.data());
    state.depth_test = ::glIsEnabled(GL_DEPTH_TEST);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DEPTH_FUNC, &state.depth_func);
    ::glGetBooleanv(GL_DEPTH_WRITEMASK, &state.depth_write);
    ::glGetFloatv(GL_DEPTH_RANGE, state.depth_range.data());
    state.stencil_test = ::glIsEnabled(GL_STENCIL_TEST);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_STENCIL_FUNC, &state.stencil_func);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_STENCIL_REF, &state.stencil_ref);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_STENCIL_VALUE_MASK, &state.stencil_value_mask);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_STENCIL_WRITEMASK, &state.stencil_write_mask);
    state.blend = ::glIsEnabled(GL_BLEND);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_BLEND_SRC_RGB, &state.blend_src_rgb);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_BLEND_DST_RGB, &state.blend_dst_rgb);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_BLEND_SRC_ALPHA, &state.blend_src_alpha);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_BLEND_DST_ALPHA, &state.blend_dst_alpha);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_BLEND_EQUATION_RGB, &state.blend_equation_rgb);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_BLEND_EQUATION_ALPHA, &state.blend_equation_alpha);
    state.cull_face = ::glIsEnabled(GL_CULL_FACE);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_CULL_FACE_MODE, &state.cull_face_mode);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_FRONT_FACE, &state.front_face);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_POLYGON_MODE, state.polygon_mode.data());
    state.polygon_offset_fill = ::glIsEnabled(GL_POLYGON_OFFSET_FILL);
    ::glGetFloatv(GL_POLYGON_OFFSET_FACTOR, &state.polygon_offset_factor);
    ::glGetFloatv(GL_POLYGON_OFFSET_UNITS, &state.polygon_offset_units);
    state.multisample = ::glIsEnabled(GL_MULTISAMPLE);
    state.sample_alpha_to_coverage = ::glIsEnabled(GL_SAMPLE_ALPHA_TO_COVERAGE);
    state.framebuffer_srgb = ::glIsEnabled(GL_FRAMEBUFFER_SRGB);
    state.dither = ::glIsEnabled(GL_DITHER);
    ::glGetBooleanv(GL_COLOR_WRITEMASK, state.color_mask.data());
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_SAMPLES, &state.samples);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_CURRENT_PROGRAM, &state.current_program);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_VERTEX_ARRAY_BINDING, &state.vertex_array);
    return state;
}

uint64_t live_render_gl_state_hash(const GpuPaintLiveRenderGlState& state)
{
    uint64_t hash = 0u;
    hover_frame_cache_hash_value(hash, state.draw_framebuffer);
    hover_frame_cache_hash_value(hash, state.read_framebuffer);
    hover_frame_cache_hash_value(hash, state.draw_buffer);
    hover_frame_cache_hash_value(hash, state.read_buffer);
    hover_frame_cache_hash_value(hash, state.framebuffer_status);
    hover_frame_cache_hash_bytes(hash, state.viewport.data(), sizeof(state.viewport));
    hover_frame_cache_hash_value(hash, state.scissor_test);
    hover_frame_cache_hash_bytes(hash, state.scissor_box.data(), sizeof(state.scissor_box));
    hover_frame_cache_hash_value(hash, state.depth_test);
    hover_frame_cache_hash_value(hash, state.depth_func);
    hover_frame_cache_hash_value(hash, state.depth_write);
    hover_frame_cache_hash_bytes(hash, state.depth_range.data(), sizeof(state.depth_range));
    hover_frame_cache_hash_value(hash, state.stencil_test);
    hover_frame_cache_hash_value(hash, state.stencil_func);
    hover_frame_cache_hash_value(hash, state.stencil_ref);
    hover_frame_cache_hash_value(hash, state.stencil_value_mask);
    hover_frame_cache_hash_value(hash, state.stencil_write_mask);
    hover_frame_cache_hash_value(hash, state.blend);
    hover_frame_cache_hash_value(hash, state.blend_src_rgb);
    hover_frame_cache_hash_value(hash, state.blend_dst_rgb);
    hover_frame_cache_hash_value(hash, state.blend_src_alpha);
    hover_frame_cache_hash_value(hash, state.blend_dst_alpha);
    hover_frame_cache_hash_value(hash, state.blend_equation_rgb);
    hover_frame_cache_hash_value(hash, state.blend_equation_alpha);
    hover_frame_cache_hash_value(hash, state.cull_face);
    hover_frame_cache_hash_value(hash, state.cull_face_mode);
    hover_frame_cache_hash_value(hash, state.front_face);
    hover_frame_cache_hash_bytes(hash, state.polygon_mode.data(), sizeof(state.polygon_mode));
    hover_frame_cache_hash_value(hash, state.polygon_offset_fill);
    hover_frame_cache_hash_value(hash, state.polygon_offset_factor);
    hover_frame_cache_hash_value(hash, state.polygon_offset_units);
    hover_frame_cache_hash_value(hash, state.multisample);
    hover_frame_cache_hash_value(hash, state.sample_alpha_to_coverage);
    hover_frame_cache_hash_value(hash, state.framebuffer_srgb);
    hover_frame_cache_hash_value(hash, state.dither);
    hover_frame_cache_hash_bytes(hash, state.color_mask.data(), sizeof(state.color_mask));
    hover_frame_cache_hash_value(hash, state.samples);
    hover_frame_cache_hash_value(hash, state.current_program);
    hover_frame_cache_hash_value(hash, state.vertex_array);
    return hash;
}

uint32_t live_render_gl_state_mismatch_mask(
    const GpuPaintLiveRenderGlState& before,
    const GpuPaintLiveRenderGlState& after)
{
    uint32_t mask = 0u;
    if (before.draw_framebuffer != after.draw_framebuffer ||
        before.read_framebuffer != after.read_framebuffer ||
        before.draw_buffer != after.draw_buffer ||
        before.read_buffer != after.read_buffer ||
        before.framebuffer_status != after.framebuffer_status)
        mask |= 1u << 0;
    if (before.viewport != after.viewport ||
        before.scissor_test != after.scissor_test ||
        before.scissor_box != after.scissor_box)
        mask |= 1u << 1;
    if (before.depth_test != after.depth_test ||
        before.depth_func != after.depth_func ||
        before.depth_write != after.depth_write ||
        before.depth_range != after.depth_range ||
        before.stencil_test != after.stencil_test ||
        before.stencil_func != after.stencil_func ||
        before.stencil_ref != after.stencil_ref ||
        before.stencil_value_mask != after.stencil_value_mask ||
        before.stencil_write_mask != after.stencil_write_mask)
        mask |= 1u << 2;
    if (before.blend != after.blend ||
        before.blend_src_rgb != after.blend_src_rgb ||
        before.blend_dst_rgb != after.blend_dst_rgb ||
        before.blend_src_alpha != after.blend_src_alpha ||
        before.blend_dst_alpha != after.blend_dst_alpha ||
        before.blend_equation_rgb != after.blend_equation_rgb ||
        before.blend_equation_alpha != after.blend_equation_alpha)
        mask |= 1u << 3;
    if (before.cull_face != after.cull_face ||
        before.cull_face_mode != after.cull_face_mode ||
        before.front_face != after.front_face ||
        before.polygon_mode != after.polygon_mode ||
        before.polygon_offset_fill != after.polygon_offset_fill ||
        before.polygon_offset_factor != after.polygon_offset_factor ||
        before.polygon_offset_units != after.polygon_offset_units)
        mask |= 1u << 4;
    if (before.multisample != after.multisample ||
        before.sample_alpha_to_coverage != after.sample_alpha_to_coverage ||
        before.framebuffer_srgb != after.framebuffer_srgb ||
        before.dither != after.dither ||
        before.color_mask != after.color_mask ||
        before.samples != after.samples)
        mask |= 1u << 5;
    if (before.current_program != after.current_program ||
        before.vertex_array != after.vertex_array)
        mask |= 1u << 6;
    return mask;
}

const GpuPaintPagedStoreResidency* committed_frame_cache_owner(
    const GpuPaintMeshResources& src,
    const GpuPaintPersistentHierarchyGlView& view,
    bool qualified_committed_handoff = false,
    const GpuPaintPagedStoreResidency* frozen_owner = nullptr)
{
    const auto* owner = frozen_owner ? frozen_owner : src.paged_store_residency.get();
    static const bool page_cache_enabled = [] {
        const char* flag = std::getenv("CREALITY_GPU_PAINT_PAGE_NATIVE_FRAME_CACHE");
        return !flag || std::strcmp(flag, "0") != 0;
    }();
    // A Store projection can also expose a derived Page baseline, but its GL
    // view still carries the Store hash. Only an actual Page request selects
    // the Page identity domain here (without triggering lazy observation).
    const auto page = owner ? owner->staged_page_baseline() : GpuPaintCanonicalPageBaseline{};
    const bool page_qualified = page_cache_enabled && page.valid() && owner->matches(page.revision, page.semantic_identity);
    if (!owner || (!page_qualified && !owner->receipt()) ||
        !view.resident || !view.publication_verified ||
        view.root_count != src.source_facet_count ||
        owner->revision().mesh_revision != src.mesh_revision ||
        owner->revision().domain_revision != src.domain_revision ||
        view.logical_hash != (page_qualified ? page.semantic_identity.visible_hash : owner->identity().visible_hash))
        return nullptr;
    // A handoff is accepted only after the caller compared its full Store
    // tuple/identity with this owner. Ordinary views must be this actual
    // published allocation; a matching scalar hash alone is insufficient.
    const auto published = owner->view();
    const bool same_allocation = published.resident && published.publication_verified &&
        view.root_tbo == published.root_tbo &&
        view.child_block_tbo == published.child_block_tbo &&
        view.pool_slot_tbo == published.pool_slot_tbo &&
        view.cow_override_tbo == published.cow_override_tbo &&
        view.cow_parent_override_tbo == published.cow_parent_override_tbo &&
        view.publication_serial == published.publication_serial &&
        view.working_revision == published.working_revision;
    return same_allocation || qualified_committed_handoff ? owner : nullptr;
}

SurfacePaintState committed_frame_cache_default_state(const GpuPaintPagedStoreResidency& owner)
{
    const auto page = owner.staged_page_baseline();
    return page.valid() ? page.default_state :
        owner.receipt()->snapshot().default_state;
}

// Store-origin GL allocations use Store identity, even when a derived Page
// baseline is available. Both preview and compact display use this same
// complete archive/receipt proof instead of comparing different hash domains.
bool exact_store_archive_base_matches(const GpuPaintWorkingPageArchive& archive,
    const GpuPaintPagedStoreResidency* owner)
{
    return archive.canonical_source && owner && owner->receipt() &&
        archive.canonical_source->matches_archive(archive) &&
        archive.canonical_source->has_compatibility_receipt() &&
        archive.canonical_source->receipt().identity() == owner->identity() &&
        archive.canonical_source->receipt().snapshot().default_state ==
            committed_frame_cache_default_state(*owner);
}

uint64_t committed_frame_cache_node_count(const GpuPaintPagedStoreResidency& owner)
{
    const auto page = owner.staged_page_baseline();
    return page.valid() ? page.semantic_identity.logical_node_count : owner.identity().explicit_node_count;
}

uint64_t hover_frame_cache_context_signature(
    const GpuPaintMeshResources& src,
    const std::vector<ColorRGBA>& palette,
    const Transform3d& trafo_matrix,
    const Transform3d& view_matrix,
    const Transform3d& projection_matrix,
    const std::array<float, 4>& clipping_plane,
    bool show_wireframe,
    RenderBackend render_backend,
    bool display_aa_enabled,
    const std::array<GLint, 4>& viewport,
    GLint draw_framebuffer,
    GLint samples,
    bool include_height_guide = true,
    const GpuPaintIndexedBodyGuides* explicit_guides = nullptr,
    std::array<uint64_t, 8>* context_parts = nullptr);

uint64_t hover_frame_cache_signature(
    const GpuPaintMeshResources& src,
    const std::vector<ColorRGBA>& palette,
    const Transform3d& trafo_matrix,
    const Transform3d& view_matrix,
    const Transform3d& projection_matrix,
    const std::array<float, 4>& clipping_plane,
    bool show_wireframe,
    RenderBackend render_backend,
    bool display_aa_enabled,
    GLuint domain_cell_state_texture,
    const GpuPaintPersistentHierarchyGlView& hierarchy_view,
    const std::array<GLint, 4>& viewport,
    GLint draw_framebuffer,
    GLint samples,
    const GpuPaintPagedStoreResidency* logical_owner = nullptr,
    const GpuPaintCommittedFrameBaseline* baseline = nullptr,
    uint64_t* out_context_signature = nullptr,
    uint32_t background_signature = 0u)
{
    // Page and compatibility Store identities remain separate domains. A
    // frozen owner uses exactly the same key as when it was the current owner.
    if (baseline && baseline->page_owner) {
        logical_owner = baseline->page_owner.get();
        baseline = nullptr;
    }
    uint64_t hash = hover_frame_cache_context_signature(
        src, palette, trafo_matrix, view_matrix, projection_matrix,
        clipping_plane, show_wireframe, render_backend, display_aa_enabled,
        viewport, draw_framebuffer, samples);
    // Color attachments also contain canvas background pixels. Bind their
    // provenance at capture, before either baseline or prefix reuse.
    hover_frame_cache_hash_value(hash, background_signature);
    if (out_context_signature != nullptr)
        *out_context_signature = hash;
    const bool logical_baseline = logical_owner != nullptr || baseline != nullptr;
    if (!logical_baseline) {
        hover_frame_cache_hash_value(hash, src.full_upload_count);
        hover_frame_cache_hash_value(hash, src.dirty_upload_count);
        hover_frame_cache_hash_value(
            hash, src.uploaded_domain_cell_states_exact_commit_revision);
    }
    if (!logical_baseline)
        hover_frame_cache_hash_value(hash, src.committed_active_root_tbo_texture);
    // Separate complete-source caches from overlay/legacy snapshots. Live
    // complete-source composition uses cached color with current-frame depth.
    hover_frame_cache_hash_value(hash, uint32_t(9u));
    hover_frame_cache_hash_value(hash, src.committed_active_roots_ready);
    hover_frame_cache_hash_value(hash, src.committed_active_root_count);
    hover_frame_cache_hash_value(
        hash, src.committed_active_root_commit_revision);
    hover_frame_cache_hash_value(hash, src.committed_active_root_logical_hash);
    // View/backend/AA/palette/guide state is already folded into the context
    // prefix above. Content identity follows so a verified final frame can be
    // relabelled without repeating any GL uniform queries.
    // Canonical Store colors do not depend on the per-stroke legacy texture.
    if (!logical_baseline)
        hover_frame_cache_hash_value(hash, domain_cell_state_texture);
    hover_frame_cache_hash_value(hash, logical_baseline);
    if (logical_baseline) {
        const auto& revision = baseline ? baseline->revision : logical_owner->revision();
        hover_frame_cache_hash_value(hash, revision.mesh_revision);
        hover_frame_cache_hash_value(hash, revision.domain_revision);
        hover_frame_cache_hash_value(hash, revision.commit_revision);
        hover_frame_cache_hash_value(hash, revision.stroke_id);
        const auto page = !baseline && logical_owner ? logical_owner->staged_page_baseline() : GpuPaintCanonicalPageBaseline{};
        // PageSemantic V2 and compatibility Store identity are different
        // domains. A missing CPU identity must never collapse all Page values
        // into the same zero-valued cache key or qualify a legacy adoption.
        hover_frame_cache_hash_value(hash, page.valid());
        if (page.valid()) {
            const auto& identity = page.semantic_identity;
            hover_frame_cache_hash_value(hash, identity.version);
            hover_frame_cache_hash_value(hash, identity.root_count);
            hover_frame_cache_hash_value(hash, identity.chunk_roots);
            hover_frame_cache_hash_value(hash, identity.visible_hash);
            hover_frame_cache_hash_value(hash, identity.structure_hash);
            hover_frame_cache_hash_value(hash, identity.logical_node_count);
        } else {
            const auto& identity = baseline ? baseline->identity : logical_owner->identity();
            hover_frame_cache_hash_value(hash, identity.identity_version);
            hover_frame_cache_hash_value(hash, identity.visible_hash);
            hover_frame_cache_hash_value(hash, identity.structure_hash);
            hover_frame_cache_hash_value(hash, identity.explicit_node_count);
        }
        hover_frame_cache_hash_value(hash, baseline ? baseline->default_state :
            committed_frame_cache_default_state(*logical_owner));
    } else {
        hover_frame_cache_hash_value(hash, hierarchy_view.root_tbo);
        hover_frame_cache_hash_value(hash, hierarchy_view.child_block_tbo);
        hover_frame_cache_hash_value(hash, hierarchy_view.pool_slot_tbo);
        hover_frame_cache_hash_value(hash, hierarchy_view.cow_override_tbo);
        hover_frame_cache_hash_value(hash,
                                     hierarchy_view.cow_parent_override_tbo);
        hover_frame_cache_hash_value(hash, hierarchy_view.cow_root_override_count);
        hover_frame_cache_hash_value(
            hash, hierarchy_view.cow_parent_root_override_count);
        hover_frame_cache_hash_value(hash, hierarchy_view.cow_override_page_count);
        hover_frame_cache_hash_value(
            hash, hierarchy_view.cow_parent_override_page_count);
        hover_frame_cache_hash_value(hash, hierarchy_view.publication_serial);
        hover_frame_cache_hash_value(hash, hierarchy_view.working_revision);
        hover_frame_cache_hash_value(hash, hierarchy_view.logical_hash);
    }
    return hash;
}

uint64_t hover_frame_cache_context_signature(
    const GpuPaintMeshResources& src,
    const std::vector<ColorRGBA>& palette,
    const Transform3d& trafo_matrix,
    const Transform3d& view_matrix,
    const Transform3d& projection_matrix,
    const std::array<float, 4>& clipping_plane,
    bool show_wireframe,
    RenderBackend render_backend,
    bool display_aa_enabled,
    const std::array<GLint, 4>& viewport,
    GLint draw_framebuffer,
    GLint samples,
    bool include_height_guide,
    const GpuPaintIndexedBodyGuides* explicit_guides,
    std::array<uint64_t, 8>* context_parts)
{
    uint64_t hash = 0u;
    if (context_parts) context_parts->fill(0u);
    const auto hash_bytes = [&](size_t part, const void* data, size_t bytes) {
        hover_frame_cache_hash_bytes(hash, data, bytes);
        if (context_parts)
            hover_frame_cache_hash_bytes((*context_parts)[part], data, bytes);
    };
    const auto hash_value = [&](size_t part, const auto& value) {
        hash_bytes(part, &value, sizeof(value));
    };
    hash_bytes(0u, trafo_matrix.matrix().data(), 16u * sizeof(double));
    hash_bytes(1u, view_matrix.matrix().data(), 16u * sizeof(double));
    hash_bytes(2u, projection_matrix.matrix().data(), 16u * sizeof(double));
    hash_bytes(3u, clipping_plane.data(), clipping_plane.size() * sizeof(float));
    hash_bytes(0u, viewport.data(), viewport.size() * sizeof(GLint));
    hash_value(0u, draw_framebuffer);
    hash_value(0u, samples);
    hash_value(0u, src.mesh_idx);
    hash_value(0u, src.mesh_revision);
    hash_value(0u, src.domain_revision);
    hash_value(0u, src.source_facet_count);
    hash_value(0u, src.index_count);
    // Legacy label uploads do not affect a canonical persistent-hierarchy
    // image. Excluding those counters lets the exact frame survive the derived
    // selector/mirror publication that follows Store commit.
    hash_value(0u, uint32_t(1u));
    hash_value(0u, show_wireframe);
    hash_value(0u, render_backend);
    hash_value(0u, display_aa_enabled);
    const size_t palette_count = palette.size();
    hash_value(4u, palette_count);
    for (const ColorRGBA& color : palette) {
        const std::array<float, 4> rgba = {
            color.r(), color.g(), color.b(), color.a()};
        hash_bytes(4u, rgba.data(), sizeof(rgba));
    }
    // This signature deliberately excludes hierarchy allocation and Store
    // identity. Those are checked by the adoption receipt independently.
    if (auto* shader = wxGetApp().get_current_shader()) {
        hash_value(5u, shader->get_id());
        const auto hash_uniform = [&](const char* name, size_t part) {
            std::array<GLfloat, 16> value{};
            const GLint location = shader->get_uniform_location(name);
            if (location >= 0) {
                ::glGetUniformfv(shader->get_id(), location, value.data());
                hash_bytes(part, value.data(), sizeof(value));
            }
            return value[0];
        };
        if (explicit_guides) {
            // These are the exact set_common inputs of the capture draw. Keep
            // the same zero-padded GLfloat representation as glGetUniformfv.
            const auto hash_values = [&](size_t part, const GLfloat* data, size_t count) {
                std::array<GLfloat, 16> value{};
                std::copy_n(data, count, value.begin());
                hash_bytes(part, value.data(), sizeof(value));
            };
            if (include_height_guide) {
                const GLfloat active = explicit_guides->height_hover_active ? 1.f : 0.f;
                hash_values(7u, &active, 1u);
                if (explicit_guides->height_hover_active)
                    hash_values(7u, explicit_guides->height_hover_z.data(), 2u);
            }
            hash_values(6u, explicit_guides->z_range.data(), 2u);
            const GLfloat slope_active = explicit_guides->slope_active ? 1.f : 0.f;
            hash_values(6u, &slope_active, 1u);
            if (explicit_guides->slope_active) {
                hash_values(6u, &explicit_guides->slope_normal_z, 1u);
                hash_values(6u, explicit_guides->slope_world_normal_matrix.data(), 9u);
            }
        } else {
            if (include_height_guide && hash_uniform("gpu_height_preview_enabled", 7u) != 0.f)
                hash_uniform("gpu_height_preview_z", 7u);
            hash_uniform("z_range", 6u);
            if (hash_uniform("slope.actived", 6u) != 0.f) {
                hash_uniform("slope.normal_z", 6u);
                hash_uniform("slope.volume_world_normal_matrix", 6u);
            }
        }
    }
    return hash;
}

void release_pending_color_cache(GpuPaintPendingColorCache& cache)
{
    if (cache.color) ::glDeleteRenderbuffers(1, &cache.color);
    if (cache.fbo) ::glDeleteFramebuffers(1, &cache.fbo);
    cache = {};
}

bool transfer_pending_color_cache(GpuPaintPendingColorCache& cache,
    const std::array<GLint, 4>& viewport, GLint framebuffer, GLsizei samples, bool capture)
{
    // Bound this optional per-mesh cache to 64 MiB, retaining the full-input
    // rendering path when a large/MSAA viewport cannot fit. No depth attachment.
    if (viewport[2] <= 0 || viewport[3] <= 0 || samples < 0 ||
        uint64_t(viewport[2]) * viewport[3] > (64ull << 20) / (4ull * std::max(1, samples)))
        return false;
    bool okay = true;
    while (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) okay = false;
    if (!okay) { cache.valid = false; return false; }
    GLint read_fbo = 0, draw_fbo = 0, renderbuffer = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_fbo);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_fbo);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_RENDERBUFFER_BINDING, &renderbuffer);
    const GLboolean scissor = ::glIsEnabled(GL_SCISSOR_TEST);
    const bool storage_matches = cache.width == viewport[2] && cache.height == viewport[3] &&
        cache.samples == samples && ::glIsFramebuffer(cache.fbo) && ::glIsRenderbuffer(cache.color);
    if (!storage_matches && capture) {
        release_pending_color_cache(cache);
        ::glGenFramebuffers(1, &cache.fbo);
        ::glGenRenderbuffers(1, &cache.color);
        ::glBindFramebuffer(GL_FRAMEBUFFER, cache.fbo);
        ::glBindRenderbuffer(GL_RENDERBUFFER, cache.color);
        if (samples)
            ::glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_RGBA8, viewport[2], viewport[3]);
        else
            ::glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, viewport[2], viewport[3]);
        ::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, cache.color);
        ::glReadBuffer(GL_COLOR_ATTACHMENT0); ::glDrawBuffer(GL_COLOR_ATTACHMENT0);
        GLint actual_samples = 0;
        ::glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_SAMPLES, &actual_samples);
        okay = ::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE && actual_samples == samples;
        cache.width = viewport[2]; cache.height = viewport[3]; cache.samples = samples;
    } else if (!storage_matches || (!capture && !cache.valid)) {
        okay = false;
    }
    if (okay) {
        ::glDisable(GL_SCISSOR_TEST);
        ::glBindFramebuffer(GL_READ_FRAMEBUFFER, capture ? framebuffer : cache.fbo);
        ::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, capture ? cache.fbo : framebuffer);
        if (capture)
            ::glBlitFramebuffer(viewport[0], viewport[1], viewport[0]+viewport[2], viewport[1]+viewport[3],
                0, 0, viewport[2], viewport[3], GL_COLOR_BUFFER_BIT, GL_NEAREST);
        else
            ::glBlitFramebuffer(0, 0, viewport[2], viewport[3], viewport[0], viewport[1],
                viewport[0]+viewport[2], viewport[1]+viewport[3], GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    ::glBindRenderbuffer(GL_RENDERBUFFER, renderbuffer);
    ::glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
    ::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
    if (scissor) ::glEnable(GL_SCISSOR_TEST);
    while (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) okay = false;
    if (!okay) cache.valid = false;
    return okay;
}

uint64_t page_height_input_signature(const GpuPaintHeightRangePreview& preview)
{
    uint64_t hash = 0u;
    hover_frame_cache_hash_value(hash, preview.stroke_id);
    hover_frame_cache_hash_value(hash, preview.revision);
    hover_frame_cache_hash_value(hash, preview.target_state);
    hover_frame_cache_hash_bytes(hash, preview.z_row.data(), 3u * sizeof(float));
    hover_frame_cache_hash_value(hash, preview.bands.size());
    for (const auto& band : preview.bands)
        hover_frame_cache_hash_bytes(hash, band.data(), 2u * sizeof(float));
    return hash;
}

// All views of the same framebuffer must miss together. Keep the GL storage
// and any Page owner intact. The snapshot caller owns its fallback metadata.
void invalidate_frame_images(const GpuPaintMeshResources& src) noexcept
{
    src.pending_color_cache.valid = false;
    src.hover_frame_cache_valid = false;
    src.clear_color_certificate();
    src.hover_frame_cache_archive_complete = false;
    src.hover_frame_cache_legacy_baseline = false;
    src.hover_frame_cache_transient_body = false;
    src.hover_frame_cache_height_composite = false;
    src.hover_frame_cache_source_surface_depth = false;
    src.hover_frame_cache_inherited_source_depth = false;
    src.hover_frame_cache_adoption_receipt = {};
}

void invalidate_page_frame_capture(const GpuPaintMeshResources& src)
{
    src.page_frame_snapshot = {};
    invalidate_frame_images(src);
    release_pending_color_cache(src.pending_color_cache);
}

void release_hover_frame_cache(const GpuPaintMeshResources& src)
{
    invalidate_page_frame_capture(src);
    if (src.hover_frame_cache_depth_stencil_renderbuffer != 0u) {
        ::glDeleteRenderbuffers(
            1, &src.hover_frame_cache_depth_stencil_renderbuffer);
        src.hover_frame_cache_depth_stencil_renderbuffer = 0u;
    }
    if (src.hover_frame_cache_color_renderbuffer != 0u) {
        ::glDeleteRenderbuffers(1, &src.hover_frame_cache_color_renderbuffer);
        src.hover_frame_cache_color_renderbuffer = 0u;
    }
    if (src.hover_frame_cache_fbo != 0u) {
        ::glDeleteFramebuffers(1, &src.hover_frame_cache_fbo);
        src.hover_frame_cache_fbo = 0u;
    }
    src.hover_frame_cache_width = 0;
    src.hover_frame_cache_height = 0;
    src.hover_frame_cache_samples = 0;
    src.hover_frame_cache_signature = 0u;
    src.hover_frame_cache_archive_revision = 0u;
    src.hover_frame_cache_archive_root_count = 0u;
    src.hover_frame_cache_archive_roots_drawn = 0u;
    src.paged_full_draw_identity = 0u;
}

bool ensure_hover_frame_cache(const GpuPaintMeshResources& src, GLsizei width, GLsizei height, GLsizei samples)
{
    if (src.gap_preview_active) return false;
    if (width <= 0 || height <= 0 || samples < 0)
        return false;
    if (src.hover_frame_cache_fbo != 0u &&
        src.hover_frame_cache_color_renderbuffer != 0u &&
        src.hover_frame_cache_depth_stencil_renderbuffer != 0u &&
        ::glIsFramebuffer(src.hover_frame_cache_fbo) == GL_TRUE &&
        ::glIsRenderbuffer(src.hover_frame_cache_color_renderbuffer) == GL_TRUE &&
        ::glIsRenderbuffer(
            src.hover_frame_cache_depth_stencil_renderbuffer) == GL_TRUE &&
        src.hover_frame_cache_width == width &&
        src.hover_frame_cache_height == height &&
        src.hover_frame_cache_samples == samples)
        return true;

    GLint previous_read_fbo = 0;
    GLint previous_draw_fbo = 0;
    GLint previous_renderbuffer = 0, source_depth_bits = 0, source_stencil_bits = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DEPTH_BITS, &source_depth_bits);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_STENCIL_BITS, &source_stencil_bits);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_fbo);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_fbo);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_RENDERBUFFER_BINDING, &previous_renderbuffer);
    release_hover_frame_cache(src);
    ::glGenFramebuffers(1, &src.hover_frame_cache_fbo);
    ::glGenRenderbuffers(1, &src.hover_frame_cache_color_renderbuffer);
    ::glGenRenderbuffers(
        1, &src.hover_frame_cache_depth_stencil_renderbuffer);
    ::glBindFramebuffer(GL_FRAMEBUFFER, src.hover_frame_cache_fbo);
    ::glBindRenderbuffer(GL_RENDERBUFFER, src.hover_frame_cache_color_renderbuffer);
    if (samples > 0)
        ::glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_RGBA8, width, height);
    else
        ::glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, width, height);
    GLint color_samples = 0;
    ::glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_SAMPLES, &color_samples);
    ::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER,
                                src.hover_frame_cache_color_renderbuffer);

    // The normal canvas requests a 24-bit depth / 8-bit stencil framebuffer.
    // Match that format so depth blits are legal. The stencil values themselves
    // are intentionally not copied; only committed model occlusion is required
    // by the live sparse-root pass.
    ::glBindRenderbuffer(
        GL_RENDERBUFFER, src.hover_frame_cache_depth_stencil_renderbuffer);
    if (samples > 0) {
        ::glRenderbufferStorageMultisample(
            GL_RENDERBUFFER, samples, GL_DEPTH24_STENCIL8, width, height);
    } else {
        ::glRenderbufferStorage(
            GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
    }
    ::glFramebufferRenderbuffer(
        GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER,
        src.hover_frame_cache_depth_stencil_renderbuffer);
    ::glReadBuffer(GL_COLOR_ATTACHMENT0);
    ::glDrawBuffer(GL_COLOR_ATTACHMENT0);
    GLint depth_samples = 0;
    ::glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_SAMPLES, &depth_samples);
    const bool complete = ::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
        color_samples == samples && depth_samples == samples;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_frame_cache_storage policy=checked_color_depth_v1"
            << " mesh_idx=" << src.mesh_idx << " render_count=" << src.gpu_render_count
            << " result=" << (complete ? "allocated" : "rejected")
            << " requested_samples=" << samples << " color_samples=" << color_samples
            << " depth_samples=" << depth_samples << " source_depth_bits=" << source_depth_bits
            << " source_stencil_bits=" << source_stencil_bits
            << " cache_depth_bits=24 cache_stencil_bits=8 cache_depth_format=" << GL_DEPTH24_STENCIL8;
    });
    ::glBindRenderbuffer(GL_RENDERBUFFER, previous_renderbuffer);
    ::glBindFramebuffer(GL_READ_FRAMEBUFFER, previous_read_fbo);
    ::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previous_draw_fbo);
    if (!complete) {
        release_hover_frame_cache(src);
        return false;
    }
    src.hover_frame_cache_width = width;
    src.hover_frame_cache_height = height;
    src.hover_frame_cache_samples = samples;
    return true;
}

bool blit_hover_frame_cache(const GpuPaintMeshResources& src,
                            const std::array<GLint, 4>& viewport,
                            GLint draw_framebuffer,
                            bool capture, bool restore_depth = true,
                            const std::array<int, 4>* current_depth_rect = nullptr,
                            bool restore_color = true,
                            bool capture_color = true)
{
    if (src.gap_preview_active) return false;
    GLint previous_read_fbo = 0;
    GLint previous_draw_fbo = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_fbo);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_fbo);
    const GLboolean scissor_enabled = ::glIsEnabled(GL_SCISSOR_TEST);
    const auto reject = [&](GLenum prior_error, GLenum transfer_error) {
        invalidate_frame_images(src);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_frame_cache_transfer"
                << " policy=checked_color_depth_v1 mesh_idx=" << src.mesh_idx
                << " render_count=" << src.gpu_render_count
                << " capture=" << PaintProfiling::bool_flag(capture)
                << " copies_depth=" << PaintProfiling::bool_flag(capture || restore_depth)
                << " result=rejected prior_gl_error=" << prior_error << " transfer_gl_error=" << transfer_error
                << " window_fbo=" << draw_framebuffer << " cache_fbo=" << src.hover_frame_cache_fbo
                << " samples=" << src.hover_frame_cache_samples;
        });
        return false;
    };
    const auto drain_errors = []() {
        const GLenum first = ::Slic3r::GUI::paint_compute::GetError();
        if (first != GL_NO_ERROR)
            while (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) {}
        return first;
    };
    // A successful copy cannot certify a failed source draw. Reject before
    // changing bindings or copying stale pixels over the current frame.
    const GLenum prior_error = drain_errors();
    if (prior_error != GL_NO_ERROR) return reject(prior_error, GL_NO_ERROR);
    if (scissor_enabled)
        ::glDisable(GL_SCISSOR_TEST);
    // Pure cached display and inherited overlays retain the paired depth.
    // Complete source-surface composition restores color only: its depth must
    // come from this frame's source raster, not a framebuffer round trip.
    if (capture && capture_color) src.clear_color_certificate();
    const GLbitfield cache_mask =
        ((capture ? capture_color : restore_color) ? GL_COLOR_BUFFER_BIT : 0u) |
        ((capture || restore_depth) ? GL_DEPTH_BUFFER_BIT : 0u);
    if (capture) {
        ::glBindFramebuffer(GL_READ_FRAMEBUFFER, draw_framebuffer);
        ::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, src.hover_frame_cache_fbo);
        ::glBlitFramebuffer(viewport[0], viewport[1], viewport[0] + viewport[2], viewport[1] + viewport[3],
                            0, 0, viewport[2], viewport[3], cache_mask, GL_NEAREST);
    } else {
        ::glBindFramebuffer(GL_READ_FRAMEBUFFER, src.hover_frame_cache_fbo);
        ::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_framebuffer);
        if (cache_mask)
            ::glBlitFramebuffer(0, 0, viewport[2], viewport[3], viewport[0], viewport[1],
                                viewport[0] + viewport[2], viewport[1] + viewport[3],
                                cache_mask, GL_NEAREST);
        if (current_depth_rect != nullptr && !restore_depth) {
            // Preserve this frame's scene depth inside the repaint rectangle.
            // Outside it, no material pass is allowed to change cached color.
            const auto& r = *current_depth_rect;
            const auto copy_depth = [&](int x0, int y0, int x1, int y1) {
                if (x0 < x1 && y0 < y1)
                    ::glBlitFramebuffer(x0,y0,x1,y1,
                        viewport[0]+x0,viewport[1]+y0,viewport[0]+x1,viewport[1]+y1,
                        GL_DEPTH_BUFFER_BIT,GL_NEAREST);
            };
            copy_depth(0,0,viewport[2],r[1]);
            copy_depth(0,r[3],viewport[2],viewport[3]);
            copy_depth(0,r[1],r[0],r[3]);
            copy_depth(r[2],r[1],viewport[2],r[3]);
        }
    }
    ::glBindFramebuffer(GL_READ_FRAMEBUFFER, previous_read_fbo);
    ::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previous_draw_fbo);
    if (scissor_enabled)
        ::glEnable(GL_SCISSOR_TEST);
    const GLenum transfer_error = drain_errors();
    if (transfer_error != GL_NO_ERROR) return reject(GL_NO_ERROR, transfer_error);
    return true;
}

struct PendingSourceDepthRegion {
    bool valid = false;
    const char* reason = "not_requested";
    std::array<int, 4> rect{};
    std::vector<GLint> first;
    std::vector<GLsizei> count;
};

PendingSourceDepthRegion pending_source_depth_region(const GpuPaintMeshResources& src,
    const Eigen::Matrix4d& model_view, const Eigen::Matrix4d& projection,
    const std::array<GLint, 4>& viewport, uint64_t projection_signature,
    const std::vector<std::array<Vec3d, 8>>& group_corners, bool empty_candidates)
{
    PendingSourceDepthRegion result;
    result.reason = "source_or_view_unavailable";
    if (viewport[2] <= 0 || viewport[3] <= 0 || src.render_chunks.empty() ||
        src.render_chunk_facet_total != src.source_facet_count ||
        src.source_chunk_facet_texture == 0) return result;
    if (::glIsEnabled(GL_SCISSOR_TEST)) { result.reason = "caller_scissor"; return result; }
    try {
        if (group_corners.empty()) {
            result.valid = empty_candidates;
            result.reason = result.valid ? "empty" : "missing_group_bounds";
            return result;
        }
        result.rect = {viewport[2], viewport[3], 0, 0};
        for (const auto& corners : group_corners) {
            const auto box = gpu_paint_projected_corners(corners, model_view,
                projection, viewport[2], viewport[3]);
            result.rect[0] = std::min(result.rect[0], box[0]);
            result.rect[1] = std::min(result.rect[1], box[1]);
            result.rect[2] = std::max(result.rect[2], box[2]);
            result.rect[3] = std::max(result.rect[3], box[3]);
        }
        const auto& r = result.rect;
        // A wide footprint has no useful regional saving. Retain the indexed
        // full-source path, also for near-plane/invalid projection fallback.
        if (int64_t(r[2]-r[0]) * (r[3]-r[1]) * 4 >=
            int64_t(viewport[2]) * viewport[3] * 3) {
            result.reason = "footprint_limit_or_projection";
            return result;
        }
        std::vector<std::pair<int, int>> ranges;
        if (r[0] < r[2] && r[1] < r[3]) {
            if (src.source_chunk_projection_signature != projection_signature ||
                src.source_chunk_screen_bounds.size() != src.render_chunks.size()) {
                src.source_chunk_projection_signature = 0;
                src.source_chunk_screen_bounds.clear();
                src.source_chunk_screen_bounds.reserve(src.render_chunks.size());
                for (const auto& chunk : src.render_chunks)
                    src.source_chunk_screen_bounds.push_back(gpu_paint_projected_bounds(
                        chunk.bbox_local, model_view, projection, viewport[2], viewport[3]));
                src.source_chunk_projection_signature = projection_signature;
            }
            uint64_t candidate_facets = 0;
            for (size_t i = 0; i < src.render_chunks.size(); ++i) {
                const auto& chunk = src.render_chunks[i];
                if (chunk.facet_count == 0) continue;
                const auto& box = src.source_chunk_screen_bounds[i];
                if (box[0] >= r[2] || box[2] <= r[0] || box[1] >= r[3] || box[3] <= r[1]) continue;
                // Includes every potential occluder, irrespective of brush
                // bounds, facing, material, COW ownership or hierarchy state.
                ranges.emplace_back(int(chunk.first_facet*3u),
                    int((chunk.first_facet+chunk.facet_count)*3u));
                candidate_facets += chunk.facet_count;
            }
            if (candidate_facets * 4 >= src.source_facet_count * 3) {
                result.reason = "depth_candidate_limit";
                return result;
            }
        }
        gpu_paint_merge_source_ranges(ranges);
        const auto bridged_vertices = gpu_paint_bound_source_ranges(ranges, 4096u);
        result.reason = bridged_vertices ? "range_budget_coalesced" : "regional";
        for (const auto range : ranges) {
            result.first.push_back(range.first);
            result.count.push_back(range.second-range.first);
        }
        result.valid = true;
    } catch (const std::bad_alloc&) {
        result = PendingSourceDepthRegion{};
        result.reason = "allocation_failed";
    }
    return result;
}

struct PendingRepaintRanges {
    std::vector<GLint> first;
    std::vector<GLsizei> count;
    std::vector<std::array<Vec3d, 8>> corners;
};

bool pending_repaint_ranges(const GpuPaintMeshResources& src, size_t first_record, PendingRepaintRanges& result)
{
    const auto& cache = src.pending_candidate_cache;
    if (!cache.tree || cache.mesh_revision != src.mesh_revision || cache.source_upload != src.full_upload_count)
        return false;
    const auto& tree = *cache.tree;
    if (tree.chunks().size() != src.render_chunks.size() ||
        tree.facet_to_chunk().size() != src.source_facet_count) return false;
    try {
        std::vector<uint8_t> selected(tree.chunks().size(), 0u);
        GpuPaintPendingCandidateStats stats;
        size_t budget = 262144u;
        for (size_t record = first_record; record < src.pending_input_words.size()/kGpuPaintPendingRecordTexels; ++record) {
            const size_t base = record*kGpuPaintPendingRecordTexels;
            if (src.pending_input_words[base+2u][3] != 3.f) continue;
            GpuPaintPendingGroup group;
            std::copy_n(src.pending_input_words.begin()+base, kGpuPaintPendingRecordTexels, group.key.begin());
            group.low = Vec3d(group.key[0][0], group.key[0][1], group.key[0][2]);
            group.high = Vec3d(group.key[1][0], group.key[1][1], group.key[1][2]);
            for (int row = 0; row < 3; ++row)
                for (int col = 0; col < 3; ++col) group.frame(row,col) = group.key[4+row][col];
            std::array<Vec3d, 8> corners;
            const auto bounds = gpu_pending_group_local_bounds(group.low, group.high, group.frame, tree.mesh_bbox(), &corners);
            if (!bounds.defined) return false;
            result.corners.push_back(corners);
            gpu_paint_select_pending_group(tree, group, selected, budget, stats);
        }
        std::vector<std::pair<int, int>> ranges;
        for (size_t i = 0; i < selected.size(); ++i) {
            if (!selected[i]) continue;
            const auto& chunk = src.render_chunks[i];
            if (chunk.facet_count)
                ranges.emplace_back(int(chunk.first_facet*3u), int((chunk.first_facet+chunk.facet_count)*3u));
        }
        gpu_paint_merge_source_ranges(ranges);
        gpu_paint_bound_source_ranges(ranges, 4096u);
        for (const auto& range : ranges) {
            result.first.push_back(range.first);
            result.count.push_back(range.second-range.first);
        }
        return true;
    } catch (const std::bad_alloc&) { return false; }
}

bool should_log_render_frame(const GpuPaintMeshResources& src, uint64_t cpu_total_us)
{
    constexpr size_t kAlwaysProfileSourceFacetThreshold = 2000000u;
    constexpr uint64_t kSlowRenderFrameThresholdUs = 2000u;
    constexpr uint64_t kInitialRenderFrameLogCount = 120u;
    constexpr uint64_t kPeriodicRenderFrameLogStride = 60u;

    return src.source_facet_count >= kAlwaysProfileSourceFacetThreshold ||
           cpu_total_us >= kSlowRenderFrameThresholdUs ||
           src.gpu_render_count <= kInitialRenderFrameLogCount ||
           (kPeriodicRenderFrameLogStride != 0 && src.gpu_render_count % kPeriodicRenderFrameLogStride == 0);
}



bool should_sample_render_visibility(const GpuPaintMeshResources& src)
{
    if (src.render_chunks.empty() || src.source_facet_count < kRenderVisibilitySampleSourceFacetThreshold)
        return false;
    if (src.gpu_render_count <= kRenderVisibilityWarmupFrames)
        return true;
    return kRenderVisibilitySampleStride != 0 && src.gpu_render_count % kRenderVisibilitySampleStride == 0;
}

bool bbox_intersects_clip_frustum(const Eigen::Matrix4d& mvp, const BoundingBoxf3& bbox)
{
    bool outside_left = true;
    bool outside_right = true;
    bool outside_bottom = true;
    bool outside_top = true;
    bool outside_near = true;
    bool outside_far = true;

    for (int x = 0; x < 2; ++x) {
        for (int y = 0; y < 2; ++y) {
            for (int z = 0; z < 2; ++z) {
                const double px = x == 0 ? bbox.min.x() : bbox.max.x();
                const double py = y == 0 ? bbox.min.y() : bbox.max.y();
                const double pz = z == 0 ? bbox.min.z() : bbox.max.z();
                const Eigen::Vector4d clip = mvp * Eigen::Vector4d(px, py, pz, 1.0);
                const double w = clip.w();
                outside_left   = outside_left   && clip.x() < -w;
                outside_right  = outside_right  && clip.x() >  w;
                outside_bottom = outside_bottom && clip.y() < -w;
                outside_top    = outside_top    && clip.y() >  w;
                outside_near   = outside_near   && clip.z() < -w;
                outside_far    = outside_far    && clip.z() >  w;
            }
        }
    }

    return !(outside_left || outside_right || outside_bottom || outside_top || outside_near || outside_far);
}

GpuPaintRenderVisibilityStats collect_render_visibility_stats(
    const GpuPaintMeshResources& src,
    const Transform3d&           trafo_matrix)
{
    GpuPaintRenderVisibilityStats stats = src.last_render_visibility_stats;
    stats.sampled_this_frame = false;

    if (src.render_chunks.empty()) {
        stats.valid = false;
        stats.chunk_count = 0;
        stats.visible_chunk_count = 0;
        stats.total_facet_count = 0;
        stats.visible_facet_count = 0;
        return stats;
    }

    if (!should_sample_render_visibility(src)) {
        if (!stats.valid) {
            stats.chunk_count = static_cast<uint32_t>(src.render_chunks.size());
            stats.total_facet_count = src.render_chunk_facet_total;
        }
        return stats;
    }

    stats = GpuPaintRenderVisibilityStats();
    stats.valid = true;
    stats.sampled_this_frame = true;
    stats.sample_render_count = src.gpu_render_count;
    stats.chunk_count = static_cast<uint32_t>(src.render_chunks.size());
    stats.total_facet_count = src.render_chunk_facet_total;

    const Plater* plater = wxGetApp().plater();
    if (plater == nullptr) {
        stats.valid = false;
        src.last_render_visibility_stats = stats;
        return stats;
    }

    const Camera& camera = plater->get_camera();
    const Eigen::Matrix4d mvp = camera.get_projection_matrix().matrix() * camera.get_view_matrix().matrix() * trafo_matrix.matrix();
    for (const GpuPaintRenderChunk& chunk : src.render_chunks) {
        if (!bbox_intersects_clip_frustum(mvp, chunk.bbox_local))
            continue;
        ++stats.visible_chunk_count;
        stats.visible_facet_count += chunk.facet_count;
    }

    src.last_render_visibility_stats = stats;
    return stats;
}

void build_render_chunk_stats(GpuPaintMeshResources& dst, const Slic3r::MeshChunkTree* chunk_tree)
{
    dst.render_chunks.clear();
    dst.render_chunk_facet_total = 0;
    dst.source_chunk_projection_signature = 0;
    dst.source_chunk_screen_bounds.clear();
    dst.last_render_visibility_stats = GpuPaintRenderVisibilityStats();

    if (chunk_tree == nullptr || chunk_tree->chunks().empty())
        return;

    dst.render_chunks.reserve(chunk_tree->chunks().size());
    for (const PaintChunk& chunk : chunk_tree->chunks()) {
        GpuPaintRenderChunk render_chunk;
        render_chunk.bbox_local = chunk.bbox_local;
        render_chunk.facet_count = static_cast<uint32_t>(chunk.facet_indices.size());
        render_chunk.first_facet = uint32_t(dst.render_chunk_facet_total);
        dst.render_chunk_facet_total += render_chunk.facet_count;
        dst.render_chunks.emplace_back(std::move(render_chunk));
    }
}

bool render_timer_query_supported()
{
    return GLAD_GL_VERSION_3_3;
}

bool ensure_render_timer_queries(const GpuPaintMeshResources& src)
{
    if (src.render_timer_initialized)
        return src.render_timer_supported;

    src.render_timer_initialized = true;
    src.render_timer_supported = render_timer_query_supported();
    if (!src.render_timer_supported)
        return false;

    for (GpuPaintRenderTimerQuery& query : src.render_timer_queries) {
        if (query.id == 0)
            ::glGenQueries(1, &query.id);
        if (query.id == 0)
            src.render_timer_supported = false;
    }

    return src.render_timer_supported;
}

void poll_page_draw_timings(const GpuPaintMeshResources& src)
{
    for (auto& frame : src.page_draw_timing_frames) {
        if (!frame.pending) continue;
        bool available = true;
        for (uint32_t i = 0u; i < frame.count * 2u; ++i) {
            GLuint ready = GL_FALSE;
            ::glGetQueryObjectuiv(frame.ids[i], GL_QUERY_RESULT_AVAILABLE, &ready);
            if (ready != GL_TRUE) { available = false; break; }
        }
        if (!available) continue;
        constexpr size_t stage_count = static_cast<size_t>(GpuPaintPageDrawStage::Count);
        std::array<uint64_t, stage_count> ns{};
        std::array<uint32_t, stage_count> counts{};
        bool valid = true;
        for (uint32_t i = 0u; i < frame.count; ++i) {
            GLuint64 begin = 0u, end = 0u;
            ::glGetQueryObjectui64v(frame.ids[i * 2u], GL_QUERY_RESULT, &begin);
            ::glGetQueryObjectui64v(frame.ids[i * 2u + 1u], GL_QUERY_RESULT, &end);
            const size_t stage = static_cast<size_t>(frame.stages[i]);
            if (end < begin) valid = false;
            else ns[stage] += end - begin;
            ++counts[stage];
        }
        PaintProfiling::log_timing([&](auto& log) {
            log << "phase=gpu_paint_page_draw_gpu_timing result=observed"
                << " mesh_idx=" << src.mesh_idx << " stroke_id=" << frame.stroke_id
                << " render_count=" << frame.render_count << " observed_render_count=" << src.gpu_render_count
                << " archive_revision=" << frame.archive_revision
                << " publication_serial=" << frame.publication_serial << " working_revision=" << frame.working_revision
                << " valid=" << (valid ? 1 : 0) << " complete=" << (valid && frame.dropped == 0u ? 1 : 0)
                << " segments=" << frame.count << " dropped_segments=" << frame.dropped;
            const char* names[] = {"base", "paint", "probe_base", "probe_paint", "page_prepare", "source_body", "pending"};
            for (size_t i = 0u; i < stage_count; ++i)
                log << " " << names[i] << "_gpu_interval_us=" << ns[i] / 1000u
                    << " " << names[i] << "_samples=" << counts[i];
            log << " gpu_completion_wait=0";
        });
        frame.pending = false;
    }
}

class PageDrawTimingScope {
public:
    GpuPaintPageDrawTimingFrame* frame = nullptr;
    explicit PageDrawTimingScope(const GpuPaintMeshResources& src, uint64_t stroke,
        uint64_t archive_revision, uint64_t publication, uint64_t working, bool eligible) : m_src(src)
    {
        if (!eligible || !gpu_paint_page_draw_trace_enabled() || !GLAD_GL_VERSION_3_3) return;
        auto& next = src.page_draw_timing_frames[src.page_draw_timing_next];
        if (next.pending) {
            PaintProfiling::log_timing([&](auto& log) {
                log << "phase=gpu_paint_page_draw_gpu_timing result=unavailable reason=ring_busy"
                    << " mesh_idx=" << src.mesh_idx << " stroke_id=" << stroke
                    << " render_count=" << src.gpu_render_count;
            });
            return;
        }
        // Intervals can start inside both the elapsed and samples-passed
        // queries. Allocate the trace ring slot before either query starts.
        if (!next.ids.front()) {
            ::glGenQueries(GLsizei(next.ids.size()), next.ids.data());
            if (!next.ids.front()) return;
        }
        next.count = next.dropped = 0u;
        next.render_count = src.gpu_render_count; next.stroke_id = stroke;
        next.archive_revision = archive_revision; next.publication_serial = publication;
        next.working_revision = working;
        frame = &next;
    }
    ~PageDrawTimingScope()
    {
        if (!frame) return;
        frame->pending = frame->count != 0u;
        PaintProfiling::log_timing([&](auto& log) {
            log << "phase=gpu_paint_page_draw_gpu_timing result=queued"
                << " mesh_idx=" << m_src.mesh_idx << " stroke_id=" << frame->stroke_id
                << " render_count=" << frame->render_count << " segments=" << frame->count
                << " dropped_segments=" << frame->dropped << " gpu_completion_wait=0";
        });
        m_src.page_draw_timing_next = (m_src.page_draw_timing_next + 1u) %
            static_cast<uint32_t>(m_src.page_draw_timing_frames.size());
    }
private:
    const GpuPaintMeshResources& m_src;
};

class PageDrawGpuInterval {
public:
    PageDrawGpuInterval(PageDrawTimingScope& scope, GpuPaintPageDrawStage stage)
    {
        auto* frame = scope.frame;
        if (!frame) return;
        if (frame->count == frame->max_segments) { ++frame->dropped; return; }
        const uint32_t i = frame->count;
        if (!frame->ids[i * 2u] || !frame->ids[i * 2u + 1u]) { ++frame->dropped; return; }
        frame->stages[i] = stage;
        end_query = frame->ids[i * 2u + 1u];
        ::glQueryCounter(frame->ids[i * 2u], GL_TIMESTAMP);
        ++frame->count;
    }
    ~PageDrawGpuInterval() { if (end_query) ::glQueryCounter(end_query, GL_TIMESTAMP); }
private:
    GLuint end_query = 0u;
};

void poll_render_timer_queries(const GpuPaintMeshResources& src)
{
    poll_page_draw_timings(src);
    if (!ensure_render_timer_queries(src))
        return;

    for (GpuPaintRenderTimerQuery& query : src.render_timer_queries) {
        if (!query.pending || query.id == 0)
            continue;

        GLuint available = GL_FALSE;
        ::glGetQueryObjectuiv(query.id, GL_QUERY_RESULT_AVAILABLE, &available);
        if (available != GL_TRUE)
            continue;

        GLuint64 elapsed_ns = 0;
        ::glGetQueryObjectui64v(query.id, GL_QUERY_RESULT, &elapsed_ns);
        src.last_gpu_draw_time_us = static_cast<uint64_t>(elapsed_ns / 1000ull);
        src.last_gpu_draw_time_render_count = query.render_count;
        ++src.render_timer_sample_count;
        query.pending = false;
        query.render_count = 0;
    }
}

bool begin_render_timer_query(const GpuPaintMeshResources& src)
{
    poll_render_timer_queries(src);
    if (!src.render_timer_supported)
        return false;

    GpuPaintRenderTimerQuery& query = src.render_timer_queries[src.render_timer_next_query % src.render_timer_queries.size()];
    if (query.pending || query.id == 0) {
        ++src.render_timer_unavailable_count;
        return false;
    }

    query.pending = true;
    query.render_count = src.gpu_render_count;
    ::glBeginQuery(GL_TIME_ELAPSED, query.id);
    return true;
}

void end_render_timer_query(const GpuPaintMeshResources& src, bool active)
{
    if (!active)
        return;

    ::glEndQuery(GL_TIME_ELAPSED);
    src.render_timer_next_query = (src.render_timer_next_query + 1u) % static_cast<uint32_t>(src.render_timer_queries.size());
}

void release_render_timer_queries(GpuPaintMeshResources& dst)
{
    for (auto& frame : dst.page_draw_timing_frames) {
        for (GLuint id : frame.ids) if (id) ::glDeleteQueries(1, &id);
        frame = {};
    }
    dst.page_draw_timing_next = 0u;
    for (GpuPaintRenderTimerQuery& query : dst.render_timer_queries) {
        if (query.id != 0)
            ::glDeleteQueries(1, &query.id);
        query = GpuPaintRenderTimerQuery();
    }

    dst.render_timer_initialized = false;
    dst.render_timer_supported = false;
    dst.render_timer_next_query = 0;
    dst.render_timer_sample_count = 0;
    dst.render_timer_unavailable_count = 0;
    dst.last_gpu_draw_time_us = 0;
    dst.last_gpu_draw_time_render_count = 0;
}

void drain_stale_hierarchy_lookup_gl_errors();
bool consume_hierarchy_lookup_gl_operation_errors();

bool ensure_render_coverage_queries(const GpuPaintMeshResources& src)
{
    if (src.render_coverage_initialized)
        return src.render_coverage_supported;

    src.render_coverage_initialized = true;
    src.render_coverage_supported =
        GLAD_GL_VERSION_1_5;
    if (!src.render_coverage_supported)
        return false;

    for (GpuPaintRenderCoverageQuery& query : src.render_coverage_queries) {
        if (query.id == 0u) {
            drain_stale_hierarchy_lookup_gl_errors();
            ::glGenQueries(1, &query.id);
            if (!consume_hierarchy_lookup_gl_operation_errors())
                query.id = 0u;
        }
        if (query.id == 0u)
            src.render_coverage_supported = false;
    }
    return src.render_coverage_supported;
}

void poll_render_coverage_queries(const GpuPaintMeshResources& src)
{
    if (!ensure_render_coverage_queries(src))
        return;

    for (GpuPaintRenderCoverageQuery& query : src.render_coverage_queries) {
        if (!query.pending || query.id == 0u)
            continue;

        GLuint available = GL_FALSE;
        drain_stale_hierarchy_lookup_gl_errors();
        ::glGetQueryObjectuiv(query.id, GL_QUERY_RESULT_AVAILABLE, &available);
        if (!consume_hierarchy_lookup_gl_operation_errors()) {
            query.pending = false;
            ++src.render_coverage_unavailable_count;
            continue;
        }
        if (available != GL_TRUE)
            continue;

        GLuint samples_passed = 0u;
        drain_stale_hierarchy_lookup_gl_errors();
        ::glGetQueryObjectuiv(query.id, GL_QUERY_RESULT, &samples_passed);
        if (!consume_hierarchy_lookup_gl_operation_errors()) {
            query.pending = false;
            ++src.render_coverage_unavailable_count;
            continue;
        }
        ++src.render_coverage_sample_count;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_live_frame_coverage"
                << " mesh_idx=" << src.mesh_idx
                << " stroke_id=" << query.stroke_id
                << " submitted_render_count=" << query.render_count
                << " observed_render_count=" << src.gpu_render_count
                << " result_lag_frames="
                << (src.gpu_render_count >= query.render_count ?
                    src.gpu_render_count - query.render_count : 0u)
                << " input_signature=" << query.input_signature
                << " hierarchy_publication_serial="
                << query.publication_serial
                << " hierarchy_working_revision="
                << query.working_revision
                << " samples_passed=" << samples_passed
                << " coverage_sample_count="
                << src.render_coverage_sample_count;
        });
        query.pending = false;
        query.render_count = 0u;
        query.stroke_id = 0u;
        query.input_signature = 0u;
        query.publication_serial = 0u;
        query.working_revision = 0u;
    }
}

bool begin_render_coverage_query(
    const GpuPaintMeshResources& src,
    uint64_t                     stroke_id,
    uint64_t                     input_signature,
    const GpuPaintPersistentHierarchyGlView& hierarchy_view)
{
    if (stroke_id == 0u)
        return false;
    poll_render_coverage_queries(src);
    if (!src.render_coverage_supported)
        return false;

    GpuPaintRenderCoverageQuery& query =
        src.render_coverage_queries[
            src.render_coverage_next_query %
            src.render_coverage_queries.size()];
    if (query.active || query.pending || query.id == 0u) {
        ++src.render_coverage_unavailable_count;
        return false;
    }

    query.active = true;
    query.render_count = src.gpu_render_count;
    query.stroke_id = stroke_id;
    query.input_signature = input_signature;
    query.publication_serial = hierarchy_view.publication_serial;
    query.working_revision = hierarchy_view.working_revision;
    drain_stale_hierarchy_lookup_gl_errors();
    ::glBeginQuery(GL_SAMPLES_PASSED, query.id);
    if (!consume_hierarchy_lookup_gl_operation_errors()) {
        query.active = false;
        ++src.render_coverage_unavailable_count;
        return false;
    }
    return true;
}

void end_render_coverage_query(
    const GpuPaintMeshResources& src,
    bool                         active)
{
    if (!active)
        return;
    GpuPaintRenderCoverageQuery& query =
        src.render_coverage_queries[
            src.render_coverage_next_query %
            src.render_coverage_queries.size()];
    drain_stale_hierarchy_lookup_gl_errors();
    ::glEndQuery(GL_SAMPLES_PASSED);
    const bool ended_without_error =
        consume_hierarchy_lookup_gl_operation_errors();
    query.active = false;
    query.pending = ended_without_error;
    if (!ended_without_error)
        ++src.render_coverage_unavailable_count;
    src.render_coverage_next_query =
        (src.render_coverage_next_query + 1u) %
        static_cast<uint32_t>(src.render_coverage_queries.size());
}

// These queries never select a visible result. They compare the same frozen
// input/source geometry on one framebuffer, without color or depth writes.
// A later frame polls availability; no fence wait or pixel readback is used.
void poll_pending_composite_probe(const GpuPaintMeshResources& src)
{
    auto& probe = src.pending_composite_probe;
    if (!probe.pending) return;
    for (GLuint id : probe.ids) {
        GLuint available = GL_FALSE;
        drain_stale_hierarchy_lookup_gl_errors();
        ::glGetQueryObjectuiv(id, GL_QUERY_RESULT_AVAILABLE, &available);
        if (!consume_hierarchy_lookup_gl_operation_errors()) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_pending_composite_probe policy=coverage_differential_v1"
                    << " mesh_idx=" << src.mesh_idx << " stroke_id=" << probe.stroke_id
                    << " submitted_render_count=" << probe.render_count
                    << " result=availability_failed";
            });
            probe.pending = false;
            return;
        }
        if (available != GL_TRUE) return;
    }
    std::array<GLuint64, 5> samples{};
    bool okay = true;
    for (size_t i = 0; i < samples.size(); ++i) {
        ::glGetQueryObjectui64v(probe.ids[i], GL_QUERY_RESULT, &samples[i]);
        okay = consume_hierarchy_lookup_gl_operation_errors() && okay;
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_pending_composite_probe policy=coverage_differential_v1"
            << " mesh_idx=" << src.mesh_idx << " stroke_id=" << probe.stroke_id
            << " submitted_render_count=" << probe.render_count
            << " observed_render_count=" << src.gpu_render_count
            << " stage=" << (probe.stage == 1u ? "drag" : "queued")
            << " cached=" << PaintProfiling::bool_flag(probe.cached)
            << " input_revision=" << probe.input_revision << " input_records=" << probe.input_records
            << " result=" << (okay ? "ready" : "query_failed")
            << " normal_equal=" << samples[0] << " bounds_bypassed_equal=" << samples[1]
            << " facing_bypassed_equal=" << samples[2] << " normal_lequal=" << samples[3]
            << " source_closer_than_depth=" << samples[4]
            << " color_write=0 depth_write=0 authority_mutated=0";
    });
    probe.pending = false;
}

bool begin_pending_composite_probe(const GpuPaintMeshResources& src, uint64_t stroke_id,
    bool cached, bool shader_supported)
{
    auto& probe = src.pending_composite_probe;
    if (!PaintProfiling::enabled() || !GLAD_GL_VERSION_3_3 || !shader_supported ||
        stroke_id == 0u || probe.pending || src.pending_input_upload_failed ||
        src.source_facet_count > 1000000u)
        return false;
    const uint32_t stage = src.pending_input_live_stroke_id == stroke_id ? 1u : 2u;
    const size_t records = src.pending_input_words.size() / kGpuPaintPendingRecordTexels;
    if (records < (stage == 1u ? 16u : 1u) || records > 512u) return false;
    if (probe.budget_stroke_id != stroke_id) {
        probe.budget_stroke_id = stroke_id;
        probe.budget_stage_mask = 0u;
    }
    if ((probe.budget_stage_mask & stage) != 0u) return false;
    probe.budget_stage_mask |= stage; // at most once during drag and once after adoption
    GLint active_query = 0;
    drain_stale_hierarchy_lookup_gl_errors();
    ::glGetQueryiv(GL_SAMPLES_PASSED, GL_CURRENT_QUERY, &active_query);
    if (!consume_hierarchy_lookup_gl_operation_errors() || active_query != 0) return false;
    for (GLuint& id : probe.ids) {
        if (id == 0u) ::glGenQueries(1, &id);
        if (id == 0u || !consume_hierarchy_lookup_gl_operation_errors()) return false;
    }
    probe.stroke_id = stroke_id;
    probe.render_count = src.gpu_render_count;
    probe.input_revision = src.pending_input_revision;
    probe.input_records = records;
    probe.stage = stage;
    probe.cached = cached;
    return true;
}

void release_render_coverage_queries(GpuPaintMeshResources& dst)
{
    for (GpuPaintRenderCoverageQuery& query : dst.render_coverage_queries) {
        if (query.active) {
            ::glEndQuery(GL_SAMPLES_PASSED);
            query.active = false;
        }
        if (query.id != 0u)
            ::glDeleteQueries(1, &query.id);
        query = GpuPaintRenderCoverageQuery {};
    }
    for (GLuint id : dst.pending_composite_probe.ids)
        if (id != 0u) ::glDeleteQueries(1, &id);
    dst.pending_composite_probe = GpuPaintPendingCompositeProbe{};
    dst.render_coverage_initialized = false;
    dst.render_coverage_supported = false;
    dst.render_coverage_next_query = 0u;
    dst.render_coverage_sample_count = 0u;
    dst.render_coverage_unavailable_count = 0u;
    dst.live_render_trace_count = 0u;
    dst.live_render_last_stroke_id = 0u;
    dst.live_render_last_input_signature = 0u;
    dst.live_render_last_gl_state_hash = 0u;
    dst.live_route_trace_count = 0u;
}
// OpenGL owns one error queue per context rather than per operation. Every
// checked query operation therefore drains errors left by unrelated renderer
// work before issuing its command, then consumes only errors produced by that
// command. Drained errors are deliberately not attributed to hierarchy lookup.
void drain_stale_hierarchy_lookup_gl_errors()
{
    while (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) {}
}

bool consume_hierarchy_lookup_gl_operation_errors()
{
    bool succeeded = true;
    while (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR)
        succeeded = false;
    return succeeded;
}

// A hierarchy image is immutable after READY publication, so one completed
// fault-only raster query is retained as the probe result for that exact tuple.
// Query polling never waits; a nonzero result (or query API failure) latches
// whole-mesh Legacy fallback until another tuple is published.
bool ensure_hierarchy_lookup_fault_query(const GpuPaintMeshResources& src)
{
    GpuPaintHierarchyLookupFaultQuery& query =
        src.hierarchy_lookup_fault_query;
    if (query.id != 0u)
        return true;
    if (!(GLAD_GL_VERSION_1_5))
        return false;

    GLuint generated_id = 0u;
    drain_stale_hierarchy_lookup_gl_errors();
    ::glGenQueries(1, &generated_id);
    const bool generated_without_error =
        consume_hierarchy_lookup_gl_operation_errors();
    if (!generated_without_error || generated_id == 0u) {
        // glGenQueries may have returned a name before reporting an operation
        // fault. Do not retain that ambiguous name as owned state.
        if (generated_id != 0u) {
            drain_stale_hierarchy_lookup_gl_errors();
            ::glDeleteQueries(1, &generated_id);
            (void)consume_hierarchy_lookup_gl_operation_errors();
        }
        query.id = 0u;
        return false;
    }

    query.id = generated_id;
    return true;
}

void latch_hierarchy_lookup_fault(
    const GpuPaintMeshResources& src,
    const GpuPaintHierarchyLookupFaultQuery& query,
    const char* reason = "query_gl_error", GLuint failed_samples = 0u)
{
    src.hierarchy_lookup_fault_latched = true;
    src.hierarchy_lookup_fault_publication_serial =
        query.publication_serial;
    src.hierarchy_lookup_fault_working_revision =
        query.working_revision;
    src.hierarchy_lookup_fault_logical_hash = query.logical_hash;
    ++src.hierarchy_lookup_fault_count;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_hierarchy_lookup_fault"
            << " mesh_idx=" << src.mesh_idx
            << " publication_serial=" << query.publication_serial
            << " working_revision=" << query.working_revision
            << " logical_hash=" << query.logical_hash
            << " fault_count=" << src.hierarchy_lookup_fault_count
            << " reason=" << reason
            << " failed_samples=" << failed_samples
            << " segment=" << query.segments_polled
            << " segments=" << query.segment_count
            << " archive_root_first=" << query.segment_roots[
                std::min(query.segments_polled, query.max_segments - 1u)][0]
            << " archive_root_count=" << query.segment_roots[
                std::min(query.segments_polled, query.max_segments - 1u)][1]
            << " detail_capture=" << query.detail_enabled
            << " detail_status=" << query.detail_status;
    });
}

constexpr GLuint kHierarchyFaultDetailBinding = 7u;
constexpr size_t kHierarchyFaultDetailWords = 32u;

const char* hierarchy_lookup_fault_detail_reason(uint32_t reason)
{
    switch (reason) {
    case 1u: return "invalid_interface";
    case 2u: return "root_not_ready";
    case 3u: return "invalid_barycentric";
    case 4u: return "invalid_slot_address";
    case 5u: return "slot_unmapped_or_out_of_range";
    case 6u: return "generation_mismatch";
    case 7u: return "slot_not_ready";
    case 8u: return "child_not_ready";
    case 9u: return "depth_limit";
    default: return "no_record";
    }
}

void poll_hierarchy_lookup_fault_details(const GpuPaintMeshResources& src)
{
    auto& query = src.hierarchy_lookup_fault_query;
    if (!query.detail_fence || query.active || query.pending) return;
    const GLenum ready = ::Slic3r::GUI::paint_compute::ClientWaitSync(query.detail_fence, 0u, 0u);
    if (ready == GL_TIMEOUT_EXPIRED) return;
    ::Slic3r::GUI::paint_compute::DeleteSync(query.detail_fence);
    query.detail_fence = nullptr;
    if (!query.lookup_failed) return;
    std::array<uint32_t, kHierarchyFaultDetailWords> words {};
    bool readable = ready == GL_ALREADY_SIGNALED || ready == GL_CONDITION_SATISFIED;
    if (readable) {
        GLint old_buffer = 0;
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_COPY_READ_BUFFER_BINDING, &old_buffer);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, query.detail_buffer);
        ::Slic3r::GUI::paint_compute::GetBufferSubData(GL_COPY_READ_BUFFER, 0, sizeof(words), words.data());
        readable = consume_hierarchy_lookup_gl_operation_errors();
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, GLuint(old_buffer));
    }
    float bary[3] {};
    std::memcpy(bary, words.data() + 14u, sizeof(bary));
    // The first failing shader invocation is diagnostic, not an authority
    // certificate. On a depth-tested pass it may precede late fragment tests;
    // only the original samples-passed query determines whether to latch.
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_hierarchy_lookup_fault_detail"
            << " mesh_idx=" << src.mesh_idx
            << " publication_serial=" << query.publication_serial
            << " working_revision=" << query.working_revision
            << " logical_hash=" << query.logical_hash
            << " readable=" << readable << " claimed=" << words[0]
            << " reason=" << hierarchy_lookup_fault_detail_reason(words[1])
            << " source_facet=" << words[2] << " depth=" << words[3]
            << " virtual_slot=" << words[4] << " expected_generation=" << words[5]
            << " observed_generation=" << words[6] << " observed_tag=" << words[7]
            << " path_low=" << words[8] << " path_high=" << words[9]
            << " root_state=" << words[10] << " root_tag=" << words[11]
            << " root_slot=" << words[12] << " root_generation=" << words[13]
            << " bary_x=" << bary[0] << " bary_y=" << bary[1] << " bary_z=" << bary[2]
            << " bary_x_bits=" << words[14] << " bary_y_bits=" << words[15]
            << " bary_z_bits=" << words[16]
            << " pixel_x=" << words[17] << " pixel_y=" << words[18]
            << " segment=" << words[19] << " parent_base=" << words[20]
            << " cow_base=" << words[21] << " page_capacity=" << words[22]
            << " parent_page_count=" << words[23]
            << " archive_block=" << words[24] << " physical_cache_slot=" << words[25]
            << " local_slot=" << words[26] << " parent_draw=" << words[27]
            << " override_index=" << words[28]
            << " archive_root_first=" << words[29] << " archive_root_count=" << words[30]
            << " region=" << words[31]
            << " readback_bytes=" << (readable ? sizeof(words) : 0u)
            << " witness=first_shader_failure validation=samples_passed";
    });
}

void prepare_hierarchy_lookup_fault_details(const GpuPaintMeshResources& src)
{
    auto& query = src.hierarchy_lookup_fault_query;
    query.detail_enabled = false;
    query.lookup_failed = false;
    query.detail_status = "context_below_gl43";
    if (!GLAD_GL_VERSION_4_3) return;
    auto* shader = wxGetApp().get_current_shader();
    query.detail_status = "diagnostic_shader_unavailable";
    if (!shader || shader->get_uniform_location("gpu_paint_fault_details_enabled") < 0)
        return;
    const GLuint block = ::Slic3r::GUI::paint_compute::GetProgramResourceIndex(shader->get_id(),
        GL_SHADER_STORAGE_BLOCK, "PaintLookupFaultDetails");
    query.detail_status = "storage_block_unavailable";
    if (block == GL_INVALID_INDEX) return;
    GLint max_bindings = 0, old_buffer = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &max_bindings);
    query.detail_status = "storage_binding_limit";
    if (max_bindings <= GLint(kHierarchyFaultDetailBinding)) return;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &old_buffer);
    drain_stale_hierarchy_lookup_gl_errors();
    // The enclosing draw binding owns valid backing for every visible draw.
    // Reset failure disables only this optional witness; deleting that live
    // buffer here would leave the ordinary shader's active SSBO unbound.
    if (query.detail_buffer != 0u) {
        const std::array<uint32_t, kHierarchyFaultDetailWords> zero {};
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, query.detail_buffer);
        ::Slic3r::GUI::paint_compute::BufferSubData(GL_COPY_WRITE_BUFFER, 0, sizeof(zero), zero.data());
        ::glShaderStorageBlockBinding(shader->get_id(), block, kHierarchyFaultDetailBinding);
        query.detail_enabled = consume_hierarchy_lookup_gl_operation_errors();
    }
    query.detail_status = query.detail_enabled ? "enabled" :
        (query.detail_buffer == 0u ? "storage_buffer_unavailable" : "storage_reset_gl_error");
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, GLuint(old_buffer));
}

void poll_hierarchy_lookup_fault_query(const GpuPaintMeshResources& src)
{
    GpuPaintHierarchyLookupFaultQuery& query =
        src.hierarchy_lookup_fault_query;
    poll_hierarchy_lookup_fault_details(src);
    if (!query.pending || query.id == 0u)
        return;

    if (query.active || query.segments_ended != query.segment_count) return;
    while (query.segments_polled < query.segment_count) {
        const uint32_t index = query.segments_polled;
        const GLuint id = index == 0u ? query.id : query.segment_ids[index - 1u];
        GLuint available = GL_FALSE;
        drain_stale_hierarchy_lookup_gl_errors();
        ::glGetQueryObjectuiv(id, GL_QUERY_RESULT_AVAILABLE, &available);
        if (!consume_hierarchy_lookup_gl_operation_errors()) {
            query.pending = false;
            query.completed = true;
            latch_hierarchy_lookup_fault(src, query);
            return;
        }
        if (available != GL_TRUE) return;
        GLuint samples = 0u;
        ::glGetQueryObjectuiv(id, GL_QUERY_RESULT, &samples);
        const bool okay = consume_hierarchy_lookup_gl_operation_errors();
        if (!okay || samples != 0u) {
            query.pending = false;
            query.completed = true;
            query.lookup_failed = okay && samples != 0u;
            latch_hierarchy_lookup_fault(src, query,
                okay ? "lookup_failed" : "query_gl_error", samples);
            poll_hierarchy_lookup_fault_details(src);
            return;
        }
        ++query.segments_polled;
    }
    query.pending = false;
    query.completed = true;
}

bool hierarchy_lookup_fault_latched_for_view(
    const GpuPaintMeshResources& src,
    const GpuPaintPersistentHierarchyGlView& view)
{
    poll_hierarchy_lookup_fault_query(src);
    return src.lookup_fault_blocks_view(view);
}

bool prepare_hierarchy_lookup_fault_query(
    const GpuPaintMeshResources& src,
    const GpuPaintPersistentHierarchyGlView& view,
    uint32_t segments)
{
    poll_hierarchy_lookup_fault_query(src);
    GpuPaintHierarchyLookupFaultQuery& query =
        src.hierarchy_lookup_fault_query;
    if (!gpu_paint_hierarchy_fault_probe_should_begin(
            query,
            view.publication_serial,
            view.working_revision,
            view.logical_hash))
        return false;
    // At most one query may be in flight, and a completed exact-tuple query is
    // not repeated. This removes the per-frame hidden full-mesh draw while a
    // new immutable publication/revision/hash still receives a fresh probe.
    if (!ensure_hierarchy_lookup_fault_query(src)) {
        query.publication_serial = view.publication_serial;
        query.working_revision = view.working_revision;
        query.logical_hash = view.logical_hash;
        query.completed = true;
        latch_hierarchy_lookup_fault(src, query);
        return false;
    }

    // Allocation failure falls back to the original single full probe before
    // any drawing. Never certify a partially allocated segmented probe.
    segments = std::max(1u, std::min(segments, GpuPaintHierarchyLookupFaultQuery::max_segments));
    for (uint32_t i = 1u; i < segments; ++i) {
        if (query.segment_ids[i - 1u] != 0u) continue;
        drain_stale_hierarchy_lookup_gl_errors();
        ::glGenQueries(1, &query.segment_ids[i - 1u]);
        const bool okay = consume_hierarchy_lookup_gl_operation_errors();
        if (!okay || query.segment_ids[i - 1u] == 0u) {
            if (query.segment_ids[i - 1u] != 0u)
                ::glDeleteQueries(1, &query.segment_ids[i - 1u]);
            query.segment_ids[i - 1u] = 0u;
            (void)consume_hierarchy_lookup_gl_operation_errors();
            segments = 1u;
            break;
        }
    }
    query.segment_count = segments;
    query.segment_roots = {};
    prepare_hierarchy_lookup_fault_details(src);
    query.segments_ended = query.segments_polled = 0u;
    query.publication_serial = view.publication_serial;
    query.working_revision = view.working_revision;
    query.logical_hash = view.logical_hash;
    query.completed = false;
    return true;
}

bool begin_hierarchy_lookup_fault_query(const GpuPaintMeshResources& src)
{
    auto& query = src.hierarchy_lookup_fault_query;
    drain_stale_hierarchy_lookup_gl_errors();
    ::glBeginQuery(GL_SAMPLES_PASSED, query.id);
    if (!consume_hierarchy_lookup_gl_operation_errors()) {
        query.active = false;
        query.pending = false;
        query.completed = true;
        latch_hierarchy_lookup_fault(src, query);
        return false;
    }
    query.active = true;
    query.pending = false;
    return true;
}

void end_hierarchy_lookup_fault_query(
    const GpuPaintMeshResources& src,
    bool active)
{
    if (!active)
        return;

    GpuPaintHierarchyLookupFaultQuery& query =
        src.hierarchy_lookup_fault_query;
    if (!query.active) {
        query.pending = false;
        query.completed = true;
        latch_hierarchy_lookup_fault(src, query);
        return;
    }

    drain_stale_hierarchy_lookup_gl_errors();
    ::glEndQuery(GL_SAMPLES_PASSED);
    const bool ended_without_error =
        consume_hierarchy_lookup_gl_operation_errors();
    query.active = false;
    query.pending = ended_without_error;
    if (ended_without_error) ++query.segments_ended;
    if (!ended_without_error) {
        query.completed = true;
        latch_hierarchy_lookup_fault(src, query);
    }
}

// The scope owns only the begin/end interval; the query object remains owned by
// GpuPaintMeshResources. finish() ends before renderer state is restored, while
// the destructor is the no-throw safety net for every early/exceptional path.
class HierarchyLookupFaultQueryScope {
public:
    HierarchyLookupFaultQueryScope(
        const GpuPaintMeshResources& src,
        bool                         active)
        : m_src(src), m_active(active)
    {
        if (!active || !src.hierarchy_lookup_fault_query.detail_enabled) return;
        m_shader = wxGetApp().get_current_shader();
        if (!m_shader) return;
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &m_old_generic_buffer);
        ::Slic3r::GUI::paint_compute::GetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING,
            kHierarchyFaultDetailBinding, &m_old_buffer);
        ::Slic3r::GUI::paint_compute::GetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START,
            kHierarchyFaultDetailBinding, &m_old_start);
        ::Slic3r::GUI::paint_compute::GetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE,
            kHierarchyFaultDetailBinding, &m_old_size);
        ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, kHierarchyFaultDetailBinding,
            src.hierarchy_lookup_fault_query.detail_buffer);
        m_shader->set_uniform("gpu_paint_fault_details_enabled", true);
        m_shader->set_uniform("gpu_paint_fault_segment", 0);
        m_shader->set_uniform("gpu_paint_fault_root_first", 0);
        m_shader->set_uniform("gpu_paint_fault_root_count", 0);
        m_details_bound = true;
    }

    ~HierarchyLookupFaultQueryScope() { finish(); }

    HierarchyLookupFaultQueryScope(
        const HierarchyLookupFaultQueryScope&) = delete;
    HierarchyLookupFaultQueryScope& operator=(
        const HierarchyLookupFaultQueryScope&) = delete;

    bool active() const { return m_active; }

    void mark_probe_failed() { m_probe_failed = true; }

    void end_segment()
    {
        if (!m_active) return;
        end_hierarchy_lookup_fault_query(m_src, true);
        m_active = false;
    }

    void set_root_range(uint32_t first, uint32_t count)
    {
        auto& query = m_src.hierarchy_lookup_fault_query;
        if (query.segments_ended >= query.max_segments) return;
        query.segment_roots[query.segments_ended] = {first, count};
        if (m_details_bound) {
            m_shader->set_uniform("gpu_paint_fault_root_first", int(first));
            m_shader->set_uniform("gpu_paint_fault_root_count", int(count));
        }
    }

    bool begin_next_segment()
    {
        auto& query = m_src.hierarchy_lookup_fault_query;
        if (m_active || m_probe_failed || !query.pending ||
            query.segments_ended == 0u || query.segments_ended >= query.segment_count) {
            m_probe_failed = true;
            return false;
        }
        drain_stale_hierarchy_lookup_gl_errors();
        ::glBeginQuery(GL_SAMPLES_PASSED, query.segment_ids[query.segments_ended - 1u]);
        if (!consume_hierarchy_lookup_gl_operation_errors()) {
            m_probe_failed = true;
            return false;
        }
        query.active = m_active = true;
        if (m_details_bound)
            m_shader->set_uniform("gpu_paint_fault_segment", int(query.segments_ended));
        return true;
    }

    void finish()
    {
        if (m_finished) return;
        m_finished = true;
        end_segment();
        if (m_details_bound) {
            // All diagnostic writes precede this fence. Polling never waits;
            // query completion alone is not a client visibility guarantee.
            ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
            m_src.hierarchy_lookup_fault_query.detail_fence =
                ::Slic3r::GUI::paint_compute::FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0u);
            GLint old_program = 0;
            ::Slic3r::GUI::paint_compute::GetIntegerv(GL_CURRENT_PROGRAM, &old_program);
            m_shader->start_using();
            m_shader->set_uniform("gpu_paint_fault_details_enabled", false);
            ::Slic3r::GUI::paint_compute::UseProgram(GLuint(old_program));
            if (m_old_buffer != 0 && m_old_size > 0)
                ::Slic3r::GUI::paint_compute::BindBufferRange(GL_SHADER_STORAGE_BUFFER, kHierarchyFaultDetailBinding,
                    GLuint(m_old_buffer), GLintptr(m_old_start), GLsizeiptr(m_old_size));
            else ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER,
                kHierarchyFaultDetailBinding, GLuint(m_old_buffer));
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, GLuint(m_old_generic_buffer));
            m_details_bound = false;
        }
        GpuPaintHierarchyLookupFaultQuery& query =
            m_src.hierarchy_lookup_fault_query;
        // Setup/draw errors are checked before glEndQuery so end consumes only
        // its own error. A failed probe cannot certify a zero-sample lookup.
        if (query.pending && (m_probe_failed || query.segments_ended != query.segment_count)) {
            query.pending = false;
            query.completed = true;
            latch_hierarchy_lookup_fault(m_src, query);
        }
    }

private:
    const GpuPaintMeshResources& m_src;
    bool                         m_active = false;
    bool                         m_probe_failed = false;
    bool                         m_finished = false;
    bool                         m_details_bound = false;
    GLShaderProgram*              m_shader = nullptr;
    GLint                        m_old_generic_buffer = 0, m_old_buffer = 0;
    GLint64                      m_old_start = 0, m_old_size = 0;
};

void release_hierarchy_lookup_fault_query(GpuPaintMeshResources& dst)
{
    GpuPaintHierarchyLookupFaultQuery& query =
        dst.hierarchy_lookup_fault_query;
    // A normal render path closes through HierarchyLookupFaultQueryScope. This
    // recovery branch preserves the GL pairing contract if teardown follows an
    // exceptional renderer exit.
    if (query.active) {
        drain_stale_hierarchy_lookup_gl_errors();
        ::glEndQuery(GL_SAMPLES_PASSED);
        (void)consume_hierarchy_lookup_gl_operation_errors();
        query.active = false;
    }
    if (query.id != 0u) {
        drain_stale_hierarchy_lookup_gl_errors();
        ::glDeleteQueries(1, &query.id);
        (void)consume_hierarchy_lookup_gl_operation_errors();
    }
    for (GLuint id : query.segment_ids)
        if (id != 0u) ::glDeleteQueries(1, &id);
    if (query.detail_fence) ::Slic3r::GUI::paint_compute::DeleteSync(query.detail_fence);
    if (query.detail_buffer) {
        gpu_paint_track_buffer_retirement(query.detail_buffer);
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &query.detail_buffer);
    }
    dst.hierarchy_lookup_fault_query =
        GpuPaintHierarchyLookupFaultQuery {};
    dst.hierarchy_lookup_fault_latched = false;
    dst.hierarchy_lookup_fault_publication_serial = 0u;
    dst.hierarchy_lookup_fault_working_revision = 0u;
    dst.hierarchy_lookup_fault_logical_hash = 0u;
    dst.hierarchy_lookup_fault_count = 0u;
    dst.last_page_recovery_pending = false;
    dst.preview_warning_delay.reset();
    dst.last_page_recovery_status = "not_started";
}



bool is_large_lightweight_overlay(const GpuPaintMeshResources& src)
{
    return src.lightweight_overlay && src.source_facet_count >= kLargeOverlayFrameBudgetSourceFacetThreshold;
}

uint64_t overlay_frames_since_last_draw(const GpuPaintMeshResources& src)
{
    return src.last_overlay_draw_render_count == 0 ?
        src.gpu_render_count :
        src.gpu_render_count - src.last_overlay_draw_render_count;
}

bool should_draw_large_overlay_frame(
    const GpuPaintMeshResources& src,
    bool                         used_preview_state_texture,
    bool                         show_wireframe,
    const char*&                 decision_reason)
{
    if (!is_large_lightweight_overlay(src)) {
        decision_reason = "not_large_overlay";
        return true;
    }

    if (src.gpu_render_count <= kLargeOverlayWarmupFrames) {
        decision_reason = "warmup";
        return true;
    }

    if (used_preview_state_texture) {
        decision_reason = "preview_state";
        return true;
    }

    if (show_wireframe) {
        decision_reason = "wireframe";
        return true;
    }

    if (src.full_upload_count != src.last_overlay_draw_full_upload_count) {
        decision_reason = "full_upload_changed";
        return true;
    }

    if (src.dirty_upload_count != src.last_overlay_draw_dirty_upload_count) {
        decision_reason = "dirty_upload_changed";
        return true;
    }

    if (src.last_overlay_draw_render_count == 0 || overlay_frames_since_last_draw(src) >= kLargeOverlayIdleStride) {
        decision_reason = "frame_budget";
        return true;
    }

    decision_reason = "idle_frame_budget";
    return false;
}

// Uses the deterministic nearest-rank definition. The input is copied because
// percentile collection is CPU-only diagnostics and must not reorder caller state.
uint32_t subdivision_percentile_sorted(const std::vector<uint32_t>& sorted_values, double fraction)
{
    if (sorted_values.empty())
        return 0u;
    const size_t rank = std::max<size_t>(1u, static_cast<size_t>(std::ceil(fraction * static_cast<double>(sorted_values.size()))));
    return sorted_values[std::min(rank - 1u, sorted_values.size() - 1u)];
}
GpuPaintDomainStats collect_domain_stats(const std::vector<GpuPaintDomainFacetDesc>& facet_descs)
{
    GpuPaintDomainStats stats;
    if (facet_descs.empty())
        return stats;

    std::vector<uint32_t> subdivisions;
    subdivisions.reserve(facet_descs.size());
    uint64_t total_subdivision = 0;
    stats.min_subdivision = std::numeric_limits<uint32_t>::max();
    for (const GpuPaintDomainFacetDesc& facet_desc : facet_descs) {
        const uint32_t subdivision = gpu_paint_domain_subdivision_level(facet_desc);
        subdivisions.emplace_back(subdivision);
        stats.min_subdivision = std::min(stats.min_subdivision, subdivision);
        stats.max_subdivision = std::max(stats.max_subdivision, subdivision);
        total_subdivision += subdivision;
    }

    stats.avg_subdivision = static_cast<double>(total_subdivision) / static_cast<double>(subdivisions.size());
    std::sort(subdivisions.begin(), subdivisions.end());
    stats.p95_subdivision = subdivision_percentile_sorted(subdivisions, 0.95);
    stats.p99_subdivision = subdivision_percentile_sorted(subdivisions, 0.99);
    return stats;
}
GpuPaintDomainPreflight build_domain_preflight(const TriangleMesh& mesh)
{
    GpuPaintDomainPreflight preflight;
    preflight.source_facets = mesh.facets_count();
    preflight.source_vertices = mesh.its.vertices.size();
    preflight.mesh_extent = mesh.size().cast<float>().norm();

    const size_t facet_count = preflight.source_facets;
    if (facet_count == 0) {
        preflight.selected_domain_mode = GpuPaintDomainMode::Disabled;
        preflight.selected_reason = "empty_mesh";
        return preflight;
    }
    // Once the structural hierarchy is the committed authority, the dense
    // compatibility grid must no longer be an eager working domain. Keep one
    // implicit categorical value per source facet for explicit Legacy fallback;
    // adaptive leaves are created only in the persistent sparse hierarchy and
    // TriangleSelector materialization is deferred to the compatibility bridge.
    if (gpu_paint_hierarchy_authority_enabled(gpu_paint_requested_hierarchy_rollout_stage())) {
        preflight.target_cell_size_ws =
            gpu_paint_mesh_micro_cell_target_size_ws(mesh);
        preflight.selected_domain_mode =
            GpuPaintDomainMode::SourceFacetImplicit;
        preflight.selected_reason =
            "hierarchy_authority_sparse_initial_domain";
        return preflight;
    }


    // The preflight samples the same pure subdivision contract consumed by the
    // builder. The estimated cell count is scaled from sampled facets only for
    // large meshes, while percentile fields remain sampled diagnostics.
    preflight.target_cell_size_ws = gpu_paint_mesh_micro_cell_target_size_ws(mesh);
    const size_t sample_count = std::min(facet_count, kDomainPreflightSampleCount);

    std::vector<uint32_t> sampled_subdivisions;
    sampled_subdivisions.reserve(sample_count);
    double total_edge = 0.0;
    long double sampled_cell_total = 0.0;
    for (size_t sample_idx = 0; sample_idx < sample_count; ++sample_idx) {
        const size_t facet_idx = sample_idx * facet_count / sample_count;
        total_edge += static_cast<double>(gpu_paint_facet_average_edge_length_ws(mesh, facet_idx));
        const uint32_t subdivision = gpu_paint_facet_micro_cell_subdivision_level(mesh, facet_idx, preflight.target_cell_size_ws);
        sampled_subdivisions.emplace_back(subdivision);
        sampled_cell_total += static_cast<long double>(subdivision) * static_cast<long double>(subdivision);
    }

    preflight.sampled_facets = sampled_subdivisions.size();
    preflight.avg_edge_sample = preflight.sampled_facets > 0 ? static_cast<float>(total_edge / static_cast<double>(preflight.sampled_facets)) : 0.0f;
    std::sort(sampled_subdivisions.begin(), sampled_subdivisions.end());
    preflight.estimated_subdivision_p95 = subdivision_percentile_sorted(sampled_subdivisions, 0.95);
    preflight.estimated_subdivision_p99 = subdivision_percentile_sorted(sampled_subdivisions, 0.99);
    preflight.estimated_subdivision_max = sampled_subdivisions.empty() ? 0u : sampled_subdivisions.back();
    const long double scale = preflight.sampled_facets > 0 ? static_cast<long double>(facet_count) / static_cast<long double>(preflight.sampled_facets) : 0.0L;
    preflight.estimated_micro_cells = static_cast<uint64_t>(std::ceil(sampled_cell_total * scale));

    const uint64_t facet_desc_bytes = static_cast<uint64_t>(facet_count) * sizeof(GpuPaintDomainFacetDesc);
    const uint64_t page_desc_bytes = static_cast<uint64_t>(facet_count) * sizeof(GpuPaintDomainPageDesc);
    const uint64_t cell_desc_bytes = preflight.estimated_micro_cells * sizeof(GpuPaintDomainCellDesc);
    const uint64_t neighbor_bytes = preflight.estimated_micro_cells * 3ull * sizeof(GpuPaintDomainNeighbor);
    const uint64_t state_bytes = preflight.estimated_micro_cells * sizeof(uint32_t);
    const uint64_t raw_domain_bytes = facet_desc_bytes + page_desc_bytes + cell_desc_bytes + neighbor_bytes + state_bytes;
    preflight.estimated_domain_gpu_bytes = raw_domain_bytes + state_bytes;
    preflight.estimated_domain_cpu_bytes = raw_domain_bytes * 4ull;

    if (facet_count > kFullMicroCellMaxSourceFacets) {
        preflight.selected_domain_mode = GpuPaintDomainMode::SourceFacetImplicit;
        preflight.selected_reason = "source_facet_budget_exceeded";
    } else if (preflight.estimated_micro_cells > kFullMicroCellMaxEstimatedCells) {
        preflight.selected_domain_mode = GpuPaintDomainMode::SourceFacetImplicit;
        preflight.selected_reason = "estimated_cell_budget_exceeded";
    } else if (preflight.estimated_domain_cpu_bytes > kFullMicroCellMaxEstimatedCpuBytes) {
        preflight.selected_domain_mode = GpuPaintDomainMode::SourceFacetImplicit;
        preflight.selected_reason = "estimated_cpu_memory_budget_exceeded";
    } else if (preflight.estimated_domain_gpu_bytes > kFullMicroCellMaxEstimatedGpuBytes) {
        preflight.selected_domain_mode = GpuPaintDomainMode::SourceFacetImplicit;
        preflight.selected_reason = "estimated_gpu_memory_budget_exceeded";
    } else {
        preflight.selected_domain_mode = GpuPaintDomainMode::MicroCells;
        preflight.selected_reason = "within_budget";
    }

    return preflight;
}
void allocate_or_upload_buffer(GLenum target, GLuint& buffer_id, const void* data, size_t size_bytes, GLenum usage)
{
    if (buffer_id == 0)
        ::glGenBuffers(1, &buffer_id);

    ::Slic3r::GUI::paint_compute::BindBuffer(target, buffer_id);
    ::Slic3r::GUI::paint_compute::BufferData(target, static_cast<GLsizeiptr>(size_bytes), data, usage);
    ::Slic3r::GUI::paint_compute::BindBuffer(target, 0);
}

void ensure_texture_buffer(GLuint& texture_id, GLuint buffer_id, GLenum internal_format = GL_R32UI)
{
    if (texture_id == 0)
        ::glGenTextures(1, &texture_id);

    ::glBindTexture(GL_TEXTURE_BUFFER, texture_id);
    ::Slic3r::GUI::paint_compute::TexBuffer(GL_TEXTURE_BUFFER, internal_format, buffer_id);
    ::glBindTexture(GL_TEXTURE_BUFFER, 0);
}

template <typename T>
void allocate_or_upload_ssbo_vector(GLuint& buffer_id, const std::vector<T>& values)
{
    const T zero_value {};
    const void* data = values.empty() ? static_cast<const void*>(&zero_value) : static_cast<const void*>(values.data());
    const size_t size_bytes = std::max<size_t>(size_t(1), values.size()) * sizeof(T);
    allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, buffer_id, data, size_bytes, GL_STATIC_DRAW);
}

void delete_gl_buffer(GLuint& buffer_id)
{
    if (buffer_id == 0)
        return;

    ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &buffer_id);
    buffer_id = 0;
}

void build_source_chunk_map(GpuPaintMeshResources& dst, const MeshChunkTree* tree)
{
    if (dst.source_chunk_facet_texture != 0)
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &dst.source_chunk_facet_texture);
    dst.source_chunk_facet_texture = 0;
    delete_gl_buffer(dst.source_chunk_facet_buffer);
    dst.source_chunk_facet_bytes = 0;
    // Disposable acceleration: 4 bytes/facet, uploaded once per mesh revision.
    constexpr size_t max_map_bytes = 128u * 1024u * 1024u;
    GLint max_texels = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_texels);
    if (!dst.lightweight_overlay || tree == nullptr || dst.source_facet_count == 0 ||
        dst.render_chunk_facet_total != dst.source_facet_count ||
        tree->facet_to_chunk().size() != dst.source_facet_count ||
        dst.source_facet_count > max_map_bytes / sizeof(uint32_t) ||
        max_texels <= 0 || dst.source_facet_count > size_t(max_texels)) return;
    try {
        std::vector<uint32_t> facets;
        facets.reserve(dst.source_facet_count);
        for (size_t i = 0; i < tree->chunks().size(); ++i) {
            int previous = -1;
            for (int facet : tree->chunks()[i].facet_indices) {
                // The tree partitions sorted, unique source IDs into chunks.
                if (facet <= previous || size_t(facet) >= dst.source_facet_count ||
                    tree->facet_to_chunk()[size_t(facet)] != i) return;
                previous = facet;
                facets.push_back(uint32_t(facet));
            }
        }
        const size_t bytes = facets.size() * sizeof(uint32_t);
        allocate_or_upload_buffer(GL_TEXTURE_BUFFER, dst.source_chunk_facet_buffer,
            facets.data(), bytes, GL_STATIC_DRAW);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, dst.source_chunk_facet_buffer);
        GLint allocated = 0;
        ::Slic3r::GUI::paint_compute::GetBufferParameteriv(GL_TEXTURE_BUFFER, GL_BUFFER_SIZE, &allocated);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, 0);
        if (size_t(allocated) == bytes) {
            ensure_texture_buffer(dst.source_chunk_facet_texture, dst.source_chunk_facet_buffer);
            ::glBindTexture(GL_TEXTURE_BUFFER, dst.source_chunk_facet_texture);
            GLint texels = 0;
            ::glGetTexLevelParameteriv(GL_TEXTURE_BUFFER, 0, GL_TEXTURE_WIDTH, &texels);
            ::glBindTexture(GL_TEXTURE_BUFFER, 0);
            if (size_t(texels) == facets.size()) {
                dst.source_chunk_facet_bytes = bytes;
                return;
            }
        }
    } catch (const std::bad_alloc&) {
        // Keep full source drawing available if optional memory is exhausted.
    }
    if (dst.source_chunk_facet_texture != 0)
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &dst.source_chunk_facet_texture);
    dst.source_chunk_facet_texture = 0;
    delete_gl_buffer(dst.source_chunk_facet_buffer);
}

void reset_domain_state(GpuPaintMeshResources& dst)
{
    dst.domain_mode = GpuPaintDomainMode::Disabled;
    dst.domain_facet_desc_count = 0;
    dst.domain_page_count = 0;
    dst.domain_cell_count = 0;
    dst.domain_neighbor_count = 0;
    dst.domain_target_cell_size_ws = 0.0f;
    dst.domain_facet_descs.clear();
    dst.domain_page_descs.clear();
    dst.domain_cell_descs.clear();
    dst.domain_neighbors.clear();
    dst.uploaded_domain_cell_states.clear();
}

void upload_domain_descriptor_buffers(GpuPaintMeshResources& dst)
{
    allocate_or_upload_ssbo_vector(dst.domain_facet_desc_ssbo, dst.domain_facet_descs);
    ensure_texture_buffer(dst.domain_facet_desc_tbo_texture, dst.domain_facet_desc_ssbo);
    allocate_or_upload_ssbo_vector(dst.domain_page_desc_ssbo, dst.domain_page_descs);
    allocate_or_upload_ssbo_vector(dst.domain_cell_desc_ssbo, dst.domain_cell_descs);
    allocate_or_upload_ssbo_vector(dst.domain_neighbor_ssbo, dst.domain_neighbors);
}

bool has_domain_render_state(const GpuPaintMeshResources& src, GLuint domain_cell_state_texture_override = 0)
{
    if (gpu_paint_domain_mode_uses_implicit_source_facets(src.domain_mode)) {
        return src.domain_cell_count == src.source_facet_count &&
               src.domain_cell_count > 0 &&
               (domain_cell_state_texture_override != 0 || src.domain_cell_state_tbo_texture != 0);
    }

    return src.domain_facet_desc_count > 0 &&
           src.domain_cell_count > 0 &&
           src.domain_facet_desc_tbo_texture != 0 &&
           (domain_cell_state_texture_override != 0 || src.domain_cell_state_tbo_texture != 0);
}

ColorRGBA gpu_palette_color(const std::vector<ColorRGBA>& palette, int idx)
{
    if (idx >= 0 && static_cast<size_t>(idx) < palette.size())
        return adjust_color_for_rendering(palette[static_cast<size_t>(idx)]);

    if (!palette.empty())
        return adjust_color_for_rendering(palette.front());

    return adjust_color_for_rendering(GLVolume::NEUTRAL_COLOR);
}

} // namespace

GpuPaintPersistentHierarchyGlView gpu_paint_mesh_hierarchy_view(
    const GpuPaintMeshResources& src)
{
    return prepare_persistent_hierarchy_renderer_residency(src) ?
        persistent_hierarchy_preview_view(src) : GpuPaintPersistentHierarchyGlView {};
}

void gpu_paint_invalidate_mesh_hierarchy(GpuPaintMeshResources& dst) noexcept
{
    // Authority changes can be observed before a GL context is current. Only
    // invalidate selection here; actual owners retire at a GL lifecycle boundary.
    if (dst.paged_store_residency) dst.paged_store_residency->invalidate_renderer();
    if (dst.page_authority_residency_pending)
        dst.page_authority_residency_pending->invalidate_renderer();
    gpu_paint_persistent_hierarchy_invalidate_renderer_qualification(dst.persistent_hierarchy);
}

void GpuPaintPhase0Resources::clear()
{
    m_meshes.clear();
}

void GpuPaintPhase0Resources::resize(size_t mesh_count)
{
    m_meshes.resize(mesh_count);
}

GpuPaintMeshResources* GpuPaintPhase0Resources::mesh(int mesh_idx)
{
    return (mesh_idx >= 0 && static_cast<size_t>(mesh_idx) < m_meshes.size()) ? &m_meshes[static_cast<size_t>(mesh_idx)] : nullptr;
}

const GpuPaintMeshResources* GpuPaintPhase0Resources::mesh(int mesh_idx) const
{
    return (mesh_idx >= 0 && static_cast<size_t>(mesh_idx) < m_meshes.size()) ? &m_meshes[static_cast<size_t>(mesh_idx)] : nullptr;
}

void gpu_paint_invalidate_remap_display_cache(GpuPaintMeshResources& mesh) noexcept
{
    // A remap can leave the camera and palette signature unchanged. Require a
    // fresh body draw before any cached color or depth can be reused.
    invalidate_frame_images(mesh);
    mesh.page_frame_snapshot = {};
    mesh.hover_frame_cache_signature = 0u;
}

void gpu_paint_invalidate_committed_active_roots(
    GpuPaintMeshResources& dst) noexcept
{
    dst.committed_active_root_count = 0u;
    dst.committed_active_root_commit_revision = 0u;
    dst.committed_active_root_logical_hash = 0u;
    dst.committed_active_root_bytes = 0u;
    dst.committed_active_roots_ready = false;
    dst.scene_archive_only_roots = false;
    // A captured frame contains the preceding Store revision even though its
    // GL objects are disposable and may remain allocated for reuse.
    dst.hover_frame_cache_signature = 0u;
    dst.hover_frame_cache_valid = false;
    dst.clear_color_certificate();
    dst.hover_frame_cache_legacy_baseline = false;
    dst.hover_frame_cache_adoption_receipt = {};
}

bool gpu_paint_upload_committed_active_roots(
    GpuPaintMeshResources&               dst,
    const SurfacePaintHierarchySnapshot& snapshot,
    uint64_t                             committed_revision,
    uint64_t                             logical_hash) noexcept
{
    try {
        if (!dst.initialized || !dst.enabled_for_mesh ||
            dst.source_facet_count == 0u ||
            snapshot.snapshot_version !=
                kSurfacePaintHierarchySnapshotVersion ||
            (snapshot.default_state != SurfacePaintState::Unpainted &&
             snapshot.default_state != SurfacePaintState::Inherited)) {
            gpu_paint_invalidate_committed_active_roots(dst);
            return false;
        }

        if (dst.committed_active_roots_ready &&
            dst.committed_active_root_commit_revision == committed_revision &&
            dst.committed_active_root_logical_hash == logical_hash)
            return true;

        std::vector<uint32_t> active_roots;
        active_roots.reserve(std::min(
            snapshot.nodes.size(), dst.source_facet_count));
        uint32_t current_root = 0u;
        bool have_current_root = false;
        bool canonical_roots = true;
        for (const SurfacePaintHierarchyNodeSnapshot& node : snapshot.nodes) {
            if (node.key.level == 0u) {
                const uint32_t root = node.key.facet_id;
                if (root >= dst.source_facet_count ||
                    (have_current_root && root <= current_root)) {
                    canonical_roots = false;
                    break;
                }
                current_root = root;
                have_current_root = true;
                active_roots.emplace_back(root);
            } else if (!have_current_root ||
                       node.key.facet_id != current_root) {
                canonical_roots = false;
                break;
            }
        }

        const uint64_t vertex_count =
            static_cast<uint64_t>(active_roots.size()) * 3u;
        if (!canonical_roots ||
            vertex_count >
                static_cast<uint64_t>(std::numeric_limits<GLsizei>::max())) {
            gpu_paint_invalidate_committed_active_roots(dst);
            return false;
        }

        const size_t root_bytes = active_roots.size() * sizeof(uint32_t);
        if (!active_roots.empty()) {
            allocate_or_upload_buffer(
                GL_TEXTURE_BUFFER, dst.committed_active_root_buffer,
                active_roots.data(), root_bytes, GL_DYNAMIC_DRAW);
            ensure_texture_buffer(
                dst.committed_active_root_tbo_texture,
                dst.committed_active_root_buffer, GL_R32UI);

            GLint64 resident_bytes = 0;
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER,
                           dst.committed_active_root_buffer);
            ::Slic3r::GUI::paint_compute::GetBufferParameteri64v(
                GL_TEXTURE_BUFFER, GL_BUFFER_SIZE, &resident_bytes);
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, 0u);
            if (::glIsBuffer(dst.committed_active_root_buffer) != GL_TRUE ||
                ::glIsTexture(
                    dst.committed_active_root_tbo_texture) != GL_TRUE ||
                resident_bytes != static_cast<GLint64>(root_bytes)) {
                gpu_paint_invalidate_committed_active_roots(dst);
                return false;
            }
        }

        dst.committed_active_root_count =
            static_cast<uint32_t>(active_roots.size());
        dst.committed_active_root_commit_revision = committed_revision;
        dst.committed_active_root_logical_hash = logical_hash;
        dst.committed_active_root_bytes = root_bytes;
        dst.committed_active_roots_ready = true;
        // Height rendering already produced the exact full-frame final value.
        // Keep that transient image until the commit path can attach the new
        // Store tuple. It remains non-canonical and therefore non-restorable
        // if the final working/Store validation below is never armed.
        const bool preserve_height_candidate =
            dst.hover_frame_cache_valid &&
            dst.hover_frame_cache_height_composite &&
            dst.hover_frame_cache_adoption_receipt.captured_height_composite;
        if (!preserve_height_candidate) {
            dst.hover_frame_cache_signature = 0u;
            dst.hover_frame_cache_valid = false;
            dst.clear_color_certificate();
            dst.hover_frame_cache_legacy_baseline = false;
            dst.hover_frame_cache_adoption_receipt = {};
        }

        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_committed_active_roots"
                << " mesh_idx=" << dst.mesh_idx
                << " result=published"
                << " commit_revision=" << committed_revision
                << " logical_hash=" << logical_hash
                << " explicit_nodes=" << snapshot.nodes.size()
                << " active_root_count=" << active_roots.size()
                << " active_root_bytes=" << root_bytes
                << " source_facet_scan=0 authority_mutated=0";
        });
        return true;
    } catch (...) {
        gpu_paint_invalidate_committed_active_roots(dst);
        return false;
    }
}

bool gpu_paint_arm_committed_frame_cache_adoption(
    GpuPaintMeshResources& dst,
    const GpuPaintHeightRangePreview& preview,
    uint64_t base_commit_revision,
    const SurfacePaintRevision& target_revision,
    const SurfacePaintSparseStructuralIdentity& target_identity,
    SurfacePaintState target_default_state,
    bool final_working_matches_store) noexcept
{
    auto& receipt = dst.hover_frame_cache_adoption_receipt;
    receipt.pending = false;
    const bool z_row_matches =
        receipt.height_z_row[0] == preview.z_row.x() &&
        receipt.height_z_row[1] == preview.z_row.y() &&
        receipt.height_z_row[2] == preview.z_row.z();
    const bool qualified = final_working_matches_store &&
        dst.hover_frame_cache_valid &&
        dst.hover_frame_cache_height_composite &&
        dst.hover_frame_cache_source_surface_depth &&
        receipt.captured_height_composite &&
        receipt.capture_context_signature != 0u &&
        receipt.height_stroke_id == preview.stroke_id &&
        receipt.height_revision == preview.revision &&
        receipt.height_target_state == preview.target_state &&
        receipt.base_commit_revision == base_commit_revision &&
        z_row_matches && !preview.bands.empty() &&
        target_revision.mesh_revision == dst.mesh_revision &&
        target_revision.domain_revision == dst.domain_revision &&
        target_revision.commit_revision != 0u &&
        target_identity.identity_version ==
            kSurfacePaintSparseStructuralHashVersion &&
        target_identity.visible_hash != 0u &&
        target_identity.structure_hash != 0u &&
        (target_default_state == SurfacePaintState::Unpainted ||
         target_default_state == SurfacePaintState::Inherited);
    if (qualified) {
        receipt.target_revision = target_revision;
        receipt.target_identity = target_identity;
        receipt.target_default_state = target_default_state;
        receipt.pending = true;
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_committed_frame_adoption_arm"
            << " mesh_idx=" << dst.mesh_idx
            << " stroke_id=" << preview.stroke_id
            << " result=" << (qualified ? "armed" : "rejected")
            << " final_working_matches_store="
            << PaintProfiling::bool_flag(final_working_matches_store)
            << " cache_valid="
            << PaintProfiling::bool_flag(dst.hover_frame_cache_valid)
            << " captured_height_composite="
            << PaintProfiling::bool_flag(
                   receipt.captured_height_composite)
            << " captured_height_revision=" << receipt.height_revision
            << " preview_height_revision=" << preview.revision
            << " base_commit_revision=" << base_commit_revision
            << " captured_base_commit_revision="
            << receipt.base_commit_revision
            << " target_commit_revision="
            << target_revision.commit_revision
            << " target_logical_hash=" << target_identity.visible_hash
            << " authority_mutated=0";
    });
    return qualified;
}

void CpuFacetStateMirror::clear()
{
    m_meshes.clear();
}

void CpuFacetStateMirror::resize(size_t mesh_count)
{
    m_meshes.resize(mesh_count);
}

CpuFacetStateMirror::MeshState* CpuFacetStateMirror::mesh(int mesh_idx)
{
    return (mesh_idx >= 0 && static_cast<size_t>(mesh_idx) < m_meshes.size()) ? &m_meshes[static_cast<size_t>(mesh_idx)] : nullptr;
}

const CpuFacetStateMirror::MeshState* CpuFacetStateMirror::mesh(int mesh_idx) const
{
    return (mesh_idx >= 0 && static_cast<size_t>(mesh_idx) < m_meshes.size()) ? &m_meshes[static_cast<size_t>(mesh_idx)] : nullptr;
}

void GpuPaintRenderer::init_mesh_resources(
    GpuPaintMeshResources& dst,
    int                    mesh_idx,
    const TriangleMesh&    mesh,
    uint64_t               mesh_revision,
    const Slic3r::MeshChunkTree* chunk_tree)
{
    // A mesh resource can be rebuilt in place. Invalidate renderer-visible
    // persistent page views before source facet indexing changes, then release
    // the older sparse owner that borrows Phase-0 buffers.
    dst.paged_store_residency.reset();
    dst.page_authority_residency_pending.reset();
    gpu_paint_persistent_hierarchy_release(dst.persistent_hierarchy);
    gpu_paint_sparse_release_resources(dst.sparse_domain);
    release_hover_frame_cache(dst);
    if (dst.committed_active_root_tbo_texture != 0u) {
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &dst.committed_active_root_tbo_texture);
        dst.committed_active_root_tbo_texture = 0u;
    }
    if (dst.committed_active_root_buffer != 0u) {
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &dst.committed_active_root_buffer);
        dst.committed_active_root_buffer = 0u;
    }
    gpu_paint_invalidate_committed_active_roots(dst);
    const size_t facet_count = mesh.facets_count();

    prepare_indexed_source_visibility(mesh.its, dst.indexed_source_visibility);
    dst.mesh_idx = mesh_idx;
    dst.page_native_resources = persistent_hierarchy_preview_requested();
    dst.mesh_revision = mesh_revision;
    dst.pending_draw_first.clear();
    dst.pending_draw_count.clear();
    dst.pending_draw_ranges_complete = false;
    dst.pending_group_local_corners.clear();
    dst.pending_candidate_cache.clear();
    dst.pending_candidate_reason = "no_input";
    dst.domain_revision = mesh_revision;
    dst.source_facet_count = facet_count;
    dst.index_count = static_cast<GLsizei>(facet_count * 3);
    dst.full_state_upload_required = true;
    dst.has_mixed_source_facets = false;
    dst.enabled_for_mesh = false;
    reset_domain_state(dst);
    dst.cpu_full_sync_count = 0;
    dst.cpu_dirty_sync_count = 0;
    dst.cpu_dirty_query_total = 0;
    dst.last_cpu_dirty_query_count = 0;
    dst.last_cpu_sync_was_full = false;
    dst.full_upload_count = 0;
    dst.dirty_upload_count = 0;
    dst.dirty_facet_upload_total = 0;
    dst.last_dirty_upload_count = 0;
    dst.last_full_upload_facet_count = 0;
    dst.last_upload_was_full = false;
    dst.last_render_path_state = GpuPaintRenderPathState::Unknown;
    dst.last_render_used_gpu = false;
    dst.last_render_provisional = false;
    dst.gpu_render_count = 0;
    dst.cpu_render_count = 0;
    dst.last_overlay_draw_render_count = 0;
    dst.last_overlay_draw_dirty_upload_count = 0;
    dst.last_overlay_draw_full_upload_count = 0;
    dst.skipped_overlay_render_count = 0;
    dst.hover_frame_cache_capture_count = 0;
    dst.hover_frame_cache_hit_count = 0;
    dst.hover_frame_cache_miss_count = 0;
    dst.render_chunks.clear();
    dst.render_chunk_facet_total = 0;
    dst.last_render_visibility_stats = GpuPaintRenderVisibilityStats();
    release_render_timer_queries(dst);
    release_render_coverage_queries(dst);
    release_hierarchy_lookup_fault_query(dst);
    dst.uploaded_facet_states.assign(facet_count, 0);

    const GpuPaintDomainPreflight preflight = build_domain_preflight(mesh);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_preflight"
            << " mesh_idx=" << mesh_idx
            << " source_facets=" << preflight.source_facets
            << " source_vertices=" << preflight.source_vertices
            << " sampled_facets=" << preflight.sampled_facets
            << " mesh_extent=" << preflight.mesh_extent
            << " avg_edge_sample=" << preflight.avg_edge_sample
            << " target_cell_size_ws=" << preflight.target_cell_size_ws
            << " estimated_subdivision_p95=" << preflight.estimated_subdivision_p95
            << " estimated_subdivision_p99=" << preflight.estimated_subdivision_p99
            << " estimated_subdivision_max=" << preflight.estimated_subdivision_max
            << " estimated_micro_cells=" << preflight.estimated_micro_cells
            << " estimated_domain_cpu_bytes=" << preflight.estimated_domain_cpu_bytes
            << " estimated_domain_gpu_bytes=" << preflight.estimated_domain_gpu_bytes
            << " selected_domain_mode=" << gpu_paint_domain_mode_name(preflight.selected_domain_mode)
            << " selected_reason=" << preflight.selected_reason;
    });

    if (preflight.selected_domain_mode == GpuPaintDomainMode::SourceFacetImplicit) {
        dst.domain_mode = GpuPaintDomainMode::SourceFacetImplicit;
        dst.domain_target_cell_size_ws = preflight.target_cell_size_ws;
        dst.domain_cell_count = facet_count;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_domain_build"
                << " mesh_idx=" << mesh_idx
                << " source_facets=" << facet_count
                << " domain_mode=" << gpu_paint_domain_mode_name(dst.domain_mode)
                << " domain_facet_desc_count=0"
                << " domain_page_count=0"
                << " domain_cell_count=" << dst.domain_cell_count
                << " explicit_micro_cell_count=0"
                << " domain_neighbor_count=0"
                << " domain_target_cell_size_ws=" << dst.domain_target_cell_size_ws
                << " domain_min_subdivision=1"
                << " domain_max_subdivision=1"
                << " domain_avg_subdivision=1"
                << " domain_subdivision_p95=1"
                << " domain_subdivision_p99=1"
                << " preflight_estimated_micro_cells=" << preflight.estimated_micro_cells
                << " preflight_actual_cell_ratio=" << (preflight.estimated_micro_cells > 0 ? static_cast<double>(dst.domain_cell_count) / static_cast<double>(preflight.estimated_micro_cells) : 0.0)
                << " skipped_full_micro_cell=1";
        });
    } else {
        GpuPaintDomainBuildResult domain = build_domain_from_mesh(mesh, GpuPaintDomainMode::MicroCells);
        if (!domain.valid())
            domain = build_facet_compat_domain(mesh);
        if (domain.valid()) {
            dst.domain_mode = domain.mode;
            dst.domain_target_cell_size_ws = domain.target_cell_size_ws;
            dst.domain_facet_descs = domain.facet_descs;
            dst.domain_page_descs = domain.page_descs;
            dst.domain_cell_descs = domain.cell_descs;
            dst.domain_neighbors = domain.neighbors;
            dst.domain_facet_desc_count = dst.domain_facet_descs.size();
            dst.domain_page_count = dst.domain_page_descs.size();
            dst.domain_cell_count = dst.domain_cell_descs.size();
            dst.domain_neighbor_count = dst.domain_neighbors.size();

            const GpuPaintDomainStats domain_stats = collect_domain_stats(dst.domain_facet_descs);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_domain_build"
                    << " mesh_idx=" << mesh_idx
                    << " source_facets=" << facet_count
                    << " domain_mode=" << gpu_paint_domain_mode_name(dst.domain_mode)
                    << " domain_facet_desc_count=" << dst.domain_facet_desc_count
                    << " domain_page_count=" << dst.domain_page_count
                    << " domain_cell_count=" << dst.domain_cell_count
                    << " explicit_micro_cell_count=" <<
                        (dst.domain_mode == GpuPaintDomainMode::MicroCells ?
                             dst.domain_cell_count : 0u)
                    << " domain_neighbor_count=" << dst.domain_neighbor_count
                    << " domain_target_cell_size_ws=" << dst.domain_target_cell_size_ws
                    << " domain_min_subdivision=" << domain_stats.min_subdivision
                    << " domain_max_subdivision=" << domain_stats.max_subdivision
                    << " domain_avg_subdivision=" << domain_stats.avg_subdivision
                    << " domain_subdivision_p95=" << domain_stats.p95_subdivision
                    << " domain_subdivision_p99=" << domain_stats.p99_subdivision
                    << " preflight_estimated_micro_cells=" << preflight.estimated_micro_cells
                    << " preflight_actual_cell_ratio=" << (preflight.estimated_micro_cells > 0 ? static_cast<double>(dst.domain_cell_count) / static_cast<double>(preflight.estimated_micro_cells) : 0.0)
                    << " skipped_full_micro_cell=0";
            });
        }
    }

    if (dst.domain_mode == GpuPaintDomainMode::Disabled) {
        GpuPaintDomainBuildResult domain = build_facet_compat_domain(mesh);
        if (domain.valid()) {
            dst.domain_mode = domain.mode;
            dst.domain_target_cell_size_ws = domain.target_cell_size_ws;
            dst.domain_facet_descs = domain.facet_descs;
            dst.domain_page_descs = domain.page_descs;
            dst.domain_cell_descs = domain.cell_descs;
            dst.domain_neighbors = domain.neighbors;
            dst.domain_facet_desc_count = dst.domain_facet_descs.size();
            dst.domain_page_count = dst.domain_page_descs.size();
            dst.domain_cell_count = dst.domain_cell_descs.size();
            dst.domain_neighbor_count = dst.domain_neighbors.size();
        }
    }

    std::vector<float> mesh_positions;
    mesh_positions.reserve(mesh.its.vertices.size() * 3);
    for (const Vec3f& v : mesh.its.vertices) {
        mesh_positions.emplace_back(v.x());
        mesh_positions.emplace_back(v.y());
        mesh_positions.emplace_back(v.z());
    }

    std::vector<uint32_t> facet_indices;
    facet_indices.reserve(facet_count * 3);
    std::vector<float> mesh_facet_normals;
    mesh_facet_normals.reserve(facet_count * 3);
    for (size_t facet_idx = 0; facet_idx < facet_count; ++facet_idx) {
        const Vec3i32& face = mesh.its.indices[facet_idx];
        facet_indices.emplace_back(static_cast<uint32_t>(face[0]));
        facet_indices.emplace_back(static_cast<uint32_t>(face[1]));
        facet_indices.emplace_back(static_cast<uint32_t>(face[2]));

        const Vec3f& v0 = mesh.its.vertices[face[0]];
        const Vec3f& v1 = mesh.its.vertices[face[1]];
        const Vec3f& v2 = mesh.its.vertices[face[2]];
        Vec3f normal = (v1 - v0).cross(v2 - v1);
        const float normal_len_sq = normal.squaredNorm();
        normal = normal_len_sq > 1e-12f ? normal / std::sqrt(normal_len_sq) : Vec3f(0.0f, 0.0f, 1.0f);
        mesh_facet_normals.emplace_back(normal.x());
        mesh_facet_normals.emplace_back(normal.y());
        mesh_facet_normals.emplace_back(normal.z());
    }

    std::vector<GpuPaintFacetNeighborRecord> facet_neighbors;
    if (!dst.page_native_resources) {
        const std::vector<Vec3i32> face_neighbors = its_face_neighbors(mesh.its);
        facet_neighbors.resize(std::max<size_t>(size_t(1), facet_count));
        for (size_t facet_idx = 0; facet_idx < std::min(face_neighbors.size(), facet_count); ++facet_idx) {
            GpuPaintFacetNeighborRecord& record = facet_neighbors[facet_idx];
            record.neighbor[0] = face_neighbors[facet_idx](0);
            record.neighbor[1] = face_neighbors[facet_idx](1);
            record.neighbor[2] = face_neighbors[facet_idx](2);
        }
    }

    dst.source_position_bytes = std::max<size_t>(size_t(1), mesh_positions.size()) * sizeof(float);
    dst.source_facet_index_bytes = std::max<size_t>(size_t(1), facet_indices.size()) * sizeof(uint32_t);
    dst.source_facet_normal_bytes = std::max<size_t>(size_t(3), mesh_facet_normals.size()) * sizeof(float);
    dst.facet_neighbor_bytes = facet_neighbors.size() * sizeof(GpuPaintFacetNeighborRecord);
    allocate_or_upload_buffer(GL_TEXTURE_BUFFER, dst.source_position_buffer, mesh_positions.empty() ? nullptr : mesh_positions.data(), dst.source_position_bytes, GL_STATIC_DRAW);
    ensure_texture_buffer(dst.source_position_tbo_texture, dst.source_position_buffer, GL_R32F);
    allocate_or_upload_buffer(GL_TEXTURE_BUFFER, dst.source_facet_index_buffer, facet_indices.empty() ? nullptr : facet_indices.data(), dst.source_facet_index_bytes, GL_STATIC_DRAW);
    ensure_texture_buffer(dst.source_facet_index_tbo_texture, dst.source_facet_index_buffer, GL_R32UI);
    allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, dst.source_facet_normal_ssbo, mesh_facet_normals.empty() ? nullptr : mesh_facet_normals.data(), dst.source_facet_normal_bytes, GL_STATIC_DRAW);
    ensure_texture_buffer(dst.source_facet_normal_tbo_texture, dst.source_facet_normal_ssbo, GL_RGB32F);
    if (dst.page_native_resources)
        delete_gl_buffer(dst.facet_neighbor_ssbo);
    else
        allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, dst.facet_neighbor_ssbo,
            facet_neighbors.data(), dst.facet_neighbor_bytes, GL_STATIC_DRAW);

    dst.lightweight_overlay = gpu_paint_domain_mode_uses_implicit_source_facets(dst.domain_mode);
    dst.overlay_vertex_bytes = 0;
    dst.overlay_index_bytes = 0;
    build_render_chunk_stats(dst, chunk_tree);
    build_source_chunk_map(dst, chunk_tree);

    if (!dst.lightweight_overlay) {
        std::vector<GpuPaintVertex> vertices;
        std::vector<uint32_t>       indices;
        vertices.reserve(facet_count * 3);
        indices.reserve(facet_count * 3);

        static const std::array<std::array<float, 3>, 3> barycentrics {{
            {{ 1.0f, 0.0f, 0.0f }},
            {{ 0.0f, 1.0f, 0.0f }},
            {{ 0.0f, 0.0f, 1.0f }}
        }};

        for (size_t facet_idx = 0; facet_idx < facet_count; ++facet_idx) {
            const Vec3i32& face = mesh.its.indices[facet_idx];
            const Vec3f&   v0 = mesh.its.vertices[face[0]];
            const Vec3f&   v1 = mesh.its.vertices[face[1]];
            const Vec3f&   v2 = mesh.its.vertices[face[2]];
            const Vec3f    normal = (v1 - v0).cross(v2 - v1).normalized();
            const Vec3f    offset = kLegacyFacetOverlayOffset * normal;
            const std::array<Vec3f, 3> facet_vertices { v0 + offset, v1 + offset, v2 + offset };

            for (int corner = 0; corner < 3; ++corner) {
                const Vec3f& position = facet_vertices[corner];
                GpuPaintVertex vertex {};
                vertex.position[0] = position.x();
                vertex.position[1] = position.y();
                vertex.position[2] = position.z();
                vertex.barycentric[0] = barycentrics[corner][0];
                vertex.barycentric[1] = barycentrics[corner][1];
                vertex.barycentric[2] = barycentrics[corner][2];
                vertex.source_facet = static_cast<float>(facet_idx);
                vertices.emplace_back(vertex);
                indices.emplace_back(static_cast<uint32_t>(indices.size()));
            }
        }

        dst.overlay_vertex_bytes = vertices.size() * sizeof(GpuPaintVertex);
        dst.overlay_index_bytes = indices.size() * sizeof(uint32_t);
        allocate_or_upload_buffer(GL_ARRAY_BUFFER, dst.vertex_vbo, vertices.empty() ? nullptr : vertices.data(), dst.overlay_vertex_bytes, GL_STATIC_DRAW);
        allocate_or_upload_buffer(GL_ELEMENT_ARRAY_BUFFER, dst.index_ibo, indices.empty() ? nullptr : indices.data(), dst.overlay_index_bytes, GL_STATIC_DRAW);
    }

    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_resource_geometry"
            << " material_state_max=" << kSurfacePaintMaterialCount
            << " palette_capacity=" << kFacetStateColorCapacity
            << " mesh_idx=" << mesh_idx
            << " source_facets=" << facet_count
            << " lightweight_overlay=" << dst.lightweight_overlay
            << " page_native_resources=" << dst.page_native_resources
            << " source_position_bytes=" << dst.source_position_bytes
            << " source_facet_index_bytes=" << dst.source_facet_index_bytes
            << " source_facet_normal_bytes=" << dst.source_facet_normal_bytes
            << " source_chunk_facet_bytes=" << dst.source_chunk_facet_bytes
            << " facet_neighbor_bytes=" << dst.facet_neighbor_bytes
            << " overlay_vertex_bytes=" << dst.overlay_vertex_bytes
            << " overlay_index_bytes=" << dst.overlay_index_bytes
            << " render_chunk_count=" << dst.render_chunks.size()
            << " render_chunk_facet_total=" << dst.render_chunk_facet_total;
    });

    dst.uploaded_domain_cell_states.assign(dst.domain_cell_count, 0u);

    upload_domain_descriptor_buffers(dst);
    allocate_or_upload_buffer(GL_TEXTURE_BUFFER, dst.facet_state_tbo_buffer, dst.uploaded_facet_states.empty() ? nullptr : dst.uploaded_facet_states.data(), std::max<size_t>(size_t(1), dst.uploaded_facet_states.size()) * sizeof(uint32_t), GL_DYNAMIC_DRAW);
    ensure_texture_buffer(dst.facet_state_tbo_texture, dst.facet_state_tbo_buffer);
    allocate_or_upload_buffer(GL_TEXTURE_BUFFER, dst.domain_cell_state_tbo_buffer, dst.uploaded_domain_cell_states.empty() ? nullptr : dst.uploaded_domain_cell_states.data(), std::max<size_t>(size_t(1), dst.uploaded_domain_cell_states.size()) * sizeof(uint32_t), GL_DYNAMIC_DRAW);
    ensure_texture_buffer(dst.domain_cell_state_tbo_texture, dst.domain_cell_state_tbo_buffer);
    dst.initialized = true;
    // The optional Shadow layout is selected at rebuild, before input arrives.
    initialize_sparse_domain_contract(dst);
}

void GpuPaintRenderer::init_committed_scene_overlay_resources(
    GpuPaintMeshResources& dst,
    int                    mesh_idx,
    size_t                 source_facet_count,
    uint64_t               mesh_revision,
    uint64_t               domain_revision)
{
    // The cache may survive several ordinary-scene frames and Store revisions,
    // but geometry identity is immutable for one resource record. Tear down an
    // older record before installing only the metadata required by hierarchy
    // publication and the explicit-root draw below.
    release_mesh_resources(dst);
    if (source_facet_count == 0u ||
        source_facet_count >
            static_cast<size_t>(std::numeric_limits<uint32_t>::max()))
        return;

    dst.mesh_idx = mesh_idx;
    dst.mesh_revision = mesh_revision;
    dst.domain_revision = domain_revision;
    dst.source_facet_count = source_facet_count;
    dst.index_count = 0;
    dst.domain_mode = GpuPaintDomainMode::Disabled;
    dst.lightweight_overlay = false;
    dst.full_state_upload_required = false;
    dst.has_mixed_source_facets = true;
    dst.initialized = true;
    dst.enabled_for_mesh = true;

    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_scene_overlay_resource"
            << " mesh_idx=" << mesh_idx
            << " result=initialized_metadata_only"
            << " source_facets=" << source_facet_count
            << " mesh_revision=" << mesh_revision
            << " domain_revision=" << domain_revision
            << " cpu_full_materialization=0"
            << " source_mesh_tbo_upload=0"
            << " authority_mutated=0";
    });
}

void GpuPaintRenderer::init_committed_scene_indexed_resources(
    GpuPaintMeshResources& dst,
    int                    mesh_idx,
    const TriangleMesh&    mesh,
    uint64_t               mesh_revision,
    uint64_t               domain_revision)
{
    release_mesh_resources(dst);
    const size_t facet_count = mesh.facets_count();
    if (facet_count == 0u ||
        facet_count > size_t(std::numeric_limits<GLsizei>::max()) / 3u ||
        mesh.its.vertices.size() >
            size_t(std::numeric_limits<uint32_t>::max()))
        return;

    try {
        // GL copies these immutable contiguous object representations during
        // BufferData. Do not create another host position/index mesh just for
        // that synchronous upload. Validate every signed index before binding
        // its non-negative uint32 representation below.
        static_assert(sizeof(Vec3f) == 3u * sizeof(float), "packed source positions");
        static_assert(sizeof(Vec3i32) == 3u * sizeof(uint32_t), "packed source indices");
        SurfacePaintHostVector<float> normals;
        normals.reserve(facet_count * 3u);
        for (size_t facet = 0u; facet < facet_count; ++facet) {
            const Vec3i32& face = mesh.its.indices[facet];
            if (face[0] < 0 || face[1] < 0 || face[2] < 0 ||
                size_t(face[0]) >= mesh.its.vertices.size() ||
                size_t(face[1]) >= mesh.its.vertices.size() ||
                size_t(face[2]) >= mesh.its.vertices.size()) {
                release_mesh_resources(dst);
                return;
            }
            const Vec3f& v0 = mesh.its.vertices[face[0]];
            const Vec3f& v1 = mesh.its.vertices[face[1]];
            const Vec3f& v2 = mesh.its.vertices[face[2]];
            Vec3f normal = (v1 - v0).cross(v2 - v0);
            const float length_sq = normal.squaredNorm();
            normal = length_sq > 1e-12f ?
                normal / std::sqrt(length_sq) : Vec3f(0.0f, 0.0f, 1.0f);
            normals.push_back(normal.x());
            normals.push_back(normal.y());
            normals.push_back(normal.z());
        }

        prepare_indexed_source_visibility(mesh.its, dst.indexed_source_visibility);
        dst.mesh_idx = mesh_idx;
        dst.mesh_revision = mesh_revision;
        dst.domain_revision = domain_revision;
        dst.source_facet_count = facet_count;
        dst.index_count = GLsizei(facet_count * 3u);
        dst.domain_mode = GpuPaintDomainMode::SourceFacetImplicit;
        dst.domain_cell_count = facet_count;
        dst.lightweight_overlay = true;
        // The scene framebuffer contains other objects. It cannot be adopted
        // as the painter's isolated full-frame color/depth cache.
        dst.canonical_frame_cache_scope_isolated = false;
        dst.full_state_upload_required = false;
        dst.has_mixed_source_facets = true;
        dst.source_position_bytes = mesh.its.vertices.size() * sizeof(Vec3f);
        dst.source_facet_index_bytes = facet_count * sizeof(Vec3i32);
        dst.source_facet_normal_bytes = normals.size() * sizeof(float);
        // Isolate this upload's error from earlier scene GL work; the actual
        // buffer-size and texture checks below still reject incomplete data.
        for (int i = 0; i < 16 && ::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR; ++i) {}
        allocate_or_upload_buffer(GL_TEXTURE_BUFFER,
            dst.source_position_buffer, mesh.its.vertices.data(),
            dst.source_position_bytes, GL_STATIC_DRAW);
        ensure_texture_buffer(dst.source_position_tbo_texture,
            dst.source_position_buffer, GL_R32F);
        allocate_or_upload_buffer(GL_TEXTURE_BUFFER,
            dst.source_facet_index_buffer, mesh.its.indices.data(),
            dst.source_facet_index_bytes, GL_STATIC_DRAW);
        ensure_texture_buffer(dst.source_facet_index_tbo_texture,
            dst.source_facet_index_buffer, GL_R32UI);
        allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER,
            dst.source_facet_normal_ssbo, normals.data(),
            dst.source_facet_normal_bytes, GL_STATIC_DRAW);
        ensure_texture_buffer(dst.source_facet_normal_tbo_texture,
            dst.source_facet_normal_ssbo, GL_RGB32F);

        auto actual_bytes = [](GLuint buffer) -> GLint64 {
            if (buffer == 0u || ::glIsBuffer(buffer) != GL_TRUE)
                return 0;
            GLint previous = 0;
            GLint64 bytes = 0;
            ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BUFFER_BINDING, &previous);
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, buffer);
            ::Slic3r::GUI::paint_compute::GetBufferParameteri64v(GL_TEXTURE_BUFFER, GL_BUFFER_SIZE,
                &bytes);
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, GLuint(previous));
            return bytes;
        };
        const bool complete =
            dst.source_position_tbo_texture != 0u &&
            dst.source_facet_index_tbo_texture != 0u &&
            dst.source_facet_normal_tbo_texture != 0u &&
            ::glIsTexture(dst.source_position_tbo_texture) == GL_TRUE &&
            ::glIsTexture(dst.source_facet_index_tbo_texture) == GL_TRUE &&
            ::glIsTexture(dst.source_facet_normal_tbo_texture) == GL_TRUE &&
            actual_bytes(dst.source_position_buffer) ==
                GLint64(dst.source_position_bytes) &&
            actual_bytes(dst.source_facet_index_buffer) ==
                GLint64(dst.source_facet_index_bytes) &&
            actual_bytes(dst.source_facet_normal_ssbo) ==
                GLint64(dst.source_facet_normal_bytes) &&
            ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
        if (!complete) {
            release_mesh_resources(dst);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_scene_indexed_resource"
                    << " result=upload_rejected mesh_idx=" << mesh_idx
                    << " source_facets=" << facet_count;
            });
            return;
        }
        dst.initialized = true;
        dst.enabled_for_mesh = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_scene_indexed_resource"
                << " result=ready mesh_idx=" << mesh_idx
                << " source_facets=" << facet_count
                << " source_position_bytes=" << dst.source_position_bytes
                << " source_facet_index_bytes="
                << dst.source_facet_index_bytes
                << " source_facet_normal_bytes="
                << dst.source_facet_normal_bytes
                << " cpu_source_geometry_alias=1 source_position_staging_bytes=0 source_index_staging_bytes=0"
                << " source_normal_staging_capacity_bytes=" << normals.capacity() * sizeof(float)
                << " source_normal_staging_ledger_overhead_bytes=32"
                << " overlay_vertex_bytes=0 overlay_index_bytes=0"
                << " neighbor_bytes=0 dense_facet_state_bytes=0"
                << " authority_mutated=0";
        });
    } catch (...) {
        release_mesh_resources(dst);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_scene_indexed_resource"
                << " result=allocation_rejected mesh_idx=" << mesh_idx
                << " source_facets=" << facet_count;
        });
    }
}

bool GpuPaintRenderer::upload_committed_scene_overlay_geometry(
    GpuPaintMeshResources&               dst,
    const TriangleMesh&                  mesh,
    const SurfacePaintHierarchySnapshot& snapshot) const noexcept
{
    try {
        if (!dst.initialized || !dst.enabled_for_mesh ||
            dst.source_facet_count == 0u ||
            mesh.facets_count() != dst.source_facet_count ||
            !surface_paint_hierarchy_state_is_valid(snapshot.default_state))
            return false;

        std::vector<uint32_t> roots;
        if (snapshot.default_state == SurfacePaintState::Inherited) {
            for (const SurfacePaintHierarchyNodeSnapshot& node : snapshot.nodes)
                if (node.key.level == 0u)
                    roots.push_back(node.key.facet_id);
        } else {
            // Complete Store values replace the entire old annotation,
            // including implicit/default roots; an explicit-only overlay
            // would leave stale colors after erasure.
            roots.reserve(dst.source_facet_count);
            for (uint32_t root = 0u; root < dst.source_facet_count; ++root)
                roots.push_back(root);
        }
        const size_t explicit_root_count = roots.size();
        const uint64_t vertex_count_u64 =
            static_cast<uint64_t>(explicit_root_count) * 3u;
        if (vertex_count_u64 >
                static_cast<uint64_t>(std::numeric_limits<GLsizei>::max()) ||
            vertex_count_u64 >
                static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()))
            return false;

        // Empty Inherited Stores have no overlay at all. Clearing disposable
        // geometry is correct and leaves the already-rendered legacy baseline
        // untouched; no hierarchy/authority object participates in this swap.
        if (explicit_root_count == 0u) {
            if (dst.vertex_vbo != 0u)
                ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &dst.vertex_vbo);
            if (dst.index_ibo != 0u)
                ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &dst.index_ibo);
            dst.vertex_vbo = 0u;
            dst.index_ibo = 0u;
            dst.index_count = 0;
            dst.overlay_vertex_bytes = 0u;
            dst.overlay_index_bytes = 0u;
            return true;
        }

        std::vector<GpuPaintVertex> vertices;
        std::vector<uint32_t> indices;
        vertices.reserve(static_cast<size_t>(vertex_count_u64));
        indices.reserve(static_cast<size_t>(vertex_count_u64));
        static const std::array<std::array<float, 3>, 3> barycentrics {{
            {{1.0f, 0.0f, 0.0f}},
            {{0.0f, 1.0f, 0.0f}},
            {{0.0f, 0.0f, 1.0f}}
        }};

        uint32_t previous_root = 0u;
        bool have_previous_root = false;
        for (const uint32_t root : roots) {
            // GpuPaintVertex carries the source-facet lookup key as a float to
            // match the established mm_gouraud vertex contract. Every integer
            // through 2^24 is exactly representable; reject a rarer larger key
            // instead of rounding it to a neighbouring hierarchy root. This is
            // well above the current 8.46M-facet stress model and fails closed
            // to the untouched ordinary-scene baseline for larger inputs.
            constexpr uint32_t kMaximumExactFloatFacetId = 1u << 24u;
            if (root >= dst.source_facet_count ||
                root > kMaximumExactFloatFacetId ||
                (have_previous_root && root <= previous_root))
                return false;
            have_previous_root = true;
            previous_root = root;

            const Vec3i32& face = mesh.its.indices[root];
            if (face[0] < 0 || face[1] < 0 || face[2] < 0 ||
                static_cast<size_t>(face[0]) >= mesh.its.vertices.size() ||
                static_cast<size_t>(face[1]) >= mesh.its.vertices.size() ||
                static_cast<size_t>(face[2]) >= mesh.its.vertices.size())
                return false;
            const Vec3f& v0 = mesh.its.vertices[face[0]];
            const Vec3f& v1 = mesh.its.vertices[face[1]];
            const Vec3f& v2 = mesh.its.vertices[face[2]];
            Vec3f normal = (v1 - v0).cross(v2 - v1);
            const float normal_len_sq = normal.squaredNorm();
            normal = normal_len_sq > 1e-12f ?
                normal / std::sqrt(normal_len_sq) :
                Vec3f(0.0f, 0.0f, 1.0f);
            // Complete replacement is the actual surface, not an offset
            // overlay. Biasing its independent facets opens cap/side seams and
            // moves boundary faces outside the original clipping volume.
            const Vec3f offset = snapshot.default_state == SurfacePaintState::Inherited ?
                Vec3f(kLegacyFacetOverlayOffset * normal) : Vec3f::Zero();
            const std::array<Vec3f, 3> positions {{
                v0 + offset, v1 + offset, v2 + offset
            }};
            for (size_t corner = 0u; corner < 3u; ++corner) {
                GpuPaintVertex vertex {};
                vertex.position[0] = positions[corner].x();
                vertex.position[1] = positions[corner].y();
                vertex.position[2] = positions[corner].z();
                vertex.barycentric[0] = barycentrics[corner][0];
                vertex.barycentric[1] = barycentrics[corner][1];
                vertex.barycentric[2] = barycentrics[corner][2];
                vertex.source_facet = static_cast<float>(root);
                vertices.emplace_back(vertex);
                indices.emplace_back(static_cast<uint32_t>(indices.size()));
            }
        }
        if (vertices.size() != static_cast<size_t>(vertex_count_u64) ||
            indices.size() != vertices.size())
            return false;

        // Allocate both new buffers before publishing either name into dst.
        // The size query is a driver-side admission check; an allocation
        // failure therefore leaves the previous root geometry fully usable.
        GLint previous_array_buffer = 0;
        GLint previous_element_buffer = 0;
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ARRAY_BUFFER_BINDING, &previous_array_buffer);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING,
                        &previous_element_buffer);
        GLuint new_vertex_vbo = 0u;
        GLuint new_index_ibo = 0u;
        ::glGenBuffers(1, &new_vertex_vbo);
        ::glGenBuffers(1, &new_index_ibo);
        const size_t vertex_bytes = vertices.size() * sizeof(GpuPaintVertex);
        const size_t index_bytes = indices.size() * sizeof(uint32_t);
        GLint64 admitted_vertex_bytes = 0;
        GLint64 admitted_index_bytes = 0;
        if (new_vertex_vbo != 0u) {
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_ARRAY_BUFFER, new_vertex_vbo);
            ::Slic3r::GUI::paint_compute::BufferData(GL_ARRAY_BUFFER,
                           static_cast<GLsizeiptr>(vertex_bytes),
                           vertices.data(), GL_STATIC_DRAW);
            ::Slic3r::GUI::paint_compute::GetBufferParameteri64v(
                GL_ARRAY_BUFFER, GL_BUFFER_SIZE, &admitted_vertex_bytes);
        }
        if (new_index_ibo != 0u) {
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_ELEMENT_ARRAY_BUFFER, new_index_ibo);
            ::Slic3r::GUI::paint_compute::BufferData(GL_ELEMENT_ARRAY_BUFFER,
                           static_cast<GLsizeiptr>(index_bytes),
                           indices.data(), GL_STATIC_DRAW);
            ::Slic3r::GUI::paint_compute::GetBufferParameteri64v(
                GL_ELEMENT_ARRAY_BUFFER, GL_BUFFER_SIZE,
                &admitted_index_bytes);
        }
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_ARRAY_BUFFER,
                       static_cast<GLuint>(previous_array_buffer));
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_ELEMENT_ARRAY_BUFFER,
                       static_cast<GLuint>(previous_element_buffer));
        const bool admitted = new_vertex_vbo != 0u && new_index_ibo != 0u &&
            admitted_vertex_bytes == static_cast<GLint64>(vertex_bytes) &&
            admitted_index_bytes == static_cast<GLint64>(index_bytes);
        if (!admitted) {
            if (new_vertex_vbo != 0u)
                ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &new_vertex_vbo);
            if (new_index_ibo != 0u)
                ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &new_index_ibo);
            return false;
        }

        const GLuint retired_vertex_vbo = dst.vertex_vbo;
        const GLuint retired_index_ibo = dst.index_ibo;
        dst.vertex_vbo = new_vertex_vbo;
        dst.index_ibo = new_index_ibo;
        dst.index_count = static_cast<GLsizei>(vertex_count_u64);
        dst.overlay_vertex_bytes = vertex_bytes;
        dst.overlay_index_bytes = index_bytes;
        if (retired_vertex_vbo != 0u)
            ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &retired_vertex_vbo);
        if (retired_index_ibo != 0u)
            ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &retired_index_ibo);

        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_scene_overlay_geometry"
                << " mesh_idx=" << dst.mesh_idx
                << " result=uploaded_explicit_roots"
                << " source_facets=" << dst.source_facet_count
                << " explicit_nodes=" << snapshot.nodes.size()
                << " explicit_root_count=" << explicit_root_count
                << " submitted_vertices=" << vertex_count_u64
                << " cpu_full_materialization=0"
                << " authority_mutated=0";
        });
        return true;
    } catch (...) {
        // Renderer cache construction is strictly derived work. Allocation or
        // validation failure keeps the ordinary legacy baseline visible and is
        // never allowed to demote or otherwise rewrite structural authority.
        return false;
    }
}

void GpuPaintRenderer::initialize_sparse_domain_contract(
    GpuPaintMeshResources& dst,
    size_t                 minimum_child_block_capacity)
{
    // Rebuild creates fresh disposable sparse resources for this mesh revision.
    if (!dst.initialized || dst.page_native_resources) {
        gpu_paint_sparse_release_resources(dst.sparse_domain);
        if (dst.initialized) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_sparse_memory_gate mesh_idx=" << dst.mesh_idx
                    << " result=not_required resource_layout=page_authority"
                    << " sparse_resident=0 sparse_total_bytes=0";
            });
            gpu_paint_log_memory_snapshot(&dst, nullptr, "render_resources_initialized");
        }
        return;
    }
    gpu_paint_sparse_initialize_contract(
        dst.sparse_domain, dst.mesh_revision, dst.domain_revision,
        dst.source_facet_count, minimum_child_block_capacity,
        dst.facet_state_tbo_buffer, dst.source_position_buffer,
        dst.source_facet_index_buffer, dst.source_facet_normal_ssbo,
        dst.facet_neighbor_ssbo);

    // This diagnostic reports the admitted physical layout and allocator frontier.
    // It never affects logical hashes, preview state, or commit publication.
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_sparse_memory_gate"
            << " mesh_idx=" << dst.mesh_idx
            << " mesh_revision=" << dst.mesh_revision
            << " domain_revision=" << dst.domain_revision
            << " source_facets=" << dst.source_facet_count
            << " domain_mode=" << gpu_paint_domain_mode_name(dst.domain_mode)
            << " domain_cell_desc_cpu_count=" << dst.domain_cell_descs.size()
            << " domain_neighbor_cpu_count=" << dst.domain_neighbors.size()
            << " sparse_admission_supported=" << dst.sparse_domain.admission.supported
            << " sparse_fallback_reason=" << gpu_paint_sparse_fallback_reason_name(dst.sparse_domain.admission.fallback_reason)
            << " sparse_resident=" << dst.sparse_domain.resident
            << " sparse_root_bytes=" << dst.sparse_domain.telemetry.root_bytes
            << " sparse_child_pool_bytes=" << dst.sparse_domain.telemetry.child_pool_bytes
            << " sparse_metadata_bytes=" << dst.sparse_domain.telemetry.metadata_bytes
            << " sparse_total_bytes=" << dst.sparse_domain.telemetry.total_bytes
            << " sparse_budget_bytes=" << dst.sparse_domain.admission.budget_bytes
            << " sparse_capacity_pages=" << dst.sparse_domain.telemetry.capacity_pages
            << " sparse_free_pages=" << dst.sparse_domain.telemetry.free_pages
            << " sparse_pending_request_count=" << dst.sparse_domain.telemetry.pending_request_count
            << " sparse_allocation_failure_count=" << dst.sparse_domain.telemetry.allocation_failure_count
            << " legacy_route_authoritative=1";
    });
    gpu_paint_log_memory_snapshot(&dst, nullptr, "render_resources_initialized");
}

#ifdef GPU_PAINT_PAGE_HOVER_TESTS
#include "tests/gpu_surface_paint/page_hover/CompactCertificate.ipp"
#endif

bool GpuPaintRenderer::has_exact_ready_compact_display(
    const GpuPaintMeshResources& src, const GpuPaintCanonicalPageBaseline& value) const noexcept
{
    const auto candidate = src.root_display_projection;
    return candidate && value.archive && src.paged_store_residency &&
        compact_value_draw_coverage_complete(src, *value.archive,
            src.paged_store_residency->view(), candidate->mixed_roots) &&
        compact_value_key_matches(src.compact_display_value_key, value, src) &&
        candidate->ready.load(std::memory_order_acquire) &&
        !candidate->failed.load(std::memory_order_acquire) &&
        !candidate->cancelled.load(std::memory_order_relaxed) &&
        candidate->archive == value.archive && candidate->compact_build_complete &&
        !candidate->compact_build_failed && candidate->working_revision == value.revision.commit_revision &&
        candidate->logical_hash == value.semantic_identity.visible_hash &&
        src.compact_mixed_ready && src.root_display_buffer && src.root_display_texture &&
        src.root_display_uploaded_bytes == value.root_count &&
        src.root_display_publication_serial == candidate->publication_serial &&
        src.root_display_working_revision == candidate->working_revision &&
        src.root_display_logical_hash == candidate->logical_hash &&
        src.compact_mixed_publication_serial == candidate->publication_serial &&
        src.compact_mixed_working_revision == candidate->working_revision &&
        src.compact_mixed_logical_hash == candidate->logical_hash &&
        candidate->labels.empty() && candidate->compact_mixed_roots.empty() &&
        candidate->compact_group_words.empty();
}

void GpuPaintRenderer::rebind_cold_history_compact_display(
    GpuPaintMeshResources& src) const noexcept
{
    try {
        const auto owner = src.paged_store_residency ?
            src.paged_store_residency->canonical_store_owner() : nullptr;
        if (!owner || owner->page_authority_circuit_broken()) return;
        const auto rebind = [&](GpuPaintCompactDisplayValueKey& key,
            const std::shared_ptr<GpuPaintRootDisplayProjection>& projection, bool active) {
            if (!projection || !compact_value_key_live(key, src) ||
                !projection->ready.load(std::memory_order_acquire) ||
                projection->failed.load(std::memory_order_acquire) ||
                projection->cancelled.load(std::memory_order_relaxed) ||
                !projection->compact_build_complete || projection->compact_build_failed)
                return;
            const auto original = GpuPaintCanonicalPageBaseline::from_receipt(
                key.receipt.lock(), key.revision);
            if (!compact_value_key_matches(key, original, src) ||
                (active ? projection->archive != original.archive :
                          projection->archive != nullptr))
                return;
            const auto cold = owner->rebound_cold_page_baseline(original);
            const auto cold_key = compact_value_key(cold, src.mesh_idx);
            if (!cold_key.valid) return;
            // Rebind only a completed value derivative. Framebuffer signatures
            // and complete-frame receipts still require a fresh exact draw.
            key = cold_key;
            if (active) {
                if (projection->compact_reuse)
                    projection->compact_reuse->rebind_cold(original.archive, cold.archive);
                projection->archive = cold.archive;
            }
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_compact_history_cache result=cold_rebound"
                    << " mesh_idx=" << src.mesh_idx
                    << " commit_revision=" << cold.revision.commit_revision
                    << " active=" << PaintProfiling::bool_flag(active)
                    << " cpu_build_us=0 upload_bytes=0 frame_proof_reused=0"
                    << " raw_archive_retained=0 authority_mutated=0";
            });
        };
        const auto active = src.root_display_projection;
        if (active && src.compact_mixed_ready && src.root_display_buffer &&
            src.root_display_texture && src.root_display_uploaded_bytes == src.source_facet_count &&
            src.root_display_publication_serial == active->publication_serial &&
            src.root_display_working_revision == active->working_revision &&
            src.root_display_logical_hash == active->logical_hash &&
            src.compact_mixed_publication_serial == active->publication_serial &&
            src.compact_mixed_working_revision == active->working_revision &&
            src.compact_mixed_logical_hash == active->logical_hash &&
            active->labels.empty() && active->compact_mixed_roots.empty() &&
            active->compact_group_words.empty())
            rebind(src.compact_display_value_key, active, true);
        for (auto& entry : src.compact_display_history_cache)
            rebind(entry.key, entry.projection, false);
        const auto recipe = src.height_compact_recipe;
        if (recipe) {
            const auto rebind_recipe_key = [&](GpuPaintCompactDisplayValueKey& key) {
                if (!compact_value_key_live(key, src)) return;
                const auto original = GpuPaintCanonicalPageBaseline::from_receipt(
                    key.receipt.lock(), key.revision);
                if (!compact_value_key_matches(key, original, src)) return;
                const auto cold = owner->rebound_cold_page_baseline(original);
                const auto cold_key = compact_value_key(cold, src.mesh_idx);
                if (cold_key.valid) key = cold_key;
            };
            rebind_recipe_key(recipe->m_predecessor);
            rebind_recipe_key(recipe->m_target);
            if (!compact_value_key_live(recipe->predecessor(), src) ||
                (recipe->armed() && !compact_value_key_live(recipe->target(), src)) ||
                (recipe->armed() && !height_recipe_geometry(src, *recipe)))
                src.height_compact_recipe.reset();
        }
    } catch (...) {
        // Optional reuse cannot undo an already committed history publication.
    }
}

void GpuPaintRenderer::discard_compact_display_history_cache(
    const GpuPaintMeshResources& src) const
{
    if (!src.compact_display_history_cache.empty()) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_compact_history_cache result=consumer_discard"
                << " mesh_idx=" << src.mesh_idx
                << " inactive_bytes=" << compact_history_retained_bytes(src)
                << " active_frame_preserved=1";
        });
    }
    src.height_compact_recipe.reset();
    trim_compact_display_history(src, 0u, false);
}

void GpuPaintRenderer::release_mesh_resources(GpuPaintMeshResources& dst)
{
    dst.height_compact_recipe.reset();
    dst.indexed_source_visibility.clear();
    const bool trace_release = dst.initialized;
    if (trace_release) gpu_paint_log_memory_snapshot(&dst, nullptr, "render_release_before");
    if (dst.source_chunk_facet_texture != 0)
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &dst.source_chunk_facet_texture);
    dst.source_chunk_facet_texture = 0;
    delete_gl_buffer(dst.source_chunk_facet_buffer);
    dst.source_chunk_facet_bytes = 0;
    dst.source_chunk_projection_signature = 0;
    dst.source_chunk_screen_bounds.clear();
    if (dst.height_paint_band_texture != 0u)
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &dst.height_paint_band_texture);
    if (dst.height_paint_band_buffer != 0u)
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &dst.height_paint_band_buffer);
    dst.height_paint_band_texture = dst.height_paint_band_buffer = 0u;
    if (dst.pending_input_texture) ::Slic3r::GUI::paint_compute::DeleteTextures(1, &dst.pending_input_texture);
    if (dst.pending_input_buffer) ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &dst.pending_input_buffer);
    if (dst.pending_reachable_texture)
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &dst.pending_reachable_texture);
    if (dst.pending_reachable_buffer)
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &dst.pending_reachable_buffer);
    dst.pending_reachable_texture = dst.pending_reachable_buffer = 0u;
    dst.pending_reachable_entries.clear();
    dst.pending_reachable_record_indices.clear();
    dst.pending_reachable_owner_id = 0u;
    dst.pending_reachable_sample_count = 0u;
    dst.pending_reachable_uploaded_count = 0u;
    dst.pending_reachable_gpu_capacity = 0u;
    dst.pending_reachable_complete = false;
    dst.pending_input_texture = dst.pending_input_buffer = 0;
    dst.gap_preview_texture = dst.gap_preview_buffer = 0u;
    dst.gap_preview_count = 0u;
    dst.gap_preview_active = dst.gap_preview_rejected = false;
    dst.gap_preview_generation = dst.gap_preview_last_drawn_generation = 0u;
    dst.gap_preview_draws = 0u;
    dst.pending_input_uploaded_revision = dst.pending_input_revision = 0;
    dst.pending_input_words.clear();
    dst.pending_input_upload_failed = false;
    dst.pending_input_queue_revision = 0;
    dst.pending_input_live_stroke_id = dst.pending_input_live_sample_serial = 0;
    dst.pending_draw_first.clear();
    dst.pending_draw_count.clear();
    dst.pending_draw_ranges_complete = false;
    dst.pending_group_local_corners.clear();
    dst.pending_candidate_cache.clear();
    dst.pending_candidate_reason = "no_input";
    dst.pending_input_covers_working = false;
    dst.height_paint_uploaded_stroke = dst.height_paint_uploaded_revision = 0u;

    // The persistent hierarchy owns no borrowed legacy name, but it may hold
    // renderer-visible TBO views. Release those views and their backing SSBOs on
    // the GUI GL thread before tearing down the older sparse/overlay resources.
    dst.paged_store_residency.reset();
    dst.page_authority_residency_pending.reset();
    gpu_paint_persistent_hierarchy_release(dst.persistent_hierarchy);
    // Sparse resources borrow legacy buffers, so release them first.
    gpu_paint_sparse_release_resources(dst.sparse_domain);
    release_render_timer_queries(dst);
    release_render_coverage_queries(dst);
    release_hierarchy_lookup_fault_query(dst);
    release_hover_frame_cache(dst);
    if (dst.root_display_projection)
        dst.root_display_projection->cancelled.store(true, std::memory_order_relaxed);
    dst.root_display_projection.reset();
    trim_compact_display_history(dst, 0u, false);
    dst.compact_display_history_cache.clear();
    dst.compact_display_value_key = {};
    release_root_display_upload(dst);
    dst.compact_commit_preparation = false;
    dst.finalization_compact_wait = false;
    dst.root_display_uploaded_bytes = 0u;
    dst.root_display_publication_serial = 0u;
    dst.root_display_working_revision = 0u;
    dst.root_display_logical_hash = 0u;
    release_compact_mixed_projection(dst);
    gpu_paint_release_legacy_compact_projection(dst);
    if (dst.committed_active_root_tbo_texture != 0u) {
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &dst.committed_active_root_tbo_texture);
        dst.committed_active_root_tbo_texture = 0u;
    }
    if (dst.committed_active_root_buffer != 0u) {
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &dst.committed_active_root_buffer);
        dst.committed_active_root_buffer = 0u;
    }
    gpu_paint_invalidate_committed_active_roots(dst);
    if (dst.vertex_vbo != 0) {
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &dst.vertex_vbo);
        dst.vertex_vbo = 0;
    }

    if (dst.index_ibo != 0) {
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &dst.index_ibo);
        dst.index_ibo = 0;
    }

    if (dst.source_position_tbo_texture != 0) {
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &dst.source_position_tbo_texture);
        dst.source_position_tbo_texture = 0;
    }

    if (dst.source_position_buffer != 0) {
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &dst.source_position_buffer);
        dst.source_position_buffer = 0;
    }

    if (dst.source_facet_index_tbo_texture != 0) {
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &dst.source_facet_index_tbo_texture);
        dst.source_facet_index_tbo_texture = 0;
    }

    if (dst.source_facet_index_buffer != 0) {
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &dst.source_facet_index_buffer);
        dst.source_facet_index_buffer = 0;
    }

    if (dst.source_facet_normal_tbo_texture != 0) {
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &dst.source_facet_normal_tbo_texture);
        dst.source_facet_normal_tbo_texture = 0;
    }

    delete_gl_buffer(dst.source_facet_normal_ssbo);
    delete_gl_buffer(dst.facet_neighbor_ssbo);
    if (dst.facet_state_tbo_texture != 0) {
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &dst.facet_state_tbo_texture);
        dst.facet_state_tbo_texture = 0;
    }

    if (dst.facet_state_tbo_buffer != 0) {
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &dst.facet_state_tbo_buffer);
        dst.facet_state_tbo_buffer = 0;
    }

    if (dst.domain_cell_state_tbo_texture != 0) {
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &dst.domain_cell_state_tbo_texture);
        dst.domain_cell_state_tbo_texture = 0;
    }

    if (dst.domain_cell_state_tbo_buffer != 0) {
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &dst.domain_cell_state_tbo_buffer);
        dst.domain_cell_state_tbo_buffer = 0;
    }

    if (dst.domain_facet_desc_tbo_texture != 0) {
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &dst.domain_facet_desc_tbo_texture);
        dst.domain_facet_desc_tbo_texture = 0;
    }

    delete_gl_buffer(dst.domain_facet_desc_ssbo);
    delete_gl_buffer(dst.domain_page_desc_ssbo);
    delete_gl_buffer(dst.domain_cell_desc_ssbo);
    delete_gl_buffer(dst.domain_neighbor_ssbo);

    dst.uploaded_facet_states.clear();
    dst.uploaded_domain_cell_states.clear();
    reset_domain_state(dst);
    dst.mesh_idx = -1;
    dst.mesh_revision = 0;
    dst.domain_revision = 0;
    dst.source_facet_count = 0;
    dst.index_count = 0;
    dst.lightweight_overlay = false;
    dst.page_native_resources = false;
    dst.source_position_bytes = 0;
    dst.source_facet_index_bytes = 0;
    dst.source_facet_normal_bytes = 0;
    dst.facet_neighbor_bytes = 0;
    dst.overlay_vertex_bytes = 0;
    dst.overlay_index_bytes = 0;
    dst.initialized = false;
    dst.enabled_for_mesh = false;
    dst.full_state_upload_required = true;
    dst.has_mixed_source_facets = false;
    dst.cpu_full_sync_count = 0;
    dst.cpu_dirty_sync_count = 0;
    dst.cpu_dirty_query_total = 0;
    dst.last_cpu_dirty_query_count = 0;
    dst.last_cpu_sync_was_full = false;
    dst.full_upload_count = 0;
    dst.dirty_upload_count = 0;
    dst.dirty_facet_upload_total = 0;
    dst.last_dirty_upload_count = 0;
    dst.last_full_upload_facet_count = 0;
    dst.last_upload_was_full = false;
    dst.last_render_path_state = GpuPaintRenderPathState::Unknown;
    dst.last_render_used_gpu = false;
    dst.last_render_provisional = false;
    dst.gpu_render_count = 0;
    dst.cpu_render_count = 0;
    dst.last_overlay_draw_render_count = 0;
    dst.last_overlay_draw_dirty_upload_count = 0;
    dst.last_overlay_draw_full_upload_count = 0;
    dst.skipped_overlay_render_count = 0;
    dst.hover_frame_cache_capture_count = 0;
    dst.hover_frame_cache_hit_count = 0;
    dst.hover_frame_cache_miss_count = 0;
    dst.render_chunks.clear();
    dst.render_chunk_facet_total = 0;
    dst.last_render_visibility_stats = GpuPaintRenderVisibilityStats();
    // A real mesh teardown must return capacity, not just clear vector sizes.
    decltype(dst.source_chunk_screen_bounds){}.swap(dst.source_chunk_screen_bounds);
    decltype(dst.pending_reachable_entries){}.swap(dst.pending_reachable_entries);
    decltype(dst.pending_reachable_record_indices){}.swap(dst.pending_reachable_record_indices);
    decltype(dst.pending_input_words){}.swap(dst.pending_input_words);
    decltype(dst.pending_draw_first){}.swap(dst.pending_draw_first);
    decltype(dst.pending_draw_count){}.swap(dst.pending_draw_count);
    decltype(dst.pending_group_local_corners){}.swap(dst.pending_group_local_corners);
    decltype(dst.uploaded_facet_states){}.swap(dst.uploaded_facet_states);
    decltype(dst.uploaded_domain_cell_states){}.swap(dst.uploaded_domain_cell_states);
    decltype(dst.domain_facet_descs){}.swap(dst.domain_facet_descs);
    decltype(dst.domain_page_descs){}.swap(dst.domain_page_descs);
    decltype(dst.domain_cell_descs){}.swap(dst.domain_cell_descs);
    decltype(dst.domain_neighbors){}.swap(dst.domain_neighbors);
    decltype(dst.render_chunks){}.swap(dst.render_chunks);
    if (trace_release) gpu_paint_log_memory_snapshot(&dst, nullptr, "render_release_after");
}

void GpuPaintRenderer::upload_full_facet_states(
    GpuPaintMeshResources&       dst,
    const std::vector<uint32_t>& facet_states,
    const std::vector<uint32_t>* domain_cell_states)
{
    if (!dst.initialized || dst.facet_state_tbo_buffer == 0)
        return;

    dst.uploaded_facet_states = facet_states;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, dst.facet_state_tbo_buffer);
    ::Slic3r::GUI::paint_compute::BufferData(
        GL_TEXTURE_BUFFER,
        static_cast<GLsizeiptr>(std::max<size_t>(size_t(1), dst.uploaded_facet_states.size()) * sizeof(uint32_t)),
        dst.uploaded_facet_states.empty() ? nullptr : dst.uploaded_facet_states.data(),
        GL_DYNAMIC_DRAW);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, 0);
    ensure_texture_buffer(dst.facet_state_tbo_texture, dst.facet_state_tbo_buffer);

    if (dst.domain_cell_state_tbo_buffer != 0) {
        const bool has_domain_cell_states = domain_cell_states != nullptr && domain_cell_states->size() == dst.domain_cell_count;
        if (has_domain_cell_states) {
            dst.uploaded_domain_cell_states = *domain_cell_states;
        } else if (gpu_paint_domain_mode_uses_implicit_source_facets(dst.domain_mode)) {
            dst.uploaded_domain_cell_states.assign(dst.domain_cell_count, 0u);
            const size_t cell_count = std::min(dst.uploaded_domain_cell_states.size(), dst.uploaded_facet_states.size());
            std::copy_n(dst.uploaded_facet_states.begin(), static_cast<ptrdiff_t>(cell_count), dst.uploaded_domain_cell_states.begin());
        } else {
            dst.uploaded_domain_cell_states.assign(dst.domain_cell_count, 0u);
            const size_t cell_count = std::min(dst.uploaded_domain_cell_states.size(), dst.domain_cell_descs.size());
            for (size_t cell_idx = 0; cell_idx < cell_count; ++cell_idx) {
                const uint32_t facet_idx = dst.domain_cell_descs[cell_idx].facet_id;
                if (static_cast<size_t>(facet_idx) < dst.uploaded_facet_states.size())
                    dst.uploaded_domain_cell_states[cell_idx] = dst.uploaded_facet_states[static_cast<size_t>(facet_idx)];
            }
        }

        ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, dst.domain_cell_state_tbo_buffer);
        ::Slic3r::GUI::paint_compute::BufferData(
            GL_TEXTURE_BUFFER,
            static_cast<GLsizeiptr>(std::max<size_t>(size_t(1), dst.uploaded_domain_cell_states.size()) * sizeof(uint32_t)),
            dst.uploaded_domain_cell_states.empty() ? nullptr : dst.uploaded_domain_cell_states.data(),
            GL_DYNAMIC_DRAW);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, 0);
        ensure_texture_buffer(dst.domain_cell_state_tbo_texture, dst.domain_cell_state_tbo_buffer);
    }

    dst.full_state_upload_required = false;
    ++dst.full_upload_count;
    dst.last_full_upload_facet_count = dst.uploaded_facet_states.size();
    dst.last_dirty_upload_count = 0;
    dst.last_upload_was_full = true;
}

void GpuPaintRenderer::upload_dirty_facet_states(
    GpuPaintMeshResources&       dst,
    const std::vector<int>&      dirty_facet_ids,
    const std::vector<uint32_t>& facet_states,
    const std::vector<uint32_t>* domain_cell_states)
{
    if (!dst.initialized || dst.facet_state_tbo_buffer == 0)
        return;

    const bool has_domain_cell_states = domain_cell_states != nullptr && domain_cell_states->size() == dst.domain_cell_count;
    if (dst.full_state_upload_required ||
        facet_states.size() != dst.uploaded_facet_states.size() ||
        (has_domain_cell_states && dst.uploaded_domain_cell_states.size() != dst.domain_cell_count)) {
        upload_full_facet_states(dst, facet_states, domain_cell_states);
        return;
    }

    size_t uploaded_count = 0;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, dst.facet_state_tbo_buffer);
    GLuint domain_cell_buffer = dst.domain_cell_state_tbo_buffer;
    if (domain_cell_buffer != 0)
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, domain_cell_buffer);

    std::vector<uint32_t> repeated_cell_states;
    for (int facet_idx : dirty_facet_ids) {
        if (facet_idx < 0 || static_cast<size_t>(facet_idx) >= facet_states.size())
            continue;

        const uint32_t state = facet_states[static_cast<size_t>(facet_idx)];
        dst.uploaded_facet_states[static_cast<size_t>(facet_idx)] = state;
        ::Slic3r::GUI::paint_compute::BufferSubData(
            GL_TEXTURE_BUFFER,
            static_cast<GLintptr>(facet_idx * static_cast<int>(sizeof(uint32_t))),
            static_cast<GLsizeiptr>(sizeof(uint32_t)),
            &state);

        if (domain_cell_buffer != 0 && gpu_paint_domain_mode_uses_implicit_source_facets(dst.domain_mode)) {
            const size_t cell_idx = static_cast<size_t>(facet_idx);
            if (cell_idx < dst.uploaded_domain_cell_states.size()) {
                const uint32_t cell_state = has_domain_cell_states ? (*domain_cell_states)[cell_idx] : state;
                dst.uploaded_domain_cell_states[cell_idx] = cell_state;
                ::Slic3r::GUI::paint_compute::BufferSubData(
                    GL_COPY_WRITE_BUFFER,
                    static_cast<GLintptr>(cell_idx * sizeof(uint32_t)),
                    static_cast<GLsizeiptr>(sizeof(uint32_t)),
                    &cell_state);
            }
        } else if (domain_cell_buffer != 0 && static_cast<size_t>(facet_idx) < dst.domain_facet_descs.size()) {
            const GpuPaintDomainFacetDesc& facet_desc = dst.domain_facet_descs[static_cast<size_t>(facet_idx)];
            const size_t first_cell = facet_desc.first_cell;
            const size_t cell_count = std::min<size_t>(facet_desc.cell_count, dst.uploaded_domain_cell_states.size() > first_cell ? dst.uploaded_domain_cell_states.size() - first_cell : 0);
            if (cell_count > 0) {
                if (has_domain_cell_states) {
                    std::copy_n(domain_cell_states->begin() + static_cast<ptrdiff_t>(first_cell), static_cast<ptrdiff_t>(cell_count), dst.uploaded_domain_cell_states.begin() + static_cast<ptrdiff_t>(first_cell));
                    ::Slic3r::GUI::paint_compute::BufferSubData(
                        GL_COPY_WRITE_BUFFER,
                        static_cast<GLintptr>(first_cell * sizeof(uint32_t)),
                        static_cast<GLsizeiptr>(cell_count * sizeof(uint32_t)),
                        domain_cell_states->data() + first_cell);
                } else {
                    std::fill_n(dst.uploaded_domain_cell_states.begin() + static_cast<ptrdiff_t>(first_cell), static_cast<ptrdiff_t>(cell_count), state);
                    repeated_cell_states.assign(cell_count, state);
                    ::Slic3r::GUI::paint_compute::BufferSubData(
                        GL_COPY_WRITE_BUFFER,
                        static_cast<GLintptr>(first_cell * sizeof(uint32_t)),
                        static_cast<GLsizeiptr>(cell_count * sizeof(uint32_t)),
                        repeated_cell_states.data());
                }
            }
        }

        ++uploaded_count;
    }
    if (domain_cell_buffer != 0)
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, 0);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, 0);
    ++dst.dirty_upload_count;
    dst.dirty_facet_upload_total += uploaded_count;
    dst.last_dirty_upload_count = uploaded_count;
    dst.last_upload_was_full = false;
}



bool GpuPaintRenderer::is_render_path_ready(const GpuPaintMeshResources& src) const
{
    const bool facet_ready = src.facet_state_tbo_buffer != 0 &&
                             src.facet_state_tbo_texture != 0;
    const bool domain_ready = has_domain_render_state(src);
    return overlay_geometry_is_ready(src) && (facet_ready || domain_ready);
}
// Both SparsePreview branches reject the diagnostic P3 child pool. Before P4H,
// the explicit branch consumes only complete Phase-0/active-stroke label
// snapshots. At HierarchyAuthority, the direct branch instead requires a
// complete host-verified persistent image and never mixes either source.
bool GpuPaintRenderer::is_sparse_preview_path_ready(
    const GpuPaintMeshResources& src,
    GLuint                       domain_cell_state_texture_override) const
{
    if (persistent_hierarchy_preview_requested()) {
        if (!overlay_geometry_is_ready(src) ||
            !prepare_persistent_hierarchy_renderer_residency(src))
            return false;
        const GpuPaintPersistentHierarchyGlView view =
            persistent_hierarchy_preview_view(src);
        // Root count is part of the verified publication tuple. Refusing a
        // partial root table gives the caller one whole-mesh Legacy fallback.
        return !hierarchy_lookup_fault_latched_for_view(src, view) &&
               view.resident && view.publication_verified &&
               view.root_count == src.source_facet_count &&
               view.root_tbo != 0u && view.child_block_tbo != 0u &&
               view.pool_slot_tbo != 0u;
    }

    if (!is_render_path_ready(src))
        return false;

    const GpuPaintSparseDomainResources& sparse = src.sparse_domain;
    const bool complete_root_labels =
        sparse.resident && sparse.admission.supported &&
        sparse.root_link_ssbo != 0u &&
        sparse.borrowed_root_state_buffer != 0u &&
        sparse.borrowed_root_state_buffer == src.facet_state_tbo_buffer;
    const GLuint state_texture = domain_cell_state_texture_override != 0u ?
        domain_cell_state_texture_override : src.domain_cell_state_tbo_texture;
    const bool complete_state_labels = state_texture != 0u || src.facet_state_tbo_texture != 0u;
    return complete_root_labels && complete_state_labels;
}
void GpuPaintRenderer::capture_stable_frame_after_legacy_mesh(
    const GpuPaintMeshResources&  src,
    const std::vector<ColorRGBA>& palette,
    const Transform3d&            trafo_matrix,
    const Transform3d&            view_matrix,
    const Transform3d&            projection_matrix,
    const std::array<float, 4>&   clipping_plane,
    bool                          show_wireframe,
    RenderBackend                 render_backend,
    bool                          sparse_preview_display_aa_enabled,
    uint32_t                      background_signature) const
{
    if (src.gap_preview_active || src.height_preview_active || !is_large_lightweight_overlay(src) ||
        render_backend != RenderBackend::SparsePreview ||
        !persistent_hierarchy_preview_requested())
        return;

    std::array<GLint, 4> viewport = { 0, 0, 0, 0 };
    GLint draw_framebuffer = 0;
    GLint samples = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_VIEWPORT, viewport.data());
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_framebuffer);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_SAMPLES, &samples);
    const GpuPaintPersistentHierarchyGlView empty_hierarchy_view;
    const uint64_t signature = hover_frame_cache_signature(
        src, palette, trafo_matrix, view_matrix, projection_matrix,
        clipping_plane, show_wireframe, render_backend,
        sparse_preview_display_aa_enabled, 0u, empty_hierarchy_view,
        viewport, draw_framebuffer, samples, nullptr, nullptr, nullptr, background_signature);
    const bool cache_matches = src.hover_frame_cache_valid &&
        src.hover_frame_cache_legacy_baseline &&
        ::glIsFramebuffer(src.hover_frame_cache_fbo) == GL_TRUE &&
        ::glIsRenderbuffer(src.hover_frame_cache_color_renderbuffer) == GL_TRUE &&
        ::glIsRenderbuffer(
            src.hover_frame_cache_depth_stencil_renderbuffer) == GL_TRUE &&
        src.hover_frame_cache_signature == signature &&
        src.hover_frame_cache_width == viewport[2] &&
        src.hover_frame_cache_height == viewport[3] &&
        src.hover_frame_cache_samples == samples;
    if (cache_matches)
        return;

    const auto capture_started = std::chrono::steady_clock::now();
    if (!ensure_hover_frame_cache(src, viewport[2], viewport[3], samples))
        return;
    if (!blit_hover_frame_cache(src, viewport, draw_framebuffer, true))
        return;
    src.hover_frame_cache_signature = signature;
    src.hover_frame_cache_valid = true;
    src.hover_frame_cache_legacy_baseline = true;
    src.hover_frame_cache_source_surface_depth = false;
    src.hover_frame_cache_inherited_source_depth = false;
    src.hover_frame_cache_transient_body = false;
    src.hover_frame_cache_height_composite = false;
    src.hover_frame_cache_adoption_receipt = {};
    ++src.hover_frame_cache_capture_count;
    const uint64_t capture_us = elapsed_us_since(capture_started);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_stable_frame_cache_capture"
            << " mesh_idx=" << src.mesh_idx
            << " source_facets=" << src.source_facet_count
            << " source=legacy_fallback"
            << " capture_us=" << capture_us
            << " width=" << viewport[2]
            << " height=" << viewport[3]
            << " samples=" << samples
            << " color_cached=1 depth_cached=1"
            << " capture_count=" << src.hover_frame_cache_capture_count;
    });
}

bool GpuPaintRenderer::can_reuse_exact_legacy_composed_frame(
    const GpuPaintMeshResources&  src,
    const std::vector<ColorRGBA>& palette,
    const Transform3d&            trafo_matrix,
    const Transform3d&            view_matrix,
    const Transform3d&            projection_matrix,
    const std::array<float, 4>&   clipping_plane,
    bool                          show_wireframe,
    RenderBackend                 render_backend,
    bool                          sparse_preview_display_aa_enabled,
    bool                          height_range_preview_active,
    const GpuPaintCommittedFrameBaseline* committed_frame_baseline,
    uint32_t background_signature) const
{
    // Ordinary brush Pending is recorded in height_preview_active as a
    // transient display, but it does not change the committed pixels. Only
    // a real height-range preview prevents reusing the composed baseline.
    if (src.gap_preview_active || height_range_preview_active || !is_large_lightweight_overlay(src) ||
        render_backend != RenderBackend::SparsePreview ||
        !persistent_hierarchy_preview_requested() ||
        !src.hover_frame_cache_valid ||
        src.hover_frame_cache_legacy_baseline || src.hover_frame_cache_transient_body ||
        src.hover_frame_cache_height_composite ||
        src.hover_frame_cache_source_surface_depth ||
        !src.hover_frame_cache_archive_complete ||
        !prepare_persistent_hierarchy_renderer_residency(src))
        return false;

    GpuPaintPersistentHierarchyGlView hierarchy_view =
        persistent_hierarchy_preview_view(src);
    const auto* frame_baseline = committed_frame_baseline;
    if (frame_baseline &&
        (frame_baseline->revision.mesh_revision != src.mesh_revision ||
         frame_baseline->revision.domain_revision != src.domain_revision ||
         frame_baseline->revision.commit_revision !=
             src.committed_active_root_commit_revision ||
         frame_baseline->identity.identity_version !=
             kSurfacePaintSparseStructuralHashVersion ||
         frame_baseline->identity.structure_hash == 0u ||
         frame_baseline->identity.visible_hash !=
             src.committed_active_root_logical_hash))
        frame_baseline = nullptr;
    if (frame_baseline && frame_baseline->view.resident &&
        frame_baseline->view.publication_verified &&
        frame_baseline->view.logical_hash ==
            frame_baseline->identity.visible_hash)
        hierarchy_view = frame_baseline->view;
    if (!hierarchy_view.resident || !hierarchy_view.publication_verified ||
        hierarchy_view.root_count != src.source_facet_count ||
        hierarchy_view.root_tbo == 0u ||
        hierarchy_view.child_block_tbo == 0u ||
        hierarchy_view.pool_slot_tbo == 0u ||
        hierarchy_lookup_fault_latched_for_view(src, hierarchy_view))
        return false;

    std::array<GLint, 4> viewport = {0, 0, 0, 0};
    GLint draw_framebuffer = 0;
    GLint samples = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_VIEWPORT, viewport.data());
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_framebuffer);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_SAMPLES, &samples);
    // The imported legacy baseline is captured with large-mesh AA disabled.
    // Keep the probe key identical to the active inherited-overlay render.
    const bool display_aa_enabled = sparse_preview_display_aa_enabled &&
        !(src.lightweight_overlay && src.source_facet_count >= 2000000u &&
          !show_wireframe);
    const uint64_t signature = hover_frame_cache_signature(
        src, palette, trafo_matrix, view_matrix, projection_matrix,
        clipping_plane, show_wireframe, render_backend,
        display_aa_enabled, 0u, hierarchy_view,
        viewport, draw_framebuffer, samples,
        committed_frame_cache_owner(src, hierarchy_view), frame_baseline, nullptr, background_signature);
    return ::glIsFramebuffer(src.hover_frame_cache_fbo) == GL_TRUE &&
           ::glIsRenderbuffer(src.hover_frame_cache_color_renderbuffer) ==
               GL_TRUE &&
           ::glIsRenderbuffer(
               src.hover_frame_cache_depth_stencil_renderbuffer) == GL_TRUE &&
           src.hover_frame_cache_signature == signature &&
           src.hover_frame_cache_width == viewport[2] &&
           src.hover_frame_cache_height == viewport[3] &&
           src.hover_frame_cache_samples == samples;
}

bool GpuPaintRenderer::render_page_height_snapshot(
    const GpuPaintMeshResources& src, const std::vector<ColorRGBA>& palette,
    const Transform3d& model, const Transform3d& view, const Transform3d& projection,
    const std::array<float, 4>& clipping, bool show_wireframe, uint32_t background_signature,
    const GpuPaintCanonicalPageBaseline& baseline,
    const GpuPaintHeightRangePreview* frozen_preview,
    const GpuPaintIndexedBodyGuides* guides) const
{
    auto& snapshot = src.page_frame_snapshot;
    const auto residency = src.paged_store_residency;
    auto* shader = wxGetApp().get_current_shader();
    const auto reject = [&](uint32_t reason, const char* name) {
        const uint64_t stroke = frozen_preview ? frozen_preview->stroke_id : snapshot.stroke_id;
        if (src.page_frame_fallback_stroke != stroke || src.page_frame_fallback_reason != reason) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_frame_snapshot result=fallback stroke_id=" << stroke
                    << " reason=" << name << " authority_mutated=0";
            });
            src.page_frame_fallback_stroke = stroke;
            src.page_frame_fallback_reason = reason;
        }
        if (snapshot.valid) release_hover_frame_cache(src);
        return false;
    };
    if (src.gap_preview_active || !src.canonical_frame_cache_scope_isolated || show_wireframe ||
        !baseline.valid() ||
        baseline.default_state != SurfacePaintState::Unpainted ||
        baseline.revision.mesh_revision != src.mesh_revision ||
        baseline.revision.domain_revision != src.domain_revision ||
        baseline.root_count != src.source_facet_count || !residency ||
        residency->status() != GpuPaintPagedStoreResidencyStatus::Ready ||
        !residency->matches(baseline.revision, baseline.semantic_identity) ||
        !shader || shader->get_name() != "gpu_paint_gouraud" ||
        !src.pending_input_words.empty() || ::glIsEnabled(GL_SCISSOR_TEST) ||
        !persistent_hierarchy_preview_requested() ||
        persistent_hierarchy_lod_heatmap_requested() ||
        persistent_hierarchy_error_color_requested())
        return reject(1u, "admission");
    shader->set_uniform("gpu_gap_preview_buffer", int(kGapPreviewTextureUnit));
    shader->set_uniform("gpu_gap_preview_count", 0);
    GpuPaintLookupDetailDrawBinding detail_binding(src, shader->get_id());
    if (!detail_binding.ready()) return reject(13u, "diagnostic_binding");
    if (frozen_preview && (frozen_preview->bands.empty() ||
        frozen_preview->stroke_id == 0u || frozen_preview->revision == 0u ||
        !frozen_preview->z_row.allFinite() || palette.empty() ||
        !surface_paint_state_code_is_valid(frozen_preview->target_state) ||
        frozen_preview->target_state >= palette.size()))
        return reject(2u, "frozen_input");
    // valid() also admits the trusted first-stroke implicit-default baseline
    // and a renderer-qualified Store projection. Neither is Page authority yet.
    // Committed reuse, however, requires an already published Page value.
    if (!frozen_preview && !baseline.page_authority)
        return reject(3u, "not_page_authority");
    // Cache hits must still observe asynchronous lookup diagnostics from the
    // capture draw. This poll checks availability and never waits for a query.
    poll_hierarchy_lookup_fault_query(src);
    if (snapshot.valid && snapshot.lookup_fault_count != src.hierarchy_lookup_fault_count)
        return reject(12u, "capture_lookup_fault");

    std::array<GLint, 4> viewport{};
    GLint framebuffer = 0, samples = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_VIEWPORT, viewport.data());
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_SAMPLES, &samples);
    // One optional color/depth pair, including MSAA. A large viewport falls
    // back without acquiring any extra archive or model-sized allocation.
    constexpr uint64_t budget = 128ull << 20;
    const uint64_t bytes_per_pixel = 8ull * std::max(1, samples);
    if (viewport[2] <= 0 || viewport[3] <= 0 || samples < 0 ||
        uint64_t(viewport[2]) * uint64_t(viewport[3]) > budget / bytes_per_pixel) {
        return reject(4u, "frame_budget");
    }
    const uint64_t bytes = uint64_t(viewport[2]) * viewport[3] * bytes_per_pixel;
    std::array<uint64_t, 8> context_parts{};
    uint64_t context = hover_frame_cache_context_signature(src, palette,
        model, view, projection, clipping, show_wireframe, RenderBackend::SparsePreview,
        PaintProfiling::gpu_paint_sparse_preview_display_aa_enabled(),
        viewport, framebuffer, samples, false, guides, &context_parts);
    uint64_t context_without_height_guide = hover_frame_cache_context_signature(src, palette,
        model, view, projection, clipping, show_wireframe, RenderBackend::SparsePreview,
        PaintProfiling::gpu_paint_sparse_preview_display_aa_enabled(),
        viewport, framebuffer, samples, false, guides);
    // In the admitted single-volume View3D pass only the background precedes
    // this mesh. Selection, bed, cursor and UI are drawn after cache restore.
    hover_frame_cache_hash_value(context, background_signature);
    hover_frame_cache_hash_value(context_without_height_guide, background_signature);
    hover_frame_cache_hash_value(context_parts[0], background_signature);
    const uint64_t input = frozen_preview ? page_height_input_signature(*frozen_preview) : 0u;
    const bool value_matches = snapshot.revision == baseline.revision &&
        snapshot.identity == baseline.semantic_identity;
    const bool input_matches = frozen_preview ?
        !snapshot.committed && snapshot.input_signature == input : snapshot.committed;
    const bool storage_matches = src.hover_frame_cache_width == viewport[2] &&
        src.hover_frame_cache_height == viewport[3] && src.hover_frame_cache_samples == samples &&
        ::glIsFramebuffer(src.hover_frame_cache_fbo) &&
        ::glIsRenderbuffer(src.hover_frame_cache_color_renderbuffer) &&
        ::glIsRenderbuffer(src.hover_frame_cache_depth_stencil_renderbuffer);
    const bool matches = snapshot.valid && src.hover_frame_cache_valid && value_matches &&
        snapshot.context_signature == context && input_matches && storage_matches;
    const uint64_t started = PaintProfiling::timestamp_us();
    if (matches && blit_hover_frame_cache(src, viewport, framebuffer, false)) {
        ++snapshot.hits;
        ++src.hover_frame_cache_hit_count;
        src.last_render_used_gpu = true;
        src.last_render_used_pending_composite = frozen_preview != nullptr;
        src.last_render_provisional = snapshot.display_only;
        src.last_render_compact_display = false;
        if (guides && guides->height_hover_active &&
            !render_indexed_source_body(src,palette,model,view,projection,clipping,*guides,true))
            return reject(16u, "height_guide_draw");
        if (snapshot.hits <= 3u || snapshot.hits % 32u == 0u)
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_frame_snapshot result=hit stroke_id=" << snapshot.stroke_id
                    << " committed=" << snapshot.committed << " display_only=" << snapshot.display_only << " hits=" << snapshot.hits
                    << " restore_us=" << PaintProfiling::timestamp_us() - started
                    << " cache_bytes=" << bytes
                    << " page_upload_bytes=0 hierarchy_draw_calls=0 authority_mutated=0";
            });
        return true;
    }
    const bool had_snapshot = snapshot.valid;
    const bool display_only = snapshot.display_only;
    if (had_snapshot) {
        const bool context_matches = snapshot.context_signature == context;
        const bool context_without_height_guide_matches =
            snapshot.context_without_height_guide_signature == context_without_height_guide;
        const bool guide_only_context_mismatch = !context_matches &&
            context_without_height_guide_matches;
        const bool cache_role_matches = src.hover_frame_cache_height_composite &&
            !src.hover_frame_cache_legacy_baseline && !src.hover_frame_cache_transient_body;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_frame_snapshot result=invalidated stroke_id=" << snapshot.stroke_id
                << " context_matches=" << context_matches
                << " context_without_height_guide_matches="
                << context_without_height_guide_matches
                << " guide_only_context_mismatch=" << guide_only_context_mismatch
                << " model_context_matches=" << (snapshot.context_part_signatures[0] == context_parts[0])
                << " camera_matches=" << (snapshot.context_part_signatures[1] == context_parts[1])
                << " projection_matches=" << (snapshot.context_part_signatures[2] == context_parts[2])
                << " clipping_matches=" << (snapshot.context_part_signatures[3] == context_parts[3])
                << " palette_matches=" << (snapshot.context_part_signatures[4] == context_parts[4])
                << " program_matches=" << (snapshot.context_part_signatures[5] == context_parts[5])
                << " model_guides_match=" << (snapshot.context_part_signatures[6] == context_parts[6])
                << " height_guide_matches=" << (snapshot.context_part_signatures[7] == context_parts[7])
                << " guide_signature_source=" << (guides ? "explicit_draw_inputs" : "shader_uniforms")
                << " value_matches=" << value_matches
                << " input_matches=" << input_matches
                << " predicate_matches=" << matches
                << " blit_attempted=" << matches << " blit_succeeded=0"
                << " storage_matches=" << storage_matches
                << " cache_valid=" << src.hover_frame_cache_valid
                << " cache_role_matches=" << cache_role_matches
                << " snapshot_context=" << snapshot.context_signature
                << " current_context=" << context
                << " snapshot_context_without_height_guide="
                << snapshot.context_without_height_guide_signature
                << " current_context_without_height_guide="
                << context_without_height_guide
                << " snapshot_commit_revision=" << snapshot.revision.commit_revision
                << " current_commit_revision=" << baseline.revision.commit_revision
                << " snapshot_visible_hash=" << snapshot.identity.visible_hash
                << " current_visible_hash=" << baseline.semantic_identity.visible_hash
                << " snapshot_input_signature=" << snapshot.input_signature
                << " current_input_signature=" << input
                << " snapshot_viewport=" << snapshot.viewport_width << "x"
                << snapshot.viewport_height << " current_viewport=" << viewport[2] << "x"
                << viewport[3] << " snapshot_framebuffer=" << snapshot.framebuffer
                << " current_framebuffer=" << framebuffer
                << " snapshot_samples=" << snapshot.samples << " current_samples=" << samples
                << " committed=" << snapshot.committed << " fallback=verified_page_draw";
        });
        invalidate_page_frame_capture(src);
    }
    if (display_only) return reject(17u, "commit_display_context_changed");
    const auto recipe = src.height_compact_recipe;
    const bool recipe_redraw = !frozen_preview && recipe && recipe->armed();
    const auto* draw_preview = frozen_preview ? frozen_preview :
        (recipe_redraw ? &recipe->preview() : nullptr);
    if (!draw_preview) return reject(5u, "committed_context_changed");
    if (draw_preview->target_state >= palette.size())
        return reject(14u, "recipe_palette");

    // A private working READY is deliberately not required. Draw the immutable
    // frozen Page baseline with the complete accepted analytic height union.
    const auto baseline_view = residency->view();
    if (!baseline_view.resident || !baseline_view.publication_verified ||
        (baseline_view.logical_hash != baseline.semantic_identity.visible_hash &&
         !(baseline.compatibility_identity_available &&
           baseline_view.logical_hash == baseline.compatibility_identity.visible_hash)))
        return reject(6u, "baseline_view");
    const char* required_uniforms[] = {"gpu_height_paint_enabled", "gpu_height_paint_bands",
        "gpu_height_paint_band_count", "gpu_height_paint_z_row", "gpu_height_paint_color"};
    for (const char* uniform : required_uniforms)
        if (shader->get_uniform_location(uniform) < 0)
            return reject(7u, "height_shader_interface");
    if (!upload_height_paint_bands(src, *draw_preview))
        return reject(8u, "height_upload");
    // Reuse the allocation owner, not another cache's pixel content. This also
    // retires the optional pending-color attachment before the bounded capture.
    invalidate_page_frame_capture(src);
    GpuPaintIndexedBodyGuides paint_guides = guides ? *guides : GpuPaintIndexedBodyGuides{};
    paint_guides.height_hover_active = false;
    // Capture paint only; moving white height guides are a later overlay.
    shader->set_uniform("gpu_height_preview_enabled", false);
    const bool compact_drawn = guides && render_page_recovery(src, palette,
        model, view, projection, clipping, false, &paint_guides, draw_preview, true, recipe_redraw);
    if (recipe_redraw && (!compact_drawn || src.last_render_provisional))
        return reject(15u, "recipe_draw");
    if (!compact_drawn && !render_mesh(src, palette, model, view, projection, clipping, false,
        RenderBackend::SparsePreview, PaintProfiling::gpu_paint_sparse_preview_display_aa_enabled(),
        false, 0u, &baseline_view, true, frozen_preview->stroke_id, false, frozen_preview,
        false, false, nullptr, false, &paint_guides, false, nullptr, nullptr, background_signature))
        return reject(9u, "baseline_draw");
    src.last_render_used_pending_composite = !recipe_redraw;
    // Model guide uniforms are part of the context signature. Screen cursor,
    // selection and UI are rendered later and are never captured here.
    bool draw_okay = true;
    while (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) draw_okay = false;
    if (!draw_okay) return reject(10u, "draw_gl_error");
    if (!compact_drawn && hierarchy_lookup_fault_latched_for_view(src, baseline_view))
        return reject(12u, "capture_lookup_fault");
    const bool captured = ensure_hover_frame_cache(src, viewport[2], viewport[3], samples) &&
        blit_hover_frame_cache(src, viewport, framebuffer, true);
    if (captured) {
        src.hover_frame_cache_valid = true;
        src.hover_frame_cache_legacy_baseline = false;
        src.hover_frame_cache_transient_body = false;
        src.hover_frame_cache_height_composite = true;
        src.hover_frame_cache_source_surface_depth = false;
        src.hover_frame_cache_inherited_source_depth = false;
        src.hover_frame_cache_adoption_receipt = {};
        snapshot = {};
        snapshot.revision = baseline.revision;
        snapshot.identity = baseline.semantic_identity;
        snapshot.context_signature = context;
        snapshot.context_without_height_guide_signature = context_without_height_guide;
        snapshot.context_part_signatures = context_parts;
        snapshot.input_signature = page_height_input_signature(*draw_preview);
        snapshot.stroke_id = draw_preview->stroke_id;
        snapshot.lookup_fault_count = src.hierarchy_lookup_fault_count;
        snapshot.viewport_width = viewport[2];
        snapshot.viewport_height = viewport[3];
        snapshot.framebuffer = framebuffer;
        snapshot.samples = samples;
        snapshot.valid = true;
        snapshot.committed = recipe_redraw;
        src.page_frame_fallback_reason = 0u;
        ++src.hover_frame_cache_capture_count;
    }
    if (!recipe_redraw) {
        // Keep the exact input, not its digest, before the host retires it.
        src.height_compact_recipe.reset();
        if (captured && compact_drawn && src.last_render_compact_display &&
            compact_value_key_matches(src.compact_display_value_key, baseline, src)) {
            try {
                auto captured_recipe = surface_paint_host_shared<GpuPaintHeightCompactRecipe>(
                    *draw_preview, src.compact_display_value_key, src.root_display_projection,
                    src.hierarchy_lookup_fault_count);
                // Source GL allocations already exist. Only this small input
                // is new; the existing history quota includes its real charge.
                const uint64_t active = uint64_t(src.root_display_uploaded_bytes) +
                    src.compact_mixed_roots_uploaded_bytes + src.compact_mixed_uploaded_bytes;
                if (gpu_paint_compact_history_fits(active,
                        gpu_paint_memory_add(compact_history_retained_bytes(src),
                            captured_recipe->retained_bytes()), src.compact_display_history_cache.size()))
                    src.height_compact_recipe = std::move(captured_recipe);
            } catch (const std::bad_alloc&) {
                // Optional geometry retention never changes the accepted frame.
            }
        }
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_page_frame_snapshot result=" << (captured ? "captured" : "capture_failed")
            << " stroke_id=" << draw_preview->stroke_id
            << " base_commit_revision=" << baseline.revision.commit_revision
            << " input_signature=" << input << " cache_bytes=" << (captured ? bytes : 0u)
            << " budget_bytes=" << budget << " capture_and_draw_us=" << PaintProfiling::timestamp_us() - started
            << " compact_height_union=" << PaintProfiling::bool_flag(compact_drawn)
            << " committed_geometry_redraw=" << PaintProfiling::bool_flag(recipe_redraw)
            << " geometry_recipe_bytes=" << (src.height_compact_recipe ?
                src.height_compact_recipe->retained_bytes() : 0u)
            << " baseline=verified_page frozen_input=1 private_working_draw=0 authority_mutated=0";
    });
    if (!captured) release_hover_frame_cache(src);
    if (guides && guides->height_hover_active &&
        !render_indexed_source_body(src,palette,model,view,projection,clipping,*guides,true))
        return reject(16u, "height_guide_draw");
    return true; // The correct frame was drawn even if optional capture failed.
}

bool GpuPaintRenderer::adopt_page_height_snapshot(GpuPaintMeshResources& src,
    const GpuPaintHeightRangePreview& preview, const GpuPaintCanonicalPageBaseline& predecessor,
    const GpuPaintCanonicalPageBaseline& published, uint64_t working_serial) const
{
    if (src.gap_preview_active) return false;
    auto& snapshot = src.page_frame_snapshot;
    const auto receipt = published.receipt;
    poll_hierarchy_lookup_fault_query(src);
    const bool snapshot_ready = snapshot.valid && !snapshot.committed && src.hover_frame_cache_valid;
    const bool input_matches = snapshot.stroke_id == preview.stroke_id &&
        snapshot.input_signature == page_height_input_signature(preview);
    const bool predecessor_matches = snapshot.revision == predecessor.revision &&
        snapshot.identity == predecessor.semantic_identity;
    const bool residency_matches = src.paged_store_residency &&
        src.paged_store_residency->status() == GpuPaintPagedStoreResidencyStatus::Ready &&
        src.paged_store_residency->matches(published.revision, published.semantic_identity);
    const uint64_t drain_hits = snapshot.hits;
    const bool accepted = snapshot_ready && input_matches && predecessor_matches && residency_matches &&
        snapshot.lookup_fault_count == src.hierarchy_lookup_fault_count &&
        predecessor.valid() && published.valid() && published.page_authority && receipt &&
        receipt->authority_eligible() && receipt->page_evidence_complete() &&
        receipt->authority_operation() == GpuPaintCanonicalPageAuthorityOperation::HeightRange &&
        receipt->base_commit_revision() == predecessor.revision.commit_revision &&
        receipt->working_update_serial() == working_serial && working_serial != 0u &&
        receipt->predecessor_page_semantic_identity() == predecessor.semantic_identity &&
        receipt->matches_page_semantic(published.revision, published.semantic_identity,
            published.root_count, published.default_state) &&
        published.revision.mesh_revision == predecessor.revision.mesh_revision &&
        published.revision.domain_revision == predecessor.revision.domain_revision &&
        published.root_count == predecessor.root_count &&
        published.default_state == predecessor.default_state &&
        predecessor.revision.commit_revision != UINT64_MAX &&
        published.revision.commit_revision == predecessor.revision.commit_revision + 1u &&
        published.revision.stroke_id == preview.stroke_id;
    bool geometry_armed = false;
    const auto recipe = src.height_compact_recipe;
    if (recipe) {
        const GpuPaintHeightCompactRecipeAdmission admission {
            snapshot_ready,
            recipe->same_input(preview) && input_matches,
            predecessor_matches && compact_value_key_matches(recipe->predecessor(), predecessor, src) &&
                compact_value_key_matches(src.compact_display_value_key, predecessor, src),
            receipt && receipt->authority_operation() == GpuPaintCanonicalPageAuthorityOperation::HeightRange,
            receipt && receipt->authority_eligible() && receipt->page_evidence_complete(),
            receipt && receipt->matches_page_semantic(published.revision, published.semantic_identity,
                published.root_count, published.default_state),
            receipt && working_serial != 0u && receipt->working_update_serial() == working_serial,
            predecessor.revision.commit_revision != UINT64_MAX &&
                published.revision.commit_revision == predecessor.revision.commit_revision + 1u,
            predecessor.valid() && published.valid() && published.page_authority &&
                published.revision.mesh_revision == predecessor.revision.mesh_revision &&
                published.revision.domain_revision == predecessor.revision.domain_revision &&
                published.root_count == predecessor.root_count &&
                published.default_state == predecessor.default_state &&
                published.revision.stroke_id == preview.stroke_id,
            recipe->geometry() == src.root_display_projection && src.compact_mixed_ready,
            recipe->lookup_faults() == src.hierarchy_lookup_fault_count &&
                snapshot.lookup_fault_count == src.hierarchy_lookup_fault_count,
            residency_matches
        };
        if (accepted && gpu_paint_height_compact_recipe_admitted(admission) &&
            compact_history_headroom(gpu_paint_query_memory_budget(0u).telemetry) &&
            park_complete_compact_display(src)) {
            trim_compact_display_history(src, 0u, true);
            if (height_recipe_geometry(src, *recipe)) {
                recipe->m_target = compact_value_key(published, src.mesh_idx);
                geometry_armed = recipe->armed();
            }
        }
        if (!geometry_armed) src.height_compact_recipe.reset();
    }
    if (accepted) {
        snapshot.revision = published.revision;
        snapshot.identity = published.semantic_identity;
        snapshot.committed = true;
        snapshot.hits = 0u;
    } else if (snapshot.valid) {
        release_hover_frame_cache(src);
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_page_frame_adoption result=" << (accepted ? "armed" : "rejected")
            << " stroke_id=" << preview.stroke_id << " target_commit_revision=" << published.revision.commit_revision
            << " page_evidence=" << (receipt && receipt->page_evidence_complete())
            << " snapshot_ready=" << snapshot_ready << " input_matches=" << input_matches
            << " predecessor_matches=" << predecessor_matches << " residency_matches=" << residency_matches
            << " working_serial=" << working_serial << " drain_hits=" << drain_hits
            << " geometry_recipe_armed=" << geometry_armed
            << " geometry_recipe_bytes=" << (geometry_armed ? recipe->retained_bytes() : 0u)
            << " geometry_policy=sealed_height_compact_v1 recipe_raw_archive_retained=0"
            << " context_recheck_required=1 authority_mutated=0";
    });
    return accepted;
}

uint64_t GpuPaintRenderer::committed_page_height_geometry_stroke(
    const GpuPaintMeshResources& src) const noexcept
{
    const auto recipe = src.height_compact_recipe;
    return recipe && recipe->armed() ? recipe->preview().stroke_id : 0u;
}

bool GpuPaintRenderer::retain_page_commit_display(GpuPaintMeshResources& src,
    const GpuPaintCanonicalPageBaseline& predecessor,
    const GpuPaintCanonicalPageBaseline& published, uint64_t stroke_id) const
{
    auto& color = src.pending_color_cache;
    auto frame = color.frame;
    const auto residency = src.paged_store_residency;
    const auto owner = residency ? residency->canonical_store_owner() : nullptr;
    if (!predecessor.valid() || !published.valid() || !published.page_authority ||
        !owner || owner->page_authority_circuit_broken() || !residency ||
        !residency->matches(published.revision,published.semantic_identity) ||
        owner->current_page_baseline().revision != published.revision ||
        owner->current_page_baseline().semantic_identity != published.semantic_identity ||
        !src.canonical_frame_cache_scope_isolated || src.hierarchy_lookup_fault_latched ||
        !color.valid || !frame.valid || !src.hover_frame_cache_valid ||
        color.signature != src.hover_frame_cache_signature ||
        frame.stroke_id != stroke_id || published.revision.stroke_id != stroke_id ||
        frame.revision != predecessor.revision || frame.identity != predecessor.semantic_identity ||
        published.revision.mesh_revision != predecessor.revision.mesh_revision ||
        published.revision.domain_revision != predecessor.revision.domain_revision ||
        published.revision.commit_revision != predecessor.revision.commit_revision + 1u ||
        frame.lookup_fault_count != src.hierarchy_lookup_fault_count ||
        color.width != src.hover_frame_cache_width || color.height != src.hover_frame_cache_height ||
        color.samples != src.hover_frame_cache_samples || !::glIsFramebuffer(src.hover_frame_cache_fbo))
        return false;
    // Reuse existing storage: color from the last complete accepted preview,
    // depth from its complete model baseline. No duplicate Page or GPU owner.
    const std::array<GLint,4> viewport {0,0,color.width,color.height};
    if (!transfer_pending_color_cache(color,viewport,src.hover_frame_cache_fbo,color.samples,false)) {
        // The destination may have been partially overwritten.
        invalidate_frame_images(src);
        return false;
    }
    invalidate_page_frame_capture(src);
    frame.revision = published.revision;
    frame.identity = published.semantic_identity;
    frame.committed = true;
    frame.display_only = true;
    src.page_frame_snapshot = frame;
    src.hover_frame_cache_valid = true;
    src.hover_frame_cache_height_composite = true;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_commit_display_hold result=retained stroke_id=" << stroke_id
            << " commit_revision=" << published.revision.commit_revision
            << " additional_gpu_bytes=0 exact_frame_receipt=0 authority_mutated=0";
    });
    return true;
}

void GpuPaintRenderer::release_page_height_snapshot(GpuPaintMeshResources& src) const
{
    if (src.page_frame_snapshot.valid) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_frame_snapshot result=released stroke_id="
                << src.page_frame_snapshot.stroke_id
                << " committed=" << src.page_frame_snapshot.committed
                << " hits=" << src.page_frame_snapshot.hits << " authority_mutated=0";
        });
        release_hover_frame_cache(src);
    }
}

namespace {

// Counts visits, including aliases and physically subdivided uniform trees.
// Canonical-folded logical_node_count is not a physical allocation bound.
bool count_compact_display_node(
    GpuPaintArchiveReadCursor& reader, const GpuPaintArchiveNode& node,
    uint32_t depth, uint64_t& groups, uint64_t group_limit,
    const char* limit_reason, uint32_t& max_material,
    const std::atomic<bool>& cancelled, uint64_t& visited,
    const char*& failure_reason)
{
    GpuPaintArchivePage page;
    bool branch = false;
    if (!read_compact_display_node(reader, node, depth, max_material,
            page, branch, cancelled, visited, failure_reason)) return false;
    if (!branch) return true;
    if (groups == group_limit) {
        failure_reason = limit_reason;
        return false;
    }
    ++groups;
    const auto arity = surface_paint_subdivision_child_count(gpu_paint_sparse_subdivision(node[1]));
    for (uint32_t child = 0u; child < arity; ++child) {
        const size_t offset = size_t(child) * 4u;
        const GpuPaintArchiveNode child_node{{
            page[offset], page[offset + 1u],
            page[offset + 2u], page[offset + 3u]}};
        if (!count_compact_display_node(reader, child_node, depth + 1u,
                groups, group_limit, limit_reason, max_material,
                cancelled, visited, failure_reason))
            return false;
    }
    return true;
}

// Compile only within the exact admitted reservation; generation validation
// remains mandatory even when archive metadata supplied the visit count.
bool compact_display_archive_group_count(
    const GpuPaintWorkingPageArchive& archive,
    const std::atomic<bool>& cancelled, uint64_t& groups)
{
    if (!archive.page_visit_counts_valid ||
        archive.block_page_visits.size() != archive.blocks.size() ||
        archive.block_root_references.size() != archive.blocks.size())
        return false;
    groups = 0u;
    for (size_t block = 0u; block < archive.blocks.size(); ++block) {
        if ((block & 4095u) == 0u &&
            cancelled.load(std::memory_order_relaxed)) return false;
        const uint64_t visits = archive.block_page_visits[block];
        const uint32_t roots = archive.block_root_references[block];
        if ((roots == 0u) != (visits == 0u) || visits < roots ||
            (roots != 0u && !archive.has_block(static_cast<uint32_t>(block))) ||
            visits > UINT64_MAX - groups)
            return false;
        groups += visits;
    }
    return true;
}

// This is a display derivative of an immutable, publication-verified archive.
// 0..127 are printable uniform states; 255 means an exact mixed Page lookup.
// A structural Inherited state needs a separate legacy baseline and is rejected.
void build_root_display_projection(
    const std::shared_ptr<GpuPaintRootDisplayProjection>& candidate)
{
    try {
        const auto& archive = *candidate->archive;
        auto previous_display = candidate->compact_reuse_baseline;
        // Keep this lease outside the private scope; its last archive/control
        // block must not debit the new producer's workspace when it retires.
        const auto previous_archive = previous_display ? previous_display->source() : nullptr;
        const uint32_t count = archive.source_root_count;
        if (count == 0u || count > (64u << 20u) ||
            archive.page_semantic_tree == nullptr ||
            archive.page_semantic_tree->identity.default_state != 0u) {
            candidate->failed.store(true, std::memory_order_release);
            return;
        }
        SurfacePaintHostVector<uint8_t> labels(count, uint8_t(0));
        SurfacePaintHostVector<uint8_t> seen((size_t(count) + 7u) / 8u, uint8_t(0));
        uint32_t uniform = 0u, mixed = 0u, max_material = 0u;
        std::vector<std::array<uint32_t, 2>> mixed_ranges;
        bool mixed_ranges_complete = true;
        // Charge exact physical demand plus the complete private read window.
        // Close the private scope before publishing allocations to the owner.
        SurfacePaintHostMemoryScope compact_memory(
            candidate->compact_requested ?
                candidate->compact_build_host_limit_bytes :
                GpuPaintArchiveReadCursor::max_cache_bytes);
        SurfacePaintHostVector<uint32_t> compact_words;
        SurfacePaintHostVector<std::array<uint32_t, 2>> compact_roots;
        const char* compact_setting =
            std::getenv("CREALITY_GPU_PAINT_COMPACT_DISPLAY");
        bool compact_failed = !candidate->compact_requested ||
            (compact_setting != nullptr &&
             std::strcmp(compact_setting, "0") == 0);
        if (compact_failed) candidate->compact_build_failure_reason =
            candidate->compact_requested ? "disabled" : "not_admitted";
        bool physical_counts_complete = archive.page_visit_counts_valid;
        GpuPaintArchiveReadCursor reader(archive,
            candidate->compact_requested && archive.has_deferred_blocks() ?
                GpuPaintArchiveReadCursor::compact_cached_blocks :
                GpuPaintArchiveReadCursor::cached_blocks);
        uint64_t visited = 0u;
        for (size_t i = 0; i < archive.roots.size(); ++i) {
            if ((i & 4095u) == 0u &&
                candidate->cancelled.load(std::memory_order_relaxed))
                return;
            const auto& root = archive.roots[i];
            if (root.facet >= count) {
                candidate->failed.store(true, std::memory_order_release);
                return;
            }
            const size_t byte = size_t(root.facet) >> 3u;
            const uint8_t bit = uint8_t(1u << (root.facet & 7u));
            if ((seen[byte] & bit) != 0u) {
                candidate->failed.store(true, std::memory_order_release);
                return;
            }
            seen[byte] |= bit;
            if (!gpu_paint_sparse_node_tag_valid(root.node[1])) {
                candidate->failed.store(true, std::memory_order_release);
                return;
            }
            const uint32_t kind = root.node[1] & 7u;
            if (kind == 1u && root.node[0] <= kSurfacePaintMaterialCount &&
                root.node[2] == UINT32_MAX && root.node[3] == 0u) {
                labels[root.facet] = uint8_t(root.node[0]);
                max_material = std::max(max_material, root.node[0]);
                ++uniform;
                physical_counts_complete = physical_counts_complete &&
                    (!root.blocks || root.blocks->empty());
            } else if (kind == 3u &&
                       root.node[0] == uint32_t(SurfacePaintState::Invalid) &&
                       root.node[2] != UINT32_MAX && root.node[3] != 0u) {
                labels[root.facet] = uint8_t(255);
                ++mixed;
                physical_counts_complete = physical_counts_complete &&
                    root.logical_digest.valid() && root.blocks && !root.blocks->empty();
                if (mixed_ranges_complete) {
                    const uint32_t index = static_cast<uint32_t>(i);
                    if (!mixed_ranges.empty() &&
                        mixed_ranges.back()[1] == index)
                        mixed_ranges.back()[1] = index + 1u;
                    else
                        mixed_ranges.push_back({index, index + 1u});
                    // Many tiny runs cost more draw calls than the old root
                    // stream. Retain the verified labels but use its draw path.
                    if (mixed_ranges.size() > 256u) {
                        mixed_ranges.clear();
                        mixed_ranges_complete = false;
                    }
                }
            } else {
                candidate->failed.store(true, std::memory_order_release);
                return;
            }
        }
        if (candidate->cancelled.load(std::memory_order_relaxed)) return;
        if (!compact_failed) {
            uint64_t groups = 0u;
            uint64_t reader_bytes = archive.has_deferred_blocks() ?
                reader.cache_limit_bytes() : 0u;
            SurfacePaintHostVector<std::array<uint32_t, 2>> reused_roots;
            if (physical_counts_complete && compact_display_archive_group_count(
                    archive, candidate->cancelled, groups)) {
                candidate->compact_build_count_source = "archive_page_visits";
            } else {
                physical_counts_complete = false;
                // Missing physical evidence never substitutes semantic counts.
                // Use the same bounded reader and validations as the compiler.
                candidate->compact_build_count_source = "verified_page_walk";
                groups = 0u;
                // Count visits as validated work, without reserving their raw
                // representation. Only the eventual shared output consumes the
                // compact word/GPU grant; the reader and cancellation stay bounded.
                const uint64_t group_limit = gpu_paint_sparse_hierarchy_node_budget() / 4u;
                const char* limit_reason = "physical_work_limit";
                for (size_t i = 0u; !compact_failed && i < archive.roots.size(); ++i) {
                    if ((i & 4095u) == 0u &&
                        candidate->cancelled.load(std::memory_order_relaxed)) return;
                    const auto& root = archive.roots[i];
                    if ((root.node[1] & 7u) != 3u) continue;
                    if (!count_compact_display_node(reader, root.node, 0u,
                            groups, group_limit, limit_reason, max_material,
                            candidate->cancelled, visited,
                            candidate->compact_build_failure_reason)) {
                        compact_failed = true;
                        break;
                    }
                }
                if (compact_failed) candidate->compact_build_memory_limited =
                    std::strcmp(candidate->compact_build_failure_reason, "host_limit") == 0 ||
                    std::strcmp(candidate->compact_build_failure_reason, "gpu_limit") == 0;
            }
            if (candidate->cancelled.load(std::memory_order_relaxed)) return;
            if (!compact_failed && physical_counts_complete && previous_archive && previous_display) {
                reused_roots.reserve(mixed);
                uint64_t reusable_groups = 0u;
                if (!GpuPaintCompactDisplayCompile::select_reused(archive, *previous_archive,
                        *previous_display, groups, candidate->cancelled, reused_roots, reusable_groups)) return;
                if (!reused_roots.empty()) {
                    candidate->compact_reused_roots = reused_roots.size();
                    candidate->compact_reused_physical_groups = reusable_groups;
                    max_material = std::max(max_material, previous_display->max_material());
                    reader_bytes += previous_display->retained_bytes();
                }
            }
            reader_bytes += uint64_t(reused_roots.capacity()) * 8u;
            candidate->compact_build_planned_groups = groups;
            candidate->compact_build_planned_mixed_roots = mixed;
            if (!compact_failed) {
                const size_t seed_words = !reused_roots.empty() ? previous_display->words().size() : 0u;
                GpuPaintCompactGroupDedup dedup;
                // Physical visits may share the same four-token subtree. Admit
                // fixed scratch and a small initial pool, then grow only actual
                // output within the unchanged host/GPU and final-word limits.
                const auto shared_plan = gpu_paint_compact_display_streaming_plan(
                    groups, mixed, kCompactGroupWordLimit,
                    reader_bytes + GpuPaintCompactGroupDedup::scratch_limit_bytes,
                    compact_memory.limit_bytes, candidate->compact_build_gpu_limit_bytes, seed_words);
                const bool dedup_enabled = mixed != 0u && shared_plan.admitted() && dedup.initialize();
                auto plan = dedup_enabled ? shared_plan : gpu_paint_compact_display_streaming_plan(
                    groups, mixed, kCompactGroupWordLimit, reader_bytes,
                    compact_memory.limit_bytes, candidate->compact_build_gpu_limit_bytes, seed_words);
                if (dedup_enabled)
                    candidate->compact_dedup_scratch_bytes = GpuPaintCompactGroupDedup::scratch_limit_bytes;
                candidate->compact_build_planned_host_peak_bytes = plan.host_peak_bytes;
                if (!plan.admitted()) {
                    compact_failed = true;
                    candidate->compact_build_failure_reason =
                        gpu_paint_compact_display_allocation_status_name(plan.status);
                    candidate->compact_build_memory_limited =
                        plan.status == GpuPaintCompactDisplayAllocationStatus::HostLimit ||
                        plan.status == GpuPaintCompactDisplayAllocationStatus::GpuLimit;
                } else {
                    try {
                        compact_words.reserve(plan.word_count);
                        compact_roots.reserve(plan.mixed_root_count);
                        visited = 0u;
                        uint64_t physical_words = 0u;
                        const auto result = GpuPaintCompactDisplayCompile::compile(archive, reader,
                            previous_display.get(), reused_roots, candidate->compact_reused_physical_groups,
                            groups, plan.mixed_root_count, plan.word_limit, compact_words, compact_roots,
                            max_material, dedup_enabled ? &dedup : nullptr, candidate->cancelled,
                            visited, physical_words, candidate->compact_build_failure_reason, &plan);
                        if (result == GpuPaintCompactDisplayCompile::Result::Cancelled) return;
                        compact_failed = result == GpuPaintCompactDisplayCompile::Result::Failed;
                        if (compact_failed) candidate->compact_build_memory_limited =
                            // word_limit can be the current host/GPU grant,
                            // so retain the existing one-shot inactive-cache retry.
                            std::strcmp(candidate->compact_build_failure_reason, "word_limit") == 0 ||
                            std::strcmp(candidate->compact_build_failure_reason, "compact_growth_host_limit") == 0 ||
                            std::strcmp(candidate->compact_build_failure_reason, "private_host_limit") == 0 ||
                            std::strcmp(candidate->compact_build_failure_reason, "shared_host_limit") == 0 ||
                            std::strcmp(candidate->compact_build_failure_reason, "allocation_failed") == 0;
                        candidate->compact_dedup_physical_groups = physical_words / 4u;
                        candidate->compact_dedup_reused_groups = dedup.reused_groups;
                        candidate->compact_dedup_processed_roots = dedup.processed_roots;
                        candidate->compact_dedup_skipped_roots = dedup.skipped_roots;
                        dedup.release();
                        if (!compact_failed) {
                            const uint64_t packed_bytes = uint64_t(compact_words.size()) * sizeof(uint32_t) + 32u;
                            // Reclaim spare growth capacity only when the
                            // old/new allocation overlap fits this same quota.
                            if (compact_words.capacity() > compact_words.size() &&
                                packed_bytes <= compact_memory.limit_bytes &&
                                compact_memory.used_bytes <= compact_memory.limit_bytes - packed_bytes) {
                                try {
                                    SurfacePaintHostVector<uint32_t> packed;
                                    packed.reserve(compact_words.size());
                                    packed.insert(packed.end(), compact_words.begin(), compact_words.end());
                                    compact_words.swap(packed);
                                    candidate->compact_dedup_repacked = true;
                                } catch (const std::bad_alloc&) {
                                    // Optional capacity reduction has no effect
                                    // on the already validated display tokens.
                                }
                            }
                            const auto final_plan = gpu_paint_compact_display_allocation_plan(
                                compact_words.size() / 4u, compact_roots.size(), kCompactGroupWordLimit,
                                reader_bytes, compact_memory.limit_bytes,
                                candidate->compact_build_gpu_limit_bytes, true);
                            if (!final_plan.admitted()) {
                                candidate->compact_build_failure_reason =
                                    gpu_paint_compact_display_allocation_status_name(final_plan.status);
                                candidate->compact_build_memory_limited =
                                    final_plan.status == GpuPaintCompactDisplayAllocationStatus::HostLimit ||
                                    final_plan.status == GpuPaintCompactDisplayAllocationStatus::GpuLimit;
                                compact_failed = true;
                            }
                        }
                    } catch (const SurfacePaintHostMemoryScopeExceeded&) {
                        compact_failed = true;
                        candidate->compact_build_memory_limited = true;
                        candidate->compact_build_failure_reason = "private_host_limit";
                    } catch (const SurfacePaintHostMemoryExceeded&) {
                        compact_failed = true;
                        candidate->compact_build_memory_limited = true;
                        candidate->compact_build_failure_reason = "shared_host_limit";
                    } catch (const std::bad_alloc&) {
                        compact_failed = true;
                        candidate->compact_build_memory_limited = true;
                        candidate->compact_build_failure_reason = "allocation_failed";
                    }
                }
            }
        }
        if (candidate->cancelled.load(std::memory_order_relaxed)) return;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_compact_group_reuse result=" << (compact_failed ? "rejected" : "complete")
                << " working_revision=" << candidate->working_revision
                << " physical_groups=" << candidate->compact_dedup_physical_groups
                << " shared_groups=" << compact_words.size() / 4u
                << " reused_groups=" << candidate->compact_dedup_reused_groups
                << " processed_roots=" << candidate->compact_dedup_processed_roots
                << " skipped_roots=" << candidate->compact_dedup_skipped_roots
                << " scratch_limit_bytes=" << candidate->compact_dedup_scratch_bytes
                << " host_peak_bytes=" << compact_memory.peak_bytes
                << " host_limit_bytes=" << compact_memory.limit_bytes
                << " repacked=" << PaintProfiling::bool_flag(candidate->compact_dedup_repacked)
                << " exact_reused_roots=" << candidate->compact_reused_roots
                << " exact_reused_physical_groups=" << candidate->compact_reused_physical_groups
                << " encoded_seed_process_bytes=" << GpuPaintCompactDisplayReuse::globally_retained_bytes()
                << " encoded_seed_process_limit_bytes=" << GpuPaintCompactDisplayReuse::process_limit_bytes
                << " policy=exact_four_token_subtrees_v2 allocation_policy=streamed_per_root"
                << " levels_preserved=1 authority_mutated=0";
        });
        candidate->compact_build_actual_groups = compact_words.size() / 4u;
        candidate->compact_build_actual_mixed_roots = compact_roots.size();
        if (compact_failed) {
            SurfacePaintHostVector<uint32_t>().swap(compact_words);
            SurfacePaintHostVector<std::array<uint32_t, 2>>().swap(compact_roots);
        }
        candidate->compact_build_host_peak_bytes = compact_memory.peak_bytes;
        compact_memory.close();
        candidate->labels = std::move(labels);
        candidate->mixed_ranges = std::move(mixed_ranges);
        candidate->compact_build_complete = !compact_failed &&
            compact_roots.size() == mixed &&
            compact_words.size() % 4u == 0u;
        candidate->compact_build_failed = !candidate->compact_build_complete;
        // The copied output no longer needs the old seed. Retire both owner
        // references before replacement admission, after the private scope.
        candidate->compact_reuse_baseline.reset();
        previous_display.reset();
        if (candidate->compact_build_complete) {
            candidate->compact_mixed_roots = std::move(compact_roots);
            candidate->compact_group_words = std::move(compact_words);
            candidate->compact_reuse = GpuPaintCompactDisplayReuse::create(candidate->archive,
                candidate->compact_mixed_roots, candidate->compact_group_words, max_material);
        }
        candidate->compact_reuse_baseline.reset();
        candidate->mixed_ranges_complete = mixed_ranges_complete;
        candidate->uniform_roots = uniform;
        candidate->mixed_roots = mixed;
        if (candidate->compact_build_complete) {
            candidate->coverage.identity = archive.page_semantic_tree->identity;
            candidate->coverage.source_roots = count;
            candidate->coverage.explicit_roots = uint32_t(archive.roots.size());
            candidate->coverage.uniform_roots = uniform;
            candidate->coverage.mixed_roots = mixed;
            candidate->coverage.groups = candidate->compact_build_actual_groups;
            candidate->coverage.verified = true;
        }
        candidate->max_material = max_material;
        candidate->reader_materialized_pages = reader.stats().materialized_pages;
        candidate->reader_cached_pages = reader.stats().cached_pages;
        candidate->reader_encoded_blocks = reader.stats().encoded_blocks;
        candidate->reader_encode_us = reader.stats().encode_us;
        candidate->reader_canonical_compact_roots = reader.stats().canonical_compact_roots;
        candidate->reader_canonical_compact_groups = reader.stats().canonical_compact_groups;
        candidate->reader_canonical_compact_failed_roots = reader.stats().canonical_compact_failed_roots;
        candidate->reader_cache_budget_bytes = reader.cache_limit_bytes();
        candidate->reader_cold_blocks = reader.stats().cold_blocks;
        candidate->reader_cold_read_us = reader.stats().cold_read_us;
        candidate->reader_cold_read_bytes = reader.stats().cold_read_bytes;
        candidate->reader_cold_cached_pages = reader.stats().cold_cached_pages;
        candidate->reader_cache_misses = reader.stats().cache_misses;
        candidate->reader_cache_evictions = reader.stats().cache_evictions;
        candidate->reader_cache_peak_bytes = reader.stats().cache_peak_bytes;
        candidate->reader_failed_blocks = reader.stats().failed_blocks;
        candidate->build_elapsed_us =
            PaintProfiling::timestamp_us() - candidate->build_started_us;
        candidate->ready.store(true, std::memory_order_release);
    } catch (...) {
        candidate->failed.store(true, std::memory_order_release);
    }
}

// A frozen display grant belongs only to the exact immutable Page owner.
uint64_t matching_paged_store_stage_budget(
    const GpuPaintMeshResources& src,
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
    const GpuPaintPersistentHierarchyGlView& view,
    uint64_t& resident_bytes)
{
    resident_bytes = 0u;
    if (!src.paged_store_residency) return 0u;
    const auto cache = src.paged_store_residency->page_cache_owner();
    if (!cache || cache.get() != view.cow_parent_page_cache ||
        cache->archive != archive)
        return 0u;
    resident_bytes = src.paged_store_residency->resident_bytes();
    return src.paged_store_residency->staged_budget_bytes();
}

// A compact display is a disposable derivative, not another working Store.
// The frozen Store grant may shrink after selector restoration on re-entry.
// Expand it only with current, explicit host and device headroom, a hard cap,
// and large reserves. Unknown telemetry never expands the grant.
bool compact_display_physical_grant(
    const GpuPaintMemoryTelemetry& telemetry,
    uint64_t additional_host_bytes,
    uint64_t additional_gpu_bytes)
{
    constexpr uint64_t gib = uint64_t(1) << 30u;
    if (!telemetry.host_available_valid ||
        !telemetry.gpu_available_valid ||
        telemetry.source == GpuPaintMemorySource::Unavailable ||
        additional_host_bytes > 2u * gib ||
        additional_gpu_bytes > 2u * gib)
        return false;
    const uint64_t host_reserve = std::max<uint64_t>(
        2u * gib, telemetry.host_total_bytes / 16u);
    const uint64_t gpu_reserve = std::max<uint64_t>(
        gib / 2u, telemetry.gpu_available_bytes / 4u);
    return telemetry.host_available_bytes >=
               gpu_paint_memory_add(additional_host_bytes, host_reserve) &&
           telemetry.gpu_available_bytes >=
               gpu_paint_memory_add(additional_gpu_bytes, gpu_reserve);
}

// A matching Page residency has already passed its own staged budget. On
// painter re-entry the process can temporarily report only a small amount of
// free host memory because the painter's source buffers and CPU projection
// are being restored. Requiring the full 2 GiB telemetry reserve here rejects
// a compact derivative that is smaller than the Page upload it would replace,
// sending the first frame back through a multi-gigabyte synchronous stream.
// Keep a bounded physical guard for the frozen grant, but account only for the
// derivative allocation and a modest emergency reserve. The staged budget
// remains the hard upper bound and unknown telemetry never grants extra space.
bool compact_display_frozen_headroom(
    const GpuPaintMemoryTelemetry& telemetry,
    uint64_t additional_host_bytes,
    uint64_t additional_gpu_bytes)
{
#ifdef __APPLE__
    // At startup the peak estimate already includes both copies. At upload
    // the CPU copy is resident and both arguments name the same new GL bytes.
    const auto spare = metal_compact_headroom(telemetry, paint_compute::unified_memory_headroom());
    return spare != 0u && std::max(additional_host_bytes, additional_gpu_bytes) <= spare;
#else
    constexpr uint64_t gib = uint64_t(1) << 30u;
    constexpr uint64_t host_reserve = uint64_t(512) << 20u;
    constexpr uint64_t gpu_reserve = uint64_t(256) << 20u;
    if (!telemetry.host_available_valid ||
        !telemetry.gpu_available_valid ||
        telemetry.source == GpuPaintMemorySource::Unavailable ||
        additional_host_bytes > 2u * gib ||
        additional_gpu_bytes > 2u * gib)
        return false;
    return telemetry.host_available_bytes >=
               gpu_paint_memory_add(additional_host_bytes, host_reserve) &&
           telemetry.gpu_available_bytes >=
               gpu_paint_memory_add(additional_gpu_bytes, gpu_reserve);
#endif
}

// GL-owner only. Freeze both the reserve peak and a complete GPU copy before
// the worker starts; final GL upload still needs an exact live admission.
void freeze_compact_build_limits(
    GpuPaintRootDisplayProjection& candidate,
    const GpuPaintMemoryBudget& budget,
    uint64_t label_bytes, uint64_t reader_cache_bytes,
    uint64_t history_bytes)
{
    const auto& telemetry = budget.telemetry;
    candidate.compact_build_host_limit_bytes = 0u;
    candidate.compact_build_gpu_limit_bytes = 0u;
#ifndef __APPLE__
    if (!telemetry.host_available_valid || !telemetry.gpu_available_valid ||
        telemetry.source == GpuPaintMemorySource::Unavailable)
        return;
    constexpr uint64_t gib = uint64_t(1) << 30u;
#endif
    const uint64_t fixed_bytes = label_bytes * 3u + reader_cache_bytes;
    const auto remaining = [](uint64_t available, uint64_t retained) {
        return available > retained ? available - retained : 0u;
    };
#ifdef __APPLE__
    const auto spare = metal_compact_headroom(telemetry, paint_compute::unified_memory_headroom());
    const uint64_t compact_bytes = metal_compact_copy_limit(spare,
        candidate.compact_stage_budget_bytes, candidate.compact_admission_owner_bytes,
        history_bytes, fixed_bytes);
    if (!compact_bytes) return;
#else
    const uint64_t frozen_host = remaining(telemetry.host_available_bytes,
        (gib / 2u) + fixed_bytes) / 2u;
    const uint64_t frozen_gpu = remaining(telemetry.gpu_available_bytes,
        (gib / 4u) + label_bytes);
    const uint64_t granted = candidate.compact_stage_budget_bytes != 0u ?
        remaining(candidate.compact_stage_budget_bytes,
            gpu_paint_memory_add(candidate.compact_admission_owner_bytes,
                gpu_paint_memory_add(fixed_bytes, history_bytes))) / 2u :
        budget.selected ? remaining(budget.budget_bytes,
            gpu_paint_memory_add(fixed_bytes, history_bytes)) / 2u : 0u;
    uint64_t compact_bytes = std::min({granted, frozen_host, frozen_gpu, gib});
    if (candidate.compact_stage_budget_bytes != 0u) {
        // The existing physical derivative grant can extend a matching Stage
        // budget; freeze measured headroom under its conservative reserves.
        const uint64_t physical_host = remaining(telemetry.host_available_bytes,
            std::max(2u * gib, telemetry.host_total_bytes / 16u) + fixed_bytes) / 2u;
        const uint64_t physical_gpu = remaining(telemetry.gpu_available_bytes,
            std::max(gib / 2u, telemetry.gpu_available_bytes / 4u) + label_bytes);
        compact_bytes = std::max(compact_bytes,
            std::min({physical_host, physical_gpu, gib - std::min(gib, fixed_bytes)}));
    }
#endif
    candidate.compact_build_host_limit_bytes = compact_bytes + reader_cache_bytes;
    candidate.compact_build_gpu_limit_bytes = compact_bytes;
    if (history_bytes != 0u) {
        // Cached GL owners remain charged during both worker reserve peaks
        // and the later upload. A large mandatory active display may exceed
        // this optional-cache cap only after all inactive entries are gone.
        const uint64_t fixed_display_bytes = gpu_paint_memory_add(label_bytes,
            sizeof(GpuPaintRootDisplayProjection) +
                sizeof(GpuPaintCompactDisplayCacheEntry) + 4096u);
        candidate.compact_build_gpu_limit_bytes = std::min(compact_bytes,
            remaining(kCompactHistoryBudgetBytes,
                gpu_paint_memory_add(history_bytes, fixed_display_bytes)));
    }
}

// Working previews and frozen predecessors must not evict the current Page's
// reusable compact display or interrupt its uploads.
bool projection_matches_current_page(const GpuPaintMeshResources& src)
{
    const auto candidate = src.root_display_projection;
    if (!candidate || !src.paged_store_residency)
        return false;
    const auto view = src.paged_store_residency->view();
    return view.resident && view.publication_verified &&
        view.publication_serial == candidate->publication_serial &&
        view.working_revision == candidate->working_revision &&
        view.logical_hash == candidate->logical_hash &&
        view.cow_parent_page_cache &&
        view.cow_parent_page_cache->archive == candidate->archive;
}

bool prepare_root_display_projection(
    const GpuPaintMeshResources& src,
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
    const GpuPaintPersistentHierarchyGlView& view)
{
    auto candidate = src.root_display_projection;
    const bool same_candidate = candidate && candidate->archive == archive &&
        candidate->publication_serial == view.publication_serial &&
        candidate->working_revision == view.working_revision &&
        candidate->logical_hash == view.logical_hash;
    if (!same_candidate && projection_matches_current_page(src))
        return false;
    if (!same_candidate) {
        const auto previous_display = candidate && candidate->coverage.valid() &&
            candidate->ready.load(std::memory_order_acquire) && !candidate->failed.load(std::memory_order_acquire) &&
            !candidate->cancelled.load(std::memory_order_relaxed) && candidate->compact_build_complete && !candidate->compact_build_failed ? candidate->compact_reuse : nullptr;
        const auto baseline = compact_current_page_baseline(src, archive, view);
        if (baseline.valid()) {
            if (switch_compact_display_value(src, baseline, view))
                return prepare_root_display_projection(src, archive, view);
            candidate = src.root_display_projection;
        } else {
            trim_compact_display_history(src, 0u, false);
            src.compact_display_value_key = {};
        }
        if (candidate) candidate->cancelled.store(true, std::memory_order_relaxed);
        try {
            candidate = std::make_shared<GpuPaintRootDisplayProjection>();
            candidate->archive = archive;
            candidate->compact_reuse_baseline = previous_display;
            candidate->publication_serial = view.publication_serial;
            candidate->working_revision = view.working_revision;
            candidate->logical_hash = view.logical_hash;
            candidate->build_started_us = PaintProfiling::timestamp_us();
            candidate->compact_admission_last_retry_us =
                candidate->build_started_us;
            src.root_display_projection = candidate;
            // This derivative belongs to the already staged, exact Page
            // residency. A fresh free-memory query here sees its own Store,
            // Page cache and scene allocations as external pressure and can
            // permanently disable compact display for this publication.
            // Share the matching residency's frozen boundary budget and
            // charge its allocation plus both CPU and GPU projection copies.
            const uint64_t bytes = archive->source_root_count;
            uint64_t resident_bytes = 0u;
            const uint64_t stage_budget_bytes =
                matching_paged_store_stage_budget(src, archive, view,
                    resident_bytes);
            // Current telemetry is still a hard physical-headroom check.
            // Its policy limit is not re-used to revoke a matching staged
            // grant after the Store's own allocations have appeared.
            const auto live_budget = gpu_paint_query_memory_budget(0u);
            const uint64_t admission_budget_bytes = stage_budget_bytes != 0u ?
                stage_budget_bytes : live_budget.budget_bytes;
            // Admit bounded startup work, then plan exact physical demand
            // on the worker under the frozen quota.
            // Archive capacity includes unreachable/replaced pages and must
            // never determine the compact candidate's host allocation.
            const uint64_t bounded_compact_bytes = 4096u * sizeof(uint32_t);
            const uint64_t startup_root_bytes =
                std::min<uint64_t>(archive->roots.size(), 4096u) * 16u;
            const uint64_t reader_cache_bytes = archive->has_deferred_blocks() ?
                    GpuPaintArchiveReadCursor::compact_max_cache_bytes : 0u;
            const uint64_t history_bytes = compact_history_retained_bytes(src);
            const uint64_t seed_bytes = previous_display ? previous_display->retained_bytes() : 0u;
            const uint64_t peak_estimate_bytes = resident_bytes + history_bytes + seed_bytes +
                bounded_compact_bytes * 2u +
                startup_root_bytes + bytes * 3u + reader_cache_bytes;
            candidate->compact_stage_budget_bytes = stage_budget_bytes;
            candidate->compact_admission_budget_bytes = admission_budget_bytes;
            candidate->compact_admission_peak_bytes = peak_estimate_bytes;
            candidate->compact_admission_owner_bytes = resident_bytes;
            const uint64_t host_reserve_bytes = std::max<uint64_t>(
                512u << 20u, live_budget.telemetry.host_total_bytes / 16u);
            const uint64_t gpu_reserve_bytes = std::max<uint64_t>(
                256u << 20u,
                live_budget.telemetry.gpu_available_bytes / 4u);
            const bool physical_headroom =
                (!live_budget.telemetry.host_available_valid ||
                 live_budget.telemetry.host_available_bytes >=
                     bounded_compact_bytes * 2u + bytes * 3u +
                         reader_cache_bytes + seed_bytes + host_reserve_bytes) &&
                (!live_budget.telemetry.gpu_available_valid ||
                 live_budget.telemetry.gpu_available_bytes >=
                     bounded_compact_bytes + bytes + gpu_reserve_bytes);
            const bool frozen_grant = stage_budget_bytes != 0u ?
                peak_estimate_bytes <= stage_budget_bytes :
                live_budget.selected &&
                bounded_compact_bytes + bytes * 2u + reader_cache_bytes + seed_bytes <=
                    live_budget.budget_bytes;
            const bool physical_derivative_grant =
                stage_budget_bytes != 0u &&
                peak_estimate_bytes >= resident_bytes &&
                compact_display_physical_grant(
                    live_budget.telemetry,
                    peak_estimate_bytes - resident_bytes,
                    bounded_compact_bytes + bytes +
                        startup_root_bytes / 2u);
            const uint64_t frozen_additional_host =
                peak_estimate_bytes > resident_bytes ?
                    peak_estimate_bytes - resident_bytes : 0u;
            const uint64_t frozen_additional_gpu = bounded_compact_bytes +
                bytes + startup_root_bytes / 2u;
            const bool frozen_physical_headroom =
                compact_display_frozen_headroom(
                    live_budget.telemetry, frozen_additional_host,
                    frozen_additional_gpu);
            // A frozen grant is charged to the matching Page owner. Use the
            // smaller derivative-only guard for that exact owner; a fresh
            // live grant still requires the conservative physical check.
            candidate->compact_requested =
                ((frozen_grant && frozen_physical_headroom) ||
                 (!frozen_grant && physical_headroom &&
                  physical_derivative_grant));
            freeze_compact_build_limits(*candidate, live_budget, bytes,
                reader_cache_bytes + seed_bytes, history_bytes);
            candidate->compact_requested = candidate->compact_requested &&
                candidate->compact_build_gpu_limit_bytes >=
                    bounded_compact_bytes + startup_root_bytes / 2u;
            if (history_bytes != 0u && !candidate->compact_requested) {
                // Retained history is optional. Retry with freshly observed
                // headroom before admitting this value's CPU display worker.
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_compact_history_cache result=admission_pressure_retry"
                        << " mesh_idx=" << src.mesh_idx << " working_revision=" << view.working_revision
                        << " inactive_bytes=" << history_bytes << " worker_started=0 budget_relaxed=0";
                });
                trim_compact_display_history(src, 0u, false);
                src.root_display_projection.reset();
                candidate.reset();
                return prepare_root_display_projection(src, archive, view);
            }
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_root_display result=admission"
                    << " mesh_idx=" << src.mesh_idx
                    << " publication_serial=" << view.publication_serial
                    << " working_revision=" << view.working_revision
                    << " source_roots=" << bytes
                    << " archive_roots=" << archive->roots.size()
                    << " archive_blocks=" << archive->blocks.size()
                    << " compact_requested=" << candidate->compact_requested
                    << " physical_derivative_grant=" <<
                        physical_derivative_grant
                    << " physical_headroom=" << physical_headroom
                    << " frozen_physical_headroom=" <<
                        frozen_physical_headroom
                    << " frozen_grant=" << frozen_grant
                    << " host_available_bytes=" <<
                        live_budget.telemetry.host_available_bytes
                    << " gpu_available_bytes=" <<
                        live_budget.telemetry.gpu_available_bytes
                    << " stage_budget_bytes=" << stage_budget_bytes
                    << " admission_budget_bytes=" << admission_budget_bytes
                    << " owner_resident_bytes=" << resident_bytes
                    << " history_display_bytes=" << history_bytes
                    << " reader_cache_budget_bytes=" << reader_cache_bytes
                << " encoded_seed_bytes=" << seed_bytes
                    << " peak_estimate_bytes=" << peak_estimate_bytes
                    << " compact_growth_policy=exact_physical_visits_v2"
                    << " compact_host_limit_bytes=" << candidate->compact_build_host_limit_bytes
                    << " compact_gpu_limit_bytes=" << candidate->compact_build_gpu_limit_bytes;
            });
            if (bytes == 0u || bytes > (64u << 20u) ||
                (stage_budget_bytes == 0u && !live_budget.selected) ||
                admission_budget_bytes < bytes * 3u) {
                candidate->failed.store(true, std::memory_order_release);
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_root_display result=budget_rejected"
                        << " mesh_idx=" << src.mesh_idx
                        << " source_roots=" << bytes
                        << " budget_bytes=" << admission_budget_bytes;
                });
                return false;
            }
            std::thread([candidate] { build_root_display_projection(candidate); }).detach();
        } catch (...) {
            src.root_display_projection.reset();
            return false;
        }
        return false;
    }
    if (candidate->failed.load(std::memory_order_acquire) ||
        !candidate->ready.load(std::memory_order_acquire))
        return false;
    const char* compact_setting = std::getenv("CREALITY_GPU_PAINT_COMPACT_DISPLAY");
    if (candidate->compact_build_failed && candidate->compact_build_memory_limited &&
        !src.compact_display_history_cache.empty() &&
        (compact_setting == nullptr || std::strcmp(compact_setting, "0") != 0)) {
        // Only a completed, memory-limited worker can be replaced. Removing
        // all inactive owners makes this retry bounded without weakening the
        // original budget or disturbing current framebuffer proof.
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_compact_history_cache result=build_pressure_retry"
                << " mesh_idx=" << src.mesh_idx << " working_revision=" << view.working_revision
                << " inactive_bytes=" << compact_history_retained_bytes(src)
                << " worker_complete=1 active_frame_preserved=1";
        });
        trim_compact_display_history(src, 0u, false);
        candidate->cancelled.store(true, std::memory_order_relaxed);
        src.root_display_projection.reset();
        candidate.reset();
        return prepare_root_display_projection(src, archive, view);
    }
    // A temporary low-free-memory reading is not a permanent verdict for
    // this Store revision. Once the CPU labels are ready, retry the compact
    // admission at a bounded rate, and rebuild only when physical headroom
    // actually recovered. This avoids a lifetime of full Page streaming.
    if (!candidate->compact_requested) {
        const uint64_t now = PaintProfiling::timestamp_us();
        if (now - candidate->compact_admission_last_retry_us >= 250000u) {
            candidate->compact_admission_last_retry_us = now;
            const auto budget = gpu_paint_query_memory_budget(0u);
            const uint64_t bytes = archive->source_root_count;
            const uint64_t groups = 4096u * sizeof(uint32_t);
            const uint64_t startup_root_bytes =
                std::min<uint64_t>(archive->roots.size(), 4096u) * 8u;
            const uint64_t reader_cache_bytes = archive->has_deferred_blocks() ?
                    GpuPaintArchiveReadCursor::compact_max_cache_bytes : 0u;
            const uint64_t host_reserve = std::max<uint64_t>(
                512u << 20u, budget.telemetry.host_total_bytes / 16u);
            const uint64_t gpu_reserve = std::max<uint64_t>(
                256u << 20u,
                budget.telemetry.gpu_available_bytes / 4u);
            const bool headroom =
                (!budget.telemetry.host_available_valid ||
                 budget.telemetry.host_available_bytes >=
                     groups * 2u + bytes * 3u + reader_cache_bytes + host_reserve) &&
                (!budget.telemetry.gpu_available_valid ||
                 budget.telemetry.gpu_available_bytes >=
                     groups + bytes + gpu_reserve);
            const bool frozen_grant =
                candidate->compact_stage_budget_bytes != 0u ?
                    candidate->compact_admission_peak_bytes <=
                        candidate->compact_stage_budget_bytes :
                    budget.selected &&
                    groups + bytes * 2u + reader_cache_bytes <= budget.budget_bytes;
            const bool physical_derivative_grant =
                candidate->compact_stage_budget_bytes != 0u &&
                candidate->compact_admission_peak_bytes >=
                    candidate->compact_admission_owner_bytes &&
                compact_display_physical_grant(
                    budget.telemetry,
                    candidate->compact_admission_peak_bytes -
                        candidate->compact_admission_owner_bytes,
                    groups + bytes +
                        startup_root_bytes);
            const bool frozen_physical_headroom =
                compact_display_frozen_headroom(
                    budget.telemetry,
                    candidate->compact_admission_peak_bytes >
                            candidate->compact_admission_owner_bytes ?
                        candidate->compact_admission_peak_bytes -
                            candidate->compact_admission_owner_bytes : 0u,
                    groups + bytes +
                        startup_root_bytes);
            freeze_compact_build_limits(*candidate, budget, bytes,
                reader_cache_bytes, compact_history_retained_bytes(src));
            const bool grant =
                (frozen_grant && frozen_physical_headroom) ||
                (!frozen_grant && headroom && physical_derivative_grant);
            if (grant && candidate->compact_build_gpu_limit_bytes >=
                    groups + startup_root_bytes) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_root_display"
                        << " result=transient_admission_retry"
                        << " mesh_idx=" << src.mesh_idx
                        << " publication_serial="
                        << view.publication_serial;
                });
                candidate->cancelled.store(true,
                    std::memory_order_relaxed);
                src.root_display_projection.reset();
                return prepare_root_display_projection(src, archive, view);
            }
        }
    }
    const bool same_upload = src.root_display_texture != 0u &&
        src.root_display_publication_serial == view.publication_serial &&
        src.root_display_working_revision == view.working_revision &&
        src.root_display_logical_hash == view.logical_hash;
    if (same_upload && src.root_display_uploaded_bytes == archive->source_root_count) {
        SurfacePaintHostVector<uint8_t>().swap(candidate->labels);
        return true;
    }
    if (src.display_upload_budget.allowance(PaintProfiling::timestamp_us(),
            candidate->labels.size()) == 0u)
        return false;
    GLint max_texels = 0, texture_units = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_texels);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &texture_units);
    if (max_texels <= 0 || candidate->labels.size() > size_t(max_texels) ||
        texture_units <= GLint(kRootDisplayTextureUnit)) {
        candidate->failed.store(true, std::memory_order_release);
        return false;
    }
    GLint active = 0, old_buffer = 0, old_texture = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ACTIVE_TEXTURE, &active);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BUFFER_BINDING, &old_buffer);
    ::glActiveTexture(GL_TEXTURE0 + kRootDisplayTextureUnit);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BINDING_BUFFER, &old_texture);
    const uint64_t upload_started_us = PaintProfiling::timestamp_us();
    GLuint buffer = same_upload ? src.root_display_buffer : 0u;
    GLuint texture = same_upload ? src.root_display_texture : 0u;
    if (!same_upload) {
        ::glGenBuffers(1, &buffer);
        ::glGenTextures(1, &texture);
        if (buffer && texture) {
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, buffer);
            ::Slic3r::GUI::paint_compute::BufferData(GL_TEXTURE_BUFFER, GLsizeiptr(candidate->labels.size()), nullptr, GL_STATIC_DRAW);
            ::glBindTexture(GL_TEXTURE_BUFFER, texture);
            ::Slic3r::GUI::paint_compute::TexBuffer(GL_TEXTURE_BUFFER, GL_R8UI, buffer);
        }
    }
    GLint allocated_bytes = 0;
    if (buffer) {
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, buffer);
        ::Slic3r::GUI::paint_compute::GetBufferParameteriv(GL_TEXTURE_BUFFER, GL_BUFFER_SIZE, &allocated_bytes);
    }
    const size_t offset = same_upload ? src.root_display_uploaded_bytes : 0u;
    const size_t remaining = candidate->labels.size() - offset;
    const uint64_t allocation_finished_us = PaintProfiling::timestamp_us();
    src.display_upload_budget.account(0u, upload_started_us, allocation_finished_us);
    const size_t batch = src.display_upload_budget.allowance(allocation_finished_us, remaining);
    const bool allocated = buffer && texture && allocated_bytes == GLint(candidate->labels.size()) &&
        ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
    if (allocated && batch != 0u)
        ::Slic3r::GUI::paint_compute::BufferSubData(GL_TEXTURE_BUFFER, GLintptr(offset), GLsizeiptr(batch), candidate->labels.data() + offset);
    const bool uploaded = allocated && ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
    ::glBindTexture(GL_TEXTURE_BUFFER, GLuint(old_texture));
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, GLuint(old_buffer));
    ::glActiveTexture(GLenum(active));
    src.display_upload_budget.account(batch, allocation_finished_us, PaintProfiling::timestamp_us());
    if (!uploaded) {
        if (!same_upload) {
            if (texture) ::Slic3r::GUI::paint_compute::DeleteTextures(1, &texture);
            if (buffer) ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &buffer);
        }
        candidate->failed.store(true, std::memory_order_release);
        return false;
    }
    if (!same_upload) {
        if (src.root_display_texture) ::Slic3r::GUI::paint_compute::DeleteTextures(1, &src.root_display_texture);
        if (src.root_display_buffer) {
            gpu_paint_track_buffer_retirement(src.root_display_buffer);
            ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &src.root_display_buffer);
        }
        gpu_paint_track_buffer_allocation("root_display_r8ui", buffer, candidate->labels.size());
        src.root_display_buffer = buffer;
        src.root_display_texture = texture;
        src.root_display_publication_serial = view.publication_serial;
        src.root_display_working_revision = view.working_revision;
        src.root_display_logical_hash = view.logical_hash;
    }
    gpu_paint_track_buffer_transfer(buffer, batch, 0u);
    src.root_display_uploaded_bytes = offset + batch;
    if (src.root_display_uploaded_bytes != candidate->labels.size()) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_root_display result=upload_progress mesh_idx=" << src.mesh_idx
                << " working_revision=" << view.working_revision
                << " uploaded_bytes=" << src.root_display_uploaded_bytes
                << " total_bytes=" << candidate->labels.size() << " transferred_bytes=" << batch
                << " allocation_us=" << allocation_finished_us - upload_started_us
                << " upload_policy=shared_window_8mib_8ms_v1";
        });
        return false;
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_root_display result=ready"
            << " mesh_idx=" << src.mesh_idx
            << " publication_serial=" << view.publication_serial
            << " working_revision=" << view.working_revision
            << " source_roots=" << candidate->labels.size()
            << " uniform_roots=" << candidate->uniform_roots
            << " mixed_roots=" << candidate->mixed_roots
            << " mixed_ranges=" << candidate->mixed_ranges.size()
            << " compact_mixed=" << candidate->mixed_ranges_complete
            << " compact_tree_compiled=" << candidate->compact_build_complete
            << " compact_requested=" << candidate->compact_requested
            << " compact_stage_budget_bytes=" <<
                candidate->compact_stage_budget_bytes
            << " compact_admission_peak_bytes=" <<
                candidate->compact_admission_peak_bytes
            << " compact_capacity_estimate_bytes=" <<
                uint64_t(archive->blocks.size()) *
                    kGpuPaintArchivePagesPerBlock * 16u
            << " compact_tree_groups=" <<
                compact_projection_words(*candidate).size() / 4u
            << " compact_host_capacity_bytes=" <<
                uint64_t(compact_projection_words(*candidate).capacity()) * sizeof(uint32_t) +
                uint64_t(compact_projection_roots(*candidate).capacity()) * sizeof(compact_projection_roots(*candidate).front())
            << " compact_build_host_peak_bytes=" << candidate->compact_build_host_peak_bytes
            << " compact_build_planned_groups=" << candidate->compact_build_planned_groups
            << " compact_build_planned_mixed_roots=" << candidate->compact_build_planned_mixed_roots
            << " compact_build_planned_host_peak_bytes=" << candidate->compact_build_planned_host_peak_bytes
            << " compact_build_actual_groups=" << candidate->compact_build_actual_groups
            << " compact_build_actual_mixed_roots=" << candidate->compact_build_actual_mixed_roots
            << " compact_build_memory_limited=" << candidate->compact_build_memory_limited
            << " compact_build_failure_reason=" << candidate->compact_build_failure_reason
            << " compact_build_count_source=" << candidate->compact_build_count_source
            << " compact_host_limit_bytes=" << candidate->compact_build_host_limit_bytes
            << " compact_gpu_limit_bytes=" << candidate->compact_build_gpu_limit_bytes
            << " compact_growth_policy=exact_physical_visits_v2"
            << " build_us=" << candidate->build_elapsed_us
            << " upload_us=" << PaintProfiling::timestamp_us() - upload_started_us
            << " bytes=" << src.root_display_uploaded_bytes;
    });
    SurfacePaintHostVector<uint8_t>().swap(candidate->labels);
    return true;
}

// GL-owner-only, bounded upload. The complete candidate remains private until
// both buffers match the same publication tuple. A rejected candidate leaves
// the accurate Page path available for every frame.
bool prepare_compact_mixed_projection(
    const GpuPaintMeshResources& src,
    const GpuPaintPersistentHierarchyGlView& view,
    uint64_t upload_budget_us)
{
    upload_budget_us = std::min(upload_budget_us, GpuPaintDisplayUploadBudget::work_limit_us);
    const auto candidate = src.root_display_projection;
    if (!candidate || candidate->publication_serial != view.publication_serial ||
        candidate->working_revision != view.working_revision ||
        candidate->logical_hash != view.logical_hash ||
        !candidate->ready.load(std::memory_order_acquire) ||
        !candidate->compact_build_complete || candidate->compact_build_failed)
        return false;
    const auto reject_candidate = [&] {
        candidate->compact_build_failed = true;
        candidate->compact_reuse.reset();
        SurfacePaintHostVector<uint32_t>().swap(candidate->compact_group_words);
        SurfacePaintHostVector<std::array<uint32_t, 2>>().swap(
            candidate->compact_mixed_roots);
    };
    const auto retire_display_seed = [&] {
        if (src.paged_store_residency && src.root_display_texture != 0u &&
            src.root_display_publication_serial == view.publication_serial &&
            src.root_display_working_revision == view.working_revision &&
            src.root_display_logical_hash == view.logical_hash &&
            src.root_display_uploaded_bytes == candidate->archive->source_root_count &&
            view.cow_parent_page_cache &&
            view.cow_parent_page_cache->archive == candidate->archive)
            src.paged_store_residency->retire_display_seed_predecessor(view);
    };
    if (src.compact_mixed_ready &&
        src.compact_mixed_publication_serial == view.publication_serial &&
        src.compact_mixed_working_revision == view.working_revision &&
        src.compact_mixed_logical_hash == view.logical_hash) {
        retire_display_seed();
        return true;
    }
    if (src.compact_mixed_publication_serial != view.publication_serial ||
        src.compact_mixed_working_revision != view.working_revision ||
        src.compact_mixed_logical_hash != view.logical_hash) {
        const uint64_t allocation_started_us = PaintProfiling::timestamp_us();
        if (src.display_upload_budget.allowance(allocation_started_us, 1u) == 0u)
            return false;
        release_compact_mixed_projection(src);
        const uint64_t root_bytes = uint64_t(compact_projection_roots(*candidate).size()) *
            sizeof(compact_projection_roots(*candidate).front());
        const size_t group_words = compact_projection_words(*candidate).size();
        const uint64_t group_bytes = uint64_t(group_words) * sizeof(uint32_t);
        uint64_t owner_resident_bytes = 0u;
        const uint64_t stage_budget_bytes =
            matching_paged_store_stage_budget(src, candidate->archive, view,
                owner_resident_bytes);
        auto budget = gpu_paint_query_memory_budget(owner_resident_bytes);
        // The CPU candidate is already retained. Its allocation and the
        // matching Page residency lower observed free RAM; credit only these
        // exact owners when checking the host side of a new GL allocation.
        const uint64_t candidate_cpu_bytes =
            uint64_t(compact_projection_words(*candidate).capacity()) * sizeof(uint32_t) +
            uint64_t(compact_projection_roots(*candidate).capacity()) *
                sizeof(compact_projection_roots(*candidate).front()) +
            (candidate->compact_reuse ? 512u : 0u);
        auto host_budget = gpu_paint_select_memory_budget(
            budget.telemetry, owner_resident_bytes + candidate_cpu_bytes);
        uint64_t compact_budget_bytes = std::min(
            budget.gpu_limit_bytes, host_budget.host_limit_bytes);
        GLint max_texels = 0, units = 0;
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_texels);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &units);
        // Each R32UI texel stores one word. Split only at a four-child group
        // boundary, so the shader can retain global group tokens unchanged.
        const size_t segment_words = max_texels > 0 ?
            (std::min(size_t(max_texels), kCompactGroupSegmentWordLimit) &
             ~size_t(3u)) : 0u;
        const size_t head_words = std::min(group_words, segment_words);
        const uint64_t head_bytes = uint64_t(head_words) * sizeof(uint32_t);
        const uint64_t tail_bytes = group_bytes - head_bytes;
        const bool needs_tail = tail_bytes != 0u;
        const uint64_t upload_bytes = root_bytes + group_bytes;
        const uint64_t active_display_bytes = upload_bytes +
            candidate->archive->source_root_count + sizeof(GpuPaintCompactDisplayCacheEntry) +
            sizeof(GpuPaintRootDisplayProjection) +
            uint64_t(candidate->mixed_ranges.capacity()) * 8u +
            (candidate->compact_reuse ? candidate->compact_reuse->retained_bytes() : 0u);
        const uint64_t history_before_trim = compact_history_retained_bytes(src);
        trim_compact_display_history(src, active_display_bytes,
            compact_history_headroom(budget.telemetry));
        const uint64_t history_bytes = compact_history_retained_bytes(src);
        if (history_before_trim != history_bytes) {
            budget = gpu_paint_query_memory_budget(owner_resident_bytes);
            host_budget = gpu_paint_select_memory_budget(
                budget.telemetry, owner_resident_bytes + candidate_cpu_bytes);
            compact_budget_bytes = std::min(budget.gpu_limit_bytes,
                host_budget.host_limit_bytes);
        }
        const uint64_t stage_peak_bytes = owner_resident_bytes + history_bytes +
            candidate_cpu_bytes + upload_bytes +
            candidate->archive->source_root_count;
        const uint64_t host_reserve_bytes = std::max<uint64_t>(
            512u << 20u, budget.telemetry.host_total_bytes / 16u);
        const uint64_t gpu_reserve_bytes = std::max<uint64_t>(
            256u << 20u, budget.telemetry.gpu_available_bytes / 4u);
        // A frozen grant is valid only for this exact Page owner. Recheck raw
        // free headroom so a later unrelated allocation cannot be credited as
        // ours, while transient budget shrinkage caused by our retained Store
        // cannot permanently force the 1.9 GB-per-frame Page fallback.
        const bool physical_headroom =
            (!budget.telemetry.host_available_valid ||
             budget.telemetry.host_available_bytes >=
                 upload_bytes + host_reserve_bytes) &&
            (!budget.telemetry.gpu_available_valid ||
             budget.telemetry.gpu_available_bytes >=
                 upload_bytes + gpu_reserve_bytes);
        const bool stage_grant =
            stage_budget_bytes != 0u &&
            stage_budget_bytes == candidate->compact_stage_budget_bytes &&
            stage_peak_bytes <= stage_budget_bytes;
#ifndef __APPLE__
        const bool live_grant = budget.selected && host_budget.selected &&
            compact_budget_bytes >= upload_bytes;
#endif
        const bool physical_derivative_grant =
            stage_budget_bytes != 0u &&
            stage_budget_bytes == candidate->compact_stage_budget_bytes &&
            owner_resident_bytes == candidate->compact_admission_owner_bytes &&
            compact_display_physical_grant(
                budget.telemetry, upload_bytes, upload_bytes);
        const bool frozen_physical_headroom =
            compact_display_frozen_headroom(
                budget.telemetry, upload_bytes, upload_bytes);
#ifdef __APPLE__
        // No budget expansion from an unmeasured GL device. Check the actual
        // peak against this publication's stage and resample before allocation.
        const bool budget_admitted = stage_grant && frozen_physical_headroom;
#else
        const bool budget_admitted =
            ((stage_grant && frozen_physical_headroom) ||
             (!stage_grant && physical_headroom &&
              (live_grant || physical_derivative_grant)));
#endif
        const bool driver_supported =
            segment_words != 0u && group_words <= 2u * segment_words &&
            units > GLint(kCompactMixedGroupTextureUnit) &&
            (!needs_tail || units > GLint(kCompactMixedGroupTailTextureUnit)) &&
            compact_projection_roots(*candidate).size() <= size_t(max_texels) &&
            root_bytes <= uint64_t(std::numeric_limits<GLsizeiptr>::max()) &&
            head_bytes <= uint64_t(std::numeric_limits<GLsizeiptr>::max()) &&
            tail_bytes <= uint64_t(std::numeric_limits<GLsizeiptr>::max());
        if (!budget_admitted && driver_supported && !src.compact_display_history_cache.empty()) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_compact_history_cache result=upload_pressure_retry"
                    << " mesh_idx=" << src.mesh_idx << " working_revision=" << view.working_revision
                    << " inactive_bytes=" << history_bytes
                    << " active_frame_preserved=1 budget_relaxed=0";
            });
            trim_compact_display_history(src, 0u, false);
            return prepare_compact_mixed_projection(src, view, upload_budget_us);
        }
        if (!budget_admitted || !driver_supported) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_compact_display result=budget_or_limit_rejected"
                    << " mesh_idx=" << src.mesh_idx
                    << " roots=" << compact_projection_roots(*candidate).size()
                    << " groups=" << group_words / 4u
                    << " budget_bytes=" << compact_budget_bytes
                    << " stage_budget_bytes=" << stage_budget_bytes
                    << " stage_peak_bytes=" << stage_peak_bytes
                    << " owner_resident_bytes=" << owner_resident_bytes
                    << " history_display_bytes=" << history_bytes
                    << " physical_headroom=" << physical_headroom
                    << " frozen_physical_headroom=" <<
                        frozen_physical_headroom
                    << " stage_grant=" << stage_grant
                    << " physical_derivative_grant=" <<
                        physical_derivative_grant
                    << " host_available_bytes=" <<
                        budget.telemetry.host_available_bytes
                    << " gpu_available_bytes=" <<
                        budget.telemetry.gpu_available_bytes
                    << " host_owned_candidate_bytes=" << candidate_cpu_bytes
                    << " host_limit_bytes=" << host_budget.host_limit_bytes
                    << " gpu_limit_bytes=" << budget.gpu_limit_bytes
                    << " max_texels=" << max_texels
                    << " segment_words=" << segment_words;
            });
            reject_candidate();
            return false;
        }
        if (compact_projection_roots(*candidate).empty()) {
            src.compact_mixed_publication_serial = view.publication_serial;
            src.compact_mixed_working_revision = view.working_revision;
            src.compact_mixed_logical_hash = view.logical_hash;
            src.compact_mixed_ready = true;
            retire_display_seed();
            return true;
        }
        GLint old_buffer = 0, old_active = 0, old_root_texture = 0,
              old_group_texture = 0, old_tail_texture = 0;
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BUFFER_BINDING, &old_buffer);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ACTIVE_TEXTURE, &old_active);
        ::glActiveTexture(GL_TEXTURE0 + kCommittedActiveRootTextureUnit);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BINDING_BUFFER, &old_root_texture);
        ::glActiveTexture(GL_TEXTURE0 + kCompactMixedGroupTextureUnit);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BINDING_BUFFER, &old_group_texture);
        if (needs_tail) {
            ::glActiveTexture(GL_TEXTURE0 + kCompactMixedGroupTailTextureUnit);
            ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BINDING_BUFFER, &old_tail_texture);
        }
        GLuint root_buffer = 0u, root_texture = 0u;
        GLuint group_buffer = 0u, group_texture = 0u;
        GLuint tail_buffer = 0u, tail_texture = 0u;
        ::glGenBuffers(1, &root_buffer);
        ::glGenTextures(1, &root_texture);
        ::glGenBuffers(1, &group_buffer);
        ::glGenTextures(1, &group_texture);
        if (needs_tail) {
            ::glGenBuffers(1, &tail_buffer);
            ::glGenTextures(1, &tail_texture);
        }
        if (root_buffer && root_texture && group_buffer && group_texture &&
            (!needs_tail || (tail_buffer && tail_texture))) {
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, root_buffer);
            ::Slic3r::GUI::paint_compute::BufferData(GL_TEXTURE_BUFFER, GLsizeiptr(root_bytes),
                nullptr, GL_STATIC_DRAW);
            ::glActiveTexture(GL_TEXTURE0 + kCommittedActiveRootTextureUnit);
            ::glBindTexture(GL_TEXTURE_BUFFER, root_texture);
            ::Slic3r::GUI::paint_compute::TexBuffer(GL_TEXTURE_BUFFER, GL_RG32UI, root_buffer);
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, group_buffer);
            ::Slic3r::GUI::paint_compute::BufferData(GL_TEXTURE_BUFFER, GLsizeiptr(head_bytes),
                nullptr, GL_STATIC_DRAW);
            ::glActiveTexture(GL_TEXTURE0 + kCompactMixedGroupTextureUnit);
            ::glBindTexture(GL_TEXTURE_BUFFER, group_texture);
            ::Slic3r::GUI::paint_compute::TexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, group_buffer);
            if (needs_tail) {
                ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, tail_buffer);
                ::Slic3r::GUI::paint_compute::BufferData(GL_TEXTURE_BUFFER, GLsizeiptr(tail_bytes),
                    nullptr, GL_STATIC_DRAW);
                ::glActiveTexture(GL_TEXTURE0 + kCompactMixedGroupTailTextureUnit);
                ::glBindTexture(GL_TEXTURE_BUFFER, tail_texture);
                ::Slic3r::GUI::paint_compute::TexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, tail_buffer);
            }
        }
        GLint allocated_root_bytes = 0, allocated_head_bytes = 0,
              allocated_tail_bytes = 0;
        if (root_buffer) {
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, root_buffer);
            ::Slic3r::GUI::paint_compute::GetBufferParameteriv(GL_TEXTURE_BUFFER, GL_BUFFER_SIZE,
                &allocated_root_bytes);
        }
        if (group_buffer) {
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, group_buffer);
            ::Slic3r::GUI::paint_compute::GetBufferParameteriv(GL_TEXTURE_BUFFER, GL_BUFFER_SIZE,
                &allocated_head_bytes);
        }
        if (tail_buffer) {
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, tail_buffer);
            ::Slic3r::GUI::paint_compute::GetBufferParameteriv(GL_TEXTURE_BUFFER, GL_BUFFER_SIZE,
                &allocated_tail_bytes);
        }
        const bool created = root_buffer && root_texture &&
            group_buffer && group_texture &&
            (!needs_tail || (tail_buffer && tail_texture)) &&
            allocated_root_bytes == GLint(root_bytes) &&
            allocated_head_bytes == GLint(head_bytes) &&
            (!needs_tail || allocated_tail_bytes == GLint(tail_bytes)) &&
            ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
        const uint64_t allocation_finished_us = PaintProfiling::timestamp_us();
        src.display_upload_budget.account(0u, allocation_started_us, allocation_finished_us);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_compact_display result=allocation"
                << " mesh_idx=" << src.mesh_idx << " working_revision=" << view.working_revision
                << " bytes=" << upload_bytes << " allocation_us=" << allocation_finished_us - allocation_started_us
                << " success=" << PaintProfiling::bool_flag(created)
                << " upload_policy=shared_window_8mib_8ms_v1";
        });
        if (needs_tail) {
            ::glActiveTexture(GL_TEXTURE0 + kCompactMixedGroupTailTextureUnit);
            ::glBindTexture(GL_TEXTURE_BUFFER, GLuint(old_tail_texture));
        }
        ::glActiveTexture(GL_TEXTURE0 + kCommittedActiveRootTextureUnit);
        ::glBindTexture(GL_TEXTURE_BUFFER, GLuint(old_root_texture));
        ::glActiveTexture(GL_TEXTURE0 + kCompactMixedGroupTextureUnit);
        ::glBindTexture(GL_TEXTURE_BUFFER, GLuint(old_group_texture));
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, GLuint(old_buffer));
        ::glActiveTexture(GLenum(old_active));
        if (!created) {
            if (root_texture) ::Slic3r::GUI::paint_compute::DeleteTextures(1, &root_texture);
            if (group_texture) ::Slic3r::GUI::paint_compute::DeleteTextures(1, &group_texture);
            if (tail_texture) ::Slic3r::GUI::paint_compute::DeleteTextures(1, &tail_texture);
            if (root_buffer) ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &root_buffer);
            if (group_buffer) ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &group_buffer);
            if (tail_buffer) ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &tail_buffer);
            reject_candidate();
            return false;
        }
        src.compact_mixed_root_buffer = root_buffer;
        src.compact_mixed_root_texture = root_texture;
        src.compact_mixed_group_buffer = group_buffer;
        src.compact_mixed_group_texture = group_texture;
        src.compact_mixed_group_tail_buffer = tail_buffer;
        src.compact_mixed_group_tail_texture = tail_texture;
        src.compact_mixed_group_split_bytes = size_t(head_bytes);
        src.compact_mixed_publication_serial = view.publication_serial;
        src.compact_mixed_working_revision = view.working_revision;
        src.compact_mixed_logical_hash = view.logical_hash;
        gpu_paint_track_buffer_allocation("compact_mixed_roots_rg32ui",
            root_buffer, root_bytes);
        gpu_paint_track_buffer_allocation("compact_mixed_groups_r32ui",
            group_buffer, head_bytes);
        if (needs_tail)
            gpu_paint_track_buffer_allocation("compact_mixed_groups_tail_r32ui",
                tail_buffer, tail_bytes);
    }
    const size_t root_bytes = compact_projection_roots(*candidate).size() *
        sizeof(compact_projection_roots(*candidate).front());
    const size_t group_bytes = compact_projection_words(*candidate).size() *
        sizeof(uint32_t);
    // Bound bytes as well as wall time: one slow driver call can exceed the
    // deadline, but no tick can submit an entire archive. Roots use the same
    // continuation as groups; neither buffer is drawable until both finish.
    const size_t upload_tick_limit = GpuPaintDisplayUploadBudget::window_bytes;
    const uint64_t upload_started_us = PaintProfiling::timestamp_us();
    size_t transferred = 0u;
    uint32_t upload_batches = 0u;
    while (src.compact_mixed_roots_uploaded_bytes < root_bytes ||
           src.compact_mixed_uploaded_bytes < group_bytes) {
        const bool roots = src.compact_mixed_roots_uploaded_bytes < root_bytes;
        size_t& uploaded = roots ? src.compact_mixed_roots_uploaded_bytes :
            src.compact_mixed_uploaded_bytes;
        const bool tail = !roots && uploaded >= src.compact_mixed_group_split_bytes;
        const size_t segment_end = roots ? root_bytes :
            (tail ? group_bytes : src.compact_mixed_group_split_bytes);
        const uint64_t batch_started_us = PaintProfiling::timestamp_us();
        const size_t batch = src.display_upload_budget.allowance(batch_started_us,
            std::min(segment_end - uploaded, upload_tick_limit - transferred));
        if (batch == 0u) break;
        const GLuint target = roots ? src.compact_mixed_root_buffer :
            (tail ? src.compact_mixed_group_tail_buffer : src.compact_mixed_group_buffer);
        const size_t segment_offset = tail ?
            uploaded - src.compact_mixed_group_split_bytes : uploaded;
        const auto* data = roots ? reinterpret_cast<const uint8_t*>(
            compact_projection_roots(*candidate).data()) :
            reinterpret_cast<const uint8_t*>(compact_projection_words(*candidate).data());
        GLint old_buffer = 0;
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BUFFER_BINDING, &old_buffer);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, target);
        ::Slic3r::GUI::paint_compute::BufferSubData(GL_TEXTURE_BUFFER, GLintptr(segment_offset),
            GLsizeiptr(batch), data + uploaded);
        const bool okay = ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, GLuint(old_buffer));
        src.display_upload_budget.account(batch, batch_started_us, PaintProfiling::timestamp_us());
        if (!okay) {
            release_compact_mixed_projection(src);
            reject_candidate();
            return false;
        }
        uploaded += batch;
        transferred += batch;
        gpu_paint_track_buffer_transfer(target, batch, 0u);
        ++upload_batches;
        if (transferred == upload_tick_limit ||
            PaintProfiling::timestamp_us() - upload_started_us >= upload_budget_us)
            break;
    }
    if (src.compact_mixed_roots_uploaded_bytes != root_bytes ||
        src.compact_mixed_uploaded_bytes != group_bytes) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_compact_display result=upload_progress"
                << " mesh_idx=" << src.mesh_idx
                << " working_revision=" << view.working_revision
                << " uploaded_bytes=" << src.compact_mixed_uploaded_bytes
                << " roots_uploaded_bytes=" << src.compact_mixed_roots_uploaded_bytes
                << " transferred_bytes=" << transferred
                << " total_bytes=" << group_bytes + root_bytes
                << " batches=" << upload_batches
                << " upload_us=" << PaintProfiling::timestamp_us() - upload_started_us
                << " budget_us=" << upload_budget_us
                << " tick_byte_limit=" << upload_tick_limit
                << " window_used_bytes=" << src.display_upload_budget.used_bytes
                << " upload_policy=shared_window_8mib_8ms_v1";
        });
        return false;
    }
    src.compact_mixed_ready = true;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_compact_display result=ready"
            << " mesh_idx=" << src.mesh_idx
            << " publication_serial=" << view.publication_serial
            << " working_revision=" << view.working_revision
            << " mixed_roots=" << candidate->mixed_roots
            << " group_count=" << group_bytes / 16u
            << " bytes=" << group_bytes +
                compact_projection_roots(*candidate).size() * 8u
            << " segments=" << (src.compact_mixed_group_tail_buffer ? 2 : 1)
            << " split_bytes=" << src.compact_mixed_group_split_bytes
            << " final_upload_us=" <<
                PaintProfiling::timestamp_us() - upload_started_us
            << " upload_budget_us=" << upload_budget_us
            << " build_us=" << candidate->build_elapsed_us
            << " reader_policy=private_bounded_canonical_cache"
            << " reader_cache_limit_bytes=" << candidate->reader_cache_budget_bytes
            << " reader_materialized_pages=" << candidate->reader_materialized_pages
            << " reader_cached_pages=" << candidate->reader_cached_pages
            << " reader_encoded_blocks=" << candidate->reader_encoded_blocks
            << " reader_encode_us=" << candidate->reader_encode_us
            << " reader_canonical_compact_roots=" << candidate->reader_canonical_compact_roots
            << " reader_canonical_compact_groups=" << candidate->reader_canonical_compact_groups
            << " reader_canonical_compact_failed_roots=" << candidate->reader_canonical_compact_failed_roots
            << " compact_compile_policy=canonical_direct_or_verified_page_v1"
            << " reader_shared_cache_calls=0"
            << " exact_reused_roots=" << candidate->compact_reused_roots
            << " exact_reused_physical_groups=" << candidate->compact_reused_physical_groups
            << " encoded_seed_process_bytes=" << GpuPaintCompactDisplayReuse::globally_retained_bytes()
            << " encoded_seed_process_limit_bytes=" << GpuPaintCompactDisplayReuse::process_limit_bytes
            << " reader_cold_blocks=" << candidate->reader_cold_blocks
            << " reader_cold_read_us=" << candidate->reader_cold_read_us
            << " reader_cold_read_bytes=" << candidate->reader_cold_read_bytes
            << " reader_cold_cached_pages=" << candidate->reader_cold_cached_pages
            << " reader_cache_misses=" << candidate->reader_cache_misses
            << " reader_cache_evictions=" << candidate->reader_cache_evictions
            << " reader_cache_peak_bytes=" << candidate->reader_cache_peak_bytes
            << " reader_failed_blocks=" << candidate->reader_failed_blocks
            << " ready_latency_us=" <<
                PaintProfiling::timestamp_us() -
                    candidate->build_started_us;
    });
    SurfacePaintHostVector<uint32_t>().swap(candidate->compact_group_words);
    SurfacePaintHostVector<std::array<uint32_t, 2>>().swap(
        candidate->compact_mixed_roots);
    retire_display_seed();
    return true;
}

} // namespace

GpuPaintLookupDetailDrawBinding::GpuPaintLookupDetailDrawBinding(
    const GpuPaintMeshResources& src, GLuint program)
{
    const GLint enabled = ::Slic3r::GUI::paint_compute::GetUniformLocation(program, "gpu_paint_fault_details_enabled");
    if (enabled < 0) return; // Original GLSL 1.40 program; no storage block.
    m_ready = false;
    if (!GLAD_GL_VERSION_4_3) return;
    const GLuint block = ::Slic3r::GUI::paint_compute::GetProgramResourceIndex(program,
        GL_SHADER_STORAGE_BLOCK, "PaintLookupFaultDetails");
    if (block == GL_INVALID_INDEX) return;
    auto& query = src.hierarchy_lookup_fault_query;
    drain_stale_hierarchy_lookup_gl_errors();
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &m_generic);
    ::Slic3r::GUI::paint_compute::GetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, kHierarchyFaultDetailBinding, &m_buffer);
    ::Slic3r::GUI::paint_compute::GetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, kHierarchyFaultDetailBinding, &m_start);
    ::Slic3r::GUI::paint_compute::GetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, kHierarchyFaultDetailBinding, &m_size);
    m_bound = true;
    if (query.detail_buffer == 0u) {
        ::glGenBuffers(1, &query.detail_buffer);
        if (query.detail_buffer == 0u) return;
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, query.detail_buffer);
        const std::array<uint32_t, kHierarchyFaultDetailWords> zero {};
        ::Slic3r::GUI::paint_compute::BufferData(GL_SHADER_STORAGE_BUFFER, sizeof(zero), zero.data(), GL_DYNAMIC_READ);
        if (!consume_hierarchy_lookup_gl_operation_errors()) {
            ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &query.detail_buffer);
            query.detail_buffer = 0u;
            return;
        }
        gpu_paint_track_buffer_allocation("hierarchy_fault_detail", query.detail_buffer, sizeof(zero));
    }
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, kHierarchyFaultDetailBinding, query.detail_buffer);
    ::glShaderStorageBlockBinding(program, block, kHierarchyFaultDetailBinding);
    // Visible draws never write the record. Only a fault-query scope enables it.
    ::glProgramUniform1i(program, enabled, GL_FALSE);
    m_ready = consume_hierarchy_lookup_gl_operation_errors();
}

GpuPaintLookupDetailDrawBinding::~GpuPaintLookupDetailDrawBinding()
{
    if (!m_bound) return;
    if (m_buffer != 0 && m_size > 0)
        ::Slic3r::GUI::paint_compute::BindBufferRange(GL_SHADER_STORAGE_BUFFER, kHierarchyFaultDetailBinding,
            GLuint(m_buffer), GLintptr(m_start), GLsizeiptr(m_size));
    else ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, kHierarchyFaultDetailBinding, GLuint(m_buffer));
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, GLuint(m_generic));
}

GpuPaintSceneCompactStatus
GpuPaintRenderer::prepare_committed_scene_compact_display(
    const GpuPaintMeshResources& src,
    const std::vector<ColorRGBA>& palette, bool paint_commit, const char** failure_reason) const
{
    if (failure_reason) *failure_reason = nullptr;
    const auto unsupported = [&](const char* reason) {
        if (failure_reason) *failure_reason = reason;
        return GpuPaintSceneCompactStatus::Unsupported;
    };
    if (palette.empty() ||
        !std::all_of(palette.begin(), palette.end(),
            [](const ColorRGBA& color) { return !color.is_transparent(); }) ||
        !overlay_geometry_is_ready(src) || !src.lightweight_overlay ||
        !src.paged_store_residency || (!paint_commit && !src.scene_archive_only_roots) ||
        persistent_hierarchy_lod_heatmap_requested() ||
        persistent_hierarchy_error_color_requested())
        return unsupported("configuration_or_geometry");

    if (!prepare_persistent_hierarchy_renderer_residency(src))
        return unsupported("residency_prepare");
    const auto residency_status = src.paged_store_residency->status();
    if (residency_status == GpuPaintPagedStoreResidencyStatus::Pending)
        return GpuPaintSceneCompactStatus::Pending;
    if (residency_status != GpuPaintPagedStoreResidencyStatus::Ready)
        return unsupported("residency_not_ready");

    const GpuPaintPersistentHierarchyGlView view =
        src.paged_store_residency->view();
    if (!view.resident || !view.publication_verified ||
        view.root_count != src.source_facet_count ||
        !view.cow_override || view.cow_root_override_count != 0u ||
        !view.implicit_default_roots ||
        src.hierarchy_lookup_fault_latched ||
        committed_frame_cache_owner(src, view) !=
            src.paged_store_residency.get())
        return unsupported("residency_publication_tuple");

    const auto baseline = src.paged_store_residency->staged_page_baseline();
    const auto owner = src.paged_store_residency->canonical_store_owner();
    const bool exact_page = baseline.valid() && baseline.page_authority &&
        baseline.default_state == SurfacePaintState::Unpainted &&
        baseline.root_count == src.source_facet_count && owner && owner->page_authority_active() &&
        !owner->page_authority_circuit_broken() &&
        gpu_paint_page_recovery_matches_current(baseline, owner->current_page_baseline(),
            src.mesh_revision, src.domain_revision, src.source_facet_count) &&
        src.paged_store_residency->matches(baseline.revision, baseline.semantic_identity) &&
        baseline.revision.commit_revision == view.working_revision &&
        baseline.semantic_identity.visible_hash == view.logical_hash &&
        view.cow_parent_page_cache && view.cow_parent_page_cache->archive == baseline.archive;
    const bool exact_store = src.paged_store_residency->receipt() &&
        src.paged_store_residency->receipt()->snapshot().default_state == SurfacePaintState::Unpainted;
    if (paint_commit ? !exact_page : (!exact_page && !exact_store))
        return unsupported("canonical_source_proof");

    const char* indexed_setting =
        std::getenv("CREALITY_GPU_PAINT_INDEXED_BODY");
    const char* root_setting =
        std::getenv("CREALITY_GPU_PAINT_ROOT_DISPLAY");
    GLShaderProgram* indexed_shader =
        wxGetApp().get_shader("gpu_paint_source_body");
    if ((indexed_setting && std::strcmp(indexed_setting, "0") == 0) ||
        (root_setting && std::strcmp(root_setting, "0") == 0) ||
        !indexed_shader || indexed_shader->get_id() == 0u ||
        indexed_shader->get_attrib_location("v_position") < 0 ||
        indexed_shader->get_uniform_location(
            "gpu_paint_source_facet_normal_buffer") < 0)
        return unsupported("indexed_shader_or_setting");

    // A completely unpainted Store needs only the indexed source surface.
    if (view.cow_parent_root_override_count == 0u)
        return GpuPaintSceneCompactStatus::Ready;

    const auto* page_cache = view.cow_parent_page_cache;
    // A successor Page retains its import-origin canonical_source. That
    // source's Store receipt only matches the original archive; the exact
    // current Page receipt above is the proof for subsequent paint commits.
    if (!page_cache || !page_cache->archive ||
        page_cache->archive->source_root_count != src.source_facet_count ||
        page_cache->archive->roots.size() !=
            view.cow_parent_root_override_count ||
        (!exact_page && (!page_cache->archive->canonical_source ||
         !page_cache->archive->canonical_source->matches_archive(
            *page_cache->archive) || !page_cache->archive->canonical_source->
            has_compatibility_receipt() ||
         page_cache->archive->canonical_source->receipt().identity() !=
            src.paged_store_residency->identity())))
        return unsupported("archive_proof");

    if (paint_commit) src.compact_commit_preparation = true;
    const bool labels_were_ready = src.root_display_publication_serial == view.publication_serial &&
        src.root_display_working_revision == view.working_revision &&
        src.root_display_logical_hash == view.logical_hash &&
        src.root_display_uploaded_bytes == src.source_facet_count;
    if (!prepare_root_display_projection(
            src, page_cache->archive, view)) {
        const auto candidate = src.root_display_projection;
        return candidate &&
            !candidate->failed.load(std::memory_order_acquire) ?
            GpuPaintSceneCompactStatus::Pending :
            unsupported("root_projection");
    }
    const auto candidate = src.root_display_projection;
    if (!candidate || !candidate->compact_requested ||
        candidate->compact_build_failed ||
        candidate->max_material >= palette.size())
        return unsupported("compact_plan_or_palette");
    if (paint_commit && !labels_were_ready)
        return GpuPaintSceneCompactStatus::Pending;
    if (!prepare_compact_mixed_projection(src, view, paint_commit ? 8000u : 40000u))
        return candidate->compact_build_failed ?
            unsupported("compact_upload_or_budget") :
            GpuPaintSceneCompactStatus::Pending;
    return GpuPaintSceneCompactStatus::Ready;
}

bool GpuPaintRenderer::render_source_body_while_preparing(
    const GpuPaintMeshResources& src, const std::vector<ColorRGBA>& palette,
    const Transform3d& model, const Transform3d& camera_view,
    const Transform3d& projection, const std::array<float, 4>& clipping,
    const GpuPaintIndexedBodyGuides& guides) const
{
    return render_indexed_source_body(src,palette,model,camera_view,projection,clipping,guides,false);
}

bool GpuPaintRenderer::render_indexed_source_body(
    const GpuPaintMeshResources& src, const std::vector<ColorRGBA>& palette,
    const Transform3d& model, const Transform3d& camera_view,
    const Transform3d& projection, const std::array<float, 4>& clipping,
    const GpuPaintIndexedBodyGuides& guides, bool height_guide_only) const
{
    if (!height_guide_only) {
        src.last_render_provisional = true;
        src.last_render_compact_display = false;
    }
    auto* body = wxGetApp().get_shader("gpu_paint_source_body");
    if (!body || body->get_id() == 0u || body->get_attrib_location("v_position") < 0 ||
        src.source_position_buffer == 0u || src.source_facet_index_buffer == 0u ||
        src.source_facet_normal_tbo_texture == 0u || src.index_count <= 0 ||
        palette.empty() || palette.size() > kFacetStateColorCapacity)
        return false;
    if (height_guide_only && body->get_uniform_location("gpu_height_guide_only") < 0)
        return false;
    drain_stale_hierarchy_lookup_gl_errors();
    const std::array<GLuint, 1> units {kSourceFacetNormalTextureUnit};
    const std::array<GLuint, 1> textures {src.source_facet_normal_tbo_texture};
    struct Restore {
        const std::array<GLuint, 1>& units;
        std::array<GLint, 1> textures {};
        GLint active = 0, program = 0, array = 0, element = 0, depth_func = 0;
        GLint position = 0, enabled = 0, attribute_buffer = 0;
        GLint size = 0, type = 0, normalized = 0, stride = 0;
        GLint blend_src_rgb=0, blend_dst_rgb=0, blend_src_alpha=0, blend_dst_alpha=0;
        GLint blend_rgb=0, blend_alpha=0;
        GLboolean blend=GL_FALSE;
        GLShaderProgram* body=nullptr;
        void* pointer = nullptr;
        GLboolean depth_mask = GL_TRUE, depth_test = GL_FALSE, polygon_offset = GL_FALSE;
        ~Restore() {
            body->set_uniform("gpu_height_guide_only", false);
            ::glBlendFuncSeparate(blend_src_rgb,blend_dst_rgb,blend_src_alpha,blend_dst_alpha);
            ::glBlendEquationSeparate(blend_rgb,blend_alpha);
            if (blend) ::glEnable(GL_BLEND); else ::glDisable(GL_BLEND);
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_ARRAY_BUFFER, GLuint(attribute_buffer));
            ::glVertexAttribPointer(GLuint(position), size, GLenum(type),
                GLboolean(normalized), stride, pointer);
            if (enabled) ::glEnableVertexAttribArray(GLuint(position));
            else ::glDisableVertexAttribArray(GLuint(position));
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_ARRAY_BUFFER, GLuint(array));
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_ELEMENT_ARRAY_BUFFER, GLuint(element));
            ::glDepthFunc(GLenum(depth_func)); ::glDepthMask(depth_mask);
            if (depth_test) ::glEnable(GL_DEPTH_TEST); else ::glDisable(GL_DEPTH_TEST);
            if (polygon_offset) ::glEnable(GL_POLYGON_OFFSET_FILL); else ::glDisable(GL_POLYGON_OFFSET_FILL);
            for (size_t i = 0; i < units.size(); ++i) {
                ::glActiveTexture(GL_TEXTURE0 + units[i]);
                ::glBindTexture(GL_TEXTURE_BUFFER, GLuint(textures[i]));
            }
            ::glActiveTexture(GLenum(active)); ::Slic3r::GUI::paint_compute::UseProgram(GLuint(program));
        }
    } restore {units};
    restore.body = body;
    restore.blend = ::glIsEnabled(GL_BLEND);
    ::glGetIntegerv(GL_BLEND_SRC_RGB,&restore.blend_src_rgb);
    ::glGetIntegerv(GL_BLEND_DST_RGB,&restore.blend_dst_rgb);
    ::glGetIntegerv(GL_BLEND_SRC_ALPHA,&restore.blend_src_alpha);
    ::glGetIntegerv(GL_BLEND_DST_ALPHA,&restore.blend_dst_alpha);
    ::glGetIntegerv(GL_BLEND_EQUATION_RGB,&restore.blend_rgb);
    ::glGetIntegerv(GL_BLEND_EQUATION_ALPHA,&restore.blend_alpha);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ACTIVE_TEXTURE, &restore.active);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_CURRENT_PROGRAM, &restore.program);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ARRAY_BUFFER_BINDING, &restore.array);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &restore.element);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DEPTH_FUNC, &restore.depth_func);
    ::glGetBooleanv(GL_DEPTH_WRITEMASK, &restore.depth_mask);
    restore.depth_test = ::glIsEnabled(GL_DEPTH_TEST);
    restore.polygon_offset = ::glIsEnabled(GL_POLYGON_OFFSET_FILL);
    restore.position = body->get_attrib_location("v_position");
    ::glGetVertexAttribiv(restore.position, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &restore.enabled);
    ::glGetVertexAttribiv(restore.position, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &restore.attribute_buffer);
    ::glGetVertexAttribiv(restore.position, GL_VERTEX_ATTRIB_ARRAY_SIZE, &restore.size);
    ::glGetVertexAttribiv(restore.position, GL_VERTEX_ATTRIB_ARRAY_TYPE, &restore.type);
    ::glGetVertexAttribiv(restore.position, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &restore.normalized);
    ::glGetVertexAttribiv(restore.position, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &restore.stride);
    ::glGetVertexAttribPointerv(restore.position, GL_VERTEX_ATTRIB_ARRAY_POINTER, &restore.pointer);
    for (size_t i = 0; i < units.size(); ++i) {
        ::glActiveTexture(GL_TEXTURE0 + units[i]);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BINDING_BUFFER, &restore.textures[i]);
        ::glBindTexture(GL_TEXTURE_BUFFER, textures[i]);
    }
    const auto& guide = guides;
    const auto set_common = [&](GLShaderProgram* program) {
        program->set_uniform("view_model_matrix", camera_view * model);
        program->set_uniform("projection_matrix", projection);
        program->set_uniform("volume_world_matrix", model);
        program->set_uniform("view_normal_matrix",
            Matrix3d(camera_view.linear() * model.linear().inverse().transpose()));
        program->set_uniform("z_range", guide.z_range);
        program->set_uniform("clipping_plane", clipping);
        program->set_uniform("volume_mirrored", model.matrix().determinant() < 0.0);
        program->set_uniform("slope.actived", guide.slope_active);
        program->set_uniform("slope.normal_z", guide.slope_normal_z);
        program->set_uniform("slope.volume_world_normal_matrix", guide.slope_world_normal_matrix);
        program->set_uniform("gpu_height_preview_enabled", guide.height_hover_active);
        program->set_uniform("gpu_height_preview_z", guide.height_hover_z);
        program->set_uniform("uniform_color", gpu_palette_color(palette, 0));
        program->set_uniform("facet_state_color_count", int(palette.size()));
        for (int i = 0; i < int(palette.size()); ++i) {
            const std::string name = "facet_state_colors[" + std::to_string(i) + "]";
            program->set_uniform(name.c_str(), gpu_palette_color(palette, i));
        }
        program->set_uniform("gpu_paint_source_facet_normal_buffer", int(kSourceFacetNormalTextureUnit));
    };
    body->start_using();
    body->set_uniform("gpu_paint_source_facet_base", 0);
    body->set_uniform("gpu_paint_compact_replacement_shade_skip", false);
    set_common(body);
    body->set_uniform("gpu_paint_root_display_enabled", false);
    body->set_uniform("gpu_height_paint_enabled", false);
    body->set_uniform("gpu_height_guide_only", height_guide_only);
    body->set_uniform("gpu_paint_flat_body_diagnostic", false);
    ::glEnable(GL_DEPTH_TEST); ::glDisable(GL_POLYGON_OFFSET_FILL);
    ::glDepthFunc(GL_LEQUAL); ::glDepthMask(height_guide_only ? GL_FALSE : GL_TRUE);
    if (height_guide_only) {
        ::glEnable(GL_BLEND);
        ::glBlendEquationSeparate(GL_FUNC_ADD,GL_FUNC_ADD);
        ::glBlendFuncSeparate(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA,GL_ZERO,GL_ONE);
    }
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_ARRAY_BUFFER, src.source_position_buffer);
    ::glVertexAttribPointer(restore.position, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), nullptr);
    ::glEnableVertexAttribArray(restore.position);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_ELEMENT_ARRAY_BUFFER, src.source_facet_index_buffer);
    ::Slic3r::GUI::paint_compute::DrawElements(GL_TRIANGLES, src.index_count, GL_UNSIGNED_INT, nullptr);
    const bool drawn = consume_hierarchy_lookup_gl_operation_errors();
    src.last_render_used_gpu = drawn;
    if (drawn && !height_guide_only && ++src.deferred_entry_body_draw_count == 1u) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_selector_entry_body mesh_idx=" << src.mesh_idx
                << " result=provisional cpu_selector_expanded=0 legacy_geometry_uploaded=0";
        });
    }
    // Never capture this image, complete a handoff or advance a visible serial.
    return drawn;
}

bool GpuPaintRenderer::render_page_recovery(
    const GpuPaintMeshResources& src, const std::vector<ColorRGBA>& palette,
    const Transform3d& model, const Transform3d& camera_view,
    const Transform3d& projection, const std::array<float, 4>& clipping,
    bool show_wireframe, const GpuPaintIndexedBodyGuides* guides,
    const GpuPaintHeightRangePreview* height_preview, bool require_exact,
    bool committed_height_recipe) const
{
    src.last_page_recovery_pending = false;
    src.last_render_compact_display = false;
    src.last_render_provisional = true;
    poll_hierarchy_lookup_fault_query(src);
    const auto reject = [&](const char* reason) {
        if (std::strcmp(src.last_page_recovery_status, reason) != 0) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=" << (height_preview ? "gpu_paint_height_compact_snapshot" :
                    "gpu_paint_page_fault_recovery") << " result=rejected"
                    << " mesh_idx=" << src.mesh_idx << " reason=" << reason
                    << " fault_working_revision=" << src.hierarchy_lookup_fault_working_revision
                    << " authority_mutated=0 legacy_selector_submitted=0";
            });
        }
        src.last_page_recovery_status = reason;
        return false;
    };
    // A private Undo/Redo candidate does not revoke the installed current
    // value. The exact owner check below rejects it after an owner switch.
    if (src.gap_preview_active) {
        src.gap_preview_rejected = src.gap_preview_count != 0u;
        return reject("gap_preview_requires_page_draw");
    }
    if (!src.lightweight_overlay || !src.paged_store_residency ||
        src.paged_store_residency->status() != GpuPaintPagedStoreResidencyStatus::Ready ||
        palette.empty() || palette.size() > kFacetStateColorCapacity ||
        show_wireframe || src.source_position_buffer == 0u ||
        src.source_facet_index_buffer == 0u ||
        src.source_position_tbo_texture == 0u ||
        src.source_facet_index_tbo_texture == 0u ||
        src.source_facet_normal_tbo_texture == 0u ||
        !std::all_of(palette.begin(), palette.end(),
            [](const ColorRGBA& color) { return !color.is_transparent(); }))
        return reject("resources_unavailable");
    const auto owner = src.paged_store_residency->canonical_store_owner();
    if (!owner || !owner->page_authority_active() ||
        owner->page_authority_circuit_broken()) return reject("page_owner_unavailable");
    const auto baseline = src.paged_store_residency->page_baseline();
    const auto current = owner->current_page_baseline();
    // Undo/Redo can change the live owner before its new GPU residency is
    // installed. Semantic/hash equality alone must not admit that old value.
    if (!gpu_paint_page_recovery_matches_current(baseline, current,
            src.mesh_revision, src.domain_revision, src.source_facet_count))
        return reject("current_page_mismatch");
    const auto hierarchy = src.paged_store_residency->view();
    const auto archive = baseline.archive;
    // The receipt proves the immutable CPU Page value, including terminal
    // descendants of a 3MF origin. Keep the failed GPU lookup certificate
    // latched; the exact display is rebuilt independently from CPU pages.
    if (!hierarchy.resident || !hierarchy.publication_verified ||
        hierarchy.root_count != src.source_facet_count ||
        hierarchy.cow_root_override_count != 0u ||
        !hierarchy.cow_parent_page_cache ||
        hierarchy.cow_parent_page_cache->archive != archive ||
        baseline.revision.commit_revision != hierarchy.working_revision ||
        baseline.semantic_identity.visible_hash != hierarchy.logical_hash ||
        !src.paged_store_residency->matches(
            baseline.revision, baseline.semantic_identity))
        return reject("residency_mismatch");
    auto* shader = wxGetApp().get_shader("gpu_paint_gouraud");
    auto* body = wxGetApp().get_shader("gpu_paint_source_body");
    if (!shader || !body || shader->get_id() == 0u || body->get_id() == 0u ||
        body->get_attrib_location("v_position") < 0 ||
        body->get_uniform_location("gpu_paint_root_display_buffer") < 0 ||
        shader->get_uniform_location("gpu_paint_compact_mixed_draw") < 0)
        return reject("recovery_shader_unavailable");
    if (height_preview) {
        if (height_preview->target_state >= palette.size()) return reject("height_palette");
        const char* uniforms[] = {"gpu_height_paint_enabled", "gpu_height_paint_bands",
            "gpu_height_paint_band_count", "gpu_height_paint_z_row", "gpu_height_paint_color"};
        for (const char* uniform : uniforms)
            if (body->get_uniform_location(uniform) < 0 ||
                shader->get_uniform_location(uniform) < 0)
                return reject("height_shader_unavailable");
        if (!upload_height_paint_bands(src, *height_preview))
            return reject("height_upload");
    }

#ifndef __APPLE__
    shader->set_uniform("gpu_gap_preview_buffer", int(kGapPreviewTextureUnit));
    shader->set_uniform("gpu_gap_preview_count", 0);
#endif
    GpuPaintLookupDetailDrawBinding detail_binding(src, shader->get_id());
    // If even the optional tiny buffer cannot be allocated, the independent
    // source-body program still draws a provisional model without any SSBO.
    const auto recipe = committed_height_recipe ? src.height_compact_recipe : nullptr;
    const auto* geometry = recipe && recipe->armed() ? height_recipe_geometry(src, *recipe) : nullptr;
    GpuPaintHeightCompactRecipeFrame recipe_frame;
    if (committed_height_recipe) {
        recipe_frame.target_exact = recipe && compact_value_key_matches(recipe->target(), baseline, src);
        recipe_frame.predecessor_live = recipe && compact_value_key_live(recipe->predecessor(), src);
        recipe_frame.geometry_complete = geometry != nullptr;
        recipe_frame.no_new_input = src.pending_input_words.empty();
        recipe_frame.shader_ready = detail_binding.ready() && recipe &&
            height_preview == &recipe->preview() && height_preview->target_state < palette.size();
        recipe_frame.fault_unchanged = recipe && recipe->lookup_faults() == src.hierarchy_lookup_fault_count;
        if (!gpu_paint_height_compact_recipe_can_draw(recipe_frame))
            return reject("height_recipe_mismatch");
    }
    // Geometry was sealed from a complete predecessor draw and the exact
    // published height operation. Rebind current view inputs, never old pixels.
    const bool root_ready = committed_height_recipe ? true : detail_binding.ready() &&
        prepare_root_display_projection(src, archive, hierarchy);
    const auto candidate = committed_height_recipe ? geometry->projection : src.root_display_projection;
    const bool labels_ready = root_ready && candidate && candidate->max_material < palette.size();
    const bool exact = labels_ready && (committed_height_recipe ||
        prepare_compact_mixed_projection(src, hierarchy, 40000u));
    if (!committed_height_recipe && detail_binding.ready() && candidate && !candidate->failed.load(std::memory_order_acquire)) {
        const bool ready = candidate->ready.load(std::memory_order_acquire);
        // Read the worker-owned ordinary fields only after its release store.
        src.last_page_recovery_pending = !ready ||
            (!exact && labels_ready && candidate->compact_requested &&
             candidate->compact_build_complete && !candidate->compact_build_failed);
    }
    if (require_exact && !exact)
        return reject("compact_not_ready");
    // A provisional image must never qualify for frame adoption, Pending
    // baselines, snapshots, or the authority render barrier.
    src.hover_frame_cache_valid = false;
    src.clear_color_certificate();
    src.hover_frame_cache_archive_complete = false;
    src.hover_frame_cache_adoption_receipt = {};
    src.pending_color_cache.valid = false;

    drain_stale_hierarchy_lookup_gl_errors();
    const std::array<GLuint, 7> units { kSourcePositionTextureUnit,
        kSourceFacetIndexTextureUnit, kSourceFacetNormalTextureUnit,
        kRootDisplayTextureUnit, kCommittedActiveRootTextureUnit,
        kCompactMixedGroupTextureUnit, kCompactMixedGroupTailTextureUnit };
    const std::array<GLuint, 7> textures { src.source_position_tbo_texture,
        src.source_facet_index_tbo_texture, src.source_facet_normal_tbo_texture,
        labels_ready ? (geometry ? geometry->root_display_texture : src.root_display_texture) : 0u,
        exact ? (geometry ? geometry->mixed_root_texture : src.compact_mixed_root_texture) : 0u,
        exact ? (geometry ? geometry->mixed_group_texture : src.compact_mixed_group_texture) : 0u,
        exact ? (geometry ? (geometry->mixed_tail_texture ? geometry->mixed_tail_texture :
            geometry->mixed_group_texture) : (src.compact_mixed_group_tail_texture ?
            src.compact_mixed_group_tail_texture : src.compact_mixed_group_texture)) : 0u };
    struct Restore {
        const std::array<GLuint, 7>& units;
        std::array<GLint, 7> textures {};
        GLint active = 0, program = 0, array = 0, element = 0, depth_func = 0;
        GLint position = 0, enabled = 0, attribute_buffer = 0;
        GLint size = 0, type = 0, normalized = 0, stride = 0;
        void* pointer = nullptr;
        GLboolean depth_mask = GL_TRUE, depth_test = GL_FALSE, polygon_offset = GL_FALSE;
        ~Restore() {
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_ARRAY_BUFFER, GLuint(attribute_buffer));
            ::glVertexAttribPointer(GLuint(position), size, GLenum(type),
                GLboolean(normalized), stride, pointer);
            if (enabled) ::glEnableVertexAttribArray(GLuint(position));
            else ::glDisableVertexAttribArray(GLuint(position));
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_ARRAY_BUFFER, GLuint(array));
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_ELEMENT_ARRAY_BUFFER, GLuint(element));
            ::glDepthFunc(GLenum(depth_func)); ::glDepthMask(depth_mask);
            if (depth_test) ::glEnable(GL_DEPTH_TEST); else ::glDisable(GL_DEPTH_TEST);
            if (polygon_offset) ::glEnable(GL_POLYGON_OFFSET_FILL); else ::glDisable(GL_POLYGON_OFFSET_FILL);
            for (size_t i = 0; i < units.size(); ++i) {
                ::glActiveTexture(GL_TEXTURE0 + units[i]);
                ::glBindTexture(GL_TEXTURE_BUFFER, GLuint(textures[i]));
            }
            ::glActiveTexture(GLenum(active)); ::Slic3r::GUI::paint_compute::UseProgram(GLuint(program));
        }
    } restore {units};
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ACTIVE_TEXTURE, &restore.active);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_CURRENT_PROGRAM, &restore.program);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ARRAY_BUFFER_BINDING, &restore.array);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &restore.element);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DEPTH_FUNC, &restore.depth_func);
    ::glGetBooleanv(GL_DEPTH_WRITEMASK, &restore.depth_mask);
    restore.depth_test = ::glIsEnabled(GL_DEPTH_TEST);
    restore.polygon_offset = ::glIsEnabled(GL_POLYGON_OFFSET_FILL);
    restore.position = body->get_attrib_location("v_position");
    ::glGetVertexAttribiv(restore.position, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &restore.enabled);
    ::glGetVertexAttribiv(restore.position, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &restore.attribute_buffer);
    ::glGetVertexAttribiv(restore.position, GL_VERTEX_ATTRIB_ARRAY_SIZE, &restore.size);
    ::glGetVertexAttribiv(restore.position, GL_VERTEX_ATTRIB_ARRAY_TYPE, &restore.type);
    ::glGetVertexAttribiv(restore.position, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &restore.normalized);
    ::glGetVertexAttribiv(restore.position, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &restore.stride);
    ::glGetVertexAttribPointerv(restore.position, GL_VERTEX_ATTRIB_ARRAY_POINTER, &restore.pointer);
    for (size_t i = 0; i < units.size(); ++i) {
        ::glActiveTexture(GL_TEXTURE0 + units[i]);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BINDING_BUFFER, &restore.textures[i]);
        ::glBindTexture(GL_TEXTURE_BUFFER, textures[i]);
    }
    GpuPaintIndexedBodyGuides default_guides;
    default_guides.z_range = {-std::numeric_limits<float>::max(),
                              std::numeric_limits<float>::max()};
    const auto& guide = guides ? *guides : default_guides;
    const auto set_common = [&](GLShaderProgram* program) {
        program->set_uniform("view_model_matrix", camera_view * model);
        program->set_uniform("projection_matrix", projection);
        program->set_uniform("volume_world_matrix", model);
        program->set_uniform("view_normal_matrix",
            Matrix3d(camera_view.linear() * model.linear().inverse().transpose()));
        program->set_uniform("z_range", guide.z_range);
        program->set_uniform("clipping_plane", clipping);
        program->set_uniform("volume_mirrored", model.matrix().determinant() < 0.0);
        program->set_uniform("slope.actived", guide.slope_active);
        program->set_uniform("slope.normal_z", guide.slope_normal_z);
        program->set_uniform("slope.volume_world_normal_matrix", guide.slope_world_normal_matrix);
        program->set_uniform("gpu_height_preview_enabled", guide.height_hover_active);
        program->set_uniform("gpu_height_preview_z", guide.height_hover_z);
        program->set_uniform("uniform_color", gpu_palette_color(palette, 0));
        program->set_uniform("facet_state_color_count", int(palette.size()));
        for (int i = 0; i < int(palette.size()); ++i) {
            const std::string name = "facet_state_colors[" + std::to_string(i) + "]";
            program->set_uniform(name.c_str(), gpu_palette_color(palette, i));
        }
        program->set_uniform("gpu_paint_source_facet_normal_buffer", int(kSourceFacetNormalTextureUnit));
    };
    bool drawn = false;
    const auto recovery_visibility = indexed_source_visibility_plan(src, body, camera_view * model, projection);
    {
        body->start_using();
        body->set_uniform("gpu_paint_source_facet_base", 0);
        body->set_uniform("gpu_paint_compact_replacement_shade_skip", false);
        set_common(body);
        HeightPaintPreviewBinding height_binding(body, src.height_paint_band_texture,
            height_preview, palette);
        body->set_uniform("gpu_paint_root_display_enabled", labels_ready);
        body->set_uniform("gpu_paint_root_display_buffer", int(kRootDisplayTextureUnit));
        body->set_uniform("gpu_paint_flat_body_diagnostic", false);
        ::glEnable(GL_DEPTH_TEST); ::glDisable(GL_POLYGON_OFFSET_FILL);
        ::glDepthFunc(GL_LEQUAL); ::glDepthMask(GL_TRUE);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_ARRAY_BUFFER, src.source_position_buffer);
        ::glVertexAttribPointer(restore.position, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), nullptr);
        ::glEnableVertexAttribArray(restore.position);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_ELEMENT_ARRAY_BUFFER, src.source_facet_index_buffer);
        draw_indexed_source_ranges(src, body, recovery_visibility);
        drawn = consume_hierarchy_lookup_gl_operation_errors();
    }
    if (drawn && exact && candidate->mixed_roots != 0u) {
        shader->start_using();
#ifdef __APPLE__
        // The selector program can still be current on entry. Writing these
        // uniforms there leaves GL_INVALID_OPERATION for the root upload.
        shader->set_uniform("gpu_gap_preview_buffer", int(kGapPreviewTextureUnit));
        shader->set_uniform("gpu_gap_preview_count", 0);
        set_paint_repair_viewport(shader);
#endif
        set_common(shader);
        shader->set_uniform("gpu_paint_source_position_buffer", int(kSourcePositionTextureUnit));
        shader->set_uniform("gpu_paint_source_facet_index_buffer", int(kSourceFacetIndexTextureUnit));
        shader->set_uniform("gpu_paint_committed_active_root_buffer", int(kCommittedActiveRootTextureUnit));
        shader->set_uniform("gpu_paint_compact_group_buffer", int(kCompactMixedGroupTextureUnit));
        shader->set_uniform("gpu_paint_compact_group_tail_buffer", int(kCompactMixedGroupTailTextureUnit));
        shader->set_uniform("gpu_paint_compact_group_count", int((geometry ? geometry->mixed_group_bytes : src.compact_mixed_uploaded_bytes) / 16u));
        shader->set_uniform("gpu_paint_compact_group_split_words", int((geometry ? geometry->mixed_group_split_bytes : src.compact_mixed_group_split_bytes) / 4u));
        shader->set_uniform("gpu_paint_use_source_mesh_buffer", true);
        shader->set_uniform("gpu_paint_centroid_surface_position", true);
        shader->set_uniform("gpu_paint_indexed_source_depth", false);
        shader->set_uniform("gpu_paint_chunk_source_draw", false);
        shader->set_uniform("gpu_paint_reachable_source_draw", false);
        shader->set_uniform("gpu_paint_cow_sparse_draw", false);
        shader->set_uniform("gpu_paint_cow_parent_sparse_draw", false);
        shader->set_uniform("gpu_paint_archive_enabled", false);
        shader->set_uniform("gpu_paint_legacy_compact_baseline", false);
        shader->set_uniform("gpu_paint_compact_mixed_draw", true);
        shader->set_uniform("gpu_paint_committed_sparse_draw", true);
        shader->set_uniform("persistent_hierarchy_preview_enabled", true);
        shader->set_uniform("persistent_hierarchy_fault_probe_only", false);
        shader->set_uniform("persistent_hierarchy_inherited_overlay_enabled", false);
        shader->set_uniform("persistent_hierarchy_lod_heatmap_enabled", false);
        shader->set_uniform("persistent_hierarchy_error_color_enabled", false);
        shader->set_uniform("sparse_preview_display_aa_enabled", false);
        shader->set_uniform("use_domain_state_buffer", false);
        shader->set_uniform("use_facet_state_buffer", false);
        shader->set_uniform("gpu_paint_source_depth_only", false);
        shader->set_uniform("gpu_paint_pending_only_draw", false);
        shader->set_uniform("gpu_pending_paint_count", 0);
        shader->set_uniform("gpu_pending_paint_first", 0);
        shader->set_uniform("gpu_paint_pending_probe_mode", 0);
        shader->set_uniform("gpu_paint_pending_reachable_only", false);
        HeightPaintPreviewBinding height_binding(shader, src.height_paint_band_texture,
            height_preview, palette);
        shader->set_uniform("gpu_paint_default_body_draw", height_preview == nullptr);
        shader->set_uniform("show_wireframe", false);
        ::glDepthMask(GL_FALSE); ::glDepthFunc(GL_EQUAL);
        ::Slic3r::GUI::paint_compute::DrawArrays(GL_TRIANGLES, 0, GLsizei(candidate->mixed_roots * 3u));
        drawn = consume_hierarchy_lookup_gl_operation_errors();
        shader->set_uniform("gpu_paint_compact_mixed_draw", false);
        shader->set_uniform("gpu_paint_committed_sparse_draw", false);
        shader->set_uniform("persistent_hierarchy_preview_enabled", false);
        shader->set_uniform("gpu_paint_default_body_draw", false);
    }
    if (committed_height_recipe) {
        recipe_frame.draw_succeeded = drawn;
        recipe_frame.provisional = !exact;
        drawn = gpu_paint_height_compact_recipe_can_ack(recipe_frame);
    }
    src.last_render_used_gpu = drawn;
    src.last_render_provisional = !drawn || !exact;
    src.last_render_compact_display = drawn && exact;
    if (drawn) { src.last_render_path_state = GpuPaintRenderPathState::GPU; ++src.gpu_render_count; }
    const char* status = !drawn ? "draw_failed" : exact ? "exact" :
        src.last_page_recovery_pending ? "preparing" : "incomplete";
    if (std::strcmp(src.last_page_recovery_status, status) != 0 ||
        src.gpu_render_count % 60u == 1u) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=" << (height_preview ? "gpu_paint_height_compact_snapshot" :
                "gpu_paint_page_fault_recovery") << " mesh_idx=" << src.mesh_idx
                << " result=" << status
                << " proof=" << (committed_height_recipe ? "sealed_height_compact_recipe" : "current_page_receipt")
                << " geometry_camera_rebound=" << committed_height_recipe
                << " geometry_reused_no_upload=" << committed_height_recipe
                << " geometry_reused_no_cold_read=" << committed_height_recipe
                << " archive_revision=" << archive->revision
                << " working_revision=" << hierarchy.working_revision
                << " logical_hash=" << hierarchy.logical_hash
                << " exact=" << (drawn && exact)
                << " frozen_height_union=" << PaintProfiling::bool_flag(height_preview != nullptr)
                << " pending=" << src.last_page_recovery_pending
                << " source_body_drawn=" << drawn << " gpu_page_lookup=0"
                << " source_visibility_policy=indexed_original_ranges_v1"
                << " source_visibility_enabled=" << recovery_visibility.enabled
                << " source_body_draw_ranges=" << (recovery_visibility.enabled ? recovery_visibility.range_count : 1u)
                << " source_body_draw_facets=" << (recovery_visibility.enabled ? recovery_visibility.visible_facets : src.source_facet_count)
                << " legacy_selector_submitted=0 fault_latch_preserved=1";
        });
    }
    src.last_page_recovery_status = status;
    return drawn;
}

bool GpuPaintRenderer::render_mesh(
    const GpuPaintMeshResources&  src,
    const std::vector<ColorRGBA>& palette,
    const Transform3d&            trafo_matrix,
    const Transform3d&            view_matrix,
    const Transform3d&            projection_matrix,
    const std::array<float, 4>&   clipping_plane,
    bool                          show_wireframe,
    RenderBackend                 render_backend,
    bool                          sparse_preview_display_aa_enabled,
    bool                          cursor_hover_motion_preview,
    GLuint                        domain_cell_state_texture_override,
    const GpuPaintPersistentHierarchyGlView*
                                  hierarchy_working_view_override,
    bool                          hierarchy_override_is_committed_handoff,
    uint64_t                      diagnostic_stroke_id,
    bool                          exact_legacy_baseline_overlay,
    const GpuPaintHeightRangePreview* height_paint_preview,
    bool                          hierarchy_handoff_matches_paged_store,
    bool                          committed_baseline_only,
    const GpuPaintCommittedFrameBaseline* committed_frame_baseline,
    bool                          sealed_height_drain,
    const GpuPaintIndexedBodyGuides* indexed_body_guides,
    bool                          allow_cold_navigation_preview,
    const GpuPaintRenderBinding*   observation_binding,
    GpuPaintRenderObservation*     observation,
    uint32_t                      background_signature) const
{
    if (observation) *observation = {};
    src.last_render_provisional = false;
    src.last_render_compact_display = false;
    // Ordinary drawing may replace this allocation or its contents. A Page
    // snapshot can only survive the dedicated checked restore path above.
    if (src.page_frame_snapshot.valid) release_hover_frame_cache(src);
    const bool sparse_preview = render_backend == RenderBackend::SparsePreview;
    const bool persistent_hierarchy_preview =
        sparse_preview && persistent_hierarchy_preview_requested();
    const bool inherited_overlay =
        persistent_hierarchy_preview && exact_legacy_baseline_overlay;
    GpuPaintPersistentHierarchyGlView hierarchy_view;
    if (persistent_hierarchy_preview) {
        if (hierarchy_working_view_override != nullptr) {
            // The caller supplies only a publication-verified tuple. Keep the
            // validation here as the final atomic draw gate: a resource that
            // becomes invalid between polling and binding rejects the override
            // instead of mixing partial hierarchy data into one mesh.
            hierarchy_view = *hierarchy_working_view_override;
            const bool has_cow_parent =
                hierarchy_view.cow_parent_override_tbo != 0u;
            const uint64_t cow_page_end = static_cast<uint64_t>(
                hierarchy_view.cow_base_page_capacity) +
                hierarchy_view.cow_override_page_capacity;
            const uint64_t parent_page_end = static_cast<uint64_t>(
                hierarchy_view.cow_parent_base_page_capacity) +
                hierarchy_view.cow_parent_override_page_capacity;
            // A layered view occupies one gap-free virtual slot namespace:
            // Phase-0, optional immutable parent, then mutable local delta.
            // Validate only cached integer metadata here; adding a GL header
            // readback to this per-frame draw gate would serialize the GPU.
            if (!overlay_geometry_is_ready(src) || !hierarchy_view.resident ||
                !hierarchy_view.publication_verified ||
                hierarchy_view.root_count != src.source_facet_count ||
                hierarchy_view.root_tbo == 0u ||
                hierarchy_view.child_block_tbo == 0u ||
                hierarchy_view.pool_slot_tbo == 0u ||
                (hierarchy_view.cow_override &&
                 (hierarchy_view.cow_override_tbo == 0u ||
                  hierarchy_view.cow_root_override_capacity == 0u ||
                  hierarchy_view.cow_base_page_capacity == 0u ||
                  hierarchy_view.cow_override_page_capacity == 0u ||
                  hierarchy_view.cow_root_override_count >
                      hierarchy_view.cow_root_override_capacity ||
                  hierarchy_view.cow_override_page_count >
                      hierarchy_view.cow_override_page_capacity ||
                  cow_page_end != hierarchy_view.page_capacity ||
                  (has_cow_parent &&
                   (hierarchy_view.cow_parent_root_override_capacity == 0u ||
                    hierarchy_view.cow_parent_root_override_count >
                        hierarchy_view.cow_parent_root_override_capacity ||
                    hierarchy_view.cow_parent_base_page_capacity == 0u ||
                    hierarchy_view.cow_parent_override_page_capacity == 0u ||
                    hierarchy_view.cow_parent_override_page_count >
                        hierarchy_view.cow_parent_override_page_capacity ||
                    parent_page_end !=
                        hierarchy_view.cow_base_page_capacity)))))
                return false;
        } else {
            if (!prepare_persistent_hierarchy_renderer_residency(src))
                return false;
            hierarchy_view = persistent_hierarchy_preview_view(src);
            if (!is_sparse_preview_path_ready(
                    src, domain_cell_state_texture_override))
                return false;
        }
        if (hierarchy_lookup_fault_latched_for_view(src, hierarchy_view))
            return false;

    } else if (sparse_preview ?
                   !is_sparse_preview_path_ready(
                       src, domain_cell_state_texture_override) :
                   !is_render_path_ready(src)) {
        return false;
    }

    auto* shader = wxGetApp().get_current_shader();
    if (shader == nullptr || shader->get_name() != "gpu_paint_gouraud" ||
        shader->get_uniform_location("gpu_paint_use_source_mesh_buffer") < 0 ||
        shader->get_uniform_location("gpu_paint_centroid_surface_position") < 0) {
        // A legacy program cannot consume source TBO geometry. Never mark a
        // draw successful or cache its blank framebuffer with that program.
        src.last_render_used_gpu = false;
        src.last_render_path_state = GpuPaintRenderPathState::WrongShader;
        src.hover_frame_cache_valid = false;
        src.clear_color_certificate();
        src.pending_color_cache.valid = false;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_render_program result=rejected"
                << " reason=wrong_program_or_missing_interface"
                << " mesh_idx=" << src.mesh_idx
                << " actual_shader=" << (shader ? shader->get_name() : "none")
                << " expected_shader=gpu_paint_gouraud";
        });
        return false;
    }

    shader->set_uniform("gpu_gap_preview_buffer", int(kGapPreviewTextureUnit));
    shader->set_uniform("gpu_gap_preview_count", 0);
    GpuPaintLookupDetailDrawBinding detail_binding(src, shader->get_id());
    if (!detail_binding.ready()) return false;
    const auto render_start = std::chrono::steady_clock::now();
    // The caller's CPU shader has its own copies of these uniforms. Every
    // GPU draw (including recursive baseline capture) must set its own matrices.
    shader->set_uniform("view_model_matrix", view_matrix * trafo_matrix);
    shader->set_uniform("projection_matrix", projection_matrix);
    shader->set_uniform("volume_world_matrix", trafo_matrix);
    const Matrix3d view_normal_matrix = view_matrix.linear() *
        trafo_matrix.linear().inverse().transpose();
    shader->set_uniform("view_normal_matrix", view_normal_matrix);
    poll_pending_composite_probe(src);
    shader->set_uniform("gpu_paint_pending_probe_mode", 0);
    shader->set_uniform("gpu_paint_source_depth_only", false);
    shader->set_uniform("gpu_paint_default_body_draw", false);
    shader->set_uniform("gpu_paint_indexed_source_depth", false);
    shader->set_uniform("gpu_paint_chunk_source_draw", false);
    const bool covered_surface_position_supported =
        shader->get_uniform_location("gpu_paint_centroid_surface_position") >= 0;
    shader->set_uniform("gpu_paint_reachable_source_draw", false);
    const bool pending_reachable_requested = !committed_baseline_only &&
        src.pending_reachable_complete && !src.pending_input_words.empty();
    const bool pending_reachable_shader_supported =
        covered_surface_position_supported &&
        shader->get_uniform_location("gpu_paint_reachable_source_draw") >= 0 &&
        shader->get_uniform_location("gpu_paint_pending_reachable_only") >= 0 &&
        shader->get_uniform_location("gpu_paint_use_source_mesh_buffer") >= 0;
    const bool pending_reachable_data_ready = pending_reachable_requested &&
        pending_reachable_shader_supported && upload_pending_reachable_facets(src);
    if (pending_reachable_requested && !pending_reachable_data_ready) {
        // A stale or failed sparse upload cannot revert to a broad analytic
        // source draw. Let the existing exact working path own this frame.
        src.pending_input_upload_failed = true;
        src.pending_color_cache.valid = false;
    }

    // Do not let a stale shader silently replace exact working colors with
    // the old pixel-centre-only preview on sub-pixel source facets.
    shader->set_uniform("gpu_paint_pending_reachable_only", pending_reachable_requested);
    const bool pending_probe_shader_supported =
        shader->get_uniform_location("gpu_paint_pending_probe_mode") >= 0;
    src.last_render_used_gpu = true;
    src.last_render_used_pending_composite = false;
    shader->set_uniform("gpu_paint_pending_only_draw", false);
    PendingPaintPreviewBinding pending_binding(shader, src, committed_baseline_only);
    const bool immediate_pending = !committed_baseline_only && !src.pending_input_words.empty();
    const bool immediate_height = persistent_hierarchy_preview && height_paint_preview != nullptr && !palette.empty() &&
        upload_height_paint_bands(src, *height_paint_preview);
    if (immediate_height || immediate_pending) {
        src.height_preview_active = true;
        // Brush input is drawn separately over the immutable baseline.
        if (immediate_height && !src.hover_frame_cache_transient_body && !src.hover_frame_cache_height_composite) {
            src.hover_frame_cache_valid = false;
            src.clear_color_certificate();
        }
    }
    src.last_render_path_state = GpuPaintRenderPathState::GPU;
    ++src.gpu_render_count;

    const bool use_domain_state_buffer = !persistent_hierarchy_preview &&
        has_domain_render_state(src, domain_cell_state_texture_override);
    const GLuint facet_state_texture = src.facet_state_tbo_texture;
    const GLuint domain_cell_state_texture = domain_cell_state_texture_override != 0 ? domain_cell_state_texture_override : src.domain_cell_state_tbo_texture;
    const bool used_preview_state_texture = !persistent_hierarchy_preview &&
        domain_cell_state_texture_override != 0;
    // Large committed meshes spend most of their cold-frame time in repeated
    // hierarchy AA taps (one center lookup plus up to four neighbors per
    // fragment). The center lookup remains exact; for an idle, camera-driven
    // cold frame we disable only this display smoothing and let the verified
    // FBO cache preserves the result once the view settles. Pending is drawn
    // separately: recursive committed capture suppresses its records, but must
    // use the same actual AA mode as the outer baseline cache signature. This
    // includes accepted successor input during the previous stroke's handoff.
    const bool display_aa_enabled = gpu_paint_committed_display_aa_enabled(
        sparse_preview, sparse_preview_display_aa_enabled,
        src.lightweight_overlay, src.source_facet_count, diagnostic_stroke_id,
        inherited_overlay, immediate_height, show_wireframe);
    const bool cow_sparse_override_draw =
        persistent_hierarchy_preview && hierarchy_view.cow_override &&
        src.lightweight_overlay;
    const bool cow_parent_enabled = persistent_hierarchy_preview &&
        hierarchy_view.cow_parent_override_tbo != 0u;
    auto* const archive_cache = cow_parent_enabled ? hierarchy_view.cow_parent_page_cache : nullptr;
    if (archive_cache && (!archive_cache->archive ||
        archive_cache->archive->source_root_count != src.source_facet_count ||
        archive_cache->archive->roots.size() != hierarchy_view.cow_parent_root_override_count))
        return false;
    const bool canonical_archive_parent = archive_cache &&
        archive_cache->archive &&
        archive_cache->archive->canonical_source != nullptr;
    const bool cow_parent_sparse_override_draw =
        cow_sparse_override_draw && cow_parent_enabled;
    const uint64_t cow_sparse_vertex_count_u64 =
        cow_sparse_override_draw ?
            static_cast<uint64_t>(hierarchy_view.cow_root_override_count) * 3u :
            0u;
    const uint64_t cow_parent_sparse_vertex_count_u64 =
        cow_parent_sparse_override_draw ?
            static_cast<uint64_t>(
                hierarchy_view.cow_parent_root_override_count) * 3u :
            0u;
    if (cow_sparse_vertex_count_u64 >
            static_cast<uint64_t>(std::numeric_limits<GLsizei>::max()) ||
        cow_parent_sparse_vertex_count_u64 >
            static_cast<uint64_t>(std::numeric_limits<GLsizei>::max()))
        return false;
    const GLsizei cow_sparse_vertex_count =
        static_cast<GLsizei>(cow_sparse_vertex_count_u64);
    const GLsizei cow_parent_sparse_vertex_count =
        static_cast<GLsizei>(cow_parent_sparse_vertex_count_u64);
    const bool cow_sparse_geometry_present =
        cow_sparse_vertex_count != 0 || cow_parent_sparse_vertex_count != 0;
    const bool scene_archive_only_roots =
        src.scene_archive_only_roots && canonical_archive_parent &&
        hierarchy_view.publication_verified &&
        hierarchy_view.cow_root_override_count == 0u &&
        src.paged_store_residency &&
        committed_frame_cache_owner(src, hierarchy_view) ==
            src.paged_store_residency.get() &&
        archive_cache->archive->canonical_source->matches_archive(
            *archive_cache->archive) &&
        archive_cache->archive->canonical_source->has_compatibility_receipt() &&
        archive_cache->archive->canonical_source->receipt().identity() ==
            src.paged_store_residency->identity() &&
        src.paged_store_residency->receipt() &&
        src.paged_store_residency->receipt()->snapshot().default_state ==
            SurfacePaintState::Unpainted;
    // An archive-only scene has no separate active-root table. Losing its
    // exact parent must reject the complete draw, never display just the
    // unpainted source surface as if it were the committed color value.
    if (src.scene_archive_only_roots && !scene_archive_only_roots)
        return false;
    const auto* frozen_frame_owner = committed_frame_baseline ?
        committed_frame_baseline->page_owner.get() : nullptr;
    if (frozen_frame_owner && committed_frame_cache_owner(src,
            frozen_frame_owner->view(), false, frozen_frame_owner) != frozen_frame_owner)
        return false; // Revoked/stale lease cannot qualify a complete image.
    const auto* drawn_page_owner = committed_baseline_only && frozen_frame_owner ?
        frozen_frame_owner : src.paged_store_residency.get();
    const auto page_baseline = drawn_page_owner ?
        drawn_page_owner->staged_page_baseline() : GpuPaintCanonicalPageBaseline {};
    const bool page_native_committed_archive = canonical_archive_parent &&
        page_baseline.valid() && page_baseline.page_authority &&
        page_baseline.default_state == SurfacePaintState::Unpainted &&
        page_baseline.archive == archive_cache->archive &&
        page_baseline.root_count == src.source_facet_count &&
        page_baseline.semantic_identity.visible_hash ==
            hierarchy_view.logical_hash &&
        page_baseline.revision.commit_revision ==
            hierarchy_view.working_revision &&
        drawn_page_owner->matches(
            page_baseline.revision, page_baseline.semantic_identity);
    const bool complete_committed_archive = canonical_archive_parent &&
        page_baseline.valid() &&
        page_baseline.default_state == SurfacePaintState::Unpainted &&
        page_baseline.archive == archive_cache->archive &&
        page_baseline.root_count == src.source_facet_count &&
        page_baseline.semantic_identity.visible_hash ==
            hierarchy_view.logical_hash &&
        page_baseline.revision.commit_revision ==
            hierarchy_view.working_revision &&
        drawn_page_owner->matches(
            page_baseline.revision, page_baseline.semantic_identity);
    const bool immutable_committed_handoff =
        persistent_hierarchy_preview &&
        hierarchy_working_view_override != nullptr &&
        hierarchy_override_is_committed_handoff;
    const bool live_hierarchy_working_preview =
        persistent_hierarchy_preview &&
        hierarchy_working_view_override != nullptr &&
        !immutable_committed_handoff;
    const bool gap_preview_requested = src.gap_preview_active && src.gap_preview_count != 0u;
    // Prove the actual drawn TBO allocation and its identity domain first.
    // A first Store-origin residency has no staged Page request; its derived
    // Page receipt still authenticates the exact input used by Gap analysis.
    const auto* gap_draw_owner = gap_preview_requested ?
        committed_frame_cache_owner(src, hierarchy_view) : nullptr;
    const auto gap_store_page = gap_draw_owner ? gap_draw_owner->page_baseline() :
        GpuPaintCanonicalPageBaseline{};
    const auto gap_current_owner = gap_draw_owner ? gap_draw_owner->canonical_store_owner() : nullptr;
    const auto gap_current_page = gap_current_owner ? gap_current_owner->current_page_baseline() :
        GpuPaintCanonicalPageBaseline{};
    const bool gap_store_archive = canonical_archive_parent && gap_draw_owner &&
        gap_draw_owner == drawn_page_owner &&
        exact_store_archive_base_matches(*archive_cache->archive, gap_draw_owner) &&
        gap_current_owner && !gap_current_owner->page_authority_circuit_broken() &&
        gap_store_page.valid() && gap_current_page.valid() &&
        gap_store_page.archive == archive_cache->archive &&
        gap_store_page.root_count == src.source_facet_count &&
        gap_store_page.default_state == SurfacePaintState::Unpainted &&
        gap_store_page.revision == gap_draw_owner->revision() &&
        gap_store_page.revision.commit_revision == hierarchy_view.working_revision &&
        gap_store_page.receipt == gap_current_page.receipt &&
        gap_store_page.archive == gap_current_page.archive &&
        gap_store_page.canonical_source == gap_current_page.canonical_source &&
        gap_store_page.revision == gap_current_page.revision &&
        gap_store_page.semantic_identity == gap_current_page.semantic_identity &&
        gap_store_page.root_count == gap_current_page.root_count &&
        gap_store_page.default_state == gap_current_page.default_state &&
        gap_store_page.page_authority == gap_current_page.page_authority;
    const bool gap_preview_canonical = gap_preview_requested &&
        (complete_committed_archive || gap_store_archive) &&
        src.lightweight_overlay && !committed_baseline_only && !inherited_overlay &&
        !immediate_pending && !immediate_height && !live_hierarchy_working_preview &&
        hierarchy_view.cow_root_override_count == 0u &&
        !src.hierarchy_lookup_fault_latched &&
        !persistent_hierarchy_lod_heatmap_requested() && !persistent_hierarchy_error_color_requested();
    GapPaintPreviewBinding gap_binding(shader, src, !gap_preview_canonical);
    const bool gap_preview_single_pass = gap_preview_canonical && gap_binding.bound();
    if (gap_preview_requested && !gap_preview_single_pass) {
        if (!src.gap_preview_rejected) PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_gap_preview_draw result=rejected"
                << " mesh_idx=" << src.mesh_idx << " generation=" << src.gap_preview_generation
                << " count=" << src.gap_preview_count
                << " reason=" << (gap_preview_canonical ? "texture_binding" : "canonical_idle_page_required")
                << " authority_mutated=0 legacy_selector_submitted=0";
        });
        src.gap_preview_rejected = true;
    }
    const bool committed_active_root_sparse_draw =
        !gap_preview_single_pass && persistent_hierarchy_preview && src.lightweight_overlay &&
        (src.committed_active_roots_ready || scene_archive_only_roots) &&
        !page_native_committed_archive &&
        // A Page-native successor may be published before the deferred CPU
        // Store projection refreshes this old root table. It must not make the
        // new implicit-default archive look like an additional flat baseline.
        (!src.paged_store_residency || !src.committed_active_roots_ready ||
         src.committed_active_root_commit_revision ==
             src.paged_store_residency->revision().commit_revision) &&
        // A complete value has an indexed default body as well as the sparse
        // painted roots. Both passes evaluate pending input, including erase.
        // Inherited values have no such default body: keep their full overlay
        // so a queued operation can also reach previously unpainted facets.
        !((immediate_height || immediate_pending) && inherited_overlay) &&
        src.committed_active_root_count <= src.source_facet_count &&
        (src.committed_active_root_count == 0u ||
         src.committed_active_root_tbo_texture != 0u) &&
        !show_wireframe &&
        !persistent_hierarchy_lod_heatmap_requested() &&
        !persistent_hierarchy_error_color_requested();
    // A complete hierarchy owns the whole opaque source surface. Establish its
    // visibility once with the source mesh, then resolve every material at that
    // same depth. Painted roots must not move/write surface depth: slope-based
    // polygon offset can put another source facet in front of a pending erase,
    // and caching that depth preserves the old label until the cache is retired.
    // Inherited overlays still need their separate legacy surface contract.
    // Pending display completeness is a semantic requirement, not a large-FBO
    // policy. Small Page-native meshes keep the same exact composition without
    // allocating a framebuffer: establish source geometry depth in this frame,
    // resolve the canonical archive/working baseline at GL_EQUAL, then draw all
    // accepted Pending source facets last. Large meshes retain the cached-FBO
    // backend below.
    const bool direct_pending_candidate = src.lightweight_overlay &&
        canonical_archive_parent && immediate_pending &&
        src.pending_input_covers_working && pending_reachable_data_ready &&
        src.pending_reachable_texture != 0u &&
        !src.pending_input_upload_failed && !inherited_overlay &&
        !show_wireframe && !immediate_height;
    bool source_surface_depth =
        (gap_preview_single_pass || committed_active_root_sparse_draw ||
         page_native_committed_archive || complete_committed_archive) &&
        !inherited_overlay;
    const uint64_t committed_active_root_vertex_count_u64 =
        committed_active_root_sparse_draw ?
            static_cast<uint64_t>(src.committed_active_root_count) * 3u : 0u;
    if (committed_active_root_vertex_count_u64 >
        static_cast<uint64_t>(std::numeric_limits<GLsizei>::max()))
        return false;
    const GLsizei committed_active_root_vertex_count =
        static_cast<GLsizei>(committed_active_root_vertex_count_u64);
    const int hierarchy_base_page_capacity =
        persistent_hierarchy_preview ?
            static_cast<int>(cow_sparse_override_draw ?
                hierarchy_view.cow_base_page_capacity :
                hierarchy_view.page_capacity) :
            0;
    auto draw_start = render_start;
    auto draw_end = render_start;
    const bool large_overlay_budgeted = is_large_lightweight_overlay(src)
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
        || PageHoverTest::native_parent_page_cache_test_enabled()
#endif
        ;
    // HeightRange keeps its accepted analytic preview for the lifetime of the
    // stroke. Once pointer input is sealed, the last composite is a complete
    // display result even while Page-native continuation/checkpoint work stays
    // private. Restore it before committed-baseline capture can stream the same
    // archive pages again. The context/input signature rejects camera, guide,
    // viewport, palette, or preview changes and falls through to one full draw.
    if (!src.gap_preview_active && sealed_height_drain && !committed_baseline_only && immediate_height &&
        !immediate_pending && live_hierarchy_working_preview &&
        large_overlay_budgeted && source_surface_depth && !show_wireframe &&
        src.canonical_frame_cache_scope_isolated) {
        std::array<GLint, 4> drain_viewport = {0, 0, 0, 0};
        GLint drain_framebuffer = 0;
        GLint drain_samples = 0;
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_VIEWPORT, drain_viewport.data());
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drain_framebuffer);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_SAMPLES, &drain_samples);
        uint64_t drain_context_signature = 0u;
        uint64_t drain_signature = hover_frame_cache_signature(
            src, palette, trafo_matrix, view_matrix, projection_matrix,
            clipping_plane, show_wireframe, render_backend, display_aa_enabled,
            0u, GpuPaintPersistentHierarchyGlView(), drain_viewport,
            drain_framebuffer, drain_samples, nullptr, nullptr,
            &drain_context_signature, background_signature);
        hover_frame_cache_hash_value(drain_signature, src.pending_input_revision);
        hover_frame_cache_hash_value(drain_signature, true);
        hover_frame_cache_hash_value(
            drain_signature, height_paint_preview->stroke_id);
        hover_frame_cache_hash_value(
            drain_signature, height_paint_preview->revision);
        hover_frame_cache_hash_value(
            drain_signature, height_paint_preview->target_state);
        hover_frame_cache_hash_bytes(drain_signature,
            height_paint_preview->z_row.data(), 3 * sizeof(float));

        const auto& receipt = src.hover_frame_cache_adoption_receipt;
        const bool cache_matches = src.hover_frame_cache_valid &&
            src.hover_frame_cache_height_composite &&
            !src.hover_frame_cache_legacy_baseline &&
            !src.hover_frame_cache_transient_body &&
            src.hover_frame_cache_source_surface_depth &&
            receipt.captured_height_composite &&
            receipt.height_stroke_id == diagnostic_stroke_id &&
            receipt.height_stroke_id == height_paint_preview->stroke_id &&
            receipt.height_revision == height_paint_preview->revision &&
            receipt.capture_context_signature == drain_context_signature &&
            src.hover_frame_cache_signature == drain_signature &&
            src.hover_frame_cache_width == drain_viewport[2] &&
            src.hover_frame_cache_height == drain_viewport[3] &&
            src.hover_frame_cache_samples == drain_samples &&
            ::glIsFramebuffer(src.hover_frame_cache_fbo) == GL_TRUE &&
            ::glIsRenderbuffer(
                src.hover_frame_cache_color_renderbuffer) == GL_TRUE &&
            ::glIsRenderbuffer(
                src.hover_frame_cache_depth_stencil_renderbuffer) == GL_TRUE;
        const auto restore_started = std::chrono::steady_clock::now();
        const bool restored = cache_matches && blit_hover_frame_cache(
            src, drain_viewport, drain_framebuffer, false);
        if (restored) ++src.hover_frame_cache_hit_count;
        else ++src.hover_frame_cache_miss_count;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_sealed_height_drain_render"
                << " mesh_idx=" << src.mesh_idx
                << " stroke_id=" << diagnostic_stroke_id
                << " result=" << (restored ? "cached_composite" : "cache_miss")
                << " context_matches="
                << PaintProfiling::bool_flag(
                    receipt.capture_context_signature ==
                    drain_context_signature)
                << " input_matches="
                << PaintProfiling::bool_flag(
                    src.hover_frame_cache_signature == drain_signature)
                << " page_prepare_us=0 archive_page_upload_bytes=0"
                << " hierarchy_draw_calls=0 paged_store_render_paused="
                << PaintProfiling::bool_flag(restored)
                << " restore_us=" << elapsed_us_since(restore_started)
                << " authority_mutated=0";
        });
        if (restored) return true;
    }
    const bool configured_live_hierarchy_paint_only =
        kHideLargeModelBodyDuringLiveHierarchyStroke && !immediate_height && !immediate_pending &&
        large_overlay_budgeted && live_hierarchy_working_preview &&
        cow_sparse_override_draw &&
        // An Inherited overlay cannot omit the committed layer unless the
        // composed legacy+committed framebuffer was actually restored below.
        // On a rare cache miss, draw the complete working hierarchy over the
        // baseline already supplied by the caller for correctness; normal
        // drag frames still take the cached sparse-COW path.
        !inherited_overlay;
    GpuPaintPersistentHierarchyGlView stable_cache_hierarchy_view = hierarchy_view;
    bool stable_cache_uses_draw_view = !live_hierarchy_working_preview;
    if (live_hierarchy_working_preview)
        stable_cache_hierarchy_view = gpu_paint_mesh_hierarchy_view(src);
    // A stroke owns its baseline until cleanup, even after the current Page
    // advances. Keep both the view and the logical cache key on that owner;
    // Pending/working layers still draw over it, never disappear behind it.
    const auto* frame_baseline = committed_frame_baseline;
    if (frozen_frame_owner) {
        stable_cache_hierarchy_view = frozen_frame_owner->view();
        stable_cache_uses_draw_view = committed_baseline_only;
    } else {
        if (frame_baseline && (frame_baseline->revision.mesh_revision != src.mesh_revision ||
            frame_baseline->revision.domain_revision != src.domain_revision ||
            frame_baseline->revision.commit_revision != src.committed_active_root_commit_revision ||
            frame_baseline->identity.identity_version != kSurfacePaintSparseStructuralHashVersion ||
            frame_baseline->identity.structure_hash == 0u ||
            frame_baseline->identity.visible_hash != src.committed_active_root_logical_hash))
            frame_baseline = nullptr;
        if (frame_baseline && frame_baseline->view.resident &&
            frame_baseline->view.publication_verified &&
            frame_baseline->view.logical_hash == frame_baseline->identity.visible_hash) {
            stable_cache_hierarchy_view = frame_baseline->view;
            stable_cache_uses_draw_view = false;
        }
    }
    const auto* const logical_cache_owner = committed_frame_cache_owner(
        src, stable_cache_hierarchy_view,
        !frozen_frame_owner && immutable_committed_handoff && hierarchy_handoff_matches_paged_store,
        frozen_frame_owner);
    const auto cache_page_baseline = logical_cache_owner ?
        logical_cache_owner->staged_page_baseline() : GpuPaintCanonicalPageBaseline {};
    // A published compatibility Store may describe this same revision using
    // a different identity domain. Its CPU-only frame record must not veto or
    // re-key an independently verified Page allocation. Keep inherited and
    // frozen baselines on their existing exact composition paths.
    const bool cpu_only_baseline_ignored = frame_baseline && !frozen_frame_owner &&
        !frame_baseline->page_owner && !frame_baseline->view.resident && !inherited_overlay &&
        logical_cache_owner == src.paged_store_residency.get() &&
        cache_page_baseline.valid() && cache_page_baseline.page_authority &&
        cache_page_baseline.default_state == SurfacePaintState::Unpainted &&
        logical_cache_owner->matches(cache_page_baseline.revision, cache_page_baseline.semantic_identity);
    if (cpu_only_baseline_ignored)
        frame_baseline = nullptr;
    const char* committed_baseline_cache_identity_domain = frame_baseline && !frame_baseline->page_owner ?
        "store_compatibility" : (cache_page_baseline.valid() ? "page_semantic_v2" :
            (logical_cache_owner || frame_baseline ? "store_compatibility" : "none"));
    const bool predecessor_display = !committed_baseline_only && frozen_frame_owner &&
        frozen_frame_owner != src.paged_store_residency.get();
    const bool stable_cache_committed_hierarchy_ready =
        !persistent_hierarchy_preview ||
        (stable_cache_hierarchy_view.resident &&
         stable_cache_hierarchy_view.publication_verified &&
         stable_cache_hierarchy_view.root_count == src.source_facet_count &&
         stable_cache_hierarchy_view.root_tbo != 0u &&
         stable_cache_hierarchy_view.child_block_tbo != 0u &&
         stable_cache_hierarchy_view.pool_slot_tbo != 0u &&
         (frozen_frame_owner || !frame_baseline ||
          stable_cache_hierarchy_view.logical_hash == frame_baseline->identity.visible_hash));
    // A selector-only fallback can lag the authoritative Store (especially
    // after a direct handoff retires the standalone committed GPU mirror).
    // Restoring that image must never suppress cumulative committed roots.
    // Without a verified complete baseline cache, resolve the working view's
    // immutable base + parent + current roots below, even during a live drag.
    // The initial empty hierarchy is already a verified complete baseline;
    // it needs neither a paged Store allocation nor a full root directory.
    const auto& initial_qualification = src.persistent_hierarchy.renderer_qualification;
    const bool initial_baseline = stable_cache_committed_hierarchy_ready &&
        !stable_cache_hierarchy_view.cow_override &&
        stable_cache_hierarchy_view.implicit_default_roots &&
        src.committed_active_roots_ready && src.committed_active_root_count == 0u &&
        initial_qualification.valid &&
        initial_qualification.mesh_revision == src.mesh_revision &&
        initial_qualification.domain_revision == src.domain_revision &&
        initial_qualification.commit_revision == src.committed_active_root_commit_revision &&
        initial_qualification.logical_hash == src.committed_active_root_logical_hash &&
        stable_cache_hierarchy_view.logical_hash == src.committed_active_root_logical_hash;
    const bool canonical_baseline_cache = !src.gap_preview_active && src.canonical_frame_cache_scope_isolated &&
        src.lightweight_overlay && (logical_cache_owner || frame_baseline || initial_baseline) &&
        (large_overlay_budgeted || (logical_cache_owner &&
            committed_frame_cache_node_count(*logical_cache_owner) >= kLargeOverlayFrameBudgetSourceFacetThreshold) ||
            (frame_baseline && frame_baseline->identity.explicit_node_count >= kLargeOverlayFrameBudgetSourceFacetThreshold)) &&
        !inherited_overlay && !show_wireframe && !immediate_height;
    // The FBO threshold selects an implementation, never preview semantics.
    // Use direct composition only when the verified cached backend is not
    // selected, so large meshes keep their color/depth reuse unchanged.
    const bool direct_pending_baseline = direct_pending_candidate &&
        !canonical_baseline_cache;
    // A canonical color cache is only exact for later Pending replacement when
    // its depth represents the original source surface. Page-native baselines
    // do not materialize committed_active_roots, so that flag cannot be used as
    // the depth-owner proof. The independently verified hierarchy tuple is the
    // authority here; an old polygon-offset cache will fail the depth-role
    // comparison and be rebuilt once.
    const bool canonical_source_surface = canonical_baseline_cache &&
        stable_cache_committed_hierarchy_ready;
    source_surface_depth = source_surface_depth || direct_pending_baseline ||
        canonical_source_surface;
    // A brush stroke changes only the working/Pending overlay. The exact
    // imported legacy body and committed Store remain an immutable cache
    // baseline even though Pending marks height_preview_active as transient.
    const bool inherited_brush_cache_context = inherited_overlay &&
        (immediate_pending || live_hierarchy_working_preview) &&
        !immediate_height && indexed_body_guides != nullptr &&
        !indexed_body_guides->height_hover_active;
    // With no alternate baseline/working view or pending input, this draw is
    // already the committed value. Capture its completed framebuffer directly;
    // recursively capturing first would stream the same Page archive twice.
    // Alternate/frozen baselines still require their independent exact draw.
    const bool committed_draw_captures_itself =
        canonical_baseline_cache && !hierarchy_working_view_override &&
        stable_cache_uses_draw_view && !immediate_pending && !immediate_height &&
        !live_hierarchy_working_preview;
    const bool stable_frame_cache_context = !src.gap_preview_active && (stable_cache_committed_hierarchy_ready || frame_baseline) &&
        (canonical_baseline_cache ||
         ((!src.height_preview_active || inherited_brush_cache_context) &&
          large_overlay_budgeted));
    const bool live_frame_cache_reuse_requested =
        stable_frame_cache_context && live_hierarchy_working_preview &&
        cow_sparse_override_draw;

    // The first accepted brush samples may precede the working publication.
    // Restore the imported composed frame for Pending alone as well, or the
    // caller would skip the legacy baseline before this renderer restores it.
    const bool pending_frame_cache_reuse_requested =
        (canonical_baseline_cache || inherited_brush_cache_context) &&
        immediate_pending;
    const bool hover_frame_cache_eligible = stable_frame_cache_context &&
        !immediate_pending && !immediate_height &&
        (cursor_hover_motion_preview || inherited_overlay || canonical_baseline_cache) &&
        !live_hierarchy_working_preview;
    // The exact-cache miss normally recurses into a full Page capture before
    // reaching the draw below. For an admitted navigation preview, bypass
    // that cold capture as well; otherwise the UI still blocks for seconds.
    const char* compact_preview_setting =
        std::getenv("CREALITY_GPU_PAINT_COMPACT_DISPLAY");
    const char* root_preview_setting =
        std::getenv("CREALITY_GPU_PAINT_ROOT_DISPLAY");
    const char* indexed_preview_setting =
        std::getenv("CREALITY_GPU_PAINT_INDEXED_BODY");
    // Store projections list explicit roots, but an exact canonical source
    // receipt still proves all unlisted facets have the default state.
    const bool exact_store_archive_base = canonical_archive_parent &&
        exact_store_archive_base_matches(*archive_cache->archive, logical_cache_owner);
    const bool exact_page_archive_base = page_native_committed_archive &&
        logical_cache_owner == drawn_page_owner;
    const bool verified_default_archive_base =
        (hierarchy_view.implicit_default_roots || exact_store_archive_base ||
         exact_page_archive_base) &&
        ((logical_cache_owner && logical_cache_owner->receipt()) ?
            committed_frame_cache_default_state(*logical_cache_owner) :
            (frame_baseline ? frame_baseline->default_state :
             SurfacePaintState::Unpainted)) == SurfacePaintState::Unpainted;
    const bool archive_display_base_candidate =
        verified_default_archive_base &&
        (exact_store_archive_base || exact_page_archive_base ||
         (hierarchy_view.implicit_default_roots &&
          !committed_active_root_sparse_draw));
    const auto preview_candidate = src.root_display_projection;
    const bool matching_preview_candidate = preview_candidate &&
        archive_cache && preview_candidate->archive == archive_cache->archive &&
        preview_candidate->publication_serial == hierarchy_view.publication_serial &&
        preview_candidate->working_revision == hierarchy_view.working_revision &&
        preview_candidate->logical_hash == hierarchy_view.logical_hash;
    GLShaderProgram* preview_body_shader =
        allow_cold_navigation_preview &&
        src.source_facet_count >= 1000000u && canonical_baseline_cache ?
            wxGetApp().get_shader("gpu_paint_source_body") : nullptr;
    const bool cold_navigation_preview_candidate =
        allow_cold_navigation_preview &&
        src.source_facet_count >= 1000000u && canonical_baseline_cache &&
        stable_cache_committed_hierarchy_ready &&
        canonical_archive_parent && archive_cache->archive &&
        archive_cache->archive->source_root_count == src.source_facet_count &&
        ((logical_cache_owner && logical_cache_owner->receipt()) ?
            committed_frame_cache_default_state(*logical_cache_owner) :
            (frame_baseline ? frame_baseline->default_state :
             SurfacePaintState::Unpainted)) ==
            SurfacePaintState::Unpainted &&
        cow_sparse_override_draw &&
        cow_parent_sparse_vertex_count != 0 &&
        hierarchy_view.publication_verified &&
        hierarchy_view.cow_root_override_count == 0u &&
        archive_display_base_candidate &&
        !src.hierarchy_lookup_fault_latched &&
        !committed_baseline_only && diagnostic_stroke_id == 0u &&
        !sealed_height_drain && !live_hierarchy_working_preview &&
        !immediate_pending && !immediate_height &&
        !src.height_preview_active && src.pending_input_words.empty() &&
        !inherited_overlay && !show_wireframe &&
        indexed_body_guides &&
        !indexed_body_guides->height_hover_active &&
        src.source_position_buffer != 0u &&
        src.source_facet_index_buffer != 0u &&
        src.source_facet_normal_tbo_texture != 0u &&
        preview_body_shader && preview_body_shader->get_id() != 0u &&
        preview_body_shader->get_attrib_location("v_position") >= 0 &&
        preview_body_shader->get_uniform_location(
            "gpu_paint_source_facet_normal_buffer") >= 0 &&
        (compact_preview_setting == nullptr ||
         std::strcmp(compact_preview_setting, "0") != 0) &&
        (root_preview_setting == nullptr ||
         std::strcmp(root_preview_setting, "0") != 0) &&
        (indexed_preview_setting == nullptr ||
         std::strcmp(indexed_preview_setting, "0") != 0) &&
        std::all_of(palette.begin(), palette.end(),
            [](const ColorRGBA& color) { return !color.is_transparent(); }) &&
        (!matching_preview_candidate ||
         (preview_candidate->compact_requested &&
          !preview_candidate->failed.load(std::memory_order_acquire) &&
          (!preview_candidate->ready.load(std::memory_order_acquire) ||
           (!preview_candidate->compact_build_failed &&
            preview_candidate->max_material < palette.size()))));
    std::array<GLint, 4> hover_cache_viewport = { 0, 0, 0, 0 };
    GLint hover_cache_draw_framebuffer = 0;
    GLint hover_cache_samples = 0;
    uint64_t hover_cache_signature = 0u;
    uint64_t hover_cache_context_signature = 0u;
    bool stable_frame_cache_restored = false;
    PendingSourceDepthRegion pending_depth_region;
    PendingRepaintRanges repaint_ranges;
    bool pending_color_reused = false, pending_color_cache_eligible = false;
    const char* pending_color_reason = "not_eligible";
    size_t pending_repaint_first = 0u;
    uint64_t pending_repaint_prepare_us = 0u;
    if (!committed_baseline_only && (!immediate_pending || !src.pending_input_covers_working))
        src.pending_color_cache.valid = false;
    // The imported legacy cache has exact committed colors but its polygon-
    // offset depth is not a source-surface proof. For a complete live brush
    // input, keep those colors, rebuild current source geometry depth, then
    // replace only Pending source facets at equal depth. This makes accepted
    // input visible while the working Page publication is still busy.
    const bool inherited_pending_depth_candidate =
        inherited_brush_cache_context &&
        src.canonical_frame_cache_scope_isolated &&
        ::glIsEnabled(GL_SCISSOR_TEST) == GL_FALSE &&
        immediate_pending &&
        src.pending_input_covers_working && pending_reachable_data_ready &&
        src.pending_reachable_texture != 0u &&
        !src.pending_input_upload_failed && !show_wireframe &&
        src.source_position_buffer != 0u &&
        src.source_facet_index_buffer != 0u && src.index_count > 0 &&
        shader->get_uniform_location("gpu_paint_indexed_source_depth") >= 0 &&
        shader->get_uniform_location("gpu_paint_source_depth_only") >= 0;
    bool restore_stable_cache_depth = !source_surface_depth ||
        !(live_frame_cache_reuse_requested || pending_frame_cache_reuse_requested);
    uint64_t stable_frame_cache_restore_us = 0u;
    bool stable_frame_cache_matches = false;
    const char* stable_frame_cache_match_reason = "context_unavailable";
    uint64_t stable_frame_cache_initial_signature = 0u;
    const char* stable_frame_cache_initial_reason = "context_unavailable";
    bool stable_frame_cache_recapture_attempted = false;
    // Logical revision/hash identifies the current Store value, but it does
    // not prove that a cached framebuffer contains every archive root.
    // Keep this evidence check shared by stable and height-composite caches.
    // During a live stroke the FBO is keyed by the immutable stroke-start
    // owner. The working view may already expose a successor archive, so its
    // revision/root list is not evidence for the predecessor pixels.
    const GpuPaintWorkingPageCache* archive_evidence_cache = archive_cache;
    const char* archive_evidence_policy = "current_archive";
    std::shared_ptr<GpuPaintWorkingPageCache> frozen_archive_owner;
    if (!committed_baseline_only && frozen_frame_owner &&
        (canonical_baseline_cache || inherited_brush_cache_context)) {
        frozen_archive_owner = frozen_frame_owner->page_cache_owner();
        if (frozen_archive_owner) {
            archive_evidence_cache = frozen_archive_owner.get();
            archive_evidence_policy = "frozen_owner_archive";
        } else {
            archive_evidence_policy = "frozen_owner_archive_unavailable";
        }
    }
    const auto archive_cache_matches = [&]() {
        if (!committed_baseline_only && !frozen_frame_owner &&
            (canonical_baseline_cache || inherited_brush_cache_context) &&
            (immediate_pending || live_hierarchy_working_preview))
            return src.hover_frame_cache_archive_complete;
        if (archive_evidence_cache == nullptr)
            return src.hover_frame_cache_archive_complete &&
                src.hover_frame_cache_archive_revision == 0u &&
                src.hover_frame_cache_archive_root_count == 0u &&
                src.hover_frame_cache_archive_roots_drawn == 0u;
        if (!archive_evidence_cache->archive)
            return false;
        const uint64_t root_count = static_cast<uint64_t>(
            archive_evidence_cache->archive->roots.size());
        return src.hover_frame_cache_archive_complete &&
            src.hover_frame_cache_archive_revision ==
                archive_evidence_cache->archive->revision &&
            src.hover_frame_cache_archive_root_count == root_count &&
            src.hover_frame_cache_archive_roots_drawn == root_count;
    };
    bool cold_compact_preparation_pending = false;
    bool commit_compact_preparation_pending = false;
    if (stable_frame_cache_context) {
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_VIEWPORT, hover_cache_viewport.data());
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &hover_cache_draw_framebuffer);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_SAMPLES, &hover_cache_samples);
        hover_cache_signature = hover_frame_cache_signature(
            src, palette, trafo_matrix, view_matrix, projection_matrix,
            clipping_plane, show_wireframe, render_backend,
            display_aa_enabled,
            persistent_hierarchy_preview ? 0u : domain_cell_state_texture,
            stable_cache_hierarchy_view,
            hover_cache_viewport, hover_cache_draw_framebuffer,
            hover_cache_samples, logical_cache_owner, frame_baseline,
            &hover_cache_context_signature, background_signature);
        auto& adoption = src.hover_frame_cache_adoption_receipt;
        if (adoption.pending && !predecessor_display && canonical_baseline_cache &&
            !committed_baseline_only && !immediate_pending) {
            const auto target_matches = [&](const SurfacePaintRevision& revision,
                                            const SurfacePaintSparseStructuralIdentity& identity,
                                            SurfacePaintState default_state) {
                return revision.mesh_revision ==
                           adoption.target_revision.mesh_revision &&
                    revision.domain_revision ==
                           adoption.target_revision.domain_revision &&
                    revision.commit_revision ==
                           adoption.target_revision.commit_revision &&
                    revision.stroke_id == adoption.target_revision.stroke_id &&
                    identity == adoption.target_identity &&
                    default_state == adoption.target_default_state;
            };
            bool current_target_matches = false;
            if (frame_baseline != nullptr) {
                current_target_matches = target_matches(
                    frame_baseline->revision, frame_baseline->identity,
                    frame_baseline->default_state);
            }
            if (!current_target_matches && logical_cache_owner != nullptr && logical_cache_owner->receipt()) {
                current_target_matches = target_matches(
                    logical_cache_owner->revision(),
                    logical_cache_owner->identity(),
                    committed_frame_cache_default_state(*logical_cache_owner));
            }
            const bool context_matches =
                adoption.capture_context_signature ==
                hover_cache_context_signature;
            const bool storage_matches =
                src.hover_frame_cache_width == hover_cache_viewport[2] &&
                src.hover_frame_cache_height == hover_cache_viewport[3] &&
                src.hover_frame_cache_samples == hover_cache_samples &&
                ::glIsFramebuffer(src.hover_frame_cache_fbo) == GL_TRUE &&
                ::glIsRenderbuffer(
                    src.hover_frame_cache_color_renderbuffer) == GL_TRUE &&
                ::glIsRenderbuffer(
                    src.hover_frame_cache_depth_stencil_renderbuffer) ==
                    GL_TRUE;
            const bool role_matches = src.hover_frame_cache_valid &&
                src.hover_frame_cache_height_composite &&
                !src.hover_frame_cache_legacy_baseline &&
                !src.hover_frame_cache_transient_body &&
                src.hover_frame_cache_source_surface_depth ==
                    source_surface_depth &&
                archive_cache_matches();
            const bool adopted = current_target_matches && context_matches &&
                storage_matches && role_matches;
            const char* adoption_reason = adopted ? "adopted" :
                !current_target_matches ? "store_target_mismatch" :
                !context_matches ? "render_context_mismatch" :
                !storage_matches ? "framebuffer_storage_mismatch" :
                "cache_role_mismatch";
            const uint64_t adopted_commit_revision =
                adoption.target_revision.commit_revision;
            const uint64_t adopted_logical_hash =
                adoption.target_identity.visible_hash;
            if (adopted) {
                src.hover_frame_cache_signature = hover_cache_signature;
                src.hover_frame_cache_height_composite = false;
                src.hover_frame_cache_transient_body = false;
                src.hover_frame_cache_legacy_baseline = false;
            }
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_committed_frame_adoption"
                    << " mesh_idx=" << src.mesh_idx
                    << " stroke_id=" << adoption.height_stroke_id
                    << " result=" << (adopted ? "adopted" : "rejected")
                    << " reason=" << adoption_reason
                    << " target_commit_revision="
                    << adopted_commit_revision
                    << " target_logical_hash=" << adopted_logical_hash
                    << " context_matches="
                    << PaintProfiling::bool_flag(context_matches)
                    << " storage_matches="
                    << PaintProfiling::bool_flag(storage_matches)
                    << " role_matches="
                    << PaintProfiling::bool_flag(role_matches)
                    << " hierarchy_page_upload_bytes=0"
                    << " hierarchy_draw_calls=0 authority_mutated=0";
            });
            adoption = {};
        }
        const auto matches_baseline = [&]() {
            return src.hover_frame_cache_valid &&
            !src.hover_frame_cache_legacy_baseline &&
            !src.hover_frame_cache_transient_body &&
            !src.hover_frame_cache_height_composite &&
            gpu_paint_frame_cache_depth_role_matches(
                src.hover_frame_cache_source_surface_depth, source_surface_depth) &&
            archive_cache_matches() &&
            ::glIsFramebuffer(src.hover_frame_cache_fbo) == GL_TRUE &&
            ::glIsRenderbuffer(src.hover_frame_cache_color_renderbuffer) == GL_TRUE &&
            ::glIsRenderbuffer(
                src.hover_frame_cache_depth_stencil_renderbuffer) == GL_TRUE &&
            src.hover_frame_cache_signature == hover_cache_signature &&
            src.hover_frame_cache_width == hover_cache_viewport[2] &&
            src.hover_frame_cache_height == hover_cache_viewport[3] &&
            src.hover_frame_cache_samples == hover_cache_samples;
        };
        stable_frame_cache_matches = matches_baseline();
        const auto baseline_match_reason = [&]() -> const char* {
            if (stable_frame_cache_matches) return "matched";
            if (!src.hover_frame_cache_valid) return "invalid";
            if (src.hover_frame_cache_legacy_baseline) return "legacy_role";
            if (src.hover_frame_cache_transient_body) return "transient_body_role";
            if (src.hover_frame_cache_height_composite) return "height_composite_role";
            if (!gpu_paint_frame_cache_depth_role_matches(
                    src.hover_frame_cache_source_surface_depth, source_surface_depth))
                return "depth_role_mismatch";
            if (!archive_cache_matches()) return "archive_evidence_mismatch";
            if (::glIsFramebuffer(src.hover_frame_cache_fbo) != GL_TRUE ||
                ::glIsRenderbuffer(src.hover_frame_cache_color_renderbuffer) != GL_TRUE ||
                ::glIsRenderbuffer(src.hover_frame_cache_depth_stencil_renderbuffer) != GL_TRUE)
                return "storage_invalid";
            if (src.hover_frame_cache_signature != hover_cache_signature)
                return "signature_mismatch";
            if (src.hover_frame_cache_width != hover_cache_viewport[2] ||
                src.hover_frame_cache_height != hover_cache_viewport[3] ||
                src.hover_frame_cache_samples != hover_cache_samples)
                return "extent_or_samples_mismatch";
            return "unknown";
        };
        stable_frame_cache_match_reason = baseline_match_reason();
        stable_frame_cache_initial_signature = src.hover_frame_cache_signature;
        stable_frame_cache_initial_reason = stable_frame_cache_match_reason;
        // Both cold Pages and ordinary idle committed Pages prepare compact
        // before a miss can recurse into raw capture. The shared upload budget
        // can span several frames even when the archive is entirely resident.
        const auto* cold_body_shader = indexed_body_guides &&
            indexed_body_guides->height_hover_active ?
                wxGetApp().get_shader("gpu_paint_source_body") : nullptr;
        const bool cold_hover_supported = indexed_body_guides &&
            (!indexed_body_guides->height_hover_active ||
             (cold_body_shader && cold_body_shader->get_uniform_location(
                 "gpu_height_preview_enabled") >= 0 &&
              cold_body_shader->get_uniform_location("gpu_height_preview_z") >= 0));
        const bool cold_compact_candidate = !stable_frame_cache_matches &&
            !committed_baseline_only && !predecessor_display &&
            !hierarchy_working_view_override && !sealed_height_drain &&
            !live_hierarchy_working_preview && !immediate_pending && !immediate_height &&
            src.pending_input_words.empty() &&
            !inherited_overlay && !show_wireframe && indexed_body_guides &&
            cold_hover_supported && exact_page_archive_base &&
            archive_display_base_candidate && archive_cache &&
            (archive_cache->has_cold_page_backing() || allow_cold_navigation_preview) &&
            stable_cache_hierarchy_view.publication_serial == hierarchy_view.publication_serial &&
            stable_cache_hierarchy_view.working_revision == hierarchy_view.working_revision &&
            stable_cache_hierarchy_view.logical_hash == hierarchy_view.logical_hash &&
            compact_current_page_baseline(src, archive_cache->archive, hierarchy_view).valid();
        if (cold_compact_candidate) {
            const auto status = prepare_committed_scene_compact_display(src, palette, true);
            const auto candidate = src.root_display_projection;
            cold_compact_preparation_pending = status == GpuPaintSceneCompactStatus::Pending &&
                candidate && candidate->archive == archive_cache->archive &&
                candidate->publication_serial == hierarchy_view.publication_serial &&
                candidate->working_revision == hierarchy_view.working_revision &&
                candidate->logical_hash == hierarchy_view.logical_hash &&
                candidate->compact_requested &&
                !candidate->cancelled.load(std::memory_order_relaxed) &&
                !candidate->failed.load(std::memory_order_acquire) &&
                (!candidate->ready.load(std::memory_order_acquire) ||
                 (!candidate->compact_build_failed && candidate->max_material < palette.size()));
            if (cold_compact_preparation_pending) {
                src.hover_frame_cache_valid = false;
                src.clear_color_certificate();
                src.hover_frame_cache_archive_complete = false;
                src.hover_frame_cache_adoption_receipt = {};
                src.pending_color_cache.valid = false;
                const bool drawn = render_source_body_while_preparing(src, palette,
                    trafo_matrix, view_matrix, projection_matrix, clipping_plane,
                    *indexed_body_guides);
                if (should_log_render_frame(src, elapsed_us_since(render_start))) {
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_cold_display_wait result=provisional"
                            << " mesh_idx=" << src.mesh_idx
                            << " commit_revision=" << hierarchy_view.working_revision
                            << " logical_hash=" << hierarchy_view.logical_hash
                            << " raw_page_capture=0 raw_page_draw=0 cold_growth=0"
                            << " complete_frame_ack=0 upload_budget_us=8000"
                            << " cpu_total_us=" << elapsed_us_since(render_start);
                    });
                }
                return drawn;
            }
        }
        // Finalization releases the frozen stroke only after exact Page
        // publication, then prepares the current compact derivative on its
        // timer. A camera/input event in that interval must not synchronously
        // stream the full Page tree. Draw a provisional source surface and let
        // the existing Pending pass below draw every accepted successor record.
        // Never apply this to a frozen capture or a live working hierarchy.
        const auto commit_candidate = src.root_display_projection;
        const bool current_compact_ready = src.compact_mixed_ready &&
            src.compact_mixed_publication_serial == hierarchy_view.publication_serial &&
            src.compact_mixed_working_revision == hierarchy_view.working_revision &&
            src.compact_mixed_logical_hash == hierarchy_view.logical_hash;
        const bool pending_composition_available = !immediate_pending ||
            (src.pending_input_covers_working && !src.pending_input_upload_failed &&
             covered_surface_position_supported &&
             (!src.pending_reachable_complete ||
              (pending_reachable_data_ready && src.pending_reachable_texture != 0u)));
        const bool commit_preparation_frame = !stable_frame_cache_matches &&
            src.finalization_compact_wait && src.compact_commit_preparation &&
            !current_compact_ready &&
            !committed_baseline_only && !frozen_frame_owner && !predecessor_display &&
            !hierarchy_working_view_override && !live_hierarchy_working_preview &&
            diagnostic_stroke_id == 0u && !sealed_height_drain && !immediate_height &&
            !inherited_overlay && !show_wireframe && cold_hover_supported &&
            source_surface_depth && canonical_baseline_cache && exact_page_archive_base &&
            archive_display_base_candidate && pending_composition_available &&
            !src.hierarchy_lookup_fault_latched &&
            commit_candidate && commit_candidate->archive == archive_cache->archive &&
            commit_candidate->publication_serial == hierarchy_view.publication_serial &&
            commit_candidate->working_revision == hierarchy_view.working_revision &&
            commit_candidate->logical_hash == hierarchy_view.logical_hash &&
            commit_candidate->compact_requested &&
            !commit_candidate->cancelled.load(std::memory_order_relaxed) &&
            !commit_candidate->failed.load(std::memory_order_acquire) &&
            (!commit_candidate->ready.load(std::memory_order_acquire) ||
             (!commit_candidate->compact_build_failed &&
              commit_candidate->max_material < palette.size())) &&
            compact_current_page_baseline(src, archive_cache->archive, hierarchy_view).valid() &&
            std::all_of(palette.begin(), palette.end(),
                [](const ColorRGBA& color) { return !color.is_transparent(); });
        if (commit_preparation_frame) {
            src.hover_frame_cache_valid = false;
            src.clear_color_certificate();
            src.hover_frame_cache_archive_complete = false;
            src.hover_frame_cache_adoption_receipt = {};
            src.pending_color_cache.valid = false;
            if (!render_source_body_while_preparing(src, palette, trafo_matrix,
                    view_matrix, projection_matrix, clipping_plane, *indexed_body_guides))
                return false;
            commit_compact_preparation_pending = true;
            // Continue through the normal Pending compositor, with no Page
            // draws or exact cache capture. Its GL_EQUAL depth is the source
            // surface just established using the same invariant transform.
        }
        if (!stable_frame_cache_matches && !commit_compact_preparation_pending && canonical_baseline_cache &&
            stable_cache_committed_hierarchy_ready && !committed_baseline_only &&
            !cold_navigation_preview_candidate && !committed_draw_captures_itself) {
            // This is still the outer idle cache miss. Preserve its one-shot
            // budgeted display growth before the isolated capture recurses;
            // the inner snapshot must not allocate another working/display set.
            if (archive_cache && diagnostic_stroke_id == 0u && !sealed_height_drain &&
                !hierarchy_working_view_override && !live_hierarchy_working_preview &&
                !immediate_pending && !immediate_height && src.paged_store_residency &&
                !(src.compact_mixed_ready &&
                  src.compact_mixed_publication_serial == hierarchy_view.publication_serial &&
                  src.compact_mixed_working_revision == hierarchy_view.working_revision &&
                  src.compact_mixed_logical_hash == hierarchy_view.logical_hash) &&
                src.paged_store_residency->view().cow_parent_page_cache == archive_cache &&
                src.paged_store_residency->prepare_display_residency(
                    !cold_compact_preparation_pending)) {
                hierarchy_view = src.paged_store_residency->view();
                stable_cache_hierarchy_view = hierarchy_view;
            }
            // Capture only the actual committed Store view, with pending input
            // suppressed. A changed camera during dragging can need this too.
            stable_frame_cache_recapture_attempted = true;
            const bool baseline_drawn = render_mesh(src, palette, trafo_matrix, view_matrix,
                projection_matrix, clipping_plane, show_wireframe, render_backend,
                sparse_preview_display_aa_enabled, false, 0u, &stable_cache_hierarchy_view,
                true, diagnostic_stroke_id, false, nullptr, true, true,
                frame_baseline, false, indexed_body_guides, false, observation_binding, nullptr,
                background_signature);
            pending_binding.restore_count(src);
            stable_frame_cache_matches = baseline_drawn && matches_baseline();
            stable_frame_cache_match_reason = baseline_match_reason();
        }
        if ((hover_frame_cache_eligible || live_frame_cache_reuse_requested || pending_frame_cache_reuse_requested) &&
            stable_frame_cache_matches) {
            // Re-evaluate after a cold committed-cache capture: a previous
            // camera's upgraded depth must never qualify a fresh legacy FBO.
            if (inherited_pending_depth_candidate)
                restore_stable_cache_depth =
                    src.hover_frame_cache_inherited_source_depth;
            const auto cache_restore_started = std::chrono::steady_clock::now();
            if (source_surface_depth && canonical_baseline_cache && immediate_pending &&
                !immediate_height && covered_surface_position_supported &&
                src.pending_input_covers_working && !src.pending_input_upload_failed &&
                shader->get_uniform_location("gpu_paint_chunk_source_draw") >= 0 &&
                src.pending_draw_ranges_complete &&
                src.pending_draw_first.size() == src.pending_draw_count.size()) {
                const uint64_t prepare_started = PaintProfiling::timestamp_us();
                pending_color_cache_eligible = shader->get_uniform_location("gpu_pending_paint_first") >= 0;
                auto& color_cache = src.pending_color_cache;
                if (color_cache.reachable_source_draw != src.pending_reachable_complete)
                    color_cache.valid = false;
                pending_color_reason = !pending_color_cache_eligible ? "shader_contract_missing" :
                    !color_cache.valid ? "cold" : "signature_changed";
                if (pending_color_cache_eligible && color_cache.valid && color_cache.signature == hover_cache_signature) {
                    const size_t first = gpu_paint_pending_repaint_begin(color_cache.input_words, src.pending_input_words);
                    pending_color_reason = "input_changed";
                    if (first != std::numeric_limits<size_t>::max()) {
                        pending_color_reason = "candidate_failed";
                        if (pending_repaint_ranges(src, first, repaint_ranges)) {
                            pending_color_reason = "transfer_failed";
                            if (transfer_pending_color_cache(color_cache, hover_cache_viewport,
                                    hover_cache_draw_framebuffer, hover_cache_samples, false)) {
                                pending_color_reused = true;
                                pending_repaint_first = first;
                                pending_color_reason = first == src.pending_input_words.size()/kGpuPaintPendingRecordTexels ? "unchanged" : "append";
                            }
                        }
                    }
                }
                // Only color has been restored so far. On a prefix/transfer miss,
                // the canonical path can still preserve this frame's scene depth.
                pending_depth_region = pending_source_depth_region(src,
                    view_matrix.matrix() * trafo_matrix.matrix(), projection_matrix.matrix(),
                    hover_cache_viewport, hover_cache_signature,
                    pending_color_reused ? repaint_ranges.corners : src.pending_group_local_corners,
                    pending_color_reused ? repaint_ranges.first.empty() : src.pending_draw_first.empty());
                pending_repaint_prepare_us = PaintProfiling::timestamp_us() - prepare_started;
            }
            stable_frame_cache_restored = blit_hover_frame_cache(src, hover_cache_viewport,
                hover_cache_draw_framebuffer, false, restore_stable_cache_depth,
                pending_depth_region.valid ? &pending_depth_region.rect : nullptr, !pending_color_reused);
            // Freeze the consumed image before idle prewarm replaces its candidate.
            if (observation && stable_frame_cache_restored && hover_frame_cache_eligible &&
                !pending_color_reused && !inherited_overlay && observation_binding && observation_binding->valid()) {
                observation->operation=GpuPaintRenderOperation::CheckedCacheRestore;
                observation->complete_value=!predecessor_display;
                observation->depth_restored=restore_stable_cache_depth;
                const auto* stored=src.color_certificate();
                if (stored && !predecessor_display && !src.hierarchy_lookup_fault_latched &&
                    src.hover_frame_cache_valid && stored->available && stored->producer.available &&
                    stored->producer.binding.same_value(*observation_binding) &&
                    stored->capture_count==src.hover_frame_cache_capture_count &&
                    stored->signature==src.hover_frame_cache_signature &&
                    stored->capture_context==hover_cache_context_signature &&
                    stored->storage_fbo==src.hover_frame_cache_fbo &&
                    stored->storage_color_renderbuffer==src.hover_frame_cache_color_renderbuffer &&
                    stored->storage_depth_renderbuffer==src.hover_frame_cache_depth_stencil_renderbuffer &&
                    stored->width==src.hover_frame_cache_width && stored->height==src.hover_frame_cache_height &&
                    stored->samples==src.hover_frame_cache_samples) {
                    observation->cache=*stored; observation->producer=stored->producer;
                    observation->producer_inherited=true;
                }
            }
            if (!stable_frame_cache_restored) {
                pending_color_reused = false;
                pending_repaint_first = 0u;
                pending_color_reason = "baseline_transfer_failed";
                src.pending_color_cache.valid = false;
            }
            shader->set_uniform("gpu_pending_paint_first", int(pending_repaint_first));
            stable_frame_cache_restore_us = elapsed_us_since(cache_restore_started);
            stable_frame_cache_matches = stable_frame_cache_restored;
            if (stable_frame_cache_restored) ++src.hover_frame_cache_hit_count;
            if (hover_frame_cache_eligible && stable_frame_cache_restored) {
                // A cache hit skips the cold mesh draw. Use these otherwise
                // cheap idle frames to prepare the next exact compact display,
                // so camera motion need not drive every upload batch through
                // the expensive Page fallback.
                const char* root_display_setting =
                    std::getenv("CREALITY_GPU_PAINT_ROOT_DISPLAY");
                const bool prewarm_compact_display =
                    (root_display_setting == nullptr ||
                     std::strcmp(root_display_setting, "0") != 0) &&
                    !committed_baseline_only && diagnostic_stroke_id == 0u &&
                    canonical_baseline_cache && canonical_archive_parent &&
                    !live_hierarchy_working_preview && !immediate_pending &&
                    !immediate_height && !inherited_overlay &&
                    !show_wireframe && !src.hierarchy_lookup_fault_latched &&
                    archive_cache->archive->source_root_count ==
                        src.source_facet_count &&
                    hierarchy_view.publication_verified &&
                    hierarchy_view.cow_root_override_count == 0u &&
                    stable_cache_hierarchy_view.publication_serial ==
                        hierarchy_view.publication_serial &&
                    stable_cache_hierarchy_view.working_revision ==
                        hierarchy_view.working_revision &&
                    stable_cache_hierarchy_view.logical_hash ==
                        hierarchy_view.logical_hash &&
                    indexed_body_guides != nullptr &&
                    src.source_position_buffer != 0u &&
                    src.source_facet_index_buffer != 0u &&
                    src.source_facet_normal_tbo_texture != 0u &&
                    std::all_of(palette.begin(), palette.end(),
                        [](const ColorRGBA& color) {
                            return !color.is_transparent();
                        });
                if (prewarm_compact_display) {
                    if (prepare_root_display_projection(src,
                            archive_cache->archive, hierarchy_view))
                        (void)prepare_compact_mixed_projection(src,
                            hierarchy_view, 40000u);
                }
                const uint64_t cpu_total_us = elapsed_us_since(render_start);
                if (should_log_render_frame(src, cpu_total_us)) {
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_render_frame"
                            << " render_shader=" << shader->get_name()
                            << " render_program=" << shader->get_id()
                            << " mesh_idx=" << src.mesh_idx
                            << " render_count=" << src.gpu_render_count
                            << " source_facets=" << src.source_facet_count
                            << " render_path=large_exact_committed_cached_background"
                            << " cursor_hover_motion_preview="
                            << PaintProfiling::bool_flag(cursor_hover_motion_preview)
                            << " logical_committed_cache="
                            << PaintProfiling::bool_flag(logical_cache_owner != nullptr)
                            << " hover_cache_hit=1"
                            << " committed_baseline_page_native=" << PaintProfiling::bool_flag(
                                logical_cache_owner && logical_cache_owner->staged_page_baseline().valid())
                            << " archive_page_upload_bytes=0"
                            << " stable_frame_cache_restore_us=" << stable_frame_cache_restore_us
                            << " stable_frame_cache_depth_restored=1"
                            << " surface_depth_policy=source_visibility_material_color_v1"
                            << " source_surface_depth=" << PaintProfiling::bool_flag(source_surface_depth)
                            << " hover_cache_capture_count=" << src.hover_frame_cache_capture_count
                            << " hover_cache_hit_count=" << src.hover_frame_cache_hit_count
                            << " hover_cache_miss_count=" << src.hover_frame_cache_miss_count
                            << " draw_calls=0 submitted_vertices=0 model_body_draw=0"
                            << " cpu_total_us=" << cpu_total_us;
                    });
                }
                src.last_render_provisional = predecessor_display;
                return true;
            }
        }
        if ((hover_frame_cache_eligible || live_frame_cache_reuse_requested || pending_frame_cache_reuse_requested) &&
            !stable_frame_cache_matches)
            ++src.hover_frame_cache_miss_count;
    }
    // Cache the source body independently of working publication.
    // The body contains no hierarchy values. Every sparse committed/current/
    // checkpoint root is still drawn over it, with pending input taking priority.
    // This reuses the existing framebuffer allocation, not a second MSAA image.
    const bool transient_body_cache_context = !src.gap_preview_active && large_overlay_budgeted &&
        committed_active_root_sparse_draw && !inherited_overlay &&
        (immediate_pending || immediate_height) && !src.pending_input_upload_failed &&
        !canonical_baseline_cache;
    // An accepted height preview already displays the complete height union.
    // A new background READY changes physical pages, not that displayed input.
    // Cache the composed preview as well, so idle progress never streams every
    // archived page through the renderer on each coordinator tick.
    const bool height_composite_cache_context = !src.gap_preview_active && large_overlay_budgeted &&
        committed_active_root_sparse_draw && !inherited_overlay &&
        immediate_height && live_hierarchy_working_preview && !show_wireframe &&
        !src.pending_input_upload_failed;
    bool transient_body_cache_restored = false;
    uint64_t transient_body_signature = 0u;
    uint64_t transient_body_context_signature = 0u;
    std::array<GLint, 4> transient_body_viewport = {0, 0, 0, 0};
    GLint transient_body_framebuffer = 0, transient_body_samples = 0;
    if (transient_body_cache_context || height_composite_cache_context) {
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_VIEWPORT, transient_body_viewport.data());
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &transient_body_framebuffer);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_SAMPLES, &transient_body_samples);
        transient_body_signature = hover_frame_cache_signature(
            src, palette, trafo_matrix, view_matrix, projection_matrix,
            clipping_plane, show_wireframe, render_backend, display_aa_enabled,
            0u, GpuPaintPersistentHierarchyGlView(), transient_body_viewport,
            transient_body_framebuffer, transient_body_samples,
            nullptr, nullptr, &transient_body_context_signature, background_signature);
        hover_frame_cache_hash_value(transient_body_signature, src.pending_input_revision);
        hover_frame_cache_hash_value(transient_body_signature, immediate_height);
        if (immediate_height) {
            hover_frame_cache_hash_value(transient_body_signature, height_paint_preview->stroke_id);
            hover_frame_cache_hash_value(transient_body_signature, height_paint_preview->revision);
            hover_frame_cache_hash_value(transient_body_signature, height_paint_preview->target_state);
            hover_frame_cache_hash_bytes(transient_body_signature,
                height_paint_preview->z_row.data(), 3 * sizeof(float));
        }
        if (height_composite_cache_context && src.hover_frame_cache_valid &&
            src.hover_frame_cache_height_composite &&
            src.hover_frame_cache_source_surface_depth == source_surface_depth &&
            archive_cache_matches() &&
            src.hover_frame_cache_signature == transient_body_signature &&
            src.hover_frame_cache_width == transient_body_viewport[2] &&
            src.hover_frame_cache_height == transient_body_viewport[3] &&
            src.hover_frame_cache_samples == transient_body_samples &&
            ::glIsFramebuffer(src.hover_frame_cache_fbo) == GL_TRUE &&
            ::glIsRenderbuffer(src.hover_frame_cache_color_renderbuffer) == GL_TRUE &&
            ::glIsRenderbuffer(src.hover_frame_cache_depth_stencil_renderbuffer) == GL_TRUE &&
            blit_hover_frame_cache(src, transient_body_viewport, transient_body_framebuffer, false)) {
            ++src.hover_frame_cache_hit_count;
            if (should_log_render_frame(src, elapsed_us_since(render_start))) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_render_frame mesh_idx=" << src.mesh_idx
                        << " render_shader=" << shader->get_name()
                        << " render_program=" << shader->get_id()
                        << " stroke_id=" << diagnostic_stroke_id
                        << " render_count=" << src.gpu_render_count
                        << " render_path=height_composite_cached"
                        << " surface_depth_policy=source_visibility_material_color_v1"
                        << " source_surface_depth=" << PaintProfiling::bool_flag(source_surface_depth)
                        << " archive_page_upload_bytes=0 draw_calls=0"
                        << " cpu_total_us=" << elapsed_us_since(render_start)
                        << " input_signature=" << transient_body_signature
                        << " authority_mutated=0";
                });
            }
            return true;
        }
        if (src.hover_frame_cache_valid && src.hover_frame_cache_transient_body &&
            src.hover_frame_cache_source_surface_depth == source_surface_depth &&
            src.hover_frame_cache_signature == transient_body_signature &&
            src.hover_frame_cache_width == transient_body_viewport[2] &&
            src.hover_frame_cache_height == transient_body_viewport[3] &&
            src.hover_frame_cache_samples == transient_body_samples &&
            ::glIsFramebuffer(src.hover_frame_cache_fbo) == GL_TRUE) {
            transient_body_cache_restored =
                blit_hover_frame_cache(src, transient_body_viewport, transient_body_framebuffer,
                                      false, !source_surface_depth);
            if (transient_body_cache_restored) ++src.hover_frame_cache_hit_count;
        }
    }
    // An exact Page owner can rebuild the indexed body during ordinary camera
    // drag too. Only incomplete/provisional output needs cold-preview consent.
    const bool build_canonical_source_surface = canonical_source_surface &&
        !commit_compact_preparation_pending &&
        (committed_baseline_only || cold_navigation_preview_candidate ||
         committed_draw_captures_itself || exact_page_archive_base) &&
        !stable_frame_cache_restored;
    // Preserve the surrounding scene's freshly rendered depth. With a complete
    // surface we rebuild only source geometry over it, never restore cached
    // model depth and then try to repair it with a bias or looser comparison.
    // A cold canonical capture already draws the complete uniform source body
    // below. Let that pass establish both source depth and default color in one
    // rasterization instead of preceding it with an identical depth-only draw.
    // Cached/pending composition still needs the independent depth rebuild.
    const bool inherited_pending_source_depth =
        inherited_pending_depth_candidate && stable_frame_cache_restored;
    // Gap replaces material in one pass, matching CPU patch alpha. Rebuild
    // depth without color, then let the archive base and sparse roots color
    // disjoint source facets. Drawing a colored default body would blend twice.
    const bool rebuild_source_surface_depth = gap_preview_single_pass ||
        (source_surface_depth &&
         (direct_pending_baseline ||
          (stable_frame_cache_restored && !restore_stable_cache_depth) ||
          transient_body_cache_restored)) ||
        (inherited_pending_source_depth && !restore_stable_cache_depth);
    const bool live_hierarchy_cached_base =
        live_hierarchy_working_preview && stable_frame_cache_restored;
    // Pair the canonical active-root list with a cheap source implicit-default
    // body. On a cache miss draw that body, committed roots, and live deltas; on
    // a cache hit the body and committed roots are already present in the
    // restored framebuffer and only live deltas are submitted.
    bool allow_parent_page_reuse = true;
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
    if (PageHoverTest::enabled() || PageHoverTest::native_parent_page_cache_test_enabled())
        allow_parent_page_reuse = PageHoverTest::parent_page_reuse_enabled();
#endif
    const bool parent_page_reuse_context = allow_parent_page_reuse &&
        stable_frame_cache_restored && source_surface_depth && !show_wireframe &&
        !inherited_overlay && !src.hierarchy_lookup_fault_latched && canonical_archive_parent &&
        frozen_frame_owner && logical_cache_owner == frozen_frame_owner &&
        archive_evidence_cache && cache_page_baseline.archive == archive_evidence_cache->archive;
    const auto parent_page_checkpoint_proof = parent_page_reuse_context ?
        page_parent_checkpoint_delta(cache_page_baseline, *archive_cache->archive) :
        PageParentCheckpointProof{};
    const bool parent_page_origin_reuse = parent_page_reuse_context &&
        (parent_page_checkpoint_proof.accepted ||
         page_parent_manifest_covers_baseline(cache_page_baseline, *archive_cache->archive));
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
    if (parent_page_origin_reuse) PageHoverTest::note_parent_page_reuse();
#endif
    const bool parent_page_full_cache_skipped = parent_page_origin_reuse &&
        page_parent_full_cache_skip(parent_page_origin_reuse,
            cache_page_baseline, *archive_cache->archive);
    const bool skip_cached_canonical_parent_roots = parent_page_origin_reuse || (stable_frame_cache_restored &&
        canonical_archive_parent && logical_cache_owner && logical_cache_owner->receipt() &&
        archive_cache->archive->canonical_source->has_compatibility_receipt() &&
        archive_cache->archive->canonical_source->receipt().identity() ==
            logical_cache_owner->identity());
    // A canonical paged parent already contains every committed explicit root.
    // Ordinary archive parents can omit old flat-baseline roots, so keep that
    // pass there; the vertex shader excludes current/parent-owned facets before
    // any fragment lookup can touch another batch's evicted page range.
    const bool draw_committed_active_roots = committed_active_root_sparse_draw &&
        !commit_compact_preparation_pending &&
        !stable_frame_cache_restored && !canonical_archive_parent;
    const auto& pending_draw_first = pending_color_reused ? repaint_ranges.first : src.pending_draw_first;
    const auto& pending_draw_count = pending_color_reused ? repaint_ranges.count : src.pending_draw_count;
    const bool pending_sparse_ranges = covered_surface_position_supported &&
        src.source_chunk_facet_texture != 0 &&
        shader->get_uniform_location("gpu_paint_chunk_source_draw") >= 0 &&
        src.pending_draw_ranges_complete &&
        src.pending_draw_first.size() == src.pending_draw_count.size();
    const bool restored_exact_source_surface_depth =
        gpu_paint_frame_cache_restores_source_depth(stable_frame_cache_restored,
            restore_stable_cache_depth, src.hover_frame_cache_source_surface_depth);
    // Reachable-source triangles need a verified depth surface, but that
    // surface may come either from this frame's source-body pass or from the
    // exact committed framebuffer restored with depth. Depth provenance is a
    // draw-mode choice. A legacy/polygon-offset cache is color-only evidence;
    // it must never qualify Pending depth even if its depth attachment exists.
    const bool pending_reachable_depth_ready = source_surface_depth ||
        restored_exact_source_surface_depth || inherited_pending_source_depth;
    const bool gated_pending = immediate_pending && pending_reachable_data_ready &&
        pending_reachable_depth_ready &&
        src.pending_reachable_texture != 0u && !src.pending_input_upload_failed &&
        covered_surface_position_supported;
    const bool pending_overlay_qualified =
        !src.pending_reachable_complete || gated_pending;
    const char* pending_reachable_reason = !pending_reachable_requested ? "not_requested" :
        !pending_reachable_shader_supported ? "shader_contract_missing" :
        !pending_reachable_data_ready ? "reachable_upload_unavailable" :
        !pending_reachable_depth_ready ? "surface_depth_unavailable" :
        src.pending_input_upload_failed ? "pending_input_upload_failed" : "qualified";
    // The verified baseline already contains all committed height/brush paint.
    // Pending tests individual fragments against the brush while the Page
    // worker colors whole accepted leaves. An inherited selector may therefore
    // have READY painted leaves where Pending discards a pixel. Keep those READY
    // deltas over the committed cache instead of exposing its old material.
    const bool cached_pending_composite =
        (canonical_baseline_cache || inherited_pending_source_depth) &&
        covered_surface_position_supported &&
        stable_frame_cache_restored && immediate_pending &&
        src.pending_input_covers_working && !src.pending_input_upload_failed &&
        pending_overlay_qualified;
    const bool direct_pending_composite = direct_pending_baseline &&
        covered_surface_position_supported && gated_pending &&
        pending_overlay_qualified;
    const bool preparing_pending_composite = commit_compact_preparation_pending &&
        immediate_pending && pending_overlay_qualified;
    const bool complete_pending_composite = cached_pending_composite ||
        direct_pending_composite || preparing_pending_composite;
    const char* pending_composite_backend = cached_pending_composite ?
        "cached_fbo" : (direct_pending_composite ? "direct_baseline" :
        (preparing_pending_composite ? "provisional_commit_body" :
        (pending_reachable_requested ? "working_fallback" : "none")));
    const bool regional_source_depth = complete_pending_composite && pending_depth_region.valid;
    src.last_render_used_pending_composite = complete_pending_composite;
    const bool inherited_ready_page_delta = inherited_pending_source_depth &&
        cached_pending_composite && gated_pending &&
        live_hierarchy_working_preview && hierarchy_view.publication_verified &&
        cow_sparse_override_draw && cow_sparse_geometry_present;
    const bool draw_working_sparse_roots =
        !commit_compact_preparation_pending &&
        (!cached_pending_composite || inherited_ready_page_delta) &&
        (live_hierarchy_working_preview || archive_cache != nullptr) &&
        cow_sparse_override_draw &&
        cow_sparse_geometry_present;
    // A painting gizmo replaces the ordinary opaque-volume pass, so an
    // active-root overlay cannot assume that an underlying GLVolume supplied
    // the implicit-default surface. Rebuild that surface with the source
    // position/index buffers and a uniform default color. This keeps the full
    // model path independent of hierarchy page residency; only explicit
    // roots take the adaptive hierarchy fragment path below.
    const bool draw_sparse_default_model_body =
        !gap_preview_single_pass && !commit_compact_preparation_pending &&
        (committed_active_root_sparse_draw || direct_pending_composite ||
         build_canonical_source_surface || complete_committed_archive) &&
        !inherited_overlay &&
        !stable_frame_cache_restored && !transient_body_cache_restored;
    const bool draw_pending_over_cached_baseline =
        (stable_frame_cache_restored || commit_compact_preparation_pending) &&
        immediate_pending && !src.pending_input_upload_failed &&
        pending_overlay_qualified;
    const size_t gated_pending_first = gated_pending ? size_t(
        std::lower_bound(src.pending_reachable_entries.begin(),
            src.pending_reachable_entries.end(),
            static_cast<uint32_t>(pending_repaint_first),
            [](const auto& entry, uint32_t record) {
                return entry[1] < record;
            }) - src.pending_reachable_entries.begin()) : 0u;
    const bool indexed_source_depth =
        shader->get_uniform_location("gpu_paint_indexed_source_depth") >= 0 &&
        shader->get_uniform_location("gpu_paint_source_depth_only") >= 0;
    const bool live_hierarchy_paint_only =
        configured_live_hierarchy_paint_only || live_hierarchy_cached_base ||
        committed_active_root_sparse_draw || archive_cache != nullptr;
    // Page-native Stores start from an exact implicit-default source. During a
    // cold canonical capture the uniform source-body pass already supplies that
    // complete base; the archive's cumulative sparse root list supplies every
    // non-default value. Do not scan the full source mesh a second time merely
    // to resolve the same implicit base.
    const SurfacePaintState canonical_default_state =
        (logical_cache_owner && logical_cache_owner->receipt()) ?
        committed_frame_cache_default_state(*logical_cache_owner) :
        (frame_baseline ? frame_baseline->default_state :
         SurfacePaintState::Unpainted);
    // Page-native height disables the ordinary committed framebuffer cache.
    // It still needs a full depth-writing body before GL_EQUAL material draws;
    // an archive base draw only replaces color and cannot establish visibility.
    const bool archive_implicit_base_skipped = archive_cache &&
        draw_sparse_default_model_body && hierarchy_view.implicit_default_roots &&
        canonical_default_state == SurfacePaintState::Unpainted &&
        !committed_active_root_sparse_draw && !stable_frame_cache_restored;
    const bool archive_full_base = !commit_compact_preparation_pending &&
        archive_cache && !committed_active_root_sparse_draw &&
        !stable_frame_cache_restored && !archive_implicit_base_skipped;
    const bool sparse_hierarchy_geometry_present =
        (draw_committed_active_roots &&
         committed_active_root_vertex_count != 0) ||
        draw_working_sparse_roots;
    // A non-cached live frame resolves the COW directory in one full-mesh draw.
    // This removes equal-depth sparse/base passes from the visible framebuffer.
    const bool full_mesh_cow_atomic_resolve =
        cow_sparse_override_draw && cow_sparse_geometry_present &&
        !live_hierarchy_paint_only;
    // A full committed draw can capture itself only when the cache uses its
    // actual physical view. Alternate/frozen baselines keep the independent
    // capture; no metadata may stamp a different view as the current Store.
    const bool stable_frame_cache_capture_requested =
        !commit_compact_preparation_pending &&
        stable_cache_committed_hierarchy_ready && stable_frame_cache_context &&
        (!canonical_baseline_cache || committed_baseline_only ||
         cold_navigation_preview_candidate || committed_draw_captures_itself) &&
        !live_hierarchy_working_preview && !immediate_pending && !immediate_height &&
        !stable_frame_cache_matches;

    // Compact navigation can avoid allocating the larger Page display
    // residency before the CPU projection and bounded compact upload finish.
    const bool defer_page_growth_for_compact =
        commit_compact_preparation_pending ||
        (cold_navigation_preview_candidate && archive_display_base_candidate &&
         draw_working_sparse_roots);
    // Publication keeps the small terminal cache and its fast pointer handoff.
    // Only an idle, uncached draw may grow its exclusive display allocation.
    // Refresh borrowed names immediately; geometry, Page addresses and revision
    // are unchanged. Snapshot capture/working previews never pay this cost.
    if (archive_cache && !defer_page_growth_for_compact &&
        diagnostic_stroke_id == 0u && !sealed_height_drain &&
        !hierarchy_working_view_override && !committed_baseline_only &&
        !live_hierarchy_working_preview && !immediate_pending && !immediate_height &&
        !stable_frame_cache_restored && src.paged_store_residency &&
        !(src.compact_mixed_ready &&
          src.compact_mixed_publication_serial == hierarchy_view.publication_serial &&
          src.compact_mixed_working_revision == hierarchy_view.working_revision &&
          src.compact_mixed_logical_hash == hierarchy_view.logical_hash) &&
        src.paged_store_residency->view().cow_parent_page_cache == archive_cache &&
        src.paged_store_residency->prepare_display_residency(
            !cold_compact_preparation_pending))
        hierarchy_view = src.paged_store_residency->view();

    const uint64_t overlay_frames_since_draw = overlay_frames_since_last_draw(src);
    const char* overlay_decision = "draw";
    const bool should_draw_overlay = src.gap_preview_active || should_draw_large_overlay_frame(
        src, used_preview_state_texture, show_wireframe, overlay_decision);

    if (complete_pending_composite)
        overlay_decision = "committed_baseline_pending_input";
    else if (live_hierarchy_cached_base)
        overlay_decision = "live_hierarchy_cached_base_cow";
    else if (committed_active_root_sparse_draw)
        overlay_decision = live_hierarchy_working_preview ?
            "live_hierarchy_active_roots_cow" :
            "committed_active_roots";
    else if (hover_frame_cache_eligible)
        overlay_decision = "hover_cache_miss_full_draw";
    else if (live_hierarchy_paint_only)
        overlay_decision = "live_hierarchy_paint_only";
    else if (large_overlay_budgeted && !should_draw_overlay && !kAllowLargeOverlayEmptyFrameSkip)
        overlay_decision = "empty_skip_disabled_primary_surface";

    const GpuPaintRenderVisibilityStats visibility_stats = collect_render_visibility_stats(src, trafo_matrix);
    poll_render_timer_queries(src);
    if (diagnostic_stroke_id != 0u || src.render_coverage_initialized)
        poll_render_coverage_queries(src);

    if (!src.height_preview_active && kAllowLargeOverlayEmptyFrameSkip && !live_hierarchy_paint_only &&
        !hover_frame_cache_eligible &&
        large_overlay_budgeted && !should_draw_overlay) {
        ++src.skipped_overlay_render_count;
        const uint64_t cpu_total_us = elapsed_us_since(render_start);
        if (should_log_render_frame(src, cpu_total_us)) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_render_frame"
                            << " render_shader=" << shader->get_name()
                            << " render_program=" << shader->get_id()
                    << " mesh_idx=" << src.mesh_idx
                    << " render_count=" << src.gpu_render_count
                    << " source_facets=" << src.source_facet_count
                    << " domain_mode=" << gpu_paint_domain_mode_name(src.domain_mode)
                    << " domain_cell_count=" << src.domain_cell_count
                    << " lightweight_overlay=" << PaintProfiling::bool_flag(src.lightweight_overlay)
                    << " render_path=large_overlay_skipped"
                    << " draw_calls=0"
                    << " state_draw_batches=0"
                    << " submitted_vertices=0"
                    << " submitted_triangles=0"
                    << " index_count=" << src.index_count
                    << " used_domain_state=" << PaintProfiling::bool_flag(use_domain_state_buffer)
                    << " used_persistent_hierarchy=" << PaintProfiling::bool_flag(persistent_hierarchy_preview)
                    << " hierarchy_publication_serial=" << hierarchy_view.publication_serial
                    << " hierarchy_working_revision=" << hierarchy_view.working_revision
                    << " hierarchy_logical_hash=" << hierarchy_view.logical_hash
                    << " used_preview_state=" << PaintProfiling::bool_flag(used_preview_state_texture)
                    << " show_wireframe=" << PaintProfiling::bool_flag(show_wireframe)
                    << " source_position_bytes=" << src.source_position_bytes
                    << " source_facet_index_bytes=" << src.source_facet_index_bytes
                    << " source_facet_normal_bytes=" << src.source_facet_normal_bytes
                    << " facet_neighbor_bytes=" << src.facet_neighbor_bytes
                    << " overlay_vertex_bytes=" << src.overlay_vertex_bytes
                    << " overlay_index_bytes=" << src.overlay_index_bytes
                    << " full_upload_count=" << src.full_upload_count
                    << " dirty_upload_count=" << src.dirty_upload_count
                    << " last_dirty_upload_count=" << src.last_dirty_upload_count
                    << " large_overlay_budgeted=" << PaintProfiling::bool_flag(large_overlay_budgeted)
                    << " large_overlay_stride=" << kLargeOverlayIdleStride
                    << " large_overlay_warmup_frames=" << kLargeOverlayWarmupFrames
                    << " overlay_frames_since_draw=" << overlay_frames_since_draw
                    << " overlay_decision=" << overlay_decision
                    << " last_overlay_draw_render_count=" << src.last_overlay_draw_render_count
                    << " last_overlay_draw_dirty_upload_count=" << src.last_overlay_draw_dirty_upload_count
                    << " last_overlay_draw_full_upload_count=" << src.last_overlay_draw_full_upload_count
                    << " skipped_overlay_count=" << src.skipped_overlay_render_count
                    << " cpu_setup_us=" << cpu_total_us
                    << " cpu_draw_call_us=0"
                    << " cpu_cleanup_us=0"
                    << " cpu_total_us=" << cpu_total_us;
            });
        }
        return true;
    }

    const bool live_render_trace_enabled = diagnostic_stroke_id != 0u;
    static const bool camera_trace_requested = [] {
        const char* value = std::getenv("CREALITY_GPU_PAINT_CAMERA_TRACE");
        return value != nullptr && std::strcmp(value, "1") == 0;
    }();
    const bool camera_trace_enabled = camera_trace_requested && PaintProfiling::enabled();
    // Camera diagnostics reuse the existing fixed caller/exit state captures.
    // Keep stroke IDs and every draw/query admission condition unchanged.
    const bool context_capture_enabled = live_render_trace_enabled || camera_trace_enabled;
    GpuPaintLiveRenderGlState live_gl_state_before;
    uint64_t live_render_input_signature = 0u;
    if (context_capture_enabled) {
        live_gl_state_before = capture_live_render_gl_state();
        live_render_input_signature = hover_frame_cache_signature(
            src, palette, trafo_matrix, view_matrix, projection_matrix,
            clipping_plane, show_wireframe, render_backend,
            display_aa_enabled,
            persistent_hierarchy_preview ? 0u : domain_cell_state_texture,
            hierarchy_view, live_gl_state_before.viewport,
            live_gl_state_before.draw_framebuffer,
            live_gl_state_before.samples, nullptr, nullptr, nullptr, background_signature);
        ++src.live_render_trace_count;
    }

    shader->set_uniform("clipping_plane", clipping_plane);
    // Set after a recursive committed-cache capture too: nested draw cleanup
    // must not leave the outer accepted-input pass on a different sample point.
    shader->set_uniform("gpu_paint_centroid_surface_position", covered_surface_position_supported);
    shader->set_uniform("volume_mirrored", trafo_matrix.matrix().determinant() < 0.0);
    shader->set_uniform("show_wireframe", show_wireframe);
    shader->set_uniform("sparse_preview_enabled", sparse_preview);
    shader->set_uniform("sparse_preview_display_aa_enabled", display_aa_enabled);
    shader->set_uniform("persistent_hierarchy_preview_enabled", persistent_hierarchy_preview);
    shader->set_uniform("persistent_hierarchy_inherited_overlay_enabled",
                        inherited_overlay);
    shader->set_uniform("persistent_hierarchy_lod_heatmap_enabled",
                        persistent_hierarchy_preview &&
                        persistent_hierarchy_lod_heatmap_requested());
    shader->set_uniform("persistent_hierarchy_error_color_enabled",
                        persistent_hierarchy_preview &&
                        persistent_hierarchy_error_color_requested());
    shader->set_uniform("persistent_hierarchy_fault_probe_only", false);
    HeightPaintPreviewBinding height_binding(shader, src.height_paint_band_texture,
        immediate_height ? height_paint_preview : nullptr, palette);
    shader->set_uniform("persistent_hierarchy_root_buffer", static_cast<int>(kPersistentHierarchyRootTextureUnit));
    shader->set_uniform("persistent_hierarchy_child_buffer", static_cast<int>(kPersistentHierarchyChildTextureUnit));
    shader->set_uniform("persistent_hierarchy_slot_buffer", static_cast<int>(kPersistentHierarchySlotTextureUnit));
    shader->set_uniform("persistent_hierarchy_cow_override_buffer",
                        static_cast<int>(kPersistentHierarchyCowOverrideTextureUnit));
    shader->set_uniform(
        "persistent_hierarchy_cow_parent_override_buffer",
        static_cast<int>(kPersistentHierarchyCowParentOverrideTextureUnit));
    shader->set_uniform("persistent_hierarchy_cow_override_enabled",
                        persistent_hierarchy_preview && hierarchy_view.cow_override &&
                            !cow_sparse_override_draw);
    shader->set_uniform("persistent_hierarchy_cow_root_capacity",
                        persistent_hierarchy_preview ? static_cast<int>(hierarchy_view.cow_root_override_capacity) : 0);
    shader->set_uniform("persistent_hierarchy_cow_root_count",
                        persistent_hierarchy_preview ? static_cast<int>(hierarchy_view.cow_root_override_count) : 0);
    shader->set_uniform("persistent_hierarchy_cow_base_page_capacity",
                        persistent_hierarchy_preview ? static_cast<int>(hierarchy_view.cow_base_page_capacity) : 0);
    shader->set_uniform("persistent_hierarchy_cow_page_capacity",
                        persistent_hierarchy_preview ? static_cast<int>(hierarchy_view.cow_override_page_capacity) : 0);
    shader->set_uniform("persistent_hierarchy_cow_page_count",
                        persistent_hierarchy_preview ? static_cast<int>(hierarchy_view.cow_override_page_count) : 0);
    shader->set_uniform(
        "persistent_hierarchy_cow_parent_override_enabled",
        cow_parent_enabled);
    shader->set_uniform("persistent_hierarchy_cow_parent_archive_block_count",
        archive_cache ? static_cast<int>(archive_cache->archive->blocks.size()) : 0);
    shader->set_uniform("gpu_paint_archive_base_draw", false);
    shader->set_uniform("gpu_paint_archive_enabled", archive_cache != nullptr);
    shader->set_uniform("gpu_paint_parent_only_residency", false);
    shader->set_uniform(
        "persistent_hierarchy_cow_parent_root_capacity",
        cow_parent_enabled ? static_cast<int>(
            hierarchy_view.cow_parent_root_override_capacity) : 0);
    shader->set_uniform(
        "persistent_hierarchy_cow_parent_root_count",
        cow_parent_enabled ? static_cast<int>(
            hierarchy_view.cow_parent_root_override_count) : 0);
    shader->set_uniform(
        "persistent_hierarchy_cow_parent_base_page_capacity",
        cow_parent_enabled ? static_cast<int>(
            hierarchy_view.cow_parent_base_page_capacity) : 0);
    shader->set_uniform(
        "persistent_hierarchy_cow_parent_page_capacity",
        cow_parent_enabled ? static_cast<int>(
            hierarchy_view.cow_parent_override_page_capacity) : 0);
    shader->set_uniform(
        "persistent_hierarchy_cow_parent_page_count",
        cow_parent_enabled ? static_cast<int>(
            hierarchy_view.cow_parent_override_page_count) : 0);
    shader->set_uniform("persistent_hierarchy_root_count", persistent_hierarchy_preview ? static_cast<int>(hierarchy_view.root_count) : 0);
    shader->set_uniform("persistent_hierarchy_implicit_default_roots",
                        persistent_hierarchy_preview &&
                            hierarchy_view.implicit_default_roots);
    shader->set_uniform("persistent_hierarchy_page_capacity",
                        hierarchy_base_page_capacity);
    shader->set_uniform("use_facet_state_buffer",
                        !persistent_hierarchy_preview && !use_domain_state_buffer);
    shader->set_uniform("use_domain_state_buffer", use_domain_state_buffer);
    shader->set_uniform("domain_mode", static_cast<int>(src.domain_mode));
    shader->set_uniform("facet_state_buffer", static_cast<int>(kFacetStateTextureUnit));
    shader->set_uniform("domain_facet_desc_buffer", static_cast<int>(kDomainFacetDescTextureUnit));
    shader->set_uniform("domain_cell_state_buffer", static_cast<int>(kDomainCellStateTextureUnit));
    shader->set_uniform("domain_facet_desc_count", static_cast<int>(src.domain_facet_desc_count));
    shader->set_uniform("gpu_paint_use_source_mesh_buffer", src.lightweight_overlay);
    shader->set_uniform("gpu_paint_cow_sparse_draw", false);
    shader->set_uniform("gpu_paint_cow_parent_sparse_draw", false);
    shader->set_uniform("gpu_paint_committed_sparse_draw", false);
    shader->set_uniform("gpu_paint_compact_mixed_draw", false);
    shader->set_uniform("gpu_paint_compact_group_buffer",
        static_cast<int>(kCompactMixedGroupTextureUnit));
    shader->set_uniform("gpu_paint_compact_group_tail_buffer",
        static_cast<int>(kCompactMixedGroupTextureUnit));
    shader->set_uniform("gpu_paint_compact_group_count", 0);
    shader->set_uniform("gpu_paint_compact_group_split_words", 0);
    shader->set_uniform(
        "gpu_paint_committed_active_root_buffer",
        static_cast<int>(kCommittedActiveRootTextureUnit));
    shader->set_uniform("gpu_paint_source_position_buffer", static_cast<int>(kSourcePositionTextureUnit));
    shader->set_uniform("gpu_paint_source_facet_index_buffer", static_cast<int>(kSourceFacetIndexTextureUnit));
#ifdef __APPLE__
    if (src.lightweight_overlay)
        set_paint_repair_viewport(shader);
#endif
    shader->set_uniform("gpu_paint_source_facet_normal_buffer",
                        static_cast<int>(kSourceFacetNormalTextureUnit));
    shader->set_uniform("facet_state_color_count", std::min<int>(static_cast<int>(palette.size()), kFacetStateColorCapacity));
    for (int idx = 0; idx < kFacetStateColorCapacity; ++idx) {
        const std::string uniform_name = "facet_state_colors[" + std::to_string(idx) + "]";
        shader->set_uniform(uniform_name.c_str(), gpu_palette_color(palette, idx));
    }

    ::glActiveTexture(GL_TEXTURE0 + kFacetStateTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, facet_state_texture);
    ::glActiveTexture(GL_TEXTURE0 + kDomainFacetDescTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, src.domain_facet_desc_tbo_texture);
    ::glActiveTexture(GL_TEXTURE0 + kDomainCellStateTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, domain_cell_state_texture);
    ::glActiveTexture(GL_TEXTURE0 + kSourcePositionTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, src.source_position_tbo_texture);
    ::glActiveTexture(GL_TEXTURE0 + kSourceFacetIndexTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, src.source_facet_index_tbo_texture);
    ::glActiveTexture(GL_TEXTURE0 + kPersistentHierarchyRootTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, persistent_hierarchy_preview ? hierarchy_view.root_tbo : 0u);
    ::glActiveTexture(GL_TEXTURE0 + kPersistentHierarchyChildTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, persistent_hierarchy_preview ? hierarchy_view.child_block_tbo : 0u);
    ::glActiveTexture(GL_TEXTURE0 + kPersistentHierarchySlotTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, persistent_hierarchy_preview ? hierarchy_view.pool_slot_tbo : 0u);
    ::glActiveTexture(GL_TEXTURE0 + kPersistentHierarchyCowOverrideTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER,
                    persistent_hierarchy_preview && hierarchy_view.cow_override ?
                        hierarchy_view.cow_override_tbo : 0u);
    ::glActiveTexture(
        GL_TEXTURE0 + kPersistentHierarchyCowParentOverrideTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER,
                    cow_parent_enabled ?
                        (archive_cache != nullptr ?
                            archive_cache->active_display_texture() :
                            hierarchy_view.cow_parent_override_tbo) : 0u);
    ::glActiveTexture(GL_TEXTURE0 + kSourceFacetNormalTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, src.source_facet_normal_tbo_texture);
    ::glActiveTexture(GL_TEXTURE0 + kCommittedActiveRootTextureUnit);
    ::glBindTexture(
        GL_TEXTURE_BUFFER,
        committed_active_root_sparse_draw ?
            src.committed_active_root_tbo_texture : 0u);

    GLboolean overlay_depth_test_was_enabled = GL_TRUE;
    GLboolean overlay_depth_write_was_enabled = GL_TRUE;
    GLint overlay_depth_func_was = GL_LESS;
    GLboolean overlay_color_mask_was[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
    bool overlay_depth_state_isolated = false;
    // Complete values only replace color at the visible source-surface samples.
    // The full source body (or its cache) is the sole writer of geometric depth.
    const GLenum overlay_sparse_depth_func = source_surface_depth ? GL_EQUAL :
        (stable_frame_cache_restored ? GL_LEQUAL : GL_LESS);
    bool frame_gpu_timer_query_active = false;
    bool frame_hierarchy_fault_query_active = false;
    bool frame_coverage_query_active = false;
    const auto begin_draw_queries = [&](bool probe_hierarchy, uint32_t segments = 1u) {
        // Intel UHD 25.20.100.6793 rejects glGenQueries during GL_TIME_ELAPSED.
        // Reserve the primary and all segment IDs first, then time the probe and draw.
        const bool prepared = probe_hierarchy &&
            prepare_hierarchy_lookup_fault_query(src, hierarchy_view, segments);
        frame_gpu_timer_query_active = begin_render_timer_query(src);
        frame_hierarchy_fault_query_active = prepared && begin_hierarchy_lookup_fault_query(src);
    };

    bool archive_draw_okay = true;
    const uint64_t archive_uploaded_before = archive_cache ? archive_cache->uploaded_bytes : 0u;
    const uint64_t archive_evictions_before = archive_cache ? archive_cache->eviction_count : 0u;
    uint64_t archive_prepare_us = 0u, archive_draw_submit_us = 0u;
    uint64_t archive_prepare_calls = 0u;
    uint32_t planned_probe_batches = 0u;
    const char* paired_probe_fallback = "path_not_eligible";
    uint64_t visible_archive_roots = 0u, visible_archive_batches = 0u;
    uint64_t archive_draw_batches = 0u, archive_roots_drawn = 0u;
    const uint64_t plan_hits_before = archive_cache ? archive_cache->draw_plan_hits : 0u;
    const uint64_t plan_misses_before = archive_cache ? archive_cache->draw_plan_misses : 0u;
    uint64_t archive_plan_us = 0u, paired_probe_batches = 0u, paired_probe_roots = 0u;
    uint64_t archive_probe_batches = 0u, archive_probe_roots = 0u;
    const auto cache_timing_before = archive_cache ? archive_cache->timing : GpuPaintPageCacheTiming{};
    PageDrawTimingScope page_timing(src, diagnostic_stroke_id,
        archive_cache ? archive_cache->archive->revision : 0u,
        hierarchy_view.publication_serial, hierarchy_view.working_revision,
        archive_cache != nullptr && src.lightweight_overlay);
    bool drawing_fault_probe = false;
    uint64_t archive_base_visible_calls = 0u, archive_base_probe_calls = 0u;
    uint64_t active_parent_bind_calls = 0u, active_parent_segment_resets = 0u;
    bool defer_archive_probe = false;
    bool paired_archive_probe = false;
    HierarchyLookupFaultQueryScope* archive_probe_scope = nullptr;
    // Original contiguous source ranges use an integer primitive base.
    // Reordered chunk draws retain their separate explicit facet map.
    static const bool indexed_body_enabled = [] {
        const char* value = std::getenv("CREALITY_GPU_PAINT_INDEXED_BODY");
        return value == nullptr || std::strcmp(value, "0") != 0;
    }();
    GLShaderProgram* indexed_body_shader =
        !src.gap_preview_active && indexed_body_enabled && src.lightweight_overlay &&
        indexed_body_guides != nullptr &&
        src.source_position_buffer != 0u &&
        src.source_facet_index_buffer != 0u &&
        src.source_facet_normal_tbo_texture != 0u &&
        !inherited_overlay && !show_wireframe ?
            wxGetApp().get_shader("gpu_paint_source_body") : nullptr;
    if (indexed_body_shader != nullptr &&
        (indexed_body_shader->get_id() == 0u ||
         indexed_body_shader->get_attrib_location("v_position") < 0 ||
         indexed_body_shader->get_uniform_location("gpu_paint_source_facet_normal_buffer") < 0 ||
         (indexed_body_guides->height_hover_active &&
          (indexed_body_shader->get_uniform_location("gpu_height_preview_enabled") < 0 ||
           indexed_body_shader->get_uniform_location("gpu_height_preview_z") < 0))))
        indexed_body_shader = nullptr;
    bool indexed_body_drawn = false;
    GpuPaintIndexedSourceDrawPlan indexed_source_plan;
    static const bool root_display_enabled = [] {
        const char* value = std::getenv("CREALITY_GPU_PAINT_ROOT_DISPLAY");
        return value == nullptr || std::strcmp(value, "0") != 0;
    }();
    static const bool flat_body_diagnostic = [] {
        const char* setting =
            std::getenv("CREALITY_GPU_PAINT_BODY_FLAT_DIAGNOSTIC");
        return setting != nullptr && std::strcmp(setting, "1") == 0;
    }();
    const bool root_display_opaque_palette =
        std::all_of(palette.begin(), palette.end(),
            [](const ColorRGBA& color) { return !color.is_transparent(); });
    const bool root_display_path_eligible = root_display_enabled &&
        root_display_opaque_palette &&
        indexed_body_shader != nullptr && draw_sparse_default_model_body &&
        draw_working_sparse_roots && cow_parent_sparse_vertex_count != 0 &&
        verified_default_archive_base &&
        (archive_implicit_base_skipped || exact_store_archive_base ||
         exact_page_archive_base) &&
        canonical_archive_parent && archive_cache != nullptr &&
        hierarchy_view.publication_verified &&
        hierarchy_view.cow_root_override_count == 0u &&
        !src.hierarchy_lookup_fault_latched &&
        !live_hierarchy_working_preview && !immediate_pending &&
        !immediate_height && !stable_frame_cache_restored &&
        source_surface_depth && !show_wireframe && !inherited_overlay &&
        archive_cache->archive->source_root_count == src.source_facet_count;
    // Chunk-order draws invalidate gl_PrimitiveID as a source-facet index.
    // Keep an exact ready compact tree on the indexed path: replacing it with
    // archive streaming costs far more than the source triangles culled here.
    const auto compact_body_candidate = src.root_display_projection;
    const bool prefer_compact_source_body = root_display_path_eligible &&
        compact_body_candidate &&
        compact_body_candidate->archive == archive_cache->archive &&
        compact_body_candidate->publication_serial == hierarchy_view.publication_serial &&
        compact_body_candidate->working_revision == hierarchy_view.working_revision &&
        compact_body_candidate->logical_hash == hierarchy_view.logical_hash &&
        compact_body_candidate->ready.load(std::memory_order_acquire) &&
        !compact_body_candidate->failed.load(std::memory_order_acquire) &&
        !compact_body_candidate->cancelled.load(std::memory_order_relaxed) &&
        compact_body_candidate->compact_build_complete &&
        !compact_body_candidate->compact_build_failed &&
        compact_body_candidate->max_material < palette.size() && src.compact_mixed_ready &&
        src.compact_mixed_publication_serial == hierarchy_view.publication_serial &&
        src.compact_mixed_working_revision == hierarchy_view.working_revision &&
        src.compact_mixed_logical_hash == hierarchy_view.logical_hash;
    // Source chunks have a contiguous draw-order map to source facet IDs, so a
    // conservative frustum test can turn the full source-body submission into
    // a small set of ::Slic3r::GUI::paint_compute::MultiDrawArrays ranges. Keep the fallback unconditional
    // whenever the map or metadata is incomplete: culling is an optimization,
    // never an authority or visibility decision.
    std::vector<GLint> source_body_first;
    std::vector<GLsizei> source_body_count;
    uint64_t source_body_visible_vertices =
        static_cast<uint64_t>(std::max<GLsizei>(src.index_count, 0));
    bool source_body_ranges_valid = false;
    const char* source_body_culling_policy = prefer_compact_source_body ?
        "exact_compact_priority" : "full_source";
    // Bound legacy chunk ranges only when an indexed default body is eligible.
    // Small clipped views keep their original chunk draw; many-range views use
    // the original-facet indexed visibility plan or its full indexed fallback.
    // Immediate input, wireframe and unsupported paths keep their old fallback.
    const bool indexed_default_source_body_eligible = indexed_body_shader != nullptr &&
        draw_sparse_default_model_body && source_surface_depth &&
        !rebuild_source_surface_depth &&
        !palette.empty() && root_display_opaque_palette &&
        !immediate_pending && !immediate_height && !show_wireframe;
    if (!prefer_compact_source_body && !cold_navigation_preview_candidate &&
        !src.render_chunks.empty() && src.source_chunk_facet_texture != 0u &&
        src.render_chunk_facet_total == src.source_facet_count &&
        src.source_facet_count != 0u) {
        try {
            const Eigen::Matrix4d source_mvp =
                projection_matrix.matrix() * view_matrix.matrix() *
                trafo_matrix.matrix();
            uint64_t visible_facets = 0u;
            source_body_first.reserve(src.render_chunks.size());
            source_body_count.reserve(src.render_chunks.size());
            for (const GpuPaintRenderChunk& chunk : src.render_chunks) {
                if (chunk.facet_count == 0u ||
                    !bbox_intersects_clip_frustum(source_mvp, chunk.bbox_local))
                    continue;
                if (chunk.first_facet > static_cast<uint32_t>(
                        std::numeric_limits<GLint>::max() / 3) ||
                    chunk.facet_count > static_cast<uint32_t>(
                        std::numeric_limits<GLsizei>::max() / 3)) {
                    source_body_first.clear();
                    source_body_count.clear();
                    visible_facets = 0u;
                    break;
                }
                source_body_first.push_back(
                    static_cast<GLint>(chunk.first_facet * 3u));
                source_body_count.push_back(
                    static_cast<GLsizei>(chunk.facet_count * 3u));
                visible_facets += chunk.facet_count;
            }
            // A tiny frustum saving does not justify a many-range multi-draw,
            // even without compact paint. Require at least 5% fewer facets.
            const bool worthwhile = visible_facets != 0u &&
                visible_facets < src.source_facet_count &&
                (src.source_facet_count - visible_facets) * uint64_t(20u) >=
                    src.source_facet_count;
            const bool legacy_source_ranges_allowed =
                !indexed_default_source_body_eligible ||
                source_body_first.size() <= kGpuPaintSourceVisibilityMaxDraws;
            source_body_culling_policy = worthwhile ?
                (legacy_source_ranges_allowed ? "frustum_saving" :
                    "indexed_priority_many_legacy_ranges") :
                "small_frustum_saving";
            if (worthwhile && legacy_source_ranges_allowed &&
                source_body_first.size() == source_body_count.size() &&
                source_body_first.size() <= static_cast<size_t>(
                    std::numeric_limits<GLsizei>::max())) {
                source_body_visible_vertices = visible_facets * 3u;
                source_body_ranges_valid = true;
            } else {
                source_body_first.clear();
                source_body_count.clear();
            }
        } catch (const std::bad_alloc&) {
            source_body_first.clear();
            source_body_count.clear();
            source_body_visible_vertices =
                static_cast<uint64_t>(std::max<GLsizei>(src.index_count, 0));
            source_body_ranges_valid = false;
        }
    }
    // A reordered source draw cannot feed the compact source-facet lookup.
    if (source_body_ranges_valid) indexed_body_shader = nullptr;
    indexed_source_plan = indexed_source_visibility_plan(src, indexed_body_shader,
        view_matrix * trafo_matrix, projection_matrix);
    if (indexed_source_plan.enabled)
        source_body_culling_policy = "indexed_original_ranges_v1";
    const bool root_display_eligible = root_display_path_eligible &&
        indexed_body_shader != nullptr;
    const bool root_display_prepared = root_display_eligible &&
        prepare_root_display_projection(src, archive_cache->archive,
            hierarchy_view);
    bool root_display_active = root_display_prepared &&
        src.root_display_projection->max_material < palette.size();
    bool compact_mixed_draw = root_display_active &&
        src.root_display_projection->mixed_ranges_complete;
    bool compact_tree_draw = root_display_active &&
        prepare_compact_mixed_projection(src, hierarchy_view,
            cold_navigation_preview_candidate ? 40000u : 100000u);
    // The vertex capability excludes all current-owner facets before any
    // parent fragment lookup. Only this parent pass may borrow compute pins;
    // older shaders and compact mixed passes retain the conservative policy.
    const bool parent_only_residency_supported = src.lightweight_overlay &&
        !compact_mixed_draw &&
        shader->get_uniform_location("gpu_paint_parent_only_residency") >= 0;
    const GpuPaintPageDrawAccess parent_draw_access =
        parent_only_residency_supported ? GpuPaintPageDrawAccess::ParentOnly :
            GpuPaintPageDrawAccess::PreserveComputePins;
    // During idle navigation the indexed body is a bounded, visibly
    // provisional image. The CPU projection is derived from the verified
    // current archive; Mixed roots stay at the default color until the exact
    // compact tree is published. This idle path excludes Pending and active
    // strokes. The separate post-commit wait path above has already established
    // source depth and preserves Pending through its normal compositor.
    bool provisional_preview = commit_compact_preparation_pending ||
        (allow_cold_navigation_preview &&
        src.source_facet_count >= 1000000u && root_display_eligible &&
        !compact_tree_draw && !committed_baseline_only &&
        diagnostic_stroke_id == 0u && !sealed_height_drain &&
        !src.height_preview_active && src.pending_input_words.empty() &&
        !live_hierarchy_working_preview && !immediate_pending &&
        !immediate_height && !inherited_overlay && !show_wireframe &&
        src.root_display_projection &&
        src.root_display_projection->compact_requested &&
        !src.root_display_projection->failed.load(
            std::memory_order_acquire) &&
        (!src.root_display_projection->ready.load(
             std::memory_order_acquire) ||
         !src.root_display_projection->compact_build_failed));
    if (provisional_preview) {
        // A previous exact FBO may still be allocated, but its image cannot
        // qualify as this provisional revision or a later paint baseline.
        src.hover_frame_cache_valid = false;
        src.clear_color_certificate();
        src.hover_frame_cache_archive_complete = false;
        src.hover_frame_cache_adoption_receipt = {};
        src.pending_color_cache.valid = false;
    }
    const char* root_display_reason = root_display_active ? "active" :
        !root_display_enabled ? "disabled" :
        !root_display_opaque_palette ? "translucent_palette" :
        indexed_body_shader == nullptr ? "indexed_body_unavailable" :
        !draw_sparse_default_model_body ? "source_body_not_drawn" :
        !verified_default_archive_base ? "unverified_default_base" :
        !(archive_implicit_base_skipped || exact_store_archive_base ||
          exact_page_archive_base) ?
            "unqualified_archive_base" :
        !canonical_archive_parent ? "no_canonical_parent" :
        !draw_working_sparse_roots ? "no_sparse_parent" :
        !hierarchy_view.publication_verified ? "unverified_publication" :
        hierarchy_view.cow_root_override_count != 0u ? "current_cow_roots" :
        !root_display_eligible ? "transient_or_unsupported" :
        !root_display_prepared ? "projection_pending_or_rejected" :
        "palette_incompatible";
    shader->set_uniform("gpu_paint_root_display_enabled",
        root_display_active && !compact_mixed_draw && !compact_tree_draw);
    shader->set_uniform("gpu_paint_root_display_buffer",
        int(kRootDisplayTextureUnit));
    if (root_display_active) {
        GLint previous_active_texture = 0;
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ACTIVE_TEXTURE, &previous_active_texture);
        ::glActiveTexture(GL_TEXTURE0 + kRootDisplayTextureUnit);
        ::glBindTexture(GL_TEXTURE_BUFFER, src.root_display_texture);
        ::glActiveTexture(GLenum(previous_active_texture));
    }
    static const bool compact_source_shade_skip_enabled = [] {
        const char* value = std::getenv("CREALITY_GPU_PAINT_COMPACT_BODY_SHADE_SKIP");
        return value == nullptr || std::strcmp(value, "0") != 0;
    }();
    GpuPaintCompactSourceShadeContract compact_source_shade_contract;
    if (compact_source_shade_skip_enabled && compact_tree_draw &&
        src.root_display_projection->mixed_roots != 0u && indexed_body_shader) {
        compact_source_shade_contract.exact_compact =
            compact_value_draw_coverage_complete(src, *archive_cache->archive,
                hierarchy_view, src.root_display_projection->mixed_roots);
        compact_source_shade_contract.exact_root_labels = root_display_active &&
            src.root_display_uploaded_bytes == src.source_facet_count;
        compact_source_shade_contract.centroid_surface = covered_surface_position_supported;
        compact_source_shade_contract.source_surface_depth = source_surface_depth;
        compact_source_shade_contract.opaque_palette = !palette.empty() &&
            std::all_of(palette.begin(), palette.end(), [](const ColorRGBA& color) {
                return color.a() == 1.f && std::isfinite(color.r()) &&
                    std::isfinite(color.g()) && std::isfinite(color.b());
            });
        compact_source_shade_contract.overwrite_blend = opaque_compact_replacement_blend();
        // Stencil writes can make the later pass fail its test. A color logic
        // operation still depends on destination color even with alpha one.
        compact_source_shade_contract.replacement_raster_state =
            ::glIsEnabled(GL_STENCIL_TEST) != GL_TRUE &&
            ::glIsEnabled(GL_COLOR_LOGIC_OP) != GL_TRUE;
        compact_source_shade_contract.transient_free = !provisional_preview &&
            !live_hierarchy_working_preview && !immediate_pending && !immediate_height &&
            !inherited_overlay && !transient_body_cache_context && !height_composite_cache_context;
        compact_source_shade_contract.diagnostics_free = !show_wireframe &&
            !flat_body_diagnostic && !persistent_hierarchy_lod_heatmap_requested() &&
            !persistent_hierarchy_error_color_requested();
        compact_source_shade_contract.shader_supported =
            indexed_body_shader->get_uniform_location("gpu_paint_compact_replacement_shade_skip") >= 0;
    }
    const bool compact_source_shade_skip =
        gpu_paint_skip_compact_replaced_source_shading(compact_source_shade_contract);
    bool compact_source_shade_used = false;
    const auto draw_sparse_hierarchy_layers = [&]() {
        // A cached baseline already contains every committed layer. The direct
        // backend has only established geometry/default color at this point,
        // so it must still resolve archive and working layers before Pending.
        // An inherited cached baseline also needs its accepted Page deltas:
        // Pending's per-fragment brush test cannot stand in for colored leaves.
        if ((cached_pending_composite && !inherited_ready_page_delta) ||
            provisional_preview) return;
        if (compact_tree_draw) {
            const uint32_t roots = src.root_display_projection->mixed_roots;
            if (roots == 0u) return;
            shader->set_uniform("gpu_paint_compact_mixed_draw", true);
            shader->set_uniform("gpu_paint_committed_sparse_draw", true);
            shader->set_uniform("gpu_paint_compact_group_count",
                static_cast<int>(src.compact_mixed_uploaded_bytes / 16u));
            shader->set_uniform("gpu_paint_compact_group_split_words",
                static_cast<int>(src.compact_mixed_group_split_bytes / 4u));
            shader->set_uniform("gpu_paint_compact_group_tail_buffer",
                static_cast<int>(src.compact_mixed_group_tail_texture ?
                    kCompactMixedGroupTailTextureUnit :
                    kCompactMixedGroupTextureUnit));
            ::glActiveTexture(GL_TEXTURE0 + kCommittedActiveRootTextureUnit);
            ::glBindTexture(GL_TEXTURE_BUFFER, src.compact_mixed_root_texture);
            ::glActiveTexture(GL_TEXTURE0 + kCompactMixedGroupTextureUnit);
            ::glBindTexture(GL_TEXTURE_BUFFER, src.compact_mixed_group_texture);
            if (src.compact_mixed_group_tail_texture) {
                ::glActiveTexture(GL_TEXTURE0 + kCompactMixedGroupTailTextureUnit);
                ::glBindTexture(GL_TEXTURE_BUFFER,
                    src.compact_mixed_group_tail_texture);
            }
            {
                PageDrawGpuInterval timer(page_timing,
                    GpuPaintPageDrawStage::Paint);
                ::Slic3r::GUI::paint_compute::DrawArrays(GL_TRIANGLES, 0, GLsizei(roots * 3u));
                const GLenum compact_error = ::Slic3r::GUI::paint_compute::GetError();
                if (compact_error != GL_NO_ERROR) {
                    archive_draw_okay = false;
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_compact_draw result=rejected"
                            << " mesh_idx=" << src.mesh_idx << " gl_error=" << compact_error
                            << " source_shading_skipped=" << PaintProfiling::bool_flag(compact_source_shade_used)
                            << " complete_frame_ack=0";
                    });
                }
            }
            if (src.compact_mixed_group_tail_texture) {
                ::glActiveTexture(GL_TEXTURE0 + kCompactMixedGroupTailTextureUnit);
                ::glBindTexture(GL_TEXTURE_BUFFER, 0u);
            }
            ::glActiveTexture(GL_TEXTURE0 + kCompactMixedGroupTextureUnit);
            ::glBindTexture(GL_TEXTURE_BUFFER, 0u);
            ::glActiveTexture(GL_TEXTURE0 + kCommittedActiveRootTextureUnit);
            ::glBindTexture(GL_TEXTURE_BUFFER, 0u);
            shader->set_uniform("gpu_paint_compact_mixed_draw", false);
            shader->set_uniform("gpu_paint_committed_sparse_draw", false);
            ++archive_draw_batches;
            archive_roots_drawn += roots;
            return;
        }
        if (compact_mixed_draw &&
            src.root_display_projection->mixed_ranges.empty())
            return;
        if (archive_cache) {
            PageDrawGpuInterval timer(page_timing, GpuPaintPageDrawStage::Prepare);
            const GLuint previous_parent_texture = archive_cache->active_display_texture();
            if (!archive_cache->prepare_active()) {
                archive_draw_okay = false;
                return;
            }
            // prepare_active() makes the COW dependencies resident in the
            // primary cache, not in the last immutable display segment. Both
            // the probe and visible pass must bind that selection explicitly:
            // the preceding parent sweep may have left a different TBO bound.
            const GLuint parent_texture = archive_cache->active_display_texture();
            ::glActiveTexture(GL_TEXTURE0 + kPersistentHierarchyCowParentOverrideTextureUnit);
            ::glBindTexture(GL_TEXTURE_BUFFER, parent_texture);
            ++active_parent_bind_calls;
            active_parent_segment_resets += previous_parent_texture != parent_texture ? 1u : 0u;
        }
        if (archive_full_base && !root_display_active) {
            // Exclude live roots in the vertex stage. The remaining facets
            // read Phase-0 only, including inherited and wireframe fallback.
            shader->set_uniform("gpu_paint_archive_base_draw", true);
            shader->set_uniform("persistent_hierarchy_cow_override_enabled", false);
            shader->set_uniform("persistent_hierarchy_cow_parent_override_enabled", false);
            {
                PageDrawGpuInterval timer(page_timing, drawing_fault_probe ?
                    GpuPaintPageDrawStage::ProbeBase : GpuPaintPageDrawStage::Base);
                ::Slic3r::GUI::paint_compute::DrawArrays(GL_TRIANGLES, 0, src.index_count);
            }
            if (drawing_fault_probe) ++archive_base_probe_calls;
            else ++archive_base_visible_calls;
            shader->set_uniform("gpu_paint_archive_base_draw", false);
            shader->set_uniform("persistent_hierarchy_cow_override_enabled", true);
            shader->set_uniform("persistent_hierarchy_cow_parent_override_enabled", true);
        }
        // Draw the newest mutable delta first. Complete values only read the
        // surface depth; archive ownership filters/current-first lookup select
        // the newest material independently of draw order and cache residency.
        // Legacy overlays retain their existing LESS/LEQUAL depth contract.
        if (draw_working_sparse_roots && cow_sparse_vertex_count != 0) {
            shader->set_uniform("gpu_paint_cow_sparse_draw", true);
            shader->set_uniform("gpu_paint_cow_parent_sparse_draw", false);
            shader->set_uniform("gpu_paint_committed_sparse_draw", false);
            PageDrawGpuInterval timer(page_timing, drawing_fault_probe ?
                GpuPaintPageDrawStage::ProbePaint : GpuPaintPageDrawStage::Paint);
            ::Slic3r::GUI::paint_compute::DrawArrays(GL_TRIANGLES, 0, cow_sparse_vertex_count);
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
            (drawing_fault_probe ? PageHoverTest::page_parent_draw_evidence.current_probe_roots :
                PageHoverTest::page_parent_draw_evidence.current_visible_roots) +=
                hierarchy_view.cow_root_override_count;
#endif
            if (archive_cache) archive_cache->note_draw_submitted();
        }

        // A streaming checkpoint rotates the current stroke prefix into an
        // immutable parent allocation. This list can contain roots introduced
        // after the committed active-root snapshot and therefore remains a
        // separate sparse pass until the Store transaction publishes.
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
        if (draw_working_sparse_roots && cow_parent_sparse_vertex_count != 0 &&
            !defer_archive_probe && parent_page_full_cache_skipped)
            ++PageHoverTest::page_parent_draw_evidence.full_skips;
#endif
        // The exact captured owner contains every cumulative replacement.
        // Current COW roots above still repaint their complete new values.
        if (draw_working_sparse_roots &&
            cow_parent_sparse_vertex_count != 0 && !defer_archive_probe &&
            !parent_page_full_cache_skipped) {
            shader->set_uniform("gpu_paint_cow_sparse_draw", false);
            shader->set_uniform("gpu_paint_cow_parent_sparse_draw", true);
            shader->set_uniform("gpu_paint_parent_only_residency",
                parent_only_residency_supported);
            shader->set_uniform("gpu_paint_committed_sparse_draw", false);
            if (archive_cache) {
                uint32_t first = 0;
                size_t replaced_cursor = 0u;
                size_t mixed_cursor = 0u;
                while (first < hierarchy_view.cow_parent_root_override_count) {
                    uint32_t end = hierarchy_view.cow_parent_root_override_count;
                    if (compact_mixed_draw) {
                        const auto& ranges =
                            src.root_display_projection->mixed_ranges;
                        while (mixed_cursor < ranges.size() &&
                               first >= ranges[mixed_cursor][1])
                            ++mixed_cursor;
                        if (mixed_cursor == ranges.size()) break;
                        first = std::max(first, ranges[mixed_cursor][0]);
                        end = ranges[mixed_cursor][1];
                    }
                    if (skip_cached_canonical_parent_roots) {
                        // The exact checkpoint proof permits only its new
                        // private prefix; other parents retain cumulative changes.
                        const auto& replaced = parent_page_checkpoint_proof.accepted ?
                            archive_cache->archive->checkpoint_changed_root_indices :
                            archive_cache->archive->canonical_replaced_roots;
                        while (replaced_cursor < replaced.size() && replaced[replaced_cursor] < first)
                            ++replaced_cursor;
                        if (replaced_cursor == replaced.size()) break;
                        first = replaced[replaced_cursor];
                        end = first + 1u;
                        size_t next = replaced_cursor + 1u;
                        while (next < replaced.size() && replaced[next] == end) { ++end; ++next; }
                    }
                    const auto prepare_started = std::chrono::steady_clock::now();
                    ++archive_prepare_calls;
                    const uint32_t count = [&] {
                        PageDrawGpuInterval timer(page_timing, GpuPaintPageDrawStage::Prepare);
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
                        ++PageHoverTest::page_parent_draw_evidence.prepare_calls;
#endif
                        return archive_cache->prepare_draw(first, end, parent_draw_access);
                    }();
                    archive_prepare_us += elapsed_us_since(prepare_started);
                    if (!count) { archive_draw_okay = false; break; }
                    ::glActiveTexture(
                        GL_TEXTURE0 + kPersistentHierarchyCowParentOverrideTextureUnit);
                    ::glBindTexture(GL_TEXTURE_BUFFER,
                        archive_cache->active_display_texture());
                    if (archive_probe_scope) {
                        if (!archive_probe_scope->begin_next_segment()) {
                            archive_draw_okay = false;
                            break;
                        }
                        archive_probe_scope->set_root_range(first, count);
                        GLboolean color[4]{}, depth_mask = GL_TRUE;
                        GLint depth_func = GL_LESS;
                        ::glGetBooleanv(GL_COLOR_WRITEMASK, color);
                        ::glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
                        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DEPTH_FUNC, &depth_func);
                        ::glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
                        ::glDepthMask(GL_FALSE);
                        // Conservative coverage: visible batches/base may have
                        // already written depth. ALWAYS cannot hide a lookup
                        // failure behind an earlier batch. Valid fragments are
                        // discarded by the fault-only shader as before.
                        ::glDepthFunc(GL_ALWAYS);
                        shader->set_uniform("persistent_hierarchy_fault_probe_only", true);
                        {
                            PageDrawGpuInterval timer(page_timing, GpuPaintPageDrawStage::ProbePaint);
                            ::Slic3r::GUI::paint_compute::DrawArrays(GL_TRIANGLES, static_cast<GLint>(first * 3u),
                                           static_cast<GLsizei>(count * 3u));
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
                            PageHoverTest::page_parent_draw_evidence.probe_roots += count;
#endif
                        }
                        if (!consume_hierarchy_lookup_gl_operation_errors())
                            archive_probe_scope->mark_probe_failed();
                        archive_probe_scope->end_segment();
                        shader->set_uniform("persistent_hierarchy_fault_probe_only", false);
                        ::glDepthFunc(static_cast<GLenum>(depth_func));
                        ::glDepthMask(depth_mask);
                        ::glColorMask(color[0], color[1], color[2], color[3]);
                        ++paired_probe_batches;
                        paired_probe_roots += count;
                        ++archive_probe_batches;
                        archive_probe_roots += count;
                        ++archive_draw_batches;
                        archive_roots_drawn += count;
                    }
                    const auto submit_started = std::chrono::steady_clock::now();
                    {
                        PageDrawGpuInterval timer(page_timing, drawing_fault_probe ?
                            GpuPaintPageDrawStage::ProbePaint : GpuPaintPageDrawStage::Paint);
                        ::Slic3r::GUI::paint_compute::DrawArrays(GL_TRIANGLES, static_cast<GLint>(first * 3u),
                                       static_cast<GLsizei>(count * 3u));
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
                        (drawing_fault_probe ? PageHoverTest::page_parent_draw_evidence.probe_roots :
                            PageHoverTest::page_parent_draw_evidence.visible_roots) += count;
#endif
                    }
                    archive_draw_submit_us += elapsed_us_since(submit_started);
                    archive_cache->note_draw_submitted();
                    ++archive_draw_batches;
                    archive_roots_drawn += count;
                    if (drawing_fault_probe) {
                        ++archive_probe_batches;
                        archive_probe_roots += count;
                    }
                    first += count;
                }
            } else {
                PageDrawGpuInterval timer(page_timing, drawing_fault_probe ?
                    GpuPaintPageDrawStage::ProbePaint : GpuPaintPageDrawStage::Paint);
                ::Slic3r::GUI::paint_compute::DrawArrays(GL_TRIANGLES, 0, cow_parent_sparse_vertex_count);
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
                (drawing_fault_probe ? PageHoverTest::page_parent_draw_evidence.probe_roots :
                    PageHoverTest::page_parent_draw_evidence.visible_roots) +=
                    hierarchy_view.cow_parent_root_override_count;
#endif
            }
        }

        // The next consumer may follow a current COW root. It must never
        // inherit the parent-only vertex exclusion capability.
        shader->set_uniform("gpu_paint_parent_only_residency", false);

        // The canonical Store snapshot omits implicit-default roots. Its L0
        // list is cumulative across every committed stroke, so camera changes
        // re-rasterize painted roots rather than all source facets.
        if (draw_committed_active_roots &&
            committed_active_root_vertex_count != 0) {
            shader->set_uniform("gpu_paint_cow_sparse_draw", false);
            shader->set_uniform("gpu_paint_cow_parent_sparse_draw", false);
            shader->set_uniform("gpu_paint_committed_sparse_draw", true);
            PageDrawGpuInterval timer(page_timing, drawing_fault_probe ?
                GpuPaintPageDrawStage::ProbePaint : GpuPaintPageDrawStage::Paint);
            ::Slic3r::GUI::paint_compute::DrawArrays(GL_TRIANGLES, 0,
                           committed_active_root_vertex_count);
        }

        shader->set_uniform("gpu_paint_cow_sparse_draw", false);
        shader->set_uniform("gpu_paint_cow_parent_sparse_draw", false);
        shader->set_uniform("gpu_paint_committed_sparse_draw", false);
    };

    const auto draw_sparse_default_body = [&](bool pending_only = false, bool diagnostic_only = false,
                                               bool depth_only = false) {
        if (!(depth_only ? rebuild_source_surface_depth :
              pending_only ? (draw_pending_over_cached_baseline || diagnostic_only || gated_pending) : draw_sparse_default_model_body))
            return;

        PageDrawGpuInterval body_timer(page_timing, pending_only ?
            GpuPaintPageDrawStage::Pending : GpuPaintPageDrawStage::SourceBody);

        // The painter owns the opaque surface. Complete values use the same
        // source-facet vertex path for body, committed roots, COW and pending
        // input, including MSAA coverage, normals and invariant gl_Position.
        // A color-cache hit rebuilds only geometric depth here. The depth-only
        // shader returns before input/history/lighting, without page residency.
        // It neither changes cached colors nor allocates another framebuffer.
        shader->set_uniform("persistent_hierarchy_preview_enabled", false);
        shader->set_uniform(
            "persistent_hierarchy_inherited_overlay_enabled", false);
        shader->set_uniform("use_facet_state_buffer", false);
        shader->set_uniform("use_domain_state_buffer", false);
        // Both paths fetch the identical float positions from the source TBO
        // and use the same invariant transform and centroid clipping outputs.
        // Depth alone can index shared positions without facet attributes.
        const bool source_facet_body =
            pending_only || depth_only || source_surface_depth;
        shader->set_uniform("gpu_paint_use_source_mesh_buffer", source_facet_body);
        const bool default_body_draw = source_facet_body && !pending_only &&
            !depth_only && !immediate_pending && !immediate_height &&
            !show_wireframe;
        shader->set_uniform("gpu_paint_default_body_draw", default_body_draw);
        if (source_facet_body) shader->set_uniform("gpu_paint_archive_enabled", false);
        // Indexed source vertices do not carry per-corner barycentrics. Keep
        // the uniform body free of undefined wireframe interpolation; sparse
        // hierarchy triangles restore their exact barycentrics below.
        shader->set_uniform("show_wireframe", false);
        shader->set_uniform("uniform_color", gpu_palette_color(palette, 0));

        // Only the full body establishes visibility. A pending hit changes
        // color; a miss preserves cached color, and neither can change depth.
        shader->set_uniform("gpu_paint_pending_only_draw", pending_only);
        shader->set_uniform("gpu_paint_source_depth_only", depth_only);
        GLboolean depth_only_color_mask[4]{};
        if (depth_only) {
            ::glGetBooleanv(GL_COLOR_WRITEMASK, depth_only_color_mask);
            ::glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
            // Also cheap/correct with a stale shader lacking the early return.
            shader->set_uniform("gpu_pending_paint_count", 0);
            shader->set_uniform("gpu_paint_cow_sparse_draw", false);
            shader->set_uniform("gpu_paint_cow_parent_sparse_draw", false);
            shader->set_uniform("gpu_paint_committed_sparse_draw", false);
        }
        // This pass replaces opaque material labels, including Unpainted=0.
        // Blending a replacement with cached height paint leaves a tinted band
        // in an erased region. Restore the caller's blend enable afterwards.
        const GLboolean pending_blend_was_enabled = pending_only ? ::glIsEnabled(GL_BLEND) : GL_FALSE;
        if (pending_only) ::glDisable(GL_BLEND);
        if (!pending_only) {
            ::glDisable(GL_POLYGON_OFFSET_FILL);
            if (source_surface_depth) {
                // Direct Pending composition established source geometry in
                // the preceding depth-only pass. Resolve its default material
                // at exactly that surface without moving or rewriting depth.
                // Existing uncached hierarchy paths still establish color and
                // depth together on their first source-body pass.
                const bool material_over_prebuilt_depth =
                    direct_pending_composite && !depth_only;
                ::glDepthFunc(material_over_prebuilt_depth ? GL_EQUAL : GL_LESS);
                ::glDepthMask(material_over_prebuilt_depth ? GL_FALSE : GL_TRUE);
            }
        }
        const bool chunk_source_draw =
            (source_body_ranges_valid && !pending_only && !depth_only) ||
            (depth_only && regional_source_depth) ||
            (pending_only && !diagnostic_only && pending_sparse_ranges && !gated_pending);
        GLint pending_scissor_box[4]{};
        if (pending_only && regional_source_depth) {
            ::Slic3r::GUI::paint_compute::GetIntegerv(GL_SCISSOR_BOX, pending_scissor_box);
            const auto& r = pending_depth_region.rect;
            ::glEnable(GL_SCISSOR_TEST);
            ::glScissor(hover_cache_viewport[0]+r[0], hover_cache_viewport[1]+r[1],
                r[2]-r[0], r[3]-r[1]);
        }
        if (chunk_source_draw) {
            shader->set_uniform("gpu_paint_chunk_source_draw", true);
            ::glActiveTexture(GL_TEXTURE0 + kCommittedActiveRootTextureUnit);
            ::glBindTexture(GL_TEXTURE_BUFFER, src.source_chunk_facet_texture);
        }
        if (depth_only && regional_source_depth) {
            if (!pending_depth_region.first.empty()) {
                const auto& r = pending_depth_region.rect;
                GLint previous_box[4]{};
                ::Slic3r::GUI::paint_compute::GetIntegerv(GL_SCISSOR_BOX, previous_box);
                ::glEnable(GL_SCISSOR_TEST);
                ::glScissor(hover_cache_viewport[0]+r[0], hover_cache_viewport[1]+r[1],
                    r[2]-r[0], r[3]-r[1]);
                ::Slic3r::GUI::paint_compute::MultiDrawArrays(GL_TRIANGLES, pending_depth_region.first.data(),
                    pending_depth_region.count.data(), GLsizei(pending_depth_region.first.size()));
                ::glScissor(previous_box[0],previous_box[1],previous_box[2],previous_box[3]);
                ::glDisable(GL_SCISSOR_TEST);
            }
        } else if (depth_only && indexed_source_depth) {
            shader->set_uniform("gpu_paint_indexed_source_depth", true);
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_ELEMENT_ARRAY_BUFFER, src.source_facet_index_buffer);
            ::Slic3r::GUI::paint_compute::DrawElements(GL_TRIANGLES, src.index_count, GL_UNSIGNED_INT, nullptr);
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0u);
            shader->set_uniform("gpu_paint_indexed_source_depth", false);
        } else if (pending_only && !diagnostic_only && gated_pending) {
            // The admission table is in accepted sample order. Repaint only
            // records newer than the verified color snapshot, newest wins.
            shader->set_uniform("gpu_paint_reachable_source_draw", true);
            ::glActiveTexture(GL_TEXTURE0 + kCommittedActiveRootTextureUnit);
            ::glBindTexture(GL_TEXTURE_BUFFER, src.pending_reachable_texture);
            if (gated_pending_first < src.pending_reachable_entries.size())
                ::Slic3r::GUI::paint_compute::DrawArrays(GL_TRIANGLES, GLint(gated_pending_first * 3u),
                    GLsizei((src.pending_reachable_entries.size() - gated_pending_first) * 3u));
            shader->set_uniform("gpu_paint_reachable_source_draw", false);
            ::glBindTexture(GL_TEXTURE_BUFFER, committed_active_root_sparse_draw ?
                src.committed_active_root_tbo_texture : 0u);
        } else if (pending_only && !diagnostic_only && pending_sparse_ranges) {
            // The immutable chunk map recovers the original source facet ID.
            if (!pending_draw_first.empty())
                ::Slic3r::GUI::paint_compute::MultiDrawArrays(GL_TRIANGLES, pending_draw_first.data(),
                    pending_draw_count.data(), GLsizei(pending_draw_first.size()));
            // Keep diagnostic bypass passes full-sized for independent coverage.
        } else if (source_facet_body) {
            if (indexed_body_shader != nullptr && default_body_draw &&
                !pending_only && !depth_only && !chunk_source_draw) {
                // Source order makes the integer primitive ID the exact facet.
                // The sparse overlay keeps its current centroid barycentrics.
                indexed_body_shader->start_using();
                indexed_body_shader->set_uniform("gpu_paint_source_facet_base", 0);
                indexed_body_shader->set_uniform("gpu_paint_compact_replacement_shade_skip",
                    compact_source_shade_skip);
                indexed_body_shader->set_uniform("view_model_matrix",
                    view_matrix * trafo_matrix);
                indexed_body_shader->set_uniform("projection_matrix",
                    projection_matrix);
                indexed_body_shader->set_uniform("volume_world_matrix",
                    trafo_matrix);
                indexed_body_shader->set_uniform("view_normal_matrix",
                    view_normal_matrix);
                indexed_body_shader->set_uniform("z_range",
                    indexed_body_guides->z_range);
                indexed_body_shader->set_uniform("clipping_plane",
                    clipping_plane);
                indexed_body_shader->set_uniform("volume_mirrored",
                    trafo_matrix.matrix().determinant() < 0.0);
                indexed_body_shader->set_uniform("slope.actived",
                    indexed_body_guides->slope_active);
                indexed_body_shader->set_uniform("slope.normal_z",
                    indexed_body_guides->slope_normal_z);
                indexed_body_shader->set_uniform("slope.volume_world_normal_matrix",
                    indexed_body_guides->slope_world_normal_matrix);
                indexed_body_shader->set_uniform("gpu_height_preview_enabled",
                    indexed_body_guides->height_hover_active);
                indexed_body_shader->set_uniform("gpu_height_preview_z",
                    indexed_body_guides->height_hover_z);
                indexed_body_shader->set_uniform("uniform_color",
                    gpu_palette_color(palette, 0));
                indexed_body_shader->set_uniform(
                    "gpu_paint_flat_body_diagnostic",
                    flat_body_diagnostic);
                indexed_body_shader->set_uniform("gpu_paint_root_display_enabled",
                    root_display_active);
                indexed_body_shader->set_uniform("gpu_paint_root_display_buffer",
                    static_cast<int>(kRootDisplayTextureUnit));
                if (root_display_active) {
                    indexed_body_shader->set_uniform("facet_state_color_count",
                        std::min<int>(int(palette.size()), kFacetStateColorCapacity));
                    for (int idx = 0; idx < kFacetStateColorCapacity; ++idx) {
                        const std::string name = "facet_state_colors[" +
                            std::to_string(idx) + "]";
                        indexed_body_shader->set_uniform(name.c_str(),
                            gpu_palette_color(palette, idx));
                    }
                }
                indexed_body_shader->set_uniform("gpu_paint_source_facet_normal_buffer",
                    static_cast<int>(kSourceFacetNormalTextureUnit));
                const GLint position_id =
                    indexed_body_shader->get_attrib_location("v_position");
                ::Slic3r::GUI::paint_compute::BindBuffer(GL_ARRAY_BUFFER, src.source_position_buffer);
                ::glVertexAttribPointer(position_id, 3, GL_FLOAT, GL_FALSE,
                    3 * sizeof(float), nullptr);
                ::glEnableVertexAttribArray(position_id);
                ::Slic3r::GUI::paint_compute::BindBuffer(GL_ELEMENT_ARRAY_BUFFER,
                    src.source_facet_index_buffer);
                // The fallback is for this indexed submission alone. A stale
                // error from an earlier scene pass must not force Page drawing.
                for (int i = 0; i < 16 && ::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR; ++i) {}
                draw_indexed_source_ranges(src, indexed_body_shader, indexed_source_plan);
                const GLenum indexed_error = ::Slic3r::GUI::paint_compute::GetError();
                indexed_body_shader->set_uniform("gpu_paint_source_facet_base", 0);
                ::glDisableVertexAttribArray(position_id);
                ::Slic3r::GUI::paint_compute::BindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0u);
                shader->start_using();
                if (indexed_error == GL_NO_ERROR) {
                    indexed_body_drawn = true;
                    compact_source_shade_used = compact_source_shade_skip;
                } else {
                    // A rejected indexed command cannot authorize Uniform
                    // root elision. Recover this complete body through the
                    // original draw, then let Page resolve every root.
                    root_display_active = false;
                    compact_mixed_draw = false;
                    compact_tree_draw = false;
                    provisional_preview = false;
                    root_display_reason = "indexed_draw_error";
                    shader->set_uniform(
                        "gpu_paint_root_display_enabled", false);
                    ::Slic3r::GUI::paint_compute::DrawArrays(GL_TRIANGLES, 0, src.index_count);
                    if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR)
                        archive_draw_okay = false;
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_indexed_body"
                            << " result=fallback mesh_idx=" << src.mesh_idx
                            << " gl_error=" << indexed_error
                            << " old_body_ok=" << archive_draw_okay;
                    });
                }
            } else if (!pending_only && !depth_only && source_body_ranges_valid) {
                ::Slic3r::GUI::paint_compute::MultiDrawArrays(GL_TRIANGLES, source_body_first.data(),
                    source_body_count.data(),
                    static_cast<GLsizei>(source_body_first.size()));
            } else {
                ::Slic3r::GUI::paint_compute::DrawArrays(GL_TRIANGLES, 0, src.index_count);
            }
        } else {
            const GLint position_id = shader->get_attrib_location("v_position");
            if (position_id != -1) {
                ::Slic3r::GUI::paint_compute::BindBuffer(GL_ARRAY_BUFFER, src.source_position_buffer);
                ::glVertexAttribPointer(position_id, 3, GL_FLOAT, GL_FALSE,
                                        3 * sizeof(float), nullptr);
                ::glEnableVertexAttribArray(position_id);
                ::Slic3r::GUI::paint_compute::BindBuffer(GL_ELEMENT_ARRAY_BUFFER,
                               src.source_facet_index_buffer);
                ::Slic3r::GUI::paint_compute::DrawElements(GL_TRIANGLES, src.index_count, GL_UNSIGNED_INT,
                                 nullptr);
                ::glDisableVertexAttribArray(position_id);
            }
        }
        if (chunk_source_draw) {
            shader->set_uniform("gpu_paint_chunk_source_draw", false);
            ::glActiveTexture(GL_TEXTURE0 + kCommittedActiveRootTextureUnit);
            ::glBindTexture(GL_TEXTURE_BUFFER,
                committed_active_root_sparse_draw ? src.committed_active_root_tbo_texture : 0u);
        }
        if (pending_only && regional_source_depth) {
            ::glScissor(pending_scissor_box[0], pending_scissor_box[1],
                pending_scissor_box[2], pending_scissor_box[3]);
            ::glDisable(GL_SCISSOR_TEST);
        }
        shader->set_uniform("gpu_paint_pending_only_draw", false);
        shader->set_uniform("gpu_paint_source_depth_only", false);
        shader->set_uniform("gpu_paint_default_body_draw", false);
        if (depth_only) {
            ::glColorMask(depth_only_color_mask[0], depth_only_color_mask[1],
                          depth_only_color_mask[2], depth_only_color_mask[3]);
            pending_binding.restore_count(src);
        }
        if (pending_blend_was_enabled) ::glEnable(GL_BLEND);
        if (source_facet_body) shader->set_uniform("gpu_paint_archive_enabled", archive_cache != nullptr);
        if (!pending_only && !depth_only &&
            transient_body_cache_context && !provisional_preview) {
            src.hover_frame_cache_valid = false;
            src.clear_color_certificate();
            if (ensure_hover_frame_cache(src, transient_body_viewport[2],
                    transient_body_viewport[3], transient_body_samples) &&
                blit_hover_frame_cache(src, transient_body_viewport,
                                      transient_body_framebuffer, true)) {
                src.hover_frame_cache_signature = transient_body_signature;
                src.hover_frame_cache_transient_body = true;
                src.hover_frame_cache_height_composite = false;
                src.hover_frame_cache_legacy_baseline = false;
                src.hover_frame_cache_source_surface_depth = source_surface_depth;
                src.hover_frame_cache_inherited_source_depth = false;
                src.hover_frame_cache_archive_revision = 0u;
                src.hover_frame_cache_archive_root_count = 0u;
                src.hover_frame_cache_archive_roots_drawn = 0u;
                src.hover_frame_cache_archive_complete = false;
                src.hover_frame_cache_adoption_receipt = {};
                src.hover_frame_cache_valid = true;
                ++src.hover_frame_cache_capture_count;
            }
        }
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0u);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_ARRAY_BUFFER, 0u);
        if (source_surface_depth) {
            ::glDepthFunc(overlay_sparse_depth_func);
            ::glDepthMask(GL_FALSE);
            ::glDisable(GL_POLYGON_OFFSET_FILL);
        } else {
            ::glEnable(GL_POLYGON_OFFSET_FILL);
            ::glPolygonOffset(kFacetOverlayPolygonOffsetFactor,
                              kFacetOverlayPolygonOffsetUnits);
        }

        shader->set_uniform("gpu_paint_use_source_mesh_buffer", true);
        shader->set_uniform("show_wireframe", show_wireframe);
        shader->set_uniform("persistent_hierarchy_preview_enabled", true);
        shader->set_uniform(
            "persistent_hierarchy_inherited_overlay_enabled",
            inherited_overlay);
    };

    if (src.lightweight_overlay) {
        overlay_depth_test_was_enabled = ::glIsEnabled(GL_DEPTH_TEST);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DEPTH_FUNC, &overlay_depth_func_was);
        ::glGetBooleanv(GL_DEPTH_WRITEMASK, &overlay_depth_write_was_enabled);
        ::glGetBooleanv(GL_COLOR_WRITEMASK, overlay_color_mask_was);
        ::glEnable(GL_DEPTH_TEST);
        ::glDepthFunc(overlay_sparse_depth_func);
        ::glDepthMask(source_surface_depth ? GL_FALSE : GL_TRUE);
        ::glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        overlay_depth_state_isolated = true;

        // A complete surface has no material-dependent depth bias. Preserve
        // the overlay offset only when composing with an inherited/legacy body.
        const GLboolean polygon_offset_fill_was_enabled =
            ::glIsEnabled(GL_POLYGON_OFFSET_FILL);
        GLfloat previous_polygon_offset_factor = 0.0f;
        GLfloat previous_polygon_offset_units = 0.0f;
        ::glGetFloatv(GL_POLYGON_OFFSET_FACTOR,
                      &previous_polygon_offset_factor);
        ::glGetFloatv(GL_POLYGON_OFFSET_UNITS,
                      &previous_polygon_offset_units);
        if (source_surface_depth) {
            ::glDisable(GL_POLYGON_OFFSET_FILL);
        } else {
            ::glEnable(GL_POLYGON_OFFSET_FILL);
            ::glPolygonOffset(kFacetOverlayPolygonOffsetFactor,
                              kFacetOverlayPolygonOffsetUnits);
        }

        ::Slic3r::GUI::paint_compute::BindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        draw_start = std::chrono::steady_clock::now();
        static const bool paired_probe_enabled = [] {
            const char* value = std::getenv("CREALITY_GPU_PAINT_PAIRED_PAGE_DRAW");
            return !value || std::strcmp(value, "0") != 0;
        }();
        // The first query still checks the active COW/base layers against the
        // pinned primary cache. Parent batches can then be checked and drawn
        // while resident, also during a live stroke or height preview. The
        // fault shader disables immediate height colour, so it must continue
        // to validate the underlying exact Page lookup in that preview.
        if (paired_probe_enabled && !compact_tree_draw &&
            !provisional_preview && canonical_archive_parent && live_hierarchy_paint_only &&
            draw_working_sparse_roots && cow_parent_sparse_vertex_count != 0 &&
            !draw_committed_active_roots && !skip_cached_canonical_parent_roots &&
            !cached_pending_composite && !immediate_pending &&
            // A cold immutable-baseline FBO capture needs the same fault
            // evidence as an ordinary visible draw. Probe each resident batch
            // immediately before drawing it, including capture-only recursion;
            // excluding that recursion caused two complete streaming sweeps.
            !inherited_overlay && !show_wireframe &&
            !stable_frame_cache_restored && !persistent_hierarchy_lod_heatmap_requested() &&
            !persistent_hierarchy_error_color_requested() &&
            gpu_paint_hierarchy_fault_probe_should_begin(src.hierarchy_lookup_fault_query,
                hierarchy_view.publication_serial, hierarchy_view.working_revision, hierarchy_view.logical_hash)) {
            const auto plan_started = std::chrono::steady_clock::now();
            try {
                if (compact_mixed_draw) {
                    uint32_t batches = 0u;
                    bool complete = true;
                    for (const auto& range :
                         src.root_display_projection->mixed_ranges) {
                        uint32_t first = range[0];
                        while (first < range[1]) {
                            if (batches >=
                                GpuPaintHierarchyLookupFaultQuery::max_segments - 1u) {
                                complete = false;
                                break;
                            }
                            const uint32_t count =
                                archive_cache->plan_draw(first, range[1]);
                            if (count == 0u) { complete = false; break; }
                            first += count;
                            ++batches;
                        }
                        if (!complete) break;
                    }
                    planned_probe_batches = complete ? batches : 0u;
                } else {
                    planned_probe_batches = archive_cache->plan_batch_count(
                        GpuPaintHierarchyLookupFaultQuery::max_segments - 1u,
                        parent_draw_access);
                }
            } catch (const std::bad_alloc&) { planned_probe_batches = 0u; }
            archive_plan_us = elapsed_us_since(plan_started);
            paired_probe_fallback = planned_probe_batches != 0u ?
                "query_unavailable" : "batch_limit_or_plan_unavailable";
        }
        begin_draw_queries(persistent_hierarchy_preview && !compact_tree_draw &&
            !provisional_preview && (!live_hierarchy_paint_only || sparse_hierarchy_geometry_present),
            planned_probe_batches + 1u);
        HierarchyLookupFaultQueryScope hierarchy_fault_query_scope(
            src, frame_hierarchy_fault_query_active);
        paired_archive_probe = frame_hierarchy_fault_query_active && planned_probe_batches != 0u &&
            src.hierarchy_lookup_fault_query.segment_count == planned_probe_batches + 1u;
        if (paired_archive_probe) paired_probe_fallback = "none";
        else if (!frame_hierarchy_fault_query_active) paired_probe_fallback = "probe_not_active";
        defer_archive_probe = paired_archive_probe;
        if (hierarchy_fault_query_scope.active()) {
            drawing_fault_probe = true;
            drain_stale_hierarchy_lookup_gl_errors();
            GLboolean color_mask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
            GLboolean depth_mask = GL_TRUE;
            ::glGetBooleanv(GL_COLOR_WRITEMASK, color_mask);
            ::glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
            ::glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
            ::glDepthMask(GL_FALSE);
            shader->set_uniform("persistent_hierarchy_fault_probe_only", true);
            // The uncached body has not been drawn yet. Probe potential visible
            // roots with LEQUAL, without writing depth; EQUAL would otherwise
            // hide lookup faults behind the still-empty model depth buffer.
            if (source_surface_depth) ::glDepthFunc(GL_LEQUAL);
            if (live_hierarchy_paint_only) {
                if (hierarchy_view.cow_override) {
                    shader->set_uniform(
                        "persistent_hierarchy_cow_override_enabled", true);
                    shader->set_uniform(
                        "persistent_hierarchy_page_capacity",
                        static_cast<int>(hierarchy_view.page_capacity));
                }
                draw_sparse_hierarchy_layers();
            } else {
                ::Slic3r::GUI::paint_compute::DrawArrays(GL_TRIANGLES, 0, src.index_count);
            }
            if (source_surface_depth) ::glDepthFunc(overlay_sparse_depth_func);
            if (!archive_draw_okay || !consume_hierarchy_lookup_gl_operation_errors())
                hierarchy_fault_query_scope.mark_probe_failed();
            if (paired_archive_probe) hierarchy_fault_query_scope.end_segment();
            else hierarchy_fault_query_scope.finish();
            shader->set_uniform("persistent_hierarchy_fault_probe_only", false);
            ::glColorMask(color_mask[0], color_mask[1], color_mask[2], color_mask[3]);
            ::glDepthMask(depth_mask);
        }
        drawing_fault_probe = false;
        defer_archive_probe = false;
        if (paired_archive_probe) archive_probe_scope = &hierarchy_fault_query_scope;
        // Do this before color replacement and outside the visible coverage
        // query. Keep it inside the GPU timer so the real added cost is measured.
        draw_sparse_default_body(false, false, true);
        if (inherited_pending_source_depth && rebuild_source_surface_depth) {
            const bool copied = blit_hover_frame_cache(src, hover_cache_viewport,
                hover_cache_draw_framebuffer, true, true, nullptr, true,
                false);
            // The committed color remains untouched. Upgrade only its depth
            // attachment, keyed by the same camera/Store signature, so later
            // drag frames can restore source visibility without 8M more draws.
            if (copied && src.hover_frame_cache_valid)
                src.hover_frame_cache_inherited_source_depth = true;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_inherited_source_depth"
                    << " mesh_idx=" << src.mesh_idx
                    << " stroke_id=" << diagnostic_stroke_id
                    << " result=" << (src.hover_frame_cache_inherited_source_depth ?
                        "cached" : "copy_failed")
                    << " source_facets=" << src.source_facet_count
                    << " cache_signature=" << hover_cache_signature;
            });
        }
        const bool visible_draw_expected =
            !live_hierarchy_paint_only || draw_sparse_default_model_body ||
            draw_pending_over_cached_baseline || sparse_hierarchy_geometry_present;
        // GL_SAMPLES_PASSED cannot nest. The optional coverage diagnostic is
        // omitted on this one segmented-probe frame, never the fault checks.
        const bool coverage_query_active = visible_draw_expected && !paired_archive_probe &&
            begin_render_coverage_query(
                src, diagnostic_stroke_id, live_render_input_signature,
                hierarchy_view);
        frame_coverage_query_active = coverage_query_active;
        const uint64_t archive_roots_before_visible = archive_roots_drawn;
        const uint64_t archive_batches_before_visible = archive_draw_batches;
        const uint64_t archive_probe_roots_before_visible = archive_probe_roots;
        const uint64_t archive_probe_batches_before_visible = archive_probe_batches;
        draw_sparse_default_body();
        if (live_hierarchy_paint_only) {
            // The source default-body pass above (or the restored stable
            // frame) owns the implicit-default surface. Draw only canonical
            // committed roots and, while a stroke is active, the two possible
            // COW delta lists over it. Both READY roots and Pending use the
            // source-facet positions, so compare both at the same unbiased
            // depth without letting either material pass move that surface.
            if (inherited_ready_page_delta) {
                ::glDepthFunc(GL_EQUAL);
                ::glDepthMask(GL_FALSE);
                ::glDisable(GL_POLYGON_OFFSET_FILL);
            }
            if (hierarchy_view.cow_override) {
                shader->set_uniform(
                    "persistent_hierarchy_cow_override_enabled", true);
                shader->set_uniform("persistent_hierarchy_page_capacity",
                                    static_cast<int>(hierarchy_view.page_capacity));
            }
            draw_sparse_hierarchy_layers();
            if (inherited_ready_page_delta) {
                ::glDepthFunc(overlay_sparse_depth_func);
                ::glDepthMask(GL_TRUE);
                ::glEnable(GL_POLYGON_OFFSET_FILL);
                ::glPolygonOffset(kFacetOverlayPolygonOffsetFactor,
                                  kFacetOverlayPolygonOffsetUnits);
            }
            if (hierarchy_view.cow_override) {
                shader->set_uniform(
                    "persistent_hierarchy_cow_override_enabled", false);
                shader->set_uniform("persistent_hierarchy_page_capacity",
                                    hierarchy_base_page_capacity);
            }
        }
        if (!live_hierarchy_paint_only) {
            if (full_mesh_cow_atomic_resolve) {
                // Resolve base and COW state in the same fragment invocation.
                // The shader's root directory selects an override when present
                // and otherwise reads the immutable base hierarchy. No visible
                // equal-depth second pass can overwrite the current stroke.
                shader->set_uniform(
                    "persistent_hierarchy_cow_override_enabled", true);
                shader->set_uniform("persistent_hierarchy_page_capacity",
                                    static_cast<int>(hierarchy_view.page_capacity));
                shader->set_uniform("gpu_paint_cow_sparse_draw", false);
                shader->set_uniform("gpu_paint_cow_parent_sparse_draw", false);
            }
            ::Slic3r::GUI::paint_compute::DrawArrays(GL_TRIANGLES, 0, src.index_count);
            if (full_mesh_cow_atomic_resolve) {
                shader->set_uniform(
                    "persistent_hierarchy_cow_override_enabled", false);
                shader->set_uniform("persistent_hierarchy_page_capacity",
                                    hierarchy_base_page_capacity);
                shader->set_uniform("gpu_paint_cow_sparse_draw", false);
                shader->set_uniform("gpu_paint_cow_parent_sparse_draw", false);
            }
        }
        if (paired_archive_probe) {
            if (!archive_draw_okay) hierarchy_fault_query_scope.mark_probe_failed();
            hierarchy_fault_query_scope.finish();
            archive_probe_scope = nullptr;
        }
        // Pending input can extend beyond the READY roots. The imported
        // composed cache supplied only color; compare Pending against the
        // unbiased source depth just rebuilt in this frame, without moving it.
        if (inherited_pending_source_depth) {
            ::glDepthFunc(GL_EQUAL);
            ::glDepthMask(GL_FALSE);
            ::glDisable(GL_POLYGON_OFFSET_FILL);
        }
        draw_sparse_default_body(true);
        if (inherited_pending_source_depth) {
            ::glDepthFunc(overlay_sparse_depth_func);
            ::glDepthMask(GL_TRUE);
            ::glEnable(GL_POLYGON_OFFSET_FILL);
            ::glPolygonOffset(kFacetOverlayPolygonOffsetFactor,
                              kFacetOverlayPolygonOffsetUnits);
        }
        visible_archive_roots = (archive_roots_drawn - archive_roots_before_visible) -
            (archive_probe_roots - archive_probe_roots_before_visible);
        visible_archive_batches = (archive_draw_batches - archive_batches_before_visible) -
            (archive_probe_batches - archive_probe_batches_before_visible);
        end_render_coverage_query(src, coverage_query_active);
        end_render_timer_query(src, frame_gpu_timer_query_active);
        draw_end = std::chrono::steady_clock::now();

        // Probe after the visible coverage/timer queries have ended. Each pass
        // has identical input and geometry; change one rejection rule at a time.
        // Expensive hierarchy/page traversal is disabled by the pending body.
        if (source_surface_depth && immediate_pending && !committed_baseline_only &&
            !src.pending_reachable_complete &&
            begin_pending_composite_probe(src, diagnostic_stroke_id, stable_frame_cache_restored,
                pending_probe_shader_supported)) {
            auto& probe = src.pending_composite_probe;
            const int modes[5] = {0, 1, 2, 0, 3};
            const GLenum depths[5] = {GL_EQUAL, GL_EQUAL, GL_EQUAL, GL_LEQUAL, GL_LESS};
            GLboolean color_mask[4]{};
            ::glGetBooleanv(GL_COLOR_WRITEMASK, color_mask);
            ::glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
            ::glDepthMask(GL_FALSE);
            bool okay = true;
            for (size_t i = 0; i < probe.ids.size(); ++i) {
                shader->set_uniform("gpu_paint_pending_probe_mode", modes[i]);
                ::glDepthFunc(depths[i]);
                if (!consume_hierarchy_lookup_gl_operation_errors()) { okay = false; break; }
                ::glBeginQuery(GL_SAMPLES_PASSED, probe.ids[i]);
                if (!consume_hierarchy_lookup_gl_operation_errors()) { okay = false; break; }
                draw_sparse_default_body(true, true);
                ::glEndQuery(GL_SAMPLES_PASSED);
                if (!consume_hierarchy_lookup_gl_operation_errors()) { okay = false; break; }
            }
            shader->set_uniform("gpu_paint_pending_probe_mode", 0);
            ::glDepthFunc(overlay_sparse_depth_func);
            ::glColorMask(color_mask[0], color_mask[1], color_mask[2], color_mask[3]);
            probe.pending = okay;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_pending_composite_probe_submit policy=coverage_differential_v1"
                    << " regional_depth=" << PaintProfiling::bool_flag(regional_source_depth)
                    << " mesh_idx=" << src.mesh_idx << " stroke_id=" << diagnostic_stroke_id
                    << " render_count=" << src.gpu_render_count
                    << " stage=" << (probe.stage == 1u ? "drag" : "queued")
                    << " cached=" << PaintProfiling::bool_flag(stable_frame_cache_restored)
                    << " result=" << (okay ? "submitted" : "query_failed")
                    << " probe_passes=5 max_batches_per_stroke=2"
                    << " source_facet_limit=1000000 input_record_limit=512 gpu_wait=0";
            });
        }

        ::glPolygonOffset(previous_polygon_offset_factor,
                          previous_polygon_offset_units);
        if (polygon_offset_fill_was_enabled == GL_TRUE)
            ::glEnable(GL_POLYGON_OFFSET_FILL);
        else
            ::glDisable(GL_POLYGON_OFFSET_FILL);
        ::glColorMask(overlay_color_mask_was[0], overlay_color_mask_was[1],
                      overlay_color_mask_was[2], overlay_color_mask_was[3]);
        ::glDepthMask(overlay_depth_write_was_enabled);
        ::glDepthFunc(overlay_depth_func_was);
        if (overlay_depth_test_was_enabled == GL_FALSE)
            ::glDisable(GL_DEPTH_TEST);
    } else {
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_ARRAY_BUFFER, src.vertex_vbo);

        const GLint position_id = shader->get_attrib_location("v_position");
        if (position_id != -1) {
            ::glVertexAttribPointer(position_id, 3, GL_FLOAT, GL_FALSE, sizeof(GpuPaintVertex), reinterpret_cast<const void*>(offsetof(GpuPaintVertex, position)));
            ::glEnableVertexAttribArray(position_id);
        }

        const GLint barycentric_id = shader->get_attrib_location("v_barycentric");
        if (barycentric_id != -1) {
            ::glVertexAttribPointer(barycentric_id, 3, GL_FLOAT, GL_FALSE, sizeof(GpuPaintVertex), reinterpret_cast<const void*>(offsetof(GpuPaintVertex, barycentric)));
            ::glEnableVertexAttribArray(barycentric_id);
        }

        const GLint source_facet_id = shader->get_attrib_location("v_source_facet");
        if (source_facet_id != -1) {
            ::glVertexAttribPointer(source_facet_id, 1, GL_FLOAT, GL_FALSE, sizeof(GpuPaintVertex), reinterpret_cast<const void*>(offsetof(GpuPaintVertex, source_facet)));
            ::glEnableVertexAttribArray(source_facet_id);
        }

        ::Slic3r::GUI::paint_compute::BindBuffer(GL_ELEMENT_ARRAY_BUFFER, src.index_ibo);
        draw_start = std::chrono::steady_clock::now();
        begin_draw_queries(persistent_hierarchy_preview);
        HierarchyLookupFaultQueryScope hierarchy_fault_query_scope(
            src, frame_hierarchy_fault_query_active);
        if (hierarchy_fault_query_scope.active()) {
            drain_stale_hierarchy_lookup_gl_errors();
            GLboolean color_mask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
            GLboolean depth_mask = GL_TRUE;
            ::glGetBooleanv(GL_COLOR_WRITEMASK, color_mask);
            ::glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
            ::glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
            ::glDepthMask(GL_FALSE);
            shader->set_uniform("persistent_hierarchy_fault_probe_only", true);
            ::Slic3r::GUI::paint_compute::DrawElements(GL_TRIANGLES, src.index_count, GL_UNSIGNED_INT, nullptr);
            if (!consume_hierarchy_lookup_gl_operation_errors())
                hierarchy_fault_query_scope.mark_probe_failed();
            hierarchy_fault_query_scope.finish();
            shader->set_uniform("persistent_hierarchy_fault_probe_only", false);
            ::glColorMask(color_mask[0], color_mask[1], color_mask[2], color_mask[3]);
            ::glDepthMask(depth_mask);
        }
        const bool coverage_query_active = begin_render_coverage_query(
            src, diagnostic_stroke_id, live_render_input_signature,
            hierarchy_view);
        frame_coverage_query_active = coverage_query_active;
        ::Slic3r::GUI::paint_compute::DrawElements(GL_TRIANGLES, src.index_count, GL_UNSIGNED_INT, nullptr);
        end_render_coverage_query(src, coverage_query_active);
        end_render_timer_query(src, frame_gpu_timer_query_active);
        draw_end = std::chrono::steady_clock::now();
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

        if (source_facet_id != -1)
            ::glDisableVertexAttribArray(source_facet_id);
        if (barycentric_id != -1)
            ::glDisableVertexAttribArray(barycentric_id);
        if (position_id != -1)
            ::glDisableVertexAttribArray(position_id);

        ::Slic3r::GUI::paint_compute::BindBuffer(GL_ARRAY_BUFFER, 0);
    }
    shader->set_uniform("gpu_paint_root_display_enabled", false);
    shader->set_uniform("gpu_paint_compact_mixed_draw", false);
    if (src.compact_mixed_group_tail_texture) {
        ::glActiveTexture(GL_TEXTURE0 + kCompactMixedGroupTailTextureUnit);
        ::glBindTexture(GL_TEXTURE_BUFFER, 0);
    }
    ::glActiveTexture(GL_TEXTURE0 + kCompactMixedGroupTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, 0);
    ::glActiveTexture(GL_TEXTURE0 + kRootDisplayTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, 0);
    ::glActiveTexture(GL_TEXTURE0 + kCommittedActiveRootTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, 0);
    ::glActiveTexture(GL_TEXTURE0 + kSourceFacetNormalTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, 0);
    ::glActiveTexture(
        GL_TEXTURE0 + kPersistentHierarchyCowParentOverrideTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, 0);
    ::glActiveTexture(GL_TEXTURE0 + kPersistentHierarchyCowOverrideTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, 0);
    ::glActiveTexture(GL_TEXTURE0 + kPersistentHierarchySlotTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, 0);
    ::glActiveTexture(GL_TEXTURE0 + kPersistentHierarchyChildTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, 0);
    ::glActiveTexture(GL_TEXTURE0 + kPersistentHierarchyRootTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, 0);
    ::glActiveTexture(GL_TEXTURE0 + kSourceFacetIndexTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, 0);
    ::glActiveTexture(GL_TEXTURE0 + kSourcePositionTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, 0);
    ::glActiveTexture(GL_TEXTURE0 + kDomainCellStateTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, 0);
    ::glActiveTexture(GL_TEXTURE0 + kDomainFacetDescTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, 0);
    ::glActiveTexture(GL_TEXTURE0 + kFacetStateTextureUnit);
    ::glBindTexture(GL_TEXTURE_BUFFER, 0);
    ::glActiveTexture(GL_TEXTURE0);

    shader->set_uniform("gpu_paint_centroid_surface_position", false);
    shader->set_uniform("gpu_paint_archive_enabled", false);
    shader->set_uniform("gpu_paint_parent_only_residency", false);
    shader->set_uniform("gpu_paint_archive_base_draw", false);
    shader->set_uniform("persistent_hierarchy_cow_parent_archive_block_count", 0);
    shader->set_uniform("use_facet_state_buffer", false);
    shader->set_uniform("use_domain_state_buffer", false);
    shader->set_uniform("persistent_hierarchy_preview_enabled", false);
    shader->set_uniform("persistent_hierarchy_inherited_overlay_enabled", false);
    shader->set_uniform("gpu_paint_use_source_mesh_buffer", false);
    shader->set_uniform("gpu_paint_default_body_draw", false);
    shader->set_uniform("gpu_paint_cow_sparse_draw", false);
    shader->set_uniform("gpu_paint_cow_parent_sparse_draw", false);
    shader->set_uniform("gpu_paint_committed_sparse_draw", false);

    const uint64_t captured_archive_revision = archive_cache && archive_cache->archive ?
        archive_cache->archive->revision : 0u;
    const uint64_t captured_archive_root_count = archive_cache && archive_cache->archive ?
        static_cast<uint64_t>(archive_cache->archive->roots.size()) : 0u;
    const uint64_t captured_archive_physical_roots_drawn = archive_cache ?
        visible_archive_roots +
            ((compact_mixed_draw || compact_tree_draw) ?
                src.root_display_projection->uniform_roots : 0u) : 0u;
    // Same-value handoff can fold explicit default roots in the target archive.
    // Qualify a complete actual draw with the sealed value coverage, retaining
    // its physical submission count separately from target root-list coverage.
    const bool captured_compact_value_coverage = compact_tree_draw &&
        root_display_active && source_surface_depth && indexed_body_drawn &&
        !provisional_preview && archive_draw_okay &&
        !src.hierarchy_lookup_fault_latched && archive_cache && archive_cache->archive &&
        compact_value_draw_coverage_complete(src, *archive_cache->archive, hierarchy_view, visible_archive_roots);
    GpuPaintRenderProducerCertificate actual_producer;
    if (captured_compact_value_coverage && page_native_committed_archive &&
        !immediate_pending && !immediate_height && !live_hierarchy_working_preview &&
        !inherited_overlay && !show_wireframe && observation_binding && observation_binding->valid() &&
        observation_binding->facets==src.source_facet_count &&
        observation_binding->page==gpu_paint_render_page_scalars(page_baseline,
            observation_binding->page[12],observation_binding->page[13])) {
        const auto& candidate=*src.root_display_projection;
        auto& p=actual_producer;
        if (candidate.compact_build_count_source &&
            std::strcmp(candidate.compact_build_count_source,"archive_page_visits")==0)
            p.count_source=GpuPaintRenderCountSource::ArchivePageVisits;
        else if (candidate.compact_build_count_source &&
            std::strcmp(candidate.compact_build_count_source,"verified_page_walk")==0)
            p.count_source=GpuPaintRenderCountSource::VerifiedPageWalk;
        if (p.count_source!=GpuPaintRenderCountSource::None) {
            p.binding=*observation_binding;
            p.G=candidate.compact_dedup_physical_groups; p.S=candidate.coverage.groups;
            p.source_roots=candidate.coverage.source_roots;
            p.uniform_roots=candidate.coverage.uniform_roots; p.mixed_roots=candidate.coverage.mixed_roots;
            p.uploaded_label_bytes=src.root_display_uploaded_bytes;
            p.uploaded_mixed_root_bytes=src.compact_mixed_roots_uploaded_bytes;
            p.uploaded_group_bytes=src.compact_mixed_uploaded_bytes;
            p.publication_serial=hierarchy_view.publication_serial;
            p.working_revision=hierarchy_view.working_revision; p.logical_hash=hierarchy_view.logical_hash;
            p.archive_owner=uint64_t(reinterpret_cast<uintptr_t>(candidate.archive.get()));
            p.semantic_tree_owner=uint64_t(reinterpret_cast<uintptr_t>(candidate.archive->page_semantic_tree.get()));
            p.coverage_verified=captured_compact_value_coverage;
            p.source_surface_depth=source_surface_depth; p.indexed_body_drawn=indexed_body_drawn;
            p.lookup_fault_free=!src.hierarchy_lookup_fault_latched; p.available=true;
        }
    }
    if (observation && actual_producer.available) {
        observation->operation=GpuPaintRenderOperation::FreshCompactIndexed;
        observation->complete_value=true; observation->current_new_indexed_draw=true;
        observation->producer=actual_producer;
    }
    const uint64_t captured_archive_roots_drawn = captured_compact_value_coverage ?
        captured_archive_root_count : captured_archive_physical_roots_drawn;
    const bool captured_archive_complete =
        !provisional_preview && archive_draw_okay &&
        (!archive_cache || !archive_cache->archive ||
         (compact_tree_draw ? captured_compact_value_coverage :
            captured_archive_roots_drawn == captured_archive_root_count));

    if (height_composite_cache_context) {
        if (captured_archive_complete &&
            ensure_hover_frame_cache(src, transient_body_viewport[2],
                transient_body_viewport[3], transient_body_samples) &&
            blit_hover_frame_cache(src, transient_body_viewport, transient_body_framebuffer, true)) {
            src.hover_frame_cache_signature = transient_body_signature;
            src.hover_frame_cache_transient_body = false;
            src.hover_frame_cache_legacy_baseline = false;
            src.hover_frame_cache_height_composite = true;
            src.hover_frame_cache_source_surface_depth = source_surface_depth;
            src.hover_frame_cache_inherited_source_depth = false;
            src.hover_frame_cache_archive_revision = captured_archive_revision;
            src.hover_frame_cache_archive_root_count = captured_archive_root_count;
            src.hover_frame_cache_archive_roots_drawn = captured_archive_roots_drawn;
            src.hover_frame_cache_archive_complete = captured_archive_complete;
            auto& receipt = src.hover_frame_cache_adoption_receipt;
            receipt = {};
            receipt.capture_context_signature =
                transient_body_context_signature;
            receipt.height_stroke_id = height_paint_preview->stroke_id;
            receipt.height_revision = height_paint_preview->revision;
            receipt.base_commit_revision =
                src.committed_active_root_commit_revision;
            receipt.height_target_state =
                height_paint_preview->target_state;
            receipt.height_z_row = {
                height_paint_preview->z_row.x(),
                height_paint_preview->z_row.y(),
                height_paint_preview->z_row.z()};
            receipt.captured_height_composite =
                source_surface_depth && src.pending_input_words.empty();
            src.hover_frame_cache_valid = true;
            ++src.hover_frame_cache_capture_count;
        } else {
            src.hover_frame_cache_valid = false;
            src.clear_color_certificate();
            src.hover_frame_cache_height_composite = false;
            src.hover_frame_cache_transient_body = false;
            src.hover_frame_cache_legacy_baseline = false;
            src.hover_frame_cache_archive_revision = captured_archive_revision;
            src.hover_frame_cache_archive_root_count = captured_archive_root_count;
            src.hover_frame_cache_archive_roots_drawn = captured_archive_roots_drawn;
            src.hover_frame_cache_archive_complete = false;
            src.hover_frame_cache_adoption_receipt = {};
        }
    }
    bool pending_color_captured = false;
    if (!committed_baseline_only) {
        auto& color_cache = src.pending_color_cache;
        if (!provisional_preview && pending_color_cache_eligible &&
            complete_pending_composite && archive_draw_okay) {
            if (!pending_color_reused || pending_repaint_first != src.pending_input_words.size()/kGpuPaintPendingRecordTexels) {
                try {
                    // Allocate metadata before the GPU copy; publish the prefix
                    // only after both succeeded. A failed cache is just discarded.
                    auto input = src.pending_input_words;
                    if (transfer_pending_color_cache(color_cache, hover_cache_viewport,
                            hover_cache_draw_framebuffer, hover_cache_samples, true)) {
                        color_cache.input_words.swap(input);
                        color_cache.signature = hover_cache_signature;
                        color_cache.valid = true;
                        color_cache.reachable_source_draw = src.pending_reachable_complete;
                        color_cache.frame = {};
                        if (frozen_frame_owner && indexed_body_guides &&
                            !indexed_body_guides->height_hover_active && diagnostic_stroke_id != 0u) {
                            const auto base = frozen_frame_owner->page_baseline();
                            auto& frame = color_cache.frame;
                            frame.revision = base.revision;
                            frame.identity = base.semantic_identity;
                            frame.context_signature = hover_frame_cache_context_signature(src,palette,
                                trafo_matrix,view_matrix,projection_matrix,clipping_plane,show_wireframe,
                                render_backend,display_aa_enabled,hover_cache_viewport,
                                hover_cache_draw_framebuffer,hover_cache_samples,false,indexed_body_guides,
                                &frame.context_part_signatures);
                            hover_frame_cache_hash_value(frame.context_signature,background_signature);
                            hover_frame_cache_hash_value(frame.context_part_signatures[0],background_signature);
                            frame.context_without_height_guide_signature = frame.context_signature;
                            frame.stroke_id = diagnostic_stroke_id;
                            frame.lookup_fault_count = src.hierarchy_lookup_fault_count;
                            frame.viewport_width = hover_cache_viewport[2];
                            frame.viewport_height = hover_cache_viewport[3];
                            frame.framebuffer = hover_cache_draw_framebuffer;
                            frame.samples = hover_cache_samples;
                            frame.valid = base.valid() && src.canonical_frame_cache_scope_isolated;
                        }
                        pending_color_captured = true;
                    } else color_cache.valid = false;
                } catch (const std::bad_alloc&) { color_cache.valid = false; }
            }
        } else color_cache.valid = false;
    }
    bool hover_cache_captured = false;
    uint64_t hover_cache_capture_us = 0u;
    if (!archive_draw_okay) {
        src.hover_frame_cache_valid = false;
        src.clear_color_certificate();
    }
    if (stable_frame_cache_capture_requested && !captured_archive_complete) {
        src.hover_frame_cache_valid = false;
        src.clear_color_certificate();
        src.hover_frame_cache_height_composite = false;
        src.hover_frame_cache_transient_body = false;
        src.hover_frame_cache_legacy_baseline = false;
        src.hover_frame_cache_archive_revision = captured_archive_revision;
        src.hover_frame_cache_archive_root_count = captured_archive_root_count;
        src.hover_frame_cache_archive_roots_drawn = captured_archive_roots_drawn;
        src.hover_frame_cache_archive_complete = false;
        src.hover_frame_cache_adoption_receipt = {};
    }
    if (stable_frame_cache_capture_requested && captured_archive_complete) {
        const auto cache_capture_started = std::chrono::steady_clock::now();
        if (ensure_hover_frame_cache(
                src, hover_cache_viewport[2], hover_cache_viewport[3],
                hover_cache_samples) &&
            blit_hover_frame_cache(src, hover_cache_viewport,
                                   hover_cache_draw_framebuffer, true)) {
            src.hover_frame_cache_signature = hover_cache_signature;
            src.hover_frame_cache_valid = true;
            src.hover_frame_cache_legacy_baseline = false;
            src.hover_frame_cache_transient_body = false;
            src.hover_frame_cache_height_composite = false;
            src.hover_frame_cache_source_surface_depth = source_surface_depth;
            src.hover_frame_cache_inherited_source_depth = false;
            src.hover_frame_cache_archive_revision = captured_archive_revision;
            src.hover_frame_cache_archive_root_count = captured_archive_root_count;
            src.hover_frame_cache_archive_roots_drawn = captured_archive_roots_drawn;
            src.hover_frame_cache_archive_complete = captured_archive_complete;
            src.hover_frame_cache_adoption_receipt = {};
            ++src.hover_frame_cache_capture_count;
            if (actual_producer.available) {
                GpuPaintCachedColorCertificate cert;
                cert.producer=actual_producer; cert.capture_count=src.hover_frame_cache_capture_count;
                cert.signature=src.hover_frame_cache_signature; cert.capture_context=hover_cache_context_signature;
                cert.storage_fbo=src.hover_frame_cache_fbo;
                cert.storage_color_renderbuffer=src.hover_frame_cache_color_renderbuffer;
                cert.storage_depth_renderbuffer=src.hover_frame_cache_depth_stencil_renderbuffer;
                cert.width=src.hover_frame_cache_width; cert.height=src.hover_frame_cache_height;
                cert.samples=src.hover_frame_cache_samples; cert.available=true;
                (void)src.store_color_certificate(cert); // Optional quota failure leaves the captured painting valid.
            }
            hover_cache_captured = true;
        } else {
            src.hover_frame_cache_valid = false;
            src.clear_color_certificate();
            src.hover_frame_cache_height_composite = false;
            src.hover_frame_cache_transient_body = false;
            src.hover_frame_cache_legacy_baseline = false;
            src.hover_frame_cache_archive_revision = captured_archive_revision;
            src.hover_frame_cache_archive_root_count = captured_archive_root_count;
            src.hover_frame_cache_archive_roots_drawn = captured_archive_roots_drawn;
            src.hover_frame_cache_archive_complete = false;
            src.hover_frame_cache_adoption_receipt = {};
        }
        hover_cache_capture_us = elapsed_us_since(cache_capture_started);
    }

    if (canonical_archive_parent && archive_draw_batches != 0u &&
        (!skip_cached_canonical_parent_roots || parent_page_origin_reuse)) {
        const auto& identity = archive_cache->archive->canonical_source->receipt().identity();
        const bool first_store_draw = src.paged_full_draw_identity != identity.structure_hash;
        src.paged_full_draw_identity = identity.structure_hash;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_paged_store_draw"
                << " cache_policy=committed_color_regional_live_source_depth_v9"
                << " mesh_idx=" << src.mesh_idx << " stroke_id=" << diagnostic_stroke_id
                << " result=" << (archive_draw_okay ? "submitted" : "rejected")
                << " first_store_draw=" << PaintProfiling::bool_flag(first_store_draw)
                << " structure_hash=" << identity.structure_hash
                << " source_facets=" << src.source_facet_count
                << " batches=" << archive_draw_batches << " roots_submitted=" << archive_roots_drawn
                << " render_count=" << src.gpu_render_count
                << " archive_revision=" << archive_cache->archive->revision
                << " publication_serial=" << hierarchy_view.publication_serial
                << " working_revision=" << hierarchy_view.working_revision
                << " page_draw_trace=" << PaintProfiling::bool_flag(gpu_paint_page_draw_trace_enabled())
                << " ensure_cpu_us=" << archive_cache->timing.ensure_us - cache_timing_before.ensure_us
                << " draw_plan_cpu_us=" << archive_cache->timing.plan_cpu_us - cache_timing_before.plan_cpu_us
                << " block_load_cpu_us=" << archive_cache->timing.block_load_us - cache_timing_before.block_load_us
                << " payload_upload_call_us=" << archive_cache->timing.payload_call_us - cache_timing_before.payload_call_us
                << " directory_update_call_us=" << archive_cache->timing.directory_call_us - cache_timing_before.directory_call_us
                << " gl_setup_finish_cpu_us=" << archive_cache->timing.gl_setup_finish_us - cache_timing_before.gl_setup_finish_us
                << " ensure_calls=" << archive_cache->timing.ensure_calls - cache_timing_before.ensure_calls
                << " resident_hits=" << archive_cache->timing.resident_hits - cache_timing_before.resident_hits
                << " loaded_blocks=" << archive_cache->timing.loaded_blocks - cache_timing_before.loaded_blocks
                << " payload_upload_calls=" << archive_cache->timing.payload_calls - cache_timing_before.payload_calls
                << " upload_staging_us=" << archive_cache->timing.upload_staging_us - cache_timing_before.upload_staging_us
                << " staged_bytes=" << archive_cache->timing.staged_bytes - cache_timing_before.staged_bytes
                << " upload_staging_capacity_bytes=" << archive_cache->upload_staging_bytes()
                << " upload_batch_fallbacks=" << archive_cache->timing.upload_batch_fallbacks - cache_timing_before.upload_batch_fallbacks
                << " consumer_pending_on_upload=" << archive_cache->timing.consumer_pending_on_upload - cache_timing_before.consumer_pending_on_upload
                << " consumer_ready_on_upload=" << archive_cache->timing.consumer_ready_on_upload - cache_timing_before.consumer_ready_on_upload
                << " consumer_poll_failed=" << archive_cache->timing.consumer_poll_failed - cache_timing_before.consumer_poll_failed
                << " directory_update_calls=" << archive_cache->timing.directory_calls - cache_timing_before.directory_calls
                << " display_allocation_cpu_total_us=" << archive_cache->timing.grow_allocation_us
                << " display_copy_cpu_total_us=" << archive_cache->timing.grow_copy_us
                << " archive_base_visible_calls=" << archive_base_visible_calls
                << " archive_base_probe_calls=" << archive_base_probe_calls
                << " active_parent_policy=restore_before_current_v2"
                << " parent_draw_pin_policy=" << (parent_only_residency_supported ?
                    "parent_only_borrow_v1" : "preserve_compute_pins")
                << " parent_only_draw_batches=" << archive_cache->timing.parent_only_draw_batches - cache_timing_before.parent_only_draw_batches
                << " active_restore_calls=" << archive_cache->timing.active_restore_calls - cache_timing_before.active_restore_calls
                << " active_restore_blocks=" << archive_cache->timing.active_restore_blocks - cache_timing_before.active_restore_blocks
                << " active_parent_bind_calls=" << active_parent_bind_calls
                << " active_parent_segment_resets=" << active_parent_segment_resets
                << " active_parent_pinned_blocks=" << archive_cache->pinned_block_count()
                << " archive_blocks=" << archive_cache->archive->blocks.size()
                << " cache_blocks=" << archive_cache->cached_block_capacity
                << " cache_segments=" << archive_cache->display_segment_count()
                << " cache_full_resident=" << PaintProfiling::bool_flag(
                    archive_cache->cached_block_capacity ==
                        archive_cache->archive->blocks.size() ||
                    archive_cache->display_is_segmented())
                << " page_prepare_us=" << archive_prepare_us
                << " prepare_draw_calls=" << archive_prepare_calls
                << " page_prepare_policy=resident_batch_probe_visible_v2"
                << " paired_probe_plan_batches=" << planned_probe_batches
                << " paired_probe_fallback=" << paired_probe_fallback
                << " paired_probe_height=" << PaintProfiling::bool_flag(paired_archive_probe && immediate_height)
                << " paired_probe_working=" << PaintProfiling::bool_flag(paired_archive_probe && live_hierarchy_working_preview)
                << " paired_probe=" << PaintProfiling::bool_flag(paired_archive_probe)
                << " capture_only=" << PaintProfiling::bool_flag(committed_baseline_only)
                << " committed_self_capture=" << PaintProfiling::bool_flag(committed_draw_captures_itself)
                << " paired_probe_batches=" << paired_probe_batches
                << " coverage_query_deferred=" << PaintProfiling::bool_flag(paired_archive_probe)
                << " draw_plan_us=" << archive_plan_us
                << " draw_plan_hits=" << archive_cache->draw_plan_hits - plan_hits_before
                << " draw_plan_misses=" << archive_cache->draw_plan_misses - plan_misses_before
                << " draw_submit_us=" << archive_draw_submit_us
                << " uploaded_bytes=" << archive_cache->uploaded_bytes - archive_uploaded_before
                << " evictions=" << archive_cache->eviction_count - archive_evictions_before
                << " cpu_frame_so_far_us=" << elapsed_us_since(render_start)
                << " gpu_completion_wait=0 cold_view_may_stream_pages="
                << PaintProfiling::bool_flag(
                    archive_cache->cached_block_capacity <
                        archive_cache->archive->blocks.size());
        });
    }

    if (large_overlay_budgeted &&
        (!live_hierarchy_paint_only || draw_sparse_default_model_body ||
         draw_pending_over_cached_baseline || sparse_hierarchy_geometry_present)) {
        src.last_overlay_draw_render_count = src.gpu_render_count;
        src.last_overlay_draw_dirty_upload_count = src.dirty_upload_count;
        src.last_overlay_draw_full_upload_count = src.full_upload_count;
    }

    if (context_capture_enabled) {
        const GpuPaintLiveRenderGlState live_gl_state_after =
            capture_live_render_gl_state();
        const uint64_t gl_state_hash_before =
            live_render_gl_state_hash(live_gl_state_before);
        const uint64_t gl_state_hash_after =
            live_render_gl_state_hash(live_gl_state_after);
        const uint32_t restore_mismatch_mask =
            live_render_gl_state_mismatch_mask(
                live_gl_state_before, live_gl_state_after);
        const bool same_stroke_as_previous =
            src.live_render_last_stroke_id == diagnostic_stroke_id;
        const bool input_changed = same_stroke_as_previous &&
            src.live_render_last_input_signature != 0u &&
            src.live_render_last_input_signature !=
                live_render_input_signature;
        const bool caller_gl_state_changed = same_stroke_as_previous &&
            src.live_render_last_gl_state_hash != 0u &&
            src.live_render_last_gl_state_hash != gl_state_hash_before;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_live_frame_gl"
                << " mesh_idx=" << src.mesh_idx
                << " stroke_id=" << diagnostic_stroke_id
                << " trace_frame=" << src.live_render_trace_count
                << " same_stroke_as_previous="
                << PaintProfiling::bool_flag(same_stroke_as_previous)
                << " render_count=" << src.gpu_render_count
                << " source_facets=" << src.source_facet_count
                << " selected_source="
                << (immutable_committed_handoff ?
                    "committed_handoff" :
                    (hierarchy_working_view_override != nullptr ?
                        "working" : "committed"))
                << " render_path="
                << (complete_pending_composite ? "committed_baseline_pending_input" : live_hierarchy_cached_base ?
                    "live_hierarchy_cached_base_cow" :
                    (committed_active_root_sparse_draw ?
                        (live_hierarchy_working_preview ?
                            "live_hierarchy_active_roots_cow" :
                            "committed_active_roots") :
                    (live_hierarchy_paint_only ?
                        "live_hierarchy_paint_only" :
                    (full_mesh_cow_atomic_resolve ?
                        "live_hierarchy_full_mesh_cow_atomic" :
                    (src.lightweight_overlay ?
                        "lightweight_overlay" : "legacy_overlay")))))
                << " pending_composite_backend="
                << pending_composite_backend
                << " direct_pending_surface_depth="
                << PaintProfiling::bool_flag(
                    direct_pending_composite && rebuild_source_surface_depth)
                << " pending_display_complete="
                << PaintProfiling::bool_flag(complete_pending_composite)
                << " input_signature=" << live_render_input_signature
                << " input_changed="
                << PaintProfiling::bool_flag(input_changed)
                << " caller_gl_state_hash=" << gl_state_hash_before
                << " caller_gl_state_changed="
                << PaintProfiling::bool_flag(caller_gl_state_changed)
                << " exit_gl_state_hash=" << gl_state_hash_after
                << " restore_mismatch_mask=" << restore_mismatch_mask
                << " draw_fbo=" << live_gl_state_before.draw_framebuffer
                << " read_fbo=" << live_gl_state_before.read_framebuffer
                << " draw_buffer=" << live_gl_state_before.draw_buffer
                << " read_buffer=" << live_gl_state_before.read_buffer
                << " framebuffer_status="
                << live_gl_state_before.framebuffer_status
                << " viewport_x=" << live_gl_state_before.viewport[0]
                << " viewport_y=" << live_gl_state_before.viewport[1]
                << " viewport_w=" << live_gl_state_before.viewport[2]
                << " viewport_h=" << live_gl_state_before.viewport[3]
                << " scissor_test="
                << PaintProfiling::bool_flag(
                    live_gl_state_before.scissor_test)
                << " scissor_x=" << live_gl_state_before.scissor_box[0]
                << " scissor_y=" << live_gl_state_before.scissor_box[1]
                << " scissor_w=" << live_gl_state_before.scissor_box[2]
                << " scissor_h=" << live_gl_state_before.scissor_box[3]
                << " depth_test="
                << PaintProfiling::bool_flag(
                    live_gl_state_before.depth_test)
                << " depth_func=" << live_gl_state_before.depth_func
                << " depth_write="
                << PaintProfiling::bool_flag(
                    live_gl_state_before.depth_write)
                << " depth_range_near="
                << live_gl_state_before.depth_range[0]
                << " depth_range_far="
                << live_gl_state_before.depth_range[1]
                << " stencil_test="
                << PaintProfiling::bool_flag(
                    live_gl_state_before.stencil_test)
                << " stencil_func=" << live_gl_state_before.stencil_func
                << " stencil_ref=" << live_gl_state_before.stencil_ref
                << " stencil_value_mask="
                << live_gl_state_before.stencil_value_mask
                << " stencil_write_mask="
                << live_gl_state_before.stencil_write_mask
                << " blend="
                << PaintProfiling::bool_flag(live_gl_state_before.blend)
                << " blend_src_rgb=" << live_gl_state_before.blend_src_rgb
                << " blend_dst_rgb=" << live_gl_state_before.blend_dst_rgb
                << " blend_src_alpha="
                << live_gl_state_before.blend_src_alpha
                << " blend_dst_alpha="
                << live_gl_state_before.blend_dst_alpha
                << " blend_eq_rgb="
                << live_gl_state_before.blend_equation_rgb
                << " blend_eq_alpha="
                << live_gl_state_before.blend_equation_alpha
                << " cull_face="
                << PaintProfiling::bool_flag(live_gl_state_before.cull_face)
                << " cull_face_mode="
                << live_gl_state_before.cull_face_mode
                << " front_face=" << live_gl_state_before.front_face
                << " polygon_mode_front="
                << live_gl_state_before.polygon_mode[0]
                << " polygon_mode_back="
                << live_gl_state_before.polygon_mode[1]
                << " polygon_offset_fill="
                << PaintProfiling::bool_flag(
                    live_gl_state_before.polygon_offset_fill)
                << " polygon_offset_factor="
                << live_gl_state_before.polygon_offset_factor
                << " polygon_offset_units="
                << live_gl_state_before.polygon_offset_units
                << " multisample="
                << PaintProfiling::bool_flag(
                    live_gl_state_before.multisample)
                << " sample_alpha_to_coverage="
                << PaintProfiling::bool_flag(
                    live_gl_state_before.sample_alpha_to_coverage)
                << " framebuffer_srgb="
                << PaintProfiling::bool_flag(
                    live_gl_state_before.framebuffer_srgb)
                << " dither="
                << PaintProfiling::bool_flag(live_gl_state_before.dither)
                << " samples=" << live_gl_state_before.samples
                << " color_mask="
                << static_cast<int>(live_gl_state_before.color_mask[0])
                << static_cast<int>(live_gl_state_before.color_mask[1])
                << static_cast<int>(live_gl_state_before.color_mask[2])
                << static_cast<int>(live_gl_state_before.color_mask[3])
                << " current_program="
                << live_gl_state_before.current_program
                << " vertex_array=" << live_gl_state_before.vertex_array
                << " gpu_timer_query_active="
                << PaintProfiling::bool_flag(
                    frame_gpu_timer_query_active)
                << " hierarchy_fault_query_active="
                << PaintProfiling::bool_flag(
                    frame_hierarchy_fault_query_active)
                << " coverage_query_active="
                << PaintProfiling::bool_flag(
                    frame_coverage_query_active)
                << " coverage_query_supported="
                << PaintProfiling::bool_flag(
                    src.render_coverage_supported)
                << " coverage_sample_count="
                << src.render_coverage_sample_count
                << " coverage_unavailable_count="
                << src.render_coverage_unavailable_count
                << " hierarchy_resident="
                << PaintProfiling::bool_flag(hierarchy_view.resident)
                << " hierarchy_verified="
                << PaintProfiling::bool_flag(
                    hierarchy_view.publication_verified)
                << " hierarchy_publication_serial="
                << hierarchy_view.publication_serial
                << " hierarchy_working_revision="
                << hierarchy_view.working_revision
                << " hierarchy_logical_hash="
                << hierarchy_view.logical_hash
                << " hierarchy_wire_hash=" << hierarchy_view.wire_hash
                << " hierarchy_root_tbo=" << hierarchy_view.root_tbo
                << " hierarchy_child_tbo="
                << hierarchy_view.child_block_tbo
                << " hierarchy_slot_tbo="
                << hierarchy_view.pool_slot_tbo
                << " hierarchy_cow_tbo="
                << hierarchy_view.cow_override_tbo
                << " hierarchy_cow_parent_tbo="
                << hierarchy_view.cow_parent_override_tbo
                << " hierarchy_root_count=" << hierarchy_view.root_count
                << " hierarchy_page_capacity="
                << hierarchy_view.page_capacity
                << " hierarchy_cow_enabled="
                << PaintProfiling::bool_flag(hierarchy_view.cow_override)
                << " hierarchy_cow_root_capacity="
                << hierarchy_view.cow_root_override_capacity
                << " hierarchy_cow_root_count="
                << hierarchy_view.cow_root_override_count
                << " hierarchy_cow_parent_root_capacity="
                << hierarchy_view.cow_parent_root_override_capacity
                << " hierarchy_cow_parent_root_count="
                << hierarchy_view.cow_parent_root_override_count
                << " hierarchy_cow_base_page_capacity="
                << hierarchy_view.cow_base_page_capacity
                << " hierarchy_cow_page_capacity="
                << hierarchy_view.cow_override_page_capacity
                << " hierarchy_cow_page_count="
                << hierarchy_view.cow_override_page_count
                << " hierarchy_cow_parent_page_capacity="
                << hierarchy_view.cow_parent_override_page_capacity
                << " hierarchy_cow_parent_page_count="
                << hierarchy_view.cow_parent_override_page_count;
        });
        if (camera_trace_enabled) {
            // Opt-in GL state queries and synchronous diagnostic logging add
            // CPU cost. This is replay context, not GPU timing or application
            // FPS; the normal render-frame query identity remains separate.
            static bool camera_trace_device_logged = false;
            PaintProfiling::log_info([&](auto& log) {
                log << std::setprecision(17)
                    << "phase=gpu_paint_camera_frame"
                    << " measured_scope=renderer_frame_context"
                    << " camera_trace_opt_in=1 timing_claim=none"
                    << " instrumentation_overhead=gl_state_queries_and_logging"
                    << " mesh_idx=" << src.mesh_idx
                    << " render_count=" << src.gpu_render_count
                    << " source_facets=" << src.source_facet_count
                    << " stroke_id=" << diagnostic_stroke_id
                    << " trace_frame=" << src.live_render_trace_count
                    << " matrix_layout=column_major matrix_scalar=double"
                    << " viewport_x=" << live_gl_state_before.viewport[0]
                    << " viewport_y=" << live_gl_state_before.viewport[1]
                    << " viewport_w=" << live_gl_state_before.viewport[2]
                    << " viewport_h=" << live_gl_state_before.viewport[3]
                    << " draw_fbo=" << live_gl_state_before.draw_framebuffer
                    << " read_fbo=" << live_gl_state_before.read_framebuffer
                    << " samples=" << live_gl_state_before.samples;
                if (!camera_trace_device_logged) {
                    const auto device_string = [](GLenum name) {
                        const GLubyte* value = ::glGetString(name);
                        return PaintProfiling::sanitize_value(value != nullptr ?
                            reinterpret_cast<const char*>(value) : "unavailable");
                    };
                    log << " gl_vendor=" << device_string(GL_VENDOR)
                        << " gl_renderer=" << device_string(GL_RENDERER)
                        << " gl_version=" << device_string(GL_VERSION);
                    camera_trace_device_logged = true;
                }
                for (int index = 0; index < 16; ++index)
                    log << " model_m" << index << '=' << trafo_matrix.matrix().data()[index];
                for (int index = 0; index < 16; ++index)
                    log << " view_m" << index << '=' << view_matrix.matrix().data()[index];
                for (int index = 0; index < 16; ++index)
                    log << " projection_m" << index << '=' << projection_matrix.matrix().data()[index];
            });
        }
        src.live_render_last_stroke_id = diagnostic_stroke_id;
        src.live_render_last_input_signature =
            live_render_input_signature;
        src.live_render_last_gl_state_hash = gl_state_hash_before;
    }

    const uint64_t cpu_total_us = elapsed_us_since(render_start);
    if (should_log_render_frame(src, cpu_total_us)) {
        const uint64_t cpu_setup_us = elapsed_us_between(render_start, draw_start);
        const uint64_t cpu_draw_call_us = elapsed_us_between(draw_start, draw_end);
        const uint64_t cpu_cleanup_us = elapsed_us_since(draw_end);
        const bool model_body_drawn =
            !live_hierarchy_paint_only || draw_sparse_default_model_body || archive_base_visible_calls != 0u;
        const uint64_t source_body_draw_vertices =
            indexed_body_drawn && indexed_source_plan.enabled ? uint64_t(indexed_source_plan.visible_facets) * 3u :
            source_surface_depth && source_body_ranges_valid ?
                source_body_visible_vertices :
                static_cast<uint64_t>(std::max<GLsizei>(src.index_count, 0));
        const uint64_t source_body_draw_calls =
            indexed_body_drawn && indexed_source_plan.enabled ? indexed_source_plan.range_count :
            source_surface_depth && source_body_ranges_valid ?
                static_cast<uint64_t>(source_body_first.size()) : 1u;
        const uint64_t model_body_vertex_count =
            ((!live_hierarchy_paint_only || draw_sparse_default_model_body ?
                source_body_draw_vertices : 0u) + archive_base_visible_calls *
                static_cast<uint64_t>(std::max<GLsizei>(src.index_count, 0)));
        const uint64_t depth_vertex_count = rebuild_source_surface_depth ?
            (regional_source_depth ? std::accumulate(pending_depth_region.count.begin(),
                pending_depth_region.count.end(), uint64_t(0)) :
                static_cast<uint64_t>(std::max<GLsizei>(src.index_count, 0))) : 0u;
        const uint64_t pending_vertex_count = (draw_pending_over_cached_baseline || gated_pending) ?
            (gated_pending ? (src.pending_reachable_entries.size() - gated_pending_first) * 3u :
             pending_sparse_ranges ? std::accumulate(pending_draw_count.begin(),
                pending_draw_count.end(), uint64_t(0)) :
                static_cast<uint64_t>(std::max<GLsizei>(src.index_count, 0))) : 0u;
        const uint64_t working_sparse_vertex_count =
            draw_working_sparse_roots ? cow_sparse_vertex_count_u64 +
                (archive_cache ? visible_archive_roots * 3u : cow_parent_sparse_vertex_count_u64) : 0u;
        const uint64_t committed_sparse_vertex_count =
            draw_committed_active_roots ?
                committed_active_root_vertex_count_u64 : 0u;
        const uint64_t sparse_pass_vertex_count =
            working_sparse_vertex_count + committed_sparse_vertex_count;
        const uint64_t submitted_vertices =
            model_body_vertex_count + depth_vertex_count + pending_vertex_count + sparse_pass_vertex_count;
        const uint64_t sparse_draw_call_count =
            (draw_working_sparse_roots && cow_sparse_vertex_count != 0 ?
                1u : 0u) +
            (draw_working_sparse_roots && cow_parent_sparse_vertex_count != 0 ?
                (archive_cache ? visible_archive_batches : 1u) : 0u) +
            (draw_committed_active_roots &&
             committed_active_root_vertex_count != 0 ? 1u : 0u);
        const uint64_t draw_call_count =
            (!live_hierarchy_paint_only || draw_sparse_default_model_body ?
                source_body_draw_calls : 0u) + archive_base_visible_calls +
            (depth_vertex_count != 0u ? (regional_source_depth ? pending_depth_region.count.size() : 1u) : 0u) +
            (pending_vertex_count != 0u ?
                (gated_pending ? 1u : pending_sparse_ranges ? pending_draw_count.size() : 1u) : 0u) + sparse_draw_call_count;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_render_frame"
                            << " render_shader=" << shader->get_name()
                            << " render_program=" << shader->get_id()
                << " mesh_idx=" << src.mesh_idx
                << " stroke_id=" << diagnostic_stroke_id
                << " render_count=" << src.gpu_render_count
                << " source_facets=" << src.source_facet_count
                << " domain_mode=" << gpu_paint_domain_mode_name(src.domain_mode)
                << " domain_cell_count=" << src.domain_cell_count
                << " lightweight_overlay=" << PaintProfiling::bool_flag(src.lightweight_overlay)
                << " overlay_depth_mode="
                << (source_surface_depth ? "source_surface_read_only" :
                    (src.lightweight_overlay ? "polygon_offset" : "legacy_normal_offset"))
                << " surface_depth_policy=source_visibility_material_color_v1"
                << " pending_composite_probe_policy=coverage_differential_v1"
                << " pending_composite_probe_shader=" << PaintProfiling::bool_flag(pending_probe_shader_supported)
                << " frame_cache_transfer_policy=checked_color_depth_v1"
                << " input_surface_position_policy=" << (covered_surface_position_supported ?
                    "covered_source_centroid_v1" : "shader_contract_missing")
                << " source_surface_depth=" << PaintProfiling::bool_flag(source_surface_depth)
                << " material_depth_write=" << PaintProfiling::bool_flag(!source_surface_depth)
                << " render_path="
                << (complete_pending_composite ? "committed_baseline_pending_input" : live_hierarchy_cached_base ?
                    "live_hierarchy_cached_base_cow" :
                    (committed_active_root_sparse_draw ?
                        (live_hierarchy_working_preview ?
                            "live_hierarchy_active_roots_cow" :
                            "committed_active_roots") :
                    (live_hierarchy_paint_only ? "live_hierarchy_paint_only" :
                    (full_mesh_cow_atomic_resolve ?
                        "live_hierarchy_full_mesh_cow_atomic" :
                    (src.lightweight_overlay ? "lightweight_overlay" : "legacy_overlay")))))
                 << " render_backend=" << gpu_paint_render_backend_name(render_backend)
                << " sparse_preview_display_aa=" << PaintProfiling::bool_flag(display_aa_enabled)
                << " display_aa_adaptive_disabled="
                << PaintProfiling::bool_flag(sparse_preview &&
                    sparse_preview_display_aa_enabled && !display_aa_enabled)
                << " hierarchy_sliver_lookup_guard=centroid_screen_bounded_v4"
                 << " cow_composite_mode="
                 << (full_mesh_cow_atomic_resolve ? "full_mesh_atomic" :
                     (committed_active_root_sparse_draw ?
                          (draw_working_sparse_roots ?
                               "active_roots_plus_working_cow" :
                               "active_roots") :
                     (live_hierarchy_paint_only ?
                          (cow_parent_sparse_vertex_count != 0 ?
                               "sparse_parent_current_over_cached_base" :
                               "sparse_current_over_cached_base") :
                                                  "base_only")))
                 << " overlay_depth_state_isolated="
                 << PaintProfiling::bool_flag(overlay_depth_state_isolated)
                 << " overlay_incoming_depth_test="
                 << PaintProfiling::bool_flag(overlay_depth_test_was_enabled)
                 << " overlay_incoming_depth_write="
                 << PaintProfiling::bool_flag(overlay_depth_write_was_enabled)
                 << " overlay_incoming_depth_func=" << overlay_depth_func_was
                 << " overlay_draw_depth_func="
                 << overlay_sparse_depth_func
                 << " overlay_cached_depth_equal_repaint="
                 << PaintProfiling::bool_flag(
                        stable_frame_cache_restored && restore_stable_cache_depth)
                 << " overlay_normal_mode="
                 << (src.lightweight_overlay ? "precomputed_facet" : "screen_derivative")
                << " draw_calls=" << draw_call_count
                << " state_draw_batches=" << draw_call_count
                << " submitted_vertices=" << submitted_vertices
                << " submitted_triangles=" << (submitted_vertices / 3u)
                << " cow_sparse_override_draw="
                << PaintProfiling::bool_flag(cow_sparse_override_draw)
                << " cow_override_triangles="
                << hierarchy_view.cow_root_override_count
                << " cow_parent_sparse_override_draw="
                << PaintProfiling::bool_flag(
                    cow_parent_sparse_override_draw)
                << " cow_parent_override_triangles="
                << (cow_parent_sparse_override_draw ?
                        hierarchy_view.cow_parent_root_override_count : 0u)
                << " cow_sparse_total_triangles="
                << (working_sparse_vertex_count / 3u)
                << " committed_active_roots_ready="
                << PaintProfiling::bool_flag(
                       src.committed_active_roots_ready)
                << " committed_active_root_count="
                << src.committed_active_root_count
                << " committed_active_root_commit_revision="
                << src.committed_active_root_commit_revision
                << " committed_active_root_logical_hash="
                << src.committed_active_root_logical_hash
                << " committed_active_root_bytes="
                << src.committed_active_root_bytes
                << " committed_active_roots_drawn="
                << PaintProfiling::bool_flag(draw_committed_active_roots)
                << " immutable_committed_handoff="
                << PaintProfiling::bool_flag(immutable_committed_handoff)
                << " live_hierarchy_stroke="
                << PaintProfiling::bool_flag(live_hierarchy_working_preview)
                << " transient_body_cache_hit=" << PaintProfiling::bool_flag(transient_body_cache_restored)
                << " pending_preview_records=" << src.pending_input_words.size() / kGpuPaintPendingRecordTexels
                << " pending_preview_revision=" << src.pending_input_revision
                << " pending_color_policy=verified_prefix_color_v1"
                << " pending_color_reused=" << PaintProfiling::bool_flag(pending_color_reused)
                << " pending_color_captured=" << PaintProfiling::bool_flag(pending_color_captured)
                << " pending_color_reason=" << pending_color_reason
                << " pending_color_cache_bytes=" << (src.pending_color_cache.color ?
                    uint64_t(src.pending_color_cache.width) * src.pending_color_cache.height *
                        4u * std::max(1, src.pending_color_cache.samples) : 0u)
                << " pending_repaint_first=" << pending_repaint_first
                << " pending_repaint_records=" << (src.pending_input_words.size()/kGpuPaintPendingRecordTexels - pending_repaint_first)
                << " pending_repaint_prepare_us=" << pending_repaint_prepare_us
                << " immediate_height_preview=" << PaintProfiling::bool_flag(immediate_height)
                << " live_hierarchy_paint_only="
                << PaintProfiling::bool_flag(live_hierarchy_paint_only)
                << " live_hierarchy_cached_base="
                << PaintProfiling::bool_flag(live_hierarchy_cached_base)
                << " stable_cache_uses_legacy_baseline=0"
                << " committed_baseline_cache_policy=verified_complete_v1"
                << " committed_baseline_cache_identity_domain=" << committed_baseline_cache_identity_domain
                << " cpu_only_baseline_ignored=" << PaintProfiling::bool_flag(cpu_only_baseline_ignored)
                << " stable_cache_legacy_baseline_available="
                << PaintProfiling::bool_flag(src.hover_frame_cache_legacy_baseline)
                << " stable_cache_committed_hierarchy_ready="
                << PaintProfiling::bool_flag(stable_cache_committed_hierarchy_ready)
                << " stable_frame_cache_signature_match="
                << PaintProfiling::bool_flag(stable_frame_cache_matches)
                << " stable_frame_cache_match_reason="
                << stable_frame_cache_match_reason
                 << " stable_frame_cache_archive_match="
                 << PaintProfiling::bool_flag(archive_cache_matches())
                 << " stable_frame_cache_archive_evidence_policy="
                << archive_evidence_policy
                << " stable_frame_cache_archive_evidence_revision="
                << (archive_evidence_cache && archive_evidence_cache->archive ?
                    archive_evidence_cache->archive->revision : 0u)
                << " stable_frame_cache_archive_evidence_root_count="
                << (archive_evidence_cache && archive_evidence_cache->archive ?
                    archive_evidence_cache->archive->roots.size() : 0u)
                << " stable_frame_cache_expected_signature="
                << hover_cache_signature
                << " stable_frame_cache_resident_signature="
                << src.hover_frame_cache_signature
                << " stable_frame_cache_initial_signature="
                << stable_frame_cache_initial_signature
                << " stable_frame_cache_initial_reason=" << stable_frame_cache_initial_reason
                << " stable_frame_cache_recapture_attempted="
                << PaintProfiling::bool_flag(stable_frame_cache_recapture_attempted)
                << " committed_display_aa_policy=pending_independent_v2"
                << " commit_compact_preparation_pending="
                << PaintProfiling::bool_flag(commit_compact_preparation_pending)
                << " stable_frame_cache_hit="
                << PaintProfiling::bool_flag(stable_frame_cache_restored)
                << " stable_frame_cache_eligible=" << PaintProfiling::bool_flag(hover_frame_cache_eligible)
                << " canonical_baseline_cache=" << PaintProfiling::bool_flag(canonical_baseline_cache)
                << " stable_frame_cache_restore_us="
                << stable_frame_cache_restore_us
                << " stable_frame_cache_depth_restored="
                << PaintProfiling::bool_flag(stable_frame_cache_restored && restore_stable_cache_depth)
                << " canonical_source_surface="
                << PaintProfiling::bool_flag(canonical_source_surface)
                << " cached_source_depth_qualified="
                << PaintProfiling::bool_flag(restored_exact_source_surface_depth)
                << " inherited_pending_source_depth="
                << PaintProfiling::bool_flag(inherited_pending_source_depth)
                << " inherited_ready_page_delta="
                << PaintProfiling::bool_flag(inherited_ready_page_delta)
                << " inherited_source_depth_cached="
                << PaintProfiling::bool_flag(
                    src.hover_frame_cache_inherited_source_depth)
                << " pending_input_covers_working="
                << PaintProfiling::bool_flag(src.pending_input_covers_working)
                << " canonical_source_surface_build="
                << PaintProfiling::bool_flag(build_canonical_source_surface)
                << " canonical_source_depth_fused="
                << PaintProfiling::bool_flag(
                       build_canonical_source_surface &&
                       draw_sparse_default_model_body &&
                       !rebuild_source_surface_depth)
                << " archive_implicit_base_skipped="
                << PaintProfiling::bool_flag(archive_implicit_base_skipped)
                << " exact_store_archive_base="
                << PaintProfiling::bool_flag(exact_store_archive_base)
                << " exact_page_archive_base="
                << PaintProfiling::bool_flag(exact_page_archive_base)
                << " frozen_frame_baseline=" << (frozen_frame_owner != nullptr)
                << " predecessor_display=" << predecessor_display
                << " frame_baseline_revision=" << (logical_cache_owner ? logical_cache_owner->revision().commit_revision : 0u)
                << " page_native_committed_archive="
                << PaintProfiling::bool_flag(page_native_committed_archive)
                << " verified_default_archive_base="
                << PaintProfiling::bool_flag(verified_default_archive_base)
                << " source_depth_rebuild_draw=" << PaintProfiling::bool_flag(rebuild_source_surface_depth)
                << " source_depth_rebuild_vertices=" << depth_vertex_count
                << " source_depth_indexed=" << PaintProfiling::bool_flag(rebuild_source_surface_depth && !regional_source_depth && indexed_source_depth)
                << " source_body_indexed=" << PaintProfiling::bool_flag(indexed_body_drawn)
                << " body_flat_diagnostic=" <<
                    PaintProfiling::bool_flag(indexed_body_drawn && flat_body_diagnostic)
                << " root_display_active=" << PaintProfiling::bool_flag(root_display_active)
                << " root_display_reason=" << root_display_reason
                << " root_display_uniform_roots=" << (root_display_active ? src.root_display_projection->uniform_roots : 0u)
                << " root_display_mixed_roots=" << (root_display_active ? src.root_display_projection->mixed_roots : 0u)
                << " root_display_mixed_ranges=" << (compact_mixed_draw ? src.root_display_projection->mixed_ranges.size() : 0u)
                << " compact_display_active=" << PaintProfiling::bool_flag(compact_tree_draw)
                << " height_hover_active=" << PaintProfiling::bool_flag(
                    indexed_body_guides && indexed_body_guides->height_hover_active)
                << " implicit_source_body_draw=" << PaintProfiling::bool_flag(draw_sparse_default_model_body)
                << " provisional_display=" << PaintProfiling::bool_flag(provisional_preview)
                << " cold_navigation_preview_candidate=" <<
                    PaintProfiling::bool_flag(cold_navigation_preview_candidate)
                << " compact_display_uploaded_bytes=" << src.compact_mixed_uploaded_bytes
                << " compact_display_ready=" << PaintProfiling::bool_flag(src.compact_mixed_ready)
                << " root_display_gpu_bytes=" << (src.root_display_texture != 0u ? src.source_facet_count : 0u)
                << " source_depth_regional=" << PaintProfiling::bool_flag(regional_source_depth)
                << " source_depth_region_reason=" << pending_depth_region.reason
                << " pending_candidate_reason=" << src.pending_candidate_reason
                << " source_depth_region_pixels=" << (regional_source_depth ?
                    int64_t(pending_depth_region.rect[2]-pending_depth_region.rect[0]) *
                    (pending_depth_region.rect[3]-pending_depth_region.rect[1]) : 0)
                << " live_depth_policy=current_source_raster_v1"
                << " source_chunk_facet_bytes=" << src.source_chunk_facet_bytes
                << " source_body_culling_policy=" << source_body_culling_policy
                << " source_body_compact_priority=" << prefer_compact_source_body
                << " source_body_shading_policy=" << (compact_source_shade_used ?
                    "opaque_compact_replacement_v1" : "full_source_shading")
                << " source_body_deferred_mixed_roots=" << (compact_source_shade_used ?
                    src.root_display_projection->mixed_roots : 0u)
                << " source_body_chunk_culled="
                << PaintProfiling::bool_flag(
                    (indexed_body_drawn && indexed_source_plan.enabled) ||
                    (source_surface_depth && source_body_ranges_valid))
                << " source_body_draw_ranges="
                << source_body_draw_calls
                << " source_body_frustum_culled_facets="
                << (indexed_body_drawn && indexed_source_plan.enabled ? indexed_source_plan.frustum_culled_facets : 0u)
                << " source_body_backface_culled_facets="
                << (indexed_body_drawn && indexed_source_plan.enabled ? indexed_source_plan.backface_culled_facets : 0u)
                << " source_body_visibility_directory_bytes=" << src.indexed_source_visibility.allocated_bytes()
                << " source_body_draw_vertices=" << source_body_draw_vertices
                << " model_body_draw="
                << PaintProfiling::bool_flag(model_body_drawn)
                << " sparse_default_model_body_draw="
                << PaintProfiling::bool_flag(draw_sparse_default_model_body)
                << " cursor_hover_motion_preview="
                << PaintProfiling::bool_flag(cursor_hover_motion_preview)
                << " stable_frame_cache_restored=" << PaintProfiling::bool_flag(stable_frame_cache_restored)
                << " cached_source_surface_depth=" << PaintProfiling::bool_flag(
                    src.hover_frame_cache_valid && src.hover_frame_cache_source_surface_depth)
                << " cache_policy=committed_color_regional_live_source_depth_v9"
                << " committed_baseline_kind=" << (logical_cache_owner ? "paged_store" :
                    initial_baseline ? "initial_default" : frame_baseline ?
                    (frame_baseline->view.resident ? "retained_store" : "store_identity") : "unavailable")
                << " committed_baseline_view_ready=" << PaintProfiling::bool_flag(stable_cache_committed_hierarchy_ready)
                << " committed_baseline_page_native=" << PaintProfiling::bool_flag(
                    logical_cache_owner && logical_cache_owner->staged_page_baseline().valid())
                << " pending_composite_backend=" << pending_composite_backend
                << " direct_pending_surface_depth="
                << PaintProfiling::bool_flag(
                    direct_pending_composite && rebuild_source_surface_depth)
                << " pending_display_complete="
                << PaintProfiling::bool_flag(complete_pending_composite)
                << " complete_pending_composite=" << PaintProfiling::bool_flag(complete_pending_composite)
                << " pending_surface_source_facets=" << PaintProfiling::bool_flag(
                    draw_pending_over_cached_baseline || gated_pending)
                << " pending_overlay_draw=" << PaintProfiling::bool_flag(
                    draw_pending_over_cached_baseline || gated_pending)
                << " pending_overlay_vertices=" << pending_vertex_count
                << " pending_overlay_sparse_ranges=" << PaintProfiling::bool_flag(pending_sparse_ranges)
                << " pending_reachable_draw=" << PaintProfiling::bool_flag(gated_pending)
                << " pending_reachable_requested=" << PaintProfiling::bool_flag(pending_reachable_requested)
                << " pending_reachable_shader_supported=" << PaintProfiling::bool_flag(pending_reachable_shader_supported)
                << " pending_reachable_data_ready=" << PaintProfiling::bool_flag(pending_reachable_data_ready)
                << " pending_reachable_depth_ready=" << PaintProfiling::bool_flag(pending_reachable_depth_ready)
                << " pending_reachable_reason=" << pending_reachable_reason
                << " pending_working_fallback=" << PaintProfiling::bool_flag(
                    pending_reachable_requested && !complete_pending_composite)
                << " pending_reachable_entries=" << src.pending_reachable_entries.size()
                << " pending_reachable_uploaded=" << src.pending_reachable_uploaded_count
                << " pending_overlay_range_count=" << pending_draw_count.size()
                << " committed_baseline_capture_only=" << PaintProfiling::bool_flag(committed_baseline_only)
                << " parent_page_origin_reuse=" << PaintProfiling::bool_flag(parent_page_origin_reuse)
                << " parent_page_full_cache_skipped=" << PaintProfiling::bool_flag(parent_page_full_cache_skipped)
                << " parent_page_checkpoint_delta_reuse=" << PaintProfiling::bool_flag(parent_page_checkpoint_proof.accepted)
                << " parent_page_checkpoint_metadata_units=" << parent_page_checkpoint_proof.metadata_units
                << " parent_page_checkpoint_reused_dead_slots=" << parent_page_checkpoint_proof.reused_dead_slots
                << " parent_page_checkpoint_reason=" << parent_page_checkpoint_proof.reason
                << " parent_page_checkpoint_roots=" << (parent_page_checkpoint_proof.accepted ?
                    archive_cache->archive->checkpoint_changed_root_indices.size() : 0u)
                << " cached_canonical_roots_skipped=" << PaintProfiling::bool_flag(skip_cached_canonical_parent_roots)
                << " archive_prepare_us=" << archive_prepare_us
                << " archive_roots_drawn=" << archive_roots_drawn
                << " archive_roots_visible=" << visible_archive_roots
                << " archive_roots_probed=" << archive_probe_roots
                << " archive_batches_visible=" << visible_archive_batches
                << " stable_frame_cache_archive_complete="
                << PaintProfiling::bool_flag(src.hover_frame_cache_valid &&
                    src.hover_frame_cache_archive_complete)
                << " stable_frame_cache_archive_revision="
                << src.hover_frame_cache_archive_revision
                << " stable_frame_cache_archive_root_count="
                << src.hover_frame_cache_archive_root_count
                << " stable_frame_cache_archive_roots_drawn="
                << src.hover_frame_cache_archive_roots_drawn
                << " captured_archive_physical_roots_drawn=" << captured_archive_physical_roots_drawn
                << " captured_compact_value_coverage=" << PaintProfiling::bool_flag(captured_compact_value_coverage)
                << " compact_coverage_policy=verified_value_and_actual_draw_v1"
                << " stable_frame_cache_captured="
                << PaintProfiling::bool_flag(hover_cache_captured)
                << " stable_frame_cache_capture_us=" << hover_cache_capture_us
                << " stable_frame_cache_capture_count=" << src.hover_frame_cache_capture_count
                << " stable_frame_cache_hit_count=" << src.hover_frame_cache_hit_count
                << " stable_frame_cache_miss_count=" << src.hover_frame_cache_miss_count
                << " index_count=" << src.index_count
                << " used_domain_state=" << PaintProfiling::bool_flag(use_domain_state_buffer)
                << " used_persistent_hierarchy=" << PaintProfiling::bool_flag(persistent_hierarchy_preview)
                << " hierarchy_publication_serial=" << hierarchy_view.publication_serial
                << " hierarchy_working_revision=" << hierarchy_view.working_revision
                << " hierarchy_logical_hash=" << hierarchy_view.logical_hash
                << " used_preview_state=" << PaintProfiling::bool_flag(used_preview_state_texture)
                << " show_wireframe=" << PaintProfiling::bool_flag(show_wireframe)
                << " source_position_bytes=" << src.source_position_bytes
                << " source_facet_index_bytes=" << src.source_facet_index_bytes
                << " source_facet_normal_bytes=" << src.source_facet_normal_bytes
                << " facet_neighbor_bytes=" << src.facet_neighbor_bytes
                << " overlay_vertex_bytes=" << src.overlay_vertex_bytes
                << " overlay_index_bytes=" << src.overlay_index_bytes
                << " full_upload_count=" << src.full_upload_count
                << " dirty_upload_count=" << src.dirty_upload_count
                << " last_dirty_upload_count=" << src.last_dirty_upload_count
                << " large_overlay_budgeted=" << PaintProfiling::bool_flag(large_overlay_budgeted)
                << " large_overlay_stride=" << (large_overlay_budgeted ? kLargeOverlayIdleStride : 0u)
                << " large_overlay_warmup_frames=" << (large_overlay_budgeted ? kLargeOverlayWarmupFrames : 0u)
                << " overlay_frames_since_draw=" << overlay_frames_since_draw
                << " overlay_decision=" << overlay_decision
                << " last_overlay_draw_render_count=" << src.last_overlay_draw_render_count
                << " last_overlay_draw_dirty_upload_count=" << src.last_overlay_draw_dirty_upload_count
                << " last_overlay_draw_full_upload_count=" << src.last_overlay_draw_full_upload_count
                << " skipped_overlay_count=" << src.skipped_overlay_render_count
                << " render_chunk_count=" << visibility_stats.chunk_count
                << " render_visible_chunk_count=" << visibility_stats.visible_chunk_count
                << " render_total_chunk_facets=" << visibility_stats.total_facet_count
                << " render_visible_chunk_facets=" << visibility_stats.visible_facet_count
                << " render_visibility_valid=" << PaintProfiling::bool_flag(visibility_stats.valid)
                << " render_visibility_sampled=" << PaintProfiling::bool_flag(visibility_stats.sampled_this_frame)
                << " render_visibility_sample_render_count=" << visibility_stats.sample_render_count
                << " gpu_timer_supported=" << PaintProfiling::bool_flag(src.render_timer_supported)
                << " gpu_timer_sample_count=" << src.render_timer_sample_count
                << " gpu_timer_unavailable_count=" << src.render_timer_unavailable_count
                << " last_gpu_draw_time_us=" << src.last_gpu_draw_time_us
                << " last_gpu_draw_time_render_count=" << src.last_gpu_draw_time_render_count
                << " cpu_setup_us=" << cpu_setup_us
                << " cpu_draw_call_us=" << cpu_draw_call_us
                << " cpu_cleanup_us=" << cpu_cleanup_us
                << " cpu_total_us=" << cpu_total_us;
        });
    }
    // A complete sealed preview is a transition image, never the target's
    // complete-frame acknowledgement. The normal committed draw must follow.
    src.last_render_provisional = predecessor_display || (provisional_preview && archive_draw_okay);
    src.last_render_compact_display =
        compact_tree_draw && indexed_body_drawn && archive_draw_okay;
    if (observation && observation->operation==GpuPaintRenderOperation::Unavailable &&
        !src.gap_preview_active && archive_draw_okay && !src.last_render_provisional && observation_binding && observation_binding->valid()) {
        observation->operation=GpuPaintRenderOperation::CompletePageFallback;
        observation->complete_value=true;
    }
    if (gap_preview_single_pass) {
        const GLenum gap_error = ::Slic3r::GUI::paint_compute::GetError();
        const bool complete_gap_draw = archive_draw_okay && captured_archive_complete &&
            !src.last_render_provisional && !src.hierarchy_lookup_fault_latched &&
            archive_base_visible_calls == 1u && gap_error == GL_NO_ERROR;
        if (complete_gap_draw) {
            const bool first_generation_draw =
                src.gap_preview_last_drawn_generation != src.gap_preview_generation;
            ++src.gap_preview_draws;
            src.gap_preview_last_drawn_generation = src.gap_preview_generation;
            src.gap_preview_rejected = false;
            if (first_generation_draw) PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_gap_preview_draw result=complete"
                    << " mesh_idx=" << src.mesh_idx << " generation=" << src.gap_preview_generation
                    << " count=" << src.gap_preview_count << " draws=" << src.gap_preview_draws
                    << " baseline_proof=" << (complete_committed_archive ? "page_semantic" : "store_projection_receipt")
                    << " source_depth_only=1 disjoint_material_passes=1 authority_mutated=0";
            });
        } else {
            src.gap_preview_rejected = true;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_gap_preview_draw result=rejected"
                    << " mesh_idx=" << src.mesh_idx << " generation=" << src.gap_preview_generation
                    << " count=" << src.gap_preview_count << " reason=incomplete_draw"
                    << " archive_complete=" << captured_archive_complete
                    << " implicit_base_draws=" << archive_base_visible_calls
                    << " gl_error=" << gap_error << " authority_mutated=0";
            });
        }
    }
    return archive_draw_okay;
}

} // namespace Slic3r::GUI

#include "CompactDisplayTransfer.ipp"
