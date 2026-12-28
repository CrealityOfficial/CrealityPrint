#include "libslic3r/libslic3r.h"
#include "KBShortcutsDialog.hpp"
#include "Widgets/ControlAppearance.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/PopupListStyle.hpp"
#include "Widgets/RadioBox.hpp"
#include "Widgets/ScrolledWindow.hpp"
#include <algorithm>
#include <memory>
#include <wx/control.h>
#include <wx/dcbuffer.h>
#include <wx/graphics.h>
#include "I18N.hpp"
#include "libslic3r/Utils.hpp"
#include "GUI.hpp"
#include "Notebook.hpp"
#include <wx/scrolwin.h>
#include <wx/display.h>
#include "GUI_App.hpp"
#include "wxExtensions.hpp"
#include "MainFrame.hpp"
#include <wx/notebook.h>
#include "libslic3r/common_header/common_header.h"
#include <wx/glcanvas.h>
#include "GLCanvas3D.hpp"
namespace Slic3r {
namespace GUI {

class SelectableCard final : public Button
{
public:
    using Rows = std::vector<std::pair<wxString, wxString>>;

    SelectableCard(wxWindow* parent, const wxString& title, Rows rows)
        : Button(parent, title), m_rows(std::move(rows))
    {
        SetName(title);
        SetFont(Label::Body_13);
        SetCursor(wxCursor(wxCURSOR_HAND));
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        BindParameterControlFeedback(*this);
        Bind(wxEVT_PAINT, &SelectableCard::OnPaint, this);
        const auto refresh_focus = [this](wxFocusEvent& event) { Refresh(false); event.Skip(); };
        Bind(wxEVT_SET_FOCUS, refresh_focus);
        Bind(wxEVT_KILL_FOCUS, refresh_focus);
        UpdateMetrics();
    }

    void SetSelected(bool selected)
    {
        m_selected = selected;
        Refresh(false);
    }

    void UpdateMetrics()
    {
        const int header = std::max(FromDIP(20), GetCharHeight());
        SetMinSize(wxSize(0, FromDIP(34) + header + int(m_rows.size()) * RowHeight()));
    }

private:
    int RowHeight() const { return std::max(FromDIP(24), GetCharHeight() + FromDIP(4)); }

    void OnPaint(wxPaintEvent&)
    {
        wxAutoBufferedPaintDC dc(this);
        dc.SetBackground(wxBrush(DialogStyle::Surface()));
        dc.Clear();
        const wxSize size = GetClientSize();
        if (size.x <= FromDIP(36) || size.y <= FromDIP(36))
            return;

        const bool dark = wxGetApp().dark_mode();
        const wxMouseState mouse = wxGetMouseState();
        const bool hovered = GetScreenRect().Contains(mouse.GetPosition());
        const wxColour text(dark ? "#F4F6FA" : "#20232D");
        const wxColour secondary(dark ? "#B2BAC6" : "#686D79");
        const wxColour outline = m_selected || HasFocus() ? wxColour(dark ? "#27A565" : "#159753") : DialogStyle::Divider();
        const wxColour fill(m_selected ? (dark ? "#233830" : "#EAF8F0") : (dark ? "#282F37" : "#F8FAFC"));
        const int margin = FromDIP(12);
        const int header = std::max(FromDIP(20), GetCharHeight());
        const int divider_y = margin + header + FromDIP(6);
        const double diameter = StyledRadioButton::IndicatorDiameter * FromDIP(100) / 100.0;
        const wxRect2DDouble indicator(size.x - margin - diameter, margin + (header - diameter) / 2.0,
                                       diameter, diameter);
        const int border = FromDIP(2);
        const int radius = FromDIP(8);
        const wxRect interior(border, border, size.x - 2 * border, size.y - 2 * border);
        if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::CreateFromUnknownDC(dc)}) {
            gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
            gc->SetPen(*wxTRANSPARENT_PEN);
            gc->SetBrush(wxBrush(outline));
            gc->DrawRoundedRectangle(0, 0, size.x, size.y, radius);
            gc->SetBrush(wxBrush(fill));
            gc->DrawRoundedRectangle(interior.x, interior.y, interior.width, interior.height, radius - border);
            if (hovered || HasFocus()) {
                gc->SetBrush(wxBrush(PopupListStyle::HoverColour(hovered && mouse.LeftIsDown() && HasCapture())));
                gc->DrawRoundedRectangle(interior.x, interior.y, interior.width, interior.height, radius - border);
            }
            gc->SetBrush(wxBrush(DialogStyle::Divider()));
            gc->DrawRectangle(margin, divider_y, size.x - 2 * margin, FromDIP(1));
            StyledRadioButton::PaintIndicator(*gc, indicator, m_selected, Slic3r::GUI::enabled_for_paint(*this));
        }

