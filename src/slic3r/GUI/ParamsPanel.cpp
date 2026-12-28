///////////////////////////////////////////////////////////////////////////
// C++ code generated with wxFormBuilder (version 3.10.0-4761b0c)
// http://www.wxformbuilder.org/
//
// PLEASE DO *NOT* EDIT THIS FILE!
///////////////////////////////////////////////////////////////////////////
#include "ParamsPanel.hpp"
#include "Widgets/ControlAppearance.hpp"
#include "imgui/control_feedback.h"
#include "Widgets/StyledDialog.hpp"
#include "GUI.hpp"
#include "Widgets/StateColor.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/TextInputCtrl.hpp"
#include "Widgets/ScrolledWindow.hpp"
#include "Widgets/PopupListStyle.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/MaterialListManager.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/ModelVolume.hpp"

#include "Tab.hpp"
#include "PresetComboBoxes.hpp"
#include "format.hpp"
#include "MainFrame.hpp"
#include "GUI_App.hpp"
#include "Plater.hpp"
#include "SidebarLayout.hpp"
#include "GUI_ObjectList.hpp"
#include "GLCanvas3D.hpp"
#include "simple/MCPChatPanel.hpp"
#include "simple/bridge/SlicerBridge.hpp"

#include "libslic3r/ModelObject.hpp"
#include "libslic3r/AppConfig.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/SwitchButton.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/ParameterSwitchStyle.hpp"
#include "Widgets/ButtonPaint.hpp"
#include <wx/dcbuffer.h>
#include <wx/graphics.h>
#include <wx/image.h>
#include <algorithm>
#include <cmath>
#include <functional>
#include <wx/timer.h>
#include <wx/utils.h>
#ifdef __WXGTK3__
#include <gtk/gtk.h>
#endif
#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#include "SidebarSnapshot.hpp"
#include "Widgets/ProcessScrollFade.hpp"
#endif
#include "Widgets/DialogRaster.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/HoverBorderBox.hpp"
#include "Widgets/HoverBorderIcon.hpp"
#include "GUI_Factories.hpp"
#include "Widgets/TabCtrl.hpp"
#include "ParamsDialog.hpp"
#include <map>
#include <chrono>
#include <wx/colour.h>
#include <wx/event.h>
#include <wx/eventfilter.h>
#include <wx/popupwin.h>
#include <wx/gdicmn.h>
#include <wx/brush.h>
//#include <wx/colour.h>
#include <wx/string.h>
#include <wx/wx.h>
#include <wx/dataview.h>
#include <wx/dcgraph.h>
#include <wx/dcbuffer.h>
#include "libslic3r/common_header/common_header.h"

#include <boost/log/trivial.hpp>
#include <boost/log/core.hpp>

namespace Slic3r {
namespace GUI {


static constexpr int process_scope_track_height_dip = 24;
static constexpr int process_scroll_divisor = 16;

class ProcessHeaderSwitch final : public SwitchButton
{
public:
    explicit ProcessHeaderSwitch(wxWindow* parent, const wxString& left = wxEmptyString,
                                 const wxString& right = wxEmptyString, wxSize minimum = wxSize(104, 36))
        : SwitchButton(parent, left.empty() ? wxID_ABOUT : wxID_ANY),
          m_left(left), m_right(right), m_minimum(minimum)
    {
        SetFont(Label::Body_13);
        if (m_left.empty()) {
            SetCustomPainter([this](wxDC& dc) {
                paint_parameter_switch(dc, *this, GetValue(), false, GetParent()->GetBackgroundColour());
            });
        } else {
            SetCustomPainter([this](wxDC& dc) { paint_scope(dc); });
            // The native toggle would also respond to clicks in the glow.
            const auto hit_track = [this](wxMouseEvent& event) {
                if (segment_at(event.GetPosition()) >= 0)
                    event.Skip();
            };
            Bind(wxEVT_LEFT_DOWN, hit_track);
            Bind(wxEVT_LEFT_DCLICK, hit_track);
        }
        BindParameterControlFeedback(*this);
        if (!m_left.empty())
            Bind(wxEVT_MOTION, [this](wxMouseEvent& event) { Refresh(false); event.Skip(); });
        Rescale();
    }

    void Rescale() override
    {
        if (m_left.empty()) {
            SetMinSize(FromDIP(wxSize(wxRound(parameter_switch_width), 22)));
        } else {
            wxFont font = Label::Body_14;
#ifdef __WXMSW__
            font.SetFractionalPointSize(14.0 * 72.0 / 96.0);
            font.WXAdjustToPPI(GetDPI());
#else
            font.SetPixelSize(wxSize(0, FromDIP(14)));
#endif
            SetFont(font);
            const int text_padding = FromDIP(8);
            const int segment = std::max(FromDIP(40), std::max(GetTextExtent(m_left).x, GetTextExtent(m_right).x) + text_padding);
            const bool inset_style = m_preset_scope != PresetScope::None;
            m_scope_track_width = std::max(FromDIP(m_minimum.x), 2 * segment + FromDIP(inset_style ? 8 : 4));
            // Only the paint surface grows. The track and its hit targets stay centred.
            const int shadow_inset = FromDIP(m_shadow_inset);
            const int height = FromDIP(m_minimum.y) - (inset_style ? 2 * FromDIP(1) : 0);
            SetMinSize(wxSize(m_scope_track_width + 2 * shadow_inset, height));
        }
        Refresh(false);
    }

    enum class PresetScope { None, SystemUser, PrinterFilament };

    void SetPresetScopeLayout(PresetScope scope)
    {
        m_preset_scope = scope;
        // The 30 DIP track sits inside the 46 DIP filter row, leaving space for the shadow.
        m_minimum = wxSize(172, 46);
        m_track_height = 30;
        m_shadow_inset = PresetScopeLayout::shadow_inset;
        Rescale();
    }

    void EnableDirectSelection()
    {
        const auto press_segment = [this](wxMouseEvent& event) {
            m_pressed_segment = segment_at(event.GetPosition());
            if (m_pressed_segment < 0)
                return;
            SetFocus();
            if (!HasCapture())
                CaptureMouse();
            Refresh(false);
        };
        Bind(wxEVT_LEFT_DOWN, press_segment);
        Bind(wxEVT_LEFT_DCLICK, press_segment);
        Bind(wxEVT_LEFT_UP, [this](wxMouseEvent& event) {
            if (!HasCapture())
                return;
            const int segment = segment_at(event.GetPosition());
            const bool activate = segment >= 0 && segment == m_pressed_segment;
            m_pressed_segment = -1;
            ReleaseMouse();
            Refresh(false);
            if (!activate)
                return;
            SetValue(segment == 1);
            wxCommandEvent changed(wxEVT_TOGGLEBUTTON, GetId());
            changed.SetEventObject(this);
            changed.SetInt(GetValue());
            ProcessWindowEvent(changed);
        });
        Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent&) {
            m_pressed_segment = -1;
            Refresh(false);
        });
    }

private:
    void paint_scope_shadow(wxGraphicsContext& gc, const wxSize& size, double scale,
                            const wxRect2DDouble& thumb, bool dark)
    {
        if (!m_scope_shadow.IsOk() || m_scope_shadow.GetSize() != size ||
            m_scope_shadow_scale != scale || m_scope_shadow_thumb != thumb || m_scope_shadow_dark != dark) {
            wxImage image(size.x, size.y, false);
            if (!image.IsOk())
                return;
            image.InitAlpha();

            const wxColour colour(dark ? "#1FCA63" : "#30364B");
            image.SetRGB(wxRect(wxPoint(), size), colour.Red(), colour.Green(), colour.Blue());
            // Fade along the capsule's contour. End the glow at the nearest
            // edge so the rectangular bounds never cut across the rounded ends.
            const double clearance = std::min({thumb.m_x, thumb.m_y,
                size.x / scale - thumb.m_x - thumb.m_width, size.y / scale - thumb.m_y - thumb.m_height});
            const double spread = std::max(1.0 / scale, clearance - 0.5 / scale);
            const double radius = thumb.m_height * 0.5;
            const double straight_half = thumb.m_width * 0.5 - radius;
            const double center_x = thumb.m_x + thumb.m_width * 0.5;
            const double center_y = thumb.m_y + radius;
            const double opacity = dark ? 0.11 : 0.035;
            auto* alpha = image.GetAlpha();
            for (int y = 0; y < size.y; ++y) {
                const double dy = (y + 0.5) / scale - center_y;
                for (int x = 0; x < size.x; ++x) {
                    const double dx = std::max(0.0, std::abs((x + 0.5) / scale - center_x) - straight_half);
                    const double distance = std::hypot(dx, dy) - radius;
                    const double t = std::clamp(1.0 - distance / spread, 0.0, 1.0);
                    *alpha++ = static_cast<unsigned char>(std::lround(255.0 * opacity * t * t * (3.0 - 2.0 * t)));
                }
            }

            m_scope_shadow = wxBitmap(image, 32);
            m_scope_shadow_thumb = thumb;
            m_scope_shadow_scale = scale;
            m_scope_shadow_dark = dark;
        }
        if (m_scope_shadow.IsOk())
            gc.DrawBitmap(m_scope_shadow, 0, 0, size.x / scale, size.y / scale);
    }

    wxRect track_rect() const
    {
        const wxSize size = GetClientSize();
        const int height = FromDIP(m_track_height);
        return wxRect((size.x - m_scope_track_width) / 2, (size.y - height) / 2, m_scope_track_width, height);
    }

    int segment_at(wxPoint position) const
    {
        const auto track = track_rect();
        if (!track.Contains(position))
            return -1;
        return position.x < track.x + track.width / 2 ? 0 : 1;
    }

    void paint_scope(wxDC& dc)
    {
        if (!paint_settings_panel_background(dc, *this)) {
            dc.SetBackground(wxBrush(GetParent()->GetBackgroundColour()));
            dc.Clear();
        }
        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::CreateFromUnknownDC(dc));
        if (!gc) return;
        const double target = GetValue() ? 1.0 : 0.0;
        const bool dark = wxGetApp().dark_mode();
        const double u = FromDIP(100) / 100.0;
        const auto track = track_rect();
        if (track.IsEmpty())
            return;
        const bool inset_style = m_preset_scope != PresetScope::None;
        const double border = inset_style ? 1.0 : FromDIP(1) / u;
        const double track_x = track.x / u;
        const double y = track.y / u;
        const double track_width = track.width / u;
        const double track_height = track.height / u;
        const double inset_x = inset_style ? 4.0 : 2.0;
        const double thumb_height = inset_style ? 24.0 : track_height - 4.0;
        const double inset_y = (track_height - thumb_height) / 2.0;
        const double segment = (track_width - 2.0 * inset_x) / 2.0;

        gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
        gc->Scale(u, u);
        const auto fill_capsule = [&gc](double x, double y, double width, double height) {
            auto path = gc->CreatePath();
            path.AddRoundedRectangle(x, y, width, height, std::min(width, height) * 0.5);
            gc->FillPath(path);
        };

        const double inner_x = track_x + border, inner_y = y + border;
        const double inner_width = track_width - 2.0 * border, inner_height = track_height - 2.0 * border;
        const auto vertical_brush = [&](double top, double height, const wxColour& start, const wxColour& end) {
            gc->SetBrush(gc->CreateLinearGradientBrush(0, top, 0, top + height, start, end));
        };
        // Fill the two edges on the same pixel grid instead of stroking a half-pixel outline.
        if (inset_style)
            vertical_brush(y, track_height, wxColour(dark ? "#151C24" : "#C6D2DE"),
                           wxColour(dark ? "#4F5966" : "#FFFFFF"));
        else
            gc->SetBrush(wxBrush(dark ? wxColour("#566372") : wxColour("#DBDDE5")));
        fill_capsule(track_x, y, track_width, track_height);
        if (inset_style)
            vertical_brush(inner_y, inner_height, wxColour(dark ? "#1C2128" : "#F4F5F6"),
                           wxColour(dark ? "#252C35" : "#FFFFFF"));
        else
            gc->SetBrush(wxBrush(dark ? wxColour("#252A32") : wxColour("#F7F8FA")));
        fill_capsule(inner_x, inner_y, inner_width, inner_height);
        if (inset_style) {
            // Keep the track's top inset soft so it does not read as a bar above the thumb.
            const wxColour top_shadow = dark ? wxColour(0, 0, 0, 46) : wxColour(82, 107, 133, 26);
            const wxColour bottom_highlight = dark ? wxColour(255, 255, 255, 10) : wxColour(228, 235, 242, 242);
            wxGraphicsGradientStops inset_shadows(top_shadow, bottom_highlight);
            inset_shadows.Add(wxColour(top_shadow.Red(), top_shadow.Green(), top_shadow.Blue(), 0), 3.0 / inner_height);
            inset_shadows.Add(wxColour(bottom_highlight.Red(), bottom_highlight.Green(), bottom_highlight.Blue(), 0),
                              1.0 - 1.0 / inner_height);
            gc->SetBrush(gc->CreateLinearGradientBrush(0, inner_y, 0, inner_y + inner_height, inset_shadows));
            fill_capsule(inner_x, inner_y, inner_width, inner_height);
        }
        const wxMouseState mouse = wxGetMouseState();
        const int hover_index = IsEnabled() ? segment_at(ScreenToClient(mouse.GetPosition())) : -1;
        const bool pressed = hover_index >= 0 && mouse.LeftIsDown();
        const bool thumb_hovered = hover_index == int(target);
        if (pressed && !thumb_hovered) {
            gc->SetBrush(wxBrush(scope_switch_feedback_colour(dark, false, pressed)));
            fill_capsule(track_x + inset_x + segment * hover_index, y + inset_y, segment, thumb_height);
        }
        const double x = track_x + inset_x + segment * target;
        const double thumb_y = y + inset_y;
        const double width = segment;
        const double height = thumb_height;
        const bool gradient_thumb = m_preset_scope == PresetScope::PrinterFilament;
        if (inset_style) {
            const double raster_scale = u * dc.GetContentScaleFactor();
            const auto raster_size = [raster_scale](double w, double h) {
                return wxSize(std::max(1, int(std::lround(w * raster_scale))),
                              std::max(1, int(std::lround(h * raster_scale))));
            };
            const wxSize client = GetClientSize();
            paint_scope_shadow(*gc, raster_size(client.x / u, client.y / u), raster_scale,
                               wxRect2DDouble(x, thumb_y, width, height), dark);

            if (gradient_thumb) {
                const wxSize size = raster_size(width, height);
                if (!m_inset_thumb.IsOk() || m_inset_thumb.GetSize() != size ||
                    m_inset_thumb_dark != dark || m_inset_thumb_scale != raster_scale) {
                    const auto image = make_inset_scope_switch_thumb(size, raster_scale, dark);
                    m_inset_thumb = image.IsOk() ? wxBitmap(image, 32) : wxNullBitmap;
                    m_inset_thumb_dark = dark;
                    m_inset_thumb_scale = raster_scale;
                }
            }
        }
        if (gradient_thumb && m_inset_thumb.IsOk())
            gc->DrawBitmap(m_inset_thumb, x, thumb_y, width, height);
        else {
            gc->SetBrush(wxBrush(wxColour("#1FCA63")));
            fill_capsule(x, thumb_y, width, height);
        }
        if (thumb_hovered) {
            gc->SetBrush(wxBrush(scope_switch_feedback_colour(dark, true, pressed)));
            fill_capsule(x + border, thumb_y + border, width - 2 * border, height - 2 * border);
        }
        // Use the same text renderer as the rest of the settings UI.
        gc.reset();
        dc.SetFont(GetFont());
        dc.SetBackgroundMode(wxTRANSPARENT);
        for (int i = 0; i < 2; ++i) {
            const wxString& label = i ? m_right : m_left;
            const double center = track_x + inset_x + segment * i + segment * 0.5;
            const bool over_thumb = center >= x && center < x + width;
            const bool hovered = i == hover_index && !pressed;
            const auto ink = ControlFeedback::scope_text(dark, hovered, inset_style);
            dc.SetTextForeground(over_thumb ? (dark && gradient_thumb ? wxColour("#041B0D") : *wxWHITE)
                                            : wxColour(ink.r, ink.g, ink.b));
            const wxSize text = dc.GetTextExtent(label);
            dc.DrawText(label, static_cast<int>(std::lround(center * u - text.x / 2.0)),
                (GetClientSize().y - text.y) / 2);
        }
    }

    wxString m_left, m_right;
    wxSize m_minimum;
    wxBitmap m_inset_thumb;
    double m_inset_thumb_scale = 0.0;
    bool m_inset_thumb_dark = false;
    wxBitmap m_scope_shadow;
    wxRect2DDouble m_scope_shadow_thumb;
    double m_scope_shadow_scale = 0.0;
    bool m_scope_shadow_dark = false;
    int m_track_height = process_scope_track_height_dip;
    int m_shadow_inset = 6; // The process switch shares its inset with the gap after the divider.
    PresetScope m_preset_scope = PresetScope::None;
    int m_scope_track_width = 0;
    int m_pressed_segment = -1;
};

SwitchButton* make_preset_editor_scope_switch(wxWindow* parent, const wxString& left, const wxString& right)
{
    auto* scope = new ProcessHeaderSwitch(parent, left, right);
    scope->SetPresetScopeLayout(ProcessHeaderSwitch::PresetScope::PrinterFilament);
    scope->EnableDirectSelection();
    scope->Bind(wxEVT_DPI_CHANGED, [scope](wxDPIChangedEvent& event) {
        scope->Rescale();
        event.Skip();
    });
    return scope;
}

static constexpr int parameter_diff_height_dip = 30;
static constexpr int parameter_diff_icon_dip = 20;
static constexpr int process_header_inset_dip = 8;

static void rescale_parameter_diff_button(Button* button)
{
    const int height = button->FromDIP(parameter_diff_height_dip);
    button->SetFont(Label::Body_14);
    button->SetMinSize(wxSize(-1, height));
    button->Rescale();
    // The sidebar owns the width; let long translations ellipsize instead of
    // imposing Button's measured label width on the whole sidebar.
    button->wxWindow::SetMinSize(wxSize(0, height));
    button->SetMaxSize(wxSize(-1, height));

    auto* row = button->GetParent();
    auto* sizer = row->GetSizer();
    const int inset = row->FromDIP(process_header_inset_dip);
    if (auto* header = row->GetContainingSizer())
        header->GetItem(row)->SetBorder(inset);
    sizer->GetItem(size_t(0))->SetMinSize(inset - row->FromDIP(settings_content_inset), 0);
    sizer->GetItem(size_t(2))->SetMinSize(
        row->FromDIP(settings_card_margin) + inset - settings_process_scrollbar_right_inset(*row), 0);
    row->InvalidateBestSize();
    row->Layout();
}

static void paint_parameter_diff_button(Button* button)
{
    wxAutoBufferedPaintDC dc(button);
    if (!paint_settings_panel_background(dc, *button)) {
        dc.SetBackground(wxBrush(button->GetParent()->GetBackgroundColour()));
        dc.Clear();
    }

    const wxSize size = button->GetClientSize();
    if (size.x <= 0 || size.y <= 0)
        return;

    const bool dark = wxGetApp().dark_mode();
    // Button's state handler repaints on mouse enter/leave.
    const bool hovered = button->IsEnabled() && (button->GetState() & StateColor::Hovered) != 0;
    const int line_width = button->FromDIP(1);
    if (auto gc = wxGraphicsContext::Create(dc)) {
        // Design: dark fill 10% -> 0%, light fill 20% -> 5%.
        // Inner 1 DIP border: dark 45% -> 25%, light 64% -> 25%.
        // Hover strengthens the same gradient and border without resizing.
        const wxColour fill_start(0x1F, 0xCA, 0x63, hovered ? (dark ? 51 : 77) : (dark ? 26 : 51));
        const wxColour fill_end(0x15, 0xC0, 0x59, hovered ? 26 : (dark ? 0 : 13));
        const wxColour border_start(0x1F, 0xCA, 0x63, hovered ? (dark ? 163 : 204) : (dark ? 115 : 163));
        const wxColour border_end(0x1F, 0xCA, 0x63, hovered ? 115 : 64);
        wxGraphicsPenInfo pen_info(border_start, line_width);
        pen_info.LinearGradient(0, 0, size.x, 0, border_start, border_end);
        gc->SetPen(gc->CreatePen(pen_info));
        gc->SetBrush(gc->CreateLinearGradientBrush(0, 0, size.x, 0, fill_start, fill_end));
        // A fully rounded capsule is the clamped form of the 1000px radius.
        // Inset the centreline by half the stroke to keep the border inside.
        gc->DrawRoundedRectangle(line_width / 2.0, line_width / 2.0,
                                 size.x - line_width, size.y - line_width, (size.y - line_width) / 2.0);
        delete gc;
    }

    dc.SetFont(button->GetFont());
    dc.SetTextForeground(dark ? wxColour("#E5E5E5") : wxColour("#15C059"));
    const std::string icon_name = enabled_for_paint(*button) ? "parameter_diff" : "parameter_diff_disabled";
    const wxBitmap icon = create_scaled_bitmap(icon_name + (dark ? "_dark" : ""), button, parameter_diff_icon_dip);
    const wxSize icon_size = icon.GetLogicalSize();
    const int gap = button->FromDIP(8);
    const int inset = button->FromDIP(12);
    const int leading = icon_size.x + gap;
    const int label_left = inset + leading;
#ifdef __WXOSX__
    const int label_width = size.x - 2 * label_left;
#else
    const int label_width = size.x - label_left - inset;
#endif
    const wxString text = wxControl::Ellipsize(button->GetLabel(), dc, wxELLIPSIZE_END,
                                              std::max(1, label_width));
    const wxSize text_size = dc.GetTextExtent(text);
    const int text_x = label_left + std::max(0, (label_width - text_size.x) / 2);
    int text_y = (size.y - text_size.y) / 2;
#ifdef __WXOSX__
    text_y += button->FromDIP(1);
#endif
    dc.DrawBitmap(icon, text_x - leading, (size.y - icon_size.y) / 2, true);
    dc.DrawText(text, text_x, text_y);
}

