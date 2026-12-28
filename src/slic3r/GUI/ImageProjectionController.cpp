#include "ImageProjectionController.hpp"
#include "libslic3r/ImageProjectionRawAtlas.hpp"

#include "3DScene.hpp"
#include "Camera.hpp"
#include "GLCanvas3D.hpp"
#include "GUI_App.hpp"
#include "Gizmos/GLGizmoImageProjection.hpp"
#include "Gizmos/GLGizmoTextureMapping.hpp"
#include "Gizmos/GLGizmosManager.hpp"
#include "GUI_Utils.hpp"
#include "Jobs/BoostThreadWorker.hpp"
#include "Plater.hpp"

#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/VirtualFilamentResolver.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <exception>
#include <optional>
#include <utility>

#include <wx/msgdlg.h>
#include <wx/timer.h>

namespace Slic3r::GUI {

namespace {

struct ResolvedProjectionTarget
{
    ModelObject              *object = nullptr;
    ModelInstance            *instance = nullptr;
    std::vector<ModelVolume *> volumes;
};

struct FrozenProjectionVolume
{
    ObjectID            volume_id;
    indexed_triangle_set mesh;
    Transform3d         mesh_to_world = Transform3d::Identity();
};

struct FrozenProjectionJob
{
    RgbaRaster                          raster;
    ImageMapRawFilamentOffsetAtlas      raw_atlas;
    uint32_t                            background_rgba = 0xffffffffu;
    bool                                preserve_source_coverage = false;
    Matrix4d                            view_projection = Matrix4d::Identity();
    Vec3d                               camera_forward_world = Vec3d(0.0, 0.0, -1.0);
    std::array<int, 4>                  viewport { 0, 0, 0, 0 };
    ImageProjectionOverlay              overlay;
    std::optional<GLGizmoImageProjection::EditorState> editor_state;
    std::vector<FrozenProjectionVolume> volumes;
};

class ProjectionWorkerTimer final : public wxTimer
{
public:
    explicit ProjectionWorkerTimer(std::function<void()> callback)
        : m_callback(std::move(callback))
    {
    }

    void Notify() override
    {
        if (m_callback)
            m_callback();
    }

private:
    std::function<void()> m_callback;
};

wxString projection_status_message(ImageProjectionStatus status)
{
    switch (status) {
    case ImageProjectionStatus::InvalidRaster:
        return _L("The image raster is invalid.");
    case ImageProjectionStatus::InvalidMesh:
        return _L("A target mesh is invalid.");
    case ImageProjectionStatus::InvalidParameters:
        return _L("The camera or projection parameters are invalid.");
    case ImageProjectionStatus::BudgetTooSmall:
        return _L("The model is too detailed for the fixed texture-atlas budget.");
    case ImageProjectionStatus::Canceled:
        return _L("Projection canceled. You may adjust the image and try again.");
    default:
        return _L("Image Projection failed while building the texture atlas.");
    }
}

wxString consume_exception(std::exception_ptr &eptr)
{
    if (!eptr)
        return {};

    wxString message = _L("Image Projection failed unexpectedly.");
    try {
        std::rethrow_exception(eptr);
    } catch (const std::exception &exception) {
        message += "\n" + wxString::FromUTF8(exception.what());
    } catch (...) {
    }
    eptr = nullptr;
    return message;
}

bool projection_material_matches(
    const ModelVolume &volume,
    const ImageProjectionMaterialBaseline &baseline)
{
    if (volume.material_id() != baseline.material_id)
        return false;
    if (baseline.material_id.empty())
        return baseline.material_object_id.invalid() &&
               baseline.material_config_id.invalid() &&
               baseline.config_timestamp == 0;

    const ModelMaterial *material = volume.material();
    return material != nullptr &&
           material->id() == baseline.material_object_id &&
           material->config.id() == baseline.material_config_id &&
           static_cast<const ModelConfig &>(material->config).timestamp() ==
               baseline.config_timestamp;
}

bool projection_assignments_match(
    const ModelObject &object,
    const ImageProjectionEditRequest &request)
{
    const size_t assignment_volume_count = size_t(std::count_if(
        object.volumes.begin(), object.volumes.end(),
        [](const ModelVolume *volume) {
            return volume != nullptr &&
                   (volume->is_model_part() || volume->is_modifier());
        }));
    if (assignment_volume_count != request.assignment_volumes.size() ||
        object.layer_config_ranges.size() != request.layer_ranges.size())
        return false;

    for (const ImageProjectionAssignmentVolumeBaseline &baseline :
         request.assignment_volumes) {
        const ModelVolume *live_volume = nullptr;
        for (const ModelVolume *candidate : object.volumes) {
            if (candidate != nullptr && candidate->id() == baseline.volume_id) {
                live_volume = candidate;
                break;
            }
        }
        if (live_volume == nullptr ||
            live_volume->is_model_part() != baseline.is_model_part ||
            (!baseline.is_model_part && !live_volume->is_modifier()) ||
            static_cast<const ModelConfig &>(live_volume->config).timestamp() !=
                baseline.config_timestamp ||
            live_volume->mmu_segmentation_facets.timestamp() !=
                baseline.mmu_source_timestamp ||
            !projection_material_matches(*live_volume, baseline.material))
            return false;
    }

    auto live_range = object.layer_config_ranges.begin();
    for (const ImageProjectionLayerRangeBaseline &baseline :
         request.layer_ranges) {
        if (live_range == object.layer_config_ranges.end() ||
            live_range->first.first != baseline.lower_z ||
            live_range->first.second != baseline.upper_z ||
            static_cast<const ModelConfig &>(live_range->second).timestamp() !=
                baseline.config_timestamp)
            return false;
        ++live_range;
    }
    return live_range == object.layer_config_ranges.end();
}

} // namespace

struct ImageProjectionController::priv
{
    Plater                                  &plater;
    CommitFn                                 commit;
    BoostThreadWorker                        worker;
    ProjectionWorkerTimer                    worker_timer;
    EventGuard                               on_idle_evt;
    EventGuard                               on_paint_evt;
    std::unique_ptr<ImageProjectionEditRequest> session;
    std::shared_ptr<std::atomic_bool>         cancel_token;
    std::shared_ptr<int>                     lifetime = std::make_shared<int>(0);
    uint64_t                                 generation = 0;
    uint64_t                                 next_job_id = 0;
    uint64_t                                 active_job_id = 0;
    bool                                     job_running = false;
    bool                                     suppress_cancel_callback = false;
    bool                                     shutting_down = false;
    std::chrono::steady_clock::time_point     next_session_validation;

