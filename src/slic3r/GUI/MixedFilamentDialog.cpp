#include "MixedFilamentDialog.hpp"
#include "Widgets/DialogRaster.hpp"
#include "Widgets/ScrolledWindow.hpp"
#include "GradientCurveEditor.hpp"

#include <algorithm>
#include <memory>
#include <cctype>
#include <cmath>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <wx/image.h>
#include <wx/sizer.h>
#include <wx/dcclient.h>
#include <wx/dcbuffer.h>
#include <wx/dcgraph.h>
#include <wx/graphics.h>
#include <wx/scrolwin.h>
#include <wx/textctrl.h>
#include <wx/wrapsizer.h>
#include <wx/tokenzr.h>
#include <wx/display.h>
#include <wx/gdicmn.h>
#include <wx/timer.h>
#include <wx/utils.h>
#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#endif

#include "libslic3r/Utils.hpp"
#include "libslic3r/ColorDecomposeKM.hpp"
#include "libslic3r/ColorDecomposeRecipe.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "I18N.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "DoubleWallConfig.hpp"
#include "ColorDecomposeSupport.hpp"
#include "ConfigManipulation.hpp"
#include "MsgDialog.hpp"
#include "Plater.hpp"
#include "Tab.hpp"
#include "libslic3r/Preset.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/DropDown.hpp"
#include "Widgets/Label.hpp"

namespace Slic3r {
namespace GUI {

static constexpr int MAX_COMPONENTS = 3;
static constexpr int MIN_COMPONENT_RATIO = 10;
static constexpr int RECOMMENDATION_GAP = 6;

// Lightweight self-painting label used for both dual-color and triple-color
// ratio percentage display.  Hover shows a rounded-rect background; click
// fires wxEVT_LEFT_DOWN which the owning dialog binds to start_ratio_editor.
class RatioLabelPanel : public wxPanel
{
public:
    RatioLabelPanel(wxWindow* parent)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetBackgroundColour(parent->GetBackgroundColour());
        SetCursor(wxCursor(wxCURSOR_HAND));
        SetToolTip(_L("Click to edit ratio"));
        SetFont(::Label::Body_10);

        Bind(wxEVT_ENTER_WINDOW, [this](wxMouseEvent& e) { m_hovered = true;  Refresh(); e.Skip(); });
        Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent& e) { m_hovered = false; Refresh(); e.Skip(); });
        Bind(wxEVT_PAINT, &RatioLabelPanel::on_paint, this);
    }

    void SetLabel(const wxString& text) override
    {
        if (m_text == text) return;
        m_text = text;
        update_best_size();
        Refresh();
    }
    wxString GetLabel() const override { return m_text; }

private:
    void update_best_size()
    {
        wxClientDC dc(this);
        dc.SetFont(GetFont());
        wxSize ts = dc.GetTextExtent(m_text);
        int pad_x = FromDIP(4), pad_y = FromDIP(3);
        SetMinSize(wxSize(ts.GetWidth() + pad_x * 2, ts.GetHeight() + pad_y * 2));
        InvalidateBestSize();
    }

    void on_paint(wxPaintEvent&)
    {
        wxBufferedPaintDC dc(this);
        wxSize sz = GetClientSize();

        wxColour parent_bg = GetParent() ? GetParent()->GetBackgroundColour()
                                         : StateColor::darkModeColorFor(*wxWHITE);
        dc.SetBrush(wxBrush(parent_bg));
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.DrawRectangle(0, 0, sz.GetWidth(), sz.GetHeight());

        if (m_hovered) {
            dc.SetBrush(wxBrush(StateColor::darkModeColorFor(wxColour("#F8F8F8"))));
            dc.SetPen(wxPen(StateColor::darkModeColorFor(wxColour("#CECECE")), 1));
            dc.DrawRoundedRectangle(0, 0, sz.GetWidth(), sz.GetHeight(), FromDIP(3));
        }

        dc.SetFont(GetFont());
        dc.SetTextForeground(m_hovered ? wxColour("#00AE42")
                                       : StateColor::darkModeColorFor(wxColour("#262E30")));
        wxSize ts = dc.GetTextExtent(m_text);
        int x = (sz.GetWidth()  - ts.GetWidth())  / 2;
        int y = (sz.GetHeight() - ts.GetHeight()) / 2;
        dc.DrawText(m_text, x, y);
    }

    wxString m_text;
    bool     m_hovered{false};
};

// A disabled action still highlights its border on hover. Native disabled
// windows do not receive mouse enter/leave events on Windows, so only these
// two controls track the pointer while disabled; click/keyboard input stays off.
class InnerWallActionButton : public Button
{
public:
    InnerWallActionButton(wxWindow* parent, const wxString& text)
        : Button(parent, text), m_hover_timer(this)
    {
        Bind(wxEVT_TIMER, [this](wxTimerEvent&) { update_hover(); }, m_hover_timer.GetId());
    }

    bool Enable(bool enable = true) override
    {
        const bool changed = Button::Enable(enable);
        if (enable)
            m_hover_timer.Stop();
        else if (!m_hover_timer.IsRunning())
            m_hover_timer.Start(80);
        update_hover();
        return changed;
    }

private:
    void update_hover()
    {
        const bool hovered = IsShownOnScreen() && GetScreenRect().Contains(wxGetMousePosition());
        state_handler.set_state(hovered ? StateHandler::Hovered : 0, StateHandler::Hovered);
    }

    wxTimer m_hover_timer;
};

static size_t mixed_filament_max_visible_items(wxWindow* window)
{
    int display_index = window ? wxDisplay::GetFromWindow(window) : wxNOT_FOUND;
    if (display_index == wxNOT_FOUND)
        display_index = 0;

    const wxSize work_size = wxDisplay(static_cast<unsigned int>(display_index)).GetClientArea().GetSize();
    const int work_height_dip = window ? window->ToDIP(work_size.GetHeight()) : work_size.GetHeight();
    return static_cast<size_t>(std::clamp(work_height_dip / 75, 6, 15));
}