static void paint_process_scope_divider(wxWindow& divider)
{
    wxAutoBufferedPaintDC dc(&divider);
    if (!paint_settings_panel_background(dc, divider)) {
        dc.SetBackground(wxBrush(divider.GetParent()->GetBackgroundColour()));
        dc.Clear();
    }

    const wxRect bounds = divider.GetClientRect();
    if (wxGetApp().dark_mode()) {
        paint_parameter_section_divider(dc, bounds);
    } else if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::CreateFromUnknownDC(dc)}) {
        gc->SetPen(*wxTRANSPARENT_PEN);
        gc->SetBrush(wxBrush(wxColour(0xD6, 0xD9, 0xE2, 191)));
        gc->DrawRectangle(0, 0, bounds.width, bounds.height);
    } else {
        paint_parameter_section_divider(dc, bounds);
    }
}

static const char* process_object_settings_icon(bool dark)
{
    // The legacy "_dark" suffix denotes the icon ink, not the panel theme.
    return dark ? "table_new" : "table_new_dark";
}

static void layout_parameter_diff_header(StaticBox* header, wxSizer* controls, Button* button)
{
    auto sizer = new wxBoxSizer(wxVERTICAL);
    sizer->Add(controls, 0, wxEXPAND);
    sizer->Add(button->GetParent(), 0, wxEXPAND | wxBOTTOM, header->FromDIP(process_header_inset_dip));
    header->SetSizer(sizer);
}

static wxString params_panel_remove_dirty_prefix(const wxString& name)
{
    std::string clean_name = Preset::remove_suffix_modified(into_u8(name));
    if (boost::algorithm::starts_with(clean_name, "* "))
        clean_name = clean_name.substr(2);
    return from_u8(clean_name);
}

static wxString params_panel_dirty_prefix()
{
    return from_u8(Preset::suffix_modified());
}

static bool params_panel_has_dirty_prefix(const wxString& name)
{
    const std::string name_u8 = into_u8(name);
    return boost::algorithm::starts_with(name_u8, Preset::suffix_modified()) ||
           boost::algorithm::starts_with(name_u8, "* ");
}

static wxString params_panel_preset_display_name(const Preset& preset, bool is_filament)
{
    if (is_filament && preset.is_system)
        return from_u8(MaterialListManager::instance().display_name_with_material_alias(preset));
    return printer_settings_preset_label(wxGetApp().preset_bundle, preset);
}

    ImageTooltipPanel::ImageTooltipPanel(wxWindow* parent, wxWindowID id, const wxPoint& pos, const wxSize& size, long style)
        : wxPanel(parent, id, pos, size, style), m_backgroundImage(nullptr)
    {
        // Bind the paint event to the OnPaint method
        Bind(wxEVT_PAINT, &ImageTooltipPanel::OnPaint, this);

        static Slic3r::GUI::BitmapCache cache;

        // Initialize layout
        m_mainSizer = new wxBoxSizer(wxVERTICAL);
        this->SetSizer(m_mainSizer);

        m_textButtonSizer = new wxBoxSizer(wxHORIZONTAL);

        // const wxColour grey_color(54, 54, 56);
        bool is_dark = Slic3r::GUI::wxGetApp().dark_mode();
        // wxColour bg_color = is_dark ? wxColour("#363638") : wxColour("#FFFFFF");
        wxColour bg_color = is_dark ? wxColour(75,75,77) : wxColour("#FFFFFF");

        // Initialize the static text
        m_text = new wxStaticText(this, wxID_ANY, "", wxDefaultPosition, wxDefaultSize, wxALIGN_CENTER);
        m_text->SetBackgroundColour(bg_color);

        m_textButtonSizer->AddStretchSpacer(1); // Add stretchable space before m_text
        m_textButtonSizer->Add(m_text, 0, wxALIGN_CENTER_VERTICAL | wxALL, 5);

        m_textButtonSizer->AddStretchSpacer(1); // Add stretchable space before m_hideButton

        m_hideButton = new ScalableButton(this, wxID_ANY, is_dark ? "button_hide_img_tooltip" : "button_hide_img_light", wxEmptyString, wxDefaultSize, 
                                  wxDefaultPosition, wxBU_EXACTFIT | wxNO_BORDER, true, 10, true);

        m_hideButton->SetBackgroundColour(wxColour(54, 154, 56)); // Set button background color to grey
        m_textButtonSizer->Add(m_hideButton, 0, wxALIGN_RIGHT | wxALL, 5);

        m_hideButton->Bind(wxEVT_BUTTON, &ImageTooltipPanel::OnHideButtonClick, this);

        this->GetSizer()->Add(m_textButtonSizer, 0, wxEXPAND | wxALL, 5);

        SetBackgroundColour(bg_color);
        SetBackgroundStyle(wxBG_STYLE_PAINT); // Enable custom background painting

        m_defaultBmp = cache.load_png("image_tooltip_default");
        if(m_defaultBmp) {
            m_backgroundImage = new wxStaticBitmap(this, wxID_ANY, *m_defaultBmp);
            m_backgroundImage->SetBackgroundColour(is_dark ? wxColour(54,54,56) : wxColour("#FFFFFF"));
            this->GetSizer()->Add(m_backgroundImage, 1, wxEXPAND | wxALL, 5);
        }

    }

    ImageTooltipPanel::~ImageTooltipPanel()
    {
        if (m_backgroundImage) {
            m_backgroundImage->Destroy();
        }

        if (m_text) {
            m_text->Destroy();
        }

        if (m_textButtonSizer) {  
            m_textButtonSizer->Clear();
        }

        if(m_mainSizer) {
            m_mainSizer->Clear();
        }
    }

    void ImageTooltipPanel::OnHideButtonClick(wxCommandEvent& event)
    {
        ParamsPanel* paramsPanel = dynamic_cast<ParamsPanel*>(this->GetParent());
        if(paramsPanel) {
            paramsPanel->tab_page_relayout();
        }
    }

    void ImageTooltipPanel::OnPaint(wxPaintEvent& event)
    {
        wxAutoBufferedPaintDC dc(this);
        dc.Clear();

        wxRect rect = GetClientRect();

        bool is_dark = wxGetApp().dark_mode();
        wxColour fill_bg_color = is_dark ? wxColour(54,54,56) : wxColour("#FFFFFF");

        wxGraphicsContext* gc = wxGraphicsContext::Create(dc);
        if (gc) {
            gc->SetPen(wxPen(is_dark ? fill_bg_color : wxColour(214, 214, 220), 1));
            // gc->SetBrush(*wxTRANSPARENT_BRUSH);
            gc->SetBrush(fill_bg_color);

            // Create a rounded rectangle path with all four corners rounded
            wxGraphicsPath path = gc->CreatePath();
            path.AddRoundedRectangle(rect.x, rect.y, rect.width - 1, rect.height - 1, FromDIP(5));

            gc->DrawPath(path);
            delete gc;
        }

        event.Skip();
    }

    void ImageTooltipPanel::SetBackgroundImage(const wxString& imagePath, const wxString& textTooltip)
    {
        static Slic3r::GUI::BitmapCache cache;

        unsigned int width  = 0;
        unsigned int height = 0;

        if(!imagePath.empty()) {
            if(m_imagePath == imagePath) {
                return;
            }
            m_imagePath = imagePath;
        }
        else {
            m_imagePath = "";
        }

        wxBitmap* bmp = nullptr;

        // Check if the imagePath ends with ".svg"
        if (imagePath.EndsWith(".svg")) {
            wxString basePath = imagePath.BeforeLast('.');
            bmp               = cache.load_svg(basePath.ToStdString(), width, height);
        } else {
            // If not SVG, try loading as PNG
            wxImage image;
            if (image.LoadFile(imagePath, wxBITMAP_TYPE_PNG)) {
                bmp = new wxBitmap(image);
            }
        }

        if (bmp) {
            if (!m_backgroundImage) {
                m_backgroundImage = new wxStaticBitmap(this, wxID_ANY, *bmp,wxDefaultPosition, wxSize(50,50));
                this->GetSizer()->Add(m_backgroundImage, 1, wxEXPAND | wxALL, 0);
            } else {
                m_backgroundImage->SetBitmap(*bmp);
            }
        } else {
            m_backgroundImage->SetBitmap(*m_defaultBmp);
        }

        if (!m_text) {
            m_text = new wxStaticText(this, wxID_ANY, textTooltip);
            this->GetSizer()->Add(m_text, 0, wxALL | wxEXPAND, 5);
        } else {
            m_text->SetLabel(textTooltip);
        }

        this->Layout();
        this->Show();
    }

    void ImageTooltipPanel::on_change_color_mode(bool is_dark)
    {
        wxColour text_btn_bg_color = is_dark ? wxColour(54,54,56) : wxColour("#FFFFFF");

        if(m_hideButton) {
            wxBitmap button_bitmap = create_scaled_bitmap(is_dark ? "button_hide_img_tooltip" : "button_hide_img_light", this, 10);
            m_hideButton->SetBitmap(button_bitmap);
            m_hideButton->SetBackgroundColour(text_btn_bg_color); 
        }

        if(m_text)
            m_text->SetBackgroundColour(text_btn_bg_color);

        if(m_backgroundImage)
            m_backgroundImage->SetBackgroundColour(is_dark ? wxColour(54,54,56) : wxColour("#FFFFFF"));

        wxColour bg_color = is_dark ? wxColour(75,75,77) : wxColour("#FFFFFF");
        SetBackgroundColour(bg_color);
    }

TipsDialog::TipsDialog(wxWindow *parent, const wxString &title, const wxString &description, std::string app_key)
    : DPIDialog(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX),
    m_app_key(app_key)
{
    SetBackgroundColour(*wxWHITE);
    std::string icon_path = (boost::format("%1%/images/%2%.ico") % resources_dir() % Slic3r::CxBuildInfo::getIconName()).str();
    SetIcon(wxIcon(encode_path(icon_path.c_str()), wxBITMAP_TYPE_ICO));

    wxBoxSizer *m_sizer_main = new wxBoxSizer(wxVERTICAL);

    m_top_line = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL);
    m_top_line->SetBackgroundColour(wxColour(166, 169, 170));

    m_sizer_main->Add(m_top_line, 0, wxEXPAND, 0);

    m_sizer_main->Add(0, 0, 0, wxEXPAND | wxTOP, FromDIP(20));

    m_msg = new wxStaticText(this, wxID_ANY, description, wxDefaultPosition, wxDefaultSize, 0);
    m_msg->Wrap(-1);
    m_msg->SetFont(::Label::Body_13);
    m_msg->SetForegroundColour(wxColour(107, 107, 107));
    m_msg->SetBackgroundColour(wxColour(255, 255, 255));

    m_sizer_main->Add(m_msg, 1, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(40));

    m_sizer_main->Add(0, 0, 0, wxEXPAND | wxTOP, FromDIP(5));

    wxBoxSizer *m_sizer_bottom = new wxBoxSizer(wxHORIZONTAL);
    wxBoxSizer *m_sizer_left   = new wxBoxSizer(wxHORIZONTAL);

    auto dont_show_again = create_item_checkbox(_L("Don't show again"), this, _L("Don't show again"), "do_not_show_tips");
    m_sizer_left->Add(dont_show_again, 1, wxALL, FromDIP(5));

    m_sizer_bottom->Add(m_sizer_left, 1, wxEXPAND, FromDIP(5));

    wxBoxSizer *m_sizer_right = new wxBoxSizer(wxHORIZONTAL);

    m_confirm = new Button(this, _L("OK"));
    StateColor btn_bg_grey(
        std::pair<wxColour, int>(wxColour(206, 206, 206), StateColor::Pressed),
        std::pair<wxColour, int>(wxColour(150, 150, 155), StateColor::Hovered),
        std::pair<wxColour, int>(wxColour(255, 255, 255), StateColor::Normal)
    );

    StateColor btn_text_white(
        std::pair<wxColour, int>(wxColour(38, 46, 48), StateColor::Normal)
    );

    StateColor btn_bd_grey(
        std::pair<wxColour, int>(wxColour(38, 46, 48), StateColor::Normal)
    );

    m_confirm->SetBackgroundColor(btn_bg_grey);
    m_confirm->SetBorderColor(btn_bd_grey);
    m_confirm->SetTextColor(btn_text_white);
    m_confirm->SetFocus();
    m_confirm->SetSize(TIPS_DIALOG_BUTTON_SIZE);
    m_confirm->SetMinSize(TIPS_DIALOG_BUTTON_SIZE);
    m_confirm->SetCornerRadius(FromDIP(12));
    //m_confirm->Bind(wxEVT_LEFT_DOWN, &TipsDialog::on_ok, this);
    m_confirm->Bind(wxEVT_BUTTON, &TipsDialog::on_ok, this);// fix bug [#10463], if use "wxEVT_LEFT_DOWN", would trigger evt.LeftUp() in [GLCanvas3D::on_mouse(wxMouseEvent& evt)]
    m_sizer_right->Add(m_confirm, 0, wxALL, FromDIP(5));

    m_sizer_bottom->Add(m_sizer_right, 0, wxEXPAND, FromDIP(5));
    m_sizer_main->Add(m_sizer_bottom, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(40));
    m_sizer_main->Add(0, 0, 0, wxEXPAND | wxTOP, FromDIP(20));

    SetSizer(m_sizer_main);
    Layout();
    Fit();
    Centre(wxBOTH);

    wxGetApp().UpdateDlgDarkUI(this);
}

wxBoxSizer *TipsDialog::create_item_checkbox(wxString title, wxWindow *parent, wxString tooltip, std::string param)
{
    wxBoxSizer *m_sizer_checkbox = new wxBoxSizer(wxHORIZONTAL);

    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 5);

    auto checkbox = new ::CheckBox(parent);
    m_sizer_checkbox->Add(checkbox, 0, wxALIGN_CENTER, 0);
    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 8);

    auto checkbox_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, wxSize(-1, -1), 0);
    checkbox_title->SetForegroundColour(wxColour(144, 144, 144));
    checkbox_title->SetFont(::Label::Body_13);
    checkbox_title->Wrap(-1);
    m_sizer_checkbox->Add(checkbox_title, 0, wxALIGN_CENTER | wxALL, 3);

    m_show_again = wxGetApp().app_config->get(param) == "true" ? true : false;
    checkbox->SetValue(m_show_again);

    checkbox->Bind(wxEVT_TOGGLEBUTTON, [this, checkbox, param](wxCommandEvent &e) {
        m_show_again = m_show_again ? false : true;
        e.Skip();
    });

    return m_sizer_checkbox;
}

void TipsDialog::on_dpi_changed(const wxRect &suggested_rect)
{
    if (m_confirm) m_confirm->SetMinSize(TIPS_DIALOG_BUTTON_SIZE);
    if (m_cancel) m_cancel->SetMinSize(TIPS_DIALOG_BUTTON_SIZE);
    Fit();
    Refresh();
}

void TipsDialog::on_ok(wxCommandEvent &event)
{
    if (m_show_again) {
        if (!m_app_key.empty())
        wxGetApp().app_config->set_bool(m_app_key, m_show_again);
    }
    EndModal(wxID_OK);
}

class PresetListView final : public SettingsScrolledWindow
{
public:
    PresetListView(wxWindow* parent, wxWindow* scrollbar)
        : SettingsScrolledWindow(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL | wxBORDER_NONE),
          m_track(scrollbar)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetScrollRate(0, 1);
        m_track->SetMinSize(wxSize(FromDIP(8), -1));
        Bind(wxEVT_PAINT, &PresetListView::paint, this);
        AttachScrollbar(scrollbar, 1, true);
        const auto wheel = [this](wxMouseEvent& event) {
            if (!HandlePixelScrollWheel(event))
                event.Skip();
        };
        Bind(wxEVT_MOUSEWHEEL, wheel);
        scrollbar->Bind(wxEVT_MOUSEWHEEL, wheel);
        Bind(wxEVT_MOTION, [this](wxMouseEvent& event) {
            const int index = row_at(event.GetPosition());
            if (m_hover != index) {
                m_hover = index;
                Refresh(false);
            }
            wxString tooltip;
            if (selectable(index)) {
                wxClientDC dc(this);
                if (label(index, dc) != m_rows[index].name)
                    tooltip = m_rows[index].name;
            }
            set_tooltip(tooltip);
        });
        Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent& event) {
            clear_hover();
            Refresh(false);
            event.Skip();
        });
        Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& event) {
            SetFocus();
            activate(row_at(event.GetPosition()));
        });
        Bind(wxEVT_CHAR, &PresetListView::on_key, this);
    }

    void ReplaceRows(const std::vector<wxString>& system, const std::vector<wxString>& user,
                     const std::vector<wxString>& project)
    {
        Layout(); // Discard any pending scroll position from the previous scope.
        Scroll(-1, 0);
        clear_hover();
        m_selection = -1;
        m_search.clear();
        m_rows.clear();
        m_rows.reserve(system.size() + user.size() + project.size() + 3);
        const auto append = [this](const wxString& heading, const std::vector<wxString>& names) {
            if (names.empty())
                return;
            m_rows.push_back({heading, true, {}});
            for (const auto& name : names)
                m_rows.push_back({name, false, {}});
        };
        append(_L("Project presets"), project);
        append(_L("User presets"), user);
        append(_L("System presets"), system);
        Rescale();
    }

    void Rescale()
    {
        SetVirtualSize(0, int(m_rows.size()) * row_height());
        m_track->SetMinSize(wxSize(FromDIP(8), -1));
        m_track->SetBackgroundColour(GetBackgroundColour());
        RefreshScrollbar();
        Refresh(false);
    }

    int FindPreset(const wxString& name) const
    {
        const auto found = std::find_if(m_rows.begin(), m_rows.end(), [&name](const Row& row) {
            return !row.heading && row.name == name;
        });
        return found == m_rows.end() ? -1 : int(found - m_rows.begin());
    }

    int GetSelection() const { return m_selection; }

    void Select(int index)
    {
        m_selection = index;
        if (selectable(index)) {
            const int top = index * row_height();
            const int bottom = top + row_height();
            const int start = GetViewStart().y;
            const int height = GetClientSize().y;
            if (top < start)
                Scroll(-1, top);
            else if (bottom > start + height)
                Scroll(-1, std::max(0, bottom - height));
        }
        Refresh(false);
    }

    void Rename(int index, const wxString& name)
    {
        m_rows[index].name = name;
        m_rows[index].label.clear();
        clear_hover();
        Refresh(false);
    }

    std::function<void(wxString)> on_selected;

protected:
    void ScrollWindow(int dx, int dy, const wxRect* rect) override
    {
        if (dy != 0)
            clear_hover();
        SettingsScrolledWindow::ScrollWindow(dx, dy, rect);
    }

