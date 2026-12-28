// Region tools submit intent to the same ordered transaction owner as brushes.
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "QueuedInputPolicy.hpp"
#include "LegacyEditPolicy.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosCommon.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/Utils/UndoRedo.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/Selection.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PagedStoreResidency.hpp"

namespace Slic3r::GUI {
bool GLGizmoPainterBase::enqueue_gpu_region_operation(GpuPaintOperationKind kind,
    int mesh_idx, const Vec3f& hit, int facet, uint32_t target)
{
    // Button-triggered gap/reset actions bypass on_mouse(). Returning handled
    // prevents their CPU fallback from starting another edit while busy.
    if (!gpu_paint_input_activity().can_begin()) return true;
    if (mesh_idx >= 0 && size_t(mesh_idx) < m_gpu_paint_entry_cpu_meshes.size() &&
        m_gpu_paint_entry_cpu_meshes[size_t(mesh_idx)]) return false;
    cancel_gpu_paint_page_preparation("region_operation");
    const bool support_or_fuzzy = get_painter_type() == PainterGizmoType::FDM_SUPPORTS ||
        get_painter_type() == PainterGizmoType::FUZZY_SKIN;
    const bool smart = kind == GpuPaintOperationKind::Fill && m_tool_type == ToolType::SMART_FILL && support_or_fuzzy;
    const bool clear = kind == GpuPaintOperationKind::ClearAll &&
        (support_or_fuzzy || get_painter_type() == PainterGizmoType::SEAM);
    const bool triangle = kind == GpuPaintOperationKind::Triangle &&
        gpu_paint_page_triangle_supported(gpu_paint_annotation_target());
    const bool gap = kind == GpuPaintOperationKind::GapFill &&
        get_painter_type() == PainterGizmoType::FDM_SUPPORTS;
    if (kind == GpuPaintOperationKind::Brush ||
        (!smart && !clear && !triangle && !gap && get_painter_type() != PainterGizmoType::MMU_SEGMENTATION) ||
        !m_gpu_paint_acceleration.available() || !m_gpu_paint_config.gpu_first_enabled ||
        !m_gpu_paint_stroke_config.gpu_stroke_enabled ||
        gpu_paint_requested_hierarchy_rollout_stage() != GpuPaintHierarchyRolloutStage::HierarchyAuthority)
        return false;
    const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const int instance = m_parent.get_selection().get_instance_idx();
    if (!object || object->id() != m_old_mo_id || instance < 0 || size_t(instance) >= object->instances.size() ||
        mesh_idx < 0 || size_t(mesh_idx) >= m_triangle_selectors.size()) return false;
    // Fill and Triangle edit only the hit volume; gap/reset still need an all-volume transaction.
    const bool mmu_fill = kind == GpuPaintOperationKind::Fill &&
        get_painter_type() == PainterGizmoType::MMU_SEGMENTATION;
    if (m_triangle_selectors.size() != 1 && !mmu_fill && !smart && !triangle) return false;
    if (kind == GpuPaintOperationKind::GapFill && gpu_page_fill_available(mesh_idx) && !gpu_page_gap_ready())
        return true; // Pending/rejected global analysis cannot authorize a selector fallback.
    if (m_gpu_paint_history_reconcile_retry_pending ||
        m_gpu_paint_queue.capturing || m_gpu_paint_queue_deactivation ||
        m_gpu_paint_deferred_deactivation)
        return true;
    if (m_gpu_paint_stroke_session.active && !gpu_paint_finalization_active()) return true;
    if (m_gpu_paint_queue.failed)
        return true;
    const ModelVolume* volume = nullptr;
    int part = 0;
    for (const auto* v : object->volumes) if (v->is_model_part() && part++ == mesh_idx) { volume = v; break; }
    if (!volume || !hit.allFinite() || !surface_paint_state_code_is_valid(target)) return false;
    const auto* mi = object->instances[instance];
    Transform3d transform = mi->get_transformation().get_matrix() * volume->get_matrix();
    if (m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView) {
        transform = mi->get_assemble_transformation().get_matrix() * volume->get_matrix();
        transform.translate(volume->get_transformation().get_offset() * (GLVolume::explosion_ratio - 1.0) +
            mi->get_offset_to_assembly() * (GLVolume::explosion_ratio - 1.0));
    }
    const auto clip = get_clipping_plane_in_volume_coordinates(transform);
    // SMART_FILL freezes overhang filtering with its source-face predicate.
    if (kind == GpuPaintOperationKind::Fill &&
        !gpu_paint_fill_region_input_supported(clip, !smart && overhang_filter_active())) return false;
    if (kind == GpuPaintOperationKind::Triangle && !gpu_page_fill_available(mesh_idx)) return false;
    if (!m_parent.make_current_for_postinit()) return false;
    // Reseed a previous completed CPU edit exactly as entering a brush does.
    const auto saved_tool = m_tool_type;
    const auto saved_cursor = m_cursor_type;
    m_tool_type = ToolType::BRUSH; m_cursor_type = TriangleSelector::SPHERE;
    ensure_gpu_paint_mesh_resources(); ensure_gpu_paint_stroke_resources();
    resume_gpu_paint_legacy_import_for_edit();
    m_tool_type = saved_tool; m_cursor_type = saved_cursor;
    if (m_gpu_paint_entry_conversion_active) return true;
    if (triangle && prepare_gpu_page_triangle_source(mesh_idx) == GpuPaintPageResidencyTransitionStatus::Rejected)
        return false;
    const auto* resources = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    const auto* owner = gpu_paint_stroke_mesh(mesh_idx);
    if (!resources || !owner) return false;
    const auto residency = resources->paged_store_residency != nullptr ?
        resources->paged_store_residency : resources->page_authority_residency_pending;
    const auto page_owner = residency != nullptr ?
        residency->canonical_store_owner() : nullptr;
    const auto baseline = page_owner ? page_owner->current_page_baseline() : GpuPaintCanonicalPageBaseline{};
    // A freshly imported or restored Store projection can precede the first
    // Page edit. Preserve that exact predecessor for Undo instead of letting
    // the legacy reset discard its owner and start a new, empty history.
    const bool clear_published_store = kind == GpuPaintOperationKind::ClearAll && page_owner &&
        baseline.receipt && baseline.receipt->provenance() == GpuPaintCanonicalPageReceiptProvenance::CanonicalStoreProjection &&
        !page_owner->page_authority_circuit_broken() && baseline.valid() &&
        !gpu_paint_target_annotation(*volume).empty() &&
        gpu_paint_page_publication_current(*volume, *owner, page_owner, baseline);
    const bool page_source_available = clear_published_store ||
        (page_owner && page_owner->page_authority_active() && baseline.valid());
    if (kind == GpuPaintOperationKind::ClearAll && !page_source_available) {
        // Store/legacy reset is a valid in-tool operation. Record its exact
        // admission reason separately from Page publication or Scene exit.
        const auto value = page_owner ? page_owner->current() : nullptr;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_region_queue result=legacy_reset"
                << " reason=no_active_page_authority volume_id=" << volume->id().id
                << " owner_kind=" << (value ? unsigned(value->kind()) : 0u)
                << " page_authority_active=" << (page_owner && page_owner->page_authority_active())
                << " store_initialized=" << owner->sparse_hierarchy_store.initialized
                << " scene_handoff_required=0";
        });
        return false;
    }
    // Receipt-free default Page is an exact source, but is not edited Page
    // authority yet. Admit Triangle against it without weakening ClearAll or
    // legacy/import history guards. resolve_fill waits for the same residency.
    const auto* mirror = m_cpu_facet_state_mirror ? m_cpu_facet_state_mirror->mesh(mesh_idx) : nullptr;
    const bool triangle_default = triangle && page_owner && !page_owner->page_authority_circuit_broken() &&
        baseline.valid() && !baseline.receipt && baseline.root_count == resources->source_facet_count &&
        baseline.revision.mesh_revision == resources->mesh_revision &&
        baseline.revision.domain_revision == resources->domain_revision && mirror &&
        baseline.revision.commit_revision == mirror->commit_revision;
    if (!owner->sparse_hierarchy_store.initialized && !page_source_available && !triangle_default)
        return false;
    if ((kind == GpuPaintOperationKind::Fill || kind == GpuPaintOperationKind::Triangle) &&
        (facet < 0 || size_t(facet) >= resources->source_facet_count)) return false;
    GpuPaintQueuedStroke intent;
    intent.operation = kind; intent.object_id = object->id().id; intent.volume_id = volume->id().id;
    intent.mesh_idx = mesh_idx; intent.mesh_revision = resources->mesh_revision;
    intent.transform = transform; intent.cursor = kind == GpuPaintOperationKind::Triangle ? TriangleSelector::POINTER : TriangleSelector::SPHERE;
    intent.target = target; intent.radius = 1.f;
    intent.fill_angle = m_smart_fill_angle; intent.gap_area = TriangleSelectorPatch::gap_area;
    if (smart) {
        intent.fill_mode = PageFill::SelectionMode::SmartFill;
        intent.smart_fill.neighbors = m_triangle_selectors[mesh_idx]->source_neighbors_owner();
        intent.smart_fill.normal_matrix = transform.linear().inverse().transpose().cast<float>();
        intent.smart_fill.overhang_angle = overhang_filter_angle();
    }
    intent.camera = (transform.inverse() * wxGetApp().plater()->get_camera().get_position()).cast<float>();
    intent.clipping = clip; intent.precision = surface_paint_default_precision_contract();
    GpuPaintStrokeBrushSample seed;
    seed.cursor_type = intent.cursor; seed.state_value = target; seed.radius = intent.radius;
    seed.p0 = hit; seed.dir = Vec3f::UnitZ(); seed.facet_hint = facet; seed.seed_cell_id = facet;
    bool accepted = false;
    bool allocation_failed = false;
    try { accepted = m_gpu_paint_queue.begin(std::move(intent), seed); }
    catch (const std::bad_alloc&) { allocation_failed = true; }
    if (!accepted) {
        notify_gpu_paint_input_rejection(m_gpu_paint_queue, allocation_failed);
        return true;
    }
    if (m_gpu_page_fill_session) {
        if(kind==GpuPaintOperationKind::Fill)m_gpu_page_fill_session->prepare_fill(m_gpu_paint_queue.pending.back());
        m_gpu_page_fill_session->cancel();
    }
    if (kind != GpuPaintOperationKind::Fill && kind != GpuPaintOperationKind::Triangle) finish_queued_paint_input();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_region_queue result=accepted operation=" << uint32_t(kind)
            << " queue_id=" << m_gpu_paint_queue.pending.back()->id << " intent_only=1 authority_mutated=0"
            << " clipping_active=" << clip.is_active();
    });
    schedule_gpu_paint_queue(); m_parent.set_as_dirty(); m_parent.request_extra_frame();
    return true;
}