    priv(Plater &owner, CommitFn commit_fn)
        : plater(owner)
        , commit(std::move(commit_fn))
        , worker(nullptr, "image_projection_worker")
        , worker_timer([this]() {
            process_worker_events_and_validate(true);
          })
        , on_idle_evt(&owner, wxEVT_IDLE,
            [this](wxIdleEvent &event) {
                process_worker_events_and_validate(true);
                event.Skip();
            })
        , on_paint_evt(&owner, wxEVT_PAINT,
            [this](wxPaintEvent &event) {
                process_worker_events_and_validate(false);
                event.Skip();
            })
    {
    }

    GLCanvas3D *canvas() const
    {
        return plater.get_view3D_canvas3D();
    }

    GLGizmoImageProjection *gizmo() const
    {
        GLCanvas3D *prepare_canvas = canvas();
        if (prepare_canvas == nullptr)
            return nullptr;
        return dynamic_cast<GLGizmoImageProjection *>(
            prepare_canvas->get_gizmos_manager().get_gizmo(
                GLGizmosManager::EType::ImageProjection));
    }

    GLGizmoTextureMapping *texture_mapping_gizmo() const
    {
        GLCanvas3D *prepare_canvas = canvas();
        if (prepare_canvas == nullptr)
            return nullptr;
        return dynamic_cast<GLGizmoTextureMapping *>(
            prepare_canvas->get_gizmos_manager().get_gizmo(
                GLGizmosManager::EType::TextureMapping));
    }

    bool selection_matches_request(
        const ImageProjectionEditRequest &request) const
    {
        const GLCanvas3D *prepare_canvas = canvas();
        if (prepare_canvas == nullptr)
            return false;

        const Model &model = wxGetApp().model();
        if (model.id() != request.model_id)
            return false;

        const Selection &selection = prepare_canvas->get_selection();
        const int object_index = selection.get_object_idx();
        const int instance_index = selection.get_instance_idx();
        if (selection.is_wipe_tower() || object_index < 0 ||
            instance_index < 0 ||
            size_t(object_index) >= model.objects.size())
            return false;

        const ModelObject *object = model.objects[size_t(object_index)];
        if (object == nullptr ||
            size_t(instance_index) >= object->instances.size())
            return false;
        const ModelInstance *instance =
            object->instances[size_t(instance_index)];
        return instance != nullptr && object->id() == request.object_id &&
               instance->id() == request.instance_id;
    }