private:
    struct Row {
        wxString name;
        bool heading;
        wxString label;
    };

    int row_height() const { return std::max(1, FromDIP(38)); }

    bool selectable(int index) const
    {
        return index >= 0 && index < int(m_rows.size()) && !m_rows[index].heading;
    }

    int row_at(const wxPoint& point) const
    {
        if (!GetClientRect().Contains(point))
            return -1;
        const int index = (point.y + GetViewStart().y) / row_height();
        return selectable(index) ? index : -1;
    }

    void clear_hover()
    {
        m_hover = -1;
        set_tooltip(wxEmptyString);
    }

    void set_tooltip(const wxString& text)
    {
        if (m_tooltip == text)
            return;
        m_tooltip = text;
        if (text.empty())
            UnsetToolTip();
        else
            SetToolTip(text);
    }

    const wxString& label(int index, wxDC& dc)
    {
        const wxFont font = GetFont();
        const int width = std::max(1, GetClientSize().x - 2 * FromDIP(20));
        if (width != m_label_width || font != m_label_font) {
            m_label_width = width;
            m_label_font = font;
            for (Row& row : m_rows)
                row.label.clear();
        }
        Row& row = m_rows[index];
        if (row.label.empty()) {
            dc.SetFont(m_label_font);
            row.label = wxControl::Ellipsize(row.name, dc, wxELLIPSIZE_MIDDLE, m_label_width);
        }
        return row.label;
    }

    void activate(int index)
    {
        if (!selectable(index) || index == m_selection)
            return;
        Select(index);
        if (on_selected)
            on_selected(m_rows[index].name);
    }

    void on_key(wxKeyEvent& event)
    {
        const int key = event.GetKeyCode();
        const int count = int(m_rows.size());
        const int page = std::max(1, GetClientSize().y / row_height());
        int index = m_selection;
        int direction = 1;
        switch (key) {
        case WXK_UP:        index = m_selection < 0 ? count - 1 : m_selection - 1; direction = -1; break;
        case WXK_DOWN:      index = m_selection + 1; break;
        case WXK_PAGEUP:    index = std::max(0, m_selection - page); direction = index == 0 ? 1 : -1; break;
        case WXK_PAGEDOWN:  index = std::min(count - 1, m_selection + page); break;
        case WXK_HOME:      index = 0; break;
        case WXK_END:       index = count - 1; direction = -1; break;
        default: {
            const auto character = event.GetUnicodeKey();
            if (event.ControlDown() || event.AltDown() || character <= WXK_SPACE || count == 0) {
                event.Skip();
                return;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - m_last_search > std::chrono::seconds(1))
                m_search.clear();
            const int start = m_search.empty() ? m_selection + 1 : std::max(0, m_selection);
            m_last_search = now;
            m_search += wxUniChar(character);
            const wxString prefix = m_search.Lower();
            for (int step = 0; step < count; ++step) {
                const int row = (start + step) % count;
                if (selectable(row) && m_rows[row].name.Lower().StartsWith(prefix)) {
                    activate(row);
                    break;
                }
            }
            return;
        }
        }
        m_search.clear();
        while (index >= 0 && index < count && !selectable(index))
            index += direction;
        activate(index);
    }

    void paint(wxPaintEvent&)
    {
        wxAutoBufferedPaintDC dc(this);
        if (!paint_settings_panel_background(dc, *this)) {
            dc.SetBackground(wxBrush(GetBackgroundColour()));
            dc.Clear();
        }

        const auto size = GetClientSize();
        const int scroll = GetViewStart().y, height = row_height();
        const int first = std::min(int(m_rows.size()), scroll / height);
        const int last = std::min(int(m_rows.size()), (scroll + size.y + height - 1) / height);
        const bool dark = wxGetApp().dark_mode();
        if (std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::CreateFromUnknownDC(dc)); gc) {
            gc->SetPen(*wxTRANSPARENT_PEN);
            const int inset = FromDIP(12), gap = FromDIP(2);
            for (int index : {m_selection, m_hover == m_selection ? -1 : m_hover}) {
                if (index >= first && index < last)
                    paint_highlight(*gc, index, scroll, height, size.x, inset, gap, dark);
            }
        }

        dc.SetBackgroundMode(wxTRANSPARENT);
        for (int index = first; index < last; ++index) {
            const Row& row = m_rows[index];
            const wxString& text = row.heading ? row.name : label(index, dc);
            dc.SetFont(row.heading ? Label::Body_12 : GetFont());
            dc.SetTextForeground(wxColour(index == m_selection ? "#1FCA63" :
                row.heading ? (dark ? "#B2BAC6" : "#687386") : (dark ? "#DBDBDB" : "#20232D")));
            const int y = index * height - scroll + (height - dc.GetTextExtent(text).y) / 2;
            dc.DrawText(text, FromDIP(row.heading ? 12 : 20), y);
        }
    }

    void paint_highlight(wxGraphicsContext& gc, int index, int scroll, int height,
                         int width, int inset, int gap, bool dark) const
    {
        const bool selected = index == m_selection;
        const wxColour colour = dark ? wxColour(selected ? "#203B32" : "#2D3238")
                                     : selected ? wxColour(31, 202, 99, 36) : wxColour(0, 0, 0, 15);
        gc.SetBrush(wxBrush(colour));
        gc.DrawRoundedRectangle(inset, index * height - scroll + gap, std::max(0, width - 2 * inset),
                                height - 2 * gap, FromDIP(4));
    }

    wxWindow* m_track;
    std::vector<Row> m_rows;
    int m_selection = -1;
    int m_hover = -1;
    int m_label_width = 0;
    wxFont m_label_font;
    wxString m_tooltip;
    wxString m_search;
    std::chrono::steady_clock::time_point m_last_search;
};

void ParamsPanel::Highlighter::set_timer_owner(wxEvtHandler *owner, int timerid /* = wxID_ANY*/)
{
    m_timer.SetOwner(owner, timerid);
}

void ParamsPanel::Highlighter::init(std::pair<wxWindow *, bool *> params, wxWindow *parent)
    {
    if (m_timer.IsRunning()) invalidate();
    if (!params.first || !params.second) return;

    m_timer.Start(300, false);

    m_bitmap         = params.first;
    m_show_blink_ptr = params.second;
    m_parent         = parent;

    *m_show_blink_ptr = true;
    }

void ParamsPanel::Highlighter::invalidate()
{
    m_timer.Stop();

    if (m_bitmap && m_show_blink_ptr) {
        *m_show_blink_ptr = false;
        m_bitmap->Show(*m_show_blink_ptr);
        if (m_parent) {
            m_parent->Layout();
            m_parent->Refresh();
        }
        m_show_blink_ptr = nullptr;
        m_bitmap         = nullptr;
        m_parent         = nullptr;
    }

    m_blink_counter = 0;
}

void ParamsPanel::Highlighter::blink()
{
    if (m_bitmap && m_show_blink_ptr) {
        *m_show_blink_ptr = !*m_show_blink_ptr;
        m_bitmap->Show(*m_show_blink_ptr);
        if (m_parent) {
            m_parent->Layout();
            m_parent->Refresh();
        }
    } else
        return;

    if ((++m_blink_counter) == 11) invalidate();
}

ParamsPanel::ParamsPanel( wxWindow* parent, wxWindowID id, const wxPoint& pos, const wxSize& size, long style, const wxString& name )
    : wxPanel( parent, id, pos, size, style | wxCLIP_CHILDREN, name )
{
    // BBS: new layout
    SetBackgroundColour(*wxWHITE);
//#if __WXOSX__
//    m_top_sizer = new wxBoxSizer(wxHORIZONTAL);
//    m_top_sizer->SetSizeHints(this);
//    this->SetSizer(m_top_sizer);
//
//    // Create additional panel to Fit() it from OnActivate()
//    // It's needed for tooltip showing on OSX
//    m_tmp_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBK_LEFT | wxTAB_TRAVERSAL);
//    auto  sizer = new wxBoxSizer(wxHORIZONTAL);
//    m_tmp_panel->SetSizer(sizer);
//    m_tmp_panel->Layout();
//
//#else
    ParamsPanel*panel = this;
    m_top_sizer = new wxBoxSizer(wxVERTICAL);
    m_top_sizer->SetSizeHints(panel);
    panel->SetSizer(m_top_sizer);
//#endif //__WXOSX__
     bool is_dark = wxGetApp().dark_mode();
    if (dynamic_cast<Notebook*>(parent)) {
        // BBS: new layout
        m_top_panel = new StaticBox(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxCLIP_CHILDREN);
        m_top_panel->SetBackgroundStyle(wxBG_STYLE_PAINT);
        m_top_panel->SetName("right_settings_header");
        m_top_panel->SetBackgroundColor(0xF7F8FA);
        m_top_panel->SetBackgroundColor2(0xF7F8FA);

        m_title_label = new Label(m_top_panel, Label::Head_16, _L("Process"));
        style_settings_heading(*m_title_label);
        m_process_scope_divider = new wxWindow(m_top_panel, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
        m_process_scope_divider->SetBackgroundStyle(wxBG_STYLE_PAINT);
        m_process_scope_divider->DisableFocusFromKeyboard();
        m_process_scope_divider->Bind(wxEVT_PAINT, [divider = m_process_scope_divider](wxPaintEvent&) {
            paint_process_scope_divider(*divider);
        });

        //int width, height;
        // BBS: new layout
        m_mode_region = new ProcessHeaderSwitch(m_top_panel, _L("Global"), _L("Objects"), wxSize(84, settings_header_height_dip));
        m_mode_region->SetName("right_settings_scope_switch");

        Bind(wxEVT_IDLE, [this](wxIdleEvent& event) {
            if(m_mode_region->GetScreenRect().Contains(wxGetMousePosition())) {
                wxGetApp().imgui()->set_requires_extra_frame();
            }
            event.Skip();
        });

        //m_mode_region->GetSize(&width, &height);
        m_tips_arrow = new ScalableButton(m_top_panel, wxID_ANY, "tips_arrow");
        m_tips_arrow->Hide();
        m_title_view = new Label(m_top_panel, _L("Advance"));
        bind_settings_label_background(*m_title_view);
        m_mode_view  = new ProcessHeaderSwitch(m_top_panel);
        m_mode_view->SetMaxSize({em_unit(this) * 12, -1});
        //m_mode_view->SetLabels(_L("    "), _L("    "));
        m_mode_view->SetToolTip(_L("Advance parameters"));

        auto* difference_row = new wxPanel(m_top_panel);
        difference_row->SetName("right_settings_difference_row");
        bind_settings_panel_background(*difference_row);
        difference_row->SetBackgroundColour(settings_panel_background(difference_row, wxColour("#F7F8FA")));
        m_parameter_diff_button = new Button(difference_row, _L("Difference explanations"), "parameter_diff", 0, parameter_diff_icon_dip);
        auto* difference_sizer = new wxBoxSizer(wxHORIZONTAL);
        difference_sizer->Add(0, 0);
        difference_sizer->Add(m_parameter_diff_button, 1, wxEXPAND);
        difference_sizer->Add(0, 0);
        difference_row->SetSizer(difference_sizer);
        rescale_parameter_diff_button(m_parameter_diff_button);
        m_parameter_diff_button->SetBackgroundStyle(wxBG_STYLE_PAINT);
        m_parameter_diff_button->SetCursor(wxCURSOR_HAND);
        m_parameter_diff_button->Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
            paint_parameter_diff_button(m_parameter_diff_button);
        });
        m_parameter_diff_button->SetToolTip(_L("Explain parameter differences"));
        difference_row->Hide();
        // Listen on the visible header, not the button: a hidden button must
        // still reappear after import, selection changes or parameter edits.
        m_top_panel->Bind(wxEVT_UPDATE_UI, [this, difference_row](wxUpdateUIEvent& event) {
            if (m_top_panel->IsShownOnScreen()) {
                const bool object_scope = get_switch_of_object();
                const bool show = Bridge::SlicerBridge::Instance().HasParameterDifferences(object_scope);
                if (difference_row->IsShown() != show) {
                    difference_row->Show(show);
                    m_top_panel->InvalidateBestSize();
                    m_top_panel->Layout();
                    if (auto parent = m_top_panel->GetParent()) {
                        parent->Layout();
                        if (auto scrolled = dynamic_cast<wxScrolledWindow*>(parent))
                            scrolled->FitInside();
                    }
                }
            }
            event.Skip();
        }, m_top_panel->GetId());
        m_parameter_diff_button->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            OpenActiveAIParameterDiffPanel(this, {
                    {"loading", true},
                    {"source", "3mf_import"},
                    {"entry_click", true},
                    {"entry_started_at", std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count()},
                    {"scope", get_switch_of_object() ? "object" : "global"}
                });
        });

        //reset
        m_btn_reset = new ScalableButton(m_top_panel, wxID_ANY, is_dark ? "undo" : "undo", wxEmptyString,
                                           wxDefaultSize, wxDefaultPosition, wxBU_EXACTFIT | wxNO_BORDER, true, bitmap_px_cnt(14, this));
        m_btn_reset->SetToolTip(_L("Reset"));
        m_btn_reset->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e) {
                              for (auto tab : {m_tab_print, m_tab_print_plate, m_tab_print_object, m_tab_print_part, m_tab_print_layer,
                                               m_tab_filament, m_tab_printer}) {
                                  if (tab)
                                  {
                                      Tab* pTab = dynamic_cast<Tab*>(tab);
                                      if (nullptr != pTab)
                                          pTab->on_roll_back_value();

                                      TabPrintModel* pTabM = dynamic_cast<TabPrintModel*>(tab);
                                      if (nullptr != pTabM)
                                          pTabM->reset_model_config();

                                      wxGetApp().params_panel()->notify_object_config_changed();
                                  }
                              }

            }));

        m_btn_reset->Hide();  // no need to show it
         

        // BBS: new layout
        //m_search_btn = new ScalableButton(m_top_panel, wxID_ANY, "search", wxEmptyString, wxDefaultSize, wxDefaultPosition, wxBU_EXACTFIT | wxNO_BORDER, true);
        //m_search_btn->SetToolTip(format_wxstr(_L("Search in settings [%1%]"), "Ctrl+F"));
        //m_search_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { wxGetApp().plater()->search(false); });

        constexpr int settings_button_dip = 24;
        constexpr int settings_icon_dip = 14;
        const wxSize settings_button_size = FromDIP(wxSize(settings_button_dip, settings_button_dip));
        const double settings_icon_scale = double(settings_icon_dip) / settings_button_dip;

        m_compare_btn = new HoverBorderIcon(m_top_panel, wxEmptyString, wxEmptyString, wxDefaultPosition,
            settings_button_size, wxTE_PROCESS_ENTER);
        m_compare_btn->SetIconScaleFactor(settings_icon_scale);
        m_compare_btn->SetBitmap_(is_dark ? "compare_dark_default" : "compare_light_default");
        m_compare_btn->SetToolTip(_L("Compare presets"));
        m_compare_btn->Bind(wxEVT_LEFT_DOWN, ([this](auto& e) { wxGetApp().mainframe->diff_dialog->show(); }));

        m_setting_btn = new HoverBorderIcon(m_top_panel, wxEmptyString, wxEmptyString, wxDefaultPosition,
            settings_button_size, wxTE_PROCESS_ENTER);
        m_setting_btn->SetIconScaleFactor(settings_icon_scale);
        m_setting_btn->SetBitmap_(process_object_settings_icon(is_dark));
        m_setting_btn->SetToolTip(_L("View all object's settings"));
        m_setting_btn->Bind(wxEVT_LEFT_DOWN, [this](auto& e) { wxGetApp().plater()->PopupObjectTable(-1, -1, {0, 0}); });
        m_compare_btn->SetBorderWidth(0);
        m_compare_btn->UseToolbarButtonFeedback();
        m_setting_btn->SetBorderWidth(0);
        m_setting_btn->UseToolbarButtonFeedback();

        m_highlighter.set_timer_owner(this, 0);
        this->Bind(wxEVT_TIMER, [this](wxTimerEvent &)
        {
            m_highlighter.blink();
        });
    }



    //m_export_to_file = new Button( this, wxT("Export To File"), "");
    //m_import_from_file = new Button( this, wxT("Import From File") );

    const bool is_right_process_panel = m_top_panel && m_top_panel->GetName() == "right_settings_header";
    wxWindow* parameter_parent = this;
    if (is_right_process_panel) {
        SetName("right_settings_process_panel");
        m_process_parameter_area = new wxPanel(this);
        m_process_parameter_area->SetName("right_settings_process_content");
        parameter_parent = m_process_parameter_area;
    }

    m_color_border_box = new StaticBox(parameter_parent, wxID_ANY, wxDefaultPosition);
    m_color_border_box->SetBackgroundColour(*wxWHITE);
    const bool preset_editor = dynamic_cast<ParamsDialog*>(parent) != nullptr;
    if (preset_editor) {
        m_color_border_box->SetName("preset_editor_parameter_surface");
        m_color_border_box->SetCornerRadius(0);
        m_color_border_box->SetBackgroundStyle(wxBG_STYLE_PAINT);
        m_color_border_box->Bind(wxEVT_PAINT, [surface = m_color_border_box](wxPaintEvent&) {
            wxAutoBufferedPaintDC dc(surface);
            paint_settings_panel_background(dc, *surface);
        });
    }
    m_color_border_box->SetBorderWidth(preset_editor ? 0 : FromDIP(2));
    m_color_border_box->SetBorderColor(0x7A7A7F);
    m_color_border_box->SetCornerFlags(0xC);
    m_tmp_sizer = new wxBoxSizer(wxVERTICAL);
    m_tmp_sizer->SetMinSize(wxSize(0, FromDIP(150)));

    class PageScrolledWindow : public SettingsScrolledWindow, private wxEventFilter
    {
    public:
        PageScrolledWindow(wxWindow* parent, bool process_panel, bool preset_editor)
            : SettingsScrolledWindow(parent,
                wxID_ANY,
                wxDefaultPosition,
                wxDefaultSize,
                wxVSCROLL | (process_panel ? 0 : wxHSCROLL) | (preset_editor ? wxCLIP_CHILDREN : 0)),
              m_process_panel(process_panel),
              m_preset_editor(preset_editor)
        {
            if (m_process_panel || m_preset_editor)
                wxEvtHandler::AddFilter(this);
            Bind(wxEVT_MOUSEWHEEL, &PageScrolledWindow::OnWheel, this);
#ifdef __WXMSW__
            if (m_process_panel) {
                Bind(wxEVT_SHOW, [this](wxShowEvent& event) {
                    if (!event.IsShown())
                        m_fade.hide();
                    else
                        RefreshScrollbar();
                    event.Skip();
                });
                m_wheel_timer.SetOwner(this);
                Bind(wxEVT_TIMER, [this](wxTimerEvent&) { AdvanceWheel(); }, m_wheel_timer.GetId());
            }
#endif
            Bind(wxEVT_SCROLLWIN_THUMBTRACK, [](wxScrollWinEvent& e) {
                ComboBox::DismissActiveDropDown();
                e.Skip();
                });
            Bind(wxEVT_SCROLLWIN_THUMBRELEASE, [](wxScrollWinEvent& e) {
                ComboBox::DismissActiveDropDown();
                e.Skip();
                });
            Bind(wxEVT_SCROLL_CHANGED, [this](auto& e) {
                ComboBox::DismissActiveDropDown();
                wxWindow* child = dynamic_cast<wxWindow*>(e.GetEventObject());
                if (child != this)
                    EnsureVisible(child);
                });
        }
        ~PageScrolledWindow() override
        {
            if (m_process_panel || m_preset_editor)
                wxEvtHandler::RemoveFilter(this);
        }

        void AttachPageScrollbar(wxWindow* bar, int page_divisor)
        {
            AttachScrollbar(bar, page_divisor);
            bar->Bind(wxEVT_MOUSEWHEEL, &PageScrolledWindow::OnWheel, this);
#ifdef __WXMSW__
            if (m_process_panel) {
                // The fixed track also repaints on layout, thaw and theme changes.
                bar->Bind(wxEVT_PAINT, [this](wxPaintEvent& event) {
                    m_fade.sync(*this, wxGetApp().dark_mode());
                    event.Skip();
                });
                bar->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& event) {
                    m_wheel_timer.Stop();
                    event.Skip();
                });
            }
#endif
        }

#ifdef __WXMSW__
        void ScrollWindow(int dx, int dy, const wxRect* rect) override
        {
            SettingsScrolledWindow::ScrollWindow(dx, dy, rect);
            if (!m_process_panel || !dy)
                return;

            // wx has already advanced the view start. Switch the edge at the
            // same time as the content, even if the track paint is coalesced.
            const int y = GetViewStart().y;
            const int last = GetVirtualSize().y - GetClientSize().y;
            if (y <= 0 || y >= last || y + dy <= 0 || y + dy >= last)
                m_fade.sync(*this, wxGetApp().dark_mode());
        }
#endif

        bool Layout() override
        {
            if (!m_process_panel || !GetSizer())
                return SettingsScrolledWindow::Layout();

            // A page change or group collapse invalidates the old scroll destination.
#ifdef __WXMSW__
            m_wheel_timer.Stop();
#endif
            m_wheel_remainder = 0;
            // The process page scrolls vertically, and its cards fill the visible width.
            const wxSize layout_size(GetClientSize().x, GetVirtualSize().y);
            GetSizer()->SetDimension(CalcScrolledPosition(wxPoint(0, 0)), layout_size);
            RefreshScrollbar();
            return true;
        }

        void DoSetVirtualSize(int width, int height) override
        {
            // FitInside() also passes the sizer's minimum width here.
            wxScrolledWindow::DoSetVirtualSize(m_process_panel ? GetClientSize().x : width, height);
        }

        bool ShouldScrollToChildOnFocus(wxWindow* child) override
        {
            EnsureVisible(child);
            return false;
        }

    private:
        void OnWheel(wxMouseEvent& event)
        {
            if (m_preset_editor) {
                if (!HandlePixelScrollWheel(event))
                    event.Skip();
                return;
            }
            ComboBox::DismissActiveDropDown();
            const int delta = event.GetWheelDelta();
            if ((!m_process_panel && !m_preset_editor && event.GetEventObject() == this) ||
                event.GetWheelAxis() != wxMOUSE_WHEEL_VERTICAL || event.ShiftDown() || delta <= 0) {
                event.Skip();
                return;
            }

            if (m_process_panel) {
                // Preserve the distance per notch while accepting fractional wheel input.
                const int step = std::max(1, int(std::lround(double(GetClientSize().y) / process_scroll_divisor)));
                m_wheel_remainder += event.GetWheelRotation() * step;
                const int pixels = m_wheel_remainder / delta;
                m_wheel_remainder %= delta;
                if (!pixels)
                    return;
#ifdef __WXMSW__
                // Precision wheels already deliver small, frequent deltas.
                BOOL animate = TRUE;
                if (event.GetWheelRotation() % delta == 0 &&
                    ::SystemParametersInfo(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0) && animate) {
                    const int current = GetViewStart().y;
                    const bool continuing = m_wheel_timer.IsRunning() && ((m_wheel_target < current) == (pixels > 0));
                    const int maximum = std::max(0, GetVirtualSize().y - GetClientSize().y);
                    m_wheel_target = std::clamp((continuing ? m_wheel_target : current) - pixels, 0, maximum);
                    m_wheel_origin = current;
                    m_wheel_start = std::chrono::steady_clock::now() - std::chrono::milliseconds(12);
                    AdvanceWheel();
                    return;
                }
                m_wheel_timer.Stop();
#endif
                RequestScrollY(GetViewStart().y - pixels);
                return;
            }

            const bool page_scroll = event.IsPageScroll();
            m_wheel_remainder += event.GetWheelRotation();
            const int distance = m_wheel_remainder / delta;
            m_wheel_remainder %= delta;
            if (distance == 0)
                return;
            if (page_scroll) {
                MovePage(-distance);
            } else {
                Scroll(-1, std::max(0, GetViewStart().y - distance * event.GetLinesPerAction()));
            }
        }

