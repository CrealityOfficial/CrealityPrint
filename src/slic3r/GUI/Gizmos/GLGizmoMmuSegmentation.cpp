#include "GLGizmoMmuSegmentation.hpp"

#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/BitmapCache.hpp"
#include "slic3r/GUI/format.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/CompatibilityProjectCoordinator.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/FilamentChangePolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/FilamentPaletteState.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/FilamentRemapBoundary.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/PainterProjectSave.hpp"
#include "slic3r/GUI/FilamentSelection.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintPaletteAppend.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/VirtualFilamentResolver.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "libslic3r/Timer.hpp"
#include "slic3r/Utils/UndoRedo.hpp"
#include "slic3r/Utils/TestHelper.hpp"
#include <cmath>
#include <algorithm>
#include <wx/window.h>
#include <imgui/imgui_internal.h>
#include <utility>
#include <glad/gl.h>

namespace Slic3r::GUI {

static size_t current_physical_filaments_count()
{
    if (const PresetBundle *bundle = wxGetApp().preset_bundle; bundle != nullptr)
        return bundle->filament_presets.size();
    const int count = wxGetApp().filaments_cnt();
    return count > 0 ? size_t(count) : size_t(0);
}

static size_t painting_filament_colors_count(size_t palette_size)
{
    // Keep runtime IDs unchanged while excluding trailing private recipes and
    // Texture Mapping slots from the public painting palette span.
    const size_t num_physical = std::min(current_physical_filaments_count(), palette_size);
    const PresetBundle *bundle = wxGetApp().preset_bundle;
    return bundle == nullptr ? num_physical : num_physical +
        std::min(bundle->mixed_filaments.public_virtual_span(), palette_size - num_physical);
}

static bool texture_mapping_document_is_protected()
{
    const PresetBundle *bundle = wxGetApp().preset_bundle;
    return bundle != nullptr && bundle->texture_mapping.read_only_protected();
}

static bool runtime_filament_is_assignable(size_t extruder_idx_0based)
{
    const size_t runtime_id_1based = extruder_idx_0based + 1;
    const PresetBundle *bundle = wxGetApp().preset_bundle;
    const size_t num_physical = current_physical_filaments_count();
    if (bundle == nullptr)
        return runtime_id_1based <= num_physical;

    if (!is_user_visible_filament(unsigned(runtime_id_1based), num_physical, bundle->mixed_filaments))
        return false;

    const VirtualFilamentResolver resolver(num_physical,
                                           bundle->mixed_filaments,
                                           bundle->texture_mapping);
    const ResolvedVirtualFilament resolved = resolver.resolve(unsigned(runtime_id_1based));
    return resolved.status == VirtualFilamentStatus::Ready &&
        (resolved.kind == VirtualFilamentKind::Physical ||
         resolved.kind == VirtualFilamentKind::FullSpectrum);
}

static void ensure_assignable_extruder_selection(size_t &selection_idx, size_t extruders_count)
{
    if (selection_idx < extruders_count && runtime_filament_is_assignable(selection_idx))
        return;

    selection_idx = 0;
    while (selection_idx < extruders_count && !runtime_filament_is_assignable(selection_idx))
        ++selection_idx;
    if (selection_idx == extruders_count)
        selection_idx = 0;
}

static inline void show_notification_extruders_limit_exceeded()
{
    wxGetApp()
        .plater()
        ->get_notification_manager()
        ->push_notification(NotificationType::MmSegmentationExceededExtrudersLimit, NotificationManager::NotificationLevel::PrintInfoNotificationLevel,
                            GUI::format(_L("Filament count exceeds the maximum number that painting tool supports. only the "
                                           "first %1% filaments will be available in painting tool."), GLGizmoMmuSegmentation::EXTRUDERS_LIMIT));
}

void GLGizmoMmuSegmentation::on_opening()
{
    ensure_selected_filament_is_visible();
    if (painting_filament_colors_count(m_extruders_colors.size()) > EXTRUDERS_LIMIT)
        show_notification_extruders_limit_exceeded();
}

void GLGizmoMmuSegmentation::on_shutdown()
{
    m_filament_change_requests.cancel();
    m_filament_remap_requests.cancel();
    m_filament_remap_applying = false;
    m_filament_palette_update_only = false;
    m_parent.use_slope(false);
    m_parent.toggle_model_objects_visibility(true);
}

std::string GLGizmoMmuSegmentation::on_get_name() const
{
    return _u8L("Color Painting");
}

bool GLGizmoMmuSegmentation::on_is_selectable() const
{
    //return (wxGetApp().preset_bundle->printers.get_edited_preset().printer_technology() == ptFFF
    //        && /*wxGetApp().get_mode() != comSimple && */wxGetApp().filaments_cnt() > 1);
    return true;
}

bool GLGizmoMmuSegmentation::on_is_activable() const
{
    if (texture_mapping_document_is_protected())
        return false;
    const Selection& selection = m_parent.get_selection();
    return !selection.is_empty() && (selection.is_single_full_instance() || selection.is_any_volume()) && wxGetApp().filaments_cnt() > 0;
}

//BBS: use the global one in 3DScene.cpp
/*static std::vector<ColorRGBA> get_extruders_colors()
{
    unsigned char                     rgb_color[3] = {};
    std::vector<std::string>          colors       = Slic3r::GUI::wxGetApp().plater()->get_extruder_colors_from_plater_config();
    std::vector<ColorRGBA> colors_out(colors.size());
    for (const std::string &color : colors) {
        Slic3r::GUI::BitmapCache::parse_color(color, rgb_color);
        size_t color_idx      = &color - &colors.front();
        colors_out[color_idx] = {float(rgb_color[0]) / 255.f, float(rgb_color[1]) / 255.f, float(rgb_color[2]) / 255.f, 1.f};
    }

    return colors_out;
}*/

static std::vector<int> get_extruder_id_for_volumes(const ModelObject &model_object)
{
    std::vector<int> extruders_idx;
    extruders_idx.reserve(model_object.volumes.size());
    for (const ModelVolume *model_volume : model_object.volumes) {
        if (!model_volume->is_model_part())
            continue;

        extruders_idx.emplace_back(model_volume->extruder_id());
    }

    return extruders_idx;
}

std::vector<unsigned int> GLGizmoMmuSegmentation::selectable_filament_ids() const
{
    const auto *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return {};
    // Keep hidden helper slots in the color table to preserve runtime IDs.
    // Only public physical and mixed rows can be offered for painting.
    auto ids = user_visible_filament_ids(current_physical_filaments_count(), bundle->mixed_filaments);
    const size_t max_id = std::min(painting_filament_colors_count(m_extruders_colors.size()),
                                   size_t(EnforcerBlockerType::ExtruderMax));
    ids.erase(std::remove_if(ids.begin(), ids.end(), [max_id](unsigned int id) {
        return id > max_id || !runtime_filament_is_assignable(size_t(id - 1));
    }), ids.end());
    return ids;
}

unsigned int GLGizmoMmuSegmentation::selected_filament_id() const
{
    const auto ids = selectable_filament_ids();
    const unsigned int selected = static_cast<unsigned int>(m_selected_extruder_idx + 1);
    if (std::find(ids.begin(), ids.end(), selected) != ids.end())
        return selected;
    return ids.empty() ? 0u : ids.front();
}

void GLGizmoMmuSegmentation::ensure_selected_filament_is_visible()
{
    const unsigned int selected = selected_filament_id();
    m_selected_extruder_idx = selected == 0 ? 0 : selected - 1;
}

EnforcerBlockerType GLGizmoMmuSegmentation::get_left_button_state_type() const
{
    // Validate at use time too: a previously selected row may have become an
    // internal helper without changing the palette's length or its colors.
    return static_cast<EnforcerBlockerType>(selected_filament_id());
}

void GLGizmoMmuSegmentation::init_extruders_data()
{
    m_extruders_colors = get_extruders_colors();
    ensure_selected_filament_is_visible();
}

void GLGizmoMmuSegmentation::on_filament_ids_remapped(const std::vector<unsigned int>& remap)
{
    const unsigned int selected = m_selected_extruder_idx < remap.size() ? remap[m_selected_extruder_idx] : 0u;
    m_selected_extruder_idx = selected == 0u ? 0u : size_t(selected - 1u);
    init_extruders_data();
}

void GLGizmoMmuSegmentation::on_filament_palette_appended()
{
    if (m_state != On)
        return;
    init_extruders_data();
    update_triangle_selectors_colors();
    const auto max_state = static_cast<EnforcerBlockerType>(
        std::min(m_extruders_colors.size(), EXTRUDERS_LIMIT));
    // Later history/compatibility imports must also accept the newly painted ID.
    for (auto& entry : m_gpu_paint_entry_max_states)
        entry.second = max_state;
    if (painting_filament_colors_count(m_extruders_colors.size()) > EXTRUDERS_LIMIT)
        show_notification_extruders_limit_exceeded();
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
}

bool GLGizmoMmuSegmentation::can_append_filament_palette() const
{
    const auto* plater = wxGetApp().plater();
    const auto* presets = wxGetApp().preset_bundle;
    if (!plater || !presets || !gpu_paint_filament_palette_configuration_preserved(*presets))
        return false;
    const size_t physical_count = presets->filament_presets.size();
    return gpu_paint_model_fits_physical_palette(plater->model(), {physical_count, physical_count + 1u});
}

void GLGizmoMmuSegmentation::remap_filaments_in_place(std::function<bool()> mutation, bool physical_tail_removal)
{
    auto* plater = wxGetApp().plater();
    const auto* object = m_c->selection_info()->model_object();
    const auto activity = gpu_paint_input_activity();
    if (!mutation || !plater || !object || m_state != On ||
        (!m_filament_change_requests.pending() && plater->gpu_paint_project_save().busy()) ||
        m_filament_remap_requests.pending() || activity.closing || activity.failed ||
        activity.conversion_pending || m_gpu_paint_history_reconcile_retry_pending ||
        m_gpu_paint_page_history_navigation_pending)
        return;

    const auto token = m_filament_remap_requests.begin();
    const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
    const auto generation = m_gpu_paint_callback_generation;
    const auto project_id = plater->model().id().id;
    const auto object_id = object->id().id;
    const auto release_request = [this, lifetime, token] {
        if (!lifetime.expired())
            (void)m_filament_remap_requests.complete(token);
    };
    const auto change = [this, lifetime, generation, plater, project_id, object_id, token,
                         mutation = std::move(mutation), release_request, physical_tail_removal] {
        ScopeGuard request_guard(release_request);
        if (lifetime.expired() || !m_filament_remap_requests.owns(token) ||
            generation != m_gpu_paint_callback_generation || m_state != On ||
            wxGetApp().plater() != plater || plater->model().id().id != project_id ||
            !m_c->selection_info()->model_object() ||
            m_c->selection_info()->model_object()->id().id != object_id ||
            !plater->gpu_paint_legacy_annotation_consumer_admitted() ||
            !m_parent.make_current_for_postinit())
            return;
        const auto boundary = gpu_paint_prepare_filament_remap(plater->model());
        if (!boundary)
            return;

        // Inspect only after exact publication. A stale Model can omit the
        // very ID being deleted. Undo timestamps restart at zero on removal,
        // so even an owner at cursor zero with retained Redo needs a reset.
        const auto* presets = wxGetApp().preset_bundle;
        const size_t before = presets ? presets->filament_presets.size() : 0u;
        const auto physical_only = [](const PresetBundle* bundle) {
            return bundle && bundle->mixed_filaments.mixed_filaments().empty() &&
                gpu_paint_filament_palette_configuration_preserved(*bundle);
        };
        bool retain = physical_tail_removal && m_gpu_paint_acceleration.available() &&
            m_gpu_paint_resources && !m_gpu_paint_resources_dirty && !m_triangle_selectors.empty() &&
            m_triangle_selectors.size() == m_volumes_extruder_idxs.size() &&
            m_triangle_selectors.size() == m_gpu_paint_resources->mesh_count() &&
            gpu_paint_unused_physical_tail(plater->model(), before, physical_only(presets),
                !m_gpu_paint_page_legacy_materialization_required && !gpu_paint_compatibility_close_required() &&
                    !gpu_paint_scene_handoff_pending() && !m_gpu_paint_entry_transaction,
                // An initialized snapshot cursor is normal even before the first stroke.
                // The per-volume history checks include Redo at cursor zero.
                m_gpu_paint_history_paint_snapshot_volumes.empty() && m_gpu_paint_history_transition_predecessors.empty() &&
                    gpu_paint_legacy_edit_allowed("physical_tail"));

        // Keep reentrant Sidebar refresh out of a half-updated palette. Only
        // a proven unused tail can leave the idle local owners installed.
        m_filament_remap_applying = true;
        ScopeGuard applying_guard([this] { m_filament_remap_applying = false; });
        const auto retire = [this] {
            if (m_gpu_paint_acceleration.available())
                begin_gpu_paint_conversion(false);
            release_gpu_paint_mesh_resources();
            m_triangle_selectors.clear();
            m_gpu_paint_entry_max_states.clear();
        };
        if (!retain)
            retire();
        m_seed_fill_last_mesh_id = -1;
        m_button_down = Button::None;
        m_last_mouse_click = Vec2d::Zero();
        m_gpu_paint_cursor_hover_motion_active = false;

        const bool changed = mutation();
        if (retain) {
            // The real deletion still runs through Sidebar. A repaired
            // annotation or unexpected namespace change voids the proof.
            const auto after = gpu_paint_prepare_filament_remap(plater->model());
            const auto* active = m_c->selection_info()->model_object();
            retain = after && after->project_id == project_id && generation == m_gpu_paint_callback_generation &&
                wxGetApp().preset_bundle == presets && physical_only(presets) &&
                presets->filament_presets.size() == (changed ? before - 1u : before) &&
                active && active->id().id == object_id && get_extruder_id_for_volumes(*active) == m_volumes_extruder_idxs &&
                std::equal(boundary->epochs.begin(), boundary->epochs.end(), after->epochs.begin(), after->epochs.end(),
                    [](const auto& a, const auto& b) {
                        return a.volume_id == b.volume_id && a.object_id == b.object_id &&
                            a.annotation_timestamp == b.annotation_timestamp && a.owned == b.owned;
                    });
            if (!retain)
                retire();
        }
        // Accepted work is already drained. Retire queued Redo too: its frozen
        // target IDs belong to the old palette even when the mesh is unchanged.
        if (changed)
            clear_gpu_paint_queue();
        if (changed && !gpu_paint_finish_filament_remap(plater->model(), *boundary)) {
            abort_gpu_paint_entry(false);
            return;
        }
        if (changed) {
            // MMU uses the main Undo stack. Old snapshots contain old material
            // IDs; seed the same boundary as entry, without toggling the gizmo.
            plater->clear_undo_redo_stack_main();
            plater->take_snapshot(get_gizmo_entering_text(), UndoRedo::SnapshotType::EnteringGizmo);
        }

        if (retain) {
            m_gpu_paint_entry_import_snapshot = plater->get_active_snapshot_time();
            m_gpu_paint_history_snapshot_time = m_gpu_paint_entry_import_snapshot;
            m_gpu_paint_history_snapshot_time_valid = true;
            on_filament_palette_appended(); // Refresh selector colors and the smaller import limit.
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_filament_remap result=unused_tail_kept_session"
                    << " changed=" << changed << " project_id=" << project_id
                    << " object_id=" << object_id << " painter_kept_open=1";
            });
            return;
        }

