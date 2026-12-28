#include "FilamentPanel.h"
#include <cassert>
#include <cmath>
#include <fstream>
#include <cctype>
#include <mutex>
#include <algorithm>
#include <set>
#include <functional>
#include <string>
#include <utility>
#include <wx/control.h>
#include <wx/dcclient.h>
#include <wx/dcgraph.h>
#include <wx/dcmemory.h>
#include <wx/dcbuffer.h>
#include <wx/display.h>
#include <wx/timer.h>
#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#endif
#include "Widgets/LocalDragHandler.hpp"
#include "Widgets/LocalDragPreview.hpp"
#include "Widgets/ScrolledWindow.hpp"
#include <memory>
#include <optional>
#include "ImGuiWrapper.hpp"
#include "wx/menu.h"
#include "wx/colour.h"
#include "wx/wx.h"
#include <wx/colordlg.h>
#include "GUI_App.hpp"
#include "GUI.hpp"
#include "SidebarLayout.hpp"
#include "OfficialFilamentColorDialog.hpp"
#include "ColorSpaceConvert.hpp"
#include "Plater.hpp"
#include "GUI_ObjectList.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/VirtualFilamentResolver.hpp"
#include "Tab.hpp"
#include "MainFrame.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/FilamentCompatibility.hpp"
#include "libslic3r/CustomGCode.hpp"
#include <boost/format.hpp>
#include "libslic3r/Thread.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/Utils/UndoRedo.hpp"
#include "slic3r/GUI/print_manage/Utils.hpp"
#include "slic3r/GUI/print_manage/PrinterBoxFilamentPanel.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include <cstdint>
#include "print_manage/data/DataCenter.hpp"
#include "slic3r/Utils/ProfileFamilyLoader.hpp"
#include "LoginTip.hpp"
#include <boost/log/trivial.hpp>
#include <wx/event.h>
#include "ColorDecomposeDialog.hpp"
#include "ColorDecomposeSupport.hpp"
#include "MixedFilamentDialog.hpp"
#include "DoubleWallConfig.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/TextureMapping.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/FlushVolCalc.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Config.hpp"
#include "GUI_Utils.hpp"
#include "MsgDialog.hpp"
#include "NotificationManager.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/StyledDialog.hpp"
#include "libslic3r/FDM/MachineVender.hpp"
#include <map>
#include <set>
#include <numeric>
#include <tuple>
#include <unordered_set>
#include <wx/scrolwin.h>
#include <wx/tooltip.h>
#include <wx/weakref.h>
#ifdef __WXMSW__
#include <dwmapi.h>
#pragma comment(lib, "dwmapi.lib")

void ApplyWindowShadow(wxWindow* window) {
    if (window == nullptr || window->GetHWND() == nullptr)
        return;

    HWND hwnd = (HWND)window->GetHWND();
    DWMNCRENDERINGPOLICY policy = DWMNCRP_ENABLED;
    DwmSetWindowAttribute(hwnd, DWMWA_NCRENDERING_POLICY, &policy, sizeof(policy));

    MARGINS margins = { 1, 1, 1, 1 }; // 阴影厚度
    DwmExtendFrameIntoClientArea(hwnd, &margins);

    // Keep the native DWM shadow, but make its one-pixel frame match the
    // borderless dialog instead of leaving a bright system border in dark mode.
    const wxColour background = window->GetBackgroundColour();
    const int background_brightness = background.IsOk()
        ? (background.Red() * 299 + background.Green() * 587 + background.Blue() * 114) / 1000
        : 255;
    const BOOL use_dark_frame = background_brightness < 128 ? TRUE : FALSE;
    if (FAILED(::DwmSetWindowAttribute(hwnd, 20, &use_dark_frame, sizeof(use_dark_frame))))
        ::DwmSetWindowAttribute(hwnd, 19, &use_dark_frame, sizeof(use_dark_frame));
    if (background.IsOk()) {
        const COLORREF border_colour = RGB(background.Red(), background.Green(), background.Blue());
        ::DwmSetWindowAttribute(hwnd, 34, &border_colour, sizeof(border_colour));
    }
    ::SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                       SWP_FRAMECHANGED);
    ::RedrawWindow(hwnd, nullptr, nullptr,
                   RDW_INVALIDATE | RDW_FRAME | RDW_UPDATENOW);
}
#endif
static bool ShouldDark(const wxColour& bgColor)
{
    const int brightness = (bgColor.Red() * 299 + bgColor.Green() * 587 + bgColor.Blue() * 114) / 1000;
    // Outer content follows the design's broad black-text range: red and other
    // saturated mid tones stay black, while purple/navy/black switch to white.
    return brightness > 70;
}

static wxColour GetTextColorBasedOnBackground(const wxColour& bgColor) {
	if (ShouldDark(bgColor)) {
		return *wxBLACK;
	}
	else {
		return *wxWHITE;
	}
}


static wxBitmap TintBitmap(const wxBitmap& bmp, const wxColour& color, double alpha_scale = 1.0)
{
    if (!bmp.IsOk())
        return bmp;

    wxImage img = bmp.ConvertToImage();
    if (!img.IsOk())
        return bmp;
    if (!img.HasAlpha())
        img.InitAlpha();

    alpha_scale = std::max(0.0, std::min(1.0, alpha_scale));
    const int w = img.GetWidth();
    const int h = img.GetHeight();
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const unsigned char alpha = img.GetAlpha(x, y);
            if (alpha == wxALPHA_TRANSPARENT)
                continue;
            img.SetRGB(x, y, color.Red(), color.Green(), color.Blue());
            img.SetAlpha(x, y, static_cast<unsigned char>(std::lround(alpha * alpha_scale)));
        }
    }

    wxBitmap tinted(img);
    // wxImage does not retain the Retina backing scale of the source bitmap.
    tinted.SetScaleFactor(bmp.GetScaleFactor());
    return tinted;
}

// Slightly darker shade of the same colour, used as the background of the inner
// blocks (CFS sync / "..." menu). Works in HSV so hue and saturation are
// preserved and the result stays in the same colour family: red -> dark red,
// yellow -> dark yellow. White has no hue, so it degrades to grey.
//
// The shift is deliberately subtle: per the design the inner blocks are set
// apart mainly by their light outline (see INNER_BLOCK_BORDER_ALPHA), with the
// fill only hinting at a recess. Darkening too much reads as a grey mask.
static wxColour DeepenColor(const wxColour& color)
{
    if (!color.IsOk())
        return color;

    // Fully transparent filament colour is rendered as a checkerboard elsewhere;
    // keep it untouched here so callers can detect and special-case it.
    if (color.Alpha() == 0)
        return color;

    float h = 0.f, s = 0.f, v = 0.f;
    RGB2HSV(color.Red() / 255.f, color.Green() / 255.f, color.Blue() / 255.f, &h, &s, &v);

    // Near-black has almost no brightness left to remove, so nudge it up instead
    // to keep the inner blocks from vanishing into the block.
    v = v < 0.12f ? v + 0.09f : v * 0.84f;
    v = std::min(1.f, v);

    // HSV -> RGB.
    const float hh = (h < 0.f ? 0.f : h) / 60.f;
    const int   i  = static_cast<int>(std::floor(hh)) % 6;
    const float f  = hh - std::floor(hh);
    const float p  = v * (1.f - s);
    const float q  = v * (1.f - s * f);
    const float t  = v * (1.f - s * (1.f - f));

    float r = v, g = v, b = v;
    switch (i) {
    case 0: r = v; g = t; b = p; break;
    case 1: r = q; g = v; b = p; break;
    case 2: r = p; g = v; b = t; break;
    case 3: r = p; g = q; b = v; break;
    case 4: r = t; g = p; b = v; break;
    case 5: r = v; g = p; b = q; break;
    default: break;
    }

    auto to_byte = [](float c) -> unsigned char {
        return static_cast<unsigned char>(std::lround(std::min(1.f, std::max(0.f, c)) * 255.f));
    };
    return wxColour(to_byte(r), to_byte(g), to_byte(b), color.Alpha());
}

// Blends `over` onto `under` at the given alpha. wxGCDC honours pen alpha, but
// blending explicitly keeps the result identical on the plain-wxDC paths.
static wxColour BlendColor(const wxColour& under, const wxColour& over, double alpha)
{
    auto mix = [alpha](unsigned char u, unsigned char o) -> unsigned char {
        return static_cast<unsigned char>(std::lround(u * (1.0 - alpha) + o * alpha));
    };
    return wxColour(mix(under.Red(), over.Red()),
                    mix(under.Green(), over.Green()),
                    mix(under.Blue(), over.Blue()));
}

// Light outline around the inner blocks, as in the design. Drawn as a blend of
// white over the fill so it reads as a subtle rim on both light and dark colours.
static wxColour InnerBlockBorderColor(const wxColour& fill)
{
    return BlendColor(fill, *wxWHITE, 0.40);
}

// Content colour for the inner blocks uses the same mid-grey threshold as the
// number, material name and lower-row arrow. This keeps all content white on
// red/purple/navy and black on genuinely light filament colours.
static wxColour InnerBlockForegroundColor(const wxColour& fill)
{
    const int brightness = (fill.Red() * 299 + fill.Green() * 587 + fill.Blue() * 114) / 1000;
    return brightness > 150 ? *wxBLACK : *wxWHITE;
}

//fix:[15095]After zooming and switching pages, materials on the right appear too small, and the edit button is cut off.
namespace {

// Width of the filament preset drop-down list. Capped so the list does not grow
// together with the sidebar.
constexpr int FILAMENT_LIST_WIDTH_DIP = 344;
// Height of the (hidden) combobox hosting the preset list. It is never drawn,
// but still needs a sane size for layout.
constexpr int FILAMENT_LIST_ANCHOR_HEIGHT_DIP = 35;
// Extra gap between the block and the list, so the list does not clip the lower
// half. Fed to DropDown::setDrapDownGap().
constexpr int FILAMENT_LIST_GAP_DIP = 5;
constexpr int FILAMENT_CARD_MARGIN_DIP = 4;
constexpr int FILAMENT_GRID_INSET_DIP = 6;
constexpr int FILAMENT_COMPACT_COLUMNS = 3;

bool is_f030_device(const DM::Device& device)
{
    return device.model == "F030";
}

bool is_f030_rack_mode(const DM::Device& device)
{
    return is_f030_device(device) && device.cfsName == "RACK030";
}

wxString default_filament_sync_label(const DM::Device& device)
{
    return is_f030_rack_mode(device) ? wxString("EXT") : wxString("CFS");
}

std::string preset_display_name_for_filament(const Slic3r::Preset& preset)
{
    auto* bundle = Slic3r::GUI::wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return preset.label(false);
    return bundle->get_preset_display_name_with_material_alias(Slic3r::Preset::TYPE_FILAMENT, preset);
}
// The popup panel is never shown; it only hosts the preset combobox so that the
// combobox' own drop-down can be opened directly from the lower half of a block.
//
// Since the panel is never shown, its own screen position is not dependable, so
// the list is anchored explicitly to the block's screen rect instead: the list
// opens directly under the block, with a fixed width that does not follow the
// sidebar.
void layout_filament_popup(FilamentItem* item, FilamentPopPanel* popup, bool /*fit_contents*/)
{
    if (!item || !popup || !popup->m_filamentCombox)
        return;

    const wxRect anchor(item->ClientToScreen(wxPoint(0, 0)), item->GetSize());
    popup->m_filamentCombox->SetDropDownAnchor(
        anchor, wxWindow::FromDIP(FILAMENT_LIST_WIDTH_DIP, item), item);
}

using CompatibilityMatrix = Slic3r::FilamentCompatibilityMatrix;
using CompatibilityStatus = Slic3r::FilamentCompatibilityStatus;

wxString grouping_flow_type(int flow)
{
    switch (flow) {
    case Slic3r::nvtStandard: return _L("Standard");
    case Slic3r::nvtHighFlow: return _L("High Flow");
    case Slic3r::nvtHybrid: return _L("Hybrid");
    case Slic3r::nvtTPUHighFlow: return _L("TPU High Flow");
    default: return _L("Unknown");
    }
}

bool supports_filament_nozzle_compatibility_warning(const Slic3r::PresetBundle *bundle)
{
    if (bundle == nullptr)
        return false;
    const auto &printer = bundle->printers.get_edited_preset().config;
    return Slic3r::has_nozzle_type_parameters(printer) && Slic3r::supports_filament_nozzle_constraints(printer);
}

bool supports_independent_feed(const Slic3r::PresetBundle *bundle)
{
    return bundle && Slic3r::has_independent_nozzle_mapping(bundle->printers.get_edited_preset().config);
}

bool filament_multi_diameter_mode_enabled(const Slic3r::PresetBundle *bundle)
{
    return bundle && Slic3r::is_multi_diameter_execution_candidate(
        bundle->printers.get_edited_preset().config, bundle->project_config);
}

wxString filament_nozzle_specification_label(const Slic3r::NozzleVariantInfo &variant)
{
    return variant.nozzle_diameter > 0.0
        ? wxString::Format("%g %s", variant.nozzle_diameter, grouping_flow_type(int(variant.nozzle_volume_type)))
        : _L("Select nozzle specification");
}

wxString filament_nozzle_availability_reason(const Slic3r::FilamentNozzleVariantChoice& choice)
{
    if (!choice.diagnostic.empty())
        return from_u8(choice.diagnostic);
    using Availability = Slic3r::FilamentNozzleAvailability;
    switch (choice.availability) {
    case Availability::NozzleNotInstalled: return _L("To select this nozzle, change the nozzle settings first.");
    case Availability::FilamentNotSupported: return _L("This filament does not support this nozzle specification.");
    case Availability::InvalidConfiguration: return _L("Invalid nozzle parameter configuration.");
    default: return {};
    }
}

struct FilamentNozzleStatus {
    std::optional<Slic3r::NozzleVariantInfo> binding;
    wxString warning;
};

FilamentNozzleStatus filament_nozzle_status(const Slic3r::PresetBundle& bundle, size_t slot, bool multi)
{
    using Availability = Slic3r::FilamentNozzleAvailability;
    FilamentNozzleStatus status;
    try {
        if (multi) {
            const auto selected = bundle.get_selected_filament_nozzle_variant(slot);
            if (selected.nozzle_diameter > 0.0)
                status.binding = selected;
        }

        const auto choices = bundle.get_filament_nozzle_variant_choices(slot);
        if (status.binding) {
            const auto current = std::find_if(choices.begin(), choices.end(), [&](const auto& choice) {
                return std::abs(choice.variant.nozzle_diameter - status.binding->nozzle_diameter) < 1e-6 &&
                    choice.variant.nozzle_volume_type == status.binding->nozzle_volume_type;
            });
            if (current == choices.end())
                status.warning = _L("Invalid nozzle parameter configuration.");
            else if (current->availability == Availability::NozzleNotInstalled)
                status.warning = _L("No matching nozzle is installed. Check the nozzle settings or select another specification in the filament list.");
            else if (current->availability == Availability::FilamentNotSupported && supports_independent_feed(&bundle))
                status.warning = _L("This filament cannot use the selected nozzle. Choose a compatible nozzle specification or change the filament.");
            else if (current->availability != Availability::Available)
                status.warning = filament_nozzle_availability_reason(*current);
        } else {
            // In single-diameter mode any available flow type at the active diameter can be used.
            const auto best = std::min_element(choices.begin(), choices.end(), [](const auto& a, const auto& b) {
                return a.availability < b.availability;
            });
            const bool available = best != choices.end() && best->availability == Availability::Available;
            if (multi) {
                status.warning = available ? _L("Select nozzle specification")
                                           : _L("No available specification. Change the installed nozzle or filament.");
            } else if (best == choices.end()) {
                status.warning = _L("Invalid nozzle parameter configuration.");
            } else if (supports_independent_feed(&bundle) && (best->availability == Availability::NozzleNotInstalled ||
                                                    best->availability == Availability::FilamentNotSupported)) {
                status.warning = _L("No compatible nozzle is available at this diameter. Change the nozzle settings or the filament.");
            } else if (best->availability == Availability::NozzleNotInstalled) {
                status.warning = _L("The current nozzle settings do not match this filament.");
            } else if (!available) {
                status.warning = filament_nozzle_availability_reason(*best);
            }
        }
    } catch (const Slic3r::ConfigurationError& error) {
        status.warning = _L("Invalid nozzle parameter configuration.");
        if (*error.what() != '\0')
            status.warning += "\n" + from_u8(error.what());
    }
    return status;
}

// One transient window owns both menu levels. Grey diameter rows remain navigable;
// only an available flow row can commit a selection.
class FilamentNozzleSpecPopup final : public PopupWindow
{
    using Choice = Slic3r::FilamentNozzleVariantChoice;
    using Availability = Slic3r::FilamentNozzleAvailability;
    struct Group { double diameter; std::vector<Choice> flows; };
    struct Hit { int column = -1; int row = -1; };

public:
    FilamentNozzleSpecPopup(wxWindow* parent, const std::vector<Choice>& choices,
        const Slic3r::NozzleVariantInfo& current, std::function<void(Slic3r::NozzleVariantInfo)> pick)
        : PopupWindow(parent, wxBORDER_NONE | wxFRAME_SHAPED | wxPU_CONTAINS_CONTROLS | wxWANTS_CHARS),
          m_current(current), m_pick(std::move(pick)), m_reason_timer(this)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        for (const Choice& choice : choices) {
            auto group = std::find_if(m_groups.begin(), m_groups.end(), [&](const Group& item) {
                return std::abs(item.diameter - choice.variant.nozzle_diameter) < 1e-6;
            });
            if (group == m_groups.end()) {
                m_groups.push_back({choice.variant.nozzle_diameter, {}});
                group = std::prev(m_groups.end());
            }
            group->flows.push_back(choice);
        }
        std::sort(m_groups.begin(), m_groups.end(), [](const Group& a, const Group& b) { return a.diameter < b.diameter; });
        for (size_t i = 0; i < m_groups.size(); ++i) {
            if (std::abs(m_groups[i].diameter - current.nozzle_diameter) < 1e-6)
                m_diameter = int(i);
            std::sort(m_groups[i].flows.begin(), m_groups[i].flows.end(), [](const Choice& a, const Choice& b) {
                return a.variant.nozzle_volume_type < b.variant.nozzle_volume_type;
            });
        }
        Bind(wxEVT_PAINT, &FilamentNozzleSpecPopup::on_paint, this);
        Bind(wxEVT_MOTION, &FilamentNozzleSpecPopup::on_motion, this);
        Bind(wxEVT_ENTER_WINDOW, &FilamentNozzleSpecPopup::on_motion, this);
        Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& event) {
            if (m_closing || !IsShown())
                return;
            focus_at(event.GetPosition());
            m_pressed = hit_test(event.GetPosition());
            m_pressed_diameter = m_diameter;
        });
        Bind(wxEVT_LEFT_UP, [this](wxMouseEvent& event) {
            const Hit hit = hit_test(event.GetPosition());
            const Hit pressed = m_pressed;
            m_pressed = {};
            if (hit.column < 0 || hit.column != pressed.column || hit.row != pressed.row || m_pressed_diameter != m_diameter)
                return;
            if (hit.column == 1)
                choose(hit.row);
            else
                show_reason();
        });
        Bind(wxEVT_TIMER, [this](wxTimerEvent&) { show_reason(); }, m_reason_timer.GetId());
        Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent&) {
            const wxPoint point = ScreenToClient(wxGetMousePosition());
            if (!m_types.Contains(point) && !m_type_bridge.Contains(point))
                leave_menu();
        });
        Bind(wxEVT_CHAR_HOOK, &FilamentNozzleSpecPopup::on_key, this);
#ifdef __WXOSX__
        // Match the existing DropDown: keep capture stable while this popup is open.
        Bind(wxEVT_IDLE, [](wxIdleEvent&) {});
#endif
    }

    void show_at(const wxRect& anchor)
    {
        // Establish the trigger's monitor before measuring DIP sizes.
        SetPosition(anchor.GetTopLeft());
        int display_id = wxDisplay::GetFromPoint(anchor.GetTopLeft());
        if (display_id == wxNOT_FOUND)
            display_id = wxDisplay::GetFromWindow(GetParent());
        const wxRect screen = display_id == wxNOT_FOUND ? wxGetClientDisplayRect() : wxDisplay(unsigned(display_id)).GetClientArea();
        std::vector<int> type_counts;
        type_counts.reserve(m_groups.size());
        int diameter_width = 0, type_width = 0;
        for (const auto &group : m_groups) {
            type_counts.push_back(int(group.flows.size()));
            diameter_width = std::max(diameter_width, GetTextExtent(wxString::Format("%g mm", group.diameter)).x);
            for (const auto &flow : group.flows)
                type_width = std::max(type_width, GetTextExtent(grouping_flow_type(int(flow.variant.nozzle_volume_type))).x);
        }
        m_layout.position(*this, anchor, screen, type_counts, false, Slic3r::GUI::NozzleMenuAnchor::BelowTrigger,
                          diameter_width, type_width);
        SetSize(m_layout.bounds);
        m_layout.shape(*this, m_types, m_type_bridge);
        Popup(this);
        SetSize(m_layout.bounds);
        Refresh(false);
    }

    void Dismiss() override
    {
        if (m_closing)
            return;
        m_closing = true;
        m_pressed = {};
        m_pick = {};
        set_reason({});
        PopupWindow::Dismiss();
        Destroy(); // queued after native popup handlers have released their capture
    }

    void OnDismiss() override { Dismiss(); }

private:
    bool available(const Choice& choice) const { return choice.availability == Availability::Available; }
    bool checked(const Choice& choice) const
    {
        return std::abs(choice.variant.nozzle_diameter - m_current.nozzle_diameter) < 1e-6 &&
            choice.variant.nozzle_volume_type == m_current.nozzle_volume_type;
    }
    bool group_available(const Group& group) const
    {
        return std::any_of(group.flows.begin(), group.flows.end(), [this](const Choice& flow) { return available(flow); });
    }
    wxString reason(const Choice& choice) const
    {
        return filament_nozzle_availability_reason(choice);
    }
    int flow_count() const
    {
        return m_groups.empty() ? 0 : int(m_groups[size_t(m_diameter)].flows.size());
    }
    void update_type_panel(bool show)
    {
        const wxRect types = show ? m_layout.type_panel(m_diameter, flow_count()) : wxRect();
        const wxRect bridge = m_layout.type_bridge(m_diameter, types);
        if (m_types == types && m_type_bridge == bridge) return;
        m_types = types;
        m_type_bridge = bridge;
        m_layout.shape(*this, m_types, m_type_bridge);
        Refresh(false);
    }
    Hit hit_test(const wxPoint& point) const
    {
        const int diameter = m_layout.hit(m_layout.diameters, int(m_groups.size()), point);
        if (diameter >= 0)
            return {0, diameter};
        const int flow = m_layout.hit(m_types, flow_count(), point);
        return flow >= 0 ? Hit{1, flow} : Hit{};
    }
    void focus_at(const wxPoint& point)
    {
        if (m_closing || !IsShown())
            return;
        const Hit hit = hit_test(point);
        if (hit.column < 0) {
            if (m_types.Contains(point) || m_type_bridge.Contains(point))
                clear_highlight();
            else
                leave_menu();
            return;
        }
        const int focused_row = m_column == 0 ? m_diameter : m_flow;
        const bool changed = !m_highlight_row || hit.column != m_column || hit.row != focused_row;
        if (changed)
            set_reason({});
        m_highlight_row = true;
        m_column = hit.column;
        if (hit.column == 0 && hit.row != m_diameter) {
            m_diameter = hit.row;
            m_flow = 0;
            m_pressed = {};
        } else if (hit.column == 1)
            m_flow = hit.row;
        update_type_panel(true);
        update_reason();
        if (changed)
            Refresh(false);
    }
    void on_motion(wxMouseEvent& event) { focus_at(event.GetPosition()); }
    void clear_highlight()
    {
        set_reason({});
        if (!m_highlight_row)
            return;
        m_highlight_row = false;
        Refresh(false);
    }
    void leave_menu()
    {
        m_pressed = {};
        m_column = 0;
        update_type_panel(false);
        clear_highlight();
    }
    void set_reason(const wxString &message)
    {
        if (m_reason == message) return;
        m_reason_timer.Stop();
        if (m_reason_popup != nullptr)
            m_reason_popup->Hide();
        m_reason = message;
        if (!m_reason.empty())
            m_reason_timer.StartOnce(400);
    }
    void show_reason()
    {
        m_reason_timer.Stop();
        if (m_reason.empty() || m_closing || !IsShown())
            return;
        if (m_reason_popup == nullptr) {
            // A passive popup keeps the reason visible when a disabled item is clicked.
            m_reason_popup = new wxPopupWindow(this);
            m_reason_popup->SetBackgroundColour(wxColour("#141414"));
            m_reason_label = new wxStaticText(m_reason_popup, wxID_ANY, wxEmptyString);
            m_reason_label->SetFont(Label::Body_12);
            m_reason_label->SetForegroundColour(*wxWHITE);
            auto* sizer = new wxBoxSizer(wxVERTICAL);
            sizer->Add(m_reason_label, 0, wxALL, FromDIP(6));
            m_reason_popup->SetSizer(sizer);
#ifdef __WXMSW__
            // Make the tooltip mouse-transparent so moving down across it does not
            // steal hover or dismiss the underlying nozzle menu rows.
            if (HWND hwnd = reinterpret_cast<HWND>(m_reason_popup->GetHWND())) {
                const LONG_PTR ex_style = ::GetWindowLongPtr(hwnd, GWL_EXSTYLE);
                ::SetWindowLongPtr(hwnd, GWL_EXSTYLE, ex_style | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE);
                ::SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
            }
#endif
        } else if (m_reason_popup->IsShown()) {
            return;
        }

        m_reason_label->SetLabel(m_reason);
        m_reason_label->Wrap(FromDIP(320));
        m_reason_popup->GetSizer()->Fit(m_reason_popup);
        const wxRect row = m_column == 0 ? m_layout.item_rect(m_layout.diameters, m_diameter)
                                         : m_layout.item_rect(m_types, m_flow);
        const wxRect row_screen(ClientToScreen(row.GetTopLeft()), row.GetSize());
        const wxPoint mouse = wxGetMousePosition();
        const bool under_mouse = row_screen.Contains(mouse);
        const wxPoint anchor = under_mouse ? mouse : wxPoint(row_screen.GetLeft(), row_screen.GetBottom());
        int display_id = wxDisplay::GetFromPoint(anchor);
        if (display_id == wxNOT_FOUND)
            display_id = wxDisplay::GetFromWindow(this);
        const wxRect screen = display_id == wxNOT_FOUND
            ? wxGetClientDisplayRect()
            : wxDisplay(unsigned(display_id)).GetClientArea();
        const wxSize popup_size = m_reason_popup->GetSize();
        const int margin = FromDIP(4);
        const int cursor_offset_y = FromDIP(20);
        int x = under_mouse ? mouse.x : row_screen.GetLeft();
        int y = under_mouse ? mouse.y + cursor_offset_y : row_screen.GetBottom() + margin;
        if (x + popup_size.x > screen.GetRight() - margin)
            x = screen.GetRight() - popup_size.x - margin;
        if (x < screen.GetLeft() + margin)
            x = screen.GetLeft() + margin;
        if (y + popup_size.y > screen.GetBottom() - margin) {
            y = (under_mouse ? mouse.y : row_screen.GetTop()) - popup_size.y - margin;
            if (y < screen.GetTop() + margin)
                y = screen.GetTop() + margin;
        }
        m_reason_popup->SetPosition(wxPoint(x, y));
        m_reason_popup->Show();
    }
    void update_reason()
    {
        wxString message;
        if (!m_groups.empty()) {
            const Group& group = m_groups[size_t(m_diameter)];
            if (m_column == 1 && m_flow < int(group.flows.size()))
                message = reason(group.flows[size_t(m_flow)]);
            else if (!group_available(group) && !group.flows.empty()) {
                // A compatible-but-uninstalled flow is more actionable than a
                // different flow this material cannot use at all.
                const auto best = std::min_element(group.flows.begin(), group.flows.end(), [](const Choice& a, const Choice& b) {
                    return int(a.availability) < int(b.availability);
                });
                message = reason(*best);
            }
        }
        set_reason(message);
    }
    void choose(int row)
    {
        if (m_closing || !IsShown() || m_groups.empty() || row < 0 || row >= int(m_groups[size_t(m_diameter)].flows.size()))
            return;
        const Choice& choice = m_groups[size_t(m_diameter)].flows[size_t(row)];
        if (!available(choice)) {
            set_reason(reason(choice));
            show_reason();
            return;
        }
        const auto selected = choice.variant;
        auto pick = std::move(m_pick);
        Dismiss();
        if (pick)
            pick(selected);
    }
    void on_key(wxKeyEvent& event)
    {
        if (m_closing || !IsShown())
            return;
        if (event.GetKeyCode() == WXK_ESCAPE) {
            Dismiss();
            return;
        }
        if (m_groups.empty())
            return;
        switch (event.GetKeyCode()) {
        case WXK_LEFT: m_column = 0; break;
        case WXK_RIGHT: m_column = 1; break;
        case WXK_UP:
        case WXK_DOWN: {
            const int step = event.GetKeyCode() == WXK_UP ? -1 : 1;
            if (m_column == 0) {
                m_diameter = (m_diameter + step + int(m_groups.size())) % int(m_groups.size());
                m_flow = 0;
            } else {
                const int count = int(m_groups[size_t(m_diameter)].flows.size());
                m_flow = (m_flow + step + count) % count;
            }
            break;
        }
        case WXK_RETURN:
        case WXK_NUMPAD_ENTER:
        case WXK_SPACE:
            if (m_column == 0)
                m_column = 1;
            else {
                choose(m_flow);
                return;
            }
            break;
        default: event.Skip(); return;
        }
        m_pressed = {};
        m_highlight_row = true;
        update_type_panel(true);
        set_reason({});
        update_reason();
        Refresh(false);
    }
    void on_paint(wxPaintEvent&)
    {
        using Slic3r::GUI::NozzleMenuRow;
        wxAutoBufferedPaintDC paint(this);
        const bool dark = Slic3r::GUI::wxGetApp().dark_mode();
        paint.SetBackground(wxBrush(Slic3r::GUI::nozzle_menu_background(dark)));
        paint.Clear();
        paint.SetFont(GetFont());
        wxGCDC dc(paint);
        Slic3r::GUI::NozzleMenuPainter painter(dc, m_layout, dark);

        painter.panel(m_layout.diameters);
        for (size_t i = 0; i < m_groups.size(); ++i) {
            const Group& group = m_groups[i];
            const bool selected = std::any_of(group.flows.begin(), group.flows.end(), [this](const Choice& flow) { return checked(flow); });
            painter.row(m_layout.item_rect(m_layout.diameters, int(i)), wxString::Format("%g mm", group.diameter),
                        NozzleMenuRow::Diameter, selected, m_highlight_row && m_column == 0 && int(i) == m_diameter, group_available(group));
        }
        if (!m_types.IsEmpty()) {
            painter.panel(m_types);
            const auto &choices = m_groups[size_t(m_diameter)].flows;
            for (size_t i = 0; i < choices.size(); ++i) {
                const Choice &flow = choices[i];
                painter.row(m_layout.item_rect(m_types, int(i)), grouping_flow_type(int(flow.variant.nozzle_volume_type)),
                            NozzleMenuRow::Type, checked(flow), m_highlight_row && m_column == 1 && int(i) == m_flow, available(flow));
            }
        }
        painter.draw_labels(paint);
    }

    std::vector<Group> m_groups;
    Slic3r::NozzleVariantInfo m_current;
    std::function<void(Slic3r::NozzleVariantInfo)> m_pick;
    wxString m_reason;
    wxTimer m_reason_timer;
    wxPopupWindow* m_reason_popup = nullptr;
    wxStaticText* m_reason_label = nullptr;
    Hit m_pressed;
    int m_pressed_diameter = -1;
    int m_diameter = 0;
    int m_flow = 0;
    int m_column = 0;
    Slic3r::GUI::NozzleMenuLayout m_layout;
    wxRect m_types, m_type_bridge;
    bool m_highlight_row = false;
    bool m_closing = false;
};

bool pending_single_diameter_confirmation(const Slic3r::PresetBundle &bundle)
{
    return bundle.m_project_filament_mapping_pending && bundle.m_pending_filament_mapping_mode == Slic3r::fmmManual &&
           Slic3r::has_nozzle_type_parameters(bundle.printers.get_edited_preset().config) &&
           !Slic3r::multi_nozzle_diameter_mode_enabled(bundle.project_config);
}

struct ProjectReplacement {
    double requested = 0.;
    double selected = 0.;
};

std::optional<ProjectReplacement> pending_nozzle_replacement(const Slic3r::PresetBundle &bundle, size_t slot)
{
    if (!bundle.m_project_filament_mapping_pending || bundle.m_pending_filament_mapping_mode != Slic3r::fmmManual ||
        !supports_independent_feed(&bundle) || slot >= bundle.filament_presets.size())
        return std::nullopt;

    const auto *targets = bundle.project_config.option<Slic3r::ConfigOptionStrings>("filament_diameter_map");
    ProjectReplacement change;
    if (targets && slot < targets->size())
        from_u8(targets->values[slot]).ToCDouble(&change.requested);
    change.selected = change.requested;
    if (!filament_multi_diameter_mode_enabled(&bundle)) {
        const auto *variant = bundle.printers.get_edited_preset().config.option<Slic3r::ConfigOptionString>("printer_variant");
        if (variant && from_u8(variant->value).ToCDouble(&change.selected) && change.requested > 0. &&
            std::abs(change.selected - change.requested) >= EPSILON)
            return change;
    }

    // Only the importer knows whether a material was substituted (e.g. TPU).
    // A missing physical ID alone says nothing about a replacement.
    const auto *pending = bundle.project_config.option<Slic3r::ConfigOptionBools>("filament_replacement_pending");
    if (pending && slot < pending->size() && pending->values[slot])
        return change;
    return std::nullopt;
}

// Only commit choices from the current slice. Keep the original targets and
// unassigned positions of other plates in the editable project.
struct SliceReplacements {
    std::map<size_t, std::string> deferred;

    bool confirm(wxWindow *parent, const Slic3r::PresetBundle &bundle, const Slic3r::FilamentMapAutoInput &input,
                 std::map<size_t, wxString> &declined)
    {
        using namespace Slic3r::GUI;
        if (!bundle.m_project_filament_mapping_pending)
            return true;

        const auto *targets = bundle.project_config.option<Slic3r::ConfigOptionStrings>("filament_diameter_map");
        const auto *mapping = bundle.project_config.option<Slic3r::ConfigOptionInts>("filament_map");
        wxString details;
        std::map<size_t, wxString> proposals;
        bool larger = false;
        for (size_t slot = 0; slot < input.filament_count; ++slot) {
            const auto change = pending_nozzle_replacement(bundle, slot);
            if (std::find(input.used_filaments.begin(), input.used_filaments.end(), slot) == input.used_filaments.end()) {
                // Never commit the runtime placeholder for a different plate.
                const bool unassigned = mapping && slot < mapping->size() && mapping->values[slot] == 0;
                if ((change || unassigned) && targets && slot < targets->size())
                    deferred.emplace(slot, targets->values[slot]);
                continue;
            }
            if (!change)
                continue;
            const auto *preset = bundle.filaments.find_preset(bundle.filament_presets[slot], false);
            const wxString name = from_u8(preset ? preset_display_name_for_filament(*preset) : bundle.filament_presets[slot]);
            auto &line = proposals[slot];
            line = wxString::Format(_L("Filament %d"), int(slot + 1)) + " (" + name + ")  ";
            if (change->requested > 0. && std::abs(change->requested - change->selected) >= EPSILON) {
                line += wxString::Format(L"%g mm \u2192 %g mm", change->requested, change->selected);
                larger |= change->selected > change->requested;
            } else {
                line += wxString::Format(_L("Use the suggested filament with a %g mm nozzle."), change->selected);
            }
            details += "\n" + line;
        }
        if (details.empty())
            return true;

        wxString message = _L("Review these replacements for the imported project before slicing.") + "\n" + details;
        if (larger)
            message += "\n\n" + _L("A larger nozzle may reduce fine detail.");
        MessageDialog dialog(parent, message, _L("Confirm project replacements"), wxOK | wxCANCEL | wxICON_WARNING);
        dialog.SetButtonLabel(wxID_OK, _L("Confirm replacement"));
        dialog.SetButtonLabel(wxID_CANCEL, _L("Cancel"), true);
        if (dialog.ShowModal() == wxID_OK)
            return true;

        declined = std::move(proposals);
        return false;
    }

    void apply_confirmed(Slic3r::DynamicPrintConfig &project, const Slic3r::DynamicPrintConfig &printer) const
    {
        if (auto *pending = project.option<Slic3r::ConfigOptionBools>("filament_replacement_pending")) {
            const auto *base = printer.option<Slic3r::ConfigOptionString>("printer_variant");
            for (size_t slot = 0; slot < pending->size(); ++slot) {
                if (!pending->values[slot] || deferred.count(slot))
                    continue;
                if (base && !Slic3r::multi_nozzle_diameter_mode_enabled(project))
                    project.option<Slic3r::ConfigOptionStrings>("filament_diameter_map")->values.at(slot) = base->value;
                pending->values[slot] = false;
            }
        }
        if (deferred.empty())
            return;
        auto &targets = project.option<Slic3r::ConfigOptionStrings>("filament_diameter_map", true)->values;
        auto &mapping = project.option<Slic3r::ConfigOptionInts>("filament_map", true)->values;
        for (const auto &[slot, target] : deferred) {
            targets.at(slot) = target;
            mapping.at(slot) = 0;
        }
        project.option<Slic3r::ConfigOptionInts>("filament_map_2", true)->values = Slic3r::build_filament_map_2(mapping);
    }
};