#ifdef __WXMSW__
        ProcessScrollFade m_fade{paint_settings_panel_background};
        wxTimer m_wheel_timer;
        int m_wheel_origin = 0;
        int m_wheel_target = 0;
        std::chrono::steady_clock::time_point m_wheel_start;

        void AdvanceWheel()
        {
            if (!IsShownOnScreen() || IsFrozen()) {
                m_wheel_timer.Stop();
                return;
            }
            // Ease out over a short, time-based interval so slow paints don't queue frames.
            const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_wheel_start).count();
            const double remaining = std::max(0.0, 1.0 - elapsed / 85.0);
            const int position = m_wheel_target + int(std::lround((m_wheel_origin - m_wheel_target) * remaining * remaining));
            RequestScrollY(position);
            if (position == m_wheel_target)
                m_wheel_timer.Stop();
            else if (!m_wheel_timer.IsRunning() && !m_wheel_timer.Start(15))
                RequestScrollY(m_wheel_target);
        }
#endif

        int FilterEvent(wxEvent& event) override
        {
            if (event.GetEventType() != wxEVT_MOUSEWHEEL)
                return Event_Skip;

            const auto& wheel_input = static_cast<const wxMouseEvent&>(event);
            if (m_preset_editor && (wheel_input.GetWheelAxis() != wxMOUSE_WHEEL_VERTICAL || wheel_input.ShiftDown()))
                return Event_Skip;

            auto* source = dynamic_cast<wxWindow*>(event.GetEventObject());
            if (!source || source == this || !IsShownOnScreen())
                return Event_Skip;

            // Parameter controls may consume wheel events before they reach the page.
            wxWindow* parent = source;
            while (parent && parent != this) {
                if (parent->IsTopLevel() || dynamic_cast<wxPopupWindow*>(parent))
                    return Event_Skip;
                parent = parent->GetParent();
            }
            if (parent != this)
                return Event_Skip;

            if (const auto* input = dynamic_cast<::TextInputCtrl*>(source->GetParent());
                input && input->ShouldScrollText(*source))
                return Event_Skip;

            if (const auto* text = dynamic_cast<wxTextCtrl*>(source);
                text && text->IsMultiLine() && text->HasFocus() && text->GetScrollRange(wxVERTICAL) > 1)
                return Event_Skip;

            wxMouseEvent wheel(static_cast<wxMouseEvent&>(event));
            const wxPoint position = ScreenToClient(source->ClientToScreen(wheel.GetPosition()));
            if (!GetClientRect().Contains(position))
                return Event_Skip;

            wheel.SetEventObject(this);
            wheel.SetId(GetId());
            wheel.SetPosition(position);
            wheel.StopPropagation();
            GetEventHandler()->ProcessEvent(wheel);
            return Event_Processed;
        }

        const bool m_process_panel;
        const bool m_preset_editor;
        int m_wheel_remainder = 0;

        void EnsureVisible(wxWindow* win)
        {
            wxRect viewRect(m_targetWindow->GetClientRect());
            const wxRect winRect(m_targetWindow->ScreenToClient(win->GetScreenPosition()), win->GetSize());
#ifdef __WXMSW__
            // Keep keyboard navigation clear of the fades. A mouse press must
            // not move its own target before the corresponding release.
            if (m_process_panel && !wxGetMouseState().LeftIsDown()) {
                const int edge = ProcessScrollFade::height(*this);
                if (winRect.height + 2 * edge <= viewRect.height)
                    viewRect.Deflate(0, edge);
            }
#endif
            if (viewRect.Contains(winRect)) {
                return;
            }
            if (winRect.GetWidth() > viewRect.GetWidth() || winRect.GetHeight() > viewRect.GetHeight()) {
                return;
            }
            int stepx, stepy;
            GetScrollPixelsPerUnit(&stepx, &stepy);

            int startx, starty;
            GetViewStart(&startx, &starty);
            // first in vertical direction:
            if (stepy > 0) {
                int diff = 0;

                if (winRect.GetTop() < viewRect.GetTop()) {
                    diff = winRect.GetTop() - viewRect.GetTop();
                }
                else if (winRect.GetBottom() > viewRect.GetBottom()) {
                    diff = winRect.GetBottom() - viewRect.GetBottom();
                    // round up to next scroll step if we can't get exact position,
                    // so that the window is fully visible:
                    diff += stepy - 1;
                }
                starty = (starty * stepy + diff) / stepy;
            }
            // then horizontal:
            if (stepx > 0) {
                int diff = 0;
                if (winRect.GetLeft() < 0) {
                    diff = winRect.GetLeft();
                }
                else if (winRect.GetRight() > viewRect.GetWidth()) {
                    diff = winRect.GetRight() - viewRect.GetWidth() + 1;
                    // round up to next scroll step if we can't get exact position,
                    // so that the window is fully visible:
                    diff += stepx - 1;
                }
                startx = (startx * stepx + diff) / stepx;
            }
            Scroll(startx, starty);
        }
    };

    auto* page_view = new PageScrolledWindow(m_color_border_box, is_right_process_panel, preset_editor);
    m_page_view = page_view;
    if (is_right_process_panel) {
        // The preset row and its margins use the base gradient. The category bar
        // and the list share the tinted parameter surface below it.
        m_page_view->SetName("right_settings_scroll_surface");
        SetBackgroundColour(settings_panel_background(this, GetBackgroundColour()));
        for (wxWindow* surface : {static_cast<wxWindow*>(this), static_cast<wxWindow*>(m_process_parameter_area),
                                  static_cast<wxWindow*>(m_color_border_box), static_cast<wxWindow*>(m_page_view)}) {
            const bool has_divider = surface == m_process_parameter_area;
            bind_sidebar_surface_paint(surface, [surface, has_divider](wxDC& dc) {
                if (!paint_settings_panel_background(dc, *surface)) {
                    dc.SetBackground(wxBrush(surface->GetBackgroundColour()));
                    dc.Clear();
                }
                if (has_divider)
                    paint_parameter_section_divider(dc, wxRect(0, 0, surface->GetClientSize().x, surface->FromDIP(1)));
            });
        }
    }
    m_page_view->SetBackgroundColour(is_right_process_panel
        ? settings_panel_background(m_page_view, wxColour("#F8F8FB"))
        : *wxWHITE);
    // m_page_view->SetWindowStyle(wxBORDER_SIMPLE);
    m_page_sizer = new wxBoxSizer(wxVERTICAL);

    m_page_view->SetSizer(m_page_sizer);
    const int scroll_unit_y = (is_right_process_panel || preset_editor) ? 1 : 20;
    m_page_view->SetScrollbars(is_right_process_panel ? 0 : 1, scroll_unit_y, is_right_process_panel ? 0 : 1, 40 / scroll_unit_y);

    if (is_right_process_panel) {
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        auto* scrollbar = new wxPanel(m_color_border_box, wxID_ANY);
        scrollbar->SetMinSize(wxSize(FromDIP(settings_process_scrollbar_width), -1));
        row->Add(page_view, 1, wxEXPAND);
        row->Add(scrollbar, 0, wxEXPAND);
        auto* viewport = m_tmp_sizer->Add(row, 1, wxEXPAND | wxTOP);
        auto* viewport_host = m_color_border_box;
        const auto rescale_viewport_padding = [viewport_host, viewport, scrollbar] {
            scrollbar->SetMinSize(wxSize(viewport_host->FromDIP(settings_process_scrollbar_width), -1));
            // The first parameter group already contributes its own top inset.
            viewport->SetBorder(viewport_host->FromDIP(8) - settings_process_group_inset_px);
        };
        rescale_viewport_padding();
        viewport_host->Bind(wxEVT_DPI_CHANGED, [viewport_host, rescale_viewport_padding](wxDPIChangedEvent& event) {
            rescale_viewport_padding();
            viewport_host->Layout();
            event.Skip();
        });
        page_view->AttachPageScrollbar(scrollbar, process_scroll_divisor);
    } else if (preset_editor) {
        m_page_view->SetName("preset_editor_scroll_surface");
        m_page_view->SetBackgroundColour(settings_panel_background(m_page_view, *wxWHITE));
        m_page_view->SetBackgroundStyle(wxBG_STYLE_PAINT);
        m_page_view->Bind(wxEVT_PAINT, [page_view](wxPaintEvent&) {
            // The cached background is copied directly into the visible paint region.
            wxPaintDC dc(page_view);
            if (!paint_settings_panel_background(dc, *page_view)) {
                dc.SetBackground(wxBrush(page_view->GetBackgroundColour()));
                dc.Clear();
            }
        });
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        auto* scrollbar = new wxPanel(m_color_border_box);
        scrollbar->SetMinSize(wxSize(FromDIP(12), -1));
        row->Add(page_view, 1, wxEXPAND);
        row->Add(scrollbar, 0, wxEXPAND);
        m_tmp_sizer->Add(row, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(16));
        page_view->AttachPageScrollbar(scrollbar, 1);
    } else {
        m_tmp_sizer->Add(m_page_view, 1, wxEXPAND | wxALL, FromDIP(10));
    }

    //layoutPrinterAndFilament();
    //layoutOther();

    //const std::deque<Preset>& presets = wxGetApp().preset_bundle->printers.get_presets();
    //Preset preset = presets[0];

    //std::string inheritsPrint = preset.config.opt_string("inherits");
    //std::string ventor = getVendor(preset);

    //m_curVentor = ventor;
    //m_printerType = inheritsPrint;

}

void ParamsPanel::create_layout()
{
    layoutPrinterAndFilament();
    create_layout_printerAndFilament();
    //if (m_current_tab)
    //{
    //    Preset::Type type = dynamic_cast<Tab*>(m_current_tab)->type();
    //    if (type == Preset::TYPE_PRINTER || type == Preset::TYPE_PRINTER)
    //    {
    //        create_layout_printerAndFilament();
    //    }
    //    else
    //    {
    //        create_layout_process();
    //    }
    //}
    //else 
    //{
    //    create_layout_process();
    //}
    
}

void ParamsPanel::add_process_title_controls()
{
    m_mode_sizer->Add(m_title_label, 0, wxALIGN_CENTER_VERTICAL | wxLEFT);
    m_mode_sizer->Add(m_process_scope_divider, 0, wxALIGN_CENTER_VERTICAL | wxLEFT);
    // Keep the click target centred in the full header height.
    m_mode_sizer->Add(m_mode_region, 0, wxEXPAND);
    rescale_process_title_controls();
}

void ParamsPanel::rescale_process_title_controls()
{
    style_settings_heading(*m_title_label);
    m_mode_sizer->GetItem(m_title_label)->SetBorder(FromDIP(8) - FromDIP(settings_content_inset));
    m_mode_sizer->GetItem(m_process_scope_divider)->SetBorder(FromDIP(8));
    m_process_scope_divider->SetMinSize(FromDIP(wxSize(1, 16)));

    // The visible switch track is centred inside the taller click target.
    m_mode_sizer->SetMinSize(-1, FromDIP(settings_header_height_dip));
}

namespace {

wxColour preset_editor_chrome()
{
    return wxColour(wxGetApp().dark_mode() ? "#20242A" : "#FAFAFD");
}

void bind_preset_editor_chrome(wxPanel& panel, const wxString& name)
{
    panel.SetName(name);
    panel.SetBackgroundStyle(wxBG_STYLE_PAINT);
    panel.Bind(wxEVT_PAINT, [&panel](wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(&panel);
        if (!paint_settings_panel_background(dc, panel)) {
            dc.SetBackground(wxBrush(panel.GetBackgroundColour()));
            dc.Clear();
        }
        // An embedded filter row shares the toolbar's full-width divider.
        if (panel.GetName() == "preset_editor_printer_filters" && panel.GetParent()->GetName() != "preset_editor_title_bar") {
            const int line = panel.FromDIP(1);
            const wxSize size = panel.GetClientSize();
            paint_parameter_section_divider(dc, wxRect(0, size.y - line, size.x, line), true);
        }
        if (!wxGetApp().dark_mode() && panel.GetName() == "preset_editor_title_bar") {
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(wxColour("#FEFEFF")));
            dc.DrawRectangle(0, 0, panel.GetClientSize().x, panel.FromDIP(1));
        }
    });
}

bool preset_visible_in_editor(const Preset& preset, const std::string& printer, bool selected)
{
    if (!preset.is_visible || !preset.m_is_user_printer_hidden)
        return false;
    if (printer.empty())
        return preset.is_compatible || selected;
    const auto printers = preset.compatibles();
    return std::find(printers.begin(), printers.end(), printer) != printers.end();
}

// User and project filament rows use the full preset name, possibly marked as edited.
std::string adjacent_filament_preset(const std::vector<wxString>& rows, const std::vector<wxString>& other,
                                     const std::string& current)
{
    const wxString name = from_u8(current);
    const auto it = std::find_if(rows.begin(), rows.end(), [&](const wxString& row) {
        return params_panel_remove_dirty_prefix(row) == name;
    });
    if (it != rows.end() && rows.size() > 1) {
        const auto next = std::next(it) != rows.end() ? std::next(it) : std::prev(it);
        return into_u8(params_panel_remove_dirty_prefix(*next));
    }
    return other.empty() ? std::string() : into_u8(params_panel_remove_dirty_prefix(other.front()));
}

Button* make_preset_editor_action(wxPanel* parent, const wxString& label, bool primary = false)
{
    auto* button = new Button(parent, label);
    DialogStyle::StyleAction(*button, primary);
    return button;
}

} // namespace

void ParamsPanel::create_preset_editor_header()
{
    m_preset_editor_title_bar = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL | wxCLIP_CHILDREN);
    bind_preset_editor_chrome(*m_preset_editor_title_bar, "preset_editor_title_bar");
    auto* title_row = new wxBoxSizer(wxHORIZONTAL);
#ifndef __WXOSX__
    m_preset_editor_title = new wxStaticText(m_preset_editor_title_bar, wxID_ANY, wxEmptyString);
    title_row->Add(m_preset_editor_title, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(16));
    title_row->AddStretchSpacer();
#endif

    auto make_workspace_header = [this, title_row](wxPanel* page, TabCtrl*& tab_control) -> wxPanel* {
        auto* tab = dynamic_cast<Tab*>(page);
        if (!tab)
            return nullptr;
        tab_control = tab->get_tabCtrl();
        auto* header = new wxPanel(m_color_border_box, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                   wxTAB_TRAVERSAL | wxCLIP_CHILDREN);
        bind_preset_editor_chrome(*header, "preset_editor_workspace_header");
        tab->place_preset_editor_controls(*m_preset_editor_title_bar, *title_row, *header);
        m_tmp_sizer->Prepend(header, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(16));
        header->Hide();
        return header;
    };
    m_preset_editor_printer_header = make_workspace_header(m_tab_printer, m_printer_tabCtrl);
    m_preset_editor_filament_header = make_workspace_header(m_tab_filament, m_filament_tabCtrl);

#ifdef __WXOSX__
    title_row->AddSpacer(FromDIP(16));
#else
    m_preset_editor_close = new Button(m_preset_editor_title_bar, wxEmptyString, wxEmptyString, 0, 0, wxID_CANCEL);
    m_preset_editor_close->SetName(_L("Close"));
    m_preset_editor_close->SetToolTip(_L("Close"));
    m_preset_editor_close->SetBackgroundStyle(wxBG_STYLE_PAINT);
    m_preset_editor_close->Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
        auto* close = m_preset_editor_close;
        wxAutoBufferedPaintDC dc(close);
        if (!paint_settings_panel_background(dc, *close)) {
            dc.SetBackground(wxBrush(close->GetParent()->GetBackgroundColour()));
            dc.Clear();
        }
        const auto size = close->GetClientSize();
        const auto mouse = wxGetMouseState();
        const bool dark = wxGetApp().dark_mode();
        if (close->GetScreenRect().Contains(mouse.GetPosition())) {
            if (std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc)); gc) {
                gc->SetPen(*wxTRANSPARENT_PEN);
                const auto feedback = toolbar_button_feedback_colour(dark, mouse.LeftIsDown() && close->HasCapture());
                gc->SetBrush(wxBrush(feedback));
                gc->DrawRoundedRectangle(0, 0, size.x, size.y, close->FromDIP(4));
            }
        }
        const wxBitmap icon = create_scaled_bitmap(dark ? "preset_editor_close_dark" : "preset_editor_close_light", close, 24);
        const wxSize icon_size = icon.GetLogicalSize();
        dc.DrawBitmap(icon, (size.x - icon_size.x) / 2, (size.y - icon_size.y) / 2, true);
    });
    m_preset_editor_close->SetPaddingSize(wxSize(0, 0));
    m_preset_editor_close->SetBorderWidth(0);
    m_preset_editor_close->SetCornerRadius(4);
    BindParameterControlFeedback(*m_preset_editor_close);
    m_preset_editor_close->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { GetParent()->Close(); });
    title_row->Add(m_preset_editor_close, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, FromDIP(16));
#endif
    m_preset_editor_title_bar->SetSizer(title_row);
    m_top_sizer->Add(m_preset_editor_title_bar, 0, wxEXPAND);

    auto* divider = new wxPanel(this);
    divider->SetBackgroundStyle(wxBG_STYLE_PAINT);
    divider->SetMinSize(wxSize(0, FromDIP(1)));
    divider->Bind(wxEVT_PAINT, [divider](wxPaintEvent&) {
        wxPaintDC dc(divider);
        paint_parameter_section_divider(dc, divider->GetClientRect(), true);
    });
    m_top_sizer->Add(divider, 0, wxEXPAND);

#ifdef __WXOSX__
    // The native title bar leaves room for a single toolbar. Keep Advanced
    // at the right edge even when the preset filters are hidden.
    m_preset_filter_row = new wxPanel(m_preset_editor_title_bar, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                       wxTAB_TRAVERSAL | wxCLIP_CHILDREN);
    title_row->Prepend(m_preset_filter_row, 1, wxEXPAND | wxRESERVE_SPACE_EVEN_IF_HIDDEN);
#else
    m_preset_filter_row = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL | wxCLIP_CHILDREN);
    m_top_sizer->Add(m_preset_filter_row, 0, wxEXPAND);
#endif
    bind_preset_editor_chrome(*m_preset_filter_row, "preset_editor_printer_filters");
    auto* filters = new wxBoxSizer(wxHORIZONTAL);
    m_preset_filter_row->SetSizer(filters);
    m_preset_type_switch = new ProcessHeaderSwitch(m_preset_filter_row, _L("System"), _L("User"));
    m_preset_type_switch->SetPresetScopeLayout(ProcessHeaderSwitch::PresetScope::SystemUser);
    filters->Add(m_preset_type_switch, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(PresetScopeLayout::left_margin));
    m_preset_type_switch->EnableDirectSelection();
    m_preset_type_switch->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent& event) {
        onChangedSysAndUser(event.IsChecked() ? PS_USER : PS_SYSTEM);
    });
    // These filters apply to the whole preset list, independently of the active parameter page.
    for (auto* page : {m_tab_printer, m_tab_filament})
        if (auto* tab = dynamic_cast<Tab*>(page))
            tab->place_preset_filters(*m_preset_filter_row);
    filters->AddSpacer(FromDIP(16));
    m_preset_filter_row->Hide();

#ifndef __WXOSX__
    // Only the title strip drags, so its controls keep their ordinary click behavior.
    auto* frame = GetParent();
    auto* title_bar = m_preset_editor_title_bar;
#ifdef __WXGTK3__
    const auto begin_move = [frame](wxMouseEvent& event) {
        // Wayland requires the compositor to move a top-level window.
        const wxPoint mouse = wxGetMousePosition();
        gtk_window_begin_move_drag(GTK_WINDOW(frame->GetHandle()), 1, mouse.x, mouse.y, event.GetTimestamp());
    };
    title_bar->Bind(wxEVT_LEFT_DOWN, begin_move);
    m_preset_editor_title->Bind(wxEVT_LEFT_DOWN, begin_move);
#else
    auto drag_offset = std::make_shared<wxPoint>();
    title_bar->Bind(wxEVT_LEFT_DOWN, [title_bar, frame, drag_offset](wxMouseEvent& event) {
        *drag_offset = title_bar->ClientToScreen(event.GetPosition()) - frame->GetPosition();
        if (!title_bar->HasCapture())
            title_bar->CaptureMouse();
    });
    title_bar->Bind(wxEVT_MOTION, [title_bar, frame, drag_offset](wxMouseEvent& event) {
        if (title_bar->HasCapture() && event.Dragging())
            frame->Move(title_bar->ClientToScreen(event.GetPosition()) - *drag_offset);
    });
    title_bar->Bind(wxEVT_LEFT_UP, [title_bar](wxMouseEvent&) {
        if (title_bar->HasCapture())
            title_bar->ReleaseMouse();
    });
    title_bar->Bind(wxEVT_MOUSE_CAPTURE_LOST, [](wxMouseCaptureLostEvent&) {});