        m_parent.reload_scene(false);

        // Reuse normal bounded entry/import and its capability/failure guards.
        // No tool/camera state or model-sized duplicate paint tree is needed.
        if (m_gpu_paint_acceleration.available())
            begin_gpu_paint_conversion(true);
        else
            finish_gpu_paint_conversion(true);
        m_filament_remap_applying = false;
        m_schedule_update = true;
        data_changed(false);
        m_parent.set_as_dirty();
        m_parent.request_extra_frame();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_filament_remap result=session_refreshed"
                << " changed=" << changed << " project_id=" << project_id
                << " object_id=" << object_id << " painter_kept_open=1";
        });
    };
    const auto action = GpuPaintDeferredPainterAction::internal_reset(change, release_request);
    if (!defer_deactivation(action))
        complete_gpu_paint_deferred_action(action);
}

void GLGizmoMmuSegmentation::request_filament_change(bool add)
{
    auto* plater = wxGetApp().plater();
    // The manager can still hold this gizmo after its selection data was released.
    const auto* selection = m_state == On && m_c ? m_c->selection_info() : nullptr;
    const ModelObject* object = selection ? selection->model_object() : nullptr;
    if (plater == nullptr || object == nullptr || plater->gpu_paint_project_save().busy() ||
        m_filament_change_requests.pending() || m_filament_remap_requests.pending() ||
        !gpu_paint_input_activity().can_begin() ||
        gpu_paint_project_page_state(plater->model().id().id) != GpuPaintProjectPageState::NotRequired)
        return;

    const auto lifetime = std::weak_ptr<uint8_t>(m_gpu_paint_finalization_lifetime);
    const auto generation = m_gpu_paint_callback_generation;
    const auto project_id = plater->model().id().id;
    const auto object_id = object->id().id;
    const auto snapshot_time = plater->get_active_snapshot_time();
    const auto scope_valid = [this, lifetime, generation, plater, project_id, object_id, snapshot_time] {
        return !lifetime.expired() && generation == m_gpu_paint_callback_generation &&
            m_state == On && wxGetApp().plater() == plater &&
            plater->model().id().id == project_id &&
            plater->get_active_snapshot_time() == snapshot_time &&
            m_c && m_c->selection_info() && m_c->selection_info()->model_object() != nullptr &&
            m_c->selection_info()->model_object()->id().id == object_id;
    };
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_filament_change result=requested"
            << " add=" << add << " project_id=" << project_id << " object_id=" << object_id
            << " physical_count=" << wxGetApp().preset_bundle->filament_presets.size();
    });
    const auto request_token = m_filament_change_requests.begin();
    if (request_token == 0u)
        return;
    const auto execute_request = [this, lifetime, generation, plater, project_id, object_id, add, scope_valid, request_token](bool palette_only) {
        if (lifetime.expired() || generation != m_gpu_paint_callback_generation)
            return;
        if (!scope_valid() || palette_only != (add && can_append_filament_palette()))
            return;

        const bool keep_open = !palette_only && (add || plater->sidebar().filament_size() > 1);
        const auto mutation_scope_valid = [this, lifetime, plater, project_id, object_id, palette_only, keep_open, scope_valid] {
            if (palette_only)
                return scope_valid() && gpu_paint_input_activity().can_begin() &&
                    can_append_filament_palette() &&
                    gpu_paint_project_page_state(project_id) == GpuPaintProjectPageState::NotRequired;
            if (lifetime.expired() || wxGetApp().plater() != plater ||
                plater->model().id().id != project_id ||
                m_state != (keep_open ? On : Off) ||
                m_parent.get_gizmos_manager().get_current_type() !=
                    (keep_open ? GLGizmosManager::MmuSegmentation : GLGizmosManager::Undefined))
                return false;
            const int selected_object = m_parent.get_selection().get_object_idx();
            return selected_object >= 0 && size_t(selected_object) < plater->model().objects.size() &&
                plater->model().objects[size_t(selected_object)]->id().id == object_id;
        };
        const auto change = [this, lifetime, plater, project_id, add, palette_only, keep_open, mutation_scope_valid, request_token]() -> bool {
            if (!mutation_scope_valid())
                return false;
            // A remap can resume after normal shutdown cancelled the posted
            // request. Its synchronous mutation gets a fresh token; a palette
            // append still owns the token claimed by this posted request.
            const auto mutation_token = m_filament_change_requests.pending() ?
                request_token : m_filament_change_requests.begin();
            if (!m_filament_change_requests.owns(mutation_token))
                return false;
            m_filament_palette_update_only = palette_only;
            ScopeGuard pending_guard([this, lifetime, mutation_token] {
                if (!lifetime.expired() && m_filament_change_requests.complete(mutation_token))
                    m_filament_palette_update_only = false;
            });
            if ((add && !plater->sidebar().can_add_filament()) ||
                (!add && plater->sidebar().filament_size() <= 1))
                return false;
            // Only an ID remap consumes the exact legacy annotation. A
            // physical append keeps Page ownership and the active Undo chain.
            if (!palette_only && !plater->gpu_paint_filament_change_admitted()) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_filament_change result=rejected reason=consumer_admission"
                        << " add=" << add << " palette_only=" << palette_only
                        << " project_id=" << project_id;
                });
                return false;
            }

            // A palette-only append keeps its native Page/history untouched.
            const auto remap_boundary = (palette_only || keep_open) ? std::nullopt : gpu_paint_prepare_filament_remap(plater->model());
            if (!palette_only && !keep_open && !remap_boundary)
                return false;

            const size_t selected = m_selected_extruder_idx;
            const auto* selected_mixed = wxGetApp().preset_bundle->mixed_filaments.mixed_filament_from_id(
                static_cast<unsigned int>(selected + 1u), wxGetApp().preset_bundle->filament_presets.size());
            const uint64_t selected_mixed_id = selected_mixed != nullptr ? selected_mixed->stable_id : 0u;

            // ID remaps run after exact publication. A plain append
            // only expands the palette and keeps the current Page and Undo chain.
            // Historical mixed IDs would otherwise name newly added physical
            // filaments; use the same history boundary as filament deletion.
            const size_t physical_count_before = wxGetApp().preset_bundle->filament_presets.size();
            if (add && !palette_only)
                plater->clear_undo_redo_stack_main();
            if (add)
                plater->sidebar().add_filament();
            else
                plater->sidebar().delete_filament();

            if (lifetime.expired() || wxGetApp().plater() != plater || plater->model().id().id != project_id)
                return false;
            const size_t physical_count_after = wxGetApp().preset_bundle->filament_presets.size();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_filament_change result="
                    << (physical_count_after != physical_count_before ? "applied" : "no_change")
                    << " add=" << add << " palette_only=" << palette_only
                    << " project_id=" << project_id
                    << " physical_count_before=" << physical_count_before
                    << " physical_count_after=" << physical_count_after;
            });

            if (remap_boundary && !gpu_paint_finish_filament_remap(plater->model(), *remap_boundary))
                return false;
            const size_t physical_count = wxGetApp().preset_bundle->filament_presets.size();
            m_selected_extruder_idx = physical_count == 0u ? 0u : std::min(selected, physical_count - 1u);
            if (selected_mixed_id != 0u) {
                size_t virtual_idx = physical_count;
                for (const auto& mixed : wxGetApp().preset_bundle->mixed_filaments.mixed_filaments()) {
                    if (!mixed.occupies_virtual_slot())
                        continue;
                    if (mixed.stable_id == selected_mixed_id) {
                        m_selected_extruder_idx = virtual_idx;
                        break;
                    }
                    ++virtual_idx;
                }
            }
            if (palette_only) {
                on_filament_palette_appended();
            } else {
                init_extruders_data();
                if (!keep_open && physical_count > 1u && mutation_scope_valid())
                    m_parent.get_gizmos_manager().open_gizmo(GLGizmosManager::EType::MmuSegmentation);
            }
            m_parent.set_as_dirty();
            m_parent.request_extra_frame();
            return physical_count_after != physical_count_before;
        };
        if (palette_only) {
            change();
        } else if (keep_open) {
            remap_filaments_in_place(change, !add);
        } else if (!plater->defer_gizmo_action(change)) {
            plater->exit_gizmo();
            if (!gpu_paint_defer_project_page_action(project_id, change))
                change();
        }
    };
    GpuPaintFilamentChangeCallbacks callbacks;
    callbacks.observe = [this, project_id, add, scope_valid] {
        GpuPaintFilamentChangeContext context;
        context.scope_valid = scope_valid();
        if (!context.scope_valid)
            return context;
        context.input = gpu_paint_input_activity();
        context.project_publication_pending =
            gpu_paint_project_page_state(project_id) != GpuPaintProjectPageState::NotRequired;
        context.add = add;
        context.virtual_slots_present =
            wxGetApp().preset_bundle->mixed_filaments.virtual_count() != 0u;
        context.annotation_preserved = can_append_filament_palette();
        return context;
    };
    callbacks.append_palette = [execute_request] { execute_request(true); };
    callbacks.remap_boundary = [execute_request] { execute_request(false); };
    // The claim belongs to the posted request, including any copies of this
    // callback. A duplicate must not clear a newer request's pending flag.
    GpuPaintFilamentChangeAction action(std::move(callbacks));
    wxGetApp().CallAfter([this, lifetime, project_id, add, request_token, action] {
        // Scope/generation rejection still releases this request. Matching the
        // token prevents an old or duplicate callback from clearing a newer one.
        ScopeGuard request_guard([this, lifetime, request_token] {
            if (!lifetime.expired())
                (void)m_filament_change_requests.complete(request_token);
        });
        const auto route = action.dispatch();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_filament_change result=dispatched"
                << " add=" << add << " project_id=" << project_id
                << " route=" << static_cast<unsigned>(route)
                << " legacy_projection_required=" << (route == GpuPaintFilamentChangeRoute::RemapBoundary);
        });
    });
}

