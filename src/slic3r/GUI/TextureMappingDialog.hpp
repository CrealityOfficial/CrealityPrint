#ifndef slic3r_GUI_TextureMappingDialog_hpp_
#define slic3r_GUI_TextureMappingDialog_hpp_

#include "GUI_Utils.hpp"
#include "libslic3r/TextureMapping.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

class wxButton;
class wxCheckBox;
class wxDataViewListCtrl;
class wxStaticText;

namespace Slic3r {
namespace GUI {

// Projection leaves the modal through ReturnCodeProjectImage; no callback may
// retain references to this dialog or its draft manager.

// Minimal zone-definition editor for the sidewall ImageMap milestone. It owns a
// draft manager and never reaches into Print, Model, PresetBundle, or FullSpectrum.
class TextureMappingDialog final : public DPIDialog
{
public:
    static constexpr int ReturnCodeProjectImage = wxID_HIGHEST + 431;

    TextureMappingDialog(wxWindow                 *parent,
                         TextureMappingManager     draft,
                         TextureMappingGlobalSettings global_settings,
                         TextureMappingIdContext   id_context,
                         std::vector<std::string>  physical_names,
                         std::vector<std::string>  physical_colors,
                         std::optional<uint64_t>   initial_selection = std::nullopt,
                         bool                      project_immediately = false);

    const TextureMappingManager &result_manager() const noexcept { return m_draft; }
    const TextureMappingGlobalSettings &result_global_settings() const noexcept
        { return m_global_settings; }
    std::string result_definitions() const { return m_draft.serialize_definitions(); }
    std::optional<uint64_t> project_stable_id() const noexcept { return m_project_stable_id; }
    const wxString &project_image_path() const noexcept { return m_project_image_path; }
    bool prepare_direct_projection(uint64_t stable_id,
                                   const wxString &image_path);

protected:
    void on_dpi_changed(const wxRect &suggested_rect) override;

private:
    void build_ui();
    void rebuild_zone_list(std::optional<uint64_t> preferred_selection = std::nullopt);
    void refresh_state();

    std::optional<uint64_t> selected_stable_id() const;
    std::optional<size_t>   zone_index(uint64_t stable_id) const;
    bool                    edit_components(std::vector<unsigned int> &components,
                                            const wxString             &title);
    bool                    replace_zones(std::vector<TextureMappingZone> zones,
                                          std::optional<uint64_t>         preferred_selection);
    bool                    projection_layout_unchanged() const;

    void on_add();
    void on_duplicate();
    void on_edit();
    void on_toggle_enabled();
    void on_delete();
    void on_project_image();
    void on_reset_protected();
    void on_accept(int return_code);

    TextureMappingManager              m_draft;
    TextureMappingGlobalSettings       m_global_settings;
    TextureMappingIdContext            m_id_context;
    std::vector<std::string>           m_physical_names;
    std::vector<std::string>           m_physical_colors;
    std::optional<uint64_t>            m_project_stable_id;
    wxString                           m_project_image_path;

    wxDataViewListCtrl *m_zone_list { nullptr };
    wxCheckBox  *m_preview_result_colors { nullptr };
    wxStaticText *m_status { nullptr };
    wxButton    *m_add { nullptr };
    wxButton    *m_duplicate { nullptr };
    wxButton    *m_edit { nullptr };
    wxButton    *m_toggle_enabled { nullptr };
    wxButton    *m_delete { nullptr };
    wxButton    *m_project { nullptr };
    wxButton    *m_reset { nullptr };
    wxButton    *m_apply { nullptr };
    wxButton    *m_ok { nullptr };

    // The list is rebuilt after every mutation. Rows map to stable IDs only;
    // no TextureMappingZone pointer survives a rebuild.
    std::vector<uint64_t> m_row_stable_ids;
    std::vector<uint64_t> m_initial_zone_stable_ids;
    std::string           m_initial_definitions;
    std::string           m_initial_global_settings;
    bool                  m_project_immediately { false };
};

// The inline sidebar owns zone list editing. This dialog edits one detached
// zone copy and exposes only the three ImageMap pages implemented by the
// sidewall milestone.
class TextureMappingAdvancedOptionsDialog final : public DPIDialog
{
public:
    TextureMappingAdvancedOptionsDialog(wxWindow *parent,
                                        const TextureMappingZone &zone);

    const TextureMappingZone &result_zone() const noexcept { return m_result; }

protected:
    void on_dpi_changed(const wxRect &suggested_rect) override;

private:
    TextureMappingZone m_result;
};

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_GUI_TextureMappingDialog_hpp_
