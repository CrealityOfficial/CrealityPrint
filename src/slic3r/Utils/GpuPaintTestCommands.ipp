// Included by TestHelper.cpp inside namespace Test. Explicit test#157369 only.
// Actions enter the real wx canvas, GLToolbar and Plater paths. Observations
// never call materialize/ensure, fence polls, GL queries or lazy owner getters.
wxWindowID gpu_paint_test_mouse_event_id=wxID_NONE;

namespace {
struct GpuPaintTestUiRect {
    float left=0.f,top=0.f,right=0.f,bottom=0.f;
    bool enabled=false,selected=false,hovered=false,visible=false;
    bool active=false,activated=false,deactivated=false,clicked=false;
};
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
std::shared_ptr<PageHoverTest::ProductionDrawProbe> gpu_paint_production_draw_probe;
#endif
uint64_t gpu_paint_test_ui_frame=0u;
std::map<std::string,GpuPaintTestUiRect> gpu_paint_test_ui_rects;
void gpu_paint_test_require(bool condition,const std::string& reason)
{ if(!condition)throw std::runtime_error(reason); }
// Independent raw annotation oracle, including legacy irregular CPU topology.
// Versioned little-endian scalar encoding; vector<bool> implementation storage,
// capacities and object timestamps never enter the digest. Bits are visited in
// increasing vector index, each encoded as exactly one 0/1 byte.
uint64_t gpu_paint_test_annotation_hash(const TriangleSelector::TriangleSplittingData& data)
{
    uint64_t hash=14695981039346656037ull;
    const auto append=[&](uint64_t value,unsigned bytes) {
        for(unsigned i=0;i<bytes;++i){hash^=(value>>(8u*i))&255u;hash*=1099511628211ull;}
    };
    append(1u,8u); // fnv1a64_triangle_splitting_data_v1_le
    append(sizeof(decltype(TriangleSelector::TriangleBitStreamMapping::triangle_idx)),8u);
    append(sizeof(decltype(TriangleSelector::TriangleBitStreamMapping::bitstream_start_idx)),8u);
    append(data.triangles_to_split.size(),8u);
    for(size_t i=0;i<data.triangles_to_split.size();++i) {
        const auto& mapping=data.triangles_to_split[i];append(i,8u);
        append(uint32_t(mapping.triangle_idx),4u);append(uint32_t(mapping.bitstream_start_idx),4u);
    }
    append(1u,8u); // logical bool element width, not sizeof(vector<bool>::reference)
    append(data.bitstream.size(),8u);
    for(size_t i=0;i<data.bitstream.size();++i)append(data.bitstream[i]?1u:0u,1u);
    append(data.used_states.size(),8u);
    for(size_t i=0;i<data.used_states.size();++i)append(data.used_states[i]?1u:0u,1u);
    return hash;
}

nlohmann::json gpu_paint_test_revision(const SurfacePaintRevision& r)
{
    return {{"mesh",r.mesh_revision},{"domain",r.domain_revision},
        {"commit",r.commit_revision},{"stroke",r.stroke_id}};
}
}

void gpu_paint_test_begin_ui_frame()
{
    if(!enable_test)return;
    ++gpu_paint_test_ui_frame;gpu_paint_test_ui_rects.clear();
}
void gpu_paint_test_record_ui_rect(const std::string& id,float left,float top,
    float right,float bottom,bool enabled,bool selected)
{
    if(!enable_test)return;
    // Callers record immediately after the real ImGui item. Observation only.
    gpu_paint_test_ui_rects[id]={left,top,right,bottom,enabled,selected,
        ImGui::IsItemHovered(),ImGui::IsItemVisible(),ImGui::IsItemActive(),
        ImGui::IsItemActivated(),ImGui::IsItemDeactivated(),ImGui::IsItemClicked()};

}

static std::string gpu_paint_test_hex(uint64_t value);

// The only friend of GLGizmoPainterBase added for this driver. No write access
// is used; notably canonical_store_owner()/status() are intentionally avoided
// because those otherwise innocuous getters may bootstrap a legacy Page owner.
struct GpuPaintReadOnlyAccess {
    static nlohmann::json page_fill(const GLGizmoPainterBase& painter)
    {
        const auto* session=painter.m_gpu_page_fill_session.get();
        if(!session)return {{"production",true},{"attached",false},{"state","inactive"}};
        const auto value=session->observation();
        const auto state=value.status==PageFill::HoverStatus::Ready?"ready":
            value.status==PageFill::HoverStatus::Pending?"pending":
            value.status==PageFill::HoverStatus::Rejected?"rejected":"inactive";
        return {{"production",true},{"attached",true},{"state",state},
            {"selection_mode",value.selection_mode==PageFill::SelectionMode::Triangle?"triangle":value.selection_mode==PageFill::SelectionMode::SmartFill?"smart_fill":"connected"},
            {"mesh",value.mesh},{"facet",value.facet},{"request",value.request},
            {"selected",value.selected},{"edges",value.edges},{"draws",value.draws},
            {"commit_revision",value.commit_revision},{"mesh_revision",value.mesh_revision},
            {"parameter_generation",value.parameter_generation},{"cache_builds",value.cache_builds},
            {"cache_queries",value.cache_queries},{"cache_bytes",value.cache_bytes},
            {"host_peak_bytes",value.host_peak_bytes},{"page_reads",value.page_reads},
            {"contour_bytes",value.contour_bytes},{"contour_retirement_pending",value.contour_retirement_pending},
            {"selection_ms",value.selection_ms},{"first_draw_ms",value.first_draw_ms},
            {"first_draw_us",value.first_draw_us},{"upload_cpu_ms",value.upload_cpu_ms},
            {"draw_submit_cpu_ms",value.draw_submit_cpu_ms},
            {"fill_completed",value.fill_completed},{"fill_samples",value.fill_samples},
            {"fill_queries",value.fill_queries},{"fill_elapsed_ms",value.fill_elapsed_ms},
            {"error",value.error.data()}};
    }
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
    static bool observe_page_fill(GLGizmoPainterBase& painter,uint64_t request,
        std::shared_ptr<PageFill::DrawObserver> observer) {
        return painter.m_gpu_page_fill_session && painter.m_gpu_page_fill_session->observe_draw(request,std::move(observer));
    }
    static const GpuPaintMeshResources* hover_source(const GLGizmoPainterBase& painter,int index) {
        return index>=0 && painter.m_gpu_paint_resources?painter.m_gpu_paint_resources->mesh(index):nullptr;
    }
#endif
    static nlohmann::json page_gap(const GLGizmoPainterBase& painter)
    {
        const auto* session=painter.m_gpu_page_gap_session.get();
        if(!session)return {{"production",true},{"attached",false},{"state","inactive"}};
        const auto v=session->observation();
        const auto state=v.status==PageFill::HoverStatus::Ready?"ready":
            v.status==PageFill::HoverStatus::Pending?"pending":v.status==PageFill::HoverStatus::Rejected?"rejected":"inactive";
        return {{"production",true},{"attached",true},{"state",state},{"threshold",v.threshold},
            {"request",v.request},{"source_commit_revision",v.source_commit_revision},
            {"analysis_builds",v.analysis_builds},{"analysis_reuses",v.analysis_reuses},
            {"scanned_roots",v.scanned_roots},{"small_components",v.small_components},
            {"candidate_cells",v.candidate_cells},{"host_peak_bytes",v.host_peak_bytes},
            {"page_reads",v.page_reads},{"analysis_ms",v.analysis_ms},{"plan_ms",v.plan_ms},
            {"preview_draws",v.preview_draws},{"preview_generation",v.preview_generation},{"error",v.error.data()}};
    }
    static nlohmann::json fill_parameters(const GLGizmoPainterBase& painter)
    {
        const auto* clipper=painter.m_c?painter.m_c->object_clipper():nullptr;
        const bool fill=painter.m_tool_type==GLGizmoPainterBase::ToolType::BUCKET_FILL;
        const bool triangle=painter.m_tool_type==GLGizmoPainterBase::ToolType::BRUSH &&
            painter.m_cursor_type==TriangleSelector::POINTER;
        return {{"angle_degrees",painter.m_smart_fill_angle},
            {"mode",fill?(painter.m_smart_fill_angle<0.f?"same_color":"edge_detection"):triangle?"triangle":painter.m_tool_type==GLGizmoPainterBase::ToolType::GAP_FILL?"gap":"other"},
            {"gap_area",TriangleSelectorPatch::gap_area},
            {"clip_ratio",clipper?nlohmann::json(clipper->get_position()):nlohmann::json(nullptr)}};
    }
    // Explicit test reply only. Borrow cached identities; never initialize a
    // selector, hash a mesh, publish a Page or inspect history payloads.
    static nlohmann::json pre_down_metadata(const GLGizmoPainterBase& painter,
        const GLCanvas3D& canvas, Plater& plater, SurfacePaintAnnotationTarget annotation_target)
    {
        gpu_paint_test_require(enable_test && wxIsMainThread(),"I1 metadata requires GUI test thread");
        const auto hex=[](uint64_t v){return gpu_paint_test_hex(v);};
        nlohmann::json out={{"schema","i1_pre_down_cached_metadata_v1"},
            {"I1_verified",false},{"source_binding_available",false},
            {"native_pid",hex(uint64_t(wxGetProcessId()))},
            {"canvas_mode",unsigned(canvas.m_canvas_type)},{"targets",nlohmann::json::array()}};
        const auto& selection=canvas.get_selection();
        const int oi=selection.get_object_idx(),ii=selection.get_instance_idx();
        const auto& objects=plater.model().objects;
        const auto* object=oi>=0 && size_t(oi)<objects.size()?objects[size_t(oi)]:nullptr;
        if(!selection.is_from_single_instance() || !object || object->id()!=painter.m_old_mo_id ||
           object->get_model()!=&plater.model() || ii<0 ||
           size_t(ii)>=object->instances.size() || !object->instances[size_t(ii)] ||
           object->volumes.size()>64u || painter.m_gpu_paint_stroke_resources.size()>64u) {
            out["unavailable_reason"]="selected_source_unbound_or_over_limit";return out;
        }
        const auto* instance=object->instances[size_t(ii)];
        const auto& bed=canvas.m_bed;const auto& build=bed.build_volume();
        auto& list=plater.get_partplate_list();const int pi=list.get_curr_plate_index();
        const auto& plates=list.get_plate_list();
        if(pi<0 || size_t(pi)>=plates.size() || !plates[size_t(pi)]) {
            out["unavailable_reason"]="actual_current_plate_unavailable";return out;
        }
        const auto* plate=plates[size_t(pi)];
        out.update({{"bed_owner",hex(uint64_t(reinterpret_cast<uintptr_t>(&bed)))},
            {"plate_list",hex(list.id().id)},{"plate",hex(plate->id().id)},{"plate_index",pi},
            {"bed_valid",build.valid()},{"bed_type",unsigned(build.type())},
            {"bed_height",build.printable_height()},
            {"bed_position",{bed.get_position().x(),bed.get_position().y()}},
            {"bed_original_vertices",build.printable_area().size()},
            {"bed_shape_bounded",false},{"bed_xy",nlohmann::json::array()},
            {"bed_exclusions_empty",list.exclude_area_empty() && plate->exclude_area_empty()}});
        const auto exclusions=gpu_paint_i1_observe_bed_exclusions(list,*plate);
        out["bed_exclusion_descriptor"]={{"schema","actual_cached_bed_exclusion_descriptor_v1"},
            {"observed",exclusions.observed},{"counts_bounded",exclusions.counts_bounded},
            {"list_raw_points",exclusions.list_raw_points},{"plate_raw_points",exclusions.plate_raw_points},
            {"cached_derived_boxes",exclusions.cached_derived_boxes},
            {"cached_color_exclusion_enabled",exclusions.cached_color_exclusion_enabled}};
        // Those two empty getters are the already-frozen PartPlate.hpp I1
        // seams. Do not replace them with copying get_exclude_area().
        const auto& polygon=build.printable_area();
        if(polygon.size()>=3u && polygon.size()<=64u && std::isfinite(build.printable_height())) {
            bool finite=true;for(const auto& p:polygon)finite=finite && p.allFinite();
            if(finite) {
                for(const auto& p:polygon)out["bed_xy"].push_back({p.x(),p.y()});
                out["bed_shape_bounded"]=true;
            }
        }
        const auto& bounds=build.bounding_volume();
        if(bounds.defined && std::isfinite(bounds.min.z()) && std::isfinite(bounds.max.z()))
            out["bed_z_bounds"]={bounds.min.z(),bounds.max.z()};
        int mesh_idx=0;
        for(const auto* volume:object->volumes) {
            if(!volume || !volume->is_model_part())continue;
            const int index=mesh_idx++;
            const auto& source=volume->mesh();const auto current_mesh=volume->mesh_ptr();
            const auto& annotation=volume->surface_paint_annotation(annotation_target);
            nlohmann::json target={{"project",hex(plater.model().id().id)},
                {"object",hex(object->id().id)},{"volume",hex(volume->id().id)},
                {"instance",hex(instance->id().id)},{"instance_index",ii},
                {"context_mesh_idx",index},{"annotation_target",unsigned(annotation_target)},
                {"geometry_owner",hex(uint64_t(reinterpret_cast<uintptr_t>(&source)))},
                {"source_facets",hex(source.its.indices.size())},{"source_vertices",hex(source.its.vertices.size())},
                {"annotation_id",hex(annotation.id().id)},{"annotation_timestamp",hex(annotation.timestamp())},
                {"bbox_available",false}};
            // This is the CURRENT Model LT at this read, explicitly not the
            // queued frozen cursor LT or the accepted session metric.
            Transform3d current_lt=instance->get_transformation().get_matrix()*volume->get_matrix();
            if(canvas.m_canvas_type==GLCanvas3D::CanvasAssembleView) {
                current_lt=instance->get_assemble_transformation().get_matrix()*volume->get_matrix();
                current_lt.translate(volume->get_transformation().get_offset()*(GLVolume::explosion_ratio-1.0)+
                    instance->get_offset_to_assembly()*(GLVolume::explosion_ratio-1.0));
            }
            if(current_lt.matrix().allFinite()) {
                target["current_model_lt4x4_row_major"]=nlohmann::json::array();
                for(int r=0;r<4;++r)for(int c=0;c<4;++c)
                    target["current_model_lt4x4_row_major"].push_back(current_lt.matrix()(r,c));
            }
            const auto* resources=painter.gpu_paint_stroke_mesh(index);
            const bool same_owner=resources && current_mesh && resources->authority_mesh_identity &&
                current_mesh.get()==resources->authority_mesh_identity.get() &&
                !current_mesh.owner_before(resources->authority_mesh_identity) &&
                !resources->authority_mesh_identity.owner_before(current_mesh);
            if(resources && resources->initialized && same_owner && resources->cpu_mesh==&source &&
               resources->authority_mesh_identity.get()==&source && resources->authority_mesh_hash_valid &&
               resources->authority_mesh_hash_volume_id==volume->id().id &&
               resources->authority_mesh_hash_mesh_revision==resources->mesh_revision &&
               painter.m_paint_bvh && resources->cpu_chunk_tree &&
               resources->cpu_chunk_tree==painter.paint_chunk_tree(index) &&
               painter.m_paint_bvh->mesh_revision(index)==resources->mesh_revision &&
               !resources->cpu_chunk_tree->empty()) {
                const auto& box=resources->cpu_chunk_tree->mesh_bbox();
                if(box.defined && box.min.allFinite() && box.max.allFinite()) {
                    target.update({{"bbox_available",true},
                        {"bbox_authority","phase1_same_immutable_mesh_chunk_tree"},
                        {"bbox_tree",hex(uint64_t(reinterpret_cast<uintptr_t>(resources->cpu_chunk_tree)))},
                        {"bbox_mesh_revision",hex(resources->mesh_revision)},
                        {"bbox_mesh_hash",hex(resources->authority_mesh_hash)},
                        {"source_bbox_local",{box.min.x(),box.min.y(),box.min.z(),box.max.x(),box.max.y(),box.max.z()}}});
                }
            }
            out["targets"].push_back(std::move(target));
        }
        out["source_binding_available"]=!out["targets"].empty();return out;
    }


    static nlohmann::json accepted_height_input(const GLGizmoPainterBase& painter)
    {
        // Read the actual accepted execution input before MouseUp clears the
        // session. The affine-Z formula is the one used by StrokePipeline.cpp;
        // translation cancels and no raycast or lazy authority getter is called.
        const auto& accepted=painter.m_gpu_paint_stroke_session;
        if(accepted.active && accepted.working_operation==GpuPaintWorkingOperation::HeightRange &&
            !accepted.cpu_replay_samples.empty() && accepted.cpu_replay_samples.size()<=64u) {
            const auto& matrix=accepted.transform_metric.local_to_world_linear;
            nlohmann::json proof={{"schema","active_gpu_height_replay_v1"},{"active",accepted.active},
                {"stroke_id",accepted.stroke_id},{"mesh_idx",accepted.mesh_idx},
                {"mesh_revision",accepted.mesh_revision},{"domain_revision",accepted.domain_revision},
                {"base_commit_revision",accepted.base_commit_revision},
                {"replay_input_hash",accepted.replay_input_hash},
                {"replay_hash_valid",accepted.replay_input_hash==gpu_paint_stroke_input_hash(accepted.cpu_replay_samples)},
                {"metric_valid",accepted.transform_metric.valid},{"sample_count",accepted.cpu_replay_samples.size()},
                {"local_to_world_linear",nlohmann::json::array()},{"samples",nlohmann::json::array()}};
            for(int row=0;row<3;++row)for(int col=0;col<3;++col)
                proof["local_to_world_linear"].push_back(matrix(row,col));
            for(const auto& sample:accepted.cpu_replay_samples) {
                const double lower=matrix.row(2).dot(sample.p0.cast<double>());
                proof["samples"].push_back({{"cursor_type",unsigned(sample.cursor_type)},
                    {"p0",{sample.p0.x(),sample.p0.y(),sample.p0.z()}},{"height_mm",sample.radius},
                    {"target_state",sample.state_value},{"lower_affine_z",lower},
                    {"upper_affine_z",lower+double(sample.radius)}});
            }
            return proof;
        }
        return nullptr;
    }

    static nlohmann::json input_owner(const GLGizmoPainterBase& painter)
    {
        const auto input=painter.gpu_paint_input_activity();
        const auto& queue=painter.m_gpu_paint_queue;
        return {{"object_id",painter.m_old_mo_id.id},
            {"callback_generation",painter.m_gpu_paint_callback_generation},
            {"stroke_id",painter.m_paint_stroke_id},
            {"active_stroke_id",painter.m_gpu_paint_stroke_session.active?
                painter.m_gpu_paint_stroke_session.stroke_id:0u},
            {"capturing_buttons",input.capturing_buttons},
            {"capturing_id",queue.capturing},{"executing_id",queue.executing},
            {"pending_count",queue.pending.size()}};
    }

