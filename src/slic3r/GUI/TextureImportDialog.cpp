#include "TextureImportDialog.hpp"
#include "Widgets/ControlAppearance.hpp"
#include "Widgets/DialogScroll.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/DialogRaster.hpp"
#include "Widgets/PopupListStyle.hpp"
#include "I18N.hpp"
#include "GUI_App.hpp"
#include "MsgDialog.hpp"
#include "ColorDecomposeDialog.hpp"
#include "ColorDecomposeSupport.hpp"
#include "Widgets/StateColor.hpp"
#include "Widgets/StaticLine.hpp"
#include "libslic3r/ColorDecomposeRecipe.hpp"
#include "DoubleWallConfig.hpp"
#include "libslic3r/Win10ModelRepair.hpp"
#include "libslic3r/Utils.hpp"

#include <wx/button.h>
#include <wx/colour.h>
#include <wx/colordlg.h>
#include <wx/dcclient.h>
#include <wx/dcbuffer.h>
#include <wx/display.h>
#include <wx/evtloop.h>
#include <wx/statline.h>
#include <wx/scrolwin.h>
#include <wx/msgdlg.h>
#include <wx/utils.h>
#include <wx/valtext.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstring>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <utility>
#include <tuple>

#include <boost/log/trivial.hpp>

static constexpr const char* DEFAULT_VIRTUAL_FILAMENT_BASIC_TYPE = "Hyper PLA";
static constexpr const char* DEFAULT_VIRTUAL_FILAMENT_SHORT_TYPE = "PLA";
static constexpr const char* DEFAULT_VIRTUAL_FILAMENT_NAME       = "Hyper PLA";

static bool is_dark() { return Slic3r::GUI::wxGetApp().dark_mode(); }

static wxColour dark_or(const wxColour& light, const wxColour& dark)
{
    return is_dark() ? dark : light;
}

static wxColour texture_import_gray9000()
{
    return wxColour(38, 46, 48);
}

static wxColour texture_import_text_colour()
{
    return StateColor::darkModeColorFor(texture_import_gray9000());
}

static wxColour texture_import_separator_colour()
{
    return StateColor::darkModeColorFor(wxColour("#CECECE"));
}

static wxFont texture_import_section_title_font(wxWindow* win)
{
    wxFont font = win ? win->GetFont() : wxSystemSettings::GetFont(wxSYS_DEFAULT_GUI_FONT);
    font.MakeBold();
    return font;
}

static wxSize gl_viewport_size(wxWindow* win, const wxSize& logical_size)
{
    wxSize viewport_size = logical_size;
#ifdef __APPLE__
    const double scale = win ? win->GetContentScaleFactor() : 1.0;
    if (scale > 0.0) {
        viewport_size.x = std::max(1, (int)std::round(viewport_size.x * scale));
        viewport_size.y = std::max(1, (int)std::round(viewport_size.y * scale));
    }
#else
    (void)win;
#endif
    return viewport_size;
}

class ScopedInteractiveBusyCursorSuspender
{
public:
    ScopedInteractiveBusyCursorSuspender()
    {
#if defined(__WXMSW__) || defined(__APPLE__)
        while (wxIsBusy()) {
            wxEndBusyCursor();
            ++m_suspended_count;
        }
#endif
    }

    ~ScopedInteractiveBusyCursorSuspender()
    {
#if defined(__WXMSW__) || defined(__APPLE__)
        for (int i = 0; i < m_suspended_count; ++i)
            wxBeginBusyCursor();
#endif
    }

private:
    int m_suspended_count = 0;
};

static bool needs_filament_swatch_border(const wxColour& colour)
{
    if (is_dark())
        return colour.Red() < 45 && colour.Green() < 45 && colour.Blue() < 45;
    return colour.Red() > 224 && colour.Green() > 224 && colour.Blue() > 224;
}

static wxColour filament_swatch_border_colour()
{
    return is_dark() ? wxColour(207, 207, 207) : wxColour(130, 130, 128);
}

static void draw_filament_swatch_border(wxDC& dc, const wxColour& colour,
                                        int x, int y, int w, int h, int radius = 0)
{
    if (!needs_filament_swatch_border(colour))
        return;

    dc.SetPen(wxPen(filament_swatch_border_colour(), 1));
    dc.SetBrush(*wxTRANSPARENT_BRUSH);
    if (radius > 0)
        dc.DrawRoundedRectangle(x, y, w, h, radius);
    else
        dc.DrawRectangle(x, y, w, h);
}

static void draw_filament_swatch_ellipse_border(wxDC& dc, const wxColour& colour,
                                                int x, int y, int w, int h)
{
    if (!needs_filament_swatch_border(colour))
        return;

    dc.SetPen(wxPen(filament_swatch_border_colour(), 1));
    dc.SetBrush(*wxTRANSPARENT_BRUSH);
    dc.DrawEllipse(x, y, w, h);
}

static wxString ellipsize_text(wxDC& dc, wxString text, int max_width)
{
    if (max_width <= 0)
        return wxEmptyString;
    if (dc.GetTextExtent(text).x <= max_width)
        return text;

    const wxString ellipsis = "...";
    while (!text.empty() && dc.GetTextExtent(text + ellipsis).x > max_width)
        text.RemoveLast();
    if (text.empty() && dc.GetTextExtent(ellipsis).x > max_width)
        return wxString();
    return text + ellipsis;
}

static int draw_brand_icon_and_strip(wxDC& dc, wxWindow* win, wxString& name, int x, int cy)
{
    int icon_sz = win->FromDIP(16);
    if (name.StartsWith("Bambu ")) {
        name = name.Mid(6);
        wxBitmap bmp = create_scaled_bitmap("BambuStudioBlack", win, 16);
        if (bmp.IsOk())
            dc.DrawBitmap(bmp, x, cy - icon_sz / 2, true);
        x += icon_sz + win->FromDIP(4);
    }
    return x;
}

// ============================================================
// GreenSlider — thin track + green triangle thumb
// ============================================================

class GreenSlider : public wxPanel {
public:
    GreenSlider(wxWindow* parent, int value, int minVal, int maxVal,
                const wxPoint& pos = wxDefaultPosition,
                const wxSize& size = wxDefaultSize);
    int  GetValue() const;
    void SetValue(int val);
    bool Enable(bool enable = true) override;
private:
    void OnPaint(wxPaintEvent&);
    void OnMouse(wxMouseEvent&);
    int  xFromValue() const;
    int  valueFromX(int x) const;
    int  m_value, m_min, m_max;
    bool m_dragging = false;
};

GreenSlider::GreenSlider(wxWindow* parent, int value, int minVal, int maxVal,
                         const wxPoint& pos, const wxSize& size)
    : wxPanel(parent, wxID_ANY, pos, size.IsFullySpecified() ? size : wxSize(-1, parent->FromDIP(24)),
              wxTAB_TRAVERSAL | wxFULL_REPAINT_ON_RESIZE)
    , m_value(std::clamp(value, minVal, maxVal)), m_min(minVal), m_max(maxVal)
{
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    SetMinSize(wxSize(-1, FromDIP(24)));

    Bind(wxEVT_PAINT,     &GreenSlider::OnPaint, this);
    Bind(wxEVT_SIZE, [this](wxSizeEvent& evt) {
        evt.Skip();
        Refresh();
    });
    Bind(wxEVT_LEFT_DOWN, &GreenSlider::OnMouse, this);
    Bind(wxEVT_LEFT_UP,   &GreenSlider::OnMouse, this);
    Bind(wxEVT_MOTION,    &GreenSlider::OnMouse, this);
}

int GreenSlider::GetValue() const { return m_value; }

void GreenSlider::SetValue(int val)
{
    val = std::clamp(val, m_min, m_max);
    if (val != m_value) { m_value = val; Refresh(); }
}

bool GreenSlider::Enable(bool enable)
{
    bool ok = wxPanel::Enable(enable);
    Refresh();
    return ok;
}

int GreenSlider::xFromValue() const
{
    wxSize sz = GetClientSize();
    int margin = FromDIP(6);
    int track_w = sz.x - 2 * margin;
    if (m_max <= m_min || track_w <= 0) return margin;
    return margin + (m_value - m_min) * track_w / (m_max - m_min);
}

int GreenSlider::valueFromX(int x) const
{
    wxSize sz = GetClientSize();
    int margin = FromDIP(6);
    int track_w = sz.x - 2 * margin;
    if (track_w <= 0 || m_max <= m_min) return m_min;
    int val = m_min + (x - margin) * (m_max - m_min) / track_w;
    return std::clamp(val, m_min, m_max);
}

void GreenSlider::OnPaint(wxPaintEvent&)
{
    wxAutoBufferedPaintDC dc(this);
    wxSize sz = GetClientSize();

    dc.SetBackground(wxBrush(GetParent()->GetBackgroundColour()));
    dc.Clear();

    int margin = FromDIP(6);
    int track_y = sz.y / 2;
    int ts = FromDIP(8);
    int pen_w = FromDIP(2);

    const bool enabled = Slic3r::GUI::enabled_for_paint(*this);
    wxColour greenClr = enabled ? wxColour(0, 174, 66)
                                    : dark_or(wxColour(180, 180, 180), wxColour(90, 90, 96));
    wxColour grayClr  = enabled ? dark_or(wxColour(200, 200, 200), wxColour(90, 90, 96))
                                    : dark_or(wxColour(220, 220, 220), wxColour(70, 70, 76));

    int tx = xFromValue();

    dc.SetPen(wxPen(greenClr, pen_w));
    dc.DrawLine(margin, track_y, tx, track_y);

    dc.SetPen(wxPen(grayClr, pen_w));
    dc.DrawLine(tx, track_y, sz.x - margin, track_y);

    wxPoint tri[3] = {
        {tx,          track_y + FromDIP(1)},
        {tx - ts / 2, track_y + FromDIP(1) + ts},
        {tx + ts / 2, track_y + FromDIP(1) + ts}
    };
    dc.SetBrush(wxBrush(greenClr));
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.DrawPolygon(3, tri);
}

void GreenSlider::OnMouse(wxMouseEvent& evt)
{
    if (!IsEnabled()) return;

    auto update = [&](int x) {
        int nv = valueFromX(x);
        if (nv != m_value) {
            m_value = nv;
            Refresh();
            wxCommandEvent e(wxEVT_SLIDER, GetId());
            e.SetEventObject(this);
            ProcessWindowEvent(e);
        }
    };

    if (evt.LeftDown()) {
        m_dragging = true;
        CaptureMouse();
        update(evt.GetX());
    } else if (evt.LeftUp()) {
        m_dragging = false;
        if (HasCapture()) ReleaseMouse();
    } else if (evt.Dragging() && m_dragging) {
        update(evt.GetX());
    }
}

namespace Slic3r { namespace GUI {

wxDEFINE_EVENT(EVT_TEXTURE_COMPUTE_DONE, wxCommandEvent);
wxDEFINE_EVENT(EVT_TEXTURE_COMPUTE_PROGRESS, wxCommandEvent);
wxDEFINE_EVENT(EVT_TEXTURE_COMPUTE_ERROR, wxCommandEvent);
wxDEFINE_EVENT(EVT_TEXTURE_MESH_REPAIR_DECISION, wxCommandEvent);

static std::array<float, 4> parse_color_string(const std::string& hex)
{
    std::array<float, 4> c = {1.f, 1.f, 1.f, 1.f};
    if (hex.size() >= 7 && hex[0] == '#') {
        unsigned long val = std::strtoul(hex.c_str() + 1, nullptr, 16);
        c[0] = ((val >> 16) & 0xFF) / 255.f;
        c[1] = ((val >>  8) & 0xFF) / 255.f;
        c[2] = ((val      ) & 0xFF) / 255.f;
    }
    return c;
}

static wxString rgb_to_hex(const std::array<std::size_t, 3>& c)
{
    return wxString::Format("#%02X%02X%02X",
        (unsigned)c[0], (unsigned)c[1], (unsigned)c[2]);
}

static wxString filament_name_to_wx_string(const std::string& name)
{
    wxString utf8_name = wxString::FromUTF8(name.c_str());
    if (!utf8_name.empty() || name.empty())
        return utf8_name;
    return wxString(name);
}

static std::string texture_normalize_color_hex(std::string hex)
{
    if (hex.empty())
        return "#808080";
    if (hex.front() != '#')
        hex = "#" + hex;
    return decompose_normalize_color_hex(std::move(hex));
}

static bool texture_entry_is_physical(TextureFilamentKind kind)
{
    return kind == TextureFilamentKind::ExistingPhysical || kind == TextureFilamentKind::NewPhysical;
}

static bool texture_entry_is_mixed(TextureFilamentKind kind)
{
    return kind == TextureFilamentKind::ExistingMixed || kind == TextureFilamentKind::NewMixed;
}

// 双墙配方按外墙与内墙展示，不能只显示重复的顶层组件。
static std::vector<int> texture_wall_layers(const TextureFilamentEntry& entry)
{
    const size_t inner_count = entry.inner_wall_dialog_indices.size();
    // 双墙配方固定为 1 层内墙。
    if (!texture_entry_is_mixed(entry.kind) || entry.mixed_components.empty() ||
        inner_count != 1)
        return {};
    const unsigned int top = entry.mixed_components.front();
    if (top == 0)
        return {};
    const bool single_component_outer = std::all_of(
        entry.mixed_components.begin(), entry.mixed_components.end(),
        [top](unsigned int id) { return id == top; });
    std::vector<int> layers;
    layers.reserve(inner_count + 1);
    // 层叠展示的第一列是物理外墙；混色外墙则显示包裹行自身的预测色与编号。
    layers.push_back(single_component_outer ? (int)top - 1 : entry.dialog_index);
    for (size_t i = 0; i < inner_count; ++i)
        layers.push_back(entry.inner_wall_dialog_indices[i]);
    return layers;
}

static wxString texture_wall_layer_label(size_t layer)
{
    return layer == 0 ? _L("Outer wall") : _L("Inner wall") + wxString::Format(" %d", (int)layer);
}

static wxString texture_wall_layer_tooltip(const TextureFilamentEntry& entry,
                                           const std::vector<TextureFilamentEntry>& entries,
                                           const std::vector<int>& display_numbers)
{
    wxString text = filament_name_to_wx_string(entry.name);
    const auto layers = texture_wall_layers(entry);
    for (size_t layer = 0; layer < layers.size(); ++layer) {
        const int idx = layers[layer];
        if (idx < 0 || idx >= (int)entries.size())
            continue;
        const int number = idx < (int)display_numbers.size() && display_numbers[idx] > 0
            ? display_numbers[idx] : idx + 1;
        text += "\n" + texture_wall_layer_label(layer) + wxString::Format(" : %d  ", number) +
                wxString::FromUTF8(entries[idx].color_hex.c_str());
    }
    return text;
}

static void draw_texture_wall_layers(wxDC& dc, wxWindow* window, const wxRect& rect,
                                     const std::vector<int>& layers,
                                     const std::vector<std::array<float, 4>>& colors,
                                     const std::vector<int>& display_numbers,
                                     const std::string& mapped_color_hex)
{
    wxFont font = window->GetFont();
    font.SetPointSize(8);
    dc.SetFont(font);
    const int column_count = (int)layers.size() + 1;
    const int column_width = rect.width / column_count;
    const int sw = window->FromDIP(16);

    const std::string normalized_mapped_hex = texture_normalize_color_hex(mapped_color_hex);
    const wxColour mapped_color(normalized_mapped_hex);
    if (mapped_color.IsOk()) {
        const wxString mapped_hex = wxString::FromUTF8(normalized_mapped_hex.c_str());
        dc.SetTextForeground(texture_import_text_colour());
        const wxString label = ellipsize_text(dc, mapped_hex, column_width - window->FromDIP(2));
        dc.DrawText(label, rect.x + (column_width - dc.GetTextExtent(label).x) / 2, rect.y);
        const int x = rect.x + (column_width - sw) / 2;
        const int y = rect.y + rect.height - sw;
        dc.SetBrush(wxBrush(mapped_color));
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.DrawRoundedRectangle(x, y, sw, sw, window->FromDIP(2));
        draw_filament_swatch_border(dc, mapped_color, x, y, sw, sw, window->FromDIP(2));
    }
    for (size_t layer = 0; layer < layers.size(); ++layer) {
        const int idx = layers[layer];
        if (idx < 0 || idx >= (int)colors.size())
            continue;
        const auto& c = colors[idx];
        const wxColour color((unsigned char)(c[0] * 255.f), (unsigned char)(c[1] * 255.f),
                             (unsigned char)(c[2] * 255.f));
        const int left = rect.x + ((int)layer + 1) * column_width;
        dc.SetTextForeground(texture_import_text_colour());
        const wxString label = ellipsize_text(dc, texture_wall_layer_label(layer), column_width - window->FromDIP(2));
        dc.DrawText(label, left + (column_width - dc.GetTextExtent(label).x) / 2, rect.y);
        const int x = left + (column_width - sw) / 2;
        const int y = rect.y + rect.height - sw;
        dc.SetBrush(wxBrush(color));
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.DrawRoundedRectangle(x, y, sw, sw, window->FromDIP(2));
        draw_filament_swatch_border(dc, color, x, y, sw, sw, window->FromDIP(2));
        const int number = idx < (int)display_numbers.size() && display_numbers[idx] > 0
            ? display_numbers[idx] : idx + 1;
        const wxString num = wxString::Format("%d", number);
        const wxSize text_size = dc.GetTextExtent(num);
        dc.SetTextForeground(color.GetLuminance() < 0.6 ? *wxWHITE : texture_import_gray9000());
        dc.DrawText(num, x + (sw - text_size.x) / 2, y + (sw - text_size.y) / 2);
    }
}

static bool texture_entry_is_translucent_base(const TextureFilamentEntry& entry);

static std::string texture_preset_family(const std::string& preset_name)
{
    std::string family = preset_name.substr(0, preset_name.find('@'));
    while (!family.empty() && std::isspace(static_cast<unsigned char>(family.back())))
        family.pop_back();
    return family;
}

static bool texture_entry_is_pla_basic(const TextureFilamentEntry& entry)
{
    if (texture_entry_is_translucent_base(entry))
        return false;
    return entry.type == DEFAULT_VIRTUAL_FILAMENT_SHORT_TYPE || entry.type == DEFAULT_VIRTUAL_FILAMENT_BASIC_TYPE ||
           entry.name.find(DEFAULT_VIRTUAL_FILAMENT_BASIC_TYPE) != std::string::npos ||
           entry.preset_name.find(DEFAULT_VIRTUAL_FILAMENT_BASIC_TYPE) != std::string::npos;
}

static bool texture_entry_official_basic(const TextureFilamentEntry& entry)
{
    if (!texture_entry_is_physical(entry.kind))
        return false;
    // NewPhysical entries are created by add_virtual_filament with a fixed Bambu Basic name.
    if (entry.kind == TextureFilamentKind::NewPhysical)
        return !official_basic_type_from_preset_name(entry.name).empty();
    // ExistingPhysical: resolve the filament preset name from project_config_index.
    auto& pb = *wxGetApp().preset_bundle;
    const size_t cfg = entry.project_config_index;
    if (cfg < pb.filament_presets.size())
        return !official_basic_type_from_preset_name(pb.filament_presets[cfg]).empty();
    return false;
}

// The translucent product family has its own physical presets and measured
// colors. Never reuse an opaque Hyper PLA slot merely because its color matches.
static bool texture_entry_is_translucent_base(const TextureFilamentEntry& entry)
{
    if (!texture_entry_is_physical(entry.kind))
        return false;
    const auto* bundle = wxGetApp().preset_bundle;
    if (entry.kind == TextureFilamentKind::ExistingPhysical && bundle != nullptr &&
        entry.project_config_index < bundle->filament_presets.size())
        return texture_preset_family(bundle->filament_presets[entry.project_config_index]) ==
               kDecomposeHyperPlaTranslucentType;
    return entry.type == kDecomposeHyperPlaTranslucentType ||
           texture_preset_family(entry.preset_name) == kDecomposeHyperPlaTranslucentType ||
           texture_preset_family(entry.name) == kDecomposeHyperPlaTranslucentType;
}

static Slic3r::ColorDecomposeRecipeMode texture_recipe_mode(TextureAutoMixMode mode)
{
    if (mode == TextureAutoMixMode::TranslucentCMYW ||
        mode == TextureAutoMixMode::DoubleWallTranslucentCMYW)
        return Slic3r::ColorDecomposeRecipeMode::TranslucentCMYW;
    return mode == TextureAutoMixMode::RYBW || mode == TextureAutoMixMode::DoubleWallRYBW
        ? Slic3r::ColorDecomposeRecipeMode::RYBW
        : Slic3r::ColorDecomposeRecipeMode::CMYW;
}

enum class TextureDoubleWallCombination {
    PureOuterMixedInner,
    PureOuterPureInner,
    SameMixedBothWalls
};

static std::string texture_beer_lambert_composite(const std::string& outer_hex,
                                                  const std::string& inner_hex,
                                                  double transmittance)
{
    // Two-wall optical composition is shared with the mixed-filament display
    // colour so the preview and the final swatch cannot drift apart.
    return Slic3r::double_wall_composite_hex(outer_hex, inner_hex, transmittance);
}

static std::string texture_beer_lambert_inverse_inner(const std::string& target_hex,
                                                      const std::string& outer_hex,
                                                      double transmittance)
{
    return Slic3r::double_wall_inverse_inner_hex(target_hex, outer_hex, transmittance);
}

static std::string resolve_default_virtual_filament_preset_name()
{
    auto* preset_bundle = wxGetApp().preset_bundle;
    if (!preset_bundle)
        return {};

    auto valid_preset_name = [preset_bundle](const std::string& name) -> bool {
        return !name.empty() && preset_bundle->filaments.find_preset(name, false) != nullptr;
    };

    const auto* default_profiles = preset_bundle->printers.get_selected_preset()
        .config.option<ConfigOptionStrings>("default_filament_profile");
    if (default_profiles) {
        for (const std::string& name : default_profiles->values) {
            if (texture_preset_family(name) == DEFAULT_VIRTUAL_FILAMENT_BASIC_TYPE && valid_preset_name(name))
                return name;
        }
    }

    for (const Preset& preset : preset_bundle->filaments.get_presets()) {
        if (preset.is_system && preset.is_visible && preset.is_compatible &&
            texture_preset_family(preset.name) == DEFAULT_VIRTUAL_FILAMENT_BASIC_TYPE) {
            return preset.name;
        }
    }

    for (const Preset& preset : preset_bundle->filaments.get_presets()) {
        if (preset.is_visible && preset.is_compatible &&
            texture_preset_family(preset.name) == DEFAULT_VIRTUAL_FILAMENT_BASIC_TYPE) {
            return preset.name;
        }
    }

    std::string selected = preset_bundle->filaments.get_selected_preset_name();
    return valid_preset_name(selected) ? selected : std::string();
}

static void show_missing_translucent_preset(wxWindow* parent)
{
    MessageDialog dialog(parent,
        _L("No compatible Hyper PLA-Translucent preset is available for the current printer."),
        _L("Color decomposition"), wxOK | wxICON_WARNING);
    dialog.ShowModal();
}

// Keep display order independent of enum values: ordinary mixtures first,
// followed by the corresponding double-wall modes.
static constexpr std::array<TextureAutoMixMode, 6> kAutoMixModeOrder = {
    TextureAutoMixMode::CMYW,
    TextureAutoMixMode::RYBW,
    TextureAutoMixMode::TranslucentCMYW,
    TextureAutoMixMode::DoubleWallCMYW,
    TextureAutoMixMode::DoubleWallRYBW,
    TextureAutoMixMode::DoubleWallTranslucentCMYW
};

static bool is_double_wall_auto_mix_mode(TextureAutoMixMode mode)
{
    return mode == TextureAutoMixMode::DoubleWallCMYW ||
           mode == TextureAutoMixMode::DoubleWallRYBW ||
           mode == TextureAutoMixMode::DoubleWallTranslucentCMYW;
}

static wxString auto_mix_mode_label(TextureAutoMixMode mode)
{
    switch (mode) {
    case TextureAutoMixMode::CMYW:           return _L("One-click CMYW auto-mix");
    case TextureAutoMixMode::RYBW:           return _L("One-click RYBW auto-mix");
    case TextureAutoMixMode::DoubleWallCMYW: return _L("One-click CMYW double-wall mix (Beta)");
    case TextureAutoMixMode::DoubleWallRYBW: return _L("One-click RYBW double-wall mix (Beta)");
    case TextureAutoMixMode::DoubleWallTranslucentCMYW: return _L("One-click CMYW translucent filament double-wall mix (Beta)");
    case TextureAutoMixMode::TranslucentCMYW: return _L("One-click CMYW translucent filament auto-mix");
    }
    return wxEmptyString;
}

// combo 下拉选中项 <-> TextureAutoMixMode 的映射（顺序与 Append 一致）。
static int auto_mix_mode_selection(TextureAutoMixMode mode, const std::vector<TextureAutoMixMode>& available_modes)
{
    const auto it = std::find(available_modes.begin(), available_modes.end(), mode);
    return it != available_modes.end() ? int(it - available_modes.begin()) : wxNOT_FOUND;
}

static wxPoint constrained_dialog_position(wxWindow* anchor, const wxSize& dialog_size)
{
    if (!anchor)
        return wxDefaultPosition;

    wxSize size = dialog_size;
    if (size.x <= 0 || size.y <= 0)
        size = wxSize(anchor->FromDIP(450), anchor->FromDIP(350));

    wxPoint pos = anchor->ClientToScreen(wxPoint(0, anchor->GetSize().y));
    wxRect display_rect;
    int display_idx = wxDisplay::GetFromPoint(pos);
    if (display_idx != wxNOT_FOUND)
        display_rect = wxDisplay(display_idx).GetClientArea();
    else
        display_rect = wxDisplay().GetClientArea();

    pos.x = std::clamp(pos.x, display_rect.GetLeft(),
                       std::max(display_rect.GetLeft(), display_rect.GetRight() - size.x));
    pos.y = std::clamp(pos.y, display_rect.GetTop(),
                       std::max(display_rect.GetTop(), display_rect.GetBottom() - size.y));
    return pos;
}

// ============================================================
// FilamentSelectPopup
// ============================================================

// The mapping card uses compact text for a single material and larger
// percentages for mixtures. All choices follow the card opening the list.
static wxFont mapping_card_font(const wxWindow& card, bool mixed)
{
    if (mixed)
        return ::Label::Body_12;
    wxFont font = card.GetFont();
    font.SetPointSize(9);
    return font;
}

class FilamentSelectPopup : public PopupWindow
{
public:
    FilamentSelectPopup(wxWindow* parent,
                        const std::vector<TextureFilamentEntry>& entries,
                        const std::vector<std::array<float, 4>>& colors_rgba,
                        const std::vector<std::string>&          names,
                        size_t                                   existing_count,
                        int                                      popup_width,
                        wxWindow*                                dialog_anchor,
                        const wxFont&                            entry_font,
                        std::function<void(int)>                 on_select,
                        std::function<void(wxColour)>            on_add_filament,
                        std::function<void()>                    on_decompose_color,
                        std::function<bool()>                    can_add_filament,
                        std::function<void(bool)>                on_close,
                        std::vector<int>                         display_numbers)
        : PopupWindow(parent, wxBORDER_NONE | wxPU_CONTAINS_CONTROLS)
        , m_entries(entries)
        , m_colors_rgba(colors_rgba)
        , m_names(names)
        , m_existing_count(existing_count)
        , m_dialog_anchor(dialog_anchor)
        , m_on_select(std::move(on_select))
        , m_on_add_filament(std::move(on_add_filament))
        , m_on_decompose_color(std::move(on_decompose_color))
        , m_can_add_filament(std::move(can_add_filament))
        , m_on_close(std::move(on_close))
        , m_display_numbers(std::move(display_numbers))
    {
        SetFont(entry_font);
        wxColour pop_bg = dark_or(*wxWHITE, wxColour(0x2D, 0x2D, 0x31));
        SetBackgroundColour(pop_bg);

        m_content = new DialogStyle::ScrollView(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL);
        m_content->SetBackgroundColour(pop_bg);
        m_content->SetScrollRate(0, FromDIP(5));
        auto* outer = new wxBoxSizer(wxVERTICAL);

        int       pop_w   = std::max(FromDIP(213), popup_width);
        const int row_h   = FromDIP(32);
        const int pad     = FromDIP(8);
        const int max_visible_rows = 10;
        const wxColour header_clr = dark_or(wxColour(0xAC, 0xAC, 0xAC), wxColour(0x81, 0x81, 0x83));

        auto add_section_header = [&](const wxString& label) {
            auto* hdr = new wxStaticText(m_content, wxID_ANY, label);
            hdr->SetFont(GetFont());
            hdr->SetForegroundColour(header_clr);
            outer->Add(hdr, 0, wxLEFT | wxRIGHT | wxTOP, pad);
            auto* line = new StaticLine(m_content);
            line->SetLineColour(texture_import_separator_colour());
            outer->Add(line, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP | wxBOTTOM, pad);
        };

        auto add_section = [&](const wxString& label, TextureFilamentKind kind) {
            bool has_any = false;
            for (const auto& entry : m_entries) {
                if (entry.kind == kind && !entry.private_inner_mix) {
                    has_any = true;
                    break;
                }
            }
            if (!has_any)
                return;
            add_section_header(label);
            for (const auto& entry : m_entries) {
                if (entry.kind != kind || entry.private_inner_mix)
                    continue;
                wxPanel* row = texture_entry_is_mixed(entry.kind) ? create_mixed_item_row(entry, row_h)
                                                                  : create_item_row((size_t)entry.dialog_index, row_h);
                outer->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT, pad);
            }
        };

