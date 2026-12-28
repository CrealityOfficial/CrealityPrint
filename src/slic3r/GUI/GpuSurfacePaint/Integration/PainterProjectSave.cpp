#include "../Compute/ComputeBackend.hpp"
#include "PainterProjectSave.hpp"

#include "../Compatibility/CompatibilityProjectCoordinator.hpp"
#include "../Compatibility/PageCompatibilityHandoffPolicy.hpp"
#include "../Policy/Acceleration.hpp"
#include "../Policy/MemoryBudget.hpp"
#include "../Rendering/MeshResources.hpp"
#include "../Rendering/PagedStoreResidency.hpp"
#include "../Rendering/SceneThumbnailPolicy.hpp"
#include "../Working/StrokePipeline.hpp"
#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoMmuSegmentation.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/MsgDialog.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/PaintProfiling.hpp"

#include <wx/utils.h>
#include <wx/weakref.h>
#include <algorithm>
#include <chrono>
#include <map>
#include <utility>

namespace Slic3r::GUI {
namespace {
using Clock = std::chrono::steady_clock;

GLGizmoPainterBase* active_painter(GLCanvas3D* canvas)
{
    if (!canvas || !gpu_paint_acceleration_enabled()) return nullptr;
    auto* painter = dynamic_cast<GLGizmoPainterBase*>(canvas->get_gizmos_manager().get_current());
    return painter && painter->get_state() == GLGizmoBase::On &&
        surface_paint_annotation_target_valid(painter->gpu_paint_annotation_target()) ?
        painter : nullptr;
}

bool filament_remap_pending(const GLGizmoPainterBase* painter)
{
    const auto* mmu = dynamic_cast<const GLGizmoMmuSegmentation*>(painter);
    return mmu && mmu->filament_remap_pending();
}

const ModelVolume* model_volume(const Model& model, int object, int volume)
{
    if (size_t(object) >= model.objects.size()) return nullptr;
    const auto* mo = model.objects[object];
    return mo && size_t(volume) < mo->volumes.size() ? mo->volumes[volume] : nullptr;
}

// One derived color table per volume, shared by its instances and all views.
struct SaveVolume {
    int object_idx, volume_idx;
    uint64_t id, annotation_id, timestamp;
    std::shared_ptr<const TriangleMesh> mesh;
    GpuPaintMeshResources colors;
    bool own_geometry = false;

    SaveVolume(const GLVolume& gl, const ModelVolume& volume)
        : object_idx(gl.object_idx()), volume_idx(gl.volume_idx()), id(volume.id().id),
          annotation_id(volume.mmu_segmentation_facets.id().id),
          timestamp(volume.mmu_segmentation_facets.timestamp()), mesh(volume.mesh_ptr())
    {
        colors.mesh_idx = volume_idx;
        colors.source_facet_count = mesh->facets_count();
    }

    const ModelVolume* current(const Model& model) const
    {
        const auto* v = model_volume(model, object_idx, volume_idx);
        return v && v->id().id == id && v->mesh_ptr() == mesh &&
            v->mmu_segmentation_facets.id().id == annotation_id &&
            v->mmu_segmentation_facets.timestamp() == timestamp ? v : nullptr;
    }
};
} // namespace

struct GpuPaintProjectSave::Request {
    Plater& plater;
    GLCanvas3D* canvas;
    const wxGLContext* context;
    GLGizmoPainterBase* painter;
    std::weak_ptr<uint8_t> lifetime;
    uint64_t project, object, generation;
    std::function<int()> save;
    std::function<void(Plater&)> save_as;
    Clock::time_point deadline;
    size_t snapshot = 0;
    uint64_t stroke = 0;
    bool waiting_for_remap = false, preparing = false, admitted = false, exporting = false, draw_failed = false;
    std::unique_ptr<wxWindowDisabler> disabler;
    std::unique_ptr<wxBusyCursor> cursor;
    std::vector<ColorRGBA> palette;
    std::map<uint64_t, SaveVolume> volumes;
    GpuPaintRenderer renderer;