std::vector<int> grouping_volume_map(const Slic3r::PresetBundle &bundle, size_t count)
{
    std::vector<int> result(count, 0);
    // In type-based projects this is the user's selected flow type, including
    // the multi-diameter selection retained while visiting single-diameter mode.
    if (Slic3r::has_nozzle_type_parameters(bundle.printers.get_edited_preset().config)) {
        if (const auto *saved = bundle.project_config.option<Slic3r::ConfigOptionInts>("filament_volume_map"))
            std::copy_n(saved->values.begin(), std::min(saved->size(), count), result.begin());
    }
    return result;
}

CompatibilityStatus grouping_status(const CompatibilityMatrix &matrix, size_t filament, size_t nozzle)
{
    if (matrix.empty())
        return CompatibilityStatus::Allowed;
    const auto *result = matrix.result(filament, nozzle);
    return result != nullptr ? result->status : CompatibilityStatus::InvalidConfiguration;
}

bool grouping_can_use(const CompatibilityMatrix &matrix, size_t filament, size_t nozzle)
{
    const auto status = grouping_status(matrix, filament, nozzle);
    return status == CompatibilityStatus::Allowed || status == CompatibilityStatus::Warning ||
           status == CompatibilityStatus::SevereWarning;
}

wxString grouping_compatibility_reason(const CompatibilityMatrix &matrix, size_t filament, size_t nozzle)
{
    if (filament < matrix.filament_errors.size() && !matrix.filament_errors[filament].empty())
        return _L("Invalid filament compatibility configuration.") + "\n" + from_u8(matrix.filament_errors[filament]);
    const auto *result = matrix.result(filament, nozzle);
    if (result == nullptr)
        return _L("Invalid filament compatibility configuration.");
    wxString message;
    for (const auto &diagnostic : result->diagnostics) {
        using Reason = Slic3r::FilamentCompatibilityReason;
        wxString reason;
        switch (diagnostic.reason) {
        case Reason::PositionForbidden:
            reason = _L("This filament is forbidden at this nozzle position.");
            break;
        case Reason::PositionWarning:
            reason = _L("This filament has a compatibility risk at this nozzle position. Printing may continue.");
            break;
        case Reason::PositionSevereWarning:
            reason = _L("This filament has a severe compatibility risk at this nozzle position. Printing may continue.");
            break;
        case Reason::NozzleVariantNotAllowed:
            reason = _L("This nozzle does not support the current filament.");
            break;
        case Reason::SelectedNozzleMismatch: {
            if (!diagnostic.selection) {
                reason = _L("The assigned nozzle does not match the selected diameter and flow type.");
                break;
            }
            const auto &selected = *diagnostic.selection;
            const auto &installed = result->nozzle;
            if (std::abs(selected.diameter - installed.diameter) < EPSILON)
                reason = wxString::Format(_L("Selected flow type %s does not match nozzle %d (%s)."),
                    grouping_flow_type(int(selected.volume_type)), int(nozzle + 1), grouping_flow_type(installed.volume_type));
            else
                reason = wxString::Format(_L("Selected %s does not match nozzle %d (%s)."),
                    wxString::Format("%g mm %s", selected.diameter, grouping_flow_type(int(selected.volume_type))),
                    int(nozzle + 1), wxString::Format("%g mm %s", installed.diameter, grouping_flow_type(installed.volume_type)));
            break;
        }
        case Reason::MissingNozzleParameters:
            reason = _L("The filament preset has no parameters for this nozzle type.");
            break;
        case Reason::NegativeCompatibilityEncoding:
        case Reason::CompatibilityEncodingOutOfRange:
        case Reason::ReservedCompatibilityLevel:
            reason = _L("Invalid filament_extruder_compatibility. Use levels 0 to 3 only for existing nozzle positions.");
            break;
        case Reason::EmptyNozzleVariantEntry:
        case Reason::MalformedNozzleVariantEntry:
        case Reason::InvalidAllowedNozzleDiameter:
        case Reason::UnknownAllowedNozzleVolumeType:
            reason = _L("Invalid filament_allowed_nozzle_variants: expected positive diameter:flow entries, such as 0.4:Standard.");
            break;
        case Reason::InvalidPhysicalNozzleCount:
            reason = from_u8(Slic3r::filament_compatibility_nozzle_count_error());
            break;
        case Reason::InvalidPhysicalNozzleIndex:
            reason = _L("The mapped nozzle position is outside the configured nozzle range.");
            break;
        case Reason::InvalidPhysicalNozzleDiameter:
            reason = _L("The selected physical nozzle diameter is invalid.");
            break;
        case Reason::InvalidPhysicalNozzleVolumeType:
            reason = _L("The selected physical nozzle flow type is invalid.");
            break;
        default:
            reason = _L("Invalid filament compatibility configuration.");
            break;
        }
        if (result->status == CompatibilityStatus::InvalidConfiguration && diagnostic.reason != Reason::NozzleVariantNotAllowed) {
            if (diagnostic.encoded_nozzle)
                reason += " " + from_u8((boost::format(_utf8(_L("Nozzle position: %1%."))) % (diagnostic.encoded_nozzle->value + 1)).str());
            if (diagnostic.whitelist_entry)
                reason += " " + from_u8((boost::format(_utf8(_L("Specification entry: %1%."))) % (*diagnostic.whitelist_entry + 1)).str());
            if (!diagnostic.value.empty())
                reason += " [" + from_u8(diagnostic.value) + "]";
        }
        if (!message.empty())
            message += "\n";
        message += reason;
    }
    return message;
}

wxString grouping_compatibility_message(const CompatibilityMatrix &matrix, size_t filament, size_t nozzle,
                                       const std::vector<std::string> &names, bool multi_diameter = false)
{
    if (matrix.empty())
        return {};
    const auto *result = matrix.result(filament, nozzle);
    const wxString reason = grouping_compatibility_reason(matrix, filament, nozzle);
    if (result && result->diagnostics.size() == 1 &&
        result->diagnostics.front().reason == Slic3r::FilamentCompatibilityReason::NozzleVariantNotAllowed)
        return reason;
    if (multi_diameter)
        return wxString::Format(_L("Filament %s: %s"), wxString::Format("%02d", int(filament + 1)), reason);
    const wxString name = filament < names.size() ? from_u8(names[filament]) : wxString();
    wxString message = wxString::Format(_L("Filament %d (%s), nozzle %d:"), int(filament + 1), name, int(nozzle + 1));
    if (result)
        message += wxString::Format(" %g mm - %s", result->nozzle.diameter, grouping_flow_type(result->nozzle.volume_type));
    return message + "\n" + reason;
}

wxString grouping_no_candidate_error(const CompatibilityMatrix &matrix, const Slic3r::FilamentMapAutoInput &input,
                                     const std::vector<size_t> &required_filaments)
{
    if (matrix.empty())
        return {};
    if (!input.nozzle_compatibility.empty() &&
        std::none_of(input.nozzle_compatibility.begin(), input.nozzle_compatibility.end(), [](bool available) { return available; }))
        return _L("The current process layer heights are not compatible with any configured nozzle.");
    for (size_t filament : required_filaments) {
        bool has_candidate = false;
        for (size_t nozzle = 0; nozzle < input.nozzle_count; ++nozzle)
            if ((input.nozzle_compatibility.empty() ||
                 (nozzle < input.nozzle_compatibility.size() && input.nozzle_compatibility[nozzle])) &&
                grouping_can_use(matrix, filament, nozzle)) {
                has_candidate = true;
                break;
            }
        if (!has_candidate) {
            const wxString name = filament < input.filament_presets.size() ? from_u8(input.filament_presets[filament]) : wxString();
            wxString error = wxString::Format(
                _L("Cannot slice: filament %d (%s) has no usable nozzle. Change the nozzle specification or filament."),
                int(filament + 1), name);
            if (filament < matrix.filament_errors.size() && !matrix.filament_errors[filament].empty())
                error += "\n" + _L("Invalid filament compatibility configuration.") + "\n" + from_u8(matrix.filament_errors[filament]);
            else
                for (size_t nozzle = 0; nozzle < input.nozzle_count; ++nozzle)
                    if (grouping_status(matrix, filament, nozzle) == CompatibilityStatus::InvalidConfiguration) {
                        error += "\n" + grouping_compatibility_message(matrix, filament, nozzle, input.filament_presets);
                        break;
                    }
            return error;
        }
    }
    return {};
}

class FilamentGroupingCard final : public wxPanel
{
public:
    FilamentGroupingCard(wxWindow* parent, const wxColour& background, const wxColour& fill,
                         const wxColour& border)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxCLIP_CHILDREN)
        , m_background(background)
        , m_fill(fill)
        , m_border(border)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetBackgroundColour(m_background);
        Bind(wxEVT_PAINT, &FilamentGroupingCard::on_paint, this);
    }

    void set_drop_feedback(bool hovered, const wxColour &border = wxNullColour)
    {
        if (m_drop_hovered == hovered && m_drop_border == border)
            return;
        m_drop_hovered = hovered;
        m_drop_border = border;
        // Refresh() on wxMSW also invalidates child labels. Only the frame changes.
        const wxSize size = GetClientSize();
        const int edge = FromDIP(2);
        RefreshRect(wxRect(0, 0, size.x, edge), false);
        RefreshRect(wxRect(0, size.y - edge, size.x, edge), false);
        RefreshRect(wxRect(0, 0, edge, size.y), false);
        RefreshRect(wxRect(size.x - edge, 0, edge, size.y), false);
    }

private:
    void on_paint(wxPaintEvent&)
    {
        wxAutoBufferedPaintDC dc(this);
        const wxSize size = GetClientSize();
        dc.SetBackground(wxBrush(m_background));
        dc.Clear();

        wxGraphicsContext* gc = wxGraphicsContext::Create(dc);
        if (gc == nullptr)
            return;
        gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);

        const double border_width = m_drop_hovered ? 1.3 : 1.2;
        wxGraphicsPenInfo pen_info(m_drop_border.IsOk() ? m_drop_border : m_border,
                                   border_width,
                                   m_drop_hovered ? wxPENSTYLE_USER_DASH : wxPENSTYLE_SOLID);
        wxDash dashes[] = {static_cast<wxDash>(FromDIP(3)), static_cast<wxDash>(FromDIP(3))};
        if (m_drop_hovered)
            pen_info.Dashes(2, dashes).Cap(wxCAP_BUTT).Join(wxJOIN_ROUND);

        gc->SetPen(gc->CreatePen(pen_info));
        gc->SetBrush(wxBrush(m_fill));
        const double inset = border_width * 0.5;
        gc->DrawRoundedRectangle(inset, inset,
                                 std::max(0.0, static_cast<double>(size.GetWidth()) - border_width),
                                 std::max(0.0, static_cast<double>(size.GetHeight()) - border_width),
                                 FromDIP(4));
        delete gc;
    }

private:
    wxColour m_background;
    wxColour m_fill;
    wxColour m_border;
    wxColour m_drop_border;
    bool     m_drop_hovered {false};
};

class FilamentGroupingCardSection final : public wxPanel
{
public:
    FilamentGroupingCardSection(wxWindow* parent, const wxColour& colour, bool round_top, bool round_bottom)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxCLIP_CHILDREN)
        , m_colour(colour)
        , m_round_top(round_top)
        , m_round_bottom(round_bottom)
    {
        SetBackgroundColour(m_colour);
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, &FilamentGroupingCardSection::on_paint, this);
    }

private:
    void on_paint(wxPaintEvent&)
    {
        wxAutoBufferedPaintDC dc(this);
        const wxSize size = GetClientSize();
        dc.SetBackground(wxBrush(GetParent()->GetBackgroundColour()));
        dc.Clear();

        wxGraphicsContext* gc = wxGraphicsContext::Create(dc);
        if (gc == nullptr)
            return;
        gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
        gc->SetPen(*wxTRANSPARENT_PEN);
        gc->SetBrush(wxBrush(m_colour));

        const double width = static_cast<double>(size.GetWidth());
        const double height = static_cast<double>(size.GetHeight());
        const double radius = std::min<double>(FromDIP(4), std::min(width, height) * 0.5);
        if (m_round_top && m_round_bottom) {
            gc->DrawRoundedRectangle(0.0, 0.0, width, height, radius);
        } else if (m_round_top) {
            gc->DrawRoundedRectangle(0.0, 0.0, width, std::min(height, radius * 2.0), radius);
            if (height > radius)
                gc->DrawRectangle(0.0, radius, width, height - radius);
        } else if (m_round_bottom) {
            if (height > radius)
                gc->DrawRectangle(0.0, 0.0, width, height - radius);
            gc->DrawRoundedRectangle(0.0, std::max(0.0, height - radius * 2.0),
                                     width, std::min(height, radius * 2.0), radius);
        } else {
            gc->DrawRectangle(0.0, 0.0, width, height);
        }
        delete gc;
    }

private:
    wxColour m_colour;
    bool     m_round_top;
    bool     m_round_bottom;
};

class FilamentGroupingDialog final : public Slic3r::GUI::StyledDialog
{
public:
    explicit FilamentGroupingDialog(wxWindow* parent)
        : StyledDialog(parent, wxID_ANY, _L("Nozzle filament settings"), wxDefaultPosition, wxDefaultSize,
                       wxDEFAULT_DIALOG_STYLE | wxTAB_TRAVERSAL)
    {}

    Button* finish_layout(wxSizer* layout)
    {
        auto* confirm = AddConfirmFooter(*layout, _L("Confirm"));
        SetDialogContentSizer(layout, true);
        return confirm;
    }

private:
    void on_dpi_changed(const wxRect&) override { RefreshDialogChrome(); }
};

struct FilamentGroupingMetrics
{
    const wxWindow& dialog;
    double scale = 1.0;

    int dip(int value) const { return std::max(1, int(std::lround(dialog.FromDIP(value) * scale))); }
    wxFont font(const wxFont& base) const { return scale < 1.0 ? base.Scaled(float(scale)) : base; }
};

class FilamentGroupingNozzleSelector final : public wxPanel
{
public:
    FilamentGroupingNozzleSelector(wxWindow* parent, const FilamentGroupingMetrics& metrics, const wxString& value,
                                   const wxColour& background, const wxColour& border,
                                   const wxColour& text_colour)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE)
        , m_value(value)
        , m_background(background)
        , m_border(border)
        , m_text_colour(text_colour)
    {
        SetFont(metrics.font(Label::Body_13));
        const wxSize size(std::max(metrics.dip(86), GetTextExtent(m_value).GetWidth() + metrics.dip(20)), metrics.dip(28));
        SetMinSize(size);
        SetMaxSize(size);
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, &FilamentGroupingNozzleSelector::on_paint, this);
    }

    void set_dimmed(bool dimmed)
    {
        if (m_dimmed == dimmed)
            return;
        m_dimmed = dimmed;
        Refresh(false);
    }

private:
    void on_paint(wxPaintEvent&)
    {
        wxAutoBufferedPaintDC dc(this);
        const wxSize size = GetClientSize();
        dc.SetBackground(wxBrush(GetParent()->GetBackgroundColour()));
        dc.Clear();

        wxGraphicsContext* gc = wxGraphicsContext::Create(dc);
        if (gc != nullptr) {
            gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
            // Filled contours avoid half-pixel pen offsets at the client edges.
            const int radius = FromDIP(4);
            constexpr int inset = 1;
            gc->SetPen(*wxTRANSPARENT_PEN);
            gc->SetBrush(wxBrush(m_border));
            gc->DrawRoundedRectangle(0, 0, size.x, size.y, radius);
            gc->SetBrush(wxBrush(m_background));
            gc->DrawRoundedRectangle(inset, inset, std::max(0, size.x - 2 * inset),
                                     std::max(0, size.y - 2 * inset), std::max(0, radius - inset));
            delete gc;
        }

        dc.SetFont(GetFont());
        dc.SetTextForeground(m_dimmed ? wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT) : m_text_colour);
        dc.DrawLabel(m_value, wxRect(0, 0, size.GetWidth(), size.GetHeight()), wxALIGN_CENTER);
    }

private:
    wxString m_value;
    wxColour m_background;
    wxColour m_border;
    wxColour m_text_colour;
    bool     m_dimmed {false};
};

class FilamentGroupingChip final : public wxPanel
{
public:
    FilamentGroupingChip(wxWindow* parent, const FilamentGroupingMetrics& metrics,
                         size_t filament_id, const wxColour& colour, const wxString& material,
                         std::function<bool(FilamentGroupingChip*)> begin,
                         Slic3r::GUI::LocalDragHandler::Move move,
                         std::function<void(size_t, const wxPoint&, bool)> end)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition,
                  wxSize(metrics.dip(90), metrics.dip(49)), wxBORDER_NONE)
        , m_filament_id(filament_id)
        , m_colour(colour)
        , m_material(material)
    {
        const wxSize chip_size = GetSize();
        SetMinSize(chip_size);
        SetMaxSize(chip_size);
        SetFont(metrics.font(Label::Body_12));
        SetCursor(wxCursor(wxCURSOR_HAND));
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        //SetToolTip(wxString::Format("%d: %s", static_cast<int>(m_filament_id + 1), m_material));
        Bind(wxEVT_PAINT, &FilamentGroupingChip::on_paint, this);
        m_drag = std::make_unique<Slic3r::GUI::LocalDragHandler>(this,
            [this, begin = std::move(begin)] { return begin(this); },
            [this, on_move = std::move(move)](const wxPoint& position) {
                show_drag_preview(position);
                on_move(position);
            },
            [this, filament_id, end = std::move(end)](const wxPoint& position, bool dropped) {
                if (m_drag_preview) {
                    m_drag_preview->Hide();
                    delete m_drag_preview.get();
                }
                end(filament_id, position, dropped);
            });
    }

    void CancelDrag() { m_drag->Cancel(); }
    size_t filament_id() const { return m_filament_id; }

private:
    void on_paint(wxPaintEvent&)
    {
        wxAutoBufferedPaintDC dc(this);
        draw_chip(dc);
    }

    void show_drag_preview(const wxPoint& position)
    {
        if (!m_drag_preview) {
            wxBitmap bitmap;
            // draw_chip and the preview window both use client coordinates.
            const wxSize size = GetClientSize();
            if (!bitmap.CreateWithLogicalSize(size, GetContentScaleFactor()))
                return;
            wxMemoryDC dc(bitmap);
            draw_chip(dc);
            dc.SelectObject(wxNullBitmap);
            m_drag_preview = new Slic3r::GUI::LocalDragPreview(
                wxGetTopLevelParent(this), bitmap, size);
        }
        m_drag_preview->Follow(position);
    }

    void draw_chip(wxDC& dc)
    {
        const wxSize size = GetClientSize();
        dc.SetFont(GetFont());
        dc.SetBackground(wxBrush(GetParent()->GetBackgroundColour()));
        dc.Clear();
        const int perceived_brightness =
            (m_colour.Red() * 299 + m_colour.Green() * 587 + m_colour.Blue() * 114) / 1000;
        const bool light_background = perceived_brightness >= 150;
        const wxColour light_outline("#D5D9E1");
        const int outline_width = std::max(1, FromDIP(1));
        const int corner_radius = FromDIP(4);
        wxGraphicsContext* gc = wxGraphicsContext::CreateFromUnknownDC(dc);
        if (gc != nullptr) {
            gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
            gc->SetPen(*wxTRANSPARENT_PEN);
            gc->SetBrush(wxBrush(light_background ? light_outline : m_colour));
            gc->DrawRoundedRectangle(0.0, 0.0, size.GetWidth(), size.GetHeight(), corner_radius);
            if (light_background) {
                gc->SetBrush(wxBrush(m_colour));
                gc->DrawRoundedRectangle(
                    outline_width, outline_width,
                    std::max(0, size.GetWidth() - outline_width * 2),
                    std::max(0, size.GetHeight() - outline_width * 2),
                    std::max(0, corner_radius - outline_width));
            }
            delete gc;
        } else {
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(light_background ? light_outline : m_colour));
            dc.DrawRoundedRectangle(0, 0, size.GetWidth(), size.GetHeight(), corner_radius);
            if (light_background) {
                dc.SetBrush(wxBrush(m_colour));
                dc.DrawRoundedRectangle(
                    outline_width, outline_width,
                    std::max(0, size.GetWidth() - outline_width * 2),
                    std::max(0, size.GetHeight() - outline_width * 2),
                    std::max(0, corner_radius - outline_width));
            }
        }

        const wxColour foreground = light_background ? wxColour("#20242A") : *wxWHITE;
        const wxColour separator = light_background ? wxColour(32, 36, 42, 85)
                                                    : wxColour(255, 255, 255, 90);
        dc.SetTextForeground(foreground);
        const int number_height = size.GetHeight() * 20 / 49;
        dc.DrawLabel(wxString::Format("%d", static_cast<int>(m_filament_id + 1)),
                     wxRect(0, 0, size.GetWidth(), number_height), wxALIGN_CENTER);
        dc.SetPen(wxPen(separator, 1));
        dc.DrawLine(FromDIP(4), number_height, size.GetWidth() - FromDIP(4), number_height);
        const wxString material = wxControl::Ellipsize(m_material, dc, wxELLIPSIZE_END,
                                                        std::max(0, size.GetWidth() - FromDIP(6)));
        dc.DrawLabel(material, wxRect(0, number_height, size.GetWidth(), size.GetHeight() - number_height),
                     wxALIGN_CENTER);
    }

private:
    size_t                      m_filament_id;
    wxColour                    m_colour;
    wxString                    m_material;
    wxWeakRef<Slic3r::GUI::LocalDragPreview> m_drag_preview;
    // Destroy the handler first so cancellation clears the preview while alive.
    std::unique_ptr<Slic3r::GUI::LocalDragHandler> m_drag;
};

} // namespace

/*
FilamentButtonStateHandler
*/
FilamentButtonStateHandler::FilamentButtonStateHandler(wxWindow* owner)
	: owner_(owner)
{
	owner_->PushEventHandler(this);
}

FilamentButtonStateHandler::~FilamentButtonStateHandler() { owner_->RemoveEventHandler(this); }


void FilamentButtonStateHandler::update_binds()
{
	Bind(wxEVT_ENTER_WINDOW, &FilamentButtonStateHandler::changed, this);
	Bind(wxEVT_LEAVE_WINDOW, &FilamentButtonStateHandler::changed, this);
}


FilamentButtonStateHandler::FilamentButtonStateHandler(FilamentButtonStateHandler* parent, wxWindow* owner)
	: FilamentButtonStateHandler(owner)
{
	m_states = Normal;
}

void FilamentButtonStateHandler::changed(wxEvent& event)
{
	if (event.GetEventType() == wxEVT_ENTER_WINDOW)
	{
		m_states = Hover;
	}
	else if (event.GetEventType() == wxEVT_LEAVE_WINDOW)
	{
		m_states = Normal;
	}

	event.Skip();
	owner_->Refresh(false);
}

/*
FilamentButton
*/
BEGIN_EVENT_TABLE(FilamentButton, wxWindow)

EVT_LEFT_DOWN(FilamentButton::mouseDown)
EVT_LEFT_UP(FilamentButton::mouseReleased)
EVT_PAINT(FilamentButton::paintEvent)
EVT_SIZE(FilamentButton::OnSize)
EVT_MOTION(FilamentButton::OnMouseMove)
EVT_LEAVE_WINDOW(FilamentButton::OnMouseLeave)

END_EVENT_TABLE()

namespace {
constexpr int    FILAMENT_CARD_CONTENT_INSET_DIP = 2;
constexpr int    FILAMENT_CARD_ROW_GAP = 1;
// Geometry of the owner-drawn children inside the colour block, in DIP.
constexpr int    FILAMENT_BLOCK_PAD_DIP = 1;
constexpr double FILAMENT_INNER_PLATE_HEIGHT_RATIO = 0.90;
constexpr double FILAMENT_SYNC_PLATE_WIDTH_RATIO   = 0.47;
constexpr double FILAMENT_TOP_ROW_HEIGHT_RATIO     = 0.48;

std::pair<wxRect, wxRect> filament_card_rows(const wxWindow& card, const wxSize& size, int radius, int border_width)
{
    const int inset = std::max(1, static_cast<int>(std::ceil((radius + border_width) * 0.5)));
    const int row_gap = card.FromDIP(1);
    const int bottom_inset = card.FromDIP(2);
    const int usable_height = std::max(2, size.GetHeight() - inset - row_gap - bottom_inset);
    // The lower row needs extra space for the preset font's descenders.
    const int color_height = std::max(1, static_cast<int>(std::lround(usable_height * FILAMENT_TOP_ROW_HEIGHT_RATIO)));
    const int width = std::max(1, size.GetWidth() - 2 * inset);

    return {wxRect(inset, inset, width, color_height),
            wxRect(inset, inset + color_height + row_gap, width, usable_height - color_height)};
}

// Only the off-screen card bitmap needs manual scaling. A popup window
// adjusts its logical font to the destination monitor itself.
wxFont filament_bitmap_font(const wxWindow& window, const wxFont& font)
{
#ifdef __WXMSW__
    return font.Scaled(window.GetDPIScaleFactor());
#else
    wxUnusedVar(window);
    return font;
#endif
}

wxString fit_filament_row_text(const wxDC& dc, const wxString& text, int width)
{
    if (width <= 0)
        return {};
    const wxString label = wxControl::Ellipsize(text, dc, wxELLIPSIZE_END, width, wxELLIPSIZE_FLAGS_NONE);
    return dc.GetTextExtent(label).GetWidth() <= width ? label : wxString{};
}

const wxColour   FILAMENT_NOZZLE_WARNING_COLOR("#D01B1B");

void draw_filament_nozzle_warning(wxDC& dc, const wxRect& label_rect, int diameter)
{
    const double x = label_rect.x + (label_rect.width - diameter) / 2.0;
    const double y = label_rect.y + (label_rect.height - diameter) / 2.0;
    const double mark_width = diameter / 8.0;
    const double mark_x = x + (diameter - mark_width) / 2.0;

    auto* gc = dc.GetGraphicsContext();
    std::unique_ptr<wxGraphicsContext> native_context;
    if (gc == nullptr) {
        native_context.reset(wxGraphicsContext::CreateFromUnknownDC(dc));
        gc = native_context.get();
    }
    if (gc != nullptr) {
        gc->PushState();
        const bool offset_enabled = gc->OffsetEnabled();
        gc->DisableOffset();
        gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
        gc->SetPen(*wxTRANSPARENT_PEN);
        gc->SetBrush(wxBrush(FILAMENT_NOZZLE_WARNING_COLOR));
        gc->DrawEllipse(x, y, diameter, diameter);

        gc->SetBrush(*wxWHITE_BRUSH);
        gc->DrawRoundedRectangle(mark_x, y + diameter * 0.22, mark_width, diameter * 0.36, mark_width / 2.0);
        gc->DrawEllipse(mark_x, y + diameter * 0.67, mark_width, mark_width);
        gc->PopState();
        gc->EnableOffset(offset_enabled);
        return;
    }

    const int icon_x = static_cast<int>(std::lround(x));
    const int icon_y = static_cast<int>(std::lround(y));
    const int width = std::max(1, diameter / 8);
    const int center_x = icon_x + (diameter - width) / 2;
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.SetBrush(wxBrush(FILAMENT_NOZZLE_WARNING_COLOR));
    dc.DrawEllipse(icon_x, icon_y, diameter, diameter);
    dc.SetBrush(*wxWHITE_BRUSH);
    dc.DrawRoundedRectangle(center_x, icon_y + diameter / 5, width, diameter / 3, width / 2.0);
    dc.DrawEllipse(center_x, icon_y + 2 * diameter / 3, width, width);
}
} // namespace

FilamentButton::FilamentButton(wxWindow* parent,
	wxString text,
	const wxPoint& pos,
	const wxSize& size, long style) : m_state_handler(this)
{
	if (style & wxBORDER_NONE)
		m_border_width = 0;

	if (!text.IsEmpty())
	{
		m_label = text;
	}

	wxWindow::Create(parent, wxID_ANY, pos, size, style);
	m_state_handler.update_binds();

    // Use wxPanel instead of wxButton for reliable owner-draw on GTK/Linux
    m_child_button = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
#ifdef __WXMSW__
    // Both owner-drawn surfaces cover their client area. Erasing them first
    // exposes the default white background while adjacent cards are painting.
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    m_child_button->SetBackgroundStyle(wxBG_STYLE_PAINT);
#endif
    Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent& event) {
        Refresh(false);
        event.Skip();
    });
    m_child_button->Bind(wxEVT_PAINT, &FilamentButton::OnChildButtonPaint, this);
    m_child_button->Bind(wxEVT_LEFT_DOWN, &FilamentButton::OnChildButtonClick, this);
    m_child_button->Bind(wxEVT_ENTER_WINDOW, [this](wxMouseEvent& event) {
        set_top_hover_region(2);
        event.Skip();
    });
    m_child_button->Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent& event) {
        set_top_hover_region(0);
        event.Skip();
    });
    m_child_button->Bind(wxEVT_RIGHT_UP, [](wxMouseEvent& event) {
            // The overflow menu is available only through the "..." button.
            event.Skip(false);
        });
    // Load the bitmap (use this window so the icon is rasterized at the correct
    // per-monitor DPI; passing nullptr would use the primary monitor's scaling).
    m_bitmap = create_scaled_bitmap("switch_cfs_tip", this, 16);

    layout_child_windows();
}

void FilamentButton::enable_menu_button(bool enable)
{
    if (m_menu_area_enabled == enable)
        return;

    m_menu_area_enabled = enable;
    layout_child_windows();
    Refresh();
}

wxRect FilamentButton::menu_area_rect() const
{
    if (!m_menu_area_enabled)
        return wxRect();

    const wxSize size = GetSize();
    if (size.GetWidth() <= 0 || size.GetHeight() <= 0)
        return wxRect();

    const int w = std::max(1, size.GetWidth() / 4);
    return wxRect(size.GetWidth() - w, 0, w, size.GetHeight());
}

int FilamentButton::inner_plate_height() const
{
    const int h = GetSize().GetHeight();
    if (h <= 0)
        return 0;
    return std::max(1, static_cast<int>(std::lround(h * FILAMENT_INNER_PLATE_HEIGHT_RATIO)));
}

wxRect FilamentButton::menu_plate_rect() const
{
    wxRect plate = menu_area_rect();
    if (plate.IsEmpty())
        return wxRect();

    // Center the dots at the same height as the sync chip. The whole
    // right-hand quarter remains clickable for easier targeting.
    const int side = std::min(inner_plate_height(), plate.GetWidth());
    plate = wxRect(plate.GetLeft() + (plate.GetWidth() - side) / 2,
                   plate.GetTop() + (plate.GetHeight() - side) / 2,
                   side,
                   side);
    return side > 0 ? plate : wxRect();
}

void FilamentButton::OnSize(wxSizeEvent& event)
{
    layout_child_windows();
    event.Skip();
}

void FilamentButton::set_top_hover_region(int region)
{
    if (m_top_hover_region == region)
        return;

    m_top_hover_region = region;
    Refresh(false);
    if (m_child_button)
        m_child_button->Refresh(false);
}

wxRect FilamentButton::label_area_rect() const
{
    if (!m_menu_area_enabled)
        return wxRect();

    const wxSize size = GetSize();
    return wxRect(0, 0, std::max(1, size.GetWidth() / 4), size.GetHeight());
}

void FilamentButton::OnMouseMove(wxMouseEvent& event)
{
    if (m_menu_area_enabled) {
        const wxPoint point = event.GetPosition();
        if (menu_area_rect().Contains(point))
            set_top_hover_region(3);
        else if ((!m_nozzle_spec_action && !m_sync_box_filament) || label_area_rect().Contains(point))
            set_top_hover_region(1);
        else
            set_top_hover_region(0);
    }
    event.Skip();
}

void FilamentButton::OnMouseLeave(wxMouseEvent& event)
{
    if (m_menu_area_enabled) {
        // Entering the CFS child also emits LEAVE on this parent. Preserve the
        // child hover state instead of immediately clearing it.
        if (m_child_button && m_child_button->IsShown() &&
            m_child_button->GetScreenRect().Contains(wxGetMousePosition()))
            set_top_hover_region(2);
        else
            set_top_hover_region(0);
    }
    event.Skip();
}

void FilamentButton::layout_child_windows()
{
    const wxSize size = GetSize();
    if (size.GetWidth() <= 0 || size.GetHeight() <= 0)
        return;

    const int pad = FromDIP(FILAMENT_BLOCK_PAD_DIP);

    // The sync chip is centred in the upper half, but may move left enough to
    // keep the overflow chip clear on narrow filament blocks.
    const wxRect menu_plate = menu_plate_rect();
    const int content_right = menu_plate.IsEmpty() ? size.GetWidth() : menu_plate.GetLeft();

    if (m_child_button) {
        const int cfs_h = inner_plate_height();
        const int preferred_w = static_cast<int>(std::lround(size.GetWidth() * FILAMENT_SYNC_PLATE_WIDTH_RATIO));
        const int cfs_w = std::max(1, std::min(preferred_w, content_right - 2 * pad));
        int cfs_x = (size.GetWidth() - cfs_w) / 2;
        cfs_x     = std::min(cfs_x, content_right - pad - cfs_w);
        cfs_x     = std::max(cfs_x, pad);

        m_child_button->SetSize(wxSize(cfs_w, cfs_h));
        m_child_button->SetPosition(wxPoint(cfs_x, (size.GetHeight() - cfs_h) / 2));
    }
}

void FilamentButton::show_menu()
{
    FilamentItem* parentItem          = dynamic_cast<FilamentItem*>(GetParent());
    const int     filament_item_index = parentItem ? parentItem->index() : -1;

    const wxRect menu_rect = menu_area_rect();
    MaterialContextMenu menu(this, filament_item_index);
    const int selected = GetPopupMenuSelectionFromUser(menu, wxPoint(menu_rect.GetRight(), menu_rect.GetBottom()));
    menu.ExecuteSelection(selected);
}

// Sample the colour under the sync chip, including multi-colour boundaries
// and transparency checkerboards.
static wxBitmap frosted_filament_chip(FilamentButton* button, const wxColour& base, const wxRect& region)
{
    using namespace Slic3r::GUI::FilamentColorAppearance;
    const wxSize size = button->GetClientSize();
    if (size.x <= 0 || size.y <= 0 || region.IsEmpty()) return wxNullBitmap;
    Appearance appearance{{base.IsOk() ? base : *wxBLACK}, false};
    if (auto* item = dynamic_cast<FilamentItem*>(button->GetParent()))
        appearance = resolve(item->index(), base);
    const wxImage background = bitmap(appearance, size.x, size.y).ConvertToImage();
    if (!background.IsOk()) return wxNullBitmap;
    const wxImage blurred = background.Blur(std::max(1, button->FromDIP(2)));
    wxImage result(region.width, region.height);
    const double radius = std::max(1, button->FromDIP(2));
    for (int y = 0; y < region.height; ++y) {
        for (int x = 0; x < region.width; ++x) {
            const int sx = std::clamp(region.x + x, 0, size.x - 1);
            const int sy = std::clamp(region.y + y, 0, size.y - 1);
            const double dx = std::max(radius + 1 - (x + 0.5), std::max(x + 0.5 - (region.width - radius - 1), 0.0));
            const double dy = std::max(radius + 1 - (y + 0.5), std::max(y + 0.5 - (region.height - radius - 1), 0.0));
            const bool inside = x >= 1 && y >= 1 && x < region.width - 1 && y < region.height - 1 &&
                                dx * dx + dy * dy <= radius * radius;
            const auto channel = [inside](unsigned char original, unsigned char blur) {
                // A translucent neutral veil gives a subtle frosted finish.
                return inside ? static_cast<unsigned char>((blur * 82 + 128 * 18) / 100) : original;
            };
            result.SetRGB(x, y, channel(background.GetRed(sx, sy), blurred.GetRed(sx, sy)),
                          channel(background.GetGreen(sx, sy), blurred.GetGreen(sx, sy)),
                          channel(background.GetBlue(sx, sy), blurred.GetBlue(sx, sy)));
        }
    }
    return wxBitmap(result);
}

// All labels and icons on a card share one foreground derived from its
// complete appearance, including multi-colour stops and alpha compositing.
static wxColour filament_card_foreground(FilamentButton* button, const wxColour& base)
{
    using namespace Slic3r::GUI::FilamentColorAppearance;
    Appearance appearance{{base.IsOk() ? base : *wxBLACK}, false};
    if (auto* item = dynamic_cast<FilamentItem*>(button->GetParent()))
        appearance = resolve(item->index(), base);
    return foreground(appearance);
}