        // The action row sits between the mixed sections and "New Physical
        // Filaments", so both labels must live inside m_content and be added to
        // `outer` (the scrolled sizer) rather than to top_sizer.
        // wxStaticText cannot paint a border, so each label is wrapped in a panel
        // that draws the rounded border itself.
        const wxColour action_bd = dark_or(wxColour(0xA6, 0xAC, 0xB4), wxColour(0x50, 0x50, 0x52));
        auto make_action_box = [&]() {
            auto* box = new wxPanel(m_content, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
            box->SetBackgroundColour(pop_bg);
            box->SetBackgroundStyle(wxBG_STYLE_PAINT);
            box->Bind(wxEVT_PAINT, [box, pop_bg, action_bd](wxPaintEvent&) {
                wxAutoBufferedPaintDC dc(box);
                const wxSize sz = box->GetClientSize();
                dc.SetBrush(wxBrush(pop_bg));
                dc.SetPen(*wxTRANSPARENT_PEN);
                dc.DrawRectangle(0, 0, sz.x, sz.y);
                dc.SetBrush(*wxTRANSPARENT_BRUSH);
                dc.SetPen(wxPen(action_bd, 1));
                dc.DrawRoundedRectangle(0, 0, sz.x, sz.y, box->FromDIP(4));
            });
            return box;
        };

        wxPanel* decompose_box = make_action_box();
        wxPanel* add_box       = make_action_box();

        auto* decompose_label = new wxStaticText(decompose_box, wxID_ANY, _L("Decompose Color"));
        auto* add_label = new wxStaticText(add_box, wxID_ANY, _L("+ Add Material"));
        add_label->SetFont(GetFont());
        decompose_label->SetFont(GetFont());
        const bool decompose_enabled = !m_can_add_filament || m_can_add_filament();
        const bool add_enabled = decompose_enabled &&
            size_t(std::count_if(m_entries.begin(), m_entries.end(),
                [](const auto& entry) { return texture_entry_is_physical(entry.kind); })) < kMaxPhysicalFilaments;
        add_label->SetForegroundColour(add_enabled ? wxColour(0x00, 0xAE, 0x42) : header_clr);
        decompose_label->SetForegroundColour(decompose_enabled ? wxColour(0x00, 0xAE, 0x42) : header_clr);
        const wxCursor action_cursor(add_enabled ? wxCURSOR_HAND : wxCURSOR_ARROW);
        add_label->SetCursor(action_cursor);
        const wxCursor decompose_cursor(decompose_enabled ? wxCURSOR_HAND : wxCURSOR_ARROW);
        decompose_label->SetCursor(decompose_cursor);
        add_box->SetCursor(action_cursor);
        decompose_box->SetCursor(decompose_cursor);

        // Center each label inside its bordered box.
        auto center_in_box = [&](wxPanel* box, wxStaticText* label) {
            auto* box_sizer = new wxBoxSizer(wxVERTICAL);
            box_sizer->Add(label, 0, wxALIGN_CENTER_HORIZONTAL | wxTOP | wxBOTTOM, FromDIP(5));
            box->SetSizerAndFit(box_sizer);
        };
        center_in_box(decompose_box, decompose_label);
        center_in_box(add_box, add_label);

        if (!add_enabled) {
            const wxString add_tip = wxString::Format(
                _L("The project supports up to %d filaments. Extra filaments will be discarded."),
                int(kMaxPhysicalFilaments));
            add_label->SetToolTip(add_tip);
            add_box->SetToolTip(add_tip);
        }
        auto on_decompose_click = [this](wxMouseEvent&) {
            if (m_can_add_filament && !m_can_add_filament())
                return;
            auto on_decompose_color = m_on_decompose_color;
            m_closing_from_action = true;
            Dismiss();
            if (on_decompose_color) {
                wxGetApp().track_usage_event("click_color_decompose");
                on_decompose_color();
            }
        };
        auto on_add_click = [this, add_enabled](wxMouseEvent&) {
            if (!add_enabled || (m_can_add_filament && !m_can_add_filament())) {
                return;
            }
            auto on_add_filament = m_on_add_filament;
            wxWindow* popup_parent = GetParent();
            wxWindow* color_anchor = m_dialog_anchor ? m_dialog_anchor : popup_parent;
            m_closing_from_action = true;
            Dismiss();
            wxColourData cd;
            cd.SetChooseFull(true);
            wxColourDialog dlg(popup_parent, &cd);
            auto move_color_dialog = [&dlg, color_anchor]() {
                dlg.Move(constrained_dialog_position(color_anchor, dlg.GetBestSize()));
            };
            dlg.Bind(wxEVT_SHOW, [move_color_dialog](wxShowEvent& e) mutable {
                e.Skip();
                if (e.IsShown())
                    move_color_dialog();
            });
            move_color_dialog();
            if (dlg.ShowModal() == wxID_OK) {
                wxColour clr = dlg.GetColourData().GetColour();
                if (on_add_filament) on_add_filament(clr);
            }
        };

        // Bind on the wrapper too, so clicks on the padding inside the border work.
        decompose_label->Bind(wxEVT_LEFT_DOWN, on_decompose_click);
        decompose_box->Bind(wxEVT_LEFT_DOWN, on_decompose_click);
        add_label->Bind(wxEVT_LEFT_DOWN, on_add_click);
        add_box->Bind(wxEVT_LEFT_DOWN, on_add_click);

        // Height of the action row block, excluded from the row-count clamp below.
        int action_row_h = 0;
        auto add_action_row = [&]() {
            auto* top_line = new StaticLine(m_content);
            top_line->SetLineColour(texture_import_separator_colour());
            outer->Add(top_line, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, pad);

            // Both actions share one horizontal row, each in its own bordered box.
            auto* action_sizer = new wxBoxSizer(wxHORIZONTAL);
            action_sizer->Add(decompose_box, 1, wxEXPAND);
            action_sizer->AddSpacer(FromDIP(6));
            action_sizer->Add(add_box, 1, wxEXPAND);
            outer->Add(action_sizer, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP | wxBOTTOM, pad);

            action_row_h = top_line->GetMinSize().y + pad
                         + action_sizer->GetMinSize().y + 2 * pad;
        };

        // Display order requested by UX: project filaments, mixed filaments, the
        // action row, then "New Physical Filaments" last.
        // NOTE: this no longer matches compute_display_numbers(), which still
        // assigns IDs in post-apply sidebar order (ExistingPhysical -> NewPhysical
        // -> ExistingMixed -> NewMixed). Each entry keeps its correct number, but
        // the numbers no longer ascend monotonically down the popup.
        add_section(_L("Project Physical Filaments"), TextureFilamentKind::ExistingPhysical);
        add_section(_L("Project Mixed Filaments"), TextureFilamentKind::ExistingMixed);
        add_section(_L("New Mixed Filaments"), TextureFilamentKind::NewMixed);
        add_action_row();
        add_section(_L("New Physical Filaments"), TextureFilamentKind::NewPhysical);

        m_content->SetSizer(outer);
        m_content->FitInside();

        auto* top_sizer = new wxBoxSizer(wxVERTICAL);
        // The action row (two labels side by side) can be wider than a list row,
        // so widen before pinning m_content's size, otherwise the labels clip.
        pop_w = std::max(pop_w, outer->GetMinSize().x);
        // outer now also contains the action row, so the row-count clamp must
        // only shrink the list portion. The action row's height is always kept,
        // otherwise the pinned max height cuts off whatever sits directly above
        // it (the mixed-filament sections).
        const int content_h = outer->GetMinSize().y;
        int list_h = content_h;
        if (m_colors_rgba.size() > max_visible_rows) {
            const int overflow = ((int)m_colors_rgba.size() - max_visible_rows) * row_h;
            list_h = std::max(action_row_h + row_h, content_h - overflow);
        }
        m_content->SetMinSize(wxSize(pop_w, list_h));
        m_content->SetMaxSize(wxSize(pop_w, list_h));
        top_sizer->Add(DialogStyle::ScrollArea(*m_content), 0, wxEXPAND);
        top_sizer->AddSpacer(FromDIP(4));

        SetSizerAndFit(top_sizer);

        SetSize(top_sizer->GetMinSize());
    }

private:
    void OnDismiss() override
    {
        restore_cursor_state();
        if (m_on_close) m_on_close(m_closing_from_action);
        m_closing_from_action = false;
        wxPopupTransientWindow::OnDismiss();
        schedule_destroy();
    }

    void restore_cursor_state()
    {
        SetCursor(wxNullCursor);
        if (m_content)
            m_content->SetCursor(wxNullCursor);
        if (m_dialog_anchor)
            m_dialog_anchor->SetCursor(wxCursor(wxCURSOR_HAND));
        wxSetCursor(wxNullCursor);
    }

    void schedule_destroy()
    {
        if (m_destroy_scheduled)
            return;
        m_destroy_scheduled = true;
        CallAfter([this]() { Destroy(); });
    }

    wxPanel* create_item_row(size_t idx, int row_h)
    {
        wxColour row_bg    = dark_or(*wxWHITE, wxColour(0x2D, 0x2D, 0x31));
        wxColour hover_bg  = dark_or(wxColour(245, 245, 245), wxColour(0x3C, 0x3C, 0x42));
        wxColour name_fg   = texture_import_text_colour();

        wxPanel* row = new wxPanel(m_content, wxID_ANY, wxDefaultPosition, wxSize(-1, row_h));
        row->SetBackgroundColour(row_bg);
        row->SetBackgroundStyle(wxBG_STYLE_PAINT);
        row->SetCursor(wxCursor(wxCURSOR_HAND));

        const int sq     = row->FromDIP(20);
        const int sq_r   = row->FromDIP(0);
        const int sq_x   = row->FromDIP(4);
        const int gap1   = row->FromDIP(8);

        wxColour fil_clr = idx < m_colors_rgba.size()
            ? wxColour((unsigned char)(m_colors_rgba[idx][0] * 255.f),
                       (unsigned char)(m_colors_rgba[idx][1] * 255.f),
                       (unsigned char)(m_colors_rgba[idx][2] * 255.f))
            : wxColour(128, 128, 128);

        wxString name_str = (idx < m_names.size()) ? filament_name_to_wx_string(m_names[idx])
                                                    : wxString::Format("Filament %d", display_number((int)idx));
        row->SetToolTip(name_str);

        row->Bind(wxEVT_PAINT, [this, idx, sq, sq_r, sq_x, gap1, fil_clr, name_str, row_bg, hover_bg, name_fg](wxPaintEvent& e) {
            auto* p = static_cast<wxPanel*>(e.GetEventObject());
            wxAutoBufferedPaintDC dc(p);
            wxSize sz = p->GetClientSize();

            bool hovered = (m_hover_idx == (int)idx);
            dc.SetBrush(wxBrush(hovered ? hover_bg : row_bg));
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.DrawRectangle(0, 0, sz.x, sz.y);

            int sq_y = (sz.y - sq) / 2;
            wxColour paint_clr = fil_clr;
            if (idx < m_colors_rgba.size()) {
                paint_clr = wxColour((unsigned char)(m_colors_rgba[idx][0] * 255.f),
                                     (unsigned char)(m_colors_rgba[idx][1] * 255.f),
                                     (unsigned char)(m_colors_rgba[idx][2] * 255.f));
            }
            dc.SetBrush(wxBrush(paint_clr));
            dc.DrawRoundedRectangle(sq_x, sq_y, sq, sq, sq_r);
            draw_filament_swatch_border(dc, paint_clr, sq_x, sq_y, sq, sq, sq_r);

            {
                dc.SetFont(GetFont());
                dc.SetTextForeground(paint_clr.GetLuminance() < 0.6 ? *wxWHITE : texture_import_gray9000());
                wxString ns = wxString::Format("%d", display_number((int)idx));
                wxSize tsz = dc.GetTextExtent(ns);
                dc.DrawText(ns, sq_x + (sq - tsz.x) / 2, sq_y + (sq - tsz.y) / 2);
            }

            // Brand icon + material name
            {
                dc.SetFont(GetFont());
                dc.SetTextForeground(name_fg);
                wxString display = name_str;
                int tx = draw_brand_icon_and_strip(dc, p, display, sq_x + sq + gap1, sz.y / 2);
                display = ellipsize_text(dc, display, sz.x - tx - p->FromDIP(4));
                wxSize tsz = dc.GetTextExtent(display);
                if (!display.empty())
                    dc.DrawText(display, tx, (sz.y - tsz.y) / 2);
            }
        });

        row->Bind(wxEVT_MOTION, [this, idx](wxMouseEvent& evt) {
            if (m_hover_idx != (int)idx) {
                m_hover_idx = (int)idx;
                m_content->Refresh();
            }
            evt.Skip();
        });
        row->Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent& evt) {
            if (m_hover_idx != -1) {
                m_hover_idx = -1;
                m_content->Refresh();
            }
            evt.Skip();
        });

        row->Bind(wxEVT_LEFT_DOWN, [this, idx](wxMouseEvent&) {
            if (m_on_select) m_on_select((int)idx);
            m_closing_from_action = true;
            Dismiss();
        });

        return row;
    }

    wxPanel* create_mixed_item_row(const TextureFilamentEntry& entry, int row_h)
    {
        wxColour row_bg    = dark_or(*wxWHITE, wxColour(0x2D, 0x2D, 0x31));
        wxColour hover_bg  = dark_or(wxColour(245, 245, 245), wxColour(0x3C, 0x3C, 0x42));
        wxColour name_fg   = texture_import_text_colour();
        wxColour plus_fg   = dark_or(wxColour(38, 46, 48), wxColour(0xE6, 0xE6, 0xE8));
        const int idx = entry.dialog_index;

        wxPanel* row = new wxPanel(m_content, wxID_ANY, wxDefaultPosition, wxSize(-1, row_h));
        row->SetBackgroundColour(row_bg);
        row->SetBackgroundStyle(wxBG_STYLE_PAINT);
        row->SetCursor(wxCursor(wxCURSOR_HAND));
        row->SetToolTip(texture_wall_layers(entry).empty()
            ? (entry.name.empty() ? wxString::Format("Filament %d", display_number(idx)) : filament_name_to_wx_string(entry.name))
            : texture_wall_layer_tooltip(entry, m_entries, m_display_numbers));

        row->Bind(wxEVT_PAINT, [this, entry, idx, row_bg, hover_bg, name_fg, plus_fg](wxPaintEvent& e) {
            auto* p = static_cast<wxPanel*>(e.GetEventObject());
            wxAutoBufferedPaintDC dc(p);
            wxSize sz = p->GetClientSize();
            const bool hovered = (m_hover_idx == idx);
            dc.SetBrush(wxBrush(hovered ? hover_bg : row_bg));
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.DrawRectangle(0, 0, sz.x, sz.y);

            const auto layers = texture_wall_layers(entry);
            if (!layers.empty()) {
                draw_texture_wall_layers(dc, p, wxRect(p->FromDIP(2), p->FromDIP(1),
                    sz.x - p->FromDIP(4), sz.y - p->FromDIP(2)), layers, m_colors_rgba, m_display_numbers, entry.color_hex);
                return;
            }
            dc.SetFont(GetFont());
            int x = p->FromDIP(2);
            const int sw = p->FromDIP(22);
            const int sw_r = p->FromDIP(2);
            const int y = (sz.y - sw) / 2;

            for (size_t ci = 0; ci < entry.mixed_components.size() && ci < entry.mixed_ratios.size(); ++ci) {
                if (ci > 0) {
                    dc.SetTextForeground(plus_fg);
                    wxString plus = "+";
                    wxSize psz = dc.GetTextExtent(plus);
                    dc.DrawText(plus, x, (sz.y - psz.y) / 2);
                    x += psz.x + p->FromDIP(4);
                }

                const unsigned int comp_id = entry.mixed_components[ci];
                const int comp_dialog_idx = comp_id >= 1 ? (int)comp_id - 1 : -1;
                wxColour comp_clr("#D9D9D9");
                if (comp_dialog_idx >= 0 && comp_dialog_idx < (int)m_colors_rgba.size()) {
                    const auto& c = m_colors_rgba[comp_dialog_idx];
                    comp_clr = wxColour((unsigned char)(c[0] * 255.f),
                                        (unsigned char)(c[1] * 255.f),
                                        (unsigned char)(c[2] * 255.f));
                }

                dc.SetBrush(wxBrush(comp_clr));
                dc.SetPen(*wxTRANSPARENT_PEN);
                dc.DrawRoundedRectangle(x, y, sw, sw, sw_r);
                draw_filament_swatch_border(dc, comp_clr, x, y, sw, sw, sw_r);

                wxString num = wxString::Format("%d", display_number(comp_dialog_idx));
                wxSize nsz = dc.GetTextExtent(num);
                dc.SetTextForeground(comp_clr.GetLuminance() < 0.6 ? *wxWHITE : texture_import_gray9000());
                dc.DrawText(num, x + (sw - nsz.x) / 2, y + (sw - nsz.y) / 2);
                x += sw + p->FromDIP(4);

                dc.SetTextForeground(name_fg);
                wxString pct = wxString::Format("%d%%", entry.mixed_ratios[ci]);
                wxSize psz = dc.GetTextExtent(pct);
                dc.DrawText(pct, x, (sz.y - psz.y) / 2);
                x += psz.x + p->FromDIP(4);
            }
        });

        row->Bind(wxEVT_MOTION, [this, idx](wxMouseEvent& evt) {
            if (m_hover_idx != idx) {
                m_hover_idx = idx;
                m_content->Refresh();
            }
            evt.Skip();
        });
        row->Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent& evt) {
            if (m_hover_idx != -1) {
                m_hover_idx = -1;
                m_content->Refresh();
            }
            evt.Skip();
        });
        row->Bind(wxEVT_LEFT_DOWN, [this, idx](wxMouseEvent&) {
            if (m_on_select) m_on_select(idx);
            m_closing_from_action = true;
            Dismiss();
        });

        return row;
    }

    wxScrolledWindow*                         m_content = nullptr;
    std::vector<TextureFilamentEntry>          m_entries;
    std::vector<std::array<float, 4>>          m_colors_rgba;
    std::vector<std::string>                   m_names;
    size_t                                     m_existing_count = 0;
    wxWindow*                                  m_dialog_anchor = nullptr;
    std::function<void(int)>                   m_on_select;
    std::function<void(wxColour)>              m_on_add_filament;
    std::function<void()>                      m_on_decompose_color;
    std::function<bool()>                      m_can_add_filament;
    std::function<void(bool)>                  m_on_close;
    // 1-based display number per dialog_index, mirroring the post-apply
    // sidebar ordering (ExistingPhysical, NewPhysical, ExistingMixed, NewMixed).
    std::vector<int>                           m_display_numbers;
    int                                        m_hover_idx = -1;
    bool                                       m_closing_from_action = false;
    bool                                       m_destroy_scheduled = false;

    // Returns the display number for a dialog_index, falling back to idx + 1
    // when no mapping is available (e.g. index out of range).
    int display_number(int idx) const {
        return (idx >= 0 && idx < (int)m_display_numbers.size() && m_display_numbers[idx] > 0)
            ? m_display_numbers[idx] : idx + 1;
    }
};

// ============================================================
// TexturePreviewCanvas
// ============================================================

TexturePreviewCanvas::TexturePreviewCanvas(wxWindow* parent, const wxGLAttributes& attrs)
    : wxGLCanvas(parent, attrs, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxFULL_REPAINT_ON_RESIZE)
{
    m_context = new wxGLContext(this);

    Bind(wxEVT_PAINT, &TexturePreviewCanvas::on_paint, this);
    Bind(wxEVT_SIZE,  &TexturePreviewCanvas::on_size,  this);
    Bind(wxEVT_MOUSEWHEEL,  &TexturePreviewCanvas::on_mouse, this);
    Bind(wxEVT_LEFT_DOWN,   &TexturePreviewCanvas::on_mouse, this);
    Bind(wxEVT_LEFT_UP,     &TexturePreviewCanvas::on_mouse, this);
    Bind(wxEVT_RIGHT_DOWN,  &TexturePreviewCanvas::on_mouse, this);
    Bind(wxEVT_RIGHT_UP,    &TexturePreviewCanvas::on_mouse, this);
    Bind(wxEVT_MIDDLE_DOWN, &TexturePreviewCanvas::on_mouse, this);
    Bind(wxEVT_MIDDLE_UP,   &TexturePreviewCanvas::on_mouse, this);
    Bind(wxEVT_MOTION,      &TexturePreviewCanvas::on_mouse, this);
    Bind(wxEVT_LEAVE_WINDOW, &TexturePreviewCanvas::on_mouse, this);
}

TexturePreviewCanvas::~TexturePreviewCanvas()
{
    if (m_context) {
        SetCurrent(*m_context);
        if (m_tex_id)
            glDeleteTextures(1, &m_tex_id);
        for (unsigned int id : m_gl_tex_ids)
            if (id) glDeleteTextures(1, &id);
        for (unsigned int id : {m_reset_icon_tex, m_reset_icon_hover_tex,
                                m_reset_icon_dark_tex, m_reset_icon_dark_hover_tex})
            if (id) glDeleteTextures(1, &id);
        delete m_context;
    }
}

void TexturePreviewCanvas::set_mesh_data(
    const std::vector<std::array<float, 3>>& vertices,
    const std::vector<std::array<int, 3>>&   indices)
{
    m_vertices = vertices;
    m_indices  = indices;
    update_bounding_box();
    compute_smooth_normals();
    Refresh();
}

void TexturePreviewCanvas::compute_smooth_normals()
{
    m_vertex_normals.clear();
    if (m_vertices.empty() || m_indices.empty()) return;

    m_vertex_normals.resize(m_vertices.size(), {0.f, 0.f, 0.f});

    for (const auto& face : m_indices) {
        int i0 = face[0], i1 = face[1], i2 = face[2];
        if (i0 < 0 || i0 >= (int)m_vertices.size() ||
            i1 < 0 || i1 >= (int)m_vertices.size() ||
            i2 < 0 || i2 >= (int)m_vertices.size())
            continue;

        const auto& v0 = m_vertices[i0];
        const auto& v1 = m_vertices[i1];
        const auto& v2 = m_vertices[i2];

        float nx = (v1[1]-v0[1])*(v2[2]-v0[2]) - (v1[2]-v0[2])*(v2[1]-v0[1]);
        float ny = (v1[2]-v0[2])*(v2[0]-v0[0]) - (v1[0]-v0[0])*(v2[2]-v0[2]);
        float nz = (v1[0]-v0[0])*(v2[1]-v0[1]) - (v1[1]-v0[1])*(v2[0]-v0[0]);

        m_vertex_normals[i0][0] += nx; m_vertex_normals[i0][1] += ny; m_vertex_normals[i0][2] += nz;
        m_vertex_normals[i1][0] += nx; m_vertex_normals[i1][1] += ny; m_vertex_normals[i1][2] += nz;
        m_vertex_normals[i2][0] += nx; m_vertex_normals[i2][1] += ny; m_vertex_normals[i2][2] += nz;
    }

    for (auto& n : m_vertex_normals) {
        float len = std::sqrt(n[0]*n[0] + n[1]*n[1] + n[2]*n[2]);
        if (len > 1e-8f) { n[0] /= len; n[1] /= len; n[2] /= len; }
    }
}

void TexturePreviewCanvas::set_texture_data(
    const std::vector<std::array<float, 2>>& uvs,
    const unsigned char* tex_data, int tex_w, int tex_h, int tex_channels)
{
    m_uvs = uvs;
    m_tex_w = tex_w;
    m_tex_h = tex_h;
    m_tex_channels = tex_channels;
    m_tex_dirty = true;

    size_t sz = (size_t)tex_w * tex_h * tex_channels;
    m_tex_data.assign(tex_data, tex_data + sz);
    Refresh();
}

void TexturePreviewCanvas::set_texture_render_data(
    const std::vector<std::vector<unsigned char>>& tex_pixels_rgb,
    const std::vector<int>& tex_widths,
    const std::vector<int>& tex_heights,
    const std::vector<std::array<std::array<float,2>, 3>>& face_uvs,
    const std::vector<int>& face_tex_ids)
{
    m_tex_pixels_rgb = tex_pixels_rgb;
    m_tex_widths     = tex_widths;
    m_tex_heights    = tex_heights;
    m_face_uvs       = face_uvs;
    m_face_tex_ids   = face_tex_ids;
    m_multi_tex_dirty = true;
    Refresh();
}

void TexturePreviewCanvas::upload_textures()
{
    if (!m_multi_tex_dirty) return;
    m_multi_tex_dirty = false;

    for (unsigned int id : m_gl_tex_ids)
        if (id) glDeleteTextures(1, &id);
    m_gl_tex_ids.clear();

    m_gl_tex_ids.resize(m_tex_pixels_rgb.size(), 0);
    for (size_t i = 0; i < m_tex_pixels_rgb.size(); ++i) {
        if (m_tex_pixels_rgb[i].empty() || m_tex_widths[i] <= 0 || m_tex_heights[i] <= 0)
            continue;
        GLuint tex_id = 0;
        glGenTextures(1, &tex_id);
        glBindTexture(GL_TEXTURE_2D, tex_id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, m_tex_widths[i], m_tex_heights[i],
                     0, GL_RGB, GL_UNSIGNED_BYTE, m_tex_pixels_rgb[i].data());
        m_gl_tex_ids[i] = tex_id;
    }
    glBindTexture(GL_TEXTURE_2D, 0);
}

void TexturePreviewCanvas::set_painted_mesh_data(
    const std::vector<std::array<float, 3>>& vertices,
    const std::vector<std::array<int, 3>>&   indices)
{
    m_painted_vertices = vertices;
    m_painted_indices  = indices;
    Refresh();
}

