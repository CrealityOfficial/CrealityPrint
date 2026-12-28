// Optional local-asset replay; include after the common real-GL helpers.
// Deterministic surface walk, not the unavailable original GUI mouse trace.
#ifndef GPU_PAINT_TEST_ACTUAL_LARGE_BRUSH_REPLAY_HPP
#define GPU_PAINT_TEST_ACTUAL_LARGE_BRUSH_REPLAY_HPP
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintDomainPreflight.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/MeshResources.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityReloadImport.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/StrokeQueue.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/PersistentHierarchySegmentBuilder.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Operations/HeightRange.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/MemoryBudget.hpp"
#include "RegressionMetrics.hpp"
#include <fstream>
#include <set>
#include <optional>
namespace {
constexpr uint32_t actual_large_facets = 8'461'756u, actual_large_vertices = 4'244'886u;
// 129 local samples approximate the logged 129893 root-batch descriptors.
// Repeating all 409 unavailable GUI points near one dense seed could exceed
// the irreducible 256MiB wire/history footprint, which no frontier retry fixes.
constexpr uint32_t actual_large_samples = 129u, actual_large_target = 3u;
constexpr size_t actual_large_node_budget = 16'000'000u;
struct ActualLargeImportExtras {
    PlateDataPtrs plates;
    std::vector<Preset*> presets;
    ~ActualLargeImportExtras() { release_PlateData_list(plates); for (auto* p : presets) delete p; }
};
struct ActualLargeMeshOwner {
    GpuPaintRenderer renderer;
    GpuPaintMeshResources resources;
    ~ActualLargeMeshOwner() { renderer.release_mesh_resources(resources); }
};
struct ActualLargeRuntimeOwner {
    GpuPaintPersistentHierarchyWorkingRuntime runtime;
    ~ActualLargeRuntimeOwner() { gpu_paint_persistent_hierarchy_working_release(runtime); }
};
uint64_t actual_annotation_hash(const TriangleSelector::TriangleSplittingData& data)
{
    uint64_t hash = 1469598103934665603ull;
    const auto add = [&](uint64_t value) {
        for (unsigned i=0; i<8u; ++i) { hash ^= (value >> (8u*i)) & 255u; hash *= 1099511628211ull; }
    };
    add(data.triangles_to_split.size()); add(data.bitstream.size()); add(data.used_states.size());
    for (const auto& r : data.triangles_to_split) { add(uint64_t(r.triangle_idx)); add(uint64_t(r.bitstream_start_idx)); }
    uint64_t word=0u; unsigned bits=0u;
    for (bool bit : data.bitstream) {
        word |= uint64_t(bit) << bits;
        if (++bits==64u) { add(word); word=0u; bits=0u; }
    }
    if (bits) add(word);
    for (bool state : data.used_states) add(state);
    return hash;
}
uint64_t actual_mesh_buffer_bytes(const GpuPaintMeshResources& mesh)
{
    const GLuint buffers[] = {mesh.vertex_vbo,mesh.index_ibo,mesh.source_position_buffer,
        mesh.source_facet_index_buffer,mesh.source_chunk_facet_buffer,mesh.source_facet_normal_ssbo,
        mesh.facet_neighbor_ssbo,mesh.facet_state_tbo_buffer,mesh.domain_facet_desc_ssbo,
        mesh.domain_page_desc_ssbo,mesh.domain_cell_desc_ssbo,mesh.domain_neighbor_ssbo,
        mesh.domain_cell_state_tbo_buffer,mesh.sparse_domain.root_link_ssbo,
        mesh.sparse_domain.child_block_pool_ssbo,mesh.sparse_domain.pool_metadata_ssbo};
    GLint previous=0; glGetIntegerv(GL_COPY_READ_BUFFER_BINDING,&previous);
    std::set<GLuint> seen; uint64_t total=0u;
    for (GLuint buffer : buffers) {
        if (!buffer || !seen.insert(buffer).second) continue;
        require(glIsBuffer(buffer),"actual geometry buffer must remain live");
        glBindBuffer(GL_COPY_READ_BUFFER,buffer);
        GLint64 bytes=0; glGetBufferParameteri64v(GL_COPY_READ_BUFFER,GL_BUFFER_SIZE,&bytes);
        require(bytes>0,"actual source GL allocation size query"); total+=uint64_t(bytes);
    }
    glBindBuffer(GL_COPY_READ_BUFFER,GLuint(previous));
    require(glGetError()==GL_NO_ERROR && total!=0u,"actual source deduplicated buffer inventory");
    std::cout<<"ActualLargeMeshBuffers unique_buffers="<<seen.size()<<" allocated_bytes="<<total
        <<" actual_vram_unmeasured=1 positions="<<mesh.source_position_bytes
        <<" indices="<<mesh.source_facet_index_bytes<<" normals="<<mesh.source_facet_normal_bytes
        <<" chunk_map="<<mesh.source_chunk_facet_bytes<<'\n';
    return total;
}
Vec3f actual_facet_centroid(const TriangleMesh& mesh,uint32_t facet)
{
    const auto& f=mesh.its.indices.at(facet);
    return (mesh.its.vertices.at(f[0])+mesh.its.vertices.at(f[1])+mesh.its.vertices.at(f[2]))/3.f;
}
struct ActualLargeInput {
    Model model;
    ActualLargeImportExtras extras;
    ModelVolume* volume=nullptr;
    GpuPaintSparseHierarchyStoreOwner imported;
    SurfacePaintFacetTopology topology;
    GpuPaintPersistentHierarchySegmentGeometry geometry;
    ActualLargeMeshOwner mesh_owner;
    std::vector<GpuPaintStrokeBrushSample> samples;
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintCanonicalPageBaseline origin;
    GpuPaintCanonicalPageBaseline initial_origin;
    std::vector<std::shared_ptr<const GpuPaintCanonicalPageReceipt>> preceding_gpu_receipts;
    SurfacePaintHierarchySnapshot origin_snapshot;
    bool geometry_only=false;
    double import_ms=0.,geometry_upload_ms=0.,page_stage_ms=0.;
    uint64_t annotation_hash=0u,annotation_timestamp=0u,mesh_bytes=0u,full_budget=0u;
    Transform3d transform=Transform3d::Identity();
    std::shared_ptr<GpuPaintPagedStoreResidency> stage(GLuint work,GLuint publish,
        std::shared_ptr<GpuPaintCanonicalStoreOwner> owner={})
    {
        GpuPaintPagedStoreResidencyRequest request;
        if (origin.valid()) request.page_baseline=origin;
        else { request.receipt=imported.store.snapshot_receipt(); request.identity=imported.store.identity(); }
        request.revision=origin.valid()?origin.revision:imported.store.revision();
        request.root_count=actual_large_facets; request.default_state=SurfacePaintState::Unpainted;
        request.publish_program=publish; request.working_program=work;
        request.budget_bytes=full_budget; request.external_resident_bytes=mesh_bytes;
        auto source=std::make_shared<GpuPaintPagedStoreResidency>();
        if (owner) source->inherit_canonical_store_shadow_owner(std::move(owner));
        require(source->stage(request),"actual 8M verified source Page stage");
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(180);
        while (source->poll()==GpuPaintPagedStoreResidencyStatus::Pending) {
            require(std::chrono::steady_clock::now()<deadline,"actual Page source finite stage");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        require(source->status()==GpuPaintPagedStoreResidencyStatus::Ready && source->page_baseline().valid(),
            "actual source must produce a verified Page baseline");
        return source;
    }
    std::shared_ptr<GpuPaintCanonicalStoreOwner> make_replay_owner() const
    {
        require(initial_origin.valid(),"actual replay requires its exact initial source baseline");
        auto owner=std::make_shared<GpuPaintCanonicalStoreOwner>();
        GpuPaintCanonicalStoreShadowReport report;
        GpuPaintCanonicalStoreShadowStatus status;
        if (initial_origin.receipt) {
            require(initial_origin.receipt->provenance()==GpuPaintCanonicalPageReceiptProvenance::CanonicalStoreProjection &&
                initial_origin.compatibility_identity_available && initial_origin.receipt->store_receipt().valid(),
                "actual initial source must be a verified StoreProjection");
            status=owner->seed_store_projection(initial_origin.receipt,initial_origin.revision,
                initial_origin.compatibility_identity,initial_origin.receipt->store_receipt().hierarchy_shared(),8u,report);
        } else {
            status=owner->seed_page_baseline(initial_origin,8u,report);
        }
        require(status==GpuPaintCanonicalStoreShadowStatus::Seeded,"actual replay seeds the correct source provenance");
        // Native Page candidates cannot be seeded as implicit-default values.
        // Reuse the two immutable, genuinely GPU-produced preceding receipts
        // through the normal linked publication transaction for each replay.
        for (size_t i=0u;i<preceding_gpu_receipts.size();++i) {
            const auto& receipt=preceding_gpu_receipts[i];
            const auto before=owner->current_page_baseline();
            require(receipt && receipt->authority_eligible() &&
                receipt->base_commit_revision()==before.revision.commit_revision &&
                receipt->predecessor_page_semantic_identity()==before.semantic_identity,
                "actual preceding GPU receipt must retain its exact linked predecessor");
            publish_page_result(owner,receipt);
            require(owner->current_page_baseline().receipt==receipt && owner->history_size()==i+1u &&
                owner->history_cursor()==i+1u,"actual preceding GPU receipt publication preserves ordered history");
        }
        const auto current=owner->current_page_baseline();
        require(current.valid() && current.receipt==origin.receipt && current.revision==origin.revision &&
            current.semantic_identity==origin.semantic_identity && owner->history_size()==preceding_gpu_receipts.size(),
            "actual replay clones the exact source Page and genuine preceding GPU history");
        return owner;
    }
    void build_wire(GLuint work,GLuint publish,uint32_t target,
        GpuPaintTest::CaseMetrics& metrics,bool pressure,
        std::shared_ptr<GpuPaintPagedStoreResidency> source={})
    {
        wire={};
        if (!source) source=stage(work,publish);
        PaintFacetReachabilityScratch scratch;
        GpuPaintPersistentHierarchyWorkingWireAppendState append;
        GpuPaintPersistentHierarchyWorkingReport wire_report;
        size_t total_roots=0u,peak_sample_roots=0u;
        const auto cache=source->page_cache_owner();
        require(cache && cache->archive,"actual source archive must qualify root-aware partition");
        for (const auto& point : samples) {
            GpuPaintPersistentHierarchyWorkingSegment segment;
            GpuPaintPersistentHierarchySegmentBuildReport build;
            require(gpu_paint_build_persistent_hierarchy_working_segment(volume->mesh(),topology,geometry,
                point,surface_paint_default_precision_contract(),segment,build,&scratch)==
                GpuPaintPersistentHierarchySegmentBuildStatus::Success,"actual production geometry/reachability sample");
            total_roots+=segment.roots.size();peak_sample_roots=std::max(peak_sample_roots,segment.roots.size());
            require(total_roots<=gpu_paint_working_root_limit(GpuPaintWorkingOperation::Brush),
                "actual input exceeds the retained Brush root ceiling");
            std::vector<GpuPaintPersistentHierarchyWorkingSegment> packets;
            GpuPaintPagedBrushBatchReport batch_report;
            require(gpu_paint_partition_paged_brush_segment(segment,cache->archive.get(),packets,&batch_report),
                "actual archive-aware paged Brush root/block partition");
            for (const auto& packet : packets)
                require(gpu_paint_append_persistent_hierarchy_working_wire(packet,target,
                    actual_large_facets,wire,append,wire_report)==GpuPaintPersistentHierarchyWorkingStatus::Success,
                    "actual long Sphere frozen wire admission");
        }
        require(!samples.empty() && wire.roots.size()==total_roots && !wire.segments.empty(),
            "actual Brush producer must preserve complete nonempty input");
        if (pressure) require(samples.size()==actual_large_samples && wire.segments.size()>1024u,
            "actual replay must exercise a long multi-packet input");
        metrics.sample_host(pressure?"actual_pressure_wire_prepared":"actual_gpu_prepaint_wire_prepared",
            surface_paint_host_memory().stats().used_bytes);
        std::cout<<"ActualLargeWire stl_equivalent_geometry="<<geometry_only<<" pressure="<<pressure
            <<" target="<<target<<" samples="<<samples.size()<<" roots="<<wire.roots.size()
            <<" max_sample_roots="<<peak_sample_roots<<" descriptors="<<wire.segments.size()
            <<" source_commit_revision="<<origin.revision.commit_revision<<'\n';
    }
    void prepare(GLuint work,GLuint publish,const char* path,GpuPaintTest::CaseMetrics& metrics,
        bool stl_equivalent_geometry=false, bool height_only=false, bool skip_diagnostic_snapshot=false)
    {
        require(!height_only || !stl_equivalent_geometry,
            "actual Height entry requires the original imported paint, never a geometry-only substitute");
        geometry_only=stl_equivalent_geometry;
        require(path && *path,"actual large-brush optional mode requires an existing 3MF path");
        std::ifstream file(path,std::ios::binary|std::ios::ate);
        require(bool(file) && file.tellg()>0,"actual 3MF missing/unreadable; optional mode must fail");
        const auto asset_bytes=uint64_t(file.tellg()); file.close();
        metrics.sample_host("before_actual_3mf_import",surface_paint_host_memory().stats().used_bytes);
        DynamicPrintConfig config;
        ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::EnableSilent);
        bool is_bbl=false; Semver version;
        const auto started=std::chrono::steady_clock::now();
        require(load_bbs_3mf(path,&config,&substitutions,&model,&extras.plates,&extras.presets,
            &is_bbl,&version,nullptr,LoadStrategy::LoadModel|LoadStrategy::Silence),
            "synchronous production Creality/BBS loader must preserve paint_color");
        for (auto* object : model.objects) for (auto* candidate : object->volumes)
            if (candidate->is_model_part() && candidate->mesh().facets_count()==actual_large_facets) {
                require(volume==nullptr,"actual asset must identify one unambiguous 8M part");
                volume=candidate; transform=candidate->get_matrix();
                if (!object->instances.empty()) transform=object->instances.front()->get_matrix()*transform;
            }
        require(volume && volume->mesh().its.vertices.size()==actual_large_vertices && volume->is_mm_painted(),
            "actual asset must retain 8461756 faces/4244886 vertices and existing paint");
        const auto& annotation=volume->mmu_segmentation_facets;
        const auto annotated_roots=annotation.get_data().triangles_to_split.size();
        require(annotated_roots!=0u,"actual paint_color annotation cannot be discarded");
        annotation_hash=actual_annotation_hash(annotation.get_data()); annotation_timestamp=annotation.timestamp();
        metrics.sample_host("actual_3mf_geometry_and_paint_loaded",surface_paint_host_memory().stats().used_bytes);
        GpuPaintAuthorityReloadImportRequest request;
        request.volume_id=uint64_t(volume->id().id); request.facet_count=actual_large_facets;
        request.new_epoch_revision={1u,1u,1u,0u};
        request.structural_node_budget=height_only ? gpu_paint_sparse_hierarchy_node_budget() : actual_large_node_budget;
        if (height_only) {
            // The current asset has99M canonical nodes. Use the product logical
            // node bound, not the unrelated16M small-Brush fixture ceiling, and
            // retain the exact private quota admitted by its successful GUI entry.
            request.max_output_bytes=2959468048ull;
            require(annotated_roots==2420040u,"actual Height requires the current new-save-8 paint source");
            uint64_t token=0u;
            require(asset_bytes==163589588u &&
                gpu_paint_authority_annotation_token(annotation.get_data(),token) &&
                token==15439889346104766820ull,
                "actual Height requires the exact current original painted asset token");
            std::cout<<"ActualHeightAsset annotation_token="<<token<<" bytes="<<asset_bytes
                <<" private_import_quota="<<request.max_output_bytes<<'\n';
        }
        if (geometry_only) {
            // Explicit STL-equivalent fixture. The loaded model/annotation stay
            // immutable; no imported legacy paint enters this independent Page.
            SurfacePaintSparseHierarchy monochrome(SurfacePaintState::Unpainted);
            SurfacePaintSparseStructuralStore monochrome_store;
            require(SurfacePaintSparseStructuralStore::build(request.new_epoch_revision,
                actual_large_node_budget,monochrome,monochrome_store)==SurfacePaintSparseStructuralStoreStatus::Applied,
                "independent STL-equivalent single-color Store");
            imported.store=std::move(monochrome_store);
            imported.initialized=true; imported.facet_count=actual_large_facets;
            imported.reseed_count=1u; imported.last_stroke_id=0u;
            std::cout<<"ActualLargeGeometryScope stl_equivalent_geometry=1 imported_3mf_paint_in_page=0"
                <<" original_annotation_preserved=1 original_annotation_roots="<<annotated_roots
                <<" original_annotation_hash="<<annotation_hash<<'\n';
            check_annotation();
        } else {
            GpuPaintAuthorityReloadImportReport report;
            auto status=gpu_paint_import_authority_store_from_annotation(annotation.get_data(),request,imported,report);
            std::cout<<"ActualLargeImport status="<<gpu_paint_authority_reload_import_status_name(status)
                <<" private_peak_bytes="<<report.private_peak_bytes<<" explicit_nodes="<<report.explicit_node_count
                <<" explicit_roots="<<report.explicit_root_count<<'\n';
            if (height_only)
                require(status!=GpuPaintAuthorityReloadImportStatus::InexactLegacyTopology,
                    "actual Height strict source import cannot substitute a separate legacy-overlay diagnostic");
            if (status==GpuPaintAuthorityReloadImportStatus::InexactLegacyTopology) {
                // The fast importer accepts only native red streams. This optional
                // asset diagnostic may use the shared exact integer-overlay proof;
                // it never samples colors or mutates the original non-red stream.
                // Truly oblique boundaries remain an explicit unsupported result.
                SurfacePaintLegacyVolumeInput legacy;
                legacy.volume_id=request.volume_id; legacy.facet_count=request.facet_count;
                legacy.default_state=SurfacePaintState::Unpainted; legacy.legacy_data=&annotation.get_data();
                PaintDomainBudget budget;
                budget.max_nodes=actual_large_node_budget; budget.max_cpu_bytes=request.max_output_bytes;
                SurfacePaintStore normalized;
                PaintDomainPreflightReport proof;
                const auto normalized_status=surface_paint_preflight_legacy_volume({1u,1u,1u},budget,legacy,normalized,proof);
                std::cout<<"ActualLargeLegacyNormalization result="<<unsigned(normalized_status)
                    <<" failure="<<paint_domain_preflight_failure_name(proof.failure)
                    <<" first_rejected_facet="<<proof.first_rejected_facet
                    <<" source_nodes="<<proof.source_node_count<<" normalized_nodes="<<proof.normalized_node_count
                    <<" topology_normalized="<<proof.topology_normalized
                    <<" semantic_equivalence_verified="<<proof.semantic_equivalence_verified
                    <<" original_annotation_preserved=1 exact_overlay_diagnostic=1\n";
                check_annotation();
                require(normalized_status==PaintDomainPreflightResult::ShadowStoreAccepted &&
                    proof.semantic_equivalence_verified && proof.exact_legacy_value_validated,
                    "actual non-red paint cannot be represented exactly by native Page cells; original paint retained");
                const auto snapshot=normalized.snapshot();
                require(snapshot.volumes.size()==1u && snapshot.volumes.front().volume_id==request.volume_id &&
                    snapshot.volumes.front().facet_count==actual_large_facets,"complete exact normalized asset volume");
                const auto& value=snapshot.volumes.front().hierarchy;
                SurfacePaintSparseStructuralIdentity identity;
                auto hierarchy=surface_paint_host_shared<SurfacePaintSparseHierarchy>();
                require(surface_paint_sparse_structural_identity(value,identity) &&
                    surface_paint_hierarchy_from_canonical_snapshot(value,*hierarchy),
                    "exact legacy overlay must validate its complete canonical identity");
                SurfacePaintSparseStructuralStore store;
                require(SurfacePaintSparseStructuralStore::build_shared_verified(request.new_epoch_revision,
                    actual_large_node_budget,hierarchy,identity,store)==SurfacePaintSparseStructuralStoreStatus::Applied,
                    "exact normalized legacy Store handoff");
                imported.store=std::move(store); imported.initialized=true; imported.facet_count=actual_large_facets;
                imported.reseed_count=1u; imported.last_stroke_id=0u;
                report.semantic_equivalence_verified=true; status=GpuPaintAuthorityReloadImportStatus::Imported;
            }
            require((status==GpuPaintAuthorityReloadImportStatus::Imported ||
                     status==GpuPaintAuthorityReloadImportStatus::ImportedExactLegacyBootstrap) && report.semantic_equivalence_verified,
                "actual existing paint requires a verified exact Store import");
        }
        metrics.sample_host(geometry_only?"actual_independent_monochrome_store":"actual_annotation_verified_store",
            surface_paint_host_memory().stats().used_bytes);
        import_ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();
        const auto geometry_started=std::chrono::steady_clock::now();
        mesh_owner.renderer.init_mesh_resources(mesh_owner.resources,0,volume->mesh(),1u);
        require(mesh_owner.resources.initialized && mesh_owner.resources.page_native_resources &&
            mesh_owner.resources.source_facet_count==actual_large_facets,"actual Page-native source geometry allocation");
        mesh_bytes=actual_mesh_buffer_bytes(mesh_owner.resources);
        const auto budget=gpu_paint_query_memory_budget(mesh_bytes);
        require(budget.selected && budget.budget_bytes>mesh_bytes,"actual replay needs available production GPU budget");
        full_budget=budget.budget_bytes;
        geometry_upload_ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-geometry_started).count();
        const auto stage_started=std::chrono::steady_clock::now();
        auto source=stage(work,publish); origin=source->page_baseline();
        page_stage_ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-stage_started).count();
        initial_origin=origin;
        if (!skip_diagnostic_snapshot) origin_snapshot=imported.store.snapshot_receipt().snapshot();
        if (height_only) {
            require(!geometry_only && imported.store.identity().explicit_node_count==99472248u && origin.valid(),
                "actual Height must stage the complete original99M-node paint as an exact history-free source");
            check_annotation();
            metrics.sample_host("actual_original_paint_page_ready_height_only",surface_paint_host_memory().stats().used_bytes);
            std::cout<<"ActualHeightSource facets="<<actual_large_facets<<" vertices="<<actual_large_vertices
                <<" original_annotation_roots="<<annotated_roots<<" original_annotation_hash="<<annotation_hash
                <<" canonical_nodes="<<imported.store.identity().explicit_node_count<<" full_budget="<<full_budget
                <<" mesh_bytes="<<mesh_bytes<<" imported_3mf_paint_in_page=1 geometry_only=0"
                <<" full_topology_built=0 brush_walk_built=0 history_created=0\n";
            return;
        }
        PaintTopologyBuildReport topology_report;
        require(surface_paint_build_facet_topology(volume->mesh().its,topology,topology_report)==
            PaintTopologyBuildResult::Success,"actual 8M source topology");
        GpuPaintPersistentHierarchySegmentBuildReport geometry_report;
        require(gpu_paint_prepare_persistent_hierarchy_segment_geometry(volume->mesh(),topology,
            make_surface_paint_transform_metric(transform),geometry,geometry_report)==
            GpuPaintPersistentHierarchySegmentBuildStatus::Success,"actual transform-bound world geometry");
        metrics.sample_host("actual_source_page_geometry_and_topology_ready",surface_paint_host_memory().stats().used_bytes);
        // These logged seed IDs are not a mouse trace. Use shared-edge midpoints
        // and centroids for a deterministic continuous path from the first seed.
        const uint32_t logged_seeds[]{4215212u,3012545u,2694112u,3502842u,4071697u,2885752u,3559591u};
        uint32_t current=logged_seeds[0],previous_facet=UINT32_MAX;
        const auto emit=[&](const Vec3f& position,uint32_t facet) {
            GpuPaintStrokeBrushSample point;
            point.mode=samples.empty()?GpuPaintStrokeBrushMode::Sphere:GpuPaintStrokeBrushMode::Capsule;
            point.cursor_type=TriangleSelector::SPHERE; point.radius=8.f; point.state_value=actual_large_target;
            point.p0=position; point.p1=samples.empty()?position:samples.back().p0;
            const auto& f=volume->mesh().its.indices[facet];
            Vec3f normal=(volume->mesh().its.vertices[f[1]]-volume->mesh().its.vertices[f[0]]).cross(
                volume->mesh().its.vertices[f[2]]-volume->mesh().its.vertices[f[0]]);
            point.dir=Vec3f(0.f,0.f,-1.f);
            if (normal.squaredNorm()>1e-16f) point.dir=-normal.normalized();
            point.facet_hint=point.seed_cell_id=int(facet);
            require(gpu_paint_compute_facet_barycentric(volume->mesh(),facet,position,point.hit_barycentric),
                "actual walk sample must lie on its facet");
            samples.push_back(point);
        };
        emit(actual_facet_centroid(volume->mesh(),current),current);
        std::set<uint32_t> visited{current}; Vec3f direction(.37f,.61f,.70f); direction.normalize();
        while (samples.size()<actual_large_samples) {
            uint32_t selected=UINT32_MAX; uint8_t selected_edge=0u;
            float best=-std::numeric_limits<float>::infinity();
            for (uint8_t edge=0u;edge<3u;++edge) {
                const auto* adjacency=topology.edge(current,edge);
                if (!adjacency || !surface_paint_facet_edge_is_traversable(*adjacency)) continue;
                const auto next=adjacency->neighbor_facet;
                const Vec3f delta=actual_facet_centroid(volume->mesh(),next)-actual_facet_centroid(volume->mesh(),current);
                float score=-2.f;
                if (delta.squaredNorm()>1e-16f) score=delta.normalized().dot(direction);
                if (visited.count(next)) score-=4.f;
                if (next==previous_facet) score-=2.f;
                if (score>best || (score==best && next<selected)) { selected=next;selected_edge=edge;best=score; }
            }
            require(selected!=UINT32_MAX,"known facet must admit a deterministic continuous surface walk");
            const auto& f=volume->mesh().its.indices[current];
            emit((volume->mesh().its.vertices[f[selected_edge]]+
                  volume->mesh().its.vertices[f[(selected_edge+1u)%3u]])*.5f,current);
            if (samples.size()<actual_large_samples) emit(actual_facet_centroid(volume->mesh(),selected),selected);
            previous_facet=current;current=selected;visited.insert(current);
        }
        const auto build_started=std::chrono::steady_clock::now();
        if (!geometry_only) build_wire(work,publish,actual_large_target,metrics,true,source);
        double path_length=0.;
        for (size_t i=1u;i<samples.size();++i) path_length+=
            (transform.linear()*(samples[i].p0-samples[i-1u].p0).cast<double>()).norm();
        metrics.sample_host("actual_surface_walk_and_frozen_wire_prepared",surface_paint_host_memory().stats().used_bytes);
        std::cout<<"ActualLargeFrozenInput asset="<<path<<" asset_bytes="<<asset_bytes
            <<" facets="<<actual_large_facets<<" vertices="<<actual_large_vertices<<" annotated_roots="<<annotated_roots
            <<" samples="<<samples.size()<<" source_seed="<<logged_seeds[0]<<" walk_unique_facets="<<visited.size()
            <<" sphere_radius_world=8 path_world_mm="<<path_length<<" roots="<<wire.roots.size()
            <<" descriptors="<<wire.segments.size()
            <<" mesh_allocated_bytes="<<mesh_bytes<<" full_production_budget="<<full_budget
            <<" producer_build_ms="<<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-build_started).count()
            <<" setup_ms="<<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count()
            <<" original_gui_trajectory_available=0 deterministic_surface_walk=1"
            <<" stl_equivalent_geometry="<<geometry_only<<" imported_3mf_paint_in_page="<<!geometry_only<<'\n';
    }
    void check_annotation() const {
        require(volume->mmu_segmentation_facets.timestamp()==annotation_timestamp &&
            actual_annotation_hash(volume->mmu_segmentation_facets.get_data())==annotation_hash,
            "actual replay must retain all imported paint bytes and timestamp");
    }
};
SurfacePaintHierarchySnapshot actual_large_execute(ActualLargeInput& input,GLuint work,GLuint publish,
    bool reference,GpuPaintTest::CaseMetrics& metrics,
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner={},
    GpuPaintCanonicalPageBaseline* published_baseline=nullptr, bool sealed=false)
{
    auto options=gpu_paint_persistent_hierarchy_working_options_for_source(actual_large_facets,
        false,input.full_budget,true,true);
    options.max_segments_per_continuation_slice=512u;options.max_segments_per_catch_up_slice=1024u;
    if (sealed) {
        options.archive_page_checkpoints = true;
        options.archive_checkpoint_pages = options.cow_override_page_max_capacity;
    }
    if (reference) options.scratch_budget_bytes=1ull<<30u;
    else require(options.scratch_budget_bytes==(256ull<<20u),"actual candidate retains production 256MiB scratch");
    const bool prepaint=bool(owner);
    if (!owner) owner=input.make_replay_owner();
    require(owner->current_page_baseline().receipt==input.origin.receipt,
        "actual replay owner must match the frozen origin Page");
    // Production transfers the validated buffers at pen-up. Revalidating a
    // caller-owned mutable vector on every poll would measure an O(n) hash
    // per batch instead of the application path. Only the last run consumes it.
    std::shared_ptr<const GpuPaintPersistentHierarchyWorkingWire> frozen;
    const auto wire = [&]() -> const GpuPaintPersistentHierarchyWorkingWire& {
        return frozen ? *frozen : input.wire;
    };
    const auto history_before=owner->history_size(),cursor_before=owner->history_cursor();
    require(history_before==cursor_before,"actual forward replay starts with no redo suffix");
    const uint64_t stroke_id=1000u+input.origin.revision.commit_revision;
    auto source=input.stage(work,publish,owner);
    ActualLargeRuntimeOwner runtime_owner;auto& runtime=runtime_owner.runtime;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    const auto begin_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(180);
    Status status;
    do {
        require(std::chrono::steady_clock::now()<begin_deadline,"actual Page runtime finite begin");
        status=gpu_paint_persistent_hierarchy_working_begin_from_paged_store(runtime,source,
            input.origin.semantic_identity,input.origin.compatibility_identity,input.origin.compatibility_identity_available,
            input.origin.revision.mesh_revision,input.origin.revision.domain_revision,
            input.origin.revision.commit_revision,stroke_id,options,work,report,input.mesh_bytes);
        if (status==Status::Pending) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (status==Status::Pending);
    require(status==Status::Success,"actual Page begin must charge real source geometry");
    // Stage/begin admit external bytes; reserve those same live geometry bytes
    // out of the sampled envelope for all subsequent dispatch/checkpoint calls.
    options.total_residency_budget_bytes=input.full_budget-input.mesh_bytes;
    GpuPaintStrokeQueue queue;GpuPaintQueuedStroke stroke;
    stroke.target=wire().target_state;stroke.cursor=TriangleSelector::SPHERE;stroke.radius=8.f;
    stroke.mesh_idx=0;stroke.transform=input.transform;
    require(queue.begin(std::move(stroke),input.samples.front()),"actual long stroke queue admission");
    for (size_t i=1u;i<input.samples.size();++i) require(queue.append(input.samples[i]),"actual real queue sample append");
    queue.seal();const auto queue_id=queue.pending.front()->id;queue.executing=queue_id;
    const auto before=owner->current_page_baseline();
    const auto started=std::chrono::steady_clock::now(),deadline=started+std::chrono::seconds(240);
    uint64_t completions=0u,last_completion=0u,visited=0u,cell_tests=0u;
    uint64_t peak_scratch=0u,peak_residency=0u,max_prefix=0u;
    uint64_t scratch_recovery_retired_bytes=0u;
    uint32_t scratch_recovery_pauses=0u;
    uint32_t checkpoints=0u,max_cache_blocks=0u;
    const bool production_pressure=!prepaint && !reference && input.samples.size()==actual_large_samples;
    const auto observe=[&]() {
        if (report.status==Status::Success) {
            peak_scratch=std::max(peak_scratch,report.scratch_bytes);
            peak_residency=std::max(peak_residency,report.total_residency_bytes);
        }
        const auto view=gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
        if (view.cow_parent_page_cache) max_cache_blocks=std::max(max_cache_blocks,view.cow_parent_page_cache->cached_block_capacity);
    };
    const auto checked=[&](Status value,const char* where) {
        if (value==Status::PublicationRejected &&
            gpu_paint_classify_persistent_hierarchy_capacity(report,options).retryable_after_capacity_growth) return;
        if (value!=Status::Success && value!=Status::Pending && value!=Status::Paused &&
            value!=Status::Busy && value!=Status::NoCandidate) {
            require(owner->current_page_baseline().receipt==before.receipt && owner->history_size()==history_before &&
                queue.pending.size()==1u && queue.authority_pending_count()==1u,
                "failed private actual stroke must preserve origin and pending input");
            input.check_annotation();
            std::cout<<"ActualLargeFailureBoundary stage="<<where<<" status="<<unsigned(value)
                <<" scratch="<<report.scratch_bytes<<" scratch_budget="<<options.scratch_budget_bytes
                <<" residency="<<report.total_residency_bytes<<" applied="<<runtime.ready.applied_segment_count
                <<" requested="<<wire().segments.size()<<" owner_retained=1 pending_retained=1\n";
        }
        check_status(value,where);
    };
    metrics.sample_host(reference?"reference_penup_frozen_input":"candidate_penup_frozen_input",
        surface_paint_host_memory().stats().used_bytes);
    for (;;) {
        require(std::chrono::steady_clock::now()<deadline,"actual 8M pen-up finite completion (240 seconds)");
        const auto completion=runtime.candidate.dispatch_pending?runtime.candidate.completion_receipt_serial:0u;
        status=gpu_paint_persistent_hierarchy_working_poll(runtime,report);checked(status,"actual 8M poll");
        if (completion && completion!=last_completion && !runtime.candidate.dispatch_pending &&
            (status==Status::Success || status==Status::Paused)) {
            last_completion=completion;++completions;
            visited+=report.visited_cell_count;cell_tests+=report.segment_cell_test_count;
        }
        if (report.cow_checkpoint_published) ++checkpoints;
        observe();
        if (runtime.ready.publication_verified && !runtime.ready.dispatch_pending) {
            const uint64_t prefix=runtime.wire_base_segment_count+runtime.ready.applied_segment_count;
            require(prefix>=max_prefix && prefix<=wire().segments.size(),"actual READY prefix monotonicity");
            max_prefix=prefix;
        }
        require(owner->current_page_baseline().receipt==before.receipt && owner->history_size()==history_before &&
            queue.authority_pending_count()==1u,"actual private prefixes cannot publish authority or release input");
        if (runtime.ready.publication_verified && !runtime.ready.continuation_pending && !runtime.candidate.dispatch_pending &&
            runtime.ready.applied_segment_count==wire().segments.size()) break;
        if (!runtime.candidate.dispatch_pending) {
            const auto accepted_roots=runtime.uploaded_root_count;
            const auto accepted_segments=runtime.uploaded_segment_count;
            const auto accepted_history=runtime.history_node_root.size();
            const auto ready_prefix=runtime.ready.applied_segment_count;
            const auto ready_header=runtime.ready.hierarchy.header_ssbo;
            status=gpu_paint_persistent_hierarchy_working_dispatch(runtime,wire(),work,1u,options,report);
            if (status==Status::Paused && report.admission_reason==
                GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget) {
                ++scratch_recovery_pauses;
                scratch_recovery_retired_bytes+=report.checkpoint_retired_scratch_bytes;
                require(!runtime.candidate.dispatch_pending && runtime.uploaded_root_count==accepted_roots &&
                    runtime.uploaded_segment_count==accepted_segments && runtime.history_node_root.size()==accepted_history &&
                    runtime.ready.applied_segment_count==ready_prefix && runtime.ready.hierarchy.header_ssbo==ready_header &&
                    owner->current_page_baseline().receipt==before.receipt && owner->history_size()==history_before &&
                    queue.authority_pending_count()==1u,
                    "actual ScratchBudget recovery must preserve accepted history, READY and immutable authority");
                if (production_pressure && scratch_recovery_pauses>8u) {
                    std::cout<<"ActualLargeScratchRecoveryGate pauses="<<scratch_recovery_pauses
                        <<" maximum=8 retired_transient_bytes="<<scratch_recovery_retired_bytes
                        <<" terminal_checkpoint_included=0 prefix_preserved=1\n";
                    require(false,"actual production pressure must finish with at most eight preserving scratch recoveries");
                }
            }
            checked(status,"actual 8M dispatch");observe();
            if (sealed && !runtime.brush_input_frozen && status == Status::Success)
                require(gpu_paint_persistent_hierarchy_working_freeze_brush_input(runtime, input.wire, frozen) && frozen,
                    "the registered 129-sample brush must be eligible for private drain");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    require(!sealed || (runtime.brush_input_frozen && runtime.brush_input_full_hash_count == 1u),
        "sealed brush must transfer ownership and validate the complete input only once");
    const double drain_ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();
    metrics.sample_host("actual_private_gpu_suffix_drained",surface_paint_host_memory().stats().used_bytes);
    const auto receipt=seal_page_result(runtime,wire(),work,options,owner,GpuPaintCanonicalPageAuthorityOperation::Brush,1u);
    const double receipt_ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();
    SurfacePaintSparseStructuralStore projected;
    require(receipt && receipt->authority_eligible() && receipt->materialize_store(actual_large_node_budget,projected),
        "actual native Page must support complete bounded exact projection");
    const auto snapshot=projected.snapshot_receipt().snapshot();
    require(snapshot!=input.origin_snapshot,"actual Sphere must change the exact frozen origin paint");
    require(owner->current_page_baseline().receipt==before.receipt && queue.authority_pending_count()==1u,
        "actual receipt/projection must not publish before ordered transaction");
    publish_page_result(owner,receipt);
    require(queue.mark_authority_committed(queue_id) && queue.complete(queue_id) && queue.pending.empty() &&
        queue.authority_pending_count()==0u && !queue.failed && owner->history_size()==history_before+1u,
        "actual long Sphere must publish one Page/history transaction and release queue");
    GpuPaintCanonicalStoreHistoryPreflight preflight;GpuPaintCanonicalPageBaseline target;
    GpuPaintCanonicalStoreShadowReport history_report;
    require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,preflight,target,history_report)==
        GpuPaintCanonicalStoreShadowStatus::HistoryPrepared && target.receipt==before.receipt &&
        owner->commit_history_transition(preflight,history_report)==GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
        owner->current_page_baseline().receipt==before.receipt,"actual Undo must restore the exact frozen origin Page");
    SurfacePaintSparseStructuralStore undo_projection;
    require(owner->current_page_baseline().receipt->materialize_store(actual_large_node_budget,undo_projection) &&
        undo_projection.snapshot_receipt().snapshot()==input.origin_snapshot &&
        owner->history_cursor()==cursor_before,"actual Undo complete snapshot must preserve all prior GPU paint");
    require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,preflight,target,history_report)==
        GpuPaintCanonicalStoreShadowStatus::HistoryPrepared && target.receipt==receipt &&
        owner->commit_history_transition(preflight,history_report)==GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
        owner->current_page_baseline().receipt==receipt,"actual Redo must restore exact terminal Page");
    SurfacePaintSparseStructuralStore redo_projection;
    require(owner->current_page_baseline().receipt->materialize_store(actual_large_node_budget,redo_projection) &&
        redo_projection.snapshot_receipt().snapshot()==snapshot &&
        owner->history_cursor()==cursor_before+1u,"actual Redo complete snapshot must equal the terminal Page");
    if (published_baseline) *published_baseline=owner->current_page_baseline();
    input.check_annotation();
    require(peak_scratch<=options.scratch_budget_bytes && peak_residency+input.mesh_bytes<=input.full_budget,
        "actual admitted dispatches must charge geometry and respect unchanged total envelope");
    metrics.sample_host("actual_full_snapshot_and_origin_paint_undo_redo_verified",surface_paint_host_memory().stats().used_bytes);
    std::cout<<"ActualLargeReplay reference="<<reference<<" geometry_prepaint="<<prepaint<<" sealed="<<sealed<<" full_hashes="<<runtime.brush_input_full_hash_count
        <<" mode="<<(input.geometry_only?"stl_equivalent_geometry":"strict_imported_3mf_paint")
        <<" imported_3mf_paint_in_page="<<!input.geometry_only<<" target="<<wire().target_state
        <<" origin_snapshot_nodes="<<input.origin_snapshot.nodes.size()<<" source_facets="<<actual_large_facets
        <<" samples="<<input.samples.size()<<" descriptors="<<wire().segments.size()<<" roots="<<wire().roots.size()
        <<" mesh_allocated_bytes="<<input.mesh_bytes<<" full_budget="<<input.full_budget
        <<" dispatch_remaining_budget="<<options.total_residency_budget_bytes<<" scratch_budget="<<options.scratch_budget_bytes
        <<" peak_admitted_scratch="<<peak_scratch<<" peak_admitted_dispatch_residency="<<peak_residency
        <<" gpu_completed_batches="<<completions<<" visited_cells="<<visited<<" cell_tests="<<cell_tests
        <<" checkpoints="<<checkpoints<<" max_cache_blocks="<<max_cache_blocks<<" snapshot_nodes="<<snapshot.nodes.size()
        <<" scratch_recovery_pauses="<<scratch_recovery_pauses
        <<" scratch_recovery_retired_transient_bytes="<<scratch_recovery_retired_bytes
        <<" scratch_recovery_pressure_maximum="<<(production_pressure?8u:0u)
        <<" scratch_recovery_terminal_checkpoint_included=0"
        <<" penup_drain_ms="<<drain_ms<<" penup_receipt_ms="<<receipt_ms<<" history_entries="<<owner->history_size()
        <<" queue_bytes="<<queue.bytes()<<" actual_vram_unmeasured=1 original_gui_trajectory_available=0\n";
    return snapshot;
}
} // namespace
void test_actual_large_brush_runtime(GLuint work,GLuint publish,const char* model_path,const char* output)
{
    GpuPaintTest::RegressionMetrics metrics("actual_large_brush_gl",
        "Optional real 8461756-facet 3MF import/native Page replay. Existing paint retained; deterministic continuous shared-edge walk from logged seed, Sphere radius8/129 samples. Original GUI coordinates unavailable. Identical frozen wire: production256MiB vs reference1GiB scratch. Full canonical snapshots, real queue/authority atomicity and Page Undo/Redo. Process/GL allocations are not physical VRAM.");
    std::unique_ptr<ActualLargeInput> input;std::optional<SurfacePaintHierarchySnapshot> reference;
    metrics.run("actual_3mf_import_and_real_geometry_frozen_input",[&](auto& sample) {
        input=std::make_unique<ActualLargeInput>();input->prepare(work,publish,model_path,sample);
    });
    if (metrics.passed()) metrics.run("actual_8M_1GiB_scratch_complete_exact_reference",[&](auto& sample) {
        reference=actual_large_execute(*input,work,publish,true,sample);
    });
    if (metrics.passed()) metrics.run("actual_8M_production_256MiB_scratch_exact_page_history",[&](auto& sample) {
        require(reference.has_value(),"actual complete reference required before production comparison");
        const auto actual=actual_large_execute(*input,work,publish,false,sample);
        require(actual==*reference,"actual 8M recovery changed imported paint/brush color/exact Page structure");
    });
    reference.reset();input.reset();
    metrics.write(output && *output?output:"actual_large_brush_gl.metrics.json");
    require(metrics.passed(),"actual large-brush optional GL replay failed; see per-case metrics");
}
// Separate opt-in mode. This validates the real mesh plus real preceding GPU
// paint, never the unsupported legacy paint stream contained in this asset.
void test_actual_large_brush_geometry_runtime(GLuint work,GLuint publish,
    const char* model_path,const char* output)
{
    GpuPaintTest::RegressionMetrics metrics("actual_large_brush_stl_geometry_gl",
        "mode=stl_equivalent_geometry; imported_3mf_paint_in_page=0. Optional actual 8461756-facet/4244886-vertex geometry from 3MF; original ModelVolume annotation hash/timestamp immutable. Independent single-color STL-equivalent Page receives two genuine GPU Brush publications from short deterministic-walk prefixes, then the identical frozen129-sample Sphere/radius8 wire executes from one shared painted Page at reference1GiB and production256MiB scratch. Full exact snapshots, prior-paint Undo/Redo and queue/authority atomicity; original GUI trajectory unavailable, physical VRAM unmeasured.");
    std::cout<<"ActualLargeMode mode=stl_equivalent_geometry imported_3mf_paint_in_page=0"
        <<" original_gui_trajectory_available=0 actual_mesh_facets="<<actual_large_facets<<'\n';
    std::unique_ptr<ActualLargeInput> input;
    std::vector<GpuPaintStrokeBrushSample> pressure_walk;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> prepaint_owner;
    std::optional<SurfacePaintHierarchySnapshot> reference;
    GpuPaintCanonicalPageBaseline frozen_origin;
    metrics.run("actual_geometry_independent_monochrome_page_setup",[&](auto& sample) {
        input=std::make_unique<ActualLargeInput>();
        input->prepare(work,publish,model_path,sample,true);
        require(input->geometry_only && input->origin_snapshot.nodes.empty() &&
            input->origin_snapshot.default_state==SurfacePaintState::Unpainted,
            "STL-equivalent Page starts independently from one implicit base color");
        pressure_walk=input->samples;
        prepaint_owner=input->make_replay_owner();
        require(prepaint_owner->current_page_baseline().receipt==input->origin.receipt,
            "real GPU prepaint strokes share one independent Page/history owner");
    });
    const auto prepaint=[&](uint32_t target,size_t sample_count,auto& sample) {
        require(input && pressure_walk.size()==actual_large_samples && sample_count<pressure_walk.size(),
            "prepaint requires the same deterministic surface walk as the pressure replay");
        input->samples.assign(pressure_walk.begin(),pressure_walk.begin()+sample_count);
        for (auto& point : input->samples) point.state_value=target;
        input->build_wire(work,publish,target,sample,false);
        const auto before=input->origin;
        GpuPaintCanonicalPageBaseline committed;
        auto snapshot=actual_large_execute(*input,work,publish,true,sample,prepaint_owner,&committed);
        require(committed.valid() && committed.receipt!=before.receipt &&
            committed.revision.commit_revision==before.revision.commit_revision+1u,
            "preceding paint must be an actual complete native GPU Page publication");
        input->preceding_gpu_receipts.push_back(committed.receipt);
        input->origin=std::move(committed); input->origin_snapshot=std::move(snapshot);
        require(prepaint_owner->current_page_baseline().receipt==input->origin.receipt,
            "prepaint origin must be the real committed Page");
        input->check_annotation();
        std::cout<<"ActualLargePrepaint target="<<target<<" samples="<<sample_count
            <<" history_entries="<<prepaint_owner->history_size()
            <<" commit_revision="<<input->origin.revision.commit_revision
            <<" snapshot_nodes="<<input->origin_snapshot.nodes.size()
            <<" real_gpu_publication=1 imported_3mf_paint_in_page=0\n";
    };
    if (metrics.passed()) metrics.run("actual_geometry_native_gpu_prepaint_target2",[&](auto& sample) {
        prepaint(2u,3u,sample);
        require(prepaint_owner->history_size()==1u && prepaint_owner->history_cursor()==1u,
            "first real GPU prepaint retains one history entry");
    });
    if (metrics.passed()) metrics.run("actual_geometry_native_gpu_prepaint_target4",[&](auto& sample) {
        prepaint(4u,5u,sample);
        require(prepaint_owner->history_size()==2u && prepaint_owner->history_cursor()==2u,
            "second real GPU prepaint retains both history entries");
    });
    if (metrics.passed()) metrics.run("actual_geometry_same_painted_origin_frozen_129_sample_wire",[&](auto& sample) {
        require(input->origin_snapshot.nodes.size()!=0u && input->preceding_gpu_receipts.size()==2u &&
            prepaint_owner->history_size()==2u,
            "pressure input requires previously painted native Page data");
        frozen_origin=input->origin;
        input->samples=std::move(pressure_walk);
        for (auto& point : input->samples) point.state_value=actual_large_target;
        input->build_wire(work,publish,actual_large_target,sample,true);
        require(input->origin.receipt==frozen_origin.receipt && input->samples.size()==actual_large_samples,
            "reference/candidate share the exact prepaint Page and frozen pressure wire");
        prepaint_owner.reset();
        input->check_annotation();
        std::cout<<"ActualLargeGeometryBaseline mode=stl_equivalent_geometry preceding_gpu_strokes=2"
            <<" samples="<<input->samples.size()<<" descriptors="<<input->wire.segments.size()
            <<" roots="<<input->wire.roots.size()<<" commit_revision="<<input->origin.revision.commit_revision
            <<" snapshot_nodes="<<input->origin_snapshot.nodes.size()
            <<" imported_3mf_paint_in_page=0 original_annotation_preserved=1\n";
    });
    if (metrics.passed()) metrics.run("actual_geometry_8M_1GiB_scratch_complete_exact_reference",[&](auto& sample) {
        require(input->origin.receipt==frozen_origin.receipt,"reference must use the frozen prepaint origin");
        reference=actual_large_execute(*input,work,publish,true,sample);
        require(input->origin.receipt==frozen_origin.receipt,"reference cannot mutate candidate's prepaint origin");
    });
    if (metrics.passed()) metrics.run("actual_geometry_8M_production_256MiB_scratch_exact_page_history",[&](auto& sample) {
        require(reference.has_value() && input->origin.receipt==frozen_origin.receipt,
            "production candidate requires the complete reference and identical painted origin");
        const auto actual=actual_large_execute(*input,work,publish,false,sample);
        require(actual==*reference,"actual 8M STL-equivalent recovery changed exact GPU paint/Brush structure");
        input->check_annotation();
        std::cout<<"ActualLargeGeometryExactComparison mode=stl_equivalent_geometry complete_snapshot_equal=1"
            <<" prior_gpu_paint_undo_redo_verified=1 imported_3mf_paint_in_page=0"
            <<" original_annotation_preserved=1\n";
    });
    if (metrics.passed()) metrics.run("actual_geometry_8M_sealed_brush_drain",[&](auto& sample) {
        const auto sealed = actual_large_execute(*input,work,publish,false,sample,{},nullptr,true);
        require(reference && sealed == *reference,
            "sealed brush grouping must preserve the reference hierarchy and prior paint");
    });
    reference.reset(); prepaint_owner.reset(); frozen_origin={}; input.reset();
    metrics.write(output && *output?output:"actual_large_brush_stl_geometry_gl.metrics.json");
    require(metrics.passed(),"actual STL-equivalent large-brush optional replay failed; see per-case metrics");
}
#endif