    bool resolve_and_validate(const ImageProjectionEditRequest &request,
                              ResolvedProjectionTarget *resolved,
                              wxString &error) const
    {
        PresetBundle *bundle = wxGetApp().preset_bundle;
        if (bundle == nullptr) {
            error = _L("The active project is no longer available.");
            return false;
        }

        const ConfigOptionStrings *current_colors =
            bundle->project_config.option<ConfigOptionStrings>("filament_colour");
        const ConfigOptionString *current_definitions =
            bundle->project_config.option<ConfigOptionString>(
                "texture_mapping_definitions");
        const ConfigOptionString *current_mixed_definitions =
            bundle->project_config.option<ConfigOptionString>(
                "mixed_filament_definitions");
        const std::string current_definition_bytes = current_definitions != nullptr ?
            current_definitions->value : std::string();
        const std::string current_mixed_definition_bytes =
            current_mixed_definitions != nullptr ?
                current_mixed_definitions->value : std::string();
        if (current_colors == nullptr ||
            current_colors->values != request.filament_colors ||
            bundle->filament_presets != request.filament_presets ||
            current_colors->values.size() != request.id_context.num_physical ||
            bundle->mixed_filaments.virtual_count() !=
                request.id_context.mixed_virtual_count ||
            current_mixed_definition_bytes !=
                request.persisted_mixed_definitions_before_dialog ||
            bundle->mixed_filaments.serialize_custom_entries() !=
                request.manager_mixed_definitions_before_dialog ||
            current_definition_bytes !=
                request.persisted_definitions_before_dialog ||
            bundle->texture_mapping.serialize_definitions() !=
                request.manager_definitions_before_dialog) {
            error = _L("Filament or Texture Mapping state changed. The uncommitted projection was discarded.");
            return false;
        }

        const TextureMappingZone *zone =
            request.draft_texture_mapping.zone_from_stable_id(
                request.zone_stable_id);
        if (zone == nullptr || !zone->ready_for_assignment() ||
            request.draft_definitions !=
                request.draft_texture_mapping.serialize_definitions() ||
            !request.draft_texture_mapping.runtime_id_for_stable_id(
                request.zone_stable_id)) {
            error = _L("The selected Texture Mapping zone is no longer valid.");
            return false;
        }

        const std::optional<std::vector<unsigned int>> runtime_remap =
            build_texture_mapping_runtime_id_remap(
                request.id_context, request.old_texture_mapping,
                request.draft_texture_mapping);
        bool runtime_ids_changed = !runtime_remap.has_value();
        if (runtime_remap) {
            for (size_t index = 0; index < runtime_remap->size(); ++index)
                runtime_ids_changed = runtime_ids_changed ||
                    (*runtime_remap)[index] !=
                        static_cast<unsigned int>(index + 1);
        }
        if (runtime_ids_changed) {
            error = _L("Apply Texture Mapping zone layout changes before starting Image Projection, then reopen the editor.");
            return false;
        }

        Model &model = wxGetApp().model();
        if (model.id() != request.model_id) {
            error = _L("The projection target project is no longer current.");
            return false;
        }
        if (!selection_matches_request(request)) {
            error = _L("The Image Projection selection changed. The uncommitted projection was discarded.");
            return false;
        }

        ModelObject *object = nullptr;
        for (ModelObject *candidate : model.objects) {
            if (candidate != nullptr && candidate->id() == request.object_id) {
                object = candidate;
                break;
            }
        }
        ModelInstance *instance = nullptr;
        if (object != nullptr) {
            for (ModelInstance *candidate : object->instances) {
                if (candidate != nullptr && candidate->id() == request.instance_id) {
                    instance = candidate;
                    break;
                }
            }
        }
        if (object == nullptr || instance == nullptr ||
            static_cast<const ModelConfig &>(object->config).timestamp() !=
                request.object_config_timestamp) {
            error = _L("The projection target changed or was deleted.");
            return false;
        }
        if (!projection_assignments_match(*object, request)) {
            error = _L("The target material, layer-range, modifier, or MMU assignments changed.");
            return false;
        }

        const size_t model_part_count = size_t(std::count_if(
            object->volumes.begin(), object->volumes.end(),
            [](const ModelVolume *volume) {
                return volume != nullptr && volume->is_model_part();
            }));
        if (model_part_count != request.volumes.size()) {
            error = _L("The projection target volumes changed.");
            return false;
        }

        const Transform3d instance_matrix =
            instance->get_transformation().get_matrix();
        std::vector<ModelVolume *> live_volumes;
        live_volumes.reserve(request.volumes.size());
        for (const ImageProjectionVolumeTarget &target : request.volumes) {
            ModelVolume *live_volume = nullptr;
            for (ModelVolume *candidate : object->volumes) {
                if (candidate != nullptr && candidate->id() == target.volume_id) {
                    live_volume = candidate;
                    break;
                }
            }
            const Transform3d current_world = live_volume != nullptr ?
                instance_matrix * live_volume->get_matrix() :
                Transform3d::Identity();
            if (live_volume == nullptr || !live_volume->is_model_part() ||
                live_volume->get_mesh_shared_ptr() != target.mesh_identity ||
                live_volume->surface_color_data.timestamp() !=
                    target.color_source_timestamp ||
                live_volume->mmu_segmentation_facets.timestamp() !=
                    target.mmu_source_timestamp ||
                static_cast<const ModelConfig &>(live_volume->config).timestamp() !=
                    target.config_timestamp ||
                !current_world.matrix().isApprox(
                    target.mesh_to_world.matrix(), 1e-12)) {
                error = _L("The target geometry, transform, surface colors, MMU painting, or volume settings changed.");
                return false;
            }
            live_volumes.emplace_back(live_volume);
        }

        if (resolved != nullptr) {
            resolved->object = object;
            resolved->instance = instance;
            resolved->volumes = std::move(live_volumes);
        }
        return true;
    }