static void convert_face_colors(const std::vector<std::array<std::size_t, 3>>& src,
                                std::vector<std::array<float, 3>>& dst)
{
    dst.resize(src.size());
    for (size_t i = 0; i < src.size(); ++i)
        dst[i] = { src[i][0] / 255.f, src[i][1] / 255.f, src[i][2] / 255.f };
}

void TexturePreviewCanvas::set_face_colors(const std::vector<std::array<std::size_t, 3>>& face_colors)
{
    convert_face_colors(face_colors, m_face_colors_rgb);
    Refresh();
}

void TexturePreviewCanvas::set_original_face_colors(const std::vector<std::array<std::size_t, 3>>& face_colors)
{
    convert_face_colors(face_colors, m_original_face_colors_rgb);
    Refresh();
}

void TexturePreviewCanvas::set_filament_color_map(
    const std::map<std::array<std::size_t, 3>, std::array<float, 3>>& color_map)
{
    m_color_map = color_map;
    m_filament_colors_rgb.resize(m_face_colors_rgb.size());
    for (size_t i = 0; i < m_face_colors_rgb.size(); ++i) {
        std::array<std::size_t, 3> key = {
            (std::size_t)(m_face_colors_rgb[i][0] * 255.f + 0.5f),
            (std::size_t)(m_face_colors_rgb[i][1] * 255.f + 0.5f),
            (std::size_t)(m_face_colors_rgb[i][2] * 255.f + 0.5f)
        };
        auto it = color_map.find(key);
        if (it != color_map.end())
            m_filament_colors_rgb[i] = it->second;
        else
            m_filament_colors_rgb[i] = m_face_colors_rgb[i];
    }
    Refresh();
}

void TexturePreviewCanvas::set_render_mode(RenderMode mode)
{
    if (m_mode != mode) {
        m_mode = mode;
        Refresh();
    }
}

void TexturePreviewCanvas::set_computing_overlay(bool /*show*/)
{
    Refresh();
}

void TexturePreviewCanvas::reset_view()
{
    m_zoom  = 1.0f;
    m_rot_x = m_default_rot_x;
    m_rot_y = m_default_rot_y;
    m_pan_x = 0.0f;
    m_pan_y = 0.0f;
    Refresh();
    notify_view_changed(true);
}

TexturePreviewCanvas::ViewState TexturePreviewCanvas::get_view_state() const
{
    return {m_zoom, m_rot_x, m_rot_y, m_pan_x, m_pan_y};
}

void TexturePreviewCanvas::set_view_state(const ViewState& state)
{
    m_zoom  = state.zoom;
    m_rot_x = state.rotation_x;
    m_rot_y = state.rotation_y;
    m_pan_x = state.pan_x;
    m_pan_y = state.pan_y;
    Refresh();
}

bool TexturePreviewCanvas::notify_view_changed(bool force)
{
    const auto now = std::chrono::steady_clock::now();
    constexpr auto min_interval = std::chrono::milliseconds(16);
    if (!force && m_last_view_notification.time_since_epoch().count() != 0 &&
        now - m_last_view_notification < min_interval)
        return false;

    m_last_view_notification = now;
    if (m_view_changed_callback)
        m_view_changed_callback(get_view_state());
    return true;
}

void TexturePreviewCanvas::set_default_view(float rotation_x, float rotation_y)
{
    m_default_rot_x = rotation_x;
    m_default_rot_y = rotation_y;
    reset_view();
}

wxRect TexturePreviewCanvas::reset_overlay_rect() const
{
    wxSize sz = GetClientSize();
    const int button_size = FromDIP(40);
    const int margin = FromDIP(20);
    return wxRect(
        std::max(margin, sz.x - button_size - margin),
        std::max(margin, sz.y - button_size - margin),
        button_size,
        button_size);
}

unsigned int TexturePreviewCanvas::upload_reset_icon_texture(const std::string& icon_name)
{
    wxBitmap bmp = create_scaled_bitmap(icon_name, this, 40);
    if (!bmp.IsOk())
        return 0;

    wxImage image = bmp.ConvertToImage();
    if (!image.IsOk())
        return 0;

    const int w = image.GetWidth();
    const int h = image.GetHeight();
    const unsigned char* rgb = image.GetData();
    const unsigned char* alpha = image.HasAlpha() ? image.GetAlpha() : nullptr;
    if (!rgb || w <= 0 || h <= 0)
        return 0;

    std::vector<unsigned char> rgba((size_t)w * h * 4);
    for (int i = 0; i < w * h; ++i) {
        rgba[(size_t)i * 4 + 0] = rgb[i * 3 + 0];
        rgba[(size_t)i * 4 + 1] = rgb[i * 3 + 1];
        rgba[(size_t)i * 4 + 2] = rgb[i * 3 + 2];
        rgba[(size_t)i * 4 + 3] = alpha ? alpha[i] : 255;
    }

    GLuint tex_id = 0;
    glGenTextures(1, &tex_id);
    glBindTexture(GL_TEXTURE_2D, tex_id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    return tex_id;
}

void TexturePreviewCanvas::upload_reset_icon_textures()
{
    if (m_reset_icon_tex && m_reset_icon_hover_tex && m_reset_icon_dark_tex && m_reset_icon_dark_hover_tex)
        return;

    if (!m_reset_icon_tex)
        m_reset_icon_tex = upload_reset_icon_texture("fit_camera");
    if (!m_reset_icon_hover_tex)
        m_reset_icon_hover_tex = upload_reset_icon_texture("fit_camera_hover");
    if (!m_reset_icon_dark_tex)
        m_reset_icon_dark_tex = upload_reset_icon_texture("fit_camera_dark");
    if (!m_reset_icon_dark_hover_tex)
        m_reset_icon_dark_hover_tex = upload_reset_icon_texture("fit_camera_dark_hover");
}

bool TexturePreviewCanvas::handle_reset_overlay_mouse(wxMouseEvent& evt)
{
    if (!m_reset_overlay_visible)
        return false;

    if (evt.Leaving()) {
        if (m_reset_overlay_pressed) {
            m_reset_overlay_hovered = false;
            m_reset_overlay_pressed = false;
            SetCursor(wxCursor(wxCURSOR_ARROW));
            if (HasCapture())
                ReleaseMouse();
            Refresh();
            return true;
        }
        if (m_reset_overlay_hovered) {
            m_reset_overlay_hovered = false;
            SetCursor(wxCursor(wxCURSOR_ARROW));
            Refresh();
        }
        return false;
    }

    const bool over = reset_overlay_rect().Contains(evt.GetPosition());
    if (over != m_reset_overlay_hovered) {
        m_reset_overlay_hovered = over;
        SetCursor(wxCursor(over ? wxCURSOR_HAND : wxCURSOR_ARROW));
        Refresh();
    }

    if (m_drag_mode != DragMode::None && !m_reset_overlay_pressed)
        return false;

    if (evt.LeftDown() && over) {
        m_reset_overlay_pressed = true;
        if (!HasCapture())
            CaptureMouse();
        Refresh();
        return true;
    }

    if (evt.LeftUp() && m_reset_overlay_pressed) {
        const bool activate = over;
        m_reset_overlay_pressed = false;
        if (HasCapture())
            ReleaseMouse();
        if (activate)
            reset_view();
        else
            Refresh();
        return true;
    }

    return over;
}

void TexturePreviewCanvas::update_bounding_box()
{
    if (m_vertices.empty()) return;
    std::array<float, 3> mn = m_vertices[0], mx = m_vertices[0];
    for (const auto& v : m_vertices) {
        for (int i = 0; i < 3; ++i) {
            mn[i] = std::min(mn[i], v[i]);
            mx[i] = std::max(mx[i], v[i]);
        }
    }
    m_center = { (mn[0]+mx[0])/2, (mn[1]+mx[1])/2, (mn[2]+mx[2])/2 };
    float dx = mx[0]-mn[0], dy = mx[1]-mn[1], dz = mx[2]-mn[2];
    m_radius = std::sqrt(dx*dx + dy*dy + dz*dz) / 2.0f;
    if (m_radius < 1e-6f) m_radius = 1.0f;
}

void TexturePreviewCanvas::ensure_gl_ready()
{
    if (m_gl_initialized) return;

    const int version = gladLoaderLoadGL();
    if (version == 0) {
        BOOST_LOG_TRIVIAL(error) << "TexturePreviewCanvas: failed to init GLAD OpenGL loader";
        return;
    }
    while (glGetError() != GL_NO_ERROR) {}

    m_gl_initialized = true;

    glEnable(GL_DEPTH_TEST);
    glEnable(GL_LIGHTING);
    GLint sample_buffers = 0;
    glGetIntegerv(GL_SAMPLE_BUFFERS, &sample_buffers);
    if (sample_buffers > 0)
        glEnable(GL_MULTISAMPLE);
    glEnable(GL_COLOR_MATERIAL);
    glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
}

void TexturePreviewCanvas::apply_lighting()
{
    // Light positions are specified in eye space, just like the Prepare page's
    // Gouraud shader. This must be called while MODELVIEW is the identity.
    glEnable(GL_LIGHT0);

    if (m_prepare_page_rendering) {
        constexpr GLfloat zero[]          = {0.0f, 0.0f, 0.0f, 1.0f};
        constexpr GLfloat scene_ambient[] = {0.35f, 0.35f, 0.35f, 1.0f};
        constexpr GLfloat top_dir[]       = {-0.4574957f, 0.4574957f, 0.7624929f, 0.0f};
        constexpr GLfloat top_diffuse[]   = {0.48f, 0.48f, 0.48f, 1.0f};
        constexpr GLfloat top_specular[]  = {0.075f, 0.075f, 0.075f, 1.0f};
        constexpr GLfloat front_dir[]     = {0.6985074f, 0.1397015f, 0.6985074f, 0.0f};
        constexpr GLfloat front_diffuse[] = {0.30f, 0.30f, 0.30f, 1.0f};
        constexpr GLfloat white[]         = {1.0f, 1.0f, 1.0f, 1.0f};

        glLightModelfv(GL_LIGHT_MODEL_AMBIENT, scene_ambient);
        glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, GL_TRUE);
        glLightfv(GL_LIGHT0, GL_POSITION, top_dir);
        glLightfv(GL_LIGHT0, GL_AMBIENT, zero);
        glLightfv(GL_LIGHT0, GL_DIFFUSE, top_diffuse);
        glLightfv(GL_LIGHT0, GL_SPECULAR, top_specular);

        glEnable(GL_LIGHT1);
        glLightfv(GL_LIGHT1, GL_POSITION, front_dir);
        glLightfv(GL_LIGHT1, GL_AMBIENT, zero);
        glLightfv(GL_LIGHT1, GL_DIFFUSE, front_diffuse);
        glLightfv(GL_LIGHT1, GL_SPECULAR, zero);

        glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, white);
        glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 20.0f);
    } else {
        constexpr GLfloat scene_ambient[] = {0.2f, 0.2f, 0.2f, 1.0f};
        constexpr GLfloat light_pos[]     = {0.5f, 1.0f, 1.0f, 0.0f};
        constexpr GLfloat light_ambient[] = {0.3f, 0.3f, 0.3f, 1.0f};
        constexpr GLfloat light_diffuse[] = {0.8f, 0.8f, 0.8f, 1.0f};
        constexpr GLfloat zero[]          = {0.0f, 0.0f, 0.0f, 1.0f};

        glLightModelfv(GL_LIGHT_MODEL_AMBIENT, scene_ambient);
        glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, GL_FALSE);
        glLightfv(GL_LIGHT0, GL_POSITION, light_pos);
        glLightfv(GL_LIGHT0, GL_AMBIENT, light_ambient);
        glLightfv(GL_LIGHT0, GL_DIFFUSE, light_diffuse);
        glLightfv(GL_LIGHT0, GL_SPECULAR, zero);
        glDisable(GL_LIGHT1);
        glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, zero);
        glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 0.0f);
    }
}

void TexturePreviewCanvas::on_paint(wxPaintEvent&)
{
    wxPaintDC dc(this);
    if (!m_context) return;
    SetCurrent(*m_context);
    ensure_gl_ready();
    render();
    SwapBuffers();
}

void TexturePreviewCanvas::on_size(wxSizeEvent&)
{
    Refresh();
}

void TexturePreviewCanvas::on_mouse(wxMouseEvent& evt)
{
    if (handle_reset_overlay_mouse(evt))
        return;

    if (evt.LeftDown()) {
        m_drag_mode = DragMode::Rotate;
        m_last_mouse_pos = evt.GetPosition();
        if (!HasCapture()) CaptureMouse();
    }
    else if (evt.LeftUp()) {
        if (m_drag_mode == DragMode::Rotate) {
            m_drag_mode = DragMode::None;
            if (HasCapture()) ReleaseMouse();
        }
        notify_view_changed(true);
        Refresh();
    }
    else if (evt.RightDown()) {
        m_drag_mode = DragMode::Pan;
        m_last_mouse_pos = evt.GetPosition();
        if (!HasCapture()) CaptureMouse();
    }
    else if (evt.MiddleDown()) {
        m_drag_mode = DragMode::Pan;
        m_last_mouse_pos = evt.GetPosition();
        if (!HasCapture()) CaptureMouse();
    }
    else if (evt.RightUp() || evt.MiddleUp()) {
        if (m_drag_mode == DragMode::Pan) {
            m_drag_mode = DragMode::None;
            if (HasCapture()) ReleaseMouse();
        }
        notify_view_changed(true);
        Refresh();
    }
    else if (evt.Dragging() && m_drag_mode != DragMode::None) {
        wxPoint pos = evt.GetPosition();
        float dx = (float)(pos.x - m_last_mouse_pos.x);
        float dy = (float)(pos.y - m_last_mouse_pos.y);

        if (m_drag_mode == DragMode::Rotate) {
            m_rot_y += dx * 0.5f;
            m_rot_x += dy * 0.5f;
            m_rot_x = std::max(-89.0f, std::min(89.0f, m_rot_x));
        } else if (m_drag_mode == DragMode::Pan) {
            wxSize sz = GetClientSize();
            if (sz.x > 0)
                m_pan_x += dx / (float)sz.x * m_radius * 2.0f / m_zoom;
            if (sz.y > 0)
                m_pan_y -= dy / (float)sz.y * m_radius * 2.0f / m_zoom;
        }

        m_last_mouse_pos = pos;
        if (notify_view_changed())
            Refresh();
    }
    else if (evt.GetWheelRotation() != 0) {
        float delta = evt.GetWheelRotation() > 0 ? 1.1f : 0.9f;
        m_zoom *= delta;
        m_zoom = std::max(0.1f, std::min(20.0f, m_zoom));
        notify_view_changed(true);
        Refresh();
    }
}

void TexturePreviewCanvas::render()
{
    wxSize sz = GetClientSize();
    if (sz.x <= 0 || sz.y <= 0) return;

    wxSize viewport_sz = gl_viewport_size(this, sz);
    glViewport(0, 0, viewport_sz.x, viewport_sz.y);
    if (m_has_custom_background) {
        constexpr float channel_scale = 1.0f / 255.0f;
        glClearColor(m_background_colour.Red() * channel_scale,
                     m_background_colour.Green() * channel_scale,
                     m_background_colour.Blue() * channel_scale, 1.0f);
    } else if (is_dark()) {
        glClearColor(0.192f, 0.192f, 0.192f, 1.0f);
    } else {
        glClearColor(0.933f, 0.933f, 0.933f, 1.0f);
    }
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    float aspect = (float)viewport_sz.x / (float)viewport_sz.y;
    const float fitted_half_height = m_radius * 1.25f / m_zoom;
    const bool use_prepare_perspective = m_prepare_page_rendering
                                         && !m_orthographic_projection
                                         && m_prepare_camera_distance > 0.0f;
    float dist = use_prepare_perspective
        ? std::max(m_prepare_camera_distance, m_radius * 3.0f)
        : m_radius * 3.0f / m_zoom;
    float near_plane = dist * 0.01f;
    float far_plane  = dist * 10.0f;
    if (m_prepare_page_rendering && m_orthographic_projection) {
        const float half_width = fitted_half_height * aspect;
        glOrtho(-half_width, half_width, -fitted_half_height, fitted_half_height,
                near_plane, far_plane);
    } else {
        // Keep the Prepare page camera distance so fitting the model into this
        // smaller viewport does not exaggerate perspective distortion.
        float f = use_prepare_perspective
            ? dist / fitted_half_height
            : 1.0f / std::tan(45.0f * static_cast<float>(M_PI) / 360.0f);
        float proj[16] = {};
        proj[0]  = f / aspect;
        proj[5]  = f;
        proj[10] = (far_plane + near_plane) / (near_plane - far_plane);
        proj[11] = -1.0f;
        proj[14] = (2.0f * far_plane * near_plane) / (near_plane - far_plane);
        glMultMatrixf(proj);
    }

    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    apply_lighting();
    glTranslatef(0.0f, 0.0f, -dist);
    glTranslatef(m_pan_x, m_pan_y, 0.0f);
    glRotatef(m_rot_x, 1.0f, 0.0f, 0.0f);
    glRotatef(m_rot_y, 0.0f, 1.0f, 0.0f);
    glTranslatef(-m_center[0], -m_center[1], -m_center[2]);

    render_mesh();
    render_reset_overlay(sz, viewport_sz);
}

void TexturePreviewCanvas::render_reset_overlay(const wxSize& logical_size, const wxSize& viewport_size)
{
    if (!m_reset_overlay_visible || logical_size.x <= 0 || logical_size.y <= 0 ||
        viewport_size.x <= 0 || viewport_size.y <= 0)
        return;

    upload_reset_icon_textures();

    const unsigned int tex_id = is_dark()
        ? (m_reset_overlay_hovered ? m_reset_icon_dark_hover_tex : m_reset_icon_dark_tex)
        : (m_reset_overlay_hovered ? m_reset_icon_hover_tex : m_reset_icon_tex);
    if (!tex_id)
        return;

    wxRect rc = reset_overlay_rect();
    const float sx = (float)viewport_size.x / (float)logical_size.x;
    const float sy = (float)viewport_size.y / (float)logical_size.y;
    const float x0 = rc.GetLeft() * sx;
    const float y0 = rc.GetTop() * sy;
    const float x1 = (rc.GetLeft() + rc.GetWidth()) * sx;
    const float y1 = (rc.GetTop() + rc.GetHeight()) * sy;
    const float alpha = m_reset_overlay_hovered ? 1.0f : 0.78f;

    glPushAttrib(GL_ENABLE_BIT | GL_COLOR_BUFFER_BIT | GL_TEXTURE_BIT | GL_DEPTH_BUFFER_BIT);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_LIGHTING);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, tex_id);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);

    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glLoadIdentity();
    glOrtho(0.0, viewport_size.x, viewport_size.y, 0.0, -1.0, 1.0);

    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    glLoadIdentity();

    glColor4f(1.0f, 1.0f, 1.0f, alpha);
    glBegin(GL_QUADS);
        glTexCoord2f(0.0f, 0.0f); glVertex2f(x0, y0);
        glTexCoord2f(1.0f, 0.0f); glVertex2f(x1, y0);
        glTexCoord2f(1.0f, 1.0f); glVertex2f(x1, y1);
        glTexCoord2f(0.0f, 1.0f); glVertex2f(x0, y1);
    glEnd();

    glPopMatrix();
    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode(GL_MODELVIEW);

    glBindTexture(GL_TEXTURE_2D, 0);
    glPopAttrib();
}

void TexturePreviewCanvas::render_textured_original()
{
    if (m_vertices.empty() || m_indices.empty()) return;
    if (m_face_uvs.empty() || m_face_tex_ids.empty()) return;
    if (m_face_uvs.size() != m_indices.size()) return;

    upload_textures();

    const bool has_smooth = !m_prepare_page_rendering
                            && (m_vertex_normals.size() == m_vertices.size());

    // Group faces by texture id for batch rendering
    std::map<int, std::vector<size_t>> tex_groups;
    for (size_t fi = 0; fi < m_indices.size(); ++fi) {
        int tid = (fi < m_face_tex_ids.size()) ? m_face_tex_ids[fi] : -1;
        tex_groups[tid].push_back(fi);
    }

    glEnable(GL_LIGHTING);
    glColor3f(1.0f, 1.0f, 1.0f);

    for (const auto& [tid, face_list] : tex_groups) {
        bool tex_bound = false;
        if (tid >= 0 && tid < (int)m_gl_tex_ids.size() && m_gl_tex_ids[tid] != 0) {
            glEnable(GL_TEXTURE_2D);
            glBindTexture(GL_TEXTURE_2D, m_gl_tex_ids[tid]);
            tex_bound = true;
        } else {
            glDisable(GL_TEXTURE_2D);
        }

        glBegin(GL_TRIANGLES);
        for (size_t fi : face_list) {
            const auto& face = m_indices[fi];
            const auto& uvs  = m_face_uvs[fi];

            if (!tex_bound) {
                if (fi < m_original_face_colors_rgb.size())
                    glColor3fv(m_original_face_colors_rgb[fi].data());
                else
                    glColor3f(0.7f, 0.7f, 0.7f);
            }

            for (int vi = 0; vi < 3; ++vi) {
                int idx = face[vi];
                if (idx < 0 || idx >= (int)m_vertices.size()) continue;

                if (has_smooth) {
                    glNormal3fv(m_vertex_normals[idx].data());
                } else if (vi == 0) {
                    const auto& v0 = m_vertices[face[0]];
                    const auto& v1 = m_vertices[face[1]];
                    const auto& v2 = m_vertices[face[2]];
                    float nx = (v1[1]-v0[1])*(v2[2]-v0[2]) - (v1[2]-v0[2])*(v2[1]-v0[1]);
                    float ny = (v1[2]-v0[2])*(v2[0]-v0[0]) - (v1[0]-v0[0])*(v2[2]-v0[2]);
                    float nz = (v1[0]-v0[0])*(v2[1]-v0[1]) - (v1[1]-v0[1])*(v2[0]-v0[0]);
                    float len = std::sqrt(nx*nx + ny*ny + nz*nz);
                    if (len > 1e-8f) { nx /= len; ny /= len; nz /= len; }
                    glNormal3f(nx, ny, nz);
                }

                if (tex_bound)
                    glTexCoord2fv(uvs[vi].data());
                glVertex3fv(m_vertices[idx].data());
            }
        }
        glEnd();
    }

    glDisable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, 0);
}

void TexturePreviewCanvas::render_mesh()
{
    if (m_vertices.empty() || m_indices.empty()) return;

    // Original mode with texture data: use proper texture mapping
    if (m_mode == RenderMode::Original && !m_face_uvs.empty()) {
        render_textured_original();
        return;
    }

    // For Multi-Color / FilamentMap, use the painted (remeshed) geometry if available;
    // the face color arrays match the painted mesh, not the original mesh.
    const bool use_painted = (m_mode != RenderMode::Original)
                             && !m_painted_vertices.empty()
                             && !m_painted_indices.empty();

    const auto& verts   = use_painted ? m_painted_vertices : m_vertices;
    const auto& faces   = use_painted ? m_painted_indices  : m_indices;

    const std::vector<std::array<float, 3>>* colors_ptr = nullptr;
    if (m_mode == RenderMode::Original && !m_original_face_colors_rgb.empty()
        && m_original_face_colors_rgb.size() == m_indices.size()) {
        colors_ptr = &m_original_face_colors_rgb;
    } else if (m_mode == RenderMode::FilamentMap && !m_filament_colors_rgb.empty()
               && m_filament_colors_rgb.size() == faces.size()) {
        colors_ptr = &m_filament_colors_rgb;
    } else if (!m_face_colors_rgb.empty() && m_face_colors_rgb.size() == faces.size()) {
        colors_ptr = &m_face_colors_rgb;
    }

    // Use smooth normals for the original mesh when available
    const bool has_smooth = !m_prepare_page_rendering
                            && !use_painted
                            && (m_vertex_normals.size() == m_vertices.size());

    glDisable(GL_TEXTURE_2D);
    glEnable(GL_LIGHTING);

    glBegin(GL_TRIANGLES);
    for (size_t fi = 0; fi < faces.size(); ++fi) {
        if (colors_ptr)
            glColor3fv((*colors_ptr)[fi].data());
        else
            glColor3f(0.7f, 0.7f, 0.7f);

        const auto& face = faces[fi];
        for (int vi = 0; vi < 3; ++vi) {
            int idx = face[vi];
            if (idx < 0 || idx >= (int)verts.size()) continue;

            if (has_smooth && idx < (int)m_vertex_normals.size()) {
                glNormal3fv(m_vertex_normals[idx].data());
            } else if (vi == 0) {
                const auto& v0 = verts[face[0]];
                const auto& v1 = verts[face[1]];
                const auto& v2 = verts[face[2]];
                float nx = (v1[1]-v0[1])*(v2[2]-v0[2]) - (v1[2]-v0[2])*(v2[1]-v0[1]);
                float ny = (v1[2]-v0[2])*(v2[0]-v0[0]) - (v1[0]-v0[0])*(v2[2]-v0[2]);
                float nz = (v1[0]-v0[0])*(v2[1]-v0[1]) - (v1[1]-v0[1])*(v2[0]-v0[0]);
                float len = std::sqrt(nx*nx + ny*ny + nz*nz);
                if (len > 1e-8f) { nx /= len; ny /= len; nz /= len; }
                glNormal3f(nx, ny, nz);
            }

            glVertex3fv(verts[idx].data());
        }
    }
    glEnd();
}


// ============================================================
// TextureImportDialog
// ============================================================

wxBEGIN_EVENT_TABLE(TextureImportDialog, StyledDialog)
    EVT_BUTTON(TextureImportDialog::ID_COLOR_4,    TextureImportDialog::on_color_preset_clicked)
    EVT_BUTTON(TextureImportDialog::ID_COLOR_8,    TextureImportDialog::on_color_preset_clicked)
    EVT_BUTTON(TextureImportDialog::ID_COLOR_16,   TextureImportDialog::on_color_preset_clicked)
    EVT_BUTTON(TextureImportDialog::ID_COLOR_AUTO,  TextureImportDialog::on_color_preset_clicked)
    EVT_BUTTON(TextureImportDialog::ID_BTN_APPLY,   TextureImportDialog::on_apply_clicked)
    EVT_BUTTON(TextureImportDialog::ID_BTN_SKIP,    TextureImportDialog::on_skip_clicked)
    EVT_BUTTON(wxID_OK,                              TextureImportDialog::on_ok_clicked)
wxEND_EVENT_TABLE()

