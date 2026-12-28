// Optional full-STL camera diagnostic, included after ImportedOriginGlFixture.
// No default CTest invokes this mode. GPU intervals exclude setup/readback and
// are not application FPS: no Plater, SwapBuffers, compositor or mouse replay.
#include "libslic3r/PaintProfiling.hpp"
#include "libslic3r/SurfacePaint/PaintBVH.hpp"
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

namespace {
unsigned source_camera_setting(const char* name, unsigned fallback, unsigned minimum, unsigned maximum)
{
    const char* text = std::getenv(name);
    if (!text || !*text) return fallback;
    char* end = nullptr;
    const unsigned long value = std::strtoul(text, &end, 10);
    require(end && !*end && value >= minimum && value <= maximum, "invalid source-camera diagnostic setting");
    return unsigned(value);
}

struct SourceCameraReplayFrame {
    uint64_t original_render_count = 0u;
    Transform3d model = Transform3d::Identity();
    Transform3d camera = Transform3d::Identity();
    Transform3d projection = Transform3d::Identity();
};

bool source_camera_same_pose(const SourceCameraReplayFrame& a, const SourceCameraReplayFrame& b)
{
    return a.model.matrix().isApprox(b.model.matrix(), 0.0) &&
        a.camera.matrix().isApprox(b.camera.matrix(), 0.0) && a.projection.matrix().isApprox(b.projection.matrix(), 0.0);
}

uint64_t source_camera_hash_bytes(const void* data, size_t size)
{
    uint64_t hash = 1469598103934665603ull;
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (size_t index = 0u; index < size; ++index) { hash ^= bytes[index]; hash *= 1099511628211ull; }
    return hash;
}

uint64_t source_camera_verify_chunks(const MeshChunkTree& tree, const GpuPaintMeshResources& render)
{
    require(render.render_chunks.size() == tree.chunks().size() && render.render_chunk_facet_total == render.source_facet_count &&
        tree.facet_to_chunk().size() == render.source_facet_count && render.source_chunk_facet_texture != 0u &&
        render.source_chunk_facet_bytes == render.source_facet_count * sizeof(uint32_t), "source-camera real production chunk map allocation");
    std::vector<uint32_t> uploaded(render.source_facet_count);
    std::vector<uint8_t> seen(render.source_facet_count, 0u);
    GLint previous = 0; glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
    glBindBuffer(GL_COPY_READ_BUFFER, render.source_chunk_facet_buffer);
    glGetBufferSubData(GL_COPY_READ_BUFFER, 0, GLsizeiptr(render.source_chunk_facet_bytes), uploaded.data());
    glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous));
    size_t offset = 0u;
    for (size_t chunk_index = 0u; chunk_index < tree.chunks().size(); ++chunk_index) {
        const auto& chunk = tree.chunks()[chunk_index]; const auto& gpu_chunk = render.render_chunks[chunk_index];
        require(gpu_chunk.first_facet == offset && gpu_chunk.facet_count == chunk.facet_indices.size() &&
            gpu_chunk.bbox_local.min == chunk.bbox_local.min && gpu_chunk.bbox_local.max == chunk.bbox_local.max,
            "source-camera render chunk ranges and bounds must come from the actual producer");
        int previous_facet = -1;
        for (int facet : chunk.facet_indices) {
            require(facet > previous_facet && size_t(facet) < seen.size() && !seen[size_t(facet)] &&
                tree.facet_to_chunk()[size_t(facet)] == chunk_index && uploaded[offset] == uint32_t(facet),
                "source-camera GPU chunk order must cover each exact original source ID once");
            seen[size_t(facet)] = 1u; previous_facet = facet; ++offset;
        }
    }
    require(offset == render.source_facet_count && std::all_of(seen.begin(), seen.end(), [](uint8_t value) { return value == 1u; }) &&
        glGetError() == GL_NO_ERROR, "source-camera real chunk source IDs have full verified coverage");
    return source_camera_hash_bytes(uploaded.data(), uploaded.size() * sizeof(uint32_t));
}

struct SourceCameraSnapshot {
    uint64_t original_render_count = 0u, render_count = 0u, rgba_hash = 0u, depth_hash = 0u;
    size_t covered_pixels = 0u;
    std::string rgba_path, depth_path;
};

std::vector<SourceCameraReplayFrame> source_camera_load_replay(const char* path,
    unsigned width, unsigned height, unsigned samples, unsigned required_frames)
{
    std::ifstream input(std::filesystem::u8path(path));
    require(bool(input), "source-camera replay input must be readable");
    std::string line, magic;
    require(bool(std::getline(input, line)), "source-camera replay header is missing");
    std::istringstream header(line); header.imbue(std::locale::classic());
    unsigned file_width = 0u, file_height = 0u, file_samples = 0u, count = 0u;
    require(bool(header >> magic >> file_width >> file_height >> file_samples >> count) &&
        magic == "camera_replay_v1" && file_width == width && file_height == height && file_samples == samples &&
        count >= 32u && count <= 4096u && count >= required_frames,
        "source-camera replay header must match viewport/samples and contain all warmup/measured frames");
    header >> std::ws;
    require(header.eof(), "source-camera replay header has unexpected fields");
    std::vector<SourceCameraReplayFrame> result(count);
    for (auto& frame : result) {
        require(bool(std::getline(input, line)), "source-camera replay frame is missing");
        std::istringstream row(line); row.imbue(std::locale::classic());
        std::string count_text;
        require(bool(row >> count_text) && count_text.find_first_not_of("0123456789") == std::string::npos,
            "source-camera replay original render count must be an unsigned integer");
        std::istringstream count_stream(count_text); count_stream.imbue(std::locale::classic());
        require(bool(count_stream >> frame.original_render_count), "source-camera replay original render count overflow");
        for (auto* matrix : {&frame.model, &frame.camera, &frame.projection})
            for (unsigned element = 0u; element < 16u; ++element) {
                double value = 0.0;
                require(bool(row >> value) && std::isfinite(value), "source-camera replay needs 48 finite column-major matrix values");
                matrix->matrix().data()[element] = value;
            }
        row >> std::ws;
        require(row.eof(), "source-camera replay frame has unexpected fields");
    }
    while (std::getline(input, line))
        require(line.find_first_not_of(" \t\r") == std::string::npos, "source-camera replay has undeclared frames");
    require(input.eof(), "source-camera replay input read failed");
    return result;
}