#endif
#endif
}

void ParamsPanel::refresh_preset_editor_layout()
{
    if (!m_preset_editor_title_bar)
        return;
#ifdef __WXOSX__
    m_preset_editor_title_bar->SetMinSize(wxSize(-1, FromDIP(46)));
#else
    m_preset_editor_title_bar->SetMinSize(wxSize(-1, FromDIP(DialogStyle::preset_header_height_dip)));
    m_preset_editor_close->SetMinSize(FromDIP(wxSize(24, 24)));
#endif
    if (m_bottomBtnsPanel)
        m_bottomBtnsPanel->SetMinSize(wxSize(-1, FromDIP(DialogStyle::preset_footer_height_dip)));
    for (auto* button : {m_btn_save, m_btn_saveAs, m_btn_delete, m_btn_resets}) {
        if (button)
            button->SetMinSize(FromDIP(DialogStyle::preset_action_size_dip()));
    }
    auto* sidebar = m_preset_list->GetParent();
    sidebar->SetMinSize(wxSize(FromDIP(251), 0));
    sidebar->GetSizer()->GetItem(size_t(2))->SetMinSize(FromDIP(4), 0);
    m_preset_list->Rescale();
    m_preset_editor_sidebar_rule->SetMinSize(wxSize(FromDIP(1), -1));
    const bool printer = m_current_tab == m_tab_printer;
    auto* filters = m_preset_filter_row->GetSizer();
    filters->GetItem(m_preset_type_switch)->SetBorder(FromDIP(PresetScopeLayout::left_margin));
    filters->GetItem(filters->GetItemCount() - 1)->SetMinSize(wxSize(FromDIP(16), 0));
    m_preset_filter_row->SetMinSize(wxSize(-1, FromDIP(46)));
    m_preset_filter_row->Show(wxGetApp().app_config->get("role_type") != "0");
    if (m_preset_editor_printer_header)
        m_preset_editor_printer_header->Show(printer);
    if (m_preset_editor_filament_header)
        m_preset_editor_filament_header->Show(!printer);
    if (auto* tab = dynamic_cast<Tab*>(m_tab_printer))
        tab->show_preset_editor_controls(printer);
    if (auto* tab = dynamic_cast<Tab*>(m_tab_filament))
        tab->show_preset_editor_controls(!printer);
    m_preset_editor_title_bar->Layout();
    m_preset_filter_row->Layout();
    m_color_border_box->Layout();
    Layout();
}

void ParamsPanel::refresh_preset_editor_theme()
{
    if (!m_preset_editor_title_bar)
        return;
    const bool dark = wxGetApp().dark_mode();
    const auto chrome = preset_editor_chrome();
    wxFont preset_font = Label::Body_14;
    if (!dark)
        preset_font.SetWeight(wxFONTWEIGHT_MEDIUM);
    m_preset_list->SetFont(preset_font);
    SetBackgroundColour(chrome);
    for (wxWindow* surface : {static_cast<wxWindow*>(m_preset_editor_title_bar),
                               static_cast<wxWindow*>(m_preset_filter_row),
                               static_cast<wxWindow*>(m_preset_list),
                               static_cast<wxWindow*>(m_preset_type_switch),
                               static_cast<wxWindow*>(m_preset_empty_message),
                               static_cast<wxWindow*>(m_bottomBtnsPanel)}) {
        if (!surface)
            continue;
        surface->SetBackgroundColour(chrome);
        surface->Refresh();
    }
    for (wxWindow* parent = m_preset_list->GetParent(); parent && parent != this; parent = parent->GetParent()) {
        parent->SetBackgroundColour(chrome);
        parent->Refresh(false);
    }
    if (m_preset_empty_message)
        m_preset_empty_message->SetForegroundColour(wxColour(dark ? "#B2BAC6" : "#687386"));
    if (m_preset_editor_title) {
        style_settings_heading(*m_preset_editor_title);
        m_preset_editor_title->SetForegroundColour(wxColour(dark ? "#FFFFFF" : "#20232D"));
        m_preset_editor_title->Refresh(false);
        m_preset_editor_title->SetBackgroundColour(chrome);
    }
    m_preset_editor_sidebar_rule->SetBackgroundColour(wxColour(dark ? "#3B4451" : "#C5D1DC"));
    m_preset_editor_sidebar_rule->Refresh(false);
    if (m_preset_editor_close) {
        m_preset_editor_close->SetBackgroundColour(chrome);
        m_preset_editor_close->Refresh(false);
    }
    for (auto* page : {m_tab_printer, m_tab_filament})
        if (auto* tab = dynamic_cast<Tab*>(page))
            tab->refresh_preset_filter_theme();
    m_color_border_box->SetBackgroundColour(settings_panel_background(m_color_border_box, *wxWHITE));
    update_settings_panel_backgrounds(m_color_border_box, true);
    refresh_preset_editor_layout();
}

void ParamsPanel::create_layout_printerAndFilament()
{
//#ifdef __WINDOWS__
//    this->SetDoubleBuffered(true);
//    m_page_view->SetDoubleBuffered(true);
//#endif //__WINDOWS__

    m_left_sizer = new wxBoxSizer(wxHORIZONTAL);
    // BBS: new layout
    m_left_sizer->SetMinSize(wxSize(36 * em_unit(this), -1));

    if (m_top_panel) {
        m_mode_sizer = new wxBoxSizer(wxHORIZONTAL);
        add_process_title_controls();
        m_mode_sizer->AddStretchSpacer(1);
        m_mode_sizer->Add(m_tips_arrow, 0, wxALIGN_CENTER);
        m_mode_sizer->AddStretchSpacer(10);
        m_mode_sizer->Add( m_title_view, 0, wxALIGN_CENTER );
        m_mode_sizer->AddSpacer(FromDIP(2));

        m_mode_sizer->AddStretchSpacer(10);
        m_mode_sizer->Add(m_mode_view, 0, wxALIGN_CENTER);
        m_mode_sizer->AddSpacer(FromDIP(14));
        // m_mode_sizer->Add(m_btn_reset, 0, wxALIGN_CENTER);  // the m_btn_reset is not used
        // m_mode_sizer->AddSpacer(FromDIP(14));
        m_mode_sizer->Add(m_setting_btn, 0, wxALIGN_CENTER);
        m_mode_sizer->AddSpacer(FromDIP(14));
        m_mode_sizer->Add(m_compare_btn, 0, wxALIGN_CENTER);

        m_mode_sizer->AddSpacer(FromDIP(15));
        //m_mode_sizer->Add( m_search_btn, 0, wxALIGN_CENTER );
        //m_mode_sizer->AddSpacer(16);
        layout_parameter_diff_header(m_top_panel, m_mode_sizer, m_parameter_diff_button);
        //m_left_sizer->Add( m_top_panel, 0, wxEXPAND );
    }

    {
        const std::deque<Preset>& presets = wxGetApp().preset_bundle->printers.get_presets();
        size_t count = wxGetApp().preset_bundle->printers.num_default_presets();
        const Preset* pt = wxGetApp().preset_bundle->printers.find_system_preset_by_model_and_variant("1", "3");

        auto* sidebar = new wxPanel(this);
        bind_preset_editor_chrome(*sidebar, "preset_editor_sidebar");
        auto* scroll = new wxWindow(sidebar, wxID_ANY);
        scroll->DisableFocusFromKeyboard();
        m_preset_list = new PresetListView(sidebar, scroll);
        m_preset_list->SetMinSize(wxSize(0, 0));
        auto* sidebar_row = new wxBoxSizer(wxHORIZONTAL);
        sidebar_row->Add(m_preset_list, 1, wxEXPAND);
        sidebar_row->Add(scroll, 0, wxEXPAND);
        sidebar_row->AddSpacer(FromDIP(4));
        sidebar->SetSizer(sidebar_row);

        m_preset_list->on_selected = [this](wxString itemString) {
            if (itemString == m_curPreset)
                return;
            const auto preset_it = m_preset_name_by_display.find(itemString);
            const wxString presetString = preset_it != m_preset_name_by_display.end() ? preset_it->second : itemString;
            const std::string item_u8 = into_u8(itemString);
            const std::string cur_u8 = into_u8(m_curPreset);
            const bool was_multi = m_ws == WS_PRINTER && multi_nozzle_diameter_mode_enabled(wxGetApp().preset_bundle->project_config);
            bool optRes = false;
            try {
                if (m_ws == WS_PRINTER) {
                    auto* tab_printer = dynamic_cast<TabPrinter*>(m_tab_printer);
                    if (!tab_printer) {
                        BOOST_LOG_TRIVIAL(warning) << "ParamsPanel: preset selection tab_printer is null"
                                                   << ", ws=" << static_cast<int>(m_ws)
                                                   << ", item=" << item_u8
                                                   << ", cur_preset=" << cur_u8
                                                   << ", action=rollback_to_cur_preset";
                        boost::log::core::get()->flush();
                        SelectRowByString(m_curPreset);
                        updateItemState();
                        return;
                    }
                    optRes = tab_printer->changedSelectPrint(into_u8(presetString));
                } else {
                    auto* tab_filament = dynamic_cast<TabFilament*>(m_tab_filament);
                    if (!tab_filament) {
                        BOOST_LOG_TRIVIAL(warning) << "ParamsPanel: preset selection tab_filament is null"
                                                   << ", ws=" << static_cast<int>(m_ws)
                                                   << ", item=" << item_u8
                                                   << ", cur_preset=" << cur_u8
                                                   << ", action=rollback_to_cur_preset";
                        boost::log::core::get()->flush();
                        SelectRowByString(m_curPreset);
                        updateItemState();
                        return;
                    }
                    optRes = tab_filament->changedSelectFilament(into_u8(presetString));
                }
            } catch (const std::exception& ex) {
                BOOST_LOG_TRIVIAL(warning) << "ParamsPanel: preset selection exception"
                                           << ", ex=" << ex.what();
                boost::log::core::get()->flush();
                optRes = false;
            } catch (...) {
                BOOST_LOG_TRIVIAL(warning) << "ParamsPanel: preset selection unknown exception";
                boost::log::core::get()->flush();
                optRes = false;
            }

            if (optRes) {
                m_curPreset = itemString;
                if (m_ws == WS_PRINTER) {
                    auto* bundle = wxGetApp().preset_bundle;
                    const wxString selected = printer_settings_preset_label(bundle, bundle->printers.get_selected_preset());
                    if (selected != itemString || was_multi) {
                        m_curPreset = selected;
                        filteredData(m_curVentor, m_printerType);
                    }
                }
            } else
                SelectRowByString(m_curPreset);

            updateItemState();
        };
        size_t idx_selected = wxGetApp().preset_bundle->printers.get_selected_idx();
        const std::map<std::string, ProfileMachine>& profile_machines = wxGetApp().app_config->get_profile_machines();
        size_t size = profile_machines.size();
        AppConfig* app_config = wxGetApp().app_config;
        app_config->get_userPresets("CR-10 SE");

        m_preset_list->SetFont(Label::Body_14);
        sidebar->SetMinSize(wxSize(FromDIP(251), 0));
        m_left_sizer->Add(sidebar, 0, wxEXPAND);
        m_preset_editor_sidebar_rule = new wxWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
        m_preset_editor_sidebar_rule->SetMinSize(wxSize(FromDIP(1), -1));
        m_preset_editor_sidebar_rule->DisableFocusFromKeyboard();
        m_preset_editor_sidebar_rule->SetBackgroundStyle(wxBG_STYLE_PAINT);
        m_preset_editor_sidebar_rule->Bind(wxEVT_PAINT, [rule = m_preset_editor_sidebar_rule](wxPaintEvent&) {
            wxPaintDC dc(rule);
            if (wxGetApp().dark_mode()) {
                dc.SetBackground(wxBrush(rule->GetBackgroundColour()));
                dc.Clear();
            } else {
                paint_parameter_section_divider(dc, rule->GetClientRect(), true);
            }
        });
        m_left_sizer->Add(m_preset_editor_sidebar_rule, 0, wxEXPAND);

        create_preset_editor_header();
        m_top_sizer->Add(m_tab_printer, 0, wxEXPAND);
        m_top_sizer->Add(m_tab_filament, 0, wxEXPAND);
        m_top_sizer->Add(m_left_sizer, 1, wxEXPAND);
        //m_top_sizer->AddStretchSpacer();

        m_bottomBtnsPanel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL | wxCLIP_CHILDREN);
        wxBoxSizer* buttons_sizer_bt = new wxBoxSizer(wxHORIZONTAL);
        m_bottomBtnsPanel->SetSizer(buttons_sizer_bt);
        m_bottomBtnsPanel->SetBackgroundColour(preset_editor_chrome());
        bind_preset_editor_chrome(*m_bottomBtnsPanel, "preset_editor_footer");

        //m_btn_save = new Button(this, _L("Save"));
        m_btn_save = make_preset_editor_action(m_bottomBtnsPanel, _L("Save"));
        m_btn_save->Bind(wxEVT_BUTTON, [this](wxCommandEvent& event) {
            if (!m_current_tab)
                return;

            Tab* cur_tab = dynamic_cast<Tab*> (m_current_tab);
            cur_tab->set_just_edit(true);
            cur_tab->save_preset(std::string(), false, false, false, std::string(), true);
            //OnPanelShowInit();
            cur_tab->set_just_edit(false);
            cur_tab->OnActivate();
            OnParentDialogOpen();
            Layout();
            });


        m_btn_saveAs = make_preset_editor_action(m_bottomBtnsPanel, _L("SaveAs"), true);
        m_btn_saveAs->Bind(wxEVT_BUTTON, [this](wxCommandEvent& event) {
            if (!m_current_tab)
                return;
            Tab* cur_tab = dynamic_cast<Tab*> (m_current_tab);
            cur_tab->save_preset(std::string(), false, false, false, std::string(), false);

            OnParentDialogOpen();
            Layout();
            cur_tab->OnActivate();
            });


        m_btn_delete = make_preset_editor_action(m_bottomBtnsPanel, _L("Delete"));
        m_btn_delete->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            auto* tab = dynamic_cast<Tab*>(m_current_tab);
            if (!tab)
                return;
            if (m_ws != WS_FILAMENT) {
                if (tab->delete_preset())
                    OnParentDialogOpen();
                return;
            }

            auto& filaments = wxGetApp().preset_bundle->filaments;
            const auto& current = filaments.get_selected_preset();
            if (m_preset_list->GetSelection() < 0 || current.is_system || current.is_default ||
                params_panel_remove_dirty_prefix(m_curPreset) != from_u8(current.name))
                return;

            const auto& rows = current.is_project_embedded ? m_project_print_list : m_user_print_list;
            const auto& other = current.is_project_embedded ? m_user_print_list : m_project_print_list;
            auto next = adjacent_filament_preset(rows, other, current.name);
            const bool clear_filters = next.empty() && (m_curVentor != _L("ALL") || m_printerType != _L("ALL"));
            if (clear_filters) {
                // The last match was deleted. Prefer a remaining user row over a system fallback.
                for (const auto& preset : filaments.get_presets()) {
                    if (!preset.is_default && !preset.is_system && preset.name != current.name &&
                        preset_visible_in_editor(preset, m_curNeedShowedPrinter, false)) {
                        next = preset.name;
                        break;
                    }
                }
            }
            if (!tab->delete_preset(next))
                return;

            // Keep the User page even if the last row was removed and the
            // active printer slot now needs a system filament.
            if (clear_filters)
                m_curVentor = m_printerType = _L("ALL");
            m_curPreset = params_panel_preset_display_name(filaments.get_selected_preset(), true);
            filteredData(m_curVentor, m_printerType);
        });


        m_btn_resets = make_preset_editor_action(m_bottomBtnsPanel, _L("Reset"));
        m_btn_resets->Bind(wxEVT_BUTTON, [this](wxCommandEvent& event) {
            if (!m_current_tab)
                return;

            Tab* cur_tab = dynamic_cast<Tab*> (m_current_tab);
            cur_tab->on_roll_back_value();
            Layout();
            });

        CusDialog* cd = new CusDialog(this);
        wxPanel* panel = cd->titlePanel();
        wxSizer* sizer = panel->GetSizer();

        RoundedPanel* rp = new RoundedPanel(panel);
        //rp->SetMinSize(wxSize(203, 31));

        CustomRoundCornerButton* rcb = new CustomRoundCornerButton(rp, wxID_ANY, _L("System"), wxDefaultPosition, wxSize(100, 30),
            wxLeft | wxBORDER_NONE);
        CustomRoundCornerButton* rcb1 = new CustomRoundCornerButton(rp, wxID_ANY, _L("User"), wxDefaultPosition, wxSize(100, 30),
            wxLeft | wxBORDER_NONE);

        rcb->SetBorderColor(wxColour("#6E6E72"));
        rcb1->SetBorderColor(wxColour("#6E6E72"));

        rcb->onClicked = [rcb1]() {
            rcb1->SetIsChecked(false); };
        rcb1->onClicked = [rcb]() {
            rcb->SetIsChecked(false); };

        wxSizer* rpSizer = new wxBoxSizer(wxHORIZONTAL);
        //rpSizer->AddStretchSpacer();
        rpSizer->Add(rcb, 0, wxDOWN, 0);
        rpSizer->Add(rcb1, 0, wxDOWN, 0);
        //rpSizer->AddStretchSpacer();

        //rp->SetSizer(rpSizer);
        rp->SetSizerAndFit(rpSizer);
        cd->addToolButton(rp);

        wxButton* openBtn = new wxButton(m_bottomBtnsPanel, wxID_ANY, _L("Open"), wxDefaultPosition, wxDefaultSize, wxLeft | wxBORDER_NONE);
        openBtn->Bind(wxEVT_BUTTON, [this, cd](wxCommandEvent& event) {
            cd->Popup();
            });
        openBtn->Hide();

        buttons_sizer_bt->AddStretchSpacer();
        for (auto* button : {m_btn_save, m_btn_delete, m_btn_resets, m_btn_saveAs})
            buttons_sizer_bt->Add(button, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(12));
        buttons_sizer_bt->Add(openBtn);
        buttons_sizer_bt->AddSpacer(FromDIP(24));

        auto* footer_rule = new wxPanel(this);
        footer_rule->SetMinSize(wxSize(0, FromDIP(1)));
        footer_rule->SetBackgroundStyle(wxBG_STYLE_PAINT);
        footer_rule->Bind(wxEVT_PAINT, [footer_rule](wxPaintEvent&) {
            wxPaintDC dc(footer_rule);
            paint_parameter_section_divider(dc, footer_rule->GetClientRect(), true);
        });
        m_top_sizer->Add(footer_rule, 0, wxEXPAND);
        m_top_sizer->Add(m_bottomBtnsPanel, 0, wxEXPAND);
    }

    //m_right_sizer = new wxBoxSizer( wxVERTICAL );

    //m_right_sizer->Add( m_page_view, 1, wxEXPAND | wxALL, 5 );

    //m_top_sizer->Add( m_right_sizer, 1, wxEXPAND, 5 );
    // BBS: new layout
//#if __WXOSX__
//    m_left_sizer->Add(m_tmp_panel, 1, wxEXPAND | wxALL, 0);
//    m_tmp_panel->GetSizer()->Add(m_page_view, 1, wxEXPAND);
//#else
    // m_left_sizer->Add( m_page_view, 4, wxEXPAND );
    m_left_sizer->Add(m_color_border_box, 1, wxEXPAND);
    m_preset_empty_message = new wxStaticText(this, wxID_ANY, _L("No matching presets"),
        wxDefaultPosition, wxDefaultSize, wxALIGN_CENTER_HORIZONTAL | wxST_NO_AUTORESIZE);
    m_preset_empty_message->SetFont(Label::Body_14);
    m_left_sizer->Add(m_preset_empty_message, 1, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, FromDIP(16));
    m_preset_empty_message->Hide();
//#endif

    if (m_img_tooltip_panel)
    {
        m_left_sizer->AddSpacer(FromDIP(20) * em_unit(this) / 10);
        m_left_sizer->Add(m_img_tooltip_panel, 1, wxEXPAND);

        m_btn_show_img_tooltip->SetMinSize(wxSize(50, 20));
        m_left_sizer->AddSpacer(FromDIP(15) * em_unit(this) / 10);
        m_left_sizer->Add(m_btn_show_img_tooltip, 0, wxALIGN_RIGHT | wxALL, 5);
        m_left_sizer->AddSpacer(FromDIP(5) * em_unit(this) / 10);

    }

    {
        wxBoxSizer* sizer2 = new wxBoxSizer(wxHORIZONTAL);
        sizer2->Add(m_button_save, 0, wxRIGHT, FromDIP(10));
        //sizer2->Add(m_button_save_as, 0, wxRIGHT, FromDIP(10));
        sizer2->Add(m_button_delete, 0, wxRIGHT, FromDIP(10));
        sizer2->Add(m_button_reset, 0, wxRIGHT, FromDIP(10));
        //m_left_sizer->Add(sizer2, 0, wxALIGN_RIGHT | wxRIGHT | wxBOTTOM);
        //m_left_sizer->AddSpacer(10 * em_unit(this) / 10);
    }

    //this->SetSizer( m_top_sizer );
    this->Layout();
}

