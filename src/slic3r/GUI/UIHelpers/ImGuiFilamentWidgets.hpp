#ifndef slic3r_ImGuiFilamentWidgets_hpp_
#define slic3r_ImGuiFilamentWidgets_hpp_

#include <imgui/imgui.h>
#include <wx/colour.h>
#include <vector>

namespace Slic3r { namespace GUI { namespace ImGuiFilament {

ImVec2 default_icon_size();

void draw_color_field(ImDrawList *draw_list,
                      const ImVec2 &p_min,
                      const ImVec2 &p_max,
                      const std::vector<wxColour> &colors,
                      bool is_gradient);

void draw_index_label(ImDrawList *draw_list,
                      const ImVec2 &p_min,
                      const ImVec2 &p_max,
                      const char *label,
                      const wxColour &primary,
                      bool multi_color);

void draw_filament_icon(ImDrawList *draw_list,
                        const ImVec2 &p_min,
                        const ImVec2 &p_max,
                        int filament_idx,
                        const char *fallback_hex_color = nullptr);

struct FilamentIconButtonOpts {
    ImVec2      size{};
    bool        selected           = false;
    bool        disabled           = false;
    bool        hover_ring         = true;
    const char *fallback_hex_color = nullptr;
};

bool filament_icon_button(int filament_idx, const ImVec2 &size, bool selected);
bool filament_icon_button(int filament_idx, const FilamentIconButtonOpts &opts);
bool is_close_to_background(int filament_idx, const ImVec4 &bg, float min_delta_e = 12.f);

}}} // namespace Slic3r::GUI::ImGuiFilament

#endif