TextureImportDialog::TextureImportDialog(
    wxWindow*                        parent,
    const Slic3r::TexturedMesh&      textured_mesh,
    const std::vector<TextureFilamentEntry>& filament_entries,
    std::function<bool()>            initial_cancel_callback,
    std::function<bool(int)>         initial_progress_callback,
    bool                             allow_double_wall)
    : StyledDialog(parent, wxID_ANY, _L("Import Model"), wxDefaultPosition, wxDefaultSize,
                   (wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER) & ~(wxMINIMIZE_BOX | wxMAXIMIZE_BOX))
    , m_textured_mesh(textured_mesh)
    , m_filament_entries(filament_entries)
    , m_allow_double_wall(allow_double_wall)
    , m_initial_cancel_callback(std::move(initial_cancel_callback))
    , m_initial_progress_callback(std::move(initial_progress_callback))
{
    for (TextureAutoMixMode mode : kAutoMixModeOrder) {
        if (m_allow_double_wall || !is_double_wall_auto_mix_mode(mode))
            m_available_auto_mix_modes.push_back(mode);
    }

    m_filament_colors_rgba.reserve(m_filament_entries.size());
    m_filament_color_strs.reserve(m_filament_entries.size());
    m_filament_names.reserve(m_filament_entries.size());
    for (size_t i = 0; i < m_filament_entries.size(); ++i) {
        auto& entry = m_filament_entries[i];
        entry.dialog_index = (int)i;
        entry.color_hex = texture_normalize_color_hex(entry.color_hex);
        if (texture_entry_is_physical(entry.kind)) {
            std::string material = texture_preset_family(entry.preset_name);
            const auto* bundle = wxGetApp().preset_bundle;
            if (entry.kind == TextureFilamentKind::ExistingPhysical && bundle != nullptr &&
                entry.project_config_index < bundle->filament_presets.size())
                material = texture_preset_family(bundle->filament_presets[entry.project_config_index]);
            if (material.empty())
                material = entry.type;
            // These entries are dialog-owned copies; existing project slots are
            // only referenced by ID on acceptance, never overwritten by this color.
            entry.color_hex = BaseColorSpectra::display_color_hex(entry.color_hex, material);
            entry.matching_color_hex = entry.color_hex;
        }
        if (entry.name.empty())
            entry.name = "Filament " + std::to_string(i + 1);
        m_filament_color_strs.push_back(entry.color_hex);
        m_filament_names.push_back(entry.name);
        m_filament_colors_rgba.push_back(parse_color_string(entry.color_hex));
    }

    m_existing_filament_count = m_filament_colors_rgba.size();
    m_default_virtual_filament_preset_name = resolve_default_virtual_filament_preset_name();

    Bind(EVT_TEXTURE_COMPUTE_DONE,     &TextureImportDialog::on_computation_complete, this);
    Bind(EVT_TEXTURE_COMPUTE_PROGRESS, &TextureImportDialog::on_computation_progress, this);
    Bind(EVT_TEXTURE_COMPUTE_ERROR,    &TextureImportDialog::on_computation_error,    this);
    Bind(EVT_TEXTURE_MESH_REPAIR_DECISION, &TextureImportDialog::on_mesh_repair_decision_required, this);

    wxGetApp().UpdateDlgDarkUI(this);
    build_ui();
    update_layout_metrics();
#ifdef __WXMSW__
    // DPIAware defers its callback until move end, but wxMSW has already
    // scaled the fonts. Keep the controls in sync during the drag, too.
    Bind(wxEVT_DPI_CHANGED, [this](wxDPIChangedEvent& event) {
        event.Skip();
        on_dpi_changed(wxRect());
    });
#endif
    CenterOnParent();

    m_preview_canvas->set_mesh_data(m_textured_mesh.vertices, m_textured_mesh.indices);

    // Pre-computed face colors (OBJ vertex colors / MTL face colors):
    // use them directly as the Original preview, skip texture decode.
    if (!m_textured_mesh.precomputed_face_colors.empty()) {
        m_preview_canvas->set_original_face_colors(m_textured_mesh.precomputed_face_colors);
    } else if (!m_textured_mesh.textures.empty()) {
        std::vector<std::vector<unsigned char>> tex_pixels_rgb;
        std::vector<int> tex_widths, tex_heights;
        tex_pixels_rgb.reserve(m_textured_mesh.textures.size());
        tex_widths.reserve(m_textured_mesh.textures.size());
        tex_heights.reserve(m_textured_mesh.textures.size());

        for (const auto& ti : m_textured_mesh.textures) {
            std::vector<unsigned char> bgr_pixels;
            int w = 0, h = 0;
            if (Slic3r::decode_texture_to_pixels(ti, bgr_pixels, w, h) && !bgr_pixels.empty()) {
                // Convert BGR to RGB for OpenGL
                for (size_t p = 0; p < bgr_pixels.size(); p += 3)
                    std::swap(bgr_pixels[p], bgr_pixels[p + 2]);
                tex_pixels_rgb.push_back(std::move(bgr_pixels));
            } else {
                tex_pixels_rgb.push_back({});
            }
            tex_widths.push_back(w);
            tex_heights.push_back(h);
        }

        const size_t nf = m_textured_mesh.indices.size();
        const bool has_mapping = !m_textured_mesh.material_texture_map.empty();

        // Build per-face UV array
        std::vector<std::array<std::array<float,2>, 3>> face_uvs(nf);
        for (size_t fi = 0; fi < nf; ++fi) {
            if (m_textured_mesh.has_face_uvs()) {
                const auto& ui = m_textured_mesh.uv_indices[fi];
                for (int vi = 0; vi < 3; ++vi) {
                    int idx = ui[vi];
                    if (idx >= 0 && static_cast<size_t>(idx) < m_textured_mesh.uv_coords.size())
                        face_uvs[fi][vi] = m_textured_mesh.uv_coords[idx];
                    else
                        face_uvs[fi][vi] = {0.f, 0.f};
                }
            } else if (!m_textured_mesh.uvs.empty()) {
                const auto& face = m_textured_mesh.indices[fi];
                for (int vi = 0; vi < 3; ++vi) {
                    int idx = face[vi];
                    if (idx >= 0 && static_cast<size_t>(idx) < m_textured_mesh.uvs.size())
                        face_uvs[fi][vi] = m_textured_mesh.uvs[idx];
                    else
                        face_uvs[fi][vi] = {0.f, 0.f};
                }
            }
        }

        // Build per-face texture index
        std::vector<int> face_tex_ids(nf, 0);
        for (size_t fi = 0; fi < nf; ++fi) {
            int mat_idx = (fi < m_textured_mesh.material_ids.size())
                          ? m_textured_mesh.material_ids[fi] : -1;
            if (has_mapping && mat_idx >= 0
                && static_cast<size_t>(mat_idx) < m_textured_mesh.material_texture_map.size())
                face_tex_ids[fi] = m_textured_mesh.material_texture_map[mat_idx];
            else if (!tex_pixels_rgb.empty())
                face_tex_ids[fi] = 0;
            else
                face_tex_ids[fi] = -1;
        }

        m_preview_canvas->set_texture_render_data(
            tex_pixels_rgb, tex_widths, tex_heights, face_uvs, face_tex_ids);

        // Still sample per-face colors as fallback
        std::vector<std::array<std::size_t, 3>> orig_colors;
        if (Slic3r::sample_original_face_colors(m_textured_mesh, orig_colors))
            m_preview_canvas->set_original_face_colors(orig_colors);
    }

    set_state(TextureImportState::Idle);
}

TextureImportDialog::~TextureImportDialog()
{
    dismiss_filament_popup();
    m_cancel_flag = true;
    if (m_worker && m_worker->joinable())
        m_worker->join();
}

int TextureImportDialog::ShowModal()
{
    if (m_state == TextureImportState::Idle && m_painted.face_colors.empty()) {
        start_computation(true, true);

        while (m_initial_computation_pending) {
            if (auto* event_loop = wxEventLoopBase::GetActive())
                event_loop->Yield();
            else
                wxYield();
            if (m_progress_dlg && m_progress_dlg->WasCancelled())
                m_cancel_flag = true;
            if (m_initial_cancel_callback && m_initial_cancel_callback())
                m_cancel_flag = true;
            wxMilliSleep(10);
        }

        if (m_worker && m_worker->joinable())
            m_worker->join();
        m_worker.reset();

        if (m_initial_computation_cancelled || m_initial_computation_failed)
            return wxID_CANCEL;
    }

    ScopedInteractiveBusyCursorSuspender busy_cursor_suspender;
    return StyledDialog::ShowModal();
}

void TextureImportDialog::build_ui()
{
    SetBackgroundColour(DialogStyle::Surface());
    SetForegroundColour(DialogStyle::Text());

    auto* root = new wxBoxSizer(wxVERTICAL);
    auto* content = new wxBoxSizer(wxHORIZONTAL);
    build_preview_panel(this, content);

    // Keep the controls at their measured width. The preview takes the extra
    // space so a minimum width in the sidebar cannot enlarge both columns.
    m_right_sizer = new wxBoxSizer(wxVERTICAL);
    build_params_panel(this, m_right_sizer);
    build_mapping_panel(this, m_right_sizer);
    content->Add(m_right_sizer, 0, wxEXPAND | wxLEFT, FromDIP(8));
    root->Add(content, 1, wxEXPAND | wxALL, FromDIP(8));
    build_bottom_buttons(root);
    SetDialogContentSizer(root, true, HeaderSize::Compact);
    Bind(wxEVT_MOUSEWHEEL, &TextureImportDialog::dismiss_filament_popup_on_wheel, this);
}

void TextureImportDialog::build_preview_panel(wxWindow* parent, wxSizer* sizer)
{
    wxColour preview_bg = dark_or(wxColour(238, 238, 238), wxColour(0x31, 0x31, 0x31));
    wxColour preview_bd = dark_or(wxColour(206, 206, 206), wxColour(0x54, 0x54, 0x5B));

    wxPanel* preview_container = new wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
    preview_container->SetBackgroundColour(preview_bg);
    preview_container->SetBackgroundStyle(wxBG_STYLE_PAINT);
    preview_container->Bind(wxEVT_PAINT, [preview_bg, preview_bd](wxPaintEvent& e) {
        auto* p = static_cast<wxPanel*>(e.GetEventObject());
        wxAutoBufferedPaintDC dc(p);
        wxSize sz = p->GetClientSize();
        dc.SetBrush(wxBrush(p->GetParent()->GetBackgroundColour()));
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.DrawRectangle(0, 0, sz.x, sz.y);
        dc.SetBrush(wxBrush(preview_bg));
        dc.SetPen(wxPen(preview_bd, 1));
        dc.DrawRoundedRectangle(0, 0, sz.x, sz.y, p->FromDIP(4));
    });

    wxBoxSizer* container_sizer = new wxBoxSizer(wxVERTICAL);

    wxGLAttributes canvas_attrs;
    canvas_attrs.PlatformDefaults().RGBA().DoubleBuffer().Depth(24).EndList();
    m_preview_canvas = new TexturePreviewCanvas(preview_container, canvas_attrs);
    container_sizer->Add(m_preview_canvas, 1, wxEXPAND | wxALL, FromDIP(1));

    preview_container->SetSizer(container_sizer);
    sizer->Add(preview_container, 1, wxEXPAND);

    m_tab_panel = new wxPanel(preview_container, wxID_ANY);
    m_tab_panel->SetBackgroundColour(preview_bg);

    m_btn_view_original   = new Button(m_tab_panel, _L("Original Texture"));
    m_btn_view_original->SetId(ID_VIEW_ORIGINAL);
    m_btn_view_multicolor = new Button(m_tab_panel, _L("Multi-Color"));
    m_btn_view_multicolor->SetId(ID_VIEW_MULTICOLOR);

    DialogStyle::StyleToggleAction(*m_btn_view_original);
    DialogStyle::StyleToggleAction(*m_btn_view_multicolor);
    m_btn_view_original->SetToolTip(_L("Your input texture model"));
    m_btn_view_multicolor->SetToolTip(_L("Processed multi-color model"));

    wxBoxSizer* tab_sizer = new wxBoxSizer(wxHORIZONTAL);
    tab_sizer->Add(m_btn_view_original,   0, wxRIGHT, FromDIP(8));
    tab_sizer->Add(m_btn_view_multicolor, 0);
    m_tab_panel->SetSizer(tab_sizer);
    m_tab_panel->Fit();

    m_btn_view_multicolor->Hide();

    auto preview_original = [this](wxMouseEvent& e) {
        if (m_preview_canvas) {
            m_preview_canvas->set_render_mode(TexturePreviewCanvas::RenderMode::Original);
            highlight_view_button(0);
        }
        e.Skip();
    };
    auto preview_multicolor = [this](wxMouseEvent& e) {
        if (m_preview_canvas) {
            m_preview_canvas->set_render_mode(TexturePreviewCanvas::RenderMode::MultiColor);
            highlight_view_button(1);
        }
        e.Skip();
    };
    auto restore_filament_if_outside = [this](wxMouseEvent& e) {
        if (m_preview_canvas && m_tab_panel) {
            wxWindow* event_window = wxDynamicCast(e.GetEventObject(), wxWindow);
            wxPoint screen_pos = event_window ? event_window->ClientToScreen(e.GetPosition()) : wxGetMousePosition();
            wxPoint panel_pos = m_tab_panel->ScreenToClient(screen_pos);
            if (!m_tab_panel->GetClientRect().Contains(panel_pos)) {
                const bool mapping_ready = (m_state == TextureImportState::Ready);
                m_preview_canvas->set_render_mode(mapping_ready ? TexturePreviewCanvas::RenderMode::FilamentMap :
                                                            TexturePreviewCanvas::RenderMode::Original);
                highlight_view_button(-1);
            }
        }
        e.Skip();
    };

    m_btn_view_original->Bind(wxEVT_ENTER_WINDOW, preview_original);
    m_btn_view_multicolor->Bind(wxEVT_ENTER_WINDOW, preview_multicolor);
    m_btn_view_original->Bind(wxEVT_LEAVE_WINDOW, restore_filament_if_outside);
    m_btn_view_multicolor->Bind(wxEVT_LEAVE_WINDOW, restore_filament_if_outside);
    m_tab_panel->Bind(wxEVT_LEAVE_WINDOW, restore_filament_if_outside);

    preview_container->Bind(wxEVT_SIZE, [this](wxSizeEvent& e) {
        e.Skip();
        position_preview_buttons();
    });
}

void TextureImportDialog::position_preview_buttons()
{
    m_tab_panel->Fit();
    const int margin = FromDIP(8);
    const int x = m_tab_panel->GetParent()->GetClientSize().x - m_tab_panel->GetSize().x - margin;
    m_tab_panel->SetPosition(wxPoint(std::max(margin, x), margin));
    m_tab_panel->Raise();
}

static wxPanel* create_texture_panel(wxWindow* parent)
{
    auto* panel = new wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxFULL_REPAINT_ON_RESIZE);
    panel->SetBackgroundColour(DialogStyle::Surface());
    panel->SetBackgroundStyle(wxBG_STYLE_PAINT);
    panel->Bind(wxEVT_PAINT, [panel](wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(panel);
        dc.SetBackground(wxBrush(panel->GetBackgroundColour()));
        dc.Clear();
        dc.SetPen(wxPen(DialogStyle::Divider()));
        dc.SetBrush(*wxTRANSPARENT_BRUSH);
        dc.DrawRoundedRectangle(panel->GetClientRect(), panel->FromDIP(4));
    });
    return panel;
}

void TextureImportDialog::build_params_panel(wxWindow* parent, wxSizer* sizer)
{
    wxSizer* outer_sizer = sizer;
    auto* panel = create_texture_panel(parent);
    parent = panel;
    wxBoxSizer* content_sizer = new wxBoxSizer(wxVERTICAL);
    sizer = content_sizer;

    const wxColour label_fg = DialogStyle::Text();

    wxBoxSizer* color_header_sizer = new wxBoxSizer(wxHORIZONTAL);
    wxStaticText* lbl_colors = new wxStaticText(parent, wxID_ANY, _L("Color Count"));
    lbl_colors->SetForegroundColour(label_fg);
    lbl_colors->SetFont(::Label::Body_14);
    color_header_sizer->Add(lbl_colors, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    wxStaticText* lbl_tip = new wxStaticText(parent, wxID_ANY, wxString::Format("(<=%d)", int(max_filament_count())));
    lbl_tip->SetForegroundColour(wxColour(0xFF, 0x6F, 0x00));
    lbl_tip->SetFont(::Label::Body_12);
    color_header_sizer->Add(lbl_tip, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));

    m_btn_color_4    = new Button(parent, "4");
    m_btn_color_4->SetId(ID_COLOR_4);
    m_btn_color_8    = new Button(parent, "8");
    m_btn_color_8->SetId(ID_COLOR_8);
    m_btn_color_16   = new Button(parent, "16");
    m_btn_color_16->SetId(ID_COLOR_16);
    m_btn_color_auto = new Button(parent, _L("Auto"));
    m_btn_color_auto->SetId(ID_COLOR_AUTO);

    for (Button* btn : {m_btn_color_4, m_btn_color_8, m_btn_color_16})
        DialogStyle::StyleToggleAction(*btn);

    update_color_count_preset_buttons();
    color_header_sizer->AddStretchSpacer();
    color_header_sizer->Add(m_btn_color_4,  0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    color_header_sizer->Add(m_btn_color_8,  0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    color_header_sizer->Add(m_btn_color_16, 0, wxALIGN_CENTER_VERTICAL);

    //wxBoxSizer* color_slider_sizer = new wxBoxSizer(wxHORIZONTAL);
    //m_color_slider = new GreenSlider(parent, m_param_color_count, 1, (int)max_filament_count());
    m_color_spin = new SpinInput(parent, wxString::Format("%d", m_param_color_count),
                                 wxEmptyString, wxDefaultPosition,
                                 wxSize(FromDIP(70), FromDIP(30)),
                                 wxTE_PROCESS_ENTER, 1, (int)max_filament_count(), m_param_color_count);

    //m_color_slider->Bind(wxEVT_SLIDER, &TextureImportDialog::on_color_slider_changed, this);
    m_color_spin->Bind(wxEVT_SPINCTRL, &TextureImportDialog::on_color_spin_changed, this);
    m_color_spin->Bind(EVT_SPINCTRL_TEXT, &TextureImportDialog::on_color_spin_text_changed, this);
    m_color_spin->SetFont(::Label::Body_14);

    //color_slider_sizer->Add(m_color_slider, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(4));
    color_header_sizer->Add(m_color_spin, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(10));
    //sizer->Add(color_slider_sizer, 0, wxEXPAND | wxBOTTOM, FromDIP(8));
    sizer->Add(color_header_sizer, 0, wxEXPAND | wxBOTTOM, FromDIP(14));

    wxBoxSizer* smooth_sizer = new wxBoxSizer(wxHORIZONTAL);
    wxStaticText* lbl_smooth = new wxStaticText(parent, wxID_ANY, _L("Smooth Level"));
    lbl_smooth->SetForegroundColour(label_fg);
    lbl_smooth->SetFont(::Label::Body_14);
    smooth_sizer->Add(lbl_smooth, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    lbl_tip = new wxStaticText(parent, wxID_ANY, "(<=10)");
    lbl_tip->SetForegroundColour(wxColour(0xFF, 0x6F, 0x00));
    lbl_tip->SetFont(::Label::Body_12);
    smooth_sizer->Add(lbl_tip, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));

    //m_smooth_slider = new GreenSlider(parent, m_param_smooth, 0, 10);
    m_smooth_spin = new SpinInput(parent, wxString::Format("%d", m_param_smooth),
                                  wxEmptyString, wxDefaultPosition,
                                  wxSize(FromDIP(70), FromDIP(30)),
                                  wxTE_PROCESS_ENTER, 0, 10, m_param_smooth);

    //m_smooth_slider->Bind(wxEVT_SLIDER, &TextureImportDialog::on_smooth_slider_changed, this);
    m_smooth_spin->Bind(wxEVT_SPINCTRL, &TextureImportDialog::on_smooth_spin_changed, this);
    m_smooth_spin->Bind(EVT_SPINCTRL_TEXT, &TextureImportDialog::on_smooth_spin_text_changed, this);

    //smooth_sizer->Add(m_smooth_slider, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(4));
    smooth_sizer->AddStretchSpacer();
    smooth_sizer->Add(m_smooth_spin, 0, wxALIGN_CENTER_VERTICAL);
    sizer->Add(smooth_sizer, 0, wxEXPAND | wxBOTTOM, FromDIP(14));

    m_btn_apply = new Button(parent, _L("Apply"));
    m_btn_apply->SetId(ID_BTN_APPLY);

    DialogStyle::StyleAction(*m_btn_color_auto);
    DialogStyle::StyleAction(*m_btn_apply);

    // Defer attaching the Auto/Apply tooltips until the dialog has actually
    // been shown. On macOS, AppKit creates NSTrackingArea and dispatches a
    // synthetic mouseEntered: as soon as the window first becomes visible,
    // which would otherwise pop the native tooltip without the user actually
    // hovering when the cursor happens to land on these buttons as the dialog
    // appears.
    Bind(wxEVT_SHOW, [this](wxShowEvent& e) {
        e.Skip();
        if (!e.IsShown() || m_initial_tooltips_set)
            return;
        m_initial_tooltips_set = true;
        CallAfter([this]() {
            if (m_btn_color_auto)
                m_btn_color_auto->SetToolTip(_L("Automatically determine the optimal color count only and recompute filament mapping"));
            if (m_btn_apply)
                m_btn_apply->SetToolTip(_L("Convert texture to painting using the specified color count and smooth level"));
        });
    });

    wxBoxSizer* apply_sizer = new wxBoxSizer(wxHORIZONTAL);
    apply_sizer->Add(m_btn_color_auto, 1, wxEXPAND);
    apply_sizer->AddSpacer(FromDIP(12));
    apply_sizer->Add(m_btn_apply, 1, wxEXPAND);
    sizer->Add(apply_sizer, 0, wxEXPAND | wxBOTTOM, FromDIP(2));

    m_hint_label = new wxStaticText(parent, wxID_ANY, wxEmptyString);
    m_hint_label->SetForegroundColour(wxColour(0xFF, 0x6F, 0x00));
    m_hint_label->SetFont(texture_import_section_title_font(parent));
    m_hint_label->Hide();
    sizer->Add(m_hint_label, 0, wxEXPAND | wxRESERVE_SPACE_EVEN_IF_HIDDEN | wxBOTTOM, FromDIP(8));

    auto* panel_sizer = new wxBoxSizer(wxVERTICAL);
    panel_sizer->Add(content_sizer, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));
    panel->SetSizer(panel_sizer);
    outer_sizer->Add(panel, 0, wxEXPAND | wxBOTTOM, FromDIP(8));
}

void TextureImportDialog::build_mapping_panel(wxWindow* parent, wxSizer* sizer)
{
    wxSizer* outer_sizer = sizer;
    auto* panel = create_texture_panel(parent);
    parent = panel;
    wxBoxSizer* content_sizer = new wxBoxSizer(wxVERTICAL);
    sizer = content_sizer;

    wxBoxSizer* header_sizer = new wxBoxSizer(wxHORIZONTAL);

    wxStaticText* lbl_mapping = new wxStaticText(parent, wxID_ANY, _L("Filament Mapping"));
    lbl_mapping->SetForegroundColour(DialogStyle::Text());
    lbl_mapping->SetFont(::Label::Body_14);
    header_sizer->Add(lbl_mapping, 0, wxALIGN_CENTER_VERTICAL);

    m_btn_mix_reset = new Button(parent, "", "revert_btn", wxBORDER_NONE, 16);
    m_btn_mix_reset->SetCanFocus(false);
    m_btn_mix_reset->SetBackgroundColor(StateColor(DialogStyle::Surface()));
    m_btn_mix_reset->SetBorderColor(StateColor());
    m_btn_mix_reset->UseToolbarButtonFeedback();
    m_btn_mix_reset->SetToolTip(_L("Reset filament mapping to the state before one-click mixing"));
    m_btn_mix_reset->Bind(wxEVT_BUTTON, [this](wxCommandEvent& evt) {
        reset_auto_mix();
        evt.Skip();
    });
    m_btn_mix_reset->Hide();
    header_sizer->Add(m_btn_mix_reset, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(6));

    m_combo_auto_mix = new ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition,
                                  wxSize(FromDIP(178), FromDIP(28)), 0, nullptr, wxCB_READONLY);
    m_combo_auto_mix->SetToolTip(_L("Choose the one-click auto-mix mode for texture color import"));
    m_combo_auto_mix->SetFont(::Label::Body_12);
    for (TextureAutoMixMode mode : m_available_auto_mix_modes)
        m_combo_auto_mix->Append(auto_mix_mode_label(mode));
    m_combo_auto_mix->SetSelection(auto_mix_mode_selection(m_auto_mix_mode, m_available_auto_mix_modes));
    // Let the standard drop-down fit long translations independently of the sidebar.
    auto& drop = m_combo_auto_mix->GetDropDown();
    drop.SetUseContentWidth(true);
    drop.SetMaxVisibleItems(int(m_available_auto_mix_modes.size()));
    m_combo_auto_mix->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& evt) {
        const int selection = evt.GetSelection();
        if (selection >= 0 && size_t(selection) < m_available_auto_mix_modes.size())
            set_auto_mix_mode(m_available_auto_mix_modes[size_t(selection)]);
        evt.Skip();
    });
    header_sizer->Add(m_combo_auto_mix, 1, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));

    sizer->Add(header_sizer, 0, wxEXPAND | wxBOTTOM, FromDIP(8));

    m_mapping_scroll = new DialogStyle::ScrollView(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                                    wxBORDER_NONE | wxVSCROLL);
    m_mapping_scroll->SetBackgroundColour(panel->GetBackgroundColour());
    m_mapping_scroll->Bind(wxEVT_MOUSEWHEEL, &TextureImportDialog::dismiss_filament_popup_on_wheel, this);

    m_mapping_sizer = new wxBoxSizer(wxVERTICAL);
    m_mapping_scroll->SetSizer(m_mapping_sizer);

    sizer->Add(DialogStyle::ScrollArea(*m_mapping_scroll), 1, wxEXPAND | wxBOTTOM, FromDIP(8));

    m_auto_merge_cb = new wxCheckBox(parent, wxID_ANY, _L("Auto-merge same filament"));
    m_auto_merge_cb->SetToolTip(_L("Automatically merge identical filaments into existing filaments in the project"));
    m_auto_merge_cb->SetForegroundColour(DialogStyle::Text());
    m_auto_merge_cb->SetValue(true);
    m_auto_merge_cb->Bind(wxEVT_CHECKBOX, &TextureImportDialog::on_auto_merge_toggled, this);
    sizer->Add(m_auto_merge_cb, 0, wxEXPAND | wxBOTTOM, FromDIP(8));

    m_drop_warning_label = new wxStaticText(parent, wxID_ANY, wxEmptyString);
    m_drop_warning_label->SetForegroundColour(wxColour(0xFF, 0x6F, 0x00));
    m_drop_warning_label->SetFont(texture_import_section_title_font(parent));
    m_drop_warning_label->Hide();
    sizer->Add(m_drop_warning_label, 0, wxEXPAND | wxBOTTOM, FromDIP(4));

    auto* panel_sizer = new wxBoxSizer(wxVERTICAL);
    panel_sizer->Add(content_sizer, 1, wxEXPAND | wxALL, FromDIP(12));
    panel->SetSizer(panel_sizer);
    outer_sizer->Add(panel, 1, wxEXPAND);
}

