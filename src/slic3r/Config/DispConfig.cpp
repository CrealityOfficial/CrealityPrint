#include "DispConfig.h"
#include "../GUI/GLTexture.hpp"
#include "../GUI/GUI_App.hpp"
#include "../GUI/ImGuiWrapper.hpp"
#include "../GUI/GUI_Colors.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/common_header/common_header.h"
namespace Slic3r {

namespace GUI {

static bool s_isDark = true;
struct TextureEntry {
    GLTexture* texture = nullptr;
    unsigned int svg_height_px = 0;
};
static TextureEntry s_texture[DispConfig::e_tt_count][4];
static GLTexture* s_texture_scale[DispConfig::e_tt_count][2] = {nullptr};

static int Loc_roundStyle(float rd)
{
    if (rd < 0)
        return 0;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, rd);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, rd);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, rd);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, rd);
    return 4;
}

static int Loc_borderStyle(float bd)
{
    if (bd < 0)
        return 0;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, bd);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, bd);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, bd);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, bd);
    return 4;
}

static int Loc_padingStyle(ImVec2 bd)
{
    if (bd.x < 0 || bd.y < 0)
        return 0;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, bd);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0,0));
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, bd);
    return 3;
}

static int Loc_spaceStyle(ImVec2 bd)
{
    if (bd.x < 0 || bd.y < 0)
        return 0;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowTitleAlign, bd);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, bd);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing, bd);
    ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, bd);
    return 4;
}

static int Loc_bgStyle(float alpha) {
    ImVec4 bgc = { 0,0,0,alpha };
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(.0f, .0f, .0f, 0.f));
    ImGui::PushStyleColor(ImGuiCol_Separator, ImVec4(1.0f, 1.0f, 1.0f, 0.6f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 1.0f, 1.0f, 0.6f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, bgc);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, bgc);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, bgc);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, bgc);
    return 7;
}

static void Loc_pushBoldStyle(float scale) {
    ImGuiWrapper& imgui = *wxGetApp().imgui();
    if (scale>1)imgui.push_bold_font();
    ImGui::SetWindowFontScale(scale);
}

static void Loc_popBoldStyle(float scale) {
    ImGuiWrapper& imgui = *wxGetApp().imgui();
    ImGui::SetWindowFontScale(1);
    if (scale > 1)imgui.pop_bold_font();
}

void DispConfig::setDarkMode(bool dark) 
{ 
    if (s_isDark!=dark)
    {
        for (auto &txu:s_texture)
        {
            for (auto &entry:txu)
            {
                delete entry.texture;
                entry = {};
            }
        }
        for (auto& txu : s_texture_scale) {
            for (auto& tx : txu) {
                if (tx)
                    delete tx;
                tx = nullptr;
            }
        }
    }
    s_isDark = dark;
    Slic3r::CxBuildInfo::setDarkMode(dark);
}

void* DispConfig::getTextureId(TextureType tt, bool hover, bool sel) {
    auto tex = getTexture(tt,hover,sel);
    if (tex)
    {
        return (void*)tex->get_id();
    }
    return nullptr;
}