void ParamsPanel::create_layout_process()
{
//#ifdef __WINDOWS__
//    this->SetDoubleBuffered(true);
//    m_page_view->SetDoubleBuffered(true);
//#endif //__WINDOWS__

    m_left_sizer = new wxBoxSizer(wxVERTICAL);
    // BBS: new layout
    m_left_sizer->SetMinSize(wxSize(36 * em_unit(this), -1));

    if (m_top_panel) {
        m_mode_sizer = new wxBoxSizer(wxHORIZONTAL);
        add_process_title_controls();
        m_mode_sizer->AddStretchSpacer(FromDIP(1));
        m_mode_sizer->Add(m_tips_arrow, 0, wxALIGN_CENTER);
        m_mode_sizer->AddStretchSpacer(FromDIP(10));
        m_mode_sizer->Add( m_title_view, 0, wxALIGN_CENTER );
        m_mode_sizer->AddSpacer(FromDIP(2));
        m_mode_sizer->Add(m_mode_view, 0, wxALIGN_CENTER);
        m_mode_sizer->AddSpacer(FromDIP(14));
        // m_mode_sizer->Add(m_btn_reset, 0, wxALIGN_CENTER);  // the m_btn_reset is not used
        // m_mode_sizer->AddSpacer(FromDIP(14));
        m_mode_sizer->Add(m_setting_btn, 0, wxALIGN_CENTER);
        m_mode_sizer->AddSpacer(FromDIP(14));
        m_mode_sizer->Add(m_compare_btn, 0, wxALIGN_CENTER);

        m_mode_sizer->AddSpacer(FromDIP(15));
        //m_mode_sizer->Add( m_search_btn, 0, wxALIGN_CENTER );
        //m_mode_sizer->AddSpacer(16);
        layout_parameter_diff_header(m_top_panel, m_mode_sizer, m_parameter_diff_button);
        //m_left_sizer->Add( m_top_panel, 0, wxEXPAND );
    }

    if (m_tab_print) {
        //m_print_sizer = new wxBoxSizer( wxHORIZONTAL );
        //m_print_sizer->Add( m_tab_print, 1, wxEXPAND | wxALL, 5 );
        //m_left_sizer->Add( m_print_sizer, 1, wxEXPAND, 5 );
        m_left_sizer->Add(m_tab_print, 0, wxEXPAND);
    }

    if (m_tab_print_plate) {
        m_left_sizer->Add(m_tab_print_plate, 0, wxEXPAND);
    }

    if (m_tab_print_object) {
        m_left_sizer->Add(m_tab_print_object, 0, wxEXPAND);
    }

    if (m_tab_print_part) {
        m_left_sizer->Add(m_tab_print_part, 0, wxEXPAND);
    }

    if (m_tab_print_layer) {
        m_left_sizer->Add(m_tab_print_layer, 0, wxEXPAND);
    }

    if (m_tab_filament) {
        //m_filament_sizer = new wxBoxSizer( wxVERTICAL );
        //m_filament_sizer->Add( m_tab_filament, 1, wxEXPAND | wxALL, 5 );
       // m_left_sizer->Add( m_filament_sizer, 1, wxEXPAND, 5 );
        //m_left_sizer->Add(m_tab_filament, 0, wxEXPAND);
    }

    if (m_tab_printer) {
        //m_printer_sizer = new wxBoxSizer( wxVERTICAL );
        //m_printer_sizer->Add( m_tab_printer, 1, wxEXPAND | wxALL, 5 );
        //m_left_sizer->Add(m_tab_printer, 0, wxEXPAND);
    }

    //m_left_sizer->Add( m_printer_sizer, 1, wxEXPAND, 1 );

    //m_button_sizer = new wxBoxSizer( wxHORIZONTAL );

    //m_button_sizer->Add( m_export_to_file, 0, wxALL, 5 );

    //m_button_sizer->Add( m_import_from_file, 0, wxALL, 5 );

    //m_left_sizer->Add( m_button_sizer, 0, wxALIGN_CENTER, 5 );

    {
        //m_top_sizer->AddSpacer(10 * em_unit(this) / 10);
        //m_top_sizer->Add(m_h_tabbar_printer, 0, wxEXPAND);

        wxBoxSizer* sizer = new wxBoxSizer(wxHORIZONTAL);
        m_top_sizer->Add(sizer, 1, wxEXPAND);


        //wxBoxSizer* sizer3 = new wxBoxSizer(wxVERTICAL);
        //sizer3->Add(m_left_sizer, 1, wxEXPAND);
        //
        //sizer3->AddSpacer(10 * em_unit(this) / 10);

        //sizer->AddSpacer(10 * em_unit(this) / 10);
        //sizer->Add(m_v_tabbar_printer, 4, wxEXPAND);
        sizer->Add(m_left_sizer, 9, wxEXPAND);
    }

    //m_right_sizer = new wxBoxSizer( wxVERTICAL );

    //m_right_sizer->Add( m_page_view, 1, wxEXPAND | wxALL, 5 );

    //m_top_sizer->Add( m_right_sizer, 1, wxEXPAND, 5 );
    // BBS: new layout
    if (!m_process_parameter_area)
        m_left_sizer->AddSpacer(FromDIP(6) * em_unit(this) / 10);
//#if __WXOSX__
//    m_left_sizer->Add(m_tmp_panel, 1, wxEXPAND | wxALL, 0);
//    m_tmp_panel->GetSizer()->Add(m_page_view, 1, wxEXPAND);
//#else
    // m_left_sizer->Add( m_page_view, 4, wxEXPAND );
    m_color_border_box->SetBorderWidth(0);
    if (m_process_parameter_area) {
        if (!m_process_parameter_area->GetSizer()) {
            auto* parameters = new wxBoxSizer(wxVERTICAL);
            // The category buttons sit beside the card, leaving the list below the divider.
            auto* surface = m_process_parameter_area;
            auto* parameter_list = parameters->Add(m_color_border_box, 1, wxEXPAND | wxTOP | wxBOTTOM);
            surface->SetSizer(parameters);
            const auto rescale = [surface, parameter_list] {
                parameter_list->SetBorder(surface->FromDIP(1));
                surface->InvalidateBestSize();
                surface->Layout();
            };
            rescale();
            surface->Bind(wxEVT_DPI_CHANGED, [rescale](wxDPIChangedEvent& event) {
                rescale();
                event.Skip();
            });
        }
        m_left_sizer->Add(m_process_parameter_area, 4, wxEXPAND);
    } else {
        m_left_sizer->Add(m_color_border_box, 4, wxEXPAND | wxBOTTOM, FromDIP(6));
    }
    //#endif

    if (m_img_tooltip_panel)
    {
        m_left_sizer->Add(m_img_tooltip_panel, 1, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(10));

        m_btn_show_img_tooltip->SetMinSize(wxSize(50, 20));
        //m_left_sizer->AddSpacer(FromDIP(15) * em_unit(this) / 10);
        m_left_sizer->Add(m_btn_show_img_tooltip, 0, wxALL, 5);
        m_left_sizer->AddSpacer(FromDIP(5) * em_unit(this) / 10);

    }

    {
        wxBoxSizer* sizer2 = new wxBoxSizer(wxHORIZONTAL);
        //sizer2->Add(m_button_save, 0, wxRIGHT, FromDIP(10));
        ////sizer2->Add(m_button_save_as, 0, wxRIGHT, FromDIP(10));
        //sizer2->Add(m_button_delete, 0, wxRIGHT, FromDIP(10));
        //sizer2->Add(m_button_reset, 0, wxRIGHT, FromDIP(10));
        //m_left_sizer->Add(sizer2, 0, wxALIGN_RIGHT | wxRIGHT | wxBOTTOM);
        //m_left_sizer->AddSpacer(10 * em_unit(this) / 10);
    }

    //this->SetSizer( m_top_sizer );
    this->Layout();
}

void ParamsPanel::rebuild_panels()
{
    refresh_tabs();
    free_sizers();
    create_layout();
}

void ParamsPanel::refresh_tabs()
{
    auto& tabs_list = wxGetApp().tabs_list;
    auto print_tech = wxGetApp().preset_bundle->printers.get_selected_preset().printer_technology();
    for (auto tab : tabs_list)
        if (tab->supports_printer_technology(print_tech))
        {
            if (tab->GetParent() != this) continue;
            switch (tab->type())
            {
                case Preset::TYPE_PRINT:
                case Preset::TYPE_SLA_PRINT:
                    m_tab_print = tab;
                    break;

                case Preset::TYPE_FILAMENT:
                case Preset::TYPE_SLA_MATERIAL:
                    m_tab_filament = tab;
                    break;

                case Preset::TYPE_PRINTER:
                    m_tab_printer = tab;
                    break;
                default:
                    break;
            }
        }
    if (m_top_panel) {
        m_tab_print_plate = wxGetApp().get_plate_tab();
        m_tab_print_object = wxGetApp().get_model_tab();
        m_tab_print_part = wxGetApp().get_model_tab(true);
        m_tab_print_layer = wxGetApp().get_layer_tab();
    }
    return;
}

void ParamsPanel::clear_page()
{
    if (m_page_sizer)
        m_page_sizer->Clear(true);
}


void ParamsPanel::OnActivate()
{
    if (m_current_tab == NULL)
    {
        //the first time
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": first time opened, set current tab to print");
        // BBS: open/close tab
        //m_current_tab = m_tab_print;
        set_active_tab(m_tab_print ? m_tab_print : m_tab_filament);
    }
    Tab* cur_tab = dynamic_cast<Tab *> (m_current_tab);
    if (cur_tab)
        cur_tab->OnActivate();
}

void ParamsPanel::OnToggled(wxCommandEvent& event)
{
    if (m_mode_region && m_mode_region->GetId() == event.GetId()) {
        MCPParameterDiffWindow::Hide();
        {
            wxWindowUpdateLocker locker(this);
            set_active_tab(nullptr);
        }
#ifdef __WXMSW__
        if (IsShownOnScreen())
            ::RedrawWindow(GetHandle(), nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
#else
        Refresh(false);
#endif
        event.Skip();
        return;
    }

    auto* toggle = dynamic_cast<SwitchButton*>(event.GetEventObject());
    const auto* active_tab = dynamic_cast<const Tab*>(m_current_tab);
    const bool is_tab_toggle = active_tab && toggle == active_tab->m_mode_view;
    if (!toggle || (!is_tab_toggle && event.GetId() != wxID_ABOUT))
        return;

    const bool advanced = toggle->GetValue();
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": Advanced mode toggle to %1%") % advanced;
#ifdef __WXMSW__
    // Keep the frame until all tabs and the optional object view have been laid out.
    auto& sidebar = wxGetApp().sidebar();
    wxWindow* target = sidebar.IsDescendant(toggle) ? &sidebar : nullptr;
    SidebarSnapshot snapshot(target);
    wxWindowUpdateLocker updates;
    if (target)
        updates.Lock(target);
#endif
    Slic3r::GUI::wxGetApp().save_mode(advanced ? comAdvanced : comSimple);

    if (m_mode_region && m_mode_region->GetValue() && m_current_tab) {
        wxWindowUpdateLocker locker(GetParent());
        set_active_tab(m_current_tab);
    }

    m_page_view->Refresh(false);
}

void ParamsPanel::OnToggledImageTooltip(wxCommandEvent& event)
{
    if(m_img_tooltip_panel)
        m_img_tooltip_panel->Show();

    if(m_img_tooltip_sizer)
        m_img_tooltip_sizer->Show(true);

    if(m_btn_show_img_tooltip)
        m_btn_show_img_tooltip->Hide();

    if(m_left_sizer) {
        m_left_sizer->Layout();
    }
}

// This is special, DO NOT call it from outer except from Tab
void ParamsPanel::set_active_tab(wxPanel* tab)
{
    Tab* cur_tab = dynamic_cast<Tab *> (tab);

    if (cur_tab == nullptr) {
        if (!m_mode_region->GetValue()) {
            cur_tab = (Tab*) m_tab_print;
        } else if (m_tab_print_part && ((TabPrintModel*) m_tab_print_part)->has_model_config()) {
            cur_tab = (Tab*) m_tab_print_part;
        } else if (m_tab_print_layer && ((TabPrintModel*)m_tab_print_layer)->has_model_config()) {
            cur_tab = (Tab*)m_tab_print_layer;
        } else if (m_tab_print_object && ((TabPrintModel*) m_tab_print_object)->has_model_config()) {
            cur_tab = (Tab*) m_tab_print_object;
        } else if (m_tab_print_plate && ((TabPrintPlate*)m_tab_print_plate)->has_model_config()) {
            cur_tab = (Tab*)m_tab_print_plate;
        }
        Show(cur_tab != nullptr);
        // wxGetApp().sidebar().show_object_list(m_mode_region->GetValue());  // the object_list ui has been relayouted
        if (m_top_panel)
            wxGetApp().plater()->get_process_toolbar().on_params_panel_tab_changed(cur_tab);
        if (m_current_tab == cur_tab)
            return;
        if (cur_tab) {
            cur_tab->ensure_page_tree_rebuilt();
            cur_tab->restore_last_select_item();
        }
        return;
    }

    cur_tab->ensure_page_tree_rebuilt();
    m_current_tab = tab;
    on_active_tab_changed();
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": set current to %1%, type=%2%") % cur_tab % cur_tab?cur_tab->type():-1;
    update_mode();

    // BBS: open/close tab
    for (auto t : std::vector<std::pair<wxPanel*, wxStaticLine*>>({
            {m_tab_print, m_staticline_print},
            {m_tab_print_object, m_staticline_print_object},
            {m_tab_print_part, m_staticline_print_part},
            {m_tab_print_layer, nullptr},
            {m_tab_print_plate, nullptr},
            {m_tab_filament, m_staticline_filament},
            {m_tab_printer, m_staticline_printer}})) {
        if (!t.first) continue;
        t.first->Show(tab == t.first);
   /*     m_h_tabbar_printer->Show(tab == m_tab_printer || tab == m_tab_filament);
        m_v_tabbar_printer->Show(tab == m_tab_printer || tab == m_tab_filament);*/
        m_button_save->Show(tab == m_tab_printer || tab == m_tab_filament);
        m_button_save->Show(false);
        //m_button_save_as->Show(tab == m_tab_printer || tab == m_tab_filament);
        m_button_delete->Show((tab == m_tab_printer || tab == m_tab_filament) && cur_tab->m_presets->get_edited_preset().is_user());
        m_button_delete->Show(false);
        m_button_reset->Show(tab == m_tab_printer || tab == m_tab_filament);
        m_button_reset->Show(false);
        if (!t.second) continue;
        t.second->Show(tab == t.first);
        //m_left_sizer->GetItem(t)->SetProportion(tab == t ? 1 : 0);
    }
    m_left_sizer->Layout();
    if (auto dialog = dynamic_cast<wxDialog*>(GetParent())) {
        wxString title = cur_tab->type() == Preset::TYPE_FILAMENT ? _L("Filament settings") : _L("Printer settings");
        dialog->SetTitle(title);
        if (m_preset_editor_title)
            m_preset_editor_title->SetLabel(title);
        refresh_preset_editor_layout();
    }

    auto tab_print = dynamic_cast<Tab *>(m_tab_print);
    if (cur_tab == m_tab_print) {
        if (tab_print)
            tab_print->toggle_line("print_flow_ratio", false);
    } else {
        if (tab_print)
            tab_print->toggle_line("print_flow_ratio", false);
    }
}

bool ParamsPanel::is_active_and_shown_tab(wxPanel* tab)
{
    if (m_current_tab == tab)
        return true;
    else
        return false;
}

void ParamsPanel::on_active_tab_changed()
{
    // Only the main process panel owns the plater toolbar selection.
    if (!m_top_panel)
        return;

    auto* plater = wxGetApp().plater();
    auto& processToolBar = plater->get_process_toolbar();
    auto* frequency_item = processToolBar.get_item(L("Frequent"), false);
    if (frequency_item && m_mode_region) {
        frequency_item->set_visible(m_mode_region->GetValue());
        processToolBar.set_layout_dirty();
    }

    processToolBar.reset_all_items_state_to_normal();

    if (auto* tab_print = dynamic_cast<TabPrint*>(m_current_tab)) {
        if (const Page* active_page = tab_print->get_active_page()) {
            // The plate settings page can hide the toolbar until the next canvas redraw.
            // Restore the active category even while the toolbar is disabled.
            if (auto* item = processToolBar.get_item(active_page->title().ToStdString(), false))
                item->set_state(ProcessBar::GLToolbarItem::Pressed);
        }
    }

    if (auto* canvas = plater->get_current_canvas3D())
        canvas->set_as_dirty();
}

bool ParamsPanel::current_tab_is_plate_settings()
{
    TabPrint* tab_print = dynamic_cast<TabPrint*>(m_current_tab);
    if (tab_print != nullptr) {
        Page* active_page = tab_print->get_active_page();
        if (active_page != nullptr) {
            wxString                   page_title = active_page->title();
            if(page_title == L("Plate Settings")) {
                return true;
            }
        }
    }

    return false;

}

void ParamsPanel::create_image_tooltip_panel()
{
    m_img_tooltip_panel = new ImageTooltipPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize);

    m_img_tooltip_sizer = new wxBoxSizer( wxHORIZONTAL);
    m_img_tooltip_sizer->AddSpacer(FromDIP(10));
    m_img_tooltip_sizer->Add(m_img_tooltip_panel, 1, wxALIGN_CENTER, 0);
    m_img_tooltip_sizer->AddSpacer(FromDIP(10));

    m_btn_show_img_tooltip = new ScalableButton(this, wxID_ANY, wxGetApp().dark_mode() ? "button_show_img_tooltip" : "button_show_img_light",
                                                wxEmptyString, wxDefaultSize, wxDefaultPosition, wxBU_EXACTFIT | wxNO_BORDER, true, 10,
                                                true);
    m_btn_show_img_tooltip->Bind(wxEVT_BUTTON, &ParamsPanel::OnToggledImageTooltip, this);
    m_btn_show_img_tooltip->Hide();
}

wxWindow* ParamsPanel::get_parameter_content_window() const
{
    return m_color_border_box;
}

void ParamsPanel::set_border_panel_color(const wxColour& border_color)
{
    StateColor border_outline_bg(std::pair<wxColour, int>(border_color, StateColor::Enabled),
                                 std::pair<wxColour, int>(border_color, StateColor::Normal));
    if(m_color_border_box)
    {
        m_color_border_box->SetBorderColor(border_outline_bg);
    }
}

void ParamsPanel::update_mode(const int mode)
{
    int app_mode = mode;
    if (mode == -1) {
        app_mode = Slic3r::GUI::wxGetApp().get_mode();
    }
    SwitchButton * mode_view = m_current_tab ? dynamic_cast<Tab*>(m_current_tab)->m_mode_view : nullptr;
    if (mode_view == nullptr) mode_view = m_mode_view;
    if (mode_view == nullptr) return;

    if (!Slic3r::GUI::wxGetApp().app_config->has("user_mode")) {
        if (wxGetApp().app_config->get("role_type") == "0") {
            mode_view->SetValue(false);
        } else {
            mode_view->SetValue(true);
        }
        return;
    }
    //BBS: disable the mode tab and return directly when enable develop mode
    if (app_mode == comDevelop)
    {
        mode_view->Disable();
        return;
    }
    if (!mode_view->IsEnabled())
        mode_view->Enable();

    if (app_mode == comAdvanced)
    {
        mode_view->SetValue(true);
    }
    else
    {
        mode_view->SetValue(false);
    }
}

void ParamsPanel::msw_rescale()
{
    if (m_color_border_box) m_color_border_box->SetBorderWidth(m_process_parameter_area || m_preset_editor_title_bar ? 0 : FromDIP(2));
    if (m_setting_btn) m_setting_btn->msw_rescale();
    if (m_search_btn) m_search_btn->msw_rescale();
    if (m_compare_btn) m_compare_btn->msw_rescale();
    if (m_tips_arrow) m_tips_arrow->msw_rescale();
    if (m_parameter_diff_button)
        rescale_parameter_diff_button(m_parameter_diff_button);

    if (m_preset_type_switch)
        m_preset_type_switch->Rescale();

    if (m_left_sizer) m_left_sizer->SetMinSize(wxSize(36 * em_unit(this), -1));
    if (m_mode_sizer)
        rescale_process_title_controls();
    if (m_mode_region)
        ((SwitchButton* )m_mode_region)->Rescale();
    if (m_mode_view)
        ((SwitchButton* )m_mode_view)->Rescale();
    for (auto tab : {m_tab_print, m_tab_print_plate, m_tab_print_object, m_tab_print_part, m_tab_print_layer, m_tab_filament, m_tab_printer}) {
        if (tab) dynamic_cast<Tab*>(tab)->msw_rescale();
    }
    refresh_preset_editor_theme();
    //((Button*)m_export_to_file)->Rescale();
    //((Button*)m_import_from_file)->Rescale();
}