    Request(Plater& owner, GLGizmoPainterBase* tool, std::function<int()> fn, std::function<void(Plater&)> retry)
        : plater(owner), canvas(owner.get_view3D_canvas3D()), context(canvas->gpu_paint_gl_context_identity()),
          painter(tool), lifetime(tool->m_gpu_paint_finalization_lifetime),
          project(owner.model().id().id), object(tool->m_old_mo_id.id),
          generation(tool->m_gpu_paint_callback_generation), save(std::move(fn)), save_as(std::move(retry)) {}

    bool same_canvas() const
    {
        return wxGetApp().plater() == &plater && plater.get_view3D_canvas3D() == canvas &&
            gpu_paint_thumbnail_scene_context_matches(context, canvas->gpu_paint_gl_context_identity());
    }

    bool same_target() const
    {
        if (lifetime.expired() || !same_canvas() || plater.model().id().id != project ||
            active_painter(canvas) != painter || painter->m_old_mo_id.id != object) return false;
        const int idx = canvas->get_selection().get_object_idx();
        const auto& objects = plater.model().objects;
        return size_t(idx) < objects.size() && objects[idx] && objects[idx]->id().id == object;
    }

    bool current() const
    {
        return same_target() && generation == painter->m_gpu_paint_callback_generation &&
            !filament_remap_pending(painter) &&
            (!preparing || (snapshot == plater.get_active_snapshot_time() && stroke == painter->m_paint_stroke_id));
    }

    // Re-resolve immediately before each draw. No borrowed GL handle is ever
    // installed in a resource owner, including on cancellation or draw failure.
    const GpuPaintMeshResources* geometry(const SaveVolume& part) const
    {
        if (part.own_geometry) return &part.colors;
        if (painter->m_gpu_paint_resources_dirty || !painter->m_gpu_paint_resources) return nullptr;
        for (const auto& stroke_mesh : painter->m_gpu_paint_stroke_resources) {
            if (stroke_mesh.authority_mesh_hash_volume_id != part.id ||
                stroke_mesh.authority_mesh_identity != part.mesh) continue;
            const auto* mesh = painter->m_gpu_paint_resources->mesh(stroke_mesh.mesh_idx);
            if (mesh && mesh->initialized && mesh->lightweight_overlay &&
                mesh->source_facet_count == part.mesh->facets_count() &&
                mesh->source_position_tbo_texture && mesh->source_facet_index_tbo_texture &&
                mesh->source_facet_normal_tbo_texture) return mesh;
        }
        return nullptr;
    }

    GpuPaintSceneCompactStatus check_projections()
    {
        using Status = GpuPaintSceneCompactStatus;
        // Fast Undo/Redo switches Page residency without replacing the CPU
        // Store. Never let the consumer producer publish that older branch.
        for (const auto& stroke_mesh : painter->m_gpu_paint_stroke_resources) {
            const auto* render = stroke_mesh.render_mesh_resources;
            if (!render || !render->paged_store_residency) continue;
            const auto owner = render->paged_store_residency->canonical_store_owner();
            if (!owner) continue;
            const auto page = owner->current_page_baseline();
            const auto& local = stroke_mesh.sparse_hierarchy_store;
            // Native Pages are admitted below only by their exact Registry
            // publication. Rebuilding an older CPU projection here would both
            // duplicate the conversion and risk publishing an Undo branch.
            if (gpu_paint_page_final_eligible(page)) continue;
            if (!page.valid() || !local.initialized ||
                (local.store.revision() == page.revision && (!page.compatibility_identity_available ||
                 local.store.identity() == page.compatibility_identity))) continue;
            bool deferred = false;
            if (!painter->ensure_gpu_paint_region_store_projection(stroke_mesh.mesh_idx, &deferred))
                return deferred ? Status::Pending : Status::Unsupported;
        }
        const auto admission = painter->acquire_gpu_paint_hierarchy_compatibility_barriers(
            GpuPaintHierarchyCompatibilityConsumer::Save, nullptr, false);
        if (admission == GpuPaintHierarchyCompatibilityAdmission::Deferred) return Status::Pending;
        return admission == GpuPaintHierarchyCompatibilityAdmission::Rejected ? Status::Unsupported : Status::Ready;
    }

