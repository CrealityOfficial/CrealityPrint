#include "../Compute/ComputeBackend.hpp"
#include "MeshResources.hpp"
#include "SceneOverlayRenderer.hpp"
#include "LegacyCompactCompile.hpp"
#include "../Policy/MemoryBudget.hpp"
#include "../Diagnostics/MemoryDiagnostics.hpp"

#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/GLShader.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "libslic3r/PaintProfiling.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <string>
#include <thread>
#include <type_traits>

namespace Slic3r::GUI {
namespace {

constexpr size_t kSegmentWordLimit = size_t(128u) << 20u;
constexpr GLuint kPositionUnit = 10u;
constexpr GLuint kFacetIndexUnit = 11u;
constexpr GLuint kNormalUnit = 16u;
constexpr GLuint kRootUnit = 19u;
constexpr GLuint kGroupUnit = 20u;
constexpr GLuint kGroupTailUnit = 21u;

// A cancelled worker retains its slot and ledger allocations until it exits.
// Repeated camera frames cannot launch a second model-sized parser meanwhile.
std::atomic<bool>& legacy_compact_worker_active()
{
    static std::atomic<bool> active {false};
    return active;
}

void build_legacy_compact_projection(const std::shared_ptr<GpuPaintLegacyCompactProjection>& candidate)
{
    bool complete = false;
    GpuPaintLegacyCompactCompileReport report;
    const uint64_t worker_limit = candidate->cpu_limit_bytes > candidate->snapshot_host_bytes ?
        candidate->cpu_limit_bytes - candidate->snapshot_host_bytes : 0u;
    // The immutable input belongs to the already closed capture scope. Only
    // new local roots/groups allocate or release inside this worker quota.
    {
        SurfacePaintHostMemoryScope scope(worker_limit);
        try {
            auto build = [&](const auto& data) {
                complete = gpu_paint_compile_legacy_compact(data,
                    candidate->source_facets, candidate->cancelled, worker_limit,
                    candidate->gpu_limit_bytes, report,
                    candidate->root_tokens, candidate->group_words);
            };
            if (candidate->snapshot) build(*candidate->snapshot);
            else if (candidate->annotation) build(*candidate->annotation);
            else report.failure_reason = "missing_owned_input";
        } catch (const SurfacePaintHostMemoryScopeExceeded&) {
            report.failure_reason = "host_scope_rejected";
        } catch (const SurfacePaintHostMemoryExceeded&) {
            report.failure_reason = "host_ledger_rejected";
        } catch (...) {
            report.failure_reason = "allocation_failed";
        }
        candidate->planned_groups = report.planned_groups;
        candidate->planned_gpu_bytes = report.planned_gpu_bytes;
        candidate->max_material = report.max_material;
        candidate->failure_reason = report.failure_reason;
        candidate->cpu_peak_bytes = candidate->snapshot_host_bytes + scope.peak_bytes;
        scope.close();
    }
    candidate->build_us = PaintProfiling::timestamp_us() - candidate->started_us;
    if (complete) candidate->ready.store(true, std::memory_order_release);
    else candidate->failed.store(true, std::memory_order_release);
}

GpuPaintSceneCompactStatus capture_legacy_compact_projection(
    const GpuPaintMeshResources& src, const TriangleSelector::TriangleSplittingData& data,
    std::shared_ptr<const TriangleSelector::TriangleSplittingData> identity = {})
{
    if (src.legacy_compact_projection) return GpuPaintSceneCompactStatus::Pending;
    if (src.source_facet_count == 0u || src.source_facet_count > (64u << 20u) ||
        data.triangles_to_split.empty() || data.triangles_to_split.size() > src.source_facet_count ||
        data.bitstream.empty() || data.bitstream.size() > size_t(std::numeric_limits<int>::max()))
        return GpuPaintSceneCompactStatus::Unsupported;
    bool expected = false;
    if (!legacy_compact_worker_active().compare_exchange_strong(expected, true))
        return GpuPaintSceneCompactStatus::Pending;
    const auto old_rejections = surface_paint_host_memory_thread_rejections();
    bool worker_owns_lane = false;
    const uint64_t captured_started_us = PaintProfiling::timestamp_us();
    try {
        const auto owned = surface_paint_host_memory().stats();
        const auto host = surface_paint_select_host_memory_budget(surface_paint_query_host_memory(), owned.used_bytes);
        const auto device = gpu_paint_query_memory_budget(0u);
        // This optional consumer is not a second policy publisher. Respect an
        // already lower ledger cap; the local finite quota also protects cold
        // scenes before the normal publisher has initialized the global cap.
        const uint64_t ceiling = std::min(host.limit_bytes, owned.limit_bytes);
        const uint64_t room = ceiling > owned.used_bytes ? ceiling - owned.used_bytes : 0u;
        // Reuse the existing optional compact display's 1 GiB private ceiling;
        // current physical headroom and both existing policies can only reduce it.
        const uint64_t limit = std::min({room, device.host_limit_bytes, uint64_t(1) << 30u});
        const uint64_t input_bound = identity ? 4096u : uint64_t(data.triangles_to_split.size()) *
            sizeof(TriangleSelector::TriangleBitStreamMapping) +
            ((uint64_t(data.bitstream.size()) + 63u) / 64u) * 8u + 4096u;
        if (input_bound > limit) {
            legacy_compact_worker_active().store(false, std::memory_order_release);
            return GpuPaintSceneCompactStatus::Unsupported;
        }
        std::shared_ptr<GpuPaintLegacyCompactProjection> candidate;
        {
            SurfacePaintHostMemoryScope scope(limit);
            candidate = surface_paint_host_shared<GpuPaintLegacyCompactProjection>();
            if (identity) {
                // Existing painter baseline already owns immutable data. Alias
                // it without another 80 MiB copy or charging its old allocation
                // as new. This shared owner survives cancellation and parsing.
                candidate->annotation = std::move(identity);
            } else {
                auto snapshot = surface_paint_host_shared<GpuPaintLegacyCompactAnnotation>();
                snapshot->triangles_to_split.assign(data.triangles_to_split.begin(), data.triangles_to_split.end());
                snapshot->bitstream.assign(data.bitstream.begin(), data.bitstream.end());
                candidate->snapshot = std::move(snapshot);
            }
            candidate->source_facets = uint32_t(src.source_facet_count);
            candidate->started_us = captured_started_us;
            candidate->cpu_limit_bytes = limit;
            candidate->gpu_limit_bytes = device.gpu_limit_bytes;
            candidate->snapshot_host_bytes = scope.used_bytes;
            scope.close();
        }
        // Publish only after capture quota closes. The detached worker receives
        // this owned immutable input, never the borrowed data argument.
        src.legacy_compact_projection = candidate;
        std::thread worker;
        try {
            worker = std::thread([candidate]() mutable {
                build_legacy_compact_projection(candidate);
                // A cancelled worker can be the last owner. Retire its real
                // snapshot/output allocations before handing the lane onward.
                candidate.reset();
                legacy_compact_worker_active().store(false, std::memory_order_release);
            });
            worker_owns_lane = true;
            worker.detach();
        } catch (...) {
            if (worker.joinable()) worker.join();
            else {
                candidate->failure_reason = "worker_start_failed";
                candidate->failed.store(true, std::memory_order_release);
                legacy_compact_worker_active().store(false, std::memory_order_release);
            }
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_legacy_compact result=captured"
                << " mesh_idx=" << src.mesh_idx << " source_facets=" << src.source_facet_count
                << " snapshot_host_bytes=" << candidate->snapshot_host_bytes
                << " cpu_limit_bytes=" << candidate->cpu_limit_bytes
                << " gpu_limit_bytes=" << candidate->gpu_limit_bytes
                << " input_borrow_retained=0 bounded_worker=1";
        });
    } catch (...) {
        surface_paint_host_memory_thread_rejections() = old_rejections;
        if (!worker_owns_lane)
            legacy_compact_worker_active().store(false, std::memory_order_release);
        return worker_owns_lane ? GpuPaintSceneCompactStatus::Pending : GpuPaintSceneCompactStatus::Unsupported;
    }
    surface_paint_host_memory_thread_rejections() = old_rejections;
    return GpuPaintSceneCompactStatus::Pending;
}

bool create_buffer_texture(GLuint& buffer, GLuint& texture,
    GLenum format, uint64_t bytes, const void* initial, const char* role)
{
    if (bytes == 0u || bytes >
        uint64_t(std::numeric_limits<GLsizeiptr>::max())) return false;
    ::glGenBuffers(1, &buffer);
    ::glGenTextures(1, &texture);
    if (buffer == 0u || texture == 0u) return false;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, buffer);
    ::Slic3r::GUI::paint_compute::BufferData(GL_TEXTURE_BUFFER, GLsizeiptr(bytes), initial,
        GL_STATIC_DRAW);
    ::glBindTexture(GL_TEXTURE_BUFFER, texture);
    ::Slic3r::GUI::paint_compute::TexBuffer(GL_TEXTURE_BUFFER, format, buffer);
    GLint allocated = 0;
    ::Slic3r::GUI::paint_compute::GetBufferParameteriv(GL_TEXTURE_BUFFER, GL_BUFFER_SIZE, &allocated);
    const bool okay = allocated == GLsizeiptr(bytes) &&
        ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
    if (okay) {
        gpu_paint_track_buffer_allocation(role, buffer, bytes);
        if (initial) gpu_paint_track_buffer_transfer(buffer, bytes, 0u);
    }
    return okay;
}

