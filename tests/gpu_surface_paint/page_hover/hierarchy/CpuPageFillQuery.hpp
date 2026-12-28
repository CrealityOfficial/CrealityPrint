#pragma once
// Included after CpuPageGui. Frozen queue input is independent of mouse motion;
// only the existing production queue may submit and publish the returned edit.
struct CpuPageFillQuery {
    std::unique_ptr<CpuPageGui> query;
    std::optional<CpuPageGui::SessionInput> preparing_source;
    std::weak_ptr<GpuPaintQueuedStroke> input;
    std::shared_ptr<GpuPaintRegionEdit> region;
    const void* painter=nullptr;
    uint64_t queue_id=0,completed=0,cancelled=0,selected=0,host_peak=0,transfer_bytes=0;
    uint64_t retirement_waits=0;
    cpu_sparse::FillBatchStats batch_stats;
    double selection_ms=0,elapsed_ms=0;
    std::string state="idle",error;
    void cancel() noexcept {
        if(query){++cancelled;query.reset();}
        preparing_source.reset();region.reset();input.reset();queue_id=0;painter=nullptr;
        if(state=="pending"||state=="ready"||state=="waiting_contour_retirement")state="inactive";
    }
    ~CpuPageFillQuery(){cancel();}
    nlohmann::json observation()const {
        return {{"state",state},{"error",error},{"queue_id",queue_id},{"completed",completed},{"cancelled",cancelled},
            {"selected",selected},{"selection_ms",selection_ms},{"elapsed_ms",elapsed_ms},
            {"host_peak_bytes",host_peak},{"transfer_reserved_bytes",transfer_bytes},
            {"retirement_waits",retirement_waits},
            {"input_samples",batch_stats.seeds},{"queries",batch_stats.queries},
            {"covered_seeds",batch_stats.covered_seeds},{"noop_seeds",batch_stats.noop_seeds},
            {"host_limit_bytes",128ull<<20},{"live_query",bool(query)},{"selector_materialized",false}};
    }
    FillStatus resolve(const void* owner,const std::shared_ptr<GpuPaintQueuedStroke>& stroke,
        const GpuPaintMeshResources& resource,const std::shared_ptr<const TriangleMesh>& geometry,
        const std::shared_ptr<const SurfacePaintFacetTopology>& topology,CpuPageGui& hover,
        std::shared_ptr<GpuPaintRegionEdit>& output)
    {
        try {
            if(!query||painter!=owner||input.lock()!=stroke) {
                cancel();state="pending";error.clear();batch_stats={};
                if(!stroke||!stroke->sealed||stroke->samples.empty()||stroke->operation!=GpuPaintOperationKind::Fill||
                   !geometry||!topology||!std::isfinite(stroke->fill_angle)||stroke->fill_angle< -1.f||stroke->fill_angle>90.f)
                    throw std::runtime_error("Page fill frozen intent unavailable");
                // Retire hover work before admitting another 128 MiB producer.
                hover.stop();hover.close_session();hover.state="inactive";hover.dirty=false;
                painter=owner;queue_id=stroke->id;input=stroke;
                auto candidate=std::make_unique<CpuPageGui>(hover.directory,true,false);
                candidate->painter=owner;candidate->mesh=stroke->mesh_idx;
                candidate->facet=uint32_t(stroke->samples.front().facet_hint);
                candidate->hit=stroke->samples.front().p0;candidate->geometry_owner=geometry;
                candidate->angle_degrees=stroke->fill_angle;
                const auto& clip=stroke->clipping;
                candidate->clipping=clip.is_active()?Vec4f(clip.normal.x(),clip.normal.y(),clip.normal.z(),-clip.offset):Vec4f::Zero();
                const auto bounds=geometry->bounding_box();
                candidate->clip_active=cpu_sparse::clip_may_remove_geometry(
                    {candidate->clipping.x(),candidate->clipping.y(),candidate->clipping.z(),candidate->clipping.w()},
                    {bounds.min.x(),bounds.min.y(),bounds.min.z()},{bounds.max.x(),bounds.max.y(),bounds.max.z()});
                candidate->parameter_generation=1u;candidate->requested=Clock::now();
                candidate->fill_input=stroke;candidate->fill_deadline=candidate->requested+std::chrono::seconds(30);
                // Keep the frozen intent/deadline while the last hover DRAW
                // retires. A fence poll timeout is a pending prerequisite.
                candidate->residency=resource.paged_store_residency;
                if(!candidate->residency)throw std::runtime_error("Page fill residency unavailable");
                candidate->residency_revision=candidate->residency->revision();
                candidate->mesh_revision=resource.mesh_revision;
                candidate->position=resource.source_position_buffer;candidate->index=resource.source_facet_index_buffer;
                preparing_source.emplace();auto& source=*preparing_source;
                source.owner=candidate->residency->canonical_store_owner();
                if(!source.owner)throw std::runtime_error("Page fill canonical authority unavailable");
                source.baseline=source.owner->current_page_baseline();
                source.geometry=geometry;source.topology=topology;source.mesh_revision=resource.mesh_revision;
                if(!source.baseline.valid()||!source.baseline.archive||!source.baseline.receipt||
                   source.owner->capture_page_history_snapshot(source.owner->current(),source.history)!=GpuPaintCanonicalStoreShadowStatus::HistoryPrepared||
                   source.history.values().capacity()*sizeof(std::shared_ptr<const GpuPaintCanonicalStoreValue>)>65536u)
                    throw std::runtime_error("Page fill preparation source/history unavailable");
                query=std::move(candidate);
            }
            const auto check=[&]{
                const bool current=query->work?query->current(resource):
                    preparing_source&&preparing_source->matches(resource,geometry,topology)&&
                    resource.paged_store_residency==query->residency&&query->residency->revision()==query->residency_revision&&
                    resource.source_position_buffer==query->position&&resource.source_facet_index_buffer==query->index;
                if(!current||query->geometry_owner!=geometry||(query->work&&query->topology!=topology)||
                    input.lock()!=stroke||Clock::now()-query->requested>=std::chrono::seconds(30))
                    throw std::runtime_error("Page fill source/cancel/deadline changed");
                const auto stats=surface_paint_host_memory().stats();
                const auto budget=surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),stats.used_bytes);
                if(budget.headroom_bytes<65536u||stats.used_bytes>=std::min(stats.limit_bytes,budget.limit_bytes))
                    throw std::runtime_error("Page fill low Host memory");
            };
            check();
            if(!query->work) {
                // Zero-time polling preserves ownership/credits until the real
                // fence completes. GL_WAIT_FAILED still throws and rejects.
                if(!collect_retired_blocks()) {
                    ++retirement_waits;state="waiting_contour_retirement";
                    return FillStatus::Pending;
                }
                query->prepare(resource,*geometry,topology);preparing_source.reset();state="pending";
                return FillStatus::Pending;
            }
            if(query->future.valid()) {
                if(query->future.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return FillStatus::Pending;
                query->future.get();
            }
            if(!query->work||!query->work->complete)
                throw std::runtime_error(query->work?query->work->error:"Page fill incomplete worker");
            // The worker only borrows sealed queue samples. Release those aliases
            // after join, before the queue can publish or retire its input owner.
            query->fill_input.reset();query->work->fill_input.reset();
            if(!region) {
                const auto& work=*query->work;
                region=work.fill_region;
                if(!region||region->base_revision!=work.baseline.revision)
                    throw std::runtime_error("Page fill batch region unavailable");
                batch_stats=work.fill_stats;selected=batch_stats.selected;selection_ms=work.selection_ms;
                transfer_bytes=static_cast<const cpu_sparse::ChargedFillRegion&>(*region).charged;
                host_peak=work.host_peak;
                elapsed_ms=std::chrono::duration<double,std::milli>(Clock::now()-query->requested).count();
                state="ready";++completed;
                PaintProfiling::log_info([&](auto& log){log<<"phase=gpu_paint_test_page_fill result=ready queue_id="<<queue_id
                    <<" selected="<<selected<<" cells="<<region->cell_count()<<" source=page_authority selector_materialized=0"
                    <<" input_samples="<<batch_stats.seeds<<" queries="<<batch_stats.queries
                    <<" covered_seeds="<<batch_stats.covered_seeds<<" noop_seeds="<<batch_stats.noop_seeds
                    <<" host_peak_bytes="<<host_peak<<" host_limit_bytes="<<(128ull<<20)
                    <<" elapsed_ms="<<elapsed_ms<<" selection_ms="<<selection_ms;});
            }
            check();output=region;return FillStatus::Ready;
        } catch(const std::exception& failure) {
            const std::string reason=failure.what();cancel();state="rejected";error=reason;
        } catch(...) {cancel();state="rejected";error="Page fill unknown failure";}
        PaintProfiling::log_info([&](auto& log){log<<"phase=gpu_paint_test_page_fill result=rejected reason="<<error<<" authority_retained=1";});
        return FillStatus::Rejected;
    }
};