    void freeze()
    {
        snapshot = plater.get_active_snapshot_time();
        stroke = painter->m_paint_stroke_id;
        deadline = Clock::now() + std::chrono::seconds(60);
        preparing = true;
    }

    void collect()
    {
        // Publication follows the active annotation. Thumbnails always show
        // material colors, even if no MMU painter has registered this mesh.
        palette = get_extruders_colors();
        for (const GLVolume* gl : canvas->get_volumes().volumes) {
            if (!gl || !gl->printable || gl->is_modifier || gl->is_wipe_tower) continue;
            const auto* v = model_volume(plater.model(), gl->object_idx(), gl->volume_idx());
            if (!v || !v->mesh_ptr() || v->mmu_segmentation_facets.empty() ||
                gpu_paint_thumbnail_legacy_allowed(*gl, *v)) continue;
            volumes.try_emplace(v->id().id, *gl, *v);
        }
    }

    GpuPaintSceneCompactStatus prepare()
    {
        using Status = GpuPaintSceneCompactStatus;
        if (!canvas->make_current_for_postinit()) return Status::Unsupported;
        const auto budget = gpu_paint_query_memory_budget(0u);
        uint64_t used = 0;
        for (auto& item : volumes) {
            auto& part = item.second;
            const auto* v = part.current(plater.model());
            if (!v) return Status::Unsupported;
            // Another object on the same plate may have no painter resident.
            // Budget just its indexed source, never a full legacy expansion.
            if (!geometry(part)) {
                const uint64_t faces = part.mesh->facets_count();
                if (part.colors.legacy_compact_projection || !faces || faces > (64u << 20u) ||
                    !gpu_paint_indexed_source_fits(*v, used)) return Status::Unsupported;
                renderer.init_committed_scene_indexed_resources(part.colors, part.volume_idx, *part.mesh, 0u, 0u);
                if (!part.colors.initialized) return Status::Unsupported;
                part.own_geometry = true;
            }
            if (part.own_geometry)
                used += part.colors.source_position_bytes + part.colors.source_facet_index_bytes +
                        part.colors.source_facet_normal_bytes;
            const auto& candidate = part.colors.legacy_compact_projection;
            // Check the aggregate before the ready worker's next poll uploads.
            if (candidate) {
                if (candidate->failed.load(std::memory_order_acquire)) return Status::Unsupported;
                if (!candidate->ready.load(std::memory_order_acquire)) return Status::Pending;
                if (gpu_paint_memory_add(used, candidate->planned_gpu_bytes) > budget.gpu_limit_bytes)
                    return Status::Unsupported;
            }
            if (!part.colors.legacy_compact_ready) {
                const auto result = renderer.prepare_legacy_compact_baseline(
                    part.colors, v->mmu_segmentation_facets.get_data());
                if (result != Status::Ready) return result;
            }
            used = gpu_paint_memory_add(used, candidate->planned_gpu_bytes);
        }
        return Status::Ready;
    }