void FilamentButton::draw_menu_area(wxDC& dc)
{
    const wxRect plate = menu_plate_rect();
    if (plate.IsEmpty())
        return;

    std::unique_ptr<wxGraphicsContext> context;
    auto* gc = dc.GetGraphicsContext();
    if (!gc) {
        context.reset(wxGraphicsContext::CreateFromUnknownDC(dc));
        gc = context.get();
    }
    if (!gc)
        return;

    const bool hovered = IsEnabled() && m_top_hover_region == 3;
    const wxColour foreground = filament_card_foreground(this, m_back_color);
    const wxColour dots(foreground.Red(), foreground.Green(), foreground.Blue(), hovered ? 255 : 205);
    const int diameter = std::max(2, FromDIP(3));
    const int spacing = std::max(diameter + 1, FromDIP(5));
    const double size = diameter + (hovered ? 0.75 * FromDIP(1) : 0.0);
    const double left = plate.GetLeft() + (plate.GetWidth() - size) * 0.5;
    const double top = (GetClientSize().y - size) * 0.5;

    gc->PushState();
    gc->SetPen(*wxTRANSPARENT_PEN);
    gc->SetBrush(wxBrush(dots));
    for (int i = -1; i <= 1; ++i)
        gc->DrawEllipse(left + i * spacing, top, size, size);
    gc->PopState();
}

void FilamentButton::draw_row_feedback(wxDC& dc)
{
    const bool hovered = IsEnabled() && (m_menu_area_enabled ? m_top_hover_region == 1 :
        m_state_handler.states() == FilamentButtonStateHandler::Hover);
    const auto* item = m_menu_area_enabled ? nullptr : dynamic_cast<const FilamentItem*>(GetParent());
    const bool preset_list_open = item && item->is_preset_list_open();
    if (!hovered && !preset_list_open)
        return;

    const int stroke = preset_list_open ? FromDIP(1) : 1;
    wxRect border = m_menu_area_enabled && (m_sync_box_filament || m_nozzle_spec_action) ? label_area_rect() : GetClientRect();
    border.Deflate(stroke);
    if (border.IsEmpty())
        return;

    const wxColour colour = preset_list_open ? wxColour("#1FCA63") : filament_card_foreground(this, m_back_color);
    const int radius = m_menu_area_enabled ? FromDIP(2) : m_radius - m_border_width;
    dc.SetPen(wxPen(colour, stroke));
    dc.SetBrush(*wxTRANSPARENT_BRUSH);
    dc.DrawRoundedRectangle(border, preset_list_open ? FromDIP(4) : radius);
}

const wxColour& FilamentButton::child_background_colour() const
{
    // Per the design the inner blocks are a darkened shade of the filament colour
    // in both states, so the synced spool colour is not used as a separate fill.
    return m_back_color;
}

wxBrush FilamentButton::make_transparency_brush(int tile_dip) const
{
    int tile = FromDIP(tile_dip);
    if (tile < 2)
        tile = 2;
    const int S = tile * 2;
    wxBitmap bmp(S, S);
    wxMemoryDC mem(bmp);
    mem.SetBackground(*wxWHITE_BRUSH);
    mem.Clear();
    const wxColour c1(220, 220, 220);
    const wxColour c2(180, 180, 180);
    for (int y = 0; y < S; y += tile) {
        for (int x = 0; x < S; x += tile) {
            const bool pick1 = (((x / tile) + (y / tile)) % 2) == 0;
            mem.SetPen(wxPen(pick1 ? c1 : c2));
            mem.SetBrush(wxBrush(pick1 ? c1 : c2));
            mem.DrawRectangle(x, y, tile, tile);
        }
    }
    mem.SelectObject(wxNullBitmap);
    wxBrush brush(bmp);
    brush.SetStyle(wxBRUSHSTYLE_STIPPLE);
    return brush;
}

void FilamentButton::SetCornerRadius(double radius)
{
	this->m_radius = radius;
	Refresh();
}

void FilamentButton::SetBorderWidth(int width)
{
	m_border_width = width;
	Refresh();
}

void FilamentButton::SetColor(wxColour bk_color)
{
	this->m_back_color = bk_color;
	Refresh();
}

void FilamentButton::SetIcon(wxString dark_icon, wxString light_icon) { 
	// Keep the lower-row chevron compact; its click target remains the full row.
	m_dark_img  = ScalableBitmap(this, dark_icon.ToStdString(), 6);
    m_light_img = ScalableBitmap(this, light_icon.ToStdString(), 6);
    Refresh();
}

void FilamentButton::SetLabel(wxString lb)
{
    m_label = lb;
    Refresh(false);
}

wxString FilamentButton::getLabel() 
{ 
    return m_label;
}

void FilamentButton::SetLabelTopLeft(bool top_left)
{
    if (m_label_top_left == top_left)
        return;
    m_label_top_left = top_left;
    Refresh();
}

void FilamentButton::mouseDown(wxMouseEvent& event)
{
	// Clicks on the "..." area open the overflow menu instead of the block's own
	// action (colour dialog / preset list).
	if (menu_area_rect().Contains(event.GetPosition())) {
		show_menu();
		return;
	}

	event.Skip();
	if (!HasCapture())
		CaptureMouse();
    Refresh(false);
}

void FilamentButton::mouseReleased(wxMouseEvent& event)
{
	event.Skip();
	if (HasCapture())
		ReleaseMouse();
    Refresh(false);

	if (menu_area_rect().Contains(event.GetPosition()))
		return;

	if (wxRect({ 0, 0 }, GetSize()).Contains(event.GetPosition()))
	{
		wxCommandEvent event(wxEVT_BUTTON, GetId());
		event.SetEventObject(this);
		GetEventHandler()->ProcessEvent(event);
	}
}

void FilamentButton::eraseEvent(wxEraseEvent& evt)
{
#ifdef __WXMSW__
	wxDC* dc = evt.GetDC();
	wxSize size = GetSize();
	wxClientDC dc2(GetParent());
	dc->Blit({ 0, 0 }, size, &dc2, GetPosition());
#endif
}

void FilamentButton::update_child_button_size()
{
    layout_child_windows();

    m_bitmap = m_nozzle_spec_action ? wxNullBitmap : create_scaled_bitmap("switch_cfs_tip", this, 16);
    Refresh();      // 强制重绘
}

void FilamentButton::OnChildButtonClick(wxMouseEvent& event)
{
    if (m_nozzle_spec_action) {
        auto action = m_nozzle_spec_action;
        action();
        event.StopPropagation();
        return;
    }
    // Trigger the BoxColorPopPanel popup
    wxRect  buttonRect = this->GetScreenRect();
    wxPoint popupPosition(buttonRect.GetLeft(), buttonRect.GetBottom());

    FilamentItem* parentItem          = dynamic_cast<FilamentItem*>(GetParent());
    int           filament_item_index = -1;
    if (parentItem) {
        filament_item_index = parentItem->index();
    }

    Slic3r::GUI::BoxColorSelectPopupData* popup_data = new Slic3r::GUI::BoxColorSelectPopupData();
    popup_data->popup_position      = popupPosition;
    popup_data->filament_item_index = filament_item_index;

    wxCommandEvent tmp_event(Slic3r::GUI::EVT_ON_SHOW_BOX_COLOR_SELECTION, GetId());
    tmp_event.SetClientData(popup_data);
    wxPostEvent(Slic3r::GUI::wxGetApp().plater(), tmp_event);

    // Stop the event from propagating to the parent
    event.StopPropagation();
}

void FilamentButton::set_nozzle_specification(const wxString& label, const wxString& tooltip, std::function<void()> action)
{
    m_nozzle_spec_label = label;
    m_nozzle_spec_action = std::move(action);
    m_bitmap = wxNullBitmap;
    m_bitmap = m_nozzle_spec_action ? wxNullBitmap : create_scaled_bitmap("switch_cfs_tip", this, 16);
    m_child_button->Show(m_sync_box_filament || bool(m_nozzle_spec_action));
    layout_child_windows();
    m_child_button->Refresh();
    Refresh();
}

wxRect FilamentButton::nozzle_specification_rect() const
{
    return m_child_button->GetScreenRect();
}

void FilamentButton::OnChildButtonPaint(wxPaintEvent& event)
{
    wxPaintDC dc(m_child_button);
    const wxSize size = m_child_button->GetClientSize();

    const wxRect rect(wxPoint(0, 0), size);
    if (rect.IsEmpty()) return;
    const wxBitmap background = frosted_filament_chip(this, m_back_color, wxRect(m_child_button->GetPosition(), size));
    if (!background.IsOk()) return;
    const wxColour fg = filament_card_foreground(this, m_back_color);
    wxBitmap bmp;
#ifdef __WXOSX__
    if (!bmp.CreateWithDIPSize(size, m_child_button->GetContentScaleFactor()))
        return;
#else
    if (!bmp.Create(size.GetWidth(), size.GetHeight()))
        return;
#endif
    {
        wxMemoryDC mem(bmp);
        if (!mem.IsOk())
            return;

        mem.DrawBitmap(background, 0, 0);

        wxGCDC gdc(mem);
        if (m_top_hover_region == 2 && m_child_button->IsEnabled()) {
            wxRect border = rect;
            border.Deflate(1);
            if (!border.IsEmpty()) {
                gdc.SetPen(wxPen(fg, 1));
                gdc.SetBrush(*wxTRANSPARENT_BRUSH);
                gdc.DrawRoundedRectangle(border, FromDIP(2));
            }
        }

        gdc.SetFont(filament_bitmap_font(*this, label_font()));
        gdc.SetTextForeground(fg);
        const wxSize icon_size = m_bitmap.IsOk() ? m_bitmap.GetLogicalSize() : wxSize(0, 0);
        const int gap = m_bitmap.IsOk() ? FromDIP(3) : 0;
        const wxString label = fit_filament_row_text(gdc, m_nozzle_spec_action ? m_nozzle_spec_label : m_sync_filament_label,
            rect.GetWidth() - 2 * FromDIP(2) - icon_size.x - gap);
        const wxSize text_size = gdc.GetTextExtent(label);
        const int label_width = label.IsEmpty() ? 0 : text_size.x + gap;
        const int x = (rect.GetWidth() - label_width - icon_size.x) / 2;
        const int row_height = GetClientSize().y;
        const int chip_top = m_child_button->GetPosition().y;
        if (!label.IsEmpty())
            gdc.DrawText(label, x, (row_height - text_size.y) / 2 - chip_top);
        if (m_bitmap.IsOk()) {
            // Match the apparent weight of the black and white icons.
            const wxBitmap icon = TintBitmap(m_bitmap, fg, fg == *wxBLACK ? 0.70 : 1.0);
            gdc.DrawBitmap(icon, x + label_width, (row_height - icon_size.y) / 2 - chip_top, true);
        }

        // Destroy the graphics context before the memory DC releases its bitmap.
    }

    dc.DrawBitmap(bmp, 0, 0);
}

void FilamentButton::paintEvent(wxPaintEvent& evt)
{
	wxPaintDC dc(this);
	render(dc);
}

wxFont FilamentButton::label_font() const
{
    wxFont font = GetFont();
    font.SetPointSize((m_label_top_left ? Label::Body_12 : Label::Body_13).GetPointSize());
    font.SetStyle(wxFONTSTYLE_NORMAL);
    font.SetWeight(wxFONTWEIGHT_NORMAL);
    font.SetUnderlined(false);
    return font;
}

#ifdef __WXMSW__
void FilamentButton::set_sidebar_resizing(bool resizing)
{
    if (resizing)
        m_resize_bitmap.emplace();
    else
        m_resize_bitmap.reset();
}

void FilamentButton::Refresh(bool erase_background, const wxRect* rect)
{
    // A colour, label or hover change must be rendered even during a drag.
    if (m_resize_bitmap)
        *m_resize_bitmap = wxNullBitmap;
    wxWindow::Refresh(erase_background, rect);
}
#endif

void FilamentButton::render(wxDC& dc)
{
#ifdef __WXMSW__
	wxSize size = GetSize();
	if (size.x <= 0 || size.y <= 0)
		return;
    // Wrapping moves cards without changing the graphics on either button.
    if (m_resize_bitmap && m_resize_bitmap->IsOk() && m_resize_bitmap->GetSize() == size) {
        dc.DrawBitmap(*m_resize_bitmap, 0, 0);
        return;
    }
	wxMemoryDC memdc(&dc);
	if (!memdc.IsOk()) {
		doRender(dc);
		return;
	}
	wxBitmap bmp(size.x, size.y);
	memdc.SelectObject(bmp);
	//memdc.Blit({0, 0}, size, &dc, {0, 0});
	memdc.SetBackground(m_back_color);
	memdc.Clear();
	{
		wxGCDC dc2(memdc);
		doRender(dc2);
	}

	memdc.SelectObject(wxNullBitmap);
    if (m_resize_bitmap)
        *m_resize_bitmap = bmp;
	dc.DrawBitmap(bmp, 0, 0);
#elif defined(__APPLE__)
    wxSize size = GetSize();
    if (size.x <= 0 || size.y <= 0)
        return;

    wxBitmap bmp;
    if (!bmp.CreateWithDIPSize(size, GetContentScaleFactor())) {
        doRender(dc);
        return;
    }

    wxMemoryDC memdc(bmp);
    if (!memdc.IsOk()) {
        doRender(dc);
        return;
    }

    const wxColour background = m_back_color.IsOk() ? m_back_color : GetParent()->GetBackgroundColour();
    memdc.SetBackground(wxBrush(background));
    memdc.Clear();
    doRender(memdc);
    memdc.SelectObject(wxNullBitmap);
    dc.DrawBitmap(bmp, 0, 0);
#else
#ifdef __WXGTK__
    // Each row is an inset child window. Fill the pixels outside its rounded
    // face with the card colour instead of exposing the native GTK background.
    dc.SetBackground(wxBrush(m_back_color.IsOk() && m_back_color.Alpha() != 0 ? m_back_color : *wxWHITE));
    dc.Clear();
#endif
	doRender(dc);
#endif
}

void FilamentButton::update_sync_box_state(bool sync, const wxString& box_filament_name)
{
    const DM::Device device = DM::DataCenter::Ins().get_current_device_data();
    m_sync_box_filament = sync;
    // Auto-mapping shows the controls before its asynchronous result arrives.
    // Use the current source label throughout that pending state.
    m_sync_filament_label = box_filament_name.IsEmpty()
        ? default_filament_sync_label(device)
        : box_filament_name;

	if(!m_sync_box_filament) {
		m_child_button->SetBackgroundColour(*wxWHITE);
	}

    m_child_button->Show(m_sync_box_filament || bool(m_nozzle_spec_action));
    Refresh();
}

void FilamentButton::update_child_button_color(const wxColour& color)
{
	m_child_button->SetBackgroundColour(color);
	m_child_button->Refresh();
}
void FilamentButton::resetCFS(bool bCFS)
{
    if (bCFS)
        m_sync_filament_label = default_filament_sync_label(DM::DataCenter::Ins().get_current_device_data());
    m_child_button->Refresh();
}

void FilamentButton::doRender(wxDC& dc)
{
	wxSize size = GetSize();
	wxRect rc(0, 0, size.x, size.y);
    const bool transparent = m_back_color.IsOk() && m_back_color.Alpha() == 0;
    dc.SetPen(wxPen(transparent ? *wxWHITE : m_back_color, m_border_width));

	// Background brush: if m_back_color is fully transparent, fill with checkerboard (~10 DIP squares).
	if (m_back_color.IsOk() && m_back_color.Alpha() == 0)
		dc.SetBrush(make_transparency_brush(10));
	else
		dc.SetBrush(wxBrush(m_back_color));

	if (m_radius == 0 || (m_back_color .IsOk() && m_back_color.Alpha() == 0)) {
		dc.DrawRectangle(rc);
	}
	else {
		dc.DrawRoundedRectangle(rc, m_radius - m_border_width);
	}

	// Both halves use the same horizontal colour stops.
    auto* item = dynamic_cast<FilamentItem*>(GetParent());
    if (item != nullptr) {
        const auto appearance = Slic3r::GUI::FilamentColorAppearance::resolve(item->index(), m_back_color);
        if (appearance.special() && size.x > 0 && size.y > 0) {
            dc.DrawBitmap(Slic3r::GUI::FilamentColorAppearance::bitmap(appearance, size.x, size.y), 0, 0);
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            if (m_radius == 0 || m_back_color.Alpha() == 0)
                dc.DrawRectangle(rc);
            else
                dc.DrawRoundedRectangle(rc, m_radius - m_border_width);
        }
    }

    draw_row_feedback(dc);

    const wxColour foreground = transparent ? *wxBLACK : filament_card_foreground(this, m_back_color);
    dc.SetTextForeground(foreground);
    dc.SetFont(filament_bitmap_font(*this, label_font()));

    wxRect label_rect = m_label_top_left ? label_area_rect() : rc;
    if (m_dark_img.bmp().IsOk() && m_light_img.bmp().IsOk()) {
        const wxBitmap& icon = foreground == *wxBLACK ? m_dark_img.bmp() : m_light_img.bmp();
        const wxSize icon_size = icon.GetLogicalSize();
        const int inset = FromDIP(5);
        const int icon_x = rc.GetWidth() - inset - icon_size.x;
        label_rect.Deflate(inset, 0);
        label_rect.SetWidth(std::max(0, icon_x - FromDIP(3) - label_rect.GetLeft()));
        dc.DrawBitmap(icon, icon_x, (rc.GetHeight() - icon_size.y) / 2, true);
    }
    const wxString label = fit_filament_row_text(dc, m_label, label_rect.GetWidth());
    if (m_label_top_left && item != nullptr && item->has_nozzle_compatibility_warning()) {
        const wxRect label_rect = label_area_rect();
        const int diameter = std::min({FromDIP(16), label_rect.width - FromDIP(2), label_rect.height - FromDIP(2)});
        if (diameter > 0)
            draw_filament_nozzle_warning(dc, label_rect, diameter);
    } else if (!label.IsEmpty()) {
        dc.DrawLabel(label, label_rect, wxALIGN_CENTER);
    }
    draw_menu_area(dc);

    m_child_button->Show(m_sync_box_filament || bool(m_nozzle_spec_action));
}

/*
* FilamentPopPanel
*/

 FilamentPopPanel::FilamentPopPanel(wxWindow* parent, int index)
	: PopupWindow(parent, wxBORDER_SIMPLE  | wxPU_CONTAINS_CONTROLS)
{
    Freeze();

	int em = 1;
    m_index = index;
	
    m_bg_color = wxColour(255, 255, 255); // 背景色统一
	this->SetBackgroundColour(m_bg_color);

	m_sizer_main = new wxBoxSizer(wxHORIZONTAL);
	{
	        m_filamentCombox = new Slic3r::GUI::PlaterPresetComboBox(this, Slic3r::Preset::TYPE_FILAMENT);
	        // Push the list clear of the block instead of butting it right against
	        // the anchor, otherwise it clips the lower half by a few pixels.
	        m_filamentCombox->GetDropDown().setDrapDownGap(FromDIP(FILAMENT_LIST_GAP_DIP));
            m_filamentCombox->EnableAutoPopupDirection(false);
	        m_filamentCombox->set_filament_idx(index);
	        //m_filamentCombox->SetMaxSize(wxSize(FromDIP(200), -1));
	        m_filamentCombox->update();
        m_filamentCombox->clr_picker->Hide();
        m_filamentCombox->Bind(wxEVT_RIGHT_UP, [](wxMouseEvent& event) {
            // The overflow menu is available only through the "..." button.
            event.Skip(false);
        });

        m_filamentCombox->setSelectedItemCb([&](int selectedItem) -> void { 
            if (m_pFilamentItem != nullptr) {
                m_pFilamentItem->resetCFS(true);
                }
            });
        m_filamentCombox->Bind(wxEVT_LEFT_DCLICK, [](wxMouseEvent& e) {
            e.Skip(false); 
        });
			// filament combox
	        wxSizerItem* item = m_sizer_main->Add(m_filamentCombox, 1, wxEXPAND);
	        m_filamentCombox->SetMinSize(wxSize(FromDIP(40), FromDIP(FILAMENT_LIST_ANCHOR_HEIGHT_DIP)));
	        m_filamentCombox->SetMaxSize(wxSize(-1, FromDIP(FILAMENT_LIST_ANCHOR_HEIGHT_DIP)));
	        m_sizer_main->SetItemMinSize(m_filamentCombox, wxSize(FromDIP(40), FromDIP(FILAMENT_LIST_ANCHOR_HEIGHT_DIP)));
	        item->SetProportion(1);

	}
    Slic3r::GUI::wxGetApp().UpdateDarkUIWin(this);
		SetSizer(m_sizer_main);
		Layout();

		Thaw();
	}

FilamentPopPanel::~FilamentPopPanel() {}

void FilamentPopPanel::Dismiss()
{
    // This panel is never shown; closing means closing the preset list.
    if (m_filamentCombox && m_filamentCombox->is_drop_down())
        ComboBox::DismissActiveDropDown();
}

	void FilamentPopPanel::sys_color_changed()
	{
		m_filamentCombox->sys_color_changed();
	}

    void FilamentPopPanel::msw_rescale(wxWindow* dpi_reference)
    {
        Freeze();

        Slic3r::GUI::wxGetApp().UpdateDarkUIWin(this);

        wxWindow* reference = dpi_reference ? dpi_reference : static_cast<wxWindow*>(this);
        if (m_filamentCombox) {
            m_filamentCombox->msw_rescale();
            m_filamentCombox->SetMinSize(wxSize(wxWindow::FromDIP(40, reference),
                                                wxWindow::FromDIP(FILAMENT_LIST_ANCHOR_HEIGHT_DIP, reference)));
            m_filamentCombox->SetMaxSize(wxSize(-1, wxWindow::FromDIP(FILAMENT_LIST_ANCHOR_HEIGHT_DIP, reference)));
            m_filamentCombox->GetDropDown().setDrapDownGap(wxWindow::FromDIP(FILAMENT_LIST_GAP_DIP, reference));
            if (m_sizer_main)
                m_sizer_main->SetItemMinSize(
                    m_filamentCombox,
                    wxSize(wxWindow::FromDIP(40, reference),
                           wxWindow::FromDIP(FILAMENT_LIST_ANCHOR_HEIGHT_DIP, reference)));
        }

        Layout();
        InvalidateBestSize();
        Thaw();
    }

void FilamentPopPanel::PopupPresetList()
{
    if (!m_filamentCombox)
        return;

    // This panel stays hidden for its whole lifetime, so use the visible
    // filament block as the DPI authority on every open.
    wxWindow* reference = m_pFilamentItem ? static_cast<wxWindow*>(m_pFilamentItem)
                                          : static_cast<wxWindow*>(this);
    // msw_rescale() refreshes the bound-device entries once through the combo.
    msw_rescale(reference);

    // Give the (never shown) panel a sane size so the hosted combobox gets laid
    // out; the list itself is placed via SetDropDownAnchor(), not from here.
    SetSize(wxSize(wxWindow::FromDIP(FILAMENT_LIST_WIDTH_DIP, reference),
                   wxWindow::FromDIP(FILAMENT_LIST_ANCHOR_HEIGHT_DIP, reference)));
    Layout();
    m_filamentCombox->ForceDropdownOpen();
    auto* bundle = Slic3r::GUI::wxGetApp().preset_bundle;
    auto* plater = Slic3r::GUI::wxGetApp().plater();
    if (bundle && plater && Slic3r::multi_nozzle_diameter_mode_enabled(bundle->project_config)) {
        if (auto* objects = plater->sidebar().obj_list()) {
            const wxWeakRef<Slic3r::GUI::PlaterPresetComboBox> combo(m_filamentCombox);
            objects->request_bound_device_nozzles_for_filament_menu([combo] {
                if (combo && combo->is_drop_down())
                    combo->update();
            });
        }
    }
}

/*
FilamentItem
*/

BEGIN_EVENT_TABLE(FilamentItem, wxPanel)
EVT_PAINT(FilamentItem::paintEvent)
END_EVENT_TABLE()
 
FilamentItem::FilamentItem(wxWindow* parent, const Data& data, const wxSize& size/*=wxSize(100, 42)*/)
{
    m_data = data;

    m_preset_bundle = Slic3r::GUI::wxGetApp().preset_bundle;
    std::string filament_type;
    // Defensive: determine a safe preset name before lookup.
    std::string preset_name;
    const size_t preset_count = m_preset_bundle->filament_presets.size();
    if (m_data.index < preset_count) {
        preset_name = m_preset_bundle->filament_presets[m_data.index];
    } else {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__
            << ": index " << m_data.index
            << " out of bounds (size " << preset_count
            << "), falling back to selected filament '"
            << m_preset_bundle->filaments.get_selected_preset_name() << "'";
        preset_name = m_preset_bundle->filaments.get_selected_preset_name();
    }

    Slic3r::Preset* preset = m_preset_bundle->filaments.find_preset(preset_name);
    if (!preset) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__
            << ": preset '" << preset_name << "' not found; using 'Default Filament'";
        preset = m_preset_bundle->filaments.find_preset("Default Filament");
    }
    if (preset) {
        filament_type = preset_display_name_for_filament(*preset);
    } else {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": 'Default Filament' preset not found; using generic label";
        filament_type = "Filament"; // final fallback label
    }

    std::string filament_color = m_preset_bundle->project_config.opt_string("filament_colour", (unsigned int) m_data.index);
    m_bk_color                 = Slic3r::GUI::FilamentColorAppearance::parse(filament_color);

	m_small_state = data.small_state;
	wxSize sz(size);
	if (m_small_state)
		sz.SetWidth(sz.GetWidth() / 2);

	wxPanel::Create(parent, wxID_ANY, wxDefaultPosition, sz, 0);
    SetBackgroundStyle(wxBG_STYLE_PAINT);

    const auto [color_row, preset_row] = filament_card_rows(*this, sz, m_radius, m_border_width);

	m_sizer = new wxBoxSizer(wxVERTICAL);

    auto suppress_popup_release = std::make_shared<bool>(false);

	{//color btn
		// Two-digit index per the design: 1 -> "01".
		m_btn_color = new FilamentButton(this, wxString::Format("%02d", data.index + 1), color_row.GetPosition(), color_row.GetSize());
		m_btn_color->SetCornerRadius(this->m_radius);
		m_btn_color->SetColor(m_bk_color);
		// Number goes to the top-left corner; the CFS block is centred and the
		// overflow menu takes the top-right corner.
		m_btn_color->SetLabelTopLeft(true);
		m_btn_color->enable_menu_button(true);
        //InitContextMenu();
        m_btn_color->Bind(wxEVT_RIGHT_UP, [](wxMouseEvent& event) {
            // The overflow menu is available only through the "..." button.
            event.Skip(false);
        });


		m_btn_color->Bind(wxEVT_BUTTON, [this](wxEvent&) {
            auto apply_color = [this](const std::vector<wxColour>& selected_colors, bool is_gradient) {
                if (selected_colors.empty() || !selected_colors.front().IsOk()) return;
                const wxColour& selected_color = selected_colors.front();
                Slic3r::DynamicPrintConfig* cfg = &Slic3r::GUI::wxGetApp().preset_bundle->project_config;
                auto* option = cfg->option<Slic3r::ConfigOptionStrings>("filament_colour");
                if (option == nullptr || m_data.index >= option->values.size()) return;

                auto* colors = static_cast<Slic3r::ConfigOptionStrings*>(option->clone());
                colors->values[m_data.index] = Slic3r::GUI::FilamentColorAppearance::format_hex(selected_color).ToStdString();
                auto* multi = static_cast<Slic3r::ConfigOptionStrings*>(cfg->option("filament_multi_colour")->clone());
                auto* types = static_cast<Slic3r::ConfigOptionStrings*>(cfg->option("filament_colour_type")->clone());
                multi->values.resize(std::max(multi->values.size(), size_t(m_data.index + 1)));
                types->values.resize(std::max(types->values.size(), size_t(m_data.index + 1)), "1");
                std::string serialized;
                for (const auto& color : selected_colors) {
                    if (!serialized.empty()) serialized += ' ';
                    serialized += Slic3r::GUI::FilamentColorAppearance::format_hex(color).ToStdString();
                }
                multi->values[m_data.index] = serialized;
                types->values[m_data.index] = is_gradient ? "0" : "1";
                Slic3r::DynamicPrintConfig cfg_new = *cfg;
                cfg_new.set_key_value("filament_colour", colors);
                cfg_new.set_key_value("filament_multi_colour", multi);
                cfg_new.set_key_value("filament_colour_type", types);
                cfg->apply(cfg_new);
                Slic3r::GUI::wxGetApp().plater()->update_project_dirty_from_presets();
                Slic3r::GUI::wxGetApp().preset_bundle->export_selections(*Slic3r::GUI::wxGetApp().app_config);
                Slic3r::GUI::wxGetApp().plater()->on_config_change(cfg_new);
                Slic3r::GUI::wxGetApp().plater()->reset_scene_filament_source_snapshot();

                m_bk_color = selected_color;
                m_btn_color->SetColor(m_bk_color);
                m_btn_param_list->SetColor(m_bk_color);

                auto* changed = new wxCommandEvent(Slic3r::GUI::EVT_FILAMENT_COLOR_CHANGED);
                changed->SetInt(m_data.index);
                wxQueueEvent(Slic3r::GUI::wxGetApp().plater(), changed);
            };

            const Slic3r::Preset* selected_preset = nullptr;
            if (m_data.index < m_preset_bundle->filament_presets.size())
                selected_preset = m_preset_bundle->filaments.find_preset(
                    m_preset_bundle->filament_presets[m_data.index]);

            // Presence in Creality's official color table is the source of truth. This also
            // supports user presets inherited from an official Creality filament preset.
            if (selected_preset != nullptr && !selected_preset->filament_id.empty()) {
                const auto current_appearance =
                    Slic3r::GUI::FilamentColorAppearance::resolve(m_data.index, m_bk_color);
                Slic3r::GUI::OfficialFilamentColorDialog official_dialog(
                    this, selected_preset->filament_id, m_bk_color,
                    Slic3r::GUI::from_u8(preset_display_name_for_filament(*selected_preset)),
                    current_appearance.colors, current_appearance.gradient);
                if (official_dialog.IsDataLoaded()) {
                    if (official_dialog.ShowModal() == wxID_OK)
                        apply_color(official_dialog.GetSelectedColours(), official_dialog.IsSelectedGradient());
                    Refresh();
                    return;
                }
            }

			wxColourData color_data;
            color_data.SetColour(m_bk_color);
            color_data.SetChooseFull(true);
            color_data.SetChooseAlpha(false);

			std::vector<std::string> custom_colors = Slic3r::GUI::wxGetApp().app_config->get_custom_color_from_config();
            for (size_t i = 0; i < custom_colors.size() && i < CUSTOM_COLOR_COUNT; ++i)
                color_data.SetCustomColour(static_cast<int>(i), string_to_wxColor(custom_colors[i]));

			wxColourDialog dialog(Slic3r::GUI::wxGetApp().plater(), &color_data);
            dialog.Center();
            dialog.SetTitle(_L("Please choose the filament colour"));
			if (dialog.ShowModal() == wxID_OK) {
				color_data = dialog.GetColourData();
                custom_colors.resize(CUSTOM_COLOR_COUNT);
                for (int i = 0; i < CUSTOM_COLOR_COUNT; ++i)
                    custom_colors[i] = color_to_string(color_data.GetCustomColour(i));
                Slic3r::GUI::wxGetApp().app_config->save_custom_color_to_config(custom_colors);
                apply_color({color_data.GetColour()}, false);
			}

			Refresh();
		});
	}

	{//param btn
        m_btn_param_list = new FilamentButton(this, wxString(filament_type), preset_row.GetPosition(), preset_row.GetSize());
        m_btn_param_list->SetToolTip(wxString(filament_type));
		m_btn_param_list->SetCornerRadius(this->m_radius);
		m_btn_param_list->SetColor(m_bk_color);
        m_btn_param_list->SetIcon("downBtn_black", "downBtn_white");
        m_btn_param_list->Bind(wxEVT_LEFT_UP, [this, suppress_popup_release](wxMouseEvent& event) {
            if (*suppress_popup_release) {
                *suppress_popup_release = false;
                if (m_btn_param_list->HasCapture())
                    m_btn_param_list->ReleaseMouse();
                return;
            }
            event.Skip();
        });
        m_btn_param_list->Bind(wxEVT_LEAVE_WINDOW, [suppress_popup_release](wxMouseEvent& event) {
            // Releasing outside the anchor must not suppress a later click.
            *suppress_popup_release = false;
            event.Skip();
        });

        m_btn_param_list->Bind(wxEVT_RIGHT_UP, [](wxMouseEvent& event) {
            // The overflow menu is available only through the "..." button.
            event.Skip(false);
        });

			// Clicking the lower half opens the preset list directly.
			m_btn_param_list->Bind(wxEVT_BUTTON, [this, suppress_popup_release](wxEvent& e) {
                const bool list_shown = is_preset_list_open();
                // A press on the anchor already dismissed the dropdown.
                // Consume its release regardless of how long the mouse was held.
                if (*suppress_popup_release) {
                    *suppress_popup_release = false;
                    return;
                }

                if (list_shown) {
                    ComboBox::DismissActiveDropDown();
                } else if (m_popPanel && m_popPanel->m_filamentCombox) {
                    layout_filament_popup(this, m_popPanel, false);
                    m_popPanel->m_filamentCombox->SetFont(m_btn_param_list->label_font());
                    m_popPanel->PopupPresetList();
                }

			});
	}


	this->SetSizer(m_sizer);
	m_sizer->Layout();
	//m_sizer->Fit(this);

	m_popPanel = new FilamentPopPanel(this, data.index);
    m_popPanel->setFilamentItem(this);
    if (m_popPanel->m_filamentCombox) {
        m_popPanel->m_filamentCombox->Bind(wxEVT_COMBOBOX_DROPDOWN, [this](wxCommandEvent& e) {
            m_btn_param_list->SetIcon("upBtn_black", "upBtn_white");
            e.Skip();
        });
        m_popPanel->m_filamentCombox->Bind(wxEVT_COMBOBOX_CLOSEUP, [this, suppress_popup_release](wxCommandEvent& e) {
            e.Skip();
            *suppress_popup_release = wxGetMouseState().LeftIsDown() &&
                m_btn_param_list->GetScreenRect().Contains(wxGetMousePosition());
            m_btn_param_list->SetIcon("downBtn_black", "downBtn_white");
            m_btn_param_list->Refresh();
        });
    }

    Bind(wxEVT_SIZE, [this](wxSizeEvent& event) {
        update_button_size();
        event.Skip();
    });

	//update filament type.
	m_popPanel->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& e) { 
		Slic3r::GUI::wxGetApp().sidebar().GetEventHandler()->ProcessEvent(e);
		});

    update_nozzle_specification();
}

FilamentItem::~FilamentItem()
{
    if (m_nozzle_spec_popup)
        m_nozzle_spec_popup->Dismiss();
    if (m_popPanel) {
        m_popPanel->Dismiss();
        m_popPanel->Destroy();
        m_popPanel = nullptr;
    }
}

FilamentSyncLabels FilamentSyncLabels::selected(const DM::Device& device, const wxString& slot)
{
    // RACK030 has four visible positions but the print dialog expects EXT.
    return {slot, !slot.empty() && is_f030_rack_mode(device) ? wxString("EXT") : slot};
}

FilamentSyncLabels FilamentSyncLabels::automatic(const DM::Device& device, int box_id, int material_id, bool cfs_mini)
{
    if (cfs_mini && box_id == 5)
        return {"CFS", "CFS"};
    return selected(device, wxString::Format("%d%c", box_id, 'A' + material_id % 4));
}

void FilamentItem::update_box_sync_state(bool sync, const wxString& box_filament_name)
{
    apply_box_sync_labels(sync, {box_filament_name, box_filament_name});
}

void FilamentItem::apply_box_sync_labels(bool sync, const FilamentSyncLabels& labels)
{
    if (m_btn_color) {
        m_btn_color->update_sync_box_state(sync, labels.display);
        m_data.box_filament_name = labels.mapping.ToStdString();
    }
}


void FilamentItem::update_box_sync_color(const std::string& sync_color)
{
	if(m_btn_color)
	{
		m_btn_color->update_child_button_color(RemotePrint::Utils::hex_string_to_wxcolour(sync_color));
	}

}
void FilamentItem::resetCFS(bool bCFS)
{
    if (m_btn_color)
        m_btn_color->resetCFS(bCFS);
}

void FilamentItem::edit_preset()
{
    if (!m_popPanel || !m_popPanel->m_filamentCombox)
        return;

    // The preset list would stay on top of the settings dialog, so close it first.
    m_popPanel->Dismiss();

    Slic3r::GUI::wxGetApp().sidebar().set_edit_filament(-1);
    if (m_popPanel->m_filamentCombox->switch_to_tab())
        Slic3r::GUI::wxGetApp().sidebar().set_edit_filament(m_data.index);
}


bool FilamentItem::to_small(bool bSmall /*= true*/)
{
    if (m_small_state == bSmall)
        return false;
    m_small_state = bSmall;
    update_nozzle_specification();
    Refresh();
    return true;
}

void FilamentItem::set_checked(bool checked /*= true*/)
{
	m_checked_state = checked;
	this->Refresh(false);
}

bool FilamentItem::is_checked()
{
	return m_checked_state;
}

void FilamentItem::set_nozzle_compatibility_warning(const wxString& warning)
{
    if (warning == m_nozzle_compatibility_warning)
        return;

    m_nozzle_compatibility_warning = warning;
    SetToolTip(warning);
    m_btn_color->SetToolTip(warning);
    m_btn_param_list->SetToolTip(warning.empty() ? m_filament_tooltip : warning);
    Refresh(false);
}