GLTexture* DispConfig::getTexture(TextureType tt, bool hover, bool sel, int half_top, unsigned int svg_height_px) {
    auto& entry = s_texture[tt][(sel ? 1 : 0) + (hover ? 2 : 0)];
    auto& tex = half_top == -1 ? entry.texture : s_texture_scale[tt][half_top];
    // tuple0:base name
    // tuple1:needDarkLight
    // tuple2:needHover
    // tuple3:needSel
    static std::map<TextureType, std::tuple<std::string,bool,bool,bool>> s_names = {
            {e_tt_home,{"home.svg",true,true,false}},
            {e_tt_collapse,{"collapse_bk.svg",true,false,false}},
            {e_tt_collapse_item,{"collapse.svg",true,true,true}},
            {e_tt_bed_custom,{"custom.png",false,false,false}},
            {e_tt_bed_texture,{"texture",false,false,false}},
            {e_tt_bed_smooth,{ "smooth", false, false, false }},
            {e_tt_layer,{"layer.svg",false,true,false}},
            {e_tt_edit,{"edit.png",true,true,true}},
            {e_tt_close,{"close.png",true,true,true}},
            {e_tt_layout,{"autolayout.png",true,true,true}},
            {e_tt_pickbot,{"pickbottom.png",true,true,true}},
            {e_tt_unlock,{"unlock.png",true,true,true}},
            {e_tt_setting,{"setting.png",true,true,true}},
            {e_tt_setting_dirty, {"setting_dirty.png", true, true, true}},
            {e_tt_lock,{"lock.png",true,true,true}},
            {e_tt_cancle,{"cancel.svg",true,false,false}},
            {e_tt_error,{"error_message.svg",false,false,false}},
            {e_tt_warning,{"warning_message.svg",false,false,false}},
            {e_tt_ask_ai_error,{"ask_ai_error.svg",false,false,false}},
            {e_tt_ask_ai_warning,{"ask_ai_warning.svg",false,false,false}},
            {e_tt_normal,{"normal_message.svg",false,false,false}},
            {e_tt_gcode_play, {"gcode_preview_play.svg", false, false, false}},
            {e_tt_gcode_pause, {"gcode_preview_pause.svg", false, false, false}},
            {e_tt_rounding_transparent, {"rounding_transparent.svg", false, false, false}},
            {e_tt_retangle_transparent, {"retangle_transparent.svg", false, false, false}},
            {e_tt_block_notification_close, {"block_notification_close.svg", false, false, false}},
            {e_tt_block_notification_close_hover, {"block_notification_close_hover.svg", false, false, false}},
            {e_tt_normal_tip_block_notification_close, {"block_notification_close.svg", true, false, false}},
            {e_tt_normal_tip_block_notification_close_hover, {"block_notification_close_hover.svg", true, false, false}}
        };
        std::string path = resources_dir() + "/images/";
        const auto &[name,needDark,needHover,needSel] = s_names[tt];
        const bool is_bed_texture = (tt == e_tt_bed_texture || tt == e_tt_bed_smooth);
        std::string base_name     = name;
        if (is_bed_texture) {
            bool uses_f022_bed = false;
            if (auto* bundle = wxGetApp().preset_bundle; bundle != nullptr) {
                const std::string model_name = bundle->printers.get_selected_preset().config.opt_string("printer_model");
                uses_f022_bed = bundle->get_current_vendor_type() == VendorType::Creality &&
                                (model_name == "SPARKX i7" || model_name == "SPARKX i8");
            }
            if (uses_f022_bed)
                base_name += "_F022";
            if (!s_isDark)
                base_name += "_light";
            base_name += uses_f022_bed ? ".png" : ".svg";
        }

        if (needDark)
            path += (s_isDark && tt != e_tt_home) ? "dark/" : "light/";
        if (needSel)
            path += sel ? "select_" : "unselect_";
        if (needHover)
            path += hover ? "hover_" : "none_";

        path += base_name;

    if (tex == nullptr || tex->get_source() != path || (half_top == -1 && entry.svg_height_px != svg_height_px)) {
        if (tex != nullptr) {
            delete tex;
            tex = nullptr;
        }
        tex = new GLTexture();
        if (half_top != -1)
            tex->load_from_file_half(path, half_top);
        else {
            entry.svg_height_px = svg_height_px;
            if (svg_height_px != 0)
                tex->load_from_svg_file(path, false, false, false, 0, svg_height_px);
            else
                tex->load_from_png_svg_file(path);
        }
    }
    return tex;
}

bool DispConfig::checkBox(const std::string& name, bool check, ButtonConfig cfg) {
    ImGui::PushStyleVar(ImGuiStyleVar_ToolPopupDark, s_isDark ? 1.f : 0.f);
    Loc_pushBoldStyle(cfg.boldScale);
    ImGui::BBLCheckbox(name.c_str(), &check);
    Loc_popBoldStyle(cfg.boldScale);
    ImGui::PopStyleVar();
    return check;
}

bool DispConfig::normalButton(const std::string& name, ButtonConfig cfg,int en) {
    auto bg = getColor(en == 2 ? cfg.fg : cfg.bg);
    auto fg = getColor(en == 1 ? cfg.bg : cfg.fg);

    ImGui::PushStyleColor(ImGuiCol_Button, bg);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, fg);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, fg);
    if (en==2)
        ImGui::PushStyleColor(ImGuiCol_Border, fg);
    else
        ImGui::PushStyleColor(ImGuiCol_BorderActive, fg);

    if (en == 2) {
        ImGui::PushStyleColor(ImGuiCol_Text, getColor(e_ct_white));
    }
    
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, cfg.border);
    Loc_pushBoldStyle(cfg.boldScale);
    bool active = ImGui::BBLButton(name.c_str(), cfg.size);
    Loc_popBoldStyle(cfg.boldScale);
    ImGui::PopStyleVar(1);
    ImGui::PopStyleColor(en == 2 ? 5 : 4);
    if (!cfg.tips.empty()&&ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        ImGui::TextUnformatted(cfg.tips.c_str());
        ImGui::EndTooltip();
    }
    return en == 1 ? false : active;
}

