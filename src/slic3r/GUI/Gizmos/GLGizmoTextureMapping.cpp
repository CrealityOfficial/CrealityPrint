#include "GLGizmoTextureMapping.hpp"

#include "libslic3r/Color.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/TextureMapping.hpp"
#include "libslic3r/TextureMappingTargetColor.hpp"
#include "libslic3r/VirtualFilamentResolver.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/MsgDialog.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <algorithm>
#include <imgui/imgui_internal.h>
#include <unordered_set>
#include <wx/filedlg.h>
#include <wx/image.h>

namespace Slic3r {
namespace GUI {

namespace {

ImVec4 texture_mapping_filament_color(const std::vector<std::string> &colors,
                                      unsigned int component_id)
{
    ColorRGBA color(0.5f, 0.5f, 0.5f, 1.0f);
    if (component_id >= 1 && component_id <= colors.size())
        decode_color(colors[component_id - 1], color);
    return ImVec4(color.r(), color.g(), color.b(), color.a());
}

class TextureMappingRenameDialog final : public RichMessageDialog
{
public:
    TextureMappingRenameDialog(wxWindow *parent, const wxString &current_name)
        : RichMessageDialog(parent, wxEmptyString, 1, wxEmptyString,
                            wxOK | wxCANCEL)
    {
        auto *prompt = new wxStaticText(
            this, wxID_ANY,
            _L("Enter a new name for this Texture Mapping zone:"));
        content_sizer->Add(prompt, 0, wxEXPAND | wxRIGHT, FromDIP(8));

        m_name_input = new ::TextInput(
            this, current_name, wxEmptyString, wxEmptyString,
            wxDefaultPosition, wxSize(FromDIP(280), FromDIP(32)),
            wxTE_PROCESS_ENTER);
        content_sizer->Add(
            m_name_input, 0, wxEXPAND | wxTOP | wxRIGHT,
            FromDIP(8));

        m_name_input->GetTextCtrl()->Bind(
            wxEVT_TEXT_ENTER,
            [this](wxCommandEvent &) { EndModal(wxID_OK); });
        finalize();
        m_name_input->GetTextCtrl()->SetFocus();
        m_name_input->GetTextCtrl()->SelectAll();
    }