    bool target_still_valid(const ImageProjectionEditRequest &request) const
    {
        if (!selection_matches_request(request))
            return false;

        Model &model = wxGetApp().model();
        if (model.id() != request.model_id)
            return false;

        ModelObject *object = nullptr;
        for (ModelObject *candidate : model.objects) {
            if (candidate != nullptr && candidate->id() == request.object_id) {
                object = candidate;
                break;
            }
        }
        ModelInstance *instance = nullptr;
        if (object != nullptr) {
            for (ModelInstance *candidate : object->instances) {
                if (candidate != nullptr &&
                    candidate->id() == request.instance_id) {
                    instance = candidate;
                    break;
                }
            }
        }
        if (object == nullptr || instance == nullptr ||
            static_cast<const ModelConfig &>(object->config).timestamp() !=
                request.object_config_timestamp)
            return false;
        if (!projection_assignments_match(*object, request))
            return false;

        const size_t model_part_count = size_t(std::count_if(
            object->volumes.begin(), object->volumes.end(),
            [](const ModelVolume *volume) {
                return volume != nullptr && volume->is_model_part();
            }));
        if (model_part_count != request.volumes.size())
            return false;

        const Transform3d instance_matrix =
            instance->get_transformation().get_matrix();
        for (const ImageProjectionVolumeTarget &target : request.volumes) {
            ModelVolume *live_volume = nullptr;
            for (ModelVolume *candidate : object->volumes) {
                if (candidate != nullptr &&
                    candidate->id() == target.volume_id) {
                    live_volume = candidate;
                    break;
                }
            }
            if (live_volume == nullptr || !live_volume->is_model_part() ||
                live_volume->get_mesh_shared_ptr() != target.mesh_identity ||
                live_volume->surface_color_data.timestamp() !=
                    target.color_source_timestamp ||
                live_volume->mmu_segmentation_facets.timestamp() !=
                    target.mmu_source_timestamp ||
                static_cast<const ModelConfig &>(live_volume->config).timestamp() !=
                    target.config_timestamp ||
                !(instance_matrix * live_volume->get_matrix()).matrix().isApprox(
                    target.mesh_to_world.matrix(), 1e-12))
                return false;
        }
        return true;
    }

    void process_worker_events_and_validate(bool validate_target)
    {
        worker.process_events();
        if (shutting_down)
            return;

        if (session == nullptr) {
            if (worker.is_idle())
                worker_timer.Stop();
            return;
        }
        if (!validate_target)
            return;

        const auto now = std::chrono::steady_clock::now();
        if (now < next_session_validation)
            return;
        next_session_validation = now + std::chrono::milliseconds(150);

        if (!target_still_valid(*session)) {
            const wxString validation_error =
                _L("The Image Projection target or selection changed. The edit session was discarded.");
            wxGetApp().push_notification(
                validation_error, _L("Image Projection"));
            invalidate();
        }
    }