    ~Request()
    {
        const bool release = !volumes.empty() && same_canvas() && canvas->make_current_for_postinit();
        for (auto& item : volumes) {
            auto& resources = item.second.colors;
            if (release) renderer.release_mesh_resources(resources);
            else if (resources.legacy_compact_projection)
                resources.legacy_compact_projection->cancelled.store(true, std::memory_order_relaxed);
        }
    }
};

GpuPaintProjectSave::~GpuPaintProjectSave()
{
    Stop();
}

bool GpuPaintProjectSave::applies(Plater& plater)
{
    const auto* painter = active_painter(plater.get_view3D_canvas3D());
    // A palette remap temporarily releases every mesh without leaving MMU.
    return painter && (filament_remap_pending(painter) ||
        (painter->m_gpu_paint_resources && painter->m_gpu_paint_resources->mesh_count() != 0));
}

bool GpuPaintProjectSave::exporting() const
{
    return m_request && m_request->exporting;
}

bool GpuPaintProjectSave::thumbnail_failed() const
{
    return m_request && m_request->draw_failed;
}

int GpuPaintProjectSave::start(Plater& plater, std::function<int()> save, std::function<void(Plater&)> save_as)
{
    auto* tool = active_painter(plater.get_view3D_canvas3D());
    if (busy() || !tool) return wxID_CANCEL;
    ++m_request_serial;
    // Keep just the chosen path and owner while the remap owns deactivation.
    // Its resource generation and Undo cursor can both change before readiness.
    if (filament_remap_pending(tool)) {
        m_request = std::make_shared<Request>(plater, tool, std::move(save), std::move(save_as));
        m_request->waiting_for_remap = true;
        m_request->deadline = Clock::now() + std::chrono::seconds(60);
        PaintProfiling::log_info([](auto& log) {
            log << "phase=gpu_paint_project_save result=waiting_for_remap";
        });
        if (!StartOnce(16)) finish(true);
        return wxID_CANCEL;
    }
    if (tool->m_gpu_paint_queue_deactivation || tool->m_gpu_paint_deferred_deactivation ||
        tool->gpu_paint_scene_handoff_pending() || tool->m_gpu_paint_entry_conversion_active)
        return wxID_CANCEL;

    m_request = std::make_shared<Request>(plater, tool, std::move(save), std::move(save_as));
    if (!m_request->current()) {
        finish(true);
        return wxID_CANCEL;
    }
    // Keep the existing queue, stroke sealing and exact Page publication.
    // Continue only after the conversion UI has released its own input lock.
    const std::weak_ptr<Request> weak = m_request;
    auto action = GpuPaintDeferredPainterAction::save_project(
        [this, weak] {
            if (weak.expired()) return;
            m_request->freeze();
            wxGetApp().CallAfter([this, weak] {
                if (!weak.expired()) advance();
            });
        },
        [this, weak] {
            if (!weak.expired()) finish(false);
        });
    if (tool->defer_deactivation(action)) return wxID_CANCEL;
    action.discard_unaccepted();
    m_request->freeze();
    return advance();
}

void GpuPaintProjectSave::Notify()
{
    if (!m_request || exporting()) return;
    if (!m_request->waiting_for_remap) {
        advance();
        return;
    }
    if (!m_request->same_target()) {
        finish(false);
        return;
    }
    const auto* tool = m_request->painter;
    if (filament_remap_pending(tool)) {
        if (Clock::now() >= m_request->deadline || !StartOnce(16)) finish(true);
        return;
    }
    const auto activity = tool->gpu_paint_input_activity();
    if (activity.failed || activity.closing || activity.conversion_pending ||
        tool->m_gpu_paint_entry_import_failed || tool->m_gpu_paint_resources_dirty ||
        !tool->m_gpu_paint_resources || !tool->m_gpu_paint_resources->mesh_count()) {
        finish(true);
        return;
    }
    // Start a fresh publication request. No old snapshot, palette, thumbnail
    // resources or GL handles survive across the material-ID boundary.
    auto pending = std::move(m_request);
    start(pending->plater, std::move(pending->save), std::move(pending->save_as));
}

bool GpuPaintProjectSave::notify_prepare_failure() noexcept
try {
    if (!m_request || !m_request->save_as || m_request->waiting_for_remap || !m_request->current() ||
        gpu_paint_project_page_state(m_request->project) != GpuPaintProjectPageState::NotRequired) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_save_recovery result=unavailable request=" << bool(m_request)
                << " current=" << (m_request && m_request->current());
        });
        return false;
    }

    // Let cancellation release the conversion dialog and thumbnail resources.
    // Never retain the failed request or its destination across the prompt.
    const auto& r = *m_request;
    const auto scope = [owner = wxWeakRef<Plater>(&r.plater), canvas = r.canvas,
                        project = r.project, serial = m_request_serial]() -> Plater* {
        auto* p = owner.get();
        if (!p || p->IsBeingDeleted() || wxGetApp().plater() != p || p->model().id().id != project ||
            p->get_view3D_canvas3D() != canvas || p->gpu_paint_project_save().busy() ||
            p->gpu_paint_project_save().m_request_serial != serial) return nullptr;
        return p;
    };
    const auto current = [scope, lifetime = r.lifetime, tool = r.painter, generation = r.generation,
                          object = r.object, stroke = r.painter->m_paint_stroke_id,
                          snapshot = r.plater.get_active_snapshot_time()] {
        auto* p = scope();
        return p && !lifetime.expired() && active_painter(p->get_view3D_canvas3D()) == tool &&
            tool->m_gpu_paint_callback_generation == generation && tool->m_old_mo_id.id == object &&
            tool->m_paint_stroke_id == stroke && p->get_active_snapshot_time() == snapshot &&
            !filament_remap_pending(tool) && tool->gpu_paint_input_activity().can_begin() &&
            // The painter's own unpublished Page is expected on a failed save.
            // Require full publication only after the user chooses to close it.
            gpu_paint_project_page_state(p->model().id().id) == GpuPaintProjectPageState::NotRequired;
    };
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_save_recovery result=scheduled project=" << r.project << " object=" << r.object;
    });
    wxGetApp().CallAfter([scope, current, save_as = r.save_as] {
        auto* p = scope();
        if (!p || !current()) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_save_recovery result=superseded same_scope=" << bool(p);
            });
            if (!p) return;
            p->get_notification_manager()->push_notification(NotificationType::ProjectSaveStatus,
                NotificationManager::NotificationLevel::WarningNotificationLevel,
                _u8L("Painting is still being synchronized. The project has not been saved. Keep it open and try saving again when processing finishes."));
            return;
        }
        {
            StyledConfirmDialog dialog(p, _L("File not saved"),
                _L("Your completed painting is still in the open project. Exit painting to finish syncing it and choose where to save the file."),
                wxYES_NO | wxNO_DEFAULT | wxICON_WARNING, false,
                _L("Exit painting and save as..."), _L("Continue editing"),
                StyledConfirmDialog::Presentation::NeutralChoice);
            dialog.SetName("gpu_paint_save_recovery");
            const bool retry = dialog.ShowModal() == wxID_YES;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_save_recovery result=" << (retry ? "exit_and_save_as" : "continue_editing");
            });
            if (!retry) return;
        }
        if (!current()) return;
        // A rejected close must never fall through to an export of stale annotations.
        const auto retry = [scope, save_as] {
            auto* owner = scope();
            if (!owner || owner->get_view3D_canvas3D()->get_gizmos_manager().get_current_type() != GLGizmosManager::Undefined ||
                gpu_paint_project_page_compatibility_pending(owner->model().id().id)) return;
            save_as(*owner);
        };
        if (!p->defer_gizmo_action(retry, true)) retry();
    });
    return true;
} catch (...) {
    return false;
}

