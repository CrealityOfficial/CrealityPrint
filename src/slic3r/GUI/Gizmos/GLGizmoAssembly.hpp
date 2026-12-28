#ifndef slic3r_GLGizmoAssembly_hpp_
#define slic3r_GLGizmoAssembly_hpp_

#include "GLGizmoMeasure.hpp"

namespace Slic3r {
namespace GUI {

class GLGizmoAssembly : public GLGizmoMeasure
{
public:
    GLGizmoAssembly(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id);

    bool wants_enter_leave_snapshots() const override { return true; }
    std::string get_gizmo_entering_text() const override { return _u8L("Entering Assembly gizmo"); }
    std::string get_gizmo_leaving_text() const override { return _u8L("Leaving Assembly gizmo"); }
    std::string get_action_snapshot_name() const override { return _u8L("Assembly gizmo editing"); }

protected:
    bool on_init() override;
    std::string on_get_name() const override;
    bool on_is_activable() const override;
    bool on_is_selectable() const override;
    void on_render_mode_controls() override;

private:
    enum class AssemblyMode : unsigned char
    {
        FaceToFace,
        PointToPoint
    };

    AssemblyMode m_assembly_mode{ AssemblyMode::FaceToFace };
    double m_face_distance{ 0.0 };
    double m_face_rotation_deg{ 0.0 };
    bool m_flip_face2{ false };

    bool can_apply_assembly() const;
    bool apply_assembly();
    void reset_assembly_selection();
    std::optional<Vec3d> feature_point(const SelectedFeatures::Item& item) const;
    void transform_selected_item(SelectedFeatures::Item& item, const Transform3d& delta);
};

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_GLGizmoAssembly_hpp_
