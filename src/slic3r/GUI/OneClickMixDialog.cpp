#include "OneClickMixDialog.hpp"
#include "Widgets/DialogRaster.hpp"
#include "Widgets/DialogScroll.hpp"
#include "Widgets/DialogWindow.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <utility>

#include <boost/log/trivial.hpp>

#include <wx/dcbuffer.h>
#include <wx/dcgraph.h>
#include <wx/graphics.h>
#include <wx/panel.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>
#include <wx/stattext.h>

#include "cr_km_recipe.h"
#include "Camera.hpp"
#include "ColorDecomposeSupport.hpp"
#include "DoubleWallConfig.hpp"
#include "OneClickMixDoubleWall.hpp"
#include "GUI_App.hpp"
#include "MsgDialog.hpp"
#include "OpenGLManager.hpp"
#include "Plater.hpp"
#include "TextureImportDialog.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/StateColor.hpp"
#include "Widgets/StaticLine.hpp"

namespace Slic3r {
namespace GUI {
namespace {

const wxColour kBrand(0x00, 0xAE, 0x42);
const wxColour kText(0x26, 0x2E, 0x30);
const wxColour kMutedText(0x7A, 0x83, 0x87);
const wxColour kSoftBackground(0xF4, 0xF8, 0xF7);

#define ONE_CLICK_MIX_LOG \
    if (Slic3r::GUI::wxGetApp().app_config != nullptr && \
        Slic3r::GUI::wxGetApp().app_config->get("showDebugLog") == "1") \
        BOOST_LOG_TRIVIAL(warning)

void enforce_one_click_combo_height(ComboBox* combo)
{
    if (combo == nullptr)
        return;

    const int height = combo->FromDIP(32);
    wxSize minimum_size = combo->GetMinSize();
    minimum_size.SetHeight(height);
    combo->SetMinSize(minimum_size);
    wxSize maximum_size = combo->GetMaxSize();
    maximum_size.SetHeight(height);
    combo->SetMaxSize(maximum_size);
    wxSize actual_size = combo->GetSize();
    if (actual_size.y != height) {
        actual_size.SetHeight(height);
        combo->SetSize(actual_size);
    }
    if (wxWindow* parent = combo->GetParent())
        parent->Layout();
}

void enforce_one_click_combo_heights(ComboBox* plate_combo,
                                     const std::array<ComboBox*, 4>& filament_combos)
{
    enforce_one_click_combo_height(plate_combo);
    for (ComboBox* combo : filament_combos)
        enforce_one_click_combo_height(combo);

    wxWindow* anchor = plate_combo != nullptr ? plate_combo : filament_combos.front();
    if (anchor != nullptr) {
        if (wxWindow* top_level = wxGetTopLevelParent(anchor))
            top_level->Layout();
    }
}

void apply_one_click_combo_style(ComboBox* combo)
{
    if (combo == nullptr)
        return;

    const bool dark = wxGetApp().dark_mode();
    const wxColour background = DialogStyle::Chrome();
    const wxColour border = DialogStyle::Divider();
    const wxColour hover = dark ? wxColour("#34453B") : wxColour("#E8F7EE");
    // StateColor maps #000000 to almost-white in dark mode. Supplying #FFFFFF
    // directly would be treated as a window background and mapped to #4B4B4D.
    const wxColour text_state = dark ? wxColour("#000000") : wxColour("#30373D");
    const wxColour checked_text_state = dark ? wxColour("#000000") : wxColour("#FFFFFF");

    combo->SetBackgroundColor(StateColor(background));
    combo->SetBorderColor(StateColor(border));
    combo->SetLabelColor(StateColor(text_state));
    combo->SetTextColor(StateColor(text_state));
    combo->SetCornerRadius(combo->FromDIP(4));

    DropDown& drop = combo->GetDropDown();
    drop.SetCornerRadius(combo->FromDIP(4));
    drop.SetMaxVisibleItems(10);
    drop.SetPopupFillColour(background);
    drop.SetBorderColor(StateColor(border));
    drop.SetTextColor(StateColor(
        std::make_pair(checked_text_state, static_cast<int>(StateColor::Checked)),
        std::make_pair(text_state, static_cast<int>(StateColor::Normal))));
    drop.SetSelectorBorderColor(StateColor(
        std::make_pair(kBrand, static_cast<int>(StateColor::Hovered)),
        std::make_pair(background, static_cast<int>(StateColor::Normal))));
    drop.SetSelectorBackgroundColor(StateColor(
        std::make_pair(kBrand, static_cast<int>(StateColor::Checked)),
        std::make_pair(hover, static_cast<int>(StateColor::Hovered)),
        std::make_pair(background, static_cast<int>(StateColor::Normal))));
    enforce_one_click_combo_height(combo);
}

size_t mode_index(OneClickMixMode mode)
{
    return static_cast<size_t>(mode);
}

const char* mode_name(OneClickMixMode mode)
{
    switch (mode) {
    case OneClickMixMode::Smart: return "Smart";
    case OneClickMixMode::CMYW:  return "CMYW";
    case OneClickMixMode::CMYK:  return "CMYK";
    case OneClickMixMode::RYBK:  return "RYBK";
    case OneClickMixMode::RYBW:  return "RYBW";
    case OneClickMixMode::DoubleWallCMYW: return "DoubleWallCMYW";
    }
    return "Unknown";
}

const char* mix_usage_mode(OneClickMixMode mode)
{
    switch (mode) {
    case OneClickMixMode::Smart:          return "smart";
    case OneClickMixMode::CMYW:           return "cmyw";
    case OneClickMixMode::CMYK:           return "cmyk";
    case OneClickMixMode::RYBK:           return "rybk";
    case OneClickMixMode::RYBW:           return "rybw";
    case OneClickMixMode::DoubleWallCMYW: return "double_wall_cmyw";
    }
    return nullptr;
}

wxColour safe_colour(const std::string& value)
{
    wxColour colour(wxString::FromUTF8(value));
    return colour.IsOk() ? colour : wxColour("#CCCCCC");
}

wxColour mix_colour(const wxColour& a, const wxColour& b, double amount)
{
    amount = std::clamp(amount, 0.0, 1.0);
    return wxColour(
        static_cast<unsigned char>(std::lround(a.Red()   * (1.0 - amount) + b.Red()   * amount)),
        static_cast<unsigned char>(std::lround(a.Green() * (1.0 - amount) + b.Green() * amount)),
        static_cast<unsigned char>(std::lround(a.Blue()  * (1.0 - amount) + b.Blue()  * amount)));
}

wxBitmap swatch_bitmap(wxWindow* parent, const wxColour& colour)
{
    const int side = parent->FromDIP(16);
    wxImage image(side, side, true);
    image.InitAlpha();
    std::fill_n(image.GetAlpha(), size_t(side) * size_t(side), 0);
    wxBitmap bitmap(image);
    wxMemoryDC memory_dc;
    memory_dc.SelectObject(bitmap);
    {
        wxGCDC dc(memory_dc);
        dc.SetPen(wxPen(wxColour("#B8C0C4")));
        dc.SetBrush(wxBrush(colour));
        dc.DrawRoundedRectangle(0, 0, side - 1, side - 1, parent->FromDIP(3));
    }
    memory_dc.SelectObject(wxNullBitmap);
#ifdef __WXMSW__
    // Dimensions are already physical pixels calculated by FromDIP().
    bitmap.SetScaleFactor(1.0);
#endif
    return bitmap;
}

class ModelMixPreview final : public wxPanel
{
public:
    ModelMixPreview(wxWindow* parent, bool mixed)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE), m_mixed(mixed)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetMinSize(wxSize(parent->FromDIP(270), parent->FromDIP(165)));
        Bind(wxEVT_PAINT, &ModelMixPreview::on_paint, this);
    }

    void set_colors(const std::array<wxColour, 4>& colors)
    {
        m_colors = colors;
        Refresh();
    }

private:
    void on_paint(wxPaintEvent&)
    {
        wxAutoBufferedPaintDC dc(this);
        dc.SetBackground(wxBrush(StateColor::darkModeColorFor(kSoftBackground)));
        dc.Clear();
        const wxSize sz = GetClientSize();

        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.SetBrush(wxBrush(StateColor::darkModeColorFor(wxColour("#DDE8E3"))));
        dc.DrawEllipse(sz.x / 2 - FromDIP(52), sz.y - FromDIP(35), FromDIP(104), FromDIP(18));

        const int cx = sz.x / 2;
        const int top = FromDIP(47);
        const int w = FromDIP(76);
        const int h = FromDIP(82);
        wxPoint p_top(cx, top);
        wxPoint p_left(cx - w / 2, top + h / 5);
        wxPoint p_right(cx + w / 2, top + h / 5);
        wxPoint p_bottom(cx, top + h);
        wxPoint p_mid(cx, top + h / 2);

        auto draw_poly = [&dc](const wxColour& c, std::initializer_list<wxPoint> points) {
            std::vector<wxPoint> data(points);
            dc.SetBrush(wxBrush(c));
            dc.SetPen(wxPen(wxColour(255, 255, 255, 90), 1));
            dc.DrawPolygon(static_cast<int>(data.size()), data.data());
        };

        std::array<wxColour, 4> c = m_colors;
        if (m_mixed) {
            c[0] = mix_colour(c[0], c[1], 0.32);
            c[1] = mix_colour(c[1], c[2], 0.38);
            c[2] = mix_colour(c[2], c[3], 0.25);
            c[3] = mix_colour(c[3], c[0], 0.28);
        }
        draw_poly(c[0], {p_top, p_left, p_mid});
        draw_poly(c[1], {p_top, p_mid, p_right});
        draw_poly(c[2], {p_left, p_bottom, p_mid});
        draw_poly(c[3], {p_mid, p_bottom, p_right});
    }

