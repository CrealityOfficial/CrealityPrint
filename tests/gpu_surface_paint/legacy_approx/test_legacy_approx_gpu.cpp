// Optional diagnostic for the converted project, using the existing real-WORK helpers.
#include "../NativeComputeContext.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compute/ComputeBackend.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compute/ComputeProgram.hpp"
#include "../test_working_archive_runtime_gl.cpp"
#include <nlohmann/json.hpp>
#include <limits>

namespace {
uint64_t shader_source_hash(const std::string& source)
{
    uint64_t hash = 1469598103934665603ull;
    for (unsigned char byte : source) { hash ^= byte; hash *= 1099511628211ull; }
    return hash;
}

class ApproxShaderCapture {
public:
    explicit ApproxShaderCapture(nlohmann::json& evidence) : m_evidence(evidence), m_original(glad_glShaderSource)
    {
        require(active == nullptr && forward == nullptr && m_original, "exclusive owned shader-source observation");
        const auto read = [](const char* kernel) {
            const auto path = std::filesystem::u8path(resources_dir()) / "shaders/140/surface_paint" /
                (std::string("gpu_surface_paint_persistent_hierarchy_") + kernel + ".cs");
            std::ifstream input(path, std::ios::binary);
            require(bool(input), "production shader reference input");
            std::string source{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
            require(!input.bad(), "production shader reference read");
            return source;
        };
        m_work = read("work");
        m_publish = read("publish");
        m_evidence["shader_reference"] = {{"work_bytes", m_work.size()}, {"work_fnv64", shader_source_hash(m_work)},
            {"publish_bytes", m_publish.size()}, {"publish_fnv64", shader_source_hash(m_publish)}};
        m_evidence["shader_source_records"] = nlohmann::json::array();
        m_evidence["shader_source_capture_complete"] = true;
        active = this;
        forward = m_original;
        glad_glShaderSource = observe;
    }
    ~ApproxShaderCapture()
    {
        glad_glShaderSource = m_original;
        active = nullptr;
        forward = nullptr;
    }
    ApproxShaderCapture(const ApproxShaderCapture&) = delete;
    ApproxShaderCapture& operator=(const ApproxShaderCapture&) = delete;
    static void phase(const char* value) { if (active) active->m_phase = value; }
private:
    static void APIENTRY observe(GLuint shader, GLsizei count, const GLchar* const* strings, const GLint* lengths)
    {
        if (active) {
            try { active->record(shader, count, strings, lengths); }
            catch (...) { active->m_evidence["shader_source_capture_complete"] = false; }
        }
        forward(shader, count, strings, lengths);
    }
    void record(GLuint shader, GLsizei count, const GLchar* const* strings, const GLint* lengths)
    {
        std::string source;
        nlohmann::json argument_lengths = nlohmann::json::array();
        for (GLsizei i = 0; i < count; ++i) {
            argument_lengths.push_back(lengths ? nlohmann::json(lengths[i]) : nlohmann::json(nullptr));
            if (strings && strings[i]) {
                if (lengths && lengths[i] >= 0) source.append(strings[i], size_t(lengths[i]));
                else source.append(strings[i]);
            }
        }
        GLint stage = 0;
        glGetShaderiv(shader, GL_SHADER_TYPE, &stage);
        std::string prefix_hex, first_line = source.substr(0u, std::min<size_t>(64u, source.find('\n')));
        constexpr char hex[] = "0123456789abcdef";
        for (size_t i = 0; i < std::min<size_t>(64u, source.size()); ++i) {
            const auto byte = static_cast<unsigned char>(source[i]);
            prefix_hex.push_back(hex[byte >> 4u]); prefix_hex.push_back(hex[byte & 15u]);
        }
        for (char& byte : first_line)
            if (static_cast<unsigned char>(byte) < 32u || static_cast<unsigned char>(byte) >= 127u) byte = '?';
        nlohmann::json observation = {{"phase", m_phase}, {"shader", shader}, {"stage", stage},
            {"argument_count", count}, {"argument_lengths", argument_lengths}, {"bytes", source.size()},
            {"fnv64", shader_source_hash(source)}, {"first64_hex", prefix_hex}, {"first_line_ascii", first_line},
            {"exact_work_file_bytes", source == m_work}, {"exact_publish_file_bytes", source == m_publish},
            {"arguments_forwarded_unchanged", true}};
        m_evidence["shader_source_records"].push_back(observation);
        std::cout << "LegacyApproxShaderSource " << observation.dump() << '\n';
    }
    nlohmann::json& m_evidence;
    PFNGLSHADERSOURCEPROC m_original;
    std::string m_work, m_publish;
    const char* m_phase = "initial_work";
    static thread_local ApproxShaderCapture* active;
    static PFNGLSHADERSOURCEPROC forward;
};
thread_local ApproxShaderCapture* ApproxShaderCapture::active = nullptr;
PFNGLSHADERSOURCEPROC ApproxShaderCapture::forward = nullptr;

struct ApproxGpuResources {
    GpuPaintRenderer renderer;
    GpuPaintMeshResources render;
    GpuPaintStrokePipeline pipeline;
    GpuPaintStrokeMeshResources stroke;
    ~ApproxGpuResources() { release(); }
    void release()
    {
        pipeline.release_mesh_resources(stroke);
        renderer.release_mesh_resources(render);
    }
};

void load_approx_program(GpuPaintComputeProgram& program, const char* suffix, bool direct_control)
{
    GpuPaintComputeProgram::ShaderFilenames files{};
    const std::string name = std::string("gpu_surface_paint_persistent_hierarchy_") + suffix;
    files[size_t(GpuPaintComputeProgram::EShaderType::Compute)] = "140/surface_paint/" + name + ".cs";
    if (direct_control) {
        const auto path = std::filesystem::u8path(resources_dir()) / "shaders" /
            files[size_t(GpuPaintComputeProgram::EShaderType::Compute)];
        std::ifstream input(path, std::ios::binary);
        require(bool(input), "direct control production shader input");
        GpuPaintComputeProgram::ShaderSources sources{};
        sources[size_t(GpuPaintComputeProgram::EShaderType::Compute)] =
            std::string{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
        require(!input.bad() && program.init_from_texts(name, sources),
            "production text compiler must accept exact unchanged resource shader bytes");
    } else {
        require(program.init_from_files(name, files), "production compute shader compilation");
    }
}

void replay_converted_project(const char* path, GLuint work, GLuint publish, bool direct_control,
    GpuPaintTest::CaseMetrics& metrics, nlohmann::json& evidence)
{
    Model model;
    ActualLargeImportExtras extras;
    DynamicPrintConfig config;
    ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::EnableSilent);
    bool is_bbl = false;
    Semver version;
    require(load_bbs_3mf(path, &config, &substitutions, &model, &extras.plates, &extras.presets,
        &is_bbl, &version, nullptr, LoadStrategy::LoadModel | LoadStrategy::Silence),
        "production BBS loader must load the converted project");
    ModelVolume* volume = nullptr;
    Transform3d transform = Transform3d::Identity();
    for (auto* object : model.objects) {
        for (auto* candidate : object->volumes) {
            if (!volume && candidate->is_model_part() && candidate->is_mm_painted()) {
                volume = candidate;
                transform = candidate->get_matrix();
                if (!object->instances.empty()) transform = object->instances.front()->get_matrix() * transform;
            }
        }
    }
    require(volume && volume->mesh().facets_count() > 0u &&
        volume->mesh().facets_count() <= uint64_t(std::numeric_limits<int>::max()),
        "converted project requires a painted model part");
    const auto facets = uint32_t(volume->mesh().facets_count());
    const auto& mesh = volume->mesh();
    evidence["source_facets"] = facets;
    evidence["source_vertices"] = mesh.its.vertices.size();
    evidence["volume_id"] = uint64_t(volume->id().id);
    const auto annotation_hash = actual_annotation_hash(volume->mmu_segmentation_facets.get_data());
    const auto annotation_timestamp = volume->mmu_segmentation_facets.timestamp();

    GpuPaintAuthorityReloadImportRequest request;
    request.volume_id = uint64_t(volume->id().id);
    request.facet_count = facets;
    request.new_epoch_revision = {1u, 1u, 1u, 0u};
    request.structural_node_budget = gpu_paint_sparse_hierarchy_node_budget();
    GpuPaintSparseHierarchyStoreOwner imported;
    GpuPaintAuthorityReloadImportReport import_report;
    const auto import_status = gpu_paint_import_authority_store_from_annotation(
        volume->mmu_segmentation_facets.get_data(), request, imported, import_report);
    evidence["strict_import_status"] = gpu_paint_authority_reload_import_status_name(import_status);
    evidence["import_explicit_nodes"] = import_report.explicit_node_count;
    evidence["import_private_peak_bytes"] = import_report.private_peak_bytes;
    require(import_status == GpuPaintAuthorityReloadImportStatus::Imported &&
        import_report.semantic_equivalence_verified && imported.initialized,
        "converted annotation must pass the production strict native importer");
    metrics.sample_host("converted_annotation_strictly_imported", surface_paint_host_memory().stats().used_bytes);

    ApproxGpuResources resources;
    resources.renderer.init_mesh_resources(resources.render, 0, mesh, 1u);
    resources.pipeline.init_mesh_resources(resources.stroke, 0, mesh, nullptr, 1u, &resources.render);
    require(resources.render.initialized && resources.render.page_native_resources && resources.stroke.initialized,
        "production Page-native mesh resources");
    const auto mesh_bytes = actual_mesh_buffer_bytes(resources.render);
    const auto budget = gpu_paint_query_memory_budget(mesh_bytes);
    require(budget.selected && budget.budget_bytes > mesh_bytes, "production GPU memory admission");
    resources.stroke.persistent_hierarchy_memory_budget = budget;
    resources.stroke.sparse_hierarchy_store = imported;
    std::shared_ptr<GpuPaintPagedStoreResidency> source;
    if (direct_control) {
        ApproxShaderCapture::phase("direct_page_control");
        GpuPaintPagedStoreResidencyRequest page_request;
        page_request.receipt = imported.store.snapshot_receipt();
        page_request.identity = imported.store.identity();
        page_request.revision = imported.store.revision();
        page_request.root_count = facets;
        page_request.default_state = page_request.receipt.snapshot().default_state;
        page_request.working_program = work;
        page_request.publish_program = publish;
        page_request.budget_bytes = budget.budget_bytes;
        page_request.external_resident_bytes = mesh_bytes;
        source = std::make_shared<GpuPaintPagedStoreResidency>();
        require(source->stage(page_request), "direct production StoreProjection Page control stage");
        resources.render.paged_store_residency = source;
    } else {
        ApproxShaderCapture::phase("pipeline_bootstrap");
        evidence["production_pipeline_bootstrap_attempted"] = true;
        require(resources.pipeline.stage_persistent_hierarchy_preview(resources.render, resources.stroke, 1u) &&
            resources.render.paged_store_residency, "production Store-to-Page pipeline bootstrap");
        source = resources.render.paged_store_residency;
    }
    wait_page_source(source);
    auto owner = source->canonical_store_owner();
    require(owner && owner->initialized() && owner->history_size() == 0u &&
        owner->current_page_baseline().valid(), "verified imported Page starts with empty native history");
    const auto before = owner->current_page_baseline();
    require(before.receipt && before.receipt->provenance() ==
        GpuPaintCanonicalPageReceiptProvenance::CanonicalStoreProjection &&
        before.receipt->store_receipt().valid() &&
        before.receipt->store_receipt().identity() == imported.store.identity(),
        "Page source must retain the genuine complete imported StoreProjection");
    evidence["actual_pipeline_page_bootstrap"] = !direct_control;
    evidence["genuine_imported_store_projection"] = true;
    evidence["mesh_requested_gl_bytes"] = mesh_bytes;
    evidence["production_residency_budget_bytes"] = budget.budget_bytes;
    ApproxShaderCapture::phase("brush_work");

    uint32_t facet = 0u;
    Vec3f normal = Vec3f::Zero();
    for (; facet < facets; ++facet) {
        const auto& f = mesh.its.indices[facet];
        normal = (mesh.its.vertices[f[1]] - mesh.its.vertices[f[0]]).cross(
            mesh.its.vertices[f[2]] - mesh.its.vertices[f[0]]);
        if (normal.allFinite() && normal.squaredNorm() > 1e-16f) break;
    }
    require(facet < facets, "real source mesh needs a nondegenerate brush seed");
    SurfacePaintCellKey seed_key;
    SurfacePaintState initial_state = SurfacePaintState::Invalid;
    require(imported.store.hierarchy().query(facet, SurfacePaintRationalBarycentric{{1u, 1u, 1u}, 3u},
        seed_key, initial_state), "exact imported state at the source-facet centroid");
    const uint32_t target = initial_state == SurfacePaintState::Material1 ? 2u : 1u;
    GpuPaintStrokeBrushSample point;
    point.mode = GpuPaintStrokeBrushMode::Sphere;
    point.cursor_type = TriangleSelector::SPHERE;
    point.radius = 1.f;
    point.state_value = target;
    point.p0 = point.p1 = actual_facet_centroid(mesh, facet);
    point.dir = -normal.normalized();
    point.facet_hint = point.seed_cell_id = int(facet);
    require(gpu_paint_compute_facet_barycentric(mesh, facet, point.p0, point.hit_barycentric),
        "real source-facet centroid barycentric witness");
    SurfacePaintFacetTopology topology;
    PaintTopologyBuildReport topology_report;
    require(surface_paint_build_facet_topology(mesh.its, topology, topology_report) == PaintTopologyBuildResult::Success,
        "actual source-facet topology");
    GpuPaintPersistentHierarchyWorkingSegment segment;
    GpuPaintPersistentHierarchySegmentBuildReport build_report;
    const auto precision = surface_paint_default_precision_contract();
    const auto build_status = gpu_paint_build_persistent_hierarchy_working_segment(mesh, topology,
        make_surface_paint_transform_metric(transform), point, precision, segment, build_report);
    evidence["segment_build_status"] = gpu_paint_persistent_hierarchy_segment_build_status_name(build_status);
    require(build_status == GpuPaintPersistentHierarchySegmentBuildStatus::Success,
        "production physical-radius Sphere segment builder");
    auto cache = source->page_cache_owner();
    require(cache && cache->archive, "verified Page archive for production Brush partition");
    const GLuint owned_buffers[]{resources.render.source_position_buffer,
        resources.render.source_facet_index_buffer, resources.render.source_facet_normal_ssbo, cache->buffer};
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> packets;
    require(gpu_paint_partition_paged_brush_segment(segment, cache->archive.get(), packets),
        "production archive-aware Brush partition");
    cache.reset();
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    for (const auto& packet : packets)
        require(gpu_paint_append_persistent_hierarchy_working_wire(packet, target, facets, wire, append, wire_report) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success, "production typed Sphere work wire");
    require(!wire.roots.empty() && !wire.segments.empty(), "real Sphere must reach the source mesh");

    ActualLargeRuntimeOwner runtime_owner;
    auto& runtime = runtime_owner.runtime;
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(facets, false, budget.budget_bytes, true, true);
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(180);
    Status status;
    do {
        require(std::chrono::steady_clock::now() < deadline, "finite actual Page runtime begin");
        status = gpu_paint_persistent_hierarchy_working_begin_from_paged_store(runtime, source,
            before.semantic_identity, before.compatibility_identity, before.compatibility_identity_available,
            before.revision.mesh_revision, before.revision.domain_revision, before.revision.commit_revision,
            1u, options, work, report, mesh_bytes);
        if (status == Status::Pending) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (status == Status::Pending);
    require(status == Status::Success, "real GPU Page runtime begin with source geometry charged");
    options.total_residency_budget_bytes -= mesh_bytes;
    uint64_t completed_batches = 0u, last_completion = 0u, visited = 0u, cell_tests = 0u;
    for (;;) {
        require(std::chrono::steady_clock::now() < deadline, "finite real Sphere GPU completion");
        const auto completion = runtime.candidate.dispatch_pending ? runtime.candidate.completion_receipt_serial : 0u;
        status = gpu_paint_persistent_hierarchy_working_poll(runtime, report);
        check_status(status, "converted-project Sphere poll");
        if (completion && completion != last_completion && !runtime.candidate.dispatch_pending &&
            (status == Status::Success || status == Status::Paused)) {
            last_completion = completion;
            ++completed_batches;
            visited += report.visited_cell_count;
            cell_tests += report.segment_cell_test_count;
        }
        require(owner->current_page_baseline().receipt == before.receipt && owner->history_size() == 0u,
            "private GPU work must retain the imported authority");
        if (runtime.ready.publication_verified && !runtime.ready.continuation_pending &&
            !runtime.candidate.dispatch_pending && runtime.ready.applied_segment_count == wire.segments.size()) break;
        check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, work, 1u, options, report),
            "converted-project Sphere dispatch");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    require(completed_batches > 0u, "real GPU completion receipt required");
    const auto receipt = seal_page_result(runtime, wire, work, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::Brush);
    require(receipt && receipt->authority_eligible() &&
        receipt->page_semantic_identity().visible_hash != before.semantic_identity.visible_hash,
        "real Sphere immutable receipt must change the imported semantic hash");
    SurfacePaintSparseStructuralStore terminal;
    require(receipt->materialize_store(request.structural_node_budget, terminal), "exact terminal Page projection");
    const auto initial_value = imported.store.snapshot_receipt().snapshot();
    const auto terminal_value = terminal.snapshot_receipt().snapshot();
    require(initial_value != terminal_value, "real Sphere must change the complete imported paint value");
    publish_page_result(owner, receipt);
    require(owner->history_size() == 1u && owner->history_cursor() == 1u &&
        owner->current_page_baseline().receipt == receipt, "one real Page authority/history publication");
    GpuPaintCanonicalStoreHistoryPreflight preflight;
    GpuPaintCanonicalPageBaseline destination;
    GpuPaintCanonicalStoreShadowReport history_report;
    const auto navigate = [&](GpuPaintCanonicalStoreHistoryDirection direction,
        const GpuPaintCanonicalPageBaseline& expected, const SurfacePaintHierarchySnapshot& expected_value) {
        require(owner->prepare_page_history_transition(direction, preflight, destination, history_report) ==
            GpuPaintCanonicalStoreShadowStatus::HistoryPrepared && destination.receipt == expected.receipt &&
            owner->commit_history_transition(preflight, history_report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
            owner->current_page_baseline().semantic_identity == expected.semantic_identity &&
            owner->current_page_baseline().receipt == expected.receipt,
            "native Undo/Redo must restore the exact expected Page authority");
        SurfacePaintSparseStructuralStore projection;
        require(owner->current_page_baseline().receipt->materialize_store(request.structural_node_budget, projection) &&
            projection.snapshot_receipt().snapshot() == expected_value, "Undo/Redo complete value equality");
    };
    const auto after = owner->current_page_baseline();
    navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, before, initial_value);
    require(owner->history_cursor() == 0u, "native Undo cursor");
    navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, after, terminal_value);
    require(owner->history_cursor() == 1u, "native Redo cursor");
    require(actual_annotation_hash(volume->mmu_segmentation_facets.get_data()) == annotation_hash &&
        volume->mmu_segmentation_facets.timestamp() == annotation_timestamp,
        "native Page replay must retain the loaded converted-copy annotation");