    wxString value() const
    {
        return m_name_input->GetTextCtrl()->GetValue();
    }

private:
    ::TextInput *m_name_input { nullptr };
};


} // namespace

GLGizmoTextureMapping::GLGizmoTextureMapping(GLCanvas3D &parent, const std::string &icon_filename, unsigned int sprite_id)
    : GLGizmoBase(parent, icon_filename, sprite_id)
{}

void GLGizmoTextureMapping::clear_project_image_paths()
{
    m_project_image_paths.clear();
    m_project_image_editor_states.clear();
    m_project_image_reselect_required.clear();
    m_project_image_model_id = 0;
}

std::optional<GLGizmoImageProjection::EditorState> GLGizmoTextureMapping::project_image_editor_state(uint64_t stable_id) const
{
    const auto found = m_project_image_editor_states.find(stable_id);
    return found != m_project_image_editor_states.end() ?
        std::optional<GLGizmoImageProjection::EditorState>(found->second) : std::nullopt;
}

void GLGizmoTextureMapping::save_project_image_editor_state(
    uint64_t stable_id, const GLGizmoImageProjection::EditorState &state)
{
    m_project_image_editor_states[stable_id] = state;
}

bool GLGizmoTextureMapping::on_init()
{
    return true;
}

void GLGizmoTextureMapping::on_render()
{}

void GLGizmoTextureMapping::on_render_input_window(float x, float y, float bottom_limit, bool force_update_pos)
{
    const float minimum_height = m_imgui->scaled(10.0f);
    y                          = std::min(y, bottom_limit - minimum_height);
    GizmoImguiSetNextWIndowPos(x, y, ImGuiCond_Always, 0.0f, 0.0f, force_update_pos);

    ImGuiWrapper::push_toolbar_style(m_parent.get_scale());
    const bool is_dark = wxGetApp().dark_mode();
    const float ui_scale = m_parent.get_scale();
    const ImVec4 panel_background = is_dark ?
        ImVec4(0x2B / 255.0f, 0x2B / 255.0f, 0x2B / 255.0f, 1.0f) :
        ImVec4(0xEF / 255.0f, 0xF0 / 255.0f, 0xF6 / 255.0f, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, panel_background);
    ImGui::PushStyleVar(
        ImGuiStyleVar_WindowPadding,
        ImVec2(16.0f * ui_scale, 10.0f * ui_scale));
    PresetBundle *bundle = wxGetApp().preset_bundle;
    const float window_width = 536.0f * ui_scale;
    const float maximum_height = std::max(minimum_height, bottom_limit - y);
    ImGui::SetNextWindowSizeConstraints(
        ImVec2(window_width, 0.0f), ImVec2(window_width, maximum_height));
    GizmoImguiBegin(_u8L("Texture Mapping Regions"), ImGuiWrapper::TOOLBAR_WINDOW_FLAGS | ImGuiWindowFlags_NoScrollbar);

    Plater *plater = wxGetApp().plater();
    Sidebar *sidebar = plater != nullptr ? &plater->sidebar() : nullptr;
    const uint64_t model_id = plater != nullptr ? plater->model().id().id : 0;
    if (model_id != m_project_image_model_id) {
        m_project_image_paths.clear();
        m_project_image_editor_states.clear();
        m_project_image_reselect_required.clear();
        m_project_image_model_id = model_id;
    }
    if (bundle == nullptr) {
        m_imgui->text(_L("No active project."));
        GizmoImguiEnd();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        ImGuiWrapper::pop_toolbar_style();
        return;
    }


    // File paths are editor conveniences, not project or undo data. Drop entries
    // for removed zones before Add can reuse their stable IDs.
    for (auto it = m_project_image_paths.begin(); it != m_project_image_paths.end();) {
        if (bundle->texture_mapping.zone_from_stable_id(it->first) == nullptr)
            it = m_project_image_paths.erase(it);
        else
            ++it;
    }
    for (auto it = m_project_image_editor_states.begin();
         it != m_project_image_editor_states.end();) {
        if (bundle->texture_mapping.zone_from_stable_id(it->first) == nullptr)
            it = m_project_image_editor_states.erase(it);
        else
            ++it;
    }
    for (auto it = m_project_image_reselect_required.begin();
         it != m_project_image_reselect_required.end();) {
        if (bundle->texture_mapping.zone_from_stable_id(*it) == nullptr)
            it = m_project_image_reselect_required.erase(it);
        else
            ++it;
    }

    const TextureMappingIdContext id_context = texture_mapping_id_context(
        bundle->filament_presets.size(), bundle->mixed_filaments);

    const bool protected_document =
        bundle->texture_mapping.read_only_protected();
    const bool can_add = sidebar != nullptr && !protected_document &&
        id_context.num_physical >= 1 &&
        checked_texture_mapping_layout(
            id_context, bundle->texture_mapping.zone_count() + 1)
            .executable();

    m_imgui->disabled_begin(!can_add);
    if (m_imgui->button(_L("Add Region")) && sidebar != nullptr)
        sidebar->add_texture_mapping_zone();
    m_imgui->disabled_end();

    if (protected_document)
        m_imgui->warning_text(
            _L("These Texture Mapping definitions use an unsupported schema and are preserved read-only."));

    const ConfigOptionStrings *color_option =
        bundle->project_config.option<ConfigOptionStrings>("filament_colour");
    const std::vector<std::string> physical_colors = color_option != nullptr ?
        color_option->values : std::vector<std::string>();
    const TextureMappingLayout layout = checked_texture_mapping_layout(
        id_context, bundle->texture_mapping.zone_count());
    const std::vector<TextureMappingZone> zones =
        bundle->texture_mapping.zones();

    if (zones.empty()) {
        ImGui::Separator();
        m_imgui->text(_L("No Texture Mapping zones. Add a zone to begin."));
    }

    // Keep the first two zones fully visible. Starting with the third zone,
    // constrain only the zone list and scroll it, leaving the Add button fixed.
    const ImGuiStyle &style = ImGui::GetStyle();
    constexpr size_t filament_columns = 10;
    constexpr size_t maximum_visible_filament_rows = 4;
    const size_t filament_rows = std::max<size_t>(
        1, (id_context.num_physical + filament_columns - 1) /
               filament_columns);
    const bool scroll_filaments =
        filament_rows > maximum_visible_filament_rows;
    const size_t visible_filament_rows = std::min(
        filament_rows, maximum_visible_filament_rows);
    // The filament grid only shows the rows it needs, so size the region card
    // to those rows as well. Otherwise a short filament list leaves empty
    // space between the grid and the preview row. Four visible rows keep the
    // original card height; a fifth row scrolls inside the grid.
    const float filament_swatch_height = ImGui::GetFrameHeight();
    const float filament_row_step =
        filament_swatch_height + style.ItemSpacing.y;
    const float zone_card_height = 324.0f * ui_scale -
        float(maximum_visible_filament_rows - visible_filament_rows) *
            filament_row_step;
    const ImVec4 mapping_scrollbar_grab = is_dark ?
        ImVec4(0.42f, 0.42f, 0.46f, 1.0f) :
        ImVec4(0.71f, 0.73f, 0.78f, 1.0f);
    const ImVec4 mapping_scrollbar_grab_hovered = is_dark ?
        ImVec4(0.50f, 0.50f, 0.54f, 1.0f) :
        ImVec4(0.62f, 0.64f, 0.68f, 1.0f);
    const ImVec4 mapping_scrollbar_grab_active = is_dark ?
        ImVec4(0.58f, 0.58f, 0.62f, 1.0f) :
        ImVec4(0.54f, 0.56f, 0.60f, 1.0f);

    const float maximum_zone_list_height = std::max(1.0f, maximum_height - ImGui::GetCursorPosY() -
        style.WindowPadding.y - style.WindowBorderSize);
    const float all_zones_height = float(zones.size()) * (zone_card_height + style.ItemSpacing.y) - style.ItemSpacing.y;
    const bool scroll_zone_list = zones.size() > 2 || all_zones_height > maximum_zone_list_height;
    if (scroll_zone_list) {
        const float first_two_zones_height =
            zone_card_height + style.ItemSpacing.y + zone_card_height;
        const float zone_list_height = std::min(
            first_two_zones_height, maximum_zone_list_height);
        // Keep the window width fixed. Park the scrollbar in the right
        // padding and narrow it so the region cards stay the same width.
        const float window_right_padding = 16.0f * ui_scale;
        const float scrollbar_edge_gap = 2.0f * ui_scale;
        const float zone_scrollbar_size = std::min(
            style.ScrollbarSize,
            std::max(6.0f * ui_scale, window_right_padding - scrollbar_edge_gap));
        const float zone_list_width =
            ImGui::GetContentRegionAvail().x + zone_scrollbar_size;
        ImGui::PushStyleVar(
            ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, zone_scrollbar_size);
        ImGui::PushStyleColor(
            ImGuiCol_ScrollbarBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        ImGui::PushStyleColor(
            ImGuiCol_ScrollbarGrab, mapping_scrollbar_grab);
        ImGui::PushStyleColor(
            ImGuiCol_ScrollbarGrabHovered,
            mapping_scrollbar_grab_hovered);
        ImGui::PushStyleColor(
            ImGuiCol_ScrollbarGrabActive, mapping_scrollbar_grab_active);
        ImGui::BeginChild(
            "##texture_mapping_zone_list",
            ImVec2(zone_list_width, zone_list_height), false,
            ImGuiWindowFlags_None);
    }
    for (size_t zone_index = 0; zone_index < zones.size(); ++zone_index) {
        const TextureMappingZone &zone = zones[zone_index];
        ImGui::PushID(static_cast<int>(zone_index));

        // Own the value across callbacks which may erase entries or rehash the map.
        wxString image_path;
        if (const auto found = m_project_image_paths.find(zone.stable_id);
            found != m_project_image_paths.end())
            image_path = found->second;
        const bool image_reselection_required =
            m_project_image_reselect_required.find(zone.stable_id) !=
            m_project_image_reselect_required.end();
        const ImVec4 card_background = is_dark ?
            ImVec4(0x31 / 255.0f, 0x31 / 255.0f, 0x31 / 255.0f, 1.0f) :
            ImVec4(0xFF / 255.0f, 0xFF / 255.0f, 0xFF / 255.0f, 1.0f);
        const ImVec4 card_border = card_background;
        ImGui::PushStyleColor(ImGuiCol_ChildBg, card_background);
        ImGui::PushStyleColor(ImGuiCol_Border, card_border);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding,
                            m_imgui->scaled(0.35f));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize,
                            std::max(1.0f, m_parent.get_scale()));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                            ImVec2(m_imgui->scaled(0.7f),
                                   m_imgui->scaled(0.55f)));
        ImGui::BeginChild(
            "##texture_mapping_zone_card", ImVec2(0.0f, zone_card_height), true,
            ImGuiWindowFlags_NoScrollbar |
                ImGuiWindowFlags_NoScrollWithMouse);

