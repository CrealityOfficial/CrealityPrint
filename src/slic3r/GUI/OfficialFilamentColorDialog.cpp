#include "OfficialMaterialColorCache.hpp"
#include "OfficialFilamentColorDialog.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/DialogRaster.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/PopupListStyle.hpp"
#include "Widgets/ScrolledWindow.hpp"
#include "Widgets/StyledDialog.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/Utils/ColorSpaceConvert.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>
#include <wx/colordlg.h>
#include <wx/dcbuffer.h>
#include <wx/display.h>
#include <wx/image.h>
#include <wx/panel.h>
#include <wx/sizer.h>
#include <wx/statbmp.h>
#include <wx/stattext.h>
#include <wx/utils.h>

#include <algorithm>
#include <cmath>
#include <sstream>

namespace Slic3r { namespace GUI {

namespace FilamentColorAppearance {

wxColour parse(const std::string& value)
{
    unsigned long rgba = 0;
    if (value.size() == 9 && value.front() == '#' && wxString::FromUTF8(value.substr(1).c_str()).ToULong(&rgba, 16))
        return wxColour((rgba >> 24) & 255, (rgba >> 16) & 255, (rgba >> 8) & 255, rgba & 255);
    return wxColour(value);
}

wxString format_hex(const wxColour& color)
{
    wxString hex = wxString::Format("#%02X%02X%02X", color.Red(), color.Green(), color.Blue());
    if (color.Alpha() < 255)
        hex += wxString::Format("%02X", color.Alpha());
    return hex;
}

bool equal(const wxColour& a, const wxColour& b)
{
    return a.IsOk() && b.IsOk() && a.Red() == b.Red() && a.Green() == b.Green() &&
        a.Blue() == b.Blue() && a.Alpha() == b.Alpha();
}

bool is_gradient(const nlohmann::json& item)
{
    const auto it = item.find("mixSpecialAttr");
    return it != item.end() && it->is_string() && it->get<std::string>() == "Gradient";
}

Appearance resolve(size_t slot, const wxColour& base)
{
    Appearance fallback{{base.IsOk() ? base : *wxBLACK}, false};
    if (!base.IsOk()) return fallback;
    const auto* bundle = wxGetApp().preset_bundle;
    if (!bundle || slot >= bundle->filament_presets.size()) return fallback;
    if (const auto* multi = bundle->project_config.option<ConfigOptionStrings>("filament_multi_colour");
        multi && slot < multi->values.size() && !multi->values[slot].empty()) {
        Appearance stored;
        std::istringstream tokens(multi->values[slot]);
        for (std::string token; tokens >> token;) {
            const auto color = parse(token);
            if (color.IsOk()) stored.colors.push_back(color);
        }
        if (!stored.colors.empty() && equal(stored.colors.front(), base)) {
            if (const auto* type = bundle->project_config.option<ConfigOptionStrings>("filament_colour_type");
                type && slot < type->values.size())
                stored.gradient = type->values[slot] == "0";
            return stored;
        }
    }
    return fallback;
}

wxColour pixel(const Appearance& appearance, int x, int y, int width, int tile)
{
    wxColour color = appearance.colors.front();
    if (appearance.colors.size() > 1) {
        if (appearance.gradient) {
            const int segments = static_cast<int>(appearance.colors.size()) - 1;
            const double position = width > 1 ? double(x) * segments / (width - 1) : 0;
            const int index = std::min(static_cast<int>(position), segments - 1);
            const auto& a = appearance.colors[index];
            const auto& b = appearance.colors[index + 1];
            const auto mix = [position, index](int a, int b) { return static_cast<unsigned char>(a + (b - a) * (position - index) + 0.5); };
            color = wxColour(mix(a.Red(), b.Red()), mix(a.Green(), b.Green()), mix(a.Blue(), b.Blue()), mix(a.Alpha(), b.Alpha()));
        } else {
            color = appearance.colors[std::min(size_t(x) * appearance.colors.size() / std::max(1, width), appearance.colors.size() - 1)];
        }
    }
    const int background = ((x / tile + y / tile) % 2) ? 180 : 220;
    const auto blend = [background, &color](int channel) {
        return static_cast<unsigned char>((channel * color.Alpha() + background * (255 - color.Alpha()) + 127) / 255);
    };
    return wxColour(blend(color.Red()), blend(color.Green()), blend(color.Blue()));
}

wxBitmap bitmap(const Appearance& appearance, int width, int height)
{
    wxImage image(width, height);
    auto* rgb = image.GetData();
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            const auto color = pixel(appearance, x, y, width, std::max(2, height / 4));
            *rgb++ = color.Red(); *rgb++ = color.Green(); *rgb++ = color.Blue();
        }
    return wxBitmap(image);
}

wxColour foreground(const Appearance& appearance)
{
    // Sample the whole badge so every UI surface chooses the same text colour.
    // A centre sample can land on a dark stop while most of the badge is light.
    double luminance = 0.0;
    for (int y = 1; y < 15; ++y)
        for (int x = 1; x < 47; ++x) {
            const wxColour color = pixel(appearance, x, y, 48, 4);
            luminance += 0.299 * color.Red() + 0.587 * color.Green() + 0.114 * color.Blue();
        }
    return luminance / (46 * 14) >= 145.0 ? *wxBLACK : *wxWHITE;
}

} // namespace FilamentColorAppearance


namespace {

constexpr int GRID_COLUMNS = 10;
constexpr int MAX_VISIBLE_ROWS = 4;
constexpr int CELL_SIZE = 30;
constexpr int SWATCH_SIZE = 24;
constexpr int PREVIEW_SIZE = 54;

struct HsvColor { double hue; double saturation; double value; };

HsvColor to_hsv(const wxColour& color)
{
    const double r = color.Red() / 255.0;
    const double g = color.Green() / 255.0;
    const double b = color.Blue() / 255.0;
    const double maximum = std::max({r, g, b});
    const double minimum = std::min({r, g, b});
    const double delta = maximum - minimum;
    double hue = 0.0;
    if (delta > 0.00001) {
        if (maximum == r) hue = 60.0 * std::fmod((g - b) / delta, 6.0);
        else if (maximum == g) hue = 60.0 * ((b - r) / delta + 2.0);
        else hue = 60.0 * ((r - g) / delta + 4.0);
        if (hue < 0.0) hue += 360.0;
    }
    return {hue, maximum == 0.0 ? 0.0 : delta / maximum, maximum};
}

bool same_rgba(const wxColour& lhs, const wxColour& rhs)
{
    return lhs.IsOk() && rhs.IsOk() && lhs.Red() == rhs.Red() &&
           lhs.Green() == rhs.Green() && lhs.Blue() == rhs.Blue() && lhs.Alpha() == rhs.Alpha();
}

wxColour interpolate(const wxColour& from, const wxColour& to, double position)
{
    const auto channel = [position](unsigned char a, unsigned char b) {
        return static_cast<unsigned char>(a + (b - a) * position + 0.5);
    };
    return wxColour(channel(from.Red(), to.Red()), channel(from.Green(), to.Green()),
                    channel(from.Blue(), to.Blue()), channel(from.Alpha(), to.Alpha()));
}

// FromDIP returns window coordinates. Only the backing raster needs additional
// pixels on Retina, where the control layout is already expressed in points.
wxBitmap make_swatch(const wxWindow& window, const FilamentColorAppearance::Appearance& appearance, int size, int grow = 0)
{
    const double scale = window.GetContentScaleFactor();
    const int side = wxRound((window.FromDIP(size) + 2 * grow) * scale);
    const int tile = std::max(1, wxRound(window.FromDIP(5) * scale));
    const double radius = window.FromDIP(size == PREVIEW_SIZE ? 6 : 4) * scale;
    const double stroke = window.FromDIP(1) * scale;
    const wxColour rim = wxGetApp().dark_mode() ? *wxWHITE : *wxBLACK;
    wxImage image(side, side);
    image.InitAlpha();
    for (int y = 0; y < side; ++y) {
        for (int x = 0; x < side; ++x) {
            const double dx = std::min(x, side - 1 - x) + 0.5;
            const double dy = std::min(y, side - 1 - y) + 0.5;
            const double outer = rounded_rect_coverage(dx, dy, radius);
            const double inner = rounded_rect_coverage(dx, dy, radius, stroke);
            auto color = FilamentColorAppearance::pixel(appearance, x, y, side, tile);
            // A fine rim keeps near-black and white swatches visible on both themes.
            color = interpolate(color, rim, 0.16 * (1.0 - inner));
            image.SetRGB(x, y, color.Red(), color.Green(), color.Blue());
            image.SetAlpha(x, y, wxRound(255 * outer));
        }
    }
    return wxBitmap(image, 32, scale);
}

} // namespace

OfficialFilamentColorDialog::OfficialFilamentColorDialog(wxWindow* parent,
                                                         const std::string& filament_id,
                                                         const wxColour& current_color,
                                                         const wxString& filament_name,
                                                         const std::vector<wxColour>& current_colors,
                                                         bool current_is_gradient)
    : DPIDialog(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxCLIP_CHILDREN),
      m_selected_color(current_color),
      m_outside_click_timer(this)
{
    load_entries(filament_id);
    if (!current_colors.empty()) {
        for (size_t index = 0; index < m_entries.size(); ++index) {
            const auto& entry = m_entries[index];
            if (entry.gradient != current_is_gradient || entry.colors.size() != current_colors.size()) continue;
            if (std::equal(entry.colors.begin(), entry.colors.end(), current_colors.begin(), same_rgba)) {
                m_selected_index = static_cast<int>(index);
                break;
            }
        }
    } else {
        // Legacy projects only stored one colour. Match an exact solid colour;
        // never guess among multi-colour entries sharing the same first stop.
        for (size_t index = 0; index < m_entries.size(); ++index) {
            if (m_entries[index].colors.size() == 1 && same_rgba(m_entries[index].colors.front(), current_color)) {
                m_selected_index = static_cast<int>(index);
                break;
            }
        }
    }
    create_ui(filament_name);
    Bind(wxEVT_ACTIVATE, [this](wxActivateEvent& event) {
        if (!event.GetActive() && !m_child_dialog_open && IsShown() && IsModal()) {
            m_outside_click_timer.Stop();
            EndModal(wxID_CANCEL);
        }
        event.Skip();
    });
    Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
        if (m_child_dialog_open || !IsShown() || !IsModal()) return;
        const wxMouseState mouse = wxGetMouseState();
        if (!m_outside_click_armed) {
            if (!mouse.LeftIsDown()) m_outside_click_armed = true;
            return;
        }
        if (mouse.LeftIsDown() && !GetScreenRect().Contains(wxGetMousePosition())) {
            m_outside_click_timer.Stop();
            EndModal(wxID_CANCEL);
        }
    }, m_outside_click_timer.GetId());
    m_outside_click_timer.Start(20);
    fit_popup();

    // Keep the popup attached to the left edge of the clicked filament item.
    // FilamentItem lives in the process-parameter sidebar, so this also keeps
    // the popup's right edge flush with the left edge of that sidebar.
    if (parent != nullptr) {
        const wxRect anchor = parent->GetScreenRect();
        int display_index = wxDisplay::GetFromWindow(parent);
        if (display_index == wxNOT_FOUND)
            display_index = 0;
        const wxRect work_area = wxDisplay(static_cast<unsigned int>(display_index)).GetClientArea();
        const wxSize popup_size = GetSize();
        const int x = std::max(work_area.GetLeft(), anchor.GetLeft() - popup_size.GetWidth());
        const int y = std::max(work_area.GetTop(),
            std::min(anchor.GetTop(), work_area.GetBottom() - popup_size.GetHeight() + 1));
        SetPosition(wxPoint(x, y));
    } else {
        CentreOnScreen();
    }
}