struct SourceCameraTarget {
    GLuint fbo = 0u, color = 0u, depth = 0u;
    GLuint resolve = 0u, resolve_color = 0u, resolve_depth = 0u;
    unsigned width, height, requested_samples;
    bool requested_blend;
    GLint actual_samples = 0;
    SourceCameraTarget(unsigned w, unsigned h, unsigned samples, bool blend)
        : width(w), height(h), requested_samples(samples), requested_blend(blend)
    {
        GLint maximum = 0;
        glGetIntegerv(GL_MAX_SAMPLES, &maximum);
        require(samples == 1u || (samples == 4u && maximum >= 4), "requested source-camera MSAA is unavailable");
        const auto allocate = [&](GLuint& target, GLuint& rgba, GLuint& z, bool multisample) {
            glGenFramebuffers(1, &target); glBindFramebuffer(GL_FRAMEBUFFER, target);
            glGenRenderbuffers(1, &rgba); glBindRenderbuffer(GL_RENDERBUFFER, rgba);
            if (multisample) glRenderbufferStorageMultisample(GL_RENDERBUFFER, GLsizei(samples), GL_RGBA8, GLsizei(w), GLsizei(h));
            else glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, GLsizei(w), GLsizei(h));
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rgba);
            glGenRenderbuffers(1, &z); glBindRenderbuffer(GL_RENDERBUFFER, z);
            if (multisample) glRenderbufferStorageMultisample(GL_RENDERBUFFER, GLsizei(samples), GL_DEPTH24_STENCIL8, GLsizei(w), GLsizei(h));
            else glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, GLsizei(w), GLsizei(h));
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, z);
            require(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "source-camera complete FBO");
        };
        allocate(fbo, color, depth, samples > 1u);
        glGetIntegerv(GL_SAMPLES, &actual_samples);
        require((samples == 1u && actual_samples == 0) || (samples == 4u && actual_samples == 4), "source-camera actual sample count differs");
        if (samples > 1u) allocate(resolve, resolve_color, resolve_depth, false);
        require(glGetError() == GL_NO_ERROR, "source-camera FBO allocation GL error");
    }
    void clear() const
    {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo); glViewport(0, 0, GLsizei(width), GLsizei(height));
        if (requested_blend) {
            glEnable(GL_BLEND); glBlendEquation(GL_FUNC_ADD);
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        } else glDisable(GL_BLEND);
        glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST); glDisable(GL_STENCIL_TEST);
        glDisable(GL_COLOR_LOGIC_OP); glDisable(GL_POLYGON_OFFSET_FILL);
        if (requested_samples > 1u) glEnable(GL_MULTISAMPLE); else glDisable(GL_MULTISAMPLE);
        glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDepthMask(GL_TRUE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(.04f, .05f, .06f, 1.f); glClearDepth(1.);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    }
    void bind_resolved() const
    {
        if (requested_samples > 1u) {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo); glBindFramebuffer(GL_DRAW_FRAMEBUFFER, resolve);
            glBlitFramebuffer(0, 0, GLint(width), GLint(height), 0, 0, GLint(width), GLint(height),
                GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT, GL_NEAREST);
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, resolve ? resolve : fbo);
    }
    size_t depth_witness() const
    {
        bind_resolved();
        std::vector<float> values(size_t(width) * height);
        glReadPixels(0, 0, GLsizei(width), GLsizei(height), GL_DEPTH_COMPONENT, GL_FLOAT, values.data());
        size_t covered = 0u;
        for (float value : values) { require(std::isfinite(value), "finite source-camera depth"); covered += value < 1.f; }
        require(covered > 64u && glGetError() == GL_NO_ERROR, "source-camera real full-STL draw witness");
        return covered;
    }
    SourceCameraSnapshot snapshot(const std::string& base, uint64_t original, uint64_t rendered) const
    {
        bind_resolved();
        std::vector<uint8_t> rgba(size_t(width) * height * 4u);
        std::vector<float> z(size_t(width) * height);
        glReadPixels(0, 0, GLsizei(width), GLsizei(height), GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        glReadPixels(0, 0, GLsizei(width), GLsizei(height), GL_DEPTH_COMPONENT, GL_FLOAT, z.data());
        SourceCameraSnapshot result;
        result.original_render_count = original; result.render_count = rendered;
        result.rgba_hash = source_camera_hash_bytes(rgba.data(), rgba.size());
        result.depth_hash = source_camera_hash_bytes(z.data(), z.size() * sizeof(float));
        for (float value : z) { require(std::isfinite(value), "source-camera correctness snapshot finite depth"); result.covered_pixels += value < 1.f; }
        result.rgba_path = base + ".rgba8"; result.depth_path = base + ".depth-f32";
        std::ofstream color(result.rgba_path, std::ios::binary), depth_file(result.depth_path, std::ios::binary);
        color.write(reinterpret_cast<const char*>(rgba.data()), std::streamsize(rgba.size()));
        depth_file.write(reinterpret_cast<const char*>(z.data()), std::streamsize(z.size() * sizeof(float)));
        require(bool(color) && bool(depth_file) && result.covered_pixels > 64u && glGetError() == GL_NO_ERROR,
            "source-camera independent correctness snapshot raw files and real coverage");
        return result;
    }
    ~SourceCameraTarget()
    {
        glBindFramebuffer(GL_FRAMEBUFFER, 0u);
        glDeleteRenderbuffers(1, &resolve_depth); glDeleteRenderbuffers(1, &resolve_color); glDeleteFramebuffers(1, &resolve);
        glDeleteRenderbuffers(1, &depth); glDeleteRenderbuffers(1, &color); glDeleteFramebuffers(1, &fbo);
    }
};