    void close_session()
    {
        const bool return_to_texture_mapping =
            !shutting_down && session != nullptr &&
            session->return_to_texture_mapping;
        GLCanvas3D *prepare_canvas = canvas();
        GLGizmoImageProjection *projection_gizmo = gizmo();
        if (prepare_canvas != nullptr)
            prepare_canvas->restore_surface_color_previews();
        if (prepare_canvas != nullptr && projection_gizmo != nullptr) {
            projection_gizmo->set_processing(false);
            suppress_cancel_callback = true;
            GLGizmosManager &manager = prepare_canvas->get_gizmos_manager();
            if (manager.get_current_type() ==
                GLGizmosManager::EType::ImageProjection)
                manager.open_gizmo(GLGizmosManager::EType::ImageProjection);
            projection_gizmo->clear_session(false);
            suppress_cancel_callback = false;
            prepare_canvas->set_as_dirty();
        }
        session.reset();
        cancel_token.reset();
        if (return_to_texture_mapping && prepare_canvas != nullptr) {
            GLGizmosManager &manager = prepare_canvas->get_gizmos_manager();
            if (manager.get_current_type() == GLGizmosManager::EType::Undefined)
                manager.open_gizmo(GLGizmosManager::EType::TextureMapping);
        }
        if (worker.is_idle())
            worker_timer.Stop();
    }

    void on_cancel_requested()
    {
        if (suppress_cancel_callback || shutting_down)
            return;

        GLGizmoImageProjection *projection_gizmo = gizmo();
        if (job_running) {
            if (cancel_token != nullptr)
                cancel_token->store(true, std::memory_order_relaxed);
            worker.cancel();
            return;
        }

        ++generation;
        // An external gizmo switch clears its own session before notifying us.
        // In that path opening/toggling it again would be reentrant.
        if (projection_gizmo == nullptr || !projection_gizmo->has_session()) {
            if (GLCanvas3D *prepare_canvas = canvas())
                prepare_canvas->restore_surface_color_previews();
            session.reset();
            cancel_token.reset();
            return;
        }
        close_session();
    }