int DispConfig::combo(const std::vector<std::string>& list, int current, float scale)
{
    if (list.empty())
        return -1;

    const ImGuiWrapper::ComboListStyle combo_style(scale, s_isDark);
    const int item_count = static_cast<int>(list.size());
    const char* preview = current >= 0 && current < item_count ? list[current].c_str() : "";
    const bool open = ImGuiWrapper::begin_panel_combo("##choice", preview, ImGui::CalcItemWidth(), scale,
                                                      s_isDark, true, ImGuiComboFlags_HeightLarge);

    int selection = -1;
    if (open) {
        for (int i = 0; i < item_count; ++i) {
            const bool selected = current == i;
            if (ImGui::Selectable(list[i].c_str(), selected))
                selection = i;
            if (selected)
                ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    return selection;
}

ImVec2 DispConfig::getWindowSize(WindowType tp, float scale) {
    ImVec2 winsize(0,0);
    switch (tp) {
    case DispConfig::e_wt_gcode:
        winsize = { 300, -1 };
        break;
    case DispConfig::e_wt_reset:
        winsize = { 20, 17 };
        break;
    case DispConfig::e_wt_slice:
        winsize = { 202, 82 };
        break;
    case DispConfig::e_wt_msg:
        winsize = { 300, 85 };
        break;
    case DispConfig::e_wt_error:
        winsize = { 405, 85 };
        break;
    case DispConfig::e_wt_slice_list:
        winsize = { 202, 82 };
        break;
    case DispConfig::e_wt_print:
        winsize = { 215, 55 };
        break;
    case DispConfig::e_wt_print_list:
        winsize = { 202, 184 };
        break;
    case DispConfig::e_wt_slider:
        winsize = { 50,400 };
        break;
    case DispConfig::e_wt_slider_move:
        winsize = { 460,50 };
        break;
    case DispConfig::e_wt_slider_gcode:
        winsize = {100, 400};
        break;
    case DispConfig::e_wt_fluidd_print_list:
        winsize = {202, 118};
        break;
    default: break;
    }
    winsize.x *= scale;
    winsize.y *= scale;
    return winsize;
}

ImVec2 DispConfig::getWindowBias(WindowType tp, float scale) {
    ImVec2 bias(0,0);
    switch (tp) {
    case DispConfig::e_wt_gcode:
        bias = { 90, 10 };
        break;
    case DispConfig::e_wt_reset:
        bias = { 0, 0 };
        break;
    case DispConfig::e_wt_slice:
        bias = { -6, -6 };
        break;
    case DispConfig::e_wt_msg:
    case DispConfig::e_wt_error:
        bias = { 5, -5 };
        break;
    case DispConfig::e_wt_slice_list:
        bias = { -6, -88 };
        break;
    case DispConfig::e_wt_print:
        bias = { -10, -5 };
        break;
    case DispConfig::e_wt_print_list:
        bias = { -6, -40 };
        break;
    case DispConfig::e_wt_slider:
        bias = { -70,165 };
        break;
    case DispConfig::e_wt_slider_move:
        bias = { 0,-10 };
        break;
    case DispConfig::e_wt_fluidd_print_list:
        bias = { -6, -40 };
        break;
    default: break;
    }
    bias.x *= scale;
    bias.y *= scale;
    return bias;
}

void DispConfig::prepareWindow(WindowType tp,ImVec2 ref,float scale){
     ImVec2 bias = getWindowBias(tp, scale);
     ImVec2 winsize = getWindowSize(tp,scale);
     ImVec2 privot(0,0);
     if (abs(bias.x) < 0.0000001)
         privot.x = 0.5;
     else if (bias.x < 0)
         privot.x = 1;
     if (abs(bias.y) < 0.0000001)
         privot.y = 0.5;
     else if (bias.y < 0)
         privot.y = 1;
     ref.x += bias.x;
     ref.y += bias.y;
     ImGui::SetNextWindowPos(ref, ImGuiCond_Always, privot);
     ImGui::SetNextWindowSize(winsize);
 }

void DispConfig::processWindows(const wxString& name,CreateFn fn, WindowConfig st){
    
    int varnum = 0;
    varnum += Loc_roundStyle(st.round); 
    varnum += Loc_borderStyle(st.border);
    varnum += Loc_spaceStyle(st.space);
    varnum += Loc_padingStyle(st.padding);

    int colornum = 1;
    ImGui::PushStyleColor(ImGuiCol_Text, DispConfig().getColor(st.txt));
    colornum += Loc_bgStyle(st.bgalpha);

    if (name == "gcode_legend") {
        if(!s_isDark)
        {
            ImGui::PushStyleColor(ImGuiCol_WindowBg, LightTheme::imgui(LightTheme::Role::PopupBackground));
            ImGui::PushStyleColor(ImGuiCol_PopupBg, LightTheme::imgui(LightTheme::Role::PopupBackground));
            ImGui::PushStyleColor(ImGuiCol_FrameBg, LightTheme::imgui(LightTheme::Role::PopupBackground));
            ImGui::PushStyleColor(ImGuiCol_Text, LightTheme::imgui(LightTheme::Role::TextPrimary));
            ImGui::PushStyleColor(ImGuiCol_Border, LightTheme::imgui(LightTheme::Role::Border));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
            varnum   += 1;
            colornum += 5;
        } else {
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4{ 43 / 255.f, 43 / 255.f, 43 / 255.f, 0.6f });
            ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4{ 43 / 255.f, 43 / 255.f, 43 / 255.f, 0.6f });
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4{ 1.f, 1.f, 1.f, 1.f });
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.f, 0.f, 0.f, 0.f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            varnum   += 1;
            colornum += 4;
        }
        
    }
    int flag = 0;
    if (st.notitle)
        flag = ImGuiWindowFlags_NoCollapse
        | ImGuiWindowFlags_NoTitleBar
        | ImGuiWindowFlags_NoMove
        | ImGuiWindowFlags_NoResize
        | ImGuiWindowFlags_NoScrollbar 
        | ImGuiWindowFlags_NoScrollWithMouse 
        | ImGuiWindowFlags_NoBringToFrontOnFocus;
    if (name == "gcode_legend") {
        flag &= ~(ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        wxGetApp().imgui()->prepare_glass_window("gcode_legend");
    }
    if (ImGui::Begin(name.c_str(), nullptr, flag))
        if (fn)
            fn();
    ImGui::End();
    ImGui::PopStyleColor(colornum);
    ImGui::PopStyleVar(varnum);
}