        const float zone_header_height = 46.0f * ui_scale;
        const float zone_separator_height = 1.0f * ui_scale;
        const float zone_field_vertical_gap = 12.0f * ui_scale;
        const ImVec4 zone_separator_color = is_dark ?
            ImVec4(0x37 / 255.0f, 0x37 / 255.0f, 0x39 / 255.0f, 1.0f) :
            ImVec4(0xE1 / 255.0f, 0xE4 / 255.0f, 0xE9 / 255.0f, 1.0f);

        const std::optional<unsigned int> runtime_id =
            layout.zone_id_for_index(zone_index);
        ImDrawList *draw_list = ImGui::GetWindowDrawList();
        const ImVec2 zone_window_pos = ImGui::GetWindowPos();
        const float zone_separator_y =
            zone_window_pos.y + zone_header_height;
        draw_list->AddRectFilled(
            ImVec2(zone_window_pos.x, zone_separator_y),
            ImVec2(zone_window_pos.x + ImGui::GetWindowWidth(),
                   zone_separator_y + zone_separator_height),
            ImGui::GetColorU32(zone_separator_color));
        wxString zone_title = zone.name.empty() ?
            _L("Texture Region") : wxString::FromUTF8(zone.name);
        if (!zone.enabled)
            zone_title += _L(" (Disabled)");
        const float header_previous_window_font_scale =
            ImGui::GetFontSize() / ImGui::GetFont()->FontSize;
        const float header_text_font_scale =
            16.0f * ui_scale / ImGui::GetFont()->FontSize;
        ImGui::SetWindowFontScale(header_text_font_scale);
        m_imgui->text(zone_title);
        ImGui::SetWindowFontScale(header_previous_window_font_scale);