void FilamentItem::set_filament_tooltip(const wxString& text)
{
    m_filament_tooltip = text;
    m_btn_param_list->SetToolTip(has_nozzle_compatibility_warning() ? m_nozzle_compatibility_warning : text);
}

void FilamentItem::update_nozzle_specification()
{
    if (m_nozzle_spec_popup)
        m_nozzle_spec_popup->Dismiss();

    const bool show_spec = filament_multi_diameter_mode_enabled(m_preset_bundle);
    const auto status = supports_filament_nozzle_compatibility_warning(m_preset_bundle)
        ? filament_nozzle_status(*m_preset_bundle, size_t(m_data.index), show_spec)
        : FilamentNozzleStatus{};
    set_nozzle_compatibility_warning(status.warning);
    if (show_spec) {
        wxString label = "--";
        wxString tooltip = _L("Choose a nozzle specification installed on this printer and supported by this filament.");
        if (status.binding) {
            const auto& selected = *status.binding;
            const char* suffix = " Std";
            switch (selected.nozzle_volume_type) {
            case Slic3r::nvtHighFlow: suffix = " HF"; break;
            case Slic3r::nvtHybrid: suffix = " Hybrid"; break;
            case Slic3r::nvtTPUHighFlow: suffix = "-HF"; break;
            default: break;
            }
            label = wxString::Format("%g", selected.nozzle_diameter) + wxString::FromUTF8(suffix);
            tooltip = filament_nozzle_specification_label(selected) + "\n" + tooltip;
        }
        if (!status.warning.empty())
            tooltip = status.warning + "\n" + tooltip;
        m_btn_color->set_nozzle_specification(label, tooltip, [this] { show_nozzle_specification_menu(); });
    } else {
        m_btn_color->set_nozzle_specification(wxEmptyString, wxEmptyString, {});
    }
    update_button_size();
}

void FilamentItem::show_nozzle_specification_menu()
{
    auto *plater = Slic3r::GUI::wxGetApp().plater();
    if (!filament_multi_diameter_mode_enabled(m_preset_bundle) || plater == nullptr ||
        plater->only_gcode_mode() || plater->using_exported_file() || m_data.index < 0 ||
        size_t(m_data.index) >= m_preset_bundle->filament_presets.size())
        return;
    try {
        const size_t slot = size_t(m_data.index);
        const std::string material = m_preset_bundle->filament_presets[slot];
        const std::string printer = m_preset_bundle->printers.get_selected_preset_name();
        const auto before = m_preset_bundle->get_selected_filament_nozzle_variant(slot);
        const auto choices = m_preset_bundle->get_filament_nozzle_variant_choices(slot);
        if (m_popPanel != nullptr)
            m_popPanel->Dismiss();
        if (m_nozzle_spec_popup)
            m_nozzle_spec_popup->Dismiss();
        if (choices.empty()) {
            wxMenu menu;
            menu.Append(wxID_ANY, _L("No available specification. Change the installed nozzle or filament."))->Enable(false);
            m_btn_color->GetPopupMenuSelectionFromUser(menu, wxPoint(0, m_btn_color->GetSize().y));
            return;
        }
        auto pick = [slot, material, printer, before](Slic3r::NozzleVariantInfo selected) {
            // A successful change may recreate these cards. Apply after the popup
            // closes, without retaining this window in the queued callback.
            Slic3r::GUI::wxGetApp().CallAfter([slot, material, printer, before, selected] {
                auto *bundle = Slic3r::GUI::wxGetApp().preset_bundle;
                auto *plater = Slic3r::GUI::wxGetApp().plater();
                if (!filament_multi_diameter_mode_enabled(bundle) || plater == nullptr ||
                    plater->only_gcode_mode() || plater->using_exported_file() ||
                    slot >= bundle->filament_presets.size() || bundle->filament_presets[slot] != material ||
                    bundle->printers.get_selected_preset_name() != printer)
                    return;
                try {
                    const auto current = bundle->get_selected_filament_nozzle_variant(slot);
                    if (std::abs(current.nozzle_diameter - before.nozzle_diameter) >= 1e-6 ||
                        current.nozzle_volume_type != before.nozzle_volume_type)
                        return;
                    plater->set_filament_nozzle_variant(slot, selected);
                } catch (const Slic3r::ConfigurationError &error) {
                    Slic3r::GUI::MessageDialog(plater, from_u8(error.what()), _L("Error"), wxOK | wxICON_ERROR).ShowModal();
                }
            });
        };
        auto *popup = new FilamentNozzleSpecPopup(this, choices, before, std::move(pick));
        m_nozzle_spec_popup = popup;
        popup->SetFont(m_btn_color->label_font());
        popup->show_at(m_btn_color->nozzle_specification_rect());
    } catch (const Slic3r::ConfigurationError &error) {
        Slic3r::GUI::MessageDialog(plater, from_u8(error.what()), _L("Error"), wxOK | wxICON_ERROR).ShowModal();
    }
}

void FilamentItem::update_bk_color(const std::string& bk_color)
{
    // get current color
    Slic3r::DynamicPrintConfig* cfg    = &Slic3r::GUI::wxGetApp().preset_bundle->project_config;
    auto                        colors = static_cast<Slic3r::ConfigOptionStrings*>(cfg->option("filament_colour")->clone());
    if(m_data.index >= colors->values.size())
        return;

    colors->values[m_data.index]       = bk_color;
    Slic3r::DynamicPrintConfig cfg_new = *cfg;
    cfg_new.set_key_value("filament_colour", colors);

    cfg->apply(cfg_new);
    Slic3r::GUI::wxGetApp().plater()->update_project_dirty_from_presets();
    Slic3r::GUI::wxGetApp().preset_bundle->export_selections(*Slic3r::GUI::wxGetApp().app_config);
    // update();
    Slic3r::GUI::wxGetApp().plater()->on_config_change(cfg_new);

    m_bk_color = RemotePrint::Utils::hex_string_to_wxcolour(bk_color);
    m_btn_color->SetColor(m_bk_color);
    m_btn_param_list->SetColor(m_bk_color);

	// if(m_sync_box_filament && m_btn_box_filament != nullptr) {
	// 	m_btn_box_filament->SetColor(m_bk_color);
	// }

    wxCommandEvent* evt = new wxCommandEvent(Slic3r::GUI::EVT_FILAMENT_COLOR_CHANGED);
    evt->SetInt(m_data.index);
    wxQueueEvent(Slic3r::GUI::wxGetApp().plater(), evt);
}

std::string FilamentItem::set_filament_selection(const wxString& filament_name, bool notify)
{
    if (filament_name.IsEmpty())
        return {};

    const std::string raw_name = filament_name.ToUTF8().data();
    const std::string clean_name = Slic3r::Preset::remove_suffix_modified(raw_name);
    auto* combo = m_popPanel->m_filamentCombox;
    const Slic3r::Preset* preset = m_preset_bundle->filaments.find_preset(clean_name, false);
    if (preset == nullptr && combo->GetSelection() != wxNOT_FOUND &&
        Slic3r::Preset::remove_suffix_modified(into_u8(combo->GetStringSelection())) == clean_name) {
        // Refresh callers may pass the display label. Preserve its existing item
        // identity instead of resolving a same-name recipe for another diameter.
        preset = m_preset_bundle->filaments.find_preset(
            combo->preset_name_for_item(combo->GetSelection()), false);
    }
    if (preset == nullptr) {
        const std::string preset_name = m_preset_bundle->get_preset_name_by_alias(
            Slic3r::Preset::TYPE_FILAMENT, clean_name);
        preset = m_preset_bundle->filaments.find_preset(preset_name, false);
    }

    bool selected = false;
    if (preset != nullptr) {
        // Display aliases are independent of Preset::alias and need not be unique.
        // Select the item bound to the resolved preset, never its display text.
        for (unsigned int i = 0; i < combo->GetCount(); ++i) {
            if (combo->device_filament_for_item(static_cast<int>(i)) == nullptr &&
                combo->preset_name_for_item(static_cast<int>(i)) == preset->name) {
                combo->SetSelection(static_cast<int>(i));
                selected = true;
                break;
            }
        }
    } else {
        // Keep support for display labels that are not recognized by alias lookup.
        selected = combo->SetStringSelection(filament_name);
    }
    if (!selected) {
        BOOST_LOG_TRIVIAL(warning) << "[FilamentSync] selection failed: index=" << m_data.index
                                   << ", requested='" << raw_name << "', resolved='"
                                   << (preset != nullptr ? preset->name : std::string()) << "', retained_label='"
                                   << into_u8(combo->GetStringSelection()) << "'";
        return {};
    }

    const int evt_selection = combo->GetSelection();
    if (evt_selection < 0)
        return {};

    const std::string selected_label = Slic3r::Preset::remove_suffix_modified(
        into_u8(combo->GetString(evt_selection)));
    std::string selected_preset_name = combo->preset_name_for_item(evt_selection);
    for (const Slic3r::Preset& preset : m_preset_bundle->filaments.get_presets()) {
        if (!selected_preset_name.empty())
            break;
        if (preset.is_default || preset.is_system || !preset.is_visible || !preset.is_compatible)
            continue;
        if (Slic3r::Preset::remove_suffix_modified(preset.label(true)) == selected_label ||
            Slic3r::Preset::remove_suffix_modified(preset.label(false)) == selected_label) {
            selected_preset_name = preset.name;
            break;
        }
    }
    if (selected_preset_name.empty())
        selected_preset_name = m_preset_bundle->get_preset_name_by_alias(Slic3r::Preset::TYPE_FILAMENT, selected_label);

    BOOST_LOG_TRIVIAL(info) << "[FilamentSync] selection resolved: index=" << m_data.index
                            << ", requested='" << raw_name << "', combo_index=" << evt_selection
                            << ", selected_label='" << selected_label << "', preset='" << selected_preset_name << "'";
    if (notify) {
        wxCommandEvent* evt = new wxCommandEvent(wxEVT_COMBOBOX, combo->GetId());
        evt->SetEventObject(combo);
        evt->SetInt(evt_selection);
        wxQueueEvent(&(Slic3r::GUI::wxGetApp().plater()->sidebar()), evt);
    }

    return selected_preset_name;
}

void FilamentItem::update(bool persist_changes)
{
    update_nozzle_specification();
    if(m_preset_bundle->filament_presets.size() <= m_data.index) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__
            << ": index " << m_data.index
            << " out of bounds (size " << m_preset_bundle->filament_presets.size()
            << "), skipping update";
        return;
    }

    auto filament_color = m_preset_bundle->project_config.opt_string("filament_colour", (unsigned int)m_data.index);
    if (filament_color == "\"\"")
        filament_color = "#000000";
    if (persist_changes) {
        Slic3r::DynamicPrintConfig* cfg    = &Slic3r::GUI::wxGetApp().preset_bundle->project_config;
        auto                        colors = static_cast<Slic3r::ConfigOptionStrings*>(cfg->option("filament_colour")->clone());
        if(colors->values.size() <= m_data.index)
            colors->values.resize(m_data.index + 1, "#000000");
        colors->values[m_data.index]       = filament_color;
        Slic3r::DynamicPrintConfig cfg_new = *cfg;
        cfg_new.set_key_value("filament_colour", colors);
        cfg->apply(cfg_new);
        Slic3r::GUI::wxGetApp().plater()->update_project_dirty_from_presets();
        Slic3r::GUI::wxGetApp().preset_bundle->export_selections(*Slic3r::GUI::wxGetApp().app_config);
        Slic3r::GUI::wxGetApp().plater()->on_config_change(cfg_new);
    }

    m_bk_color = wxColor(filament_color);
    m_btn_color->SetColor(m_bk_color);
    m_btn_param_list->SetColor(m_bk_color);

	m_popPanel->m_filamentCombox->update(); 

	std::string filament_type;
    // Rebuilding the combobox may replace a hidden Default Filament entry with
    // the first compatible preset. Resolve that actual selection before
    // refreshing the collapsed button and filament_presets.
    const bool type_parameters = Slic3r::has_nozzle_type_parameters(
        m_preset_bundle->printers.get_edited_preset().config);
    // The type-based backend already resolved the exact material recipe. A
    // legacy combobox fallback must not substitute a different recipe/material.
    const std::string selected_preset_name = type_parameters
        ? m_preset_bundle->filament_presets[m_data.index]
        : set_filament_selection(m_popPanel->m_filamentCombox->GetStringSelection(), false);
    Slic3r::Preset* preset = selected_preset_name.empty() ? nullptr :
        m_preset_bundle->filaments.find_preset(selected_preset_name, !type_parameters);
    if (preset == nullptr && type_parameters) {
        m_preset_name = from_u8(m_preset_bundle->filament_presets[m_data.index]);
        m_btn_param_list->SetLabel(m_preset_name);
        set_filament_tooltip(_L("Filament preset not found:") + " " + m_preset_name);
        m_btn_param_list->Refresh();
        return;
    }
    if (preset == nullptr)
        preset = m_preset_bundle->filaments.find_preset(m_preset_bundle->filament_presets[m_data.index]);
    if (preset)
        filament_type = preset_display_name_for_filament(*preset);
    else {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__
            << ": preset '" << m_preset_bundle->filament_presets[m_data.index]
            << "' not found; using 'Default Filament'";
        preset = m_preset_bundle->filaments.find_preset("Default Filament");
        if (preset == nullptr) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": 'Default Filament' preset not found; update aborted";
            return;
        }
    }

    wxString current_selection = from_u8(preset_display_name_for_filament(*preset));
    m_preset_name              = preset->name;
    set_filament_tooltip(current_selection);
    m_btn_param_list->SetLabel(current_selection);
}

void FilamentItem::sys_color_changed()
{ 
	m_popPanel->sys_color_changed();
    update_nozzle_specification();
}

bool FilamentItem::is_preset_list_open() const
{
    return m_popPanel && m_popPanel->m_filamentCombox && m_popPanel->m_filamentCombox->is_drop_down();
}

void FilamentItem::update_button_size()
{
    // FilamentPanel sizes the cards to fit the viewport. A size event must
    // only lay out the children, never restore the full-width card minimum.
    const auto [color_row, preset_row] = filament_card_rows(*this, GetClientSize(), m_radius, m_border_width);

    // A parent layout can send size events even when the card did not move.
    // Avoid rebuilding the CFS icon and invalidating every visible color row.
    if (m_btn_color->GetRect() != color_row) {
        m_btn_color->SetSize(color_row);
        m_btn_color->update_child_button_size();
    }
    if (m_btn_param_list->GetRect() != preset_row)
        m_btn_param_list->SetSize(preset_row);
}

	void FilamentItem::msw_rescale() 
	{
        if (m_popPanel)
            m_popPanel->msw_rescale(this);
	 
        update_nozzle_specification();

        if (m_btn_param_list) {
            const bool list_shown = is_preset_list_open();
            m_btn_param_list->SetIcon(list_shown ? "upBtn_black" : "downBtn_black",
                                      list_shown ? "upBtn_white" : "downBtn_white");
            m_btn_param_list->Refresh();
        }

        if (m_btn_color)
            m_btn_color->Refresh();

        Layout();
        Refresh();

        if (is_preset_list_open()) {
            layout_filament_popup(this, m_popPanel, true);
        }
	}

void FilamentItem::paintEvent(wxPaintEvent&)
{
    wxAutoBufferedPaintDC dc(this);
    if (!Slic3r::GUI::paint_settings_panel_background(dc, *this)) {
        const wxColour backdrop = Slic3r::GUI::settings_panel_background(this, GetParent()->GetBackgroundColour());
        dc.SetBackground(wxBrush(backdrop));
        dc.Clear();
    }

    const wxSize size = GetClientSize();
    const double one = FromDIP(1);
    const double height = size.y;
    if (size.x <= one * 2 || height <= one * 2)
        return;

    std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
    const wxColour base = m_bk_color.IsOk() && m_bk_color.Alpha() != 0 ? m_bk_color : *wxWHITE;
    if (!gc) {
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.SetBrush(wxBrush(base));
        dc.DrawRoundedRectangle(0, 0, size.x, height, FromDIP(m_radius));
        return;
    }

    const double radius = FromDIP(m_radius);
    gc->SetPen(*wxTRANSPARENT_PEN);

    const auto draw_face = [&] { gc->DrawRoundedRectangle(0, 0, size.x, height, radius); };
    gc->SetBrush(wxBrush(base));
    draw_face();

    // Keep the top highlight on the edge so the filament colour stays even.
    gc->PushState();
    gc->Clip(0, 0, size.x, one);
    gc->SetBrush(wxBrush(wxColour(255, 255, 255, 23)));
    draw_face();
    gc->PopState();


    const bool white_card = !Slic3r::GUI::wxGetApp().dark_mode() && m_bk_color == *wxWHITE;
    if (white_card || has_nozzle_compatibility_warning()) {
        // The inset already centres the stroke on the edge pixels. A second
        // half-pixel shift on MSW blurs the top/left and clips the other sides.
        gc->DisableOffset();
        const double stroke = one;
        const double inset = stroke * 0.5;
        gc->SetPen(gc->CreatePen(wxGraphicsPenInfo(has_nozzle_compatibility_warning() ? FILAMENT_NOZZLE_WARNING_COLOR : wxColour("#D0D4DE"), stroke)));
        gc->SetBrush(*wxTRANSPARENT_BRUSH);
        gc->DrawRoundedRectangle(inset, inset, size.x - stroke, height - stroke, std::max(0.0, radius - inset));
    }
}

int FilamentItem::index()
{
	return m_data.index;
}
wxString FilamentItem::name()
{ 
    if(m_popPanel && m_popPanel->m_filamentCombox)
        return  m_popPanel->m_filamentCombox->GetStringSelection();
    return wxString("");
}
wxString FilamentItem::boxname()
{
    return wxString::FromUTF8(m_data.box_filament_name.c_str());
}
wxColour FilamentItem::color() 
{ 
    return m_bk_color;
}
wxString FilamentItem::preset_name() {
    return m_preset_name;
}
    /*
* FilamentPanel
*/

FilamentPanel::FilamentPanel(wxWindow* parent,
	wxWindowID      id,
	const wxPoint& pos,
	const wxSize& size, long style)
	: wxPanel(parent, id, pos, size, style)
{
	m_sizer = new wxFlexGridSizer(0, FILAMENT_COMPACT_COLUMNS, 0, 0);
	m_box_sizer = new wxBoxSizer(wxVERTICAL);
	this->SetSizer(m_box_sizer);

    m_filament_scrolled = new Slic3r::GUI::SettingsScrolledWindow(
        this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL | wxTAB_TRAVERSAL);
    m_filament_scrollbar = new wxPanel(this, wxID_ANY);
    m_filament_scrollbar->SetMinSize(wxSize(FromDIP(FILAMENT_GRID_INSET_DIP), 0));
    m_filament_scrolled->AttachScrollbar(m_filament_scrollbar);
    m_filament_scrollbar->Bind(wxEVT_MOUSEWHEEL, &FilamentPanel::on_filament_wheel, this);
    m_filament_scrolled->SetBackgroundColour(*wxWHITE);
    // One scroll unit is one card row, so a wheel notch moves the content once.
    // The default helper scrolls several small units and repaints the cards
    // after each one, which is expensive for these owner-drawn child windows.
    m_filament_scrolled->SetScrollRate(0, FromDIP(FILAMENT_BTN_HEIGHT) + 2 * FromDIP(FILAMENT_CARD_MARGIN_DIP));
    m_filament_scrolled->Bind(wxEVT_MOUSEWHEEL, &FilamentPanel::on_filament_wheel, this);
    m_filament_content = new wxPanel(m_filament_scrolled, wxID_ANY);
    m_filament_content->Bind(wxEVT_MOUSEWHEEL, &FilamentPanel::on_filament_wheel, this);
    m_filament_content->SetBackgroundColour(*wxWHITE);
    Slic3r::GUI::bind_settings_panel_background(*m_filament_scrolled);
    Slic3r::GUI::bind_settings_panel_background(*m_filament_content);
    m_filament_content->SetSizer(m_sizer);
    Bind(wxEVT_SIZE, [this](wxSizeEvent& event) {
        event.Skip();
        update_scroll_height();
    });

    m_box_sizer->AddSpacer(FromDIP(2));
    auto* grouping_sizer = new wxBoxSizer(wxHORIZONTAL);
    grouping_sizer->AddStretchSpacer();
    m_grouping_btn = new Button(this, _L("Filament grouping"));
    m_grouping_btn->SetMinSize(wxSize(FromDIP(132), FromDIP(28)));
    m_grouping_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { (void)show_filament_grouping_dialog(false); });
    grouping_sizer->Add(m_grouping_btn, 0, wxRIGHT | wxBOTTOM, FromDIP(6));
    m_box_sizer->Add(grouping_sizer, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(6));
    m_box_sizer->AddSpacer(FromDIP(3));
    auto* viewport_row = new wxBoxSizer(wxHORIZONTAL);
    viewport_row->Add(m_filament_scrolled, 1, wxEXPAND | wxLEFT, FromDIP(FILAMENT_GRID_INSET_DIP));
    viewport_row->Add(m_filament_scrollbar, 0, wxEXPAND);
    m_box_sizer->Add(viewport_row, 0, wxEXPAND | wxBOTTOM,
                     FromDIP(Slic3r::GUI::settings_material_bottom_gap_dip) - FromDIP(FILAMENT_CARD_MARGIN_DIP));
    refresh_filament_grouping_visibility();
}

FilamentPanel::~FilamentPanel()
{
    m_lifetime_token.reset();
}

static DM::K3FeedReport nozzle_feed_for_slicing(const Slic3r::PresetBundle &bundle)
{
    if (!DM::k3_cfs_grouping_enabled) {
        DM::K3FeedReport direct_feed;
        direct_feed.has_cfs = false;
        return direct_feed;
    }

    const auto &preset = bundle.printers.get_selected_preset();
    const std::string mac = Slic3r::get_preset_bound_device_mac(preset);
    const auto *app_config = Slic3r::GUI::wxGetApp().app_config;
    return DM::resolve_k3_feed_report(DM::DataCenter::Ins().reported_k3_feed(mac),
        app_config != nullptr ? app_config->get_k3_offline_cfs_connection(preset, mac) : std::nullopt);
}

static std::vector<std::optional<Slic3r::FilamentNozzleSupply>> physical_nozzle_supply(
    const Slic3r::PresetBundle &bundle, size_t count, const DM::K3FeedReport &report)
{
    std::vector<std::optional<Slic3r::FilamentNozzleSupply>> supply(count);
    if (report.nozzles.size() != count)
        return supply;
    for (size_t nozzle = 0; nozzle < count; ++nozzle) {
        const auto &feed = report.nozzles[nozzle];
        if (!feed)
            continue;
        if (feed->diameter == 0.0) {
            supply[nozzle] = Slic3r::FilamentNozzleSupply{};
            continue;
        }

        // The report uses device nozzle IDs in physical list order. Use it
        // only for the specification currently selected at that position.
        const auto configured = bundle.get_selected_nozzle_variant(nozzle);
        const auto reported_flow = feed->flow == 1 ? Slic3r::nvtHighFlow : Slic3r::nvtStandard;
        if (std::abs(feed->diameter - configured.nozzle_diameter) < EPSILON &&
            reported_flow == configured.nozzle_volume_type)
            supply[nozzle] = Slic3r::FilamentNozzleSupply{feed->direct_feed, feed->cfs_slots};
    }
    return supply;
}

bool FilamentPanel::supports_filament_nozzle_mapping(const Slic3r::PresetBundle &bundle)
{
    const auto &config = bundle.printers.get_edited_preset().config;
    const auto *option = config.option<Slic3r::ConfigOptionBool>("support_filament_nozzle_mapping");
    return option != nullptr && option->value;
}

static bool same_grouping_nozzle_spec(const Slic3r::NozzleVariantInfo &first, const Slic3r::NozzleVariantInfo &second)
{
    return std::abs(first.nozzle_diameter - second.nozzle_diameter) < EPSILON &&
        first.nozzle_volume_type == second.nozzle_volume_type;
}

FilamentPanel::SliceGrouping FilamentPanel::slice_grouping(const Slic3r::PresetBundle &bundle, bool slice_all, int plate_index) const
{
    const bool pending = bundle.m_project_filament_mapping_pending;
    if (pending && bundle.m_pending_filament_mapping_mode == Slic3r::fmmManual &&
        !(supports_independent_feed(&bundle) && nozzle_feed_for_slicing(bundle).has_cfs == false))
        return SliceGrouping::Confirm;
    if (!supports_filament_nozzle_mapping(bundle))
        return pending ? SliceGrouping::ApplyMapping : SliceGrouping::Skip;

    if (supports_independent_feed(&bundle)) {
        try {
            if (nozzle_grouping_needs_confirmation(bundle, slice_all, plate_index))
                return SliceGrouping::ConfirmCurrentMapping;
        } catch (const Slic3r::ConfigurationError &) {
            // Leave configuration validation to the existing mapping path.
        }
        return SliceGrouping::ApplyMapping;
    }
    return !pending && bundle.has_mixed_selected_nozzle_variants()
        ? SliceGrouping::Confirm : SliceGrouping::ApplyMapping;
}

static std::set<unsigned int> used_mixed_filament_nozzle_conflicts(Slic3r::GUI::PartPlateList &plates,
    const std::map<unsigned int, wxString> &conflicts, bool slice_all, int plate_index)
{
    std::set<unsigned int> used;
    if (conflicts.empty())
        return used;

    const auto collect = [&](const Slic3r::GUI::PartPlate *plate) {
        if (plate == nullptr)
            return;
        for (const int id : plate->get_extruders(true, true)) {
            if (id > 0 && conflicts.count(static_cast<unsigned int>(id)) != 0)
                used.insert(static_cast<unsigned int>(id));
        }
    };
    if (slice_all) {
        for (int index = 0; index < plates.get_plate_count(); ++index)
            collect(plates.get_plate(index));
    } else {
        collect(plate_index >= 0 ? plates.get_plate(plate_index) : plates.get_curr_plate());
    }
    return used;
}

bool FilamentPanel::support_validation_waits_for_filament_grouping(const Slic3r::PresetBundle &bundle, int plate_index) const
{
    if (bundle.m_project_filament_mapping_pending) {
        if (!supports_independent_feed(&bundle) || nozzle_feed_for_slicing(bundle).has_cfs != false)
            return true;
        for (size_t slot : used_filament_ids_for_grouping(false, plate_index, true))
            if (pending_nozzle_replacement(bundle, slot))
                return true;
    }
    const auto grouping = slice_grouping(bundle, false, plate_index);
    if (grouping == SliceGrouping::Confirm || grouping == SliceGrouping::ConfirmCurrentMapping)
        return true;

    auto *plater = Slic3r::GUI::wxGetApp().plater();
    if (plater == nullptr || plater->only_gcode_mode() || plater->using_exported_file())
        return false;

    // Defer mapping-dependent validation while a conflicting selection is shown in the filament list.
    const auto conflicts = Slic3r::GUI::mixed_filament_nozzle_diameter_conflicts(bundle, m_vt_filament.size());
    return !used_mixed_filament_nozzle_conflicts(plater->get_partplate_list(), conflicts, false, plate_index).empty();
}

size_t FilamentPanel::nozzle_count_for_mapping() const
{
    if (Slic3r::GUI::wxGetApp().preset_bundle == nullptr)
        return 0;

    const Slic3r::DynamicPrintConfig& config =
        Slic3r::GUI::wxGetApp().preset_bundle->printers.get_edited_preset().config;
    return Slic3r::physical_nozzle_count(config);
}

std::map<unsigned int, wxString> Slic3r::GUI::mixed_filament_nozzle_diameter_conflicts(
    const PresetBundle &bundle, size_t num_physical)
{
    std::map<unsigned int, wxString> conflicts;
    if (!filament_multi_diameter_mode_enabled(&bundle))
        return conflicts;

    const auto &mixed = bundle.mixed_filaments;
    const size_t total = mixed.total_filaments(num_physical);
    for (size_t id = num_physical + 1; id <= total; ++id) {
        const auto usage = mixed.expand_filament_usage({static_cast<unsigned int>(id)}, num_physical);
        if (!usage.valid() || usage.physical_filament_ids.size() < 2)
            continue;

        wxString components;
        double first_diameter = 0.0;
        bool different_diameters = false;
        try {
            for (const unsigned int component : usage.physical_filament_ids) {
                const double diameter = bundle.get_selected_filament_nozzle_variant(component - 1).nozzle_diameter;
                if (diameter <= EPSILON) {
                    components.clear();
                    break;
                }
                if (components.empty()) {
                    first_diameter = diameter;
                } else {
                    different_diameters |= std::abs(diameter - first_diameter) > EPSILON;
                    components += ", ";
                }
                components += wxString::Format(_L("Filament %d"), int(component));
                components += wxString::Format(" (%g mm)", diameter);
            }
        } catch (const Slic3r::ConfigurationError &) {
            continue;
        }

        if (different_diameters && !components.empty())
            conflicts.emplace(static_cast<unsigned int>(id), components);
    }
    return conflicts;
}

static wxString mixed_filament_single_diameter_hint()
{
    return _L("Set the filaments used on the plate to the same nozzle diameter in the filament list, then switch to single-diameter mode.");
}

static bool validate_mixed_filament_nozzle_diameters(wxWindow* parent,
                                                      const std::vector<int>& filament_map,
                                                      size_t num_physical,
                                                      bool slice_all,
                                                      int plate_index)
{
    auto* bundle = Slic3r::GUI::wxGetApp().preset_bundle;
    auto* plater = Slic3r::GUI::wxGetApp().plater();
    if (bundle == nullptr || plater == nullptr)
        return true;

    const auto* nozzle_diameters = bundle->printers.get_edited_preset().config
        .option<Slic3r::ConfigOptionFloats>("nozzle_diameter");
    if (nozzle_diameters == nullptr)
        return true;

    PartPlateList& plate_list = plater->get_partplate_list();
    std::vector<PartPlate*> plates;
    if (slice_all) {
        plates.reserve(plate_list.get_plate_count());
        for (int plate_idx = 0; plate_idx < plate_list.get_plate_count(); ++plate_idx)
            plates.emplace_back(plate_list.get_plate(plate_idx));
    } else {
        plates.emplace_back(plate_index >= 0 ? plate_list.get_plate(plate_index) : plate_list.get_curr_plate());
    }

    const auto show_error = [parent](const wxString& message) {
        Slic3r::GUI::MessageDialog(parent, message, _L("Filament grouping"),
                                   wxOK | wxICON_WARNING).ShowModal();
    };

    const bool multi_diameter = filament_multi_diameter_mode_enabled(bundle);
    for (const PartPlate* plate : plates) {
        if (plate == nullptr)
            continue;

        const std::vector<int> plate_extruders = plate->get_extruders(true, multi_diameter);
        std::vector<unsigned int> logical_filament_ids;
        logical_filament_ids.reserve(plate_extruders.size());
        for (const int filament_id : plate_extruders) {
            if (filament_id > 0)
                logical_filament_ids.emplace_back(static_cast<unsigned int>(filament_id));
        }

        const Slic3r::VirtualFilamentResolver resolver(num_physical, bundle->mixed_filaments,
                                                      bundle->texture_mapping);
        std::vector<unsigned int> non_texture_ids;
        std::vector<unsigned int> texture_physical_ids;
        for (const unsigned int filament_id : logical_filament_ids) {
            const auto resolved = resolver.resolve_with_physical_candidates(filament_id);
            if (resolved.status != Slic3r::VirtualFilamentStatus::Ready) {
                show_error(_L("Unable to resolve a mixed filament used by the current plate."));
                return false;
            }
            if (multi_diameter && filament_id > num_physical) {
                show_error(_L("Mixed filaments and texture mapping are not supported in multi-diameter mode. Use physical filaments or switch to single-diameter mode."));
                return false;
            }
            if (resolved.kind == Slic3r::VirtualFilamentKind::TextureMappingZone) {
                texture_physical_ids.insert(texture_physical_ids.end(),
                    resolved.potential_physical_ids_1based.begin(), resolved.potential_physical_ids_1based.end());
            } else {
                non_texture_ids.push_back(filament_id);
            }
        }
        // Keep upstream's active-weight filtering for FullSpectrum. Texture
        // zones contribute their candidates without being mistaken for mixed IDs.
        Slic3r::ExpandedFilamentUsage usage =
            bundle->mixed_filaments.expand_filament_usage(non_texture_ids, num_physical);
        if (!usage.valid()) {
            show_error(_L("Unable to resolve a mixed filament used by the current plate."));
            return false;
        }
        if (!usage.has_mixed_filament)
            continue;
        usage.physical_filament_ids.insert(usage.physical_filament_ids.end(),
                                           texture_physical_ids.begin(), texture_physical_ids.end());
        std::sort(usage.physical_filament_ids.begin(), usage.physical_filament_ids.end());
        usage.physical_filament_ids.erase(
            std::unique(usage.physical_filament_ids.begin(), usage.physical_filament_ids.end()),
            usage.physical_filament_ids.end());

        bool has_diameter = false;
        double first_diameter = 0.0;
        for (const unsigned int physical_filament_id : usage.physical_filament_ids) {
            const size_t filament = size_t(physical_filament_id - 1);
            if (filament >= filament_map.size()) {
                show_error(_L("Filament nozzle mapping is incomplete."));
                return false;
            }
            const int mapped_nozzle = filament_map[filament];
            if (mapped_nozzle < 1 || size_t(mapped_nozzle) > nozzle_diameters->size()) {
                show_error(_L("Filament nozzle mapping points to an unavailable nozzle."));
                return false;
            }

            const double diameter = nozzle_diameters->get_at(size_t(mapped_nozzle - 1));
            if (!has_diameter) {
                first_diameter = diameter;
                has_diameter = true;
            } else if (std::abs(diameter - first_diameter) > EPSILON) {
                if (multi_diameter)
                    show_error(_L("The current plate uses mixed filament and more than one nozzle diameter.") +
                               "\n" + mixed_filament_single_diameter_hint());
                else
                    show_error(_L("The current plate uses mixed filaments with different nozzle diameters, which is not supported for slicing. Map all filaments on this plate to nozzles of the same diameter and try again."));
                return false;
            }
        }
    }
    return true;
}

void FilamentPanel::refresh_filament_grouping_visibility()
{
    if (m_grouping_btn == nullptr)
        return;

    // Temporarily keep the direct grouping entry hidden; custom mode still opens it before slicing.
    if (m_grouping_btn->Hide() && m_box_sizer != nullptr)
        m_box_sizer->Layout();
}

bool FilamentPanel::synchronize_nozzle_type_sources()
{
    auto* bundle = Slic3r::GUI::wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return true;
    try {
        if (bundle->synchronize_nozzle_type_preset_sources()) {
            for (auto* item : m_vt_filament)
                if (item != nullptr)
                    item->update(false);
            if (auto* plater = Slic3r::GUI::wxGetApp().plater()) {
                plater->update_project_dirty_from_presets();
                plater->invalid_slice_result_need_reslice();
            }
        }
        return true;
    } catch (const std::exception& error) {
        Slic3r::GUI::MessageDialog(this, from_u8(error.what()), _L("Filament grouping"),
                                   wxOK | wxICON_ERROR).ShowModal();
        return false;
    }
}

