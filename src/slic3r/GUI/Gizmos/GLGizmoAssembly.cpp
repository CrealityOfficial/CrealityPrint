#include "GLGizmoAssembly.hpp"

#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/Utils/UndoRedo.hpp"

#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"

#include <imgui/imgui.h>

#include <Eigen/Geometry>

#include <cmath>

namespace Slic3r {
namespace GUI {

GLGizmoAssembly::GLGizmoAssembly(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id)
    : GLGizmoMeasure(parent, icon_filename, sprite_id)
{
}

bool GLGizmoAssembly::on_init()
{
    if (!GLGizmoMeasure::on_init())
        return false;
    m_shortcut_key = WXK_CONTROL_Y;
    return true;
}

std::string GLGizmoAssembly::on_get_name() const
{
    if (!on_is_activable() && m_state == EState::Off)
        return _u8L("Assemble") + ":\n" + _u8L("Please confirm explosion ratio = 1 and select at least two volumes.");
    return _u8L("Assemble");
}

bool GLGizmoAssembly::on_is_activable() const
{
    const Selection& selection = m_parent.get_selection();
    return m_parent.get_canvas_type() == GLCanvas3D::ECanvasType::CanvasAssembleView &&
           !selection.is_wipe_tower() &&
           std::abs(m_parent.get_explosion_ratio() - 1.0f) < 1e-2f &&
           selection.volumes_count() >= 2;
}

bool GLGizmoAssembly::on_is_selectable() const
{
    return m_parent.get_canvas_type() == GLCanvas3D::ECanvasType::CanvasAssembleView;
}

std::optional<Vec3d> GLGizmoAssembly::feature_point(const SelectedFeatures::Item& item) const
{
    if (!item.feature.has_value())
        return std::nullopt;

    switch (item.feature->get_type()) {
    case Measure::SurfaceFeatureType::Point:
        return item.feature->get_point();
    case Measure::SurfaceFeatureType::Circle:
        return std::get<0>(item.feature->get_circle());
    default:
        return std::nullopt;
    }
}

bool GLGizmoAssembly::can_apply_assembly() const
{
    const SelectedFeatures::Item& fixed = m_selected_features.first;
    const SelectedFeatures::Item& moving = m_selected_features.second;
    if (!fixed.feature.has_value() || !moving.feature.has_value() ||
        fixed.volume_cache_idx == size_t(-1) || moving.volume_cache_idx == size_t(-1) ||
        fixed.volume_cache_idx == moving.volume_cache_idx ||
        fixed.volume_cache_idx >= m_volumes_cache.size() || moving.volume_cache_idx >= m_volumes_cache.size())
        return false;

    if (m_assembly_mode == AssemblyMode::FaceToFace)
        return fixed.feature->get_type() == Measure::SurfaceFeatureType::Plane &&
               moving.feature->get_type() == Measure::SurfaceFeatureType::Plane;

    return feature_point(fixed).has_value() && feature_point(moving).has_value();
}

void GLGizmoAssembly::reset_assembly_selection()
{
    m_selected_features.reset();
    m_curr_feature.reset();
    m_curr_point_on_feature_position.reset();
    m_curr_volume_cache_idx = size_t(-1);
    m_selected_sphere_raycasters.clear();
    m_raycasters.clear();
    m_parent.remove_raycasters_for_picking(SceneRaycaster::EType::Gizmo);
    m_measuring.reset();
    m_raycaster.reset();
    m_volumes_cache.clear();
    m_face_distance = 0.0;
    m_face_rotation_deg = 0.0;
    m_flip_face2 = false;
    m_imgui->set_requires_extra_frame();
}

void GLGizmoAssembly::transform_selected_item(SelectedFeatures::Item& item, const Transform3d& delta)
{
    auto transform_feature = [&delta](const Measure::SurfaceFeature& feature) -> Measure::SurfaceFeature {
        switch (feature.get_type()) {
        case Measure::SurfaceFeatureType::Point:
            return Measure::SurfaceFeature(delta * feature.get_point());
        case Measure::SurfaceFeatureType::Edge: {
            const auto [from, to] = feature.get_edge();
            const std::optional<Vec3d> extra = feature.get_extra_point();
            const std::optional<Vec3d> transformed_extra = extra.has_value() ?
                std::optional<Vec3d>(delta * *extra) : std::nullopt;
            return Measure::SurfaceFeature(Measure::SurfaceFeatureType::Edge,
                delta * from, delta * to, transformed_extra);
        }
        case Measure::SurfaceFeatureType::Circle: {
            const auto [center, radius, normal] = feature.get_circle();
            return Measure::SurfaceFeature(Measure::SurfaceFeatureType::Circle,
                delta * center, (delta.linear() * normal).normalized(), std::nullopt, radius);
        }
        case Measure::SurfaceFeatureType::Plane: {
            const auto [idx, normal, point] = feature.get_plane();
            return Measure::SurfaceFeature(Measure::SurfaceFeatureType::Plane,
                (delta.linear() * normal).normalized(), delta * point, std::nullopt, idx);
        }
        default:
            return feature;
        }
    };

    if (item.source.has_value())
        item.source = transform_feature(*item.source);
    if (item.feature.has_value())
        item.feature = transform_feature(*item.feature);
}

bool GLGizmoAssembly::apply_assembly()
{
    if (!can_apply_assembly())
        return false;

    const SelectedFeatures::Item fixed = m_selected_features.first;
    const SelectedFeatures::Item moving = m_selected_features.second;
    const VolumeCacheItem moving_volume = m_volumes_cache[moving.volume_cache_idx];

    Transform3d delta = Transform3d::Identity();
    if (m_assembly_mode == AssemblyMode::FaceToFace) {
        const auto [fixed_idx, fixed_normal, fixed_point] = fixed.feature->get_plane();
        const auto [moving_idx, moving_normal, moving_point] = moving.feature->get_plane();
        const Vec3d fixed_normal_unit = fixed_normal.normalized();
        const Vec3d target_moving_normal = m_flip_face2 ? fixed_normal_unit : -fixed_normal_unit;
        const Eigen::Quaterniond align_rotation = Eigen::Quaterniond::FromTwoVectors(
            moving_normal.normalized(), target_moving_normal);
        const Eigen::AngleAxisd around_normal(
            Geometry::deg2rad(m_face_rotation_deg), target_moving_normal);
        delta.linear() = (around_normal * align_rotation).toRotationMatrix();
        const Vec3d target_point = fixed_point + m_face_distance * fixed_normal_unit;
        delta.translation() = target_point - delta.linear() * moving_point;
    } else {
        const Vec3d fixed_point = *feature_point(fixed);
        const Vec3d moving_point = *feature_point(moving);
        delta.translation() = fixed_point - moving_point;
    }

    ModelVolume* model_volume = const_cast<ModelVolume*>(moving_volume.volume);
    ModelObject* model_object = const_cast<ModelObject*>(moving_volume.object);
    if (model_volume == nullptr || model_object == nullptr || moving_volume.instance == nullptr)
        return false;

    const Transform3d instance_transform = moving_volume.instance->get_assemble_transformation().get_matrix();
    const Transform3d current_local = model_volume->get_assemble_transformation().get_matrix();
    const Transform3d new_local = instance_transform.inverse() * delta * instance_transform * current_local;

    wxGetApp().plater()->take_snapshot(_u8L("Assemble"), UndoRedo::SnapshotType::GizmoAction);
    model_volume->set_assemble_from_transform(new_local);
    model_object->invalidate_bounding_box();

    for (GLVolume* gl_volume : m_parent.get_volumes().volumes) {
        if (gl_volume != nullptr &&
            gl_volume->object_idx() == moving_volume.object_idx &&
            gl_volume->instance_idx() == moving_volume.instance_idx &&
            gl_volume->volume_idx() == moving_volume.volume_idx)
            gl_volume->set_volume_transformation(new_local);
    }
    const_cast<Selection&>(m_parent.get_selection()).mark_bounding_boxes_dirty();

    transform_selected_item(m_selected_features.second, delta);
    m_curr_feature.reset();
    m_curr_point_on_feature_position.reset();
    m_curr_volume_cache_idx = size_t(-1);
    m_selected_sphere_raycasters.clear();
    m_raycasters.clear();
    m_parent.remove_raycasters_for_picking(SceneRaycaster::EType::Gizmo);
    update_measurement_result();
    m_face_rotation_deg = 0.0;
    m_imgui->set_requires_extra_frame();
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
    return true;
}

void GLGizmoAssembly::on_render_mode_controls()
{
    m_imgui->text(_u8L("Mode"));
    ImGui::SameLine();

    int mode = int(m_assembly_mode);
    if (ImGui::RadioButton(_u8L("Face and face assembly").c_str(), mode == int(AssemblyMode::FaceToFace))) {
        m_assembly_mode = AssemblyMode::FaceToFace;
        reset_assembly_selection();
    }
    ImGui::SameLine();
    if (ImGui::RadioButton(_u8L("Point and point assembly").c_str(), mode == int(AssemblyMode::PointToPoint))) {
        m_assembly_mode = AssemblyMode::PointToPoint;
        reset_assembly_selection();
    }

    const bool has_two_features = m_selected_features.first.feature.has_value() &&
                                  m_selected_features.second.feature.has_value();
    if (has_two_features && m_selected_features.first.volume_cache_idx == m_selected_features.second.volume_cache_idx)
        m_imgui->warning_text(_L("Please select features on two different parts."));
    else if (has_two_features && !can_apply_assembly()) {
        m_imgui->warning_text(m_assembly_mode == AssemblyMode::FaceToFace ?
            _L("Please select two planar faces.") : _L("Please select two points or circle centers."));
    }

    if (m_assembly_mode == AssemblyMode::FaceToFace) {
        const bool face_features_ready = can_apply_assembly();
        m_imgui->disabled_begin(!face_features_ready);

        m_imgui->text(_u8L("Parallel distance"));
        ImGui::SameLine();
        ImGui::PushItemWidth(100.0f * m_parent.get_scale());
        ImGui::InputDouble("##assembly_face_distance", &m_face_distance, 0.0, 0.0, "%.2f");
        ImGui::PopItemWidth();
        ImGui::SameLine();
        m_imgui->text("mm");

        m_imgui->text(_u8L("Rotate around face normal"));
        ImGui::SameLine();
        ImGui::PushItemWidth(100.0f * m_parent.get_scale());
        ImGui::InputDouble("##assembly_face_rotation", &m_face_rotation_deg, 0.0, 0.0, "%.2f");
        ImGui::PopItemWidth();
        ImGui::SameLine();
        m_imgui->text("deg");

        ImGui::Checkbox(_u8L("Flip by Face 2").c_str(), &m_flip_face2);
        m_imgui->disabled_end();
    }

    m_imgui->disabled_begin(!can_apply_assembly());
    if (m_imgui->button(_L("Assemble")))
        apply_assembly();
    m_imgui->disabled_end();
    ImGui::Separator();
}

} // namespace GUI
} // namespace Slic3r
