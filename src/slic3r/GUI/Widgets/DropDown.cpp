#include "DropDown.hpp"
#include "TextInput.hpp"
#include "PopupListStyle.hpp"
#include "../GUI.hpp"
#include "../GUI_App.hpp"
#ifdef __WXOSX__
#include "slic3r/Utils/MacDarkMode.hpp"
#endif

#include <wx/display.h>
#include <wx/dcbuffer.h>
#include <wx/dcgraph.h>
#include <wx/graphics.h>
#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#endif

#include <algorithm>
#include <cmath>
#include <vector>

#ifdef __WXGTK__
#include <gtk/gtk.h>
#endif

wxDEFINE_EVENT(EVT_DISMISS, wxCommandEvent);

#ifdef __WXMSW__
namespace {

class LayeredPopupBitmap
{
public:
    explicit LayeredPopupBitmap(const wxSize& size) : m_size{size.x, size.y}
    {
        m_dc = ::CreateCompatibleDC(nullptr);
        if (!m_dc)
            return;

        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = size.x;
        info.bmiHeader.biHeight = -size.y;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        m_bitmap = ::CreateDIBSection(m_dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!m_bitmap || !bits)
            return;

        const HGDIOBJ previous = ::SelectObject(m_dc, m_bitmap);
        if (previous && previous != HGDI_ERROR) {
            m_previous = previous;
            m_pixels = static_cast<RGBQUAD*>(bits);
        }
    }

    ~LayeredPopupBitmap()
    {
        if (m_previous)
            ::SelectObject(m_dc, m_previous);
        if (m_dc)
            ::DeleteDC(m_dc);
        if (m_bitmap)
            ::DeleteObject(m_bitmap);
    }

    LayeredPopupBitmap(const LayeredPopupBitmap&) = delete;
    LayeredPopupBitmap& operator=(const LayeredPopupBitmap&) = delete;

    RGBQUAD* pixels() const { return m_pixels; }

    bool copy_from(HDC source) const
    {
        if (!::BitBlt(m_dc, 0, 0, m_size.cx, m_size.cy, source, 0, 0, SRCCOPY))
            return false;
        // Complete pending GDI writes before editing the DIB through its pointer.
        return ::GdiFlush() != FALSE;
    }

    bool present(HWND window, POINT* target = nullptr)
    {
        POINT source{};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        return ::UpdateLayeredWindow(window, nullptr, target, &m_size, m_dc, &source, 0, &blend, ULW_ALPHA) != FALSE;
    }

private:
    HDC m_dc = nullptr;
    HBITMAP m_bitmap = nullptr;
    HGDIOBJ m_previous = nullptr;
    RGBQUAD* m_pixels = nullptr;
    SIZE m_size;
};

} // namespace
#endif

