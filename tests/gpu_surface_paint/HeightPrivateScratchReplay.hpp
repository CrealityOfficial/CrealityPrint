// Real frozen Height input crosses a Page checkpoint before idle-prefix scratch pressure.
// Included by test_working_archive_runtime_gl.cpp after the shared real-mesh fixtures.
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityReloadImport.hpp"
namespace {
using HeightPrivateMetrics = GpuPaintTest::CaseMetrics;
constexpr size_t height_private_reference_node_budget = 4'000'000u;
struct HeightPrivateWire {
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
};
void height_private_sample(HeightPrivateMetrics& metrics, const char* phase, const GpuPaintStrokeQueue& queue)
{
    metrics.sample(phase, queue.bytes(), queue.pending.size());
    metrics.checkpoints.back().paint_host_accounted_bytes = surface_paint_host_memory().stats().used_bytes;
}
HeightPrivateWire height_private_build(BrushPageFillFixture& fixture, MeshChunkTree& tree,
    float lower, float height, uint32_t target, HeightPrivateMetrics& metrics)
{
    require(fixture.queue.pending.empty() && !fixture.queue.failed, "Height private input starts idle");
    GpuPaintStrokeBrushSample sample;
    sample.cursor_type = TriangleSelector::HEIGHT_RANGE; sample.radius = height; sample.state_value = target;
    sample.p0 = sample.p1 = Vec3f(0.f, 0.f, lower); sample.dir = Vec3f::UnitZ();
    GpuPaintQueuedStroke input;
    input.object_id = 19u; input.volume_id = 99u; input.mesh_idx = 0; input.mesh_revision = 1u;
    input.operation = GpuPaintOperationKind::Brush; input.cursor = TriangleSelector::HEIGHT_RANGE;
    input.target = target; input.radius = height; input.precision = surface_paint_default_precision_contract();
    require(fixture.queue.begin(std::move(input), sample), "real Height queue first sample");
    fixture.queue.seal(); const auto queued = fixture.queue.pending.front();
    const auto start = std::chrono::steady_clock::now();
    GpuPaintPersistentHierarchyWorkingSegment segment;
    GpuPaintPersistentHierarchySegmentBuildReport report;
    require(gpu_paint_build_height_range_segment(fixture.mesh, tree,
        make_surface_paint_transform_metric(Transform3d::Identity()), queued->samples.front(),
        queued->precision, segment, report) == GpuPaintPersistentHierarchySegmentBuildStatus::Success,
        "real Height private source builder");
    const auto built = std::chrono::steady_clock::now();
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    GpuPaintHeightRangeBatchReport partition;
    GpuPaintHeightRangePageBudget page_budget;
    page_budget.archive = fixture.owner->current_page_baseline().archive.get();
    page_budget.block_limit = 96u;
    require(gpu_paint_partition_height_range_segment(std::move(segment), batches,
        kGpuPaintHeightRangeRootsPerBatch, kGpuPaintHeightRangeWorkPerBatch, &partition,
        &page_budget), "real Height private archive-bound partition");
    const auto partitioned = std::chrono::steady_clock::now();
    HeightPrivateWire result;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    for (const auto& batch : batches)
        require(gpu_paint_append_persistent_hierarchy_working_wire(batch, target,
            uint32_t(fixture.mesh.facets_count()), result.wire, result.append, wire_report) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success, "real Height private typed wire append");
    const auto end = std::chrono::steady_clock::now();
    const auto ms = [](auto first, auto last) { return std::chrono::duration<double, std::milli>(last-first).count(); };
    std::cout << "HeightPrivateInput lower=" << lower << " height=" << height << " target=" << target
        << " source_facets=" << fixture.mesh.facets_count() << " roots=" << result.wire.roots.size()
        << " descriptors=" << result.wire.segments.size() << " estimated_work=" << partition.total_estimated_work
        << " build_ms=" << ms(start,built) << " partition_ms=" << ms(built,partitioned)
        << " wire_append_ms=" << ms(partitioned,end) << " production_precision=1 sealed_samples=" << queued->samples.size() << '\n';
    height_private_sample(metrics, "height_private_sealed_wire", fixture.queue);
    return result;
}
uint64_t height_private_buffer_hash(GLuint buffer, size_t bytes)
{
    require(buffer != 0u && glIsBuffer(buffer), "Height private accepted prefix arena must be resident");
    GLint old=0; glGetIntegerv(GL_COPY_READ_BUFFER_BINDING,&old); glBindBuffer(GL_COPY_READ_BUFFER,buffer);
    GLint64 allocation=0; glGetBufferParameteri64v(GL_COPY_READ_BUFFER,GL_BUFFER_SIZE,&allocation);
    require(allocation>=0 && uint64_t(allocation)>=bytes, "Height private accepted arena bounds");
    std::vector<unsigned char> contents(bytes);
    if(bytes) glGetBufferSubData(GL_COPY_READ_BUFFER,0,GLsizeiptr(bytes),contents.data());
    glBindBuffer(GL_COPY_READ_BUFFER,GLuint(old));
    require(glGetError()==GL_NO_ERROR,"Height private accepted arena readonly inventory");
    uint64_t hash=1469598103934665603ull; for(unsigned char byte:contents){hash^=byte;hash*=1099511628211ull;}
    return hash;
}
struct HeightPrivatePrefix {
    GLuint arenas[4]{}; uint64_t hashes[4]{}; size_t lengths[4]{};
    GLuint ready_header=0,candidate_header=0;
    uint32_t ready_applied=0,candidate_applied=0,uploaded_roots=0,uploaded_segments=0;
    uint64_t wire_base=0;
    std::vector<uint32_t> segments,next,roots,active;
    HeightPrivatePrefix(const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
        const GpuPaintPersistentHierarchyWorkingWire& wire)
        : ready_header(runtime.ready.hierarchy.header_ssbo), candidate_header(runtime.candidate.hierarchy.header_ssbo),
          ready_applied(runtime.ready.applied_segment_count),candidate_applied(runtime.candidate.applied_segment_count),
          uploaded_roots(runtime.uploaded_root_count),uploaded_segments(runtime.uploaded_segment_count),wire_base(runtime.wire_base_segment_count),
          segments(runtime.history_node_segment),next(runtime.history_node_next),roots(runtime.history_node_root),active(runtime.history_active_facets)
    {
        arenas[0]=runtime.segment_ssbo; arenas[1]=runtime.fixed_root_ssbo;
        arenas[2]=runtime.history_facet_head_ssbo; arenas[3]=runtime.history_node_ssbo;
        lengths[0]=size_t(uploaded_segments)*sizeof(wire.segments.front());
        lengths[1]=size_t(uploaded_roots)*sizeof(wire.roots.front());
        lengths[2]=size_t(runtime.source.root_count)*sizeof(uint32_t);
        lengths[3]=segments.size()*4u*sizeof(uint32_t);
        for(unsigned i=0;i<4u;++i)hashes[i]=height_private_buffer_hash(arenas[i],lengths[i]);
    }
    void check(const GpuPaintPersistentHierarchyWorkingRuntime& runtime) const
    {
        require(runtime.ready.hierarchy.header_ssbo==ready_header && runtime.candidate.hierarchy.header_ssbo==candidate_header &&
            runtime.ready.applied_segment_count==ready_applied && runtime.candidate.applied_segment_count==candidate_applied &&
            runtime.wire_base_segment_count==wire_base && runtime.uploaded_root_count==uploaded_roots &&
            runtime.uploaded_segment_count==uploaded_segments && runtime.history_node_segment==segments &&
            runtime.history_node_next==next && runtime.history_node_root==roots && runtime.history_active_facets==active,
            "idle Height scratch recovery must retain both exact Page prefixes and all accepted CPU history");
        const GLuint now[]{runtime.segment_ssbo,runtime.fixed_root_ssbo,runtime.history_facet_head_ssbo,runtime.history_node_ssbo};
        for(unsigned i=0;i<4u;++i) require(now[i]==arenas[i] && height_private_buffer_hash(now[i],lengths[i])==hashes[i],
            "idle Height scratch recovery must retain the actual accepted GPU arena prefix bytes");
    }
};
enum class HeightPrivateLimit { Default, Frontier, RootTable };
std::shared_ptr<const GpuPaintCanonicalPageReceipt> height_private_execute(BrushPageFillFixture& fixture,
    HeightPrivateWire input, bool pressure, HeightPrivateMetrics& metrics, bool force_checkpoint = false,
    HeightPrivateLimit limit = HeightPrivateLimit::Default)
{
    auto& runtime=fixture.fixture.runtime; gpu_paint_persistent_hierarchy_working_release(runtime);
    auto options=gpu_paint_persistent_hierarchy_working_options_for_source(fixture.mesh.facets_count(),true,
        kGpuPaintMemoryFallbackBudgetBytes,false,true);
    // A bounded real checkpoint is deliberate fixture pressure, not a change to quality.
    if(force_checkpoint) {
        options.archive_checkpoint_pages=1u;
        options.frontier_capacity=262144u;
        options.max_segments_per_continuation_slice=options.max_segments_per_catch_up_slice=4u;
    }
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    const auto before=fixture.owner->current_page_baseline();const auto history=fixture.owner->history_size();
    const auto queued=fixture.queue.pending.front();fixture.queue.executing=queued->id;
    begin_page_runtime(runtime,fixture.source,fixture.next_stroke++,options,fixture.work,report);
    if (limit == HeightPrivateLimit::Frontier) {
        // Reproduce the stale scratch hint left by a previous pressure window.
        // At least one indivisible descriptor is larger than the entire hint.
        require(std::any_of(input.wire.segments.begin(), input.wire.segments.end(),
            [](const auto& s) { return s.root_count > 1u; }), "Height must exercise multi-root dispatch");
        runtime.frontier_capacity_hint = 1u;
    } else if (limit == HeightPrivateLimit::RootTable) {
        // Force root overflow independently of page and traversal capacity.
        runtime.cow_root_override_capacity_hint = 1u;
    }
    const auto started=std::chrono::steady_clock::now(),deadline=started+std::chrono::seconds(120);
    bool rebased=false,pressure_done=false;uint32_t checkpoints=0,recoveries=0;uint64_t peak_scratch=0,peak_residency=0,peak_fixed_quota_scratch=0;
    const auto observe=[&](){if(report.status==Status::Success){peak_scratch=std::max(peak_scratch,report.scratch_bytes);
        peak_residency=std::max(peak_residency,report.total_residency_bytes);
        if(pressure_done) peak_fixed_quota_scratch=std::max(peak_fixed_quota_scratch,report.scratch_bytes);}};
    for(;;){
        require(std::chrono::steady_clock::now()<deadline,"Height private prefix finite drain");
        const auto polled=gpu_paint_persistent_hierarchy_working_poll(runtime,report);
        check_status(polled,"Height private poll");observe();
        require(fixture.owner->current_page_baseline().receipt==before.receipt && fixture.owner->history_size()==history &&
            fixture.queue.authority_pending_count()==1u,"private Height work/checkpoints cannot publish authority or release sealed input");
        if(report.cow_checkpoint_published){
            ++checkpoints;
            const auto applied=runtime.ready.applied_segment_count;
            const auto keep=gpu_paint_persistent_hierarchy_checkpoint_retained_segment_count(applied);
            const auto remove=applied>keep?applied-keep:0u;
            if(remove){
                HeightPrivateWire suffix;GpuPaintPersistentHierarchyWorkingReport compact;
                require(gpu_paint_compact_persistent_hierarchy_working_wire_prefix(input.wire,input.append,remove,
                    uint32_t(fixture.mesh.facets_count()),suffix.wire,suffix.append,compact)==
                    GpuPaintPersistentHierarchyWorkingStatus::Success,"Height private real checkpoint wire compaction");
                require(gpu_paint_persistent_hierarchy_working_rebase_compacted_wire(runtime,input.wire,suffix.wire,
                    remove,compact.compacted_root_record_count,1u,report)==Status::Success,
                    "Height private real checkpoint GPU append-arena rebase");
                input=std::move(suffix);rebased=true;
                if(force_checkpoint) {
                    options.archive_checkpoint_pages=UINT32_MAX;
                    options.max_segments_per_continuation_slice=options.max_segments_per_catch_up_slice=1u;
                }
                height_private_sample(metrics,"height_private_checkpoint_wire_rebased",fixture.queue);
            }
        }
        const bool witness=rebased && runtime.wire_base_segment_count>0u &&
            runtime.ready.publication_verified && runtime.ready.applied_segment_count>0u &&
            runtime.candidate.publication_verified && runtime.candidate.hierarchy.publication_verified &&
            runtime.candidate.applied_segment_count>runtime.ready.applied_segment_count &&
            runtime.candidate.continuation_pending && !runtime.candidate.cow_checkpoint_candidate &&
            !runtime.ready.dispatch_pending && !runtime.candidate.dispatch_pending &&
            !runtime.ready.work_continuation_pending && !runtime.candidate.work_continuation_pending &&
            !runtime.append_rebase_relocation_in_flight && runtime.height_fast_drain_input_frozen;
        if(pressure && !pressure_done && witness){
            const HeightPrivatePrefix accepted(runtime,input.wire);
            options.scratch_budget_bytes=16ull<<20u;
            std::cout<<"HeightPrivateScratchWitness wire_base="<<runtime.wire_base_segment_count<<" checkpoints="<<checkpoints
                <<" ready_applied="<<runtime.ready.applied_segment_count<<" candidate_applied="<<runtime.candidate.applied_segment_count
                <<" candidate_verified=1 work_cursor=0 dispatch_inflight=0 frozen_input=1 scratch_budget="<<options.scratch_budget_bytes<<'\n';
            height_private_sample(metrics,"height_private_verified_ahead_prefix_before_pressure",fixture.queue);
            const auto status=gpu_paint_persistent_hierarchy_working_dispatch(runtime,input.wire,fixture.work,1u,options,report);
            if(status==Status::AdmissionRejected && report.admission_reason==GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget)
                require(false,"HEIGHT_PRIVATE_PREFIX_SCRATCH_RED: verified frozen Height private prefix ahead of READY must trim idle scratch after a real checkpoint/rebase");
            require(status==Status::Paused && report.admission_reason==GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget &&
                report.checkpoint_retired_scratch_bytes>0u && report.cpu_gl_command_submit_us==0u &&
                !runtime.cow_checkpoint_required,"frozen Height private prefix scratch pressure must recover without GPU work or empty checkpoint");
            accepted.check(runtime);
            require(fixture.owner->current_page_baseline().receipt==before.receipt && fixture.owner->history_size()==history &&
                fixture.queue.authority_pending_count()==1u,"recovery must preserve painted predecessor and its sealed pending operation");
            ++recoveries;pressure_done=true;
            std::cout<<"HeightPrivateScratchRecovery retired_bytes="<<report.checkpoint_retired_scratch_bytes
                <<" frontier_hint="<<runtime.frontier_capacity_hint<<" accepted_gpu_prefix_bytes_unchanged=1"
                <<" candidate_preserved=1 ready_preserved=1 owner_preserved=1 queue_preserved=1\n";
            height_private_sample(metrics,"height_private_idle_scratch_recovered",fixture.queue);
            continue;
        }
        if(runtime.ready.publication_verified && !runtime.ready.continuation_pending &&
            runtime.ready.applied_segment_count==input.wire.segments.size() && !runtime.candidate.dispatch_pending)break;
        if(!runtime.candidate.dispatch_pending){
            const auto status=gpu_paint_persistent_hierarchy_working_dispatch(runtime,input.wire,fixture.work,1u,options,report);
            check_status(status,"Height private dispatch");observe();
            require(gpu_paint_persistent_hierarchy_working_freeze_height_input(runtime,input.wire),"real sealed Height input freeze");
            if(pressure_done && status==Status::Success) require(report.scratch_bytes>0u && report.scratch_bytes<=options.scratch_budget_bytes,
                "all admitted Height suffix work must fit its fixed16MiB scratch quota");
            if(pressure_done && status==Status::Paused && report.admission_reason==GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget)
                require(++recoveries<=4u,"Height private recovery cannot loop or repeatedly replay its accepted prefix");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (limit == HeightPrivateLimit::Frontier)
        require(runtime.ready.cow_root_override_capacity >= input.wire.initial_frontier_count(),
            "a trimmed dispatch queue must not shrink the cumulative root table");
    if (limit == HeightPrivateLimit::RootTable)
        require(runtime.cow_root_override_capacity_hint > 1u,
            "overflow of the first Height batch must grow the root table and retry");
    require((!force_checkpoint || (rebased && checkpoints>0u)) && (!pressure||pressure_done),
        "Height private pressure fixture must actually cross checkpoint/rebase and required pressure witness");
    require(!pressure || (peak_fixed_quota_scratch>0u && peak_fixed_quota_scratch<=options.scratch_budget_bytes),
        "Height private successful suffix measurements must prove positive work within the unchanged reduced scratch quota");
    height_private_sample(metrics,"height_private_gpu_suffix_drained",fixture.queue);
    const auto drained=std::chrono::steady_clock::now();
    const auto receipt=seal_page_result(runtime,input.wire,fixture.work,options,fixture.owner,GpuPaintCanonicalPageAuthorityOperation::HeightRange);
    const auto sealed=std::chrono::steady_clock::now();publish_page_result(fixture.owner,receipt);
    require(fixture.queue.mark_authority_committed(queued->id)&&fixture.queue.complete(queued->id)&&
        fixture.owner->history_size()==history+1u&&fixture.owner->history_cursor()==history+1u&&fixture.queue.pending.empty()&&!fixture.queue.failed,
        "Height private operation must publish exactly one native history unit and release its real input");
    fixture.source=stage_current_page(fixture.owner,fixture.work,fixture.publish,options);
    height_private_sample(metrics,"height_private_receipt_published",fixture.queue);
    std::cout<<"HeightPrivateScratchResult pressure="<<pressure<<" checkpoints="<<checkpoints<<" wire_base="<<runtime.wire_base_segment_count
        <<" recoveries="<<recoveries<<" scratch_budget="<<options.scratch_budget_bytes<<" peak_scratch_including_cold="<<peak_scratch
        <<" peak_fixed_quota_scratch="<<peak_fixed_quota_scratch<<" peak_residency="<<peak_residency<<" drain_ms="<<std::chrono::duration<double,std::milli>(drained-started).count()
        <<" receipt_prepare_ms="<<std::chrono::duration<double,std::milli>(sealed-drained).count()
        <<" history="<<fixture.owner->history_size()<<" queue_bytes="<<fixture.queue.bytes()<<'\n';
    gpu_paint_persistent_hierarchy_working_release(runtime);
    return receipt;
}
SurfacePaintHierarchySnapshot height_private_snapshot(const BrushPageFillFixture& fixture)
{
    const auto baseline=fixture.owner->current_page_baseline();
    require(baseline.valid() && baseline.receipt && baseline.semantic_identity.logical_node_count<=height_private_reference_node_budget,
        "Height private canonical reference must fit its explicit4M fixture-node bound");
    SurfacePaintSparseStructuralStore projected;
    require(baseline.receipt->materialize_store(height_private_reference_node_budget,projected),
        "Height private complete bounded exact Page projection");
    return projected.snapshot_receipt().snapshot();
}
uint64_t height_private_annotation_hash(const TriangleSelector::TriangleSplittingData& data)
{
    uint64_t hash=1469598103934665603ull;
    const auto add=[&](uint64_t v){for(unsigned i=0;i<8u;++i){hash^=(v>>(8u*i))&255u;hash*=1099511628211ull;}};
    add(data.triangles_to_split.size());add(data.bitstream.size());add(data.used_states.size());
    for(const auto& root:data.triangles_to_split){add(uint64_t(root.triangle_idx));add(uint64_t(root.bitstream_start_idx));}
    for(bool bit:data.bitstream)add(bit);for(bool used:data.used_states)add(used);
    return hash;
}
void height_private_import_origin(BrushPageFillFixture& fixture,
    const TriangleSelector::TriangleSplittingData& data,HeightPrivateMetrics& metrics)
{
    const auto start=std::chrono::steady_clock::now();
    GpuPaintAuthorityReloadImportRequest request;
    request.volume_id=99u;request.facet_count=uint32_t(fixture.mesh.facets_count());
    request.new_epoch_revision={1u,1u,1u,0u};request.structural_node_budget=height_private_reference_node_budget;
    GpuPaintSparseHierarchyStoreOwner imported;GpuPaintAuthorityReloadImportReport report;
    require(gpu_paint_import_authority_store_from_annotation(data,request,imported,report)==
        GpuPaintAuthorityReloadImportStatus::Imported && report.semantic_equivalence_verified &&
        imported.store.undo_depth()==0u && imported.store.redo_depth()==0u,
        "legal root-uniform serialized painting must enter through the actual complete authority importer");
    GpuPaintPagedStoreResidencyRequest stage;
    stage.receipt=imported.store.snapshot_receipt();stage.identity=imported.store.identity();stage.revision=imported.store.revision();
    stage.root_count=request.facet_count;stage.default_state=SurfacePaintState::Unpainted;
    stage.publish_program=fixture.publish;stage.working_program=fixture.work;stage.budget_bytes=kGpuPaintMemoryFallbackBudgetBytes;
    auto source=std::make_shared<GpuPaintPagedStoreResidency>();
    require(source->stage(stage),"actual imported root-uniform StoreProjection Page stage");wait_page_source(source);
    fixture.source=std::move(source);fixture.owner=fixture.source->canonical_store_owner();
    require(fixture.owner && fixture.owner->history_size()==0u && fixture.owner->history_cursor()==0u &&
        fixture.owner->current_page_baseline().receipt && fixture.owner->current_page_baseline().receipt->provenance()==
            GpuPaintCanonicalPageReceiptProvenance::CanonicalStoreProjection,
        "painted annotation is a history-free StoreProjection origin, not a fabricated native GPU receipt");
    std::cout<<"HeightPrivateImportedOrigin source_facets="<<request.facet_count<<" annotation_roots="<<data.triangles_to_split.size()
        <<" annotation_hash="<<height_private_annotation_hash(data)<<" explicit_nodes="<<report.explicit_node_count
        <<" semantic_equivalence_verified=1 store_projection=1 history=0 import_stage_ms="
        <<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count()<<'\n';
    height_private_sample(metrics,"height_private_strict_uniform_annotation_imported",fixture.queue);
}
void height_private_check_bands(const TriangleMesh& mesh,const SurfacePaintHierarchySnapshot& snapshot,unsigned erased_bands)
{
    uint32_t facet=UINT32_MAX;unsigned apex=0;
    for(uint32_t i=0u;i<mesh.its.indices.size();++i){
        const auto& f=mesh.its.indices[i];
        for(unsigned k=0;k<3u;++k)
            if(mesh.its.vertices[f[k]].z()==35.f && mesh.its.vertices[f[(k+1u)%3u]].z()==0.f &&
                mesh.its.vertices[f[(k+2u)%3u]].z()==0.f){facet=i;apex=k;break;}
        if(facet!=UINT32_MAX)break;
    }
    require(facet!=UINT32_MAX,"independent cone height witness needs one original35-to0 source facet");
    SurfacePaintSparseHierarchy hierarchy;
    require(surface_paint_hierarchy_from_canonical_snapshot(snapshot,hierarchy),"bounded complete Height band reference hierarchy");
    for(unsigned band=0;band<4u;++band){
        const uint64_t z=band<3u?9u+8u*band:32u;
        SurfacePaintRationalBarycentric point;point.denominator=70u;
        point.numerator[apex]=2u*z;point.numerator[(apex+1u)%3u]=point.numerator[(apex+2u)%3u]=35u-z;
        SurfacePaintCellKey key;SurfacePaintState state=SurfacePaintState::Invalid;
        require(hierarchy.query(facet,point,key,state) && unsigned(state)==(band<erased_bands?0u:2u),
            "Height erasure must change only accepted bands and retain the imported distant painted band");
    }
}
void height_private_navigate(BrushPageFillFixture& fixture,GpuPaintCanonicalStoreHistoryDirection direction,
    const SurfacePaintHierarchySnapshot& expected,HeightPrivateMetrics& metrics)
{
    GpuPaintCanonicalStoreHistoryPreflight proof;GpuPaintCanonicalPageBaseline target;GpuPaintCanonicalStoreShadowReport report;
    require(fixture.owner->prepare_page_history_transition(direction,proof,target,report)==GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        fixture.owner->commit_history_transition(proof,report)==GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
        "three native Height erasures must support ordered Page history transitions");
    fixture.source=stage_current_page(fixture.owner,fixture.work,fixture.publish,fixture.options);
    require(height_private_snapshot(fixture)==expected && fixture.queue.pending.empty() && !fixture.queue.failed,
        "each native Height UndoRedo must restore its full exact painted Page");
    height_private_sample(metrics,direction==GpuPaintCanonicalStoreHistoryDirection::Undo?"height_private_undo_exact":"height_private_redo_exact",fixture.queue);
}
void height_private_scratch_chain(GLuint work,GLuint publish,HeightPrivateMetrics& metrics)
{
    BrushPageFillFixture fixture(work,publish,make_cone(17.5,35.),true);
    fixture.options=gpu_paint_persistent_hierarchy_working_options_for_source(fixture.mesh.facets_count(),true,
        kGpuPaintMemoryFallbackBudgetBytes,false,true);
    TriangleSelector original(fixture.mesh);
    for(uint32_t facet=0;facet<fixture.mesh.facets_count();++facet)original.set_facet(int(facet),EnforcerBlockerType(2u));
    const auto annotation=original.serialize();const auto annotation_hash=height_private_annotation_hash(annotation);
    height_private_import_origin(fixture,annotation,metrics);
    const auto original_owner=fixture.owner;
    std::array<SurfacePaintHierarchySnapshot,4> states;states[0]=height_private_snapshot(fixture);
    height_private_check_bands(fixture.mesh,states[0],0u);
    MeshChunkTree tree;tree.build_from_mesh(fixture.mesh,PaintChunkBuildParams{});
    std::array<HeightPrivateWire,3> frozen;
    std::array<std::shared_ptr<const GpuPaintCanonicalPageReceipt>,3> receipts;
    for(unsigned stroke=0u;stroke<3u;++stroke){
        auto erased=height_private_build(fixture,tree,5.f+8.f*stroke,8.f,0u,metrics);
        require(erased.wire.segments.size()>16u,"real cone erasure must contain enough production continuation descriptors");
        frozen[stroke]=erased;
        const auto limit = stroke == 0u ? HeightPrivateLimit::Frontier :
            stroke == 1u ? HeightPrivateLimit::RootTable : HeightPrivateLimit::Default;
        receipts[stroke]=height_private_execute(fixture,std::move(erased),stroke==2u,metrics,stroke==2u,limit);
        const auto projected=std::chrono::steady_clock::now();states[stroke+1u]=height_private_snapshot(fixture);
        height_private_check_bands(fixture.mesh,states[stroke+1u],stroke+1u);
        require(fixture.owner==original_owner && fixture.owner->history_size()==stroke+1u &&
            fixture.owner->history_cursor()==stroke+1u && height_private_annotation_hash(original.serialize())==annotation_hash,
            "three consecutive native erase publications must retain one owner and the original imported annotation");
        std::cout<<"HeightPrivateErasePublished ordinal="<<stroke+1u<<" height=8 target=0 native_history="<<fixture.owner->history_size()
            <<" snapshot_nodes="<<states[stroke+1u].nodes.size()<<" reference_node_budget="<<height_private_reference_node_budget
            <<" far_painted_band_state=2 annotation_preserved=1 complete_projection_ms="
            <<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-projected).count()<<'\n';
    }
    {
        // The identical accepted wires run sequentially, never beside a second
        // live large runtime. Reference Page/history is independently published.
        BrushPageFillFixture reference(work,publish,make_cone(17.5,35.),true);
        reference.options=fixture.options;height_private_import_origin(reference,annotation,metrics);
        MeshChunkTree reference_tree;reference_tree.build_from_mesh(reference.mesh,PaintChunkBuildParams{});
        require(height_private_snapshot(reference)==states[0],"reference must retain the complete same imported painted origin");
        for(unsigned stroke=0u;stroke<3u;++stroke){
            auto observed=height_private_build(reference,reference_tree,5.f+8.f*stroke,8.f,0u,metrics);
            require(observed.wire.target_state==frozen[stroke].wire.target_state &&
                observed.wire.roots.size()==frozen[stroke].wire.roots.size(),"reference sealed Height input must preserve its target and source roots");
            std::cout<<"HeightPrivateFrozenReference ordinal="<<stroke+1u<<" identical_candidate_wire=1 pressure=0\n";
            height_private_execute(reference,frozen[stroke],false,metrics,stroke==2u);
            require(height_private_snapshot(reference)==states[stroke+1u],
                "idle Height recovery must equal the complete no-pressure reference after each identical frozen erase wire");
        }
    }
    for(unsigned current=3u;current>0u;--current){
        height_private_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Undo,states[current-1u],metrics);
        require(fixture.owner->history_cursor()==current-1u && fixture.owner->history_size()==3u,
            "Height Undo preserves all three retained transactions including imported origin");
    }
    for(unsigned next=1u;next<=3u;++next){
        height_private_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Redo,states[next],metrics);
        require(fixture.owner->current_page_baseline().receipt==receipts[next-1u] && fixture.owner->history_cursor()==next,
            "Height Redo restores the original verified receipt for each erasure");
    }
    require(fixture.owner==original_owner && fixture.owner->history_size()==3u && fixture.queue.bytes()==0u &&
        height_private_annotation_hash(original.serialize())==annotation_hash,
        "consecutive Height erasures leave the imported paint bytes and native history intact");
    std::cout<<"HeightPrivateScratchChainResult real_builder=1 real_frozen_input=1 real_checkpoint_rebase=1 real_private_candidate_ahead=1"
        <<" exact_reference_equal=1 imported_annotation_undo_redo=1 imported_history0=1 consecutive_height8_erases=3"
        <<" far_painted_band_preserved=1 native_history=3 queue_paused=0 actual_mouse_event_loop=0"
        <<" scope=generated722face_cone_root_uniform_annotation_not_original3mf\n";
}
} // namespace
void test_height_private_scratch_runtime(GLuint work,GLuint publish,const char* output)
{
    const std::filesystem::path path=output?output:"gpu_paint_height_private_scratch_gl_metrics.json";
    GpuPaintTest::RegressionMetrics metrics("gpu_paint_height_private_scratch_gl",
        "Actual generated722-face cone/legal serialized root-uniform annotation -> actual AuthorityReloadImport/StoreProjection history0 -> three consecutive frozen Height8 erasures, third crosses real Page checkpoint/wire rebase then verified idle private candidate ahead of READY under fixed16MiB scratch. Exact same-wire no-pressure GPU reference for every stroke, distant painted band and three-step native Page UndoRedo. Test-only checkpoint/slice/scratch pressure; production precision unchanged. No visible GUI, wx gesture,3MF importer or physicalVRAM claim.");
    metrics.run("real_height_private_prefix_scratch_after_checkpoint",[&](auto& sample){height_private_scratch_chain(work,publish,sample);});
    metrics.write(path);require(metrics.passed(),"Height private scratch regression failed; see per-case metrics");
}