// Colour comparison that ignores the leading '#' and the letter case, so an
// inner-wall candidate can be checked against the outer wall whatever notation
// the project config and the mixed colours use.
static std::string normalized_hex_value(const std::string& hex)
{
    std::string out;
    out.reserve(hex.size());
    for (char c : hex) {
        if (c == '#')
            continue;
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

static bool same_hex_color_value(const std::string& lhs, const std::string& rhs)
{
    const std::string a = normalized_hex_value(lhs);
    return !a.empty() && a == normalized_hex_value(rhs);
}

// Combo item that opens the inner-wall mix builder. It never reaches
// MixedFilamentResult: selecting it builds a mix and re-selects its row.
// Temporary filament ID of a mix built inside the dialog. It is replaced by the
// virtual ID of the appended row when the dialog is confirmed.
static constexpr unsigned int kPendingInnerMixIdBase = 0x40000000u;

// Resolve the product family before converting a shared display color (such as white).
static std::string measured_filament_family(size_t index, const std::vector<std::string>& names)
{
    if (auto* bundle = wxGetApp().preset_bundle; bundle && index < bundle->filament_presets.size())
        return filament_type_for_color_decompose(bundle->filaments.find_preset(bundle->filament_presets[index], false));
    return index < names.size() ? names[index] : std::string();
}

static wxColour prediction_filament_color(unsigned int id,
                                           const std::vector<std::string>& colors,
                                           const std::vector<std::string>& names)
{
    if (id < 1 || id > colors.size())
        return *wxBLACK;
    return wxColour(BaseColorSpectra::spectral_color_hex(colors[id - 1],
        measured_filament_family(id - 1, names)));
}

static std::string blend_mix_hex(const std::vector<unsigned int>& components,
                                 const std::vector<int>& ratios,
                                 const std::vector<std::string>& colors,
                                  const std::vector<std::string>& names)
{
    std::vector<std::string> hex_colors;
    std::vector<int>         weights;
    for (size_t i = 0; i < components.size(); ++i) {
        const unsigned int id = components[i];
        if (id < 1 || id > colors.size())
            continue;
        hex_colors.push_back(prediction_filament_color(id, colors, names).GetAsString(wxC2S_HTML_SYNTAX).ToStdString());
        const int ratio = (i < ratios.size()) ? ratios[i] : 1;
        weights.push_back(100 * std::max(0, ratio));
    }
    if (hex_colors.empty())
        return {};
    return Slic3r::BaseColorSpectra::predict_color_multi(hex_colors, weights);
}

static bool same_mixed_recipe(const std::vector<unsigned int>& lhs_components,
                              const std::vector<int>& lhs_ratios,
                              const std::vector<unsigned int>& rhs_components,
                              const std::vector<int>& rhs_ratios)
{
    if (lhs_components.size() != lhs_ratios.size() || rhs_components.size() != rhs_ratios.size() ||
        lhs_components.size() != rhs_components.size() || lhs_components.empty())
        return false;
    std::vector<std::pair<unsigned int, int>> lhs, rhs;
    for (size_t i = 0; i < lhs_components.size(); ++i) {
        lhs.emplace_back(lhs_components[i], lhs_ratios[i]);
        rhs.emplace_back(rhs_components[i], rhs_ratios[i]);
    }
    std::sort(lhs.begin(), lhs.end());
    std::sort(rhs.begin(), rhs.end());
    return lhs == rhs;
}

// Display prediction uses measured recipes first, then spectral K-M, then polynomial mixing.
static wxColour blend_colors(const wxColour& a, const wxColour& b, double ratio_a)
{
    const std::string hex_a = a.GetAsString(wxC2S_HTML_SYNTAX).ToStdString();
    const std::string hex_b = b.GetAsString(wxC2S_HTML_SYNTAX).ToStdString();
    const int wa = static_cast<int>(std::lround(ratio_a * 10000));
    const std::string mixed =
        Slic3r::BaseColorSpectra::predict_color_multi({hex_a, hex_b}, {wa, 10000 - wa});
    return wxColour(mixed.empty() ? "#000000" : mixed);
}

static wxColour blend_n_colors(const std::vector<wxColour>& cols, const std::vector<double>& weights)
{
    std::vector<std::string> hex_colors;
    std::vector<int> int_weights;
    const size_t n = std::min(cols.size(), weights.size());
    for (size_t i = 0; i < n; ++i) {
        hex_colors.push_back(cols[i].GetAsString(wxC2S_HTML_SYNTAX).ToStdString());
        // Scale double weights (e.g. 0.5) to int (5000) for blend_color_multi;
        // only relative magnitude matters.
        int_weights.push_back(static_cast<int>(std::lround(weights[i] * 10000)));
    }
    const std::string hex = Slic3r::BaseColorSpectra::predict_color_multi(hex_colors, int_weights);
    return wxColour(hex.empty() ? "#000000" : hex);
}

// ---- Constructors ----

// Defined next to the UI construction code; the dialog also repositions itself
// on DPI changes, long before that point.
static void place_over_parent(wxWindow* child, const wxWindow* parent);

MixedFilamentDialog::MixedFilamentDialog(wxWindow* parent,
                                         const std::vector<std::string>& physical_colors,
                                         const std::vector<std::string>& physical_names,
                                         const std::vector<std::string>& physical_types,
                                         size_t /*inner_wall_count*/,
                                         const std::vector<std::string>& mixed_names,
                                         const std::vector<std::string>& mixed_colors,
                                         const std::vector<unsigned int>& mixed_virtual_ids,
                                         unsigned int exclude_mixed_id,
                                         bool inner_wall_mix_mode,
                                         const std::vector<unsigned int>& mixed_inner_mix_ordinals,
                                         unsigned int /*stored_inner_mix_count*/,
                                         bool double_wall_mode)
    : StyledDialog(parent, wxID_ANY, _L("Add Mixed Filament"), wxDefaultPosition,
                wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
    , m_double_wall_enabled(double_wall_mode && !inner_wall_mix_mode)
    , m_physical_colors(physical_colors)
    , m_physical_names(physical_names)
    , m_physical_types(physical_types)
    , m_inner_wall_count(double_wall_mode && !inner_wall_mix_mode ? 1 : 0)
    , m_mixed_names(mixed_names)
    , m_mixed_colors(mixed_colors)
    , m_mixed_virtual_ids(mixed_virtual_ids)
    , m_mixed_inner_mix_ordinals(mixed_inner_mix_ordinals)
    , m_exclude_mixed_id(exclude_mixed_id)
    , m_inner_wall_mix_mode(inner_wall_mix_mode)
{
    if (m_double_wall_enabled)
        SetTitle(_L("Add Inner/Outer Wall Mixed Filament"));
    else if (m_inner_wall_mix_mode)
        SetTitle(_L("Create Inner Wall Mixed Filament"));
    if (m_double_wall_enabled) {
        m_result.components = {0};
        m_result.ratios = {100};
        m_result.inner_wall_filaments = {0};
    } else if (physical_colors.size() >= 2) {
        m_result.components = {1, 2};
        m_result.ratios     = {50, 50};
    } else {
        m_result.components = {physical_colors.empty() ? 0u : 1u};
        m_result.ratios     = {100};
    }
    build_ui();
    wxGetApp().UpdateDlgDarkUI(this);
}

MixedFilamentDialog::MixedFilamentDialog(wxWindow* parent,
                                         const MixedFilamentResult& existing,
                                         const std::vector<std::string>& physical_colors,
                                         const std::vector<std::string>& physical_names,
                                         const std::vector<std::string>& physical_types,
                                         size_t /*inner_wall_count*/,
                                         const std::vector<std::string>& mixed_names,
                                         const std::vector<std::string>& mixed_colors,
                                         const std::vector<unsigned int>& mixed_virtual_ids,
                                         unsigned int exclude_mixed_id,
                                         bool inner_wall_mix_mode,
                                         const std::vector<unsigned int>& mixed_inner_mix_ordinals,
                                         unsigned int /*stored_inner_mix_count*/,
                                         bool double_wall_mode)
    : StyledDialog(parent, wxID_ANY, _L("Edit Mixed Filament"), wxDefaultPosition,
                wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
    , m_result(existing)
    , m_physical_colors(physical_colors)
    , m_physical_names(physical_names)
    , m_physical_types(physical_types)
    , m_inner_wall_count(inner_wall_mix_mode ? 0 : 1)
    , m_mixed_names(mixed_names)
    , m_mixed_colors(mixed_colors)
    , m_mixed_virtual_ids(mixed_virtual_ids)
    , m_mixed_inner_mix_ordinals(mixed_inner_mix_ordinals)
    , m_exclude_mixed_id(exclude_mixed_id)
    , m_inner_wall_mix_mode(inner_wall_mix_mode)
{
    if (m_inner_wall_mix_mode)
        SetTitle(_L("Edit Inner Wall Mixed Filament"));
    if (m_result.components.empty()) {
        const bool has_inner_wall = double_wall_mode ||
            std::any_of(existing.inner_wall_filaments.begin(), existing.inner_wall_filaments.end(),
                        [](unsigned int id) { return id != 0; });
        m_result.components = {has_inner_wall || physical_colors.empty() ? 0u : 1u};
        m_result.ratios     = {100};
    } else if (m_result.components.size() == 1) {
        m_result.ratios = {100};
        m_result.gradient_enabled = false;
    }
    if (m_result.ratios.size() >= 3) {
        int sum = 0;
        for (int r : m_result.ratios) sum += r;
        if (sum > 0) {
            m_tri_wx = (double)m_result.ratios[0] / sum;
            m_tri_wy = (double)m_result.ratios[1] / sum;
            m_tri_wz = (double)m_result.ratios[2] / sum;
        }
    }
    // All inner walls share one recipe, regardless of the process wall count.
    // Older rows may have separate entries: keep their first explicit choice
    // in this draft, and only persist the shared recipe when the user confirms.
    if (!m_inner_wall_mix_mode && m_result.inner_wall_filaments.size() > 1) {
        const auto selected = std::find_if(m_result.inner_wall_filaments.begin(), m_result.inner_wall_filaments.end(),
                                           [](unsigned int id) { return id != 0; });
        const unsigned int shared_id = selected != m_result.inner_wall_filaments.end() ? *selected : 0;
        m_result.inner_wall_filaments = {shared_id};
    }
    // Any explicit inner-wall reference selects the dedicated view, including a
    // missing reference that the user must be able to replace.
    m_stored_inner_walls = m_result.inner_wall_filaments;
    m_double_wall_enabled = !m_inner_wall_mix_mode && (double_wall_mode ||
        std::any_of(m_result.inner_wall_filaments.begin(), m_result.inner_wall_filaments.end(),
                    [](unsigned int id) { return id != 0; }));
    m_inner_wall_count = m_double_wall_enabled ? 1 : 0;
    if (m_double_wall_enabled) {
        SetTitle(_L("Edit Inner/Outer Wall Mixed Filament"));
        m_result.components = {m_result.components.front()};
        m_result.ratios = {100};
        m_result.gradient_enabled = false;
        m_result.per_part_gradient = false;
        m_result.inner_wall_filaments.resize(1, 0);
    } else {
        m_result.inner_wall_filaments.clear();
        if (m_inner_wall_mix_mode) {
            m_result.gradient_enabled = false;
            m_result.per_part_gradient = false;
        }
    }
    build_ui();
    wxGetApp().UpdateDlgDarkUI(this);
}

// Paint the controls as well as the dialog before handing over visibility.
// Update() alone only flushes the top-level HWND on Windows.
static void repaint_dialog_now(wxWindow* dialog)
{
#ifdef __WXMSW__
    ::RedrawWindow(dialog->GetHandle(), nullptr, nullptr,
                   RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
#else
    dialog->Refresh(false);
    dialog->Update();
#endif
}

bool MixedFilamentDialog::Show(bool show)
{
    if (show == IsShown())
        return false;

    if (!show && m_replaced_dialog) {
        // Restore underneath the editor before wxDialog hides it. The nested
        // modal loop still owns activation and will re-enable the original view.
        m_replaced_dialog->ShowWithoutActivating();
        repaint_dialog_now(m_replaced_dialog);
    }

    const bool changed = StyledDialog::Show(show);
    if (show && IsShown() && m_replaced_dialog) {
        repaint_dialog_now(this);
        // Keep the original modal loop alive while its view is covered.
        // wxDialog::Show(false) would end that loop on Windows.
        m_replaced_dialog->wxTopLevelWindow::Show(false);
    }
    return changed;
}

void MixedFilamentDialog::on_dpi_changed(const wxRect&)
{
    commit_ratio_editor(true);
    ComboBox::DismissActiveDropDown();

    // Recreate every item bitmap from colour data before ComboBox::Rescale()
    // consumes the selected icon. This matches the working support-filament
    // dropdown path and prevents an old high-DPI bitmap surviving on 100%.
    rebuild_all_combos();
    update_gradient_direction_items();

    const wxSize combo_size(FromDIP(166), FromDIP(24));
    const size_t max_visible_items = mixed_filament_max_visible_items(this);
    for (ComboBox* combo : m_combo_filaments) {
        if (!combo)
            continue;
        combo->SetMinSize(combo_size);
        combo->SetSize(combo_size);
        combo->GetDropDown().SetMaxVisibleItems(max_visible_items);
        combo->Rescale();
    }

    if (m_combo_gradient_dir) {
        const wxSize gradient_combo_size(FromDIP(152), FromDIP(24));
        m_combo_gradient_dir->SetMinSize(gradient_combo_size);
        m_combo_gradient_dir->SetSize(gradient_combo_size);
        m_combo_gradient_dir->Rescale();
    }

    if (m_preview_canvas) {
        const wxSize preview_size = FromDIP(wxSize(100, 100));
        m_preview_canvas->SetMinSize(preview_size);
        m_preview_canvas->SetMaxSize(preview_size);
        m_preview_canvas->SetSize(preview_size);
    }
    if (m_summary_panel)
        m_summary_panel->SetMinSize(wxSize(FromDIP(234), FromDIP(m_double_wall_enabled ? 58 : 40)));
    if (m_ratio_bar)
        m_ratio_bar->SetMinSize(wxSize(-1, FromDIP(27)));
    if (m_triangle_panel)
        m_triangle_panel->SetMinSize(wxSize(FromDIP(160), FromDIP(160)));
    if (m_warning_panel)
        m_warning_panel->SetMinSize(wxSize(-1, FromDIP(48)));
    if (m_recommendation_scroll) {
        m_recommendation_scroll->SetMinSize(wxSize(1, recommendation_view_height()));
        m_recommendation_scroll->SetScrollRate(0, FromDIP(10));
    }
    if (m_curve_editor)
        m_curve_editor->SetMinSize(FromDIP(wxSize(260, 200)));
    for (ComboBox* combo : m_combo_inner_walls) {
        combo->SetMinSize(wxSize(FromDIP(166), FromDIP(24)));
        combo->GetDropDown().SetMaxVisibleItems(max_visible_items);
        combo->Rescale();
    }
    for (Button* button : m_btn_edit_inner_mix)
        button->Rescale();
    if (m_chk_gradient)
        m_chk_gradient->Rescale();
    if (m_chk_per_part_gradient)
        m_chk_per_part_gradient->Rescale();

    if (m_btn_add_material)
        m_btn_add_material->Rescale();
    if (m_btn_remove_material)
        m_btn_remove_material->Rescale();
    if (m_btn_cancel) {
        m_btn_cancel->SetMinSize(FromDIP(DialogStyle::action_size_dip()));
        m_btn_cancel->Rescale();
    }
    if (m_btn_ok) {
        m_btn_ok->SetMinSize(FromDIP(DialogStyle::action_size_dip()));
        m_btn_ok->Rescale();
    }

    rebuild_recommendation_items();
    m_tri_cache_bmp = wxNullBitmap;

    SetMinSize(wxDefaultSize);
    SetSize(compute_dialog_size());
    Layout();
    if (m_inner_wall_mix_mode)
        place_over_parent(this, m_replaced_dialog ? m_replaced_dialog : GetParent());
    Refresh();
}

wxColour MixedFilamentDialog::comp_colour(size_t i) const
{
    unsigned int c = comp(i);
    if (c >= 1 && c <= m_physical_colors.size())
        return wxColour(m_physical_colors[c - 1]);
    return wxColour("#D9D9D9");
}

static wxBitmap make_alpha_bitmap(int w, int h,
                                  const std::function<void(wxDC& dc)>& draw_fn)
{
    wxBitmap bmp(w, h);
    wxMemoryDC memdc;
#ifdef __WXOSX__
    bmp.UseAlpha();
    memdc.SelectObject(bmp);
#else
    {
        wxImage img(w, h);
        img.InitAlpha();
        memset(img.GetAlpha(), 0, w * h);
        bmp = wxBitmap(std::move(img));
    }
    memdc.SelectObject(bmp);
#endif
    {
#ifdef __WXMSW__
        wxGCDC dc(memdc);
#else
        wxDC& dc = memdc;
#endif
        draw_fn(dc);
    }
    memdc.SelectObject(wxNullBitmap);
#ifdef __WXMSW__
    // This bitmap already uses physical pixel dimensions calculated by the
    // caller. Do not retain the DPI metadata of the monitor on which the
    // off-screen DC happened to be created.
    bmp.SetScaleFactor(1.0);
#endif
    return bmp;
}

wxBitmap MixedFilamentDialog::make_swatch_bitmap(size_t idx)
{
    // DPIAware updates scale_factor() before on_dpi_changed(). Use it directly
    // instead of FromDIP(), whose child HWND context can still be the source
    // monitor while Windows is completing a cross-monitor transition.
    const double target_scale = std::max(1.0, static_cast<double>(scale_factor()));
    const auto px = [target_scale](int dip) {
        return std::max(1, static_cast<int>(std::lround(dip * target_scale)));
    };
    int swatch_sz = px(16);
    int pad_left  = px(2);
    int pad_right = px(6);
    int bmp_w = pad_left + swatch_sz + pad_right;
    int bmp_h = swatch_sz;

    wxColour col("#D9D9D9");
    if (idx < m_physical_colors.size())
        col = wxColour(m_physical_colors[idx]);

    return make_alpha_bitmap(bmp_w, bmp_h, [&](wxDC& dc) {
        dc.SetBrush(wxBrush(col));
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.DrawRoundedRectangle(pad_left, 0, swatch_sz, swatch_sz, px(2));

        if (!wxGetApp().dark_mode() && col.Red() > 224 && col.Green() > 224 && col.Blue() > 224) {
            dc.SetPen(wxPen(wxColour(130, 130, 128), 1));
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            dc.DrawRoundedRectangle(pad_left, 0, swatch_sz, swatch_sz, px(2));
        }
        if (wxGetApp().dark_mode() && col.Red() < 45 && col.Green() < 45 && col.Blue() < 45) {
            dc.SetPen(wxPen(wxColour(207, 207, 207), 1));
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            dc.DrawRoundedRectangle(pad_left, 0, swatch_sz, swatch_sz, px(2));
        }

        wxString num = wxString::Format(wxT("%zu"), idx + 1);
        // This is an off-screen bitmap. A point-size font may keep the source
        // monitor DPI in wxMemoryDC, so bind the number to the swatch's actual
        // raster height instead of the dialog's previous display.
        wxFont number_font = ::Label::Body_12;
        number_font.SetPixelSize(wxSize(0, std::max(1, swatch_sz * 9 / 10)));
        number_font.MakeBold();
        dc.SetFont(number_font);
        wxSize txt_sz = dc.GetTextExtent(num);
        dc.SetTextForeground(col.GetLuminance() > 0.5 ? wxColour(50, 58, 61) : *wxWHITE);
        dc.DrawText(num, pad_left + (swatch_sz - txt_sz.GetWidth()) / 2,
                         (swatch_sz - txt_sz.GetHeight()) / 2);
    });
}

void MixedFilamentDialog::refresh_ratio_labels()
{
    if (m_label_ratio_a)
        m_label_ratio_a->SetLabel(wxString::Format(wxT("%d%%"), ratio(0)));
    if (m_label_ratio_b)
        m_label_ratio_b->SetLabel(wxString::Format(wxT("%d%%"), ratio(1)));
    if (m_ratio_sizer)
        m_ratio_sizer->Layout();
    if (m_triangle_panel)
        m_triangle_panel->Refresh();
}

void MixedFilamentDialog::sync_triangle_weights_from_ratios()
{
    if (m_result.ratios.size() < 3)
        return;

    int sum = 0;
    for (int r : m_result.ratios)
        sum += r;
    if (sum <= 0)
        return;

    m_tri_wx = (double)m_result.ratios[0] / sum;
    m_tri_wy = (double)m_result.ratios[1] / sum;
    m_tri_wz = (double)m_result.ratios[2] / sum;
}

void MixedFilamentDialog::apply_manual_ratio(size_t idx, int value)
{
    const size_t n = num_components();
    if (idx >= n)
        return;
    if (m_result.ratios.size() != n)
        m_result.ratios.assign(n, n > 0 ? 100 / (int)n : 0);
    // Reserve at least 10% for each component: dual-color 10..90, ternary 10..80.
    const int min_ratio = MIN_COMPONENT_RATIO;
    int max_value = (int)(100 - (n - 1) * min_ratio);
    value = std::clamp(value, min_ratio, std::max(min_ratio, max_value));

    if (n == 2) {
        if (idx == 0) {
            m_result.ratios[0] = value;
            m_result.ratios[1] = 100 - value;
        } else {
            m_result.ratios[1] = value;
            m_result.ratios[0] = 100 - value;
        }
        m_result.ratios[0] = std::clamp(m_result.ratios[0], min_ratio, 100 - min_ratio);
        m_result.ratios[1] = 100 - m_result.ratios[0];
    } else if (n >= 3) {
        m_result.ratios[idx] = value;
        int remaining = 100 - value;

        std::vector<size_t> others;
        int others_sum = 0;
        for (size_t i = 0; i < n; ++i) {
            if (i == idx) continue;
            others.push_back(i);
            others_sum += m_result.ratios[i];
        }

        if (!others.empty()) {
            if (others_sum > 0) {
                int assigned = 0;
                for (size_t k = 0; k < others.size(); ++k) {
                    int nv = (int)((double)remaining * m_result.ratios[others[k]] / others_sum + 0.5);
                    nv = std::max(nv, min_ratio);
                    m_result.ratios[others[k]] = nv;
                    assigned += nv;
                }
                while (assigned != remaining) {
                    if (assigned > remaining) {
                        int pick = -1;
                        for (size_t k = 0; k < others.size(); ++k)
                            if (m_result.ratios[others[k]] > min_ratio
                                && (pick < 0 || m_result.ratios[others[k]] > m_result.ratios[others[pick]]))
                                pick = (int)k;
                        if (pick < 0) break;
                        --m_result.ratios[others[pick]]; --assigned;
                    } else {
                        int pick = 0;
                        for (size_t k = 1; k < others.size(); ++k)
                            if (m_result.ratios[others[k]] > m_result.ratios[others[pick]])
                                pick = (int)k;
                        ++m_result.ratios[others[pick]]; ++assigned;
                    }
                }
            } else {
                int base = remaining / (int)others.size();
                for (size_t k = 0; k < others.size(); ++k)
                    m_result.ratios[others[k]] = base;
                m_result.ratios[others.back()] += remaining - base * (int)others.size();
            }
        }
    }

    refresh_ratio_labels();
    sync_triangle_weights_from_ratios();
    update_preview();
}

void MixedFilamentDialog::apply_dragged_triangle_ratio(int r0, int r1, int r2)
{
    if (m_result.ratios.size() < 3)
        return;

    int ratios[3] = {
        std::clamp(r0, MIN_COMPONENT_RATIO, 100),
        std::clamp(r1, MIN_COMPONENT_RATIO, 100),
        std::clamp(r2, MIN_COMPONENT_RATIO, 100)
    };

    int sum = ratios[0] + ratios[1] + ratios[2];
    while (sum > 100) {
        int idx = 0;
        for (int i = 1; i < 3; ++i) {
            if (ratios[i] > ratios[idx])
                idx = i;
        }
        if (ratios[idx] <= MIN_COMPONENT_RATIO)
            break;
        --ratios[idx];
        --sum;
    }
    while (sum < 100) {
        int idx = 0;
        for (int i = 1; i < 3; ++i) {
            if (ratios[i] < ratios[idx])
                idx = i;
        }
        ++ratios[idx];
        ++sum;
    }

    m_result.ratios[0] = ratios[0];
    m_result.ratios[1] = ratios[1];
    m_result.ratios[2] = ratios[2];
    sync_triangle_weights_from_ratios();
    update_preview();
}

void MixedFilamentDialog::start_ratio_editor(size_t idx, wxWindow* anchor, const wxRect& anchor_rect)
{
    if (!anchor || idx >= m_result.ratios.size())
        return;
    if (m_ratio_editor_panel && m_ratio_editor_panel->IsShown())
        commit_ratio_editor(true);

    if (!m_ratio_editor_panel) {
        wxColour bg = StateColor::darkModeColorFor(wxColour("#F8F8F8"));
        wxColour fg = StateColor::darkModeColorFor(wxColour("#262E30"));

        m_ratio_editor_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition,
                                           wxDefaultSize, wxBORDER_SIMPLE);
        m_ratio_editor_panel->SetBackgroundColour(bg);

        auto* hsizer = new wxBoxSizer(wxHORIZONTAL);

        m_ratio_editor = new wxTextCtrl(m_ratio_editor_panel, wxID_ANY, wxEmptyString,
                                        wxDefaultPosition, wxDefaultSize,
                                        wxTE_PROCESS_ENTER | wxTE_RIGHT | wxBORDER_NONE);
        m_ratio_editor->SetFont(::Label::Body_10);
        m_ratio_editor->SetMaxLength(3);
        m_ratio_editor->SetBackgroundColour(bg);
        m_ratio_editor->SetForegroundColour(fg);
        // Default wxTextCtrl best width (~140px) is too wide for the sizer to
        // shrink, which would push the "%" suffix out of the panel.  Size the
        // editor for the *widest* three digits rather than the largest accepted
        // value: SetMaxLength above lets anything up to "888" be typed, and the
        // macOS system font renders digits at different advances, so "100" is
        // narrower than what the user can actually enter.  GetSizeFromTextSize()
        // then adds the platform's own text field margins; on macOS those margins
        // are what clipped the digits.
        {
            wxClientDC mdc(m_ratio_editor);
            mdc.SetFont(::Label::Body_10);
            int digits_w = mdc.GetTextExtent(wxT("888")).GetWidth();
            m_ratio_editor->SetMinSize(m_ratio_editor->GetSizeFromTextSize(digits_w));
        }

        auto* pct_label = new wxStaticText(m_ratio_editor_panel, wxID_ANY, wxT("%"));
        pct_label->SetFont(::Label::Body_10);
        pct_label->SetForegroundColour(fg);
        pct_label->SetBackgroundColour(bg);
        pct_label->SetMinSize(pct_label->GetBestSize());

        hsizer->Add(m_ratio_editor, 1, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(2));
        hsizer->Add(pct_label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(2));
        m_ratio_editor_panel->SetSizer(hsizer);
        m_ratio_editor_panel->Hide();

        m_ratio_editor->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent&) { commit_ratio_editor(true); });
        m_ratio_editor->Bind(wxEVT_KILL_FOCUS, [this](wxFocusEvent& e) {
            commit_ratio_editor(true);
            e.Skip();
        });
        m_ratio_editor->Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& e) {
            if (e.GetKeyCode() == WXK_ESCAPE)
                commit_ratio_editor(false);
            else
                e.Skip();
        });
    }

    m_ratio_editor_idx = idx;

    // Keep the editor in the same window hierarchy as the clicked label so the
    // z-order is reliable and the editor fully covers the anchor (dual-color
    // labels live on the dialog, triple-color labels live on the triangle
    // panel).
    wxWindow* target_parent = anchor->GetParent();
    if (target_parent && m_ratio_editor_panel->GetParent() != target_parent)
        m_ratio_editor_panel->Reparent(target_parent);

    // Hide the label being edited to avoid its (hover-state) text leaking out
    // next to the editor; restored on commit.
    m_ratio_editor_anchor = anchor;
    anchor->Hide();

    wxPoint pos = anchor->GetPosition() + anchor_rect.GetTopLeft();
    // Match the editor to the label (hover box) size so the inline editor and
    // the hover state look identical, but never go below what the digits and
    // the "%" suffix need: the sizer takes any missing width out of the
    // stretchable editor, which would clip the value.
    wxSize needed = m_ratio_editor_panel->ClientToWindowSize(
        m_ratio_editor_panel->GetSizer()->CalcMin());
    wxSize size = anchor->GetSize();
    size.SetWidth(std::max(size.GetWidth(), needed.GetWidth()));
    size.SetHeight(std::max(size.GetHeight(), needed.GetHeight()));
    // An editor wider than the label must still stay inside its parent, or the
    // corner labels of the triangle picker would have it clipped at the edge.
    if (wxWindow* editor_parent = m_ratio_editor_panel->GetParent()) {
        wxSize avail = editor_parent->GetClientSize();
        pos.x = std::clamp(pos.x, 0, std::max(0, avail.GetWidth()  - size.GetWidth()));
        pos.y = std::clamp(pos.y, 0, std::max(0, avail.GetHeight() - size.GetHeight()));
    }
    m_ratio_editor_panel->SetSize(wxRect(pos, size));
    m_ratio_editor_panel->Layout();
    m_ratio_editor->SetValue(wxString::Format(wxT("%d"), ratio(idx)));
    m_ratio_editor_panel->Show();
    m_ratio_editor_panel->Raise();
    m_ratio_editor->SetFocus();
    m_ratio_editor->SelectAll();
    m_ratio_editor_panel->Refresh();
    Update();
}

void MixedFilamentDialog::commit_ratio_editor(bool apply)
{
    if (!m_ratio_editor_panel || !m_ratio_editor_panel->IsShown() || m_ratio_editor_committing)
        return;

    m_ratio_editor_committing = true;

    // Restore the hidden anchor before applying the ratio, so any sizer layout
    // triggered by refresh_ratio_labels() accounts for the visible label.
    m_ratio_editor_panel->Hide();
    if (m_ratio_editor_anchor) {
        m_ratio_editor_anchor->Show();
        m_ratio_editor_anchor = nullptr;
    }

    if (apply) {
        wxString value = m_ratio_editor->GetValue();
        value.Trim(true);
        value.Trim(false);
        if (value.EndsWith(wxT("%")))
            value.RemoveLast();

        long parsed = 0;
        if (value.ToLong(&parsed))
            apply_manual_ratio(m_ratio_editor_idx, (int)parsed);
        else
            refresh_ratio_labels();
    }

    m_ratio_editor_committing = false;
}

void MixedFilamentDialog::commit_ratio_editor_from_background(wxMouseEvent& e)
{
    if (m_ratio_editor_panel && m_ratio_editor_panel->IsShown()) {
        wxPoint mouse_in_panel = m_ratio_editor_panel->ScreenToClient(wxGetMousePosition());
        if (!m_ratio_editor_panel->GetClientRect().Contains(mouse_in_panel))
            commit_ratio_editor(true);
    }
    e.Skip();
}

wxBitmap MixedFilamentDialog::make_swatch_bitmap(const std::string& hex_color, const wxString& label)
{
    int swatch_sz = FromDIP(16);
    int pad_left  = FromDIP(2);
    int pad_right = FromDIP(6);
    // A multi-character label ("M1", "M12") needs a wider chip, otherwise the
    // glyphs overflow the square.
    int swatch_w = swatch_sz + (label.length() > 1 ? int(label.length() - 1) * FromDIP(7) : 0);
    int bmp_w = pad_left + swatch_w + pad_right;
    int bmp_h = swatch_sz;

    wxColour col("#D9D9D9");
    if (!hex_color.empty())
        col = wxColour(hex_color);

    return make_alpha_bitmap(bmp_w, bmp_h, [&](wxDC& dc) {
        dc.SetBrush(wxBrush(col));
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.DrawRoundedRectangle(pad_left, 0, swatch_w, swatch_sz, FromDIP(2));

        if (!wxGetApp().dark_mode() && col.Red() > 224 && col.Green() > 224 && col.Blue() > 224) {
            dc.SetPen(wxPen(wxColour(130, 130, 128), 1));
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            dc.DrawRoundedRectangle(pad_left, 0, swatch_w, swatch_sz, FromDIP(2));
        }
        if (wxGetApp().dark_mode() && col.Red() < 45 && col.Green() < 45 && col.Blue() < 45) {
            dc.SetPen(wxPen(wxColour(207, 207, 207), 1));
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            dc.DrawRoundedRectangle(pad_left, 0, swatch_w, swatch_sz, FromDIP(2));
        }

        if (!label.empty()) {
            dc.SetFont(::Label::Body_13);
            wxSize txt_sz = dc.GetTextExtent(label);
            dc.SetTextForeground(col.GetLuminance() > 0.5 ? wxColour(50, 58, 61) : *wxWHITE);
            dc.DrawText(label, pad_left + (swatch_w - txt_sz.GetWidth()) / 2,
                        (swatch_sz - txt_sz.GetHeight()) / 2);
        }
    });
}

// ---- UI Construction ----

// The inner-wall editor temporarily replaces the double-wall dialog. Keep its
// top-left corner in the same place, adjusting only to fit the display work area.
static void place_over_parent(wxWindow* child, const wxWindow* parent)
{
    if (!child || !parent)
        return;

    const wxRect parent_rect = parent->GetScreenRect();
    const wxSize size        = child->GetSize();
    // Work area of the display the parent lives on, so the editor never ends up
    // behind the taskbar on a secondary monitor.
    wxRect       area        = wxGetClientDisplayRect();
    const int    display_idx = wxDisplay::GetFromWindow(parent);
    if (display_idx != wxNOT_FOUND)
        area = wxDisplay(display_idx).GetClientArea();

    const int x = std::clamp(parent_rect.GetLeft(), area.GetLeft(),
                            std::max(area.GetLeft(), area.GetRight() + 1 - size.x));
    const int y = std::clamp(parent_rect.GetTop(), area.GetTop(),
                            std::max(area.GetTop(), area.GetBottom() + 1 - size.y));

    child->SetPosition(wxPoint(x, y));
}

MixedFilamentResult MixedFilamentDialog::get_result() const
{
    MixedFilamentResult result = m_result;
    if (!m_double_wall_enabled)
        result.inner_wall_filaments.clear();
    return result;
}

