#include "PopupWindow.hpp"
#include "PopupListStyle.hpp"
#include "DialogWindow.hpp"

#include "../BitmapCache.hpp"

#ifdef __WXGTK3__
#include "../LinuxDisplayBackend.hpp"
#include <gtk/gtk.h>
#endif

#include <algorithm>

#include <wx/control.h>
#include <wx/dcgraph.h>
#include <wx/dcmemory.h>
#include <wx/image.h>
#include <wx/region.h>

static wxWindow *GetTopParent(wxWindow *pWindow)
{
    wxWindow *pWin = pWindow;
    while (pWin->GetParent()) {
        pWin = pWin->GetParent();
        if (auto top = dynamic_cast<wxNonOwnedWindow*>(pWin))
            return top;
    }
    return pWin;
}

bool PopupWindow::Create(wxWindow *parent, int style)
{
    if (!wxPopupTransientWindow::Create(parent, style))
        return false;
    Bind(wxEVT_SHOW, [this, styled = false](wxShowEvent& event) mutable {
        if (event.IsShown() && !styled) {
            styled = true;
            Slic3r::GUI::DialogStyle::StyleContent(*this);
        }
        event.Skip();
    });
#if defined(__WXGTK__) || defined(__WXOSX__)
    GetTopParent(parent)->Bind(wxEVT_ACTIVATE, &PopupWindow::topWindowActiavate, this);
#endif
    return true;
}

PopupWindow::~PopupWindow()
{
#if defined(__WXGTK__) || defined(__WXOSX__)
    GetTopParent(this)->Unbind(wxEVT_ACTIVATE, &PopupWindow::topWindowActiavate, this);
#endif
}

#if defined(__WXGTK__) || defined(__WXOSX__)
void PopupWindow::topWindowActiavate(wxActivateEvent &event)
{
    event.Skip();
    if (!event.GetActive() && IsShown() && ShouldDismissOnTopWindowDeactivate())
        DismissAndNotify();
}
#endif

