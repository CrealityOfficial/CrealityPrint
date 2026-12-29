#pragma once
// Included in Native.hpp's private namespace after CpuPageGui. Reference work
// is post-endpoint, never a source of candidate membership or query geometry.
struct CpuPageLargeReferenceBinding {
    using Oracle=large_oracle::CpuPageLargeOracle;
    std::shared_ptr<const TriangleMesh> geometry;
    std::shared_ptr<const SurfacePaintFacetTopology> topology;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt;
    GpuPaintCanonicalPageHistorySnapshot history;
    std::filesystem::path members_path,boundary_path;
    uint64_t mesh_revision=0;
    mutable std::atomic<bool> cancelled{false};
    std::unique_ptr<Oracle> oracle;
    ~CpuPageLargeReferenceBinding(){cancelled.store(true,std::memory_order_relaxed);oracle.reset();}

    bool matches(const CpuPageGui& gui,const std::filesystem::path& members,const std::filesystem::path& boundary) const {
        return gui.work&&geometry==gui.work->geometry&&topology==gui.work->topology&&owner==gui.work->owner&&
            receipt==gui.work->baseline.receipt&&mesh_revision==gui.mesh_revision&&
            members_path==members&&boundary_path==boundary;
    }
    void check() const {
        if(cancelled.load(std::memory_order_relaxed))throw std::runtime_error("large reference cancelled");
        if(!owner||owner->current_page_baseline().receipt!=receipt||!owner->page_history_snapshot_is_current(history)) {
            cancelled.store(true,std::memory_order_relaxed);
            throw std::runtime_error("large reference source/history changed");
        }
        const auto stats=surface_paint_host_memory().stats();
        const auto budget=surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),stats.used_bytes);
        if(budget.headroom_bytes<(64ull<<20)||stats.used_bytes>=std::min(stats.limit_bytes,budget.limit_bytes))
            throw std::runtime_error("large reference low Host memory");
    }
};