bool GLGizmoPainterBase::handle_gpu_region_mouse(const wxMouseEvent& event)
{
    auto& queue = m_gpu_paint_queue;
    const bool capturing = m_gpu_region_pointer_capture;
    const bool right_down = event.RightDown() || event.RightDClick();
    const bool down = event.LeftDown() || event.LeftDClick() || right_down;
    const bool right_capture = queue.capturing != 0u && !queue.pending.empty() &&
        queue.pending.back()->right_button;
    const bool up = gpu_paint_pointer_release_matches(right_capture, event.LeftUp(), event.RightUp());
    const bool capture_finished = gpu_paint_pointer_capture_finished(right_capture,
        event.LeftUp(), event.RightUp(), event.Moving() || event.Dragging(),
        event.LeftIsDown(), event.RightIsDown());
    if (!capturing && right_down &&
        !gpu_paint_pointer_button_supported(true, int(get_right_button_state_type())))
        return false;
    const bool triangle_tool = m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::POINTER;
    if (!capturing && (!down || event.CmdDown() || (m_tool_type != ToolType::BUCKET_FILL && m_tool_type != ToolType::SMART_FILL && !triangle_tool))) return false;
    if (capturing && capture_finished) {
        m_gpu_region_pointer_capture = false;
        m_last_mouse_click = Vec2d::Zero();
        m_gpu_paint_brush_input_constraint.reset();
        if (queue.capturing && !queue.pending.empty() &&
            (queue.pending.back()->operation == GpuPaintOperationKind::Fill ||
             queue.pending.back()->operation == GpuPaintOperationKind::Triangle))
            finish_queued_paint_input();
        return up;
    }
    if (capturing && (!event.Dragging() || !queue.capturing || queue.pending.empty())) return true;
    const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const int instance = m_parent.get_selection().get_instance_idx();
    if (!object || instance < 0 || size_t(instance) >= object->instances.size()) return capturing;
    const auto* mi = object->instances[instance];
    std::vector<Transform3d> transforms;
    for (const auto* volume : object->volumes) if (volume->is_model_part()) {
        Transform3d t = mi->get_transformation().get_matrix() * volume->get_matrix();
        if (m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView) {
            t = mi->get_assemble_transformation().get_matrix() * volume->get_matrix();
            t.translate(volume->get_transformation().get_offset() * (GLVolume::explosion_ratio - 1.0) +
                mi->get_offset_to_assembly() * (GLVolume::explosion_ratio - 1.0));
        }
        transforms.push_back(t);
    }
    const Vec2d raw_mouse(event.GetX(), event.GetY());
    // Freeze the screen axis at the accepted Triangle seed, before either
    // endpoint raycasting or interpolation. Fill keeps its ordinary input.
    const Vec2d mouse = capturing && queue.pending.back()->operation == GpuPaintOperationKind::Triangle ?
        m_gpu_paint_brush_input_constraint.project(raw_mouse) : raw_mouse;
    update_raycast_cache(mouse, wxGetApp().plater()->get_camera(), transforms);
    if (m_rr.mesh_id < 0 || size_t(m_rr.mesh_id) >= transforms.size()) {
        if (capturing && !queue.pending.empty() &&
            queue.pending.back()->operation == GpuPaintOperationKind::Triangle)
            m_last_mouse_click = Vec2d::Zero();
        return capturing;
    }
    if (!capturing) {
        const uint32_t target = event.ShiftDown() ? 0u : uint32_t(right_down ? get_right_button_state_type() : get_left_button_state_type());
        const uint64_t previous_capture = queue.capturing;
        const auto operation = triangle_tool ? GpuPaintOperationKind::Triangle : GpuPaintOperationKind::Fill;
        if (!enqueue_gpu_region_operation(operation, m_rr.mesh_id, m_rr.hit, int(m_rr.facet), target)) return false;
        // Handled may mean rejected/deferred. Only accepted input owns capture.
        m_gpu_region_pointer_capture = queue.capturing != 0u && queue.capturing != previous_capture;
        if (m_gpu_region_pointer_capture) {
            queue.pending.back()->right_button = right_down;
            if (operation == GpuPaintOperationKind::Triangle) {
                m_gpu_paint_brush_input_constraint.begin(mouse, m_vertical_only, m_horizontal_only);
                m_last_mouse_click = mouse;
            }
        }
        return true;
    }
    const auto& stroke = *queue.pending.back();
    if (stroke.mesh_idx != m_rr.mesh_id || !stroke.transform.matrix().isApprox(transforms[m_rr.mesh_id].matrix(), 1e-10)) {
        if (stroke.operation == GpuPaintOperationKind::Triangle) m_last_mouse_click = Vec2d::Zero();
        return true;
    }
    if (stroke.operation == GpuPaintOperationKind::Triangle) {
        const auto stop_capture = [&]() {
            gpu_paint_stop_queued_input(queue, m_gpu_paint_input_gate,
                m_gpu_paint_queue_rejected_gesture, m_gpu_region_pointer_capture,
                stroke.right_button ? GpuPaintSingleStrokeInputGate::right : GpuPaintSingleStrokeInputGate::left);
            m_last_mouse_click = Vec2d::Zero();
            m_gpu_paint_brush_input_constraint.reset();
            schedule_gpu_paint_queue(); m_parent.set_as_dirty();
        };
        std::vector<std::vector<ProjectedMousePosition>> projected;
        try {
            projected = get_projected_mouse_positions(mouse, gpu_paint_pointer_projection_resolution(
                gpu_paint_requested_hierarchy_rollout_stage() == GpuPaintHierarchyRolloutStage::HierarchyAuthority,
                m_cursor_radius, wxGetApp().plater()->get_camera().get_zoom()), transforms);
            // The interpolation helper visits the previous endpoint last. Keep
            // the hover/raycast cache on the constrained current position.
            update_raycast_cache(mouse, wxGetApp().plater()->get_camera(), transforms);
        } catch (...) {
            stop_capture();
            return true;
        }
        const auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(stroke.mesh_idx) : nullptr;
        const size_t prefix_groups = gpu_paint_pointer_projection_prefix_groups(
            projected.size(), stroke.mesh_idx, [&](size_t group) {
                return projected[group].empty() ? -1 : projected[group].front().mesh_idx;
            });
        const bool chord_broken = prefix_groups != projected.size();
        bool batch_valid = render != nullptr && prefix_groups != 0u;
        for (size_t group = 0u; group < prefix_groups; ++group)
            for (const auto& position : projected[group])
                batch_valid = batch_valid && position.mesh_idx == stroke.mesh_idx &&
                    position.mesh_hit.allFinite() && position.facet_idx < render->source_facet_count;
        // Validate the complete retained prefix before appending. The original
        // projection stops at a miss; preserve its valid destination group,
        // while a gap or another volume breaks the next screen chord.
        if (!batch_valid) {
            m_last_mouse_click = Vec2d::Zero();
            return true;
        }
        for (size_t group = 0u; group < prefix_groups; ++group) for (const auto& position : projected[group]) {
            const auto& previous = queue.pending.back()->samples.back();
            if ((previous.p0 - position.mesh_hit).squaredNorm() <= 1e-12f &&
                previous.facet_hint == int(position.facet_idx)) continue;
            auto seed = previous;
            seed.p0 = seed.p1 = position.mesh_hit;
            seed.facet_hint = int(position.facet_idx); seed.seed_cell_id = seed.facet_hint;
            bool accepted = false;
            try { accepted = queue.append(seed); } catch (const std::bad_alloc&) {}
            if (!accepted) {
                stop_capture();
                return true;
            }
        }
        m_last_mouse_click = chord_broken ? Vec2d::Zero() : mouse;
        m_parent.set_as_dirty();
        return true;
    }
    auto seed = stroke.samples.back();
    if ((seed.p0 - m_rr.hit).squaredNorm() <= 1e-12f && seed.facet_hint == int(m_rr.facet)) return true;
    seed.p0 = m_rr.hit; seed.facet_hint = int(m_rr.facet); seed.seed_cell_id = seed.facet_hint;
    bool accepted = false;
    try { accepted = queue.append(seed); } catch (const std::bad_alloc&) {}
    if (!accepted) {
        gpu_paint_stop_queued_input(queue, m_gpu_paint_input_gate,
            m_gpu_paint_queue_rejected_gesture, m_gpu_region_pointer_capture,
            stroke.right_button ? GpuPaintSingleStrokeInputGate::right :
                GpuPaintSingleStrokeInputGate::left);
        schedule_gpu_paint_queue();
    }
    m_parent.set_as_dirty();
    return true;
}
bool GLGizmoPainterBase::gpu_paint_legacy_edit_allowed(const char* source) const
{
    // Scan every installed and preparing volume, not merely the hit volume:
    // application snapshots include all parts and may retain Page redo there.
    const size_t count = m_gpu_paint_resources ? m_gpu_paint_resources->mesh_count() : 0u;
    for (size_t mesh_idx = 0u; mesh_idx < count; ++mesh_idx) {
        const auto* render = m_gpu_paint_resources->mesh(int(mesh_idx));
        if (render == nullptr) continue;
        for (const auto& residency : {render->paged_store_residency, render->page_authority_residency_pending}) {
            const auto owner = residency != nullptr ? residency->canonical_store_owner() : nullptr;
            if (gpu_paint_legacy_edit_preserves_page_history(owner.get())) continue;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_cpu_admission result=rejected reason=page_history_requires_gpu_backend"
                    << " source=" << (source ? source : "unspecified") << " mesh_idx=" << mesh_idx
                    << " queue_id=" << (m_gpu_paint_queue.pending.empty() ? 0u : m_gpu_paint_queue.pending.front()->id)
                    << " history_size=" << owner->history_size() << " history_cursor=" << owner->history_cursor()
                    << " page_owner_retained=1 cpu_edit_started=0";
            });
            return false;
        }
    }
    return true;
}