void GpuPaintProjectSave::finish(bool failed)
{
    Stop();
    const bool notified = failed && notify_prepare_failure();
    auto request = std::move(m_request);
    if (failed && request && request->same_canvas()) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_project_save result=failed"
                << " admitted=" << request->admitted << " volumes=" << request->volumes.size()
                << " draw_failed=" << request->draw_failed << " painting_retained=1";
        });
        if (!notified && request->project == request->plater.model().id().id)
            request->plater.offer_paint_recovery_copy();
        request->canvas->set_as_dirty();
        request->canvas->request_extra_frame();
    }
}

int GpuPaintProjectSave::advance()
{
    auto& request = *m_request;
    try {
        if (!request.current() || request.painter->gpu_paint_finalization_active() ||
            request.painter->m_gpu_paint_stroke_session.active ||
            !request.painter->m_gpu_paint_queue.pending.empty() ||
            request.painter->gpu_paint_page_compatibility_close_required()) {
            finish(true);
            return wxID_CANCEL;
        }
        using Status = GpuPaintSceneCompactStatus;
        auto status = Status::Ready;
        if (!request.admitted) {
            status = request.check_projections();
            if (status == Status::Ready) {
                request.collect();
                request.admitted = true;
            }
        }
        if (request.admitted && !request.volumes.empty()) status = request.prepare();
        if (Clock::now() >= request.deadline) status = Status::Unsupported;
        if (status == Status::Pending) {
            if (!request.disabler) {
                request.disabler = std::make_unique<wxWindowDisabler>();
                request.cursor = std::make_unique<wxBusyCursor>();
            }
            if (!StartOnce(16)) finish(true);
            return wxID_CANCEL;
        }
        if (status != Status::Ready || request.palette != get_extruders_colors()) {
            finish(true);
            return wxID_CANCEL;
        }
    } catch (...) {
        finish(true);
        return wxID_CANCEL;
    }

    // No event pumping between the final proof and marking the Undo cursor
    // saved. The normal export still runs its project-wide compatibility gate.
    request.exporting = true;
    struct Finish {
        GpuPaintProjectSave& owner;
        ~Finish() { owner.finish(owner.thumbnail_failed()); }
    } cleanup {*this};
    return request.save();
}