int DispConfig::popupButton(const std::string& name, ButtonConfig bcfg
    , const std::vector< std::string>& list, ButtonConfig cfg) {
    if (normalButton(name,bcfg))
        ImGui::OpenPopup(name.c_str());
    int ret = -1;
    if (ImGui::BeginPopup(name.c_str()))
    {
        auto bg = getColor(cfg.bg);
        auto fg = getColor(cfg.fg);
        ImGui::PushStyleColor(ImGuiCol_Button, bg);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, fg);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, fg);
        for (int i=0;i<list.size();++i)
        {
            if (ImGui::Button(list[i].c_str(), cfg.size))
                ret = i;    
        }
        if (ret>=0)
            ImGui::CloseCurrentPopup();
        ImGui::PopStyleColor(3);
        ImGui::EndPopup();
    }
    return ret;
}

ImVec2 DispConfig::boldText(const std::string&str,float scale) {
    Loc_pushBoldStyle(scale);
    auto sz = ImGui::CalcTextSize(str.c_str());
    ImGui::Text("%s", str.c_str());
    Loc_popBoldStyle(scale);
    return sz;
}

ImVec2 DispConfig::boldTextWrapped(const std::string& str, float scale, float wrap_start_x)
{
    Loc_pushBoldStyle(scale);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX());
    ImGui::PushTextWrapPos(wrap_start_x); // 设置换行起点
    ImGui::TextWrapped("%s", str.c_str());
    ImGui::PopTextWrapPos();
    Loc_popBoldStyle(scale);
    return ImGui::CalcTextSize(str.c_str()); //  注意：TextWrapped 不返回实际尺寸
}