bool GLGizmoMmuSegmentation::on_init()
{
    // BBS
    m_shortcut_key = WXK_CONTROL_N;

    m_desc["clipping_of_view_caption"] = _L("Alt + Mouse wheel");
    m_desc["clipping_of_view"]     = _L("Section view");
    m_desc["reset_direction"]     = _L("Reset direction");
    m_desc["cursor_size_caption"]  = _L("Ctrl + Mouse wheel");
    m_desc["cursor_size"]          = _L("Pen size");
    m_desc["cursor_type"]          = _L("Pen shape");

    m_desc["paint_caption"]        = _L("Left mouse button");
    m_desc["paint"]                = _L("Paint");
    m_desc["erase_caption"]        = _L("Shift + Left mouse button");
    m_desc["erase"]                = _L("Erase");
    m_desc["shortcut_key_caption"] = _L("Key 1~9");
    m_desc["shortcut_key"]         = _L("Choose filament");
    m_desc["edge_detection"]       = _L("Edge detection");
    m_desc["same_color_connection"] = _L("Connected same color");
    m_desc["gap_area_caption"]     = _L("Ctrl + Mouse wheel");
    m_desc["gap_area"]             = _L("Gap area");
    m_desc["perform"]              = _L("Perform");

    m_desc["remove_all"]           = _L("Erase all painting");
    m_desc["circle"]               = _L("Circle");
    m_desc["sphere"]               = _L("Sphere");
    m_desc["pointer"]              = _L("Triangles");

    m_desc["filaments"]            = _L("Filaments");
    m_desc["tool_type"]            = _L("Tool type");
    m_desc["tool_brush"]           = _L("Brush");
    m_desc["tool_smart_fill"]      = _L("Smart fill");
    m_desc["tool_bucket_fill"]     = _L("Bucket fill");

    m_desc["smart_fill_angle_caption"] = _L("Ctrl + Mouse wheel");
    m_desc["smart_fill_angle"]     = _L("Smart fill angle");

    m_desc["height_range_caption"] = _L("Ctrl + Mouse wheel");
    m_desc["height_range"]         = _L("Height range");

    //add toggle wire frame hint
    m_desc["toggle_wireframe_caption"]        = _L("Alt + Shift + Enter");
    m_desc["toggle_wireframe"]                = _L("Toggle Wireframe");

    init_extruders_data();

    return true;
}

GLGizmoMmuSegmentation::GLGizmoMmuSegmentation(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id)
    : GLGizmoPainterBase(parent, icon_filename, sprite_id), m_current_tool(ImGui::CircleButtonIcon)
{
}

void GLGizmoMmuSegmentation::render_painter_gizmo()
{
    if (m_filament_remap_applying)
        return;
    ensure_assignable_extruder_selection(m_selected_extruder_idx, m_extruders_colors.size());
    const Selection& selection = m_parent.get_selection();

    glsafe(::glEnable(GL_BLEND));
    glsafe(::glEnable(GL_DEPTH_TEST));

    // Resolve height/raycast and the numeric editor before model shading, so
    // the contour uniforms refer to this frame's input rather than the last.
    m_gpu_height_preview_active = false;
    const bool gpu_height_cursor = m_tool_type == ToolType::BRUSH &&
        m_cursor_type == TriangleSelector::HEIGHT_RANGE && gpu_height_range_available(true);
    if (gpu_height_cursor)
        render_cursor();
    render_triangles(selection);

    m_c->object_clipper()->render_cut();
    m_c->instances_hider()->render_cut();
    if (!gpu_height_cursor)
        render_cursor();

    glsafe(::glDisable(GL_BLEND));
}

void GLGizmoMmuSegmentation::data_changed(bool is_serializing)
{
    if (m_filament_remap_applying)
        return;
    GLGizmoPainterBase::data_changed(is_serializing);
    if (m_state != On || wxGetApp().preset_bundle->printers.get_edited_preset().printer_technology() != ptFFF )
        return;

    ModelObject* model_object = m_c->selection_info()->model_object();
    const std::vector<ColorRGBA> current_extruder_colors = get_extruders_colors();
    const int prev_extruders_count = int(m_extruders_colors.size());
    const int current_extruders_count = int(current_extruder_colors.size());
    
    if (prev_extruders_count != current_extruders_count) {
        if (painting_filament_colors_count(current_extruder_colors.size()) > EXTRUDERS_LIMIT)
            show_notification_extruders_limit_exceeded();

        this->init_extruders_data();
        if (m_filament_palette_update_only)
            this->update_triangle_selectors_colors();
        else
            this->init_model_triangle_selectors();
    }
    else if (current_extruder_colors != m_extruders_colors) {
        this->init_extruders_data();
        // Only update colors, don't reinitialize triangle selectors to preserve painting data
        this->update_triangle_selectors_colors();
    }
    else if (model_object != nullptr && get_extruder_id_for_volumes(*model_object) != m_volumes_extruder_idxs) {
        this->init_model_triangle_selectors();
    }
    // Visibility can change independently of the full palette.
    ensure_selected_filament_is_visible();
}

void GLGizmoMmuSegmentation::render_triangles(const Selection &selection) const
{
    ClippingPlaneDataWrapper clp_data = this->get_clipping_plane_data();
    auto* shader = wxGetApp().get_shader("mm_gouraud");
    if (!shader)
        return;
    shader->start_using();
    shader->set_uniform("clipping_plane", clp_data.clp_dataf);
    shader->set_uniform("z_range", clp_data.z_range);
    shader->set_uniform("slope.actived", m_parent.is_using_slope());
    ScopeGuard guard([shader]() {
        shader->stop_using();
    });

    //BBS: to improve the random white pixel issue
    glsafe(::glDisable(GL_CULL_FACE));

    const ModelObject *mo      = m_c->selection_info()->model_object();

    if (mo == nullptr)
    {
        return;
    }

    int                mesh_id = -1;
    for (const ModelVolume *mv : mo->volumes) {
        if (!mv->is_model_part())
            continue;

        ++mesh_id;

        // Safety check: m_triangle_selectors may be empty if gizmo state changed
        // during render (e.g. macOS Cocoa re-entrant event dispatch or wxBusyCursor
        // pumping events before selectors are initialized).
        if (mesh_id >= (int)m_triangle_selectors.size())
            break;

        const Transform3d trafo_matrix = get_painter_volume_transform(selection, *mo, *mv);

        const bool is_left_handed = trafo_matrix.matrix().determinant() < 0.0;
        if (is_left_handed)
            glsafe(::glFrontFace(GL_CW));

        const Camera& camera = wxGetApp().plater()->get_camera();
        const Transform3d& view_matrix = camera.get_view_matrix();
        shader->set_uniform("view_model_matrix", view_matrix * trafo_matrix);
        shader->set_uniform("projection_matrix", camera.get_projection_matrix());
        const Matrix3d view_normal_matrix = view_matrix.matrix().block(0, 0, 3, 3) * trafo_matrix.matrix().block(0, 0, 3, 3).inverse().transpose();
        shader->set_uniform("view_normal_matrix", view_normal_matrix);

        shader->set_uniform("volume_world_matrix", trafo_matrix);
        shader->set_uniform("volume_mirrored", is_left_handed);
        render_selector_mesh(mesh_id, trafo_matrix);

        if (is_left_handed)
            glsafe(::glFrontFace(GL_CCW));
    }
}

// BBS
bool GLGizmoMmuSegmentation::on_number_key_down(int number)
{
    ensure_selected_filament_is_visible();
    const auto ids = selectable_filament_ids();
    if (number > 0 && std::find(ids.begin(), ids.end(), static_cast<unsigned int>(number)) != ids.end())
        m_selected_extruder_idx = size_t(number - 1);

    return true;
}

bool GLGizmoMmuSegmentation::on_key_down_select_tool_type(int keyCode) {
    switch (keyCode)
    {
    case 'F':
        m_current_tool = ImGui::FillButtonIcon;
        break;
    case 'T':
        m_current_tool = ImGui::TriangleButtonIcon;
        break;
    case 'S':
        m_current_tool = ImGui::SphereButtonIcon;
        break;
    case 'C':
        m_current_tool = ImGui::CircleButtonIcon;
        break;
    case 'H':
        m_current_tool = ImGui::HeightRangeIcon;
        break;
    case 'G':
        m_current_tool = ImGui::GapFillIcon;
        break;
    default:
        return false;
        break;
    }
    return true;
}