namespace Slic3r::GUI::PopupListStyle {

wxRect Viewport(const wxWindow& dpi, wxSize size, int header_height)
{
    const int inset = dpi.FromDIP(outer_inset);
    return wxRect(0, inset + header_height, size.x, std::max(0, size.y - 2 * inset - header_height));
}

Scrollbar ScrollbarRects(const wxWindow& dpi, const wxRect& viewport, int content_height, int scroll)
{
    if (viewport.height <= 0 || content_height <= viewport.height)
        return {};

    const int width = dpi.FromDIP(scrollbar_width);
    const int x = viewport.GetRight() + 1 - dpi.FromDIP(outer_inset) - width;
    if (width <= 0 || x < viewport.x)
        return {};
    const int thumb_height = std::clamp(int(double(viewport.height) * viewport.height / content_height),
                                       std::min(dpi.FromDIP(24), viewport.height), viewport.height);
    const int travel = viewport.height - thumb_height;
    const int maximum = content_height - viewport.height;
    const int y = viewport.y + int(std::lround(double(std::clamp(scroll, 0, maximum)) * travel / maximum));
    return {wxRect(x, viewport.y, width, viewport.height), wxRect(x, y, width, thumb_height)};
}

wxRect RowBounds(const wxWindow& dpi, const wxRect& viewport, const Scrollbar& scrollbar)
{
    const int inset = dpi.FromDIP(outer_inset);
    const int x = viewport.x + inset;
    const int right = scrollbar.track.IsEmpty() ? viewport.GetRight() + 1 - inset
                                                 : scrollbar.track.x - dpi.FromDIP(scrollbar_gap);
    return wxRect(x, viewport.y, std::max(0, right - x), viewport.height);
}

int ScrollForThumb(const Scrollbar& scrollbar, int content_height, int thumb_top)
{
    const int travel = scrollbar.track.height - scrollbar.thumb.height;
    if (travel <= 0)
        return 0;
    const int y = std::clamp(thumb_top - scrollbar.track.y, 0, travel);
    return int(std::lround(double(y) * (content_height - scrollbar.track.height) / travel));
}

wxFont ListFont(const wxWindow& dpi, wxFont font)
{
#ifdef __WXMSW__
    font.WXAdjustToPPI(dpi.GetDPI());
#else
    wxUnusedVar(dpi);
#endif
    return font;
}

wxColour TextColour() { return wxColour(wxGetApp().dark_mode() ? "#DBDBDB" : "#20232D"); }

wxColour HoverColour(bool pressed)
{
    return wxGetApp().dark_mode() && !pressed ? wxColour(255, 255, 255, 15)
                                               : wxColour(0, 0, 0, pressed ? 26 : 10);
}

wxColour SelectionColour()
{
    return wxColour(31, 202, 99, wxGetApp().dark_mode() ? 36 : 31);
}

void Shape(wxWindow& window, double radius)
{
#ifdef __WXMSW__
    const wxSize size = window.GetClientSize();
    if (size.x <= 0 || size.y <= 0 || !window.GetHandle())
        return;
    const int diameter = std::min({int(std::lround(2 * radius)), size.x, size.y});
    HRGN region = diameter > 0 ? ::CreateRoundRectRgn(0, 0, size.x + 1, size.y + 1, diameter, diameter) : nullptr;
    if (!::SetWindowRgn(window.GetHandle(), region, window.IsShownOnScreen()) && region)
        ::DeleteObject(region);
#elif defined(__WXOSX__)
    set_rounded_dialog_window(window.GetHandle(), radius);
#endif
}

void PaintFrame(wxDC& dc, const wxWindow& window, const wxWindow& dpi, double radius,
                const wxColour& fill, const wxColour& border, bool composite_corners)
{
    const bool dark = wxGetApp().dark_mode();
    const wxColour top = fill.IsOk() ? fill : wxColour(dark ? "#2D323A" : "#FBFBFD");
    const wxColour bottom = fill.IsOk() ? fill : wxColour(dark ? "#20242A" : "#F4F5F9");
    const wxColour rim_top = border.IsOk() ? border : wxColour(dark ? "#4F5966" : "#C5D1DC");
    const wxColour rim_bottom = border.IsOk() ? border : wxColour(dark ? "#343D49" : "#E4EBF2");
    const wxSize size = window.GetClientSize();
    if (size.x <= 0 || size.y <= 0)
        return;
#ifdef __WXOSX__
    // The layer installed by Shape clips the outer edge. Extend the rim under
    // that mask so the parent's colour can't bleed into antialiased corners.
    composite_corners = true;
#endif
    const int stroke = std::max(1, dpi.FromDIP(1));
    const auto backdrop = window.GetParent() ? window.GetParent()->GetBackgroundColour() : bottom;
    dc.SetBackground(wxBrush(composite_corners ? rim_top : backdrop));
    dc.Clear();
    const double inner_radius = std::max(0.0, radius - stroke);
    const wxRect interior(stroke, stroke, size.x - 2 * stroke, size.y - 2 * stroke);

    wxBitmap gradient;
    if (!fill.IsOk() && !interior.IsEmpty()) {
        // Keep the dither fixed to the frame and reuse it while the list scrolls.
        struct CachedGradient {
            wxBitmap bitmap;
            double radius = 0.0;
            double scale = 1.0;
        };
        static CachedGradient gradients[2];
        auto& cached = gradients[dark];
        // MSW client coordinates already count physical pixels.
#ifdef __WXMSW__
        constexpr double scale = 1.0;
#else
        const double scale = dc.GetContentScaleFactor();
#endif
        const wxSize raster_size = interior.GetSize() * scale;
        const double raster_radius = inner_radius * scale;
        if (!cached.bitmap.IsOk() || cached.bitmap.GetSize() != raster_size ||
            cached.radius != raster_radius || cached.scale != scale) {
            cached.bitmap = make_settings_gradient_bitmap(raster_size, top, bottom, raster_radius);
            if (cached.bitmap.IsOk())
                cached.bitmap.SetScaleFactor(scale);
            cached.radius = raster_radius;
            cached.scale = scale;
        }
        gradient = cached.bitmap;
    }

    if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::CreateFromUnknownDC(dc)}) {
        gc->SetPen(*wxTRANSPARENT_PEN);
        gc->SetBrush(gc->CreateLinearGradientBrush(0, 0, 0, size.y, rim_top, rim_bottom));
        // The alpha mask supplies the outer curve. Paint the rim into the
        // corner pixels first so it blends with the surface behind the popup.
        if (composite_corners)
            gc->DrawRectangle(0, 0, size.x, size.y);
        else
            gc->DrawRoundedRectangle(0, 0, size.x, size.y, radius);
        if (interior.IsEmpty())
            return;
        if (gradient.IsOk()) {
            gc->SetInterpolationQuality(wxINTERPOLATION_NONE);
            gc->DrawBitmap(gradient, interior.x, interior.y, interior.width, interior.height);
        } else {
            gc->SetBrush(gc->CreateLinearGradientBrush(0, 0, 0, size.y, top, bottom));
            gc->DrawRoundedRectangle(interior.x, interior.y, interior.width, interior.height, inner_radius);
        }
        if (!fill.IsOk()) {
            gc->Clip(interior.x, interior.y, interior.width, stroke);
            gc->SetBrush(wxBrush(wxColour(255, 255, 255, dark ? 10 : 217)));
            gc->DrawRoundedRectangle(interior.x, interior.y, interior.width, interior.height, inner_radius);
        }
    } else if (composite_corners) {
        dc.GradientFillLinear(window.GetClientRect(), rim_top, rim_bottom, wxSOUTH);
        if (gradient.IsOk()) {
            dc.DrawBitmap(gradient, interior.GetPosition(), true);
        } else if (!interior.IsEmpty()) {
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(bottom));
            dc.DrawRoundedRectangle(interior, inner_radius);
        }
    } else {
        dc.SetPen(wxPen(rim_top, stroke));
        dc.SetBrush(wxBrush(bottom));
        dc.DrawRoundedRectangle(window.GetClientRect(), radius);
        if (gradient.IsOk())
            dc.DrawBitmap(gradient, interior.GetPosition(), true);
    }
}

static void paint_capsule(wxDC& dc, const wxRect& rect, double radius,
                          const wxColour& colour, const wxColour& border)
{
    if (rect.IsEmpty())
        return;
    if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::CreateFromUnknownDC(dc)}) {
        gc->SetPen(border.IsOk() ? wxPen(border) : *wxTRANSPARENT_PEN);
        gc->SetBrush(wxBrush(colour));
        gc->DrawRoundedRectangle(rect.x, rect.y, rect.width, rect.height, radius);
    } else {
        dc.SetPen(border.IsOk() ? wxPen(border) : *wxTRANSPARENT_PEN);
        dc.SetBrush(wxBrush(colour));
        dc.DrawRoundedRectangle(rect, radius);
    }
}

void PaintRow(wxDC& dc, const wxWindow& dpi, const wxRect& row, const wxColour& colour, const wxColour& border)
{
    paint_capsule(dc, row, dpi.FromDIP(4), colour, border);
}

void PaintThumb(wxDC& dc, const wxRect& thumb)
{
    if (thumb.IsEmpty())
        return;
    const double radius = std::min(thumb.width, thumb.height) / 2.0;
    if (wxGetApp().dark_mode()) {
        paint_capsule(dc, thumb, radius, wxColour("#B2BAC6"), wxNullColour);
    } else if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::CreateFromUnknownDC(dc)}) {
        gc->SetPen(*wxTRANSPARENT_PEN);
        gc->SetBrush(gc->CreateLinearGradientBrush(0, thumb.y, 0, thumb.y + thumb.height,
            wxColour("#E1E3EA"), wxColour("#D4D7E1")));
        gc->DrawRoundedRectangle(thumb.x, thumb.y, thumb.width, thumb.height, radius);
    } else {
        paint_capsule(dc, thumb, radius, wxColour("#D4D7E1"), wxNullColour);
    }
}