    bool                    m_mixed{false};
    std::array<wxColour, 4> m_colors{{wxColour("#D97C6E"), wxColour("#E9A34C"),
                                      wxColour("#F2D96D"), wxColour("#75A990")}};
};

uint64_t packed_rgb(const std::array<std::size_t, 3>& color)
{
    return (uint64_t(std::min<std::size_t>(255, color[0])) << 16) |
           (uint64_t(std::min<std::size_t>(255, color[1])) << 8) |
           uint64_t(std::min<std::size_t>(255, color[2]));
}

std::array<std::size_t, 3> unpacked_rgb(uint64_t value)
{
    return {{std::size_t((value >> 16) & 0xff), std::size_t((value >> 8) & 0xff), std::size_t(value & 0xff)}};
}

std::string rgb_hex(std::size_t red, std::size_t green, std::size_t blue)
{
    static constexpr char digits[] = "0123456789ABCDEF";
    const std::array<std::size_t, 3> components{{std::min<std::size_t>(255, red),
                                                  std::min<std::size_t>(255, green),
                                                  std::min<std::size_t>(255, blue)}};
    std::string result("#000000");
    for (size_t i = 0; i < components.size(); ++i) {
        result[1 + i * 2] = digits[(components[i] >> 4) & 0x0f];
        result[2 + i * 2] = digits[components[i] & 0x0f];
    }
    return result;
}

std::vector<std::array<std::size_t, 3>> mixed_preview_colors(
    const std::vector<std::array<std::size_t, 3>>& source_colors,
    const std::vector<OneClickMixRecipe>& recipes)
{
    std::map<uint64_t, std::array<std::size_t, 3>> predictions;
    for (const OneClickMixRecipe& recipe : recipes)
        predictions[packed_rgb(recipe.source_color)] = recipe.predicted_color;

    std::vector<std::array<std::size_t, 3>> result = source_colors;
    for (size_t i = 0; i < source_colors.size(); ++i) {
        const auto found = predictions.find(packed_rgb(source_colors[i]));
        if (found != predictions.end())
            result[i] = found->second;
    }
    return result;
}

// Render the mixed result into a small CPU-side image. Keeping this separate
// from the GL preview makes all five first-entry thumbnails available before
// the modal dialog is shown, and avoids stealing the preview canvas' context.
wxImage render_mode_thumbnail(const OneClickMixPlatePreview& plate,
                              const std::vector<std::array<std::size_t, 3>>& face_colors,
                              const std::array<wxColour, 4>& fallback_colors,
                              int side)
{
    side = std::max(side, 8);
    wxImage image(side, side, true);
    image.InitAlpha();
    unsigned char* pixels = image.GetData();
    unsigned char* alpha = image.GetAlpha();
    std::fill(pixels, pixels + size_t(side) * size_t(side) * 3, 0);
    std::fill(alpha, alpha + size_t(side) * size_t(side), 0);

    auto set_pixel = [pixels, alpha, side](int x, int y, unsigned char red, unsigned char green, unsigned char blue) {
        const size_t pixel_index = size_t(y) * size_t(side) + size_t(x);
        const size_t offset = pixel_index * 3;
        pixels[offset] = red;
        pixels[offset + 1] = green;
        pixels[offset + 2] = blue;
        alpha[pixel_index] = wxALPHA_OPAQUE;
    };
    auto draw_fallback = [&]() {
        const int inset = std::max(2, side / 16);
        const int middle = side / 2;
        for (int y = inset; y < side - inset; ++y) {
            for (int x = inset; x < side - inset; ++x) {
                const size_t index = size_t((y >= middle) * 2 + (x >= middle));
                const wxColour& color = fallback_colors[index];
                set_pixel(x, y, color.Red(), color.Green(), color.Blue());
            }
        }
    };

    struct ProjectedVertex { double x; double y; double z; };
    std::vector<ProjectedVertex> projected;
    projected.reserve(plate.vertices.size());
    constexpr double rotation = 0.7071067811865476; // -45 degrees around X.
    double min_x = std::numeric_limits<double>::max();
    double min_y = std::numeric_limits<double>::max();
    double max_x = std::numeric_limits<double>::lowest();
    double max_y = std::numeric_limits<double>::lowest();
    for (const auto& vertex : plate.vertices) {
        const ProjectedVertex value{double(vertex[0]),
                                    rotation * (double(vertex[1]) + double(vertex[2])),
                                    rotation * (-double(vertex[1]) + double(vertex[2]))};
        projected.push_back(value);
        min_x = std::min(min_x, value.x);
        min_y = std::min(min_y, value.y);
        max_x = std::max(max_x, value.x);
        max_y = std::max(max_y, value.y);
    }

    const double width = max_x - min_x;
    const double height = max_y - min_y;
    if (projected.empty() || plate.indices.empty() || !std::isfinite(width) || !std::isfinite(height) ||
        (width <= 1e-9 && height <= 1e-9)) {
        draw_fallback();
    } else {
        const double padding = std::max(2.0, side / 16.0);
        const double scale = (side - 2.0 * padding) / std::max(width, height);
        const double center_x = 0.5 * (min_x + max_x);
        const double center_y = 0.5 * (min_y + max_y);
        for (ProjectedVertex& vertex : projected) {
            vertex.x = side * 0.5 + (vertex.x - center_x) * scale;
            vertex.y = side * 0.5 - (vertex.y - center_y) * scale;
        }

        std::vector<double> depth(size_t(side) * size_t(side), std::numeric_limits<double>::lowest());
        bool drew_model = false;
        const size_t face_count = std::min(plate.indices.size(), face_colors.size());
        for (size_t face_index = 0; face_index < face_count; ++face_index) {
            const auto& face = plate.indices[face_index];
            if (face[0] < 0 || face[1] < 0 || face[2] < 0 ||
                size_t(face[0]) >= projected.size() || size_t(face[1]) >= projected.size() ||
                size_t(face[2]) >= projected.size())
                continue;
            const ProjectedVertex& a = projected[size_t(face[0])];
            const ProjectedVertex& b = projected[size_t(face[1])];
            const ProjectedVertex& c = projected[size_t(face[2])];
            const double denominator = (b.y - c.y) * (a.x - c.x) + (c.x - b.x) * (a.y - c.y);
            if (std::abs(denominator) < 1e-9)
                continue;

            const int left = std::max(1, int(std::floor(std::min({a.x, b.x, c.x}))));
            const int right = std::min(side - 2, int(std::ceil(std::max({a.x, b.x, c.x}))));
            const int top = std::max(1, int(std::floor(std::min({a.y, b.y, c.y}))));
            const int bottom = std::min(side - 2, int(std::ceil(std::max({a.y, b.y, c.y}))));
            if (left > right || top > bottom)
                continue;

            const double ux = b.x - a.x, uy = b.y - a.y, uz = b.z - a.z;
            const double vx = c.x - a.x, vy = c.y - a.y, vz = c.z - a.z;
            const double nx = uy * vz - uz * vy;
            const double ny = uz * vx - ux * vz;
            const double nz = ux * vy - uy * vx;
            const double normal_length = std::sqrt(nx * nx + ny * ny + nz * nz);
            const double light = normal_length > 1e-9
                ? 0.68 + 0.32 * std::abs((0.25 * nx - 0.35 * ny + 0.90 * nz) / normal_length)
                : 1.0;
            const auto& color = face_colors[face_index];
            const unsigned char red = static_cast<unsigned char>(std::clamp(
                int(std::lround(std::min<std::size_t>(255, color[0]) * light)), 0, 255));
            const unsigned char green = static_cast<unsigned char>(std::clamp(
                int(std::lround(std::min<std::size_t>(255, color[1]) * light)), 0, 255));
            const unsigned char blue = static_cast<unsigned char>(std::clamp(
                int(std::lround(std::min<std::size_t>(255, color[2]) * light)), 0, 255));

            for (int y = top; y <= bottom; ++y) {
                for (int x = left; x <= right; ++x) {
                    const double px = x + 0.5;
                    const double py = y + 0.5;
                    const double wa = ((b.y - c.y) * (px - c.x) + (c.x - b.x) * (py - c.y)) / denominator;
                    const double wb = ((c.y - a.y) * (px - c.x) + (a.x - c.x) * (py - c.y)) / denominator;
                    const double wc = 1.0 - wa - wb;
                    if (wa < -1e-6 || wb < -1e-6 || wc < -1e-6)
                        continue;
                    const double z = wa * a.z + wb * b.z + wc * c.z;
                    const size_t pixel_index = size_t(y) * size_t(side) + size_t(x);
                    if (z <= depth[pixel_index])
                        continue;
                    depth[pixel_index] = z;
                    set_pixel(x, y, red, green, blue);
                    drew_model = true;
                }
            }
        }
        if (!drew_model)
            draw_fallback();
    }

    return image;
}

double triangle_area(const OneClickMixPlatePreview& plate, size_t face_index)
{
    if (face_index >= plate.indices.size())
        return 1.0;
    const auto& face = plate.indices[face_index];
    for (int index : face)
        if (index < 0 || size_t(index) >= plate.vertices.size())
            return 1.0;
    const auto& a = plate.vertices[size_t(face[0])];
    const auto& b = plate.vertices[size_t(face[1])];
    const auto& c = plate.vertices[size_t(face[2])];
    const double ux = double(b[0]) - a[0], uy = double(b[1]) - a[1], uz = double(b[2]) - a[2];
    const double vx = double(c[0]) - a[0], vy = double(c[1]) - a[1], vz = double(c[2]) - a[2];
    const double cx = uy * vz - uz * vy;
    const double cy = uz * vx - ux * vz;
    const double cz = ux * vy - uy * vx;
    const double area = 0.5 * std::sqrt(cx * cx + cy * cy + cz * cz);
    return std::isfinite(area) && area > 0.0 ? area : 1.0;
}

std::vector<CRMatchTarget> build_match_targets(const OneClickMixPlatePreview& plate)
{
    std::map<uint64_t, double> weighted_colors;
    const size_t count = std::min(plate.indices.size(), plate.face_colors.size());
    for (size_t i = 0; i < count; ++i)
        weighted_colors[packed_rgb(plate.face_colors[i])] += triangle_area(plate, i);

    std::vector<CRMatchTarget> targets;
    targets.reserve(std::min<std::size_t>(weighted_colors.size(), CR_MATCH_MAX_TARGETS));
    for (const auto& item : weighted_colors) {
        if (targets.size() >= CR_MATCH_MAX_TARGETS)
            break;
        const auto rgb = unpacked_rgb(item.first);
        CRMatchTarget target{};
        target.id = item.first;
        target.rgb = C3dkmSrgb{static_cast<unsigned char>(rgb[0]), static_cast<unsigned char>(rgb[1]),
                               static_cast<unsigned char>(rgb[2])};
        target.weight = item.second;
        targets.push_back(target);
    }
    return targets;
}

struct MatchRun {
    bool                            valid{false};
    std::vector<CRMatchColorResult> colors;
    std::array<uint64_t, CR_MATCH_MAX_PALETTE> selected{{0, 0, 0, 0}};
    std::array<int, CR_MATCH_MAX_PALETTE> selector_indices{{-1, -1, -1, -1}};
    unsigned int                    selected_count{0};
    double                          mean_delta_e2000{0.0};
    double                          max_delta_e2000{0.0};
};

void log_match_result(const char* source, const CRMatchResult& result)
{
    ONE_CLICK_MIX_LOG << "[OneClickMix][" << source << "] result"
                            << " selected_count=" << result.selected_material_count
                            << " color_count=" << result.color_count
                            << " mean_delta_e2000=" << result.weighted_mean_delta_e2000
                            << " max_delta_e2000=" << result.max_delta_e2000;
    for (unsigned int i = 0; i < result.color_count; ++i) {
        const CRMatchColorResult& color = result.colors[i];
        const std::array<std::size_t, 3> target_rgb = unpacked_rgb(color.target_id);
        ONE_CLICK_MIX_LOG << "[OneClickMix][" << source << "] color[" << i << "]"
                                << " target_id=" << color.target_id
                                << " target_rgb=(" << target_rgb[0] << "," << target_rgb[1]
                                << "," << target_rgb[2] << ")"
                                << " target_hex=" << rgb_hex(target_rgb[0], target_rgb[1], target_rgb[2])
                                << " returned_rgb=(" << unsigned(color.predicted_rgb.r) << ","
                                << unsigned(color.predicted_rgb.g) << "," << unsigned(color.predicted_rgb.b) << ")"
                                << " returned_hex=" << rgb_hex(color.predicted_rgb.r, color.predicted_rgb.g,
                                                                 color.predicted_rgb.b)
                                << " delta_e2000=" << color.delta_e2000
                                << " mix_model=" << color.mix_model
                                << " component_count=" << color.component_count;
    }
}

class TargetColorPanel final : public wxScrolledWindow
{
public:
    explicit TargetColorPanel(wxWindow* parent)
        : wxScrolledWindow(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                           wxVSCROLL | wxBORDER_NONE)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetBackgroundColour(DialogStyle::Sidebar());
        const int visible_height = content_height_for_rows(1);
        SetMinSize(wxSize(-1, visible_height));
        SetMaxSize(wxSize(-1, visible_height));
        SetScrollRate(0, row_pitch());
        Bind(wxEVT_PAINT, &TargetColorPanel::on_paint, this);
        Bind(wxEVT_SIZE, &TargetColorPanel::on_size, this);
    }

    void set_colors(std::vector<std::pair<wxColour, wxColour>> colors)
    {
        m_colors = std::move(colors);
        Scroll(0, 0);
        update_virtual_size();
        Refresh();
    }

private:
    static constexpr int kMaxColumns = 6;

    int item_height() const { return FromDIP(38); }
    int item_gap() const { return FromDIP(8); }
    int row_pitch() const { return item_height() + item_gap(); }

    int content_height_for_rows(int rows) const
    {
        rows = std::max(rows, 1);
        return FromDIP(4) + rows * item_height() + (rows - 1) * item_gap() + FromDIP(8);
    }

    int column_count() const
    {
        const int width = std::max(GetClientSize().x, 1);
        const int minimum_item_width = FromDIP(78);
        return std::clamp((width + item_gap()) / (minimum_item_width + item_gap()),
                          1, kMaxColumns);
    }

    void update_visible_rows(int rows)
    {
        rows = std::clamp(rows, 1, 2);
        if (rows == m_visible_rows)
            return;

        m_visible_rows = rows;
        const wxSize visible_size(-1, content_height_for_rows(rows));
        SetMinSize(visible_size);
        SetMaxSize(visible_size);
        InvalidateBestSize();
        if (wxWindow* parent = GetParent())
            parent->InvalidateBestSize();
        if (wxWindow* top_level = wxGetTopLevelParent(this))
            top_level->Layout();
    }

    void update_virtual_size()
    {
        const int columns = column_count();
        const int rows = std::max(1, (static_cast<int>(m_colors.size()) + columns - 1) / columns);
        update_visible_rows(rows);
        SetVirtualSize(std::max(GetClientSize().x, 1),
                       content_height_for_rows(rows));
    }

    void on_size(wxSizeEvent& event)
    {
        update_virtual_size();
        Refresh();
        event.Skip();
    }