bool upload_legacy_compact_projection(const GpuPaintMeshResources& src)
{
    auto candidate = src.legacy_compact_projection;
    if (!candidate || candidate->failed.load(std::memory_order_acquire) ||
        !candidate->ready.load(std::memory_order_acquire)) return false;
    if (src.legacy_compact_ready) return true;

    const uint64_t root_bytes =
        uint64_t(src.source_facet_count) * sizeof(uint32_t);
    const uint64_t group_bytes =
        uint64_t(candidate->group_words.size()) * sizeof(uint32_t);
    GLint max_texels = 0, max_units = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_texels);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &max_units);
    const size_t segment_words = max_texels > 0 ?
        (std::min(size_t(max_texels), kSegmentWordLimit) & ~size_t(3u)) : 0u;
    const size_t head_words = std::min(
        candidate->group_words.size(), segment_words);
    const uint64_t head_bytes = std::max<uint64_t>(
        4u * sizeof(uint32_t), uint64_t(head_words) * sizeof(uint32_t));
    const uint64_t tail_bytes = group_bytes -
        uint64_t(head_words) * sizeof(uint32_t);
    const bool needs_tail = tail_bytes != 0u;
    const auto budget = gpu_paint_query_memory_budget(0u);
    const uint64_t required_bytes = root_bytes + head_bytes + tail_bytes;
    const bool supported = segment_words != 0u &&
        candidate->group_words.size() <= 2u * segment_words &&
        src.source_facet_count <= size_t(max_texels) &&
        max_units > GLint(needs_tail ? kGroupTailUnit : kGroupUnit) &&
        candidate->max_material <= kSurfacePaintMaterialCount &&
        required_bytes <= candidate->gpu_limit_bytes &&
        required_bytes <= uint64_t(std::numeric_limits<GLsizeiptr>::max()) &&
        (src.legacy_compact_root_buffer != 0u ||
         !budget.telemetry.gpu_available_valid ||
         budget.telemetry.gpu_available_bytes >=
             required_bytes + (256u << 20u));
    if (!supported) {
        candidate->failed.store(true, std::memory_order_release);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_legacy_compact result=limit_rejected"
                << " mesh_idx=" << src.mesh_idx
                << " groups=" << candidate->group_words.size() / 4u
                << " required_bytes=" << required_bytes
                << " gpu_available_bytes=" <<
                    budget.telemetry.gpu_available_bytes
                << " max_texels=" << max_texels;
        });
        SurfacePaintHostVector<uint32_t>().swap(candidate->root_tokens);
        SurfacePaintHostVector<uint32_t>().swap(candidate->group_words);
        return false;
    }

    if (src.legacy_compact_root_buffer == 0u) {
        GLint old_buffer = 0, old_active = 0, old_texture = 0;
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BUFFER_BINDING, &old_buffer);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ACTIVE_TEXTURE, &old_active);
        ::glActiveTexture(GL_TEXTURE0 + kRootUnit);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BINDING_BUFFER, &old_texture);
        // Clear only prior errors; allocation failure is checked below.
        for (int i = 0; i < 16 && ::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR; ++i) {}
        bool okay = create_buffer_texture(src.legacy_compact_root_buffer,
            src.legacy_compact_root_texture, GL_R32UI, root_bytes,
            candidate->root_tokens.data(), "legacy_compact_roots_r32ui");
        if (okay)
            okay = create_buffer_texture(src.legacy_compact_group_buffer,
                src.legacy_compact_group_texture, GL_R32UI, head_bytes,
                nullptr, "legacy_compact_groups_r32ui");
        if (okay && needs_tail)
            okay = create_buffer_texture(src.legacy_compact_group_tail_buffer,
                src.legacy_compact_group_tail_texture, GL_R32UI, tail_bytes,
                nullptr, "legacy_compact_groups_tail_r32ui");
        ::glBindTexture(GL_TEXTURE_BUFFER, GLuint(old_texture));
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, GLuint(old_buffer));
        ::glActiveTexture(GLenum(old_active));
        if (!okay) {
            candidate->failed.store(true, std::memory_order_release);
            gpu_paint_release_legacy_compact_projection(src);
            SurfacePaintHostVector<uint32_t>().swap(candidate->root_tokens);
            SurfacePaintHostVector<uint32_t>().swap(candidate->group_words);
            src.legacy_compact_projection = candidate;
            return false;
        }
        src.legacy_compact_group_split_bytes =
            size_t(head_words) * sizeof(uint32_t);
        SurfacePaintHostVector<uint32_t>().swap(candidate->root_tokens);
    }

    const uint64_t started_us = PaintProfiling::timestamp_us();
    constexpr size_t batch_limit = size_t(8u) << 20u;
    while (src.legacy_compact_uploaded_bytes < group_bytes) {
        const size_t offset = src.legacy_compact_uploaded_bytes;
        const bool tail = offset >= src.legacy_compact_group_split_bytes;
        const size_t end = tail ? size_t(group_bytes) :
            src.legacy_compact_group_split_bytes;
        const size_t batch = std::min(batch_limit, end - offset);
        const GLuint buffer = tail ? src.legacy_compact_group_tail_buffer :
            src.legacy_compact_group_buffer;
        GLint old_buffer = 0;
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BUFFER_BINDING, &old_buffer);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, buffer);
        ::Slic3r::GUI::paint_compute::BufferSubData(GL_TEXTURE_BUFFER,
            GLintptr(tail ? offset - src.legacy_compact_group_split_bytes :
                offset), GLsizeiptr(batch),
            reinterpret_cast<const uint8_t*>(
                candidate->group_words.data()) + offset);
        const bool okay = ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_TEXTURE_BUFFER, GLuint(old_buffer));
        if (!okay) {
            candidate->failed.store(true, std::memory_order_release);
            gpu_paint_release_legacy_compact_projection(src);
            SurfacePaintHostVector<uint32_t>().swap(candidate->root_tokens);
            SurfacePaintHostVector<uint32_t>().swap(candidate->group_words);
            src.legacy_compact_projection = candidate;
            return false;
        }
        src.legacy_compact_uploaded_bytes += batch;
        gpu_paint_track_buffer_transfer(buffer, batch, 0u);
        if (PaintProfiling::timestamp_us() - started_us >= 25000u)
            return false;
    }
    src.legacy_compact_ready = true;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_legacy_compact result=ready"
            << " mesh_idx=" << src.mesh_idx
            << " source_facets=" << src.source_facet_count
            << " groups=" << group_bytes / 16u
            << " gpu_bytes=" << required_bytes
            << " build_us=" << candidate->build_us
            << " ready_latency_us=" <<
                PaintProfiling::timestamp_us() - candidate->started_us;
    });
    SurfacePaintHostVector<uint32_t>().swap(candidate->group_words);
    return true;
}

} // namespace