static void render_extruders_combo(const std::string& label,
                                   const std::vector<std::string>& extruders,
                                   const std::vector<ColorRGBA>& extruders_colors,
                                   size_t& selection_idx)
{
    assert(!extruders_colors.empty());
    assert(extruders.size() == extruders_colors.size());

    const size_t visible_extruders = std::min(painting_filament_colors_count(extruders.size()), GLGizmoMmuSegmentation::EXTRUDERS_LIMIT);
    ensure_assignable_extruder_selection(selection_idx, visible_extruders);
    size_t selection_out = selection_idx;
    // It is necessary to use BeginGroup(). Otherwise, when using SameLine() is called, then other items will be drawn inside the combobox.
    ImGui::BeginGroup();
    ImVec2 combo_pos = ImGui::GetCursorScreenPos();
    if (ImGui::BeginCombo(label.c_str(), "")) {
        for (size_t extruder_idx = 0; extruder_idx < visible_extruders; ++extruder_idx) {
            const PresetBundle *bundle = wxGetApp().preset_bundle;
            if (bundle != nullptr && !is_user_visible_filament(unsigned(extruder_idx + 1),
                    current_physical_filaments_count(), bundle->mixed_filaments))
                continue;
            ImGui::PushID(int(extruder_idx));
            ImVec2 start_position = ImGui::GetCursorScreenPos();
            const bool is_assignable = runtime_filament_is_assignable(extruder_idx);
            if (!is_assignable) {
                ImGui::PushItemFlag(ImGuiItemFlags_Disabled, true);
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * 0.45f);
            }

            if (ImGui::Selectable("", extruder_idx == selection_idx) && is_assignable)
                selection_out = extruder_idx;

            ImGui::SameLine();
            ImGuiStyle &style  = ImGui::GetStyle();
            float       height = ImGui::GetTextLineHeight();
            ImGui::GetWindowDrawList()->AddRectFilled(start_position, ImVec2(start_position.x + height + height / 2, start_position.y + height), ImGuiWrapper::to_ImU32(extruders_colors[extruder_idx]));
            ImGui::GetWindowDrawList()->AddRect(start_position, ImVec2(start_position.x + height + height / 2, start_position.y + height), IM_COL32_BLACK);

            ImGui::SetCursorScreenPos(ImVec2(start_position.x + height + height / 2 + style.FramePadding.x, start_position.y));
            ImGui::Text("%s", extruders[extruder_idx].c_str());
            if (!is_assignable) {
                ImGui::PopStyleVar();
                ImGui::PopItemFlag();
            }
            ImGui::PopID();
        }

        ImGui::EndCombo();
    }

    ImVec2      backup_pos = ImGui::GetCursorScreenPos();
    ImGuiStyle &style      = ImGui::GetStyle();

    ImGui::SetCursorScreenPos(ImVec2(combo_pos.x + style.FramePadding.x, combo_pos.y + style.FramePadding.y));
    ImVec2 p      = ImGui::GetCursorScreenPos();
    float  height = ImGui::GetTextLineHeight();

    ImGui::GetWindowDrawList()->AddRectFilled(p, ImVec2(p.x + height + height / 2, p.y + height), ImGuiWrapper::to_ImU32(extruders_colors[selection_idx]));
    ImGui::GetWindowDrawList()->AddRect(p, ImVec2(p.x + height + height / 2, p.y + height), IM_COL32_BLACK);

    ImGui::SetCursorScreenPos(ImVec2(p.x + height + height / 2 + style.FramePadding.x, p.y));
    ImGui::Text("%s", extruders[selection_out].c_str());
    ImGui::SetCursorScreenPos(backup_pos);
    ImGui::EndGroup();

    selection_idx = selection_out;
}

void GLGizmoMmuSegmentation::show_tooltip_information()
{
    std::vector<std::string> tip_items;
    switch (m_tool_type) {
        case ToolType::BRUSH:
            tip_items = {"paint", "erase", "cursor_size", "clipping_of_view", "toggle_wireframe"};
            break;
        case ToolType::BUCKET_FILL:
            tip_items = {"paint", "erase", "smart_fill_angle", "clipping_of_view", "toggle_wireframe"};
            break;
        case ToolType::SMART_FILL:
            // TODO:
            break;
        case ToolType::GAP_FILL:
            tip_items = {"gap_area", "toggle_wireframe"};
            break;
        default:
            break;
    }
    GLGizmosManager::ShortcutHelpRows rows;
    for (const auto& item : tip_items)
        rows.emplace_back(m_desc.at(std::string(item) + "_caption"), m_desc.at(item));
    m_parent.get_gizmos_manager().render_shortcut_help(rows);
}