    void on_paint(wxPaintEvent&)
    {
        wxAutoBufferedPaintDC dc(this);
        PrepareDC(dc);
        dc.SetBackground(wxBrush(DialogStyle::Sidebar()));
        dc.Clear();
        if (m_colors.empty())
            return;

        const int gap = FromDIP(8);
        const int columns = column_count();
        const int box_w = std::max(FromDIP(78),
            (GetClientSize().x - gap * (columns - 1)) / columns);
        const int sw = FromDIP(20);
        for (size_t i = 0; i < m_colors.size(); ++i) {
            const int column = int(i) % columns;
            const int row = int(i) / columns;
            const int x = column * (box_w + gap);
            const int item_y = FromDIP(4) + row * row_pitch();
            const int swatch_y = item_y + FromDIP(5);
            const wxColour item_background = DialogStyle::Surface();
            dc.SetPen(wxPen(item_background));
            dc.SetBrush(wxBrush(item_background));
            dc.DrawRoundedRectangle(x, item_y, box_w, item_height(), FromDIP(4));
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(m_colors[i].first));
            dc.DrawRoundedRectangle(x + FromDIP(8), swatch_y, sw, sw, FromDIP(3));
            dc.SetTextForeground(StateColor::darkModeColorFor(kMutedText));
            dc.DrawText(wxString::FromUTF8("\xe2\x86\x92"), x + FromDIP(34), swatch_y + FromDIP(1));
            dc.SetBrush(wxBrush(m_colors[i].second));
            dc.DrawRoundedRectangle(x + FromDIP(49), swatch_y, sw, sw, FromDIP(3));
        }
    }

    std::vector<std::pair<wxColour, wxColour>> m_colors;
    int m_visible_rows{1};
};

wxStaticText* section_title(wxWindow* parent, const wxString& text)
{
    auto* label = new wxStaticText(parent, wxID_ANY, text);
    label->SetFont(Label::Head_14);
    label->SetForegroundColour(StateColor::darkModeColorFor(kText));
    return label;
}

} // namespace

class OneClickMixCatalog
{
public:
    struct CatalogMaterialMeta {
        uint64_t id{0};
        std::string material;
        std::string color_name;
        std::string official_hex;
        C3dkmSrgb rgb{};
        unsigned int standard_modes{0};
    };

    explicit OneClickMixCatalog(const std::vector<std::string>& filament_ids) : m_materials(filament_ids.size())
    {
        auto text = [](const char* value) { return value != nullptr ? value : ""; };
        const int open_status = cr_close_open_material_catalog(nullptr, &m_catalog);
        if (open_status != CR_MATCH_OK || m_catalog == nullptr) {
            ONE_CLICK_MIX_LOG << "[OneClickMix][Catalog] open failed status=" << open_status;
            return;
        }
        unsigned int library_count = 0;
        int status = cr_close_get_catalog_libraries(m_catalog, nullptr, 0, &library_count);
        if (status != CR_MATCH_BUFFER_TOO_SMALL || library_count == 0) {
            ONE_CLICK_MIX_LOG << "[OneClickMix][Catalog] query libraries failed status="
                                       << status << " count=" << library_count;
            return;
        }
        std::vector<CRCatalogLibraryInfo> libraries(library_count);
        status = cr_close_get_catalog_libraries(m_catalog, libraries.data(), library_count, &library_count);
        if (status != CR_MATCH_OK) {
            ONE_CLICK_MIX_LOG << "[OneClickMix][Catalog] read libraries failed status=" << status;
            return;
        }
        if (library_count < libraries.size())
            libraries.resize(library_count);
        ONE_CLICK_MIX_LOG << "[OneClickMix][Catalog] library_count=" << library_count;
        for (const CRCatalogLibraryInfo& library : libraries) {
            ONE_CLICK_MIX_LOG << "[OneClickMix][Catalog] library_id=" << text(library.library_id)
                                    << " declared_material_count=" << library.material_count;
            unsigned int material_count = 0;
            status = cr_close_get_library_materials(m_catalog, library.library_id, nullptr, 0, &material_count);
            if (status != CR_MATCH_BUFFER_TOO_SMALL || material_count == 0) {
                ONE_CLICK_MIX_LOG << "[OneClickMix][Catalog] query materials failed"
                                           << " library_id=" << text(library.library_id)
                                           << " status=" << status << " count=" << material_count;
                continue;
            }
            std::vector<CRCatalogMaterialInfo> materials(material_count);
            status = cr_close_get_library_materials(m_catalog, library.library_id, materials.data(), material_count,
                                                    &material_count);
            if (status != CR_MATCH_OK) {
                ONE_CLICK_MIX_LOG << "[OneClickMix][Catalog] read materials failed"
                                           << " library_id=" << text(library.library_id)
                                           << " status=" << status;
                continue;
            }
            if (material_count < materials.size())
                materials.resize(material_count);

            const std::string library_key = text(library.library_id);
            if (m_default_library_id.empty() && library_key != kHyperPlaTranslucentLibraryId)
                m_default_library_id = library_key;
            std::vector<uint64_t>& cmyw_ids = m_cmyw_ids[library_key];
            std::vector<uint64_t>& rybw_ids = m_rybw_ids[library_key];
            std::vector<CatalogMaterialMeta>& catalog_materials = m_library_materials[library_key];
            catalog_materials.reserve(materials.size());
            for (const CRCatalogMaterialInfo& material : materials) {
                catalog_materials.push_back({material.id,
                                             text(material.material),
                                             text(material.color_name),
                                             BaseColorSpectra::display_color_for_sku(text(material.sku), text(material.official_hex)),
                                             material.rgb,
                                             material.standard_modes});
            }

            for (const CRCatalogMaterialInfo& material : materials) {
                // A material may belong to more than one standard palette.
                if ((material.standard_modes & CR_CATALOG_STANDARD_CMYW) != 0)
                    cmyw_ids.push_back(material.id);
                if ((material.standard_modes & CR_CATALOG_STANDARD_RYBW) != 0)
                    rybw_ids.push_back(material.id);
            }
            ONE_CLICK_MIX_LOG << "[OneClickMix][Catalog] library_id=" << library_key
                                       << " standard_palette=CMYW material_count=" << cmyw_ids.size();
            for (size_t i = 0; i < cmyw_ids.size(); ++i)
                ONE_CLICK_MIX_LOG << "[OneClickMix][Catalog] CMYW material_ids[" << i
                                           << "]=" << cmyw_ids[i];
            ONE_CLICK_MIX_LOG << "[OneClickMix][Catalog] library_id=" << library_key
                                       << " standard_palette=RYBW material_count=" << rybw_ids.size();
            for (size_t i = 0; i < rybw_ids.size(); ++i)
                ONE_CLICK_MIX_LOG << "[OneClickMix][Catalog] RYBW material_ids[" << i
                                           << "]=" << rybw_ids[i];

            for (size_t material_index = 0; material_index < materials.size(); ++material_index) {
                const CRCatalogMaterialInfo& info = materials[material_index];
                ONE_CLICK_MIX_LOG << "[OneClickMix][Catalog] material[" << material_index << "]"
                                        << " library_id=" << text(library.library_id)
                                        << " id=" << info.id
                                        << " source_id=" << text(info.source_id)
                                        << " sku=" << text(info.sku)
                                        << " material=" << text(info.material)
                                        << " material_family=" << text(info.material_family)
                                        << " color_name=" << text(info.color_name)
                                        << " official_hex=" << text(info.official_hex)
                                        << " rgb=(" << unsigned(info.rgb.r) << "," << unsigned(info.rgb.g)
                                        << "," << unsigned(info.rgb.b) << ")"
                                        << " has_spectrum=" << info.has_spectrum
                                        << " polynomial_strength=" << info.polynomial_strength
                                        << " standard_modes=" << info.standard_modes;
            }
            for (size_t physical_index = 0; physical_index < filament_ids.size(); ++physical_index) {
                if (m_materials[physical_index].valid)
                    continue;
                // Temporary integration fallback: the host filament_id and the
                // catalog supplier SKU currently use different namespaces. Map
                // to the next unused catalog material so matching can reach the
                // library API without collapsing every physical slot onto the
                // same material ID.
                const auto found = std::find_if(materials.begin(), materials.end(), [&](const CRCatalogMaterialInfo& info) {
                    return std::none_of(m_materials.begin(), m_materials.end(),
                        [&](const MaterialRef& mapped) {
                            return mapped.valid && mapped.id == info.id &&
                                   mapped.library_id == text(library.library_id);
                        });
                });
                if (found != materials.end()) {
                    m_materials[physical_index] = {found->id, library.library_id, true};
                    ONE_CLICK_MIX_LOG << "[OneClickMix][Catalog] physical_slot=" << physical_index + 1
                                            << " filament_id=" << filament_ids[physical_index]
                                            << " mapping=unchecked_fallback"
                                            << " mapped_library=" << text(library.library_id)
                                            << " mapped_material_id=" << found->id
                                            << " catalog_sku=" << text(found->sku)
                                            << " material=" << text(found->material)
                                            << " color_name=" << text(found->color_name)
                                            << " official_hex=" << text(found->official_hex);
                }
            }
        }
    }

    ~OneClickMixCatalog() { if (m_catalog != nullptr) cr_close_free_material_catalog(m_catalog); }

    const std::string& default_library_id() const { return m_default_library_id; }

    const std::vector<CatalogMaterialMeta>* library_materials(const std::string& library_id) const
    {
        const auto found = m_library_materials.find(library_id);
        return found != m_library_materials.end() ? &found->second : nullptr;
    }

    const CatalogMaterialMeta* material_meta(const std::string& library_id, uint64_t material_id) const
    {
        return find_material_meta(library_id, material_id);
    }

    const std::string* library_id_for_physical(size_t physical_index) const
    {
        if (m_catalog == nullptr || physical_index >= m_materials.size() || !m_materials[physical_index].valid)
            return nullptr;
        return &m_materials[physical_index].library_id;
    }