    void on_project_requested(
        ImageProjectionOverlay overlay,
        std::optional<GLGizmoImageProjection::EditorState> editor_state = std::nullopt)
    {
        if (shutting_down || session == nullptr)
            return;

        GLGizmoImageProjection *projection_gizmo = gizmo();
        if (job_running) {
            if (projection_gizmo != nullptr)
                projection_gizmo->set_processing(
                    false, _L("An Image Projection task is already running."));
            return;
        }

        ResolvedProjectionTarget resolved;
        wxString validation_error;
        if (!resolve_and_validate(*session, &resolved, validation_error)) {
            show_dialog_message(validation_error, _L("Image Projection"),
                         wxOK | wxICON_ERROR, &plater);
            invalidate();
            return;
        }

        const Camera &camera = plater.get_camera();
        const std::array<int, 4> viewport = camera.get_viewport();
        if (!overlay.valid() || viewport[2] <= 0 || viewport[3] <= 0) {
            if (projection_gizmo != nullptr)
                projection_gizmo->set_processing(
                    false, _L("The image placement or Prepare viewport is invalid."));
            return;
        }

        std::shared_ptr<FrozenProjectionJob> input;
        try {
            input = std::make_shared<FrozenProjectionJob>();
            input->raster = session->raster;
            input->raw_atlas = session->raw_atlas;
            input->background_rgba = session->background_rgba;
            input->preserve_source_coverage = session->preserve_source_coverage;
            input->view_projection = camera.get_projection_matrix().matrix() *
                                     camera.get_view_matrix().matrix();
            input->camera_forward_world = camera.get_dir_forward();
            input->viewport = viewport;
            input->overlay = overlay;
            input->editor_state = editor_state;
            input->volumes.reserve(session->volumes.size());
            for (const ImageProjectionVolumeTarget &target : session->volumes) {
                input->volumes.push_back(
                    { target.volume_id, target.mesh_identity->its,
                      target.mesh_to_world });
            }
        } catch (...) {
            if (projection_gizmo != nullptr)
                projection_gizmo->set_processing(
                    false, _L("Unable to freeze the target geometry for projection."));
            return;
        }

        const uint64_t job_generation = generation;
        const uint64_t job_id = ++next_job_id;
        auto output = std::make_shared<ImageProjectionJobOutput>();
        auto token = std::make_shared<std::atomic_bool>(false);
        const std::weak_ptr<int> weak_lifetime = lifetime;
        cancel_token = token;
        active_job_id = job_id;
        job_running = true;

        const bool queued = queue_job(
            worker,
            [input, output, token](Job::Ctl &ctl) {
                output->status = ImageProjectionStatus::Success;
                output->volumes.clear();
                output->volumes.reserve(input->volumes.size());
                for (const FrozenProjectionVolume &volume : input->volumes) {
                    const auto canceled = [&ctl, &token]() {
                        return token->load(std::memory_order_relaxed) ||
                               ctl.was_canceled();
                    };
                    if (canceled()) {
                        output->status = ImageProjectionStatus::Canceled;
                        output->volumes.clear();
                        return;
                    }

                    ImageProjectionAtlasParameters parameters;
                    parameters.projection.mesh_to_world = volume.mesh_to_world;
                    parameters.projection.view_projection =
                        input->view_projection;
                    parameters.projection.camera_forward_world =
                        input->camera_forward_world;
                    parameters.projection.viewport_xywh = input->viewport;
                    parameters.projection.overlay = input->overlay;
                    parameters.projection.background_rgba =
                        input->background_rgba;
                    // Use the editor snapshot for ordinary images. Raw offsets
                    // and automatic projections retain their original strength.
                    parameters.projection.image_opacity =
                        !input->raw_atlas.valid() && input->editor_state.has_value() &&
                        std::isfinite(input->editor_state->preview_opacity) ?
                            std::clamp(double(input->editor_state->preview_opacity), 0.0, 1.0) : 1.0;
                    parameters.preserve_source_coverage = input->preserve_source_coverage;

                    // Keep the first comparison implementation pinned to
                    // ImageMap's 4096-square baseline. The worker API exposes
                    // these values so a later adaptive policy stays isolated
                    // from the projection and persistence contracts.
                    parameters.atlas_size = 4096;
                    parameters.atlas_pixel_budget =
                        size_t(parameters.atlas_size) *
                        size_t(parameters.atlas_size);
                    parameters.occluders.reserve(input->volumes.size());
                    for (const FrozenProjectionVolume &occluder :
                         input->volumes) {
                        parameters.occluders.push_back(
                            { &occluder.mesh, occluder.mesh_to_world });
                    }

                    if (input->raw_atlas.valid()) {
                        ImageProjectionRawAtlasResult raw_result =
                            project_raw_filament_offset_atlas_to_mesh(
                                input->raw_atlas, volume.mesh, parameters.projection, canceled);
                        if (!raw_result.succeeded()) {
                            output->status = raw_result.status;
                            output->volumes.clear();
                            return;
                        }
                        output->volumes.push_back(
                            { volume.volume_id, {}, std::move(raw_result.atlas) });
                        continue;
                    }

                    ImageProjectionAtlasResult result =
                        project_rgba_raster_to_atlas(
                            input->raster, volume.mesh, parameters, canceled);
                    if (!result.succeeded()) {
                        output->status = result.status;
                        output->volumes.clear();
                        return;
                    }
                    output->budget_limited =
                        output->budget_limited || result.budget_limited();
                    output->volumes.push_back(
                        { volume.volume_id, std::move(result.texture), {} });
                }
                output->status = output->budget_limited ?
                    ImageProjectionStatus::SuccessBudgetLimited :
                    ImageProjectionStatus::Success;
            },
            [this, weak_lifetime, token, output, input, job_generation, job_id]
            (bool canceled, std::exception_ptr &eptr) mutable {
                const wxString exception_error = consume_exception(eptr);
                if (weak_lifetime.expired())
                    return;
                try {
                    finish_job(job_generation, job_id, canceled,
                               token->load(std::memory_order_relaxed),
                               exception_error, std::move(*output),
                               input->editor_state);
                } catch (...) {
                    // BoostThreadWorker executes this callback from
                    // process_events(). Never allow a UI-side commit or
                    // refresh exception to escape the wx event handler.
                    std::exception_ptr finalize_exception =
                        std::current_exception();
                    const wxString finalize_error =
                        consume_exception(finalize_exception);
                    job_running = false;
                    active_job_id = 0;
                    cancel_token.reset();
                    if (GLGizmoImageProjection *projection_gizmo = gizmo())
                        projection_gizmo->set_processing(false,
                                                         finalize_error);
                }
            });

        if (!queued) {
            job_running = false;
            active_job_id = 0;
            cancel_token.reset();
            if (session != nullptr && session->auto_project) {
                show_dialog_message(
                    _L("Unable to start the Image Projection worker."),
                    _L("Image Projection"), wxOK | wxICON_ERROR, &plater);
                ++generation;
                close_session();
            } else if (projection_gizmo != nullptr) {
                projection_gizmo->set_processing(
                    false, _L("Unable to start the Image Projection worker."));
            }
            projection_gizmo->set_processing(
                true, _L("Projecting image colors onto the selected object..."));
        }
    }