bool GpuPaintProjectSave::render(const GLVolume& volume, const Transform3d& view,
    const Transform3d& projection, const std::array<float, 2>& z_range,
    const std::array<double, 4>& clipping, const GpuPaintSceneThumbnailOptions& options)
{
    if (!exporting()) return false;
    m_request->draw_failed = true;
    if (options.canvas != m_request->canvas || !m_request->current()) return false;
    const auto& request = *m_request;
    const auto* v = model_volume(request.plater.model(), volume.object_idx(), volume.volume_idx());
    if (!v) return false;
    const auto found = request.volumes.find(v->id().id);
    if (found == request.volumes.end() || found->second.current(request.plater.model()) != v) return false;
    const auto& part = found->second;
    const auto* geometry = request.geometry(part);
    if (!geometry) return false;
    auto palette = request.palette;
    if (palette.empty() || (volume.preserve_mmuseg_colors && volume.render_color.is_transparent())) return false;
    size_t base = v->extruder_id() > 0 ? size_t(v->extruder_id() - 1) : 0u;
    if (base >= palette.size()) base = 0u;
    const auto unpainted = palette[base];
    palette.resize(std::min(palette.size(), size_t(kSurfacePaintMaterialCount)));
    palette.insert(palette.begin(), unpainted);
    const GpuPaintCompactThumbnail thumbnail {*geometry, base, options, volume.preserve_mmuseg_colors};
    const Transform3d world = options.assembly_world_matrix ? *options.assembly_world_matrix : volume.world_matrix();
    const bool drawn = request.renderer.render_legacy_compact_view(part.colors, palette, world, view,
        projection, z_range, clipping, world.linear().determinant() < 0.0, &thumbnail);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_project_save result=" << (drawn ? "drawn" : "rejected")
            << " volume_id=" << part.id << " material=" << options.ban_light
            << " borrowed_geometry=" << !part.own_geometry;
    });
    m_request->draw_failed = !drawn;
    return drawn;
}

} // namespace Slic3r::GUI