    MatchRun match(const std::vector<size_t>& indices, const std::vector<CRMatchTarget>& targets, int mode,
                   unsigned int standard_palette = 0,
                   const std::string* requested_library_id = nullptr,
                   const std::vector<uint64_t>* requested_material_ids = nullptr) const
    {
        if (m_catalog == nullptr) {
            ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogMatch] catalog is unavailable";
            return {};
        }
        const bool smart_mode = mode == CR_MATCH_MODE_SMART;
        const bool direct_catalog_selection = requested_library_id != nullptr && requested_material_ids != nullptr;
        const bool invalid_physical_selection = !direct_catalog_selection &&
            (indices.empty() || indices.size() > CR_MATCH_MAX_MATERIALS);
        const bool invalid_catalog_selection = direct_catalog_selection &&
            (requested_library_id->empty() || requested_material_ids->empty() ||
             (!smart_mode && requested_material_ids->size() > CR_MATCH_MAX_PALETTE));
        if (targets.empty() || invalid_physical_selection || invalid_catalog_selection) {
            ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogMatch] invalid request dimensions"
                                       << " candidate_count=" << indices.size()
                                       << " catalog_candidate_count="
                                       << (requested_material_ids != nullptr ? requested_material_ids->size() : 0)
                                       << " target_count=" << targets.size();
            return {};
        }
        std::string library_id;
        std::vector<uint64_t> catalog_ids;
        std::map<uint64_t, size_t> physical_by_catalog_id;
        if (direct_catalog_selection) {
            library_id = *requested_library_id;
            catalog_ids.reserve(requested_material_ids->size());
            for (size_t i = 0; i < requested_material_ids->size(); ++i) {
                const uint64_t material_id = (*requested_material_ids)[i];
                const auto inserted = physical_by_catalog_id.emplace(material_id, i);
                if (inserted.second) {
                    catalog_ids.push_back(material_id);
                } else {
                    // The matching library requires unique IDs. Multiple UI slots may
                    // intentionally select the same material, so submit it once and map
                    // every returned component to its first configured slot.
                    ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogMatch] reuse configured material"
                                               << " material_id=" << material_id
                                               << " configuration_slot=" << i + 1
                                               << " first_configuration_slot=" << inserted.first->second + 1;
                }
            }
        }
        if (!direct_catalog_selection) {
            for (size_t physical_index : indices) {
                if (physical_index >= m_materials.size() || !m_materials[physical_index].valid) {
                    ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogMatch] physical filament is not mapped"
                                               << " physical_slot=" << physical_index + 1;
                    return {};
                }
                const MaterialRef& material = m_materials[physical_index];
                if (library_id.empty()) library_id = material.library_id;
                else if (library_id != material.library_id) {
                    ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogMatch] candidates belong to different libraries"
                                               << " expected_library=" << library_id
                                               << " physical_slot=" << physical_index + 1
                                               << " actual_library=" << material.library_id;
                    return {};
                }
                if (!physical_by_catalog_id.emplace(material.id, physical_index).second) {
                    ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogMatch] duplicate catalog material"
                                               << " material_id=" << material.id
                                               << " physical_slot=" << physical_index + 1;
                    return {};
                }
                catalog_ids.push_back(material.id);
            }
        }

        const std::vector<uint64_t>* fixed_ids = &catalog_ids;
        const char* candidate_scope = smart_mode ? "whole_library" : "selected_materials";
        const char* standard_palette_name = "none";
        const std::map<std::string, std::vector<uint64_t>>* standard_palettes = nullptr;
        if (standard_palette == CR_CATALOG_STANDARD_CMYW) {
            standard_palette_name = "CMYW";
            standard_palettes = &m_cmyw_ids;
        } else if (standard_palette == CR_CATALOG_STANDARD_RYBW) {
            standard_palette_name = "RYBW";
            standard_palettes = &m_rybw_ids;
        }
        if (!smart_mode && !direct_catalog_selection && standard_palettes != nullptr) {
            const auto palette = standard_palettes->find(library_id);
            if (palette == standard_palettes->end() || palette->second.size() != 4) {
                ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogMatch] incomplete standard palette"
                                           << " library_id=" << library_id
                                           << " standard_palette=" << standard_palette_name
                                           << " material_count="
                                           << (palette == standard_palettes->end() ? 0 : palette->second.size());
                return {};
            }
            fixed_ids = &palette->second;
            candidate_scope = standard_palette == CR_CATALOG_STANDARD_CMYW
                ? "standard_cmyw" : "standard_rybw";

            if (indices.size() == fixed_ids->size()) {
                physical_by_catalog_id.clear();
                for (size_t i = 0; i < fixed_ids->size(); ++i)
                    physical_by_catalog_id.emplace((*fixed_ids)[i], indices[i]);
            } else {
                ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogMatch] standard physical palette is incomplete"
                                           << " standard_palette=" << standard_palette_name
                                           << " physical_count=" << indices.size()
                                           << " required_count=" << fixed_ids->size();
            }
        }

        CRLibraryMatchRequest request{};
        request.struct_size = sizeof(request);
        request.catalog = m_catalog;
        request.library_id = library_id.c_str();
        request.material_ids = smart_mode ? nullptr : fixed_ids->data();
        request.material_count = smart_mode ? 0u : static_cast<unsigned int>(fixed_ids->size());
        request.targets = targets.data();
        request.target_count = static_cast<unsigned int>(targets.size());
        request.mode = mode;
        request.max_materials = smart_mode ? 4u : CR_MATCH_MAX_PALETTE;

        ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogRequest] before cr_close_match_library_palette"
                                   << " struct_size=" << request.struct_size
                                   << " library_id=" << request.library_id
                                   << " material_count=" << request.material_count
                                   << " target_count=" << request.target_count
                                   << " mode=" << request.mode
                                   << " mode_name=" << (request.mode == CR_MATCH_MODE_SMART ? "SMART" : "FIXED")
                                   << " candidate_scope=" << candidate_scope
                                   << " standard_palette=" << standard_palette_name
                                   << " max_materials=" << request.max_materials;
        for (unsigned int material_index = 0; material_index < request.material_count; ++material_index) {
            const uint64_t material_id = request.material_ids[material_index];
            const auto physical = physical_by_catalog_id.find(material_id);
            const CatalogMaterialMeta* meta = find_material_meta(library_id, material_id);
            ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogRequest] material_ids[" << material_index
                                       << "]=" << material_id
                                       << " configuration_slot="
                                       << (physical == physical_by_catalog_id.end() ? 0 : physical->second + 1)
                                       << " material=" << (meta != nullptr ? meta->material : std::string())
                                       << " official_hex=" << (meta != nullptr ? meta->official_hex : std::string());
        }
        if (smart_mode) {
            const auto library_materials = m_library_materials.find(library_id);
            if (library_materials != m_library_materials.end()) {
                for (size_t i = 0; i < library_materials->second.size(); ++i) {
                    const CatalogMaterialMeta& meta = library_materials->second[i];
                    ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogRequest] library_candidate[" << i << "]"
                                               << " material_id=" << meta.id
                                               << " material=" << meta.material
                                               << " official_hex=" << meta.official_hex;
                }
            }
        }
        for (unsigned int target_index = 0; target_index < request.target_count; ++target_index) {
            const CRMatchTarget& target = request.targets[target_index];
            ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogRequest] target[" << target_index << "]"
                                       << " id=" << target.id
                                       << " rgb=(" << unsigned(target.rgb.r) << ","
                                       << unsigned(target.rgb.g) << "," << unsigned(target.rgb.b) << ")"
                                       << " weight=" << target.weight;
        }

        MatchRun run;
        run.colors.resize(targets.size());
        CRMatchResult result{};
        result.colors = run.colors.data();
        result.colors_capacity = static_cast<unsigned int>(run.colors.size());
        const int match_status = cr_close_match_library_palette(&request, &result);
        if (match_status != CR_MATCH_OK) {
            ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogMatch] cr_close_match_library_palette failed"
                                       << " status=" << match_status
                                       << " library_id=" << library_id;
            return {};
        }
        log_match_result("CatalogMatch", result);
        for (unsigned int i = 0; i < result.selected_material_count; ++i) {
            const uint64_t material_id = result.selected_material_ids[i];
            const CatalogMaterialMeta* meta = find_material_meta(library_id, material_id);
            ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogMatch] selected[" << i << "]"
                                       << " material_id=" << material_id
                                       << " material=" << (meta != nullptr ? meta->material : std::string())
                                       << " official_hex=" << (meta != nullptr ? meta->official_hex : std::string());
        }
        for (unsigned int color_index = 0; color_index < result.color_count; ++color_index) {
            const CRMatchColorResult& color = result.colors[color_index];
            for (unsigned int component_index = 0; component_index < color.component_count; ++component_index) {
                const uint64_t material_id = color.components[component_index].material_id;
                const CatalogMaterialMeta* meta = find_material_meta(library_id, material_id);
                ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogMatch] color[" << color_index
                                           << "].component[" << component_index << "]"
                                           << " material_id=" << material_id
                                           << " material=" << (meta != nullptr ? meta->material : std::string())
                                           << " official_hex="
                                           << (meta != nullptr ? meta->official_hex : std::string())
                                           << " weight=" << color.components[component_index].weight;
            }
        }
        run.colors.resize(result.color_count);
        run.selected_count = result.selected_material_count;
        std::map<uint64_t, size_t> recipe_slot_by_catalog_id = physical_by_catalog_id;
        if (smart_mode && direct_catalog_selection) {
            recipe_slot_by_catalog_id.clear();
            for (unsigned int i = 0; i < result.selected_material_count; ++i) {
                const uint64_t material_id = result.selected_material_ids[i];
                const auto option = physical_by_catalog_id.find(material_id);
                if (option == physical_by_catalog_id.end()) {
                    ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogMatch] selected material is absent from dropdown"
                                               << " material_id=" << material_id;
                    return {};
                }
                run.selector_indices[i] = static_cast<int>(option->second);
                run.selected[i] = i + 1;
                recipe_slot_by_catalog_id.emplace(material_id, i);
            }
        }
        for (unsigned int i = 0; i < result.selected_material_count; ++i) {
            if (!(smart_mode && direct_catalog_selection)) {
                const auto found = physical_by_catalog_id.find(result.selected_material_ids[i]);
                if (found == physical_by_catalog_id.end()) {
                    ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogMatch] selected material cannot map to configuration slot"
                                               << " material_id=" << result.selected_material_ids[i];
                    return {};
                }
                run.selector_indices[i] = static_cast<int>(found->second);
                run.selected[i] = found->second + 1;
            }
        }
        for (CRMatchColorResult& color : run.colors) {
            for (unsigned int i = 0; i < color.component_count; ++i) {
                const auto found = recipe_slot_by_catalog_id.find(color.components[i].material_id);
                if (found == recipe_slot_by_catalog_id.end()) {
                    ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogMatch] recipe component cannot map to configuration slot"
                                               << " material_id=" << color.components[i].material_id;
                    return {};
                }
                color.components[i].material_id = found->second + 1;
            }
        }
        run.mean_delta_e2000 = result.weighted_mean_delta_e2000;
        run.max_delta_e2000 = result.max_delta_e2000;
        run.valid = true;
        return run;
    }

private:
    struct MaterialRef { uint64_t id{0}; std::string library_id; bool valid{false}; };

    const CatalogMaterialMeta* find_material_meta(const std::string& library_id, uint64_t material_id) const
    {
        const auto library = m_library_materials.find(library_id);
        if (library == m_library_materials.end())
            return nullptr;
        const auto material = std::find_if(library->second.begin(), library->second.end(),
            [material_id](const CatalogMaterialMeta& item) { return item.id == material_id; });
        return material != library->second.end() ? &*material : nullptr;
    }

    CRMaterialCatalog* m_catalog{nullptr};
    std::vector<MaterialRef> m_materials;
    std::map<std::string, std::vector<uint64_t>> m_cmyw_ids;
    std::map<std::string, std::vector<uint64_t>> m_rybw_ids;
    std::map<std::string, std::vector<CatalogMaterialMeta>> m_library_materials;
    std::string m_default_library_id;
};

OneClickMixDialog::OneClickMixDialog(wxWindow* parent,
                                     const std::vector<std::string>& physical_colors,
                                     const std::vector<std::string>& filament_names,
                                     const std::vector<std::string>& filament_types,
                                     const std::vector<std::string>& filament_ids,
                                     const std::vector<wxString>& plate_names,
                                     const std::vector<OneClickMixPlatePreview>& plate_previews,
                                     int current_plate_index)
    : DPIDialog(parent, wxID_ANY, _L("One-click Mix"), wxDefaultPosition, wxDefaultSize,
                wxCAPTION | wxCLOSE_BOX)
    , m_filament_names(filament_names)
    , m_filament_types(filament_types)
    , m_plate_names(plate_names)
    , m_plate_previews(plate_previews)
    , m_catalog(std::make_unique<OneClickMixCatalog>(filament_ids))
{
    m_physical_colors.reserve(physical_colors.size());
    for (const std::string& color : physical_colors)
        m_physical_colors.emplace_back(safe_colour(color));
    if (m_plate_names.empty())
        m_plate_names.push_back(_L("Plate 1"));

    build_ui();
    if (m_plate_choice)
        m_plate_choice->SetSelection(std::clamp(current_plate_index, 0, int(m_plate_names.size()) - 1));

    rebuild_mode_previews();

    wxGetApp().UpdateDlgDarkUI(this);
    update_filament_source_tabs();
    apply_one_click_combo_style(m_plate_choice);
    for (ComboBox* combo : m_filament_combos)
        apply_one_click_combo_style(combo);
    const wxSize dialog_size(FromDIP(960), FromDIP(736));
    SetSize(dialog_size);
    SetMinSize(dialog_size);
    SetMaxSize(dialog_size);
    CenterOnParent();
}

OneClickMixDialog::~OneClickMixDialog() = default;

OneClickMixResult OneClickMixDialog::get_result() const
{
    OneClickMixResult result;
    result.mode = m_mode;
    result.plate_index = m_plate_choice ? m_plate_choice->GetSelection() : 0;
    for (size_t i = 0; i < m_filament_combos.size(); ++i) {
        const int selection = m_filament_combos[i] ? m_filament_combos[i]->GetSelection() : wxNOT_FOUND;
        result.filament_indices[i] = selection;
        if (selection < 0 || size_t(selection) >= m_catalog_option_ids.size() || !m_catalog)
            continue;
        const uint64_t material_id = m_catalog_option_ids[size_t(selection)];
        const OneClickMixCatalog::CatalogMaterialMeta* meta =
            m_catalog->material_meta(m_catalog_library_id, material_id);
        if (meta == nullptr)
            continue;
        OneClickMixConfiguredMaterial configured;
        configured.id = material_id;
        configured.library_id = m_catalog_library_id;
        configured.material = meta->material;
        configured.color_name = meta->color_name;
        configured.official_hex = meta->official_hex.empty()
            ? rgb_hex(meta->rgb.r, meta->rgb.g, meta->rgb.b) : meta->official_hex;
        result.configured_materials.push_back(std::move(configured));
    }
    result.recipes = m_recipes;
    return result;
}