struct SourceCameraQueries {
    std::vector<GLuint> ids;
    explicit SourceCameraQueries(unsigned frames) : ids(size_t(frames) * 2u)
    {
        glGenQueries(GLsizei(ids.size()), ids.data());
        require(std::all_of(ids.begin(), ids.end(), [](GLuint id) { return id != 0u; }), "source-camera timestamp queries");
    }
    ~SourceCameraQueries() { glDeleteQueries(GLsizei(ids.size()), ids.data()); }
};

uint64_t source_camera_hash_matrix(uint64_t hash, const Transform3d& camera)
{
    for (int index = 0; index < 16; ++index) {
        uint64_t bits = 0u;
        const double value = camera.matrix().data()[index];
        static_assert(sizeof(bits) == sizeof(value));
        std::memcpy(&bits, &value, sizeof(bits));
        for (unsigned byte = 0u; byte < 8u; ++byte) { hash ^= (bits >> (byte * 8u)) & 255u; hash *= 1099511628211ull; }
    }
    return hash;
}

double source_camera_percentile(std::vector<double> values, double fraction)
{
    require(!values.empty(), "source-camera percentile requires measured GPU samples");
    std::sort(values.begin(), values.end());
    return values[size_t(std::ceil(fraction * double(values.size() - 1u)))];
}