#ifdef __WXMSW__
bool EnableRoundedPopup(wxWindow& window, bool enabled)
{
    const HWND hwnd = window.GetHandle();
    if (!hwnd)
        return false;
    const LONG_PTR ex_style = ::GetWindowLongPtr(hwnd, GWL_EXSTYLE);
    const LONG_PTR layered = WS_EX_LAYERED;
    ::SetWindowLongPtr(hwnd, GWL_EXSTYLE, enabled ? ex_style | layered : ex_style & ~layered);
    return ((::GetWindowLongPtr(hwnd, GWL_EXSTYLE) & layered) != 0) == enabled;
}

bool PresentRoundedPopup(wxWindow& window, double radius, const std::function<void(wxDC&)>& draw)
{
    const wxSize size = window.GetClientSize();
    if (size.x <= 0 || size.y <= 0)
        return false;

    LayeredPopupBitmap output(size);
    auto* pixel = output.pixels();
    if (!pixel)
        return false;

    // wxGraphicsContext can replace the bitmap selected into a wxMemoryDC.
    // Keep its drawing target separate from the native DIB used for alpha.
    wxBitmap content(size.x, size.y, 24);
    if (!content.IsOk())
        return false;
    // wxMemoryDC derives its font DPI from the bitmap. The client size is
    // already in physical pixels, so only set the scale metadata.
    content.SetScaleFactor(window.GetDPIScaleFactor());
    wxMemoryDC dc(content);
    if (!dc.IsOk())
        return false;
    dc.SetFont(window.GetFont());
    draw(dc);
    if (!output.copy_from(reinterpret_cast<HDC>(dc.GetHDC())))
        return false;

    // The rim and rows are already opaque in RGB. Premultiply the colour
    // only where the circular edge covers a fraction of a pixel.
    const double corner = std::min(radius, std::min(size.x, size.y) / 2.0);
    for (int y = 0; y < size.y; ++y) {
        const double dy = corner - (std::min(y, size.y - 1 - y) + 0.5);
        for (int x = 0; x < size.x; ++x, ++pixel) {
            pixel->rgbReserved = 255;
            const double dx = corner - (std::min(x, size.x - 1 - x) + 0.5);
            if (dx > 0 && dy > 0) {
                const double coverage = std::clamp(corner + 0.5 - std::hypot(dx, dy), 0.0, 1.0);
                const auto alpha = static_cast<BYTE>(std::lround(255 * coverage));
                pixel->rgbRed = (pixel->rgbRed * alpha + 127) / 255;
                pixel->rgbGreen = (pixel->rgbGreen * alpha + 127) / 255;
                pixel->rgbBlue = (pixel->rgbBlue * alpha + 127) / 255;
                pixel->rgbReserved = alpha;
            }
        }
    }
    return output.present(window.GetHandle());
}

LightPopupShadow::~LightPopupShadow()
{
    if (m_layer)
        ::DestroyWindow(reinterpret_cast<HWND>(m_layer));
}

void LightPopupShadow::Hide()
{
    const auto layer = reinterpret_cast<HWND>(m_layer);
    if (layer && ::IsWindowVisible(layer))
        ::ShowWindow(layer, SW_HIDE);
}

void LightPopupShadow::Sync(const wxWindow& window, double radius, bool attention)
{
    const bool dark = wxGetApp().dark_mode();
    const HWND popup = window.GetHandle();
    RECT bounds{};
    if ((dark && !attention) || !window.IsShown() || !popup || !::IsWindowVisible(popup) ||
        !::GetWindowRect(popup, &bounds)) {
        Hide();
        return;
    }

    const wxSize size(bounds.right - bounds.left, bounds.bottom - bounds.top);
    if (size.x <= 0 || size.y <= 0) {
        Hide();
        return;
    }
    radius = std::clamp(radius, 0.0, std::min(size.x, size.y) / 2.0);
    const int blur = std::max(1, window.FromDIP(40));
    const int offset = window.FromDIP(16);
    const int padding = (3 * blur + 1) / 2;
    const wxSize extent(size.x + 2 * padding, size.y + 2 * padding);
    const wxPoint origin(bounds.left - padding, bounds.top - padding + offset);

    if (!m_layer) {
        // The popup owns the click-through layer, which paints only its exterior.
        m_layer = ::CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, popup, nullptr, ::GetModuleHandleW(nullptr), nullptr);
        if (!m_layer)
            return;
    }
    const auto layer = reinterpret_cast<HWND>(m_layer);
    if (m_size == size && m_blur == blur && m_offset == offset && m_radius == radius &&
        m_dark == dark && m_attention == attention) {
        if (origin != m_origin || !::IsWindowVisible(layer)) {
            if (::SetWindowPos(layer, nullptr, origin.x, origin.y, 0, 0,
                SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW))
                m_origin = origin;
        }
        return;
    }

    LayeredPopupBitmap shadow(extent);
    auto* pixel = shadow.pixels();
    if (!pixel) {
        Hide();
        return;
    }

    // Integrate the Gaussian on each axis to get soft edges in one pass.
    const double sigma = blur / 2.0;
    const auto blurred_span = [sigma, padding](int length, int count) {
        std::vector<double> weights(count);
        const double inv = 1.0 / (std::sqrt(2.0) * sigma);
        for (int i = 0; i < count; ++i) {
            const double p = i - padding + 0.5;
            weights[i] = 0.5 * (std::erf(p * inv) - std::erf((p - length) * inv));
        }
        return weights;
    };
    const auto horizontal = blurred_span(size.x, extent.x);
    const auto vertical = blurred_span(size.y, extent.y);
    const wxColour tint(dark ? "#000000" : "#30364B");
    const double opacity = attention ? (dark ? 0.40 : 0.22) : 0.12;
    for (int y = 0; y < extent.y; ++y) {
        const double py = y - padding + offset + 0.5;
        const double edge_y = std::min(py, size.y - py);
        for (int x = 0; x < extent.x; ++x, ++pixel) {
            const double px = x - padding + 0.5;
            const double edge_x = std::min(px, size.x - px);
            const double dx = radius - edge_x;
            const double dy = radius - edge_y;
            const double inside = dx > 0 && dy > 0 ? radius - std::hypot(dx, dy) : std::min(edge_x, edge_y);
            if (inside >= 0.5) {
                *pixel = {};
            } else {
                const double alpha = opacity * horizontal[x] * vertical[y] * std::min(0.5 - inside, 1.0);
                *pixel = {BYTE(std::lround(tint.Blue() * alpha)), BYTE(std::lround(tint.Green() * alpha)),
                    BYTE(std::lround(tint.Red() * alpha)), BYTE(std::lround(255 * alpha))};
            }
        }
    }
    POINT target{origin.x, origin.y};
    if (!shadow.present(layer, &target)) {
        Hide();
        return;
    }
    m_size = size;
    m_origin = origin;
    m_blur = blur;
    m_offset = offset;
    m_radius = radius;
    m_dark = dark;
    m_attention = attention;
    ::ShowWindow(layer, SW_SHOWNOACTIVATE);
}
#endif

} // namespace Slic3r::GUI::PopupListStyle