void OfficialFilamentColorDialog::fit_popup()
{
    m_preview->SetMinSize(FromDIP(wxSize(PREVIEW_SIZE, PREVIEW_SIZE)));
    auto colors = GetSelectedColours();
    if (colors.empty())
        colors.push_back(*wxBLACK);
    m_preview->SetBitmap(make_swatch(*this, {std::move(colors), IsSelectedGradient()}, PREVIEW_SIZE));

    SetMinSize(wxDefaultSize);
    Fit();
    Layout();
    SetMinSize(GetSize());
#ifndef __WXMSW__
    PopupListStyle::Shape(*this, FromDIP(PopupListStyle::frame_radius));
#endif
}

void OfficialFilamentColorDialog::on_dpi_changed(const wxRect&)
{
    if (!m_preview)
        return;
    for (auto* button : m_buttons) {
        button->SetMinSize(FromDIP(wxSize(CELL_SIZE, CELL_SIZE)));
        button->Refresh(false);
    }
    fit_popup();
}

bool OfficialFilamentColorDialog::load_entries(const std::string& filament_id)
{
    try {
        nlohmann::json cache;
        {
            std::lock_guard<std::mutex> lock(OfficialMaterialColors::cache_mutex());
            boost::nowide::ifstream stream(OfficialMaterialColors::cache_path().string());
            if (stream) {
                stream >> cache;
                OfficialMaterialColors::validate_cache(cache);
            }
        }
        bool has_material = false;
        if (cache.contains("data")) {
            for (const auto& item : cache["data"])
                has_material = has_material || OfficialMaterialColors::text(item, "id") == filament_id;
        }
        if (!has_material) {
            // A same-version offline cache may predate this material series.
            // Use bundled rows for the missing series without replacing online data.
            const auto bundled = boost::filesystem::path(resources_dir()) / "profiles" /
                "Creality" / "filament" / "filaments_color.json";
            boost::nowide::ifstream stream(bundled.string());
            if (!stream) return false;
            stream >> cache;
            OfficialMaterialColors::validate_cache(cache);
        }
        // Display and selection share these resolved colors, so clicking a swatch
        // stores the revised product color while recipe search retains measured spectra.
        cache = BaseColorSpectraCache::resolve_official_colors(cache);
        const std::string language = wxGetApp().app_config ? wxGetApp().app_config->get("language") : "en";
        for (const auto& item : cache["data"]) {
            if (OfficialMaterialColors::text(item, "id") != filament_id) continue;
            ColorEntry entry;
            for (const auto& value : OfficialMaterialColors::normalize_colors(item.at("colors"))) {
                wxColour color = FilamentColorAppearance::parse(value.get<std::string>());
                if (color.IsOk()) entry.colors.push_back(color);
            }
            if (entry.colors.empty()) continue;
            const std::string name = OfficialMaterialColors::localized_color_name(item, language);
            entry.name = name.empty() ? FilamentColorAppearance::format_hex(entry.colors.front()) : wxString::FromUTF8(name);
            entry.gradient = FilamentColorAppearance::is_gradient(item);
            m_entries.push_back(std::move(entry));
        }
    } catch (const std::exception& e) {
        m_entries.clear();
        BOOST_LOG_TRIVIAL(warning) << "Official color cache read failed: " << e.what();
    }
    return !m_entries.empty();
}