bool FilamentPanel::update_filament_nozzle_error(bool slice_all, int plate_index, bool show_even_if_dismissed)
{
    using namespace Slic3r::GUI;
    auto* plater = wxGetApp().plater();
    const auto* bundle = wxGetApp().preset_bundle;
    if (plater == nullptr)
        return false;

    const bool checks_nozzles = !plater->only_gcode_mode() && !plater->using_exported_file() &&
        supports_filament_nozzle_compatibility_warning(bundle);
    const auto mixed_conflicts = checks_nozzles
        ? mixed_filament_nozzle_diameter_conflicts(*bundle, m_vt_filament.size())
        : std::map<unsigned int, wxString>{};
    auto &plates = plater->get_partplate_list();

    // Include process limits in the preparation-page error. A grouping dialog
    // cannot resolve a slot with no material + process compatible position.
    const bool direct_feed = checks_nozzles && supports_independent_feed(bundle) && nozzle_feed_for_slicing(*bundle).has_cfs == false;
    if (!direct_feed || !bundle->m_project_filament_mapping_pending)
        m_declined_nozzle_replacements.clear();
    std::optional<std::vector<bool>> allowed;
    std::optional<CompatibilityMatrix> matrix;
    const auto check_process = [&](size_t slot, FilamentNozzleStatus &status) {
        if (!direct_feed || !status.warning.empty())
            return;
        try {
            if (!allowed)
                allowed = bundle->get_print_preset_nozzle_compatibility(bundle->prints.get_edited_preset(), true);
            if (std::all_of(allowed->begin(), allowed->end(), [](bool ok) { return ok; }))
                return;
            if (!matrix)
                matrix = bundle->filament_compatibility_matrix();
            for (size_t n = 0; n < allowed->size(); ++n)
                if ((*allowed)[n] && grouping_can_use(*matrix, slot, n))
                    return;
            status.warning = _L("No compatible nozzle supports this process. Check the layer heights and nozzle parameters.");
        } catch (const Slic3r::ConfigurationError &error) {
            status.warning = _L("Invalid nozzle parameter configuration.") + "\n" + from_u8(error.what());
        }
    };

    const auto make_error_message = [&](bool all_plates, int target_plate) {
        std::pair<wxString, bool> result;
        auto &[message, has_nozzle_settings_error] = result;
        if (!checks_nozzles)
            return result;

        const bool multi = Slic3r::multi_nozzle_diameter_mode_enabled(bundle->project_config);
        for (const size_t slot : required_filament_ids_for_grouping(all_plates, target_plate)) {
            if (slot >= bundle->filament_presets.size())
                continue;
            auto status = filament_nozzle_status(*bundle, slot, multi);
            check_process(slot, status);
            if (direct_feed && slot < m_vt_filament.size() && m_vt_filament[slot]) {
                const bool declined = m_declined_nozzle_replacements.count(slot) && pending_nozzle_replacement(*bundle, slot);
                m_vt_filament[slot]->set_nozzle_compatibility_warning(status.warning.empty() && declined
                    ? _L("Confirm the replacement before slicing, or change the filament or nozzle settings.") : status.warning);
            }
            if (status.warning.empty())
                continue;

            if (!message.empty())
                message += "\n";
            message += wxString::Format(_L("Filament %d"), int(slot + 1));
            if (const auto* preset = bundle->filaments.find_preset(bundle->filament_presets[slot], false))
                message += " (" + from_u8(preset_display_name_for_filament(*preset)) + ")";
            if (status.binding)
                message += " / " + filament_nozzle_specification_label(*status.binding);
            message += "\n" + status.warning;
        }
        has_nozzle_settings_error = !message.empty();
        const auto used_mixed_conflicts = used_mixed_filament_nozzle_conflicts(plates, mixed_conflicts, all_plates, target_plate);
        if (!used_mixed_conflicts.empty()) {
            if (!message.empty())
                message += "\n";
            for (const unsigned int id : used_mixed_conflicts) {
                message += wxString::Format(_L("Mixed filament %d uses different nozzle diameters (%s)."),
                                            int(id), mixed_conflicts.at(id)) + "\n";
            }
            message += mixed_filament_single_diameter_hint();
        }
        return result;
    };

    auto [message, has_nozzle_settings_error] = make_error_message(slice_all, plate_index);
    const bool has_error = !message.empty();
    if (auto* frame = wxGetApp().mainframe) {
        const bool checks_current_plate = !slice_all && (plate_index < 0 || plate_index == plates.get_curr_plate_index());
        const bool current_plate_error = checks_current_plate ? has_error : !make_error_message(false, -1).first.empty();
        const bool all_plates_error = current_plate_error || has_error ||
            (!slice_all && plates.get_plate_count() > 1 && !make_error_message(true, -1).first.empty());
        frame->set_filament_nozzle_errors(current_plate_error, all_plates_error);
    }

    // Cancel stops this request only. Keep Slice enabled for a later retry.
    if (!has_error && !m_declined_nozzle_replacements.empty()) {
        for (size_t slot : used_filament_ids_for_grouping(slice_all, plate_index)) {
            const auto it = m_declined_nozzle_replacements.find(slot);
            if (it == m_declined_nozzle_replacements.end() || !pending_nozzle_replacement(*bundle, slot))
                continue;
            if (message.empty())
                message = _L("Slicing canceled. Check the filament and nozzle settings or slice again to confirm the replacement.");
            message += "\n" + it->second;
            has_nozzle_settings_error = true;
        }
    }

    auto* notifications = plater->get_notification_manager();
    if (notifications == nullptr || (message == m_filament_nozzle_error_message && !show_even_if_dismissed))
        return has_error;
    m_filament_nozzle_error_message = message;

    if (message.empty()) {
        notifications->close_notification_of_type(NotificationType::FilamentNozzleCompatibilityError);
        return false;
    }

    notifications->push_notification(NotificationType::FilamentNozzleCompatibilityError,
        NotificationManager::NotificationLevel::ErrorNotificationLevel, into_u8(message),
        has_nozzle_settings_error ? into_u8(_L("Nozzle settings")) : std::string{}, [](wxEvtHandler*) {
            if (auto* current_plater = wxGetApp().plater())
                if (auto* objects = current_plater->sidebar().obj_list())
                    objects->open_nozzle_settings();
            return false;
        });
    return has_error;
}

bool FilamentPanel::prepare_filament_nozzle_mapping_for_slice(bool will_post_slice_event, bool slice_all, int plate_index)
{
    // ShowModal dispatches queued slice events too. Do not consume the skip flag
    // or let another slicing request proceed while mapping is being confirmed.
    if (m_filament_nozzle_mapping_in_progress)
        return false;

    // Imported G-code already has its filament mapping baked into the toolpaths.
    // A G-code-only 3MF can have valid plates whose paths are not loaded yet.
    // Applying a new mapping would invalidate all those plates.
    auto* plater = Slic3r::GUI::wxGetApp().plater();
    if (plater != nullptr && (plater->only_gcode_mode() || plater->using_exported_file()))
        return true;

    auto* bundle = Slic3r::GUI::wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return true;

    if (update_filament_nozzle_error(slice_all, plate_index, true)) {
        m_skip_next_filament_nozzle_mapping_dialog = false;
        return false;
    }
    if (!pending_single_diameter_confirmation(*bundle) && !synchronize_nozzle_type_sources())
        return false;

    const bool independent_feed = supports_independent_feed(bundle);
    const auto supply = independent_feed ? std::optional<DM::K3FeedReport>(nozzle_feed_for_slicing(*bundle)) : std::nullopt;
    if (m_skip_next_filament_nozzle_mapping_dialog) {
        if (supply == m_confirmed_nozzle_feed) {
            if (!will_post_slice_event)
                m_skip_next_filament_nozzle_mapping_dialog = false;
            return true;
        }
        m_skip_next_filament_nozzle_mapping_dialog = false;
    }

    // Applying an existing map may still open the dialog to resolve incompatible assignments.
    // Record the actual outcome once, before the queued slice event takes the skip path above.
    const int target_plate = plate_index >= 0 || !plater ? plate_index : plater->get_partplate_list().get_curr_plate_index();
    const auto grouping = slice_grouping(*bundle, slice_all, plate_index);
    bool dialog_confirmed = false;
    bool confirmed = true;
    if (grouping == SliceGrouping::ApplyMapping)
        confirmed = apply_current_filament_nozzle_mapping(slice_all, plate_index, dialog_confirmed);
    else if (grouping != SliceGrouping::Skip)
        confirmed = show_filament_grouping_dialog(slice_all, nullptr, plate_index, nullptr, nullptr,
                                                  grouping == SliceGrouping::ConfirmCurrentMapping, &dialog_confirmed);
    if (confirmed && plater) {
        auto& plates = plater->get_partplate_list();
        for (int i = 0; i < plates.get_plate_count(); ++i) {
            if (slice_all || i == target_plate)
                if (auto* plate = plates.get_plate(i))
                    plate->set_slice_grouping_confirmed(dialog_confirmed);
        }
    }
    if (grouping == SliceGrouping::Skip)
        return true;
    if (confirmed && will_post_slice_event) {
        m_skip_next_filament_nozzle_mapping_dialog = true;
        m_confirmed_nozzle_feed = independent_feed ? std::optional<DM::K3FeedReport>(nozzle_feed_for_slicing(*bundle)) : std::nullopt;
    }
    return confirmed;
}

std::vector<size_t> FilamentPanel::used_filament_ids_for_grouping(bool slice_all, int plate_index, bool printable_instances_only) const
{
    std::vector<int> extruders;
    auto *bundle = Slic3r::GUI::wxGetApp().preset_bundle;
    const bool printable_only = printable_instances_only || filament_multi_diameter_mode_enabled(bundle);
    if (auto *plater = Slic3r::GUI::wxGetApp().plater()) {
        PartPlateList &plates = plater->get_partplate_list();
        const bool check_constraints = bundle && Slic3r::supports_filament_nozzle_constraints(
            bundle->printers.get_edited_preset().config);
        const auto collect = [&](const PartPlate *plate) {
            if (plate == nullptr)
                return;
            const auto plate_extruders = plate->get_extruders(true, printable_only);
            extruders.insert(extruders.end(), plate_extruders.begin(), plate_extruders.end());
            if (!printable_only && check_constraints) {
                // The legacy collector only considers instance zero.
                const auto model_filaments = plate->get_filament_constraint_model_extruders();
                extruders.insert(extruders.end(), model_filaments.begin(), model_filaments.end());
            }
        };
        if (slice_all) {
            for (int plate = 0; plate < plates.get_plate_count(); ++plate)
                collect(plates.get_plate(plate));
        } else if (plate_index >= 0) {
            collect(plates.get_plate(plate_index));
        } else if (plates.get_plate_count() > 0) {
            collect(plates.get_curr_plate());
        }
    }

    // Expand runtime ids only after selecting the printable plates. A stored
    // virtual colour not used on this plate must not require a nozzle.
    if (bundle != nullptr && !extruders.empty()) {
        std::vector<unsigned int> logical;
        for (int id : extruders)
            if (id > 0)
                logical.push_back(static_cast<unsigned int>(id));
        const auto physical = Slic3r::resolve_runtime_filament_candidates(
            logical, bundle->filament_presets.size(), bundle->mixed_filaments, bundle->texture_mapping);
        extruders.assign(physical.physical_ids_1based.begin(), physical.physical_ids_1based.end());
    }
    std::vector<size_t> filament_ids;
    filament_ids.reserve(extruders.size());
    for (const int extruder : extruders) {
        if (extruder < 1 || static_cast<size_t>(extruder) > m_vt_filament.size())
            continue;
        filament_ids.emplace_back(static_cast<size_t>(extruder - 1));
    }

    if (bundle != nullptr) {
        // Grouping runs before slicing, so collect the configured tower filament
        // here rather than relying on a previous Print or G-code result. It may
        // not be referenced by any model, but still needs a nozzle assignment.
        const auto& print_config = bundle->prints.get_edited_preset().config;
        const auto& printer_config = bundle->printers.get_edited_preset().config;
        const auto* tower_enabled = print_config.option<Slic3r::ConfigOptionBool>("enable_prime_tower");
        const auto* tower_filament = print_config.option<Slic3r::ConfigOptionInt>("wipe_tower_filament");
        const auto* printer_model = printer_config.option<Slic3r::ConfigOptionString>("printer_model");
        if (!filament_ids.empty() && tower_enabled != nullptr && tower_enabled->value &&
            tower_filament != nullptr && tower_filament->value > 0 &&
            size_t(tower_filament->value) <= m_vt_filament.size() &&
            !bundle->is_bbl_vendor() && printer_model != nullptr &&
            creality::is_firmwaresoft_mm_printer_from_string(printer_model->value)) {
            filament_ids.emplace_back(size_t(tower_filament->value - 1));
        }
    }
    if (!filament_multi_diameter_mode_enabled(bundle)) {
        const auto required_filaments = required_filament_ids_for_grouping(slice_all, plate_index);
        filament_ids.insert(filament_ids.end(), required_filaments.begin(), required_filaments.end());
    }
    std::sort(filament_ids.begin(), filament_ids.end());
    filament_ids.erase(std::unique(filament_ids.begin(), filament_ids.end()), filament_ids.end());
    return filament_ids;
}

std::vector<size_t> FilamentPanel::required_filament_ids_for_grouping(bool slice_all, int plate_index) const
{
    auto *plater = Slic3r::GUI::wxGetApp().plater();
    auto *bundle = Slic3r::GUI::wxGetApp().preset_bundle;
    if (plater == nullptr || bundle == nullptr)
        return {};
    if (!Slic3r::supports_filament_nozzle_constraints(bundle->printers.get_edited_preset().config))
        return {};
    std::vector<unsigned int> logical_filaments;
    auto &plates = plater->get_partplate_list();
    const auto collect = [&](PartPlate *plate) {
        if (plate == nullptr)
            return;
        const auto model_filaments = plate->get_filament_constraint_model_extruders();
        const size_t total_filaments = bundle->mixed_filaments.total_filaments(m_vt_filament.size());
        const bool accepts_tool_changes = model_filaments.size() == 1 && total_filaments > 1 &&
            !(plate->get_real_print_seq() == Slic3r::PrintSequence::ByObject && plate->printable_instance_size() > 1);
        const auto events = plater->model().plates_custom_gcodes.find(plate->get_index());
        if (accepts_tool_changes && events != plater->model().plates_custom_gcodes.end() &&
            !Slic3r::CustomGCode::custom_tool_changes(events->second, total_filaments).empty())
            return; // The first layer may already replace the original model filament.
        for (int filament : model_filaments)
            if (filament > 0)
                logical_filaments.emplace_back(static_cast<unsigned int>(filament));
    };
    if (slice_all)
        for (int plate = 0; plate < plates.get_plate_count(); ++plate)
            collect(plates.get_plate(plate));
    else
        collect(plate_index >= 0 ? plates.get_plate(plate_index) : plates.get_curr_plate());
    const auto expanded = Slic3r::resolve_runtime_filament_candidates(
        logical_filaments, m_vt_filament.size(), bundle->mixed_filaments, bundle->texture_mapping);
    std::vector<size_t> required;
    for (unsigned int filament : expanded.physical_ids_1based)
        required.emplace_back(size_t(filament - 1));
    return required;
}

Slic3r::FilamentMapAutoInput FilamentPanel::make_filament_map_auto_input(bool slice_all, int plate_index,
                                                                     const CompatibilityMatrix &compatibility) const
{
    Slic3r::FilamentMapAutoInput input;
    input.filament_count = m_vt_filament.size();
    input.nozzle_count   = nozzle_count_for_mapping();

    const std::vector<size_t> used_filament_ids = used_filament_ids_for_grouping(slice_all, plate_index);
    input.used_filaments.reserve(used_filament_ids.size());
    for (const size_t filament_id : used_filament_ids)
        input.used_filaments.emplace_back(static_cast<unsigned int>(filament_id));

    auto* bundle = Slic3r::GUI::wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return input;

    input.nozzle_compatibility = bundle->get_print_preset_nozzle_compatibility(bundle->prints.get_edited_preset(), true);
    input.nozzle_recommendation = bundle->get_print_preset_nozzle_compatibility(bundle->prints.get_edited_preset());
    input.filament_presets = bundle->filament_presets;
    input.filament_presets.resize(input.filament_count);
    input.filament_types.resize(input.filament_count);
    for (size_t i = 0; i < input.filament_presets.size(); ++i) {
        if (Slic3r::Preset* preset = bundle->filaments.find_preset(input.filament_presets[i]))
            preset->get_filament_type(input.filament_types[i]);
    }

    const auto* colour_option = bundle->project_config.option<Slic3r::ConfigOptionStrings>("filament_colour", false);
    if (colour_option != nullptr)
        input.filament_colours = colour_option->values;
    input.filament_colours.resize(input.filament_count);
    input.filament_nozzle_compatibility = compatibility.statuses();
    // Potential support/tower materials must retain a legal placeholder if no
    // material candidate exists. Only definite model usage blocks this dialog.
    input.preserve_unavailable_filaments = !compatibility.empty();
    return input;
}

std::vector<std::vector<size_t>> FilamentPanel::grouping_filaments_by_plate(bool slice_all, int plate_index) const
{
    if (!slice_all)
        return {used_filament_ids_for_grouping(false, plate_index, true)};

    std::vector<std::vector<size_t>> plate_filaments;
    if (auto *plater = Slic3r::GUI::wxGetApp().plater()) {
        const auto &plates = plater->get_partplate_list();
        for (int index = 0; index < plates.get_plate_count(); ++index)
            plate_filaments.push_back(used_filament_ids_for_grouping(false, index, true));
    }
    return plate_filaments;
}

bool FilamentPanel::nozzle_grouping_needs_confirmation(const Slic3r::PresetBundle &bundle, bool slice_all, int plate_index) const
{
    const bool multi = filament_multi_diameter_mode_enabled(&bundle);
    const auto report = nozzle_feed_for_slicing(bundle);
    const auto plates = grouping_filaments_by_plate(slice_all, plate_index);
    std::set<size_t> used_filaments;
    for (const auto &filaments : plates)
        used_filaments.insert(filaments.begin(), filaments.end());
    if (used_filaments.empty())
        return false;

    const auto compatibility = bundle.filament_compatibility_matrix();
    const auto nozzle_compatibility = bundle.get_print_preset_nozzle_compatibility(bundle.prints.get_edited_preset(), true);
    const auto *saved = bundle.project_config.option<Slic3r::ConfigOptionInts>("filament_map");
    if (report.has_cfs == false)
        return compatibility.needs_direct_feed_grouping(saved ? saved->values : std::vector<int>{}, nozzle_compatibility, plates);

    const size_t nozzle_count = nozzle_count_for_mapping();
    std::vector<Slic3r::NozzleVariantInfo> nozzles;
    std::vector<size_t> nozzle_groups;
    for (size_t nozzle = 0; nozzle < nozzle_count; ++nozzle) {
        const auto spec = bundle.get_selected_nozzle_variant(nozzle);
        const auto equivalent = std::find_if(nozzles.begin(), nozzles.end(),
            [&](const auto &other) { return same_grouping_nozzle_spec(spec, other); });
        nozzle_groups.push_back(size_t(equivalent - nozzles.begin()));
        nozzles.push_back(spec);
    }

    std::vector<std::vector<int>> candidates(m_vt_filament.size());
    for (size_t filament : used_filaments) {
        const auto target = multi ? bundle.get_selected_filament_nozzle_variant(filament) : Slic3r::NozzleVariantInfo{};
        for (size_t nozzle = 0; nozzle < nozzle_count; ++nozzle) {
            if ((nozzle_compatibility.empty() ||
                 (nozzle < nozzle_compatibility.size() && nozzle_compatibility[nozzle])) &&
                grouping_can_use(compatibility, filament, nozzle) &&
                (!multi || same_grouping_nozzle_spec(target, nozzles[nozzle])))
                candidates[filament].push_back(int(nozzle + 1));
        }
    }

    const auto grouping = Slic3r::plan_filament_nozzle_grouping(
        saved != nullptr ? saved->values : std::vector<int>{}, candidates, nozzle_groups, plates,
        physical_nozzle_supply(bundle, nozzle_count, report));
    // Supply information decides whether to ask the user. The existing mapping
    // and validation path still handles the assignment when slicing.
    return grouping.has_alternative || grouping.needs_supply_confirmation || !grouping.conflicting_filaments.empty();
}

bool FilamentPanel::apply_current_filament_nozzle_mapping(bool slice_all, int plate_index, bool& dialog_confirmed)
{
    if (m_filament_nozzle_mapping_in_progress)
        return false;
    m_filament_nozzle_mapping_in_progress = true;
    Slic3r::ScopeGuard reset_mapping_guard([this] { m_filament_nozzle_mapping_in_progress = false; });

    auto* bundle = Slic3r::GUI::wxGetApp().preset_bundle;
    if (bundle == nullptr || m_vt_filament.empty())
        return true;
    const bool direct_feed = supports_independent_feed(bundle) && nozzle_feed_for_slicing(*bundle).has_cfs == false;
    const bool sync_on_confirm = direct_feed && pending_single_diameter_confirmation(*bundle);
    if (!sync_on_confirm && !synchronize_nozzle_type_sources())
        return false;

    wxWindow* dialog_parent = wxGetApp().mainframe != nullptr
                                  ? static_cast<wxWindow*>(wxGetApp().mainframe)
                                  : static_cast<wxWindow*>(this);
    const wxString dialog_title = bundle->has_mixed_selected_nozzle_variants()
                                      ? _L("Filament grouping")
                                      : _L(" ");

    const size_t nozzle_count = nozzle_count_for_mapping();
    if (nozzle_count == 0) {
        Slic3r::GUI::MessageDialog(dialog_parent, _L("The selected printer has no available nozzle for filament grouping."),
                                   dialog_title, wxOK | wxICON_WARNING).ShowModal();
        return false;
    }

    Slic3r::DynamicPrintConfig& project_config = bundle->project_config;
    const auto* saved_map_option = project_config.option<Slic3r::ConfigOptionInts>("filament_map", false);
    std::vector<int> current_map =
        saved_map_option != nullptr ? saved_map_option->values : std::vector<int>();
    const bool resolve_pending_map = bundle->m_project_filament_mapping_pending;
    const CompatibilityMatrix compatibility = bundle->filament_compatibility_matrix();
    const auto required_filaments = required_filament_ids_for_grouping(slice_all, plate_index);
    const Slic3r::FilamentMapAutoInput input = make_filament_map_auto_input(slice_all, plate_index, compatibility);
    const wxString candidate_error = grouping_no_candidate_error(compatibility, input, required_filaments);
    if (!candidate_error.empty()) {
        Slic3r::GUI::MessageDialog(dialog_parent, candidate_error, _L("Filament grouping"), wxOK | wxICON_ERROR).ShowModal();
        return false;
    }
    std::string error;
    if (direct_feed) {
        // A stale physical ID is not a request to change diameter or flow.
        current_map = compatibility.remap_compatible_nozzles(current_map, input.nozzle_compatibility, input.nozzle_recommendation);
        // A pending spare may have no candidate. Validate the same placeholder
        // as full_config() and keep any deferred import choice in the project.
        for (size_t slot = 0; slot < current_map.size(); ++slot)
            if (current_map[slot] <= 0 && std::find(required_filaments.begin(), required_filaments.end(), slot) == required_filaments.end())
                current_map[slot] = 1;
    } else if (resolve_pending_map) {
        current_map = Slic3r::resolve_effective_filament_map(
            bundle->m_pending_filament_mapping_mode, compatibility.empty() ? std::vector<int>() : current_map, input, &error);
        if (!error.empty()) {
            Slic3r::GUI::MessageDialog(dialog_parent, from_u8(error), dialog_title,
                                       wxOK | wxICON_WARNING).ShowModal();
            return false;
        }
    }

    error = Slic3r::validate_complete_filament_map(current_map, m_vt_filament.size(), nozzle_count);
    // Direct-feed choices and risks were classified before applying the map.
    // Only the legacy supply path can request a second grouping pass here.
    if (error.empty() && std::any_of(required_filaments.begin(), required_filaments.end(), [&](size_t slot) {
            if (slot >= current_map.size() || current_map[slot] <= 0 || size_t(current_map[slot]) > nozzle_count)
                return true;
            const size_t nozzle = size_t(current_map[slot] - 1);
            return !grouping_can_use(compatibility, slot, nozzle) ||
                   (nozzle < input.nozzle_compatibility.size() && !input.nozzle_compatibility[nozzle]);
        })) {
        if (direct_feed) {
            update_filament_nozzle_error(slice_all, plate_index, true);
            return false;
        }
        m_filament_nozzle_mapping_in_progress = false;
        return show_filament_grouping_dialog(slice_all, nullptr, plate_index, &compatibility, &required_filaments, true, &dialog_confirmed);
    }
    if (!error.empty()) {
        Slic3r::GUI::MessageDialog(dialog_parent, from_u8(error), dialog_title,
                                   wxOK | wxICON_WARNING).ShowModal();
        return false;
    }

    Slic3r::FilamentMapAutoInput structural_input = input;
    structural_input.filament_nozzle_compatibility.clear();
    (void) Slic3r::resolve_effective_filament_map(
        Slic3r::fmmManual, current_map, structural_input, &error);
    if (!error.empty()) {
        Slic3r::GUI::MessageDialog(dialog_parent, from_u8(error), dialog_title,
                                   wxOK | wxICON_WARNING).ShowModal();
        return false;
    }

    if (!validate_mixed_filament_nozzle_diameters(
            dialog_parent, current_map, m_vt_filament.size(), slice_all, plate_index))
        return false;

    const std::vector<int> map_2 = Slic3r::build_filament_map_2(current_map);
    const std::vector<int> volume_map = grouping_volume_map(*bundle, current_map.size());
    const auto* saved_mode =
        project_config.option<Slic3r::ConfigOptionEnum<Slic3r::FilamentMapMode>>("filament_map_mode", false);
    const auto* saved_map_2 = project_config.option<Slic3r::ConfigOptionInts>("filament_map_2", false);
    const auto* saved_volume_map = project_config.option<Slic3r::ConfigOptionInts>("filament_volume_map", false);
    const auto mode = direct_feed && saved_mode && saved_mode->value == Slic3r::fmmManual
        ? Slic3r::fmmManual : Slic3r::fmmAutoForSaving;
    const bool changed = resolve_pending_map || saved_mode == nullptr || saved_mode->value != mode ||
                         saved_map_option == nullptr || saved_map_option->values != current_map ||
                         saved_map_2 == nullptr || saved_map_2->values != map_2 ||
                         saved_volume_map == nullptr || saved_volume_map->values != volume_map;
    if (!changed)
        return true;

    SliceReplacements replacements;
    if (direct_feed && !replacements.confirm(dialog_parent, *bundle, input, m_declined_nozzle_replacements)) {
        update_filament_nozzle_error(slice_all, plate_index, true);
        return false;
    }
    const auto previous_map = saved_map_option ? saved_map_option->values : std::vector<int>{};
    if (sync_on_confirm && !synchronize_nozzle_type_sources())
        return false;
    Slic3r::DynamicPrintConfig new_project_config = project_config;
    new_project_config.option<Slic3r::ConfigOptionEnum<Slic3r::FilamentMapMode>>("filament_map_mode", true)->value = mode;
    new_project_config.option<Slic3r::ConfigOptionInts>("filament_map", true)->values = current_map;
    new_project_config.option<Slic3r::ConfigOptionInts>("filament_map_2", true)->values = map_2;
    new_project_config.option<Slic3r::ConfigOptionInts>("filament_volume_map", true)->values = volume_map;
    replacements.apply_confirmed(new_project_config, bundle->printers.get_edited_preset().config);
    project_config.apply(new_project_config);
    bundle->m_project_filament_mapping_pending = !replacements.deferred.empty();
    if (direct_feed)
        bundle->set_preserve_project_filament_mapping(!bundle->m_project_filament_mapping_pending);

    for (size_t i = 0; i < m_vt_filament.size(); ++i) {
        if (m_vt_filament[i] != nullptr) {
            m_vt_filament[i]->set_nozzle_no(current_map[i]);
            if (direct_feed && resolve_pending_map)
                m_vt_filament[i]->update(false);
        }
    }

    BOOST_LOG_TRIVIAL(warning)
        << "[K3_EXPORT_TRACE][MAPPING] validated map before slicing"
        << " filament_count=" << current_map.size()
        << " nozzle_count=" << nozzle_count;
    if (auto* plater = Slic3r::GUI::wxGetApp().plater()) {
        auto runtime = bundle->full_config();
        Slic3r::refresh_remapped_flush_volumes(*bundle, runtime, previous_map);
        plater->update_project_dirty_from_presets();
        plater->on_config_change(runtime);
        plater->invalid_slice_result_need_reslice();
    }
    return true;
}

void FilamentPanel::open_filament_grouping_dialog()
{
    bool mapping_changed = false;
    if (!show_filament_grouping_dialog(false, &mapping_changed) || !mapping_changed)
        return;

    // The grouping was confirmed from the preview panel. Re-slice the current
    // plate after the modal dialog has fully closed, without showing it again.
    m_skip_next_filament_nozzle_mapping_dialog = true;
    auto *bundle = Slic3r::GUI::wxGetApp().preset_bundle;
    m_confirmed_nozzle_feed = supports_independent_feed(bundle)
        ? std::optional<DM::K3FeedReport>(nozzle_feed_for_slicing(*bundle)) : std::nullopt;
    Slic3r::GUI::wxGetApp().CallAfter([]() {
        if (Slic3r::GUI::wxGetApp().mainframe != nullptr)
            Slic3r::GUI::wxGetApp().mainframe->slice_plate(MainFrame::eSlicePlate);
    });
}