void MixedFilamentDialog::build_ui()
{
    const wxColour dlg_bg = DialogStyle::Sidebar();
    const wxColour panel_bg = DialogStyle::Surface();

    SetBackgroundColour(dlg_bg);
    SetSize(FromDIP(480), FromDIP(620));

    auto* main_sizer = new wxBoxSizer(wxVERTICAL);

    // ---- Upper panel (lighter background, rounded corners via paint) ----
    auto* upper_panel = new wxPanel(this, wxID_ANY);
    upper_panel->SetBackgroundStyle(wxBG_STYLE_PAINT);
    upper_panel->Bind(wxEVT_PAINT, [upper_panel, panel_bg, dlg_bg](wxPaintEvent&) {
        wxPaintDC dc(upper_panel);
        wxSize sz = upper_panel->GetClientSize();
        dc.SetBackground(wxBrush(dlg_bg));
        dc.Clear();
        dc.SetBrush(wxBrush(panel_bg));
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.DrawRoundedRectangle(0, 0, sz.x, sz.y, upper_panel->FromDIP(8));
    });
    upper_panel->SetBackgroundColour(panel_bg);
    m_upper_panel = upper_panel;
    Bind(wxEVT_LEFT_DOWN, &MixedFilamentDialog::commit_ratio_editor_from_background, this);
    upper_panel->Bind(wxEVT_LEFT_DOWN, &MixedFilamentDialog::commit_ratio_editor_from_background, this);
    auto* upper_sizer = new wxBoxSizer(wxVERTICAL);

    auto* top_content_sizer = new wxBoxSizer(wxHORIZONTAL);

    // Both wall selectors occupy the same left column; the preview has its own
    // fixed-width column on the right. Ordinary mixing has separate controls.
    m_right_sizer = new wxBoxSizer(wxVERTICAL);
    m_right_sizer->Add(create_material_selection(upper_panel), 0, wxEXPAND);
    if (m_double_wall_enabled) {
        m_inner_wall_sizer = create_inner_wall_selection(upper_panel);
        m_right_sizer->Add(m_inner_wall_sizer, 0, wxEXPAND | wxTOP, FromDIP(12));
    } else {
        wxBoxSizer* gradient_section = create_gradient_section(upper_panel);
        m_right_sizer->Add(gradient_section, 0, wxEXPAND | wxTOP, FromDIP(7));
        if (m_inner_wall_mix_mode)
            gradient_section->ShowItems(false);
        m_triangle_sizer = create_triangle_picker(upper_panel);
        m_right_sizer->Add(m_triangle_sizer, 0, wxEXPAND | wxTOP, FromDIP(4));
    }

    top_content_sizer->Add(m_right_sizer, 1, wxTOP | wxLEFT | wxRIGHT, FromDIP(10));

    // Right side: preview panel (top-right, fixed width)
    top_content_sizer->Add(create_preview_panel(upper_panel), 0, wxTOP | wxRIGHT, FromDIP(15));

    upper_sizer->Add(top_content_sizer, 0, wxEXPAND);

    if (!m_double_wall_enabled) {
        m_ratio_sizer = create_ratio_slider(upper_panel);
        auto* ratio_wrapper = new wxBoxSizer(wxHORIZONTAL);
        ratio_wrapper->Add(m_ratio_sizer, 9, wxEXPAND);
        ratio_wrapper->AddStretchSpacer(1);
        upper_sizer->Add(ratio_wrapper, 0, wxEXPAND | wxLEFT | wxTOP, FromDIP(15));
    }

    upper_sizer->AddSpacer(FromDIP(10));

    upper_panel->SetSizer(upper_sizer);

    main_sizer->Add(upper_panel, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));

    // ---- Lower panel (lighter background, rounded corners via paint) ----
    auto* lower_panel = new wxPanel(this, wxID_ANY);
    m_recommendation_panel = lower_panel;
    lower_panel->SetBackgroundStyle(wxBG_STYLE_PAINT);
    lower_panel->Bind(wxEVT_PAINT, [lower_panel, panel_bg, dlg_bg](wxPaintEvent&) {
        wxPaintDC dc(lower_panel);
        wxSize sz = lower_panel->GetClientSize();
        dc.SetBackground(wxBrush(dlg_bg));
        dc.Clear();
        dc.SetBrush(wxBrush(panel_bg));
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.DrawRoundedRectangle(0, 0, sz.x, sz.y, lower_panel->FromDIP(8));
    });
    lower_panel->SetBackgroundColour(panel_bg);
    auto* lower_sizer = new wxBoxSizer(wxVERTICAL);

    lower_sizer->Add(create_recommendation_grid(lower_panel), 1, wxEXPAND | wxALL, FromDIP(15));
    lower_panel->SetSizer(lower_sizer);

    main_sizer->Add(lower_panel, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));

    // Warning panel
    m_warning_sizer = new wxBoxSizer(wxVERTICAL);
    m_warning_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxSize(-1, FromDIP(48)));
    m_warning_panel->SetMinSize(wxSize(-1, FromDIP(48)));
    m_warning_panel->SetBackgroundStyle(wxBG_STYLE_PAINT);
    m_warning_panel->Bind(wxEVT_PAINT, &MixedFilamentDialog::paint_warning_panel, this);
    m_warning_sizer->Add(m_warning_panel, 0, wxEXPAND);
    main_sizer->Add(m_warning_sizer, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));
    m_warning_panel->Hide();

    // ---- Bottom panel (same bg as panels, full width, no bottom margin) ----
    auto* bottom_panel = new wxPanel(this, wxID_ANY);
    DialogStyle::StyleFooter(*bottom_panel);
    auto* bottom_sizer = new wxBoxSizer(wxHORIZONTAL);
    bottom_sizer->AddStretchSpacer();
    bottom_sizer->Add(create_button_panel(bottom_panel), 0, wxALIGN_CENTER_VERTICAL);
    DialogStyle::SetFooterActions(*bottom_panel, bottom_sizer, 12);

    main_sizer->Add(bottom_panel, 0, wxEXPAND | wxTOP, FromDIP(5));

    SetDialogContentSizer(main_sizer, true);

    rebuild_all_combos();
    update_component_count_ui();
    update_preview();
    update_ok_button_state();

    SetSize(compute_dialog_size());
    Layout();
    if (m_inner_wall_mix_mode) {
        // Open the compact mixture editor where the parent was shown.
        place_over_parent(this, m_replaced_dialog ? m_replaced_dialog : GetParent());
    } else {
        CentreOnParent();
    }
}

wxBoxSizer* MixedFilamentDialog::create_preview_panel(wxWindow* parent)
{
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    const wxSize preview_size = FromDIP(wxSize(100, 100));

    m_preview_canvas = new wxPanel(parent, wxID_ANY, wxDefaultPosition, preview_size);
    m_preview_canvas->SetName("mixed_filament.preview");
    m_preview_canvas->SetMinSize(preview_size);
    m_preview_canvas->SetMaxSize(preview_size);
    m_preview_canvas->SetBackgroundStyle(wxBG_STYLE_PAINT);

    m_preview_canvas->Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
        wxBufferedPaintDC dc(m_preview_canvas);
        wxSize sz = m_preview_canvas->GetClientSize();
        size_t n = num_components();

        // Clear with parent background
        dc.SetBrush(wxBrush(m_preview_canvas->GetParent()->GetBackgroundColour()));
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.DrawRectangle(0, 0, sz.GetWidth(), sz.GetHeight());

        if (n == 0) return;

        // BambuStudio-aligned preview: a single rounded swatch whose content
        // depends on the gradient toggle.
        //   - Default (gradient off, or 3+ colors): the blended mixed colour
        //     at the current ratio. The ratio slider already shows the
        //     per-component colours, so duplicating them as a horizontal ramp
        //     here is redundant.
        //   - 2-color + gradient on: vertical bands driven by
        //     sample_gradient_curve (the same evaluator the slicer uses), so
        //     the swatch actually previews the A->B ramp the user has
        //     configured (curve, direction, per-part toggle all feed in).
        wxRect swatch((sz.x - FromDIP(80)) / 2, (sz.y - FromDIP(80)) / 2, FromDIP(80), FromDIP(80));
        const int swatch_sz = swatch.width;
        const int x0 = swatch.x;
        const int y0 = swatch.y;
        const double radius = FromDIP(6);

        const unsigned int inner_id = m_result.inner_wall_filaments.empty() ? 0 :
            m_result.inner_wall_filaments.front();
        const bool inner_selected = !m_inner_wall_item_ids.empty() &&
            std::find(m_inner_wall_item_ids.front().begin(), m_inner_wall_item_ids.front().end(), inner_id) !=
                m_inner_wall_item_ids.front().end();
        if (m_double_wall_enabled && (comp(0) == 0 || comp(0) > m_physical_colors.size() ||
                                     inner_id == 0 || !inner_selected)) {
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            dc.SetPen(wxPen(wxColour("#909090"), 1, wxPENSTYLE_SHORT_DASH));
            dc.DrawRoundedRectangle(x0, y0, swatch_sz, swatch_sz, radius);
            dc.SetFont(::Label::Body_12);
            dc.SetTextForeground(wxColour("#909090"));
            dc.DrawLabel(_L("-- Select --"), wxRect(x0, y0, swatch_sz, swatch_sz), wxALIGN_CENTER);
            return;
        }

        if (m_result.gradient_enabled && n == 2) {
            Slic3r::GradientCurve curve;
            if (!m_result.gradient_curve.empty()) {
                // In this codebase MixedFilamentResult::gradient_curve is a
                // GradientCurve (wrapper struct) rather than the raw vector
                // BambuStudio uses, so we copy via the struct's operator=.
                curve = m_result.gradient_curve;
            } else {
                double yStart = (m_result.gradient_direction == 0) ? kGradientMaxRatio : kGradientMinRatio;
                double yEnd   = (m_result.gradient_direction == 0) ? kGradientMinRatio : kGradientMaxRatio;
                curve.points = {{0.0, yStart, NAN, NAN}, {1.0, yEnd, NAN, NAN}};
            }

            wxColour colA = prediction_filament_color(comp(0), m_physical_colors, m_physical_names);
            wxColour colB = prediction_filament_color(comp(1), m_physical_colors, m_physical_names);
            const int bands = std::max(80, swatch_sz);
            const double band_h = static_cast<double>(swatch_sz) / bands;
            dc.SetPen(*wxTRANSPARENT_PEN);
            for (int b = 0; b < bands; ++b) {
                double t = 1.0 - (b + 0.5) / bands;
                double r1 = Slic3r::sample_gradient_curve(curve, t);
                double r2 = 1.0 - r1;
                wxColour band_col = blend_n_colors({colA, colB}, {r1, r2});
                dc.SetBrush(wxBrush(band_col));
                int by = y0 + static_cast<int>(b * band_h);
                int bh = static_cast<int>((b + 1) * band_h) - static_cast<int>(b * band_h) + 1;
                dc.DrawRectangle(x0, by, swatch_sz, bh);
            }

            // Round the rectangle's corners by overdrawing a thick
            // background-coloured rounded-rectangle frame; the inner edge
            // becomes the desired border radius. Works on this wxWidgets
            // build which lacks wxGraphicsContext::Clip(path).
            int r = static_cast<int>(radius);
            wxColour bg = m_preview_canvas->GetParent()->GetBackgroundColour();
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            dc.SetPen(wxPen(bg, r * 2));
            dc.DrawRoundedRectangle(x0 - r, y0 - r, swatch_sz + r * 2, swatch_sz + r * 2, radius * 2);
        } else {
            std::vector<wxColour> cols;
            std::vector<double>   weights;
            for (size_t i = 0; i < n; ++i) {
                cols.push_back(prediction_filament_color(comp(i), m_physical_colors, m_physical_names));
                weights.push_back(ratio(i) / 100.0);
            }
            std::string composite_color = inner_wall_composite_preview();
            wxColour mixed = composite_color.empty() ? blend_n_colors(cols, weights) : wxColour(composite_color);
            dc.SetBrush(wxBrush(mixed));
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.DrawRoundedRectangle(x0, y0, swatch_sz, swatch_sz, radius);
        }
    });

    sizer->Add(m_preview_canvas, 0, wxALIGN_CENTER_HORIZONTAL);

    {
        auto* label = new wxStaticText(parent, wxID_ANY, _L("Effect Preview"), wxDefaultPosition, wxSize(FromDIP(100), -1), wxALIGN_CENTER_HORIZONTAL);
        label->SetForegroundColour(wxColour("#909090"));
        label->SetFont(::Label::Body_13);
        sizer->Add(label, 0, wxEXPAND | wxTOP, FromDIP(5));
    }

    return sizer;
}

void MixedFilamentDialog::rebuild_material_rows()
{
    if (m_material_rows_sizer == nullptr)
        return;
    m_material_rows_sizer->Clear(true);
    m_combo_filaments.clear();
    m_combo_to_physical.clear();
    for (size_t i = 0; i < m_result.components.size(); ++i) {
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        if (!m_double_wall_enabled) {
            auto* label = new wxStaticText(m_upper_panel, wxID_ANY,
                wxString::Format(_L("Filament %d"), int(i + 1)));
            label->SetFont(::Label::Body_12);
            row->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
        }
        auto* combo = new ComboBox(m_upper_panel, wxID_ANY, wxEmptyString, wxDefaultPosition,
                                  wxSize(FromDIP(166), FromDIP(24)), 0, nullptr, wxCB_READONLY);
        combo->SetName("mixed_filament.component." + std::to_string(i));
        combo->EnableAutoPopupDirection(false);
        combo->GetDropDown().SetMaxVisibleItems(mixed_filament_max_visible_items(this));
        combo->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent&) { on_filament_changed(); });
        row->Add(combo, 1, wxALIGN_CENTER_VERTICAL);
        m_combo_filaments.push_back(combo);
        m_combo_to_physical.emplace_back();
        m_material_rows_sizer->Add(row, 0, wxEXPAND | wxTOP, FromDIP(9));
    }
}

wxBoxSizer* MixedFilamentDialog::create_material_selection(wxWindow* parent)
{
    auto* sizer = new wxBoxSizer(wxVERTICAL);

    // Summary panel draws N components dynamically
    m_summary_panel = new wxPanel(parent, wxID_ANY, wxDefaultPosition,
                                  wxSize(FromDIP(234), FromDIP(m_double_wall_enabled ? 58 : 40)));
    m_summary_panel->SetName("mixed_filament.summary");
    m_summary_panel->SetBackgroundStyle(wxBG_STYLE_PAINT);
    m_summary_panel->Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
        wxBufferedPaintDC dc(m_summary_panel);
        wxSize sz = m_summary_panel->GetClientSize();

        const wxColour sum_bg = DialogStyle::Sidebar();
        wxColour sum_text = StateColor::darkModeColorFor(wxColour("#262E30"));
        dc.SetBrush(wxBrush(sum_bg));
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.DrawRectangle(0, 0, sz.GetWidth(), sz.GetHeight());

        int swatch_sz = FromDIP(16);
        int y_center = (sz.GetHeight() - swatch_sz) / 2;
        int x = FromDIP(13);

        dc.SetFont(::Label::Body_13);

        if (m_double_wall_enabled) {
            // Public rows keep their filament IDs; private inner recipes use
            // their M-number in owner list order. New drafts have no number yet.
            const int label_width = std::max(dc.GetTextExtent(_L("Outer Wall")).x,
                                             dc.GetTextExtent(_L("Inner Wall")).x);
            auto draw_wall = [&](const wxString& label, unsigned int id, int y) {
                dc.SetTextForeground(sum_text);
                dc.DrawText(label, x, y);
                std::string color;
                unsigned int saved_id = id;
                if (id >= kPendingInnerMixIdBase) {
                    const size_t index = size_t(id - kPendingInnerMixIdBase);
                    if (index < m_pending_inner_mixes.size()) {
                        color = m_pending_inner_mixes[index].color;
                        saved_id = m_pending_inner_mixes[index].source_id;
                    }
                } else if (id >= 1 && id <= m_physical_colors.size()) {
                    color = m_physical_colors[id - 1];
                } else {
                    for (size_t i = 0; i < m_mixed_virtual_ids.size() && i < m_mixed_colors.size(); ++i)
                        if (m_mixed_virtual_ids[i] == id) {
                            color = m_mixed_colors[i];
                            break;
                        }
                }
                const wxColour swatch = color.empty() ? wxColour("#D9D9D9") : wxColour(color);
                const int swatch_x = x + label_width + FromDIP(10);
                dc.SetBrush(wxBrush(swatch));
                dc.SetPen(*wxTRANSPARENT_PEN);
                const wxString number = saved_id != 0 && saved_id < kPendingInnerMixIdBase
                    ? filament_number(saved_id) : wxString::FromUTF8("—");
                const wxSize extent = dc.GetTextExtent(number);
                const int swatch_width = std::max(swatch_sz, extent.x + FromDIP(4));
                dc.DrawRoundedRectangle(swatch_x, y, swatch_width, swatch_sz, FromDIP(2));
                dc.SetTextForeground(swatch.GetLuminance() > 0.5 ? wxColour(50, 58, 61) : *wxWHITE);
                dc.DrawText(number, swatch_x + (swatch_width - extent.x) / 2,
                            y + (swatch_sz - extent.y) / 2);
                if (id >= kPendingInnerMixIdBase && saved_id == 0) {
                    dc.SetTextForeground(sum_text);
                    dc.DrawText(_L("New Mix"), swatch_x + swatch_width + FromDIP(6), y);
                }
            };
            draw_wall(_L("Outer Wall"), comp(0), FromDIP(7));
            draw_wall(_L("Inner Wall"), m_result.inner_wall_filaments.empty() ? 0 :
                      m_result.inner_wall_filaments.front(), FromDIP(33));
            return;
        }

        for (size_t i = 0; i < num_components(); ++i) {
            if (i > 0) {
                dc.SetTextForeground(sum_text);
                dc.DrawText(wxT("+"), x, y_center);
                x += dc.GetTextExtent(wxT("+")).GetWidth() + FromDIP(4);
            }

            wxColour col = comp_colour(i);
            dc.SetBrush(wxBrush(col));
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.DrawRoundedRectangle(x, y_center, swatch_sz, swatch_sz, FromDIP(2));

            wxString num = comp(i) == 0 ? wxString::FromUTF8("—") : wxString::Format(wxT("%u"), comp(i));
            wxSize num_sz = dc.GetTextExtent(num);
            dc.SetTextForeground(col.GetLuminance() > 0.5 ? wxColour(50, 58, 61) : *wxWHITE);
            dc.DrawText(num, x + (swatch_sz - num_sz.GetWidth()) / 2,
                             y_center + (swatch_sz - num_sz.GetHeight()) / 2);
            x += swatch_sz + FromDIP(4);

            // Gradient proportions vary along the model height, so a single
            // percentage in the component summary is not meaningful.
            if (!m_result.gradient_enabled) {
                dc.SetTextForeground(sum_text);
                wxString pct = wxString::Format(wxT("%d%%"), ratio(i));
                dc.DrawText(pct, x, y_center);
                x += dc.GetTextExtent(pct).GetWidth() + FromDIP(4);
            }
        }
    });
    sizer->Add(m_summary_panel, 0, wxEXPAND);

    m_material_selection_label = new wxStaticText(parent, wxID_ANY,
        m_double_wall_enabled ? _L("Outer Wall Filament") : _L("Select Mixed Materials"));
    m_material_selection_label->SetName("mixed_filament.materials_label");
    m_material_selection_label->SetForegroundColour(wxColour("#909090"));
    m_material_selection_label->SetFont(::Label::Body_12);
    sizer->Add(m_material_selection_label, 0, wxTOP, FromDIP(6));

    m_material_rows_sizer = new wxBoxSizer(wxVERTICAL);

    rebuild_material_rows();

    sizer->Add(m_material_rows_sizer, 0, wxEXPAND);

    if (m_double_wall_enabled)
        return sizer;

    auto* btn_sizer = new wxBoxSizer(wxHORIZONTAL);

    m_btn_add_material = new Button(parent, _L("+ Add Material"));
    m_btn_add_material->SetBackgroundColor(parent->GetBackgroundColour());
    m_btn_add_material->SetBorderColor(StateColor::darkModeColorFor(wxColour("#CECECE")));
    m_btn_add_material->SetTextColor(StateColor::darkModeColorFor(wxColour("#262E30")));
    m_btn_add_material->SetCornerRadius(FromDIP(2));
    m_btn_add_material->SetMinSize(wxSize(-1, FromDIP(24)));
    m_btn_add_material->SetCursor(wxCursor(wxCURSOR_HAND));
    m_btn_add_material->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_add_material(); });
    btn_sizer->Add(m_btn_add_material, 1, wxEXPAND | wxRIGHT, FromDIP(5));

    m_btn_remove_material = new Button(parent, _L("- Delete Material"));
    m_btn_remove_material->SetBackgroundColor(parent->GetBackgroundColour());
    m_btn_remove_material->SetBorderColor(StateColor::darkModeColorFor(wxColour("#CECECE")));
    m_btn_remove_material->SetTextColor(StateColor::darkModeColorFor(wxColour("#262E30")));
    m_btn_remove_material->SetCornerRadius(FromDIP(2));
    m_btn_remove_material->SetMinSize(wxSize(-1, FromDIP(24)));
    m_btn_remove_material->SetCursor(wxCursor(wxCURSOR_HAND));
    m_btn_remove_material->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (num_components() > 2)
            on_remove_material();
    });
    m_btn_remove_material->Hide();
    btn_sizer->Add(m_btn_remove_material, 1, wxEXPAND | wxLEFT, FromDIP(5));

    sizer->Add(btn_sizer, 0, wxEXPAND | wxTOP, FromDIP(9));

    return sizer;
}