namespace style = Slic3r::GUI::PopupListStyle;

namespace {
constexpr int scrollbar_grab_padding = 4;
}

BEGIN_EVENT_TABLE(DropDown, PopupWindow)

EVT_LEFT_DOWN(DropDown::mouseDown)
EVT_LEFT_UP(DropDown::mouseReleased)
EVT_MOUSE_CAPTURE_LOST(DropDown::mouseCaptureLost)
EVT_MOTION(DropDown::mouseMove)
EVT_MOUSEWHEEL(DropDown::mouseWheelMoved)

// catch paint events
EVT_PAINT(DropDown::paintEvent)

END_EVENT_TABLE()

/*
 * Called by the system of by wxWidgets when the panel needs
 * to be redrawn. You can also trigger this call by
 * calling Refresh()/Update().
 */

DropDown::DropDown(std::vector<wxString> &texts,
                   std::vector<wxString> &tips,
                   std::vector<wxBitmap> &icons)
    : texts(texts)
    , tips(tips)
    , icons(icons)
    , state_handler(this)
    , border_color(0xDBDBDB)
    , text_color(0x000000)
    , selector_border_color(std::make_pair(0x15BF59, (int) StateColor::Hovered),
        std::make_pair(*wxWHITE, (int) StateColor::Normal))
    , selector_background_color(std::make_pair(0x15BF59, (int) StateColor::Checked), // ORCA updated background color for checked item
        std::make_pair(*wxWHITE, (int) StateColor::Normal))
{
}

DropDown::DropDown(std::vector<wxString> &texts,
                   std::vector<wxString> &tips,
                   std::vector<wxBitmap> &icons,
                   std::vector<bool> *group_headers)
    : DropDown(texts, tips, icons)
{
    this->group_headers = group_headers;
}

DropDown::DropDown(wxWindow *             parent,
                   std::vector<wxString> &texts,
                   std::vector<wxString> &tips,
                   std::vector<wxBitmap> &icons,
                   long           style)
    : DropDown(texts, tips, icons)
{
    Create(parent, style);
}

void DropDown::Create(wxWindow* parent, long style, int flags)
{
    PopupWindow::Create(parent, flags);
#ifdef __WXMSW__
    layered = style::EnableRoundedPopup(*this, true);
    Bind(wxEVT_SHOW, [this](wxShowEvent& event) {
        if (!event.IsShown())
            m_light_shadow.Hide();
        event.Skip();
    });
#endif
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    wxWindow::SetBackgroundColour(*wxWHITE);
    state_handler.attach({&border_color, &text_color, &selector_border_color, &selector_background_color});
    state_handler.update_binds();
//     if ((style & DD_NO_CHECK_ICON) == 0)//
//         check_bitmap = ScalableBitmap(this, "checked", 16);
    text_off = style & DD_NO_TEXT;

#ifdef __WXOSX__
    // PopupWindow releases mouse on idle, which may cause various problems,
    //  such as losting mouse move, and dismissing soon on first LEFT_DOWN event.
    Bind(wxEVT_IDLE, [] (wxIdleEvent & evt) {});
#endif
}

void DropDown::Invalidate(bool clear)
{
    if (clear) {
        selection = hover_item = -1;
        offset = wxPoint();
    }
    assert(selection < (int) texts.size());
    need_sync = true;
}

void DropDown::SetSelection(int n)
{
    //assert(n < (int) texts.size());
    if (n >= (int) texts.size())
        n = -1;
    if (selection == n) return;
    selection = n;
    if (need_sync) { // for icon Size
        messureSize();
        need_sync = true;
    }
    paintNow();
}

wxString DropDown::GetValue() const
{
    return selection >= 0 ? texts[selection] : wxString();
}

void DropDown::SetValue(const wxString &value)
{
    auto i = std::find(texts.begin(), texts.end(), value);
    selection = i == texts.end() ? -1 : std::distance(texts.begin(), i);
}
void DropDown::setDrapDownGap(int drapDownGap) { 
    m_drapDownGap = drapDownGap; 
}

bool DropDown::item_is_enabled(int index) const
{
    return index >= 0 && index < int(texts.size()) &&
        (item_enabled == nullptr || index >= int(item_enabled->size()) || (*item_enabled)[index]);
}

bool DropDown::IsGroupHeader(int index) const
{
    if (index < 0 || !group_headers)
        return false;
    return static_cast<size_t>(index) < group_headers->size() && (*group_headers)[index];
}

void DropDown::SetIndents(const std::vector<int> *levels, int step_dip)
{
    indents         = levels;
    indent_step_dip = std::max(0, step_dip);
    indent_step     = levels ? dip(indent_step_dip) : 0;
    need_sync       = true;
}

void DropDown::SetAnchor(const wxRect &rect, int width, wxWindow* dpi_reference)
{
    m_anchor_rect   = rect;
    m_anchor_width  = width;
    m_dpi_reference = rect.IsEmpty() ? nullptr : dpi_reference;
    // Recomputed by autoPosition() for the new anchor.
    m_anchor_max_height = 0;
    m_anchor_target     = wxRect();
    need_sync           = true;
}

void DropDown::SetBolds(const std::vector<char> *flags)
{
    bolds     = flags;
    need_sync = true;
}

int DropDown::indentFor(size_t i) const
{
    if (indents == nullptr || indent_step == 0 || i >= indents->size())
        return 0;
    return (*indents)[i] * indent_step;
}

bool DropDown::isBold(size_t i) const
{
    return bolds != nullptr && i < bolds->size() && (*bolds)[i] != 0;
}

const wxWindow& DropDown::dpi_window() const
{
    if (m_dpi_reference)
        return *m_dpi_reference;
    return *this;
}

int DropDown::dip(int value) const { return dpi_window().FromDIP(value); }

wxRect DropDown::viewport() const { return style::Viewport(dpi_window(), GetClientSize()); }

int DropDown::contentHeight() const
{
    return GetContentHeight();
}