void gpu_paint_release_legacy_compact_projection(
    const GpuPaintMeshResources& src)
{
    if (src.legacy_compact_projection)
        src.legacy_compact_projection->cancelled.store(true,
            std::memory_order_relaxed);
    src.legacy_compact_projection.reset();
    for (GLuint* texture : {&src.legacy_compact_root_texture,
                            &src.legacy_compact_group_texture,
                            &src.legacy_compact_group_tail_texture}) {
        if (*texture) ::Slic3r::GUI::paint_compute::DeleteTextures(1, texture);
        *texture = 0u;
    }
    for (GLuint* buffer : {&src.legacy_compact_root_buffer,
                           &src.legacy_compact_group_buffer,
                           &src.legacy_compact_group_tail_buffer}) {
        if (*buffer) {
            gpu_paint_track_buffer_retirement(*buffer);
            ::Slic3r::GUI::paint_compute::DeleteBuffers(1, buffer);
        }
        *buffer = 0u;
    }
    src.legacy_compact_group_split_bytes = 0u;
    src.legacy_compact_uploaded_bytes = 0u;
    src.legacy_compact_ready = false;
}

bool GpuPaintRenderer::render_legacy_compact_baseline(
    const GpuPaintMeshResources& src,
    const std::shared_ptr<const TriangleSelector::TriangleSplittingData>& annotation,
    const std::vector<ColorRGBA>& palette,
    const Transform3d& model, const Transform3d& view,
    const Transform3d& projection,
    const std::array<float, 4>& clipping,
    const GpuPaintIndexedBodyGuides& guides,
    bool show_wireframe) const
{
    if (show_wireframe || !annotation || !src.lightweight_overlay ||
        palette.empty() || palette.size() > kSurfacePaintMaterialCount + 1u ||
        src.source_facet_count == 0u || src.source_facet_count > (64u << 20u) ||
        src.source_position_tbo_texture == 0u || src.source_facet_index_tbo_texture == 0u ||
        src.source_facet_normal_tbo_texture == 0u ||
        src.index_count != GLsizei(src.source_facet_count * 3u) ||
        !std::all_of(palette.begin(), palette.end(), [](const ColorRGBA& c) { return !c.is_transparent(); }))
        return false;
    auto* shader = wxGetApp().get_current_shader();
    if (!shader || shader->get_name() != "gpu_paint_gouraud" ||
        shader->get_uniform_location("gpu_paint_legacy_compact_baseline") < 0)
        return false;
    const auto candidate = src.legacy_compact_projection;
    if (candidate && (candidate->annotation != annotation ||
        candidate->source_facets != src.source_facet_count))
        gpu_paint_release_legacy_compact_projection(src);
    if (!src.legacy_compact_projection &&
        capture_legacy_compact_projection(src, *annotation, annotation) == GpuPaintSceneCompactStatus::Unsupported)
        return false;
    if (prepare_legacy_compact_baseline(src, *annotation) != GpuPaintSceneCompactStatus::Ready) return false;
    return render_prepared_legacy_compact_baseline(src, palette, model, view, projection, clipping, guides, show_wireframe);
}