wxBoxSizer* MixedFilamentDialog::create_inner_wall_selection(wxWindow* parent)
{
    auto* sizer = new wxBoxSizer(wxVERTICAL);

    auto* label = new wxStaticText(parent, wxID_ANY, _L("Inner Wall Filaments"));
    label->SetForegroundColour(wxColour("#909090"));
    label->SetFont(::Label::Body_12);
    sizer->Add(label, 0, wxBOTTOM, FromDIP(9));

    if (m_inner_wall_count == 0) {
        auto* no_inner_walls = new wxStaticText(parent, wxID_ANY, _L("The current process has no inner walls."));
        no_inner_walls->SetForegroundColour(wxColour("#909090"));
        no_inner_walls->SetFont(::Label::Body_12);
        sizer->Add(no_inner_walls, 0, wxEXPAND);
        return sizer;
    }

    if (m_result.inner_wall_filaments.size() < m_inner_wall_count)
        m_result.inner_wall_filaments.resize(m_inner_wall_count, 0);
    m_combo_inner_walls.clear();
    m_btn_edit_inner_mix.clear();
    m_combo_inner_walls.reserve(m_inner_wall_count);
    for (size_t wall_idx = 0; wall_idx < m_inner_wall_count; ++wall_idx) {
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        auto* combo = new ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition,
                                   wxSize(FromDIP(166), FromDIP(24)), 0, nullptr, wxCB_READONLY);
        combo->EnableAutoPopupDirection(false);
        combo->GetDropDown().SetMaxVisibleItems(mixed_filament_max_visible_items(this));

        // The items are filled by rebuild_inner_wall_combos(): the candidates
        // depend on whether the outer wall is a single filament or a mixture.
        combo->Bind(wxEVT_COMBOBOX, [this, combo, wall_idx](wxCommandEvent&) {
            const int selection = combo->GetSelection();
            unsigned int filament_id = 0;
            if (selection >= 0 && wall_idx < m_inner_wall_item_ids.size() &&
                size_t(selection) < m_inner_wall_item_ids[wall_idx].size())
                filament_id = m_inner_wall_item_ids[wall_idx][selection];
            if (wall_idx < m_result.inner_wall_filaments.size())
                m_result.inner_wall_filaments[wall_idx] = filament_id;
            combo->SetToolTip(combo->GetStringSelection());
            refresh_inner_wall_actions();
            update_preview();
            update_ok_button_state();
        });
        row->Add(combo, 1, wxALIGN_CENTER_VERTICAL);
        sizer->Add(row, 0, wxEXPAND | (wall_idx == 0 ? 0 : wxTOP), FromDIP(4));
        m_combo_inner_walls.emplace_back(combo);
        // One edit action keeps the selected mixture's existing identity.
        auto* actions = new wxBoxSizer(wxHORIZONTAL);
        auto add_action = [this, parent, actions](const wxString& text, const wxString& tooltip) {
            auto* button = new InnerWallActionButton(parent, text);
            button->SetBackgroundColor(StateColor(
                std::make_pair(wxColour("#F0F0F1"), (int)StateColor::Disabled),
                std::make_pair(parent->GetBackgroundColour(), (int)StateColor::Normal)));
            StateColor border_color(
                std::make_pair(wxColour("#00AE42"), (int)StateColor::Hovered),
                std::make_pair(wxColour("#CECECE"), (int)StateColor::Normal));
            border_color.setTakeFocusedAsHovered(false);
            button->SetBorderColor(border_color);
            button->SetTextColor(StateColor(
                std::make_pair(wxColour("#6B6B6B"), (int)StateColor::Disabled),
                std::make_pair(wxColour("#262E30"), (int)StateColor::Normal)));
            button->SetCornerRadius(FromDIP(2));
            button->SetFont(::Label::Body_12);
            button->SetPaddingSize(wxSize(FromDIP(6), FromDIP(4)));
            button->SetMinSize(wxSize(-1, FromDIP(24)));
            button->SetToolTip(tooltip);
            actions->Add(button, 1, wxEXPAND | (actions->GetItemCount() == 0 ? 0 : wxLEFT), FromDIP(6));
            return button;
        };
        auto* edit_button = add_action(_L("Edit Mixed Filament"), _L("Edit Inner Wall Mixed Filament"));
        edit_button->Bind(wxEVT_BUTTON, [this, wall_idx](wxCommandEvent&) { on_edit_inner_mix(wall_idx); });
        m_btn_edit_inner_mix.push_back(edit_button);
        sizer->Add(actions, 0, wxEXPAND | wxTOP | wxBOTTOM, FromDIP(4));
    }

    rebuild_inner_wall_combos();
    return sizer;
}

bool MixedFilamentDialog::outer_wall_is_single_filament() const
{
    if (m_result.components.empty())
        return false;
    const unsigned int first = m_result.components.front();
    if (first == 0)
        return false;
    // Matches the single-component normalization used when the row is saved:
    // every row repeating the same physical filament means a solid outer wall.
    return std::all_of(m_result.components.begin(), m_result.components.end(),
                       [first](unsigned int id) { return id == first; });
}

bool MixedFilamentDialog::inner_wall_requires_distinct_color() const
{
    // Only a single inner wall is the two-wall recipe this dialog manages: it
    // must carry a colour that differs from the solid outer wall. Rows with
    // several inner walls keep the free selection because they are built by hand.
    return m_double_wall_enabled && m_inner_wall_count == 1 && outer_wall_is_single_filament();
}

bool MixedFilamentDialog::inner_wall_selection_visible() const
{
    return m_double_wall_enabled && m_inner_wall_count > 0;
}

void MixedFilamentDialog::rebuild_inner_wall_combos()
{
    if (m_combo_inner_walls.empty() || !m_double_wall_enabled)
        return;

    const bool solid_outer = outer_wall_is_single_filament();
    const bool distinct_inner = inner_wall_requires_distinct_color();
    const unsigned int outer_id = solid_outer ? m_result.components.front() : 0;
    const std::string outer_hex = (outer_id >= 1 && outer_id <= m_physical_colors.size())
        ? m_physical_colors[outer_id - 1] : std::string();

    m_inner_wall_item_ids.resize(m_combo_inner_walls.size());
    if (m_result.inner_wall_filaments.size() < m_combo_inner_walls.size())
        m_result.inner_wall_filaments.resize(m_combo_inner_walls.size(), 0);

    for (size_t wall_idx = 0; wall_idx < m_combo_inner_walls.size(); ++wall_idx) {
        ComboBox* combo = m_combo_inner_walls[wall_idx];
        std::vector<unsigned int>& item_ids = m_inner_wall_item_ids[wall_idx];
        combo->Clear();
        item_ids.clear();

        // The stored value always stays in the list, even when it looks
        // redundant (an older two-wall row whose inner wall carries the outer
        // colour). Filtering it out would report a filament that still exists
        // as "no longer available" and make the row impossible to edit.
        const unsigned int stored_val = m_result.inner_wall_filaments[wall_idx];

        // New walls stay unselected until the user explicitly chooses a
        // filament or a complete recommendation.
        if (stored_val == 0) {
            combo->Append(_L("-- Select --"));
            item_ids.push_back(0);
        }

        // Physical filaments (ID = 1..num_physical)
        for (size_t i = 0; i < m_physical_names.size(); ++i) {
            const unsigned int filament_id = unsigned(i + 1);
            const std::string candidate_hex = i < m_physical_colors.size()
                ? m_physical_colors[i] : std::string();
            if (distinct_inner && filament_id != stored_val &&
                (filament_id == outer_id || same_hex_color_value(candidate_hex, outer_hex)))
                continue;
            combo->Append(wxString::FromUTF8(m_physical_names[i]), make_swatch_bitmap(i));
            item_ids.push_back(filament_id);
        }

        // Other mixed filaments (ID = virtual_id, > num_physical)
        for (size_t mi = 0; mi < m_mixed_names.size() && mi < m_mixed_virtual_ids.size(); ++mi) {
            if (m_mixed_virtual_ids[mi] == m_exclude_mixed_id)
                continue; // Skip the filament being edited to avoid circular reference
            if (std::any_of(m_pending_inner_mixes.begin(), m_pending_inner_mixes.end(),
                            [this, mi](const PendingInnerMix& pending) {
                                return pending.source_id == m_mixed_virtual_ids[mi];
                            }))
                continue; // Its pending edit occupies the original numeric slot below.
            const std::string mixed_hex = mi < m_mixed_colors.size()
                ? m_mixed_colors[mi] : std::string("#D9D9D9");
            if (distinct_inner && m_mixed_virtual_ids[mi] != stored_val &&
                inner_mix_ordinal(m_mixed_virtual_ids[mi]) == 0 &&
                same_hex_color_value(mixed_hex, outer_hex))
                continue;
            wxString label = wxString::FromUTF8(m_mixed_names[mi]);
            wxBitmap bmp = make_swatch_bitmap(mixed_hex, filament_number(m_mixed_virtual_ids[mi]));
            combo->Append(label, bmp);
            item_ids.push_back(m_mixed_virtual_ids[mi]);
        }

        // Mixed filaments assembled inside this dialog. They only exist as rows
        // once the dialog is confirmed, so they are listed with the colour the
        // blend is going to produce.
        for (size_t pi = 0; pi < m_pending_inner_mixes.size(); ++pi) {
            const PendingInnerMix& pending = m_pending_inner_mixes[pi];
            if (distinct_inner && inner_mix_ordinal(pending.source_id) == 0 &&
                same_hex_color_value(pending.color, outer_hex))
                continue;
            const wxString number = filament_number(pending.source_id);
            const wxString label = pending.source_id != 0 ? wxString::FromUTF8(pending.label) :
                _L("New Mix") + ": " + wxString::FromUTF8(pending.label);
            combo->Append(label, make_swatch_bitmap(pending.color, number));
            item_ids.push_back(kPendingInnerMixIdBase + unsigned(pi));
        }

        // Preserve the exact choice. A removed reference remains unavailable;
        // an unset wall never silently selects the first available filament.
        int restore_sel = -1;
        for (size_t k = 0; k < item_ids.size(); ++k) {
            if (item_ids[k] == stored_val) {
                restore_sel = int(k);
                break;
            }
        }
        if (restore_sel >= 0) {
            combo->SetSelection(restore_sel);
            m_result.inner_wall_filaments[wall_idx] = item_ids[size_t(restore_sel)];
            combo->SetToolTip(combo->GetStringSelection() + "\n" + (distinct_inner
                ? _L("Select a filament whose color differs from the outer wall.")
                : _L("Select a physical or mixed filament for this inner wall.")));
        } else if (stored_val != 0) {
            // The stored inner wall is not in the list (its filament or mix is
            // gone). Keep the value instead of overwriting it with "follow the
            // recipe", and ask for a replacement.
            combo->SetSelection(wxNOT_FOUND);
            combo->SetToolTip(_L("This inner wall filament is no longer available. Select a replacement."));
        } else {
            combo->SetSelection(wxNOT_FOUND);
            m_result.inner_wall_filaments[wall_idx] = 0;
            combo->SetToolTip(_L("Add a filament whose color differs from the outer wall."));
        }
    }
    refresh_inner_wall_actions();
}

std::string MixedFilamentDialog::pending_inner_mix_color(unsigned int filament_id) const
{
    if (filament_id < kPendingInnerMixIdBase)
        return {};
    const size_t index = size_t(filament_id - kPendingInnerMixIdBase);
    return index < m_pending_inner_mixes.size() ? m_pending_inner_mixes[index].color : std::string();
}

unsigned int MixedFilamentDialog::inner_mix_ordinal(unsigned int filament_id) const
{
    if (filament_id >= kPendingInnerMixIdBase) {
        const size_t index = size_t(filament_id - kPendingInnerMixIdBase);
        if (index >= m_pending_inner_mixes.size())
            return 0;
        filament_id = m_pending_inner_mixes[index].source_id;
    }
    for (size_t i = 0; i < m_mixed_virtual_ids.size() && i < m_mixed_inner_mix_ordinals.size(); ++i)
        if (m_mixed_virtual_ids[i] == filament_id)
            return m_mixed_inner_mix_ordinals[i];
    return 0;
}

wxString MixedFilamentDialog::filament_number(unsigned int filament_id) const
{
    if (filament_id == 0)
        return {};
    const unsigned int ordinal = inner_mix_ordinal(filament_id);
    return ordinal != 0 ? wxString::Format("M%u", ordinal) : wxString::Format("%u", filament_id);
}

void MixedFilamentDialog::refresh_inner_wall_actions()
{
    for (size_t wall_idx = 0; wall_idx < m_btn_edit_inner_mix.size(); ++wall_idx) {
        const unsigned int id = wall_idx < m_result.inner_wall_filaments.size()
            ? m_result.inner_wall_filaments[wall_idx] : 0;
        bool can_edit = false;
        if (m_double_wall_enabled && m_physical_colors.size() >= 2) {
            if (id >= kPendingInnerMixIdBase) {
                const size_t index = size_t(id - kPendingInnerMixIdBase);
                if (index < m_pending_inner_mixes.size())
                    can_edit = m_pending_inner_mixes[index].source_id != 0
                        ? bool(m_inner_mix_updater) : bool(m_inner_mix_builder);
            } else if (id > m_physical_colors.size() && m_inner_mix_loader && m_inner_mix_updater) {
                MixedFilamentResult existing;
                can_edit = m_inner_mix_loader(id, existing) && existing.components.size() >= 2;
            }
        }
        m_btn_edit_inner_mix[wall_idx]->Enable(can_edit);
    }
}

void MixedFilamentDialog::on_edit_inner_mix(size_t wall_idx)
{
    if (!m_double_wall_enabled || wall_idx >= m_combo_inner_walls.size())
        return;
    const unsigned int previous = wall_idx < m_result.inner_wall_filaments.size()
        ? m_result.inner_wall_filaments[wall_idx] : 0;
    size_t pending_index = m_pending_inner_mixes.size();
    MixedFilamentResult seed;
    if (previous >= kPendingInnerMixIdBase) {
        pending_index = size_t(previous - kPendingInnerMixIdBase);
        if (pending_index >= m_pending_inner_mixes.size())
            return;
    } else {
        for (size_t i = 0; i < m_pending_inner_mixes.size(); ++i)
            if (m_pending_inner_mixes[i].source_id == previous) {
                pending_index = i;
                break;
            }
    }
    if (pending_index < m_pending_inner_mixes.size()) {
        const PendingInnerMix& pending = m_pending_inner_mixes[pending_index];
        if (pending.source_id != 0 ? !m_inner_mix_updater : !m_inner_mix_builder)
            return;
        seed.components = pending.components;
        seed.ratios = pending.ratios;
    } else if (previous <= m_physical_colors.size() || !m_inner_mix_loader || !m_inner_mix_updater ||
               !m_inner_mix_loader(previous, seed) || seed.components.size() < 2) {
        refresh_inner_wall_actions();
        return;
    }
    seed.gradient_enabled = false;
    seed.per_part_gradient = false;
    seed.inner_wall_filaments.clear();

    // The child edits a draft. Cancelling either dialog leaves the manager
    // unchanged; confirming this parent saves edits to their original row.
    MixedFilamentResult mix;
    {
        // The normal handoff happens in Show(), before either view disappears.
        // Keep restoration here as a fallback, and return focus after the editor
        // is destroyed on every exit path.
        ScopeGuard restore_parent([this, wall_idx] {
            wxTopLevelWindow::Show(true);
            Raise();
            if (wall_idx < m_btn_edit_inner_mix.size())
                m_btn_edit_inner_mix[wall_idx]->SetFocus();
            // The handoff paints this view before the nested modal lock is
            // released. Repaint every child after the editor has been destroyed
            // so controls do not keep that appearance until the next mouse event.
            repaint_dialog_now(this);
        });
        // Use a shared native owner so the handoff does not depend on the
        // original dialog's native visibility or activation state.
        MixedFilamentDialog editor(GetParent(), seed, m_physical_colors, m_physical_names,
                                    m_physical_types, 0, {}, {}, {}, 0, true);
        editor.m_replaced_dialog = this;
        place_over_parent(&editor, this);
        ComboBox::DismissActiveDropDown();
        if (editor.ShowModal() != wxID_OK)
            return;
        mix = editor.get_result();
    }
    if (mix.components.size() < 2)
        return;
    if (mix.components == seed.components && mix.ratios == seed.ratios &&
        pending_index == m_pending_inner_mixes.size())
        return;

    const std::string color = blend_mix_hex(mix.components, mix.ratios, m_physical_colors, m_physical_names);
    const unsigned int outer_id = comp(0);
    const std::string outer_hex = outer_id >= 1 && outer_id <= m_physical_colors.size()
        ? m_physical_colors[outer_id - 1] : std::string();
    if (color.empty() || (inner_mix_ordinal(previous) == 0 && same_hex_color_value(color, outer_hex))) {
        show_dialog_message(_L("The mixed color matches the outer wall. Select different filaments or ratios."),
                     _L("Inner Wall Color"), wxOK | wxICON_INFORMATION, this);
        return;
    }

    PendingInnerMix pending;
    pending.components = mix.components;
    pending.ratios = mix.ratios;
    pending.color = color;
    pending.source_id = pending_index < m_pending_inner_mixes.size()
        ? m_pending_inner_mixes[pending_index].source_id : previous;
    for (unsigned int id : pending.components) {
        if (id < 1 || id > m_physical_names.size())
            continue;
        if (!pending.label.empty())
            pending.label += " + ";
        pending.label += m_physical_names[id - 1];
    }
    if (pending.label.empty())
        pending.label = "Mixed";
    if (pending_index < m_pending_inner_mixes.size())
        m_pending_inner_mixes[pending_index] = std::move(pending);
    else {
        pending_index = m_pending_inner_mixes.size();
        m_pending_inner_mixes.push_back(std::move(pending));
    }
    m_result.inner_wall_filaments[wall_idx] = kPendingInnerMixIdBase + unsigned(pending_index);
    rebuild_inner_wall_combos();
    update_preview();
    update_ok_button_state();
}

bool MixedFilamentDialog::commit_pending_inner_mixes()
{
    if (!m_double_wall_enabled || m_pending_inner_mixes.empty())
        return true;

    // Commit the selected draft and edits to the owner's retained private mix.
    // A private recipe survives switching the active inner wall, so its edits
    // must survive too. All changes are deferred until parent confirmation.
    std::map<unsigned int, unsigned int> remap;
    for (size_t pi = 0; pi < m_pending_inner_mixes.size(); ++pi) {
        const unsigned int temp_id = kPendingInnerMixIdBase + unsigned(pi);
        const PendingInnerMix& pending = m_pending_inner_mixes[pi];
        if (std::find(m_result.inner_wall_filaments.begin(), m_result.inner_wall_filaments.end(), temp_id) ==
            m_result.inner_wall_filaments.end() && inner_mix_ordinal(pending.source_id) == 0)
            continue; // An unselected public draft has no owner binding.

        unsigned int virtual_id = 0;
        std::string display_color;
        if (pending.source_id > m_physical_colors.size() && pending.source_id < kPendingInnerMixIdBase) {
            if (m_inner_mix_updater && m_inner_mix_updater(pending.source_id, pending.components,
                                                          pending.ratios, display_color))
                virtual_id = pending.source_id;
        } else if (pending.source_id == 0 && m_inner_mix_builder) {
            virtual_id = m_inner_mix_builder(pending.components, pending.ratios, display_color);
        }
        if (virtual_id == 0) {
            show_dialog_message(_L("The inner wall mixed filament could not be saved. Check the filament recipe and available slots, then try again."),
                         _L("Inner Wall Color"), wxOK | wxICON_ERROR, this);
            return false;
        }
        remap[temp_id] = virtual_id;
    }

    for (unsigned int& id : m_result.inner_wall_filaments) {
        const auto it = remap.find(id);
        if (it != remap.end())
            id = it->second;
    }
    m_pending_inner_mixes.clear();
    return true;
}