void GLGizmoMmuSegmentation::on_render_input_window(float x, float y, float bottom_limit, bool force_update_pos)
{
    if (!m_c->selection_info()->model_object()) return;
    if (Test::enable_test) Test::gpu_paint_test_begin_ui_frame();

    const float approx_height = m_imgui->scaled(22.0f);
    y = std::min(y, bottom_limit - approx_height);
    GizmoImguiSetNextWIndowPos(x, y, ImGuiCond_Always, 0.0f, 0.0f, force_update_pos);
    wchar_t old_tool = m_current_tool;

    // BBS
    ImGuiWrapper::push_toolbar_style(m_parent.get_scale());
    GizmoImguiBegin(get_name(false), ImGuiWrapper::TOOLBAR_WINDOW_FLAGS);

    // Align slider controls across tool modes.
    const float space_size = m_imgui->get_style_scaling() * 8;
    const float clipping_slider_left = m_imgui->clipping_slider_offset(m_desc.at("clipping_of_view"), m_desc.at("reset_direction"));
    const float cursor_slider_left = m_imgui->calc_text_size(m_desc.at("cursor_size")).x + m_imgui->scaled(1.5f);
    const float smart_fill_slider_left = m_imgui->calc_text_size(m_desc.at("smart_fill_angle")).x + m_imgui->scaled(1.5f);
    const float edge_detect_slider_left = m_imgui->calc_text_size(m_desc.at("edge_detection")).x + m_imgui->scaled(1.f);
    const float gap_area_slider_left = m_imgui->calc_text_size(m_desc.at("gap_area")).x + m_imgui->scaled(1.5f) + space_size;
    const float height_range_slider_left = m_imgui->calc_text_size(m_desc.at("height_range")).x + m_imgui->scaled(2.f);

    const float rotation_slider_left = m_imgui->calc_text_size(_L("Rotate horizontally")).x + m_imgui->scaled(1.5f);
    const float circle_max_width = std::max(rotation_slider_left, std::max(clipping_slider_left,cursor_slider_left));
    const float height_max_width = std::max(clipping_slider_left,height_range_slider_left);
    const float sliders_left_width = std::max(smart_fill_slider_left,
                                         std::max(cursor_slider_left, std::max(edge_detect_slider_left, std::max(gap_area_slider_left, std::max(height_range_slider_left,
                                                                                                                                              clipping_slider_left))))) + space_size;
    const float slider_icon_width = m_imgui->get_slider_icon_size().x;
    const int max_filament_items_per_line = 8;
    const float empty_button_width = m_imgui->calc_button_size("").x;
    const float filament_item_width = empty_button_width + m_imgui->scaled(1.5f);

    const float sliders_width = m_imgui->scaled(7.0f);
    const float drag_left_width = ImGui::GetStyle().WindowPadding.x + sliders_width - space_size;

    const float max_tooltip_width = ImGui::GetFontSize() * 20.0f;
    m_imgui->text(m_desc.at("filaments"));

    const bool palette_busy = m_filament_change_requests.pending() || m_filament_remap_requests.pending() ||
        wants_canvas_navigation_only() ||
        m_button_down != Button::None || m_gpu_paint_stroke_session.active ||
        gpu_paint_project_page_state(wxGetApp().plater()->model().id().id) != GpuPaintProjectPageState::NotRequired;
    const float filament_control_size = ImGui::GetFrameHeight();
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.f, 0.f, 0.f, 0.f));
    m_imgui->disabled_begin(palette_busy || !wxGetApp().plater()->sidebar().can_add_filament());
    const bool add_filament = ImGui::Button("+##paint_add_filament", ImVec2(filament_control_size, filament_control_size));
    if (Test::enable_test) {
        const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        Test::gpu_paint_test_record_ui_rect("filament.add", a.x, a.y, b.x, b.y,
            !palette_busy && wxGetApp().plater()->sidebar().can_add_filament(), false);
    }
    m_imgui->disabled_end();
    if (ImGui::IsItemHovered())
        m_imgui->tooltip(_L("Add one filament"), max_tooltip_width);
    ImGui::SameLine();
    m_imgui->disabled_begin(palette_busy || wxGetApp().plater()->sidebar().filament_size() <= 1);
    const bool delete_filament = ImGui::Button("-##paint_delete_filament", ImVec2(filament_control_size, filament_control_size));
    if (Test::enable_test) {
        const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        Test::gpu_paint_test_record_ui_rect("filament.remove", a.x, a.y, b.x, b.y,
            !palette_busy && wxGetApp().plater()->sidebar().filament_size() > 1, false);
    }
    m_imgui->disabled_end();
    if (ImGui::IsItemHovered())
        m_imgui->tooltip(_L("Remove last filament"), max_tooltip_width);
    ImGui::PopStyleColor();
    if (add_filament || delete_filament)
        request_filament_change(add_filament);

    float start_pos_x = ImGui::GetCursorPos().x;
    const ImVec2 max_label_size = ImGui::CalcTextSize("99", NULL, true);
    const float item_spacing = m_imgui->scaled(0.8f);
    ensure_selected_filament_is_visible();
    const auto visible_filament_ids = selectable_filament_ids();
    for (size_t visible_idx = 0; visible_idx < visible_filament_ids.size(); ++visible_idx) {
        const size_t extruder_idx = visible_filament_ids[visible_idx] - 1;
        const ColorRGBA &extruder_color = m_extruders_colors[extruder_idx];
        ImVec4           color_vec      = ImGuiWrapper::to_ImVec4(extruder_color);
        std::string color_label = std::string("##extruder color ") + std::to_string(extruder_idx);
        std::string item_text = std::to_string(extruder_idx + 1);
        const ImVec2 label_size = ImGui::CalcTextSize(item_text.c_str(), NULL, true);

        const ImVec2 button_size(max_label_size.x + m_imgui->scaled(0.5f),0.f);

        float button_offset = start_pos_x;
        if (visible_idx % max_filament_items_per_line != 0) {
            button_offset += filament_item_width * (visible_idx % max_filament_items_per_line);
            ImGui::SameLine(button_offset);
        }

        // draw filament background. Unavailable Texture slots keep their stable
        // runtime position, but every UI commit path treats them as disabled.
        const bool is_assignable = runtime_filament_is_assignable(size_t(extruder_idx));
        ImGuiColorEditFlags flags = ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel | ImGuiColorEditFlags_NoPicker | ImGuiColorEditFlags_NoTooltip;
        if (m_selected_extruder_idx != extruder_idx) flags |= ImGuiColorEditFlags_NoBorder;
        if (!is_assignable) {
            ImGui::PushItemFlag(ImGuiItemFlags_Disabled, true);
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * 0.45f);
        }
        #ifdef __APPLE__
            ImGui::PushStyleColor(ImGuiCol_FrameBg, ImGuiWrapper::COL_ORCA); // ORCA use orca color for selected filament border
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0);
            bool color_picked = ImGui::ColorButton(color_label.c_str(), color_vec, flags, button_size);
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(1);
        #else
            ImGui::PushStyleColor(ImGuiCol_FrameBg, ImGuiWrapper::COL_CREALITY); // ORCA use orca color for selected filament border
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 2.0);
            bool color_picked = ImGui::ColorButton(color_label.c_str(), color_vec, flags, button_size);
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(1);
        #endif
        if (!is_assignable) {
            ImGui::PopStyleVar();
            ImGui::PopItemFlag();
        }
        if (Test::enable_test) {
            const auto a=ImGui::GetItemRectMin(), b=ImGui::GetItemRectMax();
            Test::gpu_paint_test_record_ui_rect("palette."+std::to_string(extruder_idx+1),a.x,a.y,b.x,b.y,true,m_selected_extruder_idx==extruder_idx);
        }
        if (color_picked && is_assignable) { m_selected_extruder_idx = size_t(extruder_idx); }

        if (is_assignable && extruder_idx < 16 && ImGui::IsItemHovered()) m_imgui->tooltip(_L("Shortcut Key ") + std::to_string(extruder_idx + 1), max_tooltip_width);

        // draw filament id
        float gray = 0.299 * extruder_color.r() + 0.587 * extruder_color.g() + 0.114 * extruder_color.b();
        ImGui::SameLine(button_offset + (button_size.x - label_size.x) / 2.f);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {10.0,15.0});
        const float item_alpha = is_assignable ? 1.0f : 0.45f;
        if (gray * 255.f < 80.f)
            ImGui::TextColored(ImVec4(1.0f, 1.0f, 1.0f, item_alpha), "%s", item_text.c_str());
        else
            ImGui::TextColored(ImVec4(0.0f, 0.0f, 0.0f, item_alpha), "%s", item_text.c_str());

        ImGui::PopStyleVar();
    }
    //ImGui::NewLine();
    ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.1));

    m_imgui->text(m_desc.at("tool_type"));

    std::array<wchar_t, 6> tool_ids;
    tool_ids = { ImGui::CircleButtonIcon, ImGui::SphereButtonIcon, ImGui::TriangleButtonIcon, ImGui::HeightRangeIcon, ImGui::FillButtonIcon, ImGui::GapFillIcon };
    std::array<wchar_t, 6> icons;
    if (m_is_dark_mode)
        icons = { ImGui::CircleButtonDarkIcon, ImGui::SphereButtonDarkIcon, ImGui::TriangleButtonDarkIcon, ImGui::HeightRangeDarkIcon, ImGui::FillButtonDarkIcon, ImGui::GapFillDarkIcon };
    else
        icons = { ImGui::CircleButtonIcon, ImGui::SphereButtonIcon, ImGui::TriangleButtonIcon, ImGui::HeightRangeIcon, ImGui::FillButtonIcon, ImGui::GapFillIcon };
    std::array<wxString, 6> tool_tips = { _L("Circle"), _L("Sphere"), _L("Triangle"), _L("Height Range"), _L("Fill"), _L("Gap Fill") };
    const ImVec2 tool_size(28.f * m_parent.get_scale(), 28.f * m_parent.get_scale());
    for (int i = 0; i < tool_ids.size(); i++) {
        std::string  str_label = std::string("");
        std::wstring btn_name  = icons[i] + boost::nowide::widen(str_label);

        if (i != 0) ImGui::SameLine();
        const bool pending_cpu_tool = wants_canvas_navigation_only() && i != 0 && i != 1 && i != 3;
        m_imgui->disabled_begin(pending_cpu_tool);
        const bool btn_clicked = ImGuiWrapper::paint_tool_button(into_u8(btn_name).c_str(), tool_size, m_current_tool == tool_ids[i]);
        m_imgui->disabled_end();
        if (Test::enable_test) {
            static const char* ids[]={"tool.circle","tool.sphere","tool.triangle","tool.height","tool.fill","tool.gap"};
            const auto a=ImGui::GetItemRectMin(), b=ImGui::GetItemRectMax();
            Test::gpu_paint_test_record_ui_rect(ids[i],a.x,a.y,b.x,b.y,!pending_cpu_tool,m_current_tool==tool_ids[i]);
        }

        if (btn_clicked && m_current_tool != tool_ids[i]) {
            m_current_tool = tool_ids[i];
            for (auto &triangle_selector : m_triangle_selectors) {
                triangle_selector->seed_fill_unselect_all_triangles();
                triangle_selector->request_update_render_data();
            }
        }

        if (ImGui::IsItemHovered()) {
            m_imgui->tooltip(tool_tips[i], max_tooltip_width);
        }
    }

    ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.1));

    if (m_current_tool != old_tool)
        this->tool_changed(old_tool, m_current_tool);

    if (m_current_tool == ImGui::CircleButtonIcon || m_current_tool == ImGui::SphereButtonIcon) {
        if (m_current_tool == ImGui::CircleButtonIcon)
            m_cursor_type = TriangleSelector::CursorType::CIRCLE;
        else
             m_cursor_type = TriangleSelector::CursorType::SPHERE;
        m_tool_type = ToolType::BRUSH;

        ImGui::AlignTextToFramePadding();
        m_imgui->text(m_desc.at("cursor_size"));
        ImGui::SameLine(circle_max_width);
        ImGui::PushItemWidth(sliders_width);
        m_imgui->bbl_slider_float_style("##cursor_radius", &m_cursor_radius, CursorRadiusMin, CursorRadiusMax, "%.2f", 1.0f, true);
        if (Test::enable_test) {
            const auto a=ImGui::GetItemRectMin(), b=ImGui::GetItemRectMax();
            Test::gpu_paint_test_record_ui_rect("cursor.radius",a.x,a.y,b.x,b.y,true,false);
        }
        ImGui::SameLine(drag_left_width + circle_max_width);
        /*ImGui::PushItemWidth(1.5 * slider_icon_width);
        ImGui::BBLDragFloat("##cursor_radius_input", &m_cursor_radius, 0.05f, 0.0f, 0.0f, "%.2f");*/

        cp_drag_float("##cursor_radius_input", &m_cursor_radius, 0.1f, CursorRadiusMin, CursorRadiusMax, "%.2f");
        ImGui::Dummy(ImVec2(0,0));

        ImGui::Separator();
        auto clp_dist = float(m_c->object_clipper()->get_position());
        const bool slider_clp_dist = render_section_view_slider(clp_dist, circle_max_width, sliders_width,
            m_desc.at("clipping_of_view"), m_desc.at("reset_direction"));
        ImGui::SameLine(drag_left_width + circle_max_width);
        /*ImGui::PushItemWidth(1.5 * slider_icon_width);
        bool b_clp_dist_input = ImGui::BBLDragFloat("##clp_dist_input", &clp_dist, 0.05f, 0.0f, 0.0f, "%.2f");*/

        bool b_clp_dist_input = cp_drag_float("##clp_dist_input", &clp_dist, 0.05f, 0.f, 1.f, "%.2f");
        ImGui::Dummy(ImVec2(0, 0));

        if (slider_clp_dist || b_clp_dist_input) { m_c->object_clipper()->set_position_by_ratio(clp_dist, true); }

    } else if (m_current_tool == ImGui::TriangleButtonIcon) {
        m_cursor_type = TriangleSelector::CursorType::POINTER;
        m_tool_type   = ToolType::BRUSH;

        auto clp_dist = float(m_c->object_clipper()->get_position());
        const bool slider_clp_dist = render_section_view_slider(clp_dist, clipping_slider_left, sliders_width,
            m_desc.at("clipping_of_view"), m_desc.at("reset_direction"));
        ImGui::SameLine(drag_left_width + clipping_slider_left);
        ImGui::PushItemWidth(1.5 * slider_icon_width);
        bool b_clp_dist_input = ImGui::BBLDragFloat("##clp_dist_input", &clp_dist, 0.05f, 0.0f, 0.0f, "%.2f");

        if (slider_clp_dist || b_clp_dist_input) { m_c->object_clipper()->set_position_by_ratio(clp_dist, true); }

    } else if (m_current_tool == ImGui::FillButtonIcon) {
        m_cursor_type = TriangleSelector::CursorType::POINTER;
        m_tool_type = ToolType::BUCKET_FILL;

        auto clear_fill_preview = [this]() {
            for (auto &triangle_selector : m_triangle_selectors) {
                triangle_selector->seed_fill_unselect_all_triangles();
                triangle_selector->request_update_render_data();
            }
            m_parent.set_as_dirty();
            m_parent.request_extra_frame();
        };
        ImGuiWrapper::push_radio_style();
        if (ImGui::RadioButton(m_desc.at("edge_detection").ToUTF8().data(), m_detect_geometry_edge)) {
            m_detect_geometry_edge = true;
            m_smart_fill_angle = m_last_edge_detection_smart_fill_angle;
            clear_fill_preview();
        }
        if (Test::enable_test) {
            const auto a=ImGui::GetItemRectMin(), b=ImGui::GetItemRectMax();
            Test::gpu_paint_test_record_ui_rect("fill.edge_detection",a.x,a.y,b.x,b.y,true,m_detect_geometry_edge);
        }
        ImGui::SameLine();
        if (ImGui::RadioButton(m_desc.at("same_color_connection").ToUTF8().data(), !m_detect_geometry_edge)) {
            if (m_detect_geometry_edge)
                m_last_edge_detection_smart_fill_angle = m_smart_fill_angle;
            m_detect_geometry_edge = false;
            m_smart_fill_angle = -1.f;
            clear_fill_preview();
        }
        if (Test::enable_test) {
            const auto a=ImGui::GetItemRectMin(), b=ImGui::GetItemRectMax();
            Test::gpu_paint_test_record_ui_rect("fill.same_color",a.x,a.y,b.x,b.y,true,!m_detect_geometry_edge);
        }
        ImGuiWrapper::pop_radio_style();

        if (m_detect_geometry_edge) {
            ImGui::AlignTextToFramePadding();
            m_imgui->text(m_desc["smart_fill_angle"]);
            std::string format_str = std::string("%.f") + I18N::translate_utf8("°", "Face angle threshold,"
                                                                                    "placed after the number with no whitespace in between.");
            ImGui::SameLine(sliders_left_width);
            ImGui::PushItemWidth(sliders_width);
            const bool angle_slider_changed = m_imgui->bbl_slider_float_style("##smart_fill_angle", &m_smart_fill_angle, SmartFillAngleMin, SmartFillAngleMax, format_str.data(), 1.0f, true);
            if (Test::enable_test) {
                const auto a=ImGui::GetItemRectMin(), b=ImGui::GetItemRectMax();
                Test::gpu_paint_test_record_ui_rect("fill.angle",a.x,a.y,b.x,b.y,true,false);
            }
            ImGui::SameLine(drag_left_width + sliders_left_width);
            ImGui::PushItemWidth(1.5 * slider_icon_width);
            const bool angle_input_changed = ImGui::BBLDragFloat("##smart_fill_angle_input", &m_smart_fill_angle, 0.05f, SmartFillAngleMin, SmartFillAngleMax, "%.2f");
            if (angle_slider_changed || angle_input_changed) {
                m_smart_fill_angle = std::clamp(m_smart_fill_angle, SmartFillAngleMin, SmartFillAngleMax);
                clear_fill_preview();
            }
            m_last_edge_detection_smart_fill_angle = m_smart_fill_angle;
        } else {
            // set to negative value to disable edge detection
            m_smart_fill_angle = -1.f;
        }
        ImGui::Separator();
        auto clp_dist = float(m_c->object_clipper()->get_position());
        const bool slider_clp_dist = render_section_view_slider(clp_dist, sliders_left_width, sliders_width,
            m_desc.at("clipping_of_view"), m_desc.at("reset_direction"));
        if (Test::enable_test) {
            const auto a=ImGui::GetItemRectMin(), b=ImGui::GetItemRectMax();
            Test::gpu_paint_test_record_ui_rect("fill.clip",a.x,a.y,b.x,b.y,true,clp_dist>0.f);
        }
        ImGui::SameLine(drag_left_width + sliders_left_width);
        ImGui::PushItemWidth(1.5 * slider_icon_width);
        bool b_clp_dist_input = ImGui::BBLDragFloat("##clp_dist_input", &clp_dist, 0.05f, 0.0f, 0.0f, "%.2f");

        if (slider_clp_dist || b_clp_dist_input) { m_c->object_clipper()->set_position_by_ratio(clp_dist, true);}

    } else if (m_current_tool == ImGui::HeightRangeIcon) {
        m_tool_type   = ToolType::BRUSH;
        m_cursor_type = TriangleSelector::CursorType::HEIGHT_RANGE;
        ImGui::AlignTextToFramePadding();
        m_imgui->text(m_desc["height_range"] + ":");
        ImGui::SameLine(height_max_width);
        ImGui::PushItemWidth(sliders_width);
        std::string format_str = std::string("%.2f") + I18N::translate_utf8("mm", "Heigh range," "Facet in [cursor z, cursor z + height] will be selected.");
        m_imgui->bbl_slider_float_style("##cursor_height", &m_cursor_height, CursorHeightMin, CursorHeightMax, format_str.data(), 1.0f, true);
        if (Test::enable_test) {
            const auto a=ImGui::GetItemRectMin(), b=ImGui::GetItemRectMax();
            Test::gpu_paint_test_record_ui_rect("height.range",a.x,a.y,b.x,b.y,true,false);
        }
        ImGui::SameLine(drag_left_width + height_max_width);
        ImGui::PushItemWidth(1.5 * slider_icon_width);
        ImGui::BBLDragFloat("##cursor_height_input", &m_cursor_height, 0.05f, 0.0f, 0.0f, "%.2f");

        ImGui::Separator();
        auto clp_dist = float(m_c->object_clipper()->get_position());
        const bool slider_clp_dist = render_section_view_slider(clp_dist, height_max_width, sliders_width,
            m_desc.at("clipping_of_view"), m_desc.at("reset_direction"));
        ImGui::SameLine(drag_left_width + height_max_width);
        ImGui::PushItemWidth(1.5 * slider_icon_width);
        bool b_clp_dist_input = ImGui::BBLDragFloat("##clp_dist_input", &clp_dist, 0.05f, 0.0f, 0.0f, "%.2f");

        if (slider_clp_dist || b_clp_dist_input) { m_c->object_clipper()->set_position_by_ratio(clp_dist, true); }

        m_imgui->bbl_checkbox(_L("Display height range from bottom"), m_show_height_range_by_imgui);
        if (Test::enable_test) {
            const auto a=ImGui::GetItemRectMin(), b=ImGui::GetItemRectMax();
            Test::gpu_paint_test_record_ui_rect("height.bottom_editor",a.x,a.y,b.x,b.y,true,m_show_height_range_by_imgui);
        }

        if (!m_show_height_range_by_imgui) {
            m_imgui->disabled_begin(true);
        }
        m_imgui->bbl_checkbox(_L("Place input box near mouse"), m_lock_x_for_height_bottom);

        if (!m_show_height_range_by_imgui) {
            m_imgui->disabled_end();
        }
    }
    else if (m_current_tool == ImGui::GapFillIcon) {
        m_tool_type = ToolType::GAP_FILL;
        m_cursor_type = TriangleSelector::CursorType::POINTER;
        ImGui::AlignTextToFramePadding();
        m_imgui->text(m_desc["gap_area"] + ":");
        ImGui::SameLine(gap_area_slider_left);
        ImGui::PushItemWidth(sliders_width);
        std::string format_str = std::string("%.2f") + I18N::translate_utf8("", "Triangle patch area threshold,""triangle patch will be merged to neighbor if its area is less than threshold");
        m_imgui->bbl_slider_float_style("##gap_area", &TriangleSelectorPatch::gap_area, TriangleSelectorPatch::GapAreaMin, TriangleSelectorPatch::GapAreaMax, format_str.data(), 1.0f, true);
        ImGui::SameLine(drag_left_width + gap_area_slider_left);
        ImGui::PushItemWidth(1.5 * slider_icon_width);
        ImGui::BBLDragFloat("##gap_area_input", &TriangleSelectorPatch::gap_area, 0.05f, 0.0f, 0.0f, "%.2f");
    }

    if (m_current_tool == ImGui::CircleButtonIcon || m_current_tool == ImGui::SphereButtonIcon || m_current_tool == ImGui::TriangleButtonIcon)
    {
        ImGui::Separator();
        m_imgui->disabled_begin(wants_canvas_navigation_only());
        if (m_imgui->bbl_checkbox(_L("Vertical"), m_vertical_only)) {
            if (m_vertical_only) {
                m_horizontal_only = false;
            }
        }
        if (Test::enable_test) {
            const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            Test::gpu_paint_test_record_ui_rect("brush.vertical", a.x, a.y, b.x, b.y,
                !wants_canvas_navigation_only(), m_vertical_only);
        }
        if (m_imgui->bbl_checkbox(_L("Horizontal"), m_horizontal_only)) {
            if (m_horizontal_only) {
                m_vertical_only = false;
            }
        }
        if (Test::enable_test) {
            const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            Test::gpu_paint_test_record_ui_rect("brush.horizontal", a.x, a.y, b.x, b.y,
                !wants_canvas_navigation_only(), m_horizontal_only);
        }
        m_imgui->disabled_end();
    }

    if (m_current_tool == ImGui::CircleButtonIcon || m_current_tool == ImGui::SphereButtonIcon) {
        // Plater owns the camera used by rendering and canvas navigation. The
        // canvas also keeps a panel-local camera copy, so all lock state must
        // be checked against the Plater camera.
        Camera *camera = wxGetApp().plater() != nullptr ? &wxGetApp().plater()->get_camera() : nullptr;
        if (m_is_front_view && camera != nullptr) {
            bool lock_valid = camera->is_looking_front();
            if (lock_valid) {
                float current_radian = m_front_view_radian;
                camera->calc_horizontal_rotate_rad(current_radian);
                // Keep the lock while the camera only differs by numerical
                // noise. A horizontal canvas drag changes this angle and must
                // release the checkbox automatically.
                const float delta = std::remainder(current_radian - m_front_view_radian,
                                                   2.0f * float(M_PI));
                lock_valid = std::abs(delta) <= Geometry::deg2rad(0.5f);
            }
            if (!lock_valid)
                m_is_front_view = false;
        }

        // Use a temporary value so the transition is handled explicitly. This
        // also lets the initial click capture the current front-view angle
        // before rotating the real scene camera.
        bool is_front_view = m_is_front_view;
        m_imgui->bbl_checkbox(_L("View: keep horizontal"), is_front_view);
        if (m_is_front_view != is_front_view) {
            m_is_front_view = is_front_view;
            if (m_is_front_view) {
                update_front_view_radian();
                change_camera_view_angle();
            }
        }

        m_imgui->disabled_begin(!m_is_front_view);
        ImGui::AlignTextToFramePadding();
        m_imgui->text(_L("Rotate horizontally"));
        ImGui::SameLine(circle_max_width);
        ImGui::PushItemWidth(sliders_width);
        float rotation_degrees = Geometry::rad2deg(m_front_view_radian);
        const bool slider_changed = m_imgui->bbl_slider_float_style("##front_view_rotation", &rotation_degrees,
                                                                  -180.0f, 180.0f, "%.0f", 1.0f, true);
        ImGui::SameLine(drag_left_width + circle_max_width);
        const bool input_changed = cp_drag_float("##front_view_rotation_input", &rotation_degrees,
                                                1.0f, -180.0f, 180.0f, "%.0f");
        ImGui::Dummy(ImVec2(0, 0));
        if ((slider_changed || input_changed) && std::isfinite(rotation_degrees)) {
            m_front_view_radian = Geometry::deg2rad(std::clamp(rotation_degrees, -180.0f, 180.0f));
            change_camera_view_angle();
        }
        m_imgui->disabled_end();
    }

    ImGui::Separator();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f, 10.0f));
    show_tooltip_information();

    float f_scale =m_parent.get_gizmos_manager().get_layout_scale();
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f, 4.0f * f_scale));

    ImGui::SameLine();

    wxString gap_status_text;
    if (m_current_tool == ImGui::GapFillIcon) {
        const bool gap_ready = gpu_paint_input_activity().can_begin() && gpu_page_gap_ready();
        m_imgui->disabled_begin(!gap_ready);
        const bool perform_clicked = m_imgui->button(m_desc.at("perform"));
        if (Test::enable_test) {
            const auto a=ImGui::GetItemRectMin(), b=ImGui::GetItemRectMax();
            Test::gpu_paint_test_record_ui_rect("gap.perform",a.x,a.y,b.x,b.y,gap_ready);
        }
        m_imgui->disabled_end();
        if (!gap_ready && gpu_paint_input_activity().can_begin() && gpu_page_fill_available(0)) {
            const auto status = m_gpu_page_gap_session ? m_gpu_page_gap_session->observation().status : PageFill::HoverStatus::Pending;
            gap_status_text = status == PageFill::HoverStatus::Rejected ?
                _L("Gap fill could not be prepared.") : _L("Preparing gap fill...");
        }
        if (perform_clicked &&
            !enqueue_gpu_region_operation(GpuPaintOperationKind::GapFill, 0)) {
            // Multi-volume Legacy operations are admitted in two passes. The
            // first pass materializes and synchronizes every exact Authority
            // selector without releasing any owner; only after all volumes are
            // ready may the second pass demote them. A materialization failure
            // therefore cannot leave the first half of the model demoted.
            for (int i = 0; i < m_triangle_selectors.size(); ++i) {
                if (!prepare_exact_legacy_selector_from_authority(
                        i, "unsupported_gap_fill_preflight", false))
                    return;
            }
            for (int i = 0; i < m_triangle_selectors.size(); ++i) {
                if (!prepare_exact_legacy_selector_from_authority(
                        i, "unsupported_gap_fill", true))
                    return;
            }
            update_gap_fill_transforms();
            Plater::TakeSnapshot snapshot(wxGetApp().plater(), "Gap fill", UndoRedo::SnapshotType::GizmoAction);

            for (int i = 0; i < m_triangle_selectors.size(); i++) {
                TriangleSelectorPatch* ts_mm = dynamic_cast<TriangleSelectorPatch*>(m_triangle_selectors[i].get());
                // Preflight may have replaced the selector or the tool may
                // have changed before its first render. Patch facet indices
                // must belong to this exact selector before they are applied.
                ts_mm->ensure_render_data_ready_for_cpu_fallback();
                ts_mm->update_selector_triangles();
                ts_mm->request_update_render_data(true);
            }
            update_model_object();
            m_parent.set_as_dirty();
        }

        ImGui::SameLine();
    }

    m_imgui->disabled_begin(wants_canvas_navigation_only());
    const bool remove_all_clicked = m_imgui->button(m_desc.at("remove_all"));
    if (Test::enable_test) {
        const auto a=ImGui::GetItemRectMin(), b=ImGui::GetItemRectMax();
        Test::gpu_paint_test_record_ui_rect("erase_all",a.x,a.y,b.x,b.y,!wants_canvas_navigation_only());
    }
    m_imgui->disabled_end();
    if (remove_all_clicked && !enqueue_gpu_region_operation(GpuPaintOperationKind::ClearAll, 0)) {
        // Page-native paint has not yet been copied into Model. The existing
        // Page-close continuation projects it in the background before this
        // reset captures its pre-clear Undo snapshot.
        const auto reset = [this]() {
            if (!prepare_gpu_paint_legacy_reset_snapshot())
                return;
            const size_t snapshot_before = wxGetApp().plater()->get_active_snapshot_time();
            Plater::TakeSnapshot snapshot(wxGetApp().plater(), "Reset selection", UndoRedo::SnapshotType::GizmoAction);
            if (wxGetApp().plater()->get_active_snapshot_time() <= snapshot_before)
                return;
            clear_gpu_paint_after_legacy_reset();
            ModelObject* mo = m_c->selection_info()->model_object();
            int idx = -1;
            for (ModelVolume* mv : mo->volumes)
                if (mv->is_model_part()) {
                    ++idx;
                    m_triangle_selectors[idx]->reset();
                    m_triangle_selectors[idx]->request_update_render_data(true);
                }
            update_model_object();
            m_parent.set_as_dirty();
        };
        if (!defer_internal_reset(reset))
            reset();
    }
    // Keep status text below the complete action row, including long translations.
    if (!gap_status_text.empty())
        m_imgui->text_wrapped(gap_status_text, ImGui::GetContentRegionAvail().x);
    if (m_gpu_paint_queue.failed) {
        m_imgui->text(m_gpu_paint_queue_recovery_blocked ?
            _L("Automatic painting recovery could not be completed. Successful painting has been retained.") :
            _L("Restoring the last successful painting..."));
    }
    ImGui::PopStyleVar(2);
    // Use the actual window position, which may have changed after dragging.
    const ImVec2 window_pos = ImGui::GetWindowPos();
    m_imgui_start_pos[0] = window_pos.x;
    m_imgui_start_pos[1] = window_pos.y;
    m_imgui_end_pos[0] = m_imgui_start_pos[0] + ImGui::GetWindowWidth();
    m_imgui_end_pos[1] = m_imgui_start_pos[1] + ImGui::GetWindowHeight();
    GizmoImguiEnd();

    // BBS
    ImGuiWrapper::pop_toolbar_style();
}