void GLGizmoPainterBase::reject_gpu_paint_legacy_edit_gesture()
{
    // Consume the rest of this rejected gesture. In particular, Up must not
    // create a CPU application snapshot without a native Page transition.
    m_gpu_paint_queue_rejected_gesture = true;
    m_button_down = Button::None;
    m_last_mouse_click = Vec2d::Zero();
    m_gpu_paint_deferred_mouse_pending = false;
    m_gpu_paint_brush_input_constraint.reset();
    if (m_paint_stroke_active) finish_stroke_profile("legacy_edit_rejected", 0u);
}

bool GLGizmoPainterBase::execute_cpu_paint_operation(const GpuPaintQueuedStroke& stroke,
                                                    bool* deferred)
{
    // Select CPU only before GPU execution. Pending compatibility keeps the
    // immutable queued input intact; an accepted GPU stroke is never replayed.
    if (deferred != nullptr) *deferred = false;
    if (stroke.next_sample != 0u || stroke.already_submitted ||
        m_gpu_paint_stroke_session.active)
        return false;
    if (stroke.samples.empty() || stroke.mesh_idx < 0 || size_t(stroke.mesh_idx) >= m_triangle_selectors.size()) return false;
    auto* selector = m_triangle_selectors[stroke.mesh_idx].get();
    auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    ModelVolume* volume = nullptr;
    if (object && object->id().id == stroke.object_id)
        for (auto* v : object->volumes)
            if (v != nullptr && v->id().id == stroke.volume_id) { volume = v; break; }
    if (!volume || !volume->is_model_part() || !selector) return false;

    if (!gpu_paint_legacy_edit_allowed("queued_cpu_operation")) return false;

    // Validate the complete selector/volume mapping before publishing any
    // predecessor. A stale extra renderer owner was checked above as well.
    size_t model_part_count = 0u;
    for (auto* part : object->volumes) {
        if (part == nullptr || !part->is_model_part()) continue;
        if (model_part_count >= m_triangle_selectors.size() ||
            m_triangle_selectors[model_part_count] == nullptr ||
            (model_part_count == size_t(stroke.mesh_idx) && part != volume))
            return false;
        ++model_part_count;
    }
    if (model_part_count != m_triangle_selectors.size()) return false;

    // The application snapshot includes every Model volume. Publish each exact
    // predecessor before capturing it, including Page paint on other volumes.
    // This is compatibility publication only; no queued CPU edit or authority
    // demotion occurs while any projection/materialization is still pending.
    const auto prepare_snapshot_predecessor = [&](int mesh_idx, ModelVolume& part) {
        auto* resources = gpu_paint_stroke_mesh(mesh_idx);
        const auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
        const auto residency = render != nullptr ?
            (render->paged_store_residency != nullptr ? render->paged_store_residency :
                render->page_authority_residency_pending) : nullptr;
        const auto owner = residency != nullptr ? residency->canonical_store_owner() : nullptr;
        const auto page = owner != nullptr ? owner->current_page_baseline() : GpuPaintCanonicalPageBaseline {};
        if (owner != nullptr && owner->initialized() && !page.valid())
            return false;
        if (page.valid()) {
            // CPU recovery consumes the durable receipt. A rejected/missing
            // GPU Page upload cannot invalidate an otherwise exact receipt.
            // The renderer is used only to locate the owner, never as proof.
            if (resources == nullptr || !resources->authority_mesh_hash_valid ||
                resources->authority_mesh_hash_volume_id != part.id().id ||
                resources->authority_mesh_hash_mesh_revision != resources->mesh_revision ||
                resources->authority_mesh_identity.get() != part.mesh_ptr().get() ||
                page.root_count != resources->source_facet_count ||
                page.revision.mesh_revision != resources->mesh_revision ||
                page.revision.domain_revision != resources->domain_revision)
                return false;
            const auto same_page = [&](const GpuPaintCanonicalPageBaseline& current) {
                return current.valid() && current.revision == page.revision &&
                    current.semantic_identity == page.semantic_identity &&
                    current.root_count == page.root_count && current.default_state == page.default_state &&
                    current.receipt == page.receipt && current.archive == page.archive &&
                    current.canonical_source == page.canonical_source;
            };
            const auto* mirror = m_cpu_facet_state_mirror != nullptr ?
                m_cpu_facet_state_mirror->mesh(mesh_idx) : nullptr;
            if (mirror == nullptr || mirror->commit_revision != page.revision.commit_revision)
                return false;
            const auto current_value = owner->current();
            const auto& local = resources->sparse_hierarchy_store;
            const bool store_exact = local.initialized && local.facet_count == page.root_count &&
                local.store.revision() == page.revision &&
                local.store.hierarchy().default_state() == page.default_state &&
                ((page.compatibility_identity_available && local.store.identity() == page.compatibility_identity) ||
                 (page.receipt == nullptr && local.store.hierarchy().explicit_node_count() == 0u) ||
                 (current_value != nullptr && current_value->matches(page.revision, page.semantic_identity) &&
                  current_value->cpu_hierarchy_owner() == local.store.hierarchy_shared()));
            if (!store_exact) {
                SurfacePaintSparseStructuralStore projected;
                const size_t node_budget = gpu_paint_sparse_hierarchy_node_budget();
                if (page.receipt == nullptr) {
                    SurfacePaintHierarchySnapshot empty;
                    empty.default_state = page.default_state;
                    SurfacePaintSparseStructuralSnapshotReceipt validated;
                    if (!SurfacePaintSparseStructuralSnapshotReceipt::validate(empty, validated) ||
                        SurfacePaintSparseStructuralStore::build_shared_verified(page.revision,
                            node_budget, validated.hierarchy_shared(), validated.identity(), projected) !=
                                SurfacePaintSparseStructuralStoreStatus::Applied)
                        return false;
                } else {
                    GpuPaintCanonicalStoreShadowReport report;
                    const auto store = owner->require_cpu_store_projection(0u, report);
                    const auto value = owner->current();
                    if (!same_page(owner->current_page_baseline()) || value == nullptr ||
                        !value->matches(page.revision, page.semantic_identity))
                        return false;
                    const auto hierarchy = value->cpu_hierarchy_owner();
                    if (hierarchy == nullptr ||
                        (store == nullptr && !value->compatibility_identity_available())) {
                        if (deferred != nullptr)
                            *deferred = report.projection_status == GpuPaintCanonicalStoreProjectionStatus::Pending;
                        return false;
                    }
                    // Page-only receipts intentionally have no legacy Store
                    // identity. The detached projection's verified Store owns
                    // that identity after semantic validation succeeds.
                    const auto identity = store != nullptr ? store->identity() : value->identity();
                    if (hierarchy->default_state() != page.default_state ||
                        (page.compatibility_identity_available && identity != page.compatibility_identity) ||
                        (store != nullptr && (store->hierarchy_shared() != hierarchy ||
                            (store->revision() != page.revision && store->revision() != value->evidence_revision()))))
                        return false;
                    if (store != nullptr && store->revision() == page.revision) {
                        projected = *store;
                    } else if (SurfacePaintSparseStructuralStore::build_shared_verified(page.revision,
                                   node_budget, hierarchy, identity, projected) !=
                                       SurfacePaintSparseStructuralStoreStatus::Applied) {
                        return false;
                    }
                }
                if (!same_page(owner->current_page_baseline()))
                    return false;
                GpuPaintSparseHierarchyStoreOwner prepared_owner;
                prepared_owner.store = std::move(projected);
                prepared_owner.initialized = true;
                prepared_owner.facet_count = page.root_count;
                prepared_owner.last_stroke_id = page.revision.stroke_id;
                resources->sparse_hierarchy_store = std::move(prepared_owner);
                gpu_paint_require_hierarchy_compatibility_publication(resources->hierarchy_compatibility,
                    GpuPaintHierarchyRolloutStage::HierarchyAuthority);
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_cpu_snapshot_predecessor result=store_projected"
                        << " mesh_idx=" << mesh_idx << " volume_id=" << part.id().id
                        << " commit_revision=" << page.revision.commit_revision
                        << " source=durable_page renderer_readiness_required=0";
                });
            }
        }
        if (resources == nullptr || !resources->sparse_hierarchy_store.initialized)
            return true;
        const auto& predecessor = resources->sparse_hierarchy_store.store;
        const auto published = [&] {
            return resources->hierarchy_compatibility.published_value_matches(part.id().id,
                predecessor.revision(), predecessor.identity(), resources->authority_mesh_hash,
                gpu_paint_target_annotation(part));
        };
        if (!published()) {
            if (!drive_gpu_paint_hierarchy_compatibility_producer(mesh_idx, part,
                    "cpu_snapshot_predecessor"))
                return false;
            // The producer may adopt an already published project value.
            if (!published() && resources->hierarchy_compatibility_pending == nullptr) {
                if (deferred != nullptr) *deferred = true;
                return false;
            }
            if (!published()) {
                bool had_pending = false, annotation_changed = false;
                if (!publish_pending_gpu_paint_hierarchy_compatibility(mesh_idx, part,
                        had_pending, annotation_changed, true) || !had_pending || !published())
                    return false;
            }
        }
        return true;
    };
    int part_index = 0;
    for (auto* part : object->volumes) {
        if (part == nullptr || !part->is_model_part()) continue;
        if ((part_index == stroke.mesh_idx && part != volume) ||
            !prepare_snapshot_predecessor(part_index++, *part))
            return false;
    }
    if (size_t(part_index) != m_triangle_selectors.size())
        return false;
    // update_model_object() visits every selector. Synchronize the unedited
    // volumes too so their older display caches cannot overwrite the exact
    // Page annotations just published for the application snapshot.
    for (int mesh_idx = 0; mesh_idx < part_index; ++mesh_idx)
        if (!prepare_exact_legacy_selector_from_authority(mesh_idx,
                "cpu_snapshot_predecessor", false, deferred))
            return false;
    // A registry-only recovery may synchronize a selector without publishing
    // its Model annotation. Do not let update_model_object() turn that into an
    // unrelated edit after the snapshot. Require exact Model data on every part.
    auto before = selector->serialize();
    part_index = 0;
    for (const auto* part : object->volumes) {
        if (part == nullptr || !part->is_model_part()) continue;
        const int mesh_idx = part_index++;
        const bool exact = mesh_idx == stroke.mesh_idx ?
            before == gpu_paint_target_annotation(*part).get_data() :
            m_triangle_selectors[mesh_idx]->serialize() == gpu_paint_target_annotation(*part).get_data();
        if (!exact) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_cpu_admission result=rejected"
                    << " reason=snapshot_predecessor_not_published"
                    << " mesh_idx=" << mesh_idx << " queue_id=" << stroke.id
                    << " input_retained=1 cpu_edit_started=0";
            });
            return false;
        }
    }
    TriangleSelectorPatch prepared(volume->mesh(), selector->gpu_paint_palette(), 0.2f);
    prepared.deserialize(before, false);
    Transform3d no_translate = stroke.transform;
    no_translate.translation() = Vec3d::Zero();
    if (stroke.operation == GpuPaintOperationKind::Brush) {
        for (const auto& sample : stroke.samples) {
            if (!gpu_paint_brush_overhang_valid(sample.overhang_angle)) return false;
            if (sample.overhang_angle == 0.f) continue;
            if (sample.facet_hint < 0 ||
                size_t(sample.facet_hint) >= volume->mesh().its.indices.size())
                return false;
            auto cursor = sample.cursor_type == TriangleSelector::HEIGHT_RANGE ?
                TriangleSelector::SinglePointCursor::cursor_factory(
                    float((stroke.transform * sample.p0.cast<double>()).z()),
                    stroke.camera, sample.radius, stroke.transform, stroke.clipping) :
                sample.mode == GpuPaintStrokeBrushMode::Capsule ?
                TriangleSelector::DoublePointCursor::cursor_factory(sample.p0, sample.p1,
                    stroke.projection.cursor_source(sample.p0, stroke.camera), sample.radius, sample.cursor_type, stroke.transform, stroke.clipping) :
                TriangleSelector::SinglePointCursor::cursor_factory(sample.p0,
                    stroke.projection.cursor_source(sample.p0, stroke.camera), sample.radius, sample.cursor_type, stroke.transform, stroke.clipping);
            prepared.select_patch(sample.facet_hint, std::move(cursor),
                EnforcerBlockerType(sample.state_value), no_translate, stroke.triangle_splitting,
                std::max(0.f, sample.overhang_angle));
        }
    } else if (stroke.operation == GpuPaintOperationKind::ClearAll) prepared.reset();
    else if (stroke.operation == GpuPaintOperationKind::Fill || stroke.operation == GpuPaintOperationKind::Triangle) {
        // This CPU path is admitted only without retained Page authority/history.
        // Triangle preserves the legacy single-hit-leaf rule, without propagation.
        for (const auto& seed : stroke.samples) {
            if (stroke.fill_mode == PageFill::SelectionMode::SmartFill)
                prepared.seed_fill_select_triangles(seed.p0, seed.facet_hint, no_translate, stroke.clipping,
                    stroke.fill_angle, stroke.smart_fill.overhang_angle, true);
            else prepared.TriangleSelector::bucket_fill_select_triangles(seed.p0, seed.facet_hint,
                stroke.clipping, stroke.fill_angle, stroke.operation == GpuPaintOperationKind::Fill, true);
            prepared.seed_fill_apply_on_triangles(EnforcerBlockerType(stroke.target));
        }
    } else if (stroke.operation == GpuPaintOperationKind::GapFill) {
        prepared.set_gap_fill_transform(stroke.transform);
        prepared.apply_gap_fill_cpu(stroke.gap_area);
    }
    else return false;
    const auto after = prepared.serialize();
    if (after == before) return true;
    const std::string name = (stroke.operation == GpuPaintOperationKind::Brush ||
        stroke.operation == GpuPaintOperationKind::Triangle) ?
        std::string(handle_snapshot_action_name(stroke.target == 0u,
            stroke.right_button ? Button::Right : Button::Left).ToUTF8().data()) :
        stroke.operation == GpuPaintOperationKind::ClearAll ? "Reset selection" :
        stroke.operation == GpuPaintOperationKind::GapFill ? "Gap fill" : "Fill";
    if (!selector->can_replace_mutable_state_from(prepared) ||
        !prepare_exact_legacy_selector_from_authority(stroke.mesh_idx, "cpu_execution_admission", true, deferred)) return false;
    Plater::TakeSnapshot snapshot(wxGetApp().plater(), name, UndoRedo::SnapshotType::GizmoAction);
    auto& inherited_baseline = volume->gpu_paint_legacy_baseline(gpu_paint_annotation_target());
    const auto previous_inherited_baseline = inherited_baseline;
    if (!selector->replace_mutable_state_from(prepared)) return false;
    if (stroke.operation == GpuPaintOperationKind::ClearAll)
        // The predecessor's inherited baseline is already captured in Undo.
        inherited_baseline = {};
    bool notification_failed = false;
    try {
        update_model_object();
    } catch (...) {
        // The virtual callback also performs UI notification after annotation
        // publication. Decide using the exact Model value, never the exception
        // alone: replaying a published CPU edit would apply the stroke twice.
        notification_failed = true;
    }
    if (gpu_paint_target_annotation(*volume).get_data() != after) {
        // prepared retained the predecessor through the no-throw selector swap.
        // No mirror/upload has started. Restore the complete CPU value before
        // the caller pauses the still-owned input. The history-free Page owner
        // continues to describe that same predecessor.
        const bool restored = selector->replace_mutable_state_from(prepared);
        assert(restored);
        (void)restored;
        auto& annotation = gpu_paint_target_annotation(*volume);
        if (annotation.get_data() != before)
            annotation.set_serialized_prevalidated(std::move(before), true);
        inherited_baseline = previous_inherited_baseline;
        selector->request_update_render_data(true);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_cpu_publication result=rolled_back"
                << " queue_id=" << stroke.id << " input_retained=1"
                << " predecessor_restored=1 exception=" << notification_failed;
        });
        return false;
    }
    // This executor runs under the queue's current owner-thread GL context.
    // The predecessor is now in Model/Undo and the new CPU value is published.
    // Retire the superseded, history-free Page source before close/re-entry can
    // mistake it for newer GPU data and overwrite the completed CPU edit.
    if (auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(stroke.mesh_idx) : nullptr) {
        if (render->paged_store_residency != nullptr)
            (void)render->paged_store_residency->release();
        if (render->page_authority_residency_pending != nullptr &&
            render->page_authority_residency_pending != render->paged_store_residency)
            (void)render->page_authority_residency_pending->release();
        render->paged_store_residency.reset();
        render->page_authority_residency_pending.reset();
    }
    // Model is now authoritative. Derived mirrors may allocate; a failure here
    // must rebuild the display, not retain this completed operation for replay.
    bool display_refresh_failed = false;
    try {
        selector->request_update_render_data(true);
        sync_cpu_facet_state_mirror_full(stroke.mesh_idx);
        sync_gpu_paint_state_full(stroke.mesh_idx);
        if (notification_failed)
            m_parent.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
    } catch (...) {
        display_refresh_failed = true;
        m_gpu_paint_resources_dirty = true;
        m_gpu_paint_phase1_reseed_pending = true;
        if (auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(stroke.mesh_idx) : nullptr) {
            render->enabled_for_mesh = false;
            render->full_state_upload_required = true;
            gpu_paint_invalidate_mesh_hierarchy(*render);
        }
    }
    // All other Model parts crossed the exact predecessor publication gate;
    // only the target selector changed, and its annotation was checked above.
    m_gpu_paint_page_legacy_materialization_required = false;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_queue result=cpu_fallback operation=" << uint32_t(stroke.operation)
            << " queue_id=" << stroke.id << " gpu_transaction_started=0"
            << " predecessor_model_exact=1 predecessor_volume_count=" << part_index
            << " notification_failed=" << notification_failed
            << " display_refresh_deferred=" << display_refresh_failed;
    });
    return true;
}
} // namespace Slic3r::GUI