void MixedFilamentDialog::refresh_inner_wall_selection()
{
    if (m_inner_wall_count == 0 || m_combo_inner_walls.empty())
        return;

    // Only the dedicated wall dialog owns inner-wall choices. Its selectors
    // stay visible while the outer wall is still unselected.
    const bool visible = inner_wall_selection_visible();
    const bool changed = (visible != m_inner_wall_shown);
    m_inner_wall_shown = visible;
    if (m_inner_wall_sizer)
        m_inner_wall_sizer->ShowItems(visible);
    if (visible)
        rebuild_inner_wall_combos();
    else
        m_result.inner_wall_filaments.clear();
    if (m_upper_panel)
        m_upper_panel->Layout();
    // Showing or hiding the section changes the height the dialog needs.
    if (changed)
        apply_dialog_size();
}

void MixedFilamentDialog::apply_dialog_size()
{
    const wxSize new_size = compute_dialog_size();
    if (m_inner_wall_mix_mode) {
        // The builder is docked beside its parent when it opens; a resize keeps
        // that corner instead of snapping back over the parent dialog.
        SetSize(new_size);
        Layout();
        return;
    }
    const wxRect old_rect = GetRect();
    const wxPoint center(old_rect.x + old_rect.width / 2, old_rect.y + old_rect.height / 2);
    SetSize(new_size);
    SetPosition(wxPoint(center.x - new_size.x / 2, center.y - new_size.y / 2));
    Layout();
}

std::string MixedFilamentDialog::inner_wall_composite_preview() const
{
    // The preview of a two-wall row is the inner wall colour seen through the
    // process outer wall (Beer-Lambert), so it matches the swatch created after
    // the dialog closes. Unlike the manager's measured lookup this also covers
    // an outer wall that is not one of the measured two-wall base colours, and
    // an inner wall that is a plain physical filament.
    if (!m_double_wall_enabled || m_result.components.empty() || m_physical_colors.empty() || m_result.gradient_enabled)
        return {};
    if (!outer_wall_is_single_filament())
        return {};
    const unsigned int outer_id = m_result.components.front();
    if (outer_id == 0 || outer_id > m_physical_colors.size())
        return {};
    // Only a single inner wall belongs to the two-wall recipe; 2-3 inner walls
    // are covered by the measured stack tables.
    if (m_result.inner_wall_filaments.size() != 1)
        return {};
    const unsigned int inner_id = m_result.inner_wall_filaments.front();
    if (inner_id == 0 || inner_id == outer_id)
        return {};
    std::string inner_hex;
    if (inner_id <= m_physical_colors.size())
        inner_hex = BaseColorSpectra::spectral_color_hex(m_physical_colors[inner_id - 1],
            measured_filament_family(inner_id - 1, m_physical_names));
    if (inner_hex.empty()) {
        MixedFilamentResult inner_recipe;
        bool resolved = false;
        if (inner_id >= kPendingInnerMixIdBase) {
            const size_t index = size_t(inner_id - kPendingInnerMixIdBase);
            if (index < m_pending_inner_mixes.size()) {
                inner_recipe.components = m_pending_inner_mixes[index].components;
                inner_recipe.ratios = m_pending_inner_mixes[index].ratios;
                resolved = true;
            }
        } else if (m_inner_mix_loader) {
            resolved = m_inner_mix_loader(inner_id, inner_recipe);
        }
        if (resolved) {
            std::set<unsigned int> active;
            for (size_t i = 0; i < inner_recipe.components.size(); ++i)
                if (i >= inner_recipe.ratios.size() || inner_recipe.ratios[i] > 0)
                    active.insert(inner_recipe.components[i]);
            if (active.size() == 1 && *active.begin() >= 1 && *active.begin() <= m_physical_colors.size())
                inner_hex = prediction_filament_color(*active.begin(), m_physical_colors, m_physical_names)
                    .GetAsString(wxC2S_HTML_SYNTAX).ToStdString();
            else if (!active.empty())
                inner_hex = blend_mix_hex(inner_recipe.components, inner_recipe.ratios, m_physical_colors, m_physical_names);
        }
    }
    if (inner_hex.empty())
        inner_hex = pending_inner_mix_color(inner_id);
    if (inner_hex.empty()) {
        for (size_t mi = 0; mi < m_mixed_virtual_ids.size() && mi < m_mixed_colors.size(); ++mi) {
            if (m_mixed_virtual_ids[mi] == inner_id) {
                inner_hex = m_mixed_colors[mi];
                break;
            }
        }
    }
    if (inner_hex.empty())
        return {};
    const std::string outer_hex = BaseColorSpectra::spectral_color_hex(m_physical_colors[outer_id - 1],
        measured_filament_family(outer_id - 1, m_physical_names));
    // 预览色与侧栏色块、拆解预测用同一个外墙厚度（当前工艺的 outer_wall_line_width）。
    return double_wall_composite_hex(outer_hex, inner_hex,
                                     double_wall_display_transmittance(outer_hex,
                                                                       double_wall_outer_thickness()));
}

wxBoxSizer* MixedFilamentDialog::create_ratio_slider(wxWindow* parent)
{
    auto* sizer = new wxBoxSizer(wxVERTICAL);

    auto* ratio_label = new wxStaticText(parent, wxID_ANY, _L("Ratio"));
    ratio_label->SetForegroundColour(wxColour("#909090"));
    ratio_label->SetFont(::Label::Body_12);
    sizer->Add(ratio_label, 0, wxBOTTOM, FromDIP(4));

    m_ratio_bar = new wxPanel(parent, wxID_ANY, wxDefaultPosition, wxSize(-1, FromDIP(27)));
    m_ratio_bar->SetName("mixed_filament.ratio");
    m_ratio_bar->SetMinSize(wxSize(-1, FromDIP(27)));
    m_ratio_bar->SetBackgroundStyle(wxBG_STYLE_PAINT);

    m_ratio_bar->Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
        wxBufferedPaintDC dc(m_ratio_bar);
        wxSize sz = m_ratio_bar->GetClientSize();

        wxColour col_a = prediction_filament_color(comp(0), m_physical_colors, m_physical_names);
        wxColour col_b = prediction_filament_color(comp(1), m_physical_colors, m_physical_names);

        for (int x = 0; x < sz.GetWidth(); ++x) {
            double t = (double)x / sz.GetWidth();
            wxColour c = blend_colors(col_a, col_b, 1.0 - t);
            dc.SetPen(wxPen(c));
            dc.DrawLine(x, 0, x, sz.GetHeight());
        }

        int div_x = (int)(ratio(1) / 100.0 * sz.GetWidth());
        dc.SetPen(wxPen(StateColor::darkModeColorFor(wxColour(80, 80, 80)), FromDIP(4)));
        dc.DrawLine(div_x, 0, div_x, sz.GetHeight());
        dc.SetPen(wxPen(*wxWHITE, FromDIP(2)));
        dc.DrawLine(div_x, 0, div_x, sz.GetHeight());
    });

    m_ratio_bar->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& e) {
        commit_ratio_editor(true);
        m_dragging = true;
        m_ratio_bar->CaptureMouse();
        int new_ratio = 100 - (int)(e.GetX() * 100.0 / m_ratio_bar->GetClientSize().GetWidth() + 0.5);
        on_ratio_changed(std::max(10, std::min(90, new_ratio)));
    });

    m_ratio_bar->Bind(wxEVT_MOTION, [this](wxMouseEvent& e) {
        if (!m_dragging) return;
        int new_ratio = 100 - (int)(e.GetX() * 100.0 / m_ratio_bar->GetClientSize().GetWidth() + 0.5);
        on_ratio_changed(std::max(10, std::min(90, new_ratio)));
    });

    m_ratio_bar->Bind(wxEVT_LEFT_UP, [this](wxMouseEvent&) {
        if (m_dragging) {
            m_dragging = false;
            if (m_ratio_bar->HasCapture())
                m_ratio_bar->ReleaseMouse();
        }
    });

    sizer->Add(m_ratio_bar, 0, wxEXPAND);

    auto* pct_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_label_ratio_a = new RatioLabelPanel(parent);
    m_label_ratio_a->SetLabel(wxString::Format(wxT("%d%%"), ratio(0)));
    m_label_ratio_b = new RatioLabelPanel(parent);
    m_label_ratio_b->SetLabel(wxString::Format(wxT("%d%%"), ratio(1)));
    auto bind_ratio_click = [this](RatioLabelPanel* label, size_t idx) {
        label->Bind(wxEVT_LEFT_DOWN, [this, label, idx](wxMouseEvent&) {
            wxRect rect(wxPoint(0, 0), label->GetClientSize());
            start_ratio_editor(idx, label, rect);
        });
    };
    bind_ratio_click(m_label_ratio_a, 0);
    bind_ratio_click(m_label_ratio_b, 1);
    pct_sizer->Add(m_label_ratio_a, 0);
    pct_sizer->AddStretchSpacer(1);
    pct_sizer->Add(m_label_ratio_b, 0);
    sizer->Add(pct_sizer, 0, wxEXPAND | wxTOP, FromDIP(2));

    return sizer;
}

// ---- Triangle (ternary) ratio picker ----

// Barycentric coordinate utilities
struct TriPoint { double x, y; };

static double tri_signed_area2(TriPoint a, TriPoint b, TriPoint c)
{
    return (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
}

static bool tri_contains(TriPoint p, TriPoint v0, TriPoint v1, TriPoint v2)
{
    double total = tri_signed_area2(v0, v1, v2);
    if (std::abs(total) < 1e-9) return false;
    double s0 = tri_signed_area2(p, v1, v2) / total;
    double s1 = tri_signed_area2(v0, p, v2) / total;
    double s2 = 1.0 - s0 - s1;
    return s0 >= -0.001 && s1 >= -0.001 && s2 >= -0.001;
}

static void tri_barycentric(TriPoint p, TriPoint v0, TriPoint v1, TriPoint v2,
                            double& w0, double& w1, double& w2)
{
    double total = std::abs(tri_signed_area2(v0, v1, v2));
    if (total < 1e-9) { w0 = w1 = w2 = 1.0 / 3.0; return; }
    w0 = std::abs(tri_signed_area2(p, v1, v2)) / total;
    w1 = std::abs(tri_signed_area2(v0, p, v2)) / total;
    w2 = 1.0 - w0 - w1;
    w0 = std::clamp(w0, 0.0, 1.0);
    w1 = std::clamp(w1, 0.0, 1.0);
    w2 = std::clamp(w2, 0.0, 1.0);
    double s = w0 + w1 + w2;
    if (s > 0) { w0 /= s; w1 /= s; w2 /= s; }
}

static TriPoint tri_clamp(TriPoint p, TriPoint v0, TriPoint v1, TriPoint v2)
{
    double w0, w1, w2;
    tri_barycentric(p, v0, v1, v2, w0, w1, w2);
    w0 = std::clamp(w0, 0.0, 1.0);
    w1 = std::clamp(w1, 0.0, 1.0);
    w2 = std::clamp(w2, 0.0, 1.0);
    double s = w0 + w1 + w2;
    if (s > 0) { w0 /= s; w1 /= s; w2 /= s; }
    return {w0 * v0.x + w1 * v1.x + w2 * v2.x,
            w0 * v0.y + w1 * v1.y + w2 * v2.y};
}

wxBoxSizer* MixedFilamentDialog::create_triangle_picker(wxWindow* parent)
{
    auto* sizer = new wxBoxSizer(wxVERTICAL);

    // Ratio label (left-aligned, separate from triangle)
    auto* ratio_label_tri = new wxStaticText(parent, wxID_ANY, _L("Ratio"));
    ratio_label_tri->SetForegroundColour(wxColour("#909090"));
    ratio_label_tri->SetFont(::Label::Body_12);
    sizer->Add(ratio_label_tri, 0, wxBOTTOM, FromDIP(4));

    int panel_w = FromDIP(160);
    int panel_h = FromDIP(160);
    m_triangle_panel = new wxPanel(parent, wxID_ANY, wxDefaultPosition, wxSize(panel_w, panel_h));
    m_triangle_panel->SetMinSize(wxSize(panel_w, panel_h));
    // Child percentage labels must match the background painted behind the triangle.
    m_triangle_panel->SetBackgroundColour(parent->GetBackgroundColour());
    m_triangle_panel->SetBackgroundStyle(wxBG_STYLE_PAINT);

    auto get_vertices = [this]() -> std::tuple<TriPoint, TriPoint, TriPoint> {
        wxSize sz = m_triangle_panel->GetClientSize();
        double pw = sz.GetWidth(), ph = sz.GetHeight();
        double margin = FromDIP(20);
        double avail = std::min(pw, ph) - 2 * margin;
        double side = avail;
        double tri_h = side * std::sqrt(3.0) / 2.0;
        double cx = pw / 2.0;
        double top_y = (ph - tri_h) / 2.0;
        double bot_y = top_y + tri_h;
        TriPoint v0 = {cx, top_y};                             // top
        TriPoint v1 = {cx - side / 2.0, bot_y};               // bottom-left
        TriPoint v2 = {cx + side / 2.0, bot_y};               // bottom-right
        return {v0, v1, v2};
    };

    m_triangle_panel->Bind(wxEVT_PAINT, [this, get_vertices](wxPaintEvent&) {
        wxBufferedPaintDC pdc(m_triangle_panel);
        wxGCDC dc(pdc);
        wxSize sz = m_triangle_panel->GetClientSize();
        auto [v0, v1, v2] = get_vertices();

        wxColour tri_bg = m_triangle_panel->GetParent()->GetBackgroundColour();
        dc.SetBrush(wxBrush(tri_bg));
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.DrawRectangle(0, 0, sz.GetWidth(), sz.GetHeight());

        wxColour c0 = prediction_filament_color(comp(0), m_physical_colors, m_physical_names);
        wxColour c1 = prediction_filament_color(comp(1), m_physical_colors, m_physical_names);
        wxColour c2 = prediction_filament_color(comp(2), m_physical_colors, m_physical_names);

        const bool cache_valid = m_tri_cache_bmp.IsOk() &&
            m_tri_cache_size == sz &&
            m_tri_cache_c0 == c0 && m_tri_cache_c1 == c1 && m_tri_cache_c2 == c2;

        if (!cache_valid) {
            int min_y = (int)std::min({v0.y, v1.y, v2.y});
            int max_y = (int)std::max({v0.y, v1.y, v2.y});
            int min_x = (int)std::min({v0.x, v1.x, v2.x});
            int max_x = (int)std::max({v0.x, v1.x, v2.x});

            m_tri_cache_bmp = wxBitmap(sz.GetWidth(), sz.GetHeight(), 24);
            wxMemoryDC mdc(m_tri_cache_bmp);
            mdc.SetBrush(wxBrush(tri_bg));
            mdc.SetPen(*wxTRANSPARENT_PEN);
            mdc.DrawRectangle(0, 0, sz.GetWidth(), sz.GetHeight());

            for (int py = min_y; py <= max_y; ++py) {
                for (int px = min_x; px <= max_x; ++px) {
                    TriPoint p = {(double)px, (double)py};
                    if (!tri_contains(p, v0, v1, v2)) continue;
                    double w0, w1, w2;
                    tri_barycentric(p, v0, v1, v2, w0, w1, w2);
                    const wxColour mixed = blend_n_colors({c0, c1, c2}, {w0, w1, w2});
                    mdc.SetPen(wxPen(mixed));
                    mdc.DrawPoint(px, py);
                }
            }

            mdc.SetPen(wxPen(StateColor::darkModeColorFor(wxColour("#CECECE")), 1));
            mdc.SetBrush(*wxTRANSPARENT_BRUSH);
            wxPoint pts[3] = {{(int)v0.x, (int)v0.y}, {(int)v1.x, (int)v1.y}, {(int)v2.x, (int)v2.y}};
            mdc.DrawPolygon(3, pts);

            mdc.SelectObject(wxNullBitmap);
            m_tri_cache_c0 = c0; m_tri_cache_c1 = c1; m_tri_cache_c2 = c2;
            m_tri_cache_size = sz;
        }

        dc.DrawBitmap(m_tri_cache_bmp, 0, 0);

        // Drag handle (always redrawn on top of cached bitmap)
        double hx = m_tri_wx * v0.x + m_tri_wy * v1.x + m_tri_wz * v2.x;
        double hy = m_tri_wx * v0.y + m_tri_wy * v1.y + m_tri_wz * v2.y;
        int handle_r = FromDIP(5);
        dc.SetBrush(*wxWHITE_BRUSH);
        dc.SetPen(wxPen(wxColour("#262E30"), FromDIP(2)));
        dc.DrawCircle((int)hx, (int)hy, handle_r);

        if (m_result.ratios.size() >= 3) {
            dc.SetFont(::Label::Body_10);
            wxSize ts0 = dc.GetTextExtent(wxString::Format(wxT("%d%%"), m_result.ratios[0]));
            int top_label_y = std::max(0, (int)(v0.y - ts0.GetHeight() - FromDIP(10)));

            // Position the real RatioLabelPanel children
            for (int i = 0; i < 3 && i < (int)m_triangle_ratio_labels.size(); ++i) {
                if (!m_triangle_ratio_labels[i]) continue;
                m_triangle_ratio_labels[i]->SetLabel(
                    wxString::Format(wxT("%d%%"), m_result.ratios[i]));
                wxSize lsz = m_triangle_ratio_labels[i]->GetMinSize();
                int lx = 0, ly = 0;
                if (i == 0) {
                    lx = (int)(v0.x - lsz.GetWidth() / 2);
                    ly = top_label_y;
                } else if (i == 1) {
                    lx = (int)(v1.x - lsz.GetWidth() / 2);
                    ly = (int)(v1.y + FromDIP(3));
                } else {
                    lx = (int)(v2.x - lsz.GetWidth() / 2);
                    ly = (int)(v2.y + FromDIP(3));
                }
                m_triangle_ratio_labels[i]->SetSize(lx, ly, lsz.GetWidth(), lsz.GetHeight());
            }
        }
    });

    auto handle_mouse = [this, get_vertices](wxMouseEvent& e, bool is_down) {
        auto [v0, v1, v2] = get_vertices();
        TriPoint p = {(double)e.GetX(), (double)e.GetY()};

        if (is_down) {
            if (!tri_contains(p, v0, v1, v2))
                return;
            m_dragging = true;
            m_triangle_panel->CaptureMouse();
        }

        if (!m_dragging) return;

        TriPoint clamped = tri_clamp(p, v0, v1, v2);
        tri_barycentric(clamped, v0, v1, v2, m_tri_wx, m_tri_wy, m_tri_wz);

        int r0 = (int)(m_tri_wx * 100 + 0.5);
        int r1 = (int)(m_tri_wy * 100 + 0.5);
        int r2 = 100 - r0 - r1;
        r0 = std::clamp(r0, 0, 100);
        r1 = std::clamp(r1, 0, 100);
        r2 = std::clamp(r2, 0, 100);

        apply_dragged_triangle_ratio(r0, r1, r2);
    };

    // Create 3 RatioLabelPanel children on the triangle panel
    m_triangle_ratio_labels.fill(nullptr);
    for (int i = 0; i < 3; ++i) {
        auto* lbl = new RatioLabelPanel(m_triangle_panel);
        lbl->SetLabel(wxString::Format(wxT("%d%%"),
                      (i < (int)m_result.ratios.size()) ? m_result.ratios[i] : 33));
        size_t idx = (size_t)i;
        lbl->Bind(wxEVT_LEFT_DOWN, [this, lbl, idx](wxMouseEvent&) {
            wxRect rect(wxPoint(0, 0), lbl->GetClientSize());
            start_ratio_editor(idx, lbl, rect);
        });
        m_triangle_ratio_labels[i] = lbl;
    }

    m_triangle_panel->Bind(wxEVT_LEFT_DOWN, [this, handle_mouse](wxMouseEvent& e) {
        if (m_ratio_editor_panel && m_ratio_editor_panel->IsShown())
            commit_ratio_editor(true);
        handle_mouse(e, true);
    });
    m_triangle_panel->Bind(wxEVT_MOTION, [handle_mouse](wxMouseEvent& e) {
        handle_mouse(e, false);
    });
    m_triangle_panel->Bind(wxEVT_LEFT_UP, [this](wxMouseEvent&) {
        if (m_dragging) {
            m_dragging = false;
            if (m_triangle_panel->HasCapture())
                m_triangle_panel->ReleaseMouse();
        }
    });

    sizer->Add(m_triangle_panel, 0, wxALIGN_CENTER_HORIZONTAL);

    return sizer;
}

wxBoxSizer* MixedFilamentDialog::create_gradient_section(wxWindow* parent)
{
    m_gradient_sizer = new wxBoxSizer(wxHORIZONTAL);

    m_chk_gradient = new ::CheckBox(parent);
    m_chk_gradient->SetValue(m_result.gradient_enabled);
    m_chk_gradient->SetBackgroundColour(parent->GetBackgroundColour());
    m_chk_gradient->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent& e) { e.Skip(); on_gradient_toggled(); });
    m_gradient_sizer->Add(m_chk_gradient, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));

    m_label_gradient = new wxStaticText(parent, wxID_ANY, _L("Gradient Effect"));
    m_label_gradient->SetFont(::Label::Head_13);
    m_gradient_sizer->Add(m_label_gradient, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(16));

    m_combo_gradient_dir = new ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition,
                                        wxSize(FromDIP(152), FromDIP(24)), 0, nullptr, wxCB_READONLY);
    m_combo_gradient_dir->EnableAutoPopupDirection(false);
    update_gradient_direction_items();
    m_combo_gradient_dir->SetSelection(m_result.gradient_direction);
    m_combo_gradient_dir->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent&) { on_gradient_direction_changed(); });
    m_combo_gradient_dir->Show(m_result.gradient_enabled);

    // Curve editor + per-part gradient toggle live in a separate vertical
    // sizer that is shown only when the gradient is enabled. The curve
    // itself replaces the linear A->B blend with a Photoshop-style control
    // point list; the per-part toggle makes the ramp per-part instead of
    // per-run (used by the slicer to drive per-object / per-volume runs).
    auto* outer = new wxBoxSizer(wxVERTICAL);
    auto* mode_choices = new wxBoxSizer(wxHORIZONTAL);
    mode_choices->Add(m_gradient_sizer, 0, wxALIGN_CENTER_VERTICAL);
    outer->Add(mode_choices, 0, wxEXPAND);
    outer->Add(m_combo_gradient_dir, 0, wxEXPAND | wxTOP, FromDIP(6));

    m_curve_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_curve_editor = new GradientCurveEditor(parent, comp_colour(0), comp_colour(1));
    if (!m_result.gradient_curve.empty())
        m_curve_editor->set_points(m_result.gradient_curve);
    else {
        m_curve_editor->reset_to_linear((m_result.gradient_direction == 0) ? 0.9 : 0.1,
                                        (m_result.gradient_direction == 0) ? 0.1 : 0.9);
        // The seed above happens before the change handler is bound, so copy it
        // into the result explicitly. Otherwise a project saved with an empty
        // curve loses its direction and the backend falls back to A->B.
        m_result.gradient_curve = m_curve_editor->get_points();
    }
    m_curve_editor->Bind(wxEVT_GRADIENT_CURVE_CHANGED,
                         [this](wxCommandEvent&) { on_gradient_curve_changed(); });
    m_curve_sizer->Add(m_curve_editor, 0, wxEXPAND | wxTOP, FromDIP(4));
    m_curve_sizer->ShowItems(m_result.gradient_enabled);
    outer->Add(m_curve_sizer, 0, wxEXPAND);

    // Per-part gradient toggle sits BELOW the curve editor.
    m_per_part_gradient_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_chk_per_part_gradient = new ::CheckBox(parent);
    m_chk_per_part_gradient->SetValue(m_result.per_part_gradient);
    m_chk_per_part_gradient->SetBackgroundColour(parent->GetBackgroundColour());
    m_chk_per_part_gradient->Bind(wxEVT_TOGGLEBUTTON,
        [this](wxCommandEvent& e) { e.Skip(); on_per_part_gradient_toggled(); });
    m_per_part_gradient_sizer->Add(m_chk_per_part_gradient, 0,
        wxALIGN_CENTER_VERTICAL | wxTOP | wxBOTTOM, FromDIP(4));
    m_label_per_part_gradient = new wxStaticText(parent, wxID_ANY, _L("Enable per-part gradient effect"));
    m_label_per_part_gradient->SetFont(::Label::Body_13);
    m_per_part_gradient_sizer->Add(m_label_per_part_gradient, 0,
        wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
    m_per_part_gradient_sizer->ShowItems(m_result.gradient_enabled);
    outer->Add(m_per_part_gradient_sizer, 0, wxEXPAND);

    return outer;
}