        wxFont title_font = GetFont();
        title_font.SetWeight(wxFONTWEIGHT_SEMIBOLD);
        dc.SetFont(title_font);
        dc.SetTextForeground(text);
        dc.DrawText(wxControl::Ellipsize(GetLabel(), dc, wxELLIPSIZE_END,
                                        std::max(1, static_cast<int>(indicator.m_x) - margin - FromDIP(8))),
                    margin, margin + (header - dc.GetCharHeight()) / 2);

        wxFont key_font = GetFont();
        key_font.SetWeight(wxFONTWEIGHT_MEDIUM);
        dc.SetFont(key_font);
        int key_width = 0;
        for (const auto& row : m_rows)
            key_width = std::max(key_width, dc.GetTextExtent(row.first).x);
        const int available = size.x - 2 * margin - FromDIP(12);
        key_width = std::min(key_width, available / 2);
        const int desc_width = available - key_width;
        const int right = size.x - margin;
        const int row_height = RowHeight();
        int y = divider_y + FromDIP(4);
        for (const auto& [key, desc] : m_rows) {
            dc.SetFont(key_font);
            dc.SetTextForeground(text);
            dc.DrawText(wxControl::Ellipsize(key, dc, wxELLIPSIZE_END, std::max(1, key_width)),
                        margin, y + (row_height - dc.GetCharHeight()) / 2);
            dc.SetFont(GetFont());
            dc.SetTextForeground(secondary);
            const wxString description = wxControl::Ellipsize(desc, dc, wxELLIPSIZE_END, std::max(1, desc_width));
            dc.DrawText(description, right - dc.GetTextExtent(description).x, y + (row_height - dc.GetCharHeight()) / 2);
            y += row_height;
        }
    }

    Rows m_rows;
    bool m_selected = false;
};

namespace {
class ShortcutPageViewport final : public SettingsScrolledWindow
{
public:
    ShortcutPageViewport(wxWindow* parent, wxWindow* bar)
        : SettingsScrolledWindow(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL | wxCLIP_CHILDREN)
    {
        SetScrollRate(0, 1);
        AttachScrollbar(bar, 1, true, ScrollBackground::Solid);
        Bind(wxEVT_MOUSEWHEEL, &ShortcutPageViewport::OnWheel, this);
        bar->Bind(wxEVT_MOUSEWHEEL, &ShortcutPageViewport::OnWheel, this);
    }

private:
    void OnWheel(wxMouseEvent& event)
    {
        if (!HandlePixelScrollWheel(event))
            event.Skip();
    }
};
} // namespace