bool OneClickMixDialog::selected_filaments_match_current() const
{
    const OneClickMixResult selected = get_result();
    if (m_filament_names.size() != m_physical_colors.size() ||
        selected.configured_materials.size() != m_physical_colors.size())
        return false;

    auto normalized_name = [](const std::string& value) {
        wxString name = wxString::FromUTF8(value);
        name.Trim(true).Trim(false);
        const int printer_suffix = name.Find(" @");
        if (printer_suffix != wxNOT_FOUND)
            name = name.Left(printer_suffix);
        name.Trim(true).Trim(false);
        return name;
    };

    for (size_t slot = 0; slot < selected.configured_materials.size(); ++slot) {
        const OneClickMixConfiguredMaterial& configured = selected.configured_materials[slot];
        const wxString current_name = normalized_name(m_filament_names[slot]);
        if (normalized_name(configured.material).CmpNoCase(current_name) != 0 &&
            !(configured.library_id == kHyperPlaTranslucentLibraryId &&
              current_name.CmpNoCase(kDecomposeHyperPlaTranslucentType) == 0))
            return false;

        const wxColour configured_color(wxString::FromUTF8(configured.official_hex));
        const wxColour& current_color = m_physical_colors[slot];
        if (!configured_color.IsOk() || !current_color.IsOk() ||
            configured_color.Red() != current_color.Red() ||
            configured_color.Green() != current_color.Green() ||
            configured_color.Blue() != current_color.Blue())
            return false;
    }

    return true;
}

void OneClickMixDialog::on_dpi_changed(const wxRect& suggested_rect)
{
    (void) suggested_rect;
    const wxSize dialog_size(FromDIP(960), FromDIP(736));
    SetMinSize(wxDefaultSize);
    SetMaxSize(wxDefaultSize);
    SetSize(dialog_size);
    SetMinSize(dialog_size);
    SetMaxSize(dialog_size);
    refresh_mode_preview_bitmaps();
    enforce_one_click_combo_heights(m_plate_choice, m_filament_combos);
    Layout();
    Refresh();
}

void OneClickMixDialog::build_ui()
{
    SetBackgroundColour(DialogStyle::Surface());
    auto* root = new wxBoxSizer(wxVERTICAL);
    auto* content = new wxBoxSizer(wxHORIZONTAL);

    auto* mode_panel = new wxPanel(this, wxID_ANY);
    mode_panel->SetBackgroundColour(DialogStyle::Sidebar());
    mode_panel->SetMinSize(wxSize(FromDIP(212), -1));
    mode_panel->SetMaxSize(wxSize(FromDIP(212), -1));
    auto* mode_layout = create_mode_section(mode_panel);
    mode_panel->SetSizer(mode_layout);
    content->Add(mode_panel, 0, wxEXPAND | wxRIGHT, FromDIP(10));

    auto* right = new wxBoxSizer(wxVERTICAL);
    auto* preview_filament_panel = new wxPanel(this, wxID_ANY);
    preview_filament_panel->SetBackgroundColour(DialogStyle::Sidebar());
    auto* preview_filament_outer = new wxBoxSizer(wxVERTICAL);
    preview_filament_outer->Add(create_preview_section(preview_filament_panel), 1,
                                wxEXPAND | wxALL, FromDIP(12));
    preview_filament_outer->Add(create_filament_section(preview_filament_panel), 0,
                                wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(12));
    preview_filament_panel->SetSizer(preview_filament_outer);
    right->Add(preview_filament_panel, 1, wxEXPAND | wxBOTTOM, FromDIP(10));

    auto* target_panel = new wxPanel(this, wxID_ANY);
    target_panel->SetBackgroundColour(DialogStyle::Sidebar());
    auto* target_outer = new wxBoxSizer(wxVERTICAL);
    target_outer->Add(create_target_section(target_panel), 1, wxEXPAND | wxALL, FromDIP(12));
    target_panel->SetSizer(target_outer);
    right->Add(target_panel, 0, wxEXPAND);

    content->Add(right, 1, wxEXPAND);
    root->Add(content, 1, wxEXPAND | wxALL, FromDIP(14));
    auto* action_panel = new wxPanel(this);
    DialogStyle::StyleFooter(*action_panel);
    DialogStyle::SetFooterActions(*action_panel, create_button_bar(action_panel), 12);
    root->Add(action_panel, 0, wxEXPAND);
    SetSizer(root);
}

wxBoxSizer* OneClickMixDialog::create_mode_section(wxWindow* parent)
{
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    auto* tabs = new wxBoxSizer(wxHORIZONTAL);
    const std::array<wxString, 2> source_labels{{_L("Original"), _L("Translucent")}};
    const bool dark = wxGetApp().dark_mode();
    const wxColour accent("#1FCA63");
    StateColor background(DialogStyle::Sidebar());
    background.setUseDarkModeMapping(false);
    StateColor ink(
        std::make_pair(wxColour(dark ? "#7C8794" : "#9199A6"), static_cast<int>(StateColor::Disabled)),
        std::make_pair(DialogStyle::action_fill(accent, DialogStyle::ActionFeedback::Pressed, dark), static_cast<int>(StateColor::Pressed)),
        std::make_pair(DialogStyle::action_fill(accent, DialogStyle::ActionFeedback::Hovered, dark), static_cast<int>(StateColor::Hovered)),
        std::make_pair(DialogStyle::Text(), static_cast<int>(StateColor::Normal)));
    ink.setUseDarkModeMapping(false);
    ink.setTakeFocusedAsHovered(false);
    for (size_t i = 0; i < source_labels.size(); ++i) {
        auto* tab = new Button(parent, source_labels[i], wxEmptyString, wxBORDER_NONE);
        tab->SetMinSize(wxSize(-1, FromDIP(32)));
        tab->SetBackgroundColor(background);
        tab->SetTextColor(ink);
        tab->SetCornerRadius(0);
        tab->SetBackgroundStyle(wxBG_STYLE_PAINT);
        tab->SetCursor(wxCURSOR_HAND);
        tab->Bind(wxEVT_BUTTON, [this, i](wxCommandEvent&) {
            select_filament_source(static_cast<FilamentSource>(i));
        });

        tabs->Add(tab, 1, wxEXPAND);
        m_filament_source_tabs[i] = tab;
    }
    sizer->Add(tabs, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));

    sizer->Add(section_title(parent, _L("Matching Mode")), 0, wxLEFT | wxRIGHT | wxTOP | wxBOTTOM,
               FromDIP(12));

    wxString smart_label = _L("Smart (Recommended)");
    wxString smart_subtitle;
    int open_parenthesis = smart_label.Find('(');
    wxChar close_parenthesis = ')';
    if (open_parenthesis == wxNOT_FOUND) {
        open_parenthesis = smart_label.Find(wxChar(0xFF08));
        close_parenthesis = wxChar(0xFF09);
    }
    const int close_position = smart_label.Find(close_parenthesis, true);
    if (open_parenthesis != wxNOT_FOUND && close_position > open_parenthesis) {
        smart_subtitle = smart_label.Mid(open_parenthesis + 1, close_position - open_parenthesis - 1);
        smart_label = smart_label.Left(open_parenthesis);
        smart_label.Trim(true).Trim(false);
        smart_subtitle.Trim(true).Trim(false);
    }

    const std::array<wxString, 6> labels{{smart_label, "CMYW", "CMYK", "RYBK", "RYBW",
                                         _L("Double-wall CMYW")}};
    for (size_t i = 0; i < labels.size(); ++i) {
        auto* button = new Button(parent, labels[i]);
        button->SetFont(Label::Body_12);
        button->SetMinSize(wxSize(FromDIP(204), FromDIP(74)));
        button->SetMaxSize(wxSize(FromDIP(204), FromDIP(74)));
        button->SetContentLayout(9, 4, 9);
        button->SetTrailingIcon("one_click_mix_right", 20);
        if (i == mode_index(OneClickMixMode::Smart) && !smart_subtitle.IsEmpty())
            button->SetSubtitle(smart_subtitle, kBrand);
        if (i == mode_index(OneClickMixMode::DoubleWallCMYW))
            button->SetSubtitle("Beta", kBrand);
        button->SetCornerRadius(FromDIP(4));
        button->Bind(wxEVT_BUTTON, [this, i](wxCommandEvent&) {
            select_mode(static_cast<OneClickMixMode>(i));
        });
        m_mode_buttons[i] = button;
        sizer->Add(button, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(4));
    }
    sizer->AddStretchSpacer();
    return sizer;
}

wxBoxSizer* OneClickMixDialog::create_preview_section(wxWindow* parent)
{
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    auto* heading = new wxBoxSizer(wxHORIZONTAL);
    heading->Add(section_title(parent, _L("Model Preview")), 1, wxALIGN_CENTER_VERTICAL);

    const StateColor navigation_border(wxGetApp().dark_mode() ? wxColour("#505052") : wxColour("#D0D4DE"));
    auto* previous = new Button(parent, "<");
    previous->SetMinSize(wxSize(FromDIP(30), FromDIP(30)));
    previous->SetBorderColor(navigation_border);
    previous->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        select_plate((m_plate_choice ? m_plate_choice->GetSelection() : 0) - 1);
    });
    heading->Add(previous, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));

    m_plate_choice = new ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition,
                                  wxSize(FromDIP(210), FromDIP(32)), 0, nullptr, wxCB_READONLY);
    m_plate_choice->SetMinSize(wxSize(FromDIP(210), FromDIP(32)));
    m_plate_choice->SetMaxSize(wxSize(FromDIP(210), FromDIP(32)));
    m_plate_choice->SetFont(Label::Body_12);
    apply_one_click_combo_style(m_plate_choice);
    for (size_t i = 0; i < m_plate_names.size(); ++i)
        m_plate_choice->Append(wxString::Format(_L("Plate %u - %s"), unsigned(i + 1), m_plate_names[i]));
    m_plate_choice->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent&) {
        enforce_one_click_combo_height(m_plate_choice);
        rebuild_mode_previews();
    });
    heading->Add(m_plate_choice, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));

    auto* next = new Button(parent, ">");
    next->SetMinSize(wxSize(FromDIP(30), FromDIP(30)));
    next->SetBorderColor(navigation_border);
    next->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        select_plate((m_plate_choice ? m_plate_choice->GetSelection() : 0) + 1);
    });
    heading->Add(next, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));

    auto* reset = new Button(parent, wxEmptyString, "toolbar_reset", 0, 16);
    reset->SetMinSize(wxSize(FromDIP(30), FromDIP(30)));
    reset->SetBorderColor(navigation_border);
    reset->SetToolTip(_L("Reset view"));
    reset->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (m_original_preview)
            m_original_preview->reset_view();
        if (m_mixed_preview)
            m_mixed_preview->reset_view();
    });
    heading->Add(reset, 0, wxALIGN_CENTER_VERTICAL);
    sizer->Add(heading, 0, wxEXPAND | wxBOTTOM, FromDIP(10));

    auto* previews = new wxBoxSizer(wxHORIZONTAL);
    wxGLAttributes canvas_attrs;
    canvas_attrs.PlatformDefaults().RGBA().DoubleBuffer().Depth(24);
    const bool request_multisample = OpenGLManager::can_multisample();
    if (request_multisample)
        canvas_attrs.SampleBuffers(1).Samplers(4);
    canvas_attrs.EndList();
    if (request_multisample && !wxGLCanvas::IsDisplaySupported(canvas_attrs)) {
        canvas_attrs.Reset();
        canvas_attrs.PlatformDefaults().RGBA().DoubleBuffer().Depth(24).EndList();
    }
    auto add_preview = [this, parent, previews, &canvas_attrs](const wxString& title, bool mixed,
                                                       TexturePreviewCanvas*& output) {
        const wxColour preview_background = DialogStyle::Surface();
        auto* container = new wxPanel(parent, wxID_ANY);
        container->SetBackgroundColour(preview_background);
        auto* panel_sizer = new wxBoxSizer(wxVERTICAL);
        auto* label = new wxStaticText(container, wxID_ANY, title);
        label->SetFont(Label::Body_12);
        label->SetForegroundColour(StateColor::darkModeColorFor(kText));
        label->SetBackgroundColour(preview_background);
        panel_sizer->Add(label, 0, wxLEFT | wxTOP, FromDIP(12));
        auto* preview = new TexturePreviewCanvas(container, canvas_attrs);
        preview->set_background_colour(preview_background);
        preview->set_reset_overlay_visible(false);
        preview->set_prepare_page_rendering(true);
        if (Plater* plater = wxGetApp().plater()) {
            Camera& camera = plater->get_camera();
            preview->set_prepare_page_projection(
                camera.get_type() == Camera::EType::Ortho,
                static_cast<float>(camera.get_distance()));
        }
        preview->SetMinSize(wxSize(FromDIP(260), FromDIP(190)));
        // Match the Prepare page's "topfront" view: look down from the
        // front at 45 degrees, without the sideways rotation of the OBJ view.
        preview->set_default_view(-45.0f, 0.0f);
        panel_sizer->Add(preview, 1, wxEXPAND);
        container->SetSizer(panel_sizer);
        previews->Add(container, 1, wxEXPAND | (mixed ? wxLEFT : 0), mixed ? FromDIP(10) : 0);
        output = preview;
    };
    add_preview(_L("Original Model"), false, m_original_preview);
    add_preview(_L("Preview - Mixed Color"), true, m_mixed_preview);
    m_original_preview->set_view_changed_callback([this](const TexturePreviewCanvas::ViewState& state) {
        if (m_mixed_preview)
            m_mixed_preview->set_view_state(state);
    });
    m_mixed_preview->set_view_changed_callback([this](const TexturePreviewCanvas::ViewState& state) {
        if (m_original_preview)
            m_original_preview->set_view_state(state);
    });
    sizer->Add(previews, 1, wxEXPAND);
    return sizer;
}