GpuPaintSceneCompactStatus GpuPaintRenderer::prepare_legacy_compact_baseline(
    const GpuPaintMeshResources& src, const TriangleSelector::TriangleSplittingData& annotation) const
{
    if (!src.legacy_compact_projection)
        return capture_legacy_compact_projection(src, annotation);
    const auto candidate = src.legacy_compact_projection;
    if (candidate->source_facets != src.source_facet_count)
        return GpuPaintSceneCompactStatus::Unsupported;
    if (candidate->failed.load(std::memory_order_acquire)) {
        // failed publishes only after the worker has stopped touching input.
        candidate->snapshot.reset();
        SurfacePaintHostVector<uint32_t>().swap(candidate->root_tokens);
        SurfacePaintHostVector<uint32_t>().swap(candidate->group_words);
        return GpuPaintSceneCompactStatus::Unsupported;
    }
    if (!candidate->ready.load(std::memory_order_acquire))
        return GpuPaintSceneCompactStatus::Pending;
    // The worker finished all exact reads before ready. Retire the input copy
    // before GL upload so snapshot and driver staging do not overlap.
    candidate->snapshot.reset();
    if (upload_legacy_compact_projection(src)) return GpuPaintSceneCompactStatus::Ready;
    return candidate->failed.load(std::memory_order_acquire) ?
        GpuPaintSceneCompactStatus::Unsupported : GpuPaintSceneCompactStatus::Pending;
}