namespace Slic3r::GUI {

void fill_nozzle_rounded_rect(wxGraphicsContext &graphics, const wxRect &rect,
                                    const wxColour &color, int radius)
{
    if (rect.IsEmpty()) return;

    // wxGCDC enables half-pixel offsets for odd-width pens. Filled surfaces use
    // pixel edges, so applying that offset would clip their right and bottom edges.
    const bool offset_enabled = graphics.OffsetEnabled();
    graphics.DisableOffset();
    auto path = graphics.CreatePath();
    path.AddRoundedRectangle(rect.x, rect.y, rect.width, rect.height, radius);
    graphics.SetBrush(wxBrush(color));
    graphics.FillPath(path);
    graphics.EnableOffset(offset_enabled);
}

void paint_nozzle_rounded_surface(wxGCDC &dc, const wxRect &rect, const wxColour &fill,
                                         const wxColour &border, int stroke, int radius)
{
    auto *graphics = dc.GetGraphicsContext();
    if (graphics == nullptr) return;

    graphics->PushState();
    wxRect inner = rect;
    if (border.IsOk() && stroke > 0) {
        // Both fills stay inside the native window, including the bottom and right edges.
        fill_nozzle_rounded_rect(*graphics, rect, border, radius);
        inner.Deflate(stroke);
        radius = std::max(0, radius - stroke);
    }
    fill_nozzle_rounded_rect(*graphics, inner, fill, radius);
    graphics->PopState();
}

void NozzleMenuLayout::position(const wxWindow &dpi, const wxRect &anchor, const wxRect &work,
              const std::vector<int> &type_counts, bool show_empty, NozzleMenuAnchor placement,
              int diameter_label_width, int type_label_width)
{
    padding = dpi.FromDIP(4);
    row_height = std::max(dpi.FromDIP(26), dpi.GetCharHeight() + dpi.FromDIP(6));
    panel_gap = dpi.FromDIP(2);
    panel_radius = dpi.FromDIP(PopupListStyle::frame_radius);
    row_radius = dpi.FromDIP(4);
    stroke = dpi.FromDIP(1);
    diameter_text_inset = dpi.FromDIP(20);
    type_text_inset = dpi.FromDIP(18);
    mark_inset = dpi.FromDIP(4);
    arrow_height = dpi.FromDIP(18);
    // Match the icon gutters and text rectangles used by NozzleMenuPainter::row.
    const int common = 2 * padding + diameter_text_inset + dpi.FromDIP(2);
    type_width = std::min(work.width / 2, type_label_width + common + mark_inset);
    scale = dpi.FromDIP(16) / 16.0;

    const int main_width = std::min(work.width - type_width - panel_gap, diameter_label_width + common + type_text_inset);
    const int width = main_width + panel_gap + type_width;
    const bool below = placement == NozzleMenuAnchor::BelowTrigger;
    const int right = work.x + work.width;
    const int bottom = work.y + work.height;
    const int anchor_x = below ? anchor.x : anchor.GetRight() + 1;
    types_on_right = anchor_x + width <= right;
    const int menu_offset = types_on_right ? 0 : type_width + panel_gap;
    const int main_height = panel_height(int(type_counts.size()) + int(show_empty));
    int wanted_height = main_height;
    int minimum_height = main_height;
    for (size_t row = 0; row < type_counts.size(); ++row) {
        const int height = panel_height(type_counts[row]);
        minimum_height = std::max(minimum_height, height);
        wanted_height = std::max(wanted_height, type_top(int(row)) + height);
    }

    const int x = std::clamp(anchor_x - menu_offset, work.x, std::max(work.x, right - width));
    int y = anchor.y;
    if (below) {
        y = anchor.GetBottom() + 1;
        if (y + wanted_height > bottom && anchor.y - wanted_height >= work.y)
            y = anchor.y - wanted_height;
    }
    y = std::clamp(y, work.y, std::max(work.y, bottom - minimum_height));
    bounds = wxRect(x, y, width, std::min(wanted_height, std::max(main_height, bottom - y)));
    diameters = wxRect(menu_offset, 0, main_width, main_height);
}

wxRect NozzleMenuLayout::type_panel(int diameter, int count) const
{
    if (diameter < 0 || count <= 0) return {};
    const int x = types_on_right ? diameters.width + panel_gap : 0;
    const int height = panel_height(count);
    const int y = std::min(type_top(diameter), std::max(0, bounds.height - height));
    return wxRect(x, y, type_width, height);
}

wxRect NozzleMenuLayout::type_bridge(int diameter, const wxRect &types) const
{
    if (types.IsEmpty()) return {};

    const wxRect row = item_rect(diameters, diameter);
    // Include the padding beyond the diameter item so the pointer can reach the submenu.
    const int left = types_on_right ? row.GetRight() + 1 : types.GetRight() + 1;
    const int right = types_on_right ? types.GetLeft() - 1 : row.GetLeft() - 1;
    const int top = std::max(diameters.GetTop(), types.GetTop()) + panel_radius;
    const int bottom = std::min(diameters.GetBottom(), types.GetBottom()) - panel_radius;
    return wxRect(left, top, right - left + 1, std::max(0, bottom - top + 1));
}

wxRect NozzleMenuLayout::item_rect(const wxRect &panel, int row) const
{
    return wxRect(panel.x + padding, panel.y + padding + row * row_height, panel.width - 2 * padding, row_height);
}

int NozzleMenuLayout::hit(const wxRect &panel, int count, const wxPoint &pos) const
{
    if (count <= 0 || !panel.Contains(pos)) return -1;
    const int y = pos.y - panel.y - padding;
    if (y < 0) return -1;
    const int row = y / row_height;
    return row < count && item_rect(panel, row).Contains(pos) ? row : -1;
}

void NozzleMenuLayout::shape(wxPopupWindow &window, const wxRect &types, const wxRect &bridge) const
{
    wxBitmap mask(bounds.width, bounds.height, 24);
    if (!mask.IsOk()) return;
    wxMemoryDC dc(mask);
    dc.SetBackground(*wxBLACK_BRUSH);
    dc.Clear();
    {
        wxGCDC shaped(dc);
        auto *graphics = shaped.GetGraphicsContext();
        if (graphics == nullptr) return;
        fill_nozzle_rounded_rect(*graphics, diameters, *wxWHITE, panel_radius);
        fill_nozzle_rounded_rect(*graphics, types, *wxWHITE, panel_radius);
    }
    if (!bridge.IsEmpty()) {
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.SetBrush(*wxWHITE_BRUSH);
        dc.DrawRectangle(bridge);
    }
    dc.SelectObject(wxNullBitmap);
    // Keep the gap next to the active row inside the window for mouse movement.
    const wxRegion region(mask, *wxBLACK);
#ifdef __WXGTK3__
    if (is_running_on_wayland()) {
        // A visual shape clips the next repaint to the new submenu, leaving
        // the previous rows on the Wayland surface. Restrict only input.
        GtkWidget *widget = window.GetHandle();
        if (!gtk_widget_get_realized(widget)) {
            gtk_widget_set_app_paintable(widget, TRUE);
            if (auto *visual = gdk_screen_get_rgba_visual(gtk_widget_get_screen(widget)))
                gtk_widget_set_visual(widget, visual);
        }
        gtk_widget_input_shape_combine_region(widget, region.GetRegion());
        return;
    }
#endif
    window.SetShape(region);
}

int NozzleMenuLayout::panel_height(int count) const
{ return 2 * padding + count * row_height; }

int NozzleMenuLayout::type_top(int diameter) const
{ return padding + diameter * row_height; }

wxColour nozzle_menu_background(bool is_dark)
{
    return is_dark ? wxColour("#2D323A") : wxColour("#FBFBFD");
}

static const wxBitmap *nozzle_submenu_arrow(int height, const wxColour &color, bool points_right)
{
    static BitmapCache cache;
    const std::string key = "nozzle_submenu_arrow-" + std::to_string(height) +
        color.GetAsString(wxC2S_HTML_SYNTAX).ToStdString() + (points_right ? "-right" : "-left");
    if (const auto *bitmap = cache.find(key))
        return bitmap;

    const auto *source = cache.load_svg("nozzle_submenu_arrow", 0, height);
    if (!source || !source->IsOk())
        return nullptr;

    wxImage image = source->ConvertToImage();
    if (!image.IsOk())
        return nullptr;
    if (!points_right)
        image = image.Mirror();
    image.SetRGB(wxRect(wxPoint(), image.GetSize()), color.Red(), color.Green(), color.Blue());
    wxBitmap bitmap(image);
    bitmap.SetScaleFactor(source->GetScaleFactor());
    return cache.insert(key, bitmap);
}

NozzleMenuPainter::NozzleMenuPainter(wxGCDC &dc, const NozzleMenuLayout &layout, bool is_dark)
    : m_dc(dc), m_layout(layout), m_dark(is_dark),
      m_background(nozzle_menu_background(is_dark)),
      m_border(is_dark ? "#4F5966" : "#C5D1DC"),
      m_text(PopupListStyle::TextColour()),
      m_disabled(is_dark ? "#7C8794" : "#9199A6"),
      m_accent("#1FCA63"),
      m_accent_fill(PopupListStyle::SelectionColour()),
      m_hover(PopupListStyle::HoverColour()),
      m_arrow_color(is_dark ? wxColour("#FFFFFF") : m_text)
{
#ifdef __WXGTK3__
    if (is_running_on_wayland()) {
        auto *gc = dc.GetGraphicsContext();
        if (!gc) return;
        gc->PushState();
        gc->DisableOffset();
        gc->SetCompositionMode(wxCOMPOSITION_CLEAR);
        gc->SetPen(*wxTRANSPARENT_PEN);
        gc->SetBrush(*wxWHITE_BRUSH);
        gc->DrawRectangle(0, 0, layout.bounds.width, layout.bounds.height);
        gc->PopState();
    }
#endif
}

void NozzleMenuPainter::panel(const wxRect &rect)
{
    auto* gc = m_dc.GetGraphicsContext();
    if (!gc || rect.IsEmpty()) return;
    const bool dark = m_dark;
    gc->PushState();
    gc->DisableOffset();
    const auto fill = [&](const wxRect& area, int radius, const wxColour& top, const wxColour& bottom) {
        gc->SetBrush(gc->CreateLinearGradientBrush(0, area.y, 0, area.y + area.height, top, bottom));
        auto path = gc->CreatePath();
        path.AddRoundedRectangle(area.x, area.y, area.width, area.height, radius);
        gc->FillPath(path);
    };
    fill(rect, m_layout.panel_radius, m_border, wxColour(dark ? "#343D49" : "#E4EBF2"));
    wxRect inner = rect;
    inner.Deflate(m_layout.stroke);
    fill(inner, m_layout.panel_radius - m_layout.stroke, m_background, wxColour(dark ? "#20242A" : "#F4F5F9"));
    gc->PopState();
}

void NozzleMenuPainter::row(const wxRect &rect, const wxString &label, NozzleMenuRow kind, bool selected, bool hovered, bool enabled)
{
    const bool submenu = kind == NozzleMenuRow::Diameter;
    if (selected || hovered) {
        wxRect highlight = rect;
        highlight.Deflate(0, m_layout.stroke);
        fill_nozzle_rounded_rect(*m_dc.GetGraphicsContext(), highlight,
            selected ? m_accent_fill : m_hover, m_layout.row_radius);
    }
    const int cy = rect.y + rect.height / 2;
    const int text_inset = m_layout.diameter_text_inset;
    const int right_inset = submenu ? m_layout.type_text_inset : m_layout.mark_inset;
    m_labels.push_back({
        wxRect(rect.x + text_inset, rect.y, rect.width - text_inset - right_inset, rect.height),
        label, !enabled ? m_disabled : selected ? m_accent : m_text
    });

    if (selected) {
        const double unit = m_layout.scale;
        const double x = rect.x + 8.0 * unit;
        const double y = rect.y + rect.height * 0.5;
        auto *graphics = m_dc.GetGraphicsContext();
        auto tick = graphics->CreatePath();
        tick.MoveToPoint(x, y - 0.2 * unit);
        tick.AddLineToPoint(x + 2.7 * unit, y + 2.4 * unit);
        tick.AddLineToPoint(x + 8.2 * unit, y - 3.1 * unit);
        const auto pen = graphics->CreatePen(
            wxGraphicsPenInfo(m_accent, 1.6 * unit).Cap(wxCAP_ROUND).Join(wxJOIN_ROUND));
        graphics->PushState();
        graphics->SetPen(pen);
        graphics->StrokePath(tick);
        graphics->PopState();
    }
    if (submenu) {
        const auto *arrow = nozzle_submenu_arrow(m_layout.arrow_height, enabled ? m_arrow_color : m_disabled,
                                                 m_layout.types_on_right);
        if (arrow) {
            const int x = rect.GetRight() + 1 - arrow->GetScaledWidth();
            m_dc.DrawBitmap(*arrow, x, cy - arrow->GetScaledHeight() / 2, true);
        }
    }
}

void NozzleMenuPainter::draw_labels(wxDC &paint)
{
    // Release the graphics context before drawing text onto the same backing DC.
    m_dc.SetGraphicsContext(nullptr);
    paint.SetBackgroundMode(wxTRANSPARENT);
    for (const auto &label : m_labels) {
        paint.SetTextForeground(label.color);
        const auto fitted = wxControl::Ellipsize(label.text, paint, wxELLIPSIZE_END, label.rect.width);
        paint.DrawLabel(fitted, label.rect, wxALIGN_CENTER_VERTICAL);
    }
}

} // namespace Slic3r::GUI
