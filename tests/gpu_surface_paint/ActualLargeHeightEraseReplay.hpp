// Optional current-asset replay; include after ActualLargeBrushReplay.hpp and
// the shared GL helpers in test_working_archive_runtime_gl.cpp. Opt-in asset test.
#ifndef GPU_PAINT_TEST_ACTUAL_LARGE_HEIGHT_ERASE_REPLAY_HPP
#define GPU_PAINT_TEST_ACTUAL_LARGE_HEIGHT_ERASE_REPLAY_HPP
#include "libslic3r/SurfacePaint/PaintBVH.hpp"
namespace {
struct ActualHeightBand { double lower=0.; double height=8.; };
struct ActualHeightWire {
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintStrokeQueue queue;
    std::shared_ptr<GpuPaintPagedStoreResidency> source;
};
std::vector<SurfacePaintHierarchyNodeSnapshot> actual_height_facet_nodes(
    const SurfacePaintHierarchySnapshot& snapshot,uint32_t facet)
{
    const auto first=std::lower_bound(snapshot.nodes.begin(),snapshot.nodes.end(),facet,
        [](const auto& node,uint32_t value){return node.key.facet_id<value;});
    auto last=first;while(last!=snapshot.nodes.end()&&last->key.facet_id==facet)++last;
    return {first,last};
}
ActualHeightWire actual_height_build(ActualLargeInput& input,MeshChunkTree& tree,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,ActualHeightBand band,
    GLuint work,GLuint publish,GpuPaintTest::CaseMetrics& metrics)
{
    input.origin=owner->current_page_baseline();
    ActualHeightWire result;result.source=input.stage(work,publish,owner);
    const auto cache=result.source->page_cache_owner();
    require(cache&&cache->archive,"actual Height uses the current immutable imported/painted Page archive");
    GpuPaintStrokeBrushSample sample;
    sample.cursor_type=TriangleSelector::HEIGHT_RANGE;sample.radius=float(band.height);sample.state_value=0u;
    sample.p0=sample.p1=(input.transform.inverse()*Vec3d(0.,0.,band.lower)).cast<float>();sample.dir=Vec3f::UnitZ();
    GpuPaintQueuedStroke intent;
    intent.object_id=input.volume->get_object()->id().id;intent.volume_id=input.volume->id().id;
    intent.mesh_idx=0;intent.mesh_revision=1u;intent.transform=input.transform;
    intent.operation=GpuPaintOperationKind::Brush;intent.cursor=TriangleSelector::HEIGHT_RANGE;
    intent.target=0u;intent.radius=float(band.height);intent.precision=surface_paint_default_precision_contract();
    require(result.queue.begin(std::move(intent),sample),"actual ShiftLeft Height target0 Down");result.queue.seal();
    const auto sealed=result.queue.pending.front();
    const auto started=std::chrono::steady_clock::now();
    GpuPaintPersistentHierarchyWorkingSegment segment;GpuPaintPersistentHierarchySegmentBuildReport build;
    require(gpu_paint_build_height_range_segment(input.volume->mesh(),tree,
        make_surface_paint_transform_metric(input.transform),sealed->samples.front(),sealed->precision,segment,build)==
        GpuPaintPersistentHierarchySegmentBuildStatus::Success,"actual Height8 production source builder");
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;GpuPaintHeightRangeBatchReport partition;
    GpuPaintHeightRangePageBudget page_budget;
    page_budget.archive=cache->archive.get();page_budget.block_limit=uint32_t(cache->pin_limit_blocks());
    require(gpu_paint_partition_height_range_segment(std::move(segment),batches,
        kGpuPaintHeightRangeRootsPerBatch,kGpuPaintHeightRangeWorkPerBatch,&partition,&page_budget),
        "actual Height8 archive/work-bound partition");
    GpuPaintPersistentHierarchyWorkingReport append_report;
    for(const auto& batch:batches)
        require(gpu_paint_append_persistent_hierarchy_working_wire(batch,0u,actual_large_facets,
            result.wire,result.append,append_report)==GpuPaintPersistentHierarchyWorkingStatus::Success,
            "actual Height8 complete typed wire append");
    require(!result.wire.segments.empty()&&!result.wire.roots.empty(),"actual deterministic band must intersect source geometry");
    metrics.sample_host("actual_height8_sealed_production_wire",surface_paint_host_memory().stats().used_bytes);
    std::cout<<"ActualHeightInput lower_world_z="<<band.lower<<" height_world_mm="<<band.height
        <<" target=0 precision_epsilon_abs="<<sealed->precision.epsilon_abs
        <<" roots="<<result.wire.roots.size()<<" descriptors="<<result.wire.segments.size()
        <<" estimated_work="<<partition.total_estimated_work<<" pin_limit="<<page_budget.block_limit
        <<" producer_ms="<<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count()
        <<" original_mouse_trajectory_available=0 deterministic_world_band=1 imported_paint=1\n";
    return result;
}
std::shared_ptr<const GpuPaintCanonicalPageReceipt> actual_height_execute(ActualLargeInput& input,
    ActualHeightWire accepted,const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
    GLuint work,bool reference,uint32_t ordinal,GpuPaintTest::CaseMetrics& metrics)
{
    auto options=gpu_paint_persistent_hierarchy_working_options_for_source(actual_large_facets,true,
        input.full_budget,false,true);
    require(options.scratch_budget_bytes==(256ull<<20u),"actual Height retains the product256MiB scratch limit");
    // Both executions use the same native options and sealed-input proof.
    // Disabling native Height also disables its complete-wire single-interval
    // precision certificate, so it is not an exact-value scheduling reference.
    // This real-asset check proves repeatability; the bounded independent
    // pressure/no-pressure exact oracle remains in HeightPrivateScratchReplay.
    std::cout<<"ActualHeightScheduling ordinal="<<ordinal<<" reference="<<reference
        <<" page_native_height_fast_path="<<options.page_native_height_fast_path
        <<" continuation_cap="<<options.max_segments_per_continuation_slice
        <<" catch_up_cap="<<options.max_segments_per_catch_up_slice
        <<" archive_checkpoint_pages="<<options.archive_checkpoint_pages
        <<" same_native_repeatability_options=1 independent_pressure_oracle=0\n";
    ActualLargeRuntimeOwner runtime_owner;auto& runtime=runtime_owner.runtime;
    const auto before=owner->current_page_baseline();const auto history=owner->history_size();
    const auto queued=accepted.queue.pending.front();accepted.queue.executing=queued->id;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    const auto started=std::chrono::steady_clock::now(),deadline=started+std::chrono::seconds(600);
    Status status;
    do{
        require(std::chrono::steady_clock::now()<deadline,"actual Height finite source begin");
        status=gpu_paint_persistent_hierarchy_working_begin_from_paged_store(runtime,accepted.source,
            before.semantic_identity,before.compatibility_identity,before.compatibility_identity_available,
            before.revision.mesh_revision,before.revision.domain_revision,before.revision.commit_revision,
            (reference?20000u:10000u)+ordinal,options,work,report,input.mesh_bytes);
        if(status==Status::Pending)std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }while(status==Status::Pending);
    require(status==Status::Success,"actual Height Page begin must fit real geometry/source budget");
    require(input.full_budget>input.mesh_bytes,"actual Height geometry must leave a nonzero working envelope");
    options.total_residency_budget_bytes=input.full_budget-input.mesh_bytes;
    uint32_t checkpoints=0u,recoveries=0u,private_ahead_samples=0u;
    uint64_t peak_scratch=0u,peak_residency=0u,retired_transient=0u;
    const auto checked=[&](Status value,const char* phase){
        if(value==Status::PublicationRejected&&gpu_paint_classify_persistent_hierarchy_capacity(report,options).
            retryable_after_capacity_growth)return;
        if(value!=Status::Success&&value!=Status::Pending&&value!=Status::Paused&&value!=Status::Busy&&value!=Status::NoCandidate){
            require(owner->current_page_baseline().receipt==before.receipt&&owner->history_size()==history&&
                accepted.queue.authority_pending_count()==1u,"failed actual Height retains painted predecessor and pending input");
            input.check_annotation();
            std::cout<<"ActualHeightFailure stage="<<phase<<" ordinal="<<ordinal<<" reference="<<reference
                <<" status="<<unsigned(value)<<" admission_reason="
                <<gpu_paint_persistent_hierarchy_working_admission_reason_name(report.admission_reason)
                <<" scratch="<<report.scratch_bytes<<" scratch_budget="<<options.scratch_budget_bytes
                <<" total_residency="<<report.total_residency_bytes<<" residency_budget="<<options.total_residency_budget_bytes
                <<" ready_prefix="<<runtime.ready.applied_segment_count<<" candidate_prefix="<<runtime.candidate.applied_segment_count
                <<" requested="<<accepted.wire.segments.size()<<" wire_base="<<runtime.wire_base_segment_count
                <<" checkpoint_count="<<runtime.cow_checkpoint_count<<" owner_retained=1 input_retained=1 original_paint_retained=1\n";
        }
        check_status(value,phase);
    };
    const auto observe=[&](){if(report.status==Status::Success){peak_scratch=std::max(peak_scratch,report.scratch_bytes);
        peak_residency=std::max(peak_residency,report.total_residency_bytes);}};
    for(;;){
        require(std::chrono::steady_clock::now()<deadline,"actual Height8 finite private drain600s");
        status=gpu_paint_persistent_hierarchy_working_poll(runtime,report);checked(status,"actual Height poll");observe();
        require(owner->current_page_baseline().receipt==before.receipt&&owner->history_size()==history&&
            accepted.queue.authority_pending_count()==1u,"actual Height prefixes cannot publish authority before terminal proof");
        if(runtime.candidate.publication_verified&&!runtime.candidate.work_continuation_pending&&
            runtime.candidate.applied_segment_count>runtime.ready.applied_segment_count)++private_ahead_samples;
        if(report.cow_checkpoint_published||runtime.checkpoint_wire_compaction_required){
            ++checkpoints;
            const uint32_t applied=runtime.ready.applied_segment_count;
            const uint32_t keep=gpu_paint_persistent_hierarchy_checkpoint_retained_segment_count(applied);
            const uint32_t remove=applied>keep?applied-keep:0u;
            if(remove){
                GpuPaintPersistentHierarchyWorkingWire suffix;GpuPaintPersistentHierarchyWorkingWireAppendState append;
                GpuPaintPersistentHierarchyWorkingReport compact;
                require(gpu_paint_compact_persistent_hierarchy_working_wire_prefix(accepted.wire,accepted.append,remove,
                    actual_large_facets,suffix,append,compact)==GpuPaintPersistentHierarchyWorkingStatus::Success,
                    "actual Height checkpoint typed wire compaction");
                require(gpu_paint_persistent_hierarchy_working_rebase_compacted_wire(runtime,accepted.wire,suffix,
                    remove,compact.compacted_root_record_count,1u,report)==Status::Success,
                    "actual Height checkpoint prefix GPU arena rebase");
                accepted.wire=std::move(suffix);accepted.append=std::move(append);
            }
        }
        if(runtime.ready.publication_verified&&!runtime.ready.continuation_pending&&!runtime.candidate.dispatch_pending&&
            runtime.ready.applied_segment_count==accepted.wire.segments.size())break;
        if(!runtime.candidate.dispatch_pending){
            const auto old_root_count=runtime.uploaded_root_count,old_segment_count=runtime.uploaded_segment_count;
            const auto* old_node_segments=runtime.history_node_segment.data();
            const auto* old_node_next=runtime.history_node_next.data();
            const auto* old_node_roots=runtime.history_node_root.data();
            const auto old_history_size=runtime.history_node_root.size();
            const GLuint arenas[]{runtime.segment_ssbo,runtime.fixed_root_ssbo,runtime.history_facet_head_ssbo,runtime.history_node_ssbo};
            const auto ready_header=runtime.ready.hierarchy.header_ssbo,candidate_header=runtime.candidate.hierarchy.header_ssbo;
            const auto ready_prefix=runtime.ready.applied_segment_count,candidate_prefix=runtime.candidate.applied_segment_count;
            status=gpu_paint_persistent_hierarchy_working_dispatch(runtime,accepted.wire,work,1u,options,report);
            if(status==Status::Paused&&report.admission_reason==GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget){
                ++recoveries;retired_transient+=report.checkpoint_retired_scratch_bytes;
                const GLuint now[]{runtime.segment_ssbo,runtime.fixed_root_ssbo,runtime.history_facet_head_ssbo,runtime.history_node_ssbo};
                require(std::equal(std::begin(arenas),std::end(arenas),std::begin(now))&&
                    runtime.uploaded_root_count==old_root_count&&runtime.uploaded_segment_count==old_segment_count&&
                    runtime.history_node_segment.data()==old_node_segments&&runtime.history_node_next.data()==old_node_next&&
                    runtime.history_node_root.data()==old_node_roots&&runtime.history_node_segment.size()==old_history_size&&
                    runtime.history_node_next.size()==old_history_size&&runtime.history_node_root.size()==old_history_size&&
                    runtime.ready.hierarchy.header_ssbo==ready_header&&runtime.candidate.hierarchy.header_ssbo==candidate_header&&
                    runtime.ready.applied_segment_count==ready_prefix&&runtime.candidate.applied_segment_count==candidate_prefix,
                    "actual Height Scratch recovery retains both complete prefixes and every accepted history arena");
                require(recoveries<=64u,"actual Height fixed-input scratch recovery must be finite");
            }
            checked(status,"actual Height dispatch");observe();
            require(gpu_paint_persistent_hierarchy_working_freeze_height_input(runtime,accepted.wire),
                "actual sealed Height8 input must enable native private drain");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    metrics.sample_host(reference?"actual_height_reference_drained":"actual_height_native_private_drained",
        surface_paint_host_memory().stats().used_bytes);
    const auto drained=std::chrono::steady_clock::now();
    const auto receipt=seal_page_result(runtime,accepted.wire,work,options,owner,GpuPaintCanonicalPageAuthorityOperation::HeightRange,1u);
    require(receipt&&receipt->authority_eligible()&&receipt->page_semantic_identity()!=before.semantic_identity,
        "each actual deterministic Height8 erase must change imported paint");
    publish_page_result(owner,receipt);
    require(accepted.queue.mark_authority_committed(queued->id)&&accepted.queue.complete(queued->id)&&
        accepted.queue.pending.empty()&&!accepted.queue.failed&&owner->history_size()==history+1u&&owner->history_cursor()==history+1u,
        "each actual Height8 erase publishes one native Page/history unit and releases its queue");
    require(peak_scratch<=options.scratch_budget_bytes&&peak_residency+input.mesh_bytes<=input.full_budget,
        "actual Height admitted peaks retain both unchanged scratch/residency ceilings");
    input.check_annotation();
    std::cout<<"ActualHeightResult ordinal="<<ordinal<<" reference="<<reference<<" scratch_budget="<<options.scratch_budget_bytes
        <<" full_budget="<<input.full_budget<<" geometry_bytes="<<input.mesh_bytes<<" peak_scratch="<<peak_scratch
        <<" peak_residency="<<peak_residency<<" checkpoints="<<checkpoints<<" recoveries="<<recoveries
        <<" retired_transient_bytes="<<retired_transient<<" private_ahead_samples="<<private_ahead_samples
        <<" drain_ms="<<std::chrono::duration<double,std::milli>(drained-started).count()
        <<" total_ms="<<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count()
        <<" history="<<owner->history_size()<<" original_paint_retained=1 queue_empty=1\n";
    return receipt;
}
SurfacePaintHierarchySnapshot actual_height_snapshot(const std::shared_ptr<const GpuPaintCanonicalPageReceipt>& receipt)
{
    SurfacePaintSparseStructuralStore projected;
    // Do not cache another99M-node Store in every retained history receipt.
    // The two exact comparison snapshots are released after this single band.
    GpuPaintPageMaterializationReport materialization;
    const bool complete=receipt&&receipt->materialize_store(gpu_paint_sparse_hierarchy_node_budget(),projected,
        nullptr,std::numeric_limits<size_t>::max(),&materialization,true,nullptr,false);
    if(!complete)std::cout<<"ActualHeightProjectionFailure stage="<<materialization.stage
        <<" failure="<<gpu_paint_page_materialization_failure_name(materialization.failure)<<'\n';
    require(complete,"actual original-paint Page requires a complete exact bounded canonical projection");
    std::cout<<"ActualHeightProjection nodes="<<projected.identity().explicit_node_count
        <<" retained_complete_projection=0 private_read_cache=1\n";
    return projected.snapshot_receipt().snapshot();
}
void actual_large_height_erase_replay(GLuint work,GLuint publish,const char* path,const char* metrics_path)
{
    GpuPaintTest::RegressionMetrics metrics("actual_large_height_three_erase",
        "Exact current new-save-8 imported paint; three reproducible8mm world-Z bands, not unavailable original mouse trace. Two same-options native frozen executions prove real-asset repeatability at identical256MiB scratch and measured residency envelope; this is not an independent pressure oracle (covered by bounded HeightPrivateScratchReplay). Complete canonical comparison, untouched remote paint, original annotation immutable, native Undo/Redo; physical VRAM unmeasured.");
    ActualLargeInput input;MeshChunkTree tree;std::array<ActualHeightBand,3> bands;
    uint32_t remote_facet=UINT32_MAX;std::vector<SurfacePaintHierarchyNodeSnapshot> remote_nodes;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> candidate,reference;
    std::vector<std::shared_ptr<const GpuPaintCanonicalPageReceipt>> candidate_receipts;
    metrics.run("strict_original_paint_and_height_only_source",[&](auto& sample){
        input.prepare(work,publish,path,sample,false,true);
        require(!input.geometry_only&&input.origin_snapshot.nodes.size()==99472248u,
            "actual Height scenario must use the complete imported current asset");
        candidate=input.make_replay_owner();reference=input.make_replay_owner();
        require(candidate->history_size()==0u&&reference->history_size()==0u,"3MF entry creates no synthetic history");
        tree.build_from_mesh(input.volume->mesh(),PaintChunkBuildParams{});
        double lo=std::numeric_limits<double>::infinity(),hi=-lo;
        for(const auto& vertex:input.volume->mesh().its.vertices){const double z=(input.transform*vertex.cast<double>()).z();
            lo=std::min(lo,z);hi=std::max(hi,z);}
        require(std::isfinite(lo)&&std::isfinite(hi)&&hi-lo>48.,"actual source must admit three separate8mm bands");
        const double ratios[]{.2,.5,.8};for(size_t i=0;i<3u;++i)bands[i]={lo+(hi-lo-8.)*ratios[i],8.};
        std::cout<<"ActualHeightBands world_z_min="<<lo<<" world_z_max="<<hi<<" transform=";
        for(int row=0;row<4;++row)for(int col=0;col<4;++col)std::cout<<input.transform.matrix()(row,col)<<',';
        std::cout<<" source_annotation_immutable=1 original_mouse_trajectory_available=0\n";
        for(const auto& mapping:input.volume->mmu_segmentation_facets.get_data().triangles_to_split){
            const auto facet=uint32_t(mapping.triangle_idx);const auto& face=input.volume->mesh().its.indices[facet];
            double min_z=std::numeric_limits<double>::infinity(),max_z=-min_z;
            for(int corner=0;corner<3;++corner){const double z=(input.transform*input.volume->mesh().its.vertices[face[corner]].cast<double>()).z();
                min_z=std::min(min_z,z);max_z=std::max(max_z,z);}
            bool untouched=true;for(const auto band:bands)untouched&=max_z<band.lower-kGpuPaintHeightRangeTolerance||
                min_z>band.lower+band.height+kGpuPaintHeightRangeTolerance;
            if(!untouched)continue;
            auto nodes=actual_height_facet_nodes(input.origin_snapshot,facet);
            if(!nodes.empty()){remote_facet=facet;remote_nodes=std::move(nodes);break;}
        }
        require(remote_facet!=UINT32_MAX&&!remote_nodes.empty(),"actual imported paint must include a proved remote colored facet");
        sample.sample_host("actual_height_tree_and_remote_paint_proof",surface_paint_host_memory().stats().used_bytes);
    });
    for(uint32_t ordinal=0;ordinal<3u;++ordinal)
        metrics.run(("actual_original_paint_height8_erase_"+std::to_string(ordinal+1u)).c_str(),[&](auto& sample){
            require(candidate&&reference&&remote_facet!=UINT32_MAX,"actual original-paint setup must succeed");
            require(reference->current_page_baseline().semantic_identity==candidate->current_page_baseline().semantic_identity,
                "actual repeated native execution requires the same complete predecessor paint");
            auto reference_wire=actual_height_build(input,tree,reference,bands[ordinal],work,publish,sample);
            uint64_t reference_hash=0u;
            require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(reference_wire.wire,
                uint32_t(reference_wire.wire.segments.size()),reference_hash),"actual reference complete frozen wire validation");
            const auto reference_receipt=actual_height_execute(input,std::move(reference_wire),reference,work,true,ordinal,sample);
            auto native_wire=actual_height_build(input,tree,candidate,bands[ordinal],work,publish,sample);
            uint64_t native_hash=0u;
            require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(native_wire.wire,
                uint32_t(native_wire.wire.segments.size()),native_hash)&&native_hash==reference_hash,
                "both actual native executions must consume the same complete validated fixed-point wire");
            std::cout<<"ActualHeightRepeatInput ordinal="<<ordinal<<" complete_wire_hash="<<native_hash
                <<" same_complete_predecessor=1 same_complete_frozen_wire=1 same_native_options=1\n";
            const auto native_receipt=actual_height_execute(input,std::move(native_wire),candidate,work,false,ordinal,sample);
            const auto log_identity=[&](const char* route,const GpuPaintPageSemanticIdentityV2& id){
                std::cout<<"ActualHeightIdentity ordinal="<<ordinal<<" route="<<route<<" version="<<id.version
                    <<" root_count="<<id.root_count<<" default_state="<<id.default_state<<" chunk_roots="<<id.chunk_roots
                    <<" visible_hash="<<id.visible_hash<<" structure_hash="<<id.structure_hash
                    <<" logical_node_count="<<id.logical_node_count<<'\n';
            };
            log_identity("reference",reference_receipt->page_semantic_identity());
            log_identity("native",native_receipt->page_semantic_identity());
            // Identity excludes physical pages/generations. Always obtain both
            // complete canonical values before testing it, so a failure cannot
            // hide a real logical difference behind a hash-only assertion.
            const auto reference_snapshot=actual_height_snapshot(reference_receipt);
            const auto native_snapshot=actual_height_snapshot(native_receipt);
            const auto mismatch=std::mismatch(reference_snapshot.nodes.begin(),reference_snapshot.nodes.end(),
                native_snapshot.nodes.begin(),native_snapshot.nodes.end());
            const bool canonical_equal=reference_snapshot==native_snapshot;
            const bool identity_equal=native_receipt->page_semantic_identity()==reference_receipt->page_semantic_identity();
            std::cout<<"ActualHeightComparison ordinal="<<ordinal<<" canonical_equal="<<canonical_equal
                <<" identity_equal="<<identity_equal<<" reference_nodes="<<reference_snapshot.nodes.size()
                <<" native_nodes="<<native_snapshot.nodes.size()<<'\n';
            const auto log_mismatch=[&](const char* route,const auto& it,const auto& end){
                if(it!=end)std::cout<<"ActualHeightFirstDifference ordinal="<<ordinal<<" route="<<route
                    <<" facet="<<it->key.facet_id<<" level="<<it->key.level<<" path="<<it->key.child_path
                    <<" kind="<<unsigned(it->kind)<<" state="<<unsigned(it->state)<<'\n';
            };
            if(!canonical_equal){log_mismatch("reference",mismatch.first,reference_snapshot.nodes.end());
                log_mismatch("native",mismatch.second,native_snapshot.nodes.end());}
            require(canonical_equal&&actual_height_facet_nodes(native_snapshot,remote_facet)==remote_nodes,
                "complete canonical output and the untouched remote original paint must match exactly");
            require(identity_equal,
                "same-options repeated native Height must retain the same complete Page semantics");
            candidate_receipts.push_back(native_receipt);
            require(candidate->history_size()==ordinal+1u&&candidate->history_cursor()==ordinal+1u,
                "three consecutive actual erases must use one Page owner and ordered history");
            sample.sample_host("actual_height_complete_reference_and_remote_paint_equal",surface_paint_host_memory().stats().used_bytes);
        });
    metrics.run("three_actual_erase_undo_redo_original_paint",[&](auto& sample){
        require(candidate&&candidate_receipts.size()==3u&&candidate->history_size()==3u,
            "all three actual asset erases must complete before history verification");
        const auto navigate=[&](GpuPaintCanonicalStoreHistoryDirection direction,
            const std::shared_ptr<const GpuPaintCanonicalPageReceipt>& expected){
            GpuPaintCanonicalStoreHistoryPreflight preflight;GpuPaintCanonicalPageBaseline target;GpuPaintCanonicalStoreShadowReport report;
            require(candidate->prepare_page_history_transition(direction,preflight,target,report)==GpuPaintCanonicalStoreShadowStatus::HistoryPrepared&&
                target.receipt==expected&&candidate->commit_history_transition(preflight,report)==GpuPaintCanonicalStoreShadowStatus::HistorySwitched&&
                candidate->current_page_baseline().receipt==expected,"actual native history must restore the exact retained immutable Page");
        };
        for(size_t cursor=3u;cursor>0u;--cursor)navigate(GpuPaintCanonicalStoreHistoryDirection::Undo,
            cursor==1u?input.initial_origin.receipt:candidate_receipts[cursor-2u]);
        require(candidate->history_cursor()==0u&&candidate->history_size()==3u&&
            candidate->current_page_baseline().semantic_identity==input.initial_origin.semantic_identity,
            "Undo all actual erases must restore the original imported paint while preserving all redo");
        for(const auto& receipt:candidate_receipts)navigate(GpuPaintCanonicalStoreHistoryDirection::Redo,receipt);
        require(candidate->history_cursor()==3u,"Redo all actual erases must restore the exact third Page");
        input.check_annotation();sample.sample_host("all_three_original_paint_history_positions_verified",surface_paint_host_memory().stats().used_bytes);
    });
    metrics.write(metrics_path && *metrics_path ? metrics_path : "actual_large_height_three_erase.metrics.json");require(metrics.passed(),"actual original-paint three Height erases failed; inspect bounded failure scope");
}
} // namespace
void test_actual_large_height_erase_runtime(GLuint work,GLuint publish,const char* asset_path,const char* metrics_path)
{
    actual_large_height_erase_replay(work,publish,asset_path,metrics_path);
}
#endif