bool FilamentPanel::show_filament_grouping_dialog(bool slice_all, bool* mapping_changed, int plate_index,
                                                 const CompatibilityMatrix *compatibility_override,
                                                 const std::vector<size_t> *required_override,
                                                 bool prefer_current_mapping, bool* dialog_confirmed)
{
    if (mapping_changed != nullptr)
        *mapping_changed = false;

    // Share the guard with mapping validation: both paths can show modal
    // warnings, including when grouping is opened directly from the preview.
    if (m_filament_nozzle_mapping_in_progress)
        return false;
    m_filament_nozzle_mapping_in_progress = true;
    Slic3r::ScopeGuard reset_mapping_guard([this] { m_filament_nozzle_mapping_in_progress = false; });

    auto *mapping_bundle = Slic3r::GUI::wxGetApp().preset_bundle;
    if (mapping_bundle == nullptr || m_vt_filament.empty() ||
        (!supports_filament_nozzle_mapping(*mapping_bundle) && !mapping_bundle->m_project_filament_mapping_pending))
        return true;
    // Defer changing a pending single-diameter project until the user accepts.
    const bool sync_on_confirm = pending_single_diameter_confirmation(*mapping_bundle);
    if (!sync_on_confirm && !synchronize_nozzle_type_sources())
        return false;

    // Regroup can be opened directly from preview, outside the slice preflight.
    if (auto *plater = Slic3r::GUI::wxGetApp().plater()) {
        const auto conflicts = Slic3r::GUI::mixed_filament_nozzle_diameter_conflicts(*mapping_bundle, m_vt_filament.size());
        if (!used_mixed_filament_nozzle_conflicts(plater->get_partplate_list(), conflicts, slice_all, plate_index).empty() &&
            update_filament_nozzle_error(slice_all, plate_index, true))
            return false;
    }

    wxWindow* dialog_parent = wxGetApp().mainframe != nullptr
                                  ? static_cast<wxWindow*>(wxGetApp().mainframe)
                                  : static_cast<wxWindow*>(this);

    const size_t nozzle_count = nozzle_count_for_mapping();
    if (nozzle_count == 0) {
        Slic3r::GUI::MessageDialog(dialog_parent, _L("The selected printer has no available nozzle for filament grouping."),
                                   _L("Filament grouping"), wxOK | wxICON_WARNING).ShowModal();
        return false;
    }

    Slic3r::PresetBundle* bundle = Slic3r::GUI::wxGetApp().preset_bundle;
    Slic3r::DynamicPrintConfig* project_config = &bundle->project_config;
    const auto* saved_map_option = project_config->option<Slic3r::ConfigOptionInts>("filament_map", false);
    const std::vector<int> saved_map =
        saved_map_option != nullptr ? saved_map_option->values : std::vector<int>();
    const bool pending_manual_map = bundle->m_project_filament_mapping_pending &&
                                    bundle->m_pending_filament_mapping_mode == Slic3r::fmmManual;
    const bool direct_feed_slice = dialog_confirmed && supports_independent_feed(bundle) && nozzle_feed_for_slicing(*bundle).has_cfs == false;
    std::vector<size_t> used_filament_ids = used_filament_ids_for_grouping(slice_all, plate_index);
    if (pending_manual_map && !direct_feed_slice && Slic3r::has_nozzle_type_parameters(bundle->printers.get_edited_preset().config)) {
        // Confirming this project's mapping also commits the displayed replacements for spare slots.
        for (size_t slot = 0; slot < std::min(saved_map.size(), m_vt_filament.size()); ++slot)
            if (saved_map[slot] == 0 && std::find(used_filament_ids.begin(), used_filament_ids.end(), slot) == used_filament_ids.end())
                used_filament_ids.push_back(slot);
    }
    if (used_filament_ids.empty())
        return validate_mixed_filament_nozzle_diameters(
            dialog_parent, {}, m_vt_filament.size(), slice_all, plate_index);

    // Start CFS confirmation and corrections from the saved assignment when complete.
    const bool must_preserve_map = bundle->should_preserve_project_filament_mapping() && !pending_manual_map && !direct_feed_slice;
    bool preserve_saved_map = must_preserve_map;
    if (must_preserve_map || (prefer_current_mapping && !pending_manual_map && !direct_feed_slice)) {
        const std::string saved_map_error = Slic3r::validate_complete_filament_map(
            saved_map, m_vt_filament.size(), nozzle_count);
        if (must_preserve_map && !saved_map_error.empty()) {
            Slic3r::GUI::MessageDialog(dialog_parent, from_u8(saved_map_error), _L("Filament grouping"),
                                       wxOK | wxICON_WARNING).ShowModal();
            return false;
        }
        preserve_saved_map = saved_map_error.empty();
    }


    const CompatibilityMatrix owned_compatibility = compatibility_override == nullptr
        ? bundle->filament_compatibility_matrix() : CompatibilityMatrix();
    const CompatibilityMatrix &compatibility = compatibility_override != nullptr ? *compatibility_override : owned_compatibility;
    const auto required_filaments = required_override != nullptr
        ? *required_override : required_filament_ids_for_grouping(slice_all, plate_index);
    const Slic3r::FilamentMapAutoInput automatic_input = make_filament_map_auto_input(slice_all, plate_index, compatibility);
    const wxString candidate_error = grouping_no_candidate_error(compatibility, automatic_input, required_filaments);
    if (!candidate_error.empty()) {
        Slic3r::GUI::MessageDialog(dialog_parent, candidate_error, _L("Filament grouping"), wxOK | wxICON_ERROR).ShowModal();
        return false;
    }
    Slic3r::FilamentMapAutoInput structural_input = automatic_input;
    structural_input.filament_nozzle_compatibility.clear();
    const std::vector<std::string>& preset_names = automatic_input.filament_presets;
    const std::vector<std::string>& filament_types = automatic_input.filament_types;
    const std::vector<std::string>& colours = automatic_input.filament_colours;

    SliceReplacements replacements;
    std::vector<int> initial_map = saved_map;
    if (direct_feed_slice) {
        if (!replacements.confirm(dialog_parent, *bundle, automatic_input, m_declined_nozzle_replacements)) {
            update_filament_nozzle_error(slice_all, plate_index, true);
            return false;
        }
        initial_map = compatibility.remap_compatible_nozzles(saved_map, automatic_input.nozzle_compatibility,
                                                             automatic_input.nozzle_recommendation);
        initial_map = Slic3r::normalize_filament_map(initial_map, m_vt_filament.size(), nozzle_count);
    } else if (pending_manual_map) {
        initial_map = Slic3r::normalize_filament_map(saved_map, m_vt_filament.size(), nozzle_count);
    } else if (!preserve_saved_map) {
        std::string automatic_error;
        initial_map = Slic3r::resolve_effective_filament_map(
            Slic3r::fmmAutoForSaving, saved_map, automatic_input, &automatic_error);
        if (!automatic_error.empty()) {
            Slic3r::GUI::MessageDialog(dialog_parent, from_u8(automatic_error), _L("Filament grouping"),
                                       wxOK | wxICON_WARNING).ShowModal();
            return false;
        }
    }

    const bool dark_mode = wxGetApp().dark_mode();
    namespace style = Slic3r::GUI::DialogStyle;
    const wxColour dialog_background      = style::Surface();
    const wxColour card_title_background  = dark_mode ? wxColour("#303640") : style::Chrome();
    const wxColour card_body_background   = style::Sidebar();
    const wxColour card_border            = style::Divider();
    const wxColour card_hover_border      = dark_mode ? wxColour("#687789") : wxColour("#AEB7C4");
    const wxColour matching_border         = dark_mode ? wxColour("#20CE70") : wxColour("#009749");
    const wxColour incompatible_border     = dark_mode ? wxColour("#C75450") : wxColour("#D94841");
    const wxColour incompatible_text       = dark_mode ? wxColour("#FF8A84") : wxColour("#C9362F");
    const wxColour recommendation_text     = wxColour(255, 191, 0); // Existing slice-warning yellow.
    const wxColour primary_text            = style::Text();
    const wxColour secondary_text          = dark_mode ? wxColour("#B2BAC6") : wxColour("#566170");
    const wxColour selector_background     = style::Surface();
    const wxColour selector_border         = style::Divider();

    FilamentGroupingDialog dialog(dialog_parent);
    dialog.SetFont(wxGetApp().normal_font());
    auto* main_sizer = new wxBoxSizer(wxVERTICAL);

    FilamentGroupingChip* active_chip = nullptr;
    const auto cancel_drag = [&]() {
        if (active_chip)
            active_chip->CancelDrag();
    };
    const auto end_dialog = [&](int result) {
        cancel_drag();
        dialog.EndModal(result);
    };

    FilamentGroupingMetrics metrics{dialog};
    const bool multi_diameter = filament_multi_diameter_mode_enabled(bundle);
    const wxString drag_hint = multi_diameter
        ? _L("Drag filaments only to nozzles with the same diameter and flow type. To change the specification, use the filament list.")
        : _L("Drag filaments to reassign them to different nozzles.");
    auto* description = new wxStaticText(&dialog, wxID_ANY, drag_hint, wxDefaultPosition, wxDefaultSize, wxST_NO_AUTORESIZE);
    // Keep two lines of feedback in a fixed space so the drop targets stay put.
    // Longer diagnostics remain available in the tooltip.
    description->SetForegroundColour(secondary_text);
    description->SetBackgroundColour(dialog_background);
    main_sizer->Add(description, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP);
    auto* description_bottom_gap = main_sizer->AddSpacer(0);
    const auto set_drag_message = [&](const wxString &message, const wxColour &colour) {
        const wxString &label = message.empty() ? drag_hint : message;
        if (description->GetLabel() == label && description->GetForegroundColour() == colour)
            return;
        description->SetLabel(label);
        description->SetForegroundColour(colour);
        description->SetToolTip(message);
        description->Wrap(metrics.dip(850));
        description->Refresh(false);
    };

    auto* card_panel = new wxPanel(&dialog, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxCLIP_CHILDREN);
    card_panel->SetBackgroundColour(dialog_background);
    const size_t card_columns = std::min<size_t>(2, nozzle_count);
    auto* card_grid = new wxFlexGridSizer(0, static_cast<int>(card_columns), metrics.dip(8), metrics.dip(8));
    for (size_t column = 0; column < card_columns; ++column)
        card_grid->AddGrowableCol(static_cast<int>(column), 1);
    card_panel->SetSizer(card_grid);

    std::vector<int> manual_map = initial_map;
    Button *confirm_button = nullptr;
    size_t unresolved_material_conflicts = 0;
    std::function<void()> rebuild_cards;
    bool rebuild_pending = false;
    bool rebuild_queued = false;
    struct DropTarget {
        size_t nozzle;
        FilamentGroupingCard* card;
        FilamentGroupingNozzleSelector* selector;
    };
    std::vector<DropTarget> cards;
    const auto nozzle_is_compatible = [&automatic_input](size_t nozzle) {
        return nozzle >= 1 && nozzle <= automatic_input.nozzle_count &&
               (automatic_input.nozzle_compatibility.empty() ||
                (nozzle <= automatic_input.nozzle_compatibility.size() && automatic_input.nozzle_compatibility[nozzle - 1]));
    };
    const auto assignment_is_usable = [&](size_t filament, size_t nozzle) {
        return nozzle_is_compatible(nozzle) && grouping_can_use(compatibility, filament, nozzle - 1);
    };
    // A suggestion is for display only. It must not replace the saved mapping or the CFS decision.
    const auto unique_target = [&](size_t filament) -> size_t {
        size_t target = 0;
        for (size_t nozzle = 1; nozzle <= nozzle_count; ++nozzle) {
            if (!assignment_is_usable(filament, nozzle))
                continue;
            if (target != 0)
                return 0;
            target = nozzle;
        }
        return target;
    };
    const auto assignment_message = [&](size_t filament, size_t nozzle) {
        if (!nozzle_is_compatible(nozzle))
            return _L("The current process layer heights are incompatible with this nozzle.");
        return grouping_compatibility_message(compatibility, filament, nozzle - 1, preset_names, multi_diameter);
    };
    const auto* process_layer_height = bundle->prints.get_edited_preset().config.option<Slic3r::ConfigOptionFloat>("layer_height");
    const auto* initial_layer_height = bundle->prints.get_edited_preset().config.option<Slic3r::ConfigOptionFloat>("initial_layer_print_height");
    double grid_subdivision = 1.;
    if (multi_diameter) {
        Slic3r::DynamicPrintConfig grid_context = bundle->printers.get_edited_preset().config;
        grid_context.set_key_value("multi_nozzle_diameter_mode", new Slic3r::ConfigOptionBool(true));
        grid_subdivision = Slic3r::layer_grid_subdivision(grid_context);
    }
    // Drag validation already uses PresetBundle's effective grid heights. Display
    // the same values without modifying the authored process preset.
    const double displayed_layer_height = process_layer_height == nullptr ? 0. : process_layer_height->value / grid_subdivision;
    const double displayed_initial_height = initial_layer_height == nullptr ? 0. : initial_layer_height->value / grid_subdivision;
    const auto format_layer_height = [](double height) {
        wxString result = wxString::Format("%.4f", height);
        while (result.EndsWith("0") && result.AfterLast('.').length() > 2)
            result.RemoveLast();
        return result;
    };
    const auto schedule_rebuild_cards = [&]() {
        rebuild_pending = true;
        if (active_chip || rebuild_queued)
            return;
        rebuild_queued = true;
        dialog.CallAfter([&]() {
            rebuild_queued = false;
            if (rebuild_pending && !active_chip)
                rebuild_cards();
        });
    };
    const auto nozzle_at = [&](const wxPoint& position) -> size_t {
        if (!card_panel->GetScreenRect().Contains(position))
            return 0;
        for (const auto& entry : cards) {
            if (entry.card->GetScreenRect().Contains(position))
                return entry.nozzle;
        }
        return 0;
    };
    const auto update_drag_hover = [&](const wxPoint& position) {
        if (active_chip == nullptr)
            return;
        const size_t target = nozzle_at(position);
        const size_t filament = active_chip->filament_id();
        wxColour feedback = incompatible_text;
        wxString message;
        for (const auto& [nozzle, card, selector] : cards) {
            const bool hovered = nozzle == target;
            const bool usable = assignment_is_usable(filament, nozzle);
            const auto status = grouping_status(compatibility, filament, nozzle - 1);
            const bool warning = usable && (status == CompatibilityStatus::Warning || status == CompatibilityStatus::SevereWarning);
            wxColour border;
            if (multi_diameter) {
                // Disabling the header makes Windows emboss the native nozzle label.
                selector->set_dimmed(!usable);
                border = usable ? (warning ? recommendation_text : matching_border) : card_border;
            }
            if (hovered) {
                if (!usable || warning) {
                    border = warning ? recommendation_text : incompatible_border;
                    feedback = warning ? recommendation_text : incompatible_text;
                    message = status == CompatibilityStatus::Forbidden && !nozzle_is_compatible(nozzle)
                        ? _L("This nozzle does not support the current filament.")
                        : assignment_message(filament, nozzle);
                } else if (!multi_diameter)
                    border = card_hover_border;
            }
            card->set_drop_feedback(hovered, border);
        }
        set_drag_message(message, message.empty() ? secondary_text : feedback);
    };
    const auto finish_drag = [&](size_t filament, const wxPoint& position, bool dropped) {
        const size_t target = dropped ? nozzle_at(position) : 0;
        active_chip = nullptr;
        for (const auto& entry : cards) {
            entry.selector->set_dimmed(false);
            entry.card->set_drop_feedback(false);
        }
        set_drag_message({}, secondary_text);
        // Rejected drops keep the original mapping and leave hover feedback cleared.
        if (target && filament < manual_map.size() && assignment_is_usable(filament, target) &&
            manual_map[filament] != static_cast<int>(target)) {
            manual_map[filament] = static_cast<int>(target);
            rebuild_pending = true;
        }
        if (rebuild_pending)
            schedule_rebuild_cards();
    };
    const auto build_cards = [&]() {
        wxFont title_font = metrics.font(Label::Body_13);
        title_font.SetWeight(wxFONTWEIGHT_BOLD);
        cards.clear();
        card_grid->Clear(true);

        unresolved_material_conflicts = 0;
        for (size_t filament : required_filaments)
            if (filament >= manual_map.size() || manual_map[filament] < 1 ||
                !assignment_is_usable(filament, size_t(manual_map[filament])))
                ++unresolved_material_conflicts;
        if (confirm_button != nullptr)
            confirm_button->Enable(unresolved_material_conflicts == 0);
        const std::vector<int>& map_to_display = manual_map;
        for (size_t nozzle = 1; nozzle <= nozzle_count; ++nozzle) {
            const bool compatible = nozzle_is_compatible(nozzle);
            // In multi-diameter mode the grid is merged into nozzle-specific bands after grouping.
            const auto &recommended = automatic_input.nozzle_recommendation;
            const bool show_height_notice = !compatible ||
                (!multi_diameter && !recommended.empty() && (nozzle > recommended.size() || !recommended[nozzle - 1]));
            CompatibilityStatus group_status = CompatibilityStatus::Allowed;
            wxString group_message;
            // Keep different causes and warnings separate. Equal messages share one list of slot numbers.
            std::map<std::pair<CompatibilityStatus, wxString>, wxString> grouped_ids;
            for (size_t filament : used_filament_ids) {
                if (map_to_display[filament] != static_cast<int>(nozzle))
                    continue;
                const auto status = grouping_status(compatibility, filament, nozzle - 1);
                if (status == CompatibilityStatus::Allowed)
                    continue;
                if (!compatible && (status == CompatibilityStatus::Warning || status == CompatibilityStatus::SevereWarning))
                    continue;
                const bool higher = Slic3r::filament_compatibility_priority(status) > Slic3r::filament_compatibility_priority(group_status);
                if (higher)
                    group_status = status;
                if (!multi_diameter && !higher)
                    continue;
                wxString reason = multi_diameter ? grouping_compatibility_reason(compatibility, filament, nozzle - 1)
                                           : grouping_compatibility_message(compatibility, filament, nozzle - 1, preset_names);
                if (multi_diameter && status == CompatibilityStatus::Forbidden) {
                    const size_t only_target = unique_target(filament);
                    if (only_target != 0 && grouping_status(compatibility, filament, only_target - 1) == CompatibilityStatus::Allowed)
                        reason += "\n" + wxString::Format(_L("Reassign to nozzle %d."), int(only_target));
                }
                if (std::find(required_filaments.begin(), required_filaments.end(), filament) == required_filaments.end())
                    reason += "\n" + _L("Compatibility will be checked again if this filament is used by the generated paths.");
                if (multi_diameter) {
                    auto &ids = grouped_ids[{status, reason}];
                    if (!ids.empty())
                        ids += _L(", ");
                    ids += wxString::Format("%02d", int(filament + 1));
                } else
                    group_message = reason;
            }
            const bool group_forbidden = group_status == CompatibilityStatus::Forbidden || group_status == CompatibilityStatus::InvalidConfiguration;
            const bool group_warning = group_status == CompatibilityStatus::Warning || group_status == CompatibilityStatus::SevereWarning;
            const wxColour border = !compatible || group_forbidden ? incompatible_border : group_warning ? recommendation_text : card_border;
            auto* card = new FilamentGroupingCard(card_panel, dialog_background, card_body_background, border);
            if (!compatible)
                card->SetToolTip(_L("The current process layer heights are incompatible with this nozzle."));
            auto* card_sizer = new wxBoxSizer(wxVERTICAL);

            auto* title = new FilamentGroupingCardSection(card, card_title_background, true, false);
            title->SetBackgroundColour(card_title_background);
            title->SetMinSize(wxSize(-1, metrics.dip(35)));
            auto* title_sizer = new wxBoxSizer(wxHORIZONTAL);
            auto* title_label = new wxStaticText(title, wxID_ANY,
                wxString::Format(_L("Nozzle %d"), static_cast<int>(nozzle)));
            title_label->SetFont(title_font);
            title_label->SetForegroundColour(compatible ? primary_text : incompatible_text);
            title_label->SetBackgroundColour(card_title_background);

            const Slic3r::NozzleVariantInfo selected_nozzle = bundle->get_selected_nozzle_variant(nozzle - 1);
            const auto *actual_nozzle = nozzle <= compatibility.nozzles.size() ? &compatibility.nozzles[nozzle - 1] : nullptr;
            const wxString diameter_label = compatibility.empty()
                ? wxString::Format("%.1fmm", selected_nozzle.nozzle_diameter)
                : actual_nozzle != nullptr
                    ? wxString::Format("%g mm - %s", actual_nozzle->diameter, grouping_flow_type(actual_nozzle->volume_type))
                    : _L("Unknown");
            auto* diameter_selector = new FilamentGroupingNozzleSelector(
                title, metrics, diameter_label, selector_background,
                compatible ? selector_border : incompatible_border,
                compatible ? primary_text : incompatible_text);

            cards.push_back({nozzle, card, diameter_selector});
            title_sizer->Add(title_label, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, metrics.dip(13));
            if (show_height_notice && compatibility.empty()) {
                auto* status = new wxStaticText(title, wxID_ANY, compatible ? _L("Outside recommended range") : _L("Unavailable"));
                status->SetFont(metrics.font(Label::Body_12));
                status->SetForegroundColour(compatible ? recommendation_text : incompatible_text);
                status->SetBackgroundColour(card_title_background);
                title_sizer->Add(status, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, metrics.dip(8));
            }
            title_sizer->AddStretchSpacer();
            title_sizer->Add(diameter_selector, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, metrics.dip(13));
            title->SetSizer(title_sizer);
            card_sizer->Add(title, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, metrics.dip(2));

            auto* body = new FilamentGroupingCardSection(card, card_body_background, false, true);
            body->SetBackgroundColour(card_body_background);
            auto* body_sizer = new wxBoxSizer(wxVERTICAL);
            const auto add_notice = [&](const wxString &message, bool forbidden) {
                auto *risk = new wxStaticText(body, wxID_ANY, message);
                risk->SetFont(metrics.font(Label::Body_12));
                risk->SetForegroundColour(forbidden ? incompatible_text : recommendation_text);
                risk->SetBackgroundColour(card_body_background);
                risk->Wrap(metrics.dip(386));
                risk->SetToolTip(message);
                body_sizer->Add(risk, 0, wxEXPAND | wxALL, metrics.dip(12));
            };
            if (compatible && !group_message.empty())
                add_notice(group_message, group_forbidden);
            for (auto it = grouped_ids.rbegin(); it != grouped_ids.rend(); ++it) {
                const auto &[status, reason] = it->first;
                add_notice(wxString::Format(_L("Filament %s: %s"), it->second, reason),
                           status == CompatibilityStatus::Forbidden || status == CompatibilityStatus::InvalidConfiguration);
            }
            if (show_height_notice && process_layer_height != nullptr && initial_layer_height != nullptr) {
                const double minimum = compatible
                    ? (selected_nozzle.min_layer_height > 0.0 ? selected_nozzle.min_layer_height : 0.2 * selected_nozzle.nozzle_diameter) : 0.0;
                const double maximum = compatible
                    ? (selected_nozzle.max_layer_height > 0.0 ? selected_nozzle.max_layer_height : 0.75 * selected_nozzle.nozzle_diameter)
                    : selected_nozzle.nozzle_diameter;
                auto* warning = new wxPanel(body, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
                warning->SetBackgroundColour(card_body_background);
                auto* warning_sizer = new wxBoxSizer(wxVERTICAL);
                auto* warning_title = new wxStaticText(warning, wxID_ANY,
                    compatible
                        ? _L("Usable, but printing quality may be affected.")
                        : _L("The current layer heights are outside the range supported by this nozzle."));
                warning_title->SetFont(metrics.font(Label::Body_13));
                warning_title->Wrap(metrics.dip(340));
                warning_title->SetForegroundColour(compatible ? recommendation_text : incompatible_text);
                warning_title->SetBackgroundColour(card_body_background);
                warning_sizer->Add(warning_title, 0, wxBOTTOM, metrics.dip(12));
                auto* supported_range = new wxStaticText(warning, wxID_ANY,
                    compatible
                        ? wxString::Format(_L("Recommended layer height range: %s-%s mm"),
                            format_layer_height(minimum), format_layer_height(maximum))
                        : wxString::Format(_L("Layer height and initial layer height must be greater than 0 and must not exceed the nozzle diameter (%s mm)."),
                            format_layer_height(selected_nozzle.nozzle_diameter)));
                supported_range->SetFont(metrics.font(Label::Body_12));
                supported_range->Wrap(metrics.dip(340));
                supported_range->SetForegroundColour(primary_text);
                supported_range->SetBackgroundColour(card_body_background);
                warning_sizer->Add(supported_range, 0, wxBOTTOM, metrics.dip(8));
                auto* current_heights = new wxStaticText(warning, wxID_ANY,
                    wxString::Format(multi_diameter
                        ? _L("Current effective first layer height: %s mm, layer height: %s mm")
                        : _L("Current preset first layer height: %s mm, layer height: %s mm"),
                        format_layer_height(displayed_initial_height), format_layer_height(displayed_layer_height)));
                current_heights->SetFont(metrics.font(Label::Body_12));
                current_heights->SetForegroundColour(primary_text);
                current_heights->SetBackgroundColour(card_body_background);
                current_heights->Wrap(metrics.dip(340));
                warning_sizer->Add(current_heights);
                warning->SetSizer(warning_sizer);
                body_sizer->AddStretchSpacer();
                body_sizer->Add(warning, 0, wxALIGN_CENTER_HORIZONTAL);
                body_sizer->AddStretchSpacer();
            }
            auto* chip_sizer = new wxGridSizer(0, 4, metrics.dip(8), metrics.dip(8));
            bool has_filament = false;
            for (const size_t filament : used_filament_ids) {
                if (map_to_display[filament] != static_cast<int>(nozzle))
                    continue;

                wxColour colour(colours[filament]);
                wxString display_name = from_u8(filament_types[filament]);
                if (m_vt_filament[filament] != nullptr) {
                    const wxColour sidebar_colour = m_vt_filament[filament]->color();
                    if (sidebar_colour.IsOk())
                        colour = sidebar_colour;

                    const wxString sidebar_name = m_vt_filament[filament]->name();
                    if (!sidebar_name.IsEmpty())
                        display_name = sidebar_name;
                }
                auto* chip = new FilamentGroupingChip(body, metrics, filament,
                    colour.IsOk() ? colour : wxColour("#4F5965"), display_name,
                    [&](FilamentGroupingChip* source) {
                        if (active_chip)
                            return false;
                        active_chip = source;
                        set_drag_message({}, secondary_text);
                        return true;
                    }, update_drag_hover, finish_drag);
                if (grouping_status(compatibility, filament, nozzle - 1) != CompatibilityStatus::Allowed)
                    chip->SetToolTip(multi_diameter ? assignment_message(filament, nozzle)
                                              : grouping_compatibility_message(compatibility, filament, nozzle - 1, preset_names));
                chip_sizer->Add(chip);
                has_filament = true;
            }
            if (has_filament) {
                body_sizer->Add(chip_sizer, 0, wxEXPAND | wxALL, metrics.dip(8));
            } else if (compatible || process_layer_height == nullptr || initial_layer_height == nullptr) {
                auto* empty = new wxStaticText(body, wxID_ANY, _L("No filament"));
                empty->SetFont(metrics.font(Label::Body_13));
                empty->SetForegroundColour(secondary_text);
                empty->SetBackgroundColour(card_body_background);
                body_sizer->AddStretchSpacer();
                body_sizer->Add(empty, 0, wxALIGN_CENTER_HORIZONTAL);
                body_sizer->AddStretchSpacer();
            }
            body->SetSizer(body_sizer);
            card_sizer->Add(body, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, metrics.dip(2));
            card->SetSizer(card_sizer);
            wxSize card_size(metrics.dip(422), metrics.dip(254));
            card_size.IncTo(card_sizer->GetMinSize());
            card->SetMinSize(card_size);
            card_grid->Add(card, 0, wxEXPAND);
        }
    };
    main_sizer->Add(card_panel, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, metrics.dip(8));

    confirm_button = dialog.finish_layout(main_sizer);
    confirm_button->Bind(wxEVT_BUTTON, [&](wxEvent&) {
        cancel_drag();
        if (unresolved_material_conflicts != 0)
            return;
        if (!validate_mixed_filament_nozzle_diameters(
                &dialog, manual_map, m_vt_filament.size(), slice_all, plate_index))
            return;

        std::string manual_error;
        (void) Slic3r::resolve_effective_filament_map(
            Slic3r::fmmManual, manual_map, structural_input, &manual_error);
        if (!manual_error.empty()) {
            Slic3r::GUI::MessageDialog(&dialog, from_u8(manual_error), _L("Filament grouping"),
                                       wxOK | wxICON_WARNING).ShowModal();
            return;
        }
        end_dialog(wxID_OK);
    });

    // Measure the actual rows and native window decorations. Keep the footer
    // at its system size and only shrink the content when the work area requires it.
    const auto apply_dialog_dpi_layout = [&](bool keep_screen_position) {
        if (active_chip) {
            rebuild_pending = true;
            return;
        }
        rebuild_pending = false;
        const wxRect display_area = wxDisplay(keep_screen_position ? &dialog : dialog_parent).GetClientArea();
        const int margin = dialog.FromDIP(12);
        const wxSize available(std::max(1, display_area.width - 2 * margin),
                               std::max(1, display_area.height - 2 * margin));
        dialog.Freeze();
        metrics.scale = 1.0;
        wxSize desired_size;
        constexpr int max_passes = 5;
        for (int pass = 1; pass <= max_passes; ++pass) {
            const int gap = metrics.dip(8);
            card_grid->SetVGap(gap);
            card_grid->SetHGap(gap);
            main_sizer->GetItem(description)->SetBorder(gap);
            main_sizer->GetItem(card_panel)->SetBorder(gap);
            description_bottom_gap->SetMinSize(wxSize(0, gap));
            description->SetFont(metrics.font(Label::Body_13));
            description->SetLabel(drag_hint);
            description->Wrap(metrics.dip(850));
            description->SetMinSize(wxSize(1, std::max(metrics.dip(36), 2 * description->GetCharHeight())));

            build_cards();
            const wxSize grid_size = card_grid->GetMinSize();
            card_panel->SetMinSize(grid_size);
            wxSize client = dialog.GetSizer()->GetMinSize();
            client.x = std::max(client.x, metrics.dip(892));
            desired_size = dialog.ClientToWindowSize(client);
            if (pass == max_passes || display_area.IsEmpty() ||
                (desired_size.x <= available.x && desired_size.y <= available.y))
                break;

            // Exclude fixed chrome from the scale ratio. Remeasure after scaling
            // because font rounding and wrapped warnings can change row heights.
            const double width_ratio = double(available.x) / desired_size.x;
            const double height_ratio = 1.0 + double(available.y - desired_size.y) / std::max(1, grid_size.y);
            metrics.scale *= std::max(0.5, std::min(width_ratio, height_ratio) * 0.99);
        }
        dialog.SetMinSize(desired_size);
        dialog.SetSize(desired_size);
        dialog.Layout();
        card_panel->Layout();
        dialog.Thaw();
        dialog.Refresh(true);

        if (!keep_screen_position)
            dialog.CenterOnParent();
        if (!display_area.IsEmpty()) {
            wxPoint position = dialog.GetPosition();
            const wxSize actual_size = dialog.GetSize();
            const int max_x = std::max(display_area.GetLeft(),
                                       display_area.GetRight() - actual_size.GetWidth() + 1);
            const int max_y = std::max(display_area.GetTop(),
                                       display_area.GetBottom() - actual_size.GetHeight() + 1);
            position.x = std::clamp(position.x, display_area.GetLeft(), max_x);
            position.y = std::clamp(position.y, display_area.GetTop(), max_y);
            dialog.SetPosition(position);
        }
    };

    rebuild_cards = [&]() { apply_dialog_dpi_layout(true); };
    dialog.Bind(wxEVT_DPI_CHANGED, [&](wxDPIChangedEvent& event) {
        event.Skip();
        dialog.CallAfter([&]() { apply_dialog_dpi_layout(true); });
    });
    dialog.Bind(wxEVT_CLOSE_WINDOW, [&](wxCloseEvent&) { end_dialog(wxID_CANCEL); });
    dialog.Bind(wxEVT_CHAR_HOOK, [&](wxKeyEvent& event) {
        if (event.GetKeyCode() == WXK_ESCAPE) {
            if (active_chip)
                cancel_drag();
            else
                end_dialog(wxID_CANCEL);
        } else {
            event.Skip();
        }
    });
    apply_dialog_dpi_layout(false);

    const int dialog_result = dialog.ShowModal();
    cancel_drag();
    dialog.DeletePendingEvents();
    if (dialog_result != wxID_OK)
        return false;
    if (dialog_confirmed)
        *dialog_confirmed = true;

    const Slic3r::FilamentMapMode selected_mode = Slic3r::fmmManual;
    std::string manual_error;
    std::vector<int> selected_map = Slic3r::resolve_effective_filament_map(
        selected_mode, manual_map, structural_input, &manual_error);
    if (!manual_error.empty())
        return false;
    const std::vector<int> selected_map_2 = Slic3r::build_filament_map_2(selected_map);
    const std::vector<int> selected_volume_map = grouping_volume_map(*bundle, selected_map.size());
    const auto* saved_mode_option =
        project_config->option<Slic3r::ConfigOptionEnum<Slic3r::FilamentMapMode>>("filament_map_mode", false);
    const auto* saved_map_2_option = project_config->option<Slic3r::ConfigOptionInts>("filament_map_2", false);
    const auto* saved_volume_map_option =
        project_config->option<Slic3r::ConfigOptionInts>("filament_volume_map", false);
    const bool changed = bundle->m_project_filament_mapping_pending ||
                         saved_mode_option == nullptr || saved_mode_option->value != selected_mode ||
                         saved_map_option == nullptr || saved_map_option->values != selected_map ||
                         saved_map_2_option == nullptr || saved_map_2_option->values != selected_map_2 ||
                         saved_volume_map_option == nullptr || saved_volume_map_option->values != selected_volume_map;
    if (!changed) {
        // Accepting the displayed assignment also confirms an unchanged initial map.
        bundle->set_preserve_project_filament_mapping(true);
        return true;
    }

    if (sync_on_confirm && !synchronize_nozzle_type_sources())
        return false;
    Slic3r::DynamicPrintConfig new_project_config = *project_config;
    new_project_config.option<Slic3r::ConfigOptionEnum<Slic3r::FilamentMapMode>>("filament_map_mode", true)->value = selected_mode;
    new_project_config.option<Slic3r::ConfigOptionInts>("filament_map", true)->values = selected_map;
    new_project_config.option<Slic3r::ConfigOptionInts>("filament_map_2", true)->values = selected_map_2;
    new_project_config.option<Slic3r::ConfigOptionInts>("filament_volume_map", true)->values = selected_volume_map;
    replacements.apply_confirmed(new_project_config, bundle->printers.get_edited_preset().config);
    project_config->apply(new_project_config);
    bundle->m_project_filament_mapping_pending = !replacements.deferred.empty();
    bundle->set_preserve_project_filament_mapping(!bundle->m_project_filament_mapping_pending);

    for (size_t i = 0; i < m_vt_filament.size(); ++i) {
        if (m_vt_filament[i] != nullptr) {
            m_vt_filament[i]->set_nozzle_no(selected_map[i]);
            if (direct_feed_slice && pending_manual_map)
                m_vt_filament[i]->update(false);
        }
    }

    if (mapping_changed != nullptr)
        *mapping_changed = true;
    auto runtime = bundle->full_config();
    Slic3r::refresh_remapped_flush_volumes(*bundle, runtime, saved_map);
    Slic3r::GUI::wxGetApp().plater()->update_project_dirty_from_presets();
    Slic3r::GUI::wxGetApp().plater()->on_config_change(runtime);
    Slic3r::GUI::wxGetApp().plater()->invalid_slice_result_need_reslice();
    return true;
}

void FilamentPanel::on_filament_wheel(wxMouseEvent& event)
{
    if (event.GetWheelAxis() != wxMOUSE_WHEEL_VERTICAL || event.ControlDown() ||
        !m_filament_scrolled->HasVerticalOverflow()) {
        event.Skip();
        return;
    }
    const int delta = event.GetWheelDelta();
    if (delta <= 0) return;
    m_filament_wheel_rotation += event.GetWheelRotation();
    const int rows = m_filament_wheel_rotation / delta;
    m_filament_wheel_rotation %= delta;
    if (rows != 0)
        m_filament_scrolled->Scroll(0, m_filament_scrolled->GetViewStart().y - rows);
}

bool FilamentPanel::add_filament()
{
	if (m_vt_filament.size() == m_max_count)
	{
		return false;
	}

	FilamentItem::Data data;
	data.index = m_vt_filament.size();
	data.name = "PLA";
	data.small_state = m_vt_filament.size() >= m_small_count;
	//layout
	this->to_small(data.small_state);

	//add
	FilamentItem* filament = new FilamentItem(
        m_filament_content, data, wxSize(FromDIP(FILAMENT_BTN_WIDTH), FromDIP(FILAMENT_BTN_HEIGHT)));
    filament->Bind(wxEVT_MOUSEWHEEL, &FilamentPanel::on_filament_wheel, this);
    for (wxWindow* child : filament->GetChildren()) {
        if (auto* button = dynamic_cast<FilamentButton*>(child)) {
            button->Bind(wxEVT_MOUSEWHEEL, &FilamentPanel::on_filament_wheel, this);
            for (wxWindow* icon : button->GetChildren())
                icon->Bind(wxEVT_MOUSEWHEEL, &FilamentPanel::on_filament_wheel, this);
        }
    }
	if (const auto* map = wxGetApp().preset_bundle->project_config.option<Slic3r::ConfigOptionInts>("filament_map", false)) {
		if (data.index < map->values.size())
			filament->set_nozzle_no(map->values[data.index]);
	}

	filament->Bind(wxEVT_BUTTON, [this](wxEvent& e) {
		for (auto& f : this->m_vt_filament)
		{
			if (f->is_checked())
			{
				f->set_checked(false);
			}
		}
		});

	m_vt_filament.push_back(filament);
	m_sizer->Add(filament, wxSizerFlags().Border(wxALL, FromDIP(FILAMENT_CARD_MARGIN_DIP)));
    // Sidebar batches slot changes under a card update lock. Its final
    // update() sizes the grid once, after the new cards have their colors.
    if (!IsFrozen() || !GetContainingSizer()) {
        update_scroll_height();
        GetParent()->Layout();
    }

    std::string res = wxGetApp().app_config->get("is_currentMachine_Colors");
    bool isColors = res == "1";
    // Adding a slot must preserve the existing slots' device mappings and colors.
    const bool use_f030_rack = is_f030_rack_mode(DM::DataCenter::Ins().get_current_device_data());
    filament->update_box_sync_state(isColors, use_f030_rack ? wxString("EXT") : wxString());
	refresh_filament_grouping_visibility();
	return true;
}

#ifdef __WXMSW__
void FilamentItem::set_sidebar_resizing(bool resizing)
{
    m_btn_color->set_sidebar_resizing(resizing);
    m_btn_param_list->set_sidebar_resizing(resizing);
}

void FilamentPanel::set_sidebar_resizing(bool resizing)
{
    for (auto* item : m_vt_filament)
        item->set_sidebar_resizing(resizing);
}
#endif

void FilamentPanel::reflow_for_width()
{
    if (wxWindow* parent = GetParent()) {
        const int width = parent->GetClientSize().GetWidth();
        if (width > 0) {
            SetMinSize(wxSize(0, -1));
            SetSize(wxSize(width, GetSize().GetHeight()));
            InvalidateBestSize();
        }
    }

    update_scroll_height();
    Layout();
}

void FilamentPanel::update_scroll_height()
{
    if (!m_filament_scrolled || !m_sizer)
        return;

    const int grid_inset = FromDIP(FILAMENT_GRID_INSET_DIP);
    const int card_margin = FromDIP(FILAMENT_CARD_MARGIN_DIP);
    const int card_height = FromDIP(FILAMENT_BTN_HEIGHT);
    const int row_height = card_height + 2 * card_margin;
    // Pick the columns before the scrollbar takes space. A taller list must
    // shrink its cards, not wrap a column and create even more rows.
    const int regular_width = FromDIP(FILAMENT_BTN_WIDTH);
    const int width = std::max(0, GetClientSize().x - 2 * grid_inset);
    const int columns = std::max(FILAMENT_COMPACT_COLUMNS, width / (regular_width + 2 * card_margin));
    m_sizer->SetCols(columns);
    const int rows = (static_cast<int>(m_vt_filament.size()) + columns - 1) / columns;
    constexpr int max_visible_rows = 5;
    const bool show_scrollbar = rows > max_visible_rows;
    const int height = std::min(rows, max_visible_rows) * row_height;

    auto* viewport_row = m_filament_scrolled->GetContainingSizer();
    viewport_row->GetItem(m_filament_scrolled)->SetBorder(grid_inset);
    // The final row already includes one card margin inside the viewport.
    m_box_sizer->GetItem(viewport_row)->SetBorder(FromDIP(Slic3r::GUI::settings_material_bottom_gap_dip) - card_margin);
    const int bar_width = show_scrollbar ? FromDIP(Slic3r::GUI::settings_process_scrollbar_width) : grid_inset;
    m_filament_scrollbar->SetMinSize(wxSize(bar_width, 0));
    m_filament_scrolled->SetMinSize(wxSize(0, height));
    m_filament_scrolled->SetMaxSize(wxSize(-1, height));
    m_box_sizer->Layout();

    // Size the cards against the viewport width after reserving the scrollbar track.
    const int content_width = m_filament_scrolled->GetClientSize().x;
    const int card_width = std::clamp(content_width / columns - 2 * card_margin, 1, regular_width);
    const wxSize card_size(card_width, card_height);
    for (auto* layout_item : m_sizer->GetChildren()) {
        layout_item->SetBorder(card_margin);
        if (layout_item->GetWindow()->GetMinSize() != card_size)
            layout_item->SetMinSize(card_size);
    }
    int scroll_unit_x, scroll_unit_y;
    m_filament_scrolled->GetScrollPixelsPerUnit(&scroll_unit_x, &scroll_unit_y);
    if (scroll_unit_y != row_height)
        m_filament_scrolled->SetScrollRate(0, row_height);

    const int content_height = rows * row_height;
    m_filament_scrolled->SetVirtualSize(content_width, content_height);
    if (!show_scrollbar)
        m_filament_scrolled->Scroll(0, 0);
    const wxPoint origin = m_filament_scrolled->CalcScrolledPosition(wxPoint(0, 0));
    m_filament_content->SetSize(origin.x, origin.y, content_width, content_height);
    m_filament_content->Layout();
    m_filament_scrolled->RefreshScrollbar();
}

void FilamentPanel::update_box_filament_sync_state(bool sync)
{
	for (auto& f : this->m_vt_filament)
	{
		f->update_box_sync_state(sync);
	}

	Refresh();
}

void FilamentPanel::reset_filament_sync_state()
{
    const bool use_f030_rack = is_f030_rack_mode(DM::DataCenter::Ins().get_current_device_data());
	for (auto& f : this->m_vt_filament)
	{
        f->update_box_sync_state(true, use_f030_rack ? wxString("EXT") : wxString());
		f->update_box_sync_color("#ffffff");
        f->resetCFS(!use_f030_rack);
	}
}

void FilamentPanel::reset_device_filament_mapping_to_cfs()
{
    const bool use_f030_rack = is_f030_rack_mode(DM::DataCenter::Ins().get_current_device_data());
    for (auto& item : this->m_vt_filament) {
        if (!item)
            continue;

        item->update_box_sync_state(true, use_f030_rack ? wxString("EXT") : wxString());
        item->update_box_sync_color("#ffffff");
        item->resetCFS(!use_f030_rack);
        item->Refresh();
    }

    Refresh();
}

std::string FilamentPanel::get_filament_map_string()
{
    wxString mapstr = "";
    for (auto& item : this->m_vt_filament) {
             mapstr +=  wxString::Format("%s;", item->boxname());
    }
    return mapstr.ToStdString();
}
void FilamentPanel::updateLastFilament(const std::vector<std::string>& presetName)
{
    int i = 0;
    for (auto& item : this->m_vt_filament) {
        if (i >= presetName.size())
            break;
        item->set_filament_selection(from_u8(presetName[i++]));
    }
}

void FilamentPanel::backup_extruder_colors()
{
    m_backup_extruder_colors.clear();

    m_backup_extruder_colors = Slic3r::GUI::wxGetApp().plater()->get_extruder_colors_from_plater_config();
}

void FilamentPanel::restore_prev_extruder_colors()
{
	if(m_backup_extruder_colors.size() == 0)
        return;
    
    std::vector<int> plate_extruders;
    for(int i = 0; i < m_backup_extruder_colors.size(); i++)
    {
        plate_extruders.emplace_back(i+1);
    }

    // get current color
    Slic3r::DynamicPrintConfig* cfg    = &Slic3r::GUI::wxGetApp().preset_bundle->project_config;
    auto colors = static_cast<Slic3r::ConfigOptionStrings*>(cfg->option("filament_colour")->clone());

	int extruderId = 0;  
	for(int i = 0; i < m_backup_extruder_colors.size(); i++)
	{
        extruderId = plate_extruders[i]-1;

        if(extruderId < 0 || extruderId >= colors->values.size()) continue;

        colors->values[extruderId]       = m_backup_extruder_colors[i];

    }

	cfg->set_key_value("filament_colour", colors);

	Slic3r::GUI::wxGetApp().plater()->get_view3D_canvas3D()->update_volumes_colors_by_config(cfg);

	Slic3r::GUI::wxGetApp().plater()->update_all_plate_thumbnails(true);
}

std::vector<FilamentItem*> FilamentPanel::get_filament_items() 
{
    return m_vt_filament; 
}

namespace {

struct AutoMappingPreparation
{
    std::vector<std::pair<int, DM::Material>> valid_materials;
    std::map<std::string, std::string>        enabled_profiles;
    bool                                      is_cfs_mini      = false;
    bool                                      profile_available = false;
    long long                                 profile_wait_ms   = 0;
    long long                                 prepare_ms        = 0;
    std::string                               error;
};

std::string normalize_material_field(std::string value)
{
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), [](unsigned char ch) { return !std::isspace(ch); }));
    value.erase(std::find_if(value.rbegin(), value.rend(), [](unsigned char ch) { return !std::isspace(ch); }).base(), value.end());
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

std::string material_name_prefix(const std::string& value)
{
    const size_t at = value.find('@');
    return at == std::string::npos ? value : value.substr(0, at);
}

std::string material_key(const std::string& vendor, const std::string& type, const std::string& name)
{
    return normalize_material_field(vendor) + '\x1f' + normalize_material_field(type) + '\x1f' + normalize_material_field(name);
}