wxBoxSizer* OneClickMixDialog::create_filament_section(wxWindow* parent)
{
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    sizer->Add(section_title(parent, _L("Filament Configuration")), 0, wxBOTTOM, FromDIP(10));

    auto* grid = new wxFlexGridSizer(2, 2, FromDIP(20), FromDIP(10));
    grid->AddGrowableCol(0, 1);
    grid->AddGrowableCol(1, 1);
    for (size_t i = 0; i < 4; ++i) {
        auto* cell = new wxPanel(parent, wxID_ANY);
        cell->SetBackgroundColour(DialogStyle::Sidebar());
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        auto* label_box = new wxPanel(cell, wxID_ANY, wxDefaultPosition,
                                      wxSize(FromDIP(28), FromDIP(28)), wxBORDER_NONE);
        label_box->SetMinSize(wxSize(FromDIP(28), FromDIP(28)));
        label_box->SetMaxSize(wxSize(FromDIP(28), FromDIP(28)));
        label_box->SetBackgroundColour(DialogStyle::Sidebar());
        auto* label = new wxStaticText(label_box, wxID_ANY, "C");
        label->SetFont(Label::Body_13);
        label->SetBackgroundColour(DialogStyle::Sidebar());
        auto* label_sizer = new wxBoxSizer(wxVERTICAL);
        label_sizer->AddStretchSpacer();
        label_sizer->Add(label, 0, wxALIGN_CENTER_HORIZONTAL);
        label_sizer->AddStretchSpacer();
        label_box->SetSizer(label_sizer);
        row->Add(label_box, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(7));
        auto* combo = new ComboBox(cell, wxID_ANY, wxEmptyString, wxDefaultPosition,
                                   wxSize(-1, FromDIP(32)), 0, nullptr, wxCB_READONLY);
        combo->SetMinSize(wxSize(-1, FromDIP(32)));
        combo->SetMaxSize(wxSize(-1, FromDIP(32)));
        combo->SetFont(Label::Body_12);
        combo->SetTrailingIcon("drop_down", 16);
        apply_one_click_combo_style(combo);
        combo->Bind(wxEVT_COMBOBOX, [this, combo](wxCommandEvent&) {
            enforce_one_click_combo_height(combo);
            if (!m_updating_selectors) {
                if (m_mode == OneClickMixMode::Smart)
                    m_smart_selection_customized = true;
                recompute_match();
            }
        });
        row->Add(combo, 1, wxEXPAND);
        cell->SetSizer(row);
        m_filament_labels[i] = label;
        m_filament_combos[i] = combo;
        grid->Add(cell, 1, wxEXPAND);
    }
    sizer->Add(grid, 0, wxEXPAND);
    m_filament_source_status = new wxStaticText(parent, wxID_ANY, _L("Translucent filament data is unavailable."));
    m_filament_source_status->SetFont(Label::Body_12);
    m_filament_source_status->SetForegroundColour(StateColor::darkModeColorFor(kMutedText));
    sizer->Add(m_filament_source_status, 0, wxTOP, FromDIP(6));
    m_filament_source_status->Hide();
    return sizer;
}

wxBoxSizer* OneClickMixDialog::create_target_section(wxWindow* parent)
{
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    auto* heading = new wxBoxSizer(wxHORIZONTAL);
    heading->Add(section_title(parent, _L("Target Colors")), 1, wxALIGN_CENTER_VERTICAL);
    m_target_count = new wxStaticText(parent, wxID_ANY, "0");
    m_target_count->SetFont(Label::Body_12);
    m_target_count->SetForegroundColour(StateColor::darkModeColorFor(kMutedText));
    heading->Add(m_target_count, 0, wxALIGN_CENTER_VERTICAL);
    sizer->Add(heading, 0, wxEXPAND | wxBOTTOM, FromDIP(3));

    auto* note = new wxStaticText(parent, wxID_ANY, _L("Original to preview color"));
    note->SetFont(Label::Body_12);
    note->SetForegroundColour(StateColor::darkModeColorFor(kMutedText));
    sizer->Add(note, 0, wxBOTTOM, FromDIP(4));

    m_target_panel = new TargetColorPanel(parent);
    sizer->Add(DialogStyle::ScrollArea(*m_target_panel), 0, wxEXPAND);
    return sizer;
}

wxBoxSizer* OneClickMixDialog::create_button_bar(wxWindow* parent)
{
    auto* sizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->AddStretchSpacer();
    auto* cancel = new Button(parent, _L("Cancel"), wxEmptyString, 0, 0, wxID_CANCEL);
    DialogStyle::StyleAction(*cancel);
    cancel->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
    sizer->Add(cancel, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));

    auto* ok = new Button(parent, _L("OK"), wxEmptyString, 0, 0, wxID_OK);
    DialogStyle::StyleAction(*ok, true);
    m_confirm_button = ok;
    ok->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (m_filament_source == FilamentSource::Translucent && resolve_translucent_filament_preset_name().empty()) {
            MessageDialog warning(this,
                _L("No compatible Hyper PLA-Translucent preset is available for the current printer."),
                _L("Warning"), wxOK | wxICON_WARNING);
            warning.ShowModal();
            return;
        }
        if (!selected_filaments_match_current()) {
            const wxString message = _L("Overwrite existing filaments?") + "\n" +
                _L("The official full-spectrum filament set is not configured. The existing filaments in the filament bar will be overwritten.");
            MessageDialog confirm(this, message, _L("Warning"), wxICON_WARNING | wxOK | wxCANCEL);
            if (confirm.ShowModal() != wxID_OK)
                return;
        }
        if (const char* mode = mix_usage_mode(m_mode))
            wxGetApp().track_usage_event("model_color_mix_confirm",
                {{"type", m_filament_source == FilamentSource::Translucent ? "translucent" : "original"},
                 {"mode", mode}});
        EndModal(wxID_OK);
    });
    sizer->Add(ok, 0, wxALIGN_CENTER_VERTICAL);
    return sizer;
}

void OneClickMixDialog::select_filament_source(FilamentSource source)
{
    if (m_filament_source == source)
        return;

    m_filament_source = source;
    m_mode = m_source_modes[static_cast<size_t>(source)];
    update_filament_source_tabs();
    rebuild_mode_previews();
}

bool OneClickMixDialog::is_matching_mode_available(OneClickMixMode mode) const
{
    if (mode == OneClickMixMode::DoubleWallCMYW)
        return m_filament_source == FilamentSource::Translucent;
    return m_filament_source == FilamentSource::Original ||
           mode == OneClickMixMode::Smart || mode == OneClickMixMode::CMYW;
}

void OneClickMixDialog::select_mode(OneClickMixMode mode)
{
    if (!is_matching_mode_available(mode))
        return;

    m_mode = mode;
    m_source_modes[static_cast<size_t>(m_filament_source)] = mode;
    m_smart_selection_customized = false;
    update_mode_buttons();
    rebuild_filament_selectors();
    recompute_match();
}

void OneClickMixDialog::select_plate(int index)
{
    if (!m_plate_choice || m_plate_names.empty())
        return;
    const int count = static_cast<int>(m_plate_names.size());
    if (index < 0 || index >= count)
        return;
    m_plate_choice->SetSelection(index);
    enforce_one_click_combo_height(m_plate_choice);
    rebuild_mode_previews();
}

void OneClickMixDialog::rebuild_mode_previews()
{
    const OneClickMixMode selected_mode = m_mode;

    // A plate change starts a fresh match. Rebuild the inactive-mode thumbnails
    // first, then restore the active mode with its default filament configuration.
    for (wxImage& image : m_mode_preview_images)
        image = wxImage();

    const std::array<OneClickMixMode, 6> modes{{
        OneClickMixMode::CMYW, OneClickMixMode::CMYK, OneClickMixMode::RYBK,
        OneClickMixMode::RYBW, OneClickMixMode::Smart, OneClickMixMode::DoubleWallCMYW}};
    for (OneClickMixMode mode : modes) {
        if (mode == selected_mode || !is_matching_mode_available(mode))
            continue;
        m_mode = mode;
        m_smart_selection_customized = false;
        update_mode_buttons();
        rebuild_filament_selectors();
        recompute_match();
    }

    m_mode = selected_mode;
    m_smart_selection_customized = false;
    update_mode_buttons();
    rebuild_filament_selectors();
    recompute_match();
}