void GLGizmoMmuSegmentation::update_model_object()
{
    // Unknown future TextureMapping schemas are preserved as opaque data. Never
    // round-trip their facet states through an older paint selector.
    if (texture_mapping_document_is_protected())
        return;
    Timing::Timer profiling_timer;
    profiling_timer.start();

    bool updated = false;
    size_t model_part_count = 0;
    size_t updated_volume_count = 0;
    size_t hierarchy_authority_volume_count = 0;
    size_t legacy_selector_serialize_skipped = 0;
    bool filament_usage_changed = false;
    ModelObject* mo = m_c->selection_info()->model_object();
    int idx = -1;
    for (ModelVolume* mv : mo->volumes) {
        if (! mv->is_model_part())
            continue;
        ++idx;
        ++model_part_count;
        auto previous_extruders = mv->get_extruders();
        // Store commit records PublicationRequired and schedules immutable
        // compatibility materialization; it never mutates Model here. The
        // owner-thread poll installs a completed candidate and routes it back
        // through this method only after the paint action's undo snapshot. A
        // rejected pending Authority value fails closed and must not be
        // overwritten by the derived selector.
        bool had_pending_compatibility = false;
        bool compatibility_changed = false;
        const bool compatibility_published =
            publish_pending_gpu_paint_hierarchy_compatibility(
                idx, *mv, had_pending_compatibility,
                compatibility_changed, false);
        const GpuPaintStrokeMeshResources* stroke_mesh =
            gpu_paint_stroke_mesh(idx);
        const bool compatibility_deferred =
            !had_pending_compatibility && stroke_mesh != nullptr &&
            stroke_mesh->sparse_hierarchy_store.initialized &&
            stroke_mesh->hierarchy_compatibility
                .requires_compatibility_publication();
        bool hierarchy_annotation_current =
            had_pending_compatibility && compatibility_published;
        bool volume_updated = false;
        if (had_pending_compatibility) {
            volume_updated = compatibility_published &&
                             compatibility_changed;
        } else if (compatibility_deferred) {
            // The canonical Store has committed, but its legacy annotation is
            // deliberately still the preceding revision. Do not interpret the
            // commit-time derived selector as an unsupported Legacy edit and
            // demote the Authority. The project/local PublicationRequired
            // markers keep save and slice fail-closed until exact
            // compatibility materialization succeeds.
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_snapshot_publish"
                    << " mesh_idx=" << idx
                    << " volume_id=" << mv->id().id
                    << " result=deferred_no_candidate"
                    << " annotation_changed=0"
                    << " publication_required=1"
                    << " authority_retained=1"
                    << " selector_demotion_forbidden=1";
            });
        } else if (m_gpu_paint_compatibility_publication_only) {
            // The detached compatibility continuation calls this routine only
            // to publish ready Authority candidates at the established Model
            // notification boundary. An unrelated Legacy model-part has not
            // been edited by that callback, so serializing its potentially
            // multi-million-facet selector would be redundant GUI-thread work.
            // Every ordinary CPU brush/tool/update enters with the flag false
            // and therefore retains the exact serialize/compare/demote path
            // below.
            // This value contributes only to profiling below. Do not replace
            // the skipped selector serialization with another whole-payload
            // annotation comparison merely to improve that diagnostic count.
            hierarchy_annotation_current = false;
            ++legacy_selector_serialize_skipped;
        } else {
            TriangleSelector::TriangleSplittingData selector_data =
                m_triangle_selectors[idx]->serialize();
            const bool selector_differs =
                selector_data != mv->mmu_segmentation_facets.get_data();
            if (selector_differs) {
                // Unsupported tools and explicit Legacy fallback legitimately
                // mutate the live selector. Demote before publishing so an old
                // compatibility record cannot swallow that user operation.
                if (!demote_gpu_paint_hierarchy_authority(
                        idx, "legacy_selector_mutation"))
                    continue;
                volume_updated = mv->mmu_segmentation_facets.set_serialized(
                    std::move(selector_data));
            } else {
                hierarchy_annotation_current =
                    stroke_mesh != nullptr &&
                    stroke_mesh->hierarchy_compatibility
                        .published_annotation_matches(
                            mv->mmu_segmentation_facets);
            }
        }
        hierarchy_authority_volume_count +=
            (hierarchy_annotation_current || compatibility_deferred) ?
                1u : 0u;
        updated |= volume_updated;
        updated_volume_count += volume_updated ? 1 : 0;
        if (volume_updated) {
            auto current_extruders = mv->get_extruders();
            sort_remove_duplicates(previous_extruders);
            sort_remove_duplicates(current_extruders);
            filament_usage_changed |= previous_extruders != current_extruders;
        }
    }

    if (updated) {
        const ModelObjectPtrs &mos = wxGetApp().model().objects;
        size_t obj_idx = std::find(mos.begin(), mos.end(), mo) - mos.begin();
        wxGetApp().obj_list()->update_info_items(obj_idx);
        wxGetApp().plater()->get_partplate_list().notify_instance_update(obj_idx, 0);
        // New or removed painted filaments can change the tower before the first slice.
        // Other strokes retain the lightweight, debounced background update.
        if (filament_usage_changed)
            m_parent.post_event(SimpleEvent(EVT_GLCANVAS_FORCE_UPDATE));
        else
            m_parent.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));

        // OPTIMIZATION: Only update colors, don't force full render
        // The triangle selector's VBO already contains the updated colors
        // Full render will be triggered by the event loop naturally
        auto update_colors_only = [](GLCanvas3D *canvas) {
            if (canvas == nullptr || !canvas->is_initialized())
                return;
            // Only update color cache, don't force immediate render
            canvas->update_volumes_colors_by_extruder();
        };

        if (wxGetApp().plater() != nullptr) {
            update_colors_only(wxGetApp().plater()->get_view3D_canvas3D());
            update_colors_only(wxGetApp().plater()->get_assmeble_canvas3D());
        }
    }

    const uint64_t elapsed_us = profiling_timer.elapsed_microseconds();
    PaintProfiling::log_debug_if(elapsed_us, PaintProfiling::kCommitThresholdUs, [&](auto &log) {
        log << "phase=commit"
            << " painter=mmu_segmentation"
            << " model_parts=" << model_part_count
            << " updated_volumes=" << updated_volume_count
            << " hierarchy_authority_volumes="
            << hierarchy_authority_volume_count
            << " compatibility_publication_only="
            << PaintProfiling::bool_flag(
                   m_gpu_paint_compatibility_publication_only)
            << " legacy_selector_serialize_skipped="
            << legacy_selector_serialize_skipped
            << " changed=" << PaintProfiling::bool_flag(updated)
            << " elapsed_us=" << elapsed_us;
    });
}