void TextureImportDialog::build_bottom_buttons(wxBoxSizer* sizer)
{
    auto* footer = new wxPanel(this);
    DialogStyle::StyleFooter(*footer);
    m_btn_skip = new Button(footer, _L("Skip Matching"), wxEmptyString, 0, 0, ID_BTN_SKIP);
    m_btn_skip->SetToolTip(_L("Skip filament mapping and import as a single-color model"));
    DialogStyle::StyleAction(*m_btn_skip);
    m_btn_ok = new Button(footer, _L("Confirm"), wxEmptyString, 0, 0, wxID_OK);
    DialogStyle::StyleAction(*m_btn_ok, true);

    auto* actions = new wxBoxSizer(wxHORIZONTAL);
    actions->AddStretchSpacer();
    actions->Add(m_btn_skip, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    actions->Add(m_btn_ok, 0, wxALIGN_CENTER_VERTICAL);
    DialogStyle::SetFooterActions(*footer, actions, 12);
    sizer->Add(footer, 0, wxEXPAND);
}

// ---- State machine ----

void TextureImportDialog::set_state(TextureImportState new_state)
{
    m_state = new_state;
    update_ui_for_state();
}

void TextureImportDialog::update_ui_for_state()
{
    const bool computing = m_state == TextureImportState::Computing;
    // ProgressDialog is modeless. Guard the computation commands in their
    // handlers so the buttons keep their normal appearance and focus.
    m_btn_mix_reset->Enable(!computing);
    update_confirm_button_state();
    m_btn_skip->Enable(m_state == TextureImportState::Ready || m_state == TextureImportState::Idle);
    if (!computing)
        m_auto_merge_cb->Refresh(false);

    m_preview_canvas->set_computing_overlay(computing);
}

// ---- Async computation ----

void TextureImportDialog::start_computation(bool auto_color, bool initial)
{
    using TextureClock = std::chrono::steady_clock;

    cancel_computation();

    m_cancel_flag = false;
    m_current_computation_initial = initial;
    m_current_computation_auto_color = auto_color;
    if (initial) {
        m_initial_computation_pending = true;
        m_initial_computation_cancelled = false;
        m_initial_computation_failed = false;
    }
    set_state(TextureImportState::Computing);

    bool silent_initial = initial && static_cast<bool>(m_initial_cancel_callback);
    if (!silent_initial) {
        m_progress_dlg = new ProgressDialog(
            _L("Processing"), _L("Computing texture colors..."),
            100, initial ? GetParent() : this, wxPD_APP_MODAL | wxPD_CAN_ABORT | wxPD_AUTO_HIDE);
    }

    Slic3r::TexturePaintingSettings settings;
    settings.target_colors_num = auto_color ? 0 : (size_t)m_param_color_count;
    settings.smooth_weight     = m_param_smooth / 10.0;
    settings.mesh_repair_decision = m_mesh_repair_decision;
#ifdef HAS_WIN10SDK
    settings.mesh_repair_callback = Slic3r::fix_mesh_by_win10_sdk;
#endif

    wxEvtHandler* handler = this;

    m_worker = std::make_unique<std::thread>([this, settings, handler]() {
        const auto computation_started_at = TextureClock::now();
        Slic3r::PaintedMesh result;

        auto progress_cb = [handler](int percent, const char*) {
            auto* evt = new wxCommandEvent(EVT_TEXTURE_COMPUTE_PROGRESS);
            evt->SetInt(percent);
            wxQueueEvent(handler, evt);
        };

        auto cancel_cb = [this]() -> bool {
            return m_cancel_flag.load();
        };

        auto worker_settings = settings;
        bool mesh_repair_decision_required = false;
        worker_settings.mesh_repair_decision_required = &mesh_repair_decision_required;
        bool ok;
        const Slic3r::TexturedMesh& mesh = m_textured_mesh;
        if (!mesh.precomputed_face_colors.empty()) {
            ok = Slic3r::face_colors_to_painting(
                mesh, result, worker_settings, progress_cb, cancel_cb, &m_painting_cache);
        } else {
            ok = Slic3r::texture_to_painting(
                mesh, result, worker_settings, progress_cb, cancel_cb, &m_painting_cache);
        }

        if (m_cancel_flag.load()) {
            wxQueueEvent(handler, new wxCommandEvent(EVT_TEXTURE_COMPUTE_ERROR));
            return;
        }

        if (!ok && mesh_repair_decision_required) {
            const double elapsed_ms = std::chrono::duration<double, std::milli>(
                TextureClock::now() - computation_started_at).count();
            BOOST_LOG_TRIVIAL(warning) << "[TEXTURE_IMPORT_TIMING] start_computation result=repair_decision_required"
                                    << " elapsed_ms=" << elapsed_ms;
            wxQueueEvent(handler, new wxCommandEvent(EVT_TEXTURE_MESH_REPAIR_DECISION));
            return;
        }

        {
            std::lock_guard<std::mutex> lock(m_result_mutex);
            m_pending_result = std::move(result);
        }

        const double elapsed_ms = std::chrono::duration<double, std::milli>(
            TextureClock::now() - computation_started_at).count();
        BOOST_LOG_TRIVIAL(warning) << "[TEXTURE_IMPORT_TIMING] start_computation result=" << (ok ? "success" : "error")
                                << " elapsed_ms=" << elapsed_ms
                                << " target_colors=" << settings.target_colors_num
                                << " smooth_weight=" << settings.smooth_weight
                                << " input_faces=" << m_textured_mesh.indices.size();

        if (ok) {
            wxQueueEvent(handler, new wxCommandEvent(EVT_TEXTURE_COMPUTE_DONE));
        } else {
            wxQueueEvent(handler, new wxCommandEvent(EVT_TEXTURE_COMPUTE_ERROR));
        }
    });
}

void TextureImportDialog::cancel_computation()
{
    m_cancel_flag = true;
    if (m_worker && m_worker->joinable())
        m_worker->join();
    m_worker.reset();

    if (m_progress_dlg) {
        m_progress_dlg->Destroy();
        m_progress_dlg = nullptr;
    }

    if (m_current_computation_initial) {
        m_initial_computation_cancelled = true;
        m_initial_computation_pending = false;
        m_current_computation_initial = false;
    }
}

void TextureImportDialog::on_computation_progress(wxCommandEvent& evt)
{
    if (m_progress_dlg) {
        if (!m_progress_dlg->Update(evt.GetInt()))
            m_cancel_flag = true;
    } else if (m_current_computation_initial && m_initial_progress_callback) {
        if (!m_initial_progress_callback(evt.GetInt()))
            m_cancel_flag = true;
    }
}

void TextureImportDialog::on_computation_complete(wxCommandEvent&)
{
    bool initial = m_current_computation_initial;

    if (m_progress_dlg) {
        m_progress_dlg->Destroy();
        m_progress_dlg = nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(m_result_mutex);
        m_painted = std::move(m_pending_result);
    }

    int actual_colors = (int)m_painted.cluster_colors.size();
    if (actual_colors >= 2 && actual_colors <= (int)max_filament_count()) {
        set_color_count_value(actual_colors, true);
    }

    m_preview_canvas->set_painted_mesh_data(m_painted.vertices, m_painted.indices);
    m_preview_canvas->set_face_colors(m_painted.face_colors);

    // A fresh texture computation replaces m_painted, so virtual filaments from
    // the previous computation must not consume capacity when deciding whether
    // this run drops extra colors. Rebuild virtual filaments from this result.
    m_current_matches.clear();
    if (m_filament_colors_rgba.size() > m_existing_filament_count)
        m_filament_colors_rgba.resize(m_existing_filament_count);
    if (m_filament_color_strs.size() > m_existing_filament_count)
        m_filament_color_strs.resize(m_existing_filament_count);
    if (m_filament_names.size() > m_existing_filament_count)
        m_filament_names.resize(m_existing_filament_count);
    if (m_filament_entries.size() > m_existing_filament_count)
        m_filament_entries.resize(m_existing_filament_count);
    while (m_filament_entries.size() < m_existing_filament_count) {
        TextureFilamentEntry entry;
        entry.kind = TextureFilamentKind::ExistingPhysical;
        entry.dialog_index = (int)m_filament_entries.size();
        entry.project_config_index = m_filament_entries.size();
        m_filament_entries.push_back(entry);
    }
    for (size_t i = 0; i < m_filament_entries.size(); ++i) {
        m_filament_entries[i].dialog_index = (int)i;
        m_filament_entries[i].color_hex = i < m_filament_color_strs.size() ?
            texture_normalize_color_hex(m_filament_color_strs[i]) : "#808080";
        m_filament_entries[i].name = i < m_filament_names.size() ?
            m_filament_names[i] : "Filament " + std::to_string(i + 1);
    }
    m_new_filament_colors.clear();
    m_new_filament_preset_names.clear();
    m_new_mixed_filaments.clear();

    do_auto_match();
    compact_used_virtual_filaments();
    sort_current_matches_by_filament_index();
    update_filament_color_map();
    m_mapping_scroll->Scroll(0, 0);
    rebuild_mapping_rows();

    m_applied_color_count = m_param_color_count;
    m_applied_smooth      = m_param_smooth;

    set_state(TextureImportState::Ready);
    update_drop_warning_visibility();
    update_auto_mix_reset_visibility();

    if (!m_btn_view_multicolor->IsShown()) {
        m_btn_view_multicolor->Show();
        position_preview_buttons();
    }

    m_preview_canvas->set_render_mode(TexturePreviewCanvas::RenderMode::FilamentMap);
    highlight_view_button(-1);

    if (initial) {
        m_initial_computation_pending = false;
        m_current_computation_initial = false;
    }
}

void TextureImportDialog::on_computation_error(wxCommandEvent&)
{
    bool initial = m_current_computation_initial;

    if (m_progress_dlg) {
        m_progress_dlg->Destroy();
        m_progress_dlg = nullptr;
    }

    if (m_cancel_flag.load()) {
        if (initial) {
            m_initial_computation_cancelled = true;
            m_initial_computation_pending = false;
            m_current_computation_initial = false;
            return;
        }
        if (has_valid_result()) {
            if (m_applied_color_count >= 0) {
                m_param_color_count = m_applied_color_count;
                //m_color_slider->SetValue(m_param_color_count);
                m_color_spin->SetValue(m_param_color_count);
                update_color_count_preset_buttons();
            }
            if (m_applied_smooth >= 0) {
                m_param_smooth = m_applied_smooth;
                //m_smooth_slider->SetValue(m_param_smooth);
                m_smooth_spin->SetValue(m_param_smooth);
            }
            set_state(TextureImportState::Ready);
            return;
        }
        set_state(TextureImportState::Idle);
        return;
    }

    if (initial) {
        m_initial_computation_failed = true;
        m_initial_computation_pending = false;
        m_current_computation_initial = false;
        m_fallback_to_geometry_only = true;
        return;
    }

    set_state(TextureImportState::Error);
    Slic3r::GUI::MessageDialog dlg(initial ? GetParent() : this,
        _L("Computation failed. Please adjust parameters and retry."),
        _L("Error"), wxOK | wxICON_ERROR);
    dlg.ShowModal();
}

void TextureImportDialog::on_mesh_repair_decision_required(wxCommandEvent&)
{
    bool initial = m_current_computation_initial;
    bool auto_color = m_current_computation_auto_color;

    if (m_progress_dlg) {
        m_progress_dlg->Destroy();
        m_progress_dlg = nullptr;
    }

#ifdef HAS_WIN10SDK
    Slic3r::GUI::MessageDialog dlg(initial ? GetParent() : this,
        _L("The mesh has non-manifold geometry or open boundaries. You can import it as-is or repair it with Windows 3D repair service before importing."),
        _L("Mesh repair"), wxYES_NO | wxICON_WARNING | wxYES_DEFAULT);
    dlg.SetButtonLabel(wxID_YES, _L("Import without repair"));
    dlg.SetButtonLabel(wxID_NO, _L("Repair and import"), true);
    StateColor primary_bg(
        std::pair<wxColour, int>(wxColour(27, 136, 68), StateColor::Pressed),
        std::pair<wxColour, int>(wxColour(61, 203, 115), StateColor::Hovered),
        std::pair<wxColour, int>(wxColour(0, 174, 66), StateColor::Normal));
    StateColor primary_bd(
        std::pair<wxColour, int>(wxColour(0, 174, 66), StateColor::Normal));
    StateColor primary_text(
        std::pair<wxColour, int>(wxColour("#FFFFFE"), StateColor::Normal));
    StateColor secondary_bg(
        std::pair<wxColour, int>(wxColour("#CECECE"), StateColor::Pressed),
        std::pair<wxColour, int>(wxColour("#EEEEEE"), StateColor::Hovered),
        std::pair<wxColour, int>(*wxWHITE, StateColor::Normal));
    StateColor secondary_bd(
        std::pair<wxColour, int>(texture_import_gray9000(), StateColor::Normal));
    StateColor secondary_text(
        std::pair<wxColour, int>(texture_import_gray9000(), StateColor::Normal));
    if (auto* yes_btn = dynamic_cast<Button*>(dlg.FindWindow(wxID_YES))) {
        yes_btn->SetMinSize(wxSize(FromDIP(180), FromDIP(24)));
        yes_btn->SetBackgroundColor(secondary_bg);
        yes_btn->SetBorderColor(secondary_bd);
        yes_btn->SetTextColor(secondary_text);
    }
    if (auto* no_btn = dynamic_cast<Button*>(dlg.FindWindow(wxID_NO))) {
        no_btn->SetMinSize(wxSize(FromDIP(160), FromDIP(24)));
        no_btn->SetBackgroundColor(primary_bg);
        no_btn->SetBorderColor(primary_bd);
        no_btn->SetTextColor(primary_text);
    }
    dlg.Layout();
    dlg.Fit();
    dlg.CenterOnParent();
    int ret = dlg.ShowModal();
    m_mesh_repair_decision = (ret == wxID_NO)
        ? Slic3r::TexturePaintingSettings::MeshRepairDecision::RepairAndImport
        : Slic3r::TexturePaintingSettings::MeshRepairDecision::ImportWithoutRepair;
#else
    Slic3r::GUI::MessageDialog dlg(initial ? GetParent() : this,
        _L("Please note that the mesh has non-manifold geometry or open boundaries."),
        _L("Mesh issue"), wxOK | wxCANCEL | wxICON_WARNING | wxOK_DEFAULT);
    dlg.SetButtonLabel(wxID_OK, _L("Continue"), true);
    dlg.SetButtonLabel(wxID_CANCEL, _L("Cancel"));
    int ret = dlg.ShowModal();
    if (ret != wxID_OK) {
        m_cancel_flag = true;
        if (initial) {
            m_initial_computation_cancelled = true;
            m_initial_computation_pending = false;
            m_current_computation_initial = false;
        } else if (has_valid_result()) {
            set_state(TextureImportState::Ready);
        } else {
            set_state(TextureImportState::Idle);
        }
        return;
    }
    m_mesh_repair_decision = Slic3r::TexturePaintingSettings::MeshRepairDecision::ImportWithoutRepair;
#endif

    start_computation(auto_color, initial);
}

// ---- Mapping ----

void TextureImportDialog::update_filament_color_map()
{
    std::map<std::array<std::size_t, 3>, std::array<float, 3>> color_map;
    for (const auto& m : m_current_matches) {
        if (m.filament_index >= 0 && m.filament_index < (int)m_filament_colors_rgba.size()) {
            color_map[m.cluster_color] = {
                m_filament_colors_rgba[m.filament_index][0],
                m_filament_colors_rgba[m.filament_index][1],
                m_filament_colors_rgba[m.filament_index][2]
            };
        }
    }
    m_preview_canvas->set_filament_color_map(color_map);
}

// Canonical ordering used on the very first display after a computation:
// sort ascending by filament_index, and push unmapped (filament_index < 0)
// entries to the end. This gives the user a stable, predictable mapping
// layout regardless of the cluster discovery order.
void TextureImportDialog::sort_current_matches_by_filament_index()
{
    std::stable_sort(m_current_matches.begin(), m_current_matches.end(),
        [](const auto& lhs, const auto& rhs) {
            const bool lhs_valid = lhs.filament_index >= 0;
            const bool rhs_valid = rhs.filament_index >= 0;

            if (lhs_valid != rhs_valid)
                return lhs_valid;
            if (!lhs_valid)
                return false;

            return lhs.filament_index < rhs.filament_index;
        });
}

// Preserve the row order the user is currently looking at across a
// re-computation (e.g. when auto-merge is toggled). We key on cluster_index
// because it survives compact_used_virtual_filaments() and filament-index
// renumbering, whereas filament_index does not.
//
// Behaviour:
//   * Entries whose cluster_index appeared in `previous_matches` keep their
//     previous relative order.
//   * Entries whose cluster_index is new (not in `previous_matches`) are
//     appended at the end, in their current relative order.
//
// Assumption: each cluster_index appears at most once in both vectors. This
// is currently guaranteed by do_auto_match(), which emits exactly one match
// per cluster. If that invariant ever changes, the std::map::emplace below
// silently keeps only the first occurrence and the order will be wrong.
void TextureImportDialog::restore_current_match_order(const std::vector<Slic3r::FilamentMatch>& previous_matches)
{
    if (previous_matches.empty() || m_current_matches.size() < 2)
        return;

    std::map<int, size_t> previous_order_by_cluster;
    for (size_t i = 0; i < previous_matches.size(); ++i) {
        if (previous_matches[i].cluster_index >= 0)
            previous_order_by_cluster.emplace(previous_matches[i].cluster_index, i);
    }

    std::stable_sort(m_current_matches.begin(), m_current_matches.end(),
        [&previous_order_by_cluster](const auto& lhs, const auto& rhs) {
            const auto lhs_it = previous_order_by_cluster.find(lhs.cluster_index);
            const auto rhs_it = previous_order_by_cluster.find(rhs.cluster_index);
            const bool lhs_known = lhs_it != previous_order_by_cluster.end();
            const bool rhs_known = rhs_it != previous_order_by_cluster.end();

            if (lhs_known != rhs_known)
                return lhs_known;
            if (!lhs_known)
                return false;

            return lhs_it->second < rhs_it->second;
        });
}

size_t TextureImportDialog::max_filament_count() const
{
    return kMaxPaintFilamentId;
}

size_t TextureImportDialog::physical_filament_count() const
{
    return std::count_if(m_filament_entries.begin(), m_filament_entries.end(),
                         [](const auto& entry) { return texture_entry_is_physical(entry.kind); });
}

bool TextureImportDialog::can_add_virtual_filament() const
{
    return m_auto_mix_staging || m_filament_colors_rgba.size() < max_filament_count();
}

// Mixed entries already carry the library prediction used for scoring.
// Physical entries and pure helpers compare their official or own color.
static std::vector<std::array<float, 4>> texture_match_colors(
    const std::vector<TextureFilamentEntry>& entries,
    const std::vector<std::array<float, 4>>& display_colors)
{
    auto colors = display_colors;
    for (size_t i = 0; i < std::min(entries.size(), colors.size()); ++i)
        if (!entries[i].matching_color_hex.empty())
            colors[i] = parse_color_string(entries[i].matching_color_hex);
    return colors;
}

int TextureImportDialog::find_closest_filament_index(const std::array<std::size_t, 3>& color) const
{
    int best_idx = -1;
    double best_delta = std::numeric_limits<double>::max();
    const size_t filament_count = std::min(m_filament_colors_rgba.size(), max_filament_count());
    const auto match_colors = texture_match_colors(m_filament_entries, m_filament_colors_rgba);
    for (size_t i = 0; i < filament_count; ++i) {
        if (i < m_filament_entries.size() && m_filament_entries[i].private_inner_mix)
            continue;
        const double delta = Slic3r::compute_delta_e(color, match_colors[i]);
        if (delta < best_delta) {
            best_delta = delta;
            best_idx = (int)i;
        }
    }
    return best_idx;
}

int TextureImportDialog::add_virtual_filament(const std::array<float, 4>& rgba, const std::string& hex,
                                              const std::string& preset_name,
                                              const std::string& material_type)
{
    if (m_filament_color_strs.size() != m_filament_colors_rgba.size() ||
        m_filament_names.size() != m_filament_colors_rgba.size() ||
        m_filament_entries.size() != m_filament_colors_rgba.size()) {
        return -1;
    }
    if (!can_add_virtual_filament() ||
        (!m_auto_mix_staging && physical_filament_count() >= kMaxPhysicalFilaments)) {
        // Mark that this do_auto_match() run hit the filament cap and had to
        // drop at least one cluster. The mapping itself still falls back via
        // find_closest_filament_index() below; this flag only drives the
        // inline orange warning above the bottom buttons.
        // Note: only the false -> true transition happens here; the flag is
        // cleared exclusively at the entry of do_auto_match() so it always
        // reflects the most recent match, never an accumulated history.
        m_filaments_dropped = true;
        return -1;
    }

    const int new_idx = (int)m_filament_colors_rgba.size();
    m_filament_colors_rgba.push_back(rgba);
    m_filament_color_strs.push_back(hex);
    const std::string display_name = material_type.empty() ? DEFAULT_VIRTUAL_FILAMENT_NAME : material_type;
    m_filament_names.push_back(display_name);
    TextureFilamentEntry entry;
    entry.kind = TextureFilamentKind::NewPhysical;
    entry.dialog_index = new_idx;
    entry.project_config_index = size_t(-1);
    entry.color_hex = texture_normalize_color_hex(hex);
    entry.name = display_name;
    entry.type = material_type;
    entry.preset_name = preset_name.empty() ? m_default_virtual_filament_preset_name : preset_name;
    entry.matching_color_hex = entry.color_hex;
    m_filament_entries.push_back(entry);
    m_new_filament_colors.push_back(rgba);
    m_new_filament_preset_names.push_back(preset_name.empty() ? m_default_virtual_filament_preset_name : preset_name);
    return new_idx;
}

int TextureImportDialog::add_virtual_mixed_filament(const std::string& color_hex,
                                                    const std::vector<int>& component_dialog_indices,
                                                    const std::vector<int>& ratios,
                                                    const std::vector<int>& inner_wall_dialog_indices,
                                                    bool private_inner_mix)
{
    if (m_filament_color_strs.size() != m_filament_colors_rgba.size() ||
        m_filament_names.size() != m_filament_colors_rgba.size() ||
        m_filament_entries.size() != m_filament_colors_rgba.size()) {
        return -1;
    }
    if (component_dialog_indices.size() < 2 || component_dialog_indices.size() != ratios.size())
        return -1;
    for (int idx : component_dialog_indices) {
        if (idx < 0 || idx >= (int)m_filament_entries.size() ||
            !texture_entry_is_physical(m_filament_entries[idx].kind)) {
            return -1;
        }
    }
    // 层叠配方引用物理耗材；双墙模式还允许引用一个混色耗材作为内墙。
    for (int idx : inner_wall_dialog_indices) {
        if (idx < 0 || idx >= (int)m_filament_entries.size() ||
            (!texture_entry_is_physical(m_filament_entries[idx].kind) &&
             !texture_entry_is_mixed(m_filament_entries[idx].kind))) {
            return -1;
        }
    }
    if (!can_add_virtual_filament()) {
        m_filaments_dropped = true;
        return -1;
    }

    const int new_idx = (int)m_filament_colors_rgba.size();
    TextureFilamentEntry entry;
    entry.kind = TextureFilamentKind::NewMixed;
    entry.dialog_index = new_idx;
    entry.project_config_index = size_t(-1);
    entry.color_hex = texture_normalize_color_hex(color_hex);
    const bool translucent = std::all_of(component_dialog_indices.begin(), component_dialog_indices.end(),
        [this](int idx) { return texture_entry_is_translucent_base(m_filament_entries[idx]); });
    entry.name = translucent ? kDecomposeHyperPlaTranslucentType : DEFAULT_VIRTUAL_FILAMENT_NAME;
    if (translucent)
        entry.type = kDecomposeHyperPlaTranslucentType;
    entry.mixed_ratios = ratios;
    for (int idx : component_dialog_indices)
        entry.mixed_components.push_back((unsigned int)(idx + 1));
    entry.inner_wall_dialog_indices = inner_wall_dialog_indices;
    entry.private_inner_mix = private_inner_mix;

    TextureNewMixedFilament mixed;
    mixed.dialog_index = entry.dialog_index;
    mixed.color_hex = entry.color_hex;
    mixed.component_dialog_indices = component_dialog_indices;
    mixed.ratios = ratios;
    mixed.inner_wall_dialog_indices = inner_wall_dialog_indices;
    mixed.private_inner_mix = private_inner_mix;

    m_filament_entries.push_back(entry);
    m_filament_color_strs.push_back(entry.color_hex);
    m_filament_names.push_back(entry.name);
    m_filament_colors_rgba.push_back(parse_color_string(entry.color_hex));
    m_new_mixed_filaments.push_back(mixed);
    return entry.dialog_index;
}

void TextureImportDialog::compact_used_virtual_filaments()
{
    if (m_current_matches.empty())
        return;

    const std::vector<std::array<float, 4>> old_colors = m_filament_colors_rgba;
    const std::vector<std::string> old_color_strs = m_filament_color_strs;
    const std::vector<std::string> old_names = m_filament_names;
    const std::vector<TextureFilamentEntry> old_entries = m_filament_entries;

    auto old_new_mixed_has_valid_components = [&old_entries, &old_colors](const TextureFilamentEntry& entry) {
        if (entry.kind != TextureFilamentKind::NewMixed)
            return true;
        if (entry.mixed_components.size() < 2 || entry.mixed_components.size() != entry.mixed_ratios.size())
            return false;
        for (unsigned int comp : entry.mixed_components) {
            int comp_idx = comp >= 1 ? (int)comp - 1 : -1;
            if (comp_idx < 0 || comp_idx >= (int)old_entries.size() || comp_idx >= (int)old_colors.size() ||
                !texture_entry_is_physical(old_entries[comp_idx].kind)) {
                return false;
            }
        }
        return true;
    };

    std::set<int> used_virtual_indices;
    for (const auto& m : m_current_matches) {
        if (m.filament_index >= (int)m_existing_filament_count &&
            m.filament_index < (int)old_colors.size()) {
            if (m.filament_index < (int)old_entries.size() &&
                old_entries[m.filament_index].kind == TextureFilamentKind::NewMixed &&
                !old_new_mixed_has_valid_components(old_entries[m.filament_index])) {
                continue;
            }
            used_virtual_indices.insert(m.filament_index);
        }
    }
    bool added_dependency = true;
    while (added_dependency) {
        added_dependency = false;
        std::vector<int> current_used(used_virtual_indices.begin(), used_virtual_indices.end());
        for (int used_idx : current_used) {
            if (used_idx < 0 || used_idx >= (int)old_entries.size() ||
                old_entries[used_idx].kind != TextureFilamentKind::NewMixed ||
                !old_new_mixed_has_valid_components(old_entries[used_idx]))
                continue;
            for (unsigned int comp : old_entries[used_idx].mixed_components) {
                int comp_idx = comp >= 1 ? (int)comp - 1 : -1;
                if (comp_idx >= (int)m_existing_filament_count && comp_idx < (int)old_entries.size() &&
                    used_virtual_indices.insert(comp_idx).second) {
                    added_dependency = true;
                }
            }
            // 双墙：内墙引用的基色物理耗材同样是依赖，必须保留，
            // 否则 compact 会把仅被内墙引用的虚拟物理行裁掉。
            for (int iw_idx : old_entries[used_idx].inner_wall_dialog_indices) {
                if (iw_idx >= (int)m_existing_filament_count && iw_idx < (int)old_entries.size() &&
                    used_virtual_indices.insert(iw_idx).second) {
                    added_dependency = true;
                }
            }
        }
    }

    std::vector<std::array<float, 4>> compact_colors;
    std::vector<std::string> compact_color_strs;
    std::vector<std::string> compact_names;
    std::vector<TextureFilamentEntry> compact_entries;
    compact_colors.reserve(m_existing_filament_count + used_virtual_indices.size());
    compact_color_strs.reserve(m_existing_filament_count + used_virtual_indices.size());
    compact_names.reserve(m_existing_filament_count + used_virtual_indices.size());
    compact_entries.reserve(m_existing_filament_count + used_virtual_indices.size());

    const size_t existing_count = std::min(m_existing_filament_count, old_colors.size());
    for (size_t i = 0; i < existing_count; ++i) {
        compact_colors.push_back(old_colors[i]);
        compact_color_strs.push_back(i < old_color_strs.size() ? old_color_strs[i] : "");
        compact_names.push_back(i < old_names.size() ? old_names[i] : "Filament " + std::to_string(i + 1));
        TextureFilamentEntry entry = i < old_entries.size() ? old_entries[i] : TextureFilamentEntry{};
        entry.dialog_index = (int)i;
        entry.color_hex = texture_normalize_color_hex(compact_color_strs.back());
        entry.name = compact_names.back();
        compact_entries.push_back(entry);
    }

    std::map<int, int> old_to_new;
    std::vector<std::array<float, 4>> compact_new_colors;
    std::vector<std::string> compact_new_preset_names;
    compact_new_colors.reserve(used_virtual_indices.size());
    compact_new_preset_names.reserve(used_virtual_indices.size());

    for (int old_idx : used_virtual_indices) {
        old_to_new[old_idx] = (int)compact_colors.size();
        compact_colors.push_back(old_colors[old_idx]);
        compact_color_strs.push_back(old_idx < (int)old_color_strs.size() ? old_color_strs[old_idx] : "");
        compact_names.push_back(old_idx < (int)old_names.size() ? old_names[old_idx] : DEFAULT_VIRTUAL_FILAMENT_NAME);
        TextureFilamentEntry entry = old_idx < (int)old_entries.size() ? old_entries[old_idx] : TextureFilamentEntry{};
        entry.dialog_index = (int)compact_entries.size();
        entry.color_hex = texture_normalize_color_hex(compact_color_strs.back());
        entry.name = compact_names.back();
        if (entry.kind == TextureFilamentKind::NewPhysical) {
            compact_new_colors.push_back(old_colors[old_idx]);
            compact_new_preset_names.push_back(entry.preset_name.empty() ? m_default_virtual_filament_preset_name : entry.preset_name);
        }
        compact_entries.push_back(entry);
    }

    m_filament_colors_rgba = std::move(compact_colors);
    m_filament_color_strs = std::move(compact_color_strs);
    m_filament_names = std::move(compact_names);
    m_filament_entries = std::move(compact_entries);
    m_new_filament_colors = std::move(compact_new_colors);
    m_new_filament_preset_names = std::move(compact_new_preset_names);
    m_new_mixed_filaments.clear();
    std::set<int> invalid_compacted_mixed_indices;
    for (auto& entry : m_filament_entries) {
        if (entry.kind != TextureFilamentKind::NewMixed)
            continue;
        TextureNewMixedFilament mixed;
        mixed.dialog_index = entry.dialog_index;
        mixed.color_hex = entry.color_hex;
        mixed.ratios = entry.mixed_ratios;
        mixed.private_inner_mix = entry.private_inner_mix;
        mixed.component_dialog_indices.reserve(entry.mixed_components.size());
        bool valid_components = entry.mixed_components.size() >= 2 &&
            entry.mixed_components.size() == entry.mixed_ratios.size();
        for (unsigned int comp : entry.mixed_components) {
            int old_comp_idx = comp >= 1 ? (int)comp - 1 : -1;
            if (old_comp_idx < 0) {
                valid_components = false;
                break;
            }
            auto remap_it = old_to_new.find(old_comp_idx);
            int new_comp_idx = remap_it != old_to_new.end() ? remap_it->second : old_comp_idx;
            if (new_comp_idx < 0 || new_comp_idx >= (int)m_filament_entries.size() ||
                !texture_entry_is_physical(m_filament_entries[new_comp_idx].kind)) {
                valid_components = false;
                break;
            }
            mixed.component_dialog_indices.push_back(new_comp_idx);
        }
        if (!valid_components) {
            invalid_compacted_mixed_indices.insert(entry.dialog_index);
            continue;
        }
        entry.mixed_components.clear();
        for (int comp_idx : mixed.component_dialog_indices)
            entry.mixed_components.push_back((unsigned int)(comp_idx + 1));
        // 内墙引用（此处仍是压缩前的旧 dialog_index）同样经 old_to_new 重映射；
        // 引用的物理行被裁掉时丢弃内墙但保留混色行（主体色仍然正确）。
        std::vector<int> remapped_inner_walls;
        for (int iw_idx : entry.inner_wall_dialog_indices) {
            auto iw_remap_it = old_to_new.find(iw_idx);
            int new_iw_idx = iw_remap_it != old_to_new.end() ? iw_remap_it->second : iw_idx;
            if (new_iw_idx < 0 || new_iw_idx >= (int)m_filament_entries.size() ||
                (!texture_entry_is_physical(m_filament_entries[new_iw_idx].kind) &&
                 !texture_entry_is_mixed(m_filament_entries[new_iw_idx].kind))) {
                continue;
            }
            remapped_inner_walls.push_back(new_iw_idx);
        }
        entry.inner_wall_dialog_indices = remapped_inner_walls;
        mixed.inner_wall_dialog_indices = std::move(remapped_inner_walls);
        m_new_mixed_filaments.push_back(mixed);
    }

    const auto match_colors = texture_match_colors(m_filament_entries, m_filament_colors_rgba);
    auto find_closest_physical_filament_index = [this, &match_colors](const std::array<std::size_t, 3>& color) {
        int best_idx = -1;
        double best_delta = std::numeric_limits<double>::max();
        const size_t filament_count = std::min(m_filament_colors_rgba.size(), max_filament_count());
        for (size_t i = 0; i < filament_count && i < m_filament_entries.size(); ++i) {
            if (!texture_entry_is_physical(m_filament_entries[i].kind))
                continue;
            const double delta = Slic3r::compute_delta_e(color, match_colors[i]);
            if (delta < best_delta) {
                best_delta = delta;
                best_idx = (int)i;
            }
        }
        return best_idx;
    };

    for (auto& m : m_current_matches) {
        auto it = old_to_new.find(m.filament_index);
        if (it != old_to_new.end()) {
            m.filament_index = it->second;
        } else if (m.filament_index >= (int)m_existing_filament_count) {
            m.filament_index = find_closest_filament_index(m.cluster_color);
        }
        if (invalid_compacted_mixed_indices.count(m.filament_index) > 0) {
            int fallback_idx = find_closest_physical_filament_index(m.cluster_color);
            m.filament_index = fallback_idx >= 0 ? fallback_idx : find_closest_filament_index(m.cluster_color);
        }

        if (m.filament_index >= 0 && m.filament_index < (int)m_filament_colors_rgba.size()) {
            m.filament_color = m_filament_colors_rgba[m.filament_index];
            m.delta_e = Slic3r::compute_delta_e(m.cluster_color, m.filament_color);
            if (m.filament_index >= (int)m_existing_filament_count)
                m.delta_e = 0.0;
        }
    }
}

std::vector<int> TextureImportDialog::compute_display_numbers() const
{
    // Mirror the append transaction's final order without changing dialog IDs:
    // physicals, existing public mixes, new public mixes, existing private
    // helpers, then new private helpers. project_config_index remains a raw
    // occupied mixed slot, even when that slot is not offered in this dialog.
    std::vector<int> result(m_filament_entries.size(), 0);
    int next = 1;
    auto assign_number = [&](const TextureFilamentEntry& entry) {
        if (entry.dialog_index >= 0 && entry.dialog_index < (int)result.size())
            result[entry.dialog_index] = next;
        ++next;
    };

    std::vector<const TextureFilamentEntry*> physical_entries;
    for (const auto& entry : m_filament_entries)
        if (entry.kind == TextureFilamentKind::ExistingPhysical)
            physical_entries.push_back(&entry);
    std::sort(physical_entries.begin(), physical_entries.end(),
              [](const TextureFilamentEntry* a, const TextureFilamentEntry* b) {
                  return a->project_config_index < b->project_config_index;
              });
    for (const auto* entry : physical_entries)
        assign_number(*entry);
    for (const auto& entry : m_filament_entries)
        if (entry.kind == TextureFilamentKind::NewPhysical)
            assign_number(entry);

    std::map<size_t, const TextureFilamentEntry*> existing_entries;
    for (const auto& entry : m_filament_entries)
        if (entry.kind == TextureFilamentKind::ExistingMixed)
            existing_entries.emplace(entry.project_config_index, &entry);

    // Hidden helpers and unavailable public rows still occupy real slots.
    // Account for them even though run_textured_mesh_import_dialog omits them.
    std::map<size_t, bool> existing_slots;
    if (const auto* bundle = wxGetApp().preset_bundle) {
        size_t slot = 0;
        for (const auto& mixed : bundle->mixed_filaments.mixed_filaments())
            if (mixed.occupies_virtual_slot())
                existing_slots.emplace(slot++, mixed.internal);
    } else {
        for (const auto& entry : existing_entries)
            existing_slots.emplace(entry.first, entry.second->private_inner_mix);
    }

    std::set<int> inner_wall_ids;
    for (const auto& entry : m_filament_entries)
        for (int inner_idx : entry.inner_wall_dialog_indices)
            inner_wall_ids.insert(inner_idx);
    std::set<int> target_ids;
    for (const auto& row : m_mapping_rows)
        if (row.target_filament_idx >= 0)
            target_ids.insert(row.target_filament_idx);
    auto is_private_mix = [&inner_wall_ids, &target_ids](const TextureFilamentEntry& entry) {
        return entry.private_inner_mix ||
            (inner_wall_ids.count(entry.dialog_index) != 0 &&
             target_ids.count(entry.dialog_index) == 0);
    };

    for (int pass = 0; pass < 2; ++pass) {
        const bool internal = pass == 1;
        for (const auto& slot : existing_slots) {
            if (slot.second != internal)
                continue;
            const auto entry = existing_entries.find(slot.first);
            if (entry != existing_entries.end())
                assign_number(*entry->second);
            else
                ++next;
        }
        for (const auto& entry : m_filament_entries) {
            if (entry.kind == TextureFilamentKind::NewMixed &&
                is_private_mix(entry) == internal)
                assign_number(entry);
        }
    }
    return result;
}

void TextureImportDialog::dismiss_filament_popup()
{
    if (!m_filament_popup) {
        m_filament_popup_row = -1;
        return;
    }

    FilamentSelectPopup* popup = m_filament_popup;
    if (size_t(m_filament_popup_row) < m_mapping_rows.size())
        m_mapping_rows[m_filament_popup_row].target_panel->Refresh(false);
    m_filament_popup = nullptr;
    m_filament_popup_row = -1;
    if (popup->IsShown())
        popup->Dismiss();
    else
        popup->Destroy();
}

void TextureImportDialog::set_auto_mix_mode(TextureAutoMixMode mode)
{
    if (auto_mix_mode_selection(mode, m_available_auto_mix_modes) == wxNOT_FOUND)
        return;
    // The combo event already selected the requested mode. Keep the displayed
    // mode with the old mapping until the replacement has been accepted.
    if (m_combo_auto_mix)
        m_combo_auto_mix->SetSelection(auto_mix_mode_selection(m_auto_mix_mode, m_available_auto_mix_modes));
    if (is_double_wall_auto_mix_mode(mode)) {
        m_auto_mix_mode = mode;
        apply_double_wall_mix(mode);
    } else if (apply_auto_standard_mix(mode)) {
        m_auto_mix_mode = mode;
    }
    if (m_combo_auto_mix)
        m_combo_auto_mix->SetSelection(auto_mix_mode_selection(m_auto_mix_mode, m_available_auto_mix_modes));
}

void TextureImportDialog::apply_double_wall_mix(TextureAutoMixMode mode)
{
    if (!m_allow_double_wall || m_mapping_rows.empty())
        return;

    const bool is_rybw = mode == TextureAutoMixMode::DoubleWallRYBW;
    const bool is_translucent = mode == TextureAutoMixMode::DoubleWallTranslucentCMYW;
    const std::string base_material = is_translucent
        ? kDecomposeHyperPlaTranslucentType : DEFAULT_VIRTUAL_FILAMENT_BASIC_TYPE;
    const std::string base_preset = is_translucent
        ? resolve_translucent_filament_preset_name() : m_default_virtual_filament_preset_name;
    if (is_translucent && base_preset.empty()) {
        show_missing_translucent_preset(this);
        return;
    }
    m_filaments_dropped = false;
    m_double_wall_mapping_applied = false;
    const char* mode_name = is_translucent ? "Translucent cmyw" : (is_rybw ? "RYBW" : "CMYW");
    const auto recipe_mode = texture_recipe_mode(mode);
    // Double-wall seeds/TD are shared with ColorDecomposeDialog. They are
    // intentionally separate from the ordinary CMYW/RYBW card construction.
    const auto& outer_specs = decompose_double_wall_base_specs(recipe_mode);

    struct OuterCandidate {
        std::string hex;
        double transmittance;
        Slic3r::ColorDecomposeRecipeResult pure_recipe;
    };
    std::vector<OuterCandidate> outers;
    // 传入当前工艺的外墙线宽，共享预测函数再应用 0.8 倍光学厚度修正。
    const double outer_wall_thickness = double_wall_outer_thickness();
    for (const DecomposeDoubleWallBaseSpec& spec : outer_specs) {
        std::string outer_hex = spec.display_hex;
        Slic3r::ColorDecomposeRecipeResult base = Slic3r::lookup_standard_base(
            recipe_mode, DEFAULT_VIRTUAL_FILAMENT_BASIC_TYPE, spec.base_color);
        if (base.valid)
            outer_hex = Slic3r::recipe_prediction_color_hex(base, base_material);
        outers.push_back({outer_hex,
                          Slic3r::double_wall_display_transmittance(outer_hex, outer_wall_thickness),
                          std::move(base)});
    }

    auto find_or_add_base_physical = [this, is_translucent, &base_material, &base_preset](const std::string& color_hex) -> int {
        const std::string normalized = texture_normalize_color_hex(
            BaseColorSpectra::display_color_hex(color_hex, base_material));
        for (const auto& entry : m_filament_entries) {
            if (texture_entry_is_physical(entry.kind) &&
                texture_normalize_color_hex(BaseColorSpectra::display_color_hex(entry.color_hex, base_material)) == normalized &&
                (is_translucent ? texture_entry_is_translucent_base(entry) : texture_entry_is_pla_basic(entry)))
                return entry.dialog_index;
        }
        return add_virtual_filament(parse_color_string(normalized), normalized, base_preset, base_material);
    };

    auto find_existing_mixed = [this](const std::vector<int>& components, const std::vector<int>& ratios,
                                      const std::vector<int>& inner_walls) -> int {
        for (const auto& entry : m_filament_entries) {
            if (!texture_entry_is_mixed(entry.kind) || entry.private_inner_mix || entry.inner_wall_dialog_indices != inner_walls ||
                entry.mixed_components.size() != components.size() || entry.mixed_ratios != ratios)
                continue;
            bool same = true;
            for (size_t i = 0; i < components.size(); ++i) {
                if (entry.mixed_components[i] != (unsigned int)(components[i] + 1)) {
                    same = false;
                    break;
                }
            }
            if (same)
                return entry.dialog_index;
        }
        return -1;
    };

    auto set_row_filament = [this](size_t row_index, int filament_idx) {
        m_mapping_rows[row_index].target_filament_idx = filament_idx;
        if (row_index >= m_current_matches.size() || filament_idx < 0 ||
            filament_idx >= (int)m_filament_colors_rgba.size())
            return;
        m_current_matches[row_index].filament_index = filament_idx;
        m_current_matches[row_index].filament_color = m_filament_colors_rgba[filament_idx];
        m_current_matches[row_index].delta_e = Slic3r::compute_delta_e(
            m_current_matches[row_index].cluster_color, m_current_matches[row_index].filament_color);
        if (filament_idx >= (int)m_existing_filament_count)
            m_current_matches[row_index].delta_e = 0.0;
    };

    struct BestCombination {
        bool valid{false};
        TextureDoubleWallCombination kind{TextureDoubleWallCombination::PureOuterMixedInner};
        std::string outer_hex;
        std::string composite_hex;
        Slic3r::ColorDecomposeRecipeResult inner_recipe;
        double ranking_error{std::numeric_limits<double>::max()};
    };
    struct RowPlan {
        std::string source_hex;
        BestCombination best;
        BestCombination same_mix;
    };
    std::vector<RowPlan> plans(m_mapping_rows.size());
    std::vector<std::string> failed;

    // Prediction pass: no filament entries are created here. This lets us
    // discard baseline auto-match temporaries before consuming recipe slots.
    for (size_t row_index = 0; row_index < m_mapping_rows.size(); ++row_index) {
        RowPlan& plan = plans[row_index];
        plan.source_hex = texture_normalize_color_hex(m_mapping_rows[row_index].source_hex);
        auto consider = [this, row_index](BestCombination& destination,
                                          TextureDoubleWallCombination kind,
                                          const std::string& outer_hex,
                                          const std::string& composite,
                                          const Slic3r::ColorDecomposeRecipeResult& inner_recipe,
                                          const Slic3r::ReflectanceSpectrum* pure_spectrum = nullptr) {
            if (composite.empty() || !inner_recipe.valid || inner_recipe.components.empty())
                return;
            double delta = Slic3r::compute_delta_e(
                m_mapping_rows[row_index].source_color, parse_color_string(composite));
            if (pure_spectrum) {
                Slic3r::ColorDecomposeRgb own;
                if (!Slic3r::color_decompose_hex_to_rgb(composite, own))
                    return;
                const auto& target = m_mapping_rows[row_index].source_color;
                delta = Slic3r::pure_color_match_error(
                    {static_cast<std::uint8_t>(target[0]), static_cast<std::uint8_t>(target[1]),
                     static_cast<std::uint8_t>(target[2])}, {own.r, own.g, own.b}, pure_spectrum);
            }
            if (delta < destination.ranking_error) {
                destination.valid = true;
                destination.kind = kind;
                destination.outer_hex = outer_hex;
                destination.composite_hex = composite;
                destination.inner_recipe = inner_recipe;
                destination.ranking_error = delta;
            }
        };

        for (const OuterCandidate& outer : outers) {
            const std::string inner_target_hex = texture_beer_lambert_inverse_inner(
                plan.source_hex, outer.hex, outer.transmittance);
            Slic3r::ColorDecomposeRgb inner_target;
            if (!inner_target_hex.empty() &&
                Slic3r::color_decompose_hex_to_rgb(inner_target_hex, inner_target)) {
                const auto inner_mix = Slic3r::lookup_standard_recipe(
                    inner_target, recipe_mode, DEFAULT_VIRTUAL_FILAMENT_BASIC_TYPE);
                if (inner_mix.valid && inner_mix.components.size() >= 2) {
                    consider(plan.best, TextureDoubleWallCombination::PureOuterMixedInner, outer.hex,
                             texture_beer_lambert_composite(
                                 outer.hex, inner_mix.matched_color_hex, outer.transmittance),
                             inner_mix);
                }
            }

            for (const OuterCandidate& pure_inner : outers) {
                if (!pure_inner.pure_recipe.valid || pure_inner.pure_recipe.components.size() != 1)
                    continue;
                // Equal bases are a physical pure color; differing walls remain
                // optical composites and do not use the pure ranking override.
                const bool pure = &outer == &pure_inner;
                const auto& spectrum = pure_inner.pure_recipe.components.front().spectrum;
                consider(plan.best, TextureDoubleWallCombination::PureOuterPureInner, outer.hex,
                         pure ? pure_inner.pure_recipe.matched_color_hex :
                             texture_beer_lambert_composite(
                                 outer.hex, pure_inner.hex, outer.transmittance),
                         pure_inner.pure_recipe, pure && spectrum ? &*spectrum : nullptr);
            }
        }

        Slic3r::ColorDecomposeRgb source_rgb;
        if (Slic3r::color_decompose_hex_to_rgb(plan.source_hex, source_rgb)) {
            const auto same_mix = Slic3r::lookup_standard_recipe(
                source_rgb, recipe_mode, DEFAULT_VIRTUAL_FILAMENT_BASIC_TYPE);
            if (same_mix.valid && same_mix.components.size() >= 2) {
                consider(plan.same_mix, TextureDoubleWallCombination::SameMixedBothWalls,
                         same_mix.matched_color_hex, same_mix.matched_color_hex, same_mix);
                consider(plan.best, TextureDoubleWallCombination::SameMixedBothWalls,
                         same_mix.matched_color_hex, same_mix.matched_color_hex, same_mix);
            }
        }
        if (!plan.best.valid)
            failed.push_back(plan.source_hex);
    }

    // Baseline auto-match may have created one temporary physical filament per
    // texture color. Release all such virtual rows before allocating recipes;
    // otherwise a 48-color import enters this pass with only 16 free slots.
    for (auto& match : m_current_matches) {
        if (match.filament_index >= (int)m_existing_filament_count)
            match.filament_index = -1;
    }
    for (auto& row : m_mapping_rows)
        row.target_filament_idx = -1;
    compact_used_virtual_filaments();

    // Add the four spectral bases once, before reserving one result slot per
    // valid row. Existing matching physical filaments are reused.
    for (const OuterCandidate& outer : outers)
        find_or_add_base_physical(outer.hex);

    bool changed = false;
    for (size_t row_index = 0; row_index < plans.size(); ++row_index) {
        const RowPlan& plan = plans[row_index];
        if (!plan.best.valid)
            continue;

        size_t remaining_valid = 0;
        for (size_t i = row_index; i < plans.size(); ++i) {
            if (plans[i].best.valid)
                ++remaining_valid;
        }
        const size_t slots_available = max_filament_count() > m_filament_entries.size()
            ? max_filament_count() - m_filament_entries.size() : 0;

        // A pure-outer/mixed-inner result normally costs two slots. When that
        // would consume the slot reserved for a later color, use the one-slot
        // same-mix prediction instead. Pure/pure and same-mix each cost one.
        const BestCombination* selected = &plan.best;
        if (selected->kind == TextureDoubleWallCombination::PureOuterMixedInner &&
            plan.same_mix.valid && slots_available <= remaining_valid) {
            selected = &plan.same_mix;
        }
        const BestCombination& best = *selected;

        std::vector<int> inner_components;
        std::vector<int> inner_ratios;
        for (const auto& component : best.inner_recipe.components) {
            const int idx = find_or_add_base_physical(component.color_hex);
            if (idx < 0) {
                inner_components.clear();
                break;
            }
            inner_components.push_back(idx);
            inner_ratios.push_back(component.ratio);
        }
        if (inner_components.empty()) {
            failed.push_back(plan.source_hex);
            continue;
        }

        if (best.kind == TextureDoubleWallCombination::SameMixedBothWalls) {
            int inner_idx = find_existing_mixed(inner_components, inner_ratios, {});
            if (inner_idx < 0)
                inner_idx = add_virtual_mixed_filament(best.inner_recipe.matched_color_hex,
                                                      inner_components, inner_ratios);
            if (inner_idx < 0) {
                failed.push_back(plan.source_hex);
                continue;
            }
            // Both walls select this same mixed filament through the global
            // two-wall setting, so a duplicate wrapper entry is unnecessary.
            if (inner_idx >= (int)m_existing_filament_count) {
                m_filament_entries[inner_idx].name =
                    std::string(mode_name) + " same-mix two-wall " + best.composite_hex;
                m_filament_names[inner_idx] = m_filament_entries[inner_idx].name;
            }
            set_row_filament(row_index, inner_idx);
            changed = true;
            continue;
        }

        const int outer_idx = find_or_add_base_physical(best.outer_hex);
        if (outer_idx < 0) {
            failed.push_back(plan.source_hex);
            continue;
        }
        // A two-wall row whose inner wall is the outer filament itself prints
        // exactly the outer colour and cannot even be shown by the mixed
        // filament editor (an inner wall must differ from the outer wall). This
        // happens whenever the source colour equals one of the base colours, so
        // such a row keeps the plain physical filament instead of a wrapper.
        int inner_idx = inner_components.front();
        if (inner_components.size() == 1 && inner_idx == outer_idx) {
            set_row_filament(row_index, outer_idx);
            changed = true;
            continue;
        }
        if (inner_components.size() >= 2) {
            // Keep a separate recipe for each decomposed dual-wall owner, even
            // when a public mix or another owner's inner recipe has the same
            // components. Reserve the wrapper slot before creating its helper.
            if (m_filament_entries.size() + 2 > max_filament_count()) {
                m_filaments_dropped = true;
                failed.push_back(plan.source_hex);
                continue;
            }
            inner_idx = add_virtual_mixed_filament(best.inner_recipe.matched_color_hex,
                                                  inner_components, inner_ratios, {}, true);
            if (inner_idx < 0) {
                failed.push_back(plan.source_hex);
                continue;
            }
        }
        const std::vector<int> outer_components = {outer_idx, outer_idx};
        const std::vector<int> outer_ratios = {100, 0};
        const std::vector<int> inner_walls = {inner_idx};
        int wrapper_idx = find_existing_mixed(outer_components, outer_ratios, inner_walls);
        if (wrapper_idx < 0)
            wrapper_idx = add_virtual_mixed_filament(best.composite_hex, outer_components,
                                                     outer_ratios, inner_walls);
        if (wrapper_idx < 0) {
            failed.push_back(plan.source_hex);
            continue;
        }
        m_filament_entries[wrapper_idx].name =
            std::string(mode_name) + " two-wall " + best.composite_hex;
        m_filament_names[wrapper_idx] = m_filament_entries[wrapper_idx].name;
        set_row_filament(row_index, wrapper_idx);
        changed = true;
    }

    // Fallback rows must remain valid even when the project already uses
    // too many slots for every predicted recipe. Prefer an existing physical
    // filament and keep the failure in the summary shown below.
    const auto fallback_colors = texture_match_colors(m_filament_entries, m_filament_colors_rgba);
    for (size_t row_index = 0; row_index < m_mapping_rows.size(); ++row_index) {
        if (m_mapping_rows[row_index].target_filament_idx >= 0)
            continue;
        int fallback_idx = -1;
        double fallback_delta = std::numeric_limits<double>::max();
        for (size_t i = 0; i < m_filament_entries.size(); ++i) {
            if (!texture_entry_is_physical(m_filament_entries[i].kind))
                continue;
            const double delta = Slic3r::compute_delta_e(
                m_mapping_rows[row_index].source_color, fallback_colors[i]);
            if (delta < fallback_delta) {
                fallback_delta = delta;
                fallback_idx = (int)i;
            }
        }
        if (fallback_idx >= 0)
            set_row_filament(row_index, fallback_idx);
    }

    if (changed) {
        m_auto_mix_applied = true;
        m_double_wall_mapping_applied = true;
        compact_used_virtual_filaments();
        update_filament_color_map();
        rebuild_mapping_rows();
        update_drop_warning_visibility();
        update_auto_mix_reset_visibility();
    }
    if (!failed.empty()) {
        const wxString message = is_translucent
            ? wxString::Format(_L("%d color(s) could not be mapped to Translucent cmyw two-wall recipes because the recipe data was unavailable or the filament limit was reached."),
                               (int)failed.size())
            : is_rybw
            ? wxString::Format(_L("%d color(s) could not be mapped to RYBW two-wall recipes because the recipe data was unavailable or the filament limit was reached."),
                               (int)failed.size())
            : wxString::Format(_L("%d color(s) could not be mapped to CMYW two-wall recipes because the recipe data was unavailable or the filament limit was reached."),
                               (int)failed.size());
        MessageDialog dlg(this, message,
            auto_mix_mode_label(mode),
            wxOK | wxICON_INFORMATION);
        dlg.ShowModal();
    }
}

bool TextureImportDialog::apply_auto_standard_mix(TextureAutoMixMode mode)
{
    if (m_mapping_rows.empty())
        return false;

    const bool is_translucent = mode == TextureAutoMixMode::TranslucentCMYW;
    const std::string base_material = is_translucent
        ? kDecomposeHyperPlaTranslucentType : DEFAULT_VIRTUAL_FILAMENT_BASIC_TYPE;
    const std::string base_preset = is_translucent
        ? resolve_translucent_filament_preset_name() : m_default_virtual_filament_preset_name;
    if (is_translucent && base_preset.empty()) {
        show_missing_translucent_preset(this);
        return false;
    }
    size_t failed_count = 0;
    const bool changed = [&]() {
        // A mode switch replaces temporary rows. Allow the old and new recipes
        // to coexist privately, then check the final compacted layout. Keeping
        // old rows until then also preserves mappings whose lookup fails.
        auto live_state = std::tie(m_filament_colors_rgba, m_filament_color_strs,
            m_filament_names, m_filament_entries, m_new_filament_colors,
            m_new_filament_preset_names, m_new_mixed_filaments, m_current_matches,
            m_mapping_rows, m_filaments_dropped, m_double_wall_mapping_applied,
            m_auto_mix_applied);
        auto previous_state = std::apply([](const auto&... values) {
            return std::make_tuple(values...);
        }, live_state);
        ScopeGuard rollback([&] {
            live_state = std::move(previous_state);
            m_auto_mix_staging = false;
        });
        m_auto_mix_staging = true;

        m_filaments_dropped = false;
        m_double_wall_mapping_applied = false;
        auto find_or_add_base_physical = [this, is_translucent, &base_material, &base_preset](const std::string& color_hex) -> int {
            const std::string normalized = texture_normalize_color_hex(
                BaseColorSpectra::display_color_hex(color_hex, base_material));
            for (const auto& entry : m_filament_entries) {
                if (!texture_entry_is_physical(entry.kind))
                    continue;
                if (texture_normalize_color_hex(BaseColorSpectra::display_color_hex(entry.color_hex, base_material)) != normalized)
                    continue;
                if (is_translucent ? texture_entry_is_translucent_base(entry) : texture_entry_is_pla_basic(entry))
                    return entry.dialog_index;
            }

            return add_virtual_filament(parse_color_string(normalized), normalized, base_preset, base_material);
        };

        auto find_existing_mixed = [this](const std::vector<int>& component_indices, const std::vector<int>& ratios) -> int {
            for (const auto& entry : m_filament_entries) {
                if (!texture_entry_is_mixed(entry.kind) || entry.private_inner_mix || !entry.inner_wall_dialog_indices.empty() ||
                    entry.mixed_components.size() != component_indices.size() || entry.mixed_ratios.size() != ratios.size())
                    continue;
                bool same = true;
                for (size_t i = 0; i < component_indices.size(); ++i) {
                    if (entry.mixed_components[i] != (unsigned int)(component_indices[i] + 1) ||
                        entry.mixed_ratios[i] != ratios[i]) {
                        same = false;
                        break;
                    }
                }
                if (same)
                    return entry.dialog_index;
            }
            return -1;
        };

        bool changed = false;
        const auto recipe_mode = texture_recipe_mode(mode);

        // Map single-component results directly to the standard physical base.
        // Keep the existing mapping when a recipe cannot be created.

        auto set_row_filament = [this](size_t row_index, int filament_idx) {
            m_mapping_rows[row_index].target_filament_idx = filament_idx;
            if (row_index >= m_current_matches.size() ||
                filament_idx < 0 || filament_idx >= (int)m_filament_colors_rgba.size())
                return;
            m_current_matches[row_index].filament_index = filament_idx;
            m_current_matches[row_index].filament_color = m_filament_colors_rgba[filament_idx];
            m_current_matches[row_index].delta_e = Slic3r::compute_delta_e(
                m_current_matches[row_index].cluster_color, m_current_matches[row_index].filament_color);
            if (filament_idx >= (int)m_existing_filament_count)
                m_current_matches[row_index].delta_e = 0.0;
        };

        for (size_t row_index = 0; row_index < m_mapping_rows.size(); ++row_index) {
            const std::string source_hex = texture_normalize_color_hex(m_mapping_rows[row_index].source_hex);
            Slic3r::ColorDecomposeRgb target_rgb;
            if (!Slic3r::color_decompose_hex_to_rgb(source_hex, target_rgb)) {
                ++failed_count;
                continue;
            }

            auto recipe = Slic3r::lookup_standard_recipe(target_rgb, recipe_mode, DEFAULT_VIRTUAL_FILAMENT_BASIC_TYPE);
            if (!recipe.valid || recipe.components.empty()) {
                ++failed_count;
                continue;
            }

            std::vector<int> component_dialog_indices;
            std::vector<int> ratios;
            for (const auto& comp : recipe.components) {
                int component_idx = find_or_add_base_physical(comp.color_hex);
                if (component_idx < 0) {
                    component_dialog_indices.clear();
                    break;
                }
                component_dialog_indices.push_back(component_idx);
                ratios.push_back(comp.ratio);
            }
            if (component_dialog_indices.empty() || component_dialog_indices.size() != ratios.size()) {
                ++failed_count;
                continue;
            }

            if (component_dialog_indices.size() < 2) {
                set_row_filament(row_index, component_dialog_indices.front());
                changed = true;
                continue;
            }

            int mixed_idx = find_existing_mixed(component_dialog_indices, ratios);
            if (mixed_idx < 0)
                mixed_idx = add_virtual_mixed_filament(recipe.matched_color_hex, component_dialog_indices, ratios);
            if (mixed_idx < 0) {
                ++failed_count;
                continue;
            }

            set_row_filament(row_index, mixed_idx);
            changed = true;
        }

        if (!changed)
            return false;
        compact_used_virtual_filaments();
        if (m_filament_colors_rgba.size() > max_filament_count() ||
            physical_filament_count() > kMaxPhysicalFilaments) {
            // No partial result is published when the replacement itself does
            // not fit. Every row keeps its original mapping through rollback.
            failed_count = m_mapping_rows.size();
            return false;
        }
        m_auto_mix_applied = true;
        m_auto_mix_staging = false;
        rollback.reset();
        return true;
    }();

    if (changed) {
        update_filament_color_map();
        rebuild_mapping_rows();
        update_drop_warning_visibility();
        update_auto_mix_reset_visibility();
    }

    if (failed_count > 0) {
        const char* mode_name = is_translucent ? "Translucent CMYW" :
            (mode == TextureAutoMixMode::CMYW ? "CMYW" : "RYBW");
        const wxString message = wxString::Format(
            _L("%d color(s) could not be decomposed (%s data unavailable or filament limit reached) "
               "and keep their original filament mapping."),
            static_cast<int>(failed_count), mode_name);
        MessageDialog dlg(this, message, _L("One-click auto-mix"), wxOK | wxICON_INFORMATION);
        dlg.ShowModal();
    }
    return changed;
}

void TextureImportDialog::reset_auto_mix()
{
    if (m_state != TextureImportState::Ready || !m_auto_mix_applied)
        return;

    // Clear mixed filament references so the compact inside do_auto_match()
    // removes them (and their exclusively-owned base physicals) from the
    // filament arrays, giving the baseline matching a clean starting state.
    for (auto& m : m_current_matches) {
        if (m.filament_index >= 0 && m.filament_index < (int)m_filament_entries.size() &&
            texture_entry_is_mixed(m_filament_entries[m.filament_index].kind)) {
            m.filament_index = -1;
        }
    }

    // Re-run the baseline auto-match (same flow as the auto-merge toggle) so the
    // mapping reverts to the pre-mix state: every colour matches an existing
    // physical filament or a virtual physical filament, with no mixed filaments.
    const auto previous_matches = m_current_matches;
    do_auto_match();
    restore_current_match_order(previous_matches);
    compact_used_virtual_filaments();
    update_filament_color_map();
    rebuild_mapping_rows();
    update_drop_warning_visibility();
    update_auto_mix_reset_visibility();
}

void TextureImportDialog::update_auto_mix_reset_visibility()
{
    if (!m_btn_mix_reset)
        return;
    if (m_btn_mix_reset->Show(m_auto_mix_applied)) {
        if (wxWindow* parent = m_btn_mix_reset->GetParent())
            parent->Layout();
    }
}

bool TextureImportDialog::add_decomposed_mixed_filament(size_t row_index)
{
    if (row_index >= m_mapping_rows.size())
        return false;

    std::vector<std::string> physical_colors;
    std::vector<std::string> physical_names;
    std::vector<std::string> physical_types;
    std::vector<int> physical_dialog_indices;
    std::vector<size_t> physical_config_indices;
    auto& preset_bundle = *wxGetApp().preset_bundle;
    for (const auto& entry : m_filament_entries) {
        if (entry.kind != TextureFilamentKind::ExistingPhysical)
            continue;
        physical_colors.push_back(entry.color_hex);
        physical_names.push_back(entry.name);
        const size_t cfg_idx = entry.project_config_index;
        Preset* preset = nullptr;
        if (cfg_idx < preset_bundle.filament_presets.size())
            preset = preset_bundle.filaments.find_preset(preset_bundle.filament_presets[cfg_idx]);
        std::string ftype = filament_type_for_color_decompose(preset);
        // Material filters and physical-slot reuse must share the preset family;
        // the user-facing name is already supplied separately in physical_names.
        if (ftype.empty())
            ftype = kDecomposePlaShortType;
        physical_types.push_back(ftype);
        physical_dialog_indices.push_back(entry.dialog_index);
        physical_config_indices.push_back(cfg_idx);
    }
    if (physical_colors.empty())
        return false;

    wxColour target(m_mapping_rows[row_index].source_hex);
    ColorDecomposeDialog dlg(this, -1, target, physical_colors, physical_names, physical_types,
                             m_filament_entries.size(), max_filament_count(),
                             std::move(physical_config_indices), m_allow_double_wall,
                             physical_filament_count() - physical_colors.size());
    // Count "new physical filaments" with the exact reuse rule of the write-back
    // loop below: a base color is only new if no existing OR virtual official
    // Bambu Basic filament already carries that color. This keeps the dialog's
    // filament-limit pre-check consistent with what add_decomposed_mixed_filament
    // will actually create, so already-present virtual base colors are not
    // double counted (which previously could wrongly disable OK).
    auto count_missing_physical = [this](const ColorDecomposeResult& result) -> size_t {
        std::set<std::string> missing_colors;
        auto count_components = [&](const std::vector<DecomposeComponent>& components) {
            for (const DecomposeComponent& comp : components) {
                if (comp.filament_index > 0)
                    continue;
                const std::string comp_hex = texture_normalize_color_hex(
                    comp.colour.GetAsString(wxC2S_HTML_SYNTAX).ToStdString());
                bool found = false;
                for (const auto& entry : m_filament_entries) {
                    if (texture_entry_is_physical(entry.kind) &&
                        (decompose_material_type(result.mode) == kDecomposeHyperPlaTranslucentType
                            ? texture_entry_is_translucent_base(entry) : texture_entry_official_basic(entry)) &&
                        texture_normalize_color_hex(entry.color_hex) == comp_hex) {
                        found = true;
                        break;
                    }
                }
                if (!found)
                    missing_colors.insert(comp_hex);
            }
        };
        count_components(result.components);
        count_components(result.inner_wall_components);
        return missing_colors.size();
    };
    dlg.set_missing_physical_calculator(count_missing_physical);
    if (dlg.ShowModal() != wxID_OK)
        return false;

    const ColorDecomposeResult result = dlg.get_result();
    const bool double_wall = result.mode == DecomposeMode::DoubleWallCMYW ||
                             result.mode == DecomposeMode::DoubleWallRYBW ||
                             result.mode == DecomposeMode::DoubleWallTranslucentCMYW;
    if (double_wall && !m_allow_double_wall)
        return false;
    if (result.components.empty() || (double_wall && result.inner_wall_components.empty()))
        return false;
    // Ordinary decomposition keeps the original mapping unless it yields a mix.
    if (!double_wall && result.components.size() < 2)
        return false;
    bool same_wall_recipe = double_wall && result.components.size() == result.inner_wall_components.size();
    for (size_t i = 0; same_wall_recipe && i < result.components.size(); ++i) {
        same_wall_recipe = result.components[i].colour == result.inner_wall_components[i].colour &&
                           result.components[i].ratio == result.inner_wall_components[i].ratio;
    }
    const size_t mixed_slots = double_wall && !same_wall_recipe
        ? (result.inner_wall_components.size() >= 2 ? 2 : 1)
        : (result.components.size() >= 2 ? 1 : 0);
    const size_t missing = count_missing_physical(result);
    if (physical_filament_count() + missing > kMaxPhysicalFilaments ||
        m_filament_entries.size() + missing + mixed_slots > max_filament_count()) {
        m_filaments_dropped = true;
        return false;
    }

    const std::string base_material = decompose_material_type(result.mode);
    const bool is_translucent = base_material == kDecomposeHyperPlaTranslucentType;
    const std::string base_preset = is_translucent
        ? resolve_translucent_filament_preset_name() : m_default_virtual_filament_preset_name;
    if (is_translucent && base_preset.empty() && count_missing_physical(result) > 0) {
        show_missing_translucent_preset(this);
        return false;
    }
    std::map<std::string, int> resolved_base_indices;
    auto resolve_components = [&](const std::vector<DecomposeComponent>& components,
                                  std::vector<int>& indices, std::vector<int>& ratios) {
        for (const DecomposeComponent& comp : components) {
            ratios.push_back(comp.ratio);
            if (comp.filament_index > 0) {
                const size_t physical_idx = (size_t)(comp.filament_index - 1);
                if (physical_idx >= physical_dialog_indices.size())
                    return false;
                indices.push_back(physical_dialog_indices[physical_idx]);
                continue;
            }
            const std::string comp_hex = texture_normalize_color_hex(
                comp.colour.GetAsString(wxC2S_HTML_SYNTAX).ToStdString());
            const auto resolved = resolved_base_indices.find(comp_hex);
            if (resolved != resolved_base_indices.end()) {
                indices.push_back(resolved->second);
                continue;
            }
            int existing_idx = -1;
            for (const auto& entry : m_filament_entries) {
                if (texture_entry_is_physical(entry.kind) &&
                    (decompose_material_type(result.mode) == kDecomposeHyperPlaTranslucentType
                        ? texture_entry_is_translucent_base(entry) : texture_entry_official_basic(entry)) &&
                    texture_normalize_color_hex(entry.color_hex) == comp_hex) {
                    existing_idx = entry.dialog_index;
                    break;
                }
            }
            if (existing_idx < 0) {
                existing_idx = add_virtual_filament(parse_color_string(comp_hex), comp_hex,
                                                     base_preset, base_material);
                if (existing_idx < 0)
                    return false;
            }
            resolved_base_indices.emplace(comp_hex, existing_idx);
            indices.push_back(existing_idx);
        }
        return true;
    };

    std::vector<int> component_dialog_indices;
    std::vector<int> ratios;
    if (!resolve_components(result.components, component_dialog_indices, ratios))
        return false;
    const std::string mixed_hex = texture_normalize_color_hex(
        result.matched_color.GetAsString(wxC2S_HTML_SYNTAX).ToStdString());
    int mixed_idx = -1;
    if (double_wall && !same_wall_recipe) {
        std::vector<int> inner_components;
        std::vector<int> inner_ratios;
        if (!resolve_components(result.inner_wall_components, inner_components, inner_ratios))
            return false;
        int inner_idx = inner_components.front();
        if (inner_components.size() >= 2) {
            const std::string inner_hex = texture_normalize_color_hex(
                result.inner_wall_color.GetAsString(wxC2S_HTML_SYNTAX).ToStdString());
            inner_idx = add_virtual_mixed_filament(inner_hex, inner_components, inner_ratios, {}, true);
            if (inner_idx < 0)
                return false;
        }
        if (component_dialog_indices.size() == 1) {
            component_dialog_indices.push_back(component_dialog_indices.front());
            ratios = {100, 0};
        }
        mixed_idx = add_virtual_mixed_filament(mixed_hex, component_dialog_indices, ratios, {inner_idx});
    } else if (component_dialog_indices.size() == 1) {
        mixed_idx = component_dialog_indices.front();
    } else {
        mixed_idx = add_virtual_mixed_filament(mixed_hex, component_dialog_indices, ratios);
    }
    if (mixed_idx < 0)
        return false;
    if (double_wall)
        m_double_wall_mapping_applied = true;

    m_mapping_rows[row_index].target_filament_idx = mixed_idx;
    if (row_index < m_current_matches.size())
        m_current_matches[row_index].filament_index = mixed_idx;
    rebuild_mapping_rows();
    update_filament_color_map();
    return true;
}

void TextureImportDialog::dismiss_filament_popup_on_wheel(wxMouseEvent& evt)
{
    dismiss_filament_popup();
    evt.Skip();
}

void TextureImportDialog::show_filament_popup(size_t row_index)
{
    if (row_index >= m_mapping_rows.size()) return;

    if (m_skip_next_filament_popup_row == (int)row_index) {
        m_skip_next_filament_popup_row = -1;
        return;
    }

    if (m_filament_popup && m_filament_popup->IsShown()) {
        if (m_filament_popup_row == (int)row_index) {
            dismiss_filament_popup();
            return;
        }
        dismiss_filament_popup();
    }

    const auto display_numbers = compute_display_numbers();
    auto display_number = [display_numbers](int idx) -> int {
        return (idx >= 0 && idx < (int)display_numbers.size() && display_numbers[idx] > 0)
            ? display_numbers[idx] : idx + 1;
    };

    auto on_select = [this, row_index, display_number](int idx) {
        if (row_index >= m_mapping_rows.size()) return;
        m_mapping_rows[row_index].target_filament_idx = idx;
        if (row_index < m_current_matches.size())
            m_current_matches[row_index].filament_index = idx;
        if (m_mapping_rows[row_index].target_panel) {
            wxString label = (idx >= 0 && idx < (int)m_filament_names.size())
                ? filament_name_to_wx_string(m_filament_names[idx])
                : wxString::Format("Filament %d", display_number(idx));
            m_mapping_rows[row_index].target_panel->SetToolTip(label);
            m_mapping_rows[row_index].target_panel->Refresh();
        }
        update_filament_color_map();
    };

    auto on_add_filament = [this, row_index](wxColour clr) {
        std::array<float, 4> rgba = {clr.Red() / 255.f, clr.Green() / 255.f,
                                     clr.Blue() / 255.f, 1.0f};
        std::string hex = wxString::Format("#%02X%02X%02X",
            clr.Red(), clr.Green(), clr.Blue()).ToStdString();
        int new_idx = add_virtual_filament(rgba, hex);
        if (new_idx < 0)
            return;

        if (row_index < m_mapping_rows.size()) {
            m_mapping_rows[row_index].target_filament_idx = new_idx;
            if (row_index < m_current_matches.size())
                m_current_matches[row_index].filament_index = new_idx;
        }
        rebuild_mapping_rows();
        update_filament_color_map();
    };

    auto on_decompose_color = [this, row_index]() {
        CallAfter([this, row_index]() {
            add_decomposed_mixed_filament(row_index);
        });
    };

    wxPanel* tp = m_mapping_rows[row_index].target_panel;
    if (!tp) return;

    auto on_close = [this, row_index](bool closed_by_action) {
        if (m_filament_popup_row == (int)row_index) {
            m_filament_popup = nullptr;
            m_filament_popup_row = -1;
            if (row_index < m_mapping_rows.size())
                m_mapping_rows[row_index].target_panel->Refresh(false);
        }
        if (!closed_by_action) {
            m_skip_next_filament_popup_row = (int)row_index;
            CallAfter([this, row_index]() {
                if (m_skip_next_filament_popup_row == (int)row_index)
                    m_skip_next_filament_popup_row = -1;
            });
        }
    };

    const int current = m_mapping_rows[row_index].target_filament_idx;
    const bool mixed = current >= 0 && size_t(current) < m_filament_entries.size() &&
                       texture_entry_is_mixed(m_filament_entries[current].kind);
    auto* popup = new FilamentSelectPopup(
        this, m_filament_entries, m_filament_colors_rgba, m_filament_names,
        m_existing_filament_count, tp->GetSize().x, tp, mapping_card_font(*tp, mixed), on_select, on_add_filament,
        on_decompose_color,
        [this]() { return can_add_virtual_filament(); },
        on_close,
        display_numbers);

    wxPoint pos = tp->ClientToScreen(wxPoint(0, tp->GetSize().y));
    wxRect display_rect;
    int display_idx = wxDisplay::GetFromPoint(pos);
    if (display_idx != wxNOT_FOUND)
        display_rect = wxDisplay(display_idx).GetClientArea();
    else
        display_rect = wxDisplay().GetClientArea();
    pos.x = std::clamp(pos.x, display_rect.GetLeft(),
                       std::max(display_rect.GetLeft(), display_rect.GetRight() - popup->GetSize().x));
    popup->Position(pos, wxSize(0, 0));
    popup->Bind(wxEVT_DESTROY, [this, popup](wxWindowDestroyEvent& e) {
        e.Skip();
        if (m_filament_popup == popup) {
            m_filament_popup = nullptr;
            m_filament_popup_row = -1;
        }
    });
    m_filament_popup = popup;
    m_filament_popup_row = (int)row_index;
    tp->Refresh(false);
    popup->Popup();
}

void TextureImportDialog::do_auto_match()
{
    if (m_painted.cluster_colors.empty()) return;

    // do_auto_match() always rebuilds the baseline mapping without any mixed
    // filaments, so it is the common entry for every "revert one-click mix"
    // path. Clear the applied flag here; callers refresh the reset button.
    m_auto_mix_applied = false;
    m_double_wall_mapping_applied = false;

    // Reset the "filaments were dropped" flag at the start of every run, so it
    // strictly reflects what happens during *this* match (no historical
    // accumulation). add_virtual_filament() will flip it back to true if and
    // only if it hits the global filament cap below.
    m_filaments_dropped = false;

    // Drop any virtual filaments left over from previous match runs that the
    // current m_current_matches no longer references. Without this, the
    // residual virtual filaments inflate m_filament_colors_rgba.size() at the
    // entry of this match, which can make add_virtual_filament() fail (and
    // wrongly flip m_filaments_dropped to true) even when the *real* count
    // of needed virtual filaments for this run is well below the global cap.
    // This is purely a state cleanup; it does not change any mapping rule.
    compact_used_virtual_filaments();

    const auto previous_matches = m_current_matches;

    std::map<std::array<std::size_t, 3>, int> previous_virtual_by_cluster;
    for (const auto& match : previous_matches) {
        if (match.filament_index >= (int)m_existing_filament_count &&
            match.filament_index < (int)m_filament_entries.size() &&
            texture_entry_is_physical(m_filament_entries[match.filament_index].kind)) {
            previous_virtual_by_cluster[match.cluster_color] = match.filament_index;
        }
    }

    auto find_virtual_filament_by_color = [this](const std::array<std::size_t, 3>& color) -> int {
        std::string hex = rgb_to_hex(color).ToStdString();
        for (size_t i = m_existing_filament_count; i < m_filament_color_strs.size(); ++i) {
            if (m_filament_color_strs[i] == hex &&
                i < m_filament_entries.size() && texture_entry_is_physical(m_filament_entries[i].kind))
                return (int)i;
        }
        return -1;
    };

    auto get_or_add_virtual_filament = [this, &previous_virtual_by_cluster, &find_virtual_filament_by_color](
        const std::array<std::size_t, 3>& color) -> int {
        auto previous_it = previous_virtual_by_cluster.find(color);
        if (previous_it != previous_virtual_by_cluster.end() &&
            previous_it->second >= (int)m_existing_filament_count &&
            previous_it->second < (int)m_filament_colors_rgba.size()) {
            return previous_it->second;
        }

        int existing_idx = find_virtual_filament_by_color(color);
        if (existing_idx >= 0)
            return existing_idx;

        std::array<float, 4> rgba = {
            color[0] / 255.f,
            color[1] / 255.f,
            color[2] / 255.f,
            1.f
        };
        return add_virtual_filament(rgba, rgb_to_hex(color).ToStdString());
    };

    if (m_auto_merge_cb && m_auto_merge_cb->GetValue()) {
        // Match clusters to closest existing filaments
        std::vector<std::string> names;
        for (size_t i = 0; i < m_existing_filament_count; ++i)
            names.push_back(m_filament_names.size() > i ? m_filament_names[i] : "Filament " + std::to_string(i + 1));

        auto existing_filament_colors = texture_match_colors(m_filament_entries, m_filament_colors_rgba);
        existing_filament_colors.resize(std::min(m_existing_filament_count, existing_filament_colors.size()));

        m_current_matches = Slic3r::match_clusters_to_filaments(
            m_painted.cluster_colors, existing_filament_colors, names);
        for (auto& match : m_current_matches)
            if (match.filament_index >= 0 && size_t(match.filament_index) < m_filament_colors_rgba.size())
                match.filament_color = m_filament_colors_rgba[match.filament_index];

        // For clusters with poor match (CIEDE2000 ΔE > 5), create virtual filaments.
        constexpr double NEW_FILAMENT_THRESHOLD = 5.0;
        std::map<std::array<std::size_t, 3>, int> virtual_color_index;

        for (auto& m : m_current_matches) {
            if (m.delta_e <= NEW_FILAMENT_THRESHOLD)
                continue;

            auto it = virtual_color_index.find(m.cluster_color);
            if (it != virtual_color_index.end()) {
                m.filament_index = it->second;
            } else {
                int new_idx = get_or_add_virtual_filament(m.cluster_color);
                if (new_idx >= 0)
                    virtual_color_index[m.cluster_color] = new_idx;
                m.filament_index = new_idx >= 0 ? new_idx : find_closest_filament_index(m.cluster_color);
            }
            if (m.filament_index >= 0 && m.filament_index < (int)m_filament_colors_rgba.size()) {
                m.filament_color = m_filament_colors_rgba[m.filament_index];
                m.delta_e = Slic3r::compute_delta_e(m.cluster_color, m.filament_color);
                if (m.filament_index >= (int)m_existing_filament_count)
                    m.delta_e = 0.0;
            }
        }
    } else {
        // Keep all virtual filaments in this dialog; unused ones are pruned only on OK.
        m_current_matches.clear();
        std::map<std::array<std::size_t, 3>, int> virtual_map;

        for (size_t i = 0; i < m_painted.cluster_colors.size(); ++i) {
            const auto& cc = m_painted.cluster_colors[i];
            Slic3r::FilamentMatch fm;
            fm.cluster_index = (int)i;
            fm.cluster_color = cc;

            auto it = virtual_map.find(cc);
            if (it != virtual_map.end()) {
                fm.filament_index = it->second;
            } else {
                int idx = get_or_add_virtual_filament(cc);
                if (idx >= 0)
                    virtual_map[cc] = idx;
                fm.filament_index = idx >= 0 ? idx : find_closest_filament_index(cc);
            }
            if (fm.filament_index >= 0 && fm.filament_index < (int)m_filament_colors_rgba.size()) {
                fm.filament_color = m_filament_colors_rgba[fm.filament_index];
                fm.delta_e = Slic3r::compute_delta_e(fm.cluster_color, fm.filament_color);
                if (fm.filament_index >= (int)m_existing_filament_count)
                    fm.delta_e = 0.0;
            }
            m_current_matches.push_back(fm);
        }
    }

    update_filament_color_map();
}

void TextureImportDialog::rebuild_mapping_rows()
{
    m_mapping_scroll->Freeze();
    m_mapping_sizer->Clear(true);
    m_mapping_rows.clear();

    if (m_current_matches.empty()) {
        m_mapping_scroll->FitInside();
        m_mapping_scroll->Thaw();
        return;
    }

    auto get_target_wxcolor = [this](int idx) -> wxColour {
        if (idx >= 0 && idx < (int)m_filament_colors_rgba.size()) {
            const auto& c = m_filament_colors_rgba[idx];
            return wxColour((unsigned char)(c[0] * 255.f),
                            (unsigned char)(c[1] * 255.f),
                            (unsigned char)(c[2] * 255.f));
        }
        return wxColour(128, 128, 128);
    };

    const auto display_numbers = compute_display_numbers();
    auto display_number = [display_numbers](int idx) -> int {
        return (idx >= 0 && idx < (int)display_numbers.size() && display_numbers[idx] > 0)
            ? display_numbers[idx] : idx + 1;
    };

    auto get_filament_label = [this, display_number, display_numbers](int idx) -> wxString {
        if (idx >= 0 && idx < (int)m_filament_entries.size() &&
            !texture_wall_layers(m_filament_entries[idx]).empty())
            return texture_wall_layer_tooltip(m_filament_entries[idx], m_filament_entries, display_numbers);
        if (idx >= 0 && idx < (int)m_filament_names.size())
            return filament_name_to_wx_string(m_filament_names[idx]);
        return wxString::Format("Filament %d", display_number(idx));
    };

    const wxColour dash_clr   = dark_or(wxColour(179, 179, 179), wxColour(100, 100, 106));
    const wxColour hex_fg     = texture_import_text_colour();
    const wxColour name_fg    = DialogStyle::Text();
    wxBitmap arrow = create_scaled_bitmap(is_dark() ? "settings_dropdown_arrow_dark" : "settings_dropdown_arrow_light",
                                           m_mapping_scroll, 16);
#ifdef __WXMSW__
    arrow.SetScaleFactor(1.0);
#endif
    // dark_or(light, dark): #EFF0F6 in light mode, #2B2B2B in dark mode.
    const wxColour src_bg     = dark_or(wxColour("#EFF0F6"), wxColour("#2B2B2B"));

    m_mapping_rows.resize(m_current_matches.size());
    for (size_t ci = 0; ci < m_current_matches.size(); ++ci) {
        auto& row = m_mapping_rows[ci];
        row.cluster_id = m_current_matches[ci].cluster_index;
        row.source_color = m_current_matches[ci].cluster_color;
        row.source_hex = rgb_to_hex(row.source_color).ToStdString();
        row.target_filament_idx = m_current_matches[ci].filament_index;

        wxColour src_wx_color(
            (unsigned char)row.source_color[0],
            (unsigned char)row.source_color[1],
            (unsigned char)row.source_color[2]);

        // --- Row container ---
        wxPanel* row_panel = new wxPanel(m_mapping_scroll, wxID_ANY);
        row_panel->SetBackgroundColour(m_mapping_scroll->GetBackgroundColour());
        row_panel->Bind(wxEVT_MOUSEWHEEL, &TextureImportDialog::dismiss_filament_popup_on_wheel, this);
        wxBoxSizer* row_sizer = new wxBoxSizer(wxHORIZONTAL);

        // --- Source card (dashed border, circle + hex) ---
        const int src_w = FromDIP(106);
        const int row_h = FromDIP(36);
        row.source_panel = new wxPanel(row_panel, wxID_ANY, wxDefaultPosition, wxSize(src_w, row_h),
                                       wxTAB_TRAVERSAL | wxFULL_REPAINT_ON_RESIZE);
        row.source_panel->SetMinSize(wxSize(src_w, row_h));
        row.source_panel->SetMaxSize(wxSize(src_w, row_h));
        row.source_panel->SetBackgroundStyle(wxBG_STYLE_PAINT);
        row.source_panel->SetBackgroundColour(src_bg);

        row.source_panel->Bind(wxEVT_PAINT, [this, ci, src_wx_color, src_bg, hex_fg](wxPaintEvent& e) {
            auto* p = static_cast<wxPanel*>(e.GetEventObject());
            wxAutoBufferedPaintDC dc(p);
            wxSize sz = p->GetClientSize();

            // Clear with the row background so the rounded corners blend in.
            dc.SetBrush(wxBrush(p->GetParent()->GetBackgroundColour()));
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.DrawRectangle(0, 0, sz.x, sz.y);

            // Filled card, no border.
            dc.SetBrush(wxBrush(src_bg));
            dc.SetPen(*wxTRANSPARENT_PEN);
            int r = p->FromDIP(8);
            dc.DrawRoundedRectangle(0, 0, sz.x, sz.y, r);

            // Color circle 20px
            int cd = p->FromDIP(20);
            int cx = p->FromDIP(10);
            int cy = (sz.y - cd) / 2;
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(src_wx_color));
            dc.DrawEllipse(cx, cy, cd, cd);
            draw_filament_swatch_ellipse_border(dc, src_wx_color, cx, cy, cd, cd);

            if (ci < m_mapping_rows.size()) {
                wxFont hex_font = p->GetFont();
                hex_font.SetPointSize(9);
                dc.SetFont(hex_font);
                dc.SetTextForeground(hex_fg);
                wxString hex_str = wxString::Format("# %s", m_mapping_rows[ci].source_hex.substr(1));
                wxSize tsz = dc.GetTextExtent(hex_str);
                dc.DrawText(hex_str, cx + cd + p->FromDIP(6), (sz.y - tsz.y) / 2);
            }
        });
        row.source_panel->Bind(wxEVT_SIZE, [](wxSizeEvent& e) {
            e.Skip();
            static_cast<wxWindow*>(e.GetEventObject())->Refresh();
        });
        row.source_panel->Bind(wxEVT_MOUSEWHEEL, &TextureImportDialog::dismiss_filament_popup_on_wheel, this);

        row_sizer->Add(row.source_panel, 0, wxEXPAND);

        // --- Arrow panel (dashed arrow) ---
        const int arrow_w = FromDIP(16);
        wxPanel* arrow_panel = new wxPanel(row_panel, wxID_ANY, wxDefaultPosition, wxSize(arrow_w, row_h));
        arrow_panel->SetMinSize(wxSize(arrow_w, row_h));
        arrow_panel->SetMaxSize(wxSize(arrow_w, row_h));
        arrow_panel->SetBackgroundStyle(wxBG_STYLE_PAINT);
        arrow_panel->Bind(wxEVT_MOUSEWHEEL, &TextureImportDialog::dismiss_filament_popup_on_wheel, this);
        arrow_panel->Bind(wxEVT_PAINT, [dash_clr](wxPaintEvent& e) {
            auto* p = static_cast<wxPanel*>(e.GetEventObject());
            wxAutoBufferedPaintDC dc(p);
            wxSize sz = p->GetClientSize();

            dc.SetBrush(wxBrush(p->GetParent()->GetBackgroundColour()));
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.DrawRectangle(0, 0, sz.x, sz.y);

            int mid_y = sz.y / 2;
            int margin = p->FromDIP(2);
            int arrow_tip = sz.x - margin;
            int arrow_start = margin;

            wxPen dash_pen(dash_clr, p->FromDIP(1), wxPENSTYLE_SHORT_DASH);
            dc.SetPen(dash_pen);
            dc.DrawLine(arrow_start, mid_y, arrow_tip - p->FromDIP(4), mid_y);

            int ah = p->FromDIP(4);
            wxPoint tri[3] = {
                {arrow_tip, mid_y},
                {arrow_tip - ah, mid_y - ah / 2},
                {arrow_tip - ah, mid_y + ah / 2}
            };
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(dash_clr));
            dc.DrawPolygon(3, tri);
        });

        row_sizer->Add(arrow_panel, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, FromDIP(4));

        // --- Target card (numbered square + material name + chevron) ---
        row.target_panel = new wxPanel(row_panel, wxID_ANY, wxDefaultPosition, wxSize(-1, row_h),
                                       wxTAB_TRAVERSAL | wxFULL_REPAINT_ON_RESIZE);
        // ScrollArea reserves its own track. Only the swatch and arrow have
        // fixed widths so the target always fits the remaining viewport.
        row.target_panel->SetMinSize(wxSize(0, row_h));
        BindParameterControlFeedback(*row.target_panel);
        row.target_panel->SetToolTip(get_filament_label(row.target_filament_idx));
        row.target_panel->SetBackgroundStyle(wxBG_STYLE_PAINT);
        row.target_panel->SetCursor(wxCursor(wxCURSOR_HAND));

        row.target_panel->Bind(wxEVT_PAINT, [this, ci, get_target_wxcolor, get_filament_label,
                                              display_number, display_numbers, name_fg, arrow](wxPaintEvent& e) {
            auto* p = static_cast<wxPanel*>(e.GetEventObject());
            wxAutoBufferedPaintDC dc(p);
            wxSize sz = p->GetClientSize();

            dc.SetBrush(wxBrush(p->GetParent()->GetBackgroundColour()));
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.DrawRectangle(0, 0, sz.x, sz.y);

            if (ci >= m_mapping_rows.size()) return;
            int fil_idx = m_mapping_rows[ci].target_filament_idx;

            const wxRect rect = p->GetClientRect();
            dc.SetBrush(wxBrush(DialogStyle::Chrome()));
            dc.SetPen(wxPen(DialogStyle::Divider()));
            dc.DrawRoundedRectangle(rect, p->FromDIP(4));
            if (m_filament_popup_row == int(ci))
                PopupListStyle::PaintRow(dc, *p, rect, PopupListStyle::SelectionColour());
            else if (p->IsEnabled() && p->GetScreenRect().Contains(wxGetMousePosition()))
                PopupListStyle::PaintRow(dc, *p, rect, PopupListStyle::HoverColour(wxGetMouseState().LeftIsDown()));

            // Reserve the same trailing inset as the mix selector for all three
            // kinds of content (single material, percentages and wall layers).
            const wxSize arrow_size = arrow.GetLogicalSize();
            const int arrow_x = sz.x - p->FromDIP(4) - arrow_size.x;
            dc.DrawBitmap(arrow, arrow_x, (sz.y - arrow_size.y) / 2, true);
            const int content_right = arrow_x - p->FromDIP(4);
            const bool mixed = fil_idx >= 0 && size_t(fil_idx) < m_filament_entries.size() &&
                               texture_entry_is_mixed(m_filament_entries[fil_idx].kind);
            dc.SetFont(PopupListStyle::ListFont(*p, mapping_card_font(*p, mixed)));
            if (mixed) {
                const TextureFilamentEntry& entry = m_filament_entries[fil_idx];

                int x = p->FromDIP(6);
                const int sw = p->FromDIP(20);
                const int sw_r = p->FromDIP(4);
                const int sw_y = (sz.y - sw) / 2;
                const auto layers = texture_wall_layers(entry);
                if (!layers.empty())
                    draw_texture_wall_layers(dc, p, wxRect(x, p->FromDIP(2),
                        content_right - x, sz.y - p->FromDIP(4)), layers, m_filament_colors_rgba, display_numbers, entry.color_hex);
                for (size_t mi = 0; layers.empty() && mi < entry.mixed_components.size() && mi < entry.mixed_ratios.size(); ++mi) {
                    const wxString pct = wxString::Format("%d%%", entry.mixed_ratios[mi]);
                    const wxSize pct_sz = dc.GetTextExtent(pct);
                    const wxSize plus_sz = dc.GetTextExtent("+");
                    const int gap = mi > 0 ? plus_sz.x + p->FromDIP(4) : 0;
                    dc.SetTextForeground(name_fg);
                    if (x + gap + sw + p->FromDIP(5) + pct_sz.x > content_right) {
                        const wxSize dots = dc.GetTextExtent("...");
                        if (x + dots.x <= content_right)
                            dc.DrawText("...", x, (sz.y - dots.y) / 2);
                        break;
                    }
                    if (mi > 0) {
                        dc.DrawText("+", x, (sz.y - plus_sz.y) / 2);
                        x += gap;
                    }

                    const unsigned int comp_id = entry.mixed_components[mi];
                    const int comp_idx = comp_id >= 1 ? (int)comp_id - 1 : -1;
                    wxColour comp_clr("#D9D9D9");
                    if (comp_idx >= 0 && comp_idx < (int)m_filament_colors_rgba.size()) {
                        const auto& c = m_filament_colors_rgba[comp_idx];
                        comp_clr = wxColour((unsigned char)(c[0] * 255.f),
                                            (unsigned char)(c[1] * 255.f),
                                            (unsigned char)(c[2] * 255.f));
                    }

                    dc.SetPen(*wxTRANSPARENT_PEN);
                    dc.SetBrush(wxBrush(comp_clr));
                    dc.DrawRoundedRectangle(x, sw_y, sw, sw, sw_r);
                    draw_filament_swatch_border(dc, comp_clr, x, sw_y, sw, sw, sw_r);

                    wxString num_str = wxString::Format("%d", display_number(comp_idx));
                    wxSize nsz = dc.GetTextExtent(num_str);
                    dc.SetTextForeground(comp_clr.GetLuminance() < 0.6 ? *wxWHITE : texture_import_gray9000());
                    dc.DrawText(num_str, x + (sw - nsz.x) / 2, sw_y + (sw - nsz.y) / 2);
                    x += sw + p->FromDIP(5);

                    dc.SetTextForeground(name_fg);
                    dc.DrawText(pct, x, (sz.y - pct_sz.y) / 2);
                    x += pct_sz.x + p->FromDIP(5);
                }
                return;
            }

            // Numbered color square 20x20, rounded 4px
            int sq = p->FromDIP(20);
            int sq_x = p->FromDIP(8);
            int sq_y = (sz.y - sq) / 2;
            int sq_r = p->FromDIP(4);
            wxColour fil_clr = get_target_wxcolor(fil_idx);
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(fil_clr));
            dc.DrawRoundedRectangle(sq_x, sq_y, sq, sq, sq_r);
            draw_filament_swatch_border(dc, fil_clr, sq_x, sq_y, sq, sq, sq_r);

            {
                dc.SetTextForeground(fil_clr.GetLuminance() < 0.6 ? *wxWHITE : texture_import_gray9000());
                wxString num_str = wxString::Format("%d", display_number(fil_idx));
                wxSize nsz = dc.GetTextExtent(num_str);
                dc.DrawText(num_str, sq_x + (sq - nsz.x) / 2, sq_y + (sq - nsz.y) / 2);
            }

            // Brand icon + material name
            {
                dc.SetTextForeground(name_fg);
                wxString name_str = get_filament_label(fil_idx);
                int text_x = draw_brand_icon_and_strip(dc, p, name_str, sq_x + sq + p->FromDIP(8), sz.y / 2);
                int max_text_w = content_right - text_x;
                if (max_text_w > 0) {
                    name_str = ellipsize_text(dc, name_str, max_text_w);
                    wxSize tsz = dc.GetTextExtent(name_str);
                    dc.DrawText(name_str, text_x, (sz.y - tsz.y) / 2);
                }
            }
        });

        row.target_panel->Bind(wxEVT_LEFT_DOWN, [this, ci](wxMouseEvent&) {
            show_filament_popup(ci);
        });
        row.target_panel->Bind(wxEVT_SIZE, [](wxSizeEvent& e) {
            e.Skip();
            static_cast<wxWindow*>(e.GetEventObject())->Refresh();
        });
        row.target_panel->Bind(wxEVT_MOUSEWHEEL, &TextureImportDialog::dismiss_filament_popup_on_wheel, this);

        row_sizer->Add(row.target_panel, 1, wxEXPAND);

        row_panel->SetSizer(row_sizer);
        m_mapping_sizer->Add(row_panel, 0, wxEXPAND | wxBOTTOM, FromDIP(12));
    }

    m_mapping_scroll->FitInside();
    m_mapping_scroll->Layout();
    m_mapping_scroll->Thaw();
}