    static nlohmann::json observe_activity(const GLGizmoPainterBase& painter)
    {
        gpu_paint_test_require(enable_test && wxIsMainThread(),"test observation requires GUI test thread");
        const auto a=painter.gpu_paint_input_activity();
        const auto& queue=painter.m_gpu_paint_queue;
        nlohmann::json out=input_owner(painter);
        out.update({{"can_begin",a.can_begin()},{"busy",a.busy()},
            {"queue_pending",a.queue_pending},{"stroke_active",a.stroke_active},
            {"finalizing",a.finalizing},{"history_pending",a.history_pending},
            {"conversion_pending",a.conversion_pending},{"closing",a.closing},{"failed",a.failed},
            {"authority_pending_count",queue.authority_pending_count()},
            {"finalization_stroke_id",painter.m_gpu_paint_finalization_stroke_id},
            {"brush_history_preparing",bool(painter.m_gpu_paint_brush_history)},
            {"cursor_height",painter.m_cursor_height},{"cursor_radius",painter.m_cursor_radius},
            {"overhang_only",painter.m_paint_on_overhangs_only},
            {"overhang_angle",painter.m_highlight_by_angle_threshold_deg},
            {"cursor_type",unsigned(painter.m_cursor_type)}});
        out.update(fill_parameters(painter));
        const auto accepted=accepted_height_input(painter);
        if(!accepted.is_null())out["accepted_height_input"]=accepted;
        const auto& profile=painter.m_stroke_profile;
        out["last_stroke"]={{"stroke_id",profile.stroke_id},{"gpu_supported_scope",profile.gpu_supported_scope},
            {"support_reason",gpu_paint_stroke_support_reason_name(profile.gpu_supported_scope_reason)},
            {"commit_route",gpu_paint_commit_route_name(profile.gpu_commit_route)},
            {"gpu_samples",profile.gpu_stroke_sample_count},{"fallback_count",profile.gpu_fallback_count},
            {"preview_fallback",gpu_paint_preview_fallback_reason_name(profile.gpu_last_fallback_reason)}};
        // These getters return cached scalar identities; they never prepare or
        // project a Page. Work scales with model parts, not painted nodes/bits.
        out["meshes"]=nlohmann::json::array();
        for(size_t i=0;i<painter.m_gpu_paint_stroke_resources.size();++i) {
            const auto& stroke=painter.m_gpu_paint_stroke_resources[i];
            nlohmann::json mesh={{"index",i},{"volume_id",stroke.authority_mesh_hash_volume_id},
                {"source_facets",stroke.source_facet_count},{"mesh_revision",stroke.mesh_revision},
                {"domain_revision",stroke.domain_revision},{"residency_semantic_valid",false}};
            const auto* render=painter.m_gpu_paint_resources?painter.m_gpu_paint_resources->mesh(int(i)):nullptr;
            if(render) {
                mesh["last_render_used_gpu"]=render->last_render_used_gpu;
                mesh["last_render_provisional"]=render->last_render_provisional;
                mesh["lookup_fault_latched"]=render->hierarchy_lookup_fault_latched;
                mesh["index_worker_pending"]=render->paged_store_residency && render->paged_store_residency->preparation_pending();
                if(render->paged_store_residency) {
                    const auto& id=render->paged_store_residency->semantic_identity();
                    mesh["residency_semantic_valid"]=id.valid();
                    mesh["residency_semantic"]={{"version",id.version},{"roots",id.root_count},
                        {"default_state",id.default_state},{"visible_hash",id.visible_hash},
                        {"structure_hash",id.structure_hash},{"nodes",id.logical_node_count},
                        {"revision",gpu_paint_test_revision(render->paged_store_residency->revision())}};
                }
            }
            out["meshes"].push_back(std::move(mesh));
        }
        return out;
    }

    static bool busy_cursor_active(const GLCanvas3D& canvas)
    {
        return canvas.m_busy_cursor_active;
    }

    static nlohmann::json observe(const GLGizmoPainterBase& painter,
        SurfacePaintAnnotationTarget annotation_target,const Model& model)
    {
        gpu_paint_test_require(enable_test && wxIsMainThread(),"test observation requires GUI test thread");
        const auto a=painter.gpu_paint_input_activity();
        nlohmann::json out={{"can_begin",a.can_begin()},{"busy",a.busy()},
            {"capturing_buttons",a.capturing_buttons},{"queue_pending",a.queue_pending},
            {"stroke_active",a.stroke_active},{"finalizing",a.finalizing},
            {"history_pending",a.history_pending},{"conversion_pending",a.conversion_pending},
            {"closing",a.closing},{"failed",a.failed},
            {"cursor_height",painter.m_cursor_height},{"cursor_radius",painter.m_cursor_radius},
            {"overhang_only",painter.m_paint_on_overhangs_only},
            {"overhang_angle",painter.m_highlight_by_angle_threshold_deg},
            {"cursor_type",unsigned(painter.m_cursor_type)}};
        out.update(fill_parameters(painter));
        const auto accepted=accepted_height_input(painter);
        if(!accepted.is_null())out["accepted_height_input"]=accepted;
        const auto progress=painter.gpu_paint_conversion_progress();
        out["conversion"]={{"active",progress.active},{"entering",progress.entering},
            {"completed",progress.completed_units},{"total",progress.total_units},
            {"phase",progress.phase?progress.phase:""}};
        out["conversion"]["workers"] = nlohmann::json::array();
        for (const auto& task : painter.m_gpu_paint_entry_imports) if (task)
            out["conversion"]["workers"].push_back({{"legacy",task->is_legacy_conversion()},
                {"validating",task->validating_conversion()},{"cpu_recovery",task->is_cpu_recovery()},
                {"completed",task->completed_roots()},{"total",task->total_roots()},
                {"nodes",task->processed_nodes()}});
        out["conversion"]["worker_pending"] = GpuPaintAuthorityEntryImport::worker_pending();
        const auto& profile=painter.m_stroke_profile;
        out["last_stroke"]={{"stroke_id",profile.stroke_id},{"gpu_supported_scope",profile.gpu_supported_scope},
            {"support_reason",gpu_paint_stroke_support_reason_name(profile.gpu_supported_scope_reason)},
            {"commit_route",gpu_paint_commit_route_name(profile.gpu_commit_route)},
            {"gpu_samples",profile.gpu_stroke_sample_count},
            {"fallback_count",profile.gpu_fallback_count},
            {"preview_fallback",gpu_paint_preview_fallback_reason_name(profile.gpu_last_fallback_reason)}};
        out["selectors"]=nlohmann::json::array();
        for(const auto& selector:painter.m_triangle_selectors) {
            if(!selector)continue;
            const auto& s=selector->render_data_stats();
            out["selectors"].push_back({{"route",s.last_route?s.last_route:""},
                {"render_path",s.last_render_path_state?s.last_render_path_state:""},
                {"stroke",s.last_route_stroke_id},{"paint_changed",s.last_route_paint_changed},
                {"cpu_sync_pending",s.last_route_fallback_sync_pending}});
            out["selectors"].back().update({
                {"source_geometry_deferred",selector->source_geometry_deferred()},
                {"paint_state_deferred",selector->has_deferred_state()},
                {"fill_host_bytes",selector->gpu_fill_retained_host_bytes()},
                {"fill_content_revision",selector->fill_region_revision()}});

        }
        out["meshes"]=nlohmann::json::array();
        for(size_t i=0;i<painter.m_gpu_paint_stroke_resources.size();++i) {
            const auto& stroke=painter.m_gpu_paint_stroke_resources[i];
            const ModelVolume* model_volume=nullptr;
            for(const auto* object:model.objects)for(const auto* volume:object->volumes)
                if(volume->is_model_part() && volume->id().id==stroke.authority_mesh_hash_volume_id)
                    model_volume=volume;
            const auto current_mesh=model_volume?model_volume->mesh_ptr():std::shared_ptr<const TriangleMesh>{};
            const bool mesh_owner_matches_model=current_mesh && stroke.authority_mesh_identity &&
                current_mesh.get()==stroke.authority_mesh_identity.get() &&
                !current_mesh.owner_before(stroke.authority_mesh_identity) &&
                !stroke.authority_mesh_identity.owner_before(current_mesh);
            const auto* mirror=painter.m_cpu_facet_state_mirror?
                painter.m_cpu_facet_state_mirror->mesh(int(i)):nullptr;
            nlohmann::json mesh={{"index",i},{"volume_id",stroke.authority_mesh_hash_volume_id},
                {"source_facets",stroke.source_facet_count},{"initialized",stroke.initialized},
                {"mesh_hash_valid",stroke.authority_mesh_hash_valid},{"mesh_hash",stroke.authority_mesh_hash},
                {"annotation_target",surface_paint_annotation_target_name(annotation_target)},
                {"model_annotation_timestamp",stroke.model_annotation_timestamp},
                {"mesh_owner_matches_model",mesh_owner_matches_model},
                {"dispatch_count",stroke.dispatch_count},{"page_native",stroke.page_native_resources},
                {"residency_semantic_valid",false}};
            if(mirror)mesh["committed_revision"]=mirror->commit_revision;
            if(stroke.sparse_hierarchy_store.initialized) {
                const auto identity=stroke.sparse_hierarchy_store.store.identity();
                mesh["structural_store"]={{"visible_hash",identity.visible_hash},
                    {"structure_hash",identity.structure_hash},{"nodes",identity.explicit_node_count},
                    {"revision",gpu_paint_test_revision(stroke.sparse_hierarchy_store.store.revision())}};
            }
            const auto* render=painter.m_gpu_paint_resources?painter.m_gpu_paint_resources->mesh(int(i)):nullptr;
            if(render) {
                mesh["last_render_used_gpu"]=render->last_render_used_gpu;
                mesh["last_render_provisional"]=render->last_render_provisional;
                mesh["last_render_compact"]=render->last_render_compact_display;
                mesh["lookup_fault_latched"]=render->hierarchy_lookup_fault_latched;
                mesh["index_worker_pending"]=render->paged_store_residency && render->paged_store_residency->preparation_pending();
                if(render->paged_store_residency) {
                    const auto& id=render->paged_store_residency->semantic_identity();
                    mesh["residency_semantic_valid"]=id.valid();
                    mesh["residency_semantic"]={{"version",id.version},{"roots",id.root_count},
                        {"default_state",id.default_state},{"visible_hash",id.visible_hash},
                        {"structure_hash",id.structure_hash},{"nodes",id.logical_node_count},
                        {"revision",gpu_paint_test_revision(render->paged_store_residency->revision())}};
                }
                // Before the first stroke there is intentionally no Page/Store
                // owner. Witness the actual committed source-root mirror instead
                // of calling a lazy owner getter or bootstrapping a Page. This
                // tiny-fixture-only digest uses the same PageSemantic V2 encoding
                // as subsequent committed GPU values, so unchanged paint cannot
                // appear different merely because its representation changed.
                const bool initial_default=stroke.initialized && stroke.page_native_resources &&
                    stroke.authority_mesh_hash_valid && mesh_owner_matches_model &&
                    stroke.authority_mesh_hash_mesh_revision==stroke.mesh_revision &&
                    !stroke.sparse_hierarchy_store.initialized && !render->paged_store_residency &&
                    !render->page_authority_residency_pending && !render->page_frame_snapshot.valid &&
                    render->initialized && stroke.render_mesh_resources==render &&
                    stroke.mesh_revision==render->mesh_revision && stroke.domain_revision==render->domain_revision &&
                    stroke.source_facet_count==render->source_facet_count &&
                    stroke.source_facet_count>0u && stroke.source_facet_count<=4096u &&
                    // Fresh selectors synchronize their initial image once
                    // (mirror revision 0 -> 1). Later empty values require a
                    // real Page identity; they cannot reuse this first-entry proof.
                    mirror && mirror->commit_revision==1u && stroke.dispatch_count==0u &&
                    !mirror->selector_state_deferred && !mirror->has_mixed_state &&
                    mirror->source_facet_states.size()==stroke.source_facet_count &&
                    std::all_of(mirror->source_facet_states.begin(),mirror->source_facet_states.end(),
                        [](uint32_t value){return value==uint32_t(SurfacePaintState::Unpainted);});
                if(initial_default) {
                    GpuPaintPageSemanticChunkTreeBuilder builder;
                    const auto tree=builder.begin_default(uint32_t(stroke.source_facet_count),
                        uint32_t(SurfacePaintState::Unpainted))?builder.finish():nullptr;
                    if(tree && tree->valid())mesh["initial_default_semantic"]={
                        {"schema","committed_source_mirror_page_semantic_v2"},
                        {"version",tree->identity.version},{"roots",tree->identity.root_count},
                        {"default_state",tree->identity.default_state},{"visible_hash",tree->identity.visible_hash},
                        {"structure_hash",tree->identity.structure_hash},{"nodes",tree->identity.logical_node_count},
                        {"mirror_roots",mirror->source_facet_states.size()},
                        {"mirror_commit_revision",mirror->commit_revision}};
                }
            }
            out["meshes"].push_back(std::move(mesh));
        }
        return out;
    }
};

static GLCanvas3D* gpu_paint_test_canvas()
{
    gpu_paint_test_require(enable_test && wxIsMainThread(),"gpu_paint_test requires explicit GUI test mode");
    auto* plater=wxGetApp().plater();
    gpu_paint_test_require(plater && plater->is_view3D_shown(),"primary View3D must be shown");
    auto* canvas=plater->get_view3D_canvas3D();
    gpu_paint_test_require(canvas && canvas->is_initialized() && canvas->is_rendering_enabled() &&
        canvas->get_canvas_type()==GLCanvas3D::ECanvasType::CanvasView3D && canvas->get_wxglcanvas(),
        "initialized primary View3D canvas required");
    return canvas;
}

static const char* gpu_paint_test_painter_kind(GLGizmosManager::EType type)
{
    switch(type) {
    case GLGizmosManager::MmuSegmentation:return "paint";
    case GLGizmosManager::Seam:return "seam";
    case GLGizmosManager::FdmSupports:return "support";
    case GLGizmosManager::FuzzySkin:return "fuzzy";
    default:return "none";
    }
}

// Read-only metadata; input isolation is armed by an explicit action below.
static nlohmann::json gpu_paint_test_input_state(GLCanvas3D& canvas)
{
    nlohmann::json out={{"isolated",gpu_paint_test_mouse_event_id!=wxID_NONE},
        {"canvas_is_mouse_dragging",canvas.is_mouse_dragging()},
        {"canvas_has_focus",wxWindow::FindFocus()==canvas.get_wxglcanvas()},
        {"canvas_has_capture",canvas.get_wxglcanvas()->HasCapture()}};
    if(ImGui::GetCurrentContext()) {
        const auto& io=ImGui::GetIO();
        out["imgui_frame"]=ImGui::GetFrameCount();
        out["mouse_pos"]={{"x",io.MousePos.x},{"y",io.MousePos.y}};
        out["mouse_down_0"]=io.MouseDown[0];
        out["mouse_clicked_0"]=io.MouseClicked[0];
        out["mouse_released_0"]=io.MouseReleased[0];
        out["mouse_down_duration_0"]=io.MouseDownDuration[0];
        out["want_capture_mouse"]=io.WantCaptureMouse;
    }
    return out;
}

// Deliberately separate from full state: no annotation data, tokens or Registry
// queries may run between MouseUp and the input-ready timing fence.
static nlohmann::json gpu_paint_test_activity(GLCanvas3D& canvas)
{
    gpu_paint_test_require(enable_test && wxIsMainThread(),"activity requires GUI test thread");
    auto* plater=wxGetApp().plater();
    const auto& manager=canvas.get_gizmos_manager();
    const auto current=manager.get_current_type();
    const auto* painter=dynamic_cast<const GLGizmoPainterBase*>(manager.get_current());
    const bool painter_on=painter && painter->get_state()==GLGizmoBase::On;
    const auto annotation_target=current==GLGizmosManager::Seam?SurfacePaintAnnotationTarget::Seam:
        current==GLGizmosManager::FdmSupports?SurfacePaintAnnotationTarget::FdmSupports:
        current==GLGizmosManager::FuzzySkin?SurfacePaintAnnotationTarget::FuzzySkin:
        SurfacePaintAnnotationTarget::MmuSegmentation;
    const auto client=canvas.get_wxglcanvas()->GetClientSize();
    const auto size=canvas.get_canvas_size();
    nlohmann::json out={{"schema","gpu_paint_input_activity_v1"},{"clock","steady_clock_us"},
        {"native_pid",uint64_t(wxGetProcessId())},{"project_id",plater->model().id().id},
        {"test_mode",enable_test},{"painter_on",painter_on},{"painter_kind",gpu_paint_test_painter_kind(current)},
        {"painter_annotation_target",surface_paint_annotation_target_name(annotation_target)},
        {"canvas",{{"client_width",client.x},{"client_height",client.y},
            {"render_width",size.get_width()},{"render_height",size.get_height()},{"scale",size.get_scale_factor()},
            {"busy_cursor_active",GpuPaintReadOnlyAccess::busy_cursor_active(canvas)},
            {"busy_cursor_requested",manager.wants_busy_cursor()}}},
        {"scene",{{"frame_serial",canvas.gpu_paint_scene_frame_serial()},
            {"present_count",canvas.gpu_paint_scene_present_count()},
            {"presented_frame_serial",canvas.gpu_paint_scene_presented_frame_serial()}}}};
    if(painter)out["painter"]=GpuPaintReadOnlyAccess::observe_activity(*painter);
    out["notifications"]=plater->get_notification_manager()->get_all_notification();
    out["ui"]={{"frame",gpu_paint_test_ui_frame},{"rects",nlohmann::json::object()},
        {"input",gpu_paint_test_input_state(canvas)}};
    if(painter_on)for(const auto& item:gpu_paint_test_ui_rects) {
        const auto& r=item.second;
        out["ui"]["rects"][item.first]={{"left",r.left},{"top",r.top},{"right",r.right},{"bottom",r.bottom},
            {"enabled",r.enabled},{"selected",r.selected},{"hovered",r.hovered},{"visible",r.visible},
            {"active",r.active},{"activated",r.activated},{"deactivated",r.deactivated},{"clicked",r.clicked}};
    }
    out["observed_us"]=PaintProfiling::timestamp_us();
    return out;
}