bool GpuPaintRenderer::render_legacy_compact_view(
    const GpuPaintMeshResources& src, const std::vector<ColorRGBA>& palette,
    const Transform3d& world, const Transform3d& view, const Transform3d& projection,
    const std::array<float, 2>& z_range, const std::array<double, 4>& clipping,
    bool mirrored, const GpuPaintCompactThumbnail* thumbnail) const
{
    auto* previous = wxGetApp().get_current_shader();
    auto* shader = wxGetApp().get_shader("gpu_paint_gouraud");
    if (!previous || !shader)
        return false;
    const GpuPaintIndexedBodyGuides guides {z_range, false, -1.0f,
        world.linear().inverse().transpose().cast<float>(), false};
    const std::array<float, 4> clip {{float(clipping[0]), float(clipping[1]), float(clipping[2]), float(clipping[3])}};

    if (previous != shader) previous->stop_using();
    shader->start_using();
    struct Restore {
        GLShaderProgram* previous;
        GLShaderProgram* shader;
        bool thumbnail;
        GLint front = GL_CCW, cull = GL_BACK, depth_func = GL_LESS;
        GLboolean depth = GL_FALSE, write = GL_FALSE;
        ~Restore()
        {
            ::glFrontFace(GLenum(front));
            ::glCullFace(GLenum(cull));
            ::glDepthMask(write);
            ::glDepthFunc(GLenum(depth_func));
            if (!depth) ::glDisable(GL_DEPTH_TEST);
            if (thumbnail) shader->set_uniform("gpu_paint_thumbnail_mode", 0);
            shader->stop_using();
            previous->start_using();
        }
    } restore {previous, shader, thumbnail != nullptr};
    paint_compute::GetIntegerv(GL_FRONT_FACE, &restore.front);
    paint_compute::GetIntegerv(GL_CULL_FACE_MODE, &restore.cull);
    paint_compute::GetIntegerv(GL_DEPTH_FUNC, &restore.depth_func);
    restore.depth = ::glIsEnabled(GL_DEPTH_TEST);
    ::glGetBooleanv(GL_DEPTH_WRITEMASK, &restore.write);
    if (mirrored) ::glFrontFace(GL_CW);
    ::glCullFace(GL_BACK);
    ::glEnable(GL_DEPTH_TEST);
    ::glDepthMask(GL_TRUE);
    ::glDepthFunc(GL_LESS);
    shader->set_uniform("gpu_height_preview_enabled", false);
    if (thumbnail && !thumbnail->options.apply_to(*shader)) return false;
    return render_prepared_legacy_compact_baseline(src, palette, world, view, projection,
                                                   clip, guides, false, thumbnail);
}

