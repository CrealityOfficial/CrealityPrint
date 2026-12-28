#ifndef slic3r_GLGizmoTextureMapping_hpp_
#define slic3r_GLGizmoTextureMapping_hpp_

#include "GLGizmoBase.hpp"
#include "GLGizmoImageProjection.hpp"

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>

#include <wx/string.h>

namespace Slic3r {
namespace GUI {

class GLGizmoTextureMapping final : public GLGizmoBase
{
public:
    GLGizmoTextureMapping(GLCanvas3D &parent, const std::string &icon_filename, unsigned int sprite_id);
    ~GLGizmoTextureMapping() override = default;

    // New/open project reset must clear this cache even when ModelID is unchanged.
    void clear_project_image_paths();
    std::optional<GLGizmoImageProjection::EditorState> project_image_editor_state(uint64_t stable_id) const;
    void save_project_image_editor_state(uint64_t stable_id, const GLGizmoImageProjection::EditorState &state);

private:
    bool        on_init() override;
    void        on_render() override;
    void        on_render_input_window(float x, float y, float bottom_limit, bool force_update_pos = false) override;
    std::string on_get_name() const override;
    bool        on_is_activable() const override;

    uint64_t m_project_image_model_id {0};
    std::unordered_map<uint64_t, wxString> m_project_image_paths;
    std::unordered_map<uint64_t, GLGizmoImageProjection::EditorState> m_project_image_editor_states;
    std::unordered_set<uint64_t> m_project_image_reselect_required;
    uint64_t m_mapped_object_candidate_zone_id {0};
    int m_mapped_object_candidate_index {-1};
};

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_GLGizmoTextureMapping_hpp_