static nlohmann::json gpu_paint_test_state(GLCanvas3D& canvas,bool i1_metadata=false)
{
    auto* plater=wxGetApp().plater();auto& manager=canvas.get_gizmos_manager();
    const auto current=manager.get_current_type();
    auto* current_gizmo=manager.get_current();
    const std::string painter_kind=gpu_paint_test_painter_kind(current);
    auto* active_painter=dynamic_cast<GLGizmoPainterBase*>(current_gizmo);
    const bool painter_on=active_painter && current_gizmo->get_state()==GLGizmoBase::On;
    const auto annotation_target=current==GLGizmosManager::Seam?SurfacePaintAnnotationTarget::Seam:
        current==GLGizmosManager::FdmSupports?SurfacePaintAnnotationTarget::FdmSupports:
        current==GLGizmosManager::FuzzySkin?SurfacePaintAnnotationTarget::FuzzySkin:
        SurfacePaintAnnotationTarget::MmuSegmentation;
    const auto client=canvas.get_wxglcanvas()->GetClientSize();const auto size=canvas.get_canvas_size();
    nlohmann::json out={{"schema_version",1},{"native_pid",uint64_t(wxGetProcessId())},
        {"test_mode",enable_test},{"gizmo_type",unsigned(current)},
        {"gizmo_name",current_gizmo?current_gizmo->get_name(false):"none"},
        {"gizmo_on",current_gizmo && current_gizmo->get_state()==GLGizmoBase::On},
        {"paint_on",current==GLGizmosManager::MmuSegmentation && current_gizmo && current_gizmo->get_state()==GLGizmoBase::On},
        {"painter_kind",painter_kind},{"painter_on",painter_on},
        {"painter_annotation_target",surface_paint_annotation_target_name(annotation_target)},
        {"cut_on",current==GLGizmosManager::Cut && current_gizmo && current_gizmo->get_state()==GLGizmoBase::On},
        {"acceleration_enabled",gpu_paint_acceleration_enabled()},
        {"scene_acceleration_enabled",gpu_paint_scene_acceleration_enabled(plater->model().id().id)},
        {"master_gate_reason",gpu_paint_acceleration_enabled()?"enabled_capability_not_evaluated":"disabled_by_master_switch"},
        {"can_undo",plater->can_undo()},{"can_redo",plater->can_redo()},
        {"snapshot_time",plater->get_active_snapshot_time()},
        {"project_id",plater->model().id().id},{"object_count",plater->model().objects.size()},
        {"selection_empty",canvas.get_selection().is_empty()},
        {"canvas",{{"client_width",client.x},{"client_height",client.y},
            {"render_width",size.get_width()},{"render_height",size.get_height()},{"scale",size.get_scale_factor()}}}};
    // Test mode observes only bounded metadata; no history or annotation is copied.
    const auto& history=plater->undo_redo_stack_main();
    const auto& snapshots=history.snapshots();
    constexpr size_t history_tail_limit=8u;
    const size_t history_begin=snapshots.size()>history_tail_limit?snapshots.size()-history_tail_limit:0u;
    out["application_history"]={{"schema","main_stack_snapshot_metadata_v1"},{"stack_kind","main"},
        {"stack_identity",uint64_t(reinterpret_cast<uintptr_t>(&history))},
        {"active_snapshot_time",history.active_snapshot_time()},{"snapshot_count",snapshots.size()},
        {"tail_begin_index",history_begin},{"tail_limit",history_tail_limit},{"snapshots",nlohmann::json::array()}};
    for(size_t i=history_begin;i<snapshots.size();++i) {
        const auto& item=snapshots[i];const bool topmost=item.is_topmost();
        out["application_history"]["snapshots"].push_back({{"index",i},{"timestamp",item.timestamp},
            {"snapshot_type",unsigned(item.snapshot_data.snapshot_type)},{"model_id",item.model_id},
            {"is_topmost",topmost},{"topmost_captured",topmost && item.is_topmost_captured()}});
    }
    if(i1_metadata) {
        // The live painter uses the gizmo stack. Preserve the existing main
        // metadata separately rather than relabelling it as the active stack.
        const auto& active=plater->undo_redo_stack_active();const auto& items=active.snapshots();
        constexpr size_t active_tail_limit=8u;
        const size_t begin=items.size()>active_tail_limit?items.size()-active_tail_limit:0u;
        out["actual_active_history"]={{"schema","active_stack_snapshot_metadata_v1"},
            {"stack_kind",&active==&history?"main":"gizmo"},
            {"stack_identity",gpu_paint_test_hex(uint64_t(reinterpret_cast<uintptr_t>(&active)))},
            {"active_snapshot_time",active.active_snapshot_time()},{"snapshot_count",items.size()},
            {"tail_begin_index",begin},{"tail_limit",active_tail_limit},{"snapshots",nlohmann::json::array()}};
        for(size_t i=begin;i<items.size();++i) {
            const auto& item=items[i];const bool topmost=item.is_topmost();
            out["actual_active_history"]["snapshots"].push_back({{"index",i},{"timestamp",item.timestamp},
                {"snapshot_type",unsigned(item.snapshot_data.snapshot_type)},{"model_id",item.model_id},
                {"is_topmost",topmost},{"topmost_captured",topmost && item.is_topmost_captured()}});
        }
        if(painter_on)out["i1_pre_down_metadata"]=GpuPaintReadOnlyAccess::pre_down_metadata(
            *active_painter,canvas,*plater,annotation_target);
        else out["i1_pre_down_metadata"]={{"schema","i1_pre_down_cached_metadata_v1"},
            {"source_binding_available",false},{"unavailable_reason","no_active_painter"},{"I1_verified",false}};
    }
    const auto& toolbar=canvas.getToolBar();
    out["toolbar"]={{"enabled",toolbar.is_enabled()}};
    const auto record_toolbar=[&](const char* label,GLGizmosManager::EType type) {
        const auto* gizmo=manager.get_gizmo(type);
        const std::string name=gizmo?gizmo->get_name(false):std::string();
        const bool available=gizmo && toolbar.get_item_id(name)>=0;
        out["toolbar"][std::string(label)+"_available"]=available;
        out["toolbar"][std::string(label)+"_visible"]=available && toolbar.is_item_visible(name);
        out["toolbar"][std::string(label)+"_enabled"]=available && !toolbar.is_item_disabled(name);
    };
    record_toolbar("paint",GLGizmosManager::MmuSegmentation);
    record_toolbar("cut",GLGizmosManager::Cut);
    record_toolbar("seam",GLGizmosManager::Seam);
    record_toolbar("support",GLGizmosManager::FdmSupports);
    record_toolbar("fuzzy",GLGizmosManager::FuzzySkin);
    auto* painter=dynamic_cast<GLGizmoPainterBase*>(manager.get_gizmo(GLGizmosManager::MmuSegmentation));
    // Keep the existing MMU observation while no paint gizmo is active; during
    // non-MMU paint observe that actual painter, never the unrelated MMU owner.
    if(active_painter)out["painter"]=GpuPaintReadOnlyAccess::observe(*active_painter,annotation_target,plater->model());
    else if(painter)out["painter"]=GpuPaintReadOnlyAccess::observe(*painter,annotation_target,plater->model());
    out["volumes"]=nlohmann::json::array();
    const auto& registry=gpu_paint_authority_project_registry(annotation_target);
    for(const auto* object:plater->model().objects)for(const auto* volume:object->volumes) {
        if(!volume->is_model_part())continue;
        const auto& annotation=volume->mmu_segmentation_facets.get_data();
        uint64_t token=0u;const bool valid=gpu_paint_authority_annotation_token(annotation,token);
        const bool mmu_target=annotation_target==SurfacePaintAnnotationTarget::MmuSegmentation;
        uint64_t target_token=mmu_target?token:0u;
        const bool target_token_valid=mmu_target?valid:gpu_paint_authority_annotation_token(
            volume->surface_paint_annotation(annotation_target).get_data(),target_token);
        // Reuse only this response's MMU scans; each response reads current data.
        const uint64_t annotation_hash=gpu_paint_test_annotation_hash(annotation);
        nlohmann::json row={{"object_id",object->id().id},{"volume_id",volume->id().id},
            {"source_facets",volume->mesh().facets_count()},{"annotation_token_valid",valid},
            {"annotation_token",token},{"annotation_empty",volume->mmu_segmentation_facets.empty()},
            {"annotation_hash_schema","fnv1a64_triangle_splitting_data_v1_le"},
            {"annotation_hash",annotation_hash},
            {"annotation_mapping_count",annotation.triangles_to_split.size()},
            {"annotation_bitstream_bits",annotation.bitstream.size()},
            {"annotation_used_state_bits",annotation.used_states.size()}};
        row["registry_annotation_target"]=surface_paint_annotation_target_name(annotation_target);
        row["registry_annotation_token"]=target_token;
        row["registry_annotation_token_valid"]=target_token_valid;
        row["paint_annotations"]=nlohmann::json::object();
        const auto record_annotation=[&](const char* kind,const auto& facets) {
            const auto& value=facets.get_data();
            const uint64_t value_hash=&value==&annotation?annotation_hash:gpu_paint_test_annotation_hash(value);
            row["paint_annotations"][kind]={{"annotation_hash_schema","fnv1a64_triangle_splitting_data_v1_le"},
                {"annotation_hash",value_hash},
                {"annotation_object_id",facets.id().id},
                {"annotation_timestamp",facets.timestamp()},
                {"annotation_empty",facets.empty()},{"annotation_mapping_count",value.triangles_to_split.size()},
                {"annotation_bitstream_bits",value.bitstream.size()},{"annotation_used_state_bits",value.used_states.size()}};
        };
        record_annotation("paint",volume->mmu_segmentation_facets);
        record_annotation("seam",volume->seam_facets);
        record_annotation("support",volume->supported_facets);
        record_annotation("fuzzy",volume->fuzzy_skin_facets);
        // observe_volume reads the durable record and never projects its Page.
        // Its Store hash can lag an unpublished native Page; it is explicitly
        // named registry_record rather than presented as a current paint hash.
        if(painter)for(const auto& mesh:out["painter"]["meshes"]) {
            if(mesh.at("volume_id").get<uint64_t>()!=volume->id().id || !mesh.at("mesh_hash_valid").get<bool>())continue;
            GpuPaintAuthorityModelVolumeKey key;key.project_identity=plater->model().id().id;
            key.object_id=object->id().id;key.volume_id=volume->id().id;key.mesh_hash=mesh.at("mesh_hash").get<uint64_t>();
            key.annotation_target=annotation_target;
            GpuPaintAuthorityProjectObservation observation;GpuPaintAuthorityProjectReport report;
            const auto status=registry.observe_volume(key,target_token,false,observation,report);
            row["registry_record_status"]=unsigned(status);
            if(status==GpuPaintAuthorityProjectStatus::Ready) {
                const auto& id=observation.authority.store_identity;
                row["registry_record"]={{"annotation_target",surface_paint_annotation_target_name(annotation_target)},
                    {"visible_hash",id.visible_hash},{"structure_hash",id.structure_hash},
                    {"nodes",id.explicit_node_count},{"revision",gpu_paint_test_revision(observation.authority.store_revision)}};
            }
            break;
        }
        out["volumes"].push_back(std::move(row));
    }
    out["scene"]={{"frame_serial",canvas.gpu_paint_scene_frame_serial()},
        {"present_count",canvas.gpu_paint_scene_present_count()},
        {"presented_frame_serial",canvas.gpu_paint_scene_presented_frame_serial()}};
    const auto& observed_camera=plater->get_camera();
    out["camera"]={{"view",nlohmann::json::array()},{"projection",nlohmann::json::array()},
        {"viewport",observed_camera.get_viewport()}};
    for(int row=0;row<4;++row)for(int col=0;col<4;++col) {
        out["camera"]["view"].push_back(observed_camera.get_view_matrix().matrix()(row,col));
        out["camera"]["projection"].push_back(observed_camera.get_projection_matrix().matrix()(row,col));
    }
    const auto host=surface_paint_host_memory().stats();
    out["host_memory"]={{"used_bytes",host.used_bytes},{"peak_bytes",host.peak_bytes},
        {"limit_bytes",host.limit_bytes},{"rejected_bytes",host.rejected_bytes},{"by_kind",host.by_kind}};
    out["scene_volumes"]=nlohmann::json::array();
    for(const auto* visible:canvas.get_volumes().volumes) {
        if(!visible || visible->is_wipe_tower || visible->is_modifier)continue;
        uint64_t legacy_indices=0u;
        for(const auto& model:visible->mmuseg_models)legacy_indices+=model.indices_count();
        out["scene_volumes"].push_back({{"object_index",visible->object_idx()},
            {"volume_index",visible->volume_idx()},{"instance_index",visible->instance_idx()},
            {"model_indices",visible->model.indices_count()},{"model_vertices",visible->model.vertices_count()},
            {"legacy_model_count",visible->mmuseg_models.size()},{"legacy_indices",legacy_indices}});
        const auto& model=plater->model();
        const int oi=visible->object_idx(),vi=visible->volume_idx(),ii=visible->instance_idx();
        if(oi>=0 && size_t(oi)<model.objects.size() && model.objects[oi]) {
            const auto* object=model.objects[oi];
            if(vi>=0 && size_t(vi)<object->volumes.size() && object->volumes[vi] &&
                object->volumes[vi]->is_model_part() && ii>=0 && size_t(ii)<object->instances.size() && object->instances[ii]) {
                const auto& volume=*object->volumes[vi];
                out["scene_volumes"].back()["n1_target"]={{"project",gpu_paint_test_hex(model.id().id)},
                    {"object",gpu_paint_test_hex(object->id().id)},{"volume",gpu_paint_test_hex(volume.id().id)},
                    {"geometry_id",gpu_paint_test_hex(visible->geometry_id.first)},{"instance",ii},
                    {"instance_id",gpu_paint_test_hex(object->instances[ii]->id().id)},{"annotation_target","mmu"}};
            }
        }
    }
    out["project_page_state"]=unsigned(gpu_paint_project_page_state(plater->model().id().id));
    size_t native_owners=0, inherited_baselines=0;
    for(const auto target:surface_paint_annotation_targets) {
        native_owners+=gpu_paint_authority_project_registry(target).authority_volume_count();
        for(const auto* object:plater->model().objects)for(const auto* volume:object->volumes)
            inherited_baselines+=volume->gpu_paint_legacy_baseline(target).data!=nullptr;
    }
    out["gpu_paint_native_owners"]=native_owners;
    out["gpu_paint_inherited_baselines"]=inherited_baselines;
    out["notifications"]=plater->get_notification_manager()->get_all_notification();
    out["ui"]={{"frame",gpu_paint_test_ui_frame},{"rects",nlohmann::json::object()},
        {"input",gpu_paint_test_input_state(canvas)}};
    if(painter_on)for(const auto& item:gpu_paint_test_ui_rects) {
        const auto& r=item.second;
        out["ui"]["rects"][item.first]={{"left",r.left},{"top",r.top},{"right",r.right},{"bottom",r.bottom},
            {"enabled",r.enabled},{"selected",r.selected},{"hovered",r.hovered},{"visible",r.visible},
            {"active",r.active},{"activated",r.activated},{"deactivated",r.deactivated},{"clicked",r.clicked}};
    }
    // Projection is pure arithmetic on the camera's last rendered matrices.
    // These eight corners help the driver choose an actual visible cube face.
    if(!canvas.get_selection().is_empty()) {
        const auto box=canvas.get_selection().get_bounding_box();const auto& camera=plater->get_camera();
        const auto& vp=camera.get_viewport();nlohmann::json corners=nlohmann::json::array();
        for(unsigned bits=0;bits<8u;++bits) {
            Eigen::Vector4d p((bits&1u)?box.max.x():box.min.x(),(bits&2u)?box.max.y():box.min.y(),
                (bits&4u)?box.max.z():box.min.z(),1.);
            p=camera.get_projection_matrix().matrix()*camera.get_view_matrix().matrix()*p;
            if(std::abs(p.w())>1e-12)corners.push_back({vp[0]+(p.x()/p.w()+1.)*vp[2]*.5,
                size.get_height()-(vp[1]+(p.y()/p.w()+1.)*vp[3]*.5)});
        }
        out["selection_projected_corners"]=std::move(corners);
    }
    return out;
}

static nlohmann::json gpu_paint_test_mouse(GLCanvas3D& canvas,const nlohmann::json& j,
    bool observe_dispatch=false)
{
    const auto kind=j.at("event").get<std::string>();wxEventType type=wxEVT_NULL;
    bool left=j.value("left",false),right=j.value("right",false),middle=j.value("middle",false);
    if(kind=="move" || kind=="drag")type=wxEVT_MOTION;
    else if(kind=="wheel")type=wxEVT_MOUSEWHEEL;
    else if(kind=="left_down"){type=wxEVT_LEFT_DOWN;left=true;}
    else if(kind=="left_up"){type=wxEVT_LEFT_UP;left=false;}
    else if(kind=="right_down"){type=wxEVT_RIGHT_DOWN;right=true;}
    else if(kind=="right_up"){type=wxEVT_RIGHT_UP;right=false;}
    else if(kind=="middle_down"){type=wxEVT_MIDDLE_DOWN;middle=true;}
    else if(kind=="middle_up"){type=wxEVT_MIDDLE_UP;middle=false;}
    else throw std::runtime_error("unsupported test mouse event");
    gpu_paint_test_require(kind!="drag" || left || right || middle,"drag needs an explicit held button");
    if(kind=="wheel") {
        for(const char* key:{"rotation","delta","x","y"})
            gpu_paint_test_require(j.contains(key)&&j.at(key).is_number_integer(),"wheel requires integer rotation/delta/client position");
        for(const char* key:{"control","alt","shift","owned"})
            gpu_paint_test_require(!j.contains(key)||j.at(key).is_boolean(),"wheel modifiers/ownership must be boolean");
        const int rotation=j.at("rotation").get<int>();
        gpu_paint_test_require((rotation==120||rotation==-120)&&j.at("delta").get<int>()==120,
            "wheel test requires one signed120/delta120 vertical notch");
        gpu_paint_test_require(!left&&!right&&!middle,"wheel test requires released mouse buttons");
    }
    const int x=j.at("x").get<int>(),y=j.at("y").get<int>();const auto size=canvas.get_wxglcanvas()->GetClientSize();
    gpu_paint_test_require(x>=0 && y>=0 && x<size.x && y<size.y,"test mouse position outside client canvas");
    wxMouseEvent event(type);event.SetPosition(wxPoint(x,y));event.SetEventObject(canvas.get_wxglcanvas());
    event.SetLeftDown(left);event.SetRightDown(right);event.SetMiddleDown(middle);
    event.SetShiftDown(j.value("shift",false));event.SetControlDown(j.value("control",false));event.SetAltDown(j.value("alt",false));
    if(kind=="wheel") {
        event.m_wheelRotation=j.at("rotation").get<int>();event.m_wheelDelta=j.at("delta").get<int>();
        event.m_wheelAxis=wxMOUSE_WHEEL_VERTICAL;
    }
    const bool owned=j.value("owned",true);
    // Complete the native focus/reset cycle before a later owned button press.
    if(owned && gpu_paint_test_mouse_event_id!=wxID_NONE && kind=="move" && !left && !right && !middle &&
       wxWindow::FindFocus()!=canvas.get_wxglcanvas())
        canvas.get_wxglcanvas()->SetFocus();
    // Unowned input is a negative control for the real wx routing regression.
    event.SetId(owned ? gpu_paint_test_mouse_event_id : canvas.get_wxglcanvas()->GetId());
    nlohmann::json dispatch;
    const auto* painter=dynamic_cast<const GLGizmoPainterBase*>(canvas.get_gizmos_manager().get_current());
    if(observe_dispatch) {
        dispatch={{"schema","native_wx_mouse_dispatch_v1"},{"clock","steady_clock_us"},
            {"native_pid",uint64_t(wxGetProcessId())},{"request_id",j.at("request_id")},{"event",kind},
            {"project_id",wxGetApp().plater()->model().id().id},
            {"painter_kind",gpu_paint_test_painter_kind(canvas.get_gizmos_manager().get_current_type())},
            {"input_owner_before",painter?GpuPaintReadOnlyAccess::input_owner(*painter):nlohmann::json(nullptr)}};
        if(kind=="wheel")dispatch.update({{"x",event.GetX()},{"y",event.GetY()},
            {"rotation",event.GetWheelRotation()},{"delta",event.GetWheelDelta()},
            {"wheel_axis",event.GetWheelAxis()==wxMOUSE_WHEEL_VERTICAL?"vertical":"horizontal"},
            {"control",event.ControlDown()},{"alt",event.AltDown()},{"shift",event.ShiftDown()},
            {"owned",owned},{"owned_event",gpu_paint_test_mouse_event_id!=wxID_NONE&&event.GetId()==gpu_paint_test_mouse_event_id},
            {"fill_parameters_before",painter?GpuPaintReadOnlyAccess::fill_parameters(*painter):nlohmann::json(nullptr)}});
    }
    uint64_t dispatch_started_us=0u,dispatch_finished_us=0u;
    if(observe_dispatch)dispatch_started_us = PaintProfiling::timestamp_us();
    canvas.get_wxglcanvas()->GetEventHandler()->ProcessEvent(event);
    if(observe_dispatch)dispatch_finished_us = PaintProfiling::timestamp_us();
    if(observe_dispatch) {
        // An action may change the active gizmo. Never retain its old pointer.
        painter=dynamic_cast<const GLGizmoPainterBase*>(canvas.get_gizmos_manager().get_current());
        dispatch["started_us"]=dispatch_started_us;dispatch["finished_us"]=dispatch_finished_us;
        dispatch["input_owner_after"]=painter?GpuPaintReadOnlyAccess::input_owner(*painter):nlohmann::json(nullptr);
        if(kind=="wheel")dispatch["fill_parameters_after"]=painter?GpuPaintReadOnlyAccess::fill_parameters(*painter):nlohmann::json(nullptr);
    }
    canvas.set_as_dirty();canvas.request_extra_frame();canvas.get_wxglcanvas()->Refresh(false);
    return dispatch;
}

// A test transport receipt around the existing synchronous production exporter.
// Public Save actions may reach this only after their normal deferred close.
static int gpu_paint_test_export_save(Plater& plater,const boost::filesystem::path& path,const std::string& request_id)
{
    gpu_paint_test_require(path.is_absolute() && !boost::filesystem::exists(path),"save requires a new absolute test artifact path");
    PaintProfiling::log_info([&](auto& log){log<<"phase=gpu_paint_test_save result=started request_id="<<request_id;});
    const int result=plater.export_3mf(path,SaveStrategy::Zip64|SaveStrategy::Silence);
    gpu_paint_test_require(result==0 && boost::filesystem::is_regular_file(path) && boost::filesystem::file_size(path)>1024u,
        "production Plater export has not produced the complete archive; pending is not success");
    PaintProfiling::log_info([&](auto& log){log<<"phase=gpu_paint_test_save result=complete request_id="<<request_id<<" save_result="<<result;});
    return result;
}