inline nlohmann::json cpu_page_large_predicate_oracle(CpuPageGui& gui,
    std::unique_ptr<CpuPageLargeReferenceBinding>& cache,const nlohmann::json& command,
    const GpuPaintMeshResources* resource) {
    if(!gui.predicates||!gui.ready||!gui.work||gui.future.valid()||!gui.work->complete||!resource||
       !gui.current(*resource)||command.at("request").get<uint64_t>()!=gui.request)
        throw std::runtime_error("large reference requires exact current complete request");
    if(!gui.work->geometry||gui.work->geometry->its.indices.size()!=8461756u||gui.work->material!=4u)
        throw std::runtime_error("large reference is restricted to original material4 domain");
    const auto members=std::filesystem::u8path(command.at("reference_members").get<std::string>());
    const auto boundary=std::filesystem::u8path(command.at("reference_boundary").get<std::string>());
    for(const auto& path:{members,boundary}) {
        if(!path.is_absolute()||path.u8string().size()>4096u||std::filesystem::is_symlink(path)||
           !std::filesystem::is_regular_file(path)||std::filesystem::file_size(path)>(16ull<<20))
            throw std::runtime_error("large reference source file unavailable or oversized");
    }
    if(members.parent_path()!=boundary.parent_path()||members.filename()!="members.jsonl"||boundary.filename()!="boundary.jsonl")
        throw std::runtime_error("large reference must use the paired original oracle files");
    const auto output=std::filesystem::u8path(command.at("directory").get<std::string>());
    if(!output.is_absolute()||output.u8string().size()>4096u||std::filesystem::exists(output))
        throw std::runtime_error("large reference output must be fresh and absolute");
    const auto request=gui.request;
    const auto began=Clock::now();bool prepared=false;
    const auto incomplete=[&](const std::string& reason,const nlohmann::json& evidence) {
        if(!gui.current(*resource)||gui.request!=request)
            throw std::runtime_error("large reference source changed during failed preparation");
        auto result=gui.predicate_identity();
        result.update({{"complete",false},{"request",request},{"baseline_closure_verified",false},
            {"candidate_members_consumed",false},{"live_selector_materialized",false},
            {"coordinate_space","source_root_barycentric_u31"},{"reference_error",reason},
            {"reference_evidence",evidence},{"reference_elapsed_ms",std::chrono::duration<double,std::milli>(Clock::now()-began).count()}});
        return result;
    };
    if(!cache||!cache->matches(gui,members,boundary)) {
        cache.reset();auto next=std::make_unique<CpuPageLargeReferenceBinding>();
        next->geometry=gui.work->geometry;next->topology=gui.work->topology;next->owner=gui.work->owner;
        next->receipt=gui.work->baseline.receipt;next->history=gui.work->history;next->mesh_revision=gui.mesh_revision;
        next->members_path=members;next->boundary_path=boundary;next->check();
        std::ifstream member_stream(members),boundary_stream(boundary);
        if(!member_stream||!boundary_stream)throw std::runtime_error("large reference input open failed");
        const auto* context=next.get();
        next->oracle=std::make_unique<CpuPageLargeReferenceBinding::Oracle>(next->geometry,next->topology,next->receipt,
            member_stream,boundary_stream,[context]{context->check();},&next->cancelled);
        const auto& hit=gui.work->hit_point;
        try {next->oracle->prepare(Vec3f(hit[0],hit[1],hit[2]),gui.work->seed[0],4u);}
        catch(const std::exception& failure){return incomplete(failure.what(),next->oracle->evidence());}
        cache=std::move(next);prepared=true;
    }
    cache->check();const auto& job=*gui.work;
    const auto& hit=job.hit_point;
    const auto clip=job.clip_active?TriangleSelector::ClippingPlane({job.clip_plane[0],job.clip_plane[1],job.clip_plane[2],-job.clip_plane[3]}):
                                   TriangleSelector::ClippingPlane{};
    const auto answer=cache->oracle->select(Vec3f(hit[0],hit[1],hit[2]),job.seed[0],job.angle_degrees,clip);
    if(!gui.current(*resource)||gui.request!=request)throw std::runtime_error("large reference changed during query");
    if(!std::filesystem::create_directory(output))
        throw std::runtime_error("large reference output must be fresh and absolute");
    std::ofstream out_members(output/"members.jsonl",std::ios::binary),out_boundary(output/"boundary-segments.jsonl",std::ios::binary);
    for(const auto& key:answer.members)out_members<<nlohmann::json(key).dump()<<'\n';
    for(const auto& edge:answer.boundaries)out_boundary<<nlohmann::json(edge).dump()<<'\n';
    out_members.flush();out_boundary.flush();cache->check();
    if(!out_members||!out_boundary||!gui.current(*resource)||gui.request!=request)
        throw std::runtime_error("large reference export failed or source changed");
    auto result=gui.predicate_identity();
    result.update({{"complete",true},{"request",request},{"production_selector_oracle",true},
        {"candidate_members_consumed",false},{"live_selector_materialized",false},{"baseline_closure_verified",true},
        {"coordinate_space","source_root_barycentric_u31"},{"material",job.material},{"seed_key",job.seed},
        {"member_count",answer.members.size()},{"boundary_count",answer.boundaries.size()},
        {"members_path",(output/"members.jsonl").u8string()},
        {"boundary_segments_path",(output/"boundary-segments.jsonl").u8string()},
        {"reference_prepared",prepared},{"reference_elapsed_ms",std::chrono::duration<double,std::milli>(Clock::now()-began).count()},
        {"reference_evidence",cache->oracle->evidence()}});
    if(command.value("export_raster",false)) {
        auto identity=gui.predicate_identity();identity.update({{"request",request},{"material",job.material},{"seed_key",job.seed}});
        const auto binary=output/"boundary-float32.bin",manifest_path=output/"boundary-float32.json";
        std::ofstream floats(binary,std::ios::binary);
        auto manifest=cache->oracle->export_float_boundaries(answer,floats,identity);floats.close();
        manifest.update({{"binary_path",binary.u8string()},{"root_uv_path",(output/"boundary-segments.jsonl").u8string()}});
        std::ofstream manifest_stream(manifest_path,std::ios::binary);manifest_stream<<manifest.dump(2)<<'\n';manifest_stream.flush();
        cache->check();
        if(!floats||!manifest_stream||!gui.current(*resource)||gui.request!=request)
            throw std::runtime_error("large reference float export failed or source changed");
        result["oracle_manifest_path"]=manifest_path.u8string();result["oracle_binary_path"]=binary.u8string();
        result["oracle_float_identity"]=identity;result["reference_evidence"]=cache->oracle->evidence();
    }
    return result;
}