    evidence.update({{"route", direct_control ?
        "production_strict_import_direct_store_projection_page_gpu_sphere_receipt_history" :
        "production_strict_import_pipeline_page_gpu_sphere_receipt_history"},
        {"seed_facet", facet}, {"radius_world_mm", point.radius}, {"target_state", target},
        {"source_centroid_state", uint32_t(initial_state)}, {"wire_roots", wire.roots.size()},
        {"wire_segments", wire.segments.size()}, {"gpu_completed_batches", completed_batches},
        {"gpu_visited_cells", visited}, {"gpu_segment_cell_tests", cell_tests},
        {"before_page_visible_hash", before.semantic_identity.visible_hash},
        {"after_page_visible_hash", receipt->page_semantic_identity().visible_hash},
        {"authority_eligible_immutable_receipt", true}, {"undo_redo_complete_values_equal", true},
        {"loaded_converted_copy_annotation_retained", true}});
    gpu_paint_persistent_hierarchy_working_release(runtime);
    require(gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) == 0u &&
        runtime.completion_receipt_ssbo == 0u, "GPU working resources released before context teardown");
    require(source->release() && source->resident_bytes() == 0u, "Page source resources released before context teardown");
    source.reset();
    resources.release();
    require(!resources.render.initialized && !resources.stroke.initialized &&
        resources.render.source_position_buffer == 0u && resources.render.source_facet_index_buffer == 0u &&
        glGetError() == GL_NO_ERROR, "real mesh and stroke resources released cleanly");
    for (GLuint buffer : owned_buffers)
        require(buffer == 0u || glIsBuffer(buffer) == GL_FALSE, "owned mesh/Page buffer survived explicit release");
    evidence["resources_released"] = true;
    metrics.sample_host("real_page_sphere_history_and_release_verified", surface_paint_host_memory().stats().used_bytes);
    std::cout << "LegacyApproxGpu " << evidence.dump() << '\n';
}
} // namespace