    void finish_job(uint64_t job_generation,
                    uint64_t job_id,
                    bool worker_canceled,
                    bool feature_canceled,
                    const wxString &exception_error,
                    ImageProjectionJobOutput output,
                    const std::optional<GLGizmoImageProjection::EditorState> &editor_state)
    {
        if (shutting_down || job_generation != generation ||
            job_id != active_job_id)
            return;

        job_running = false;
        active_job_id = 0;
        cancel_token.reset();
        GLGizmoImageProjection *projection_gizmo = gizmo();

        if (session == nullptr)
            return;
        const bool automatic = session->auto_project;
        if (!exception_error.empty()) {
            if (automatic) {
                wxGetApp().push_notification(exception_error,
                                             _L("Image Projection"));
                invalidate();
            } else if (projection_gizmo != nullptr) {
                projection_gizmo->set_processing(false, exception_error);
            }
            return;
        }
        if (worker_canceled || feature_canceled ||
            output.status == ImageProjectionStatus::Canceled) {
            if (automatic) {
                invalidate();
            } else if (projection_gizmo != nullptr) {
                projection_gizmo->set_processing(
                    false, projection_status_message(
                               ImageProjectionStatus::Canceled));
            }
            return;
        }
        if (output.status != ImageProjectionStatus::Success &&
            output.status != ImageProjectionStatus::SuccessBudgetLimited) {
            const wxString status = projection_status_message(output.status);
            if (automatic) {
                wxGetApp().push_notification(status,
                                             _L("Image Projection"));
                invalidate();
            } else if (projection_gizmo != nullptr) {
                projection_gizmo->set_processing(false, status);
            }
            return;
        }

        if (!selection_matches_request(*session)) {
            wxGetApp().push_notification(
                _L("The Image Projection selection changed before the result could be committed. The edit session was discarded."),
                _L("Image Projection"));
            invalidate();
            return;
        }

        wxString commit_error;
        if (!commit(*session, std::move(output), commit_error)) {
            if (commit_error.empty())
                commit_error = _L("The projection could not be committed safely.");
            show_dialog_message(commit_error, _L("Image Projection"),
                         wxOK | wxICON_ERROR, &plater);
            invalidate();
            return;
        }

        if (!automatic && editor_state.has_value()) {
            if (GLGizmoTextureMapping *texture_gizmo = texture_mapping_gizmo())
                texture_gizmo->save_project_image_editor_state(
                    session->zone_stable_id, *editor_state);
        }

        ++generation;
        close_session();
    }