bool DropDown::scrollbarRects(wxRect &track, wxRect &thumb) const
{
    const auto bar = style::ScrollbarRects(dpi_window(), viewport(), contentHeight(), -offset.y);
    track = bar.track;
    thumb = bar.thumb;
    return !track.IsEmpty();
}

bool DropDown::setScrollOffset(int y)
{
    y = std::clamp(y, std::min(0, viewport().height - contentHeight()), 0);
    if (y == offset.y)
        return false;
    offset.y = y;
    return true;
}

void DropDown::scrollToThumbTop(int thumb_top)
{
    const int height = contentHeight();
    const auto bar = style::ScrollbarRects(dpi_window(), viewport(), height, -offset.y);
    if (!bar.track.IsEmpty() && setScrollOffset(-style::ScrollForThumb(bar, height, thumb_top)))
        paintNow();
}

void DropDown::revealSelection()
{
    const int height = viewport().height;
    if (selection >= 0 && rowSize.y > 0) {
        if (offset.y + GetItemY(selection + 1) > height)
            setScrollOffset(height - GetItemY(selection + 1));
        else if (offset.y + GetItemY(selection) < 0)
            setScrollOffset(-GetItemY(selection));
    }
    setScrollOffset(offset.y);
}

void DropDown::SetPopupFillColour(const wxColour& colour)
{
    popup_fill = colour;
    paintNow();
}

void DropDown::SetCornerRadius(double radius)
{
    this->radius = radius;
    paintNow();
}

void DropDown::SetBorderColor(StateColor const &color)
{
    custom_border = true;
    border_color = color;
    state_handler.update_binds();
    paintNow();
}

void DropDown::SetSelectorBorderColor(StateColor const &color)
{
    custom_row_border = true;
    selector_border_color = color;
    state_handler.update_binds();
    paintNow();
}

void DropDown::SetTextColor(StateColor const &color)
{
    custom_text = true;
    text_color = color;
    state_handler.update_binds();
    paintNow();
}

void DropDown::SetSelectorBackgroundColor(StateColor const &color)
{
    custom_row_fill = true;
    selector_background_color = color;
    state_handler.update_binds();
    paintNow();
}

void DropDown::SetUseContentWidth(bool use, bool limit_max_content_width)
{
    if (use_content_width == use && this->limit_max_content_width == limit_max_content_width)
        return;
    use_content_width = use;
    this->limit_max_content_width = limit_max_content_width;
    need_sync = true;
    messureSize();
}

void DropDown::SetAlignIcon(bool align) { align_icon = align; }

void DropDown::SetMaxVisibleItems(size_t max_items)
{
    if (m_max_visible_items == max_items)
        return;
    m_max_visible_items = max_items;
    need_sync = true;
}

void DropDown::SetPopupDirection(PopupDirection direction)
{
    m_popup_direction = direction;
}

void DropDown::Rescale()
{
    indent_step = indents ? dip(indent_step_dip) : 0;
    need_sync = true;
}

bool DropDown::HasDismissLongTime()
{
    auto now = boost::posix_time::microsec_clock::universal_time();
    return !IsShown() &&
        (now - dismissTime).total_milliseconds() >= 20;
}

void DropDown::Popup(wxWindow *focus)
{
#ifdef __WXOSX__
    style::Shape(*this, corner_radius());
#endif
#ifdef __WXGTK__
    if (m_widget) {
        GtkWindow *transient_parent = nullptr;
        // Filament lists are owned by a combobox in a never-shown popup.
        // Use the visible anchor's toplevel, not that hidden GTK window.
        wxWindow *parent = m_dpi_reference ? m_dpi_reference : GetParent();
        for (wxWindow *win = parent; win; win = win->GetParent()) {
            GtkWidget *widget = static_cast<GtkWidget *>(win->GetHandle());
            if (!widget)
                continue;
            GtkWidget *top = gtk_widget_get_toplevel(widget);
            if (GTK_IS_WINDOW(top) && gtk_widget_get_mapped(top)) {
                transient_parent = GTK_WINDOW(top);
                break;
            }
        }
        if (transient_parent)
            gtk_window_set_transient_for(GTK_WINDOW(m_widget), transient_parent);
        if (!m_anchor_target.IsEmpty())
            gtk_window_move(GTK_WINDOW(m_widget), m_anchor_target.x, m_anchor_target.y);
    }
#endif
    PopupWindow::Popup(focus);

    // A hidden popup keeps the DPI metrics from the display where it was last
    // shown. Rebuild its font and geometry after it becomes visible on the target
    // display, otherwise the first open after a monitor switch uses stale sizes.
    Rescale();
    autoPosition();

    // With an explicit anchor, re-apply the final geometry now that the window is
    // visible. SetSize()/SetPosition() do not reliably stick while it is hidden.
    if (!m_anchor_target.IsEmpty()) {
        SetSize(m_anchor_target);
#ifdef __WXGTK__
        if (m_widget && m_anchor_target.width > 0 && m_anchor_target.height > 0) {
            // wxGTK skips the native move when its cached coordinates match,
            // even if GTK placed the popup elsewhere while mapping it.
            gtk_window_move(GTK_WINDOW(m_widget), m_anchor_target.x, m_anchor_target.y);
            gtk_window_resize(GTK_WINDOW(m_widget), m_anchor_target.width, m_anchor_target.height);
        }
#endif
    }
    revealSelection();
    Layout();
#ifdef __WXMSW__
    if (layered) {
        present_layered();
        return;
    }
    style::Shape(*this, corner_radius());
    m_light_shadow.Sync(*this, corner_radius());
#endif
    Refresh();
    Update();
}

void DropDown::paintEvent(wxPaintEvent&)
{
#ifdef __WXMSW__
    if (layered) {
        wxPaintDC dc(this);
        return;
    }
#endif
    wxBufferedPaintDC dc(this);
    render(dc);
}

#ifdef __WXMSW__
void DropDown::Refresh(bool erase_background, const wxRect* rect)
{
    if (!layered) {
        PopupWindow::Refresh(erase_background, rect);
        return;
    }
    // A layered window can retain its image without sending WM_PAINT.
    if (IsShown() && !repaint_pending) {
        repaint_pending = true;
        CallAfter([this] {
            repaint_pending = false;
            if (layered && IsShown() && !IsBeingDeleted())
                present_layered();
        });
    }
}