        const float swatch_size = 16.0f * ui_scale;
        const float item_gap = 10.0f * ui_scale;
        const float menu_button_size = 24.0f * ui_scale;
        const float header_controls_width =
            float(zone.component_ids.size()) * swatch_size +
            float(zone.component_ids.size()) * item_gap + menu_button_size;
        float header_control_x =
            ImGui::GetWindowContentRegionMax().x - header_controls_width;
        const float swatch_y = 0.5f * (zone_header_height - swatch_size);
        for (unsigned int component_id : zone.component_ids) {
            ImGui::SetCursorPos(ImVec2(header_control_x, swatch_y));
            const std::string swatch_id =
                "##texture_mapping_swatch_" + std::to_string(component_id);
            const ImVec4 swatch_color =
                texture_mapping_filament_color(physical_colors, component_id);
            ImGui::ColorButton(
                swatch_id.c_str(), swatch_color,
                ImGuiColorEditFlags_NoTooltip |
                    ImGuiColorEditFlags_NoDragDrop |
                    ImGuiColorEditFlags_NoBorder,
                ImVec2(swatch_size, swatch_size));
            const bool is_white_swatch = swatch_color.x >= 0.999f &&
                swatch_color.y >= 0.999f && swatch_color.z >= 0.999f;
            if (!is_dark && is_white_swatch) {
                const float border_width = std::max(1.0f, ui_scale);
                // ColorButton shrinks the actual fill by 2.5 px. Center the
                // stroke on that edge so the outlined swatch keeps the same
                // visual size as the solid-color swatches beside it.
                const float border_inset = 2.5f;
                const float fill_rounding = std::min(
                    ImGui::GetStyle().FrameRounding, 0.5f * swatch_size / 2.99f);
                const ImVec2 fill_min = ImGui::GetItemRectMin();
                const ImVec2 fill_max = ImGui::GetItemRectMax();
                draw_list->AddRect(
                    ImVec2(fill_min.x + border_inset,
                           fill_min.y + border_inset),
                    ImVec2(fill_max.x - border_inset,
                           fill_max.y - border_inset),
                    IM_COL32(0xA6, 0xAC, 0xB4, 255),
                    fill_rounding, 0, border_width);
            }
            header_control_x += swatch_size + item_gap;
        }
        ImGui::SetCursorPos(ImVec2(
            header_control_x,
            0.5f * (zone_header_height - menu_button_size)));
        const float menu_text_font_scale =
            18.0f * ui_scale / ImGui::GetFont()->FontSize;
        ImGui::SetWindowFontScale(menu_text_font_scale);
        const bool zone_actions_clicked = m_imgui->button(
            "...", menu_button_size, menu_button_size);
        const ImVec2 zone_actions_button_min = ImGui::GetItemRectMin();
        const ImVec2 zone_actions_button_max = ImGui::GetItemRectMax();
        ImGui::SetWindowFontScale(header_previous_window_font_scale);
        if (zone_actions_clicked)
            ImGui::OpenPopup("zone_actions");
        bool rename_requested = false;
        const ImVec2 zone_actions_popup_size(
            118.0f * ui_scale, 103.0f * ui_scale);
        const ImVec2 zone_actions_item_size(
            110.0f * ui_scale, 29.0f * ui_scale);
        const ImGuiViewport *main_viewport = ImGui::GetMainViewport();
        const ImVec2 viewport_work_max(
            main_viewport->WorkPos.x + main_viewport->WorkSize.x,
            main_viewport->WorkPos.y + main_viewport->WorkSize.y);
        ImVec2 zone_actions_popup_pos(
            zone_actions_button_max.x - zone_actions_popup_size.x,
            zone_actions_button_max.y);
        if (zone_actions_popup_pos.y + zone_actions_popup_size.y >
            viewport_work_max.y)
            zone_actions_popup_pos.y =
                zone_actions_button_min.y - zone_actions_popup_size.y;
        zone_actions_popup_pos.x = std::max(
            main_viewport->WorkPos.x,
            std::min(
                zone_actions_popup_pos.x,
                viewport_work_max.x - zone_actions_popup_size.x));
        zone_actions_popup_pos.y = std::max(
            main_viewport->WorkPos.y,
            std::min(
                zone_actions_popup_pos.y,
                viewport_work_max.y - zone_actions_popup_size.y));
        ImGui::SetNextWindowPos(zone_actions_popup_pos, ImGuiCond_Always);
        ImGui::SetNextWindowSize(zone_actions_popup_size, ImGuiCond_Always);
        ImGui::PushStyleVar(
            ImGuiStyleVar_WindowPadding,
            ImVec2(4.0f * ui_scale, 4.0f * ui_scale));
        ImGui::PushStyleVar(
            ImGuiStyleVar_ItemSpacing,
            ImVec2(ImGui::GetStyle().ItemSpacing.x, 4.0f * ui_scale));
        ImGui::PushStyleVar(
            ImGuiStyleVar_SelectableTextAlign, ImVec2(0.5f, 0.5f));
        const ImVec4 zone_actions_popup_background = is_dark ?
            ImVec4(0x2B / 255.0f, 0x2B / 255.0f, 0x2B / 255.0f, 1.0f) :
            ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
        const ImVec4 zone_actions_popup_text = is_dark ?
            ImVec4(1.0f, 1.0f, 1.0f, 1.0f) :
            ImVec4(0x26 / 255.0f, 0x2E / 255.0f, 0x30 / 255.0f, 1.0f);
        const ImVec4 zone_actions_popup_border = is_dark ?
            ImVec4(0x6C / 255.0f, 0x6E / 255.0f, 0x71 / 255.0f, 1.0f) :
            ImVec4(0xA6 / 255.0f, 0xAC / 255.0f, 0xB4 / 255.0f, 1.0f);
        ImGui::PushStyleColor(
            ImGuiCol_PopupBg, zone_actions_popup_background);
        ImGui::PushStyleColor(ImGuiCol_Text, zone_actions_popup_text);
        ImGui::PushStyleColor(ImGuiCol_Border, zone_actions_popup_border);
        ImGui::PushStyleColor(
            ImGuiCol_HeaderHovered,
            ImVec4(
                ImGuiWrapper::COL_CREALITY.x,
                ImGuiWrapper::COL_CREALITY.y,
                ImGuiWrapper::COL_CREALITY.z, 0.5f));
        ImGui::PushStyleColor(
            ImGuiCol_HeaderActive, ImGuiWrapper::COL_CREALITY);
        if (ImGui::BeginPopup("zone_actions")) {
            m_imgui->disabled_begin(sidebar == nullptr || protected_document);
            if (ImGui::Selectable(
                    _u8L("Duplicate").c_str(), false, 0,
                    zone_actions_item_size) &&
                sidebar != nullptr) {
                const uint64_t source_stable_id = zone.stable_id;
                if (sidebar->duplicate_texture_mapping_zone(
                        source_stable_id)) {
                    const auto &live_zones =
                        bundle->texture_mapping.zones();
                    if (!live_zones.empty()) {
                        const uint64_t duplicate_stable_id =
                            live_zones.back().stable_id;
                        if (!image_path.empty()) {
                            m_project_image_paths[duplicate_stable_id] = image_path;
                            if (const auto editor_state =
                                    project_image_editor_state(source_stable_id))
                                m_project_image_editor_states[duplicate_stable_id] =
                                    *editor_state;
                            if (m_project_image_reselect_required.find(
                                    source_stable_id) !=
                                m_project_image_reselect_required.end())
                                m_project_image_reselect_required.insert(
                                    duplicate_stable_id);
                            else
                                m_project_image_reselect_required.erase(
                                    duplicate_stable_id);
                        }

                    }
                }
            }
            if (ImGui::Selectable(
                    _u8L("Delete").c_str(), false, 0,
                    zone_actions_item_size) &&
                sidebar != nullptr && sidebar->delete_texture_mapping_zone(zone.stable_id)) {
                m_project_image_paths.erase(zone.stable_id);
                m_project_image_editor_states.erase(zone.stable_id);
                m_project_image_reselect_required.erase(zone.stable_id);
                image_path.clear();
            }
            if (ImGui::Selectable(
                    _u8L("Rename").c_str(), false, 0,
                    zone_actions_item_size) &&
                sidebar != nullptr)
                rename_requested = true;
            m_imgui->disabled_end();
            ImGui::EndPopup();
        }
        ImGui::PopStyleColor(5);
        ImGui::PopStyleVar(3);
        if (rename_requested && sidebar != nullptr) {
            const wxString current_name = zone.name.empty() ?
                _L("Texture Region") : wxString::FromUTF8(zone.name);
            TextureMappingRenameDialog dialog(
                static_cast<wxWindow *>(wxGetApp().mainframe), current_name);
            if (dialog.ShowModal() == wxID_OK) {
                wxString renamed = dialog.value();
                renamed.Trim(true).Trim(false);
                const std::string new_name =
                    renamed.empty() || renamed == _L("Texture Region") ?
                        std::string() : into_u8(renamed);
                sidebar->rename_texture_mapping_zone(zone.stable_id, new_name);
            }
        }

        const std::string project_texture_label = _u8L("Project Texture");
        const std::string edit_texture_label = _u8L("Edit Texture");
        const std::string &image_button_label =
            image_path.empty() ? project_texture_label : edit_texture_label;