void ParamsPanel::switch_to_global()
{
    if (get_switch_of_object())
        MCPParameterDiffWindow::Hide();
    {
        wxWindowUpdateLocker locker(this);
        m_mode_region->SetValue(false);
        set_active_tab(nullptr);
    }
#ifdef __WXMSW__
    if (IsShownOnScreen())
        ::RedrawWindow(GetHandle(), nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
#else
    Refresh(false);
#endif
}

void ParamsPanel::switch_to_object(bool with_tips)
{
    if (!get_switch_of_object())
        MCPParameterDiffWindow::Hide();
    {
        wxWindowUpdateLocker locker(this);
        m_mode_region->SetValue(true);
        set_active_tab(nullptr);
    }
#ifdef __WXMSW__
    if (IsShownOnScreen())
        ::RedrawWindow(GetHandle(), nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
#else
    Refresh(false);
#endif
    if (with_tips) {
        m_highlighter.init(std::pair(m_tips_arrow, &m_tips_arror_blink), m_top_panel);
        m_highlighter.blink();
    }
}

bool ParamsPanel::get_switch_of_object()
{
    if (m_mode_region) {
        return m_mode_region->GetValue();
    }
    return false;
}

void ParamsPanel::refreshCurTreeItem(bool isDirty)
{
    wxString cleanItemName = params_panel_remove_dirty_prefix(m_curPreset);
    if (cleanItemName.IsEmpty())
        return;

    wxString itemName = isDirty ? params_panel_dirty_prefix() + cleanItemName : cleanItemName;
    if (itemName == m_curPreset)
        return;

    if (!m_preset_list)
        return;
    int index = m_preset_list->FindPreset(m_curPreset);
    if (index < 0)
        index = m_preset_list->FindPreset(cleanItemName);
    if (index < 0)
        index = m_preset_list->FindPreset(params_panel_dirty_prefix() + cleanItemName);
    if (index < 0)
        index = m_preset_list->GetSelection();

    if (index >= 0) {
        wxString presetLabel = cleanItemName;
        auto preset_it = m_preset_name_by_display.find(m_curPreset);
        if (preset_it == m_preset_name_by_display.end())
            preset_it = m_preset_name_by_display.find(cleanItemName);
        if (preset_it != m_preset_name_by_display.end())
            presetLabel = params_panel_remove_dirty_prefix(preset_it->second);

        m_preset_name_by_display[itemName] = presetLabel;
        m_preset_name_by_display[cleanItemName] = presetLabel;
        m_preset_name_by_display[params_panel_dirty_prefix() + cleanItemName] = presetLabel;
        m_preset_list->Rename(index, itemName);
    }

    m_curPreset = itemName;
    Refresh();
}
void ParamsPanel::notify_object_config_changed()
{
    this->notify_config_changed();

    auto & model = wxGetApp().model();
    bool has_config = false;
    for (auto obj : model.objects) {
        if (!obj->config.empty()) {
            SettingsFactory::Bundle cat_options = SettingsFactory::get_bundle(&obj->config.get(), true);
            if (cat_options.size() > 0) {
                has_config = true;
                break;
            }
        }
        for (auto volume : obj->volumes) {
            if (!volume->config.empty()) {
                SettingsFactory::Bundle cat_options = SettingsFactory::get_bundle(&volume->config.get(), true);
                if (cat_options.size() > 0) {
                    has_config = true;
                    break;
                }
            }
        }
        if (has_config) break;
    }
    if (has_config == m_has_object_config) return;
    m_has_object_config = has_config;
    if (has_config)
        m_mode_region->SetTextColor2(StateColor(std::pair{0xfffffe, (int) StateColor::Checked}, std::pair{wxGetApp().get_label_clr_modified(), 0}));
    else
        m_mode_region->SetTextColor2(StateColor());
    m_mode_region->Rescale();
}

void ParamsPanel::notify_config_changed()
{
    auto* tab = dynamic_cast<Tab*>(m_current_tab);
    const auto* presets = tab ? tab->get_presets() : nullptr;
    const bool is_dirt = presets && presets->get_edited_preset().is_dirty;
    const bool had_dirty_prefix = params_panel_has_dirty_prefix(m_curPreset);
    refreshCurTreeItem(is_dirt);
    if (!is_dirt && had_dirty_prefix && m_ps == PS_SYSTEM) {
        m_curPreset = params_panel_remove_dirty_prefix(m_curPreset);
        filteredData(m_curVentor, m_printerType, 2);
    }
    if (!is_dirt && had_dirty_prefix) {
        CallAfter([this]() {
            if (!m_current_tab)
                return;
            bool is_dirty_later = false;
            if (Tab* tab = dynamic_cast<Tab*>(m_current_tab)) {
                if (PresetCollection* presets = tab->get_presets())
                    is_dirty_later = presets->get_edited_preset().is_dirty;
            }
            const bool had_dirty_prefix_later = params_panel_has_dirty_prefix(m_curPreset);
            refreshCurTreeItem(is_dirty_later);
            if (!is_dirty_later && had_dirty_prefix_later && m_ps == PS_SYSTEM) {
                m_curPreset = params_panel_remove_dirty_prefix(m_curPreset);
                filteredData(m_curVentor, m_printerType, 2);
            }
        });
    }
    
    // m_btn_reset->Enable(is_dirt);  // no need this reset button
}

void ParamsPanel::switch_to_object_if_has_object_configs()
{
    if (m_has_object_config)
        m_mode_region->SetValue(true);
    set_active_tab(nullptr);
}

void ParamsPanel::sys_color_changed()
{
    bool is_dark = wxGetApp().dark_mode();
  //  m_btn_reset->SetBitmap_(is_dark ? "dot" : "undo");    


    //m_mode_view->GetOnImg() = ScalableBitmap(m_mode_view, is_dark ? "advanced_process_dark_checked" : "advanced_process_light_checked", FromDIP(14));
    //m_mode_view->GetOffImg() = ScalableBitmap(m_mode_view, is_dark ? "advanced_process_dark" : "advanced_process_light", FromDIP(14));

    m_compare_btn->SetBitmap_(is_dark ? "compare_dark_default" : "compare_light_default");  
    m_setting_btn->SetBitmap_(process_object_settings_icon(is_dark));

    m_compare_btn->on_sys_color_changed(is_dark);
    m_setting_btn->on_sys_color_changed(is_dark);
    if (m_process_scope_divider)
        m_process_scope_divider->Refresh(false);
    update_settings_panel_backgrounds(this);
    if (m_mode_sizer) {
        rescale_process_title_controls();
        m_top_panel->InvalidateBestSize();
        m_top_panel->Layout();
    } else if (m_title_label) {
        style_settings_heading(*m_title_label);
    }
    if (m_search_btn)
        m_search_btn->msw_rescale();
    if (m_tips_arrow)
        m_tips_arrow->msw_rescale();
    if (m_parameter_diff_button)
        rescale_parameter_diff_button(m_parameter_diff_button);
    if (m_preset_type_switch)
        m_preset_type_switch->Rescale();
    if (m_mode_region)
        m_mode_region->Rescale();
    if (m_mode_view)
        ((SwitchButton*)m_mode_view)->Rescale();
    refresh_preset_editor_theme();
}

void ParamsPanel::show_image_tooltip(wxString text_tooltip,wxString img_path)
{
    if(!m_img_tooltip_panel || !m_img_tooltip_panel->IsShown())
        return;

    m_img_tooltip_panel->SetBackgroundImage(img_path,text_tooltip);

}

void ParamsPanel::on_change_color_mode(bool is_dark)
{
    if (m_parameter_diff_button)
        m_parameter_diff_button->Refresh();
    if(m_img_tooltip_panel)
        m_img_tooltip_panel->on_change_color_mode(is_dark);

    if(m_btn_show_img_tooltip) {
            wxBitmap btn_bitmap = create_scaled_bitmap(is_dark ? "button_show_img_tooltip" : "button_show_img_light", this, 10);
            m_btn_show_img_tooltip->SetBitmap(btn_bitmap);
    }

    if(m_mode_view_box)
    {

    }

}

void ParamsPanel::free_sizers()
{
    if (m_top_sizer)
    {
        m_top_sizer->Clear(false);
        //m_top_sizer = nullptr;
    }

    m_left_sizer = nullptr;
    //m_right_sizer = nullptr;
    m_mode_sizer = nullptr;
    //m_print_sizer = nullptr;
    //m_filament_sizer = nullptr;
    //m_printer_sizer = nullptr;
    m_button_sizer = nullptr;
}

void ParamsPanel::tab_page_relayout()
{
    if(m_img_tooltip_panel)
        m_img_tooltip_panel->Hide();

    if(m_img_tooltip_sizer)
        m_img_tooltip_sizer->Show(false);

    if(m_btn_show_img_tooltip)
        m_btn_show_img_tooltip->Show();

    if(m_left_sizer) {
        m_left_sizer->Layout();
    }

}

void ParamsPanel::delete_subwindows()
{
    if (m_title_label)
    {
        delete m_title_label;
        m_title_label = nullptr;
    }

    if (m_process_scope_divider) {
        delete m_process_scope_divider;
        m_process_scope_divider = nullptr;
    }

    if (m_mode_region)
    {
        delete m_mode_region;
        m_mode_region = nullptr;
    }

    if (m_mode_view)
    {
        delete m_mode_view;
        m_mode_view = nullptr;
    }

    if(m_mode_view_box)
    {
        delete m_mode_view_box;
        m_mode_view_box = nullptr;
    }

//     if (m_title_view)
//     {
//         delete m_title_view;
//         m_title_view = nullptr;
//     }

    if (m_search_btn)
    {
        delete m_search_btn;
        m_search_btn = nullptr;
    }

    if (m_staticline_print)
    {
        delete m_staticline_print;
        m_staticline_print = nullptr;
    }

    if (m_staticline_print_part)
    {
        delete m_staticline_print_part;
        m_staticline_print_part = nullptr;
    }

    if (m_staticline_print_object)
    {
        delete m_staticline_print_object;
        m_staticline_print_object = nullptr;
    }

    if (m_staticline_filament)
    {
        delete m_staticline_filament;
        m_staticline_filament = nullptr;
    }

    if (m_staticline_printer)
    {
        delete m_staticline_printer;
        m_staticline_printer = nullptr;
    }

    if (m_export_to_file)
    {
        delete m_export_to_file;
        m_export_to_file = nullptr;
    }

    if (m_import_from_file)
    {
        delete m_import_from_file;
        m_import_from_file = nullptr;
    }

    if (m_page_view)
    {
        delete m_page_view;
        m_page_view = nullptr;
    }

    if(m_img_tooltip_panel)
    {
        delete m_img_tooltip_panel;
        m_img_tooltip_panel = nullptr;
    }

    if(m_btn_show_img_tooltip)
    {
        delete m_btn_show_img_tooltip;
        m_btn_show_img_tooltip = nullptr;
    }

    if(m_img_tooltip_sizer)
    {
        delete m_img_tooltip_sizer;
        m_img_tooltip_sizer = nullptr;
    }

    if(m_color_border_box)
    {
        delete m_color_border_box;      
        m_color_border_box = nullptr;
    }
}
class MyRenderer : public wxDataViewCustomRenderer
{
public:
    MyRenderer(const wxString& varianttype = GetDefaultType(),
        wxDataViewCellMode mode = wxDATAVIEW_CELL_INERT,
        int align = wxDVR_DEFAULT_ALIGNMENT)
        : wxDataViewCustomRenderer(varianttype, mode, align) {}

    virtual bool Render(wxRect rect, wxDC* dc, int state) override
    {
        wxString value;
        if (GetValueAsString(&value))
        {
            if (value == "Special")
            {
                dc->SetBrush(*wxRED_BRUSH);
                dc->SetPen(*wxTRANSPARENT_PEN);
                dc->DrawRectangle(rect);
                dc->SetTextForeground(*wxWHITE);
            }
            else
            {
                dc->SetBrush(*wxWHITE_BRUSH);
                dc->SetPen(*wxTRANSPARENT_PEN);
                dc->DrawRectangle(rect);
                dc->SetTextForeground(*wxBLACK);
            }

            dc->DrawText(value, rect.GetLeft() + 5, rect.GetTop() + 5);
        }
        return true;
    }

    virtual bool GetValueAsString(wxString* value) const
    {
        // 这里需要从数据模型中获取当前项的值
        // 假设我们有一个简单的数据模型，直接返回一个固定的值
        *value = "Normal"; // 你可以根据实际情况从数据模型中获取值
        return true;
    }
    virtual bool SetValue(const wxVariant& value) override
    {
        // 如果需要支持设置值，可以在这里实现
        return true;
    }

    virtual wxSize GetSize() const override
    {
        return wxSize(100, 20); // 返回渲染器的大小
    }

    virtual bool GetValue(wxVariant& value) const
    {
        value = "text";
        return true;
    }

    virtual bool SetValueFromString(const wxString& value)
    {
        // 如果需要支持设置值，可以在这里实现
        return true;
    }
};

ParamsPanel::~ParamsPanel()
{
#if 0
    free_sizers();
    delete m_top_sizer;

    delete_subwindows();
#endif
    // BBS: fix double destruct of OG_CustomCtrl
    Tab* cur_tab = dynamic_cast<Tab*> (m_current_tab);
    if (cur_tab)
        cur_tab->clear_pages();
}

void ParamsPanel::show_preset_details(bool show)
{
    // Navigation lives outside the parameter surface and stays available on an empty list.
    m_color_border_box->Show(show);
    m_preset_empty_message->Show(!show);
    m_bottomBtnsPanel->Show(show);
}

void ParamsPanel::ShowDetialView(bool show)
{
    show_preset_details(show);
    if (show)
        set_active_tab(m_current_tab);
    Layout();
}

void ParamsPanel::ShowDeleteButton(bool show)
{
    //m_button_delete->Show(show);
    //Layout();
}

void ParamsPanel::OnPanelShowInit(const std::string& printer /* = "" */)
{
    Tab* tab = dynamic_cast<Tab*>(get_current_tab());
    if (!tab)
        return;

    Preset& preset = tab->get_presets()->get_edited_preset();

    m_tabbar_ctrl = nullptr;
    if (tab->type() == Preset::Type::TYPE_PRINTER)
    {
        m_ws = WS_PRINTER;
        m_tabbar_ctrl = m_tabbar_printer;
        m_filament_tabCtrl->Hide();
        m_printer_tabCtrl->Show();
       
        m_tab_printer->Show();
        m_tab_filament->Hide();
    }
    else if (tab->type() == Preset::Type::TYPE_FILAMENT)
    {
        m_ws = WS_FILAMENT;
        m_tabbar_ctrl = m_tabbar_filament;
        m_printer_tabCtrl->Hide();
        m_filament_tabCtrl->Show();

        m_tab_printer->Hide();
        m_tab_filament->Show();
    }

    if (m_tabbar_ctrl)
        m_tabbar_ctrl->OnInit(preset);
    m_curNeedShowedPrinter = printer;

    OnParentDialogOpen();
    refresh_preset_editor_layout();

    //initData();
    Refresh();
    Layout();
}

void ParamsPanel::OnPanelShowExit()
{
    Tab* tab = dynamic_cast<Tab*>(get_current_tab());
    if (!tab)
        return;

    if (m_tabbar_ctrl)
        m_tabbar_ctrl->OnExit();

    m_tabbar_ctrl = nullptr;
    m_curNeedShowedPrinter = "";
}

void ParamsPanel::OnParentDialogOpen()
{
    const Preset& preset = m_ws == WS_PRINTER ? wxGetApp().preset_bundle->printers.get_selected_preset()
        : wxGetApp().preset_bundle->filaments.get_selected_preset();

    std::string name = from_u8(preset.label(false)).ToStdString();
    bool user = false;

    if (preset.is_default || preset.is_system)
    {
        user = false;
        m_ps = PS_SYSTEM;
    }
    else if (preset.is_project_embedded)
    {
        user = true;
        m_ps = PS_USER;
    }
    else {
        user = true;
        m_ps = PS_USER;
    }

    m_printerType = _L("ALL");
    m_curVentor = _L("ALL"); //getVendor(preset);
    m_curPreset = params_panel_preset_display_name(preset, m_ws == WS_FILAMENT);
    
    filteredData(m_curVentor, m_printerType);
}

void ParamsPanel::updateItemState()
{
    if (!m_preset_type_switch || !m_preset_empty_message)
        return;

    const bool printer = m_ws == WS_PRINTER;
    const bool has_presets = !m_system_print_list.empty() || !m_user_print_list.empty() ||
        !m_project_print_list.empty();
    const bool show_filters = wxGetApp().app_config->get("role_type") != "0";

    m_preset_filter_row->Show(show_filters);
    show_preset_details(has_presets);

    bool user_presets = m_ps == PS_USER;
    if (m_ps == PS_BASE && has_presets) {
        const auto& bundle = *wxGetApp().preset_bundle;
        const auto& preset = printer ? bundle.printers.get_selected_preset() : bundle.filaments.get_selected_preset();
        user_presets = !preset.is_default && !preset.is_system;
    }
    m_preset_type_switch->SetValue(user_presets);
    m_preset_type_switch->Refresh(false);
    m_btn_save->Show(user_presets);
    m_btn_delete->Show(user_presets);
    m_btn_delete->Enable(printer || (user_presets && m_preset_list->GetSelection() >= 0));
    Layout();
}

void ParamsPanel::onChangedSysAndUser(PageState ps)
{
    if (m_ps == ps)
        return;

    m_ps = ps;
    m_curVentor = _L("ALL");
    m_printerType = _L("ALL");
    filteredData(m_curVentor, m_printerType);
}

void ParamsPanel::onChangedVentor(std::string ventor)
{

}

void ParamsPanel::onChangedPrinterType(std::string printer)
{

}

void ParamsPanel::initData()
{
    //PresetCollection* presetCollection = &(wxGetApp().preset_bundle->filaments);
    //const std::deque<Preset>& presets = presetCollection->get_presets();

    //std::vector<Preset> nonsys_presets;
    //std::vector<Preset> project_embedded_presets;
    //std::vector<Preset> system_presets;
    //std::vector<Preset> preset_descriptions;

    std::deque<Preset> presets;
    size_t count;
    size_t idx_selected;
    if (m_ws == WS_PRINTER)
    {
        count = wxGetApp().preset_bundle->printers.num_default_presets();
        idx_selected = wxGetApp().preset_bundle->printers.get_selected_idx();
        presets = wxGetApp().preset_bundle->printers.get_presets();
    }
    else if(m_ws == WS_FILAMENT)
    {
        count = wxGetApp().preset_bundle->printers.num_default_presets();
        idx_selected = wxGetApp().preset_bundle->printers.get_selected_idx();
        presets = wxGetApp().preset_bundle->filaments.get_presets();
    }

    std::string presetType = std::string();
    std::string ventor = std::string();
    std::string presetName = std::string();
    std::multimap<std::string, Preset> sysPresets;
    std::multimap<std::string, Preset> userPresets;
    for (size_t i = presets.front().is_visible ? 0 : count; i < presets.size(); ++i)
    {
        Preset preset = presets[i];
        if (!preset.is_visible || (!preset.is_compatible && i != idx_selected))
            continue;

        ventor = getVendor(preset);
        presetType = getPresetType(preset);
        presetName = from_u8(preset.label(false)).ToStdString();

        if (preset.is_default || preset.is_system)
        {
            if (presetName != "")
            {
                sysPresets.insert(std::make_pair(presetType, preset));
                m_systemDatas.insert(std::make_pair(ventor, sysPresets));
            }  
        }
        else if (preset.is_project_embedded)
        {

        }
        else {
            if (presetName != "")
            {
                std::multimap<std::string, Preset> presets;
                presets.insert(std::make_pair(presetType, preset));
                m_userDatas.insert(std::make_pair(ventor, presets));
            } 
        }
    }
}

void ParamsPanel::filteredData(wxString choseVentor, wxString chosePrinterType, int changeType/* = 0*/)
{
    m_print_list.clear();
    m_ventor_list.clear();
    m_system_print_list.clear();
    m_user_print_list.clear();
    m_project_print_list.clear();
    m_preset_name_by_display.clear();

    getDatas(m_system_print_list, m_user_print_list, m_project_print_list, m_print_list, m_ventor_list);

    if (changeType < 0 || changeType > 2)
        return;
    {
        wxWindowUpdateLocker locker(this);
        if (changeType == 0)
            updateVentors(m_ventor_list);
        if (changeType <= 1)
            updatePrinters(m_print_list);
        updatePresetsList(m_system_print_list, m_user_print_list, m_project_print_list);
        SelectRowByString(m_curPreset);
        updateItemState();
    }
#ifdef __WXMSW__
    if (IsShownOnScreen())
        ::RedrawWindow(GetHandle(), nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
#else
    Refresh(false);
#endif
}
std::string ParamsPanel::findInherits(const std::string& name, Preset::Type type)
{
    Preset* p = NULL;
    if (type == Preset::TYPE_FILAMENT) {
        p = wxGetApp().preset_bundle->filaments.find_preset(name);
    }
    else if (type == Preset::TYPE_PRINTER) {
        p = wxGetApp().preset_bundle->printers.find_preset(name);
    }

    if (!p)
        return "Custom";

    if (p->vendor)
        return p->vendor->name;

    const ConfigOptionVectorBase* vec = static_cast<const ConfigOptionVectorBase*>(p->config.option("filament_vendor"));
    if (!vec) {
        auto inherits = p->inherits();
        if (!inherits.empty())
            return findInherits(inherits, type);
        else
            return "Custom";
    }

    if (vec->is_vector()) {
        auto vendors = vec->vserialize();
        if (vendors.empty())
            return "Custom";
        else
            return vendors[0];
    }
    else
        return vec->serialize();
}


std::string ParamsPanel::getFilamentVendor(const Preset& preset)
{
    //if (preset.vendor)
    //    return preset.vendor->name;

    const ConfigOptionVectorBase* vec = static_cast<const ConfigOptionVectorBase*>(preset.config.option("filament_vendor"));
    if (!vec) {
        auto inherits = preset.inherits();
        if (!inherits.empty())
            return findInherits(inherits, preset.type);
        else
            return "Custom";
    }

    if (vec->is_vector())
    {
        auto vendors = vec->vserialize();
        if (vendors.empty())
            return "Custom";
        else
            return vendors[0];
    }
    else
        return vec->serialize();
}
std::string ParamsPanel::getVendor(const Preset& preset)
{
    if (m_ws == WS_PRINTER)
    {
        if (preset.vendor)
            return preset.vendor->name;

        std::string name = preset.config.opt_string("inherits");
        const std::map<std::string, ProfilePrinter*>& profile_printers = wxGetApp().app_config->get_profile_printers();
        auto iter = profile_printers.find(name);
        if (iter == profile_printers.end())
            return std::string();

        ProfilePrinter* printer = iter->second;
        return printer->vendor;
    }
    else
    {
        std::string filamentVentor = getFilamentVendor(preset);
        return filamentVentor;
    }
}

void ParamsPanel::getDatas(std::vector<wxString>& systemPrintList, std::vector<wxString>& userPrintList, std::vector<wxString>& projectList,
    std::unordered_set<wxString>&  printList, std::unordered_set<wxString>& ventorList)
{
    //PresetCollection* presetCollection = &(wxGetApp().preset_bundle->filaments);
    //const std::deque<Preset>& presets1 = presetCollection->get_presets();
    //std::map<std::string, std::vector<Preset const*>> filament_list = wxGetApp().preset_bundle->filaments.get_filament_presets();
    //size_t pSize = presets1.size();
    std::string res = wxGetApp().app_config->get("role_type");
    if (res == "0")
    {
        m_ps = PS_BASE;
    }
    auto* bundle = wxGetApp().preset_bundle;
    auto& collection = m_ws == WS_PRINTER ? bundle->printers : bundle->filaments;
    const auto& presets = collection.get_presets();
    if (presets.empty())
        return;
    const size_t count = collection.num_default_presets();
    const size_t idx_selected = collection.get_selected_idx();
    for (size_t i = presets.front().is_visible ? 0 : count; i < presets.size(); ++i) {
        const Preset& preset = presets[i];

        if (!preset_visible_in_editor(preset, m_curNeedShowedPrinter, i == idx_selected))
            continue;

        wxString ventor = from_u8(getVendor(preset));
        wxString presetType = from_u8(getPresetType(preset));
        wxString itemName = params_panel_preset_display_name(preset, m_ws == WS_FILAMENT);
        m_preset_name_by_display[itemName] = from_u8(preset.label(true));


        if (preset.is_default || preset.is_system)
        {
            if ((m_ps == PS_SYSTEM || m_ps == PS_BASE))
            {
                if (ventor != "")
                    ventorList.insert(ventor);

                wxString firstValue;
                for (const auto& data : ventorList)
                {
                    firstValue = data;
                    break;
                }
                
                m_curVentor = m_curVentor == "" ? firstValue : m_curVentor;

                if (presetType != "" && ventor == m_curVentor || m_curVentor == _L("ALL"))
                    printList.insert(presetType);

                wxString firstType;
                for (const auto& data : printList)
                {
                    firstType = data;
                    break;
                }
                m_printerType = m_printerType == "" ? firstType : m_printerType;

                if (ventor == m_curVentor || m_curVentor == _L("ALL") || res == "0")
                {
                    if (presetType == m_printerType || m_printerType == _L("ALL"))
                    {
                        systemPrintList.push_back(itemName);
                    }
                }
            }
        }
        else {
            if (m_ps == PS_USER || m_ps == PS_BASE)
            {
                if (ventor != "")
                    ventorList.insert(ventor);

                wxString firstValue;
                for (const auto& data : ventorList)
                {
                    firstValue = data;
                    break;
                }

                m_curVentor = m_curVentor == "" ? firstValue : m_curVentor;

                if (presetType != "" && ventor == m_curVentor || m_curVentor == _L("ALL"))
                    printList.insert(presetType);
                
                std::string firstType;
                for (const auto& data : printList)
                {
                    firstValue = data;
                    break;
                }

                m_printerType = m_printerType == "" ? firstValue : m_printerType;

                if (ventor == m_curVentor || m_curVentor == _L("ALL") || res == "0")
                {
                    if (presetType == m_printerType || m_printerType == _L("ALL"))
                    {
                        if (preset.is_project_embedded)
                        {
                            projectList.push_back(itemName);
                        }
                        else {
                            userPrintList.push_back(itemName);
                        }
                       
                    }
                }
                /*if (((presetType == m_printerType && ventor == m_curVentor )|| res == "0" || m_printerType == _L("ALL")))
                    userPrintList.push_back(itemName);*/
            }
        }
    }
}

void ParamsPanel::updateVentors(const std::unordered_set<wxString>& ventors)
{
    if (m_ws == WS_PRINTER)
    {
        TabPrinter* tp = dynamic_cast<TabPrinter*>(m_tab_printer);
        if (tp)
        {
            tp->updateVentorList(ventors, _L("ALL"));
        }
    }
    else 
    {
        TabFilament* tf = dynamic_cast<TabFilament*>(m_tab_filament);
        if (tf)
        {
            tf->updateVentorList(ventors, m_curVentor);
        }
    }
}

void ParamsPanel::updatePrinters(const std::unordered_set<wxString>& printers)
{
    if (m_ws == WS_PRINTER)
    {
        TabPrinter* tp = dynamic_cast<TabPrinter*>(m_tab_printer);
        if (tp)
        {
            tp->updatePrintList(printers, _L("ALL"));
        }
    }
    else
    {
        TabFilament* tf = dynamic_cast<TabFilament*>(m_tab_filament);
        if (tf)
        {
            tf->updatePrintList(printers, m_printerType);
        }
    }
}

void ParamsPanel::updatePresetsList(const std::vector<wxString>& systemList, const std::vector<wxString>& userList,
    const std::vector<wxString>& projectList)
{
    if (!m_preset_list)
        return;
    m_preset_list->ReplaceRows(systemList, userList, projectList);
}

void ParamsPanel::setCurVentor(const std::string& curVentor)
{
    if (m_curVentor == curVentor)
        return;
    m_curVentor = curVentor;
    m_printerType = _L("ALL");
    filteredData(m_curVentor, m_printerType, 1);
}

void ParamsPanel::setCurType(const std::string& curType)
{
    if (m_printerType == curType)
        return;
    m_printerType = curType;
    filteredData(m_curVentor, m_printerType, 2);
}

std::string ParamsPanel::getPresetType(const Preset& preset)
{
    std::string presetType;
    if (m_ws == WS_PRINTER)
    {
        if (const auto* model = preset.config.option<ConfigOptionString>("printer_model"))
            presetType = model->value;
    }
    else if(m_ws == WS_FILAMENT)
    {
        PresetBundle* preset_bundle = wxGetApp().preset_bundle;
        Preset* inherit_preset = nullptr;
        const auto* inherit = dynamic_cast<const ConfigOptionString*>(preset.config.option(BBL_JSON_KEY_INHERITS));
        if (inherit && !inherit->value.empty()) {
            std::string inherits_value = inherit->value;
            inherit_preset = preset_bundle->filaments.find_preset(inherits_value, false, true);
        }

        const ConfigOptionStrings* filament_types;
        if (!inherit_preset) {
            filament_types = dynamic_cast<const ConfigOptionStrings*>(preset.config.option("filament_type"));
        }
        else {
            filament_types = dynamic_cast<ConfigOptionStrings*>(inherit_preset->config.option("filament_type"));
        }

        //if (filament_types && filament_types->values.empty()) continue;
        if (filament_types && filament_types->size() > 0)
            presetType = filament_types->values[0];
        else
            presetType = std::string();
    }
    return presetType;
}
bool ParamsPanel::SelectRowByString(const wxString& text)
{
    if (!m_preset_list)
        return false;
    const int index = m_preset_list->FindPreset(text);
    m_preset_list->Select(index);
    return index >= 0;
}

std::vector<std::string> ParamsPanel::filterVentor()
{
    std::set<std::string> ventors;
    std::set<std::string> sysKeys;
    for (const auto& pair : m_systemDatas) {
        sysKeys.insert(pair.first);
    }

    std::set<std::string> userKeys;
    for (const auto& pair : m_userDatas) {
        userKeys.insert(pair.first);
    }

    if (m_ps == PS_SYSTEM)
    {
        ventors = sysKeys;
    }
    else if (m_ps == PS_USER)
    {
        ventors = userKeys;
    }
    else if (m_ps == PS_BASE)
    {
        ventors.insert(sysKeys.begin(), sysKeys.end());
        ventors.insert(userKeys.begin(), userKeys.end());
    }

    std::vector<std::string> res;
    for (const auto& pair : ventors) {
        res.push_back(pair);
    }

    return res;
}

std::vector<std::string> ParamsPanel::filterPresetType(const std::string& vector)
{
    std::vector<std::multimap<std::string, Preset>> result;
    auto range = m_userDatas.equal_range(vector);
    for (auto it = range.first; it != range.second; ++it) {
        result.push_back(it->second);
    }
    return std::vector<std::string>();
}

void ParamsPanel::OnSelectName(const wxString& name)
{
    if (!m_tabbar_ctrl)
        return;

    m_tabbar_ctrl->OnSelectName(name);
}

void ParamsPanel::OnSelectPrinterWildVendorModel()
{
    m_tabbar_printer->OnSelectWildVendorModel();
}
void ParamsPanel::OnSelectPrinterWildVendor()
{
    m_tabbar_printer->OnSelectWildVendor();
}
void ParamsPanel::OnSelectPrinterVendor(const wxString& vendor)
{
    m_tabbar_printer->OnSelectVendor(vendor);
}
void ParamsPanel::OnSelectPrinterWildModel(const wxString& vendor)
{
    m_tabbar_printer->OnSelectWildModel(vendor);
}
void ParamsPanel::OnSelectPrinterVendorModel(const wxString& vendor, const wxString& model)
{
    m_tabbar_printer->OnSelectVendorModel(vendor, model);
}
void ParamsPanel::OnSelectPrinterName(const wxString& name)
{
    m_tabbar_printer->OnSelectName(name);
}

void ParamsPanel::layoutPrinterAndFilament()
{
    bool is_dark = wxGetApp().dark_mode();
    wxBoxSizer* buttons_sizer = new wxBoxSizer(wxHORIZONTAL);

    int em = em_unit(this);
    StateColor text_color = StateColor(std::pair{ is_dark ? wxColour(254, 254, 254) : wxColour(0,0,0), (int)StateColor::Normal });
    StateColor bg_color = StateColor(std::pair{ wxColour(23, 204, 95), (int)StateColor::Hovered },
        std::pair{ is_dark ? wxColour(110, 110, 115) : wxColour(214, 214, 220), (int)StateColor::Normal });


    //main_sizer->Add(sizer, 1, wxEXPAND | wxALL, FromDIP(10));
    //main_sizer->Add(tmp_sizer, 1, wxEXPAND | wxALL, FromDIP(10));
    //
    m_color_border_box->SetSizer(m_tmp_sizer);
    //m_color_border_box->SetBackgroundColour(wxColour(0, 255, 0));
  
    if (m_mode_region)
        m_mode_region->Bind(wxEVT_TOGGLEBUTTON, &ParamsPanel::OnToggled, this);
    if (m_mode_view)
        m_mode_view->Bind(wxEVT_TOGGLEBUTTON, &ParamsPanel::OnToggled, this);
    Bind(wxEVT_TOGGLEBUTTON, &ParamsPanel::OnToggled, this); // For Tab's mode switch
    //Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { wxGetApp().plater()->search(false); }, wxID_FIND);
    //m_export_to_file->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { wxGetApp().mainframe->export_config(); });
    //m_import_from_file->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { wxGetApp().mainframe->load_config_file(); });

   /* m_h_tabbar_printer = new HTabbarPrinter(this, Preset::Type::TYPE_PRINTER, wxGetApp().preset_bundle);
    m_v_tabbar_printer = new VTabbarPrinter(this, Preset::Type::TYPE_PRINTER, wxGetApp().preset_bundle);*/

    //m_tabbar_printer = new TabbarCtrlPrinter(this, m_h_tabbar_printer, m_v_tabbar_printer, wxGetApp().preset_bundle);
    //m_tabbar_filament = new TabbarCtrlFilament(this, m_h_tabbar_printer, m_v_tabbar_printer, wxGetApp().preset_bundle);

    StateColor btn_bg_white(std::pair<wxColour, int>(wxColour(206, 206, 206), StateColor::Pressed),
        std::pair<wxColour, int>(wxColour(238, 238, 238), StateColor::Hovered),
        std::pair<wxColour, int>(*wxWHITE, StateColor::Normal));
    {
        m_button_save = new Button(this, _L("Save"));
        m_button_save->SetBackgroundColor(btn_bg_white);
        m_button_save->SetBorderColor(wxColour(38, 46, 48));
        //m_button_save->SetTextColor(wxColour(0xFFFFFE));
        m_button_save->SetFont(Label::Body_12);
        m_button_save->SetSize(wxSize(FromDIP(58), FromDIP(24)));
        m_button_save->SetMinSize(wxSize(FromDIP(58), FromDIP(24)));
        m_button_save->SetCornerRadius(FromDIP(12));
    }
    {
        //m_button_save_as = new Button(this, _L("Save as"));
        //m_button_save_as->SetBackgroundColor(btn_bg_white);
        //m_button_save_as->SetBorderColor(wxColour(38, 46, 48));
        ////m_button_save_as->SetTextColor(wxColour(0xFFFFFE));
        //m_button_save_as->SetFont(Label::Body_12);
        //m_button_save_as->SetSize(wxSize(FromDIP(58), FromDIP(24)));
        //m_button_save_as->SetMinSize(wxSize(FromDIP(58), FromDIP(24)));
        //m_button_save_as->SetCornerRadius(FromDIP(12));
    }
    {
        m_button_delete = new Button(this, _L("Delete"));
        m_button_delete->SetBackgroundColor(btn_bg_white);
        m_button_delete->SetBorderColor(wxColour(38, 46, 48));
        //m_button_delete->SetTextColor(wxColour(0xFFFFFE));
        m_button_delete->SetFont(Label::Body_12);
        m_button_delete->SetSize(wxSize(FromDIP(58), FromDIP(24)));
        m_button_delete->SetMinSize(wxSize(FromDIP(58), FromDIP(24)));
        m_button_delete->SetCornerRadius(FromDIP(12));
    }
    {
        m_button_reset = new Button(this, _L("Reset"));
        m_button_reset->SetBackgroundColor(btn_bg_white);
        m_button_reset->SetBorderColor(wxColour(38, 46, 48));
        //m_button_reset->SetTextColor(wxColour(0xFFFFFE));
        m_button_reset->SetFont(Label::Body_12);
        m_button_reset->SetSize(wxSize(FromDIP(58), FromDIP(24)));
        m_button_reset->SetMinSize(wxSize(FromDIP(58), FromDIP(24)));
        m_button_reset->SetCornerRadius(FromDIP(12));
    }

    m_button_save->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e)
        {
            if (!m_current_tab)
                return;

            Tab* cur_tab = dynamic_cast<Tab*> (m_current_tab);
            cur_tab->save_preset();
            OnPanelShowInit();
        }));

    m_button_delete->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e)
        {
            if (!m_current_tab)
                return;

            Tab* cur_tab = dynamic_cast<Tab*> (m_current_tab);
            cur_tab->delete_preset();
            OnPanelShowInit();
        }));

    //m_button_save_as->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e)
    //    {
    //        if (!m_current_tab)
    //            return;

    //        Tab* cur_tab = dynamic_cast<Tab*> (m_current_tab);
    //        cur_tab->save_preset();
    //    }));

    m_button_reset->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e)
        {
            if (!m_current_tab)
                return;

            Tab* cur_tab = dynamic_cast<Tab*> (m_current_tab);
            cur_tab->on_roll_back_value();
        }));
}