void MixedFilamentDialog::on_gradient_curve_changed()
{
    if (!m_curve_editor)
        return;
    // The curve is the persistent gradient source: copy it back into the
    // result so get_result() / OK button picks it up.
    m_result.gradient_curve = m_curve_editor->get_points();
    update_preview();
}

void MixedFilamentDialog::on_per_part_gradient_toggled()
{
    if (!m_chk_per_part_gradient)
        return;
    m_result.per_part_gradient = m_chk_per_part_gradient->GetValue();
    update_preview();
}

void MixedFilamentDialog::refresh_curve_editor_colors()
{
    if (!m_curve_editor)
        return;
    m_curve_editor->set_colors(comp_colour(0), comp_colour(1));
}

wxSize MixedFilamentDialog::compute_dialog_size() const
{
    int w = FromDIP(m_inner_wall_mix_mode ? 440 : 439);
    if (m_result.gradient_enabled)
        w += FromDIP(30);

    int h = GetSize().y;
    if (auto* sizer = GetSizer()) {
        const wxSize min_size = sizer->CalcMin();
        const wxSize frame_size = GetSize() - GetClientSize();
        if (m_double_wall_enabled)
            w = std::max(w, min_size.x + frame_size.x);
        h = min_size.y + frame_size.y;
    }

    int display_index = wxDisplay::GetFromWindow(const_cast<MixedFilamentDialog*>(this));
    if (display_index == wxNOT_FOUND)
        display_index = 0;
    const wxSize work_size = wxDisplay(static_cast<unsigned int>(display_index)).GetClientArea().GetSize();
    const int margin = FromDIP(16);
    w = std::min(w, std::max(FromDIP(320), work_size.GetWidth() - 2 * margin));
    h = std::min(h, std::max(FromDIP(420), work_size.GetHeight() - 2 * margin));

    return wxSize(w, h);
}

int MixedFilamentDialog::recommendation_view_height() const
{
    const int chip_size = m_double_wall_enabled ? 24 : 16;
    return 2 * (FromDIP(chip_size) + FromDIP(RECOMMENDATION_GAP));
}

void MixedFilamentDialog::layout_recommendations()
{
    const wxSize viewport = m_recommendation_scroll->GetClientSize();
    if (viewport.x <= 0)
        return;
    const int content_height = m_recommendation_grid->CalcMinSizeFromKnownDirection(wxHORIZONTAL, viewport.x, 0).y;
    const wxSize virtual_size(viewport.x, std::max(viewport.y, content_height));
    if (m_recommendation_scroll->GetVirtualSize() != virtual_size)
        m_recommendation_scroll->SetVirtualSize(virtual_size);
    m_recommendation_scroll->Layout();
}

wxBoxSizer* MixedFilamentDialog::create_recommendation_grid(wxWindow* parent)
{
    auto* outer = new wxBoxSizer(wxVERTICAL);

    auto* rec_label = new wxStaticText(parent, wxID_ANY, _L("Mixing Recommendations"));
    rec_label->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#262E30")));
    rec_label->SetFont(::Label::Head_14);
    outer->Add(rec_label, 0, wxBOTTOM, FromDIP(8));

    m_recommendation_hint = new wxStaticText(parent, wxID_ANY,
        _L("Select a color to apply its outer-wall filament and inner-wall mixture."));
    m_recommendation_hint->SetFont(::Label::Body_12);
    m_recommendation_hint->SetForegroundColour(wxColour("#909090"));
    m_recommendation_hint->Wrap(FromDIP(340));
    m_recommendation_hint->Show(m_double_wall_enabled && m_inner_wall_count == 1);
    outer->Add(m_recommendation_hint, 0, wxEXPAND | wxBOTTOM, FromDIP(6));

    const int viewport_height = recommendation_view_height();
    auto* recommendation = new SettingsScrolledWindow(parent, wxID_ANY, wxDefaultPosition,
                                                       wxSize(-1, viewport_height));
    m_recommendation_scroll = recommendation;
    m_recommendation_scroll->SetMinSize(wxSize(1, viewport_height));
    m_recommendation_scroll->SetScrollRate(0, FromDIP(10));
    m_recommendation_scroll->SetBackgroundColour(parent->GetBackgroundColour());

    m_recommendation_grid = new wxWrapSizer(wxHORIZONTAL, 0);
    auto* scroll_inner_sizer = new wxBoxSizer(wxVERTICAL);
    scroll_inner_sizer->Add(m_recommendation_grid, 1, wxEXPAND);
    m_recommendation_scroll->SetSizer(scroll_inner_sizer);
    // The wrap height depends on the current viewport width.
    m_recommendation_scroll->SetAutoLayout(false);

    auto* scroll_row = new wxBoxSizer(wxHORIZONTAL);
    auto* bar = new wxWindow(parent, wxID_ANY);
    bar->SetBackgroundColour(parent->GetBackgroundColour());
    bar->SetMinSize(wxSize(FromDIP(12), -1));
    scroll_row->Add(recommendation, 1, wxEXPAND);
    scroll_row->Add(bar, 0, wxEXPAND);
    recommendation->AttachScrollbar(bar, 1, true);
    recommendation->Bind(wxEVT_SIZE, [this](wxSizeEvent& event) {
        layout_recommendations();
        event.Skip();
    });
    outer->Add(scroll_row, 1, wxEXPAND | wxTOP, FromDIP(4));
    rebuild_recommendation_items();
    return outer;
}

void MixedFilamentDialog::rebuild_recommendation_items()
{
    if (!m_recommendation_scroll || !m_recommendation_grid)
        return;

    static constexpr int MAX_RECOMMENDATIONS = 100;

    m_recommendation_scroll->Freeze();
    m_recommendation_grid->Clear(true);

    size_t n = m_physical_colors.size();
    int count = 0;

    // Group physical filaments by type (only same-type combos are recommended)
    std::map<std::string, std::vector<size_t>> type_groups;
    for (size_t i = 0; i < n; ++i) {
        std::string t = (i < m_physical_types.size()) ? m_physical_types[i] : "PLA";
        // Skip support filaments (type ends with "-S")
        if (t.size() >= 2 && t.compare(t.size() - 2, 2, "-S") == 0)
            continue;
        type_groups[t].push_back(i);
    }

    if (m_double_wall_enabled) {
        auto spectral_colors = m_physical_colors;
        for (size_t i = 0; i < spectral_colors.size(); ++i)
            spectral_colors[i] = BaseColorSpectra::spectral_color_hex(spectral_colors[i],
                measured_filament_family(i, m_physical_names));
        const auto recommendations = m_inner_wall_count == 1
            ? recommend_double_wall_colors(spectral_colors, m_physical_types, double_wall_outer_thickness())
            : std::vector<DoubleWallColorRecommendation>{};
        for (const auto& recommendation : recommendations) {
            auto* item = new wxPanel(m_recommendation_scroll, wxID_ANY, wxDefaultPosition,
                                     wxSize(FromDIP(24), FromDIP(24)));
            item->SetMinSize(wxSize(FromDIP(24), FromDIP(24)));
            item->SetBackgroundStyle(wxBG_STYLE_PAINT);
            item->SetCursor(wxCursor(wxCURSOR_HAND));
            item->Bind(wxEVT_PAINT, [this, item, recommendation](wxPaintEvent&) {
                wxBufferedPaintDC dc(item);
                dc.SetBackground(wxBrush(item->GetParent()->GetBackgroundColour()));
                dc.Clear();
                const bool selected = m_double_wall_enabled && comp(0) == recommendation.outer_filament &&
                    m_result.inner_wall_filaments.size() == 1 &&
                    inner_mix_matches(m_result.inner_wall_filaments.front(),
                                      recommendation.inner_components, recommendation.inner_ratios);
                const wxSize size = item->GetClientSize();
                dc.SetPen(wxPen(selected ? wxColour("#00AE42") : wxColour("#909090"),
                                selected ? FromDIP(2) : 1));
                dc.SetBrush(*wxTRANSPARENT_BRUSH);
                dc.DrawRectangle(1, 1, size.x - 2, size.y - 2);
                dc.SetPen(*wxTRANSPARENT_PEN);
                dc.SetBrush(wxBrush(wxColour(recommendation.display_color)));
                const int inset = FromDIP(3);
                dc.DrawRectangle(inset, inset, size.x - 2 * inset, size.y - 2 * inset);
            });
            item->Bind(wxEVT_LEFT_UP, [this, recommendation](wxMouseEvent&) {
                on_double_wall_recommendation_clicked(recommendation.outer_filament,
                    recommendation.inner_components, recommendation.inner_ratios);
            });
            const auto name = [this](unsigned int id) {
                return id >= 1 && id <= m_physical_names.size()
                    ? from_u8(m_physical_names[id - 1]) : wxString::Format("%u", id);
            };
            wxString tooltip = _L("Outer Wall") + ": " + name(recommendation.outer_filament) + "\n" +
                _L("Inner Wall") + ": ";
            for (size_t i = 0; i < recommendation.inner_components.size(); ++i) {
                if (i != 0) tooltip += " + ";
                tooltip += name(recommendation.inner_components[i]) +
                    wxString::Format(" %d%%", recommendation.inner_ratios[i]);
            }
            item->SetToolTip(tooltip);
            m_recommendation_grid->Add(item, 0, wxRIGHT | wxBOTTOM, FromDIP(RECOMMENDATION_GAP));
            ++count;
        }
        if (recommendations.empty()) {
            auto* empty = new wxStaticText(m_recommendation_scroll, wxID_ANY,
                _L("No compatible filament combinations are available."));
            empty->SetFont(::Label::Body_12);
            empty->SetForegroundColour(wxColour("#909090"));
            empty->Wrap(FromDIP(320));
            m_recommendation_grid->Add(empty, 0, wxBOTTOM, FromDIP(6));
        }
    } else if (num_components() >= 3) {
        // Three-color: C(g,3) x 3 variants per same-type group
        for (auto& [type, indices] : type_groups) {
            if (count >= MAX_RECOMMENDATIONS) break;
            size_t g = indices.size();
            for (size_t ai = 0; ai < g && count < MAX_RECOMMENDATIONS; ++ai) {
                for (size_t bi = ai + 1; bi < g && count < MAX_RECOMMENDATIONS; ++bi) {
                    for (size_t ci = bi + 1; ci < g && count < MAX_RECOMMENDATIONS; ++ci) {
                        size_t idx[3] = {indices[ai], indices[bi], indices[ci]};
                        // 3 variants: each filament takes the 50% role in turn
                        for (int dominant = 0; dominant < 3 && count < MAX_RECOMMENDATIONS; ++dominant) {
                            size_t i0 = idx[(dominant + 1) % 3]; // 25%
                            size_t i1 = idx[(dominant + 2) % 3]; // 25%
                            size_t i2 = idx[dominant];           // 50%

                            wxColour ca = prediction_filament_color(unsigned(i0 + 1), m_physical_colors, m_physical_names);
                            wxColour cb = prediction_filament_color(unsigned(i1 + 1), m_physical_colors, m_physical_names);
                            wxColour cc = prediction_filament_color(unsigned(i2 + 1), m_physical_colors, m_physical_names);
                            wxColour mixed = blend_n_colors({ca, cb, cc}, {0.25, 0.25, 0.50});

                            auto* item = new wxPanel(m_recommendation_scroll, wxID_ANY,
                                                     wxDefaultPosition, wxSize(FromDIP(16), FromDIP(16)));
                            item->SetBackgroundColour(mixed);
                            item->SetCursor(wxCursor(wxCURSOR_HAND));

                            unsigned int ca_1 = (unsigned int)(i0 + 1);
                            unsigned int cb_1 = (unsigned int)(i1 + 1);
                            unsigned int cc_1 = (unsigned int)(i2 + 1);
                            item->Bind(wxEVT_LEFT_UP, [this, ca_1, cb_1, cc_1](wxMouseEvent&) {
                                on_recommendation_clicked_triple(ca_1, cb_1, cc_1);
                            });
                            item->SetToolTip(wxString::Format(wxT("%s + %s + %s"),
                                from_u8(m_physical_names[i0]),
                                from_u8(m_physical_names[i1]),
                                from_u8(m_physical_names[i2])));

                            m_recommendation_grid->Add(item, 0, wxRIGHT | wxBOTTOM, FromDIP(RECOMMENDATION_GAP));
                            ++count;
                        }
                    }
                }
            }
        }
    } else {
        // Two-color: C(g,2) per same-type group
        for (auto& [type, indices] : type_groups) {
            if (count >= MAX_RECOMMENDATIONS) break;
            size_t g = indices.size();
            for (size_t ai = 0; ai < g && count < MAX_RECOMMENDATIONS; ++ai) {
                for (size_t bi = ai + 1; bi < g && count < MAX_RECOMMENDATIONS; ++bi) {
                    size_t i = indices[ai];
                    size_t j = indices[bi];

                    wxColour ca = prediction_filament_color(unsigned(i + 1), m_physical_colors, m_physical_names);
                    wxColour cb = prediction_filament_color(unsigned(j + 1), m_physical_colors, m_physical_names);
                    wxColour mixed = blend_colors(ca, cb, 0.5);

                    auto* item = new wxPanel(m_recommendation_scroll, wxID_ANY,
                                             wxDefaultPosition, wxSize(FromDIP(16), FromDIP(16)));
                    item->SetBackgroundColour(mixed);
                    item->SetCursor(wxCursor(wxCURSOR_HAND));

                    unsigned int comp_a = (unsigned int)(i + 1);
                    unsigned int comp_b = (unsigned int)(j + 1);
                    item->Bind(wxEVT_LEFT_UP, [this, comp_a, comp_b](wxMouseEvent&) {
                        on_recommendation_clicked(comp_a, comp_b);
                    });
                    item->SetToolTip(wxString::Format(wxT("%s + %s"),
                        from_u8(m_physical_names[i]),
                        from_u8(m_physical_names[j])));

                    m_recommendation_grid->Add(item, 0, wxRIGHT | wxBOTTOM, FromDIP(RECOMMENDATION_GAP));
                    ++count;
                }
            }
        }
    }

    layout_recommendations();
    m_recommendation_scroll->Thaw();
}

wxBoxSizer* MixedFilamentDialog::create_button_panel(wxWindow* parent)
{
    auto* sizer = new wxBoxSizer(wxHORIZONTAL);

    m_btn_cancel = new Button(parent, _L("Cancel"));
    m_btn_cancel->SetName("mixed_filament.cancel");
    DialogStyle::StyleAction(*m_btn_cancel);
    m_btn_cancel->SetMinSize(FromDIP(DialogStyle::action_size_dip()));
    m_btn_cancel->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        commit_ratio_editor(false); EndModal(wxID_CANCEL);
    });

    m_btn_ok = new Button(parent, _L("OK"));
    m_btn_ok->SetName("mixed_filament.confirm");
    DialogStyle::StyleAction(*m_btn_ok, true);
    m_btn_ok->SetMinSize(FromDIP(DialogStyle::action_size_dip()));
    m_btn_ok->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        commit_ratio_editor(true);
        update_ok_button_state();
        if (!m_btn_ok->IsEnabled())
            return;
        // Inner walls built inside the dialog only reach the filament manager
        // now, so cancelling the dialog leaves the project untouched.
        if (!commit_pending_inner_mixes())
            return;
        EndModal(wxID_OK);
    });

    sizer->Add(m_btn_cancel, 0, wxRIGHT, FromDIP(8));
    sizer->Add(m_btn_ok, 0);

    return sizer;
}