void DropDown::present_layered()
{
    if (draw_layered()) {
        m_light_shadow.Sync(*this, corner_radius());
        return;
    }

    style::EnableRoundedPopup(*this, false);
    layered = false;
    style::Shape(*this, corner_radius());
    m_light_shadow.Sync(*this, corner_radius());
    Refresh();
    Update();
}

bool DropDown::draw_layered()
{
    return style::PresentRoundedPopup(*this, corner_radius(), [this](wxDC& dc) { render(dc, true); });
}
#endif

/*
 * Alternatively, you can use a clientDC to paint on the panel
 * at any time. Using this generally does not free you from
 * catching paint events, since it is possible that e.g. the window
 * manager throws away your drawing when the window comes to the
 * background, and expects you will redraw it when the window comes
 * back (by sending a paint event).
 */
void DropDown::paintNow()
{
    // depending on your system you may need to look at double-buffered dcs
    //wxClientDC dc(this);
    //render(dc);
    Refresh();
}

static wxSize GetBmpSize(wxBitmap & bmp)
{
#ifdef __APPLE__
    return bmp.GetScaledSize();
#else
    return bmp.GetSize();
#endif
}

int DropDown::GetItemY(int index) const
{
    if (index <= 0) return 0;
    int y = 0;
    int count = std::min(index, static_cast<int>(texts.size()));
    for (int i = 0; i < count; ++i) {
        y += rowSize.y;
        if (IsGroupHeader(i))
            y += dip(2);
    }
    return y;
}

int DropDown::GetContentHeight() const
{
    return GetItemY(static_cast<int>(texts.size()));
}

/*
 * Here we do the actual rendering. I put it in a separate
 * method so that it can work no matter what type of DC
 * (e.g. wxPaintDC or wxClientDC) is used.
 */
double DropDown::corner_radius() const
{
    return radius < 0 ? dip(style::frame_radius) : radius;
}

void DropDown::render(wxDC& dc, bool composite_corners)
{
    const int states = state_handler.states();
    const wxColour fill = popup_fill.IsOk() ? StateColor::darkModeColorFor(popup_fill) : wxNullColour;
    const wxColour border = custom_border ? border_color.colorForStates(states) : wxNullColour;
    style::PaintFrame(dc, *this, dpi_window(), corner_radius(), fill, border, composite_corners);

    const wxRect view = viewport();
    const auto bar = style::ScrollbarRects(dpi_window(), view, contentHeight(), -offset.y);
    const wxRect rows = style::RowBounds(dpi_window(), view, bar);
    style::PaintThumb(dc, bar.thumb);
    if (rows.IsEmpty())
        return;
    wxDCClipper clip(dc, rows);
    const int first_y = rows.y + offset.y;
    const auto paint_row = [&](int index, bool hovered, bool selected) {
        if (index < 0 || index >= int(texts.size()) || IsGroupHeader(index))
            return;
        const wxRect rect(rows.x, first_y + GetItemY(index), rows.width, rowSize.y);
        if (!rows.Intersects(rect))
            return;
        const auto ink = selected ? (custom_row_fill ? selector_background_color.colorForStates(states | StateColor::Checked)
                                                      : style::SelectionColour())
                                  : style::HoverColour(pressedDown && hovered);
        style::PaintRow(dc, dpi_window(), rect, ink,
                        hovered && custom_row_border ? selector_border_color.colorForStates(states) : wxNullColour);
    };
    const bool hovered = (states & StateColor::Hovered) != 0;
    if (hovered && hover_item != selection)
        paint_row(hover_item, true, false);
    paint_row(selection, hovered && hover_item == selection, true);

    dc.SetBackgroundMode(wxTRANSPARENT);
    wxRect rcContent(rows.x, first_y, rows.width, rowSize.y);
    rcContent.Deflate(dip(style::text_inset), 0);
    if (rcContent.IsEmpty())
        return;

    if (check_bitmap.bmp().IsOk()) {
        auto szBmp = check_bitmap.GetBmpSize();
        if (selection >= 0) {
            wxPoint pt = rcContent.GetLeftTop();
            pt.y += (rcContent.height - szBmp.y) / 2;
            pt.y += GetItemY(selection);
            if (pt.y + szBmp.y > rows.y && pt.y < rows.GetBottom() + 1)
                dc.DrawBitmap(check_bitmap.bmp(), pt);
        }
        rcContent.x += szBmp.x + dip(5);
        rcContent.width -= szBmp.x + dip(5);
    }
    // draw texts & icons
    dc.SetTextForeground(custom_text ? text_color.colorForStates(states) : style::TextColour());
    int next_y = first_y;
    for (int i = 0; i < int(texts.size()); ++i) {
        const int item_y = next_y;
        next_y += rowSize.y + (IsGroupHeader(i) ? dip(2) : 0);
        if (next_y <= rows.y) continue;
        if (item_y > rows.GetBottom()) break;

        // Group header: draw as separator line with text
        if (IsGroupHeader(i) && !isBold(i)) {
            if (item_y + rowSize.y > rows.y && item_y <= rows.GetBottom()) {
                auto pre_clr = dc.GetTextForeground();
                auto pre_pen = dc.GetPen();
                auto pre_font = dc.GetFont();
                dc.SetTextForeground(StateColor::darkModeColorFor(wxColour(190, 190, 190)));
                dc.SetPen(wxPen(StateColor::darkModeColorFor(wxColour(166, 169, 170)), 1));
                dc.SetFont(GetFont());

                int spacing = dip(8);
                if (!texts[i].IsEmpty()) {
                    wxSize tSize = dc.GetMultiLineTextExtent(texts[i]);
                    wxPoint pt(rcContent.x, item_y + (rowSize.y - tSize.y) / 2);
                    dc.DrawText(texts[i], pt);
                    int line_y = pt.y + tSize.y / 2;
                    int line_start = pt.x + tSize.x + spacing;
                    int line_end = rcContent.GetRight();
                    if (line_end > line_start)
                        dc.DrawLine(line_start, line_y, line_end, line_y);
                }

                dc.SetTextForeground(pre_clr);
                dc.SetPen(pre_pen);
                dc.SetFont(pre_font);
            }
            continue;
        }

        wxPoint pt   = wxPoint(rcContent.x, item_y);
        pt.x += indentFor(i);
        auto & icon = icons[i];
        auto size2 = GetBmpSize(icon);
        if (iconSize.x > 0) {
            if (icon.IsOk()) {
                pt.y += (rowSize.y - size2.y) / 2;
                dc.DrawBitmap(icon, pt);
            }
            pt.x += iconSize.x + dip(5);
        } else if (icon.IsOk()) {
            pt.y += (rowSize.y - size2.y) / 2;
            dc.DrawBitmap(icon, pt);
            pt.x += size2.x + dip(5);
        }
        dc.SetTextForeground(item_is_enabled(i) ? text_color.colorForStates(states)
            : StateColor::darkModeColorFor(wxColour(160, 160, 160)));
        // RowBounds already excludes the scrollbar; rcContent also includes the text inset.
        int text_right = rcContent.GetRight() + 1;
        if (suffixes != nullptr && i < int(suffixes->size()) && !(*suffixes)[i].empty()) {
            const wxString& suffix = (*suffixes)[i];
            dc.SetFont(GetFont());
            const wxSize extent = dc.GetTextExtent(suffix);
            const wxColour foreground = dc.GetTextForeground();
            dc.SetTextForeground(StateColor::darkModeColorFor(wxColour(150, 150, 150)));
            dc.DrawText(suffix, text_right - extent.x, item_y + (rowSize.y - extent.y) / 2);
            dc.SetTextForeground(foreground);
            text_right -= extent.x + dip(12);
        }
        auto text = texts[i];
        if (!text_off && !text.IsEmpty() && pt.x <= rcContent.GetRight()) {
            // Set the font before measuring, so ellipsizing matches what is drawn.
            wxFont font = GetFont();
            if (isBold(i))
                font.MakeBold();
            dc.SetFont(font);

            wxSize tSize = dc.GetMultiLineTextExtent(text);
            if (pt.x + tSize.x > text_right) {
                if (i == hover_item && tips[i].IsEmpty())
                    SetToolTip(text);
                text = wxControl::Ellipsize(text, dc, wxELLIPSIZE_END,
                                            std::max(0, text_right - pt.x));
            }
            // Center text from the row origin, independently of the icon offset.
            pt.y = item_y + (rowSize.y - tSize.y) / 2;
            dc.DrawText(text, pt);
        }
    }
}