std::vector<Slic3r::FilamentMatch> TextureImportDialog::build_matches_from_rows() const
{
    std::vector<Slic3r::FilamentMatch> matches(m_mapping_rows.size());
    for (size_t i = 0; i < m_mapping_rows.size(); ++i) {
        auto& m = matches[i];
        m.cluster_index = m_mapping_rows[i].cluster_id;
        m.cluster_color = m_mapping_rows[i].source_color;

        int sel = m_mapping_rows[i].target_filament_idx;
        if (sel >= 0 && sel < (int)m_filament_colors_rgba.size()) {
            m.filament_index = sel;
            m.filament_color = m_filament_colors_rgba[sel];
            m.delta_e = Slic3r::compute_delta_e(m.cluster_color, m.filament_color);
        }
    }
    return matches;
}

// ---- Event handlers ----

void TextureImportDialog::update_color_count_preset_buttons()
{
    if (m_btn_color_4)  m_btn_color_4->SetValue(m_param_color_count == 4);
    if (m_btn_color_8)  m_btn_color_8->SetValue(m_param_color_count == 8);
    if (m_btn_color_16) m_btn_color_16->SetValue(m_param_color_count == 16);
}

void TextureImportDialog::set_color_count_value(int value, bool update_spin)
{
    m_param_color_count = std::clamp(value, 1, (int)max_filament_count());
    //m_color_slider->SetValue(m_param_color_count);
    if (update_spin && m_color_spin->GetValue() != m_param_color_count)
        m_color_spin->SetValue(m_param_color_count);
    update_color_count_preset_buttons();
    update_confirm_button_state();
}