bool GpuPaintRenderer::render_prepared_legacy_compact_baseline(
    const GpuPaintMeshResources& src,
    const std::vector<ColorRGBA>& palette,
    const Transform3d& model, const Transform3d& view,
    const Transform3d& projection,
    const std::array<float, 4>& clipping,
    const GpuPaintIndexedBodyGuides& guides,
    bool show_wireframe, const GpuPaintCompactThumbnail* thumbnail) const
{
    const auto& geometry = thumbnail ? thumbnail->geometry : src;
    if (!src.legacy_compact_ready || !geometry.lightweight_overlay || show_wireframe ||
        geometry.source_facet_count != src.source_facet_count ||
        palette.empty() || palette.size() > kSurfacePaintMaterialCount + 1u ||
        src.source_facet_count == 0u ||
        src.source_facet_count > (64u << 20u) ||
        geometry.source_position_tbo_texture == 0u ||
        geometry.source_facet_index_tbo_texture == 0u ||
        geometry.source_facet_normal_tbo_texture == 0u ||
        geometry.index_count != GLsizei(src.source_facet_count * 3u))
        return false;
    // Scene draws need the transparent pass. Offscreen thumbnails write RGBA
    // directly, just like GLVolume::simple_render, even for a mixed palette.
    if (!thumbnail && std::any_of(palette.begin(), palette.end(),
            [](const ColorRGBA& color) { return color.is_transparent(); }))
        return false;
    auto* shader = wxGetApp().get_current_shader();
    if (!shader || shader->get_name() != "gpu_paint_gouraud" ||
        shader->get_uniform_location("gpu_paint_legacy_compact_baseline") < 0)
        return false;
    const GLint centroid_location = shader->get_uniform_location(
        "gpu_paint_centroid_surface_position");
    if (centroid_location < 0) return false;
    GLint old_centroid = GL_FALSE;
    ::glGetUniformiv(shader->get_id(), centroid_location, &old_centroid);
    if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) return false;
    GpuPaintLookupDetailDrawBinding detail_binding(src, shader->get_id());
    if (!detail_binding.ready()) return false;
    shader->set_uniform("gpu_gap_preview_count", 0);
    shader->set_uniform("gpu_gap_preview_buffer", 22);
    const auto candidate = src.legacy_compact_projection;
    if (!candidate || candidate->max_material >= palette.size())
        return false;

    const std::array<GLuint, 6> units {
        kPositionUnit, kFacetIndexUnit, kNormalUnit,
        kRootUnit, kGroupUnit, kGroupTailUnit
    };
    const std::array<GLuint, 6> textures {
        geometry.source_position_tbo_texture,
        geometry.source_facet_index_tbo_texture,
        geometry.source_facet_normal_tbo_texture,
        src.legacy_compact_root_texture,
        src.legacy_compact_group_texture,
        src.legacy_compact_group_tail_texture != 0u ?
            src.legacy_compact_group_tail_texture :
            src.legacy_compact_group_texture
    };
    GLint old_active = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ACTIVE_TEXTURE, &old_active);
    std::array<GLint, 6> old_textures {};
    for (size_t i = 0; i < units.size(); ++i) {
        ::glActiveTexture(GL_TEXTURE0 + units[i]);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_TEXTURE_BINDING_BUFFER, &old_textures[i]);
        ::glBindTexture(GL_TEXTURE_BUFFER, textures[i]);
    }
    ::glActiveTexture(GLenum(old_active));

    shader->set_uniform("view_model_matrix", view * model);
    shader->set_uniform("projection_matrix", projection);
    shader->set_uniform("volume_world_matrix", model);
    shader->set_uniform("view_normal_matrix",
        Matrix3d(view.linear() * model.linear().inverse().transpose()));
    shader->set_uniform("z_range", guides.z_range);
    shader->set_uniform("clipping_plane", clipping);
    shader->set_uniform("volume_mirrored",
        model.matrix().determinant() < 0.0);
    shader->set_uniform("slope.actived", guides.slope_active);
    shader->set_uniform("slope.normal_z", guides.slope_normal_z);
    shader->set_uniform("slope.volume_world_normal_matrix",
        guides.slope_world_normal_matrix);
    const auto color_at = [&](size_t material) {
        auto color = adjust_color_for_rendering(palette[material]);
        if (thumbnail && thumbnail->preserve_colors) {
            // GpuPaintProjectSave admits only opaque assembly overrides.
            color.a(1.0f);
        } else if (thumbnail && thumbnail->options.ban_light) {
            // The material map stores the filament ID in alpha, not its opacity.
            const size_t extruder = material ? material - 1u : thumbnail->base_extruder;
            color.a(float(255u - std::min(size_t(255u), extruder)) / 255.0f);
        }
        return color;
    };
    shader->set_uniform("uniform_color", color_at(0));
    shader->set_uniform("facet_state_color_count", int(palette.size()));
    for (int i = 0; i < int(palette.size()); ++i) {
        const std::string name = "facet_state_colors[" +
            std::to_string(i) + "]";
        shader->set_uniform(name.c_str(), color_at(size_t(i)));
    }
    shader->set_uniform("gpu_paint_source_position_buffer", int(kPositionUnit));
    shader->set_uniform("gpu_paint_source_facet_index_buffer", int(kFacetIndexUnit));
    shader->set_uniform("gpu_paint_source_facet_normal_buffer", int(kNormalUnit));
    shader->set_uniform("gpu_paint_root_display_buffer", int(kRootUnit));
    shader->set_uniform("gpu_paint_compact_group_buffer", int(kGroupUnit));
    shader->set_uniform("gpu_paint_compact_group_tail_buffer", int(kGroupTailUnit));
    shader->set_uniform("gpu_paint_compact_group_count",
        int(src.legacy_compact_uploaded_bytes / 16u));
    shader->set_uniform("gpu_paint_compact_group_split_words",
        int(src.legacy_compact_group_split_bytes / 4u));
    shader->set_uniform("gpu_paint_use_source_mesh_buffer", true);
    shader->set_uniform("gpu_paint_legacy_compact_baseline", true);
    shader->set_uniform("gpu_paint_indexed_source_depth", false);
    shader->set_uniform("gpu_paint_chunk_source_draw", false);
    shader->set_uniform("gpu_paint_reachable_source_draw", false);
    shader->set_uniform("gpu_paint_cow_sparse_draw", false);
    shader->set_uniform("gpu_paint_cow_parent_sparse_draw", false);
    shader->set_uniform("gpu_paint_committed_sparse_draw", false);
    shader->set_uniform("gpu_paint_compact_mixed_draw", false);
    shader->set_uniform("gpu_paint_archive_enabled", false);
    shader->set_uniform("persistent_hierarchy_preview_enabled", false);
    shader->set_uniform("persistent_hierarchy_fault_probe_only", false);
    shader->set_uniform("use_domain_state_buffer", false);
    shader->set_uniform("use_facet_state_buffer", false);
    shader->set_uniform("gpu_paint_root_display_enabled", false);
    shader->set_uniform("gpu_paint_source_depth_only", false);
    shader->set_uniform("gpu_paint_pending_only_draw", false);
    shader->set_uniform("gpu_height_paint_enabled", false);
    shader->set_uniform("gpu_paint_default_body_draw", false);
    shader->set_uniform("show_wireframe", false);
    for (int i = 0; i < 16 && ::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR; ++i) {}
    bool drawn = false;
    {
        // Clipping must use a point covered by this source triangle under MSAA.
        // Own this uniform for the draw and preserve the caller's actual value.
        struct CentroidUniformRestore {
            GLint location;
            GLint value;
            ~CentroidUniformRestore() noexcept { ::Slic3r::GUI::paint_compute::Uniform1i(location, value); }
        } restore_centroid {centroid_location, old_centroid};
        ::Slic3r::GUI::paint_compute::Uniform1i(centroid_location, GL_TRUE);
        if (::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR) {
            ::Slic3r::GUI::paint_compute::DrawArrays(GL_TRIANGLES, 0, geometry.index_count);
            drawn = ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
        }
    }
    drawn = ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR && drawn;
    shader->set_uniform("gpu_paint_legacy_compact_baseline", false);
    for (size_t i = 0; i < units.size(); ++i) {
        ::glActiveTexture(GL_TEXTURE0 + units[i]);
        ::glBindTexture(GL_TEXTURE_BUFFER, GLuint(old_textures[i]));
    }
    ::glActiveTexture(GLenum(old_active));
    if (!drawn) {
        candidate->failed.store(true, std::memory_order_release);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_legacy_compact_draw result=gl_rejected"
                << " mesh_idx=" << src.mesh_idx;
        });
        gpu_paint_release_legacy_compact_projection(src);
        src.legacy_compact_projection = candidate;
        return false;
    }
    if (drawn && (++candidate->draw_count <= 3u ||
                  candidate->draw_count % 60u == 0u)) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_legacy_compact_draw"
                << " mesh_idx=" << src.mesh_idx
                << " source_facets=" << src.source_facet_count
                << " draw_count=" << candidate->draw_count
                << " legacy_selector_submitted=0";
        });
    }
    return drawn;
}

} // namespace Slic3r::GUI