void OfficialFilamentColorDialog::paint_swatch(wxWindow& button, size_t index)
{
    wxAutoBufferedPaintDC dc(&button);
    dc.SetBackground(wxBrush(DialogStyle::Surface()));
    dc.Clear();
    const wxRect cell = button.GetClientRect();
    const bool selected = static_cast<int>(index) == m_selected_index;
    const bool hovered = static_cast<int>(index) == m_hovered_index;
    if (selected || (button.HasFocus() && !hovered)) {
        DialogStyle::ActionFace ring;
        const wxColour border = selected ? wxColour("#1FCA63") : DialogStyle::Text();
        dc.DrawBitmap(ring.bitmap(cell.GetSize(), dc.GetContentScaleFactor(), FromDIP(6),
                                  FromDIP(selected ? 2 : 1), DialogStyle::Surface(), border), 0, 0, true);
    }

    // Keep the grid and the hit target fixed. Rasterize at the larger size
    // instead of stretching the normal bitmap, including for gradients.
    auto& entry = m_entries[index];
    auto& swatch = hovered ? entry.hover_swatch : entry.swatch;
    const int grow = hovered ? button.FromDIP(1) : 0;
    if (!swatch.IsOk() || swatch.GetLogicalWidth() != button.FromDIP(SWATCH_SIZE) + 2 * grow ||
        swatch.GetScaleFactor() != button.GetContentScaleFactor())
        swatch = make_swatch(button, {entry.colors, entry.gradient}, SWATCH_SIZE, grow);
    dc.DrawBitmap(swatch, wxRect(swatch.GetLogicalSize()).CentreIn(cell).GetPosition(), true);
}