void source_camera_replay(GLuint work, GLuint publish, const char* asset,
    const std::filesystem::path& output, GpuPaintTest::CaseMetrics& metrics)
{
    const unsigned width = source_camera_setting("CREALITY_GPU_PAINT_TEST_CAMERA_WIDTH", 1280u, 320u, 1920u);
    const unsigned height = source_camera_setting("CREALITY_GPU_PAINT_TEST_CAMERA_HEIGHT", 720u, 180u, 1080u);
    const unsigned samples = source_camera_setting("CREALITY_GPU_PAINT_TEST_CAMERA_SAMPLES", 1u, 1u, 4u);
    const unsigned frames = source_camera_setting("CREALITY_GPU_PAINT_TEST_CAMERA_FRAMES", 32u, 32u, 240u);
    const unsigned warmup = source_camera_setting("CREALITY_GPU_PAINT_TEST_CAMERA_WARMUP", 4u, 4u, 64u);
    const bool blend_requested = source_camera_setting("CREALITY_GPU_PAINT_TEST_CAMERA_BLEND", 0u, 0u, 1u) != 0u;
    const bool single_inflight = source_camera_setting("CREALITY_GPU_PAINT_TEST_CAMERA_SINGLE_INFLIGHT", 0u, 0u, 1u) != 0u;
    const bool actual_real_chunks = source_camera_setting("CREALITY_GPU_PAINT_TEST_CAMERA_REAL_CHUNKS", 0u, 0u, 1u) != 0u;
    const bool correctness_snapshots = source_camera_setting("CREALITY_GPU_PAINT_TEST_CAMERA_SNAPSHOTS", 0u, 0u, 1u) != 0u;
    const char* replay_path = std::getenv("CREALITY_GPU_PAINT_TEST_CAMERA_REPLAY_PATH");
    const bool actual_frame_replay = replay_path && *replay_path;
    const auto replay = actual_frame_replay ? source_camera_load_replay(replay_path, width, height, samples, warmup + frames) :
        std::vector<SourceCameraReplayFrame>{};
    const char* flat = std::getenv("CREALITY_GPU_PAINT_BODY_FLAT_DIAGNOSTIC");
    const bool flat_requested = flat && std::strcmp(flat, "1") == 0;
    std::cout << "ActualSourceCamera phase=load path=" << asset << " repair_enabled=1 simplification=0" << std::endl;
    TriangleMesh mesh;
    require(mesh.ReadSTLFile(asset, true) && mesh.facets_count() == 8'461'756u, "source-camera exact original repaired 8461756-facet STL");
    uint64_t raw_geometry_hash = 0u, geometry_hash = 0u;
    require(gpu_paint_hierarchy_compatibility_mesh_hash(mesh, raw_geometry_hash), "source-camera original geometry digest");
    const Vec3d source_center = mesh.bounding_box().center();
    // The GUI's STL import centers each ModelVolume before paint entry. Use
    // that same public producer, rather than benchmarking the file coordinate
    // frame or assuming a hard-coded geometry digest from a different run.
    {
        Model centered_source;
        auto* source_volume = centered_source.add_object()->add_volume(
            std::move(mesh), ModelVolumeType::MODEL_PART, true, false);
        mesh = source_volume->mesh();
    }
    require(gpu_paint_hierarchy_compatibility_mesh_hash(mesh, geometry_hash), "source-camera GUI-centered source digest");
    require(!actual_frame_replay || geometry_hash == 4'640'874'003'355'003'480ull,
        "source-camera actual GUI matrix replay requires the matching centered STL geometry");
    const size_t vertices = mesh.its.vertices.size();
    metrics.sample_host("actual_stl_loaded_before_native_empty_entry", surface_paint_host_memory().stats().used_bytes);
    std::cout << "ActualSourceCamera phase=empty_entry facets=" << mesh.facets_count() << " vertices=" << vertices
        << " raw_geometry_hash=" << raw_geometry_hash << " geometry_hash=" << geometry_hash
        << " source_center_x=" << source_center.x() << " source_center_y=" << source_center.y() << " source_center_z=" << source_center.z()
        << " source_bytes=" << std::filesystem::file_size(std::filesystem::u8path(asset))
        << " cpu_seed_search=0 painted_predecessor=0 history_replay=0" << std::endl;
    const TriangleSelector::TriangleSplittingData empty;
    // Match the painter's actual BVH producer and lightweight entry parameters.
    // Declare the tree first: it must outlive the fixture's borrowed stroke view.
    MeshChunkTree chunks;
    if (actual_real_chunks) {
        PaintChunkBuildParams params; params.build_neighbor_chunks = false; params.build_vertex_indices = false;
        std::cout << "ActualSourceCamera phase=chunk_build target_facets=" << params.target_facets_per_chunk << std::endl;
        chunks.set_mesh_index(0); chunks.build_from_mesh(mesh, params);
        require(chunks.chunks().size() == 33054u, "source-camera real GUI chunk count");
    }
    ImportedOriginGlFixture fixture(work, publish, metrics, std::move(mesh), &empty, 16'000'000u, true, true,
        actual_real_chunks ? &chunks : nullptr);
    auto& render = fixture.render;
    const uint64_t chunk_source_ids_hash = actual_real_chunks ? source_camera_verify_chunks(chunks, render) : 0u;
    require(actual_real_chunks || (render.render_chunks.empty() && render.source_chunk_facet_texture == 0u),
        "source-camera standard benchmark retains its full-source indexed-only fixture");
    const auto owner = fixture.gpu.owner;
    const auto value = owner->current();
    const auto baseline = owner->current_page_baseline();
    const auto annotation_epoch = fixture.volume->mmu_segmentation_facets.timestamp();
    require(fixture.values.front().nodes.empty() && baseline.valid() && baseline.root_count == 8'461'756u &&
        baseline.default_state == SurfacePaintState::Unpainted && owner->history_size() == 0u &&
        baseline.cpu_store_fallback_available && baseline.compatibility_identity_available &&
        value->kind() == GpuPaintCanonicalStoreValueKind::StoreProjection &&
        render.index_count == GLsizei(3u * baseline.root_count), "source-camera exact native empty Store origin");
    render.enabled_for_mesh = true;
    // Fixture bootstrap stages its Ready residency while the disposable
    // renderer is still disabled. The real painter enables it before staging,
    // so repeat the existing idempotent producer to install the exact empty
    // active-root derivative; never fabricate a ready flag or Page authority.
    require(fixture.pipeline.stage_persistent_hierarchy_preview(render, fixture.stroke, baseline.revision.commit_revision) &&
        render.committed_active_roots_ready && render.committed_active_root_count == 0u &&
        render.committed_active_root_commit_revision == baseline.revision.commit_revision &&
        render.committed_active_root_logical_hash == fixture.imported_origin.store.identity().visible_hash,
        "source-camera normal painter staging must prove the empty committed active roots");
    uint64_t model_volume_geometry_hash = 0u;
    require(gpu_paint_hierarchy_compatibility_mesh_hash(fixture.volume->mesh(), model_volume_geometry_hash),
        "source-camera live ModelVolume geometry diagnostic");
    require(!actual_frame_replay || model_volume_geometry_hash == geometry_hash,
        "source-camera actual GUI matrix replay must retain the matching ModelVolume geometry");
    SourceCameraTarget target(width, height, samples, blend_requested);
    target.clear();
    const bool actual_blend = glIsEnabled(GL_BLEND) == GL_TRUE;
    GLint blend_src_rgb = 0, blend_dst_rgb = 0, blend_src_alpha = 0, blend_dst_alpha = 0;
    GLint blend_equation_rgb = 0, blend_equation_alpha = 0;
    glGetIntegerv(GL_BLEND_SRC_RGB, &blend_src_rgb); glGetIntegerv(GL_BLEND_DST_RGB, &blend_dst_rgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &blend_src_alpha); glGetIntegerv(GL_BLEND_DST_ALPHA, &blend_dst_alpha);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &blend_equation_rgb); glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &blend_equation_alpha);
    SourceCameraQueries queries(frames);
    auto* shader = wxGetApp().get_shader("gpu_paint_gouraud");
    require(shader && wxGetApp().get_shader("gpu_paint_source_body"), "source-camera actual production shaders");
    const auto bounds = fixture.gpu.mesh.bounding_box();
    const double extent = bounds.size().maxCoeff();
    require(extent > 0.0 && std::isfinite(extent), "source-camera finite original source bounds");
    Transform3d projection = Transform3d::Identity();
    projection.matrix()(0, 0) = double(height) / double(width);
    GpuPaintIndexedBodyGuides guides;
    guides.z_range = {{-std::numeric_limits<float>::max(), std::numeric_limits<float>::max()}};
    const bool display_aa = PaintProfiling::gpu_paint_sparse_preview_display_aa_enabled();
    const auto immutable = [&] {
        require(owner->current() == value && owner->history_size() == 0u && owner->history_cursor() == 0u &&
            GpuPaintPageDisplayLeaseState::same_baseline(baseline, owner->current_page_baseline()) &&
            render.paged_store_residency == fixture.gpu.source &&
            render.paged_store_residency->canonical_store_owner() == owner &&
            fixture.volume->mmu_segmentation_facets.empty() &&
            fixture.volume->mmu_segmentation_facets.timestamp() == annotation_epoch,
            "source-camera rendering must not change exact native owner/annotation/history");
    };
    const std::string vendor(reinterpret_cast<const char*>(glGetString(GL_VENDOR)));
    const std::string device(reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
    const std::string version(reinterpret_cast<const char*>(glGetString(GL_VERSION)));
    std::cout << "ActualSourceCamera phase=ready vendor=" << vendor
        << " renderer=" << device << " version=" << version << " width=" << width << " height=" << height
        << " requested_samples=" << samples << " actual_gl_samples=" << target.actual_samples
        << " flat_requested=" << flat_requested << " display_aa=" << display_aa
        << " actual_blend=" << actual_blend << " blend_src_rgb=" << blend_src_rgb << " blend_dst_rgb=" << blend_dst_rgb
        << " blend_src_alpha=" << blend_src_alpha << " blend_dst_alpha=" << blend_dst_alpha
        << " blend_equation_rgb=" << blend_equation_rgb << " blend_equation_alpha=" << blend_equation_alpha
        << " single_inflight=" << single_inflight
        << " camera_mode=" << (actual_frame_replay ? "actual_frame_replay" : "synthetic_orbit_zoom")
        << " replay_input_frames=" << replay.size()
        << " actual_real_chunks=" << actual_real_chunks << " render_chunk_count=" << render.render_chunks.size()
        << " render_chunk_facet_total=" << render.render_chunk_facet_total << " chunk_source_ids_hash=" << chunk_source_ids_hash
        << " correctness_snapshots=" << correctness_snapshots
        << " index_count=" << render.index_count << " source_gpu_bytes=" << fixture.source_geometry_bytes
        << " model_volume_geometry_hash=" << model_volume_geometry_hash
        << " committed_active_roots_ready=" << render.committed_active_roots_ready
        << " committed_active_root_count=" << render.committed_active_root_count
        << " warmup=" << warmup << " measured_frames=" << frames << " cull_face=0 actual_plater_wx=0" << std::endl;
    struct Frame {
        SourceCameraReplayFrame matrices;
        uint64_t render_count = 0u;
        double cpu_us = 0.0, gpu_us = 0.0, wait_us = 0.0, wall_us = 0.0;
    };
    std::vector<Frame> measured(frames);
    uint64_t trajectory_hash = 1469598103934665603ull;
    size_t covered_pixels = 0u;
    uint64_t warmup_cache_hits = 0u, warmup_render_calls = 0u;
    const auto prepare_draw = [&] {
        target.clear(); shader->start_using();
        shader->set_uniform("z_range", guides.z_range); shader->set_uniform("slope.actived", false);
        const Matrix3d world_normal = Matrix3d::Identity();
        shader->set_uniform("slope.normal_z", 0.f); shader->set_uniform("slope.volume_world_normal_matrix", world_normal);
        shader->set_uniform("gpu_height_preview_enabled", false); shader->set_uniform("uniform_color", fixture.palette.front());
    };
    const auto draw = [&](const SourceCameraReplayFrame& matrices) {
        return fixture.renderer.render_mesh(render, fixture.palette, matrices.model, matrices.camera, matrices.projection,
            {{0.f, 0.f, 0.f, 1.f}}, false, RenderBackend::SparsePreview, display_aa, false, 0u, nullptr, false,
            0u, false, nullptr, false, false, nullptr, false, &guides, false);
    };
    for (unsigned index = 0u; index < warmup + frames; ++index) {
        SourceCameraReplayFrame matrices;
        if (actual_frame_replay) matrices = replay[index];
        else {
            const double t = double(index) / double(warmup + frames);
            const double yaw = .35 + .30 * std::sin(2.0 * PI * t) + .001 * double(index);
            const double pitch = -.55 + .10 * std::cos(2.0 * PI * t);
            const double zoom = 1.0 + .16 * std::sin(4.0 * PI * t);
            matrices.camera.linear() = (Eigen::AngleAxisd(pitch, Vec3d::UnitX()) * Eigen::AngleAxisd(yaw, Vec3d::UnitZ())).toRotationMatrix() * (1.45 * zoom / extent);
            matrices.camera.translation() = -matrices.camera.linear() * bounds.center();
            matrices.projection = projection;
        }
        if (index > warmup) {
            const auto& previous = measured[index - warmup - 1u].matrices;
            require(!matrices.camera.matrix().isApprox(previous.camera.matrix(), 1.e-14) ||
                !matrices.model.matrix().isApprox(previous.model.matrix(), 1.e-14) ||
                !matrices.projection.matrix().isApprox(previous.projection.matrix(), 1.e-14),
                "source-camera trajectory must reject static cache reuse");
        }
        const auto frame_started = std::chrono::steady_clock::now();
        prepare_draw();
        const auto view = render.paged_store_residency->view();
        require(view.resident && view.publication_verified && view.root_count == baseline.root_count, "source-camera full verified source residency");
        const auto hits_before = render.hover_frame_cache_hit_count;
        const auto renders_before = render.gpu_render_count;
        const bool timing = index >= warmup;
        const unsigned measured_index = timing ? index - warmup : 0u;
        if (timing) glQueryCounter(queries.ids[measured_index * 2u], GL_TIMESTAMP);
        const auto started = std::chrono::steady_clock::now();
        const bool drawn = draw(matrices);
        const double cpu_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started).count();
        if (timing) glQueryCounter(queries.ids[measured_index * 2u + 1u], GL_TIMESTAMP);
        shader->stop_using();
        double wait_us = 0.0;
        if (timing && single_inflight) {
            const auto wait_started = std::chrono::steady_clock::now();
            const auto wait_deadline = wait_started + std::chrono::seconds(60);
            glFlush();
            for (;;) {
                GLuint ready = GL_FALSE;
                glGetQueryObjectuiv(queries.ids[measured_index * 2u + 1u], GL_QUERY_RESULT_AVAILABLE, &ready);
                if (ready == GL_TRUE) break;
                require(std::chrono::steady_clock::now() < wait_deadline, "source-camera finite single-inflight query wait");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            wait_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - wait_started).count();
        }
        const double wall_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - frame_started).count();
        require(drawn && render.last_render_used_gpu && !render.last_render_provisional &&
            !render.last_render_used_pending_composite && render.committed_active_roots_ready &&
            render.committed_active_root_count == 0u &&
            (!timing || (render.hover_frame_cache_hit_count == hits_before && render.gpu_render_count == renders_before + 1u)) &&
            glGetError() == GL_NO_ERROR, "source-camera needs a fresh complete exact GPU redraw, not cache/provisional/CPU");
        immutable();
        if (timing) {
            measured[measured_index] = {matrices, render.gpu_render_count, cpu_us, 0.0, wait_us, wall_us};
            trajectory_hash = source_camera_hash_matrix(trajectory_hash, matrices.camera);
        } else {
            warmup_cache_hits += render.hover_frame_cache_hit_count - hits_before;
            warmup_render_calls += render.gpu_render_count - renders_before;
            glFinish(); // Initial internal capture is allowed only outside measurement.
        }
        if (index == warmup - 1u) {
            covered_pixels = target.depth_witness();
            std::cout << "ActualSourceCamera phase=warmup_complete requested_frames=" << warmup
                << " actual_renderer_calls=" << warmup_render_calls << " internal_cache_hits=" << warmup_cache_hits
                << " measured_cache_hits_allowed=0" << std::endl;
        }
        if ((index + 1u) % 8u == 0u) std::cout << "ActualSourceCamera phase=submit progress=" << index + 1u << '/' << warmup + frames << std::endl;
    }
    glFlush();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    auto progress = std::chrono::steady_clock::now();
    for (;;) {
        GLuint ready = GL_FALSE;
        glGetQueryObjectuiv(queries.ids.back(), GL_QUERY_RESULT_AVAILABLE, &ready);
        if (ready == GL_TRUE) break;
        require(std::chrono::steady_clock::now() < deadline, "source-camera finite delayed GPU query drain");
        if (std::chrono::steady_clock::now() - progress > std::chrono::seconds(1)) {
            std::cout << "ActualSourceCamera phase=waiting_gpu_results frames=" << frames << std::endl;
            progress = std::chrono::steady_clock::now();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::vector<double> gpu_times, cpu_times, wait_times, wall_times;
    std::ofstream csv(output.string() + ".frames.csv"); require(bool(csv), "source-camera CSV output");
    csv << std::setprecision(17) << "frame,render_count,gpu_interval_us,cpu_submit_us,index_count,wait_us,wall_us";
    for (unsigned index = 0u; index < 16u; ++index) csv << ",view_m" << index;
    csv << ",original_render_count";
    for (unsigned index = 0u; index < 16u; ++index) csv << ",model_m" << index;
    for (unsigned index = 0u; index < 16u; ++index) csv << ",projection_m" << index;
    csv << '\n';
    for (unsigned index = 0u; index < frames; ++index) {
        GLuint64 begin = 0u, end = 0u;
        glGetQueryObjectui64v(queries.ids[index * 2u], GL_QUERY_RESULT, &begin);
        glGetQueryObjectui64v(queries.ids[index * 2u + 1u], GL_QUERY_RESULT, &end);
        require(end > begin, "source-camera valid nonzero GPU timestamp interval");
        auto& frame = measured[index]; frame.gpu_us = double(end - begin) / 1000.0;
        gpu_times.push_back(frame.gpu_us); cpu_times.push_back(frame.cpu_us);
        wait_times.push_back(frame.wait_us); wall_times.push_back(frame.wall_us);
        csv << index << ',' << frame.render_count << ',' << frame.gpu_us << ',' << frame.cpu_us << ',' << render.index_count
            << ',' << frame.wait_us << ',' << frame.wall_us;
        for (unsigned element = 0u; element < 16u; ++element) csv << ',' << frame.matrices.camera.matrix().data()[element];
        csv << ',' << frame.matrices.original_render_count;
        for (unsigned element = 0u; element < 16u; ++element) csv << ',' << frame.matrices.model.matrix().data()[element];
        for (unsigned element = 0u; element < 16u; ++element) csv << ',' << frame.matrices.projection.matrix().data()[element];
        csv << '\n';
    }
    require(bool(csv) && glGetError() == GL_NO_ERROR, "source-camera complete delayed GPU results and CSV");
    const size_t last_covered_pixels = target.depth_witness();
    // Readback changes GPU pacing, so all additional correctness draws happen
    // only after every measured timestamp has been retrieved. The CSV render
    // count, not a profile-line total, identifies the performance population.
    std::vector<SourceCameraSnapshot> snapshots;
    if (correctness_snapshots) {
        std::vector<size_t> poses;
        for (size_t index = 0u; index < measured.size() && poses.size() < 3u; ++index)
            if (std::none_of(poses.begin(), poses.end(), [&](size_t prior) {
                return source_camera_same_pose(measured[prior].matrices, measured[index].matrices);
            })) poses.push_back(index);
        std::cout << "ActualSourceCamera phase=correctness_readback measured_queries_complete=1 unique_poses=" << poses.size()
            << " readback_changes_pacing=1 additional_draws_outside_measurement=1" << std::endl;
        for (size_t index : poses) {
            const auto& matrices = measured[index].matrices;
            const auto hits = render.hover_frame_cache_hit_count, renders = render.gpu_render_count;
            prepare_draw(); const bool drawn = draw(matrices); shader->stop_using();
            require(drawn && render.last_render_used_gpu && !render.last_render_provisional && !render.last_render_used_pending_composite &&
                render.committed_active_roots_ready && render.committed_active_root_count == 0u &&
                render.hover_frame_cache_hit_count == hits && render.gpu_render_count == renders + 1u,
                "source-camera correctness redraw must use the complete exact GPU path");
            immutable();
            snapshots.push_back(target.snapshot(output.string() + ".snapshot-" + std::to_string(snapshots.size()),
                matrices.original_render_count, render.gpu_render_count));
        }
    }
    uint64_t after_hash = 0u;
    require(gpu_paint_hierarchy_compatibility_mesh_hash(fixture.gpu.mesh, after_hash) && after_hash == geometry_hash, "source-camera original repaired geometry unchanged");
    immutable();
    std::ofstream summary(output.string() + ".camera.json"); require(bool(summary), "source-camera summary output");
    summary << std::setprecision(12) << "{\n  \"scope\":\"real full8461756-facet repaired STL; normal native-empty render_mesh; GPUtimestamp interval excludes setup/readback; no application FPS claim\",\n  \"asset\":";
    GpuPaintTest::json_string(summary, asset);
    summary << ",\n  \"actual_frame_replay\":" << (actual_frame_replay ? "true" : "false")
        << ",\n  \"camera_mode\":\"" << (actual_frame_replay ? "actual_frame_replay" : "synthetic_orbit_zoom") << "\""
        << ",\n  \"replay_input_frames\":" << replay.size()
        << ",\n  \"replay_warmup_first_index\":0,\n  \"replay_measured_first_index\":" << warmup
        << ",\n  \"replay_path\":";
    if (actual_frame_replay) GpuPaintTest::json_string(summary, replay_path); else summary << "null";
    summary << ",\n  \"vendor\":"; GpuPaintTest::json_string(summary, vendor);
    summary << ",\n  \"renderer\":"; GpuPaintTest::json_string(summary, device);
    summary << ",\n  \"gl_version\":"; GpuPaintTest::json_string(summary, version);
    summary << ",\n  \"actual_real_chunks\":" << (actual_real_chunks ? "true" : "false")
        << ",\n  \"render_chunk_count\":" << render.render_chunks.size()
        << ",\n  \"render_chunk_facet_total\":" << render.render_chunk_facet_total
        << ",\n  \"chunk_source_ids_hash\":" << chunk_source_ids_hash
        << ",\n  \"chunk_source_ids_full_gpu_readback_verified\":" << (actual_real_chunks ? "true" : "false")
        << ",\n  \"correctness_snapshots_enabled\":" << (correctness_snapshots ? "true" : "false")
        << ",\n  \"snapshot_scope\":\"up to 3 unique full matrix triples; additional redraw/readback only after measured query results; readback changes pacing; raw RGBA8 and native float32 depth, bottom-left row origin\""
        << ",\n  \"correctness_snapshots\":[";
    for (size_t index = 0u; index < snapshots.size(); ++index) {
        const auto& snapshot = snapshots[index];
        if (index) summary << ',';
        summary << "{\"original_render_count\":" << snapshot.original_render_count << ",\"render_count\":" << snapshot.render_count
            << ",\"rgba_hash\":" << snapshot.rgba_hash << ",\"depth_hash\":" << snapshot.depth_hash
            << ",\"covered_pixels\":" << snapshot.covered_pixels << ",\"rgba_path\":";
        GpuPaintTest::json_string(summary, snapshot.rgba_path);
        summary << ",\"depth_path\":"; GpuPaintTest::json_string(summary, snapshot.depth_path); summary << '}';
    }
    summary << ']';
    summary << ",\n  \"raw_geometry_hash\":" << raw_geometry_hash << ",\n  \"geometry_hash\":" << geometry_hash
        << ",\n  \"model_volume_geometry_hash\":" << model_volume_geometry_hash << ",\n  \"vertices\":" << vertices
        << ",\n  \"facets\":8461756,\n  \"index_count\":" << render.index_count
        << ",\n  \"width\":" << width << ",\n  \"height\":" << height << ",\n  \"requested_samples\":" << samples
        << ",\n  \"actual_gl_samples\":" << target.actual_samples << ",\n  \"flat_requested\":" << (flat_requested ? "true" : "false")
        << ",\n  \"blend_requested\":" << (blend_requested ? "true" : "false") << ",\n  \"actual_blend\":" << (actual_blend ? "true" : "false")
        << ",\n  \"blend_src_rgb\":" << blend_src_rgb << ",\n  \"blend_dst_rgb\":" << blend_dst_rgb
        << ",\n  \"blend_src_alpha\":" << blend_src_alpha << ",\n  \"blend_dst_alpha\":" << blend_dst_alpha
        << ",\n  \"blend_equation_rgb\":" << blend_equation_rgb << ",\n  \"blend_equation_alpha\":" << blend_equation_alpha
        << ",\n  \"single_inflight\":" << (single_inflight ? "true" : "false")
        << ",\n  \"submission_mode\":\"" << (single_inflight ? "per_frame_end_timestamp_ready" : "continuous_enqueue") << "\""
        << ",\n  \"measured_frames\":" << frames << ",\n  \"warmup_frames\":" << warmup
        << ",\n  \"warmup_actual_renderer_calls\":" << warmup_render_calls << ",\n  \"warmup_internal_cache_hits\":" << warmup_cache_hits
        << ",\n  \"trajectory_hash\":" << trajectory_hash << ",\n  \"first_covered_pixels\":" << covered_pixels << ",\n  \"last_covered_pixels\":" << last_covered_pixels
        << ",\n  \"gpu_p50_us\":" << source_camera_percentile(gpu_times, .50)
        << ",\n  \"gpu_p95_us\":" << source_camera_percentile(gpu_times, .95)
        << ",\n  \"gpu_p99_us\":" << source_camera_percentile(gpu_times, .99)
        << ",\n  \"cpu_submit_p50_us\":" << source_camera_percentile(cpu_times, .50)
        << ",\n  \"cpu_submit_p95_us\":" << source_camera_percentile(cpu_times, .95)
        << ",\n  \"wait_p50_us\":" << source_camera_percentile(wait_times, .50)
        << ",\n  \"wait_p95_us\":" << source_camera_percentile(wait_times, .95)
        << ",\n  \"wall_p50_us\":" << source_camera_percentile(wall_times, .50)
        << ",\n  \"wall_p95_us\":" << source_camera_percentile(wall_times, .95)
        << ",\n  \"application_fps\":null,\n  \"gui_samples_match_claim\":false,\n  \"original_annotation_and_history_unchanged\":true\n}\n";
    require(bool(summary), "source-camera complete summary output");
    std::cout << "ActualSourceCamera phase=complete measured_frames=" << frames
        << " gpu_p50_us=" << source_camera_percentile(gpu_times, .50) << " gpu_p95_us=" << source_camera_percentile(gpu_times, .95)
        << " cpu_submit_p50_us=" << source_camera_percentile(cpu_times, .50) << " geometry_hash=" << geometry_hash
        << " trajectory_hash=" << trajectory_hash << " flat_requested=" << flat_requested
        << " camera_mode=" << (actual_frame_replay ? "actual_frame_replay" : "synthetic_orbit_zoom")
        << " actual_blend=" << actual_blend << " single_inflight=" << single_inflight
        << " wait_p50_us=" << source_camera_percentile(wait_times, .50) << " wall_p50_us=" << source_camera_percentile(wall_times, .50)
        << " gpu_timestamp_delayed_read=1 per_frame_finish=0 application_fps_unmeasured=1" << std::endl;
    metrics.sample_host("actual_stl_camera_gpu_intervals_complete", surface_paint_host_memory().stats().used_bytes);
}
} // namespace

void test_actual_source_camera_runtime(GLuint work, GLuint publish, const char* output, const char* resources)
{
    const char* asset = std::getenv("CREALITY_GPU_PAINT_TEST_IMPORTED_ORIGIN_ASSET_PATH");
    require(asset && *asset, "source-camera mode requires CREALITY_GPU_PAINT_TEST_IMPORTED_ORIGIN_ASSET_PATH");
    const std::filesystem::path path = output ? output : "actual_source_camera.metrics.json";
    HeightTriangleHiddenApp app(resources, path.parent_path() / (path.stem().string() + "_isolated_app_data"));
    GpuPaintTest::RegressionMetrics metrics("actual_source_camera_gpu",
        "Optional original repaired8461756-facet STL normal native-empty GPU camera replay. GPUtimestamp interval distributions and real framebuffer witness, no simplified geometry, no CPU seed/paint/history replay, no application FPS or matching GUI MSAA claim.");
    metrics.run("actual_full_stl_native_empty_orbit_zoom_gpu_intervals", [&](auto& sample) { source_camera_replay(work, publish, asset, path, sample); });
    metrics.write(path);
    require(metrics.passed(), "actual source-camera diagnostic failed");
}