AutoMappingPreparation prepare_auto_mapping(const DM::Device& device_data,
                                            const std::map<std::string, std::string>& currently_enabled)
{
    AutoMappingPreparation result;
    const auto prepare_started_at = std::chrono::steady_clock::now();

    std::unordered_set<std::string> device_material_keys;
    for (const auto& material_box : device_data.materialBoxes) {
        if (material_box.box_type != 0 && material_box.box_type != 2)
            continue;

        result.is_cfs_mini |= material_box.box_type == 2;
        for (const auto& material : material_box.materials) {
            if (material.color.empty())
                continue;
            result.valid_materials.emplace_back(material_box.box_id, material);
            device_material_keys.emplace(material_key(material.vendor, material.type, material.name));
        }
    }

    if (result.valid_materials.empty()) {
        result.error = "No valid device filament was found";
        return result;
    }

    const auto wait_started_at = std::chrono::steady_clock::now();
    auto* loader = Slic3r::ProfileFamilyLoader::get_instance();
    loader->wait_until_loaded();
    result.profile_wait_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - wait_started_at).count();

    json filament_profiles;
    loader->get_filament_result(filament_profiles);
    if (!filament_profiles.is_object()) {
        result.error = "Filament profile cache is unavailable";
        return result;
    }

    for (auto it = filament_profiles.begin(); it != filament_profiles.end(); ++it) {
        if (!it.value().is_object())
            continue;

        const bool was_enabled = currently_enabled.find(it.key()) != currently_enabled.end();
        if (was_enabled) {
            result.enabled_profiles[it.key()] = "true";
            result.profile_available = true;
            continue;
        }

        const std::string vendor = it.value().value("vendor", "");
        const std::string type   = it.value().value("type", "");
        const std::string name   = material_name_prefix(it.value().value("name", ""));
        if (device_material_keys.find(material_key(vendor, type, name)) != device_material_keys.end())
            result.enabled_profiles[it.key()] = "true";
    }

    result.prepare_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - prepare_started_at).count();
    return result;
}

// Resolve device names without changing a combobox or a live preset selection.
std::string resolve_device_filament_preset(const Slic3r::PresetBundle& bundle,
                                          const std::string& current_name,
                                          const std::string& requested_name)
{
    const std::string clean_name = Slic3r::Preset::remove_suffix_modified(requested_name);
    if (clean_name.empty())
        return {};
    const auto selectable = [&current_name](const Slic3r::Preset& preset) {
        return preset.name == current_name || (preset.is_visible && preset.is_compatible);
    };
    if (const auto* preset = bundle.filaments.find_preset(clean_name, false))
        return selectable(*preset) ? preset->name : std::string();

    if (const auto* current = bundle.filaments.find_preset(current_name, false)) {
        const std::string label = bundle.get_preset_display_name_with_material_alias(
            Slic3r::Preset::TYPE_FILAMENT, *current);
        if (Slic3r::Preset::remove_suffix_modified(label) == clean_name)
            return current->name;
    }
    const std::string resolved = bundle.get_preset_name_by_alias(Slic3r::Preset::TYPE_FILAMENT, clean_name);
    if (const auto* preset = bundle.filaments.find_preset(resolved, false))
        if (selectable(*preset))
            return preset->name;

    for (const auto& preset : bundle.filaments.get_presets()) {
        if (preset.is_default || !selectable(preset))
            continue;
        if (Slic3r::Preset::remove_suffix_modified(preset.label(true)) == clean_name ||
            Slic3r::Preset::remove_suffix_modified(preset.label(false)) == clean_name ||
            Slic3r::Preset::remove_suffix_modified(bundle.get_preset_display_name_with_material_alias(
                Slic3r::Preset::TYPE_FILAMENT, preset)) == clean_name)
            return preset.name;
    }
    return {};
}

} // namespace

bool FilamentPanel::SetFilamentProfile(const std::map<std::string, std::string>& section_new)
{
    if (section_new.empty() || wxGetApp().app_config == nullptr || wxGetApp().preset_bundle == nullptr)
        return false;

    const auto current_section = wxGetApp().app_config->has_section(Slic3r::AppConfig::SECTION_FILAMENTS) ?
                                     wxGetApp().app_config->get_section(Slic3r::AppConfig::SECTION_FILAMENTS) :
                                     std::map<std::string, std::string>();
    if (current_section == section_new)
        return false;

    Slic3r::AppConfig appconfig;
    appconfig.set_section(Slic3r::AppConfig::SECTION_FILAMENTS, section_new);
    for (auto& preset : wxGetApp().preset_bundle->filaments)
        preset.set_visible_from_appconfig(appconfig);

    wxGetApp().app_config->set_section(Slic3r::AppConfig::SECTION_FILAMENTS, section_new);
    wxGetApp().app_config->save();
    return true;
}


std::vector<Slic3r::GUI::DeviceFilamentChoice> Slic3r::GUI::build_device_filament_choices(const PresetBundle& bundle, size_t filament)
{
    std::vector<DeviceFilamentChoice> result;
    if (filament >= bundle.filament_presets.size()) return result;
    const std::string mac = get_preset_bound_device_mac(bundle.printers.get_selected_preset());
    if (mac.empty()) return result;
    auto device_json = DM::DataCenter::Ins().find_printer_by_mac(mac);
    DM::Device device;
    if (device_json.is_object()) device = DM::Device::deserialize(device_json);
    if (!device.valid) {
        const auto& current = DM::DataCenter::Ins().get_current_device_data();
        if (current.valid && current.mac == mac) {
            device = current;
            device_json = DM::DataCenter::Ins().get_current_device();
        }
    }
    if (!device.valid || device.mac != mac) return result;
    const bool multi = has_nozzle_type_parameters(bundle.printers.get_edited_preset().config) &&
        multi_nozzle_diameter_mode_enabled(bundle.project_config);
    const auto nozzle_list = device_json.find("nozzleList");
    const nlohmann::json* reported_nozzles = nullptr;
    if (multi && nozzle_list != device_json.end() && nozzle_list->is_object()) {
        const auto entries = nozzle_list->find("nozzles");
        if (entries != nozzle_list->end() && entries->is_array())
            reported_nozzles = &*entries;
    }
    auto boxes = device.materialBoxes;
    std::sort(boxes.begin(), boxes.end(), [](const auto& a, const auto& b) { return a.box_id < b.box_id; });
    size_t nozzle_base = 0;
    for (auto& box : boxes) {
        if (box.box_type != 0 && box.box_type != 1 && box.box_type != 2) continue;
        std::sort(box.materials.begin(), box.materials.end(), [](const auto& a, const auto& b) { return a.material_id < b.material_id; });
        for (const auto& material : box.materials) {
            if (material.color.empty() || material.material_id < 0) continue;
            DeviceFilamentChoice choice;
            choice.device_mac = mac;
            choice.box_id = box.box_id;
            choice.material_id = material.material_id;
            choice.requested_name = material.name;
            choice.user_material = material.userMaterial;
            const wxColour color = RemotePrint::Utils::hex_string_to_wxcolour(material.color);
            if (!color.IsOk()) continue;
            choice.color = into_u8(color.GetAsString(wxC2S_HTML_SYNTAX));
            choice.source_label = box.box_type == 1 ? wxString("EXT") :
                wxString::Format("%d%c", box.box_id, 'A' + material.material_id % 4);
            const std::string& current = bundle.filament_presets[filament];
            const Preset* exact = bundle.filaments.find_preset(Preset::remove_suffix_modified(material.name), false);
            if (!multi) {
                // In single-diameter mode rows select material and color only. If a
                // device material has no compatible preset, preserve the current recipe.
                choice.preset_name = resolve_device_filament_preset(bundle, current, material.name);
                if (choice.preset_name.empty() && !material.type.empty())
                    choice.preset_name = resolve_device_filament_preset(bundle, current, "Generic " + material.type);
                if (choice.preset_name.empty())
                    choice.preset_name = current;
                const auto *preset = bundle.filaments.find_preset(choice.preset_name, false);
                if (preset && !bundle.is_filament_compatible_with_single_diameter(*preset)) {
                    choice.enabled = false;
                    choice.reason = _L("This nozzle specification is not supported.");
                }
            } else try {
                // The device reports nozzles in physical order; an empty CFS slot
                // must not shift the nozzle corresponding to any later slot.
                const size_t physical = nozzle_base + size_t(material.material_id % 4);
                if (box.box_type == 1 || reported_nozzles == nullptr || physical >= reported_nozzles->size())
                    throw ConfigurationError("The device has not reported a nozzle specification for this slot");
                const auto& report = (*reported_nozzles)[physical];
                if (!report.is_object() || !report.contains("diameter") || !report["diameter"].is_number() ||
                    !report.contains("flow") || !report["flow"].is_number_integer())
                    throw ConfigurationError("The device has not reported a valid nozzle specification for this slot");
                NozzleVariantInfo variant;
                variant.nozzle_diameter = report["diameter"].get<double>();
                if (!std::isfinite(variant.nozzle_diameter) || variant.nozzle_diameter <= 0.0)
                    throw ConfigurationError("The device has not reported a valid nozzle diameter for this slot");
                variant.nozzle_volume_type = report["flow"] == 1 ? nvtHighFlow : nvtStandard;
                choice.physical_nozzle = int(physical);
                choice.nozzle_diameter = variant.nozzle_diameter;
                choice.nozzle_volume_type = variant.nozzle_volume_type;
                choice.preset_name = exact ? exact->name : resolve_device_filament_preset(bundle, current, material.name);
                if (choice.preset_name.empty() && !material.type.empty())
                    choice.preset_name = resolve_device_filament_preset(bundle, current, "Generic " + material.type);
                choice.preset_name = bundle.resolve_device_filament_recipe(choice.preset_name, physical, variant).name;
            } catch (const ConfigurationError& error) {
                choice.enabled = false;
                choice.reason = from_u8(error.what());
            }
            result.push_back(std::move(choice));
        }
        if (box.box_type != 1) nozzle_base += box.box_type == 0 ? 4 : 1;
    }
    return result;
}

bool Slic3r::GUI::apply_device_filament_choice(size_t filament, const DeviceFilamentChoice& choice)
{
    auto* bundle = wxGetApp().preset_bundle;
    auto* plater = wxGetApp().plater();
    if (bundle == nullptr || plater == nullptr || !choice.enabled) return false;
    const auto selection_started = std::chrono::steady_clock::now();
    LoginTip::getInstance().resetHasSkipToLogin();
    const int login = LoginTip::getInstance().isFilamentUserMaterialValid(choice.user_material);
    if (login != 0 && login != 1) return false;
    try {
        // A login dialog can dispatch device changes. Validate the source again before committing.
        const auto fresh = build_device_filament_choices(*bundle, filament);
        const auto source = std::find_if(fresh.begin(), fresh.end(), [&](const auto& item) {
            return item.enabled && item.device_mac == choice.device_mac && item.box_id == choice.box_id &&
                item.material_id == choice.material_id && item.requested_name == choice.requested_name &&
                item.user_material == choice.user_material && item.color == choice.color && item.physical_nozzle == choice.physical_nozzle &&
                std::abs(item.nozzle_diameter - choice.nozzle_diameter) < EPSILON &&
                item.nozzle_volume_type == choice.nozzle_volume_type;
        });
        if (source == fresh.end()) throw ConfigurationError("The device filament changed. Please select it again.");
        const auto resolved_at = std::chrono::steady_clock::now();
        const std::string old_printer = bundle->printers.get_selected_preset_name();
        const std::string old_process = bundle->prints.get_selected_preset_name();
        const auto old_presets = bundle->filament_presets;
        const auto old_colors = bundle->project_config.option<ConfigOptionStrings>("filament_colour")->values;
        const auto old_diameters = bundle->project_config.option<ConfigOptionStrings>("filament_diameter_map")->values;
        const auto old_mapping = bundle->project_config.option<ConfigOptionInts>("filament_map")->values;
        const auto old_flows = bundle->project_config.option<ConfigOptionInts>("filament_volume_map")->values;
        NozzleVariantInfo variant;
        variant.nozzle_diameter = source->nozzle_diameter;
        variant.nozzle_volume_type = source->nozzle_volume_type;
        bool hardware_changed = false;
        if (source->physical_nozzle >= 0) {
            const auto installed = bundle->get_selected_nozzle_variant(size_t(source->physical_nozzle));
            hardware_changed = std::abs(installed.nozzle_diameter - variant.nozzle_diameter) >= EPSILON ||
                installed.nozzle_volume_type != variant.nozzle_volume_type;
        }
        // Reuse the runtime configuration produced by atomic validation.
        DynamicPrintConfig runtime_config;
        if (!bundle->select_device_filament(filament, source->preset_name, source->color,
                variant.nozzle_diameter > 0.0 ? &variant : nullptr, source->physical_nozzle, &runtime_config))
            return true;
        const auto committed_at = std::chrono::steady_clock::now();
        plater->reset_scene_filament_source_snapshot();
        if (hardware_changed || old_printer != bundle->printers.get_selected_preset_name() ||
            old_process != bundle->prints.get_selected_preset_name()) {
            plater->refresh_nozzle_configuration();
        } else {
            // A per-slot material pick does not change installed hardware or process presets.
            // Refresh only cards whose recipe, appearance or mapping actually changed.
            const auto changed_at = [](const auto& before, const auto& after, size_t index) {
                return index >= before.size() || index >= after.size() || before[index] != after[index];
            };
            const auto& colors = bundle->project_config.option<ConfigOptionStrings>("filament_colour")->values;
            const auto& diameters = bundle->project_config.option<ConfigOptionStrings>("filament_diameter_map")->values;
            const auto& mapping = bundle->project_config.option<ConfigOptionInts>("filament_map")->values;
            const auto& flows = bundle->project_config.option<ConfigOptionInts>("filament_volume_map")->values;
            if (auto* panel = dynamic_cast<FilamentPanel*>(plater->sidebar().filament_panel())) {
                for (size_t index = 0; index < bundle->filament_presets.size(); ++index) {
                    if (index == filament || changed_at(old_presets, bundle->filament_presets, index) ||
                        changed_at(old_colors, colors, index) || changed_at(old_diameters, diameters, index) ||
                        changed_at(old_mapping, mapping, index) || changed_at(old_flows, flows, index))
                        panel->update(int(index), false);
                }
            }
            bundle->filaments.update_dirty();
            if (auto* tab = wxGetApp().get_tab(Preset::TYPE_FILAMENT)) {
                tab->update_filament_nozzle_variant_switch(true);
                tab->reload_config();
                tab->update_preset_choice();
                tab->update_changed_ui();
            }
            plater->sidebar().update_dynamic_filament_list();
            plater->on_config_change(runtime_config);
            plater->update_project_dirty_from_presets();
            plater->invalid_slice_result_need_reslice();
            if (auto* canvas = plater->get_current_canvas3D()) {
                canvas->set_as_dirty();
                canvas->request_extra_frames(3);
            }
            wxGetApp().imgui()->set_requires_extra_frame();
        }
        const auto refreshed_at = std::chrono::steady_clock::now();
        plater->sidebar().update_mixed_filament_panel(true);
        if (wxGetApp().app_config->get("auto_calculate") == "true" ||
            wxGetApp().app_config->get("auto_calculate_when_filament_change") == "true")
            plater->sidebar().auto_calc_flushing_volumes(int(filament));
        auto &config = *wxGetApp().app_config;
        bundle->export_selections(config);
        if (hardware_changed && multi_nozzle_diameter_mode_enabled(bundle->project_config)) {
            bundle->remember_nozzle_selection(config, true);
            config.save();
        }
        Slic3r::put_other_changes();
        const auto elapsed_ms = [](auto start, auto end) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
        };
        const auto finished_at = std::chrono::steady_clock::now();
        BOOST_LOG_TRIVIAL(info) << "CFS selection timings: slot=" << filament
            << ", resolve_ms=" << elapsed_ms(selection_started, resolved_at)
            << ", commit_ms=" << elapsed_ms(resolved_at, committed_at)
            << ", refresh_ms=" << elapsed_ms(committed_at, refreshed_at)
            << ", finalize_ms=" << elapsed_ms(refreshed_at, finished_at)
            << ", total_ms=" << elapsed_ms(selection_started, finished_at);
        return true;
    } catch (const ConfigurationError& error) {
        MessageDialog(plater, from_u8(error.what()), _L("Error"), wxOK | wxICON_ERROR).ShowModal();
        return false;
    }
}

void FilamentPanel::on_auto_mapping_filament(const DM::Device& device_data,
                                             AutoMappingCompletion completion,
                                             AutoMappingValidator validator)
{
    const auto enabled_filaments = wxGetApp().app_config != nullptr &&
                                           wxGetApp().app_config->has_section(Slic3r::AppConfig::SECTION_FILAMENTS) ?
                                       wxGetApp().app_config->get_section(Slic3r::AppConfig::SECTION_FILAMENTS) :
                                       std::map<std::string, std::string>();
    const std::weak_ptr<int> lifetime_token = m_lifetime_token;

    boost::thread worker = Slic3r::create_thread(
        [this, lifetime_token, device_data, enabled_filaments, completion = std::move(completion),
         validator = std::move(validator)]() mutable {
            Slic3r::set_current_thread_name("auto-filament-map");
            AutoMappingPreparation preparation;
            try {
                preparation = prepare_auto_mapping(device_data, enabled_filaments);
            } catch (const std::exception& e) {
                preparation.error = e.what();
            } catch (...) {
                preparation.error = "Unknown auto-mapping error";
            }

            if (lifetime_token.expired())
                return;

            wxGetApp().CallAfter([this, lifetime_token, preparation = std::move(preparation), completion = std::move(completion),
                                  validator = std::move(validator)]() mutable {
                if (lifetime_token.expired())
                    return;
                if (validator && !validator()) {
                    if (completion)
                        completion(false, "Auto-mapping request is no longer current");
                    return;
                }
                if (!preparation.error.empty()) {
                    BOOST_LOG_TRIVIAL(error) << "Auto filament mapping preparation failed: " << preparation.error;
                    if (completion)
                        completion(false, preparation.error);
                    return;
                }

                const auto apply_started_at = std::chrono::steady_clock::now();
                try {
                    apply_auto_mapping_filament(std::move(preparation.valid_materials), preparation.is_cfs_mini,
                                                std::move(preparation.enabled_profiles), preparation.profile_available, validator);
                } catch (const std::exception& e) {
                    BOOST_LOG_TRIVIAL(error) << "Auto filament mapping failed: " << e.what();
                    if (completion)
                        completion(false, e.what());
                    return;
                }
                const auto apply_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now() - apply_started_at).count();
                BOOST_LOG_TRIVIAL(info) << "Auto filament mapping timings: profile_wait_ms=" << preparation.profile_wait_ms
                                        << ", prepare_ms=" << preparation.prepare_ms << ", apply_ms=" << apply_ms;
                if (completion)
                    completion(true, {});
            });
        });
    worker.detach();
}

void FilamentPanel::apply_auto_mapping_filament(std::vector<std::pair<int, DM::Material>> validMaterials,
                                                 bool isCfsMini,
                                                 std::map<std::string, std::string> section_new,
                                                 bool profile_available,
                                                 const AutoMappingValidator& validator)
{
    if (validMaterials.empty() || validMaterials.size() > static_cast<size_t>(m_max_count))
        throw Slic3r::ConfigurationError("Invalid device filament count");

    // Login dialogs can process other UI events. Do not borrow preset/configuration
    // objects until every dialog has finished and the request is checked again.
    const std::weak_ptr<int> lifetime_token = m_lifetime_token;
    LoginTip::getInstance().resetHasSkipToLogin();
    std::vector<int> login_results;
    login_results.reserve(validMaterials.size());
    for (const auto& material : validMaterials) {
        login_results.push_back(LoginTip::getInstance().isFilamentUserMaterialValid(material.second.userMaterial));
        if (lifetime_token.expired())
            throw Slic3r::ConfigurationError("Auto-mapping target is no longer available");
    }
    if (validator && !validator())
        throw Slic3r::ConfigurationError("Auto-mapping request is no longer current");

    auto* preset_bundle = wxGetApp().preset_bundle;
    auto* app_config = wxGetApp().app_config;
    auto* plater = wxGetApp().plater();
    if (preset_bundle == nullptr || app_config == nullptr || plater == nullptr || preset_bundle->filament_presets.empty())
        throw Slic3r::ConfigurationError("Filament configuration is unavailable");

    const DM::Device deviceData = DM::DataCenter::Ins().get_current_device_data();
    const size_t old_count = preset_bundle->filament_presets.size();
    const auto* colors = preset_bundle->project_config.option<Slic3r::ConfigOptionStrings>("filament_colour");
    if (colors == nullptr || colors->size() != old_count)
        throw Slic3r::ConfigurationError("Invalid project filament colors");
    const std::vector<std::string> old_colors = colors->values;
    const std::vector<std::string> old_names = preset_bundle->filament_presets;
    std::vector<std::string> final_names = old_names;
    const std::string retained_name = final_names.back();
    final_names.resize(validMaterials.size(), retained_name);
    std::vector<std::string> final_colors = old_colors;
    const std::string new_color = validMaterials.size() > old_count
        ? Slic3r::GUI::Plater::get_next_color_for_filament().GetAsString(wxC2S_HTML_SYNTAX).ToStdString()
        : std::string();
    final_colors.resize(validMaterials.size(), new_color);
    std::vector<FilamentSyncLabels> sync_labels(validMaterials.size());
    std::vector<bool> sync_slots(validMaterials.size(), false);

    {
        // Profile visibility participates in name resolution, but is persisted only
        // after the complete selection has been accepted by the backend.
        Slic3r::PresetBundle staged(*preset_bundle);
        if (profile_available && !section_new.empty()) {
            Slic3r::AppConfig enabled;
            enabled.set_section(Slic3r::AppConfig::SECTION_FILAMENTS, section_new);
            for (auto& preset : staged.filaments)
                preset.set_visible_from_appconfig(enabled);
        }
        for (size_t i = 0; i < validMaterials.size(); ++i) {
            const int login_result = login_results[i];
            if (login_result == wxID_YES)
                continue;
            const auto& material = validMaterials[i];
            auto labels = FilamentSyncLabels::automatic(deviceData, material.first, material.second.material_id, isCfsMini);

            std::string requested_name = material.second.name;
            if (login_result != 0 && login_result != 1) {
                requested_name.clear();
                labels = {};
            }
            if (!requested_name.empty()) {
                const std::string resolved = resolve_device_filament_preset(staged, final_names[i], requested_name);
                if (resolved.empty())
                    throw Slic3r::ConfigurationError("Filament preset not found: " + requested_name);
                final_names[i] = resolved;
            }
            final_colors[i] = material.second.color;
            sync_labels[i] = labels;
            sync_slots[i] = true;
        }
    }

    const bool selection_changed = preset_bundle->apply_filament_selections(final_names, final_colors);
    const bool colors_changed = old_colors != final_colors;
    const bool count_changed = old_count != final_names.size();
    // No option pointers or preset references from preparation cross this commit.
    const std::vector<std::string> committed_colors =
        preset_bundle->project_config.option<Slic3r::ConfigOptionStrings>("filament_colour")->values;
    const bool profile_changed = profile_available && SetFilamentProfile(section_new);

    if (count_changed || m_vt_filament.size() != final_names.size()) {
        plater->on_filaments_change(final_names.size(), -1, false);
        wxGetApp().get_tab(Slic3r::Preset::TYPE_PRINT)->update();
    }
    if (old_names != preset_bundle->filament_presets) {
        // The old editor slot may now contain another material. Refresh without
        // on_presets_changed(), which would write the editor back into that slot.
        plater->sidebar().finish_param_edit();
        if (auto* tab = wxGetApp().get_tab(Slic3r::Preset::TYPE_FILAMENT)) {
            tab->update_filament_nozzle_variant_switch(true);
            tab->reload_config();
            tab->update_preset_choice();
            tab->update_changed_ui();
        }
    }

    for (size_t i = 0; i < validMaterials.size() && i < m_vt_filament.size(); ++i) {
        if (!sync_slots[i])
            continue;
        auto* item = m_vt_filament[i];
        item->apply_box_sync_labels(true, sync_labels[i]);
        item->update_box_sync_color(validMaterials[i].second.color);
        item->resetCFS(sync_labels[i].display.empty());
    }

    if (selection_changed) {
        const bool recalc_flush = app_config->get("auto_calculate") == "true" ||
                                  app_config->get("auto_calculate_when_filament_change") == "true";
        if (recalc_flush) {
            for (size_t i = 0; i < validMaterials.size(); ++i)
                plater->sidebar().auto_calc_flushing_volumes(static_cast<int>(i), false);
        }
        plater->update_project_dirty_from_presets();
        preset_bundle->export_selections(*app_config);
        plater->reset_scene_filament_source_snapshot();
        plater->on_config_change(preset_bundle->full_config());
        plater->sidebar().update_dynamic_filament_list();
        Slic3r::put_other_changes();
        for (PartPlate* plate : plater->get_partplate_list().get_plate_list())
            plate->update_slice_result_valid_state(false);
        if (colors_changed) {
            preset_bundle->mixed_filaments.set_outer_wall_thickness(double_wall_outer_thickness());
            preset_bundle->mixed_filaments.refresh_display_colors(committed_colors);
            plater->sidebar().update_mixed_filament_panel(true);
            if (auto* canvas = plater->get_view3D_canvas3D())
                canvas->reload_scene(false);
        }
    }
    if (profile_changed || selection_changed)
        for (auto* item : m_vt_filament)
            item->update(false);
    m_sizer->Layout();
    for (auto* item : m_vt_filament)
        item->Refresh();
}

void FilamentPanel::on_sync_one_filament(int filament_index, const std::string& new_filament_color, const std::string& new_filament_name, const FilamentSyncLabels& labels)
{
	if(filament_index < 0 || filament_index >= m_vt_filament.size())
		return;

    auto& item = m_vt_filament[filament_index];
    item->update_bk_color(new_filament_color);
    item->set_filament_selection(new_filament_name);
    item->apply_box_sync_labels(true, labels);
    item->update_box_sync_color(new_filament_color);
    item->resetCFS(labels.display.empty());

	item->Refresh();
}

void FilamentPanel::sync_box_filament_state(int filament_index, const std::string& new_filament_color, const wxString& sync_label)
{
    if (filament_index < 0 || filament_index >= m_vt_filament.size())
        return;

    auto& item = m_vt_filament[filament_index];
    item->update_box_sync_state(true, sync_label);
    item->update_box_sync_color(new_filament_color);
    item->resetCFS(false);
    if (sync_label.empty()) {
        item->resetCFS(true);
    }

    item->Refresh();
}

void FilamentPanel::on_re_sync_all_filaments(const std::string& selected_device_ip)
{
	auto device = DM::DataCenter::Ins().get_printer_data(selected_device_ip);

	if(m_vt_filament.size() != device.boxColorInfos.size())
	{
		bool need_more_filaments = false;
		if(m_vt_filament.size() < device.boxColorInfos.size())
		{
			need_more_filaments = true;
		}

        size_t filament_count = device.boxColorInfos.size();
        if (Slic3r::GUI::wxGetApp().preset_bundle->is_the_only_edited_filament(filament_count) || (filament_count == 1)) {
            Slic3r::GUI::wxGetApp().get_tab(Slic3r::Preset::TYPE_FILAMENT)->select_preset(Slic3r::GUI::wxGetApp().preset_bundle->filament_presets[0], false, "", true);
        }

        bool resized = false;
        if (need_more_filaments) {
            wxColour    new_col   = Slic3r::GUI::Plater::get_next_color_for_filament();
            std::string new_color = new_col.GetAsString(wxC2S_HTML_SYNTAX).ToStdString();
            resized = Slic3r::GUI::wxGetApp().preset_bundle->set_num_filaments(
                filament_count, new_color);
        } else {
            resized = Slic3r::GUI::wxGetApp().preset_bundle->set_num_filaments(
                filament_count);
        }
        if (!resized)
            return;

        wxGetApp().preset_bundle->update_filament_presets = false;
        Slic3r::GUI::wxGetApp().plater()->on_filaments_change(filament_count);
        wxGetApp().preset_bundle->update_filament_presets = true;
        Slic3r::GUI::wxGetApp().get_tab(Slic3r::Preset::TYPE_PRINT)->update();
        Slic3r::GUI::wxGetApp().preset_bundle->export_selections(*Slic3r::GUI::wxGetApp().app_config);

		if(need_more_filaments)
		{
			Slic3r::GUI::wxGetApp().plater()->sidebar().auto_calc_flushing_volumes(filament_count - 1);
		}
    }

    assert(m_vt_filament.size() == device.boxColorInfos.size());

	// sychronize normal multi-color box first, and then extra box
	int normalIdx = 0;  
	for(int i = 0; i < device.boxColorInfos.size(); i++)
	{
		// normal multi-color box
		if(0 == device.boxColorInfos[i].boxType && !device.boxColorInfos[i].color.empty())
		{
            auto& item = m_vt_filament[normalIdx];
            item->update_bk_color(device.boxColorInfos[i].color);
            item->set_filament_selection(device.boxColorInfos[i].filamentName);

			normalIdx += 1;
        }
	}

	for(int i = 0; i < device.boxColorInfos.size(); i++)
	{
		// extra box
		int extraIdx = normalIdx;
		if(1 == device.boxColorInfos[i].boxType && !device.boxColorInfos[i].color.empty())
		{
            auto& item = m_vt_filament[extraIdx];
            item->update_bk_color(device.boxColorInfos[i].color);
            item->set_filament_selection(device.boxColorInfos[i].filamentName);

			extraIdx += 1;
        }
	}

    m_sizer->Layout();

	// trigger a repaint event to fix the display issue after sychronizing
    for (auto& item : m_vt_filament) {
        item->Refresh();
    }
}

bool FilamentPanel::can_add()
{
	return m_vt_filament.size() < m_max_count;
}

bool FilamentPanel::can_delete()
{
	return m_vt_filament.size() > 1;
}

void FilamentPanel::clear_all()
{
    if (!m_sizer)
        return;

    PopupWindowManager::Get().CloseAll();

    for (auto* item : m_vt_filament) {
        if (!item)
            continue;
        m_sizer->Detach(item);
        item->Destroy();
    }

    m_vt_filament.clear();

    update_scroll_height();
    Layout();
    if (GetParent())
        GetParent()->Layout();
}

void FilamentPanel::del_filament(int index/*=-1*/)
{
	if (-1 == index && m_vt_filament.size() != 0)
	{
		auto& item = m_vt_filament[m_vt_filament.size() - 1];
		m_sizer->Detach(item);
		item->Destroy();

		m_vt_filament.erase(m_vt_filament.end() - 1);

		// layout
		this->to_small(m_vt_filament.size() > m_small_count);
	}
	else
	{
        const auto&item = m_vt_filament.begin() + index;
		if (item != m_vt_filament.end())
		{
            m_sizer->Detach(*item);
            (*item)->Destroy();

            m_vt_filament.erase(item);

            // layout
            this->to_small(m_vt_filament.size() > m_small_count);
		}
	}

    // As for add_filament(), leave batched layout to update().
    if (!IsFrozen()) {
        update_scroll_height();
        GetParent()->Layout();
    }
}

void FilamentPanel::to_small(bool bSmall /*= true*/)
{
	for (auto& f : this->m_vt_filament)
	{
		f->to_small(bSmall);
	}
}

void FilamentPanel::update(int index /*=-1*/, bool persist_changes /*=true*/)
{
	refresh_filament_grouping_visibility();
	const auto* map = wxGetApp().preset_bundle->project_config.option<Slic3r::ConfigOptionInts>("filament_map", false);
	if (map != nullptr) {
		for (size_t i = 0; i < m_vt_filament.size(); ++i)
			m_vt_filament[i]->set_nozzle_no(i < map->values.size() ? map->values[i] : 1);
	}
	if (-1 == index)
	{
        for (auto& item : m_vt_filament) {
            item->update(persist_changes);
        }
        if (persist_changes && wxGetApp().preset_bundle->update_filament_presets &&
            !Slic3r::has_nozzle_type_parameters(wxGetApp().preset_bundle->printers.get_edited_preset().config)) {
            wxGetApp().preset_bundle->filament_presets.resize(m_vt_filament.size());
            for (size_t i = 0; i < m_vt_filament.size(); ++i) {
                wxString name = m_vt_filament[i]->preset_name();
                if (name.empty())
                    continue;
                wxGetApp().preset_bundle->set_filament_preset(i, name.ToStdString());
            }
        }
	}
	else
	{
        for (auto& item : m_vt_filament) {
			if (item->index() == index)
			{
                item->update(persist_changes);
				break;
			}
        }
	}
    update_scroll_height();
    if (GetParent() != nullptr) GetParent()->Layout();
}

void FilamentPanel::sys_color_changed()
{
    m_filament_scrolled->RefreshScrollbar();
    for (auto& item : m_vt_filament) {
        item->sys_color_changed();
    }
}

void FilamentPanel::msw_rescale()
{
    for (auto& item : m_vt_filament) {
        item->msw_rescale();
    }
    update_scroll_height();
}

size_t FilamentPanel::size() {
	return m_vt_filament.size(); 
}

void FilamentPanel::paintEvent(wxPaintEvent& evt)
{
	wxPaintDC dc(this);
}


wxBEGIN_EVENT_TABLE(BoxColorPopPanel, PopupWindow)
    EVT_BUTTON(wxID_ANY, BoxColorPopPanel::OnFirstColumnButtonClicked)
wxEND_EVENT_TABLE()
BoxColorPopPanel::BoxColorPopPanel(wxWindow* parent)
    : PopupWindow(parent, wxBORDER_SIMPLE)
{
	m_mainSizer = new wxBoxSizer(wxHORIZONTAL);
    m_firstColumnSizer = new wxBoxSizer(wxVERTICAL);
    m_secondColumnSizer = new wxBoxSizer(wxVERTICAL);

	    // Set background color
    SetBackgroundColour(wxColour(54, 54, 56)); // Light grey background color
	SetSize(FromDIP(200), FromDIP(200));

    // Create a panel for the second column and add it to the main sizer
    m_secondColumnPanel = new wxPanel(this);
    m_secondColumnPanel->SetSizer(m_secondColumnSizer);
    m_secondColumnPanel->Hide();

    // Create a white static line
    wxStaticLine* separatorLine = new wxStaticLine(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxLI_VERTICAL);
    separatorLine->SetBackgroundColour(*wxBLACK);

    m_mainSizer->Add(m_firstColumnSizer, 0, wxALL, 5);
	m_mainSizer->Add(separatorLine, 0, wxEXPAND | wxALL, 0);
    m_mainSizer->Add(m_secondColumnPanel, 0, wxALL, 5);

    #if __APPLE__
        Bind(wxEVT_LEFT_DOWN, &BoxColorPopPanel::on_left_down, this); 
     #endif
    SetSizer(m_mainSizer);
    Layout();
}
void BoxColorPopPanel::on_left_down(wxMouseEvent &evt)
{
   
    auto pos = ClientToScreen(evt.GetPosition());
    wxWindowList& children = m_secondColumnPanel->GetChildren();
    for (wxWindowList::iterator it = children.begin(); it != children.end(); ++it) {
        wxWindow* item = *it;
        auto p_rect = item->ClientToScreen(wxPoint(0, 0));
        if (pos.x > p_rect.x && pos.y > p_rect.y && pos.x < (p_rect.x + item->GetSize().x) && pos.y < (p_rect.y + item->GetSize().y)) {
            wxCommandEvent event(wxEVT_BUTTON, GetId());
		    event.SetEventObject(item);
             OnSecondColumnItemClicked(event);
             this->Dismiss();
             //BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << "on_left_down"<<r_pos.x<<"\n";
        }
        
    }
    auto firstChildren = m_firstColumnSizer->GetChildren();
    for(wxSizerItem* firstItem: firstChildren)
    {   
        wxWindow* item = firstItem->GetWindow();
        auto p_rect = item->ClientToScreen(wxPoint(0, 0));
        if (pos.x > p_rect.x && pos.y > p_rect.y && pos.x < (p_rect.x + item->GetSize().x) && pos.y < (p_rect.y + item->GetSize().y)) {
            wxCommandEvent event(wxEVT_BUTTON, GetId());
		    event.SetEventObject(item);
            OnFirstColumnButtonClicked(event);
             //BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << "on_left_down"<<r_pos.x<<"\n";
        }
    }
    
}
BoxColorPopPanel::~BoxColorPopPanel()
{
}

void BoxColorPopPanel::OnMouseEnter(wxMouseEvent& event)
{

}

void BoxColorPopPanel::OnMouseLeave(wxMouseEvent& event)
{
}

void BoxColorPopPanel::select_first_on_show()
{
    if (!m_firstColumnSizer->GetChildren().IsEmpty()) {
        wxSizerItem* firstItem = m_firstColumnSizer->GetChildren().GetFirst()->GetData();
        if (firstItem) {
            wxWindow* window = firstItem->GetWindow();
            if (window) {
                wxButton* firstButton = dynamic_cast<wxButton*>(window);
                if (firstButton) {
                    wxCommandEvent clickEvent(wxEVT_BUTTON, firstButton->GetId());
                    clickEvent.SetEventObject(firstButton);
                    OnFirstColumnButtonClicked(clickEvent);
                }
            }
        }
    }
}