        const float object_label_left = 16.0f * ui_scale;
        const float field_left = 176.0f * ui_scale;
        const float field_width = 312.0f * ui_scale;
        const float object_combo_height = 36.0f * ui_scale;
        const float image_button_height = 36.0f * ui_scale;
        const float image_button_gap = 10.0f * ui_scale;
        const float previous_window_font_scale =
            ImGui::GetFontSize() / ImGui::GetFont()->FontSize;
        const float object_text_font_scale = previous_window_font_scale;
        const ImVec4 object_control_border = is_dark ?
            ImVec4(0x6C / 255.0f, 0x6E / 255.0f, 0x71 / 255.0f, 1.0f) :
            ImVec4(0xA6 / 255.0f, 0xAC / 255.0f, 0xB4 / 255.0f, 1.0f);
        const float object_row_top =
            zone_header_height + zone_separator_height +
            zone_field_vertical_gap;
        ImGui::SetWindowFontScale(object_text_font_scale);
        const float image_button_width = std::max({
            76.0f * ui_scale,
            ImGui::CalcToolPopupButtonSize(project_texture_label.c_str()).x,
            ImGui::CalcToolPopupButtonSize(edit_texture_label.c_str()).x
        });
        const float object_combo_width =
            field_width - image_button_width - image_button_gap;
        ImGui::SetCursorPos(ImVec2(
            object_label_left,
            object_row_top +
                0.5f * (object_combo_height - ImGui::GetFontSize())));
        m_imgui->text(_L("Target Object"));
        ImGui::SetWindowFontScale(previous_window_font_scale);
        ImGui::SetCursorPos(ImVec2(field_left, object_row_top));
        ImGui::PushItemWidth(object_combo_width);

        // The model assignment is authoritative, including after project load or undo.
        ModelObject *bound_object = nullptr;
        std::string selected_object_name = _u8L("Select Object");
        if (plater != nullptr && runtime_id) {
            for (ModelObject *object : plater->model().objects) {
                const TextureMappingZone *bound_zone =
                    object != nullptr ?
                        texture_mapping_object_zone(
                            *object, bundle->texture_mapping) :
                        nullptr;
                if (bound_zone != nullptr &&
                    bound_zone->stable_id == zone.stable_id) {
                    bound_object = object;
                    selected_object_name = object->name.empty() ?
                        _u8L("Unnamed Object") : object->name;
                    break;
                }
            }
        }