int main(int argc, char** argv)
{
    const bool direct_control = argc == 5 && std::string(argv[4]) == "--direct-page-control";
    if (argc != 4 && !direct_control) {
        std::cerr << "usage: gpu_paint_legacy_approx_gpu <resources> <converted-project.3mf> <metrics.json> [--direct-page-control]\n";
        return 2;
    }
    std::cout << std::unitbuf;
    GpuPaintTest::RegressionMetrics metrics(direct_control ? "legacy_approx_direct_page_control" : "legacy_approx_native_gpu",
        direct_control ?
        "Explicit direct Page control only: production BBS load/strict native annotation import, unchanged resource WORK/PUBLISH "
        "bytes compiled by production init_from_texts, genuine imported StoreProjection residency, real 1mm GPU Sphere, "
        "immutable receipt/publication, exact-value Undo/Redo and GL release. Production pipeline bootstrap is not attempted. "
        "No integrated entry, original-project preservation, full GUI, performance, FPS or physical VRAM claim." :
        "Converted project only: production BBS load, strict native annotation import, actual Store-to-Page pipeline bootstrap, "
        "physical-radius source-centroid GPU Sphere, immutable receipt/publication, exact-value native Undo/Redo and GL release. "
        "No original-project preservation, full GUI lifecycle, performance, FPS or physical VRAM claim.");
    nlohmann::json evidence = {{"asset_path", argv[2]}, {"acceptance_complete", false},
        {"actual_gui", false}, {"performance_claim", false}, {"resources_released", false},
        {"direct_page_control", direct_control}, {"production_pipeline_bootstrap_attempted", false},
        {"shader_program_loading", direct_control ? "production_init_from_texts_exact_resource_bytes" : "production_init_from_files"}};
    metrics.run(direct_control ? "converted_project_direct_page_control_real_gpu_sphere_history_release" :
        "converted_project_strict_import_real_gpu_sphere_history_release", [&](auto& sample) {
        set_resources_dir(argv[1]);
        NativeComputeContext context;
        require(GLAD_GL_VERSION_4_3 && paint_compute::available(), "hardware production OpenGL 4.3 required");
        evidence["backend"] = paint_compute::backend_name();
        evidence["renderer"] = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
        ApproxShaderCapture capture(evidence);
        GpuPaintComputeProgram work, publish;
        load_approx_program(work, "work", direct_control);
        if (direct_control) {
            ApproxShaderCapture::phase("direct_control_publish");
            load_approx_program(publish, "publish", true);
        }
        replay_converted_project(argv[2], work.get_id(), publish.get_id(), direct_control, sample, evidence);
    });
    try {
        const auto output = std::filesystem::u8path(argv[3]);
        metrics.write(output);
        nlohmann::json document;
        { std::ifstream input(output); input >> document; }
        document["diagnostic"] = std::move(evidence);
        document["acceptance_complete"] = false;
        std::ofstream result(output);
        result << document.dump(2) << '\n';
        require(bool(result), "write native diagnostic evidence");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return metrics.passed() ? 0 : 1;
}