void OneClickMixDialog::rebuild_filament_selectors()
{
    m_updating_selectors = true;
    const auto labels = base_labels_for_mode();
    const auto base_colors = base_colors_for_mode();
    const bool translucent = m_filament_source == FilamentSource::Translucent;
    const auto physical_defaults = nearest_filament_indices(base_colors);

    m_catalog_library_id.clear();
    m_catalog_option_ids.clear();
    std::vector<const OneClickMixCatalog::CatalogMaterialMeta*> catalog_options;
    if (m_catalog) {
        m_catalog_library_id = translucent ? kHyperPlaTranslucentLibraryId : m_catalog->default_library_id();
        if (const auto* materials = m_catalog->library_materials(m_catalog_library_id)) {
            catalog_options.reserve(materials->size());
            for (const OneClickMixCatalog::CatalogMaterialMeta& material : *materials)
                catalog_options.push_back(&material);

            unsigned int preferred_standard = 0;
            if (m_mode == OneClickMixMode::CMYW || m_mode == OneClickMixMode::DoubleWallCMYW)
                preferred_standard = CR_CATALOG_STANDARD_CMYW;
            else if (m_mode == OneClickMixMode::RYBW)
                preferred_standard = CR_CATALOG_STANDARD_RYBW;
            else if (m_mode == OneClickMixMode::CMYK)
                preferred_standard = CR_CATALOG_STANDARD_CMYK;
            else if (m_mode == OneClickMixMode::RYBK)
                preferred_standard = CR_CATALOG_STANDARD_RYBK;
            if (preferred_standard != 0) {
                std::stable_sort(catalog_options.begin(), catalog_options.end(),
                    [preferred_standard](const auto* lhs, const auto* rhs) {
                        return (lhs->standard_modes & preferred_standard) != 0 &&
                               (rhs->standard_modes & preferred_standard) == 0;
                    });
            }
            for (const OneClickMixCatalog::CatalogMaterialMeta* material : catalog_options)
                m_catalog_option_ids.push_back(material->id);
        }
    }
    const bool use_catalog_materials = !catalog_options.empty();
    std::array<int, 4> catalog_defaults{{wxNOT_FOUND, wxNOT_FOUND, wxNOT_FOUND, wxNOT_FOUND}};
    if (use_catalog_materials) {
        std::array<wxString, 4> desired_colors;
        switch (m_mode) {
        case OneClickMixMode::CMYK: desired_colors = {{"Cyan", "Magenta", "Yellow", "Black"}}; break;
        case OneClickMixMode::RYBK: desired_colors = {{"Red", "Yellow", "Cyan", "Black"}}; break;
        case OneClickMixMode::RYBW: desired_colors = {{"Red", "Yellow", "Cyan", "White"}}; break;
        case OneClickMixMode::DoubleWallCMYW:
        case OneClickMixMode::CMYW:
        case OneClickMixMode::Smart: desired_colors = {{"Cyan", "Magenta", "Yellow", "White"}}; break;
        }

        const auto color_matches = [](const std::string& color_name, const wxString& desired) {
            wxString actual = wxString::FromUTF8(color_name);
            actual.Trim(true).Trim(false);
            if (actual.CmpNoCase(desired) == 0)
                return true;
            return desired.CmpNoCase("Black") == 0 &&
                   (actual.CmpNoCase("Key") == 0 || actual.CmpNoCase("Key/Black") == 0);
        };
        const unsigned int preferred_standard =
            (m_mode == OneClickMixMode::CMYW || m_mode == OneClickMixMode::DoubleWallCMYW ||
             m_mode == OneClickMixMode::Smart)
                ? CR_CATALOG_STANDARD_CMYW
                : (m_mode == OneClickMixMode::RYBW ? CR_CATALOG_STANDARD_RYBW : 0);
        for (size_t slot = 0; slot < desired_colors.size(); ++slot) {
            for (int pass = 0; pass < 2 && catalog_defaults[slot] == wxNOT_FOUND; ++pass) {
                for (size_t i = 0; i < catalog_options.size(); ++i) {
                    const bool belongs_to_preferred = preferred_standard != 0 &&
                        (catalog_options[i]->standard_modes & preferred_standard) != 0;
                    if ((pass == 0 && preferred_standard != 0 && !belongs_to_preferred) ||
                        (pass == 1 && belongs_to_preferred))
                        continue;
                    if (color_matches(catalog_options[i]->color_name, desired_colors[slot])) {
                        catalog_defaults[slot] = int(i);
                        break;
                    }
                }
            }
        }
    }

    for (size_t slot = 0; slot < m_filament_combos.size(); ++slot) {
        m_filament_labels[slot]->SetLabel(labels[slot]);
        wxWindow* label_box = m_filament_labels[slot]->GetParent();
        label_box->SetBackgroundColour(base_colors[slot]);
        m_filament_labels[slot]->SetBackgroundColour(base_colors[slot]);
        const int luminance = (299 * base_colors[slot].Red() + 587 * base_colors[slot].Green() +
                               114 * base_colors[slot].Blue()) / 1000;
        m_filament_labels[slot]->SetForegroundColour(luminance < 140 ? *wxWHITE : wxColour("#252525"));
        label_box->Layout();
        label_box->Refresh();
        m_filament_labels[slot]->Refresh();
        auto* combo = m_filament_combos[slot];
        combo->Freeze();
        combo->Clear();
        combo->SetValue(wxEmptyString);
        combo->Enable(!translucent || use_catalog_materials);
        if (use_catalog_materials) {
            for (size_t i = 0; i < catalog_options.size(); ++i) {
                const OneClickMixCatalog::CatalogMaterialMeta& material = *catalog_options[i];
                wxString text = wxString::Format("%02u  %s", unsigned(i + 1),
                                                 wxString::FromUTF8(material.material));
                if (!material.color_name.empty()) {
                    text += " - ";
                    text += wxString::FromUTF8(material.color_name);
                }
                if (!material.official_hex.empty()) {
                    text += " (";
                    text += wxString::FromUTF8(material.official_hex);
                    text += ")";
                }
                combo->Append(text, swatch_bitmap(combo, safe_colour(material.official_hex)));
            }
            combo->SetSelection(catalog_defaults[slot]);
        } else if (!translucent) {
            for (size_t i = 0; i < m_physical_colors.size(); ++i) {
                wxString name = i < m_filament_names.size() && !m_filament_names[i].empty()
                    ? wxString::FromUTF8(m_filament_names[i])
                    : wxString::Format(_L("Filament %u"), unsigned(i + 1));
                wxString type = i < m_filament_types.size() && !m_filament_types[i].empty()
                    ? wxString::FromUTF8(m_filament_types[i]) : wxString();
                wxString text = wxString::Format("%02u  %s%s%s%s", unsigned(i + 1), name,
                                                 type.empty() ? "" : " (", type,
                                                 type.empty() ? "" : ")");
                combo->Append(text, swatch_bitmap(combo, m_physical_colors[i]));
            }
            if (physical_defaults[slot] >= 0)
                combo->SetSelection(physical_defaults[slot]);
        }
        combo->Thaw();
        enforce_one_click_combo_height(combo);
    }
    m_filament_source_status->Show(translucent && !use_catalog_materials);
    refresh_filament_label_colors();
    m_updating_selectors = false;
}

void OneClickMixDialog::recompute_match()
{
    m_recipes.clear();
    size_t expected_target_count = 0;
    const auto update_confirmation = [this, &expected_target_count] {
        const bool translucent = m_filament_source == FilamentSource::Translucent;
        const bool has_palette = !translucent ||
            (!m_catalog_option_ids.empty() && std::all_of(m_filament_combos.begin(), m_filament_combos.end(),
                [](const ComboBox* combo) { return combo->GetSelection() != wxNOT_FOUND; }));
        const bool has_recipes = m_mode != OneClickMixMode::DoubleWallCMYW ||
            (expected_target_count > 0 && m_recipes.size() == expected_target_count);
        m_confirm_button->Enable(!m_physical_colors.empty() && has_palette && has_recipes);
    };

    const int plate_index = m_plate_choice ? m_plate_choice->GetSelection() : -1;
    if (plate_index < 0 || plate_index >= int(m_plate_previews.size())) {
        refresh_filament_label_colors();
        refresh_preview();
        refresh_target_colors();
        enforce_one_click_combo_heights(m_plate_choice, m_filament_combos);
        capture_mode_preview_if_needed();
        update_confirmation();
        return;
    }
    const std::vector<CRMatchTarget> targets = build_match_targets(m_plate_previews[plate_index]);
    expected_target_count = targets.size();
    ONE_CLICK_MIX_LOG << "[OneClickMix][Request] ui_mode=" << mode_name(m_mode)
                               << " plate_index=" << plate_index
                               << " target_count=" << targets.size();
    for (size_t target_index = 0; target_index < targets.size(); ++target_index) {
        const CRMatchTarget& target = targets[target_index];
        ONE_CLICK_MIX_LOG << "[OneClickMix][Request] target[" << target_index << "]"
                                   << " id=" << target.id
                                   << " rgb=(" << unsigned(target.rgb.r) << ","
                                   << unsigned(target.rgb.g) << "," << unsigned(target.rgb.b) << ")"
                                   << " area_weight=" << target.weight;
    }
    MatchRun best;

    if (m_mode == OneClickMixMode::Smart && !m_smart_selection_customized) {
        if (m_catalog && !m_catalog_library_id.empty() && !m_catalog_option_ids.empty())
            best = m_catalog->match({}, targets, CR_MATCH_MODE_SMART, 0,
                                    &m_catalog_library_id, &m_catalog_option_ids);
        if (best.valid) {
            m_updating_selectors = true;
            std::set<int> used_selections;
            for (unsigned int i = 0; i < best.selected_count; ++i)
                if (best.selector_indices[i] >= 0)
                    used_selections.insert(best.selector_indices[i]);
            int fallback_selection = 0;
            for (size_t i = 0; i < m_filament_combos.size(); ++i) {
                int selection = i < best.selected_count ? best.selector_indices[i] : wxNOT_FOUND;
                while (selection == wxNOT_FOUND && fallback_selection < int(m_catalog_option_ids.size())) {
                    if (used_selections.insert(fallback_selection).second)
                        selection = fallback_selection;
                    ++fallback_selection;
                }
                m_filament_combos[i]->SetSelection(selection);
            }
            m_updating_selectors = false;
            refresh_filament_label_colors();
        }
    } else {
        std::vector<uint64_t> catalog_ids;
        std::set<uint64_t> unique;
        bool valid_selection = !m_catalog_library_id.empty() && !m_catalog_option_ids.empty();
        for (size_t slot = 0; slot < m_filament_combos.size(); ++slot) {
            ComboBox* combo = m_filament_combos[slot];
            const int selection = combo ? combo->GetSelection() : wxNOT_FOUND;
            if (selection < 0 || size_t(selection) >= m_catalog_option_ids.size()) {
                valid_selection = false;
                break;
            }
            const uint64_t material_id = m_catalog_option_ids[size_t(selection)];
            if (!unique.insert(material_id).second) {
                ONE_CLICK_MIX_LOG << "[OneClickMix][Request] reuse configured material"
                                           << " configuration_slot=" << slot + 1
                                           << " material_id=" << material_id;
            }
            catalog_ids.push_back(material_id);
            ONE_CLICK_MIX_LOG << "[OneClickMix][Request] configured_material[" << slot << "]"
                                       << " library_id=" << m_catalog_library_id
                                       << " material_id=" << material_id;
        }
        if (valid_selection && m_catalog && catalog_ids.size() == m_filament_combos.size()) {
            if (m_mode == OneClickMixMode::DoubleWallCMYW) {
                const auto match_inner = [&](const std::vector<CRMatchTarget>& inner_targets) {
                    const MatchRun run = m_catalog->match({}, inner_targets, CR_MATCH_MODE_FIXED, 0,
                                                          &m_catalog_library_id, &catalog_ids);
                    std::vector<OneClickMixRecipe> recipes;
                    if (!run.valid)
                        return recipes;
                    for (const CRMatchColorResult& color : run.colors) {
                        OneClickMixRecipe recipe;
                        recipe.source_color = unpacked_rgb(color.target_id);
                        recipe.predicted_color = {{color.predicted_rgb.r, color.predicted_rgb.g, color.predicted_rgb.b}};
                        recipe.delta_e2000 = color.delta_e2000;
                        for (unsigned int i = 0; i < color.component_count; ++i) {
                            recipe.components.push_back(static_cast<unsigned int>(color.components[i].material_id));
                            recipe.ratios.push_back(color.components[i].weight);
                        }
                        recipes.push_back(std::move(recipe));
                    }
                    return recipes;
                };
                const auto selected_colors = selected_filament_colors();
                auto spectral_colors = selected_colors;
                std::array<std::optional<ReflectanceSpectrum>, 4> pure_spectra;
                for (size_t i = 0; i < spectral_colors.size(); ++i) {
                    const std::string hex = selected_colors[i].GetAsString(wxC2S_HTML_SYNTAX).ToStdString();
                    spectral_colors[i] = safe_colour(BaseColorSpectra::spectral_color_hex(hex, m_catalog_library_id));
                    ReflectanceSpectrum spectrum;
                    if (BaseColorSpectra::lookup_spectrum_by_color(hex, spectrum, m_catalog_library_id))
                        pure_spectra[i] = std::move(spectrum);
                }
                m_recipes = match_one_click_double_wall(targets, selected_colors,
                    double_wall_outer_thickness(), match_inner, &spectral_colors, &pure_spectra);
            } else {
                best = m_catalog->match({}, targets, CR_MATCH_MODE_FIXED, 0,
                                        &m_catalog_library_id, &catalog_ids);
            }
        } else if (!valid_selection) {
            ONE_CLICK_MIX_LOG << "[OneClickMix][CatalogMatch] invalid catalog material configuration"
                                       << " library_id=" << m_catalog_library_id
                                       << " selected_count=" << catalog_ids.size();
        }
    }

    if (best.valid) {
        ONE_CLICK_MIX_LOG << "[OneClickMix][Final] ui_mode=" << mode_name(m_mode)
                                   << " selected_count=" << best.selected_count
                                   << " color_count=" << best.colors.size()
                                   << " mean_delta_e2000=" << best.mean_delta_e2000
                                   << " max_delta_e2000=" << best.max_delta_e2000;
        for (unsigned int selected_index = 0; selected_index < best.selected_count; ++selected_index) {
            const uint64_t configuration_slot = best.selected[selected_index];
            ONE_CLICK_MIX_LOG << "[OneClickMix][Final] selected[" << selected_index
                                       << "] configuration_slot=" << configuration_slot;
        }
        for (size_t color_index = 0; color_index < best.colors.size(); ++color_index) {
            const CRMatchColorResult& color = best.colors[color_index];
            const std::array<std::size_t, 3> target_rgb = unpacked_rgb(color.target_id);
            ONE_CLICK_MIX_LOG << "[OneClickMix][Final] color[" << color_index << "]"
                                       << " target_rgb=(" << target_rgb[0] << "," << target_rgb[1]
                                       << "," << target_rgb[2] << ")"
                                       << " target_hex=" << rgb_hex(target_rgb[0], target_rgb[1], target_rgb[2])
                                       << " returned_rgb=(" << unsigned(color.predicted_rgb.r) << ","
                                       << unsigned(color.predicted_rgb.g) << ","
                                       << unsigned(color.predicted_rgb.b) << ")"
                                       << " returned_hex=" << rgb_hex(color.predicted_rgb.r, color.predicted_rgb.g,
                                                                        color.predicted_rgb.b)
                                       << " delta_e2000=" << color.delta_e2000
                                       << " component_count=" << color.component_count;
            for (unsigned int component = 0; component < color.component_count; ++component) {
                ONE_CLICK_MIX_LOG << "[OneClickMix][Final] color[" << color_index
                                           << "].component[" << component << "] configuration_slot="
                                           << color.components[component].material_id
                                           << " weight=" << color.components[component].weight;
            }
        }
        m_recipes.reserve(best.colors.size());
        for (const CRMatchColorResult& color : best.colors) {
            OneClickMixRecipe recipe;
            recipe.source_color = unpacked_rgb(color.target_id);
            recipe.predicted_color = {{color.predicted_rgb.r, color.predicted_rgb.g, color.predicted_rgb.b}};
            recipe.delta_e2000 = color.delta_e2000;
            for (unsigned int i = 0; i < color.component_count; ++i) {
                recipe.components.push_back(static_cast<unsigned int>(color.components[i].material_id));
                recipe.ratios.push_back(color.components[i].weight);
            }
            m_recipes.push_back(std::move(recipe));
        }
    }
    // Preserve the prediction used by the library to score each mixed recipe.
    // Only pure swatches are replaced by the selected physical product colors.
    const auto selected_colors = selected_filament_colors();
    const auto pure_color = [&](unsigned int id, std::array<std::size_t, 3>& rgb) {
        if (id >= 1 && id <= selected_colors.size()) {
            const wxColour& color = selected_colors[id - 1];
            rgb = {{color.Red(), color.Green(), color.Blue()}};
        }
    };
    for (auto& recipe : m_recipes) {
        if (recipe.double_wall) {
            if (recipe.components.size() == 1) pure_color(recipe.components.front(), recipe.outer_color);
            if (recipe.inner_components.size() == 1) pure_color(recipe.inner_components.front(), recipe.inner_color);
        } else if (recipe.components.size() == 1) {
            pure_color(recipe.components.front(), recipe.predicted_color);
        }
    }
    refresh_filament_label_colors();
    refresh_preview();
    refresh_target_colors();
    enforce_one_click_combo_heights(m_plate_choice, m_filament_combos);
    capture_mode_preview_if_needed();
    update_confirmation();
}