void DropDown::messureSize()
{
    if (!need_sync) return;
    textSize = wxSize();
    iconSize = wxSize();
    // Read-only combos paint their own label. Editable combos paint the value
    // in a child control whose font may change independently of its parent.
    const wxWindow* entry = GetParent() ? GetParent() : this;
    if (const auto* input = dynamic_cast<const TextInput*>(entry)) {
        const auto* editor = input->GetTextCtrl();
        if (editor && editor->IsShown())
            entry = editor;
    }
    wxWindow* reference = m_dpi_reference ? m_dpi_reference : (GetParent() ? GetParent() : this);
    const wxFont base_font = style::ListFont(*reference, entry->GetFont());
    SetFont(base_font);
    wxClientDC dc(reference);
    wxFont bold_font = base_font;
    bold_font.MakeBold();
    for (size_t i = 0; i < texts.size(); ++i) {
        // Bold rows are wider, so measure them with the font they are drawn with.
        dc.SetFont(isBold(i) ? bold_font : base_font);
        wxSize size1 = text_off ? wxSize() : dc.GetMultiLineTextExtent(texts[i]);
        if (icons[i].IsOk()) {
            wxSize size2 = GetBmpSize(icons[i]);
            if (size2.x > iconSize.x) iconSize = size2;
            if (!align_icon) {
                size1.x += size2.x + (text_off ? 0 : dip(5));
            }
        }
        if (suffixes != nullptr && i < suffixes->size() && !(*suffixes)[i].empty()) {
            dc.SetFont(base_font);
            size1.x += dc.GetTextExtent((*suffixes)[i]).x + dip(12);
        }
        size1.x += indentFor(i);
        textSize.x = std::max(textSize.x, size1.x);
        textSize.y = std::max(textSize.y, size1.y);
    }
    if (!align_icon) iconSize.x = 0;
    wxSize szContent = textSize;
    szContent.x += 2 * (dip(style::outer_inset) + dip(style::text_inset));
    if (check_bitmap.bmp().IsOk()) {
        auto szBmp = check_bitmap.GetBmpSize();
        szContent.x += szBmp.x + dip(5);
    }
    if (iconSize.x > 0) szContent.x += iconSize.x + (text_off ? 0 : dip(5));
    if (iconSize.y > szContent.y) szContent.y = iconSize.y;
    szContent.y = std::max(dip(style::minimum_row_height), szContent.y + dip(8));
    // Reserve room for the scrollbar so it never overlaps the longest label. A
    // scrollbar can also appear when autoPosition() has to clip the height near a
    // screen edge, so reserve the strip whenever the list may scroll at all.
    if (texts.size() > m_max_visible_items)
        szContent.x += dip(style::scrollbar_width) + dip(style::scrollbar_gap);
    if (m_anchor_width > 0) {
        // Explicit width wins over both the content width and the parent width.
        szContent.x = m_anchor_width;
        rowSize     = szContent;
    } else {
        if (GetParent()) {
            auto x = GetParent()->GetSize().x;
            if ((!use_content_width && !text_off) || x > szContent.x)
                szContent.x = x;
        }
        rowSize = szContent;
        if (limit_max_content_width) {
            wxSize parent_size = GetParent()->GetParent()->GetSize();
            if (rowSize.x > parent_size.x) {
                rowSize.x = parent_size.x;
                szContent = rowSize;
            }
        }
    }
    // Calculate total height accounting for group header extra spacing
    size_t visible_count = std::min(m_max_visible_items, texts.size());
    int total_row_height = 0;
    for (size_t i = 0; i < visible_count; ++i) {
        total_row_height += rowSize.y;
        if (IsGroupHeader(i))
            total_row_height += dip(2);
    }
    szContent.y = total_row_height + 2 * dip(style::outer_inset);
    if (m_anchor_max_height > 0 && szContent.y > m_anchor_max_height)
        szContent.y = m_anchor_max_height;
    wxWindow::SetSize(szContent);
#ifdef __WXGTK__
    // Gtk has a wrapper window for popup widget. Avoid GTK assertions on invalid sizes.
    if (m_widget && szContent.x > 0 && szContent.y > 0)
        gtk_window_resize(GTK_WINDOW(m_widget), szContent.x, szContent.y);
#endif
    need_sync = false;
}