void MixedFilamentDialog::rebuild_all_combos()
{
    m_combo_to_physical.resize(m_combo_filaments.size());

    for (size_t i = 0; i < m_combo_filaments.size(); ++i) {
        std::set<unsigned int> others_selected;
        std::set<std::string>  others_types;
        std::vector<unsigned int> others;
        others.reserve(m_result.components.size());
        for (size_t k = 0; k < m_result.components.size(); ++k) {
            if (k == i) continue;
            unsigned int phys = m_result.components[k];
            others_selected.insert(phys);
            others.push_back(phys);
            if (phys >= 1 && phys <= m_physical_types.size())
                others_types.insert(m_physical_types[phys - 1]);
        }

        // The rows of a mix must either all pick different filaments or all
        // repeat the very same filament (single-component mix, which lets a
        // physical filament carry an inner-wall override). Zero entries are
        // "not chosen yet" and do not take part in the duplicate checks.
        unsigned int repeated = 0;
        bool all_nonzero_equal = true;
        bool all_distinct = true;
        std::set<unsigned int> nonzero_seen;
        for (unsigned int phys : others) {
            if (phys == 0) continue;
            if (repeated == 0)
                repeated = phys;
            else if (phys != repeated)
                all_nonzero_equal = false;
            if (!nonzero_seen.insert(phys).second)
                all_distinct = false;
        }
        const bool others_all_same = all_nonzero_equal && repeated != 0;

        auto* combo = m_combo_filaments[i];
        combo->Clear();
        m_combo_to_physical[i].clear();

        int restore_sel = -1;
        unsigned int cur_phys = (i < m_result.components.size()) ? m_result.components[i] : 0;

        if (cur_phys == 0) {
            const int idx = combo->Append(_L("-- Select --"));
            combo->SetItemTooltip(idx, _L("-- Select --"));
            m_combo_to_physical[i].push_back(0);
            restore_sel = 0;
        }

        for (size_t j = 0; j < m_physical_names.size(); ++j) {
            unsigned int phys_1based = (unsigned int)(j + 1);

            if (others_selected.count(phys_1based)) {
                // Re-picking a filament that another row already uses is only
                // valid when every other row repeats that very filament, so
                // the mix collapses into one physical filament (used to give
                // a physical filament an inner-wall color override).
                if (!others_all_same)
                    continue;
            } else if (!all_distinct) {
                // Another row already repeats a filament, so this row has to
                // repeat it as well; anything else would create an invalid
                // partial duplicate such as {1, 1, 2}.
                continue;
            }

            int style = 0;
            if (!others_types.empty() && !m_physical_types.empty()) {
                std::string this_type = (j < m_physical_types.size()) ? m_physical_types[j] : "PLA";
                // if (others_types.find(this_type) == others_types.end())
                //     style = DD_ITEM_STYLE_DIMMED;
            }

            wxString display_name = from_u8(m_physical_names[j]);
            int idx = combo->Append(display_name, make_swatch_bitmap(j)/*, style*/);
            combo->SetItemTooltip(idx, display_name);
            m_combo_to_physical[i].push_back(phys_1based);

            if (phys_1based == cur_phys)
                restore_sel = idx;
        }

        if (restore_sel >= 0)
            combo->SetSelection(restore_sel);
        else if (combo->GetCount() > 0)
            combo->SetSelection(0);

        const int selected = combo->GetSelection();
        if (selected >= 0) {
            wxString tooltip = combo->GetItemTooltip(selected);
            if (tooltip.IsEmpty())
                tooltip = combo->GetString(selected);
            combo->SetToolTip(tooltip);
            combo->GetDropDown().SetToolTip(tooltip);
        }
    }
}

// ---- Event Handlers ----

void MixedFilamentDialog::on_filament_changed()
{
    for (size_t i = 0; i < m_combo_filaments.size() && i < m_result.components.size(); ++i) {
        int sel = m_combo_filaments[i]->GetSelection();
        if (sel >= 0 && i < m_combo_to_physical.size() && sel < (int)m_combo_to_physical[i].size())
            m_result.components[i] = m_combo_to_physical[i][sel];
    }

    rebuild_all_combos();
    refresh_inner_wall_selection();
    update_gradient_direction_items();
    // Curve editor's two colors are tied to component_a / component_b, so a
    // filament change must repaint them.
    refresh_curve_editor_colors();
    update_preview();
    update_ok_button_state();
}

void MixedFilamentDialog::on_ratio_changed(int new_ratio_a)
{
    if (m_result.ratios.size() < 2) return;
    m_result.ratios[0] = new_ratio_a;
    m_result.ratios[1] = 100 - new_ratio_a;

    if (m_label_ratio_a)
        m_label_ratio_a->SetLabel(wxString::Format(wxT("%d%%"), m_result.ratios[0]));
    if (m_label_ratio_b)
        m_label_ratio_b->SetLabel(wxString::Format(wxT("%d%%"), m_result.ratios[1]));

    update_preview();
}

void MixedFilamentDialog::on_gradient_toggled()
{
    commit_ratio_editor(true);
    bool checked = m_chk_gradient->GetValue();
    if (m_double_wall_enabled) {
        m_chk_gradient->SetValue(false);
        m_result.gradient_enabled = false;
        return;
    }

    if (checked) {
        auto& print_config = wxGetApp().preset_bundle->prints.get_edited_preset().config;
        if (!print_config.opt_bool("enable_mixed_color_sublayer")) {
            MessageDialog dlg(this,
                _L("Gradient effect requires 'Mixed color sublayer' to be enabled. Enable it now?"),
                _L("Mixed Color Sublayer"),
                wxYES_NO | wxICON_QUESTION);
            Plater* plater = wxGetApp().plater();
            if (plater != nullptr &&
                !plater->try_begin_zaa_ui_normalization(
                    "enable_mixed_color_sublayer", ZaaUiChangeScope::Global, nullptr)) {
                m_chk_gradient->SetValue(false);
                return;
            }
            int answer = wxID_NO;
            {
                ScopeGuard reset_normalization_guard([plater] {
                    if (plater != nullptr)
                        plater->end_zaa_ui_normalization();
                });
                answer = dlg.ShowModal();
            }
            if (answer == wxID_YES) {
                DynamicPrintConfig new_conf;
                new_conf.set_key_value("enable_mixed_color_sublayer", new ConfigOptionBool(true));
                if (plater != nullptr) {
                    const ZaaUiNormalizationRequest request {
                        "enable_mixed_color_sublayer", ZaaUiChangeScope::Global, true
                    };
                    plater->apply_zaa_ui_normalization(request, {}, &new_conf, false);
                }
                if (!new_conf.opt_bool("enable_mixed_color_sublayer")) {
                    m_chk_gradient->SetValue(false);
                    return;
                }
                wxGetApp().get_tab(Preset::TYPE_PRINT)->load_config(new_conf);
            } else {
                m_chk_gradient->SetValue(false);
                return;
            }
        }
    }

    m_result.gradient_enabled = m_chk_gradient->GetValue();

    if (m_ratio_sizer)
        m_ratio_sizer->ShowItems(!m_result.gradient_enabled);
    if (m_combo_gradient_dir)
        m_combo_gradient_dir->Show(m_result.gradient_enabled);
    if (m_curve_sizer)
        m_curve_sizer->ShowItems(m_result.gradient_enabled);
    if (m_per_part_gradient_sizer)
        m_per_part_gradient_sizer->ShowItems(m_result.gradient_enabled);

    // The curve editor is the persistent store; sync it back when toggling
    // on so the result always reflects the editor's last edit. When the user
    // has not customised a curve yet, mirror the current gradient_direction
    // into the editor so the very first time the gradient becomes visible the
    // linear fallback matches the direction shown in the combo (previously the
    // editor stayed at its constructor default of (0.10, 0.90) and could read
    // as B→A while the combo defaulted to A→B, i.e. reversed).
    if (m_result.gradient_enabled && m_curve_editor) {
        if (m_result.gradient_curve.empty()) {
            m_curve_editor->reset_to_linear(
                (m_result.gradient_direction == 0) ? 0.9 : 0.1,
                (m_result.gradient_direction == 0) ? 0.1 : 0.9);
        } else {
            m_curve_editor->set_points(m_result.gradient_curve);
        }
        refresh_curve_editor_colors();
    }

    apply_dialog_size();
    Refresh();
    update_preview();
}

void MixedFilamentDialog::on_gradient_direction_changed()
{
    if (m_combo_gradient_dir)
        m_result.gradient_direction = m_combo_gradient_dir->GetSelection();

    // Mirror the existing curve around y=0.5 (via the editor's reverse()) so any
    // user-customized shape (added anchors, bent segments) survives a direction
    // toggle. The X axis is the spatial Z-progress, so it must stay fixed; only
    // the y (component_a ratio) flips because switching "which component is A"
    // inverts the meaning of the y axis. For the default two-point linear curve
    // (0.9->0.1 <-> 0.1->0.9) reverse() yields the same result as a fresh reset.
    // When the editor is empty (no curve at all), fall back to reset_to_linear
    // so the visual matches what the slicer will do.
    if (m_curve_editor) {
        if (m_result.gradient_curve.empty()) {
            m_curve_editor->reset_to_linear(
                (m_result.gradient_direction == 0) ? 0.9 : 0.1,
                (m_result.gradient_direction == 0) ? 0.1 : 0.9);
            m_result.gradient_curve = m_curve_editor->get_points();
        } else {
            m_curve_editor->reverse();
            m_result.gradient_curve = m_curve_editor->get_points();
        }
    }
    update_preview();
}

void MixedFilamentDialog::on_add_material()
{
    if (m_double_wall_enabled)
        return;
    commit_ratio_editor(true);
    // A single-component mix (every row repeats the same filament) would
    // turn into an unsupported partial duplicate such as {1, 1, 2} if a new
    // row were simply appended. Collapse it back to one row first so the new
    // row starts a regular multi-filament mix instead.
    auto rows_all_same = [this]() {
        if (m_result.components.size() < 2 || m_result.components.front() == 0)
            return false;
        const unsigned int first = m_result.components.front();
        return std::all_of(m_result.components.begin(), m_result.components.end(),
                           [first](unsigned int c) { return c == first; });
    };
    while (rows_all_same())
        on_remove_material();

    size_t n = num_components();
    if (n >= (size_t)MAX_COMPONENTS) return;

    unsigned int new_comp = 0;
    for (size_t j = 0; j < m_physical_names.size(); ++j) {
        unsigned int candidate = (unsigned int)(j + 1);
        bool used = false;
        for (auto c : m_result.components)
            if (c == candidate) { used = true; break; }
        if (!used) { new_comp = candidate; break; }
    }
    if (new_comp == 0) return;
    m_result.components.push_back(new_comp);

    int each = 100 / (int)(n + 1);
    m_result.ratios.clear();
    int assigned = 0;
    for (size_t i = 0; i < n; ++i) {
        m_result.ratios.push_back(each);
        assigned += each;
    }
    m_result.ratios.push_back(100 - assigned);

    // The ratio labels must follow the recomputed split (the collapse above
    // may have left them showing the single-component "100% / 0%").
    if (m_label_ratio_a && !m_result.ratios.empty())
        m_label_ratio_a->SetLabel(wxString::Format(wxT("%d%%"), m_result.ratios[0]));
    if (m_label_ratio_b && m_result.ratios.size() > 1)
        m_label_ratio_b->SetLabel(wxString::Format(wxT("%d%%"), m_result.ratios[1]));

    if (m_result.ratios.size() >= 3) {
        int sum = 0;
        for (int r : m_result.ratios) sum += r;
        if (sum > 0) {
            m_tri_wx = (double)m_result.ratios[0] / sum;
            m_tri_wy = (double)m_result.ratios[1] / sum;
            m_tri_wz = (double)m_result.ratios[2] / sum;
        }
    }

    auto* row = new wxBoxSizer(wxHORIZONTAL);
    wxString lbl_text = wxString::Format(_L("Filament %d"), (int)(n + 1));
    auto* lbl = new wxStaticText(m_upper_panel, wxID_ANY, lbl_text);
    lbl->SetFont(::Label::Body_12);
    row->Add(lbl, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));

    auto* combo = new ComboBox(m_upper_panel, wxID_ANY, wxEmptyString, wxDefaultPosition,
                               wxSize(FromDIP(166), FromDIP(24)), 0, nullptr, wxCB_READONLY);
    combo->GetDropDown().SetMaxVisibleItems(mixed_filament_max_visible_items(this));
    combo->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent&) { on_filament_changed(); });
    row->Add(combo, 1, wxALIGN_CENTER_VERTICAL);

    m_combo_filaments.push_back(combo);
    m_combo_to_physical.push_back({});
    m_material_rows_sizer->Add(row, 0, wxEXPAND | wxTOP, FromDIP(9));

    rebuild_all_combos();
    update_gradient_direction_items();
    refresh_curve_editor_colors();
    update_component_count_ui();
    update_preview();
    update_ok_button_state();
    rebuild_recommendation_items();

    Layout();
    Refresh();
}

void MixedFilamentDialog::on_remove_material()
{
    if (m_double_wall_enabled)
        return;
    commit_ratio_editor(true);
    if (num_components() <= 1)
        return;

    m_result.components.pop_back();
    if (num_components() == 1) {
        m_result.ratios = {100};
        m_result.gradient_enabled = false;
        m_result.gradient_curve = {};
        m_result.per_part_gradient = false;
    } else {
        m_result.ratios = {50, 50};
        m_tri_wx = 0.5;
        m_tri_wy = 0.5;
        m_tri_wz = 0.0;
    }

    if (m_label_ratio_a) m_label_ratio_a->SetLabel(num_components() == 1 ? wxT("100%") : wxT("50%"));
    if (m_label_ratio_b) m_label_ratio_b->SetLabel(num_components() == 1 ? wxT("0%") : wxT("50%"));

    if (m_material_rows_sizer && m_material_rows_sizer->GetItemCount() > num_components()) {
        auto* sizer_item = m_material_rows_sizer->GetItem(m_material_rows_sizer->GetItemCount() - 1);
        if (sizer_item && sizer_item->GetSizer())
            sizer_item->GetSizer()->Clear(true);
        m_material_rows_sizer->Remove(m_material_rows_sizer->GetItemCount() - 1);
    }

    if (m_combo_filaments.size() > num_components())
        m_combo_filaments.pop_back();
    if (m_combo_to_physical.size() > num_components())
        m_combo_to_physical.pop_back();

    rebuild_all_combos();
    update_gradient_direction_items();
    refresh_curve_editor_colors();
    update_component_count_ui();
    update_preview();
    update_ok_button_state();
    rebuild_recommendation_items();
    Layout();
    Refresh();
}

bool MixedFilamentDialog::inner_mix_matches(unsigned int filament_id,
                                           const std::vector<unsigned int>& components,
                                           const std::vector<int>& ratios) const
{
    if (filament_id >= kPendingInnerMixIdBase) {
        const size_t index = size_t(filament_id - kPendingInnerMixIdBase);
        if (index >= m_pending_inner_mixes.size())
            return false;
        const PendingInnerMix& pending = m_pending_inner_mixes[index];
        return same_mixed_recipe(pending.components, pending.ratios, components, ratios);
    }
    // An edited saved mixture is represented by its pending ID in the selector.
    // Do not match its stale source recipe and select an ID the dropdown hides.
    if (std::any_of(m_pending_inner_mixes.begin(), m_pending_inner_mixes.end(),
                    [filament_id](const PendingInnerMix& pending) { return pending.source_id == filament_id; }))
        return false;
    MixedFilamentResult existing;
    return filament_id > m_physical_colors.size() && m_inner_mix_loader &&
        m_inner_mix_loader(filament_id, existing) &&
        same_mixed_recipe(existing.components, existing.ratios, components, ratios);
}

void MixedFilamentDialog::on_double_wall_recommendation_clicked(
    unsigned int outer_filament, const std::vector<unsigned int>& inner_components,
    const std::vector<int>& inner_ratios)
{
    if (!m_double_wall_enabled || m_inner_wall_count != 1 || !m_inner_mix_builder ||
        outer_filament == 0 || outer_filament > m_physical_colors.size() ||
        inner_components.size() < 2 || inner_components.size() != inner_ratios.size())
        return;
    int total_ratio = 0;
    for (size_t i = 0; i < inner_components.size(); ++i) {
        if (inner_components[i] == 0 || inner_components[i] > m_physical_colors.size() || inner_ratios[i] <= 0)
            return;
        total_ratio += inner_ratios[i];
    }
    if (total_ratio != 100)
        return;
    const std::string inner_color = blend_mix_hex(inner_components, inner_ratios, m_physical_colors, m_physical_names);
    if (inner_color.empty() || same_hex_color_value(inner_color, m_physical_colors[outer_filament - 1]))
        return;

    commit_ratio_editor(true);
    ComboBox::DismissActiveDropDown();
    // Prefer the current recipe, then another matching draft or saved mixture.
    // Selecting the same recommendation repeatedly must not allocate new rows.
    unsigned int inner_id = m_result.inner_wall_filaments.empty() ? 0 : m_result.inner_wall_filaments.front();
    if (!inner_mix_matches(inner_id, inner_components, inner_ratios)) {
        inner_id = 0;
        for (size_t i = 0; i < m_pending_inner_mixes.size() && inner_id == 0; ++i) {
            const unsigned int id = kPendingInnerMixIdBase + unsigned(i);
            if (inner_mix_matches(id, inner_components, inner_ratios))
                inner_id = id;
        }
        for (unsigned int id : m_mixed_virtual_ids) {
            if (inner_id != 0) break;
            if (id != m_exclude_mixed_id && inner_mix_matches(id, inner_components, inner_ratios))
                inner_id = id;
        }
    }
    if (inner_id == 0) {
        PendingInnerMix pending;
        pending.components = inner_components;
        pending.ratios = inner_ratios;
        pending.color = inner_color;
        for (size_t i = 0; i < inner_components.size(); ++i) {
            if (i != 0) pending.label += " + ";
            const unsigned int id = inner_components[i];
            pending.label += id <= m_physical_names.size() ? m_physical_names[id - 1] : std::to_string(id);
            pending.label += " " + std::to_string(inner_ratios[i]) + "%";
        }
        inner_id = kPendingInnerMixIdBase + unsigned(m_pending_inner_mixes.size());
        m_pending_inner_mixes.push_back(std::move(pending));
    }

    m_result.components = {outer_filament};
    m_result.ratios = {100};
    m_result.inner_wall_filaments = {inner_id};
    m_result.gradient_enabled = false;
    m_result.per_part_gradient = false;
    rebuild_all_combos();
    refresh_inner_wall_selection();
    update_preview();
    update_ok_button_state();
    Layout();
    Refresh();
}

void MixedFilamentDialog::on_recommendation_clicked(unsigned int comp_a, unsigned int comp_b)
{
    if (m_double_wall_enabled)
        return;
    commit_ratio_editor(true);
    while (m_combo_filaments.size() < 2) {
        const size_t idx = m_combo_filaments.size();
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        wxString lbl_text = wxString::Format(_L("Filament %d"), int(idx + 1));
        auto* lbl = new wxStaticText(m_upper_panel, wxID_ANY, lbl_text);
        lbl->SetFont(::Label::Body_12);
        row->Add(lbl, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));

        auto* combo = new ComboBox(m_upper_panel, wxID_ANY, wxEmptyString, wxDefaultPosition,
                                   wxSize(FromDIP(166), FromDIP(24)), 0, nullptr, wxCB_READONLY);
        combo->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent&) { on_filament_changed(); });
        row->Add(combo, 1, wxALIGN_CENTER_VERTICAL);

        m_combo_filaments.push_back(combo);
        m_combo_to_physical.push_back({});
        m_material_rows_sizer->Add(row, 0, wxEXPAND | wxTOP, FromDIP(9));
    }

    while (m_material_rows_sizer->GetItemCount() > 2) {
        auto* sizer_item = m_material_rows_sizer->GetItem(m_material_rows_sizer->GetItemCount() - 1);
        if (sizer_item && sizer_item->GetSizer())
            sizer_item->GetSizer()->Clear(true);
        m_material_rows_sizer->Remove(m_material_rows_sizer->GetItemCount() - 1);
    }

    while (m_combo_filaments.size() > 2)
        m_combo_filaments.pop_back();
    while (m_combo_to_physical.size() > 2)
        m_combo_to_physical.pop_back();

    m_result.components = {comp_a, comp_b};
    m_result.ratios = {50, 50};

    if (m_label_ratio_a) m_label_ratio_a->SetLabel(wxT("50%"));
    if (m_label_ratio_b) m_label_ratio_b->SetLabel(wxT("50%"));

    rebuild_all_combos();
    update_gradient_direction_items();
    refresh_curve_editor_colors();
    rebuild_recommendation_items();
    update_component_count_ui();
    update_preview();
    update_ok_button_state();
    Layout();
    Refresh();
}