        const bool no_objects = plater == nullptr ||
            plater->model().objects.empty();
        m_imgui->disabled_begin(no_objects || sidebar == nullptr || protected_document || !runtime_id);
        ImGuiWrapper::push_combo_style(m_parent.get_scale());
        const float object_combo_padding_y = std::max(
            0.0f, 0.5f * (object_combo_height - ImGui::GetFontSize()));
        ImGui::PushStyleColor(ImGuiCol_Border, object_control_border);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 4.0f * ui_scale);
        ImGui::PushStyleVar(
            ImGuiStyleVar_FramePadding,
            ImVec2(ImGui::GetStyle().FramePadding.x, object_combo_padding_y));
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 0.0f);
        // Let the popup fit its contents. The previous height cap made
        // expanded plate trees show a scrollbar immediately.
        ImGui::SetNextWindowSizeConstraints(
            ImVec2(m_imgui->scaled(18.0f), 0.0f),
            ImVec2(m_imgui->scaled(28.0f), FLT_MAX));
        const bool object_combo_open = ImGui::BeginCombo(
            "##surface_pattern", selected_object_name.c_str(),
            ImGuiComboFlags_HeightLarge);
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor();
        if (object_combo_open) {
            ModelObjectPtrs &model_objects = plater->model().objects;
            PartPlateList &plate_list = plater->get_partplate_list();
            std::unordered_set<ModelObject *> objects_on_plates;
            std::optional<ObjectID> bind_request;
            if (ImGui::IsWindowAppearing()) {
                m_mapped_object_candidate_zone_id = zone.stable_id;
                m_mapped_object_candidate_index = -1;
            }
            const ImVec4 candidate_background =
                ImGui::GetStyleColorVec4(ImGuiCol_HeaderHovered);
            auto selectable_with_candidate_highlight =
                [&candidate_background](const char *label, bool selected,
                                        bool candidate, ImGuiSelectableFlags flags) {
                    ImGui::PushStyleColor(ImGuiCol_HeaderActive, candidate_background);
                    if (candidate)
                        ImGui::PushStyleColor(ImGuiCol_Header, candidate_background);
                    const bool clicked = ImGui::Selectable(
                        label, selected || candidate, flags);
                    ImGui::PopStyleColor(candidate ? 2 : 1);
                    return clicked;
                };
            if (selectable_with_candidate_highlight(
                    _u8L("Select Object").c_str(), bound_object == nullptr, false, 0)) {
                m_mapped_object_candidate_zone_id = zone.stable_id;
                m_mapped_object_candidate_index = -1;
                if (sidebar->bind_texture_mapping_object(zone.stable_id, std::nullopt))
                    bound_object = nullptr;
            }

            auto render_object_item = [&](ModelObject *object,
                                          int plate_index) {
                if (object == nullptr || std::none_of(object->volumes.begin(), object->volumes.end(),
                        [](const ModelVolume *volume) { return volume != nullptr && volume->is_model_part(); }))
                    return;
                const TextureMappingZone *assigned_zone =
                    texture_mapping_object_zone(
                        *object, bundle->texture_mapping);
                if (assigned_zone != nullptr &&
                    assigned_zone->stable_id != zone.stable_id)
                    return;
                const auto object_it = std::find(
                    model_objects.begin(), model_objects.end(), object);
                if (object_it == model_objects.end())
                    return;
                const int object_index = static_cast<int>(
                    std::distance(model_objects.begin(), object_it));
                const bool bound = object == bound_object;
                const bool candidate = !bound &&
                    m_mapped_object_candidate_zone_id == zone.stable_id &&
                    m_mapped_object_candidate_index == object_index;
                const std::string object_name = object->name.empty() ?
                    _u8L("Unnamed Object") : object->name;

                ImGui::PushID(static_cast<const void *>(object));
                const bool clicked = selectable_with_candidate_highlight(
                    object_name.c_str(), bound, candidate,
                    ImGuiSelectableFlags_DontClosePopups);
                if (clicked && candidate) {
                    m_mapped_object_candidate_zone_id = zone.stable_id;
                    m_mapped_object_candidate_index = object_index;
                    bind_request = object->id();
                } else if (clicked) {
                    if (!bound)
                        wxGetApp().track_usage_event("click_texture_select_object");
                    m_mapped_object_candidate_zone_id = zone.stable_id;
                    m_mapped_object_candidate_index = object_index;
                    if (plate_index >= 0 &&
                        plate_list.get_curr_plate_index() != plate_index)
                        plater->select_plate(plate_index);
                    std::vector<int> object_indices {object_index};
                    m_parent.select_object_from_idx(object_indices);
                }
                ImGui::PopID();
            };

            for (int plate_index = 0;
                 plate_index < plate_list.get_plate_count();
                 ++plate_index) {
                PartPlate *plate = plate_list.get_plate(plate_index);
                if (plate == nullptr)
                    continue;
                ModelObjectPtrs plate_objects =
                    plate->get_objects_on_this_plate();
                for (ModelObject *object : plate_objects)
                    objects_on_plates.insert(object);

                std::string plate_name =
                    _u8L("Plate") + " " + std::to_string(plate_index + 1);
                if (!plate->get_plate_name().empty())
                    plate_name += " (" + plate->get_plate_name() + ")";
                plate_name += "##texture_mapping_plate_" +
                    std::to_string(plate_index);
                if (ImGui::TreeNodeEx(
                        plate_name.c_str(),
                        ImGuiTreeNodeFlags_DefaultOpen |
                            ImGuiTreeNodeFlags_OpenOnArrow |
                            ImGuiTreeNodeFlags_SpanAvailWidth)) {
                    for (ModelObject *object : plate_objects)
                        render_object_item(object, plate_index);
                    ImGui::TreePop();
                }
            }

            std::vector<ModelObject *> outside_objects;
            for (ModelObject *object : model_objects) {
                if (object != nullptr &&
                    objects_on_plates.find(object) == objects_on_plates.end())
                    outside_objects.emplace_back(object);
            }
            const std::string outside_label =
                _u8L("Outside") + "##texture_mapping_outside";
            if (!outside_objects.empty() &&
                ImGui::TreeNodeEx(
                    outside_label.c_str(),
                    ImGuiTreeNodeFlags_DefaultOpen |
                        ImGuiTreeNodeFlags_OpenOnArrow |
                        ImGuiTreeNodeFlags_SpanAvailWidth)) {
                for (ModelObject *object : outside_objects)
                    render_object_item(object, -1);
                ImGui::TreePop();
            }
            if (bind_request) {
                ImGui::CloseCurrentPopup();
                if (sidebar != nullptr &&
                    sidebar->bind_texture_mapping_object(zone.stable_id, bind_request)) {
                    wxGetApp().track_usage_event("click_texture_confirm_object");
                    m_mapped_object_candidate_index = -1;
                    bound_object = nullptr;
                    for (ModelObject *object : model_objects) {
                        if (object != nullptr && object->id() == *bind_request) {
                            bound_object = object;
                            break;
                        }
                    }
                    if (bound_object != nullptr && !image_path.empty() &&
                        !image_reselection_required)
                        sidebar->project_texture_mapping_image_direct(
                            zone.stable_id, image_path);
                }
            }

            ImGui::EndCombo();
        }
        ImGuiWrapper::pop_combo_style();
        m_imgui->disabled_end();
        ImGui::PopItemWidth();
        ImGui::SameLine(0.0f, image_button_gap);
        m_imgui->disabled_begin(
            sidebar == nullptr || !zone.ready_for_assignment());
        ImGui::PushStyleColor(ImGuiCol_Border, object_control_border);
        ImGui::SetWindowFontScale(object_text_font_scale);
        const bool image_button_clicked = ImGui::Button(
            image_button_label.c_str(), ImVec2(image_button_width, image_button_height));
        ImGui::SetWindowFontScale(previous_window_font_scale);
        ImGui::PopStyleColor();
        m_imgui->disabled_end();
        const std::optional<ObjectID> bound_object_id = bound_object != nullptr ?
            std::optional<ObjectID>(bound_object->id()) : std::nullopt;
        const bool has_selected_object = bound_object_id.has_value();
        if (image_button_clicked && sidebar != nullptr) {
            if (!image_path.empty())
                wxGetApp().track_usage_event("click_texture_edit_image");
            bool image_ready = !image_path.empty() &&
                !image_reselection_required;
            if (!has_selected_object || !image_ready) {
                wxFileDialog image_dialog(
                    sidebar, _L("Load projection image"), wxEmptyString,
                    wxEmptyString,
                    _L("PNG/JPEG images (*.png;*.jpg;*.jpeg)|*.png;*.jpg;*.jpeg"),
                    wxFD_OPEN | wxFD_FILE_MUST_EXIST);
                if (image_dialog.ShowModal() == wxID_OK) {
                    wxImage image(image_dialog.GetPath(), wxBITMAP_TYPE_ANY);
                    if (!image.IsOk() || image.GetWidth() <= 0 ||
                        image.GetHeight() <= 0) {
                        ErrorDialog dialog(
                            static_cast<wxWindow *>(wxGetApp().mainframe),
                            _L("Unable to decode the selected image."), false);
                        dialog.ShowModal();
                    } else {
                        image_path = image_dialog.GetPath();
                        m_project_image_paths[zone.stable_id] = image_path;
                        m_project_image_reselect_required.erase(
                            zone.stable_id);
                        m_project_image_editor_states.erase(zone.stable_id);
                        image_ready = true;
                    }
                }
            }

            if (image_ready && has_selected_object) {
                const ObjectID selected_id = *bound_object_id;
                ModelObjectPtrs &objects = plater->model().objects;
                const auto selected = std::find_if(
                    objects.begin(), objects.end(),
                    [selected_id](const ModelObject *object) {
                        return object != nullptr &&
                               object->id() == selected_id;
                    });
                if (selected != objects.end()) {
                    const int object_index = static_cast<int>(
                        std::distance(objects.begin(), selected));
                    std::vector<int> object_indices {object_index};
                    m_parent.select_object_from_idx(object_indices);
                    sidebar->project_texture_mapping_image_direct(
                        zone.stable_id, image_path);
                }
            }
        }

        const float print_mode_combo_height = 36.0f * ui_scale;
        const float print_mode_row_top =
            object_row_top + object_combo_height + zone_field_vertical_gap;
        ImGui::SetWindowFontScale(object_text_font_scale);
        ImGui::SetCursorPos(ImVec2(
            object_label_left,
            print_mode_row_top +
                0.5f * (print_mode_combo_height - ImGui::GetFontSize())));
        m_imgui->text(_L("Print Mode"));
        ImGui::SetWindowFontScale(previous_window_font_scale);
        ImGui::SetCursorPos(ImVec2(field_left, print_mode_row_top));
        ImGui::PushItemWidth(field_width);
        const bool perimeter_path_v2 =
            zone.sidewall_options.modulation_mode ==
            TextureMappingModulationMode::PerimeterPathV2;
        const std::string print_mode_label = perimeter_path_v2 ?
            _u8L("Perimeter path modulation v2") :
            _u8L("Line width modulation");
        m_imgui->disabled_begin(sidebar == nullptr || protected_document);
        ImGuiWrapper::push_combo_style(m_parent.get_scale());
        ImGui::SetWindowFontScale(object_text_font_scale);
        const float print_mode_padding_y = std::max(
            0.0f, 0.5f * (print_mode_combo_height - ImGui::GetFontSize()));
        ImGui::PushStyleColor(ImGuiCol_Border, object_control_border);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 4.0f * ui_scale);
        ImGui::PushStyleVar(
            ImGuiStyleVar_FramePadding,
            ImVec2(ImGui::GetStyle().FramePadding.x, print_mode_padding_y));
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 0.0f);
        // Use an unconstrained content height so this popup does not reuse
        // the target-object popup's scrollbar state.
        ImGui::SetNextWindowSizeConstraints(
            ImVec2(field_width, 0.0f), ImVec2(field_width, FLT_MAX));
        const bool print_mode_combo_open =
            ImGui::BeginCombo("##print_mode", print_mode_label.c_str());
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor();
        if (print_mode_combo_open) {
            const bool line_width_selected = !perimeter_path_v2;
            if (ImGui::Selectable(
                    _u8L("Line width modulation").c_str(),
                    line_width_selected) && sidebar != nullptr) {
                sidebar->set_texture_mapping_zone_modulation_mode(
                    zone.stable_id, TextureMappingModulationMode::LineWidth);
            }
            if (line_width_selected)
                ImGui::SetItemDefaultFocus();

            if (ImGui::Selectable(
                    _u8L("Perimeter path modulation v2").c_str(),
                    perimeter_path_v2) && sidebar != nullptr) {
                sidebar->set_texture_mapping_zone_modulation_mode(
                    zone.stable_id,
                    TextureMappingModulationMode::PerimeterPathV2);
            }
            if (perimeter_path_v2)
                ImGui::SetItemDefaultFocus();
            ImGui::EndCombo();
        }
        ImGui::SetWindowFontScale(previous_window_font_scale);
        ImGuiWrapper::pop_combo_style();
        m_imgui->disabled_end();
        ImGui::PopItemWidth();

        const float filament_label_left = 16.0f * ui_scale;
        const float filament_grid_left = 176.0f * ui_scale;
        const float filament_grid_width = 312.0f * ui_scale;
        // Keep the same metrics as the filament buttons in the painting gizmo.
        const ImVec2 filament_max_label_size =
            ImGui::CalcTextSize("99", nullptr, true);
        const float filament_swatch_width =
            filament_max_label_size.x + m_imgui->scaled(0.5f);
        const float filament_item_width =
            m_imgui->calc_button_size("").x + m_imgui->scaled(1.5f);