// Supply only the user's file-dialog decision. The actual menu entry owns
// paint completion, publication, export and dirty-state updates.
struct GpuPaintTestProjectSaveDialog final : wxModalDialogHook {
    wxString path;
    bool cancel = false;
    unsigned file_dialogs = 0;
    int recovery_choice = wxID_NONE;
    unsigned recovery_dialogs = 0;
    bool restore_dialog_ban = false;
    std::vector<std::string> unexpected_dialogs;

    void restore_dialog_policy()
    {
        if (restore_dialog_ban) Test::Visitor().call_cmd("ban_dialog", "");
        restore_dialog_ban = false;
    }

    ~GpuPaintTestProjectSaveDialog() override { restore_dialog_policy(); }

    int Enter(wxDialog* dialog) override
    {
        if (recovery_choice != wxID_NONE && dialog->GetName() == "gpu_paint_save_recovery") {
            ++recovery_dialogs;
            restore_dialog_policy();
            return recovery_choice;
        }
        if (auto* file = dynamic_cast<wxFileDialog*>(dialog)) {
            ++file_dialogs;
            file->SetPath(path);
            return cancel ? wxID_CANCEL : wxID_OK;
        }
        unexpected_dialogs.push_back(into_u8(dialog->GetTitle()));
        return wxID_CANCEL;
    }
};
static std::unique_ptr<GpuPaintTestProjectSaveDialog> gpu_paint_test_project_save_dialog;

static std::string gpu_paint_test_hex(uint64_t value)
{
    std::string result(16u, '0');
    for (size_t i = 0; i < 16u; ++i) { result[15u-i] = "0123456789abcdef"[value & 15u]; value >>= 4u; }
    return result;
}

static nlohmann::json gpu_paint_test_depth_metadata(const GpuPaintTestDepthReadback& s)
{
    return {{"depth_contract",{{"viewport",s.viewport},{"sample_buffers",s.sample_buffers},{"samples",s.samples},
        {"depth_bits",s.depth_bits},{"depth_range",s.depth_range},{"resolve",s.resolve}}},
        {"framebuffer",{{"draw_fbo",s.draw_fbo},{"read_fbo",s.read_fbo},{"complete",s.framebuffer_complete},
            {"prior_read_fbo",s.prior_read_fbo},{"actual_capture_read_fbo",s.actual_capture_read_fbo},
            {"actual_double_buffer",s.actual_double_buffer},{"actual_color_read_buffer",s.actual_color_read_buffer},
            {"attachment_type",s.attachment_type},{"attachment_name",s.attachment_name},{"depth_format",s.depth_format},
            {"depth_width",s.depth_width},{"depth_height",s.depth_height}}},
        {"depth_state",{{"test",s.depth_test},{"write_mask",s.depth_write},{"function",s.depth_func},
            {"range",s.depth_range},{"clear_depth",s.clear_depth},{"polygon_offset_fill",s.polygon_offset},
            {"polygon_offset_factor",s.offset_factor},{"polygon_offset_units",s.offset_units},
            {"scissor",s.scissor},{"scissor_box",s.scissor_box}}},
        {"prior_gl_error",s.prior_error},{"readback_gl_error",s.read_error}};
}

static nlohmann::json gpu_paint_test_depth_snapshot(GLCanvas3D& canvas, const nlohmann::json& request,
    const std::string& rgba_path, const std::string& depth_path, const std::string& model_depth_path)
{
    const auto size=canvas.get_canvas_size(); const int width=size.get_width(),height=size.get_height();
    nlohmann::json result={{"schema","actual_gui_preswap_rgba8_depth_f32_v1"},{"frame_serial",0u},
        {"width",width},{"height",height},{"row_origin","bottom_left"},{"rgba_path",rgba_path},{"depth_path",depth_path},
        {"readback_in_performance_measurement",false}};
    nlohmann::json observation={{"schema","actual_gui_target_body_depth_v1"},
        {"M",{{"status","unavailable"},{"reason","target_body_not_observed"}}},
        {"W",{{"status","unavailable"},{"reason","preswap_not_reached"}}},
        {"producer_unavailable",true},{"N1_verified",false},{"native_receipt_verified",false},
        {"body_endpoint_is_independent_source_reference",false},{"aggregate_image_cap_bytes",gpu_paint_test_hex(kGpuPaintTestImageCap)}};
    const auto frame_before=canvas.gpu_paint_scene_frame_serial(),present_before=canvas.gpu_paint_scene_present_count();
    observation["before"]={{"frame_serial",gpu_paint_test_hex(frame_before)},{"present_count",gpu_paint_test_hex(present_before)}};
    uint64_t image_bytes=0u;
    SurfacePaintHostVector<float> model_depth,whole_depth;
    SurfacePaintHostVector<unsigned char> rgba;
    const bool dimensions=gpu_paint_test_image_bytes(width,height,image_bytes);
    bool allocated=false;
    if (dimensions) {
        // Private allocation quota ends before production render can allocate.
        SurfacePaintHostMemoryScope images(kGpuPaintTestImageCap);
        try {
            const size_t count=size_t(width)*height;
            model_depth.resize(count); whole_depth.resize(count); rgba.resize(count*4u); allocated=true;
        } catch (...) {
            SurfacePaintHostVector<float>().swap(model_depth); SurfacePaintHostVector<float>().swap(whole_depth);
            SurfacePaintHostVector<unsigned char>().swap(rgba);
            observation["M"]["reason"]="host_image_budget_unavailable";
        }
        images.close();
    }
    if (!dimensions) observation["M"]["reason"]="aggregate_image_cap_or_dimensions";
    observation["aggregate_image_bytes"]=gpu_paint_test_hex(image_bytes);
    unsigned occurrences=0u;
    bool body_observer_failed=false, preswap_observer_failed=false;
    const auto matrix=[](const Transform3d& transform) {
        nlohmann::json values=nlohmann::json::array();
        for(int row=0;row<4;++row)for(int col=0;col<4;++col) values.push_back(transform.matrix()(row,col));
        return values;
    };
    const bool armed=canvas.gpu_paint_test_capture_body([&](const GLVolume& gl_volume,const GpuPaintTestBodyRender& body,
        const Transform3d& view,const Transform3d& projection,const std::array<float,2>& z_range,const std::array<double,4>& clipping) noexcept {
        try {
            if (gl_volume.instance_idx()!=request.value("depth_target_instance",0)) return;
            auto& model=wxGetApp().plater()->model();
            if (model.objects.size()!=1u || gl_volume.object_idx()!=0 || gl_volume.volume_idx()<0) return;
            const auto* object=model.objects.front();
            if (!object || object->instances.size()!=1u || size_t(gl_volume.volume_idx())>=object->volumes.size()) return;
            size_t model_parts=0u; for(const auto* part:object->volumes) if(part && part->is_model_part()) ++model_parts;
            const auto* volume=object->volumes[gl_volume.volume_idx()];
            if (model_parts!=1u || !volume || !volume->is_model_part() || !gl_volume.is_active || !gl_volume.visible ||
                gl_volume.picking || !gl_volume.printable || gl_volume.is_modifier || gl_volume.is_wipe_tower) return;
            if (++occurrences!=1u) { observation["M"]={{"status","unavailable"},{"reason","duplicate_target_body"}}; return; }
            const auto& annotation=volume->mmu_segmentation_facets;
            nlohmann::json value={{"domain","legacy_annotation"},{"payload",{{"annotation_id",gpu_paint_test_hex(annotation.id().id)},
                {"timestamp",gpu_paint_test_hex(annotation.timestamp())},{"empty",annotation.empty()}}}};
            if(body.cold_legacy) {
                const auto& c=body.cold;
                value["payload"]={{"annotation_id",gpu_paint_test_hex(c[3])},{"timestamp",gpu_paint_test_hex(c[4])},
                    {"empty",false},{"consumer",{{"route","legacy_cold_compact"},{"project",gpu_paint_test_hex(c[0])},
                        {"object",gpu_paint_test_hex(c[1])},{"volume",gpu_paint_test_hex(c[2])},
                        {"geometry_owner",gpu_paint_test_hex(c[5])},{"projection_owner",gpu_paint_test_hex(c[6])},
                        {"source_facets",gpu_paint_test_hex(c[7])},{"first",gpu_paint_test_hex(0u)},
                        {"count",gpu_paint_test_hex(body.submitted_indices)}}}};
            }
            if(body.accepted_page) {
                const auto& p=body.page;
                value={{"domain","page"},{"payload",{{"route",body.page_route},{"mesh_revision",gpu_paint_test_hex(p[0])},
                    {"domain_revision",gpu_paint_test_hex(p[1])},{"commit_revision",gpu_paint_test_hex(p[2])},
                    {"stroke_id",gpu_paint_test_hex(p[3])},{"root_count",gpu_paint_test_hex(p[4])},
                    {"default_state",gpu_paint_test_hex(p[5])},{"mesh_hash",gpu_paint_test_hex(p[12])},
                    {"published_annotation_token",gpu_paint_test_hex(p[13])},{"baseline_version",gpu_paint_test_hex(p[15])},
                    {"semantic_identity",{{"version",gpu_paint_test_hex(p[6])},{"root_count",gpu_paint_test_hex(p[7])},
                        {"chunk_roots",gpu_paint_test_hex(p[8])},{"visible_hash",gpu_paint_test_hex(p[9])},
                        {"structure_hash",gpu_paint_test_hex(p[10])},{"logical_node_count",gpu_paint_test_hex(p[11])}}}}}};
            }
            const nlohmann::json binding={{"request_id",request.at("request_id")},{"native_pid",uint64_t(wxGetProcessId())},
                {"frame_serial",gpu_paint_test_hex(canvas.gpu_paint_scene_frame_serial())},
                {"canvas",gpu_paint_test_hex(reinterpret_cast<uintptr_t>(&canvas))},
                {"context",gpu_paint_test_hex(reinterpret_cast<uintptr_t>(canvas.gpu_paint_gl_context_identity()))},
                {"target",{{"project",gpu_paint_test_hex(model.id().id)},{"object",gpu_paint_test_hex(object->id().id)},
                    {"volume",gpu_paint_test_hex(volume->id().id)},{"geometry_id",gpu_paint_test_hex(gl_volume.geometry_id.first)},
                    {"annotation_target","mmu"},{"instance",gl_volume.instance_idx()}}},{"typed_value",value}};
            observation["source"]={{"geometry_owner",gpu_paint_test_hex(reinterpret_cast<uintptr_t>(volume->mesh_ptr().get()))},
                {"geometry_id",gpu_paint_test_hex(gl_volume.geometry_id.first)},{"facets",gpu_paint_test_hex(volume->mesh().facets_count())},
                {"vertices",gpu_paint_test_hex(volume->mesh().its.vertices.size())}};
            observation["world"]=matrix(gl_volume.world_matrix()); observation["view"]=matrix(view); observation["projection"]=matrix(projection);
            observation["clip"]={{"z_range",z_range},{"plane",clipping}};
            observation["body"]={{"route",body.route},{"complete",body.complete},{"full_range",body.full_range},
                {"initialized",body.initialized},{"source_full",body.source_full},{"wireframe",body.wireframe},{"pending",body.pending},
                {"legacy_cache_timestamp",gpu_paint_test_hex(body.legacy_cache_timestamp)},
                {"actual_model_identity",gpu_paint_test_hex(body.model_identity)},{"submitted_indices",gpu_paint_test_hex(body.submitted_indices)},
                {"draw_calls",gpu_paint_test_hex(body.draw_calls)},{"compact_display",body.compact_display},
                {"sinking_before",body.sinking_before},{"sinking_after",body.sinking_after},
                {"full_target_contribution_qualified",false},{"producer_unavailable",true}};
            auto& stage=observation["M"]; stage["binding"]=binding;
            if(!body.complete || body.pending) { stage["reason"]="body_route_incomplete"; return; }
            if(!allocated) return;
            if(request.value("depth_observation_fail_readback",false)) { stage["reason"]="injected_observer_failure"; return; }
            GpuPaintTestDepthReadback state;
            const bool read=gpu_paint_test_read_frame(model_depth.data(),nullptr,model_depth.size(),width,height,state);
            const auto metadata=gpu_paint_test_depth_metadata(state);
            for(auto it=metadata.begin();it!=metadata.end();++it) stage[it.key()]=it.value();
            stage["status"]=read?"available":"unavailable"; stage["reason"]=state.reason;
        } catch (...) { body_observer_failed=true; }
    });
    if(!armed) {
        observation["M"]["reason"]="body_observer_busy";
        result["depth_observation"]=std::move(observation); return result;
    }
    struct Disarm {
        GLCanvas3D& canvas;
        ~Disarm() { canvas.gpu_paint_test_capture_body({}); canvas.gpu_paint_test_capture_frame({}); }
    } disarm {canvas};
    canvas.gpu_paint_test_capture_frame([&](uint64_t serial) noexcept {
        try {
            result["frame_serial"]=serial;
            auto& stage=observation["W"];
            if(observation["M"].contains("binding")) stage["binding"]=observation["M"]["binding"];
            if(!allocated) { stage["reason"]="host_image_budget_unavailable"; return; }
            GpuPaintTestDepthReadback state;
            const bool read=gpu_paint_test_read_frame(whole_depth.data(),rgba.data(),whole_depth.size(),width,height,state);
            const auto metadata=gpu_paint_test_depth_metadata(state);
            for(auto it=metadata.begin();it!=metadata.end();++it) stage[it.key()]=it.value();
            result["draw_framebuffer"]=state.draw_fbo;
            stage["status"]=read?"available":"unavailable"; stage["reason"]=state.reason;
            if(!stage.contains("binding") || stage["binding"]["frame_serial"]!=gpu_paint_test_hex(serial)) {
                stage["status"]="unavailable"; stage["reason"]="target_frame_binding_unavailable";
            }
        } catch (...) { preswap_observer_failed=true; }
    });
    const ModelObject* hidden_object=nullptr;
    if(request.value("depth_observation_hide_target",false)) {
        const auto& model=wxGetApp().plater()->model();
        gpu_paint_test_require(model.objects.size()==1u && model.objects.front() &&
            model.objects.front()->instances.size()==1u && model.objects.front()->volumes.size()==1u &&
            model.objects.front()->volumes.front()->is_model_part(),"hidden snapshot requires one actual model part/instance");
        for(const auto* v:canvas.get_volumes().volumes)
            if(v && !v->is_wipe_tower && v->object_idx()==0)
                gpu_paint_test_require(v->is_active,"hidden snapshot cannot restore a previously inactive related volume");
        hidden_object=model.objects.front();
    }
    struct VisibilityRestore {
        GLCanvas3D& canvas; const ModelObject* object;
        ~VisibilityRestore() { if(object) canvas.set_model_object_visible(true,object); }
    } visibility_restore {canvas,hidden_object};
    if(hidden_object) canvas.set_model_object_visible(false,hidden_object);
    canvas.set_as_dirty(); canvas.render(request.value("depth_observation_only_init",false));
    observation["after"]={{"frame_serial",gpu_paint_test_hex(canvas.gpu_paint_scene_frame_serial())},
        {"present_count",gpu_paint_test_hex(canvas.gpu_paint_scene_present_count())},
        {"presented_frame_serial",gpu_paint_test_hex(canvas.gpu_paint_scene_presented_frame_serial())}};
    if(body_observer_failed || occurrences>1u) observation["M"]={{"status","unavailable"},
        {"reason",body_observer_failed?"body_observer_exception":"duplicate_target_body"}};
    if(preswap_observer_failed) observation["W"]={{"status","unavailable"},{"reason","preswap_observer_exception"}};
    const auto save=[&](const char* name,const std::string& path,const SurfacePaintHostVector<float>& pixels) {
        auto& stage=observation[name]; if(stage["status"]!="available") return;
        try {
            std::ofstream file(path,std::ios::binary);file.write(reinterpret_cast<const char*>(pixels.data()),std::streamsize(pixels.size()*sizeof(float)));
            if(!file) throw std::runtime_error("incomplete depth artifact");
            stage["artifacts"]={{"depth_f32",path},{"width",width},{"height",height},{"row_origin","bottom_left"},
                {"bytes",gpu_paint_test_hex(pixels.size()*sizeof(float))}};
        } catch (...) { stage["status"]="unavailable"; stage["reason"]="depth_artifact_write_failed"; }
    };
    save("M",model_depth_path,model_depth);save("W",depth_path,whole_depth);
    if(observation["W"]["status"]=="available") {
        std::ofstream file(rgba_path,std::ios::binary);file.write(reinterpret_cast<const char*>(rgba.data()),std::streamsize(rgba.size()));
        if(!file) { observation["W"]["status"]="unavailable"; observation["W"]["reason"]="rgba_artifact_write_failed"; }
    }
    result["depth_observation"]=std::move(observation);
    return result;
}

// Separate scalar admission: no image prefix, dimensions, Host image vectors or readback.
static nlohmann::json gpu_paint_test_n1_capture_binding(const GpuPaintRenderBinding& b)
{
    const auto& p=b.page;
    const auto hex=[](uint64_t x){return gpu_paint_test_hex(x);};
    nlohmann::json result={{"canvas",hex(b.canvas)},{"context",hex(b.context)},
        {"target",{{"project",hex(b.project)},{"object",hex(b.object)},{"volume",hex(b.volume)},
            {"geometry_id",hex(b.geometry_id)},{"instance",b.instance},{"instance_id",hex(b.instance_id)},
            {"annotation_target","mmu"}}},
        {"source",{{"geometry_owner",hex(b.geometry_owner)},{"geometry_id",hex(b.geometry_id)},
            {"facets",hex(b.facets)},{"vertices",hex(b.vertices)}}}};
    if(b.consumer==GpuPaintRenderConsumer::Painter) result["consumer"]="painter";
    if(!b.valid()) return result; // Missing Page is absent, never a fabricated zero/Pending tuple.
    result["accepted_value"]={{"domain","page"},{"payload",{{"route",b.page_route==GpuPaintRenderPageRoute::Published?"published_page":"pending_page"},
            {"mesh_revision",hex(p[0])},{"domain_revision",hex(p[1])},{"commit_revision",hex(p[2])},{"stroke_id",hex(p[3])},
            {"root_count",hex(p[4])},{"default_state",hex(p[5])},{"mesh_hash",hex(p[12])},
            {"published_annotation_token",hex(p[13])},{"baseline_version",hex(p[15])},
            {"semantic_identity",{{"version",hex(p[6])},{"root_count",hex(p[7])},{"chunk_roots",hex(p[8])},
                {"visible_hash",hex(p[9])},{"structure_hash",hex(p[10])},{"logical_node_count",hex(p[11])}}}}}};
    result["annotation"]={{"annotation_id",hex(b.annotation_id)},{"live_timestamp",hex(b.live_annotation_timestamp)},
            {"published_timestamp",hex(b.published_annotation_timestamp)},{"lease_current",b.lease_current},
            {"relation",b.page_route==GpuPaintRenderPageRoute::Published?"published_exact":"pending_preceding_exact"}};
    return result;
}