void OfficialFilamentColorDialog::create_ui(const wxString& filament_name)
{
    InitPopupFrame();
    const wxColour background = DialogStyle::Surface();
#ifndef __WXMSW__
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(this);
        PopupListStyle::PaintFrame(dc, *this, *this, FromDIP(PopupListStyle::frame_radius), GetBackgroundColour());
    });
#endif
    auto* main_sizer = new wxBoxSizer(wxVERTICAL);

    // Large preview and material information, matching the Creality material card.
    auto* preview_sizer = new wxBoxSizer(wxHORIZONTAL);
    const ColorEntry* selected = m_selected_index >= 0 ? &m_entries[m_selected_index] : nullptr;
    m_preview = new wxStaticBitmap(this, wxID_ANY, wxNullBitmap);
    preview_sizer->Add(m_preview, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP((CELL_SIZE - SWATCH_SIZE) / 2));
    preview_sizer->AddSpacer(FromDIP(12));

    auto* labels = new wxBoxSizer(wxVERTICAL);
    const auto color_name = selected ? selected->name :
        FilamentColorAppearance::format_hex(m_selected_color.IsOk() ? m_selected_color : *wxBLACK);
    auto* color_label = new wxStaticText(this, wxID_ANY, color_name, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
    color_label->SetFont(Label::Head_16);
    color_label->SetForegroundColour(DialogStyle::Text());
    labels->Add(color_label, 0, wxEXPAND);
    labels->AddSpacer(FromDIP(6));

    wxString material_name = filament_name.BeforeFirst('@');
    material_name.Trim(true).Trim(false);
    if (material_name.StartsWith("Creality - "))
        material_name = material_name.Mid(11);
    auto* filament_label = new wxStaticText(this, wxID_ANY, "Creality - " + material_name,
                                             wxDefaultPosition, FromDIP(wxSize(250, -1)), wxST_ELLIPSIZE_END);
    filament_label->SetFont(Label::Body_13);
    filament_label->SetForegroundColour(wxColour(wxGetApp().dark_mode() ? "#B2BAC6" : "#686D79"));
    labels->Add(filament_label, 0, wxEXPAND);
    preview_sizer->Add(labels, 1, wxALIGN_CENTER_VERTICAL);
    main_sizer->Add(preview_sizer, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
    main_sizer->AddSpacer(FromDIP(16));

    auto* section = new wxBoxSizer(wxHORIZONTAL);
    auto* separator_text = new wxStaticText(this, wxID_ANY, _L("Official Filament"));
    separator_text->SetFont(Label::Head_13);
    separator_text->SetForegroundColour(DialogStyle::Text());
    section->Add(separator_text, 0, wxALIGN_CENTER_VERTICAL);
    auto* line = new wxPanel(this, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(1, 1)));
    line->SetBackgroundColour(DialogStyle::Divider());
    section->Add(line, 1, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
    main_sizer->Add(section, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(16));
    main_sizer->AddSpacer(FromDIP(8));

    int action_gap = FromDIP(16);
    if (!m_entries.empty()) {
        const int rows = static_cast<int>((m_entries.size() + GRID_COLUMNS - 1) / GRID_COLUMNS);
        const bool needs_scroll = rows > MAX_VISIBLE_ROWS;
        auto* scroll = needs_scroll ? new SettingsScrolledWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                                                 wxVSCROLL | wxBORDER_NONE) : nullptr;
        wxWindow* palette = scroll ? static_cast<wxWindow*>(scroll)
                                   : static_cast<wxWindow*>(new wxPanel(this, wxID_ANY));
        palette->SetBackgroundColour(background);
        auto* grid = new wxGridSizer(rows, GRID_COLUMNS, FromDIP(5), FromDIP(5));
        const wxSize button_size = FromDIP(wxSize(CELL_SIZE, CELL_SIZE));
        for (size_t index = 0; index < m_entries.size(); ++index) {
            auto* button = new Button(palette, wxEmptyString, wxEmptyString, wxBORDER_NONE);
            button->SetMinSize(button_size);
            button->SetBackgroundStyle(wxBG_STYLE_PAINT);
            button->SetCursor(wxCursor(wxCURSOR_HAND));
            const auto hover = [this, button, index](wxMouseEvent& event) {
                if (event.Entering())
                    m_hovered_index = static_cast<int>(index);
                else if (m_hovered_index == static_cast<int>(index))
                    m_hovered_index = -1;
                button->Refresh(false);
                event.Skip();
            };
            button->Bind(wxEVT_ENTER_WINDOW, hover);
            button->Bind(wxEVT_LEAVE_WINDOW, hover);
            button->SetName(m_entries[index].name);
            button->Bind(wxEVT_PAINT, [this, button, index](wxPaintEvent&) { paint_swatch(*button, index); });
            wxString tooltip = m_entries[index].name;
            for (const auto& color : m_entries[index].colors)
                tooltip += "\n" + FilamentColorAppearance::format_hex(color);
            button->SetToolTip(tooltip);
            button->Bind(wxEVT_BUTTON, [this, index](wxCommandEvent&) { select_entry(index); });
            grid->Add(button, 0, wxALIGN_CENTER);
            m_buttons.push_back(button);
        }
        palette->SetSizer(grid);
        // Use actual control sizes: scaling a pre-summed DIP size causes rounding errors.
        const wxSize content_size = grid->CalcMin();
        auto* palette_row = new wxBoxSizer(wxHORIZONTAL);
        palette_row->Add(palette, 1, wxEXPAND);
        if (scroll) {
            const int gap = grid->GetVGap();
            const int row_step = (content_size.y + gap) / rows;
            // wxScrolledWindow counts only whole scroll units per page.
            // Include the final gap or the wheel can overscroll by one row.
            scroll->SetMinSize(wxSize(content_size.x, MAX_VISIBLE_ROWS * row_step));
            scroll->SetScrollRate(0, row_step);
            scroll->SetVirtualSize(content_size);
            action_gap -= gap;

            auto* bar = new wxWindow(this, wxID_ANY);
            bar->SetBackgroundColour(background);
            bar->SetMinSize(wxSize(FromDIP(PopupListStyle::scrollbar_gap + PopupListStyle::scrollbar_width), -1));
            palette_row->Add(bar, 0, wxEXPAND);
            scroll->AttachScrollbar(bar, 1, true, SettingsScrolledWindow::ScrollBackground::Solid);
        } else {
            palette->SetMinSize(content_size);
        }
        main_sizer->Add(palette_row, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(16));
    }

    main_sizer->AddSpacer(action_gap);
    auto* more = new Button(this, "+ " + _L("More Colors"));
    more->SetMinSize(FromDIP(wxSize(120, 30)));
    DialogStyle::StyleAction(*more, true);
    more->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        m_child_dialog_open = true;
        wxColourData data;
        data.SetChooseFull(true);
        data.SetChooseAlpha(false);
        data.SetColour(m_selected_color.IsOk() ? m_selected_color : *wxBLACK);
        auto custom_colors = wxGetApp().app_config->get_custom_color_from_config();
        for (size_t i = 0; i < custom_colors.size() && i < CUSTOM_COLOR_COUNT; ++i)
            data.SetCustomColour(static_cast<int>(i), string_to_wxColor(custom_colors[i]));
        wxColourDialog dialog(this, &data);
        dialog.SetTitle(_L("Please choose the filament colour"));
        const int result = dialog.ShowModal();
        m_child_dialog_open = false;
        if (result == wxID_OK) {
            const auto& selected_data = dialog.GetColourData();
            custom_colors.resize(CUSTOM_COLOR_COUNT);
            for (int i = 0; i < CUSTOM_COLOR_COUNT; ++i)
                custom_colors[i] = color_to_string(selected_data.GetCustomColour(i));
            wxGetApp().app_config->save_custom_color_to_config(custom_colors);
            select_custom_color(selected_data.GetColour());
        }
    });
    main_sizer->Add(more, 0, wxALIGN_CENTER_HORIZONTAL | wxBOTTOM, FromDIP(16));

    SetSizer(main_sizer);
}

void OfficialFilamentColorDialog::select_entry(size_t index)
{
    if (index >= m_entries.size()) return;
    m_selected_index = static_cast<int>(index);
    m_selected_color = m_entries[index].colors.front();
    m_outside_click_timer.Stop();
    EndModal(wxID_OK);
}

void OfficialFilamentColorDialog::select_custom_color(const wxColour& color)
{
    if (!color.IsOk()) return;
    m_selected_index = -1;
    m_selected_color = color;
    m_outside_click_timer.Stop();
    EndModal(wxID_OK);
}

std::vector<wxColour> OfficialFilamentColorDialog::GetSelectedColours() const
{
    if (m_selected_index >= 0 && static_cast<size_t>(m_selected_index) < m_entries.size())
        return m_entries[m_selected_index].colors;
    return m_selected_color.IsOk() ? std::vector<wxColour>{m_selected_color} : std::vector<wxColour>{};
}

bool OfficialFilamentColorDialog::IsSelectedGradient() const
{
    return m_selected_index >= 0 && static_cast<size_t>(m_selected_index) < m_entries.size() &&
           m_entries[m_selected_index].gradient;
}
}} // namespace Slic3r::GUI
