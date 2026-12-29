// Included inside this TU's existing anonymous namespace, after the original
// SC28 three-case helpers. All dependencies are included outside that namespace.
namespace StrictHeightK4WorkRun {
namespace K4=Slic3r::GUI::StrictHeightK4Work;
inline std::unique_ptr<K4::Pair> load_requested(Sc28Deadline deadline)
{
    auto pair=K4::load_requested(deadline);
    if(pair)std::cout<<"StrictHeightK4WorkInput read="<<pair->read_evidence.dump()<<'\n';
    return pair;
}
inline std::shared_ptr<GpuPaintPagedStoreResidency> stage(const K4::Input& in,
    GLuint work,GLuint publish,const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options,Sc28Deadline deadline)
{
    SurfacePaintRevision revision;revision.mesh_revision=revision.domain_revision=revision.commit_revision=1u;
    SurfacePaintSparseStructuralStore store;
    require(SurfacePaintSparseStructuralStore::build_shared_verified(revision,8u,in.baseline.hierarchy_shared(),
        in.baseline.identity(),store)==SurfacePaintSparseStructuralStoreStatus::Applied,"K4 same frozen complete baseline Store");
    GpuPaintPagedStoreResidencyRequest request;
    request.receipt=store.snapshot_receipt();request.revision=revision;request.identity=store.identity();
    request.root_count=in.facets;request.default_state=SurfacePaintState::Unpainted;
    request.working_program=work;request.publish_program=publish;request.budget_bytes=options.total_residency_budget_bytes;
    auto source=std::make_shared<GpuPaintPagedStoreResidency>();
    require(source->stage(request),"K4 full baseline source stage");wait_page_source(source,deadline);
    require(source->receipt()&&source->receipt()->identity()==in.baseline.identity()&&
        source->receipt()->snapshot()==in.baseline.snapshot(),"K4 actual source receipt differs from frozen CPU baseline");
    const auto before=source->page_baseline();
    require(before.valid()&&before.root_count==in.facets&&before.default_state==SurfacePaintState::Unpainted,
        "K4 actual full Page baseline facet/default relation");return source;
}
inline K4::Json one(const K4::Input& in,GLuint work,GLuint publish,Sc28Deadline deadline)
{
    auto options=gpu_paint_persistent_hierarchy_working_options_for_source(
        in.facets,true,kGpuPaintMemoryFallbackBudgetBytes,false,true);
    // Keep the production option factory's capacities and checkpoint policy.
    // Unlike the old singleton control, do not disable checkpoints or force yield.
    auto source=stage(in,work,publish,options,deadline);
    const auto owner=source->canonical_store_owner();require(owner!=nullptr,"K4 actual source canonical owner");
    const auto before=owner->current_page_baseline();GpuPaintPersistentHierarchyWorkingRuntime runtime;
    struct Release {
        GpuPaintPersistentHierarchyWorkingRuntime& runtime;
        std::shared_ptr<GpuPaintPagedStoreResidency>& source;
        ~Release(){gpu_paint_persistent_hierarchy_working_release(runtime);if(source)source->release();}
    } release{runtime,source};
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    begin_page_runtime(runtime,source,801u+uint64_t(in.kind=='B'),options,work,report,deadline);
    auto wire=in.wire;auto append=in.append;uint32_t rebases=0u;
    for(;;){
        K4::time_left(deadline);
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime,report),"K4 actual WORK poll");
        require(owner->current_page_baseline().revision==before.revision&&owner->current_page_baseline().receipt==before.receipt&&
            owner->current_page_baseline().semantic_identity==before.semantic_identity,"K4 private WORK cannot publish baseline authority");
        if(runtime.checkpoint_wire_compaction_required&&!runtime.candidate.dispatch_pending){
            require(runtime.ready.publication_verified,"K4 compaction requires actual verified checkpoint READY");
            const auto applied=runtime.ready.applied_segment_count;
            const auto retained=gpu_paint_persistent_hierarchy_checkpoint_retained_segment_count(applied);
            require(applied>retained&&applied<=wire.segments.size(),"K4 actual checkpoint removable prefix");
            const auto remove=applied-retained;
            GpuPaintPersistentHierarchyWorkingWire suffix;
            GpuPaintPersistentHierarchyWorkingWireAppendState suffix_append;
            GpuPaintPersistentHierarchyWorkingReport wire_report;
            require(gpu_paint_compact_persistent_hierarchy_working_wire_prefix(wire,append,remove,in.facets,
                suffix,suffix_append,wire_report)==GpuPaintPersistentHierarchyWorkingStatus::Success,
                "K4 production exact suffix transaction");
            const auto status=gpu_paint_persistent_hierarchy_working_rebase_compacted_wire(runtime,wire,suffix,remove,
                wire_report.compacted_root_record_count,1u,report);
            if(status==Status::Busy){std::this_thread::sleep_for(std::chrono::milliseconds(1));continue;}
            require(status==Status::Success,"K4 production verified checkpoint rebase");
            wire=std::move(suffix);append=std::move(suffix_append);++rebases;
        }
        const uint64_t applied=runtime.wire_base_segment_count+uint64_t(runtime.ready.applied_segment_count);
        require(applied<=in.wire.segments.size(),"K4 cumulative applied descriptor count");
        if(runtime.ready.publication_verified&&!runtime.ready.continuation_pending&&runtime.ready.update_serial==1u&&
            applied==in.wire.segments.size()&&runtime.ready.applied_segment_count==wire.segments.size()&&
            !runtime.candidate.dispatch_pending&&!runtime.checkpoint_wire_compaction_required)break;
        check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime,wire,work,1u,options,report),"K4 actual complete frozen WORK");
        require(gpu_paint_persistent_hierarchy_working_freeze_height_input(runtime,wire),"K4 actual complete wire freeze");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    uint64_t hash=0u;
    require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(in.wire,uint32_t(in.wire.segments.size()),hash)&&hash==in.prefix,
        "K4 full wire changed during production WORK");
    const auto receipt=seal_page_result(runtime,wire,work,options,owner,GpuPaintCanonicalPageAuthorityOperation::HeightRange,1u,deadline);
    auto observed=K4::observe_actual(receipt,in,deadline);
    observed["exact_suffix_rebases"]=rebases;
    observed["full_frozen_descriptors"]=in.wire.segments.size();
    observed["retained_descriptors"]=wire.segments.size();
    observed["actual_wire_base_segment_count"]=runtime.wire_base_segment_count;
    require(owner->current_page_baseline().revision==before.revision&&owner->current_page_baseline().receipt==before.receipt&&
        owner->current_page_baseline().semantic_identity==before.semantic_identity,"K4 diagnostic terminal proof changed published source");
    gpu_paint_persistent_hierarchy_working_release(runtime);
    require(gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime)==0u&&source->release()&&source->resident_bytes()==0u,
        "K4 actual runtime/source resources did not retire");
    require(glGetError()==GL_NO_ERROR,"K4 actual GL cleanup");
    observed["private_runtime_source_released"]=true;
    return observed;
}
inline void run(const K4::Pair& input,GLuint work,GLuint publish,Sc28Deadline deadline)
{
    K4::time_left(deadline);
    K4::Json actual=K4::Json::array();
    for(const auto& in:input.input){
        auto result=one(in,work,publish,deadline);
        std::cout<<"StrictHeightK4WorkCase actual="<<result.dump()<<'\n';
        actual.push_back(std::move(result));
    }
    K4::time_left(deadline);
    std::cout<<"StrictHeightK4Work result=passed cases=2 signatures=4 shared_deadline_ms=30000"
        <<" manifest_fnv1a64="<<input.manifest_fingerprint
        <<" conditional_integer_WORK_only=1 accepted_input_verified=0 production_work_soundness_verified=0"
        <<" I1_verified=0 N1_verified=0 strict_scale_qualified=0 acceptance_complete=0\n";
}
} // namespace StrictHeightK4WorkRun