static nlohmann::json gpu_paint_test_n1_producer(const GpuPaintRenderProducerCertificate& p)
{
    if (!p.available) return {{"status","unavailable"},{"reason","actual_complete_compact_producer_unobserved"}};
    const auto hex=[](uint64_t x){return gpu_paint_test_hex(x);};
    return {{"status","available"},{"reason","actual_complete_compact_indexed_color_producer"},
        {"count_source",p.count_source==GpuPaintRenderCountSource::ArchivePageVisits?"archive_page_visits":"verified_page_walk"},
        {"G",hex(p.G)},{"S",hex(p.S)},{"source_roots",hex(p.source_roots)},
        {"uniform_roots",hex(p.uniform_roots)},{"mixed_roots",hex(p.mixed_roots)},
        {"uploaded_label_bytes",hex(p.uploaded_label_bytes)},{"uploaded_mixed_root_bytes",hex(p.uploaded_mixed_root_bytes)},
        {"uploaded_group_bytes",hex(p.uploaded_group_bytes)},{"publication_serial",hex(p.publication_serial)},
        {"working_revision",hex(p.working_revision)},{"logical_hash",hex(p.logical_hash)},
        {"archive_owner",hex(p.archive_owner)},{"semantic_tree_owner",hex(p.semantic_tree_owner)},
        {"accepted_value",gpu_paint_test_n1_capture_binding(p.binding).at("accepted_value")},
        {"coverage_verified",p.coverage_verified},{"source_surface_depth",p.source_surface_depth},
        {"indexed_body_drawn",p.indexed_body_drawn},{"lookup_fault_free",p.lookup_fault_free}};
}

// Shared admission runs before any camera mutation in a combined view+scalar request.
static GpuPaintRenderConsumer gpu_paint_test_n1_validate_request(const nlohmann::json& request)
{
    gpu_paint_test_require(!request.value("depth_observation",false),"N1 scalar and image requests are distinct");
    if(request.contains("depth_observation_only_init"))
        gpu_paint_test_require(request.at("depth_observation_only_init").is_boolean(),"only-init must be boolean");
    const auto consumer=request.value("n1_consumer",std::string("scene"));
    gpu_paint_test_require(consumer=="scene" || consumer=="painter","unsupported N1 consumer");
    const auto& expected=request.at("expected_target");
    gpu_paint_test_require(expected.is_object() && expected.size()==7u && expected.at("instance").is_number_integer() &&
        expected.at("instance").get<int>()>=0 && expected.at("annotation_target")=="mmu", "explicit N1 target required");
    for(const char* name:{"project","object","volume","geometry_id","instance_id"}) {
        gpu_paint_test_require(expected.at(name).is_string(),"N1 target IDs require exact 16hex");
        const auto value=expected.at(name).get<std::string>();
        gpu_paint_test_require(value.size()==16u && value.find_first_not_of("0123456789abcdef")==std::string::npos,
            "N1 target IDs require exact 16hex");
        gpu_paint_test_require(std::string(name)=="geometry_id" || value.find_first_not_of('0')!=std::string::npos,
            "N1 stable target IDs must be nonzero");
    }
    return consumer=="painter" ? GpuPaintRenderConsumer::Painter : GpuPaintRenderConsumer::Scene;
}

static nlohmann::json gpu_paint_test_n1_snapshot(GLCanvas3D& canvas,const nlohmann::json& request)
{
    const auto consumer=gpu_paint_test_n1_validate_request(request);
    const bool painter=consumer==GpuPaintRenderConsumer::Painter;
    const auto& expected=request.at("expected_target");
    nlohmann::json result={{"schema","actual_gui_scalar_frame_v1"}};
    nlohmann::json observation={{"schema",painter?"n1_scalar_frame_v2":"n1_scalar_frame_v1"},{"status","unavailable"},{"reason","target_body_not_observed"},
        {"claims",{{"scalar_only",true},{"images_allocated",false},{"image_allocation_scope","observer_only"},
            {"N1_verified",false},{"I1_verified",false},{"scale_verified",false},{"acceptance_complete",false}}}};
    const auto before_frame=canvas.gpu_paint_scene_frame_serial(),before_present=canvas.gpu_paint_scene_present_count();
    const auto before_presented=canvas.gpu_paint_scene_presented_frame_serial();
    uint64_t body_frame=0u,pre_swap=0u;
    unsigned occurrences=0u;
    bool observer_failed=false;
    GpuPaintTestBodyRender captured;
    GpuPaintRenderBinding actual;
    const bool armed=canvas.gpu_paint_test_capture_body([&](const GLVolume& gl_volume,const GpuPaintTestBodyRender& body,
        const Transform3d&,const Transform3d&,const std::array<float,2>&,const std::array<double,4>&) noexcept {
        try {
            if(body.consumer!=consumer) return;
            auto& model=wxGetApp().plater()->model();
            if(model.objects.size()!=1u || gl_volume.object_idx()!=0 || gl_volume.volume_idx()<0) return;
            const auto* object=model.objects.front();
            const int instance=gl_volume.instance_idx();
            if(!object || object->instances.size()!=1u || instance<0 || size_t(instance)>=object->instances.size() ||
                !object->instances[instance] || size_t(gl_volume.volume_idx())>=object->volumes.size()) return;
            size_t parts=0u; for(const auto* v:object->volumes)if(v&&v->is_model_part())++parts;
            const auto* volume=object->volumes[gl_volume.volume_idx()];
            if(parts!=1u || !volume || !volume->is_model_part() || !gl_volume.visible ||
                !gl_volume.printable || gl_volume.picking || gl_volume.is_modifier || gl_volume.is_wipe_tower) return;
            if(painter) {
                const auto& selection=canvas.get_selection();
                const auto& gizmos=canvas.get_gizmos_manager();
                const auto* current=dynamic_cast<const GLGizmoPainterBase*>(gizmos.get_current());
                if(gizmos.get_current_type()!=GLGizmosManager::MmuSegmentation || !current ||
                    current->get_state()!=GLGizmoBase::On || selection.get_model()!=&model ||
                    !selection.is_from_single_instance() || selection.get_object_idx()!=0 ||
                    selection.get_instance_idx()!=instance) return;
            } else if(!gl_volume.is_active) return;
            ++occurrences;
            if(occurrences!=1u) return;
            captured=body; body_frame=canvas.gpu_paint_scene_frame_serial();
            actual=body.n1_binding;
            // Resolve target from the actual consumer independently of its producer certificate.
            actual.canvas=uint64_t(reinterpret_cast<uintptr_t>(&canvas));
            actual.context=uint64_t(reinterpret_cast<uintptr_t>(canvas.gpu_paint_gl_context_identity()));
            actual.project=model.id().id; actual.object=object->id().id; actual.volume=volume->id().id;
            actual.geometry_id=gl_volume.geometry_id.first;
            actual.geometry_owner=uint64_t(reinterpret_cast<uintptr_t>(volume->mesh_ptr().get()));
            actual.facets=volume->mesh().facets_count(); actual.vertices=volume->mesh().its.vertices.size();
            actual.instance=instance; actual.instance_id=object->instances[instance]->id().id;
            actual.annotation_id=volume->mmu_segmentation_facets.id().id;
            actual.live_annotation_timestamp=volume->mmu_segmentation_facets.timestamp();
        } catch(...) { observer_failed=true; }
    },consumer);
    if(!armed) {
        observation["reason"]="body_observer_busy";result["n1_observation"]=std::move(observation);return result;
    }
    struct Disarm { GLCanvas3D& canvas;
        ~Disarm(){canvas.gpu_paint_test_capture_body({});canvas.gpu_paint_test_capture_frame({});}
    } disarm{canvas};
    canvas.gpu_paint_test_capture_frame([&](uint64_t serial) noexcept {pre_swap=serial;});
    canvas.set_as_dirty();canvas.render(request.value("depth_observation_only_init",false));
    // Freeze before the ordinary state/annotation serializer can make progress.
    const auto after_frame=canvas.gpu_paint_scene_frame_serial(),after_present=canvas.gpu_paint_scene_present_count();
    const auto after_presented=canvas.gpu_paint_scene_presented_frame_serial();
    const auto swap=canvas.gpu_paint_test_last_swap();
    const bool same_frame=before_frame!=UINT64_MAX && after_frame==before_frame+1u &&
        body_frame==after_frame && pre_swap==after_frame;
    const bool success=same_frame && (painter ?
        swap.consumer==GpuPaintRenderConsumer::Painter && swap.attempted && swap.succeeded &&
            !swap.scene_frame_active && swap.frame_serial==after_frame &&
            before_present==after_present && before_presented==after_presented :
        before_present!=UINT64_MAX && after_present==before_present+1u && after_presented==after_frame);
    const auto hex=[](uint64_t x){return gpu_paint_test_hex(x);};
    observation["frame"]={{"before_frame_serial",hex(before_frame)},{"before_present_count",hex(before_present)},
        {"body_frame_serial",hex(body_frame)},{"pre_swap_frame_serial",hex(pre_swap)},
        {"after_frame_serial",hex(after_frame)},{"after_presented_frame_serial",hex(after_presented)},
        {"after_present_count",hex(after_present)},{"native_success_conjunction",success}};
    if(painter) {
        observation["frame"]["scope"]="painter_swap_only";
        observation["frame"]["before_presented_frame_serial"]=hex(before_presented);
        observation["frame"]["swap_frame_serial"]=hex(swap.frame_serial);
        observation["frame"]["swap_attempted"]=swap.attempted;
        observation["frame"]["swap_succeeded"]=swap.succeeded;
        observation["frame"]["scene_frame_active"]=swap.scene_frame_active;
    }
    observation["body"]={{"route",captured.route},{"complete",captured.complete},{"full_range",captured.full_range},
        {"initialized",captured.initialized},{"pending",captured.pending},{"wireframe",captured.wireframe},
        {"sinking_before",captured.sinking_before},{"sinking_after",captured.sinking_after}};
    if(painter) {
        observation["body"]["consumer"]=captured.consumer==GpuPaintRenderConsumer::Painter?"painter":"scene";
        observation["body"]["occurrences"]=occurrences;
    }
    if(occurrences==1u && !observer_failed) {
        const auto binding=gpu_paint_test_n1_capture_binding(actual);
        observation["binding"]={{"request_id",request.at("request_id")},{"native_pid",uint64_t(wxGetProcessId())},
            {"canvas",binding.at("canvas")},{"context",binding.at("context")},{"target",binding.at("target")}};
        if(painter) observation["binding"]["consumer"]=actual.consumer==GpuPaintRenderConsumer::Painter?"painter":"scene";
        observation["source"]=binding.at("source");
        if(captured.accepted_page && binding.contains("accepted_value")) {
            observation["accepted_value"]=binding.at("accepted_value");
            observation["annotation"]=binding.at("annotation");
        }
        const auto& r=captured.n1_render;
        const bool fresh=r.operation==GpuPaintRenderOperation::FreshCompactIndexed;
        const bool cached=r.operation==GpuPaintRenderOperation::CheckedCacheRestore;
        observation["render"]={{"operation",fresh?"fresh_compact_indexed":cached?"checked_cache_restore":
            r.operation==GpuPaintRenderOperation::CompletePageFallback?"complete_page_fallback":"unavailable"},
            {"complete_value",r.complete_value},{"current_new_indexed_draw",r.current_new_indexed_draw},
            {"producer_inherited",r.producer_inherited},{"color_operation",fresh?"indexed_compact":cached?"cache_restore":"other"},
            {"depth_operation",r.depth_restored?"cache_restore":fresh?"source_indexed":"other"}};
        observation["producer"]=gpu_paint_test_n1_producer(r.producer);
        observation["cache"]={{"status",cached?"unavailable":"not_used"}};
        if(r.cache.available) {
            const auto& c=r.cache;
            observation["cache"]={{"status","available"},{"capture_count",hex(c.capture_count)},{"signature",hex(c.signature)},
                {"capture_context",hex(c.capture_context)},{"storage_fbo",hex(c.storage_fbo)},
                {"storage_color_renderbuffer",hex(c.storage_color_renderbuffer)},
                {"storage_depth_renderbuffer",hex(c.storage_depth_renderbuffer)},{"width",c.width},{"height",c.height},{"samples",c.samples},
                {"capture_binding",gpu_paint_test_n1_capture_binding(c.producer.binding)},
                {"producer",gpu_paint_test_n1_producer(c.producer)}};
        }
        if(binding.at("target")!=expected) observation["reason"]="actual_target_mismatch";
        else if(!actual.valid() || actual.consumer!=consumer || !actual.same_value(captured.n1_binding) || !captured.accepted_page ||
            (painter && actual.page_route!=GpuPaintRenderPageRoute::Published) ||
            !captured.complete || !captured.full_range || !captured.initialized || captured.pending || captured.wireframe)
            observation["reason"]="actual_page_body_unqualified";
        else if(!success) observation["reason"]="native_frame_presentation_unavailable";
        else if(!r.producer.available || !r.producer.binding.same_value(actual) || !r.complete_value)
            observation["reason"]="actual_complete_compact_producer_unobserved";
        else {observation["status"]="available";observation["reason"]="same_value_compact_producer_consumed";}
    }
    if(observer_failed || occurrences>1u) {
        observation["status"]="unavailable";observation["reason"]=observer_failed?"body_observer_exception":"duplicate_target_body";
    }
    result["n1_observation"]=std::move(observation);return result;
}


class GpuPaintModeCancelFilter final : public wxEventFilter {
public:
    explicit GpuPaintModeCancelFilter(const char* name = "paint_mode_conversion") : dialog_name(name) { wxEvtHandler::AddFilter(this); }
    ~GpuPaintModeCancelFilter() override { wxEvtHandler::RemoveFilter(this); }
    const char* dialog_name;
    bool clicked = false;
    int FilterEvent(wxEvent&) override {
        if (!clicked) {
            auto* progress = dynamic_cast<ProgressDialog*>(wxWindow::FindWindowByName(dialog_name));
            if (progress && progress->m_button_cancel) {
                clicked = true;
                wxMouseEvent event(wxEVT_LEFT_DOWN);
                event.SetEventObject(progress->m_button_cancel);
                progress->m_button_cancel->GetEventHandler()->ProcessEvent(event);
            }
        }
        return Event_Skip;
    }
};

// Inject only owned-test ledger pressure at the real preference/entry boundary.
// No physical allocation; restore the process limit on exit.
class GpuPaintModeMemoryPressure final : public wxModalDialogHook {
public:
    explicit GpuPaintModeMemoryPressure(uint64_t headroom = 0u)
        : previous_limit(surface_paint_host_memory().stats().limit_bytes) {
        // Model retained ownership, rather than a stale limit that a genuine
        // boundary refresh is supposed to replace. No physical RAM is allocated.
        const auto memory = surface_paint_query_host_memory();
        const auto used = surface_paint_host_memory().stats().used_bytes;
        const auto budget = surface_paint_select_host_memory_budget(memory, used);
        gpu_paint_test_require(headroom == 0u ||
            (budget.cap_bytes > used && budget.cap_bytes - used > headroom),
            "Test headroom must be lower than available ledger capacity");
        charged_bytes = headroom == 0u ? memory.total_bytes : budget.cap_bytes - used - headroom;
        surface_paint_host_memory().set_limit(gpu_paint_entry_add(
            surface_paint_host_memory().stats().used_bytes, charged_bytes));
        surface_paint_host_memory().acquire(size_t(charged_bytes), SurfacePaintHostMemoryKind::Scratch);
        Register();
    }
    ~GpuPaintModeMemoryPressure() override {
        Unregister();
        surface_paint_host_memory().release(size_t(charged_bytes), SurfacePaintHostMemoryKind::Scratch);
        surface_paint_host_memory().set_limit(previous_limit);
    }
    int Enter(wxDialog* dialog) override {
        if (dynamic_cast<ProgressDialog*>(dialog)) return wxID_NONE;
        ++warnings;
        return wxID_OK;
    }
    unsigned warnings = 0;
private:
    uint64_t previous_limit, charged_bytes = 0u;
};

// Inspect the painted hit targets and actual window bounds without forcing a layout.
struct NozzleMirrorProbe {
    using GroupIterator = std::vector<ConfigOptionsGroupShp>::const_iterator;

    static nlohmann::json bounds(const GUI::Page& page, GroupIterator it, const OG_CustomCtrl::CtrlLine& line)
    {
        auto* ctrl = line.ctrl;
        auto* body = ctrl->GetParent();
        const int top = ctrl->GetPosition().y;
        nlohmann::json state = {{"ready", true}, {"arrow", !line.rect_nozzle_mirror.IsEmpty()},
            {"expanded", line.nozzle_mirror_expanded}, {"previews", nlohmann::json::array()},
            {"bottom", top + ctrl->GetSize().y}, {"clip", body->GetClientSize().y},
            {"virtual_height", page.parent()->GetVirtualSize().y}};
        for (auto next = it + 1; next != page.m_optgroups.end(); ++next) {
            auto* header = (*next)->is_activated() ? (*next)->stb : nullptr;
            if (header && header->IsShown()) {
                state["next"] = header->GetScreenPosition().y - body->GetScreenPosition().y;
                break;
            }
        }
        for (const auto& rect : line.rects_nozzle_mirror_values)
            state["previews"].push_back(top + rect.GetBottom() + 1);
        for (const auto& entry : (*it)->fields()) {
            auto* window = entry.second ? entry.second->getWindow() : nullptr;
            if (window && window->IsShown() && window->GetParent() == ctrl)
                state["fields"][entry.first] = top + window->GetPosition().y + window->GetSize().y;
        }
        return state;
    }

    static nlohmann::json run(const nlohmann::json& request)
    {
        auto* panel = wxGetApp().params_panel();
        gpu_paint_test_require(panel && panel->get_paged_view(), "Process panel unavailable");
        const auto action = request.value("action", std::string("state"));
        if (action == "mode") {
            const bool multi = request.at("multi").get<bool>();
            gpu_paint_test_require(wxGetApp().plater()->set_nozzle_diameter_mode(multi), "Nozzle mode change failed");
            return {{"multi", multi_nozzle_diameter_mode_enabled(wxGetApp().preset_bundle->project_config)}};
        }
        const bool object = request.value("object", false);
        gpu_paint_test_require(!object || !wxGetApp().model_tabs_list.empty(), "Object tab unavailable");
        auto* tab = dynamic_cast<TabPrint*>(object ? wxGetApp().get_model_tab() : wxGetApp().get_tab(Preset::TYPE_PRINT));
        gpu_paint_test_require(tab != nullptr, "Process tab unavailable");
        const bool strength = request.value("strength", false);
        const wxString title = strength ? "Strength" : "Quality";
        if (action == "open") {
            if (object)
                panel->switch_to_object();
            else
                panel->switch_to_global();
            tab->update_mode(comAdvanced);
            tab->select_item(title);
            panel->get_paged_view()->Scroll(0, 0);
            return {};
        }
        auto* page = tab->get_active_page();
        if (panel->get_current_tab() != tab || !page || page->title() != title)
            return {{"ready", false}};
        const auto key = request.at("key").get<std::string>();
        for (auto it = page->m_optgroups.cbegin(); it != page->m_optgroups.cend(); ++it) {
            const auto& group = *it;
            auto* ctrl = group->custom_ctrl;
            if (!ctrl || !ctrl->is_active() || !ctrl->IsShownOnScreen())
                continue;
            for (const auto& line : ctrl->ctrl_lines) {
                const auto& options = line.og_line.get_options();
                if (!line.is_visible || (!strength && !line.og_line.nozzle_diameter_mirror) || options.size() != 1 ||
                    options.front().opt_id != key)
                    continue;
                if (strength) {
                    gpu_paint_test_require(action == "state", "Expected strength field state");
                    auto* field = group->get_field(key);
                    auto* window = field ? field->getWindow() : nullptr;
                    if (!window)
                        return {{"ready", false}};
                    const auto rect = [](const wxRect& r) {
                        return nlohmann::json::array({r.x, r.y, r.width, r.height});
                    };
                    return {{"ready", true}, {"automatic", line.showing_auto},
                            {"frame", rect(line.rect_auto_input)}, {"editor", rect(window->GetRect())},
                            {"shown", window->IsShown()}, {"enabled", window->IsEnabled()},
                            {"width", ctrl->GetClientSize().x}, {"height", ctrl->GetClientSize().y}};
                }
                if (action == "click") {
                    const wxRect arrow = line.rect_nozzle_mirror;
                    gpu_paint_test_require(!arrow.IsEmpty(), "No visible nozzle arrow for " + key);
                    wxMouseEvent click(wxEVT_LEFT_DOWN);
                    click.SetEventObject(ctrl);
                    click.SetPosition(wxPoint(arrow.x + arrow.width / 2, arrow.y + arrow.height / 2));
                    ctrl->ProcessWindowEvent(click);
                    return {};
                }
                gpu_paint_test_require(action == "state", "Unknown nozzle mirror action");
                return bounds(*page, it, line);
            }
        }
        return {{"ready", false}};
    }
};