KBShortcutsDialog::KBShortcutsDialog()
    : StyledDialog(static_cast<wxWindow*>(wxGetApp().mainframe), wxID_ANY, _L("Keyboard Shortcuts"),
                   wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
{
    const wxFont& font = wxGetApp().normal_font();
    const wxFont& bold_font = wxGetApp().bold_font();
    SetFont(font);
    const std::string icon_path = (boost::format("%1%/images/%2%.ico") % resources_dir() % Slic3r::CxBuildInfo::getIconName()).str();
    SetIcon(wxIcon(encode_path(icon_path.c_str()), wxBITMAP_TYPE_ICO));
    wxGetApp().UpdateDlgDarkUI(this);
    SetBackgroundColour(DialogStyle::Surface());
    SetDialogBottomLeftColour(DialogStyle::Sidebar());

    auto* body = new wxBoxSizer(wxHORIZONTAL);
    m_panel_selects = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL);
    m_panel_selects->SetBackgroundColour(DialogStyle::Sidebar());
    auto* navigation = new wxBoxSizer(wxVERTICAL);
    navigation->AddSpacer(FromDIP(20));
    if (wxGetApp().is_editor()) {
        navigation->Add(create_button(_L("Global")), 0, wxEXPAND);
        navigation->Add(create_button(_L("Prepare")), 0, wxEXPAND);
        navigation->Add(create_button(_L("Toolbar")), 0, wxEXPAND);
        navigation->Add(create_button(_L("Objects list")), 0, wxEXPAND);
    }
    navigation->Add(create_button(_L("Preview")), 0, wxEXPAND);
    m_panel_selects->SetSizer(navigation);
    body->Add(m_panel_selects, 0, wxEXPAND);

    const wxSize viewport_size = FromDIP(wxSize(870, 500));
    m_simplebook = new wxSimplebook(this, wxID_ANY, wxDefaultPosition, viewport_size, 0);
    m_simplebook->SetMinSize(viewport_size);
    m_simplebook->SetBackgroundColour(DialogStyle::Surface());
    body->Add(m_simplebook, 1, wxEXPAND | wxLEFT, FromDIP(12));

    fill_shortcuts();
    for (const auto& shortcuts : m_full_shortcuts)
        m_simplebook->AddPage(create_page(m_simplebook, shortcuts, font, bold_font), shortcuts.first.first);

    SetDialogContentSizer(body);
    select_tab(0);
    Layout();
    Fit();
    CenterOnParent();
}

void KBShortcutsDialog::create_mouse_scheme_cards(wxWindow* parent)
{
#ifdef __APPLE__
    const SelectableCard::Rows first{
        {_L("Click"), _L("Rotate View")},
        {_L("Control+Click"), _L("Pan View")},
        {_L("Shift+mouse"), _L("Select objects by rectangle")},
    };
    const SelectableCard::Rows second{
        {_L("Click"), _L("Rotate View")},
        {_L("Right mouse button"), _L("Pan View")},
        {_L("Shift+mouse"), _L("Select objects by rectangle")},
    };
#else
    const SelectableCard::Rows first{
        {_L("Left mouse button"), _L("Select objects by rectangle")},
        {_L("Right mouse button"), _L("Rotate View")},
        {_L("Shift+Left mouse button"), _L("Pan View")},
    };
    const SelectableCard::Rows second{
        {_L("Left mouse button"), _L("Rotate View")},
        {_L("Right mouse button"), _L("Pan View")},
        {_L("Shift+Left mouse button"), _L("Select objects by rectangle")},
    };
#endif
    m_card_scheme_a = new SelectableCard(parent, _L("Mouse shortcut scheme 1"), first);
    m_card_scheme_b = new SelectableCard(parent, _L("Mouse shortcut scheme 2"), second);
    auto* row = new wxBoxSizer(wxHORIZONTAL);
    row->Add(m_card_scheme_a, 1, wxEXPAND);
    row->AddSpacer(FromDIP(12));
    row->Add(m_card_scheme_b, 1, wxEXPAND);
    parent->SetSizer(row);
    m_card_scheme_a->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { select_scheme(true); });
    m_card_scheme_b->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { select_scheme(false); });
}

void KBShortcutsDialog::select_scheme(bool choose_a)
{
    m_card_scheme_a->SetSelected(choose_a);
    m_card_scheme_b->SetSelected(!choose_a);

    const int scheme = choose_a ? 0 : 1;
    wxGetApp().app_config->set("mouse_scheme", choose_a ? "0" : "1");
    wxGetApp().app_config->save();
    wxGetApp().send_app_message("CP_MOUSE_SCHEME=" + std::to_string(scheme), /*bforce=*/true);
    if (auto* plater = wxGetApp().plater()) {
        auto apply = [&](GLCanvas3D* c) {
            if (!c)
                return;
            c->set_mouse_scheme(scheme);
            if (auto* win = c->get_wxglcanvas()) {
                win->Refresh(false);
#ifdef __WXMSW__
                win->Update();
#endif
            }
        };
        apply(plater->get_view3D_canvas3D());
        apply(plater->get_preview_canvas3D());
        apply(plater->get_assmeble_canvas3D());
        apply(plater->get_current_canvas3D(false));
    }
}