void DropDown::autoPosition()
{
    m_anchor_max_height = 0;
    need_sync = true;
    messureSize();

    auto* parent = GetParent();
    const bool explicit_anchor = !m_anchor_rect.IsEmpty();
    if (!explicit_anchor && !parent)
        return;
    const wxRect anchor = explicit_anchor ? m_anchor_rect : parent->GetScreenRect();
    const int display = wxDisplay::GetFromPoint(anchor.GetTopLeft());
    const wxRect screen = wxDisplay(display == wxNOT_FOUND ? 0u : static_cast<unsigned>(display)).GetClientArea();
    const int gap = m_drapDownGap >= 0 ? m_drapDownGap : dip(style::anchor_gap);
    const int below_y = anchor.GetBottom() + 1 + gap;
    const int below = screen.GetBottom() + 1 - below_y;
    const int above = anchor.y - gap - screen.y;
    wxSize size = GetSize();
    const bool open_up = below <= 0 || (!explicit_anchor &&
        (m_popup_direction == PopupDirection::Up ||
         (m_popup_direction == PopupDirection::Auto && below < size.y && above > below)));
    const int available = open_up ? above : below;
    if (available > 0 && available < size.y) {
        m_anchor_max_height = available;
        if (!explicit_anchor && use_content_width && texts.size() <= m_max_visible_items)
            size.x += dip(style::scrollbar_width) + dip(style::scrollbar_gap);
        size.y = available;
    }

    size.x = std::clamp(size.x, 1, std::max(1, screen.width));
    size.y = std::clamp(size.y, 1, std::max(1, screen.height));
    const int x = std::clamp(anchor.x, screen.x, screen.x + std::max(0, screen.width - size.x));
    const int preferred_y = open_up ? anchor.y - gap - size.y : below_y;
    const int y = std::clamp(preferred_y, screen.y, screen.y + std::max(0, screen.height - size.y));
    const wxRect target(wxPoint(x, y), size);
    if (explicit_anchor)
        m_anchor_target = target;
    SetSize(target);
    revealSelection();
}

int DropDown::itemAt(const wxPoint& point) const
{
    const wxRect view = viewport();
    const auto bar = style::ScrollbarRects(dpi_window(), view, contentHeight(), -offset.y);
    if (!style::RowBounds(dpi_window(), view, bar).Contains(point) || rowSize.y <= 0)
        return -1;

    const int y = point.y - view.y - offset.y;
    int bottom = 0;
    for (int i = 0; i < int(texts.size()); ++i) {
        const bool header = IsGroupHeader(i);
        bottom += rowSize.y + (header ? dip(2) : 0);
        if (y < bottom)
            return header || !item_is_enabled(i) ? -1 : i;
    }
    return -1;
}

void DropDown::mouseDown(wxMouseEvent& event)
{
    // Receivce unexcepted LEFT_DOWN on Mac after OnDismiss
    if (!IsShown())
        return;

    // Grabbing the scrollbar starts a drag instead of selecting an item.
    wxRect track, thumb;
    if (scrollbarRects(track, thumb)) {
        wxRect hit = track;
        hit.Inflate(dip(scrollbar_grab_padding), 0);
        const wxPoint pt = event.GetPosition();
        if (hit.Contains(pt)) {
            if (thumb.Contains(wxPoint(thumb.x, pt.y))) {
                // Grabbed the thumb: keep the point under the cursor fixed.
                scrollbar_grab_dy = pt.y - thumb.y;
            } else {
                // Clicked the track: jump so the thumb is centred on the cursor.
                scrollbar_grab_dy = thumb.height / 2;
                scrollToThumbTop(pt.y - scrollbar_grab_dy);
            }
            dragging_scrollbar = true;
            hover_item         = -1;
            if (!HasCapture())
                CaptureMouse();
            paintNow();
            return;
        }
    }

    // force calc hover item again
    mouseMove(event);
    pressedDown = true;
    if (!HasCapture())
        CaptureMouse();
    dragStart = event.GetPosition();
    paintNow();
}

void DropDown::mouseReleased(wxMouseEvent& event)
{
    if (!dragging_scrollbar && !pressedDown)
        return;

    const bool select = !dragging_scrollbar && item_is_enabled(hover_item) && hover_item == itemAt(event.GetPosition());
    dragging_scrollbar = pressedDown = false;
    scrollbar_grab_dy = 0;
    dragStart = wxPoint();

#ifdef __WXOSX__
    // The transient popup owns capture until dismissal. Dropping it after a
    // drag would route subsequent moves and outside clicks back to the owner.
    if (select && HasCapture())
#else
    if (HasCapture())
#endif
        ReleaseMouse();
    if (select) {
        sendDropDownEvent();
        DismissAndNotify();
    } else {
        paintNow();
    }
}

void DropDown::mouseCaptureLost(wxMouseCaptureLostEvent &event)
{
    pressedDown = dragging_scrollbar = false;
    hover_item = -1;
    paintNow();
}

void DropDown::mouseMove(wxMouseEvent &event)
{
    wxPoint pt  = event.GetPosition();
    if (dragging_scrollbar) {
        scrollToThumbTop(pt.y - scrollbar_grab_dy);
        return;
    }
    if (pressedDown) {
        // Drag the list content itself.
        const int target = offset.y + pt.y - dragStart.y;
        dragStart        = pt;
        if (setScrollOffset(target))
            hover_item = -1; // moved
        else
            return;
    }
    if (rowSize.y <= 0)
        return;
    if (!pressedDown || hover_item >= 0) {
        const int hover = itemAt(pt);
        if (hover == hover_item)
            return;
        hover_item = hover;
        SetToolTip(hover >= 0 ? tips[hover] : wxString());
    }
    paintNow();
}

void DropDown::mouseWheelMoved(wxMouseEvent &event)
{
    if (rowSize.y <= 0)
        return;
    if (!setScrollOffset(offset.y + event.GetWheelRotation()))
        return;
    const int hover = itemAt(event.GetPosition());
    if (hover != hover_item) {
        hover_item = hover;
        SetToolTip(hover >= 0 ? tips[hover] : wxString());
    }
    paintNow();
}

// currently unused events
void DropDown::sendDropDownEvent()
{
    wxCommandEvent event(wxEVT_COMBOBOX, GetId());
    event.SetEventObject(this);
    event.SetInt(hover_item);
    event.SetString(texts[hover_item]);
    GetEventHandler()->ProcessEvent(event);
}

void DropDown::OnDismiss()
{
    dismissTime = boost::posix_time::microsec_clock::universal_time();
    hover_item  = -1;
    wxCommandEvent e(EVT_DISMISS);
    GetEventHandler()->ProcessEvent(e);
}