// Exercise actual popups without changing a printer, preset or project.
static nlohmann::json dropdown_metrics(wxWindow* parent)
{
    wxDialog host(parent, wxID_ANY, "ComboBox", wxDefaultPosition, parent->FromDIP(wxSize(320, 180)));
    host.CentreOnParent();
    host.Show();
    nlohmann::json samples = nlohmann::json::array();
    const wxString longest = wxString::FromUTF8("Extra fine (400k triangle target)");
    for (const bool editable : {false, true}) {
        ::ComboBox combo(&host, wxID_ANY, wxEmptyString, host.FromDIP(wxPoint(8, 8)),
                         host.FromDIP(wxSize(100, 32)), 0, nullptr, editable ? wxCB_DROPDOWN : wxCB_READONLY);
        combo.Append("Fine");
        combo.Append(longest);
        combo.Append("Fast");
        combo.SetSelection(0);
        auto& list = combo.GetDropDown();
        list.SetMaxVisibleItems(2);
        for (const int size : {12, 14, 13}) {
            wxFont font = host.GetFont();
            font.SetPointSize(size);
            combo.SetFont(font);
            combo.Rescale();
            const wxWindow& entry = editable ? static_cast<const wxWindow&>(*combo.GetTextCtrl()) : combo;
            combo.ForceDropdownOpen();
            const auto view = PopupListStyle::Viewport(list, list.GetClientSize());
            const auto bar = PopupListStyle::ScrollbarRects(list, view, list.GetContentHeight(), 0);
            const auto rows = PopupListStyle::RowBounds(list, view, bar);
            const auto label = entry.GetTextExtent(longest);
            samples.push_back({{"editable", editable}, {"requested", size}, {"shown", list.IsShown()},
                {"entry", entry.GetFont().GetPointSize()}, {"list", list.GetFont().GetPointSize()},
                {"entry_width", label.x}, {"list_width", list.GetTextExtent(longest).x},
                {"available", rows.width - 2 * list.FromDIP(PopupListStyle::text_inset)},
                {"scroll", !bar.track.IsEmpty()}, {"row_height", list.GetItemY(1)}, {"text_height", label.y}});
            ::ComboBox::DismissActiveDropDown();
        }
    }
    return samples;
}

// Keep test frames and their font atlas independent of the live canvas.
static nlohmann::json imgui_dropdown_metrics()
{
    auto* previous = ImGui::GetCurrentContext();
    const auto restore = [previous](ImGuiContext* test) {
        ImGui::DestroyContext(test);
        ImGui::SetCurrentContext(previous);
    };
    std::unique_ptr<ImGuiContext, decltype(restore)> test(ImGui::CreateContext(), restore);
    ImGui::SetCurrentContext(test.get());
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(1024, 768);
    io.Fonts->Build();
    nlohmann::json samples = nlohmann::json::array();
    for (float scale : {1.0f, 1.5f, 2.0f}) {
        ImGui::GetStyle().ComboListScale = scale;
        ImGui::NewFrame();
        ImGui::SetNextWindowSize(ImVec2(480, 240));
        ImGui::Begin("Dropdown test");
        ImGui::SetWindowFontScale(scale);
        const float entry = ImGui::GetFontSize();
        ImGui::PushID("Precision");
        ImGui::OpenPopup("##ComboPopup");
        ImGui::PopID();
        if (ImGui::BeginCombo("Precision", "Fine")) {
            samples.push_back({{"scale", scale}, {"entry", entry}, {"list", ImGui::GetFontSize()}});
            ImGui::Selectable("Fine");
            ImGui::CloseCurrentPopup();
            ImGui::EndCombo();
        }
        ImGui::End();
        ImGui::EndFrame();
    }
    return samples;
}