void GLGizmoMmuSegmentation::init_model_triangle_selectors()
{
    // Every replacement retires the old selectors' retained fill SSBOs and
    // shader programs. Keep the old owners intact until their context is ready.
    if (!m_parent.make_current_for_postinit()) {
        m_schedule_update = true;
        m_parent.set_as_dirty();
        m_parent.request_extra_frame();
        return;
    }
    const ModelObject *mo = m_c->selection_info()->model_object();
    m_triangle_selectors.clear();
    m_volumes_extruder_idxs.clear();

    if (texture_mapping_document_is_protected())
        return;

    // Don't continue when extruders colors are not initialized
    if(m_extruders_colors.empty())
        return;

    // BBS: Don't continue when model object is null
    if (mo == nullptr)
        return;

    for (const ModelVolume *mv : mo->volumes) {
        if (!mv->is_model_part())
            continue;

        int extruder_idx = (mv->extruder_id() > 0) ? mv->extruder_id() - 1 : 0;
        if (extruder_idx >= (int) m_extruders_colors.size())
            extruder_idx = 0;
        std::vector<ColorRGBA> ebt_colors;
        ebt_colors.push_back(m_extruders_colors[size_t(extruder_idx)]);
        // Retain the original ID prefix, including any private helper slots.
        ebt_colors.insert(ebt_colors.end(), m_extruders_colors.begin(),
                          m_extruders_colors.begin() +
                              std::min(m_extruders_colors.size(), EXTRUDERS_LIMIT));

        // This mesh does not account for the possible Z up SLA offset.
        const TriangleMesh* mesh = &mv->mesh();
        m_triangle_selectors.emplace_back(std::make_unique<TriangleSelectorPatch>(
            *mesh, ebt_colors, 0.2f, gpu_paint_selector_source_geometry(*mv)));
        m_triangle_selectors.back()->set_gpu_fill_mesh_owner(mv->mesh_ptr());
        m_triangle_selectors.back()->set_gpu_fill_enabled(true);
        // Painted native entry retains exact encoded paint and immutable source
        // geometry. A CPU consumer admits a detached mutable selector when needed.
        // Use the actual number of extruder colors (including mixed filaments) as max_ebt, 
        // but cap at ExtruderMax to ensure valid EnforcerBlockerType values.
        // This ensures mixed filament colors (index >= 16) are properly handled.
        EnforcerBlockerType max_ebt = (EnforcerBlockerType)std::min(m_extruders_colors.size(), (size_t)EnforcerBlockerType::ExtruderMax);
        deserialize_gpu_paint_selector(*m_triangle_selectors.back(), *mv, max_ebt);
        if (m_gpu_paint_entry_abort_pending) return;
        m_triangle_selectors.back()->request_update_render_data();
        m_triangle_selectors.back()->set_wireframe_needed(true);
        m_volumes_extruder_idxs.push_back(mv->extruder_id());
    }
}