#ifdef __APPLE__
        const float filament_selected_border_extent = 3.0f;
#else
        const float filament_selected_border_extent = 2.0f;
#endif
        const float filament_list_height =
            float(visible_filament_rows) * filament_swatch_height +
            float(visible_filament_rows - 1) * style.ItemSpacing.y;
        const float filament_content_height =
            float(filament_rows) * filament_swatch_height +
            float(filament_rows - 1) * style.ItemSpacing.y;
        const float filament_row_top =
            print_mode_row_top + print_mode_combo_height +
            zone_field_vertical_gap;
        ImGui::SetWindowFontScale(object_text_font_scale);
        ImGui::SetCursorPos(ImVec2(
            filament_label_left,
            filament_row_top +
                0.5f * (filament_swatch_height - ImGui::GetFontSize())));
        m_imgui->text(_L("Filaments"));
        ImGui::SetWindowFontScale(previous_window_font_scale);
        ImGui::SetCursorPos(ImVec2(
            filament_grid_left - filament_selected_border_extent,
            filament_row_top - filament_selected_border_extent));

        ImGui::PushStyleColor(
            ImGuiCol_ScrollbarBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        ImGui::PushStyleColor(
            ImGuiCol_ScrollbarGrab, mapping_scrollbar_grab);
        ImGui::PushStyleColor(
            ImGuiCol_ScrollbarGrabHovered,
            mapping_scrollbar_grab_hovered);
        ImGui::PushStyleColor(
            ImGuiCol_ScrollbarGrabActive, mapping_scrollbar_grab_active);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::BeginChild(
            "##texture_mapping_filaments",
            ImVec2(
                filament_grid_width +
                    2.0f * filament_selected_border_extent,
                filament_list_height +
                    2.0f * filament_selected_border_extent),
            false,
            scroll_filaments ? ImGuiWindowFlags_AlwaysVerticalScrollbar :
                ImGuiWindowFlags_NoScrollbar |
                    ImGuiWindowFlags_NoScrollWithMouse);
        ImDrawList *filament_draw_list = ImGui::GetWindowDrawList();
        for (size_t physical_index = 0;
             physical_index < id_context.num_physical; ++physical_index) {
            const unsigned int component_id =
                static_cast<unsigned int>(physical_index + 1);
            const size_t row = physical_index / filament_columns;
            const size_t column = physical_index % filament_columns;
            ImGui::SetCursorPos(ImVec2(
                filament_selected_border_extent +
                    float(column) * filament_item_width,
                filament_selected_border_extent +
                    float(row) * filament_row_step));

            const bool selected = std::find(
                zone.component_ids.begin(), zone.component_ids.end(),
                component_id) != zone.component_ids.end();
            const ImVec4 filament_color = texture_mapping_filament_color(
                physical_colors, component_id);
            const std::string color_label =
                "##filament_color_" + std::to_string(component_id);
            ImGuiColorEditFlags color_flags =
                ImGuiColorEditFlags_NoAlpha |
                ImGuiColorEditFlags_NoInputs |
                ImGuiColorEditFlags_NoLabel |
                ImGuiColorEditFlags_NoPicker |
                ImGuiColorEditFlags_NoTooltip;
            if (!selected)
                color_flags |= ImGuiColorEditFlags_NoBorder;

            m_imgui->disabled_begin(sidebar == nullptr || protected_document);
            ImGui::PushStyleColor(
                ImGuiCol_FrameBg, ImGuiWrapper::COL_CREALITY);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
#ifdef __APPLE__
            const float filament_swatch_rounding = 3.0f;
#else
            const float filament_swatch_rounding = 2.0f;
#endif
            ImGui::PushStyleVar(
                ImGuiStyleVar_FrameRounding, filament_swatch_rounding);
            const ImVec2 swatch_min = ImGui::GetCursorScreenPos();
            const bool clicked = ImGui::ColorButton(
                color_label.c_str(), filament_color, color_flags,
                ImVec2(filament_swatch_width, 0.0f));
            const ImVec2 swatch_max = ImGui::GetItemRectMax();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor();

            const bool is_white_filament = filament_color.x >= 0.999f &&
                filament_color.y >= 0.999f && filament_color.z >= 0.999f;
            if (!is_dark && is_white_filament) {
                const float border_width = std::max(1.0f, ui_scale);
                const float border_inset = 2.5f;
                const float fill_rounding = std::min(
                    filament_swatch_rounding,
                    0.5f * std::min(filament_swatch_width,
                                    filament_swatch_height) / 2.99f);
                filament_draw_list->AddRect(
                    ImVec2(swatch_min.x + border_inset,
                           swatch_min.y + border_inset),
                    ImVec2(swatch_max.x - border_inset,
                           swatch_max.y - border_inset),
                    IM_COL32(0xA6, 0xAC, 0xB4, 255),
                    fill_rounding, 0, border_width);
            }

            const std::string number = std::to_string(component_id);
            const ImVec2 number_size = ImGui::CalcTextSize(number.c_str());
            const float luminance = 0.299f * filament_color.x +
                0.587f * filament_color.y + 0.114f * filament_color.z;
            const ImVec4 number_color = luminance * 255.0f < 80.0f ?
                ImVec4(1.0f, 1.0f, 1.0f, 1.0f) :
                ImVec4(0.0f, 0.0f, 0.0f, 1.0f);
            filament_draw_list->AddText(
                ImVec2(
                    swatch_min.x +
                        0.5f * (filament_swatch_width - number_size.x),
                    swatch_min.y +
                        0.5f * (filament_swatch_height - number_size.y)),
                ImGui::GetColorU32(number_color), number.c_str());
            m_imgui->disabled_end();

            if (clicked && sidebar != nullptr) {
                std::vector<unsigned int> components = zone.component_ids;
                const auto found = std::find(
                    components.begin(), components.end(), component_id);
                if (found == components.end())
                    components.emplace_back(component_id);
                else
                    components.erase(found);
                sidebar->set_texture_mapping_zone_components(
                    zone.stable_id, components);
            }
        }
        ImGui::SetCursorPos(ImVec2(
            0.0f,
            filament_selected_border_extent + filament_content_height));
        ImGui::Dummy(ImVec2(1.0f, filament_selected_border_extent));
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(4);

        const float preview_checkbox_size = 12.0f * ui_scale;
        const float preview_checkbox_bottom = 16.0f * ui_scale;
        const float preview_checkbox_font_scale =
            12.0f * ui_scale / ImGui::GetFont()->FontSize;
        const float preview_label_font_size =
            previous_window_font_scale * ImGui::GetFont()->FontSize;
        const float preview_row_height =
            std::max(preview_checkbox_size, preview_label_font_size);
        const float preview_row_top =
            ImGui::GetWindowHeight() - preview_checkbox_bottom -
            preview_row_height;
        ImGui::SetCursorPos(ImVec2(
            16.0f * ui_scale,
            preview_row_top +
                0.5f * (preview_row_height - preview_checkbox_size)));
        ImGui::SetWindowFontScale(preview_checkbox_font_scale);
        const ImVec4 preview_checkbox_border(
            0x87 / 255.0f, 0x8E / 255.0f, 0x9A / 255.0f, 1.0f);
        ImGui::PushStyleColor(ImGuiCol_Border, preview_checkbox_border);
        ImGui::PushStyleColor(
            ImGuiCol_CheckMark,
            is_dark ? ImVec4(1.0f, 1.0f, 1.0f, 1.0f) :
                      preview_checkbox_border);
        ImGui::PushStyleVar(
            ImGuiStyleVar_FramePadding,
            ImVec2(
                0.0f,
                std::max(
                    0.0f,
                    0.5f *
                        (preview_checkbox_size - ImGui::GetFontSize()))));
        ImGui::PushStyleVar(
            ImGuiStyleVar_FrameBorderSize, std::max(1.0f, ui_scale));
        bool preview_result_colors = bundle->texture_mapping_global_settings
                                         .preview_simulate_colors_for(
                                             zone.stable_id);
        bool preview_result_colors_changed = ImGui::Checkbox(
            "##preview_result_colors", &preview_result_colors);
        ImGui::SetWindowFontScale(previous_window_font_scale);
        ImGui::SameLine(0.0f, 4.0f * ui_scale);
        ImGui::SetCursorPosY(
            preview_row_top +
            0.5f * (preview_row_height - ImGui::GetFontSize()));
        m_imgui->text(_L("Preview Result Colors"));
        if (ImGui::IsItemClicked()) {
            preview_result_colors = !preview_result_colors;
            preview_result_colors_changed = true;
        }
        if (preview_result_colors_changed && sidebar != nullptr) {
            sidebar->set_texture_mapping_preview_result_colors(
                zone.stable_id, preview_result_colors);
        }
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(2);

        for (const std::string &diagnostic : zone.definition_diagnostics)
            m_imgui->warning_text(wxString::FromUTF8(diagnostic));

        ImGui::EndChild();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(2);
        ImGui::PopID();
    }

    if (scroll_zone_list) {
        ImGui::EndChild();
        ImGui::PopStyleColor(4);
        ImGui::PopStyleVar(2);
    }

    GizmoImguiEnd();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGuiWrapper::pop_toolbar_style();
}

std::string GLGizmoTextureMapping::on_get_name() const
{
    return _u8L("Texture Mapping");
}

bool GLGizmoTextureMapping::on_is_activable() const
{
    const Plater *plater = wxGetApp().plater();
    return plater != nullptr && !plater->model().objects.empty();
}

} // namespace GUI
} // namespace Slic3r