void ParamsPanel::layoutOther()
{
    bool is_dark = wxGetApp().dark_mode();
    m_color_border_box->SetSizer(m_tmp_sizer);

    if (m_mode_region)
        m_mode_region->Bind(wxEVT_TOGGLEBUTTON, &ParamsPanel::OnToggled, this);
    if (m_mode_view)
        m_mode_view->Bind(wxEVT_TOGGLEBUTTON, &ParamsPanel::OnToggled, this);
    Bind(wxEVT_TOGGLEBUTTON, &ParamsPanel::OnToggled, this); // For Tab's mode switch
    //Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { wxGetApp().plater()->search(false); }, wxID_FIND);
    //m_export_to_file->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { wxGetApp().mainframe->export_config(); });
    //m_import_from_file->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { wxGetApp().mainframe->load_config_file(); });

    m_h_tabbar_printer = nullptr;//new HTabbarPrinter(this, Preset::Type::TYPE_PRINTER, wxGetApp().preset_bundle);
    m_v_tabbar_printer = nullptr;//new VTabbarPrinter(this, Preset::Type::TYPE_PRINTER, wxGetApp().preset_bundle);

    m_tabbar_printer  = nullptr;//new TabbarCtrlPrinter(this, m_h_tabbar_printer, m_v_tabbar_printer, wxGetApp().preset_bundle);
    m_tabbar_filament = nullptr;//new TabbarCtrlFilament(this, m_h_tabbar_printer, m_v_tabbar_printer, wxGetApp().preset_bundle);

    StateColor btn_bg_white(std::pair<wxColour, int>(wxColour(206, 206, 206), StateColor::Pressed),
        std::pair<wxColour, int>(wxColour(238, 238, 238), StateColor::Hovered),
        std::pair<wxColour, int>(*wxWHITE, StateColor::Normal));
    {
        m_button_save = new Button(this, _L("Save"));
        m_button_save->SetBackgroundColor(btn_bg_white);
        m_button_save->SetBorderColor(wxColour(38, 46, 48));
        //m_button_save->SetTextColor(wxColour(0xFFFFFE));
        m_button_save->SetFont(Label::Body_12);
        m_button_save->SetSize(wxSize(FromDIP(58), FromDIP(24)));
        m_button_save->SetMinSize(wxSize(FromDIP(58), FromDIP(24)));
        m_button_save->SetCornerRadius(FromDIP(12));
    }
    {
        //m_button_save_as = new Button(this, _L("Save as"));
        //m_button_save_as->SetBackgroundColor(btn_bg_white);
        //m_button_save_as->SetBorderColor(wxColour(38, 46, 48));
        ////m_button_save_as->SetTextColor(wxColour(0xFFFFFE));
        //m_button_save_as->SetFont(Label::Body_12);
        //m_button_save_as->SetSize(wxSize(FromDIP(58), FromDIP(24)));
        //m_button_save_as->SetMinSize(wxSize(FromDIP(58), FromDIP(24)));
        //m_button_save_as->SetCornerRadius(FromDIP(12));
    }
    {
        m_button_delete = new Button(this, _L("Delete"));
        m_button_delete->SetBackgroundColor(btn_bg_white);
        m_button_delete->SetBorderColor(wxColour(38, 46, 48));
        //m_button_delete->SetTextColor(wxColour(0xFFFFFE));
        m_button_delete->SetFont(Label::Body_12);
        m_button_delete->SetSize(wxSize(FromDIP(58), FromDIP(24)));
        m_button_delete->SetMinSize(wxSize(FromDIP(58), FromDIP(24)));
        m_button_delete->SetCornerRadius(FromDIP(12));
    }
    {
        m_button_reset = new Button(this, _L("Reset"));
        m_button_reset->SetBackgroundColor(btn_bg_white);
        m_button_reset->SetBorderColor(wxColour(38, 46, 48));
        //m_button_reset->SetTextColor(wxColour(0xFFFFFE));
        m_button_reset->SetFont(Label::Body_12);
        m_button_reset->SetSize(wxSize(FromDIP(58), FromDIP(24)));
        m_button_reset->SetMinSize(wxSize(FromDIP(58), FromDIP(24)));
        m_button_reset->SetCornerRadius(FromDIP(12));
    }

    m_button_save->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e)
        {
            if (!m_current_tab)
                return;

            Tab* cur_tab = dynamic_cast<Tab*> (m_current_tab);
            cur_tab->save_preset();
            OnPanelShowInit();
        }));

    m_button_delete->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e)
        {
            if (!m_current_tab)
                return;

            Tab* cur_tab = dynamic_cast<Tab*> (m_current_tab);
            cur_tab->delete_preset();
            OnPanelShowInit();
        }));

    //m_button_save_as->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e)
    //    {
    //        if (!m_current_tab)
    //            return;

    //        Tab* cur_tab = dynamic_cast<Tab*> (m_current_tab);
    //        cur_tab->save_preset();
    //    }));

    m_button_reset->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e)
        {
            if (!m_current_tab)
                return;

            Tab* cur_tab = dynamic_cast<Tab*> (m_current_tab);
            cur_tab->on_roll_back_value();
        }));
}

ProcessParamsPanel::ProcessParamsPanel(wxWindow* parent, wxWindowID id, const wxPoint& pos,
    const wxSize& size, long style, const wxString& type)
    :ParamsPanel(parent, id, pos, size, style, type)
{

}

ProcessParamsPanel::~ProcessParamsPanel()
{

}

void ProcessParamsPanel::create_layout()
{
    layoutOther();
    create_layout_process();
}

} // GUI
} // Slic3r