void KBShortcutsDialog::select_tab(size_t index)
{
    if (index >= m_simplebook->GetPageCount())
        return;
    const wxColour ink = wxGetApp().dark_mode() ? *wxWHITE : DialogStyle::Text();
    for (size_t i = 0; i < m_navigation.size(); ++i) {
        const auto& row = m_navigation[i];
        const bool selected = i == index;
        const wxColour fill = selected ? DialogStyle::SelectedRow() : DialogStyle::Sidebar();
        row.panel->SetBackgroundColour(fill);
        row.label->SetBackgroundColour(fill);
        row.label->SetForegroundColour(ink);
        row.panel->Refresh();
        row.label->Refresh();
    }
    m_simplebook->SetSelection(index);
}

wxWindow* KBShortcutsDialog::create_button(const wxString& text)
{
    const size_t index = m_navigation.size();
    auto* panel = new wxPanel(m_panel_selects, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(150, 28)));
    panel->SetBackgroundColour(DialogStyle::Sidebar());
    panel->SetCursor(wxCursor(wxCURSOR_HAND));
    auto* label = new wxStaticText(panel, wxID_ANY, text);
    label->SetFont(Label::Body_13);
    label->SetForegroundColour(wxGetApp().dark_mode() ? *wxWHITE : DialogStyle::Text());
    const wxSize label_size = label->GetBestSize();
    const int inset = FromDIP(16);
    panel->SetMinSize(wxSize(std::max(FromDIP(150), label_size.x + 2 * inset),
                             std::max(FromDIP(28), label_size.y)));

    auto* row = new wxBoxSizer(wxHORIZONTAL);
    row->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, inset);
    panel->SetSizer(row);
    const auto select = [this, index](wxMouseEvent&) { select_tab(index); };
    panel->Bind(wxEVT_LEFT_DOWN, select);
    label->Bind(wxEVT_LEFT_DOWN, select);
    m_navigation.push_back({panel, label});
    return panel;
}

void KBShortcutsDialog::on_dpi_changed(const wxRect&)
{
    for (auto* card : {m_card_scheme_a, m_card_scheme_b})
        if (card)
            card->UpdateMetrics();
    Layout();
    Fit();
    RefreshDialogChrome();
}

