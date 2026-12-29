#ifndef slic3r_GUI_Colors_hpp_
#define slic3r_GUI_Colors_hpp_

#include "imgui/imgui.h"
#include "libslic3r/Color.hpp"
#include <array>
#include <wx/colour.h>

enum RenderCol_ {
    RenderCol_3D_Background = 0,
    RenderCol_Plate_Unselected,
    RenderCol_Plate_Selected,
    RenderCol_Plate_Default,
    RenderCol_Plate_Line_Top,
    RenderCol_Plate_Line_Bottom,
    RenderCol_Model_Disable,
    RenderCol_Model_Unprintable,
    RenderCol_Model_Neutral,
    RenderCol_Part,
    RenderCol_Modifier,
    RenderCol_Negtive_Volume,
    RenderCol_Support_Enforcer,
    RenderCol_Support_Blocker,
    RenderCol_Axis_X,
    RenderCol_Axis_Y,
    RenderCol_Axis_Z,
    RenderCol_Grabber_X,
    RenderCol_Grabber_Y,
    RenderCol_Grabber_Z,
    RenderCol_Flatten_Plane,
    RenderCol_Flatten_Plane_Hover,
    RenderCol_Count,
};

typedef int RenderCol;

namespace Slic3r {

class RenderColor {
public:
    static ImVec4      colors[RenderCol_Count];
};
const char* GetRenderColName(RenderCol idx);

namespace GUI {
// Semantic light-theme palette. Preserve dark-theme mappings in StateColor.
// Web clients use the matching roles in shared/src/theme/light.js.
struct LightTheme {
    enum class Role {
        WindowBackground, NavigationBackground, SidebarBackground, CanvasBackground,
        PanelBackground, InputBackground, Border, BorderSubtle,
        TextPrimary, TextSecondary, TextDisabled, Brand, ToolRailBackground, ProcessToolbarBackground, ProcessToolbarIcon,
        ToolbarBackground, PopupBackground, ContentBackground,
        HoverBackground, NavigationSelectedBackground, MenuSelectedBackground,
        SegmentBackground, SegmentSelectedBackground
    };

    enum class ShadowRole { Popup, GCodePreview };
    struct Shadow {
        ImVec2 offset_dip;
        float blur_dip;
        float spread_dip;
        ImVec4 color;
    };
    static Shadow shadow(ShadowRole role = ShadowRole::Popup);
    static void draw_shadow(ImDrawList* draw_list, const ImVec2& min, const ImVec2& max,
                            float rounding, float scale, ShadowRole role = ShadowRole::Popup);

    static wxColour color(Role role);
    // Native child windows do not reliably blend alpha. Resolve overlays once
    // against the actual underlying surface instead of assigning an RGBA brush.
    static wxColour opaque(Role foreground, Role background);
    static ImVec4 imgui(Role role);
};
} // namespace GUI


}

#endif