void TextureImportDialog::set_smooth_value(int value, bool update_spin)
{
    m_param_smooth = std::clamp(value, 0, 10);
    //m_smooth_slider->SetValue(m_param_smooth);
    if (update_spin && m_smooth_spin->GetValue() != m_param_smooth)
        m_smooth_spin->SetValue(m_param_smooth);
    update_confirm_button_state();
}

void TextureImportDialog::preview_spin_text_value(SpinInput* spin, GreenSlider* slider, int& param,
                                                  int min_value, int max_value, const wxString& text,
                                                  std::function<void()> on_value_changed)
{
    long value;
    if (!text.ToLong(&value))
        return;

    wxTextCtrl* tc = spin->GetTextCtrl();
    long parsed = value;
    value = std::clamp((int)parsed, min_value, max_value);

    wxString normalized = text;
    if (parsed > max_value || (text.length() > 1 && text[0] == '0'))
        normalized = wxString::Format("%ld", value);

    if (normalized != text) {
        long pos = tc->GetInsertionPoint();
        tc->ChangeValue(normalized);
        if (parsed > max_value)
            tc->SetInsertionPointEnd();
        else
            tc->SetInsertionPoint(std::min<long>(normalized.length(), std::max(0L, pos - 1)));
    }

    param = (int)value;
    slider->SetValue(param);
    if (on_value_changed)
        on_value_changed();
    update_confirm_button_state();
}