void MixedFilamentDialog::on_recommendation_clicked_triple(unsigned int a, unsigned int b, unsigned int c)
{
    if (m_double_wall_enabled)
        return;
    commit_ratio_editor(true);
    // Ensure we have exactly 3 combo rows
    if (num_components() < 3) {
        // Need to add a 3rd combo row
        while (m_combo_filaments.size() < 3) {
            size_t idx = m_combo_filaments.size();
            auto* row = new wxBoxSizer(wxHORIZONTAL);
            wxString lbl_text = wxString::Format(_L("Filament %d"), (int)(idx + 1));
            auto* lbl = new wxStaticText(m_upper_panel, wxID_ANY, lbl_text);
            lbl->SetFont(::Label::Body_12);
            row->Add(lbl, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));

            auto* combo = new ComboBox(m_upper_panel, wxID_ANY, wxEmptyString, wxDefaultPosition,
                                       wxSize(FromDIP(166), FromDIP(24)), 0, nullptr, wxCB_READONLY);
            combo->GetDropDown().SetMaxVisibleItems(mixed_filament_max_visible_items(this));
            combo->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent&) { on_filament_changed(); });
            row->Add(combo, 1, wxALIGN_CENTER_VERTICAL);

            m_combo_filaments.push_back(combo);
            m_combo_to_physical.push_back({});
            m_material_rows_sizer->Add(row, 0, wxEXPAND | wxTOP, FromDIP(9));
        }
    } else if (num_components() > 3) {
        while (m_material_rows_sizer->GetItemCount() > 3) {
            auto* sizer_item = m_material_rows_sizer->GetItem(m_material_rows_sizer->GetItemCount() - 1);
            if (sizer_item && sizer_item->GetSizer())
                sizer_item->GetSizer()->Clear(true);
            m_material_rows_sizer->Remove(m_material_rows_sizer->GetItemCount() - 1);
        }
        while (m_combo_filaments.size() > 3)
            m_combo_filaments.pop_back();
        while (m_combo_to_physical.size() > 3)
            m_combo_to_physical.pop_back();
    }

    m_result.components = {a, b, c};
    m_result.ratios = {25, 25, 50};
    m_tri_wx = 0.25;
    m_tri_wy = 0.25;
    m_tri_wz = 0.50;

    rebuild_all_combos();
    rebuild_recommendation_items();
    update_component_count_ui();
    update_preview();
    update_ok_button_state();
    Layout();
    Refresh();
}

void MixedFilamentDialog::update_preview()
{
    if (m_preview_canvas)  m_preview_canvas->Refresh();
    if (m_summary_panel)   m_summary_panel->Refresh();
    if (m_ratio_bar)       m_ratio_bar->Refresh();
    if (m_triangle_panel)  m_triangle_panel->Refresh();
    if (m_double_wall_enabled && m_recommendation_scroll)
        for (wxWindow* item : m_recommendation_scroll->GetChildren())
            item->Refresh();
}

void MixedFilamentDialog::paint_warning_panel(wxPaintEvent&)
{
    wxBufferedPaintDC dc(m_warning_panel);
    wxSize sz = m_warning_panel->GetClientSize();

    dc.SetBrush(wxBrush(StateColor::darkModeColorFor(*wxWHITE)));
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.DrawRectangle(0, 0, sz.GetWidth(), sz.GetHeight());

    dc.SetBrush(wxBrush(wxColour(255, 245, 245)));
    dc.SetPen(wxPen(wxColour("#E84C4C"), 1));
    dc.DrawRoundedRectangle(0, 0, sz.GetWidth(), sz.GetHeight(), FromDIP(4));

    int x = FromDIP(10);
    int cy = sz.GetHeight() / 2;

    int icon_r = FromDIP(7);
    dc.SetBrush(wxBrush(wxColour("#E84C4C")));
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.DrawCircle(x + icon_r, cy, icon_r);
    dc.SetFont(::Label::Body_10);
    dc.SetTextForeground(*wxWHITE);
    wxSize ex = dc.GetTextExtent(wxT("!"));
    dc.DrawText(wxT("!"), x + icon_r - ex.GetWidth() / 2, cy - ex.GetHeight() / 2);
    x += icon_r * 2 + FromDIP(6);

    if (m_warning_msg.empty()) return;

    dc.SetFont(::Label::Body_12);
    dc.SetTextForeground(wxColour("#E84C4C"));
    wxString msg = m_warning_msg;
    int avail_w = sz.GetWidth() - x - FromDIP(10);
    wxSize ts = dc.GetTextExtent(msg);
    if (ts.GetWidth() <= avail_w) {
        dc.DrawText(msg, x, cy - ts.GetHeight() / 2);
    } else {
        wxArrayString lines;
        wxString cur_line;
        wxArrayString words;
        wxStringTokenizer tkz(msg, wxT(" "), wxTOKEN_RET_EMPTY_ALL);
        while (tkz.HasMoreTokens()) words.Add(tkz.GetNextToken());
        if (words.empty()) words.Add(msg);
        for (size_t w = 0; w < words.size(); ++w) {
            wxString test = cur_line.empty() ? words[w] : cur_line + wxT(" ") + words[w];
            if (dc.GetTextExtent(test).GetWidth() > avail_w && !cur_line.empty()) {
                lines.Add(cur_line);
                cur_line = words[w];
            } else {
                cur_line = test;
            }
        }
        if (!cur_line.empty()) lines.Add(cur_line);
        if (lines.empty()) lines.Add(msg);
        int line_h = dc.GetTextExtent(wxT("Mg")).GetHeight();
        int total_h = (int)lines.size() * line_h;
        int y0 = (sz.GetHeight() - total_h) / 2;
        for (size_t l = 0; l < lines.size(); ++l)
            dc.DrawText(lines[l], x, y0 + (int)l * line_h);
    }
}

void MixedFilamentDialog::update_ok_button_state()
{
    if (!m_btn_ok) return;

    bool has_type_mismatch = false;
    if (!m_physical_types.empty() && m_result.components.size() >= 2) {
        std::map<std::string, std::vector<unsigned int>> type_groups;
        for (size_t i = 0; i < m_result.components.size(); ++i) {
            unsigned int phys = m_result.components[i];
            if (phys < 1 || phys > m_physical_types.size()) continue;
            type_groups[m_physical_types[phys - 1]].push_back(phys);
        }
        has_type_mismatch = type_groups.size() > 1;
        if (has_type_mismatch) {
            wxString parts;
            for (auto it = type_groups.begin(); it != type_groups.end(); ++it) {
                if (!parts.empty())
                    parts += _L(" and ");
                wxString slots;
                for (size_t j = 0; j < it->second.size(); ++j) {
                    if (!slots.empty()) slots += ", ";
                    slots += std::to_string(it->second[j]);
                }
                parts += wxString::Format(_L("Slot %s (%s)"), slots, wxString::FromUTF8(it->first));
            }
            m_warning_msg = parts + " " + _L("cannot be mixed. Please select the same filament type.");
        }
    }

    bool has_unselected = false;
    for (unsigned int c : m_result.components) {
        if (c == 0) { has_unselected = true; break; }
    }

    // The builder only assembles the colour of one inner wall: a single filament,
    // or the same filament repeated, would just duplicate the outer wall.
    const bool inner_mix_incomplete = m_inner_wall_mix_mode &&
        (m_result.components.size() < 2 || outer_wall_is_single_filament());

    // A solid outer wall requires an inner-wall colour that differs from it,
    // otherwise the two-wall row degenerates into the outer colour itself.
    bool inner_wall_missing = m_double_wall_enabled &&
        std::none_of(m_result.inner_wall_filaments.begin(), m_result.inner_wall_filaments.end(),
                     [](unsigned int id) { return id != 0; });
    bool inner_wall_same_as_outer = false;
    // Set when the row still points at a filament that is no longer offered:
    // confirming it would write a dangling reference back into the recipe.
    bool inner_wall_unavailable = false;
    if (m_double_wall_enabled) {
        for (size_t wall_idx = 0; wall_idx < m_result.inner_wall_filaments.size(); ++wall_idx) {
            const unsigned int id = m_result.inner_wall_filaments[wall_idx];
            if (id != 0 && (wall_idx >= m_inner_wall_item_ids.size() ||
                std::find(m_inner_wall_item_ids[wall_idx].begin(), m_inner_wall_item_ids[wall_idx].end(), id) ==
                    m_inner_wall_item_ids[wall_idx].end())) {
                inner_wall_unavailable = true;
                break;
            }
        }
    }
    if (!has_unselected && inner_wall_requires_distinct_color()) {
        const unsigned int outer_id = m_result.components.front();
        const std::string outer_hex = (outer_id >= 1 && outer_id <= m_physical_colors.size())
            ? m_physical_colors[outer_id - 1] : std::string();
        for (size_t wall_idx = 0; wall_idx < m_inner_wall_count; ++wall_idx) {
            if (wall_idx >= m_inner_wall_item_ids.size() || m_inner_wall_item_ids[wall_idx].empty()) {
                inner_wall_missing = true;
                break;
            }
            const unsigned int inner_id = wall_idx < m_result.inner_wall_filaments.size()
                ? m_result.inner_wall_filaments[wall_idx] : 0;
            if (inner_id != 0 &&
                std::find(m_inner_wall_item_ids[wall_idx].begin(), m_inner_wall_item_ids[wall_idx].end(),
                          inner_id) == m_inner_wall_item_ids[wall_idx].end()) {
                inner_wall_unavailable = true;
                break;
            }
            std::string inner_hex;
            if (inner_id >= 1 && inner_id <= m_physical_colors.size()) {
                inner_hex = m_physical_colors[inner_id - 1];
            } else {
                inner_hex = pending_inner_mix_color(inner_id);
                if (inner_hex.empty()) {
                    for (size_t mi = 0; mi < m_mixed_virtual_ids.size() && mi < m_mixed_colors.size(); ++mi) {
                        if (m_mixed_virtual_ids[mi] == inner_id) {
                            inner_hex = m_mixed_colors[mi];
                            break;
                        }
                    }
                }
            }
            // The row may already carry an inner wall that does not differ from
            // the outer one (an older two-wall import produced such pairs). It
            // is kept verbatim so the row stays editable: only a newly chosen
            // inner wall has to differ.
            const bool stored_unchanged = wall_idx < m_stored_inner_walls.size() &&
                                          m_stored_inner_walls[wall_idx] == inner_id &&
                                          inner_id != 0;
            if (!stored_unchanged && inner_mix_ordinal(inner_id) == 0 &&
                (inner_id == 0 || inner_id == outer_id ||
                 same_hex_color_value(inner_hex, outer_hex))) {
                inner_wall_same_as_outer = true;
                break;
            }
        }
    }

    if (has_unselected && m_double_wall_enabled)
        m_warning_msg = _L("Select the outer and inner wall filaments, or choose a recommendation.");
    else if (has_unselected)
        m_warning_msg = _L("A referenced physical filament was removed. Please select a filament for every component.");
    else if (inner_mix_incomplete)
        m_warning_msg = _L("Select at least two different filaments to build an inner wall color.");
    else if (inner_wall_missing)
        m_warning_msg = _L("Select a filament for at least one inner wall.");
    else if (inner_wall_unavailable)
        m_warning_msg = _L("The selected inner wall filament is no longer available. Select another one.");
    else if (inner_wall_same_as_outer)
        m_warning_msg = _L("Select an inner wall color that differs from the outer wall.");
    else if (!has_type_mismatch)
        m_warning_msg.clear();

    const bool can_confirm = !has_type_mismatch && !has_unselected && !inner_mix_incomplete &&
                             !inner_wall_missing && !inner_wall_unavailable && !inner_wall_same_as_outer;
    m_btn_ok->Enable(can_confirm);
    if (can_confirm) {
        m_btn_ok->SetToolTip(wxEmptyString);
    } else {
        if (has_unselected)
            m_btn_ok->SetToolTip(_L("Please select a filament for all components"));
        else if (has_type_mismatch)
            m_btn_ok->SetToolTip(_L("Cannot mix different filament types"));
        else if (inner_mix_incomplete)
            m_btn_ok->SetToolTip(_L("Select at least two different filaments"));
        else if (inner_wall_missing)
            m_btn_ok->SetToolTip(_L("Select a filament for at least one inner wall."));
        else if (inner_wall_unavailable)
            m_btn_ok->SetToolTip(_L("Select another filament for the inner wall"));
        else
            m_btn_ok->SetToolTip(_L("The inner wall color must differ from the outer wall"));
    }

    if (m_warning_panel) {
        const bool warning_shown = m_warning_panel->IsShown();
        m_warning_panel->Show(!can_confirm);
        m_warning_panel->Refresh();
        Layout();
        if (warning_shown != m_warning_panel->IsShown())
            apply_dialog_size();
    }
}

void MixedFilamentDialog::update_gradient_direction_items()
{
    if (!m_combo_gradient_dir) return;

    int prev_sel = m_combo_gradient_dir->GetSelection();
    m_combo_gradient_dir->Clear();

    if (num_components() < 2) return;

    auto make_direction_bitmap = [this](size_t idx_from, size_t idx_to) -> wxBitmap {
        int swatch_sz = FromDIP(16);
        int arrow_w   = FromDIP(16);
        int gap       = FromDIP(4);
        int bmp_w = swatch_sz + gap + arrow_w + gap + swatch_sz;
        int bmp_h = swatch_sz;

        wxColour dir_text = StateColor::darkModeColorFor(wxColour("#262E30"));

        return make_alpha_bitmap(bmp_w, bmp_h, [&](wxDC& dc) {
            wxFont number_font = ::Label::Body_13;
            number_font.SetPixelSize(wxSize(0, std::max(1, swatch_sz * 9 / 10)));
            dc.SetFont(number_font);

            auto draw_swatch = [&](int x, size_t idx) {
                wxColour col("#D9D9D9");
                if (idx < m_physical_colors.size())
                    col = wxColour(m_physical_colors[idx]);
                dc.SetBrush(wxBrush(col));
                dc.SetPen(*wxTRANSPARENT_PEN);
                dc.DrawRoundedRectangle(x, 0, swatch_sz, swatch_sz, FromDIP(2));
                wxString num = wxString::Format(wxT("%zu"), idx + 1);
                wxSize txt_sz = dc.GetTextExtent(num);
                dc.SetTextForeground(col.GetLuminance() > 0.5 ? dir_text : *wxWHITE);
                dc.DrawText(num, x + (swatch_sz - txt_sz.GetWidth()) / 2,
                                 (swatch_sz - txt_sz.GetHeight()) / 2);
            };

            int x = 0;
            draw_swatch(x, idx_from);
            x += swatch_sz + gap;

            dc.SetTextForeground(dir_text);
            wxString arrow = wxT("\u2192");
            wxSize arrow_sz = dc.GetTextExtent(arrow);
            dc.DrawText(arrow, x + (arrow_w - arrow_sz.GetWidth()) / 2,
                               (bmp_h - arrow_sz.GetHeight()) / 2);
            x += arrow_w + gap;

            draw_swatch(x, idx_to);
        });
    };

    size_t idx_a = (comp(0) >= 1) ? comp(0) - 1 : 0;
    size_t idx_b = (comp(1) >= 1) ? comp(1) - 1 : 1;

    m_combo_gradient_dir->Append(wxT(" "), make_direction_bitmap(idx_a, idx_b));
    m_combo_gradient_dir->Append(wxT(" "), make_direction_bitmap(idx_b, idx_a));

    if (prev_sel >= 0 && prev_sel < (int)m_combo_gradient_dir->GetCount())
        m_combo_gradient_dir->SetSelection(prev_sel);
    else
        m_combo_gradient_dir->SetSelection(0);
}

void MixedFilamentDialog::update_component_count_ui()
{
    // Apply the explicit mode before recomputing the dialog layout.
    refresh_inner_wall_selection();

    bool is_one   = (num_components() == 1);
    bool is_two   = (num_components() == 2);
    bool is_three = (num_components() >= 3);

    // Toggle ratio slider vs triangle picker
    if (m_ratio_sizer)
        m_ratio_sizer->ShowItems(is_two && !m_result.gradient_enabled);
    if (m_triangle_sizer)
        m_triangle_sizer->ShowItems(is_three);

    // Gradient controls only apply to a two-component mixture, and the
    // inner-wall mix builder never offers one: it fixes the colour of one wall
    // instead of ramping between two colours over the model height.
    const bool gradient_allowed = is_two && !m_inner_wall_mix_mode && !m_double_wall_enabled;
    if (m_gradient_sizer) {
        // The double-wall creation view has no gradient controls.
        const bool show_gradient = gradient_allowed;
        m_chk_gradient->Show(show_gradient);
        m_chk_gradient->Enable(gradient_allowed);
        m_chk_gradient->SetValue(m_result.gradient_enabled);
        if (m_label_gradient) {
            m_label_gradient->Show(show_gradient);
            m_label_gradient->Enable(gradient_allowed);
        }
        m_combo_gradient_dir->Show(gradient_allowed && m_result.gradient_enabled);
    }
    if (!gradient_allowed) {
        m_result.gradient_enabled = false;
        if (m_chk_gradient) m_chk_gradient->SetValue(false);
        // These are two-color gradient controls and are irrelevant for a
        // single body filament as well as for 3+ color mixes.
        if (m_curve_sizer)
            m_curve_sizer->ShowItems(false);
        if (m_per_part_gradient_sizer)
            m_per_part_gradient_sizer->ShowItems(false);
    }
    if (m_curve_sizer)
        m_curve_sizer->ShowItems(gradient_allowed && m_result.gradient_enabled);
    if (m_per_part_gradient_sizer)
        m_per_part_gradient_sizer->ShowItems(gradient_allowed && m_result.gradient_enabled);
    if (m_recommendation_panel)
        m_recommendation_panel->Show(!m_double_wall_enabled || m_inner_wall_count == 1);
    if (m_recommendation_hint)
        m_recommendation_hint->Show(m_double_wall_enabled && m_inner_wall_count == 1);
    if (is_one)
        m_result.ratios = {100};

    const bool can_remove = !m_double_wall_enabled && num_components() > 2;
    if (m_btn_add_material) {
        m_btn_add_material->Show(!m_double_wall_enabled);
        // Without Delete, Add fills the entire button row.
        if (auto* buttons = m_btn_add_material->GetContainingSizer())
            buttons->GetItem(m_btn_add_material)->SetBorder(can_remove ? FromDIP(5) : 0);
        bool can_add = !m_double_wall_enabled &&
            (num_components() < (size_t)MAX_COMPONENTS && m_physical_colors.size() > num_components());
        m_btn_add_material->Enable(can_add);
        if (can_add) {
            m_btn_add_material->SetTextColor(wxColour("#262E30"));
            m_btn_add_material->SetBorderColor(wxColour("#EEEEEE"));
            m_btn_add_material->SetToolTip(wxEmptyString);
        } else {
            m_btn_add_material->SetTextColor(wxColour("#CECECE"));
            m_btn_add_material->SetBorderColor(wxColour("#EEEEEE"));
            m_btn_add_material->SetToolTip(is_three ? _L("Maximum 3 materials for mixing") : _L("Maximum number of components reached"));
        }
    }

    if (m_btn_remove_material) {
        m_btn_remove_material->Show(can_remove);
        m_btn_remove_material->Enable(can_remove);
        m_btn_remove_material->SetToolTip(can_remove ? _L("Remove the last material") : wxString());
    }

    // Use compute_dialog_size for dynamic height calculation
    apply_dialog_size();
}

} // namespace GUI
} // namespace Slic3r