    bool start_automatic_projection(
        std::unique_ptr<ImageProjectionEditRequest> request)
    {
        const Camera &camera = plater.get_camera();
        const std::array<int, 4> viewport = camera.get_viewport();
        std::vector<ImageProjectionMeshTransform> targets;
        targets.reserve(request->volumes.size());
        for (const ImageProjectionVolumeTarget &target : request->volumes) {
            if (target.mesh_identity == nullptr)
                return false;
            targets.push_back(
                { &target.mesh_identity->its, target.mesh_to_world });
        }

        const Matrix4d view_projection =
            camera.get_projection_matrix().matrix() *
            camera.get_view_matrix().matrix();
        const std::optional<ImageProjectionOverlay> overlay =
            fit_image_projection_overlay(request->raster, targets,
                                         view_projection, viewport, 0.0, 0.0);
        if (!overlay.has_value()) {
            show_dialog_message(
                _L("The mapped object is not visible from the current view."),
                _L("Image Projection"), wxOK | wxICON_ERROR, &plater);
            return false;
        }

        ++generation;
        session = std::move(request);
        next_session_validation = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(150);
        if (!worker_timer.Start(50)) {
            session.reset();
            show_dialog_message(
                _L("Unable to start the Image Projection event timer."),
                _L("Image Projection"), wxOK | wxICON_ERROR, &plater);
            return false;
        }

        on_project_requested(*overlay);
        if (!job_running) {
            const bool needs_error = session != nullptr;
            session.reset();
            cancel_token.reset();
            if (worker.is_idle())
                worker_timer.Stop();
            if (needs_error)
                show_dialog_message(
                    _L("Unable to start automatic image projection."),
                    _L("Image Projection"), wxOK | wxICON_ERROR, &plater);
            return false;
        }
        return true;
    }
    bool start(std::unique_ptr<ImageProjectionEditRequest> request)
    {
        if (shutting_down || request == nullptr)
            return false;
        if (session != nullptr || job_running || !worker.is_idle()) {
            show_dialog_message(
                _L("Finish or cancel the current Image Projection task before starting another one."),
                _L("Image Projection"), wxOK | wxICON_WARNING, &plater);
            return false;
        }

        wxString validation_error;
        if (!resolve_and_validate(*request, nullptr, validation_error)) {
            show_dialog_message(validation_error, _L("Image Projection"),
                         wxOK | wxICON_ERROR, &plater);
            return false;
        }

        plater.select_view_3D("3D");
        if (request->auto_project)
            return start_automatic_projection(std::move(request));

        GLCanvas3D *prepare_canvas = canvas();
        GLGizmoImageProjection *projection_gizmo = gizmo();
        if (prepare_canvas == nullptr || projection_gizmo == nullptr) {
            show_dialog_message(_L("The Prepare image editor is unavailable."),
                         _L("Image Projection"), wxOK | wxICON_ERROR, &plater);
            return false;
        }

        ++generation;
        session = std::move(request);
        next_session_validation = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(150);
        GLGizmoImageProjection::SessionInput input;
        input.raster = session->raster;
        if (GLGizmoTextureMapping *texture_gizmo = texture_mapping_gizmo())
            input.initial_editor_state = texture_gizmo->project_image_editor_state(
                session->zone_stable_id);
        input.targets.reserve(session->volumes.size());
        for (const ImageProjectionVolumeTarget &target : session->volumes) {
            if (target.mesh_identity == nullptr) {
                session.reset();
                return false;
            }
            input.targets.push_back(
                { target.mesh_identity->its, target.mesh_to_world });
        }
        const std::weak_ptr<int> weak_lifetime = lifetime;
        input.on_project = [this, weak_lifetime](
            ImageProjectionOverlay overlay,
            GLGizmoImageProjection::EditorState editor_state) {
            if (!weak_lifetime.expired())
                on_project_requested(overlay, editor_state);
        };
        input.on_cancel = [this, weak_lifetime]() {
            if (!weak_lifetime.expired())
                on_cancel_requested();
        };

        if (!projection_gizmo->start_session(std::move(input)) ||
            !prepare_canvas->get_gizmos_manager().open_gizmo(
                GLGizmosManager::EType::ImageProjection)) {
            suppress_cancel_callback = true;
            projection_gizmo->clear_session(false);
            suppress_cancel_callback = false;
            session.reset();
            show_dialog_message(
                _L("Close the current tool and try opening Image Projection again."),
                _L("Image Projection"), wxOK | wxICON_WARNING, &plater);
            return false;
        }
        std::vector<ObjectID> volume_ids;
        volume_ids.reserve(session->volumes.size());
        for (const ImageProjectionVolumeTarget &target : session->volumes)
            volume_ids.emplace_back(target.volume_id);
        prepare_canvas->suppress_surface_color_previews(
            session->instance_id, volume_ids);
        if (!worker_timer.Start(50)) {
            close_session();
            show_dialog_message(
                _L("Unable to start the Image Projection event timer."),
                _L("Image Projection"), wxOK | wxICON_ERROR, &plater);
            return false;
        }
        prepare_canvas->set_as_dirty();
        return true;
    }

    void invalidate()
    {
        if (session == nullptr && !job_running)
            return;
        ++generation;
        if (cancel_token != nullptr)
            cancel_token->store(true, std::memory_order_relaxed);
        worker.cancel_all();
        job_running = false;
        active_job_id = 0;
        close_session();
    }

    void shutdown()
    {
        if (shutting_down)
            return;
        shutting_down = true;
        ++generation;
        worker_timer.Stop();
        lifetime.reset();
        if (cancel_token != nullptr)
            cancel_token->store(true, std::memory_order_relaxed);
        worker.cancel_all();
        job_running = false;
        active_job_id = 0;
        // Plater teardown can reach this after its private state has been detached.
        // The canvas owns its preview and gizmo state and releases them separately.
        session.reset();
        cancel_token.reset();
        worker.wait_for_idle();
    }
};

ImageProjectionController::ImageProjectionController(Plater &plater,
                                                     CommitFn commit)
    : p(std::make_unique<priv>(plater, std::move(commit)))
{
}

ImageProjectionController::~ImageProjectionController()
{
    if (p != nullptr)
        p->shutdown();
}

bool ImageProjectionController::start(
    std::unique_ptr<ImageProjectionEditRequest> request)
{
    return p != nullptr && p->start(std::move(request));
}

void ImageProjectionController::invalidate()
{
    if (p != nullptr)
        p->invalidate();
}

void ImageProjectionController::shutdown()
{
    if (p != nullptr)
        p->shutdown();
}

bool ImageProjectionController::has_session() const
{
    return p != nullptr && p->session != nullptr;
}

} // namespace Slic3r::GUI