static int gpu_paint_test_cmd(nlohmann::json arg,std::string& payload,std::string& error)
{
    if(!enable_test){error="gpu_paint_test disabled outside explicit test mode";return 1;}
    call_when_target_eventloop_exec("gpu_paint_test",arg,[](nlohmann::json j){
        nlohmann::json out={{"ret",0},{"request_id",j.value("request_id",nlohmann::json())},
            {"native_pid",uint64_t(wxGetProcessId())}};
        try {
            gpu_paint_test_require(j.contains("request_id") && !j.at("request_id").is_null(),"request_id is required");
            gpu_paint_test_require(j.at("native_pid").get<uint64_t>()==uint64_t(wxGetProcessId()),"test driver PID does not match this application");
            const auto op=j.at("op").get<std::string>();
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
            // Home hides the Prepare canvas. Observe the notebook without rendering the canvas.
            if (op=="navigation") {
                auto* frame=wxGetApp().mainframe;
                gpu_paint_test_require(enable_test && wxIsMainThread() && frame && frame->topbar() && frame->m_tabpanel,
                    "navigation requires an initialized test frame");
                auto* plater=wxGetApp().plater();
                auto* prepare=plater ? plater->get_view3D_canvas3D() : nullptr;
                gpu_paint_test_require(prepare,"navigation requires a Prepare canvas");
                const auto target=j.value("target",std::string("state"));
                if (j.value("release",false)) {
                    // Dispatch pen-up and the tab click before the next event-loop
                    // tick, without a snapshot/render that could drain the stroke.
                    gpu_paint_test_require((target=="home" || target=="preview" || target=="device") &&
                        frame->m_tabpanel->GetSelection()==MainFrame::tp3DEditor,
                        "navigation release requires a destination from Prepare");
                    gpu_paint_test_mouse(*prepare, {{"event","left_up"},{"owned",true},
                        {"x",j.at("x")},{"y",j.at("y")}});
                }
                if (target=="home") {
                    wxAuiToolBarEvent event;
                    frame->topbar()->OnLogo(event);
                } else if (target=="prepare") {
                    frame->select_tab(MainFrame::tp3DEditor);
                } else if (target=="preview") {
                    frame->select_tab(MainFrame::tpPreview);
                } else if (target=="device") {
                    frame->select_tab(MainFrame::tpMonitor);
                } else gpu_paint_test_require(target=="state","unknown navigation target");
                const int page=frame->m_tabpanel->GetSelection();
                out["page"]=page==MainFrame::tpHome?"home":page==MainFrame::tp3DEditor?"prepare":
                            page==MainFrame::tpPreview?"preview":page==MainFrame::tpMonitor?"device":"other";
                if (j.value("notifications", false))
                    out["notifications"] = plater->get_notification_manager()->get_all_notification();
                out["logical_closed"]=prepare->get_gizmos_manager().get_current_type()==GLGizmosManager::Undefined;
                out["pending"]=gpu_paint_project_page_compatibility_pending(plater->model().id().id);
                out["dialog_open"]=wxWindow::FindWindowByName("gpu_paint_preparation")!=nullptr;
                out["frame_enabled"]=frame->IsEnabled();
                Test::Visitor().call_cmd("cmd_respone",out.dump(-1,' ',true));
                return;
            }
#endif
            auto* plater=wxGetApp().plater();
            const bool preview_pref=op=="preferences" && plater && plater->is_preview_shown();
            auto* canvas=preview_pref?plater->get_view3D_canvas3D():gpu_paint_test_canvas();
            gpu_paint_test_require(canvas && wxIsMainThread(),"preferences require the GUI thread and a plater");
            auto& manager=canvas->get_gizmos_manager();
            const auto observation=j.value("observation",std::string("full"));
            gpu_paint_test_require(observation=="full" || observation=="activity","unsupported test observation scope");
            const bool activity_observation=observation=="activity";
            if(j.contains("i1_metadata"))gpu_paint_test_require(j.at("i1_metadata").is_boolean(),"i1_metadata must be boolean");
            const bool i1_metadata=j.value("i1_metadata",false);
            if(j.contains("n1_observation"))gpu_paint_test_require(j.at("n1_observation").is_boolean(),"n1_observation must be boolean");
            if(j.contains("n1_consumer"))gpu_paint_test_require((op=="view" || op=="snapshot") &&
                j.value("n1_observation",false),"N1 consumer requires an explicit scalar view/snapshot");
            // Reject malformed/conflicting composite requests before normal camera setters run.
            if(op=="view" && j.value("n1_observation",false))
                gpu_paint_test_require(gpu_paint_test_n1_validate_request(j)==GpuPaintRenderConsumer::Painter,
                    "combined view scalar requires Painter consumer");
            gpu_paint_test_require(!i1_metadata || (op=="state" && !activity_observation),"I1 metadata requires explicit full state");
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
            if(op=="history_recovery") {
                auto& probe=PageHoverTest::history_recovery_for_test();
                const auto action=j.at("action").get<std::string>();
                if(action=="arm") {
                    gpu_paint_test_require(!probe.project && !plater->model().objects.empty(),"invalid recovery probe scope");
                    probe.project=plater->model().id().id;
                } else gpu_paint_test_require(action=="state","unknown history recovery probe action");
                out["history_recovery"]={{"armed",probe.project!=0u},{"injected",probe.injected},{"recovered",probe.recovered}};
            } else if(op=="lookup_fault") {
                // Explicit regression injection at the renderer feedback seam.
                // Never change Page contents, the stroke queue or history.
                gpu_paint_test_require(canvas->make_current_for_postinit(),"lookup fault requires owning GL context");
                const auto* painter=dynamic_cast<const GLGizmoPainterBase*>(manager.get_current());
                const auto* source=painter?GpuPaintReadOnlyAccess::hover_source(*painter,j.value("source_mesh",0)):nullptr;
                gpu_paint_test_require(source && source->paged_store_residency,"lookup fault requires a resident Page");
                const auto view=gpu_paint_mesh_hierarchy_view(*source);
                gpu_paint_test_require(view.resident,"lookup fault requires a current hierarchy view");
                source->hierarchy_lookup_fault_latched=true;
                source->hierarchy_lookup_fault_publication_serial=view.publication_serial;
                source->hierarchy_lookup_fault_working_revision=view.working_revision;
                source->hierarchy_lookup_fault_logical_hash=view.logical_hash;
                ++source->hierarchy_lookup_fault_count;
                out["lookup_fault"]={{"publication_serial",view.publication_serial},
                    {"working_revision",view.working_revision},{"logical_hash",view.logical_hash}};
                canvas->set_as_dirty();canvas->request_extra_frame();
            } else if(op=="page_region_delivery") {
                gpu_paint_test_require(dynamic_cast<GLGizmoPainterBase*>(manager.get_current())!=nullptr,
                    "Page region delivery probe requires a painter");
                if(j.contains("hold")) PageHoverTest::hold_page_region_edit_delivery_for_test()=j.at("hold").get<bool>();
                out["page_region_delivery_held"]=PageHoverTest::hold_page_region_edit_delivery_for_test();
            } else if(op=="history_delivery") {
                auto* painter=dynamic_cast<GLGizmoPainterBase*>(manager.get_current());
                gpu_paint_test_require(painter!=nullptr,"history delivery probe requires a painter");
                auto& probe=PageHoverTest::history_annotation_for_test();
                const auto project=plater->model().id().id;
                const auto source=plater->get_active_snapshot_time();
                if(j.contains("reject_annotation_once")) {
                    probe=j.at("reject_annotation_once").get<bool>() ?
                        PageHoverTest::HistoryAnnotationProbe{painter,project,source} : PageHoverTest::HistoryAnnotationProbe{};
                }
                out["reject_annotation_once"]=probe.matches(painter,project,source);
                if(j.contains("hold")) PageHoverTest::hold_brush_history_delivery_for_test()=j.at("hold").get<bool>();
                if(j.contains("fail_input_retention"))
                    PageHoverTest::fail_brush_history_input_retention_for_test()=j.at("fail_input_retention").get<bool>();
                out["history_delivery_held"]=PageHoverTest::hold_brush_history_delivery_for_test();
            } else if(op=="idle_cold_history") {
                const auto* painter=dynamic_cast<const GLGizmoPainterBase*>(manager.get_current());
                gpu_paint_test_require(painter,"idle cold probe requires an active painter");
                if(j.contains("raw_trigger_bytes"))
                    PageHoverTest::idle_cold_raw_trigger_for_test()=j.at("raw_trigger_bytes").get<uint64_t>();
                if(j.contains("hold_adoption"))
                    PageHoverTest::hold_idle_cold_adoption_for_test()=j.at("hold_adoption").get<bool>();
                out["idle_cold_history"]={{"raw_trigger_bytes",PageHoverTest::idle_cold_raw_trigger_for_test()},
                    {"hold_adoption",PageHoverTest::hold_idle_cold_adoption_for_test()}};
            } else if(op=="history_budget") {
                const auto* painter=dynamic_cast<const GLGizmoPainterBase*>(manager.get_current());
                gpu_paint_test_require(painter && GpuPaintReadOnlyAccess::observe_activity(*painter).at("can_begin").get<bool>(),
                    "history budget probe requires an idle painter");
                const auto* source=GpuPaintReadOnlyAccess::hover_source(*painter,j.value("source_mesh",0));
                const auto owner=source && source->paged_store_residency ? source->paged_store_residency->canonical_store_owner() : nullptr;
                gpu_paint_test_require(bool(owner),"history budget probe requires a canonical owner");
                if(j.contains("bytes"))owner->set_retained_budget(j.at("bytes").get<uint64_t>());
                if(j.contains("hold_delivery"))
                    PageHoverTest::hold_brush_history_delivery_for_test()=j.at("hold_delivery").get<bool>();
                GpuPaintCanonicalStoreShadowReport report;
                owner->retained_report(report);
                out["history_budget"]={{"limit",report.retained_budget_bytes},
                    {"raw_bytes",report.retained_unique_raw_page_block_estimate_bytes},
                    {"current_bytes",report.retained_current_page_estimate_bytes},
                    {"history_bytes",report.history_page_estimate_bytes}};
            } else if(op=="queue_failure") {
                const auto* painter=dynamic_cast<const GLGizmoPainterBase*>(manager.get_current());
                gpu_paint_test_require(painter && GpuPaintReadOnlyAccess::observe_activity(*painter).at("can_begin").get<bool>(),
                    "recovery probe requires an idle painter");
                auto& probe=PageHoverTest::queue_failure_for_test();
                const auto point=j.at("point").get<std::string>();
                gpu_paint_test_require(point=="before_commit" || point=="after_publication", "invalid recovery probe point");
                const auto detail=j.value("detail",std::string("runtime_frontier_capacity"));
                gpu_paint_test_require(detail.size()<probe.detail.size(),"recovery detail too long");
                probe.detail.fill(0);std::copy(detail.begin(),detail.end(),probe.detail.begin());
                probe.point=point=="before_commit" ? PageHoverTest::QueueFailurePoint::BeforeCommit :
                    PageHoverTest::QueueFailurePoint::AfterPublication;
                out["queue_failure_armed"]=true;
            } else if(op=="queue_owner_allocation_fault") {
                const auto* painter=dynamic_cast<const GLGizmoPainterBase*>(manager.get_current());
                gpu_paint_test_require(painter && GpuPaintReadOnlyAccess::observe_activity(*painter).at("can_begin").get<bool>(),
                    "allocation probe requires an idle painter");
                PageHoverTest::queue_owner_allocation_failure_for_test(true);
                out["queue_owner_allocation_fault_armed"]=true;
            } else if(op=="mouse_sequence") {
                // Bounded real wx input in one GUI turn: exercise input policy
                // before the preceding stroke's completion callback can run.
                const auto& events=j.at("events");
                gpu_paint_test_require(events.is_array() && !events.empty() && events.size()<=32,
                    "mouse sequence requires 1..32 events");
                out["mouse_dispatches"]=nlohmann::json::array();
                for(const auto& event:events) {
                    auto input=event;
                    input["request_id"]=j.at("request_id");input["owned"]=true;
                    out["mouse_dispatches"].push_back(gpu_paint_test_mouse(*canvas,input,activity_observation));
                }
                canvas->set_as_dirty();canvas->request_extra_frame();
            } else if(op=="page_fill_probe") {
                const auto action=j.at("action").get<std::string>();
                auto* painter=dynamic_cast<GLGizmoPainterBase*>(manager.get_current());
                if(action=="attach") {
                    gpu_paint_test_require(!gpu_paint_production_draw_probe,"release previous production diagnosis first");
                    gpu_paint_test_require(painter && canvas->make_current_for_postinit(),"production diagnosis requires current painter/context");
                    const auto request=j.at("production_request").get<uint64_t>();
                    auto probe=std::make_shared<PageHoverTest::ProductionDrawProbe>(request,
                        std::filesystem::u8path(j.at("output").get<std::string>()),j.at("roi_gl").get<std::array<int,4>>(),
                        j.value("selection_only",false));
                    gpu_paint_test_require(GpuPaintReadOnlyAccess::observe_page_fill(*painter,request,probe),
                        "production diagnosis requires the current completed/drawn request");
                    gpu_paint_production_draw_probe=std::move(probe);canvas->set_as_dirty();canvas->request_extra_frame();
                } else if(action=="release") {
                    gpu_paint_test_require(canvas->make_current_for_postinit(),"production diagnosis release requires owning context");
                    if(painter)GpuPaintReadOnlyAccess::observe_page_fill(*painter,0,{});
                    if(gpu_paint_production_draw_probe)gpu_paint_production_draw_probe->cancel();
                } else gpu_paint_test_require(action=="state","unsupported production diagnosis action");
                out["page_fill_probe"]=gpu_paint_production_draw_probe?gpu_paint_production_draw_probe->observation():
                    nlohmann::json{{"state","absent"},{"complete",false}};
                if(action=="release")gpu_paint_production_draw_probe.reset();
            } else if(op=="page_hover") {
                gpu_paint_test_require(canvas->make_current_for_postinit(),"hover test requires owning GL context");
                const auto* painter=dynamic_cast<const GLGizmoPainterBase*>(manager.get_current());
                const auto* source=painter?GpuPaintReadOnlyAccess::hover_source(*painter,j.value("source_mesh",0)):nullptr;
                GLint storage_before=0,storage_after=0;
                if(GLAD_GL_VERSION_4_3)glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING,&storage_before);
                out["page_hover"]=PageHoverTest::command(j,source);
                if(GLAD_GL_VERSION_4_3) {
                    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING,&storage_after);
                    gpu_paint_test_require(storage_before==storage_after,"hover test changed production SSBO binding");
                }
            } else
#endif
            if(op=="page_fill") {
                const auto* painter=dynamic_cast<const GLGizmoPainterBase*>(manager.get_current());
                out["page_fill"]=painter?GpuPaintReadOnlyAccess::page_fill(*painter):
                    nlohmann::json{{"production",true},{"attached",false},{"state","inactive"}};
            }
            else if(op=="page_gap") {
                const auto* painter=dynamic_cast<const GLGizmoPainterBase*>(manager.get_current());
                out["page_gap"]=painter?GpuPaintReadOnlyAccess::page_gap(*painter):
                    nlohmann::json{{"production",true},{"attached",false},{"state","inactive"}};
            }
            else if(op=="state") {} // Pure observation; no render/finalization work.
            else if(op=="input_isolation") {
                if(gpu_paint_test_mouse_event_id==wxID_NONE)
                    gpu_paint_test_mouse_event_id=wxWindow::NewControlId();
            }
            else if(op=="render") {canvas->set_as_dirty();canvas->render();}
            else if(op=="select_all") {plater->select_all();canvas->set_as_dirty();canvas->request_extra_frame();}
            else if(op=="view") {
                if(j.contains("direction")) {
                    const auto direction=j.at("direction").get<std::string>();
                    static const std::set<std::string> directions={"front","rear","left","right","top","bottom","iso","iso_front_right","iso_rear_right","iso_rear_left","topfront","plate"};
                    gpu_paint_test_require(directions.count(direction)!=0u,"unsupported camera direction");canvas->select_view(direction);
                }
                const auto fit=j.value("fit",std::string("none"));
                if(fit=="all")canvas->zoom_to_volumes();
                else if(fit=="selection") {gpu_paint_test_require(!canvas->get_selection().is_empty(),"fit_selection requires selection");canvas->zoom_to_selection();}
                else gpu_paint_test_require(fit=="none","unsupported fit mode");
                canvas->set_as_dirty();canvas->request_extra_frame();
                // This same GUI handler arms before its first synchronous frame
                // at the declared new camera, without yielding to wx redraw.
                if(j.value("n1_observation",false))out["snapshot"]=gpu_paint_test_n1_snapshot(*canvas,j);
            } else if(op=="legacy_scene_fallback") {
                // Exercise the real ordinary renderer's cache-miss boundary,
                // as reached when compact drawing declines (e.g. transparency).
                gpu_paint_test_require(!gpu_paint_acceleration_enabled() &&
                    gpu_paint_scene_acceleration_enabled(plater->model().id().id) &&
                    manager.get_current_type()==GLGizmosManager::Undefined && canvas->make_current_for_postinit(),
                    "Legacy fallback probe requires retained scene display and a closed CPU painter");
                std::unique_ptr<GpuPaintModeMemoryPressure> pressure;
                if(j.value("memory_pressure",false)) pressure=std::make_unique<GpuPaintModeMemoryPressure>();
                auto* previous_shader=wxGetApp().get_current_shader();
                auto* shader=wxGetApp().get_shader("gouraud");
                gpu_paint_test_require(shader!=nullptr,"Ordinary scene shader unavailable");
                struct RestoreShader {
                    GLShaderProgram* previous; GLShaderProgram* current;
                    ~RestoreShader() { current->stop_using(); if(previous) previous->start_using(); }
                } restore{previous_shader,shader};
                shader->start_using();
                uint64_t indices=0u; bool found=false;
                for(auto* volume:canvas->get_volumes().volumes) {
                    if(!volume || volume->object_idx()!=j.at("index").get<int>() || volume->is_modifier) continue;
                    found=true;
                    gpu_paint_test_require(volume->mmuseg_models.empty(),"Probe requires an actual legacy cache miss");
                    volume->render();
                    for(const auto& color:volume->mmuseg_models) indices+=color.indices_count();
                }
                gpu_paint_test_require(found,"No visible volume for fallback probe");
                out["legacy_indices"]=indices;
            } else if(op=="select_object") {
                gpu_paint_test_require(manager.get_current_type()==GLGizmosManager::Undefined,
                    "Object selection requires a closed painter");
                const auto index=j.at("index").get<size_t>();
                gpu_paint_test_require(index<plater->model().objects.size(),"Invalid object index");
                canvas->get_selection().add_object(unsigned(index),true);
                manager.refresh_on_off_state();manager.update_data();
                canvas->post_event(SimpleEvent(EVT_GLCANVAS_OBJECT_SELECT));
                canvas->set_as_dirty();canvas->request_extra_frame();
            } else if(op=="object_wall_loops") {
                // A real object option edit between strokes, without synthesizing a snapshot.
                const auto& objects=plater->model().objects;
                gpu_paint_test_require(objects.size()==1 && objects.front(),"expected a single test object");
                if(j.contains("value")) {
                    const int value=j.at("value").get<int>();
                    auto* painter=dynamic_cast<GLGizmoPainterBase*>(manager.get_current());
                    gpu_paint_test_require(value>=1 && value<=10 && canvas->get_selection().get_object_idx()==0 &&
                        painter && painter->get_state()==GLGizmoBase::On &&
                        GpuPaintReadOnlyAccess::observe_activity(*painter).at("can_begin").get<bool>(),
                        "object edit requires an idle painter and its selected object");
                    auto* tab=wxGetApp().model_tabs_list.empty()?nullptr:dynamic_cast<TabPrintModel*>(wxGetApp().get_model_tab());
                    gpu_paint_test_require(tab && tab->has_model_config() && tab->has_key("wall_loops"),
                        "selected object has no wall loops tab");
                    const auto page=tab->get_page(L("Strength"));
                    const auto group=page?page->get_optgroup(L("Walls")):nullptr;
                    gpu_paint_test_require(group!=nullptr,"missing object Walls option group");
                    if(auto* field=tab->get_field("wall_loops"))field->set_value(value,false);
                    group->on_change_OG("wall_loops",value);
                }
                const auto& config=objects.front()->config;
                out["object_wall_loops"]=config.has("wall_loops")?nlohmann::json(config.opt_int("wall_loops")):nlohmann::json(nullptr);
            } else if(op=="gizmo") {
                std::unique_ptr<GpuPaintModeMemoryPressure> pressure;
                if(j.value("memory_pressure",false) || j.contains("cpu_headroom_bytes")) {
                    gpu_paint_test_require(!gpu_paint_acceleration_enabled() &&
                        manager.get_current_type()==GLGizmosManager::Undefined,
                        "CPU entry pressure requires CPU mode and a closed painter");
                    pressure=std::make_unique<GpuPaintModeMemoryPressure>(j.value("cpu_headroom_bytes",uint64_t(0u)));
                }
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
                const bool fail_cpu_selector = j.value("fail_cpu_selector_allocation", false);
                gpu_paint_test_require(!fail_cpu_selector || (!gpu_paint_acceleration_enabled() &&
                    manager.get_current_type()==GLGizmosManager::Undefined), "Expected a closed CPU painter");
                Slic3r::ScopeGuard reset_fault([] { PageHoverTest::fail_cpu_selector_allocation = false; });
                PageHoverTest::fail_cpu_selector_allocation = fail_cpu_selector;
#endif
                const auto name=j.at("target").get<std::string>();auto target=GLGizmosManager::Undefined;
                if(name=="paint")target=GLGizmosManager::MmuSegmentation;
                else if(name=="cut")target=GLGizmosManager::Cut;
                else if(name=="seam")target=GLGizmosManager::Seam;
                else if(name=="support")target=GLGizmosManager::FdmSupports;
                else if(name=="fuzzy")target=GLGizmosManager::FuzzySkin;
                else gpu_paint_test_require(name=="none","unsupported gizmo target");
                if(target==GLGizmosManager::Undefined)target=manager.get_current_type();
                else gpu_paint_test_require(manager.get_current_type()!=target,"target gizmo already active; use target none to close");
                if(target!=GLGizmosManager::Undefined) {
                    auto* gizmo=manager.get_gizmo(target);gpu_paint_test_require(gizmo!=nullptr,"requested actual gizmo unavailable");
                    gpu_paint_test_require(name=="none" || gizmo->is_activable(),"requested actual gizmo not activable");
                    const std::string toolbar_name=gizmo->get_name(false);
                    const int id=canvas->get_main_toolbar_item_id(toolbar_name);
                    gpu_paint_test_require(id>=0,"actual gizmo toolbar item unavailable");
                    // Selection and this click can arrive before wx idle refreshes
                    // the toolbar. Reuse its production enabling callbacks here,
                    // as action preparation; read-only state never refreshes it.
                    auto& toolbar=canvas->getToolBar();toolbar.update_items_state();
                    gpu_paint_test_require(toolbar.is_enabled(),"actual main toolbar is disabled");
                    gpu_paint_test_require(toolbar.is_item_visible(toolbar_name),"actual gizmo toolbar item is hidden");
                    gpu_paint_test_require(!toolbar.is_item_disabled(toolbar_name),"actual gizmo toolbar item is disabled");
                    gpu_paint_test_ui_rects.clear();canvas->force_main_toolbar_left_action(id);
                }
            } else if(op=="dropdown_metrics") {
                out["wx"]=dropdown_metrics(plater);
                out["imgui"]=imgui_dropdown_metrics();
            } else if(op=="nozzle_mirrors") {
                out["nozzle_mirrors"]=NozzleMirrorProbe::run(j);
            } else if(op=="mixed_filament") {
                // Exercise the actual sidebar/dialog button handlers. No manager,
                // palette or paint-state injection is permitted by this driver.
                const auto action=j.value("action",std::string("state"));
                if(action=="component") {
                    const auto name="mixed_filament.component."+std::to_string(j.at("row").get<unsigned>());
                    auto* combo=dynamic_cast<ComboBox*>(wxWindow::FindWindowByName(name));
                    const int selection=j.at("selection");
                    gpu_paint_test_require(combo && combo->IsShownOnScreen() && combo->IsEnabled() &&
                        selection>=0 && selection<static_cast<int>(combo->GetCount()), "invalid visible component selection");
                    combo->SetSelection(selection);
                    wxCommandEvent event(wxEVT_COMBOBOX,combo->GetId());event.SetEventObject(combo);
                    event.SetInt(selection);wxPostEvent(combo,event);
                } else if(action=="replace") {
                    auto* checkbox=dynamic_cast<::CheckBox*>(wxWindow::FindWindowByName("color_decompose.replace_target"));
                    gpu_paint_test_require(checkbox && checkbox->IsShownOnScreen() && checkbox->IsEnabled(),
                        "replace target checkbox must be visible and enabled");
                    const bool value=j.at("value").get<bool>();
                    checkbox->SetValue(value);
                    wxCommandEvent event(wxEVT_TOGGLEBUTTON,checkbox->GetId());
                    event.SetEventObject(checkbox);event.SetInt(value?1:0);wxPostEvent(checkbox,event);
                } else if(action=="delete" || action=="edit") {
                    const auto name=std::string(action=="delete"?"sidebar.delete_mixed_filament.":"sidebar.edit_mixed_filament.")+
                        std::to_string(j.at("stable_id").get<uint64_t>());
                    auto* control=wxWindow::FindWindowByName(name);
                    gpu_paint_test_require(control && control->IsShownOnScreen() && control->IsEnabled(),
                        "mixed filament row control must be visible and enabled");
                    if(action=="edit") Test::Visitor().call_cmd("allow_dialog", "");
                    wxMouseEvent event(action=="delete"?wxEVT_LEFT_DOWN:wxEVT_LEFT_UP);
                    event.SetId(control->GetId());event.SetEventObject(control);wxPostEvent(control,event);
                } else if(action!="state") {
                    const bool physical=action=="add_physical" || action=="remove_physical";
                    const char* name=action=="add_physical"?"sidebar.add_physical_filament":
                        action=="remove_physical"?"sidebar.remove_physical_filament":
                        action=="add"?"sidebar.add_mixed_filament":
                        action=="confirm"?"mixed_filament.confirm":
                        action=="cancel"?"mixed_filament.cancel":nullptr;
                    gpu_paint_test_require(name!=nullptr,"unsupported mixed filament action");
                    auto* button=wxWindow::FindWindowByName(name);
                    gpu_paint_test_require(button && button->IsShownOnScreen() && button->IsEnabled(),
                        "mixed filament button must be visible and enabled");
                    if (!physical)
                        Test::Visitor().call_cmd(action=="add"?"allow_dialog":"ban_dialog", "");
                    if (physical || action=="add") {
                        // Main uses HoverBorderIcon's real mouse-down handler.
                        wxMouseEvent event(wxEVT_LEFT_DOWN);
                        event.SetId(button->GetId()); event.SetEventObject(button);
                        wxPostEvent(button,event);
                    } else {
                        wxCommandEvent event(wxEVT_BUTTON,button->GetId());event.SetEventObject(button);
                        wxPostEvent(button,event);
                    } // Modal dialog runs on the next event-loop turn.
                }
                const auto* presets=wxGetApp().preset_bundle;
                out["mixed_filament"]={{"physical",presets->filament_presets.size()},
                    {"virtual",presets->mixed_filaments.virtual_count()},
                    {"physical_presets",presets->filament_presets},
                    {"colors",plater->get_extruder_colors_from_plater_config()}};
                if (j.value("inspect_sidebar", false)) {
                    const auto& sidebar = plater->sidebar();
                    gpu_paint_test_require(sidebar.IsShownOnScreen() && !sidebar.IsFrozen(), "settings sidebar unavailable");
                    const wxRect rect = sidebar.GetScreenRect();
                    const wxPoint center(rect.x + rect.width / 2, rect.y + rect.height / 2);
                    gpu_paint_test_require(sidebar.IsDescendant(wxFindWindowAtPoint(center)), "settings sidebar still covered");
                    out["mixed_filament"]["sidebar"] = {rect.x, rect.y, rect.width, rect.height};
                    out["mixed_filament"]["printer"] = presets->printers.get_selected_preset_name();
                }
                if (j.value("inspect_cards", false)) {
                    auto* panel=dynamic_cast<::FilamentPanel*>(plater->sidebar().filament_panel());
                    gpu_paint_test_require(panel!=nullptr,"filament panel unavailable");
                    auto& cards=out["mixed_filament"]["cards"]=nlohmann::json::array();
                    const auto items=panel->get_filament_items();
                    if (!items.empty()) {
                        const auto* viewport=items.front()->GetParent()->GetParent();
                        const wxSize size=viewport->GetClientSize();
                        out["mixed_filament"]["viewport"]={size.x,size.y,viewport->GetVirtualSize().y};
                    }
                    for (const auto* item:items) {
                        const wxRect rect=item->GetRect();
                        cards.push_back({rect.x, rect.y, rect.width, rect.height});
                    }
                }
                auto& rows=out["mixed_filament"]["rows"]=nlohmann::json::array();
                size_t virtual_id=presets->filament_presets.size();
                for(const auto& row:presets->mixed_filaments.mixed_filaments()) {
                    if(!row.occupies_virtual_slot()) continue;
                    rows.push_back({{"stable_id",row.stable_id},{"virtual_id",++virtual_id},
                        {"component_a",row.component_a},{"component_b",row.component_b},
                        {"missing",row.has_missing_component()}});
                }
                const auto* confirm=wxWindow::FindWindowByName("mixed_filament.confirm");
                out["mixed_filament"]["dialog_open"]=confirm && confirm->IsShownOnScreen();
                if(confirm && confirm->IsShownOnScreen()) {
                    auto* dialog=dynamic_cast<MixedFilamentDialog*>(wxGetTopLevelParent(const_cast<wxWindow*>(confirm)));
                    gpu_paint_test_require(dialog!=nullptr,"visible mixed dialog has wrong type");
                    const auto result=dialog->get_result();
                    out["mixed_filament"]["dialog"]={{"mode","manual"},
                        {"components",result.components},{"ratios",result.ratios},
                        {"confirm_enabled",confirm->IsEnabled()}};
                    auto& geometry=out["mixed_filament"]["dialog"]["geometry"]=nlohmann::json::object();
                    for(const char* suffix:{"ratio","summary","preview","materials_label"}) {
                        const auto* control=wxWindow::FindWindowByName(
                            wxString::FromUTF8((std::string("mixed_filament.")+suffix).c_str()),dialog);
                        geometry[suffix]={{"present",control!=nullptr}};
                        if(control) {
                            const wxRect rect=control->GetScreenRect();
                            geometry[suffix].update({{"visible",control->IsShownOnScreen()},
                                {"x",rect.x},{"y",rect.y},{"width",rect.width},{"height",rect.height}});
                        }
                    }
                }
                // Read only: these are the actual Model assignments after the
                // production replacement/Undo path, never manufactured paint.
                const auto observe_config=[](const ModelConfig& config) {
                    nlohmann::json result=nlohmann::json::object();
                    for(const char* key:{"extruder","wall_filament",
                            "sparse_infill_filament","solid_infill_filament","support_filament","support_interface_filament"})
                        if(config.has(key))result[key]=config.opt_int(key);
                    return result;
                };
                auto& assignments=out["mixed_filament"]["model_assignments"]=nlohmann::json::array();
                for(const auto* object:plater->model().objects) {
                    nlohmann::json observed={{"config",observe_config(object->config)},
                        {"volumes",nlohmann::json::array()},{"ranges",nlohmann::json::array()}};
                    for(const auto* volume:object->volumes) {
                        std::vector<unsigned> states;
                        const auto& used=volume->mmu_segmentation_facets.get_data().used_states;
                        for(size_t i=0;i<used.size();++i)if(used[i])states.push_back(static_cast<unsigned>(i));
                        observed["volumes"].push_back({{"config",observe_config(volume->config)},{"paint_states",states},
                            {"paint_hash",gpu_paint_test_annotation_hash(volume->mmu_segmentation_facets.get_data())}});
                    }
                    for(const auto& range:object->layer_config_ranges)observed["ranges"].push_back(observe_config(range.second));
                    assignments.push_back(std::move(observed));
                }
            } else if(op=="key") {
                gpu_paint_test_require(j.at("event")=="press" && j.at("key")=="return" &&
                    j.at("alt")==true && j.at("shift")==true && j.at("control")==false && j.at("owned")==true,
                    "only owned Alt+Shift+Return is supported");
                const bool before=plater->is_show_wireframe();
                auto* window=canvas->get_wxglcanvas();window->SetFocus();
                const auto started=PaintProfiling::timestamp_us();
                for(const auto type:{wxEVT_KEY_DOWN,wxEVT_KEY_UP}) {
                    wxKeyEvent event(type);event.m_keyCode=WXK_RETURN;
                    event.SetAltDown(true);event.SetShiftDown(true);event.SetControlDown(false);
                    event.SetId(window->GetId());event.SetEventObject(window);
                    window->GetEventHandler()->ProcessEvent(event);
                }
                out["key_dispatch"]={{"schema","native_wx_key_dispatch_v1"},{"clock","steady_clock_us"},
                    {"native_pid",uint64_t(wxGetProcessId())},{"event","press"},{"key","return"},
                    {"alt",true},{"shift",true},{"control",false},{"owned",true},{"owned_event",true},
                    {"started_us",started},{"finished_us",PaintProfiling::timestamp_us()},
                    {"wireframe_before",before},{"wireframe_after",plater->is_show_wireframe()}};
            } else if(op=="mouse") {
                auto dispatch=gpu_paint_test_mouse(*canvas,j,activity_observation);
                if(activity_observation)out["mouse_dispatch"]=std::move(dispatch);
            }
            else if(op=="ui") {
                const auto* painter=dynamic_cast<GLGizmoPainterBase*>(manager.get_current());
                gpu_paint_test_require(painter && painter->get_state()==GLGizmoBase::On,"paint UI is not active");
                const auto id=j.at("id").get<std::string>();const auto found=gpu_paint_test_ui_rects.find(id);
                gpu_paint_test_require(found!=gpu_paint_test_ui_rects.end() && found->second.enabled,"current enabled paint item rectangle required");
                const double xf=j.value("x_fraction",.5),yf=j.value("y_fraction",.5);
                gpu_paint_test_require(std::isfinite(xf)&&std::isfinite(yf)&&xf>=0.&&xf<=1.&&yf>=0.&&yf<=1.,
                    "UI fractions must lie inside the current recorded item");
                auto mouse=j;
                mouse["x"]=int(std::lround(found->second.left+(found->second.right-found->second.left-1.f)*xf));
                mouse["y"]=int(std::lround(found->second.top+(found->second.bottom-found->second.top-1.f)*yf));
                auto dispatch=gpu_paint_test_mouse(*canvas,mouse,activity_observation);
                if(activity_observation)out["mouse_dispatch"]=std::move(dispatch);
            } else if(op=="snapshot") {
                if(j.value("n1_observation",false)) {
                    out["snapshot"]=gpu_paint_test_n1_snapshot(*canvas,j);
                } else {
                const boost::filesystem::path prefix(j.at("prefix").get<std::string>());
                gpu_paint_test_require(prefix.is_absolute() && boost::filesystem::is_directory(prefix.parent_path()),
                    "snapshot prefix requires an existing absolute test artifact directory");
                const std::string rgba_path=prefix.string()+".rgba8",depth_path=prefix.string()+".depth-f32";
                gpu_paint_test_require(!boost::filesystem::exists(rgba_path)&&!boost::filesystem::exists(depth_path),
                    "snapshot artifacts must be new");
                if(j.value("depth_observation",false)) {
                    const auto model_depth_path=prefix.string()+".M.depth-f32";
                    gpu_paint_test_require(!boost::filesystem::exists(model_depth_path),"M artifact must be new");
                    out["snapshot"]=gpu_paint_test_depth_snapshot(*canvas,j,rgba_path,depth_path,model_depth_path);
                } else {
                auto result=std::make_shared<nlohmann::json>();
                canvas->gpu_paint_test_capture_frame([result,canvas,rgba_path,depth_path](uint64_t serial){
                    const auto size=canvas->get_canvas_size();const int width=size.get_width(),height=size.get_height();
                    gpu_paint_test_require(width>0&&height>0&&width<=8192&&height<=8192,"bounded real snapshot dimensions required");
                    GLint old_read=0,old_buffer=0,old_pack=0,draw=0;
                    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&old_read);glGetIntegerv(GL_READ_BUFFER,&old_buffer);
                    glGetIntegerv(GL_PACK_ALIGNMENT,&old_pack);glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&draw);
                    Slic3r::ScopeGuard restore([&]{glBindFramebuffer(GL_READ_FRAMEBUFFER,GLuint(old_read));
                        glReadBuffer(GLenum(old_buffer));glPixelStorei(GL_PACK_ALIGNMENT,old_pack);});
                    glBindFramebuffer(GL_READ_FRAMEBUFFER,GLuint(draw));glReadBuffer(draw?GL_COLOR_ATTACHMENT0:GL_BACK);
                    glPixelStorei(GL_PACK_ALIGNMENT,1);
                    std::vector<unsigned char> rgba(size_t(width)*height*4u);
                    std::vector<float> depth(size_t(width)*height);
                    glReadPixels(0,0,width,height,GL_RGBA,GL_UNSIGNED_BYTE,rgba.data());
                    glReadPixels(0,0,width,height,GL_DEPTH_COMPONENT,GL_FLOAT,depth.data());
                    const auto error=glGetError();
                    gpu_paint_test_require(error==GL_NO_ERROR,"actual pre-swap frame readback reported a GL error");
                    std::ofstream color(rgba_path,std::ios::binary),z(depth_path,std::ios::binary);
                    color.write(reinterpret_cast<const char*>(rgba.data()),std::streamsize(rgba.size()));
                    z.write(reinterpret_cast<const char*>(depth.data()),std::streamsize(depth.size()*sizeof(float)));
                    gpu_paint_test_require(bool(color)&&bool(z),"snapshot files were not completely written");
                    *result={{"schema","actual_gui_preswap_rgba8_depth_f32_v1"},{"frame_serial",serial},
                        {"width",width},{"height",height},{"row_origin","bottom_left"},{"draw_framebuffer",draw},
                        {"rgba_path",rgba_path},{"depth_path",depth_path},{"readback_in_performance_measurement",false}};
                });
                canvas->set_as_dirty();canvas->render();
                canvas->gpu_paint_test_capture_frame({});
                gpu_paint_test_require(!result->is_null(),"actual frame did not reach the pre-swap capture point");
                out["snapshot"]=*result;
                }
                }
            } else if(op=="undo" || op=="redo") {
                const bool redo=op=="redo";
                gpu_paint_test_require((redo?plater->can_redo():plater->can_undo()) || manager.queued_paint_history_available(redo),"actual application history is unavailable");
                std::unique_ptr<GpuPaintModeCancelFilter> cancel;
                if(j.value("cancel_conversion",false))cancel=std::make_unique<GpuPaintModeCancelFilter>("paint_history_conversion");
                if(redo)plater->redo();else plater->undo();
                if(cancel)out["conversion_cancel_clicked"]=cancel->clicked;
            } else if(op=="acceleration") {
                gpu_paint_test_require(plater->model().objects.empty() && manager.get_current_type()==GLGizmosManager::Undefined &&
                    gpu_paint_project_page_state(plater->model().id().id)==GpuPaintProjectPageState::NotRequired,
                    "master switch requires an empty project, closed gizmo and no pending publication");
                gpu_paint_set_acceleration_enabled(j.at("enabled").get<bool>());
            } else if(op=="preparation") {
                auto* dialog = dynamic_cast<wxDialog*>(wxWindow::FindWindowByName("gpu_paint_preparation"));
                auto* button = dialog ? dialog->FindWindow("gpu_paint_preparation_cancel") : nullptr;
                const auto action = j.value("action", std::string("state"));
                if (action == "cancel") {
                    gpu_paint_test_require(button && button->IsEnabled(), "no cancellable production preparation dialog");
                    wxCommandEvent event(wxEVT_BUTTON, button->GetId());
                    event.SetEventObject(button);
                    button->GetEventHandler()->ProcessEvent(event);
                } else gpu_paint_test_require(action == "state", "unknown preparation action");
                auto& prep = out["preparation"];
                prep = {{"open",button != nullptr},{"cancel_enabled",button && button->IsEnabled()},
                        {"visible",dialog && dialog->IsShownOnScreen()}, {"dark",wxGetApp().dark_mode()}};
                if (dialog) {
                    const auto size = dialog->ToDIP(dialog->GetSize());
                    prep["width_dip"] = size.x;
                    prep["height_dip"] = size.y;
                    prep["title"] = into_u8(dialog->GetTitle());
                    prep["background"] = into_u8(dialog->GetBackgroundColour().GetAsString(wxC2S_HTML_SYNTAX));
#ifdef __WXMSW__
                    prep["window_handle"] = reinterpret_cast<uintptr_t>(dialog->GetHandle());
#endif
                }
            } else if(op=="preferences") {
                auto* checkbox=dynamic_cast<::CheckBox*>(wxWindow::FindWindowByName("preferences.enable_gpu_paint"));
                const auto action=j.value("action",std::string("state"));
                if(action=="open") {
                    gpu_paint_test_require(!checkbox,"preferences are already open");
#ifdef __APPLE__
                    const auto code = j.value("simulate_mac_issue", std::string{});
                    const bool unsupported = !code.empty() || j.value("simulate_unsupported", false);
                    const auto issue = code.empty() ? MacPaintIssue::NoDevice : mac_paint_issue_from_code(code);
                    gpu_paint_test_require(code.empty() || code == mac_paint_issue_code(issue),
                                           "unknown macOS paint issue");
#else
                    const bool unsupported=j.value("simulate_unsupported",false);
#endif
                    gpu_paint_test_require(!unsupported || (plater->model().objects.empty() &&
                        manager.get_current_type()==GLGizmosManager::Undefined),
                        "capability simulation requires an empty owned test project");
                    Test::Visitor().call_cmd("allow_dialog", "");
#ifdef __APPLE__
                    wxGetApp().CallAfter([unsupported, issue] {
                        const auto previous = gpu_paint_preference_issue;
                        Slic3r::ScopeGuard restore([previous] { gpu_paint_preference_issue = previous; });
                        if (unsupported) gpu_paint_preference_issue = issue;
#else
                    wxGetApp().CallAfter([unsupported] {
                        // Scope the simulated driver capability to this test-owned modal dialog.
                        const int previous=GLAD_GL_VERSION_4_3;
                        if(unsupported)GLAD_GL_VERSION_4_3=0;
#endif
                        wxGetApp().open_preferences();
#ifndef __APPLE__
                        GLAD_GL_VERSION_4_3=previous;
#endif
                        Test::Visitor().call_cmd("ban_dialog", "");
                    });
                } else if(action=="toggle") {
                    gpu_paint_test_require(checkbox,"preferences checkbox is not open");
                    if(checkbox->IsEnabled()) {
                        std::unique_ptr<GpuPaintModeMemoryPressure> pressure;
                        if(j.value("memory_pressure",false)) {
                            gpu_paint_test_require(checkbox->GetValue() && gpu_paint_acceleration_enabled(),
                                "memory pressure injection requires a GPU-to-CPU conversion");
                            pressure=std::make_unique<GpuPaintModeMemoryPressure>();
                        }
                        std::unique_ptr<GpuPaintModeCancelFilter> cancel;
                        if(j.value("cancel_conversion",false))cancel=std::make_unique<GpuPaintModeCancelFilter>();
                        checkbox->SetValue(!checkbox->GetValue());
                        wxCommandEvent event(wxEVT_TOGGLEBUTTON,checkbox->GetId());
                        event.SetEventObject(checkbox);event.SetInt(checkbox->GetValue());
                        checkbox->GetEventHandler()->ProcessEvent(event);
                        if(cancel)out["conversion_cancel_clicked"]=cancel->clicked;
                        if(pressure)out["conversion_memory_warnings"]=pressure->warnings;
                    }
                } else if(action=="close") {
                    gpu_paint_test_require(checkbox,"preferences checkbox is not open");
                    wxGetTopLevelParent(checkbox)->Close();checkbox=nullptr;
                } else if(action=="prepare") {
                    gpu_paint_test_require(!checkbox && preview_pref,"return to Prepare from Preview with preferences closed");
                    wxGetApp().mainframe->select_tab(size_t(MainFrame::tp3DEditor));
                } else gpu_paint_test_require(action=="state","unknown preferences test action");
                auto* hint=checkbox?wxWindow::FindWindowByName("preferences.gpu_paint_pending",checkbox->GetParent()):nullptr;
                out["preferences"]={{"open",checkbox!=nullptr},{"preview",plater->is_preview_shown()},
                    {"pending_hint",hint && hint->IsShown()},
                    {"can_apply_now",plater->can_change_gpu_paint_mode() &&
                        !gpu_paint_project_page_compatibility_pending(plater->model().id().id)},
                    {"requested",wxGetApp().app_config->get_bool("enable_gpu_paint")},
                    {"session_enabled",gpu_paint_acceleration_enabled()}};
                if(checkbox) {
                    out["preferences"].update({{"enabled",checkbox->IsEnabled()},
                        {"checked",checkbox->GetValue()},{"tooltip",into_u8(checkbox->GetToolTipText())}});
                    auto* label=wxWindow::FindWindowByLabel(_L("GPU-accelerated painting"),checkbox->GetParent());
                    gpu_paint_test_require(label,"GPU painting preference label is missing");
                    const auto color=label->GetForegroundColour();
                    out["preferences"]["label"]={{"enabled",label->IsEnabled()},
                        {"foreground",{color.Red(),color.Green(),color.Blue()}},
                        {"font",into_u8(label->GetFont().GetNativeFontInfoDesc())}};
#if defined(__APPLE__) || defined(_WIN32)
                    auto* reason = wxWindow::FindWindowByName("preferences.gpu_paint_unavailable", checkbox->GetParent());
                    auto& settings = out["preferences"];
                    settings["unavailable_hint"] = reason && reason->IsShown();
                    if (reason) {
                        const auto rect = [](wxWindow* win) {
                            const auto r = win->GetScreenRect();
                            return nlohmann::json::array({r.x, r.y, r.width, r.height});
                        };
                        settings["unavailable_text"] = into_u8(reason->GetLabel());
                        settings["unavailable_detail"] = into_u8(reason->GetToolTipText());
                        settings["unavailable_text_width"] = reason->GetTextExtent(reason->GetLabel()).x;
                        settings["unavailable_rect"] = rect(reason);
                        settings["label_rect"] = rect(label);
                        settings["dialog_rect"] = rect(wxGetTopLevelParent(checkbox));
                    }
#endif
                }
            } else if(op=="slice_admission") {
                auto* painter=dynamic_cast<GLGizmoPainterBase*>(manager.get_current());
                std::vector<SurfacePaintCompatibilityBarrierToken> tokens;
                gpu_paint_test_require(painter && painter->acquire_gpu_paint_hierarchy_compatibility_barriers(
                    GpuPaintHierarchyCompatibilityConsumer::Slice, &tokens, false)==GpuPaintHierarchyCompatibilityAdmission::Ready,
                    "current paint was not ready for slicing");
                out["slice_tokens"]=nlohmann::json::array();
                for(const auto& token:tokens)
                    out["slice_tokens"].push_back({{"volume_id",token.volume_id},{"commit_revision",token.commit_revision}});
            } else if(op=="project_save") {
                const auto action=j.value("action",std::string("state"));
                const bool generic_export=action=="export_generic_3mf";
                const bool recovery=action=="test_prepare_failure";
                if(action=="start" || generic_export || recovery) {
                    const auto path=from_u8(j.at("path").get<std::string>());
                    const auto target=into_path(path);
                    const bool save_as=recovery || generic_export || j.value("save_as",true);
                    gpu_paint_test_require(target.is_absolute() && target.extension()==".3mf" &&
                        (!boost::filesystem::exists(target) || (!save_as && gpu_paint_test_project_save_dialog &&
                            gpu_paint_test_project_save_dialog->path==path && plater->get_project_filename(".3mf")==path)),
                        "project Save requires a new test artifact or its own previous Save As result");
                    auto dialog=std::make_unique<GpuPaintTestProjectSaveDialog>();
                    dialog->path=path;
                    dialog->cancel=j.value("cancel",false);
                    if(recovery) dialog->recovery_choice=j.value("retry",false)?wxID_YES:wxID_NO;
                    gpu_paint_test_project_save_dialog=std::move(dialog);
                    gpu_paint_test_project_save_dialog->Register();
                    // Deliberately do not wrap this in defer_gizmo_action:
                    // doing so would hide a missing preflight in the menu entry.
                    if(recovery) {
                        // DPIDialog otherwise skips ShowModal before wxModalDialogHook is called.
                        if(Test::Visitor().call_cmd("is_ban_dialog", "")=="y") {
                            gpu_paint_test_project_save_dialog->restore_dialog_ban=true;
                            Test::Visitor().call_cmd("allow_dialog", "");
                        }
                        // Refuse the first write without exhausting memory. Only an
                        // explicit choice in the real recovery dialog may retry.
                        out["initial_result"]=plater->gpu_paint_project_save().start(*plater,[plater] {
                            plater->gpu_paint_project_save().notify_prepare_failure();
                            return wxID_CANCEL;
                        },[](Plater& owner) { owner.save_project_nogcode(true,FT_PROJECT); });
                    } else if(generic_export) plater->export_core_3mf();
                    else out["initial_result"]=plater->save_project_nogcode(save_as,FT_PROJECT);
                } else if(action=="release") {
                    gpu_paint_test_project_save_dialog.reset();
                } else gpu_paint_test_require(action=="state","unsupported project Save test action");
                if(gpu_paint_test_project_save_dialog) {
                    out["project_save"]={{"file_dialogs",gpu_paint_test_project_save_dialog->file_dialogs},
                        {"recovery_dialogs",gpu_paint_test_project_save_dialog->recovery_dialogs},
                        {"unexpected_dialogs",gpu_paint_test_project_save_dialog->unexpected_dialogs},
                        {"project_filename",into_u8(plater->get_project_filename(".3mf"))},
                        {"project_dirty",plater->is_project_dirty()}};
                }
            } else if(op=="export_generic_3mf") {
                const auto path = from_u8(j.at("path").get<std::string>());
                const auto target = into_path(path);
                gpu_paint_test_require(target.is_absolute() && target.extension()==".3mf" &&
                    !boost::filesystem::exists(target),"Generic 3MF requires a new absolute test artifact path");
                plater->export_core_3mf(path);
            } else if(op=="save") {
                const boost::filesystem::path path(j.at("path").get<std::string>());
                gpu_paint_test_require(path.is_absolute() && !boost::filesystem::exists(path),"save requires a new absolute test artifact path");
                const auto request_id=j.at("request_id").get<std::string>();
                if(j.value("normal_save_action",false)) {
                    const uint64_t project_id=plater->model().id().id;
                    const auto claimed=std::make_shared<std::atomic<bool>>(false);
                    // Claim before any export so duplicate continuations can
                    // neither write twice nor produce duplicate replies.
                    const auto finish=[out,path,request_id,project_id,plater,canvas,claimed,activity_observation](bool deferred) {
                        if(claimed->exchange(true,std::memory_order_acq_rel))return;
                        auto reply=out;
                        try {
                            gpu_paint_test_require(wxGetApp().plater()==plater && plater->model().id().id==project_id &&
                                gpu_paint_test_canvas()==canvas,"deferred Save no longer belongs to this project/canvas");
                            const bool closed=canvas->get_gizmos_manager().get_current_type()==GLGizmosManager::Undefined;
                            gpu_paint_test_require(!deferred || closed,"public deferred Save did not finish its normal gizmo close");
                            PaintProfiling::log_info([&](auto& log){log<<"phase=gpu_paint_test_save_action result=admitted request_id="
                                <<request_id<<" project_id="<<project_id<<" deferred="<<deferred<<" logical_gizmo_closed="<<closed;});
                            reply["save_result"]=gpu_paint_test_export_save(*plater,path,request_id);
                            reply["saved_path"]=path.string();reply["normal_save_action"]=true;
                            reply["save_action_deferred"]=deferred;
                            if(activity_observation)reply["activity"]=gpu_paint_test_activity(*canvas);
                            else reply["state"]=gpu_paint_test_state(*canvas);
                            reply["completion"]="actual production Save completed; archive confirmed";
                        } catch(const std::exception& e) {reply["ret"]=1;reply["error"]=e.what();}
                          catch(...) {reply["ret"]=1;reply["error"]="unknown exception while completing test Save";}
                        Test::Visitor().call_cmd("cmd_respone",reply.dump(-1,' ',true));
                    };
                    const auto fail_setup=[out,claimed](const std::string& reason) {
                        if(claimed->exchange(true,std::memory_order_acq_rel))return;
                        auto reply=out;reply["ret"]=1;reply["error"]=reason;
                        Test::Visitor().call_cmd("cmd_respone",reply.dump(-1,' ',true));
                    };
                    PaintProfiling::log_info([&](auto& log){log<<"phase=gpu_paint_test_save_action result=requested request_id="
                        <<request_id<<" project_id="<<project_id<<" source_snapshot_time="<<plater->get_active_snapshot_time();});
                    try {
                        // This is the same public preflight used by save_project.
                        // It owns project/canvas/gizmo lifetime and normal close.
                        // Cancellation without a continuation is a client timeout,
                        // never a pending-success reply or a second save request.
                        if(plater->defer_gizmo_action([finish]{finish(true);}))return;
                        finish(false);
                    } catch(const std::exception& e) {fail_setup(e.what());}
                      catch(...) {fail_setup("unknown exception while deferring test Save");}
                    return; // The completion owns the unique real response.
                }
                out["save_result"]=gpu_paint_test_export_save(*plater,path,request_id);
                out["saved_path"]=path.string();
            } else if(op=="quit") {
                gpu_paint_test_require(manager.get_current_type()==GLGizmosManager::Undefined &&
                    gpu_paint_project_page_state(plater->model().id().id)==GpuPaintProjectPageState::NotRequired,
                    "close gizmo and settle project publication before orderly test quit");
                gpu_paint_test_require(plater->new_project(true,true)!=wxID_CANCEL,"test project reset cancelled orderly quit");
                wxGetApp().CallAfter([](){if(wxGetApp().mainframe)wxGetApp().mainframe->Close(false);});
            } else throw std::runtime_error("unsupported gpu_paint_test operation");
            // Do not inspect or render the hidden Prepare canvas during Preview.
            if(op=="quit") out["quit_requested"]=true;
            else if(!preview_pref) {
                if(activity_observation)out["activity"]=gpu_paint_test_activity(*canvas);
                else out["state"]=gpu_paint_test_state(*canvas,i1_metadata);
            }
            out["completion"]="submitted; poll read-only state for actual settlement";
        } catch(const std::exception& e) {out["ret"]=1;out["error"]=e.what();}
        Test::Visitor().call_cmd("cmd_respone",out.dump(-1,' ',true));
    });
    return -1;
}
