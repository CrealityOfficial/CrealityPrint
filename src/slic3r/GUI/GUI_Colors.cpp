#include "GUI_Colors.hpp"
#include "imgui/imgui.h"
#include <algorithm>
#include <cmath>


namespace Slic3r{


namespace GUI {
namespace {
wxColour composite_light_color(const wxColour& foreground, const wxColour& background)
{
    const int alpha = foreground.Alpha();
    const auto channel = [alpha](int top, int bottom) {
        return (top * alpha + bottom * (255 - alpha) + 127) / 255;
    };
    return wxColour(channel(foreground.Red(), background.Red()),
                    channel(foreground.Green(), background.Green()),
                    channel(foreground.Blue(), background.Blue()));
}
} // namespace

LightTheme::Shadow LightTheme::shadow(ShadowRole)
{
    // Module panels and G-code preview share the same shadow specification.
    return {ImVec2(0.0f, 0.0f), 4.0f, 0.0f, ImVec4(0.0f, 0.0f, 0.0f, 0.25f)};
}

void LightTheme::draw_shadow(ImDrawList* draw_list, const ImVec2& min, const ImVec2& max,
                             float rounding, float scale, ShadowRole role)
{
    if (!draw_list || scale <= 0.0f)
        return;
    const Shadow spec = shadow(role);
    const float blur = spec.blur_dip * scale;
    const float sigma = std::max(0.5f, blur * 0.5f);
    const int rings = std::max(1, static_cast<int>(std::ceil(blur)));
    // Approximate the Gaussian falloff with one-pixel rounded rings. Drawing
    // only outside the border avoids darkening the translucent panel itself.
    for (int i = rings; i > 0; --i) {
        const float distance = static_cast<float>(i) - 0.5f;
        ImVec4 color = spec.color;
        color.w *= 0.5f * std::erfc(distance / (1.41421356f * sigma));
        const float spread = spec.spread_dip * scale + distance;
        const ImVec2 offset(spec.offset_dip.x * scale, spec.offset_dip.y * scale);
        draw_list->AddRect(ImVec2(min.x + offset.x - spread, min.y + offset.y - spread),
                           ImVec2(max.x + offset.x + spread, max.y + offset.y + spread),
                           ImGui::ColorConvertFloat4ToU32(color), rounding + spread, 0, 1.0f);
    }
}

wxColour LightTheme::color(Role role)
{
    switch (role) {
    case Role::WindowBackground: return wxColour("#EFF0F6");
    case Role::ProcessToolbarBackground: return wxColour("#F4F5F6");
    case Role::NavigationBackground: return wxColour("#F7F8FA");
    case Role::SidebarBackground: return wxColour("#EFF0F6");
    case Role::CanvasBackground: return wxColour("#E1E4E9");
    case Role::PanelBackground: return wxColour("#FFFFFF");
    case Role::InputBackground: return wxColour("#F7F8FA");
    case Role::Border: return wxColour("#D0D4DE");
    case Role::BorderSubtle: return wxColour("#E1E4E9");
    case Role::TextPrimary: return wxColour("#30373D");
    case Role::ProcessToolbarIcon:
    case Role::TextSecondary: return wxColour("#4E5969");
    case Role::TextDisabled: return wxColour("#A6ACB4");
    case Role::Brand: return wxColour("#1FCA63");
    case Role::ToolRailBackground: return wxColour("#C3C7CD");
    case Role::ToolbarBackground:
    case Role::PopupBackground: return wxColour(255, 255, 255, 179); // White, 70%.
    case Role::ContentBackground: return wxColour(255, 255, 255, 153); // White, 60%.
    case Role::HoverBackground:
        return composite_light_color(wxColour(31, 202, 99, 20), color(Role::NavigationBackground));
    case Role::NavigationSelectedBackground:
        return composite_light_color(wxColour(31, 202, 99, 38), color(Role::NavigationBackground));
    case Role::MenuSelectedBackground: return color(Role::NavigationBackground);
    case Role::SegmentBackground: return wxColour(208, 212, 222, 179); // #D0D4DE, 70%.
    case Role::SegmentSelectedBackground: return color(Role::PanelBackground);
    }
    wxFAIL_MSG("Unknown light-theme color role");
    return color(Role::PanelBackground);
}

wxColour LightTheme::opaque(Role foreground, Role background)
{
    return composite_light_color(color(foreground), color(background));
}

ImVec4 LightTheme::imgui(Role role)
{
    const wxColour value = color(role);
    return ImVec4(value.Red() / 255.0f, value.Green() / 255.0f,
                  value.Blue() / 255.0f, value.Alpha() / 255.0f);
}
} // namespace GUI

ImVec4 RenderColor::colors[RenderCol_Count] = { };

const char* GetRenderColName(RenderCol idx)
{
    switch (idx)
    {
    case RenderCol_3D_Background: return "3D Background";
    case RenderCol_Plate_Unselected: return "Plate Unselected";
    case RenderCol_Plate_Selected: return "Plate Selected";
    case RenderCol_Plate_Default: return "Plate Default";
    case RenderCol_Plate_Line_Top: return "Plate Line Top";
    case RenderCol_Plate_Line_Bottom: return "Plate Line Bottom";
    case RenderCol_Model_Disable: return "Model Disable";
    case RenderCol_Model_Unprintable: return "Model Unprintable";
    case RenderCol_Model_Neutral: return "Model Neutral";
    case RenderCol_Part: return "Part";
    case RenderCol_Modifier: return "Modifier";
    case RenderCol_Negtive_Volume: return "Negtive Volume";
    case RenderCol_Support_Enforcer: return "Support Enforcer";
    case RenderCol_Support_Blocker: return "Support Blocker";
    case RenderCol_Axis_X: return "Axis X";
    case RenderCol_Axis_Y: return "Axis Y";
    case RenderCol_Axis_Z: return "Axis Z";
    case RenderCol_Grabber_X: return "Grabber X";
    case RenderCol_Grabber_Y: return "Grabber Y";
    case RenderCol_Grabber_Z: return "Grabber Z";
    case RenderCol_Flatten_Plane: return "Flatten Plane";
    case RenderCol_Flatten_Plane_Hover: return "Flatten Plane Hover";
    }
    return "Unknown";
}

}