void OneClickMixDialog::capture_mode_preview_if_needed()
{
    const size_t index = mode_index(m_mode);
    // Fixed-mode thumbnails represent their default palettes and stay cached.
    // Smart follows the automatic recommendation, but once the user customizes
    // a selector its first recommended thumbnail must remain unchanged.
    if (index >= m_mode_preview_images.size() ||
        (m_mode_preview_images[index].IsOk() &&
         (m_mode != OneClickMixMode::Smart || m_smart_selection_customized)))
        return;

    const int plate_index = m_plate_choice ? m_plate_choice->GetSelection() : -1;
    const OneClickMixPlatePreview empty;
    const OneClickMixPlatePreview& plate = plate_index >= 0 && plate_index < int(m_plate_previews.size())
        ? m_plate_previews[size_t(plate_index)] : empty;
    const auto colors = mixed_preview_colors(plate.face_colors, m_recipes);
    m_mode_preview_images[index] = render_mode_thumbnail(plate, colors, selected_filament_colors(), 96);
    refresh_mode_preview_bitmaps();
}

void OneClickMixDialog::refresh_mode_preview_bitmaps()
{
    const int side = FromDIP(48);
    for (size_t index = 0; index < m_mode_buttons.size(); ++index) {
        if (m_mode_buttons[index] == nullptr || !m_mode_preview_images[index].IsOk())
            continue;
        wxImage image = m_mode_preview_images[index].Copy();
        if (image.GetWidth() != side || image.GetHeight() != side)
            image.Rescale(side, side, wxIMAGE_QUALITY_HIGH);
        m_mode_buttons[index]->SetBitmap(wxBitmap(image));
    }
}

void OneClickMixDialog::refresh_filament_label_colors()
{
    const std::array<wxColour, 4> colors = selected_filament_colors();
    for (size_t slot = 0; slot < m_filament_labels.size(); ++slot) {
        wxStaticText* label = m_filament_labels[slot];
        if (label == nullptr)
            continue;
        wxWindow* label_box = label->GetParent();
        label_box->SetBackgroundColour(colors[slot]);
        label->SetBackgroundColour(colors[slot]);
        const int luminance = (299 * colors[slot].Red() + 587 * colors[slot].Green() +
                               114 * colors[slot].Blue()) / 1000;
        label->SetForegroundColour(luminance < 140 ? *wxWHITE : wxColour("#252525"));
        label_box->Layout();
        label_box->Refresh();
        label->Refresh();
    }
}

std::array<wxColour, 4> OneClickMixDialog::selected_filament_colors() const
{
    std::array<wxColour, 4> colors = base_colors_for_mode();
    for (size_t slot = 0; slot < m_filament_combos.size(); ++slot) {
        const int selection = m_filament_combos[slot] != nullptr
            ? m_filament_combos[slot]->GetSelection() : wxNOT_FOUND;
        if (selection < 0)
            continue;

        if (!m_catalog_option_ids.empty() && size_t(selection) < m_catalog_option_ids.size() && m_catalog) {
            const OneClickMixCatalog::CatalogMaterialMeta* material =
                m_catalog->material_meta(m_catalog_library_id, m_catalog_option_ids[size_t(selection)]);
            if (material != nullptr)
                colors[slot] = material->official_hex.empty()
                    ? wxColour(material->rgb.r, material->rgb.g, material->rgb.b)
                    : safe_colour(material->official_hex);
        } else if (m_catalog_option_ids.empty() && size_t(selection) < m_physical_colors.size()) {
            colors[slot] = m_physical_colors[size_t(selection)];
        }
    }
    return colors;
}

void OneClickMixDialog::refresh_preview()
{
    const int plate_index = m_plate_choice ? m_plate_choice->GetSelection() : -1;
    const OneClickMixPlatePreview empty;
    const OneClickMixPlatePreview& plate = plate_index >= 0 && plate_index < int(m_plate_previews.size())
        ? m_plate_previews[plate_index] : empty;

    if (m_original_preview) {
        m_original_preview->set_mesh_data(plate.vertices, plate.indices);
        m_original_preview->set_original_face_colors(plate.face_colors);
        m_original_preview->set_render_mode(TexturePreviewCanvas::RenderMode::Original);
    }
    if (m_mixed_preview) {
        m_mixed_preview->set_mesh_data(plate.vertices, plate.indices);
        m_mixed_preview->set_original_face_colors(mixed_preview_colors(plate.face_colors, m_recipes));
        m_mixed_preview->set_render_mode(TexturePreviewCanvas::RenderMode::Original);
    }
}

void OneClickMixDialog::refresh_target_colors()
{
    std::map<uint64_t, std::array<std::size_t, 3>> predictions;
    for (const OneClickMixRecipe& recipe : m_recipes)
        predictions[packed_rgb(recipe.source_color)] = recipe.predicted_color;

    std::vector<std::pair<wxColour, wxColour>> mapping;
    mapping.reserve(m_recipes.size());
    std::set<uint64_t> displayed_sources;
    std::set<uint64_t> all_sources;
    auto append_mapping = [&mapping, &displayed_sources](const std::array<std::size_t, 3>& source,
                                                          const std::array<std::size_t, 3>& predicted) {
        const uint64_t source_id = packed_rgb(source);
        if (!displayed_sources.insert(source_id).second)
            return;
        mapping.emplace_back(wxColour(static_cast<unsigned char>(source[0]),
                                      static_cast<unsigned char>(source[1]),
                                      static_cast<unsigned char>(source[2])),
                             wxColour(static_cast<unsigned char>(predicted[0]),
                                      static_cast<unsigned char>(predicted[1]),
                                      static_cast<unsigned char>(predicted[2])));
    };

    // Put successful library conversions first, followed by any unmatched
    // model colors. The panel scrolls when the complete list exceeds two rows.
    for (const OneClickMixRecipe& recipe : m_recipes) {
        all_sources.insert(packed_rgb(recipe.source_color));
        append_mapping(recipe.source_color, recipe.predicted_color);
    }

    // The panel must still show model colors while the catalog is unavailable
    // or a material cannot be matched. In that case the mixed preview keeps the
    // original color, so display it as an unchanged source-to-preview mapping.
    const int plate_index = m_plate_choice ? m_plate_choice->GetSelection() : -1;
    if (plate_index >= 0 && plate_index < int(m_plate_previews.size())) {
        for (const std::array<std::size_t, 3>& source : m_plate_previews[plate_index].face_colors) {
            const uint64_t source_id = packed_rgb(source);
            all_sources.insert(source_id);
            const auto prediction = predictions.find(source_id);
            append_mapping(source, prediction != predictions.end() ? prediction->second : source);
        }
    }

    if (auto* panel = dynamic_cast<TargetColorPanel*>(m_target_panel))
        panel->set_colors(std::move(mapping));
    if (m_target_count)
        m_target_count->SetLabel(wxString::Format("%u", unsigned(all_sources.size())));
}

void OneClickMixDialog::update_filament_source_tabs()
{
    // Keep the current source identifiable without latching the hover colour.
    wxFont font = Label::Body_14;
    font.SetUnderlined(true);
    for (size_t i = 0; i < m_filament_source_tabs.size(); ++i) {
        const bool selected = i == static_cast<size_t>(m_filament_source);
        font.SetWeight(selected ? wxFONTWEIGHT_BOLD : wxFONTWEIGHT_NORMAL);
        m_filament_source_tabs[i]->SetFont(font);
    }
    for (size_t i = 0; i < m_mode_buttons.size(); ++i)
        m_mode_buttons[i]->Show(is_matching_mode_available(static_cast<OneClickMixMode>(i)));
    m_filament_source_tabs.front()->GetParent()->Layout();
}

void OneClickMixDialog::update_mode_buttons()
{
    const bool dark = wxGetApp().dark_mode();
    const wxColour selected_background = dark ? wxColour("#203B34") : wxColour("#D5F0E2");
    const wxColour normal_background = DialogStyle::Sidebar();
    const wxColour normal_border = DialogStyle::Divider();
    const wxColour normal_text = DialogStyle::Text();
    for (size_t i = 0; i < m_mode_buttons.size(); ++i) {
        if (!m_mode_buttons[i])
            continue;
        const bool selected = i == mode_index(m_mode);
        m_mode_buttons[i]->SetBackgroundColor(selected ? selected_background : normal_background);
        m_mode_buttons[i]->SetBorderColor(selected ? kBrand : normal_border);
        m_mode_buttons[i]->SetTextColor(StateColor(selected ? kBrand : normal_text));
        m_mode_buttons[i]->SetFontBold(selected);
        m_mode_buttons[i]->Refresh();
    }
}

std::array<wxColour, 4> OneClickMixDialog::base_colors_for_mode() const
{
    switch (m_mode) {
    case OneClickMixMode::CMYK:
        return {{wxColour("#20BBD0"), wxColour("#E94E8B"), wxColour("#F2D21B"), wxColour("#252525")}};
    case OneClickMixMode::RYBK:
        return {{wxColour("#E54848"), wxColour("#F2D21B"), wxColour("#3478BC"), wxColour("#252525")}};
    case OneClickMixMode::RYBW:
        return {{wxColour("#E54848"), wxColour("#F2D21B"), wxColour("#3478BC"), wxColour("#F4F2EA")}};
    case OneClickMixMode::DoubleWallCMYW:
    case OneClickMixMode::CMYW:
    case OneClickMixMode::Smart:
    default:
        return {{wxColour("#20BBD0"), wxColour("#E94E8B"), wxColour("#F2D21B"), wxColour("#F4F2EA")}};
    }
}

std::array<wxString, 4> OneClickMixDialog::base_labels_for_mode() const
{
    switch (m_mode) {
    case OneClickMixMode::Smart: return {{"1", "2", "3", "4"}};
    case OneClickMixMode::CMYK: return {{"C", "M", "Y", "K"}};
    case OneClickMixMode::RYBK: return {{"R", "Y", "B", "K"}};
    case OneClickMixMode::RYBW: return {{"R", "Y", "B", "W"}};
    case OneClickMixMode::DoubleWallCMYW:
    case OneClickMixMode::CMYW:
    default:                    return {{"C", "M", "Y", "W"}};
    }
}

std::array<int, 4> OneClickMixDialog::nearest_filament_indices(const std::array<wxColour, 4>& bases) const
{
    std::array<int, 4> result{{-1, -1, -1, -1}};
    for (size_t b = 0; b < bases.size(); ++b) {
        double best_distance = std::numeric_limits<double>::max();
        for (size_t i = 0; i < m_physical_colors.size(); ++i) {
            const double dr = double(bases[b].Red()) - double(m_physical_colors[i].Red());
            const double dg = double(bases[b].Green()) - double(m_physical_colors[i].Green());
            const double db = double(bases[b].Blue()) - double(m_physical_colors[i].Blue());
            const double distance = dr * dr + dg * dg + db * db;
            if (distance < best_distance) {
                best_distance = distance;
                result[b] = static_cast<int>(i);
            }
        }
    }
    return result;
}

#undef ONE_CLICK_MIX_LOG

} // namespace GUI
} // namespace Slic3r