void GLGizmoMmuSegmentation::update_triangle_selectors_colors()
{
    for (int i = 0; i < m_triangle_selectors.size(); i++) {
        TriangleSelectorPatch* selector = dynamic_cast<TriangleSelectorPatch*>(m_triangle_selectors[i].get());
        int extruder_idx = m_volumes_extruder_idxs[i];
        int extruder_color_idx = std::max(0, extruder_idx - 1);
        if (extruder_color_idx >= (int) m_extruders_colors.size())
            extruder_color_idx = 0;
        std::vector<ColorRGBA> ebt_colors;
        ebt_colors.push_back(m_extruders_colors[extruder_color_idx]);
        // Retain the original ID prefix, including any private helper slots.
        ebt_colors.insert(ebt_colors.end(), m_extruders_colors.begin(),
                          m_extruders_colors.begin() +
                              std::min(m_extruders_colors.size(), EXTRUDERS_LIMIT));
        selector->set_ebt_colors(ebt_colors);
    }
}

void GLGizmoMmuSegmentation::update_from_model_object(bool first_update)
{
    wxBusyCursor wait;

    // Extruder colors need to be reloaded before calling init_model_triangle_selectors to render painted triangles
    // using colors from loaded 3MF and not from printer profile in Slicer.
    if (int prev_extruders_count = int(m_extruders_colors.size());
        prev_extruders_count != wxGetApp().filaments_cnt() || get_extruders_colors() != m_extruders_colors)
        this->init_extruders_data();

    this->init_model_triangle_selectors();
}

void GLGizmoMmuSegmentation::tool_changed(wchar_t old_tool, wchar_t new_tool)
{
    if ((old_tool == ImGui::GapFillIcon && new_tool == ImGui::GapFillIcon) ||
        (old_tool != ImGui::GapFillIcon && new_tool != ImGui::GapFillIcon))
        return;

    for (size_t i = 0; i < m_triangle_selectors.size(); ++i) {
        auto* tsp = dynamic_cast<TriangleSelectorPatch*>(m_triangle_selectors[i].get());
        tsp->set_filter_state(new_tool == ImGui::GapFillIcon);
        // Gap preview changes displayed colors without changing paint revision.
        // A composed framebuffer from that preview cannot survive this switch.
        if (m_gpu_paint_resources != nullptr) {
            if (auto* mesh = m_gpu_paint_resources->mesh(static_cast<int>(i)))
                mesh->hover_frame_cache_valid = false;
        }
    }
}

PainterGizmoType GLGizmoMmuSegmentation::get_painter_type() const
{
    return PainterGizmoType::MMU_SEGMENTATION;
}

// BBS
ColorRGBA GLGizmoMmuSegmentation::get_cursor_hover_color() const
{
    const unsigned int selected = selected_filament_id();
    return selected == 0 ? ColorRGBA(1.f, 1.f, 1.f, 1.f) : m_extruders_colors[selected - 1];
}

void GLGizmoMmuSegmentation::on_set_state()
{
    GLGizmoPainterBase::on_set_state();

    if (get_state() == Off) {
        m_is_front_view = false;
        m_front_view_radian = 0.0f;
        ModelObject* mo = m_c->selection_info()->model_object();
        if (mo) Slic3r::save_object_mesh(*mo);

        // Refresh canvas colors to ensure mixed filament colors are properly displayed
        // and wipe tower is updated based on new color usage
        auto refresh_canvas = [](GLCanvas3D *canvas) {
            if (canvas == nullptr || !canvas->is_initialized())
                return;
            canvas->update_volumes_colors_by_extruder();
            // 不在此处同步 render：Gizmo 退出(state==Off)过程中模型数据可能正被清理，
            // 同步渲染会访问到已失效的 ModelObject/instances 指针导致崩溃。
            // 颜色缓存已更新，实际重绘交由下方 EVT_GLCANVAS_FORCE_UPDATE 事件异步触发。
        };

        if (wxGetApp().plater() != nullptr) {
            refresh_canvas(wxGetApp().plater()->get_view3D_canvas3D());
            refresh_canvas(wxGetApp().plater()->get_assmeble_canvas3D());
        }

        m_parent.post_event(SimpleEvent(EVT_GLCANVAS_FORCE_UPDATE));
    }
}

void GLGizmoMmuSegmentation::update_front_view_radian()
{
    if (wxGetApp().plater() != nullptr)
        wxGetApp().plater()->get_camera().calc_horizontal_rotate_rad(m_front_view_radian);
}

void GLGizmoMmuSegmentation::change_camera_view_angle()
{
    if (wxGetApp().plater() == nullptr)
        return;
    Camera& camera = wxGetApp().plater()->get_camera();
    camera.select_view("front");
    camera.rotate_local_with_target(Vec3d(0.0, m_front_view_radian, 0.0),
                                    m_parent.get_selection().get_bounding_box().center());
    invalidate_raycast_cache();
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
}

wxString GLGizmoMmuSegmentation::handle_snapshot_action_name(bool shift_down, GLGizmoPainterBase::Button button_down) const
{
    wxString action_name;
    if (shift_down)
        action_name = _L("Remove painted color");
    else {
        action_name        = GUI::format(_L("Painted using: Filament %1%"), m_selected_extruder_idx);
    }
    return action_name;
}

void GLMmSegmentationGizmo3DScene::release_geometry() {
    if (this->vertices_VBO_id) {
        glsafe(::glDeleteBuffers(1, &this->vertices_VBO_id));
        this->vertices_VBO_id = 0;
    }
    for(auto &triangle_indices_VBO_id : triangle_indices_VBO_ids) {
        glsafe(::glDeleteBuffers(1, &triangle_indices_VBO_id));
        triangle_indices_VBO_id = 0;
    }

    this->clear();
}

void GLMmSegmentationGizmo3DScene::render(size_t triangle_indices_idx) const
{
    assert(triangle_indices_idx < this->triangle_indices_VBO_ids.size());
    assert(this->triangle_patches.size() == this->triangle_indices_VBO_ids.size());
    assert(this->vertices_VBO_id != 0);
    assert(this->triangle_indices_VBO_ids[triangle_indices_idx] != 0);

    GLShaderProgram* shader = wxGetApp().get_current_shader();
    if (shader == nullptr)
        return;

    // the following binding is needed to set the vertex attributes
    glsafe(::glBindBuffer(GL_ARRAY_BUFFER, this->vertices_VBO_id));
    const GLint position_id = shader->get_attrib_location("v_position");
    if (position_id != -1) {
        glsafe(::glVertexAttribPointer(position_id, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (GLvoid*)0));
        glsafe(::glEnableVertexAttribArray(position_id));
    }

    // Render using the Vertex Buffer Objects.
    if (this->triangle_indices_VBO_ids[triangle_indices_idx] != 0 &&
        this->triangle_indices_sizes[triangle_indices_idx] > 0) {
        glsafe(::glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, this->triangle_indices_VBO_ids[triangle_indices_idx]));
        glsafe(::glDrawElements(GL_TRIANGLES, GLsizei(this->triangle_indices_sizes[triangle_indices_idx]), GL_UNSIGNED_INT, nullptr));
        glsafe(::glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0));
    }

    if (position_id != -1)
        glsafe(::glDisableVertexAttribArray(position_id));

    glsafe(::glBindBuffer(GL_ARRAY_BUFFER, 0));
}

void GLMmSegmentationGizmo3DScene::finalize_vertices()
{
    assert(this->vertices_VBO_id == 0);
    if (!this->vertices.empty()) {
        glsafe(::glGenBuffers(1, &this->vertices_VBO_id));
        glsafe(::glBindBuffer(GL_ARRAY_BUFFER, this->vertices_VBO_id));
        glsafe(::glBufferData(GL_ARRAY_BUFFER, this->vertices.size() * sizeof(float), this->vertices.data(), GL_STATIC_DRAW));
        glsafe(::glBindBuffer(GL_ARRAY_BUFFER, 0));
        this->vertices.clear();
    }
}

void GLMmSegmentationGizmo3DScene::finalize_triangle_indices()
{
    triangle_indices_VBO_ids.resize(this->triangle_patches.size());
    triangle_indices_sizes.resize(this->triangle_patches.size());
    assert(std::all_of(triangle_indices_VBO_ids.cbegin(), triangle_indices_VBO_ids.cend(), [](const auto &ti_VBO_id) { return ti_VBO_id == 0; }));

    for (size_t buffer_idx = 0; buffer_idx < this->triangle_patches.size(); ++buffer_idx) {
        std::vector<int>& triangle_indices = this->triangle_patches[buffer_idx].triangle_indices;
        triangle_indices_sizes[buffer_idx] = triangle_indices.size();
        if (!triangle_indices.empty()) {
            glsafe(::glGenBuffers(1, &this->triangle_indices_VBO_ids[buffer_idx]));
            glsafe(::glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, this->triangle_indices_VBO_ids[buffer_idx]));
            glsafe(::glBufferData(GL_ELEMENT_ARRAY_BUFFER, triangle_indices.size() * sizeof(int), triangle_indices.data(), GL_STATIC_DRAW));
            glsafe(::glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0));
            triangle_indices.clear();
        }
    }
}

} // namespace Slic3r
