#pragma once

#include "GLGizmoBase.hpp"

#include "libslic3r/ImageProjectionCore.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "slic3r/GUI/GLTexture.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <wx/string.h>

namespace Slic3r::GUI {

// Prepare-view editor for a screen-space projection image. The gizmo owns only
// immutable snapshots and display state; committing model data remains the
// responsibility of the caller supplied callbacks.
class GLGizmoImageProjection final : public GLGizmoBase
{
public:
    struct EditorState
    {
        float preview_opacity = 0.72f;
        float scale            = 1.0f;
        float rotation_deg     = 0.0f;
    };

    struct MeshSnapshot
    {
        indexed_triangle_set mesh;
        Transform3d          mesh_to_world = Transform3d::Identity();
    };

    struct SessionInput
    {
        RgbaRaster                                  raster;
        std::vector<MeshSnapshot>                   targets;
        std::optional<EditorState>                   initial_editor_state;
        std::function<void(ImageProjectionOverlay, EditorState)> on_project;
        std::function<void()>                       on_cancel;
    };

    GLGizmoImageProjection(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id);
    ~GLGizmoImageProjection() override = default;

    // Call before GLGizmosManager::open_gizmo(ImageProjection). A live session
    // is never replaced implicitly, so its cancellation/commit cannot be lost.
    bool start_session(SessionInput input);
    void clear_session(bool notify_cancel = false);
    bool has_session() const { return m_session.has_value(); }

    ImageProjectionOverlay current_overlay() const;

    // The controller owns worker lifetime. Processing keeps the editor open,
    // disables placement controls, and turns Cancel into a cancellation request.
    void set_processing(bool processing, const wxString& status = {});
    bool is_processing() const { return m_processing; }
    void request_cancel();

    bool on_mouse(const wxMouseEvent& mouse_event) override;
    bool is_in_editing_mode() const override { return has_session(); }

    // Default preview opacity, shared with the projection controller so the
    // baked result matches what the editor preview shows.
    static constexpr float DefaultPreviewOpacity = 0.72f;

protected:
    bool        on_init() override;
    std::string on_get_name() const override;
    void        on_set_state() override;
    bool        on_is_selectable() const override;
    bool        on_is_activable() const override;
    void        on_render() override;
    void        on_render_input_window(float x, float y, float bottom_limit, bool force_update_pos = false) override;

private:
    struct SessionState
    {
        RgbaRaster                                  raster;
        std::vector<MeshSnapshot>                   targets;
        std::function<void(ImageProjectionOverlay, EditorState)> on_project;
        std::function<void()>                       on_cancel;
    };

    static constexpr float MinimumScale          = 0.05f;
    static constexpr float MaximumScale          = 20.0f;

    std::array<int, 4> viewport() const;
    Vec2d              mouse_framebuffer_position() const;
    void               sync_viewport();
    void               reset_overlay();
    void               place_overlay_in_viewport();
    void               apply_editor_state(const EditorState& state);
    bool               fit_to_object();
    bool               ensure_overlay_texture();
    void               render_projection_overlay();
    void               mark_dirty();
    void               begin_projection();

    std::optional<SessionState> m_session;
    GLTexture                   m_overlay_texture;
    bool                        m_overlay_texture_dirty = false;

    // m_base_overlay is the rectangle at scale 1.0. Rotation and translation
    // live on it directly; current_overlay() applies m_scale around its center.
    ImageProjectionOverlay m_base_overlay;
    float                  m_scale           = 1.0f;
    float                  m_rotation_deg    = 0.0f;
    float                  m_preview_opacity = DefaultPreviewOpacity;
    std::array<int, 4>     m_last_viewport{0, 0, 0, 0};
    bool                   m_fit_pending = false;
    std::optional<EditorState> m_initial_editor_state;

    bool  m_overlay_dragging  = false;
    Vec2d m_drag_start_mouse  = Vec2d::Zero();
    Vec2d m_drag_start_center = Vec2d::Zero();

    bool     m_processing       = false;
    bool     m_cancel_requested = false;
    wxString m_processing_status;
    wxString m_notice;
};

} // namespace Slic3r::GUI