ImU32 DispConfig::getColorImU32(ColorType ct) {
    if (!s_isDark) {
        using Role = LightTheme::Role;
        const auto color = [](Role role) { return ImGui::ColorConvertFloat4ToU32(LightTheme::imgui(role)); };
        switch (ct) {
        case e_ct_text: return color(Role::TextPrimary);
        case e_ct_hyperText:
        case e_ct_btnBgSel:
        case e_ct_sliderSel:
        case e_ct_slider_hand:
        case e_ct_normalTip: return color(Role::Brand);
        case e_ct_btnBg: return color(Role::PanelBackground);
        case e_ct_btnBgSelWhite: return color(Role::NavigationBackground);
        case e_ct_inter: return color(Role::InputBackground);
        case e_ct_slider: return color(Role::ToolRailBackground);
        case e_ct_sliderTip: return color(Role::TextSecondary);
        default: break;
        }
    }

    ImU32 ret = 0; ;
    switch (ct) {
    case Slic3r::GUI::DispConfig::e_ct_white:
        ret = IM_COL32(255, 255, 255, 255);
        break;
    case Slic3r::GUI::DispConfig::e_ct_none:
        ret = IM_COL32(0, 0, 0, 0);
        break;
    case Slic3r::GUI::DispConfig::e_ct_errorText:
        ret = IM_COL32(255, 0, 0, 255);
        break;
    case Slic3r::GUI::DispConfig::e_ct_hyperText:
        ret = IM_COL32(23, 204, 95, 255);
        break;
    case Slic3r::GUI::DispConfig::e_ct_line:
        ret = s_isDark ? IM_COL32(49, 55, 65, 255) : IM_COL32(67, 67, 70, 255);
        break;
    case Slic3r::GUI::DispConfig::e_ct_lineSel:
        ret = s_isDark ? IM_COL32(61, 71, 84, 255) : IM_COL32(126, 126, 132, 255);
        break;
    case Slic3r::GUI::DispConfig::e_ct_btnBg:
        ret = s_isDark ? IM_COL32(89, 89, 93,255) : IM_COL32(255, 255, 255,255);
        break;
    case Slic3r::GUI::DispConfig::e_ct_inter:
        ret = s_isDark ? IM_COL32(62, 62, 64, 255) : IM_COL32(234,234,238, 255);
        break;
    case Slic3r::GUI::DispConfig::e_ct_interSel:
        ret = IM_COL32(99, 99, 103, 255);
        break;
    case Slic3r::GUI::DispConfig::e_ct_btnBgSelWhite:
        ret = s_isDark ? IM_COL32(110, 110, 115, 255) : IM_COL32(242, 242, 245,255);
        break;
    case Slic3r::GUI::DispConfig::e_ct_btnBgSel:
        ret = IM_COL32(23, 204, 95, 255);
        break;
    case Slic3r::GUI::DispConfig::e_ct_text:
        ret = s_isDark ? IM_COL32(255, 255, 255, 255) : IM_COL32(51, 51, 51,255);
        break;
    case Slic3r::GUI::DispConfig::e_ct_slider:
        ret = s_isDark ? IM_COL32(74, 74, 77,255) : IM_COL32(206, 206, 207,255);
        break;
    case Slic3r::GUI::DispConfig::e_ct_sliderSel:
        ret = IM_COL32(23, 204, 95,255);
        break;
    case Slic3r::GUI::DispConfig::e_ct_slider_hand:
        ret = IM_COL32(0, 255, 101,255);
        break;
    case Slic3r::GUI::DispConfig::e_ct_sliderTip:
        ret = s_isDark ? IM_COL32(66, 75, 81,255) : IM_COL32(78, 89, 105, 255);
        break;
    case Slic3r::GUI::DispConfig::e_ct_normalTip:
        ret = IM_COL32(23, 204, 95, 255);
        break;
    case Slic3r::GUI::DispConfig::e_ct_selectBox:
        ret = IM_COL32(255, 255, 255, 255);
        break;
    case Slic3r::GUI::DispConfig::e_ct_modelOutline:
        ret = IM_COL32(255, 255, 255, 255);
        break;
    default: break;
    }
    return ret;
}

ImVec4 DispConfig::getColor(ColorType ct) {
    auto u32 = getColorImU32(ct);
    ImColor color = ImColor(u32);
    return color.Value;
}

}}