void KBShortcutsDialog::fill_shortcuts()
{
    const std::string& ctrl = GUI::shortkey_ctrl_prefix();
    const std::string& alt = GUI::shortkey_alt_prefix();

    if (wxGetApp().is_editor()) {
        Shortcuts global_shortcuts = {
            // File
            { ctrl + "N", L("New Project") },
            { ctrl + "O", L("Open Project") },
            { ctrl + "S", L("Save Project") },
            { ctrl + "Shift+S", L("Save Project as")},
            // File>Import
            { ctrl + "I", L("Import geometry data from STL/STEP/3MF/OBJ/AMF files") },
            // File>Export
            //{ ctrl + "G", L("Export plate sliced file")},
            { ctrl + "G", L("Export G-code")},
            // Slice plate
            { ctrl + "R", L("Slice plate")},
            // Send to Print
#ifdef __APPLE__
            { L("⌘+Shift+G"), L("Send print")},
#else
            { L("Ctrl+Shift+G"), L("Send print")},
#endif // __APPLE

            // Edit
            { ctrl + "X", L("Cut") },
            { ctrl + "C", L("Copy to clipboard") },
            { ctrl + "V", L("Paste from clipboard") },
            // Configuration
            { ctrl + "P", L("Preferences") },
            //3D control
#ifdef __APPLE__
            { ctrl + "Shift+M", L("Show/Hide 3Dconnexion devices settings dialog") },
#else
            { ctrl + "M", L("Show/Hide 3Dconnexion devices settings dialog") },
#endif // __APPLE
            
            // Switch table page
            { ctrl + "Tab", L("Switch table page")},
            //DEL
            #ifdef __APPLE__
                {"fn+⌫", L("Delete selected")},
            #else
                {L("Del"), L("Delete selected")},
            #endif
            // Help
            { L("Shift+Alt+?"), L("Show keyboard shortcuts list") }
        };
        m_full_shortcuts.push_back({{_L("Global shortcuts"), ""}, global_shortcuts});

        Shortcuts plater_shortcuts = {
            //{ L("Left mouse button"), L("Rotate View") },
            //{ L("Right mouse button"), L("Pan View") },
            { L("Mouse wheel"), L("Zoom View") },
            { "A", L("Arrange all objects") },
            { L("Shift+A"), L("Arrange objects on selected plates") },

            //{ "R", L("Auto orientates selected objects or all objects.If there are selected objects, it just orientates the selected ones.Otherwise, it will orientates all objects in the project.") },
            {L("Shift+R"), L("Auto orientates selected objects or all objects.If there are selected objects, it just orientates the selected ones.Otherwise, it will orientates all objects in the current disk.")},

            {L("Shift+Tab"), L("Collapse/Expand the sidebar")},
            #ifdef __APPLE__
                {L("⌘+Any arrow"), L("Movement in camera space")},
                {L("⌥+Left mouse button"), L("Select a part")},
                {L("⌘+Left mouse button"), L("Select multiple objects")},
            #else
                {L("Ctrl+Any arrow"), L("Movement in camera space")},
                {L("Alt+Left mouse button"), L("Select a part")},
                {L("Ctrl+Left mouse button"), L("Select multiple objects")},

            #endif
            //{L("Shift+Left mouse button"), L("Select objects by rectangle")},
            {L("Arrow Up"), L("Move selection 10 mm in positive Y direction")},
            {L("Arrow Down"), L("Move selection 10 mm in negative Y direction")},
            {L("Arrow Left"), L("Move selection 10 mm in negative X direction")},
            {L("Arrow Right"), L("Move selection 10 mm in positive X direction")},
            {L("Shift+Any arrow"), L("Movement step set to 1 mm")},
            {L("Esc"), L("Deselect all")},
            {"1-9", L("keyboard 1-9: set filament for object/part")},
            {ctrl + "0", L("Camera view - Default")},
            {ctrl + "1", L("Camera view - Top")},
            {ctrl + "2", L("Camera view - Bottom")},
            {ctrl + "3", L("Camera view - Front")},
            {ctrl + "4", L("Camera view - Behind")},
            {ctrl + "5", L("Camera Angle - Left side")},
            {ctrl + "6", L("Camera Angle - Right side")},

            {ctrl + "A", L("Select all objects")},
            {ctrl + "D", L("Delete all")},
            {ctrl + "Z", L("Undo")},
            {ctrl + "Y", L("Redo")},
            { "M", L("Gizmo move") },
            { "S", L("Gizmo scale") },
            { "R", L("Gizmo rotate") },
            { "C", L("Gizmo cut") },
            { "H", L("Gizmo FDM paint-on fuzzy skin") },
            { "F", L("Gizmo Place face on bed") },
            { "L", L("Gizmo SLA support points") },
            { "P", L("Gizmo FDM paint-on seam") },
            { "T", L("Gizmo Text emboss / engrave")},
            { "I", L("Zoom in")},
            { "O", L("Zoom out")},
            { "Tab", L("Switch between Prepare/Preview") },

        };
        m_full_shortcuts.push_back({ { _L("Plater"), "" }, plater_shortcuts });

        Shortcuts gizmos_shortcuts = {
            {L("Esc"), L("Deselect all")},
            {L("Shift+"), L("Move: press to snap by 1mm")},
            #ifdef __APPLE__
                {L("⌘+Mouse wheel"), L("Support/Color Painting: adjust pen radius")},
                {L("⌥+Mouse wheel"), L("Support/Color Painting: adjust section position")},
            #else
		        {L("Ctrl+Mouse wheel"), L("Support/Color Painting: adjust pen radius")},
                {L("Alt+Mouse wheel"), L("Support/Color Painting: adjust section position")},
            #endif
        };
        m_full_shortcuts.push_back({{_L("Gizmo"), ""}, gizmos_shortcuts});

        Shortcuts object_list_shortcuts = {
            {"1-9", L("Set extruder number for the objects and parts") },
            {L("Del"), L("Delete objects, parts, modifiers  ")},
            {L("Esc"), L("Deselect all")},
            {ctrl + "C", L("Copy to clipboard")},
            {ctrl + "V", L("Paste from clipboard")},
            {ctrl + "X", L("Cut")},
            {ctrl + "A", L("Select all objects")},
            {ctrl + "K", L("Clone selected")},
            {ctrl + "Z", L("Undo")},
            {ctrl + "Y", L("Redo")},
            {L("Space"), L("Select the object/part and press space to change the name")},
            {L("Mouse click"), L("Select the object/part and mouse click to change the name")},
            {L("Alt"), L("Mouse clicks can select parts in the assembly model")},
            #ifdef __APPLE__
                {L("F5"), L("Center selected")},
            #else
		        {L("F3"), L("Center selected")},
            #endif
        };
        m_full_shortcuts.push_back({ { _L("Objects List"), "" }, object_list_shortcuts });
    }

    Shortcuts preview_shortcuts = {
        { L("Arrow Up"),    L("Vertical slider - Move active thumb Up")},
        { L("Arrow Down"),  L("Vertical slider - Move active thumb Down")},
        { L("Arrow Left"),  L("Horizontal slider - Move active thumb Left")},
        { L("Arrow Right"), L("Horizontal slider - Move active thumb Right")},
        { "L", L("On/Off one layer mode of the vertical slider")},
        { "C", L("On/Off g-code window")},
        { "Tab", L("Switch between Prepare/Preview") },
        {L("Shift+Any arrow"), L("Move slider 5x faster")},
        {L("Shift+Mouse wheel"), L("Move slider 5x faster")},
        #ifdef __APPLE__
            {L("⌘+Any arrow"), L("Move slider 5x faster")},
            {L("⌘+Mouse wheel"), L("Move slider 5x faster")},
        #else
		    {L("Ctrl+Any arrow"), L("Move slider 5x faster")},
		    {L("Ctrl+Mouse wheel"), L("Move slider 5x faster")},
       #endif
        { L("Home"),        L("Horizontal slider - Move to start position")},
        { L("End"),         L("Horizontal slider - Move to last position")},
    };
    m_full_shortcuts.push_back({ { _L("Preview"), "" }, preview_shortcuts });
}