void TextureImportDialog::on_color_preset_clicked(wxCommandEvent& evt)
{
    if (m_state == TextureImportState::Computing)
        return;

    int id = evt.GetId();
    int color_count = m_param_color_count;
    if (id == ID_COLOR_4)  { color_count = 4; }
    if (id == ID_COLOR_8)  { color_count = 8; }
    if (id == ID_COLOR_16) { color_count = 16; }

    if (id == ID_COLOR_AUTO) {
        start_computation(true);
        return;
    }

    set_color_count_value(color_count, true);
}

void TextureImportDialog::on_color_slider_changed(wxCommandEvent&)
{
    //set_color_count_value(m_color_slider->GetValue(), true);
}

void TextureImportDialog::on_color_spin_changed(wxCommandEvent&)
{
    set_color_count_value(m_color_spin->GetValue(), true);
}

void TextureImportDialog::on_color_spin_text_changed(wxCommandEvent& evt)
{
    //preview_spin_text_value(m_color_spin, m_color_slider, m_param_color_count,
    //                        1, (int)max_filament_count(), evt.GetString(),
    //                        [this]() { update_color_count_preset_buttons(); });
}

void TextureImportDialog::on_smooth_slider_changed(wxCommandEvent&)
{
    //set_smooth_value(m_smooth_slider->GetValue(), true);
}

void TextureImportDialog::on_smooth_spin_changed(wxCommandEvent&)
{
    set_smooth_value(m_smooth_spin->GetValue(), true);
}

void TextureImportDialog::on_smooth_spin_text_changed(wxCommandEvent& evt)
{
    //preview_spin_text_value(m_smooth_spin, m_smooth_slider, m_param_smooth,
    //                        0, 10, evt.GetString());
}

void TextureImportDialog::on_apply_clicked(wxCommandEvent&)
{
    if (m_state != TextureImportState::Computing)
        start_computation();
}

void TextureImportDialog::on_auto_merge_toggled(wxCommandEvent&)
{
    bool auto_merge_enabled = !m_auto_merge_cb || m_auto_merge_cb->GetValue();
    m_auto_merge_enabled = auto_merge_enabled;

    if (m_state == TextureImportState::Ready) {
        const auto previous_matches = m_current_matches;
        do_auto_match();
        restore_current_match_order(previous_matches);
        compact_used_virtual_filaments();
        update_filament_color_map();
        rebuild_mapping_rows();
        update_drop_warning_visibility();
        update_auto_mix_reset_visibility();
    }
}

void TextureImportDialog::highlight_view_button(int view_index)
{
    m_btn_view_original->SetValue(view_index == 0);
    m_btn_view_multicolor->SetValue(view_index == 1);
}

void TextureImportDialog::on_skip_clicked(wxCommandEvent&)
{
    m_skipped = true;
    m_new_filament_colors.clear();
    m_new_filament_preset_names.clear();
    m_new_mixed_filaments.clear();
    m_current_matches.clear();
    cancel_computation();
    EndModal(wxID_CANCEL);
}

bool TextureImportDialog::has_valid_result() const
{
    if (m_painted.face_colors.empty() || m_current_matches.empty() || m_mapping_rows.empty())
        return false;

    if (m_mapping_rows.size() != m_current_matches.size())
        return false;

    const int filament_count = (int)std::min(m_filament_colors_rgba.size(), max_filament_count());
    for (const auto& row : m_mapping_rows) {
        if (row.target_filament_idx < 0 || row.target_filament_idx >= filament_count)
            return false;
    }
    return true;
}

bool TextureImportDialog::is_params_dirty() const
{
    if (m_applied_color_count < 0)
        return false;
    return m_param_color_count != m_applied_color_count
        || m_param_smooth      != m_applied_smooth;
}

void TextureImportDialog::update_drop_warning_visibility()
{
    if (!m_drop_warning_label) return;
    // Show only when the most recent do_auto_match() ran into the filament
    // cap AND we are in the Ready state. The flag is reset at every
    // do_auto_match() entry, so any "clean" re-run automatically hides the
    // warning even if a previous run had dropped clusters.
    const bool show = (m_state == TextureImportState::Ready) && m_filaments_dropped;
    if (m_drop_warning_label->IsShown() == show) return;
    m_drop_warning_label->Show(show);
    if (wxWindow* parent = m_drop_warning_label->GetParent())
        parent->Layout();
    else
        Layout();
}

void TextureImportDialog::update_confirm_button_state()
{
    const bool valid = m_state == TextureImportState::Ready && has_valid_result();
    const bool dirty = valid && is_params_dirty();
    m_btn_ok->Enable(valid && !dirty);
    m_hint_label->Show(dirty);
}

void TextureImportDialog::on_ok_clicked(wxCommandEvent&)
{
    if (m_state != TextureImportState::Ready || !has_valid_result() || is_params_dirty())
        return;

    m_current_matches = build_matches_from_rows();
    if (m_current_matches.empty())
        return;

    compact_used_virtual_filaments();

    EndModal(wxID_OK);
}

// ---- Result accessors ----

Slic3r::PaintedMesh TextureImportDialog::take_painted_mesh()
{
    return std::move(m_painted);
}

std::vector<Slic3r::FilamentMatch> TextureImportDialog::get_matches() const
{
    if (!m_current_matches.empty())
        return m_current_matches;
    return build_matches_from_rows();
}

void TextureImportDialog::update_layout_metrics()
{
    // Preserve the user's logical window size across monitors. DPIAware
    // handles the DPI event itself, so wxMSW won't resize the top level.
    wxSize size = IsShown() ? GetSize() : FromDIP(wxSize(1000, 692));
#ifdef __WXMSW__
    const int dpi = GetDPI().x;
    if (IsShown() && m_layout_dpi > 0) {
        const double ratio = double(dpi) / m_layout_dpi;
        size = wxSize(wxRound(size.x * ratio), wxRound(size.y * ratio));
    }
    m_layout_dpi = dpi;
#endif

    const int sidebar_width = FromDIP(390);
    m_right_sizer->SetMinSize(sidebar_width, 0);
    const wxSize action_size = FromDIP(DialogStyle::action_size_dip());
    for (Button* button : {m_btn_view_original, m_btn_view_multicolor}) {
        button->SetPaddingSize(FromDIP(wxSize(8, 0)));
        button->SetMinSize(action_size);
    }
    for (Button* button : {m_btn_color_4, m_btn_color_8, m_btn_color_16}) {
        button->SetPaddingSize(FromDIP(wxSize(4, 0)));
        button->SetMinSize(wxSize(FromDIP(30), action_size.y));
    }
    for (Button* button : {m_btn_color_auto, m_btn_apply, m_btn_skip, m_btn_ok}) {
        button->SetPaddingSize(FromDIP(wxSize(10, 0)));
        button->SetMinSize(action_size);
    }
    m_btn_ok->GetContainingSizer()->SetMinSize(0, FromDIP(DialogStyle::footer_height_dip));
    m_btn_mix_reset->SetPaddingSize(FromDIP(wxSize(2, 2)));
    m_btn_mix_reset->Rescale();
    for (SpinInput* spin : {m_color_spin, m_smooth_spin}) {
        spin->SetMinSize(wxSize(FromDIP(70), -1));
        spin->SetSize(wxSize(FromDIP(70), action_size.y));
    }
    m_combo_auto_mix->SetMinSize(wxSize(FromDIP(178), -1));
    m_combo_auto_mix->Rescale();
    m_combo_auto_mix->SetCornerRadius(FromDIP(5));
    m_combo_auto_mix->GetDropDown().SetCornerRadius(FromDIP(5));

    // Always rewrap from the original translation when the monitor changes.
    m_hint_label->SetLabel(_L("Reminder: parameters changed, click Apply to take effect"));
    m_drop_warning_label->SetLabel(wxString::Format(
        _L("The project supports up to %d filaments. Extra filaments will be discarded."), int(max_filament_count())));
    for (wxStaticText* label : {m_hint_label, m_drop_warning_label})
        label->Wrap(sidebar_width - 2 * FromDIP(12));

    m_mapping_scroll->SetMinSize(wxSize(0, FromDIP(48)));
    m_mapping_scroll->SetScrollRate(0, FromDIP(10));
    const int tabs_width = m_btn_view_original->GetMinSize().x + m_btn_view_multicolor->GetMinSize().x;
    m_tab_panel->GetParent()->SetMinSize(wxSize(tabs_width + 3 * FromDIP(8), -1));

    wxSize minimum = FromDIP(wxSize(800, 500));
    minimum.IncTo(ClientToWindowSize(GetSizer()->GetMinSize()));
    size.IncTo(minimum);
    const wxDisplay display(this);
    if (display.IsOk()) {
        const wxSize available = display.GetClientArea().GetSize();
        minimum.DecTo(available);
        size.DecTo(available);
    }
    SetMinSize(minimum);
    SetSize(size);
    Layout();
    position_preview_buttons();
}

void TextureImportDialog::on_dpi_changed(const wxRect&)
{
    if (!GetSizer() || (m_layout_dpi > 0 && m_layout_dpi == GetDPI().x))
        return;

    // The scroll unit rounds differently at fractional scales. Preserve
    // relative position so the last row stays fully visible at the bottom.
    const auto scroll_range = [this] {
        return std::max(0, m_mapping_scroll->GetScrollLines(wxVERTICAL) -
                           m_mapping_scroll->GetScrollPageSize(wxVERTICAL));
    };
    const int range = scroll_range();
    const int first = m_mapping_scroll->GetViewStart().y;
    dismiss_filament_popup();
    update_layout_metrics();
    rebuild_mapping_rows();
    if (range > 0 && first > 0)
        m_mapping_scroll->Scroll(0, wxRound(double(first) / range * scroll_range()));
    RefreshDialogChrome();
}

}} // namespace Slic3r::GUI