void BoxColorPopPanel::OnFirstColumnButtonClicked(wxCommandEvent& event)
{
    try {
        m_secondColumnSizer->Clear(true);

        wxButton* button = dynamic_cast<wxButton*>(event.GetEventObject());
        if (!button) return;

        // 重置所有按钮的样式
        for (auto& child : m_firstColumnSizer->GetChildren()) {
            wxButton* btn = dynamic_cast<wxButton*>(child->GetWindow());
            if (btn) {
                btn->SetBackgroundColour(wxColour("#E2E5E9")); // 重置为默认背景色
                btn->Refresh();
            }
        }

        // 设置选中按钮的样式
        button->SetBackgroundColour(wxColour(0, 225, 0)); // 设置选中按钮的背景色为绿色
        button->Refresh();

        // 使用 std::intptr_t 来存储指针值

        std::intptr_t boxId = reinterpret_cast<std::intptr_t>(button->GetClientData());

        const DM::MaterialBox* material_box_info = nullptr;
        const DM::MaterialBox* ext_material_box_info = nullptr;
    
        for (const auto& box_info : m_device_data.materialBoxes) {

            if (box_info.box_id == boxId || box_info.box_type == 2) {
                material_box_info = &box_info;
                //break;
            }
            if (box_info.box_type == 1 && !is_f030_device(m_device_data)) {
                ext_material_box_info = &box_info;
            }
        }
        

        if (!material_box_info && !ext_material_box_info ) return;

        int  material_id        = 0;
        int  box_id        = 0;
        bool is_ext_material = false;
        bool has_exact_material = false;
        
        int startIndex = -1;
        if (m_device_data.cfsName == "MF049" || is_f030_device(m_device_data)) {
            startIndex = 0;                     // MF049设备跳过外置料架
        }
        for (int i = startIndex; i < 4; i++) {

            FilamentColorSelectionItem* filament_item = new FilamentColorSelectionItem(m_secondColumnPanel, wxSize(FromDIP(120), FromDIP(20)));
            assert(filament_item);

            try {
                has_exact_material = false;
                if(i==-1)
                {
                    if(ext_material_box_info)
                    {
                        box_id = ext_material_box_info->box_id;
                        is_ext_material = true;
                        for (const auto& material : ext_material_box_info->materials) {
                            if (material.material_id == material_id && ext_material_box_info->box_type == 1 && !material.color.empty()) {
                                filament_item->set_sync_state(true);
                                filament_item->set_is_ext(is_ext_material);
                                filament_item->update_item_info_by_material(ext_material_box_info->box_id, material);
                                has_exact_material = true;
                                break;
                            }
                        }
                    }
                }else{
                    material_id = i;
                    // check whether the array has the exact material
                    if(material_box_info)
                    {
                        box_id = material_box_info->box_id;
                        is_ext_material = false;
                        for (const auto& material : material_box_info->materials) {
                            if (material.material_id == material_id && (material_box_info->box_type == 0 ||
                                material_box_info->box_type == 2) && !material.color.empty()) {
                                filament_item->set_sync_state(true);
                                filament_item->set_is_ext(is_ext_material);
                                filament_item->update_item_info_by_material(material_box_info->box_id, material,material_box_info->box_type);
                                has_exact_material = true;
                                break;
                            }
                        }
                    }else{
                        delete filament_item;
                        break;
                    }
                }
                if (!has_exact_material) {
                    DM::Material tmp_material;
                    tmp_material.material_id = material_id;
                    tmp_material.color      = "#808080"; // grey
                    tmp_material.type       = "?";
                    int state = 0;
                    const DM::MaterialBox* src_box = is_ext_material ? ext_material_box_info : material_box_info;
                    if (src_box) {
                        for (const auto& m : src_box->materials) {
                            if (m.material_id == material_id) {
                                state = m.state;
                                break;
                            }
                        }
                    }
                    tmp_material.state = state;
                    filament_item->set_sync_state(false);
                    filament_item->set_is_ext(is_ext_material);
                    filament_item->update_item_info_by_material(box_id, tmp_material);
                }

                // Bind the click event for the second column items
                filament_item->Bind(wxEVT_BUTTON, &BoxColorPopPanel::OnSecondColumnItemClicked, this);

                m_secondColumnSizer->Add(filament_item, 0, wxALL, 3);
            }
            catch (const std::exception& ex) {
                if(filament_item)
                {
                    filament_item->Destroy();
                }
                std::cerr << ex.what() << std::endl;
            }

        }

        // Show the second column panel when a button in the first column is clicked
        m_secondColumnPanel->Layout();
        m_secondColumnPanel->Show();
        Layout();
    } 
    catch (const std::exception& ex) 
    {
        if(m_firstColumnSizer)
        {
            m_firstColumnSizer->Clear(true);
        }

        if(m_secondColumnSizer)
        {
            m_secondColumnSizer->Clear(true);
        }

        std::cerr << ex.what() << std::endl;
    }

}

void BoxColorPopPanel::OnSecondColumnItemClicked(wxCommandEvent& event)
{
    FilamentColorSelectionItem* item = dynamic_cast<FilamentColorSelectionItem*>(event.GetEventObject());
    if (!item) return;

	if(false == item->get_sync_state())
	{
		return;
	}

    LoginTip::getInstance().resetHasSkipToLogin();
    int filamentUserMaterialRet = 0; // 1:不是用户预设, 0:是用户预设，且用户账号正常, wxID_YES:点击了登录
    filamentUserMaterialRet = LoginTip::getInstance().isFilamentUserMaterialValid(item->getUserMaterial());
    if (filamentUserMaterialRet == (int)wxID_YES) {  //  点击了登录
        return;
    }

    // Perform the logic you want when an item in the second column is clicked
    // wxLogMessage("Second column item clicked");
	wxColour item_color = item->GetColor();  // GetColor()
	std::string new_filament_color = item_color.GetAsString(wxC2S_HTML_SYNTAX).ToStdString();
	std::string new_filament_name = item->get_filament_name();
    wxString syncLabel = item->get_material_index_info();
    if (filamentUserMaterialRet != 0 && filamentUserMaterialRet != 1 && filamentUserMaterialRet != (int)wxID_YES) {
        new_filament_name = "";
        syncLabel         = "";
    } else if (filamentUserMaterialRet == 0) {
        new_filament_name = from_u8(item->get_filament_name()).ToStdString();
    }

	FilamentPanel* filament_panel = dynamic_cast<FilamentPanel*>(Slic3r::GUI::wxGetApp().sidebar().filament_panel());
	if(filament_panel)
	{
		filament_panel->on_sync_one_filament(m_filament_item_index, new_filament_color, new_filament_name,
                                             FilamentSyncLabels::selected(m_device_data, syncLabel));
	}
}

void BoxColorPopPanel::init_by_device_data(const DM::Device& device_data)
{
	m_device_data = device_data;

	m_firstColumnSizer->Clear(true);
	m_secondColumnSizer->Clear(true);

    int cfsBoxSize = 0;

    //add cfs1, cfs2, cfs3, cfs4 to first column
    for (const auto& material_box_info : m_device_data.materialBoxes) {

		if (0 == material_box_info.box_type) {  // normal multi-color box

        wxString cfs_index_info = is_f030_rack_mode(m_device_data)
            ? _L("EXT")
            : wxString::Format("cfs%d", material_box_info.box_id);  // CFS1, CFS2, CFS3, CFS4

		wxButton* button = new wxButton(this, wxID_ANY, cfs_index_info, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
        button->SetMinSize(wxSize(FromDIP(50), FromDIP(24)));
        button->SetMaxSize(wxSize(FromDIP(50), FromDIP(24)));
		button->SetClientData(reinterpret_cast<void*>(material_box_info.box_id));
        m_firstColumnSizer->Add(button, 0, wxALL, 5);

        ++cfsBoxSize;
    } 

    }
    if(cfsBoxSize == 0)
    {
        //add ext to first column
        wxButton* button = new wxButton(this, wxID_ANY, "EXT", wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
        button->SetMinSize(wxSize(FromDIP(50), FromDIP(24)));
        button->SetMaxSize(wxSize(FromDIP(50), FromDIP(24)));
        button->SetClientData(reinterpret_cast<void*>(-1)); // Set the box_id to -1 for EXT
        m_firstColumnSizer->Add(button, 0, wxALL, 5);
    }

    if (cfsBoxSize <= 1) {
        m_firstColumnSizer->Hide(size_t(0));
        m_mainSizer->Hide(size_t(0));
        m_mainSizer->Hide(size_t(1));
        m_mainSizer->Layout();
        this->SetMinSize(wxSize(FromDIP(128), FromDIP(150)));
        this->SetMaxSize(wxSize(FromDIP(128), FromDIP(200)));
    } else {
        m_firstColumnSizer->Show(size_t(0));
        m_mainSizer->Show(size_t(0));
        m_mainSizer->Show(size_t(1));
        m_mainSizer->Layout();
        this->SetMinSize(wxSize(FromDIP(200), FromDIP(150)));
        this->SetMaxSize(wxSize(FromDIP(200), FromDIP(200)));
    }

	Layout();
    Fit();
}

void BoxColorPopPanel::set_filament_item_index(int index)
{
	m_filament_item_index = index;
}

FilamentColorSelectionItem::FilamentColorSelectionItem(wxWindow* parent, const wxSize& size)
	: wxButton(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, size, wxBORDER_SIMPLE)  // wxBU_EXACTFIT | wxNO_BORDER
{
    Bind(wxEVT_PAINT, &FilamentColorSelectionItem::OnPaint, this);
}

FilamentColorSelectionItem::~FilamentColorSelectionItem()
{
    // Any necessary cleanup code here
}

void FilamentColorSelectionItem::set_sync_state(bool bSync)
{
    m_sync = bSync;
}

bool FilamentColorSelectionItem::get_sync_state()
{
	return m_sync;
}

void FilamentColorSelectionItem::set_is_ext(bool is_ext)
{
    m_is_ext = is_ext;
}

void FilamentColorSelectionItem::SetColor(const wxColour& color)
{
    m_bk_color = color;
    Refresh(); // Trigger a repaint
}

wxColour FilamentColorSelectionItem::GetColor()
{
    return m_bk_color;
}

wxString FilamentColorSelectionItem::get_filament_type_label()
{
	return m_filament_type_label;
}

std::string FilamentColorSelectionItem::get_filament_name()
{
	return m_filament_name; }

std::string FilamentColorSelectionItem::getUserMaterial() { return m_userMaterial; }

wxString FilamentColorSelectionItem::get_material_index_info()
{
	return m_material_index_info;
}

void FilamentColorSelectionItem::update_item_info_by_material(int box_id, const DM::Material& material_info, int box_type)
{
    m_box_id  = box_id;
	m_filament_name = material_info.name;
    m_userMaterial = material_info.userMaterial;
    m_bk_color = RemotePrint::Utils::hex_string_to_wxcolour(material_info.color);
	SetBackgroundColour(m_bk_color);
    char index_char    = 'A' + (material_info.material_id % 4); // Calculate the letter part (A, B, C, D)
    if(m_is_ext)
    {
        m_material_index_info = "EXT";
    }
    else 
    {
        m_material_index_info = wxString::Format("%d%c", m_box_id, index_char);
        if (box_type == 2) {
            m_material_index_info = "CFS";
        }
    }
    // 右侧类型：分三种情况
    if (m_sync) {
        // 已同步：正常显示真实类型
        m_filament_type_label = material_info.type;
    } else {
        // 未同步：根据 state 决定显示 "/" 还是 "?"
        // state == 0  → 槽位真的空 => 显示 "/"
        // state != 0 → 槽位有东西但不可用/未知 => 显示 "?"
        if (material_info.state == 0) {
            m_filament_type_label = "/";
        } else {
            m_filament_type_label = "?";
        }
    }

	SetLabel(m_material_index_info);

}

// draw one color rectangle and text "1A" or "1B" or "1C" or "1D" over this rectangle
void FilamentColorSelectionItem::OnPaint(wxPaintEvent& event)
{
    wxPaintDC dc(this);
    wxSize size = GetSize();

    // 绘制绿色边框
    dc.SetPen(wxPen(wxColour(0, 255, 0), 2));  // 绿色边框，宽度为2
    dc.SetBrush(*wxTRANSPARENT_BRUSH);
    dc.DrawRectangle(0, 0, size.GetWidth(), size.GetHeight());

    // 左半部分
    wxRect leftRect(0, 0, size.GetWidth() / 2, size.GetHeight());
    dc.SetBrush(wxBrush(m_bk_color));
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.DrawRectangle(leftRect);

    // 绘制左半部分的文字
    dc.SetTextForeground(GetTextColorBasedOnBackground(m_bk_color));
    dc.DrawText(m_material_index_info, leftRect.GetX() + 5, leftRect.GetY() + (leftRect.GetHeight() - dc.GetTextExtent(m_material_index_info).GetHeight()) / 2);

    // 右半部分
    wxRect rightRect(size.GetWidth() / 2, 0, size.GetWidth() / 2, size.GetHeight());
    dc.SetBrush(*wxWHITE_BRUSH);
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.DrawRectangle(rightRect);

    // 绘制右半部分的文字
    dc.SetTextForeground(*wxBLACK);
    dc.DrawText(m_filament_type_label, rightRect.GetX() + 5, rightRect.GetY() + (rightRect.GetHeight() - dc.GetTextExtent(m_filament_type_label).GetHeight()) / 2);
}
#ifdef __WXMSW__
bool PopupWindowManager::IsMenuActive() const
{
    const HWND foreground = ::GetForegroundWindow();
    for (PopupWindow* popup : m_popups) {
        const HWND hwnd = reinterpret_cast<HWND>(popup->GetHWND());
        if (popup->IsShown() && (foreground == hwnd || ::IsChild(hwnd, foreground)))
            return true;
    }
    return false;
}

void ManagedPopupWindow::Dismiss()
{
    // wxMSW defers deactivation: switching between the two menus is harmless,
    // but switching to the main window or another application closes the chain.
    if (!IsShown() || PopupWindowManager::Get().IsMenuActive())
        return;
    PopupWindowManager::Get().CloseAll();
}
#endif
void ManagedPopupWindow::init()
{
#ifdef __WXMSW__
    ApplyWindowShadow(this);
#endif
}
void ManagedPopupWindow::OnPaint(wxPaintEvent& event)
{
    wxAutoBufferedPaintDC dc(this); // 双缓冲避免闪烁
    bool is_dark = Slic3r::GUI::wxGetApp().dark_mode();
    wxColour bgColor = is_dark ? "#313131" : "#FFFFFF";
    // 第一步：绘制50%透明阴影 (#768EAB)
    wxGraphicsContext* gc = wxGraphicsContext::Create(dc);
    if (gc) {
        // 阴影参数
        //const int shadowSize = 10;     // 阴影扩散范围
        //const wxColour shadowColor(118, 142, 171, 128); // #768EAB 50%透明度
        wxSize size = GetSize();
#ifndef __WXMSW__
        // 1. 绘制阴影 (#768EAB 50%透明度)
        wxColour shadowColor(118, 142, 171, 128);  // RGBA格式[6,9](@ref)
        const int shadowBlur = 4;                  // 模糊半径8px
        const int shadowSpread = shadowBlur * 2;    // 阴影扩散范围
        // 非Windows平台手动绘制阴影

        gc->SetBrush(wxBrush(shadowColor));
        gc->SetPen(*wxTRANSPARENT_PEN);
        gc->DrawRoundedRectangle(
            -shadowBlur, -shadowBlur,
            size.x + shadowSpread,
            size.y + shadowSpread,
            4 + shadowBlur * 0.5  // 阴影圆角稍大[9,12](@ref)
        );
#endif
        // 2. 绘制主窗口（白色背景+4px圆角）
        gc->SetBrush(wxBrush(bgColor));
        gc->SetPen(*wxTRANSPARENT_PEN);
        gc->DrawRoundedRectangle(0, 0, size.GetWidth(), size.GetHeight(), 4);  // 4px圆角[12](@ref)

        delete gc;
    }
}

MaterialContextMenu::MaterialContextMenu(wxWindow* parent, int index) : m_index(index)
{
    auto* filament_panel = dynamic_cast<FilamentPanel*>(wxGetApp().plater()->sidebar().filament_panel());
    if (!filament_panel)
        return;
    const auto& items = filament_panel->get_filament_items();
    const bool valid_source = index >= 0 && index < static_cast<int>(items.size());

    auto add_action = [this](wxMenu* menu, const wxString& label, std::function<void()> action) {
        auto* item = menu->Append(wxID_ANY, label);
        m_actions.emplace(item->GetId(), std::move(action));
        return item;
    };
    add_action(this, _L("Edit"), [this]() { OnEdit(); })->Enable(valid_source);
    add_action(this, _L("Delete"), [this]() { OnDelete(); })
        ->Enable(valid_source && filament_panel->can_delete());

    auto* merge_menu = new wxMenu;
    auto add_target = [&](size_t slot, const wxString& label, const wxColour& color, std::function<void()> action) {
        // Preserve literal ampersands in preset names instead of menu mnemonics.
        wxString menu_label = wxString::Format("%02u  %s", static_cast<unsigned int>(slot + 1), label);
        menu_label.Replace("&", "&&");
        auto* item = new wxMenuItem(merge_menu, wxID_ANY, menu_label);
        m_actions.emplace(item->GetId(), std::move(action));
        const int size = parent->FromDIP(14);
        wxBitmap bitmap(size, size);
        wxMemoryDC dc(bitmap);
        dc.SetBackground(wxBrush(color.IsOk() ? color : wxColour("#CCCCCC")));
        dc.Clear();
        dc.SetPen(wxPen(wxColour("#808080")));
        dc.SetBrush(*wxTRANSPARENT_BRUSH);
        dc.DrawRectangle(0, 0, size, size);
        dc.SelectObject(wxNullBitmap);
        item->SetBitmap(bitmap);
        merge_menu->Append(item);
    };
    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
        if (i == index)
            continue;
        add_target(i, items[i]->name(), items[i]->color(), [index, i]() {
            wxGetApp().plater()->sidebar().delete_filament(index, i);
        });
    }

    if (auto* preset_bundle = wxGetApp().preset_bundle) {
        const auto& mixed = preset_bundle->mixed_filaments.mixed_filaments();
        size_t virtual_ordinal = 0;
        for (size_t i = 0; i < mixed.size(); ++i) {
            const auto& mf = mixed[i];
            if (!mf.occupies_virtual_slot())
                continue;
            const size_t slot = items.size() + virtual_ordinal++;
            // Internal rows only serve another row's inner wall.
            if (mf.internal || !mf.is_available(items.size()))
                continue;
            const wxString label = !mf.gradient_component_ids.empty()
                ? wxString::Format(_L("Mixed %u (F%u+...)"), (unsigned int)(i + 1), mf.component_a)
                : wxString::Format(_L("Mixed %u (F%u + F%u)"), (unsigned int)(i + 1), mf.component_a, mf.component_b);
            const uint64_t stable_id = mf.stable_id;
            add_target(slot, label, wxColour(mf.display_color.empty() ? "#CCCCCC" : mf.display_color),
                       [index, stable_id]() {
                wxGetApp().plater()->sidebar().merge_physical_to_mixed(static_cast<size_t>(index), stable_id);
            });
        }
    }
    if (merge_menu->GetMenuItemCount() != 0) {
        AppendSubMenu(merge_menu, _L("Merge with"))->Enable(valid_source && items.size() > 1);
    } else {
        delete merge_menu;
        Append(wxID_ANY, _L("Merge with"))->Enable(false);
    }
    add_action(this, _L("Decompose Color"), [this]() { OnDecomposeColor(); })
        ->Enable(valid_source && items.size() > 1);
}

void MaterialContextMenu::ExecuteSelection(int id)
{
    const auto action = m_actions.find(id);
    if (action != m_actions.end())
        action->second();
}

void MaterialContextMenu::OnEdit()
{
    auto* filament_panel = dynamic_cast<FilamentPanel*>(wxGetApp().mainframe->plater()->sidebar().filament_panel());
    if (!filament_panel)
        return;

    const auto& items = filament_panel->get_filament_items();
    if (m_index < 0 || m_index >= static_cast<int>(items.size()))
        return;

    FilamentItem* item = items[m_index];
    if (item)
        item->edit_preset();
}

void MaterialContextMenu::OnDelete()
{
    Slic3r::GUI::wxGetApp().plater()->sidebar().delete_filament(m_index);
}

static void decompose_filament_color_after_publication(int filament_index)
{
    auto _filamentPanel = dynamic_cast<FilamentPanel*>(wxGetApp().mainframe->plater()->sidebar().filament_panel());
    if (!_filamentPanel)
        return;

    auto items = _filamentPanel->get_filament_items();
    if (items.empty() || filament_index < 0 || static_cast<size_t>(filament_index) >= items.size())
        return;

    // Resolve source target color and physical list from the live FilamentItem views.
    FilamentItem* source_item = items[filament_index];
    if (!source_item)
        return;

    const wxColour target_color = source_item->color();
    if (!target_color.IsOk())
        return;

    auto* preset_bundle = wxGetApp().preset_bundle;
    if (!preset_bundle)
        return;

    // Build physical colors / names / types for the dialog. Use the source
    // FilamentItem views so what the dialog sees matches what the user sees.
    std::vector<std::string>       physical_colors;
    std::vector<std::string>       filament_names;
    std::vector<std::string>       filament_types;
    std::vector<size_t>            physical_config_indices;
    physical_colors.reserve(items.size());
    filament_names.reserve(items.size());
    filament_types.reserve(items.size());
    physical_config_indices.reserve(items.size());

    for (size_t i = 0; i < items.size(); ++i) {
        FilamentItem* it = items[i];
        if (!it)
            continue;
        const std::string hex = it->color().GetAsString(wxC2S_HTML_SYNTAX).ToStdString();
        physical_colors.push_back(decompose_normalize_color_hex(hex));
        filament_names.push_back(it->name().ToStdString().empty() ? std::string("Filament ") + std::to_string(i + 1) : it->name().ToStdString());

        std::string ftype = "PLA";
        if (i < preset_bundle->filament_presets.size()) {
            const std::string& preset_name = preset_bundle->filament_presets[i];
            Slic3r::Preset* preset = preset_bundle->filaments.find_preset(preset_name);
            ftype = filament_type_for_color_decompose(preset);
        }
        filament_types.push_back(ftype);
        physical_config_indices.push_back(i);
    }

    // Private inner-wall recipes retain runtime IDs but do not consume public
    // painting slots. The dialog counts physical slots plus its new public row;
    // the commit also validates the complete N+M+T runtime namespace.
    const size_t current_filament_count = preset_bundle->filament_presets.size();
    const Slic3r::TextureMappingLayout runtime_layout = Slic3r::checked_texture_mapping_layout(
        Slic3r::texture_mapping_id_context(
            preset_bundle->filament_presets.size(), preset_bundle->mixed_filaments),
        preset_bundle->texture_mapping.zone_count());
    const size_t structured_count = preset_bundle->filament_presets.size() +
        preset_bundle->mixed_filaments.public_virtual_span();
    const size_t available = runtime_layout.executable() && runtime_layout.total_runtime_channels ?
        std::min(kMaxPaintFilamentId - structured_count,
                 kMaxTextureMappingRuntimeChannels - *runtime_layout.total_runtime_channels) : 0;
    const size_t max_filament_count = current_filament_count + available;

    ColorDecomposeDialog dlg(wxGetApp().mainframe,
                             filament_index,
                             target_color,
                             physical_colors,
                             filament_names,
                             filament_types,
                             current_filament_count,
                             max_filament_count,
                             physical_config_indices);

    if (dlg.ShowModal() != wxID_OK)
        return;

    ColorDecomposeResult result = dlg.get_result();
    const std::string required_type = decompose_material_type(result.mode);
    // 注意：CMYW/RYBW 单色 (components.size() == 1) 也要往下走——
    // 可能需要新增该 base color 的物理耗材槽位（参照多色“缺耗材”流程）。
    // Step 2 的 final_components.size() < 2 检查会拦截 mixed filament 创建。

    // Convert the dialog result into a MixedFilamentResult, identifying which
    // official base-color components need a brand-new physical slot.
    MixedFilamentResult                          mixed_result;
    std::vector<DecomposeMissingComponent>       missing;
    const bool double_wall_mode = result.mode == DecomposeMode::DoubleWallCMYW ||
                                  result.mode == DecomposeMode::DoubleWallRYBW ||
                                  result.mode == DecomposeMode::DoubleWallTranslucentCMYW;
    if (double_wall_mode) {
        std::set<std::string> known_missing;
        auto collect_missing = [&](const std::vector<DecomposeComponent>& components) {
            for (const DecomposeComponent& component : components) {
                const DecomposeOfficialComponent official = lookup_decompose_official_component(
                    required_type, result.mode, component.base_color, component.colour);
                if (find_existing_decompose_component(official, physical_colors, filament_types,
                                                      physical_config_indices, size_t(-1),
                                                      required_type) > 0 ||
                    !known_missing.insert(official.color_hex).second)
                    continue;
                DecomposeMissingComponent item;
                item.official_component = official;
                item.display_name = decompose_base_color_display(component.base_color) +
                    wxString(" ") + wxString::FromUTF8(required_type);
                missing.push_back(std::move(item));
            }
        };
        collect_missing(result.components);
        collect_missing(result.inner_wall_components);
    } else if (!prepare_decompose_mixed_result(result,
                                               static_cast<size_t>(filament_index),
                                               static_cast<size_t>(filament_index),
                                               physical_colors,
                                               filament_types,
                                               physical_config_indices,
                                               mixed_result,
                                               missing)) {
        return;
    }

    // Ask user to confirm creating any missing physical filaments.
    if (!confirm_create_decompose_missing_components(wxGetApp().mainframe, missing))
        return;

    // Match the exact material family before creating physical slots. In
    // particular, Hyper PLA and Hyper PLA-Translucent are not interchangeable.
    std::string standard_preset;
    if (!missing.empty()) {
        const std::string source_preset_name =
            static_cast<size_t>(filament_index) < preset_bundle->filament_presets.size() ?
            preset_bundle->filament_presets[filament_index] : std::string();
        const auto active_printer = preset_bundle->printers.get_edited_preset_with_vendor_profile();
        const auto usable_preset = [&](Slic3r::Preset* preset) {
            return preset != nullptr && filament_type_for_color_decompose(preset) == required_type &&
                   preset->is_visible && is_compatible_with_printer(
                       preset_bundle->filaments.get_preset_with_vendor_profile(*preset), active_printer);
        };
        auto* source_preset = preset_bundle->filaments.find_preset(source_preset_name, false);
        if (usable_preset(source_preset))
            standard_preset = source_preset_name;
        if (standard_preset.empty()) {
            // Prefer the current project's matching printer settings.
            for (const std::string& name : preset_bundle->filament_presets) {
                if (usable_preset(preset_bundle->filaments.find_preset(name, false))) {
                    standard_preset = name;
                    break;
                }
            }
        }
        if (standard_preset.empty()) {
            for (const auto& preset : preset_bundle->filaments.get_presets()) {
                if (usable_preset(preset_bundle->filaments.find_preset(preset.name, false))) {
                    standard_preset = preset.name;
                    break;
                }
            }
        }
        if (standard_preset.empty()) {
            BOOST_LOG_TRIVIAL(error) << "[ColorDecompose] No compatible " << required_type
                                     << " preset for the current printer";
            show_error(wxGetApp().mainframe, required_type == kDecomposeHyperPlaTranslucentType
                ? _L("No compatible Hyper PLA-Translucent preset is available for the current printer.")
                : _L("No compatible Hyper PLA preset is available for the current printer."));
            return;
        }
    }

    // Build prospective physical components without mutating the project. The
    // shared append transaction preflights their target N together with the new
    // FullSpectrum slot and every existing Texture slot before publishing any
    // part of the change.
    std::vector<wxColour> new_physical_colors;
    new_physical_colors.reserve(missing.size());
    for (const DecomposeMissingComponent &component : missing) {
        wxColour color(component.official_component.color_hex);
        if (!color.IsOk()) {
            switch (component.official_component.base_color) {
            case DecomposeBaseColor::Cyan:    color = wxColour(0, 255, 255); break;
            case DecomposeBaseColor::Magenta: color = wxColour(255, 0, 255); break;
            case DecomposeBaseColor::Yellow:  color = wxColour(255, 255, 0); break;
            case DecomposeBaseColor::White:   color = wxColour(255, 255, 255); break;
            case DecomposeBaseColor::Red:     color = wxColour(255, 0, 0); break;
            case DecomposeBaseColor::Green:   color = wxColour(0, 255, 0); break;
            case DecomposeBaseColor::Blue:    color = wxColour(0, 0, 255); break;
            default:                          color = wxColour(204, 204, 204); break;
            }
        }
        new_physical_colors.push_back(color);
    }
    const std::vector<std::string> new_physical_preset_names(
        new_physical_colors.size(), standard_preset);

    // Step 2: compute the final 1-based physical component IDs. Missing
    // components occupy the prospective physical tail; no project state has
    // changed yet.
    const size_t num_physical_before =
        preset_bundle->filament_presets.size();

    // For each component slot: if it was a "missing" base color, point it at
    // the matching newly appended physical. Otherwise keep the existing
    // 1-based index (which still points at the same physical since new
    // physicals were appended at the end).
    std::vector<unsigned int> final_components;
    std::vector<int>          final_ratios;
    final_components.reserve(mixed_result.components.size());
    final_ratios.reserve(mixed_result.ratios.size());

    size_t missing_pos = 0;
    for (size_t i = 0; i < mixed_result.components.size(); ++i) {
        const unsigned int comp_idx = mixed_result.components[i];
        if (comp_idx == 0) {
            if (missing_pos >= new_physical_colors.size())
                return;
            const unsigned int new_idx = static_cast<unsigned int>(
                num_physical_before + missing_pos + 1);
            final_components.push_back(new_idx);
            ++missing_pos;
        } else {
            final_components.push_back(comp_idx);
        }
        final_ratios.push_back(mixed_result.ratios[i]);
    }

    if (double_wall_mode) {
        // Resolve both walls against the prospective physical palette. The
        // shared transaction creates physical slots, the private helper and its
        // public owner together, preserving all existing M/T references.
        const size_t target_num_physical = num_physical_before + new_physical_colors.size();
        std::vector<std::string> prospective_colors;
        prospective_colors.reserve(target_num_physical);
        const auto* color_option =
            preset_bundle->project_config.option<Slic3r::ConfigOptionStrings>("filament_colour");
        for (size_t i = 0; i < num_physical_before; ++i)
            prospective_colors.push_back(color_option != nullptr && i < color_option->values.size()
                ? color_option->values[i] : "#CCCCCC");
        for (const wxColour& color : new_physical_colors)
            prospective_colors.push_back(color.GetAsString(wxC2S_HTML_SYNTAX).ToStdString());

        auto resolve_recipe = [&](const std::vector<DecomposeComponent>& components,
                                  MixedFilamentResult& recipe) {
            for (const DecomposeComponent& component : components) {
                const DecomposeOfficialComponent official = lookup_decompose_official_component(
                    required_type, result.mode, component.base_color, component.colour);
                unsigned int resolved = 0;
                for (size_t i = 0; i < prospective_colors.size(); ++i) {
                    if (decompose_normalize_color_hex(prospective_colors[i]) != official.color_hex)
                        continue;
                    if (i < num_physical_before) {
                        auto* preset = preset_bundle->filaments.find_preset(preset_bundle->filament_presets[i], false);
                        if (filament_type_for_color_decompose(preset) != required_type)
                            continue;
                    }
                    resolved = static_cast<unsigned int>(i + 1);
                    break;
                }
                if (resolved == 0)
                    return false;
                const auto existing = std::find(recipe.components.begin(), recipe.components.end(), resolved);
                if (existing == recipe.components.end()) {
                    recipe.components.push_back(resolved);
                    recipe.ratios.push_back(component.ratio);
                } else {
                    recipe.ratios[size_t(existing - recipe.components.begin())] += component.ratio;
                }
            }
            return !recipe.components.empty();
        };

        MixedFilamentResult outer_recipe;
        MixedFilamentResult inner_recipe;
        if (!resolve_recipe(result.components, outer_recipe) ||
            !resolve_recipe(result.inner_wall_components, inner_recipe))
            return;

        std::vector<MixedFilamentResult> recipes;
        if (outer_recipe.components == inner_recipe.components && outer_recipe.ratios == inner_recipe.ratios) {
            // An identical recipe on both walls is one public mixed filament.
            if (inner_recipe.components.size() > 1)
                recipes.push_back(std::move(inner_recipe));
        } else {
            unsigned int inner_id = inner_recipe.components.front();
            if (inner_recipe.components.size() > 1) {
                inner_recipe.internal = true;
                inner_id = static_cast<unsigned int>(target_num_physical +
                    preset_bundle->mixed_filaments.virtual_count() + 1);
                recipes.push_back(std::move(inner_recipe));
            }
            outer_recipe.components = {outer_recipe.components.front()};
            outer_recipe.ratios = {100};
            outer_recipe.inner_wall_filaments = {inner_id};
            recipes.push_back(std::move(outer_recipe));
        }

        const bool has_mixed_recipe = !recipes.empty();
        const unsigned int single_id = has_mixed_recipe ? 0 : outer_recipe.components.front();
        Plater* plater = wxGetApp().plater();
        if (plater == nullptr)
            return;
        std::vector<unsigned int> appended_ids;
        if ((has_mixed_recipe || !new_physical_colors.empty()) &&
            !plater->sidebar().append_mixed_filament_results(
                recipes, new_physical_colors, new_physical_preset_names, &appended_ids)) {
            BOOST_LOG_TRIVIAL(warning) << "[DecomposeColor] Double-wall transaction was rejected.";
            return;
        }
        if (has_mixed_recipe)
            apply_double_wall_wall_loops();
        // The public outer-wall recipe is last; any preceding row is its private helper.
        if (result.replace_target_on_model)
            plater->replace_filament_on_model(static_cast<unsigned int>(filament_index + 1),
                has_mixed_recipe ? appended_ids.back() : single_id);
        return;
    }

    if (final_ratios.size() != final_components.size() ||
        missing_pos != new_physical_colors.size())
        return;
    if (final_components.size() < 2) {
        if (final_components.empty())
            return;
        Plater* plater = wxGetApp().plater();
        if (plater == nullptr)
            return;
        if (!new_physical_colors.empty() && !plater->sidebar().append_mixed_filament_results(
                {}, new_physical_colors, new_physical_preset_names))
            return;
        if (result.replace_target_on_model)
            plater->replace_filament_on_model(static_cast<unsigned int>(filament_index + 1), final_components.front());
        return;
    }

    // Commit through the shared FullSpectrum transaction. It reserves the new
    // M slot, shifts every Texture suffix ID by stable zone identity, and
    // remaps model/painting/global-role references as one operation.
    mixed_result.components = std::move(final_components);
    mixed_result.ratios = std::move(final_ratios);
    Plater *plater = wxGetApp().plater();
    std::vector<unsigned int> appended_ids;
    if (plater == nullptr ||
        !plater->sidebar().append_mixed_filament_results(
            {mixed_result}, new_physical_colors, new_physical_preset_names, &appended_ids)) {
        BOOST_LOG_TRIVIAL(warning)
            << "[DecomposeColor] FullSpectrum transaction was rejected.";
        return;
    }
    if (result.replace_target_on_model)
        plater->replace_filament_on_model(static_cast<unsigned int>(filament_index + 1), appended_ids.front());
}

void MaterialContextMenu::OnDecomposeColor()
{
    Plater* plater = wxGetApp().plater();
    auto* bundle = wxGetApp().preset_bundle;
    auto* panel = plater != nullptr
        ? dynamic_cast<FilamentPanel*>(plater->sidebar().filament_panel()) : nullptr;
    if (plater == nullptr || bundle == nullptr || panel == nullptr)
        return;
    const auto items = panel->get_filament_items();
    if (m_index < 0 || size_t(m_index) >= items.size() || items[size_t(m_index)] == nullptr)
        return;

    wxGetApp().track_usage_event("click_color_decompose");
    // The popup menu is destroyed as soon as its action returns. Retain only
    // weak project/panel owners and the source-slot identity across publication.
    const wxWeakRef<Plater> plater_lifetime(plater);
    const wxWeakRef<FilamentPanel> panel_lifetime(panel);
    const uint64_t project_id = plater->model().id().id;
    const int filament_index = m_index;
    const auto source_presets = bundle->filament_presets;
    const wxColour source_color = items[size_t(m_index)]->color();
    const auto open_when_ready = [plater_lifetime, panel_lifetime, project_id,
                                  filament_index, source_presets, source_color] {
        Plater* current = plater_lifetime.get();
        auto* current_panel = panel_lifetime.get();
        auto* current_bundle = wxGetApp().preset_bundle;
        if (current == nullptr || current_panel == nullptr || wxGetApp().plater() != current ||
            current->model().id().id != project_id ||
            current->sidebar().filament_panel() != current_panel || current_bundle == nullptr ||
            current_bundle->filament_presets != source_presets)
            return;
        const auto current_items = current_panel->get_filament_items();
        if (size_t(filament_index) >= current_items.size() ||
            current_items[size_t(filament_index)] == nullptr ||
            current_items[size_t(filament_index)]->color() != source_color ||
            !current->gpu_paint_legacy_annotation_consumer_admitted())
            return;
        decompose_filament_color_after_publication(filament_index);
    };
    // Decomposing may append physical colors or shift existing private inner
    // slots. Acquire the exact boundary before asking the user for a recipe.
    if (!plater->defer_gizmo_action(open_when_ready, true))
        open_when_ready();
}