wxPanel* KBShortcutsDialog::create_page(wxWindow* parent, const ShortcutsItem& shortcuts, const wxFont& font, const wxFont& bold_font)
{
    auto* main_page = new wxPanel(parent);
    main_page->SetBackgroundColour(DialogStyle::Surface());
    auto* main_sizer = new wxBoxSizer(wxVERTICAL);

    auto* scrollbar = new wxWindow(main_page, wxID_ANY);
    scrollbar->SetBackgroundColour(DialogStyle::Surface());
    scrollbar->SetMinSize(wxSize(FromDIP(8), -1));
    auto* scrollable_panel = new ShortcutPageViewport(main_page, scrollbar);
    scrollable_panel->SetBackgroundColour(DialogStyle::Surface());
    auto* scrollable_panel_sizer = new wxBoxSizer(wxVERTICAL);

    if (shortcuts.first.first == _L("Plater")) {
        auto* cards = new wxPanel(scrollable_panel);
        cards->SetBackgroundColour(DialogStyle::Surface());
        create_mouse_scheme_cards(cards);
        const int saved = wxAtoi(wxGetApp().app_config->get("mouse_scheme"));
        select_scheme(saved == 0);
        scrollable_panel_sizer->Add(cards, 0, wxEXPAND | wxTOP | wxLEFT | wxRIGHT, FromDIP(16));

        auto* line = new wxWindow(scrollable_panel, wxID_ANY);
        line->SetBackgroundColour(DialogStyle::Divider());
        line->SetMinSize(wxSize(-1, FromDIP(1)));
        scrollable_panel_sizer->Add(line, 0, wxEXPAND | wxTOP | wxLEFT | wxRIGHT, FromDIP(16));
    }

    if (!shortcuts.first.second.empty()) {
        main_sizer->AddSpacer(FromDIP(10));
        wxBoxSizer* info_sizer = new wxBoxSizer(wxHORIZONTAL);
        info_sizer->AddStretchSpacer();
        info_sizer->Add(new wxStaticText(main_page, wxID_ANY, shortcuts.first.second), 0);
        info_sizer->AddStretchSpacer();
        main_sizer->Add(info_sizer, 0, wxEXPAND);
        main_sizer->AddSpacer(FromDIP(10));
    }

    const int items_count = int(shortcuts.second.size());
    auto* grid_sizer = new wxFlexGridSizer(items_count, 2, FromDIP(10), FromDIP(20));
    // Make the description column grow to take available width to avoid
    // unintended wrapping on Linux with wider fonts.
    grid_sizer->AddGrowableCol(1, 1);
    grid_sizer->SetFlexibleDirection(wxBOTH);
    grid_sizer->SetNonFlexibleGrowMode(wxFLEX_GROWMODE_SPECIFIED);

    // Collect description labels to update wrap width on resize (Linux/GTK).
    std::vector<std::pair<wxStaticText*, wxString>> desc_labels;
    desc_labels.reserve(items_count);

    // Measure the maximum width needed by the first (key) column to avoid
    // GTK/Pango wrapping the last character when the column is squeezed.
    int max_key_width = 0;
    {
        wxClientDC dc(scrollable_panel);
        dc.SetFont(bold_font);
        for (int i = 0; i < items_count; ++i) {
            const auto& shortcut = shortcuts.second[i].first;
            wxSize      ext;
            dc.GetTextExtent(_(shortcut), &ext.x, &ext.y);
            max_key_width = std::max(max_key_width, ext.x);
        }
        // Add a small safety padding to account for DPI rounding.
        max_key_width += FromDIP(4);
    }

    for (int i = 0; i < items_count; ++i) {
        const auto &[shortcut, description] = shortcuts.second[i];
        auto key                            = new wxStaticText(scrollable_panel, wxID_ANY, _(shortcut));
        key->SetForegroundColour(DialogStyle::Text());
        key->SetFont(bold_font);
        // Prevent any wrapping and ensure enough width for the longest key.
        key->Wrap(-1);
        key->SetMinSize(wxSize(max_key_width, -1));
        grid_sizer->Add(key, 0, wxALIGN_CENTRE_VERTICAL | wxRIGHT, FromDIP(8));

        auto desc = new wxStaticText(scrollable_panel, wxID_ANY, _(description));
        desc->SetFont(font);
        desc->SetForegroundColour(DialogStyle::Text());
        // On Linux/GTK, wxStaticText may still wrap when the sizer gives
        // a smaller width. Force a very large wrap width to effectively
        // disable wrapping in normal dialog sizes.
        desc->Wrap(10000);
        grid_sizer->Add(desc, 0, wxALIGN_CENTRE_VERTICAL | wxEXPAND);
        desc_labels.emplace_back(desc, desc->GetLabel());
    }

    scrollable_panel_sizer->Add(grid_sizer, 1, wxEXPAND | wxALL, FromDIP(20));
    scrollable_panel->SetSizer(scrollable_panel_sizer);

    scrollable_panel->Bind(wxEVT_SIZE, [desc_labels = std::move(desc_labels), scrollable_panel, max_key_width,
                                        last_width = 0](wxSizeEvent& event) mutable {
        const int width = event.GetSize().x;
        if (width > 0 && width != last_width) {
            last_width = width;
            const int wrap = std::max(width - max_key_width - scrollable_panel->FromDIP(68), scrollable_panel->FromDIP(80));
            for (const auto& [label, text] : desc_labels) {
                label->SetLabel(text);
                label->Wrap(wrap);
            }
            scrollable_panel->FitInside();
            scrollable_panel->Layout();
        }
        event.Skip();
    });
    scrollable_panel->FitInside();

    auto* viewport_row = new wxBoxSizer(wxHORIZONTAL);
    viewport_row->Add(scrollable_panel, 1, wxEXPAND);
    viewport_row->Add(scrollbar, 0, wxEXPAND | wxTOP | wxBOTTOM | wxRIGHT, FromDIP(8));
    main_sizer->Add(viewport_row, 1, wxEXPAND);
    main_page->SetSizer(main_sizer);

    return main_page;
}

} // namespace GUI
} // namespace Slic3r
