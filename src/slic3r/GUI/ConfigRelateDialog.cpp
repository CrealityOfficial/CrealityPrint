#include "ConfigRelateDialog.hpp"
#include "Widgets/DialogRaster.hpp"
#include "Widgets/DialogScroll.hpp"
#include "ParamsPanel.hpp"
#include "OptionsGroup.hpp"
#include "GUI_App.hpp"
#include "MainFrame.hpp"
#include "Plater.hpp"
#include "MsgDialog.hpp"
#include "I18N.hpp"
#include "libslic3r/AppConfig.hpp"
#include <string>
#include <wx/event.h>
#include <wx/gdicmn.h>
#include <wx/language.h>
#include <wx/colour.h>
#include <wx/window.h>
#include <wx/notebook.h>
#include "Notebook.hpp"
#include "OG_CustomCtrl.hpp"
#include "wx/graphics.h"
#include "Widgets/CheckBox.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/RadioBox.hpp"
#include "Widgets/PopupListStyle.hpp"
#include "Widgets/ScrolledWindow.hpp"
#include "Widgets/TabCtrl.hpp"
#include "Widgets/SwitchButton.hpp"
#include <algorithm>
#include <chrono>
#include <set>
#include <wx/dataview.h>
#include <wx/dcbuffer.h>
#include <utility>
#include <wx/control.h>
#include <wx/dcclient.h>
#include <wx/display.h>
#include "Widgets/TextInput.hpp"
#include "Widgets/TextInputCtrl.hpp"
#include "Widgets/TextDisplay.hpp"
#include "slic3r/GUI/WebViewDialog.hpp"
#include "Tab.hpp"
#include <wx/listimpl.cpp>
#include <map>
#include <wx/string.h>

#include <wx/notebook.h>
#include <wx/treectrl.h>
#include <wx/button.h>
#include <wx/listbook.h>
#include <wx/choicebk.h>
#include <wx/simplebook.h>
#include <wx/toolbook.h>
#include <wx/treebook.h>
#include <wx/aui/auibook.h>

#include <iostream>
#include <string>
#include <locale>
#include <codecvt>

#ifdef __WINDOWS__
#ifdef _MSW_DARK_MODE
#include "dark_mode.hpp"
#endif // _MSW_DARK_MODE
#endif //__WINDOWS__
#include "libslic3r/common_header/common_header.h"
#include "CommunicateWithCXCloud.hpp"

namespace ConfigRelateGUI {
    namespace DialogStyle = Slic3r::GUI::DialogStyle;
    namespace PopupListStyle = Slic3r::GUI::PopupListStyle;
    static wxColour green = wxColour("#17CC5F");
    static wxColour white = wxColour("#FFFFFF");
    static const wxSize windowSize(1112, 734);
    static const wxSize minimumWindowSize(900, 600);

    static void setFont(wxWindow* win, int size);
    static wxSize scaleSize(wxWindow* win, const wxSize& size)
    {
        return win ? win->FromDIP(size) : size;
    }

    class _CheckBox : public wxCheckBox
    {
    public:
        _CheckBox(wxWindow* parent, const wxString& text) : wxCheckBox(parent, wxID_ANY, text) 
        {
            SetSize(scaleSize(parent, wxSize(400, 24)));
            setFont(this, 12);
        }
    };

    class _Button : public Button
    {
    public:
        _Button(wxWindow* parent, wxString text, wxSize size = wxSize(120,24)) : Button(parent, text)
        {
            SetBackgroundColour(wxColour(*wxWHITE));
            SetMinSize(size);
            SetMaxSize(size);
            SetFont(::Label::Body_12);
        
            m_defaultColor = StateColor(std::pair<wxColour, int>(green, StateColor::Pressed),
                                        std::pair<wxColour, int>(green, StateColor::Hovered),
                                        std::pair<wxColour, int>(wxColour("#6E6E73"), StateColor::Normal),
                                        std::pair<wxColour, int>(green, StateColor::Checked));
            SetBackgroundColor(m_defaultColor);
            SetForegroundColour(white);
            SetBorderWidth(0);


        }

    private:
        StateColor m_defaultColor;
    };

    using SelectedChangedFunc = std::function<void(int)>;
    class _Tab : public TabCtrl
    {
    public:
        _Tab(wxWindow* parent, const std::vector<wxString>& options)
            : TabCtrl(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE, true)
        {
            for (const auto& label : options)
                AppendItem(label);
            rescale();
        }

        void bind(SelectedChangedFunc func)
        {
            Bind(wxEVT_TAB_SEL_CHANGED, [this, func = std::move(func)](wxCommandEvent& event) {
                const int index = event.GetInt();
                if (event.GetEventObject() == this && index >= 0 && index < static_cast<int>(GetCount()))
                    func(index);
                else
                    event.Skip();
            });
        }

        void rescale()
        {
            Rescale();
            SetMinSize(wxSize(GetPreferredTabWidth(), FromDIP(32)));
        }

        void select(int index) { SelectItem(index); }
    };

    static void rescaleTabs(wxWindow* window)
    {
        if (!window)
            return;
        if (_Tab* tab = dynamic_cast<_Tab*>(window))
            tab->rescale();
        for (wxWindow* child : window->GetChildren())
            rescaleTabs(child);
    }

    // All relationship pages use the same surfaces and spacing.
    static wxPanel* make_panel(wxWindow* parent, const wxColour& colour = DialogStyle::Surface())
    {
        auto* panel = new wxPanel(parent);
        panel->SetBackgroundColour(colour);
        panel->SetForegroundColour(DialogStyle::Text());
        return panel;
    }

    static void paint_background(wxDC& dc, wxWindow& window, const wxColour& fallback)
    {
        if (!Slic3r::GUI::paint_settings_panel_background(dc, window)) {
            dc.SetBackground(wxBrush(fallback));
            dc.Clear();
        }
    }

    static wxPanel* make_parameter_pane(wxWindow* parent)
    {
        auto* pane = make_panel(parent);
        pane->SetName("preset_editor_parameter_surface");
        Slic3r::GUI::bind_settings_panel_background(*pane);
        pane->Bind(wxEVT_SIZE, [pane](wxSizeEvent& event) {
            pane->Refresh();
            event.Skip();
        });
        return pane;
    }

    static wxPanel* make_divider(wxWindow* parent, bool vertical = false)
    {
        auto* line = make_panel(parent, DialogStyle::Divider());
        const int thickness = parent->FromDIP(1);
        line->SetMinSize(vertical ? wxSize(thickness, -1) : wxSize(-1, thickness));
        return line;
    }

    static Button* add_footer_action(wxPanel* footer, const wxString& label, bool primary)
    {
        auto* button = new Button(footer, label);
        DialogStyle::StyleAction(*button, primary);
        button->SetPaddingSize(footer->FromDIP(wxSize(10, 0)));
        button->SetMinSize(footer->FromDIP(DialogStyle::action_size_dip()));
        auto* actions = footer->GetSizer();
        actions->Insert(actions->GetItemCount() - 1, button, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, footer->FromDIP(8));
        return button;
    }

    static wxPanel* make_footer(wxWindow* parent)
    {
        auto* footer = make_panel(parent, DialogStyle::Chrome());
        DialogStyle::StyleFooter(*footer);
        auto* actions = new wxBoxSizer(wxHORIZONTAL);
        actions->AddStretchSpacer();
        actions->AddSpacer(footer->FromDIP(12));
        DialogStyle::SetFooterActions(*footer, actions);
        return footer;
    }

    static void add_filter(wxBoxSizer& fields, wxStaticText& label, wxWindow& field, int proportion = 1, int min_width = 76)
    {
        if (fields.GetItemCount() > 0)
            fields.AddSpacer(label.FromDIP(16));
        label.SetFont(::Label::Body_14);
        label.SetForegroundColour(DialogStyle::Text());
        fields.Add(&label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, label.FromDIP(8));
        field.SetMinSize(wxSize(field.FromDIP(min_width), field.GetMinSize().y));
        fields.Add(&field, proportion, wxALIGN_CENTER_VERTICAL);
    }

    static void layout_filters(wxPanel& panel, wxSizer* fields)
    {
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        row->Add(fields, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, panel.FromDIP(16));
        panel.SetSizer(row);
    }

    class RelationshipRows : public Slic3r::GUI::SettingsScrolledWindow
    {
    public:
        enum class Group { None, Open, Closed };
        struct Row {
            wxString name;
            wxString type;
            int depth = 0;
            Group group = Group::None;
        };

        RelationshipRows(wxWindow* parent, wxWindow* track, const wxColour& background)
            : SettingsScrolledWindow(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                     wxVSCROLL | wxBORDER_NONE | wxWANTS_CHARS)
            , m_track(track)
            , m_background(background)
        {
            SetBackgroundColour(background);
            SetBackgroundStyle(wxBG_STYLE_PAINT);
            SetScrollRate(0, 1);
            AttachScrollbar(track, 1, true);
            ShowScrollbars(wxSHOW_SB_NEVER, wxSHOW_SB_NEVER);
            rescale();

            const auto wheel = [this](wxMouseEvent& event) {
                if (!HandlePixelScrollWheel(event))
                    event.Skip();
            };
            Bind(wxEVT_MOUSEWHEEL, wheel);
            track->Bind(wxEVT_MOUSEWHEEL, wheel);
            Bind(wxEVT_DPI_CHANGED, [this](wxDPIChangedEvent& event) {
                event.Skip();
                rescale();
            });
            Bind(wxEVT_SIZE, [this](wxSizeEvent& event) {
                RefreshScrollbar();
                event.Skip();
            });
            Bind(wxEVT_PAINT, [this](wxPaintEvent&) { paint(); });
            Bind(wxEVT_MOTION, [this](wxMouseEvent& event) {
                updateHover(event.GetPosition());
                event.Skip();
            });
            Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent& event) {
                updateHover(wxPoint(-1, -1));
                event.Skip();
            });
            Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& event) {
                SetFocus();
                const int index = rowAt(event.GetPosition());
                if (index < 0)
                    return;
                if (on_disclosure && m_rows[index].group != Group::None &&
                    event.GetX() < nameOffset(m_rows[index])) {
                    on_disclosure(index);
                } else {
                    activate(index);
                }
            });
            Bind(wxEVT_LEFT_DCLICK, [this](wxMouseEvent& event) {
                const int index = rowAt(event.GetPosition());
                if (on_disclosure && index >= 0 && m_rows[index].group != Group::None &&
                    event.GetX() >= nameOffset(m_rows[index]))
                    on_disclosure(index);
            });
            Bind(wxEVT_CHAR, &RelationshipRows::onKey, this);
        }

        void setRows(std::vector<Row> rows, bool reset_scroll = true)
        {
            m_rows = std::move(rows);
            m_selection = -1;
            m_hover = -1;
            m_search.clear();
            UnsetToolTip();
            Layout();
            SetVirtualSize(0, int(m_rows.size()) * rowHeight());
            if (reset_scroll)
                Scroll(-1, 0);
            RefreshScrollbar();
            Refresh(false);
        }

        int selectedIndex() const { return m_selection; }

        void selectRow(int index, bool reveal = true)
        {
            m_selection = index;
            const int top = index * rowHeight();
            const int bottom = top + rowHeight();
            const int scroll = GetViewStart().y;
            const int height = GetClientSize().y;
            if (reveal && index >= 0 && height > 0) {
                if (top < scroll)
                    Scroll(-1, top);
                else if (bottom > scroll + height)
                    Scroll(-1, bottom - height);
            }
            Refresh(false);
        }

        static int nameColumnWidth(int width) { return width * 3 / 5; }

        static wxColour secondaryText()
        {
            return wxColour(Slic3r::GUI::wxGetApp().dark_mode() ? "#B2BAC6" : "#687386");
        }

        static void drawLabel(wxDC& dc, const wxString& label, const wxRect& cell)
        {
            if (cell.width <= 0)
                return;
            const wxString text = wxControl::Ellipsize(label, dc, wxELLIPSIZE_MIDDLE, cell.width);
            dc.DrawText(text, cell.x, cell.y + (cell.height - dc.GetTextExtent(text).y) / 2);
        }

        std::function<void(int)> on_selection;
        std::function<void(int)> on_disclosure;

    protected:
        void ScrollWindow(int dx, int dy, const wxRect* rect) override
        {
            if (dy != 0) {
                m_hover = -1;
                UnsetToolTip();
            }
            SettingsScrolledWindow::ScrollWindow(dx, dy, rect);
        }

    private:
        int rowHeight() const { return FromDIP(38); }

        int rowAt(const wxPoint& point) const
        {
            if (!GetClientRect().Contains(point))
                return -1;
            const int index = (point.y + GetViewStart().y) / rowHeight();
            return index < int(m_rows.size()) ? index : -1;
        }

        int nameOffset(const Row& row) const
        {
            return FromDIP((Slic3r::GUI::preset_parameter_surface(this) ? 8 : 12) +
                           12 * row.depth + (row.group == Group::None ? 0 : 12));
        }

        int nameWidth(const Row& row, int width) const
        {
            const int end = row.type.empty() ? width : nameColumnWidth(width);
            return end - nameOffset(row) - FromDIP(12);
        }

        wxFont rowFont(const Row& row) const
        {
            return row.group == Group::None ? GetFont() : ::Label::Body_12;
        }

        void rescale()
        {
            wxFont font = ::Label::Body_14;
            if (!Slic3r::GUI::wxGetApp().dark_mode())
                font.SetWeight(wxFONTWEIGHT_MEDIUM);
            SetFont(font);
            m_track->SetMinSize(wxSize(FromDIP(8), -1));
            m_track->SetBackgroundColour(m_background);
            SetVirtualSize(0, int(m_rows.size()) * rowHeight());
            RefreshScrollbar();
            Refresh(false);
        }

        void updateHover(const wxPoint& point)
        {
            const int index = rowAt(point);
            if (index == m_hover)
                return;
            m_hover = index;
            UnsetToolTip();
            if (index >= 0) {
                const auto& row = m_rows[index];
                wxClientDC dc(this);
                dc.SetFont(rowFont(row));
                if (dc.GetTextExtent(row.name).x > nameWidth(row, GetClientSize().x))
                    SetToolTip(row.name);
            }
            Refresh(false);
        }

        void activate(int index)
        {
            if (index < 0 || index >= int(m_rows.size()) || index == m_selection)
                return;
            selectRow(index);
            if (on_selection)
                on_selection(index);
        }

        void onKey(wxKeyEvent& event)
        {
            const int count = int(m_rows.size());
            if (count == 0) {
                event.Skip();
                return;
            }
            const int page = std::max(1, GetClientSize().y / rowHeight());
            int index = m_selection;
            switch (event.GetKeyCode()) {
            case WXK_UP:       index = m_selection < 0 ? count - 1 : m_selection - 1; break;
            case WXK_DOWN:     index = m_selection + 1; break;
            case WXK_PAGEUP:   index = m_selection - page; break;
            case WXK_PAGEDOWN: index = m_selection + page; break;
            case WXK_HOME:     index = 0; break;
            case WXK_END:      index = count - 1; break;
            default:
                if (!search(event))
                    event.Skip();
                return;
            }
            m_search.clear();
            activate(std::clamp(index, 0, count - 1));
        }

        bool search(wxKeyEvent& event)
        {
            const auto character = event.GetUnicodeKey();
            if (event.ControlDown() || event.AltDown() || character <= WXK_SPACE)
                return false;
            const auto now = std::chrono::steady_clock::now();
            if (now - m_last_search > std::chrono::seconds(1))
                m_search.clear();
            const int start = m_search.empty() ? m_selection + 1 : std::max(0, m_selection);
            m_last_search = now;
            m_search += wxUniChar(character);
            const wxString prefix = m_search.Lower();
            const int count = int(m_rows.size());
            for (int offset = 0; offset < count; ++offset) {
                const int index = (start + offset) % count;
                if (m_rows[index].name.Lower().StartsWith(prefix)) {
                    activate(index);
                    break;
                }
            }
            return true;
        }

        void drawDisclosure(wxDC& dc, const Row& row, const wxRect& bounds)
        {
            const int x = nameOffset(row) - FromDIP(8);
            const int y = bounds.y + bounds.height / 2;
            const int radius = FromDIP(3);
            wxPoint points[] = {{x - radius, y - radius / 2}, {x, y + radius / 2}, {x + radius, y - radius / 2}};
            if (row.group == Group::Closed) {
                for (auto& point : points)
                    point = wxPoint(x + (point.y - y), y + (point.x - x));
            }
            dc.SetPen(wxPen(dc.GetTextForeground()));
            dc.DrawLines(3, points);
        }

        void paint()
        {
            wxAutoBufferedPaintDC dc(this);
            paint_background(dc, *this, m_background);
            dc.SetBackgroundMode(wxTRANSPARENT);
            const auto size = GetClientSize();
            const int height = rowHeight(), scroll = GetViewStart().y;
            const int first = scroll / height;
            const int last = std::min(int(m_rows.size()), (scroll + size.y + height - 1) / height);
            const bool dark = Slic3r::GUI::wxGetApp().dark_mode();
            const wxColour selected_text("#1FCA63");
            for (int i = first; i < last; ++i) {
                const auto& row = m_rows[i];
                const int y = i * height - scroll;
                const bool selected = i == m_selection;
                if (selected || i == m_hover) {
                    const wxColour colour = dark ? wxColour(selected ? "#203B32" : "#2D3238") :
                        selected ? wxColour(31, 202, 99, 36) : wxColour(0, 0, 0, 15);
                    wxRect highlight(0, y, size.x, height);
                    highlight.Deflate(FromDIP(8), FromDIP(2));
                    if (!highlight.IsEmpty())
                        PopupListStyle::PaintRow(dc, *this, highlight, colour);
                }

                dc.SetFont(rowFont(row));
                dc.SetTextForeground(selected ? selected_text : row.group == Group::None ? DialogStyle::Text() : secondaryText());
                if (row.group != Group::None)
                    drawDisclosure(dc, row, wxRect(0, y, size.x, height));
                drawLabel(dc, row.name, wxRect(nameOffset(row), y, nameWidth(row, size.x), height));
                if (!row.type.empty()) {
                    const int split = nameColumnWidth(size.x);
                    dc.SetTextForeground(selected ? selected_text : secondaryText());
                    drawLabel(dc, row.type, wxRect(split + FromDIP(8), y, size.x - split - FromDIP(16), height));
                }
            }
        }

        wxWindow* m_track;
        wxColour m_background;
        std::vector<Row> m_rows;
        int m_selection = -1;
        int m_hover = -1;
        wxString m_search;
        std::chrono::steady_clock::time_point m_last_search;
    };

    class _TreeView final : public RelationshipRows
    {
    public:
        _TreeView(wxWindow* parent, wxWindow* track)
            : RelationshipRows(parent, track, DialogStyle::Sidebar())
        {
            on_selection = [this](int) { notifySelection(); };
            on_disclosure = [this](int index) { toggle(m_items[index]); };
            Bind(wxEVT_CHAR, &_TreeView::onTreeKey, this);
        }

        void DeleteAllItems()
        {
            m_store.DeleteAllItems();
            m_items.clear();
            m_expanded.clear();
            setRows({});
        }

        void DeleteItem(const wxDataViewItem& item)
        {
            m_expanded.erase(item.GetID());
            m_store.DeleteItem(item);
        }

        wxDataViewItem AppendContainer(const wxDataViewItem& parent, const wxString& text)
        {
            return m_store.AppendContainer(parent, text);
        }

        wxDataViewItem AppendItem(const wxDataViewItem& parent, const wxString& text)
        {
            return m_store.AppendItem(parent, text);
        }

        wxString GetItemText(const wxDataViewItem& item) const
        {
            return item.IsOk() ? m_store.GetItemText(item) : wxString();
        }

        void Expand(const wxDataViewItem& item) { m_expanded.insert(item.GetID()); }

        wxDataViewItem GetSelection() const
        {
            const int index = selectedIndex();
            return index < 0 ? wxDataViewItem() : m_items[index];
        }

        void Select(const wxDataViewItem& item, bool reveal = true)
        {
            const auto found = std::find(m_items.begin(), m_items.end(), item);
            selectRow(found == m_items.end() ? -1 : int(found - m_items.begin()), reveal);
        }

        void rebuild()
        {
            m_items.clear();
            std::vector<Row> rows;
            appendVisible(wxDataViewItem(), 0, rows);
            setRows(std::move(rows), false);
        }

        std::function<void()> on_changed;

    private:
        void appendVisible(const wxDataViewItem& parent, int depth, std::vector<Row>& rows)
        {
            wxDataViewItemArray children;
            m_store.GetChildren(parent, children);
            for (const auto& child : children) {
                const bool container = m_store.IsContainer(child);
                const bool open = container && m_expanded.count(child.GetID()) != 0;
                rows.push_back({m_store.GetItemText(child), wxEmptyString, depth,
                                container ? (open ? Group::Open : Group::Closed) : Group::None});
                m_items.push_back(child);
                if (open)
                    appendVisible(child, depth + 1, rows);
            }
        }

        void notifySelection()
        {
            if (on_changed)
                on_changed();
        }

        void toggle(wxDataViewItem item)
        {
            const auto old_selection = GetSelection();
            if (!m_expanded.erase(item.GetID()))
                Expand(item);
            rebuild();
            if (old_selection.IsOk()) {
                Select(old_selection, false);
                if (!GetSelection().IsOk())
                    Select(item, false);
            }
            if (GetSelection() != old_selection)
                notifySelection();
        }

        void onTreeKey(wxKeyEvent& event)
        {
            const auto item = GetSelection();
            if (!item.IsOk()) {
                event.Skip();
                return;
            }
            const bool container = m_store.IsContainer(item);
            const bool open = m_expanded.count(item.GetID()) != 0;
            switch (event.GetKeyCode()) {
            case WXK_LEFT:
                if (open)
                    toggle(item);
                else if (const auto parent = m_store.GetParent(item); parent.IsOk()) {
                    Select(parent);
                    notifySelection();
                }
                return;
            case WXK_RIGHT:
                if (container && !open)
                    toggle(item);
                else if (container && m_store.GetChildCount(item) > 0) {
                    Select(m_store.GetNthChild(item, 0));
                    notifySelection();
                }
                return;
            case WXK_RETURN:
            case WXK_SPACE:
                if (container) {
                    toggle(item);
                    return;
                }
                break;
            default:
                break;
            }
            event.Skip();
        }

        wxDataViewTreeStore m_store;
        std::vector<wxDataViewItem> m_items;
        std::set<void*> m_expanded;
    };

    static void layout_rows(wxPanel* panel, wxWindow* rows, wxWindow* track)
    {
        auto* layout = new wxBoxSizer(wxHORIZONTAL);
        layout->Add(rows, 1, wxEXPAND);
        layout->Add(track, 0, wxEXPAND | wxRIGHT, panel->FromDIP(4));
        panel->SetSizer(layout);
    }

    static _TreeView* make_tree(wxWindow* parent)
    {
        auto* panel = make_panel(parent, DialogStyle::Sidebar());
        panel->SetMinSize(wxSize(parent->FromDIP(251), -1));
        auto* track = new wxWindow(panel, wxID_ANY);
        auto* rows = new _TreeView(panel, track);
        layout_rows(panel, rows, track);
        return rows;
    }

    class _ListWidget : public wxPanel
    {
    public:
        _ListWidget(wxWindow* parent, const wxString& name_title) : wxPanel(parent)
        {
            SetBackgroundColour(DialogStyle::Surface());
            auto* header = make_panel(this);
            header->SetMinSize(wxSize(-1, FromDIP(32)));
            header->SetBackgroundStyle(wxBG_STYLE_PAINT);

            auto* body = make_panel(this);
            Slic3r::GUI::bind_settings_panel_background(*body);
            auto* track = new wxWindow(body, wxID_ANY);
            m_list = new RelationshipRows(body, track, DialogStyle::Surface());
            layout_rows(body, m_list, track);

            header->Bind(wxEVT_PAINT, [this, header, name_title](wxPaintEvent&) {
                wxAutoBufferedPaintDC dc(header);
                paint_background(dc, *header, DialogStyle::Surface());
                dc.SetFont(::Label::Body_14);
                dc.SetTextForeground(DialogStyle::Text());
                const int width = m_list->GetClientSize().x;
                const int height = header->GetClientSize().y;
                const int split = RelationshipRows::nameColumnWidth(width);
                const int inset = FromDIP(8), gap = FromDIP(16);
                RelationshipRows::drawLabel(dc, name_title, wxRect(inset, 0, split - gap, height));
                RelationshipRows::drawLabel(dc, _L("Preset Type"), wxRect(split + inset, 0, width - split - gap, height));
            });

            auto* layout = new wxBoxSizer(wxVERTICAL);
            layout->Add(header, 0, wxEXPAND);
            layout->Add(make_divider(this), 0, wxEXPAND);
            layout->Add(body, 1, wxEXPAND);
            SetSizer(layout);
        }

        void setPresets(const std::vector<std::pair<bool, std::string>>& presets = {})
        {
            std::vector<RelationshipRows::Row> rows;
            rows.reserve(presets.size());
            const wxString system_type = _L("System Preset"), user_type = _L("User Preset");
            for (const bool system : {true, false})
                for (const auto& preset : presets)
                    if (preset.first == system)
                        rows.push_back({Slic3r::GUI::from_u8(preset.second), system ? system_type : user_type});
            m_list->setRows(std::move(rows));
        }

    private:
        RelationshipRows* m_list;
    };

    static void layout_relationship_columns(wxPanel& body, _TreeView& tree, wxPanel& pane)
    {
        auto* columns = new wxBoxSizer(wxHORIZONTAL);
        columns->Add(tree.GetParent(), 0, wxEXPAND);
        columns->Add(make_divider(&body, true), 0, wxEXPAND);
        columns->Add(&pane, 1, wxEXPAND);
        body.SetSizer(columns);
    }

    static void layout_relationship_tabs(wxPanel& pane, _Tab& tab, wxSimplebook& book)
    {
        Slic3r::GUI::bind_settings_panel_background(book);
        auto* layout = new wxBoxSizer(wxVERTICAL);
        layout->AddSpacer(pane.FromDIP(12));
        layout->Add(&tab, 0, wxEXPAND | wxLEFT | wxRIGHT, pane.FromDIP(16));
        layout->AddSpacer(pane.FromDIP(8));
        layout->Add(&book, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, pane.FromDIP(16));
        pane.SetSizer(layout);
    }

    static void setFont(wxWindow* win, int size)
    {
        win->SetFont(::Label::Body_12);
    }


}

namespace Slic3r { namespace GUI {
    
    using SelectedChangedFunc = std::function<void(int)>; 
    using namespace ConfigRelateGUI;

class RelateBundle
{
public:
    struct Item
    {
        std::string name;
        bool        isSystem;
    };

    struct ModelCategory
    {
        std::string name;
        std::string              fullName;
        std::string        modelName;
        std::string        nozzleName;
        std::vector<Item> materialItems;
        std::vector<Item> techniqueItems;
        std::vector<std::string> childModels;
        std::vector<bool> childModelRoots;
    };

    struct MaterialPreset
    {
        bool                 isEnabled;
        std::string category;   // PLA BAS
        std::string       brand;
        std::string          name;
        bool              isSystem;
        std::vector<Item> relatedModels;
    };

    RelateBundle()
    {
        m_preset_bundle = wxGetApp().preset_bundle;
        m_filaments    = &m_preset_bundle->filaments;
        m_printers = &m_preset_bundle->printers;
        m_technologies  = &m_preset_bundle->prints;
        m_vendors       = &m_preset_bundle->vendors;
       
        reload();
    }

    bool isSameVendorPrinter(const std::string& printer1, const std::string& printer2) {
        if (printer1.empty() || printer2.empty())
            return false;
        Preset* preset1 = m_printers->find_preset(printer1);
        Preset* preset2 = m_printers->find_preset(printer2);
        if (preset1 == nullptr || preset2 == nullptr)
            return false;
        std::string vendor1 = getVendor(*preset1);
        std::string vendor2 = getVendor(*preset2);
        if (vendor1 != vendor2)
            return false;

        return true;
    }
    bool isSameVendorPrinter(const std::vector<std::string>& vtPrinter1, const std::vector<std::string>& vtPrinter2)
    {
        if (vtPrinter1.size() == 0 || vtPrinter2.size() == 0)
            return false;
        for (auto printer1 : vtPrinter1) {
            for (auto printer2 : vtPrinter2) {
                if (!isSameVendorPrinter(printer1, printer2))
                    return false;
            }
        }

        return true;
    }

    bool isSameVendorFilament(std::vector<std::string> printers, std::vector<std::string> filaments)
    {
        for (std::string printer : printers) {
            Preset* preset1 = m_printers->find_preset(printer);
            if (!preset1)
                continue;

            const std::string& vendor1 = getVendor(*preset1);
            for (std::string& filament : filaments) {
                Preset* preset2 = m_filaments->find_preset(filament);
                if (!preset2)
                    continue;

                const std::string& vendor2 = getVendor(*preset2);
                if (vendor1 != vendor2)
                    return false;
            }
        }
        return true;
    }

    bool isSameVendorProcess(std::vector<std::string> printers, std::vector<std::string> processes)
    {
        for (std::string printer : printers) {
            Preset* preset1 = m_printers->find_preset(printer);
            if (!preset1)
                continue;

            const std::string& vendor1 = getVendor(*preset1);
            for (std::string& process : processes) {
                Preset* preset2 = m_technologies->find_preset(process);
                if (!preset2)
                    continue;

                const std::string& vendor2 = getVendor(*preset2);
                if (vendor1 != vendor2)
                    return false;
            }
        }
        return true;
    }

    bool checkMaterialRelateValid(std::string targetPrinter)
    {
        auto& mcs = m_modelCategorys;
        for (auto pair : mcs) {
            const std::string&                 name = pair.first;
            const RelateBundle::ModelCategory& mc   = pair.second;

            if (std::find(mc.childModels.begin(), mc.childModels.end(), targetPrinter) != mc.childModels.end())
                continue;

            bool valid = false;
            for (auto& item : mc.materialItems) {
                if (!item.isSystem) {
                    valid = true;
                    break;
                }
            }
            if (!valid)
                continue;

            return true;
        }
        return false;
    }

    bool checkProcessRelateValid(std::string targetPrinter)
    {
        auto& mcs = m_modelCategorys;
        for (auto pair : mcs) {
            const std::string&                 name = pair.first;
            const RelateBundle::ModelCategory& mc   = pair.second;

            if (std::find(mc.childModels.begin(), mc.childModels.end(), targetPrinter) != mc.childModels.end())
                continue;

            bool valid = false;
            for (auto& item : mc.techniqueItems) {
                if (!item.isSystem) {
                    valid = true;
                    break;
                }
            }
            if (!valid)
                continue;

            return true;
        }
        return false;
    }

    const std::deque<Preset>& printerPresets()
    { 
        return m_printers->get_presets(); 
    }

    void mergeVector(std::vector<std::pair<bool, std::string>>& base, std::vector<std::pair<bool, std::string>>& add)
    { 
        for (auto& pair : add)
        {
            bool found = false;
            for (auto& bpair : base)
            {
                if (bpair.first == pair.first && bpair.second == pair.second)
                {
                    found = true;
                    break;
                }
            }
            if (!found)
                base.push_back(pair);
        }
    }

    void getPrinterFamily(const std::string& printer, std::vector<std::pair<bool, std::string>>& family)
    { 
        Preset* ppreset = m_printers->find_preset(printer);
        if (ppreset == NULL)
            return;

        for (auto& pair : m_modelCategorys) {
            std::string name = pair.first;
            ModelCategory& mc   = pair.second;
            if (printer != mc.fullName) 
            {
                bool found = false;
                for (auto m : mc.childModels) {
                    if (m == printer) {
                        found = true;
                        break;
                    }
                }
                if (!found)
                    continue;
            }

            for (int i = 0, count = mc.childModels.size(); i < count; ++i)
            {
                family.push_back(std::pair<bool, std::string>(mc.childModelRoots[i], mc.childModels[i]));
            }
            break;
        }

        std::string inherits = ppreset->inherits();
        if (inherits.empty() && ppreset->name != inherits)
            return;

        std::vector<std::pair<bool, std::string>> parentFamily;
        getPrinterFamily(inherits, parentFamily);
        mergeVector(family, parentFamily);
    }

    void getFilamentsRelatedPrinters(const std::string& filamentName, std::vector<std::pair<bool, std::string>>& printers)
    {
        printers.clear();
        Preset* preset = m_filaments->find_preset(filamentName);
        if (!preset)
            return;

        for (auto& pair : m_materials) {
            for (MaterialPreset& preset : pair.second) {
                std::string mName = preset.name;
                if (mName == filamentName) {
                    for (Item& item : preset.relatedModels) {
                        std::vector<std::pair<bool, std::string>> family;
                        getPrinterFamily(item.name, family);
                        mergeVector(printers, family);
                    }
                    break;
                }
            }
        }

        //std::string  inherit = preset->inherits();
        //if (!inherit.empty()) 
        //{
        //    std::vector<std::pair<bool, std::string>> parentRelatedPrinters;
        //    getFilamentsRelatedPrinters(inherit, parentRelatedPrinters);
        //    for (auto pair : parentRelatedPrinters) {
        //        printers.push_back(pair);
        //    }
        //}
    }

    void getPrinterRelatedFilaments1(const std::string& printerName, std::vector<std::pair<bool, std::string>>& relatedFliaments)
    {
        Preset* ppreset = m_printers->find_preset(printerName);
        if (!ppreset)
            return;

        std::string categroy;
        getCategory(m_filaments, ppreset, categroy);

        const auto& fpreset = m_filaments->get_presets();
        for (const Preset& preset : fpreset) 
        {
            if (preset.is_project_embedded)
                continue;

            auto compatibles = preset.compatibles();
            for (const std::string& name : compatibles) 
            {
                if (name == categroy)
                    relatedFliaments.push_back(std::pair<bool, std::string>(preset.is_system, preset.name));
            }
        }

        std::string inherit = ppreset->inherits();
        if (!inherit.empty() && ppreset->name != inherit) {
            std::vector<std::pair<bool, std::string>> parentRelatedFliaments;
            getPrinterRelatedFilaments1(inherit, parentRelatedFliaments);
            for (auto pair : parentRelatedFliaments) {
                relatedFliaments.push_back(pair);
            }
        }
    }
    

    void getPrinterRelatedFilaments(const std::string& printerName, std::vector<std::pair<bool, std::string>>& relatedFliaments)
    {
        relatedFliaments.clear();
        Preset* preset = m_printers->find_preset(printerName);
        if (!preset)
            return;

        //std::set<std::string> mNameCache;
        for (auto& pair : m_materials) {
            for (MaterialPreset& preset : pair.second) {
                std::string mName = preset.name;

                if (preset.relatedModels.empty()) {
                    bool contains = false;
                    for (auto& pair : relatedFliaments) {
                        if (pair.second == preset.name) {
                            contains = true;
                            break;
                        }
                    }
                    if (!contains)
                        relatedFliaments.push_back(std::pair(preset.isSystem, mName));
                } else {
                    for (Item& item : preset.relatedModels) {
                        if (item.name == printerName) {
                            relatedFliaments.push_back(std::pair(preset.isSystem, mName));
                        }
                    }
                }
            }
        }

        std::string  inherit = preset->inherits();
        if (!inherit.empty() && preset->name != inherit) 
        {
            //std::vector<std::pair<bool, std::string>> parentRelatedFliaments;
            getPrinterRelatedFilaments(inherit, relatedFliaments);
            //for (auto pair : parentRelatedFliaments) {
            //        relatedFliaments.push_back(pair);
            //}
        }
    }

    void getPrinterRelatedTechnologies(const std::string& printerName, std::vector<std::pair<bool, std::string>>& relatedTechnologies)
    {
        relatedTechnologies.clear();
        Preset* preset = m_printers->find_preset(printerName);
        if (!preset)
            return;

        const std::deque<Preset>& tpresets = m_technologies->get_presets();

        for (auto& preset : tpresets) {
            if (preset.is_project_embedded || preset.is_default)
                continue;

            auto compatibles = preset.compatibles();
            if (compatibles.empty())
            {
                bool contains = false;
                for (auto& pair : relatedTechnologies)
                {
                    if (pair.second == preset.name)
                    {
                        contains = true;
                        break;
                    }
                }
                if (!contains)
                    relatedTechnologies.push_back(std::pair(preset.is_system, preset.name));
            }
            else 
            {
                for (const std::string& name : preset.compatibles())
                {
                    if (name == printerName)
                    {
                        relatedTechnologies.push_back(std::pair(preset.is_system, preset.name));
                    }
                }
            }
        }
        std::string inherit = preset->inherits();
        if (!inherit.empty() && preset->name != inherit) {
            //std::vector<std::pair<bool, std::string>> parentRelatedTechnologies;
            getPrinterRelatedTechnologies(inherit, relatedTechnologies);
            //for (auto pair : parentRelatedTechnologies)
            //    relatedTechnologies.push_back(pair);
        }
    }

    MaterialPreset findMaterialPreset(const std::string& name)
    {
        for (auto pair : m_materials)
        {
            for (const MaterialPreset& preset : pair.second)
            {
                if (preset.name == name)
                    return preset;
            }

        }
        return MaterialPreset();
    }

    std::string findInherits(const std::string& name, Preset::Type type)
    {
        Preset* p = NULL;
        if (type == Preset::TYPE_PRINT) {
            p = m_technologies->find_preset(name);
        } else if (type == Preset::TYPE_FILAMENT) {
            p = m_filaments->find_preset(name);
        } else if (type == Preset::TYPE_PRINTER) {
            p = m_printers->find_preset(name);
        }

        if (!p)
            return "Custom";

        if (p->vendor)
            return p->vendor->name;

        const ConfigOptionVectorBase* vec = static_cast<const ConfigOptionVectorBase*>(p->config.option("filament_vendor"));
        if (!vec) {
            auto inherits = p->inherits();
            if (!inherits.empty() && p->name != inherits)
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
        } else
            return vec->serialize();
    }


    std::string getVendor(const Preset& preset)
    {        
        //auto              type = preset.type;
        //PresetCollection* col = NULL;
        //if (type == Preset::TYPE_PRINT) {
        //    col = m_technologies;
        //} else if (type == Preset::TYPE_FILAMENT) {
        //    col = m_filaments;
        //} else if (type == Preset::TYPE_PRINTER) {
        //    col = m_printers;
        //}
        //if (!col)
        //    return "Custom";

        //const PresetWithVendorProfile vendorProfile = col->get_preset_with_vendor_profile(preset);

        //if (vendorProfile.vendor)
        //    return vendorProfile.vendor->name;
        //else 
        //    return "Custom";

         if (preset.vendor)
             return preset.vendor->name;

         const ConfigOptionVectorBase* vec = static_cast<const ConfigOptionVectorBase*>(preset.config.option("filament_vendor"));
         if (!vec) {
             auto inherits = preset.inherits();
             if (!inherits.empty() && preset.name != inherits)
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
         } else
             return vec->serialize();
    }

    std::string getPrinterModel(Preset preset)
    {
        const ConfigOption* opt = preset.config.option("printer_model");
        if (opt == nullptr)
            return preset.get_current_printer_type(m_preset_bundle);

        if (const auto* str_opt = dynamic_cast<const ConfigOptionString*>(opt)) {
            if (!str_opt->value.empty())
                return str_opt->value;
            return preset.get_current_printer_type(m_preset_bundle);
        }

        if (opt->is_vector()) {
            if (const auto* vec = dynamic_cast<const ConfigOptionVectorBase*>(opt)) {
                auto models = vec->vserialize();
                if (!models.empty() && !models[0].empty())
                    return models[0];
            }
            return preset.get_current_printer_type(m_preset_bundle);
        }

        std::string value = opt->serialize();
        return value.empty() ? preset.get_current_printer_type(m_preset_bundle) : value;
    }

    std::vector<std::string> getDimensions(const Preset& preset)
    {
        const ConfigOptionVectorBase* vec     = static_cast<const ConfigOptionVectorBase*>(preset.config.option("nozzle_diameter"));
        if (vec == NULL)
            return std::vector<std::string>();

        auto                          vendors = vec->vserialize();
        return vendors;
    }

    void getCategory(PresetCollection* collection, Preset* preset, std::string& category)
    {
        if (!preset)
            return;

        int index = preset->name.find("@");
        if (index != -1) 
        {
            category = preset->name.substr(0, index);
            return;
        }

        std::string inherits = preset->inherits();
        if (inherits.empty() && preset->name != inherits)
        {
            category = preset->name;
            return;
        }

        Preset*     parentPreset = collection->find_preset(inherits);
        if (!parentPreset)
            return;

        getCategory(collection, parentPreset, category);
    }

    void reload()
    {
        m_printerBrands.clear();
        m_filamentBrands.clear();
        m_models.clear();
        m_dims.clear();
        m_categorys.clear();
        m_materials.clear();

        const std::deque<Preset>& ppresets  = m_printers->get_presets();
        const std::deque<Preset>& fpresets = m_filaments->get_presets();
        const auto& fpresets1 = m_filaments->get_filament_presets();
        std::vector<Preset>       fpresets2;
        int                       num = m_filaments->get_user_presets(m_preset_bundle, fpresets2);


        for (size_t i = fpresets.front().is_visible ? 0 : m_filaments->num_default_presets(); i < fpresets.size(); ++i) {
            const Preset& preset = fpresets[i];
            Preset        _preset = preset;

            if (!preset.is_visible || preset.is_project_embedded)
                continue;

            bool        isSystem    = preset.is_system;
            int         type        = preset.type;
            std::string mDetailName = preset.name;
            std::string category;
            _preset.get_filament_type(category);
            std::string alias = preset.alias;
            if (alias.empty())
                alias = category;

            MaterialPreset mpreset;
            mpreset.category = category;
            mpreset.name     = mDetailName;
            mpreset.isSystem = preset.is_system;
            mpreset.brand    = getVendor(preset);
            mpreset.isEnabled = preset.is_visible && !preset.is_project_embedded;
            //mpreset.isEnabled = preset.is_visible;

            m_categorys.insert(category);
            if (mpreset.isEnabled)
                m_validCategorys.insert(category);
            m_filamentBrands.insert(mpreset.brand);

            auto compatibles = preset.compatibles(); 
            for (auto& printer : preset.compatibles()) {
                Item item;
                item.isSystem = preset.is_system;
                item.name     = printer;
                /*              for (auto item : mpreset.relatedModels)
                              {
                                  if (item.name == printer)
                                      break;
                              }*/

                mpreset.relatedModels.push_back(item);
            }

            //for (auto& printer : compatibles) {
            //    for (auto& pair : m_modelCategorys)  {
            //        auto& mc = pair.second;
            //        if (mc.fullName == printer)
            //        {
            //            for (int i = 0, count = mc.childModels.size(); i < count; ++i) 
            //            {
            //                Item item;
            //                item.isSystem = mc.childModelRoots[i];
            //                item.name     = mc.childModels[i];
            //                mpreset.relatedModels.push_back(item);
            //            }
            //        }
            //    }
            //}

            std::string key = alias;
            getCategory(m_filaments, &_preset, key);

            m_materials[key].push_back(mpreset);
        }

        // printer preset
        for (size_t i = 0; i < ppresets.size(); ++i) {
            const Preset& preset  = ppresets[i];
            Preset        _preset = preset;

            if (!preset.is_visible || !preset.m_is_user_printer_hidden)
                continue;

            if (preset.is_project_embedded)
                continue;

            std::string              inherits = preset.inherits();
            std::string              brand    = getVendor(preset);
            std::string              model    = getPrinterModel(preset);
            std::vector<std::string> dims     = getDimensions(preset);

            m_printerBrands.insert(brand);
            if (!model.empty())
                m_models.insert(model);
            for (auto d : dims)
                m_dims.insert(d);

            for (auto d : dims) {
                std::string name = model + "-" + d;
                if (m_modelCategorys.find(name) == m_modelCategorys.end()) {
                    ModelCategory mc;
                    mc.fullName            = preset.name;
                    mc.name                = name;
                    mc.modelName           = model;
                    mc.nozzleName          = d;
                    m_modelCategorys[name] = mc;
                }

                m_modelCategorys[name].childModels.push_back(preset.name);
                m_modelCategorys[name].childModelRoots.push_back(preset.is_system);

                auto checkRepeat = [=](const std::string& name, const std::vector<Item>& items) {
                    bool repeat = false;
                    for (Item item : items) {
                        if (item.name == name) {
                            repeat = true;
                            break;
                        }
                    }
                    return repeat;
                };

                std::vector<std::pair<bool, std::string>> filaments;
                getPrinterRelatedFilaments(preset.name, filaments);
                // getPrinterRelatedFilaments1(preset.name, filaments);
                for (auto pair : filaments) {
                    if (checkRepeat(pair.second, m_modelCategorys[name].materialItems))
                        continue;

                    Item item;
                    item.isSystem = pair.first;
                    item.name     = pair.second;
                    m_modelCategorys[name].materialItems.push_back(item);
                }

                std::vector<std::pair<bool, std::string>> technologies;
                getPrinterRelatedTechnologies(preset.name, technologies);
                int   aa = 0;
                auto& mc = m_modelCategorys[name];
                for (auto pair : technologies) {
                    if (checkRepeat(pair.second, m_modelCategorys[name].techniqueItems))
                        continue;

                    Item item;
                    item.isSystem = pair.first;
                    item.name     = pair.second;
                    m_modelCategorys[name].techniqueItems.push_back(item);
                }
            }
            // m_models
        }

        //m_models
    }

    void relateModel(const std::string& filamentName, const std::vector<std::string>& newModelNames)
    {
        auto presets = m_filaments->get_presets();
        int  index   = -1;
        for (int i = 0, count = presets.size(); i < count; ++i) {
            auto preset = presets[i];
            if (preset.name == filamentName) {
                index = i;
                break;
            }
        }
        if (index == -1) {
            // not found
            return;
        }

        auto&                         pp     = m_filaments->preset(index);
        const ConfigOptionVectorBase* vec    = static_cast<const ConfigOptionVectorBase*>(pp.config.option("compatible_printers"));
        auto                          result = vec->vserialize();

        std::string value_str;
        for (const std::string& str : result) {
            value_str += "\"";
            value_str += str;
            value_str += "\";";
        }
        for (const std::string& str : newModelNames) {
            std::string parentName = _getParentPrinterName(str);
            value_str += "\"";
            value_str += str;
            value_str += "\";";
        }
        if (!value_str.empty())
            value_str = value_str.substr(0, value_str.size() - 1);

        ConfigSubstitutionContext context(ForwardCompatibilitySubstitutionRule::EnableSystemSilent);
        pp.config.set_deserialize("compatible_printers", value_str, context);
        pp.set_dirty();

        std::string newName = pp.name;
        pp.sync_info        = "update";
        pp.save_info();
        if (wxGetApp().is_user_login())
            pp.user_id = wxGetApp().getAgent()->get_user_id();
        m_filaments->save_current_preset(newName, false, false, &pp);

        m_preset_bundle->update_compatible(PresetSelectCompatibleType::Never);

        reload();
    }

    void copyFilamanetAndRelateModels(const std::string& filamentName, const std::vector<std::string>& newModelNames) 
    {
        auto&            presets = m_filaments->get_presets();
        std::vector<int> nameSet;
        int              nameSize    = filamentName.size();
        int              targetIndex = -1;
        int              index       = 0;
        for (const Preset& p : presets) {
            std::string name = p.name;
            if (name == filamentName) {
                if (nameSet.size() < 1)
                    nameSet.resize(1);

                nameSet[0]  = 1;
                targetIndex = index;

            } else if (name.find(filamentName) == 0 && name[nameSize] == '(') {
                int end = name.find(')', nameSize);
                if (end != std::string::npos) {
                    std::string numberStr = name.substr(nameSize + 1, name.size() - nameSize - 2);
                    try {
                        int number = std::stoi(numberStr);
                        if (nameSet.size() < number + 1)
                            nameSet.resize(number + 1);
                        nameSet[number] = 1;
                    } catch (...) {}
                }
            }
            index++;
        }

        if (targetIndex == -1)
            return;

        int id = -1;
        for (int i = 0; i < nameSet.size(); ++i) {
            if (nameSet[i] == 0) {
                id = i;
                break;
            }
        }
        if (id == -1)
            id = nameSet.size();

        Preset*                       pp     = m_filaments->find_preset(filamentName);
        if (!pp)
            return;

        std::string newName = pp->name + "(" + std::to_string(id) + ")";

        auto new_preset_obj = *pp;
        auto new_preset     = &new_preset_obj;

        const ConfigOptionVectorBase* vec    = static_cast<const ConfigOptionVectorBase*>(pp->config.option("compatible_printers"));
        auto                          result = vec->vserialize();

        std::string value_str;
        for (const std::string& str : newModelNames) {
            std::string parentName = _getParentPrinterName(str);
            value_str += "\"";
            value_str += str;
            value_str += "\";";
        }
        if (!value_str.empty())
            value_str = value_str.substr(0, value_str.size() - 1);

        ConfigSubstitutionContext context(ForwardCompatibilitySubstitutionRule::EnableSystemSilent);
        new_preset->config.set_deserialize("compatible_printers", value_str, context);
        new_preset->set_dirty();
        new_preset->sync_info = "create";
        if (wxGetApp().is_user_login())
            new_preset->user_id = wxGetApp().getAgent()->get_user_id();
        m_filaments->save_current_preset(newName, false, false, new_preset);

        m_preset_bundle->update_compatible(PresetSelectCompatibleType::Never);

        reload();
    }

    std::string _getParentPrinterName(const std::string& printerName) { 
        std::string name = printerName;

        while (1) {
            Preset* preset = m_printers->find_preset(name);
            if (!preset)
                return name;

            std::string inherit = preset->inherits();
            if (inherit.empty() && preset->name != inherit)
                return name;

            name = inherit;
        }
    }

    void _copyFilamentPreset(PresetCollection* collection, const std::string& filamentName, std::string& newName, const std::string& newPrinter) {
            auto&            presets = collection->get_presets();
            std::vector<int> nameSet;
            int              nameSize    = filamentName.size();
            int              targetIndex = -1;
            int              index       = 0;
            for (const Preset& p : presets) {
                std::string name = p.name;
                if (name == filamentName) {
                    if (nameSet.size() < 1)
                        nameSet.resize(1);

                    nameSet[0]  = 1;
                    targetIndex = index;

                } else if (name.find(filamentName) == 0 && name[nameSize] == '(') {
                    int end = name.find(')', nameSize);
                    if (end != std::string::npos) {
                        std::string numberStr = name.substr(nameSize + 1, name.size() - nameSize - 2);
                        try {
                            int number = std::stoi(numberStr);
                            if (nameSet.size() < number + 1)
                                nameSet.resize(number + 1);
                            nameSet[number] = 1;
                        } catch (...) {}
                    }
                }
                index++;
            }

            if (targetIndex == -1)
                return;

            int id = -1;
            for (int i = 0; i < nameSet.size(); ++i) {
                if (nameSet[i] == 0) {
                    id = i;
                    break;
                }
            }
            if (id == -1)
                id = nameSet.size();

            newName       = filamentName + "(" + std::to_string(id) + ")";
            //Preset preset = presets[targetIndex];
            //collection->save_current_preset(newName, false, false, &preset);
            // m_filaments->save_current_preset(newName, false, false);
            //auto new_preset       = collection->find_preset(newName, false, true);
            auto        new_preset = presets[targetIndex];
            std::string                   value_str;
            value_str += "\"";
            value_str += newPrinter;
            value_str += "\"";
            ConfigSubstitutionContext context(ForwardCompatibilitySubstitutionRule::EnableSystemSilent);
            new_preset.config.set_deserialize("compatible_printers", value_str, context);
            new_preset.set_dirty();
            new_preset.sync_info = "create";
            collection->save_current_preset(newName, false, false, &new_preset);
        };


    void relateFilament(const std::string& modelName, const std::vector<std::string>& newFilamentNames)
    {
        std::string parentName = _getParentPrinterName(modelName);
        for (const std::string& str : newFilamentNames) {

            std::string newName;
            _copyFilamentPreset(m_filaments, str, newName, parentName);
            m_preset_bundle->update_compatible(PresetSelectCompatibleType::Always);
        }

        reload();
        wxGetApp().get_tab(Preset::TYPE_FILAMENT)->load_current_preset();
    }

    void relateTechnology(const std::string& modelName, const std::vector<std::string>& newTechnologyNames)
    {
        std::string parentName = _getParentPrinterName(modelName);
        for (const std::string& str : newTechnologyNames) {
            std::string newName;
            _copyFilamentPreset(m_technologies, str, newName, parentName);
            //m_preset_bundle->update_compatible(PresetSelectCompatibleType::Never);
            m_preset_bundle->update_compatible(PresetSelectCompatibleType::Always);
        }

        reload();
        wxGetApp().get_tab(Preset::TYPE_PRINT)->load_current_preset();
    }

    bool isSameCategory(const Preset& preset, const ModelCategory& mc) 
    { 
        std::string              model = getPrinterModel(preset);
        if (model != mc.modelName)
            return false;
        
        std::vector<std::string> dims  = getDimensions(preset);

        for (auto d : dims)
        {
            if (d == mc.nozzleName)
                return true;
        }

        return false;

    }

    std::vector<std::string> getFilamentPrinter(const std::string& filament)
    {
        Preset* preset = wxGetApp().preset_bundle->filaments.find_preset(filament, false);
        if (preset == nullptr)
            return std::vector<std::string>();

        const ConfigOptionVectorBase* vec    = static_cast<const ConfigOptionVectorBase*>(preset->config.option("compatible_printers"));
        return vec->vserialize();
    }

    PresetBundle* m_preset_bundle{NULL};
    PresetCollection* m_filaments{NULL};
    PresetCollection* m_technologies{NULL};
    PresetCollection* m_printers{NULL};
    VendorMap*        m_vendors;

    //std::vector<Brand>                                 m_brands;
    std::set<std::string>                              m_printerBrands;
    std::set<std::string>                              m_filamentBrands;
    std::set<std::string>                              m_models;
    std::set<std::string>                              m_dims;
    std::set<std::string>                              m_categorys;
    std::set<std::string>                              m_validCategorys;
    //std::map<std::string, ModelPreset>    m_models;     // key: model name
    std::map<std::string, std::vector<MaterialPreset>> m_materials; // key : category
    std::map<std::string, ModelCategory>                       m_modelCategorys;

};

class CheckDialog : public DPIDialog
{
public:
    CheckDialog(wxWindow* parent, const wxString& title)
        : DPIDialog(parent,
                    wxID_ANY,
                    title,
                    wxDefaultPosition,
                    parent ? parent->FromDIP(wxSize(600, 275)) : wxSize(600, 275),
                    /*wxCAPTION*/ wxDEFAULT_DIALOG_STYLE)
    {
    }

    bool isOk() { return m_ok; }

protected:
    virtual void onOk()
    { 
        m_ok = true;
        this->Close();
    }
    virtual void  onCancel()
    {
        m_ok = false;
        this->Close();
    }

    virtual void on_dpi_changed(const wxRect& suggested_rect) override {}

protected:
    bool m_ok{false};

};

class CopyRelateDialog : public StyledDialog
{
public:
    CopyRelateDialog(wxWindow* parent, const wxString& title, const std::string& targetPrinter, RelateBundle* bundle)
        : StyledDialog(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
        , m_targetPrinter(targetPrinter)
        , m_bundle(bundle)
    {
        auto* layout = new wxBoxSizer(wxVERTICAL);
        auto* body = make_panel(this);
        auto* form = new wxFlexGridSizer(2, FromDIP(8), FromDIP(16));
        form->AddGrowableCol(1);

        auto* printerLabel = new wxStaticText(body, wxID_ANY, L"打印机选择");
        printerLabel->SetFont(::Label::Body_14);
        printerLabel->SetForegroundColour(DialogStyle::Text());
        m_printerBox = new ComboBox(body, wxID_ANY, wxEmptyString, wxDefaultPosition,
                                   FromDIP(wxSize(350, 28)), 0, nullptr, wxCB_READONLY);
        m_printerBox->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent&) { loadSelections(); });
        form->Add(printerLabel, 0, wxALIGN_CENTER_VERTICAL);
        form->Add(m_printerBox, 0, wxEXPAND);

        auto* options = make_panel(body);
        m_checkWindow = new SettingsScrolledWindow(options, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                                    wxVSCROLL | wxBORDER_NONE | wxTAB_TRAVERSAL);
        m_checkWindow->SetBackgroundColour(DialogStyle::Surface());
        m_checkWindow->SetSizer(new wxBoxSizer(wxVERTICAL));
        m_checkTrack = new wxWindow(options, wxID_ANY);
        m_checkTrack->SetBackgroundColour(DialogStyle::Surface());
        m_checkWindow->AttachScrollbar(m_checkTrack, 1, true, SettingsScrolledWindow::ScrollBackground::Solid);
        layout_rows(options, m_checkWindow, m_checkTrack);
        form->AddSpacer(0);
        form->Add(options, 0, wxEXPAND);
        form->AddGrowableRow(1);

        auto* bodySizer = new wxBoxSizer(wxVERTICAL);
        bodySizer->Add(form, 1, wxEXPAND | wxALL, FromDIP(16));
        body->SetSizer(bodySizer);
        layout->Add(body, 1, wxEXPAND);

        auto* footer = make_panel(this, DialogStyle::Chrome());
        DialogStyle::StyleFooter(*footer);
        auto* actions = new wxBoxSizer(wxHORIZONTAL);
        actions->AddStretchSpacer();
        auto* cancel = new Button(footer, _L("Cancel"), wxEmptyString, 0, 0, wxID_CANCEL);
        auto* confirm = new Button(footer, _L("Confirm"), wxEmptyString, 0, 0, wxID_OK);
        DialogStyle::StyleAction(*cancel);
        DialogStyle::StyleAction(*confirm, true);
        actions->Add(cancel, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
        actions->Add(confirm, 0, wxALIGN_CENTER_VERTICAL);
        DialogStyle::SetFooterActions(*footer, actions, 12);
        layout->Add(footer, 0, wxEXPAND);

        m_actions = {cancel, confirm};
        SetDialogContentSizer(layout, true, HeaderSize::Compact);
        SetAffirmativeId(wxID_OK);
        SetEscapeId(wxID_CANCEL);
        SetDefaultItem(confirm);
        confirm->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_OK); });
        cancel->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
        Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent& event) {
            if (IsModal())
                EndModal(wxID_CANCEL);
            else
                event.Skip();
        });
        wxGetApp().UpdateDlgDarkUI(this);
    }

    bool isOk() const { return GetReturnCode() == wxID_OK; }

    std::vector<std::string> selected() const
    {
        std::vector<std::string> selections;
        for (size_t i = 0; i < m_checkList.size(); ++i)
            if (m_checkList[i]->GetValue())
                selections.push_back(m_checkNames[i]);
        return selections;
    }

protected:
    void loadModels()
    {
        for (const auto& [name, category] : m_bundle->m_modelCategorys) {
            if (std::find(category.childModels.begin(), category.childModels.end(), m_targetPrinter) != category.childModels.end())
                continue;

            const auto& related = getRelated(category);
            if (std::any_of(related.begin(), related.end(), [](const RelateBundle::Item& item) { return !item.isSystem; }))
                m_printerBox->Append(from_u8(name));
        }
        if (m_printerBox->GetCount() > 0)
            m_printerBox->SetSelection(0);
    }

    void setSelections(std::vector<std::string> names)
    {
        m_checkWindow->Scroll(0, 0);
        auto* options = m_checkWindow->GetSizer();
        options->Clear(true);
        m_checkList.clear();
        m_checkNames = std::move(names);
        m_checkList.reserve(m_checkNames.size());

        for (const auto& name : m_checkNames) {
            const wxString label = from_u8(name);
            auto* checkbox = new ::CheckBox(m_checkWindow);
            checkbox->SetFont(::Label::Body_13);
            checkbox->SetLabel(label);
            checkbox->SetParameterSwitch();
            checkbox->SetToolTip(label);
            checkbox->Bind(wxEVT_SIZE, [checkbox, label](wxSizeEvent& event) {
                wxClientDC dc(checkbox);
                dc.SetFont(checkbox->GetFont());
                const int width = std::max(0, event.GetSize().x - checkbox->FromDIP(22));
                checkbox->SetLabel(wxControl::Ellipsize(label, dc, wxELLIPSIZE_MIDDLE, width));
                event.Skip();
            });
            options->Add(checkbox, 0, wxEXPAND);
            m_checkList.push_back(checkbox);
        }
        on_dpi_changed(wxRect());
    }

    void on_dpi_changed(const wxRect&) override
    {
        if (!m_checkWindow)
            return;

        m_printerBox->Rescale();
        m_printerBox->SetMinSize(FromDIP(wxSize(350, 28)));
        m_checkTrack->SetMinSize(wxSize(FromDIP(8), -1));
        m_checkWindow->SetScrollRate(0, FromDIP(8));
        const int rowHeight = FromDIP(28);
        for (auto* checkbox : m_checkList)
            checkbox->SetMinSize(wxSize(1, rowHeight));
        for (auto* button : m_actions) {
            button->SetPaddingSize(FromDIP(wxSize(10, 0)));
            button->SetMinSize(FromDIP(DialogStyle::action_size_dip()));
        }
        const int count = static_cast<int>(m_checkList.size());
        m_checkWindow->SetMinSize(wxSize(-1, std::clamp(count, 1, 6) * rowHeight));
        m_checkWindow->SetVirtualSize(0, count * rowHeight);
        GetSizer()->SetSizeHints(this);
        m_checkWindow->Layout();
        m_checkWindow->RefreshScrollbar();
        RefreshDialogChrome();
    }

    virtual const std::vector<RelateBundle::Item>& getRelated(const RelateBundle::ModelCategory& category) const = 0;
    virtual void loadSelections() = 0;

    std::string m_targetPrinter;
    RelateBundle* m_bundle;
    ComboBox* m_printerBox = nullptr;

private:
    SettingsScrolledWindow* m_checkWindow = nullptr;
    wxWindow* m_checkTrack = nullptr;
    std::vector<Button*> m_actions;
    std::vector<::CheckBox*> m_checkList;
    std::vector<std::string> m_checkNames;
};

class CopyRelateFilamentDialog : public CopyRelateDialog
{
public:
    CopyRelateFilamentDialog(wxWindow* parent, const wxString& title, const std::string& targetPrinter, RelateBundle* bundle)
        : CopyRelateDialog(parent, title, targetPrinter, bundle)
    {
        loadModels();
        loadSelections();
        CenterOnParent();
    }

    std::string getSelectedPrinter() { return into_u8(m_printerBox->GetStringSelection()); }

private:
    const std::vector<RelateBundle::Item>& getRelated(const RelateBundle::ModelCategory& category) const override
    {
        return category.materialItems;
    }

    void loadSelections() override
    {
        std::vector<std::string> names;
        const std::string modelName = into_u8(m_printerBox->GetTextLabel());
        const auto& models = m_bundle->m_modelCategorys;
        const auto source = models.find(modelName);
        if (source != models.end()) {
            std::set<std::string> existing;
            for (const auto& entry : models) {
                const auto& category = entry.second;
                if (std::find(category.childModels.begin(), category.childModels.end(), m_targetPrinter) != category.childModels.end()) {
                    for (const auto& item : category.materialItems)
                        existing.insert(item.name);
                    break;
                }
            }
            for (const auto& item : source->second.materialItems)
                if (!item.isSystem && existing.find(item.name) == existing.end())
                    names.push_back(item.name);
        }
        setSelections(std::move(names));
    }
};

class CopyRelateTechnologyDialog : public CopyRelateDialog
{
public:
    CopyRelateTechnologyDialog(wxWindow* parent, const wxString& title, const std::string& targetPrinter, RelateBundle* bundle)
        : CopyRelateDialog(parent, title, targetPrinter, bundle)
    {
        loadModels();
        loadSelections();
        CenterOnParent();
    }

private:
    const std::vector<RelateBundle::Item>& getRelated(const RelateBundle::ModelCategory& category) const override
    {
        return category.techniqueItems;
    }

    void loadSelections() override
    {
        std::vector<std::string> names;
        const std::string modelName = into_u8(m_printerBox->GetTextLabel());
        if (!modelName.empty()) {
            for (const auto& entry : m_bundle->m_modelCategorys) {
                const auto& category = entry.second;
                if (category.name != modelName)
                    continue;
                for (const auto& item : category.techniqueItems)
                    if (!item.isSystem)
                        names.push_back(item.name);
                break;
            }
        }
        setSelections(std::move(names));
    }
};

class RelatePrinterDialog : public CheckDialog
{
public:
    RelatePrinterDialog(wxWindow* parent, const wxString& title, std::string target, Slic3r::GUI::RelateBundle* bundle)
        : CheckDialog(parent, title)
    {
        SetFont(::Label::Body_12);
        //SetFont(wxGetApp().normal_font());
        SetBackgroundColour(*wxWHITE);

        m_bundle        = bundle;
        m_target = target;
       
        initUI();
    }

    const std::vector<std::string> selected()
    {
        auto& mcs = m_bundle->m_modelCategorys;
        std::vector<std::string> selections;
        for (int i = 0, count = m_checkList.size(); i < count; ++i) {
            if (!m_checkList[i]->IsChecked())
                continue;

            for (auto& pair : mcs)
            {
                if (pair.first != m_checkNames[i])
                    continue;
                        
                auto& mc = pair.second;
                //for (const std::string& model : mc.childModels) 
                //{
                //    selections.push_back(model);
                //}
                selections.push_back(mc.fullName);
                break;
            }
        }
        return selections;
    }

private:
    void initUI()
    {
        wxBoxSizer* winSizer = new wxBoxSizer(wxVERTICAL);
        {
            wxBoxSizer* mainSizer = new wxBoxSizer(wxHORIZONTAL);

            // 打印机选择
            wxStaticText* printerLabel = new wxStaticText(this, wxID_ANY, _L("Select Printer"), wxDefaultPosition, scaleSize(this, wxSize(80, 28)), wxALIGN_CENTER);
            setFont(printerLabel, 12);
            printerLabel->SetMinSize(scaleSize(this, wxSize(80, 28)));

            mainSizer->Add(printerLabel, 0, wxALIGN_CENTER_HORIZONTAL | wxTOP, FromDIP(5));

            {
                wxBoxSizer* rightSizer = new wxBoxSizer(wxVERTICAL);

                {
                    m_checkWindow = new DialogStyle::ScrollView(this, wxID_ANY, wxDefaultPosition, scaleSize(this, wxSize(430, 138)));
                    m_checkWindow->SetScrollbars(FromDIP(20), FromDIP(20), 50, 50);
                    m_checkWindow->SetVirtualSize(scaleSize(this, wxSize(390, 138)));

                    for (auto checkbox : m_checkList)
                        delete checkbox;
                    m_checkList.clear();

                    RelateBundle::MaterialPreset preset = m_bundle->findMaterialPreset(m_target);
                    std::vector<RelateBundle::Item>& relatedModels = preset.relatedModels;

                    int   index    = 0;
                    auto& mcs   = m_bundle->m_modelCategorys;
                    for (auto& pair : mcs) {
                        const std::string&                 cName = pair.first;
                        const RelateBundle::ModelCategory& mc = pair.second;

                        bool isAllRelated = true;
                        for (const std::string& model : mc.childModels) 
                        {
                            for (auto& item : relatedModels) {
                                if (item.name == model) {
                                    isAllRelated = false;
                                    break;
                                }
                            }
                        }
                        if (!isAllRelated)
                            continue;

                        _CheckBox* checkbox = new _CheckBox(m_checkWindow, from_u8(cName));
                        checkbox->SetSize(scaleSize(m_checkWindow, wxSize(400, 24)));
                        setFont(checkbox, 12);
                        // materialCheckBox1->SetValue(true);

                        int column = index % 2;
                        int row    = index / 2;
                        checkbox->SetPosition(wxPoint(0, m_checkWindow->FromDIP(index * 37)));
                        index++;
                        m_checkList.push_back(checkbox);
                        m_checkNames.push_back(cName);
                    }
                    m_checkWindow->SetVirtualSize(scaleSize(m_checkWindow, wxSize(390, index * 37)));
                    // scrolledWin->SetSize(460, 108);
                    rightSizer->Add(DialogStyle::ScrollArea(*m_checkWindow, true), 0, wxLEFT, 0);
                }
                mainSizer->Add(rightSizer, 1, wxRIGHT | wxTOP, 0);
            }
            winSizer->Add(mainSizer, 0, wxRIGHT | wxTOP, FromDIP(30));
        }

        {
            // 按钮
            wxBoxSizer* btnSizer     = new wxBoxSizer(wxHORIZONTAL);
            _Button*    okButton     = new _Button(this, _L("Confirm"), scaleSize(this, wxSize(120, 24)));
            _Button*    cancelButton = new _Button(this, _L("Cancel"), scaleSize(this, wxSize(120, 24)));

            okButton->Bind(wxEVT_LEFT_DOWN, [=](wxMouseEvent& e) { onOk(); });
            cancelButton->Bind(wxEVT_LEFT_DOWN, [=](wxMouseEvent& e) { onCancel(); });

            btnSizer->Add(okButton, 1, wxALL, FromDIP(10));
            btnSizer->Add(cancelButton, 1, wxALL, FromDIP(10));
            winSizer->Add(btnSizer, 0, wxALIGN_CENTER_HORIZONTAL | wxBOTTOM, 0);
        }
        SetSizer(winSizer);

        wxGetApp().UpdateDlgDarkUI(this);
    }

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override
    {
        SetSize(FromDIP(wxSize(600, 275)));
        if (m_checkWindow) {
            m_checkWindow->SetMinSize(FromDIP(wxSize(430, 138)));
            m_checkWindow->SetSize(FromDIP(wxSize(430, 138)));
            for (int i = 0, count = static_cast<int>(m_checkList.size()); i < count; ++i) {
                m_checkList[i]->SetSize(m_checkWindow->FromDIP(wxSize(400, 24)));
                m_checkList[i]->SetPosition(wxPoint(0, m_checkWindow->FromDIP(i * 37)));
                setFont(m_checkList[i], 12);
            }
            m_checkWindow->SetVirtualSize(m_checkWindow->FromDIP(wxSize(390, static_cast<int>(m_checkList.size()) * 37)));
        }
        Layout();
        Refresh();
    }

private:
    std::string                m_target;
    Slic3r::GUI::RelateBundle* m_bundle;

    ComboBox*                m_printerBox;
    wxScrolledWindow*        m_checkWindow;
    std::vector<_CheckBox*>  m_checkList;
    std::vector<std::string> m_checkNames;

};

class _WarningTipsDialog : public CheckDialog
{
public:
    _WarningTipsDialog(wxWindow* parent, wxString text): 
        CheckDialog(parent, _L("Warning")),
        m_text(text)
    {
// _L("The printers are from different vendors. Please check the parameters to avoid printing failure.")
        this->SetBackgroundColour(*wxWHITE);
        std::string icon_path = (boost::format("%1%/images/%2%.ico") % resources_dir() % Slic3r::CxBuildInfo::getIconName()).str();
        SetIcon(wxIcon(encode_path(icon_path.c_str()), wxBITMAP_TYPE_ICO));

        wxBoxSizer *main_sizer = new wxBoxSizer(wxVERTICAL);
        // top line
        auto m_line_top = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxSize(-1, 1), wxTAB_TRAVERSAL);
        m_line_top->SetBackgroundColour(wxColour(0xA6, 0xa9, 0xAA));
        main_sizer->Add(m_line_top, 0, wxEXPAND, 0);
        main_sizer->Add(0, 0, 0, wxTOP, FromDIP(5));

        wxBoxSizer *    content_sizer = new wxBoxSizer(wxHORIZONTAL);
        wxStaticBitmap *info_bitmap   = new wxStaticBitmap(this, wxID_ANY, create_scaled_bitmap("info", nullptr, 60), wxDefaultPosition, wxSize(FromDIP(70), FromDIP(70)), 0);
        wxBoxSizer *    msg_sizer     = get_msg_sizer();
        content_sizer->Add(info_bitmap, 0, wxEXPAND | wxALL, FromDIP(5));
        content_sizer->Add(msg_sizer, 0, wxEXPAND | wxALL, FromDIP(5));
        main_sizer->Add(content_sizer, 0, wxEXPAND | wxALL, FromDIP(5));
        {
            // 按钮
            wxBoxSizer* btnSizer     = new wxBoxSizer(wxHORIZONTAL);
            _Button*    okButton     = new _Button(this, _L("Resume"));
            _Button*    cancelButton = new _Button(this, _L("Cancel"));

            okButton->Bind(wxEVT_LEFT_DOWN, [=](wxMouseEvent& e) { onOk(); });
            cancelButton->Bind(wxEVT_LEFT_DOWN, [=](wxMouseEvent& e) { onCancel(); });

            btnSizer->Add(okButton, 1, wxALL, 10);
            btnSizer->Add(cancelButton, 1, wxALL, 10);
            main_sizer->Add(btnSizer, 0, wxALIGN_CENTER_HORIZONTAL | wxRIGHT, 0);
        }

        this->SetSizer(main_sizer);
        Layout();
        Fit();
        wxGetApp().UpdateDlgDarkUI(this);

    }

private:
    wxBoxSizer *get_msg_sizer()
    {
        wxBoxSizer *vertical_sizer     = new wxBoxSizer(wxVERTICAL);
        wxStaticText *text1 = new wxStaticText(this, wxID_ANY, m_text);

        vertical_sizer->Add(text1, 0, wxEXPAND | wxTOP, FromDIP(5));

        return vertical_sizer;
    }

    wxString m_text;
};


class PrinterRelatePanel : public wxPanel
{
public:
    PrinterRelatePanel(wxWindow* parent, wxSimplebook& filters) : wxPanel(parent)
    {
        SetBackgroundColour(DialogStyle::Surface());

        wxBoxSizer* sizer       = new wxBoxSizer(wxVERTICAL);

        auto* filterPanel = make_panel(&filters, DialogStyle::Chrome());
        initFilterPanel(filterPanel);
        filters.AddPage(filterPanel, wxEmptyString);

        auto* relatePanel = make_panel(this);
        auto* footer = make_footer(this);
        initRelatePanel(relatePanel, parent, footer);
        sizer->Add(relatePanel, 1, wxEXPAND);
        sizer->Add(footer, 0, wxEXPAND);

        SetSizer(sizer);
    }

    void loadBundle(RelateBundle* bundle)
    { 
        m_bundle = bundle;
        _update(bundle->m_printers->get_selected_preset_name());
    }

    void selectTab(int index) { m_tab->select(index); }

    private:
        wxDataViewItem selectedModel(std::string& name)
        {
            wxDataViewItem id = m_treeCtrl->GetSelection();
            name = into_u8(m_treeCtrl->GetItemText(id));
            return id;
        }

        void _update(const std::string& preferredPrinter)
        {
            
            m_brandChoice->Clear();
            m_brandChoice->Append(_L("all"));
            m_brandChoice->SetSelection(0);
            m_modelChoice->Clear();
            m_modelChoice->Append(_L("all"));
            m_modelChoice->SetSelection(0);
            m_nozzleChoice->Clear();
            m_nozzleChoice->Append(_L("all"));
            m_nozzleChoice->SetSelection(0);

            if (!m_bundle)
                return;

            for (const std::string& b : m_bundle->m_printerBrands)
                m_brandChoice->Append(from_u8(b));
            for (const std::string& m : m_bundle->m_models)
                m_modelChoice->Append(from_u8(m));
            for (const std::string& d : m_bundle->m_dims)
                m_nozzleChoice->Append(from_u8(d + "mm"));
            
            _updateTree(preferredPrinter);
        }

        void _syncOtherChoicesWithBrand()
        {
            std::string specialBrand = m_brandChoice->GetSelection() == 0 ? std::string("") : into_u8(m_brandChoice->GetTextLabel());
            std::string specialModel = m_modelChoice->GetSelection() == 0 ? std::string("") : into_u8(m_modelChoice->GetTextLabel());
            m_modelChoice->Clear();
            m_modelChoice->Append(_L("all"));
            m_modelChoice->SetSelection(0);

            if (specialBrand.empty()) {
                for (const std::string& m : m_bundle->m_models) {
                    m_modelChoice->Append(from_u8(m));
                    if (specialModel == m)
                        m_modelChoice->SetSelection(m_modelChoice->GetCount() - 1);
                }
                return;
            }

            auto& models = m_bundle->m_models;
            for (const auto& pair : *(m_bundle->m_vendors))
            {
                if (pair.first != specialBrand)
                    continue;

                auto v = pair.second;
                for (auto& m : v.models)
                {
                    for (auto& n : models) {
                        if (n == m.name) {
                            m_modelChoice->Append(from_u8(m.name));
                            if (specialModel == m.name)
                                m_modelChoice->SetSelection(m_modelChoice->GetCount() - 1);
                            break;
                        }
                    }
                }
            }
        }

        void _syncOtherChoicesWithModel()
        {
            std::string specialModel = m_modelChoice->GetSelection() == 0 ? std::string("") : into_u8(m_modelChoice->GetTextLabel());
            std::string specialBrand = m_brandChoice->GetSelection() == 0 ? std::string("") : into_u8(m_brandChoice->GetTextLabel());
            m_brandChoice->Clear();
            m_brandChoice->Append(_L("all"));
            m_brandChoice->SetSelection(0);
            if (specialModel.empty()) 
            {
                for (const std::string& b : m_bundle->m_printerBrands) {
                    m_brandChoice->Append(from_u8(b));
                    if (specialBrand == b)
                        m_brandChoice->SetSelection(m_brandChoice->GetCount() - 1);
                }
                return;
            }

            auto& brands = m_bundle->m_printerBrands;
            for (const auto& pair : *(m_bundle->m_vendors)) {
                bool isContain = false;
                for (auto& b : brands)
                {
                    if (b == pair.first)
                    {
                        isContain = true;
                        break;
                    }
                }
                if (!isContain)
                    continue;

                isContain = false;
                auto v = pair.second;
                for (auto& m : v.models) {
                    if (m.name == specialModel)
                    {
                        isContain = true;
                        break;
                    }
                }
                if (isContain) {
                    m_brandChoice->Append(from_u8(pair.first));
                    if (specialBrand == pair.first)
                        m_brandChoice->SetSelection(m_brandChoice->GetCount() - 1);
                }
            }
        }

        void _updateTree(const std::string& preferredPrinter = {})
        {
            m_binding = false;
            m_treeCtrl->DeleteAllItems();

            if (!m_bundle)
                return;

            std::string specialBrand = m_brandChoice->GetSelection() == 0 ? std::string("") : into_u8(m_brandChoice->GetTextLabel());
            std::string specialModel = m_modelChoice->GetSelection() == 0 ? std::string("") : into_u8(m_modelChoice->GetTextLabel());
            std::string specialDim   = m_nozzleChoice->GetSelection() == 0 ? std::string("") : into_u8(m_nozzleChoice->GetTextLabel());
            if (!specialDim.empty())
                specialDim = specialDim.substr(0, specialDim.size() - 2);
            std::string filterName = into_u8(m_printerSearch->GetTextCtrl()->GetValue());
            std::string pattern;
            for (int i = 0; i < filterName.size(); ++i)
            {
                pattern = pattern.append(std::string(".*") + filterName[i]);
            }
            if (!pattern.empty())
                pattern = pattern.append(std::string (".*"));

            wxDataViewItem firstUser, firstSystem, preferredItem;
            const auto userRoot   = m_treeCtrl->AppendContainer(wxDataViewItem(), _L("User Preset"));
            const auto systemRoot = m_treeCtrl->AppendContainer(wxDataViewItem(), _L("System Preset"));
            auto& ppresets = m_bundle->printerPresets();
            for (const Preset& preset : ppresets) {
                if (!preset.is_visible || preset.is_project_embedded)
                    continue;
                //if (!preset.is_visible)
                //    continue;

                if (!specialBrand.empty())
                {
                    auto brand = m_bundle->getVendor(preset);
                    if (specialBrand != brand) 
                        continue; 
                }
           
                if (!specialModel.empty()) {
                    std::string model = m_bundle->getPrinterModel(preset);
                    if (model != specialModel)
                        continue;
                }

                if (!specialDim.empty()) 
                {
                    float                         dim = std::stof(specialDim);
                    std::vector<std::string>      dims  = m_bundle->getDimensions(preset);
                    bool                          found = false;
                    for (std::string& d : dims) 
                    {
                        if (abs(std::stof(d) - dim) < 0.001)
                        {
                            found = true;
                            break;
                        }
                    }
                    if (!found)
                        continue;
                }

                if (!filterName.empty())
                {
                    try {
                        std::regex re(pattern);
                        if (!std::regex_match(preset.name, re))
                            continue;

                    } catch (const std::regex_error& e) {}
                }

                const auto item = m_treeCtrl->AppendItem(preset.is_system ? systemRoot : userRoot, from_u8(preset.name));
                auto& first = preset.is_system ? firstSystem : firstUser;
                if (!first.IsOk())
                    first = item;
                if (preset.name == preferredPrinter)
                    preferredItem = item;
            }
            if (firstSystem.IsOk())
                m_treeCtrl->Expand(systemRoot);
            else
                m_treeCtrl->DeleteItem(systemRoot);
            if (firstUser.IsOk())
                m_treeCtrl->Expand(userRoot);
            else
                m_treeCtrl->DeleteItem(userRoot);

            m_treeCtrl->rebuild();
            m_binding = true;
            if (preferredItem.IsOk())
                m_treeCtrl->Select(preferredItem);
            else
                m_treeCtrl->Select(firstUser.IsOk() ? firstUser : firstSystem, false);

            _sync();
        }

        void _sync()
        { 
            if (!m_binding)
                return;

            const auto id = m_treeCtrl->GetSelection();
            if (!m_bundle || !id.IsOk()) {
                m_materialListCtrl->setPresets();
                m_technologiesListCtrl->setPresets();
                m_addMaterialButton->Disable();
                m_addProcessButton->Disable();
                return;
            }
            const std::string modelName = into_u8(m_treeCtrl->GetItemText(id));
            m_addMaterialButton->Enable(m_bundle->checkMaterialRelateValid(modelName));
            m_addProcessButton->Enable(m_bundle->checkProcessRelateValid(modelName));

            std::vector<std::pair<bool, std::string>> relatedFilaments;
            m_bundle->getPrinterRelatedFilaments(modelName, relatedFilaments);
            m_materialListCtrl->setPresets(relatedFilaments);

            std::vector<std::pair<bool, std::string>> relatedTechnologies;
            m_bundle->getPrinterRelatedTechnologies(modelName, relatedTechnologies);
            m_technologiesListCtrl->setPresets(relatedTechnologies);
        }

        void initFilterPanel(wxPanel* parent)
        {
            wxBoxSizer* sizer = new wxBoxSizer(wxHORIZONTAL);
            {
                wxStaticText* brandLabel = new wxStaticText(parent, wxID_ANY, _L("Vendor"));
                //m_brandChoice = new wxChoice(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize);
                m_brandChoice = new ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, scaleSize(parent, wxSize(130, 28)), 0, nullptr,
                                                        wxCB_READONLY);
                m_brandChoice->Bind(wxEVT_COMBOBOX, [=](auto& e) 
                    { 
                        _updateTree(); 
                        _syncOtherChoicesWithBrand();
                    });

                add_filter(*sizer, *brandLabel, *m_brandChoice);
            }

            {
                wxStaticText* modelLabel = new wxStaticText(parent, wxID_ANY, _L("Printer"));
                m_modelChoice = new ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, scaleSize(parent, wxSize(130, 28)), 0, nullptr, wxCB_READONLY);
                m_modelChoice->Bind(wxEVT_COMBOBOX, [=](auto& e) { 
                    _updateTree();
                    _syncOtherChoicesWithModel();
                    });

                add_filter(*sizer, *modelLabel, *m_modelChoice);
            }

            {
                wxStaticText* nozzleLabel = new wxStaticText(parent, wxID_ANY, _L("Nozzle"));
                m_nozzleChoice            = new ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, scaleSize(parent, wxSize(130, 28)), 0, nullptr,
                                                         wxCB_READONLY);
                m_nozzleChoice->Bind(wxEVT_COMBOBOX, [=](auto& e) { _updateTree(); });
                add_filter(*sizer, *nozzleLabel, *m_nozzleChoice);
            }

            {
                wxStaticText* printerLabel = new wxStaticText(parent, wxID_ANY, _L("Preset name"));

                m_printerSearch = new ::TextInput(parent, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, scaleSize(parent, wxSize(152, 28)),
                                             wxTE_PROCESS_ENTER);

                m_printerSearch->GetTextCtrl()->Bind(wxEVT_TEXT, [=](wxCommandEvent& e) {
                    _updateTree();
                    });
 
                m_printerSearch->Bind(wxEVT_COMBOBOX, [=](auto& e) { _updateTree(); });
                add_filter(*sizer, *printerLabel, *m_printerSearch, 2, 112);
            }

            layout_filters(*parent, sizer);
        }
        void splitPrinterName(const std::string& printerName, std::string& printerNameAfter, std::string& nozzle)
        {
            int pos  = printerName.rfind("-");
            if (pos != -1) {
                printerNameAfter = printerName.substr(0, pos);
                nozzle           = printerName.substr(pos + 1, printerName.length() - pos - 1);
            } else {
                printerNameAfter = printerName;
            }
        }
        void initRelatePanel(wxPanel* parent, wxWindow* parentWindow, wxPanel* footer)
        {
            m_treeCtrl = make_tree(parent);
            m_treeCtrl->on_changed = [this] { _sync(); };


            auto* tabView = make_parameter_pane(parent);
            auto* notebook = new wxSimplebook(tabView, wxID_ANY);
            notebook->SetBackgroundColour(DialogStyle::Surface());
            auto* tab = new _Tab(tabView, { _L("Related Filament"), _L("Related Process") });
            m_tab     = tab;

            layout_relationship_tabs(*tabView, *tab, *notebook);
            {
                auto* relateMaterialPage = make_panel(notebook);
                notebook->AddPage(relateMaterialPage, _L("Related Filament"));

                m_materialListCtrl = new _ListWidget(relateMaterialPage, _L("Filament presets name"));
                m_addMaterialButton = add_footer_action(footer, _L("Add Related Filament"), true);
                m_addMaterialButton->Bind(wxEVT_BUTTON, [=](wxCommandEvent&) {
                    std::string       targetPrinter;
                    wxDataViewItem      id    = selectedModel(targetPrinter);
                    wxString          title = _L("Copy filament from other printers and relate to ") +
                                        from_u8(targetPrinter);
                    CopyRelateFilamentDialog dlg(parentWindow, title, targetPrinter, m_bundle);
                    dlg.ShowModal();

                    if (dlg.isOk()) {
                        const auto filaments = dlg.selected();
                        std::vector<std::string> printers;
                        printers.push_back(targetPrinter);
                        std::string selectedPrinter = dlg.getSelectedPrinter();
                        std::string          printerName2;
                        std::string          nozzle;
                        splitPrinterName(selectedPrinter, printerName2, nozzle);
                        if (selectedPrinter != printerName2){
                            selectedPrinter = printerName2 + " " + nozzle + " nozzle";
                        }
                        bool done = m_bundle->isSameVendorPrinter(targetPrinter, selectedPrinter);
                        //bool done = m_bundle->isSameVendorFilament(printers, filaments);  
                        if (!done) {
                            _WarningTipsDialog wdlg(parentWindow,
                                     _L("The printers are from different vendors. Please check the parameters to avoid printing failure."));
                            wdlg.ShowModal();
                            done = wdlg.isOk();
                        }

                        if (done) {
                            m_bundle->relateFilament(targetPrinter, filaments);
                            _update(targetPrinter);
                            CXCloudDataCenter::getInstance().setTokenInvalid(true);
                        } 
                    }
                });

                wxBoxSizer* rmSizer = new wxBoxSizer(wxVERTICAL);  

                rmSizer->Add(m_materialListCtrl, 1, wxEXPAND);
                relateMaterialPage->SetSizer(rmSizer);

            }
            {
                auto* relateTechniquePage = make_panel(notebook);
                notebook->AddPage(relateTechniquePage, _L("Related Print")); 

                m_technologiesListCtrl = new _ListWidget(relateTechniquePage, _L("Process presets name"));
                m_addProcessButton = add_footer_action(footer, _L("Add Related Process"), true);
                m_addProcessButton->Bind(wxEVT_BUTTON, [=](wxCommandEvent&) {
                    std::string              targetPrinter;
                    wxDataViewItem             id    = selectedModel(targetPrinter);
                    wxString                   title = _L("Copy technologies from other printers to") + wxString(" ") + from_u8(targetPrinter);
                    CopyRelateTechnologyDialog dlg(parentWindow, title, targetPrinter, m_bundle);
                    dlg.ShowModal();

                    if (dlg.isOk()) {
                        const auto processes = dlg.selected();
                        std::vector<std::string> printers;
                        printers.push_back(targetPrinter);
                        bool done = m_bundle->isSameVendorProcess(printers, processes);
                        if (!done) {
                            _WarningTipsDialog
                                wdlg(parentWindow,
                                     _L("The printers are from different vendors. Please check the parameters to avoid printing failure."));
                            wdlg.ShowModal();
                            done = wdlg.isOk();
                        }

                        if (done) {
                            m_bundle->relateTechnology(targetPrinter, processes);
                            _update(targetPrinter);
                            CXCloudDataCenter::getInstance().setTokenInvalid(true);
                        }
                    }

                });

                wxBoxSizer* rmSizer = new wxBoxSizer(wxVERTICAL);
                rmSizer->Add(m_technologiesListCtrl, 1, wxEXPAND);
                relateTechniquePage->SetSizer(rmSizer);
            }

            m_addProcessButton->Hide();
            tab->bind([this, notebook, footer](int index) {
                notebook->SetSelection(index);
                m_addMaterialButton->Show(index == 0);
                m_addProcessButton->Show(index == 1);
                footer->Layout();
            });
            layout_relationship_columns(*parent, *m_treeCtrl, *tabView);
        }

    private:
        bool          m_binding{false};
        RelateBundle* m_bundle{NULL};

        /* 过滤区域 */
        ComboBox* m_brandChoice;
        ComboBox* m_modelChoice;
        ComboBox* m_nozzleChoice;
        ::TextInput* m_printerSearch;

        /* 参数显示区域 */
        _TreeView* m_treeCtrl;
        _Tab*      m_tab;

        _ListWidget* m_materialListCtrl;
        _ListWidget* m_technologiesListCtrl;

        Button* m_addMaterialButton;
        Button* m_addProcessButton;

};

class MaterialRelatePanel : public wxPanel
{
public:
    MaterialRelatePanel(wxWindow* parent, wxSimplebook& filters) : wxPanel(parent)
    {
        SetBackgroundColour(DialogStyle::Surface());
        wxBoxSizer* sizer = new wxBoxSizer(wxVERTICAL);

        auto* filterPanel = make_panel(&filters, DialogStyle::Chrome());
        initFilterPanel(filterPanel);
        filters.AddPage(filterPanel, wxEmptyString);

        auto* relatePanel = make_panel(this);
        auto* footer = make_footer(this);
        initRelatePanel(relatePanel, parent, footer);
        sizer->Add(relatePanel, 1, wxEXPAND);
        sizer->Add(footer, 0, wxEXPAND);

        SetSizer(sizer);
    }

    void loadBundle(RelateBundle* bundle)
    {
        m_bundle = bundle;
        _update();
    }

    void selectTab(int index) { m_tab->select(index); }

  private:
    std::string selectedFilament()
    {
        auto        id = m_treeCtrl->GetSelection();
        std::string filamentName = into_u8(m_treeCtrl->GetItemText(id));
        return filamentName;
    }

    void select(const std::string& filamentName)
    {
        for (auto id : m_treeIds) {
            if (into_u8(m_treeCtrl->GetItemText(id)) == filamentName) {
                m_treeCtrl->Select(id);
                return;
            }
        }
    }

    void _update()
    {
        //m_treeCtrl->clear
        //m_treeCtrl->DeleteChildren(m_userPreset);

        m_brandChoice->Clear();
        m_brandChoice->Append(_L("all"));
        m_brandChoice->SetSelection(0);
        m_categoryChoice->Clear();
        m_categoryChoice->Append(_L("all"));
        m_categoryChoice->SetSelection(0);


        for (const std::string& b : m_bundle->m_filamentBrands)
            m_brandChoice->Append(from_u8(b));
        for (const std::string& c : m_bundle->m_validCategorys)
            m_categoryChoice->Append(from_u8(c));

        _updateTree();
    }

    void _syncOtherChoicesWithBrand()
    {
        std::string specialBrand = m_brandChoice->GetSelection() == 0 ? std::string("") : into_u8(m_brandChoice->GetTextLabel());
        std::string specialCategory = m_categoryChoice->GetSelection() == 0 ? std::string("") : into_u8(m_categoryChoice->GetTextLabel());
        m_categoryChoice->Clear();
        m_categoryChoice->Append(_L("all"));
        m_categoryChoice->SetSelection(0);

        if (specialBrand.empty()) {
            for (const std::string& m : m_bundle->m_validCategorys) {
                m_categoryChoice->Append(from_u8(m));
                if (specialCategory == m)
                    m_categoryChoice->SetSelection(m_categoryChoice->GetCount() - 1);
            }
            return;
        }

        auto& filaments = m_bundle->m_validCategorys;
        for (const auto& pair : *(m_bundle->m_vendors)) {
            if (pair.first != specialBrand)
                continue;

            auto v = pair.second;
            for (auto& m : v.default_filaments) {
                for (auto& n : filaments) {
                    if (n == m) {
                        m_categoryChoice->Append(from_u8(n));
                        if (specialCategory == n)
                            m_categoryChoice->SetSelection(m_categoryChoice->GetCount() - 1);
                        break;
                    }
                }
            }
        }
    }

    void _syncOtherChoicesWithFilament()
    {
        std::string specialCategory = m_categoryChoice->GetSelection() == 0 ? std::string("") :
                                                                              into_u8(m_categoryChoice->GetTextLabel());
        std::string specialBrand = m_brandChoice->GetSelection() == 0 ? std::string("") : into_u8(m_brandChoice->GetTextLabel());
        m_brandChoice->Clear();
        m_brandChoice->Append(_L("all"));
        m_brandChoice->SetSelection(0);
        if (specialCategory.empty()) {
            for (const std::string& b : m_bundle->m_printerBrands) {
                m_brandChoice->Append(from_u8(b));
                if (specialBrand == b)
                    m_brandChoice->SetSelection(m_brandChoice->GetCount() - 1);
            }
            return;
        }

        auto& brands = m_bundle->m_printerBrands;
        for (const auto& pair : *(m_bundle->m_vendors)) {
            bool isContain = false;
            for (auto& b : brands) {
                if (b == pair.first) {
                    isContain = true;
                    break;
                }
            }
            if (!isContain)
                continue;

            isContain = false;
            auto v    = pair.second;
            for (auto& m : v.default_filaments) {
                if (m == specialCategory) {
                    isContain = true;
                    break;
                }
            }
            if (isContain) {
                m_brandChoice->Append(from_u8(pair.first));
                if (specialBrand == pair.first)
                    m_brandChoice->SetSelection(m_brandChoice->GetCount() - 1);
            }
        }
    }

    void _updateTree() 
    {
        m_treeCtrl->DeleteAllItems();
        m_treeIds.clear();

        if (!m_bundle)
            return;

        m_binding                   = false;

        std::string specialBrand    = m_brandChoice->GetSelection() == 0 ? std::string("") : into_u8(m_brandChoice->GetTextLabel());
        std::string specialCategory = m_categoryChoice->GetSelection() == 0 ? std::string("") : into_u8(m_categoryChoice->GetTextLabel());
        std::string filterName      = into_u8(m_printerSearch->GetTextCtrl()->GetValue());
        std::string pattern;
        for (int i = 0; i < filterName.size(); ++i) {
            pattern = pattern.append(std::string(".*") + filterName[i]);
        }
        if (!pattern.empty())
            pattern = pattern.append(std::string(".*"));

        auto& materials = m_bundle->m_materials;
        for (auto& pair : materials) {
            const std::string&                         name    = pair.first;
            std::vector<RelateBundle::MaterialPreset>& presets = pair.second;

            bool           hasRoot       = false;
            bool           hasUserRoot = false;
            bool           hasSystemRoot = false;
            wxDataViewItem materialRoot;
            wxDataViewItem userPreset;
            wxDataViewItem systemPreset;
            for (RelateBundle::MaterialPreset& preset : presets) {
                if (!preset.isEnabled)
                    continue;

                if (!specialBrand.empty()) {
                    auto brand = preset.brand;
                    if (specialBrand != brand)
                        continue;
                }

                if (!specialCategory.empty()) {
                    std::string category = preset.category;
                    if (category != specialCategory)
                        continue;
                }

                if (!filterName.empty()) {
                    try {
                        std::regex re(pattern);
                        if (!std::regex_match(preset.name, re))
                            continue;

                    } catch (const std::regex_error& e) {}
                }

                if (!hasRoot) {
                    hasRoot                      = true;
                    materialRoot = m_treeCtrl->AppendContainer(wxDataViewItem(nullptr), from_u8(name));
                    userPreset                   = m_treeCtrl->AppendContainer(materialRoot, _L("User Preset"));
                    systemPreset                 = m_treeCtrl->AppendContainer(materialRoot, _L("System Preset"));
                }

                wxDataViewItem id;
                wxString       str = from_u8(preset.name);
                if (preset.isSystem) {
                    if (!hasSystemRoot) {
                        hasSystemRoot = true;
                    }
                    id = m_treeCtrl->AppendItem(systemPreset, str);
                } else {
                   if (!hasUserRoot) {
                        hasUserRoot = true;
                   }
                   id = m_treeCtrl->AppendItem(userPreset, str);
                }

                m_treeIds.push_back(id);
            }
            if (hasRoot) 
                m_treeCtrl->Expand(materialRoot);
            if (hasUserRoot)
                m_treeCtrl->Expand(userPreset);
            else
                m_treeCtrl->DeleteItem(userPreset);

            if (hasSystemRoot)
                m_treeCtrl->Expand(systemPreset);
            else
                m_treeCtrl->DeleteItem(systemPreset);
        }

        m_treeCtrl->rebuild();
        m_binding = true;
        if (!m_treeIds.empty())
            m_treeCtrl->Select(m_treeIds[0], false);

        _sync();
    }

    void _sync()
    { 
         if (!m_binding)
            return;

        const auto id = m_treeCtrl->GetSelection();
        if (m_bundle && id.IsOk()) {
            const std::string name = into_u8(m_treeCtrl->GetItemText(id));
            for (const auto& entry : m_bundle->m_materials) {
                const auto& presets = entry.second;
                const auto found = std::find_if(presets.begin(), presets.end(), [&name](const auto& preset) {
                    return preset.name == name;
                });
                if (found == presets.end())
                    continue;

                m_copyMaterialButton->Enable();
                m_addPrinterButton->Enable(!found->isSystem);
                std::vector<std::pair<bool, std::string>> relatedPrinters;
                m_bundle->getFilamentsRelatedPrinters(found->name, relatedPrinters);
                m_printerListCtrl->setPresets(relatedPrinters);
                return;
            }
        }
        m_printerListCtrl->setPresets();
        m_copyMaterialButton->Disable();
        m_addPrinterButton->Disable();
    }

    void initFilterPanel(wxPanel* parent)
    {
        wxBoxSizer* sizer = new wxBoxSizer(wxHORIZONTAL);
        {
            wxStaticText* brandLabel = new wxStaticText(parent, wxID_ANY, _L("Vendor"));
            m_brandChoice = new ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, scaleSize(parent, wxSize(130, 28)), 0, nullptr, wxCB_READONLY);
            m_brandChoice->Bind(wxEVT_COMBOBOX, [=](auto& e) { 
                _updateTree();
                // _syncOtherChoicesWithBrand();
            });

            add_filter(*sizer, *brandLabel, *m_brandChoice);
        }

        {
            wxStaticText* modelLabel = new wxStaticText(parent, wxID_ANY, _L("Type"));
            m_categoryChoice = new ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, scaleSize(parent, wxSize(130, 28)), 0, nullptr, wxCB_READONLY);
            m_categoryChoice->Bind(wxEVT_COMBOBOX, [=](auto& e) {
                _updateTree();
                // _syncOtherChoicesWithFilament();
            });
            add_filter(*sizer, *modelLabel, *m_categoryChoice);
        }


            {
            wxStaticText* printerLabel = new wxStaticText(parent, wxID_ANY, _L("Preset name"));

            m_printerSearch = new ::TextInput(parent, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, scaleSize(parent, wxSize(152, 28)),
                                              wxTE_PROCESS_ENTER);

            m_printerSearch->GetTextCtrl()->Bind(wxEVT_TEXT, [=](wxCommandEvent& e) { _updateTree(); });
            // m_printerSearch->GetTextCtrl()->Hide();

            m_printerSearch->Bind(wxEVT_COMBOBOX, [=](auto& e) { _updateTree(); });
            add_filter(*sizer, *printerLabel, *m_printerSearch, 2, 112);
        }

        layout_filters(*parent, sizer);
    }
    void initRelatePanel(wxPanel* parent, wxWindow* parentWindow, wxPanel* footer)
    {
        m_treeCtrl = make_tree(parent);
        m_treeCtrl->on_changed = [this] { _sync(); };

        auto* tabView = make_parameter_pane(parent);
        auto* notebook = new wxSimplebook(tabView, wxID_ANY);
        notebook->SetBackgroundColour(DialogStyle::Surface());
        auto* tab = new _Tab(tabView, { _L("Related Printer") });
        m_tab     = tab;

        layout_relationship_tabs(*tabView, *tab, *notebook);
        tab->bind([notebook](int index) { notebook->SetSelection(index); });
        {
            auto* relatePrinterPage = make_panel(notebook);
            {
                m_printerListCtrl = new _ListWidget(relatePrinterPage, _L("Printer Preset Name"));
                {
                    m_copyMaterialButton = add_footer_action(footer, _L("Copy the filament to other printers"), false);
                    m_addPrinterButton = add_footer_action(footer, _L("Add Related Printer"), true);
                    m_addPrinterButton->Bind(wxEVT_BUTTON, [=](wxCommandEvent&) {
                        std::string         targetFilament = selectedFilament();
                        wxString            title          = _L("Add Related Printer");
                        RelatePrinterDialog dlg(parentWindow, title, targetFilament, m_bundle);
                        dlg.ShowModal();

                        if (dlg.isOk()) {
                            const std::vector<std::string>& printers = dlg.selected();
                            std::vector<std::string> filaments;
                            filaments.push_back(targetFilament);
                            std::vector<std::string> vtTargetPrinter;
                            vtTargetPrinter = m_bundle->getFilamentPrinter(targetFilament);
                            //bool done = m_bundle->isSameVendorFilament(printers, filaments);
                            bool done = m_bundle->isSameVendorPrinter(vtTargetPrinter, printers);
                            if (!done) {
                                _WarningTipsDialog wdlg(parentWindow, _L("The printers are from different vendors. Please check the parameters to avoid printing failure."));
                                wdlg.ShowModal();
                                done = wdlg.isOk();
                            }

                            if (done) {
                                m_bundle->relateModel(targetFilament, printers);
                                _update();
                                select(targetFilament);
                                _sync();
                                CXCloudDataCenter::getInstance().setTokenInvalid(true);
                            } 
                        }

                    });

                    m_copyMaterialButton->Bind(wxEVT_BUTTON, [=](wxCommandEvent&) {
                        std::string         targetFilament = selectedFilament();
                        wxString            title          = _L("Copy the filament to other printers");
                        RelatePrinterDialog dlg(parentWindow, title, targetFilament, m_bundle);
                        dlg.ShowModal();

                        if (dlg.isOk()) {
                            auto models = dlg.selected();
                            m_bundle->copyFilamanetAndRelateModels(targetFilament, models);
                            _update();
                            select(targetFilament);
                            _sync();
                            CXCloudDataCenter::getInstance().setTokenInvalid(true);
                        }

                    });
                }
                wxBoxSizer* rmSizer = new wxBoxSizer(wxVERTICAL);
                rmSizer->Add(m_printerListCtrl, 1, wxEXPAND);
                relatePrinterPage->SetSizer(rmSizer);
            }
            notebook->AddPage(relatePrinterPage, _L("Related Printer"));
        }

        layout_relationship_columns(*parent, *m_treeCtrl, *tabView);
    }

private:
    bool          m_binding{false};
    RelateBundle* m_bundle{NULL};

    /* 过滤区域 */
    ComboBox* m_brandChoice;
    ComboBox* m_categoryChoice;
    ::TextInput* m_printerSearch;

    /* 参数显示区域 */
    _TreeView*       m_treeCtrl;
    std::vector<wxDataViewItem> m_treeIds;
    Button*                    m_addPrinterButton;
    Button*                    m_copyMaterialButton;
    _Tab*                       m_tab;

    _ListWidget* m_printerListCtrl;
};

class _MyscrolledWindow : public wxScrolledWindow {
public:
    _MyscrolledWindow(wxWindow* parent,
        wxWindowID id = wxID_ANY,
        const wxPoint& pos = wxDefaultPosition,
        const wxSize& size = wxDefaultSize,
        long style = wxVSCROLL) : wxScrolledWindow(parent, id, pos, size, style) {}

    bool ShouldScrollToChildOnFocus(wxWindow* child) override { return false; }
};

void ConfigRelateDialog::set_dark_mode()
{
    wxGetApp().UpdateDlgDarkUI(this);
    SetBackgroundColour(DialogStyle::Surface());
    RefreshDialogChrome();
}

ConfigRelateDialog::ConfigRelateDialog(wxWindow *parent, wxWindowID id, const wxString &title, const wxPoint &pos, const wxSize &size, long style)
    : StyledDialog(parent, id, _L("Configuration Relationship Management"), pos,
                   parent ? parent->FromDIP(windowSize) : windowSize, style)
{
    create();
    set_dark_mode();
    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent& event) {
        try {
            NetworkAgent* agent = GUI::wxGetApp().getAgent();
            if (agent) {
                json j;
                std::string value;
                value = wxGetApp().app_config->get("auto_calculate");
                j["auto_flushing"] = value;
                value = wxGetApp().app_config->get("auto_calculate_when_filament_change");
                j["auto_calculate_when_filament_change"] = value;
                agent->track_event("preferences_changed", j.dump());
            }
        } catch(...) {}
        event.Skip();
        });
}

void ConfigRelateDialog::create()
{
    app_config             = get_app_config();
    m_backup_interval_time = app_config->get("backup_interval");

    m_relateBundle = new RelateBundle();

    // set icon for dialog
    std::string icon_path = (boost::format("%1%/images/%2%.ico") % resources_dir() % Slic3r::CxBuildInfo::getIconName()).str();
    SetIcon(wxIcon(encode_path(icon_path.c_str()), wxBITMAP_TYPE_ICO));
    SetSizeHints(wxDefaultSize, wxDefaultSize);

    auto* navigation = make_panel(this, DialogStyle::Chrome());
    auto* scope = make_preset_editor_scope_switch(navigation, _L("Printer"), _L("Filament"));
    auto* filters = new wxSimplebook(navigation, wxID_ANY);
    filters->SetBackgroundColour(DialogStyle::Chrome());
    auto* navigation_row = new wxBoxSizer(wxHORIZONTAL);
    navigation_row->Add(scope, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(PresetScopeLayout::left_margin));
    navigation_row->AddSpacer(FromDIP(PresetScopeLayout::filter_gap));
    navigation_row->Add(filters, 1, wxEXPAND);
    navigation->SetMinSize(wxSize(-1, FromDIP(45)));
    navigation->SetSizer(navigation_row);

    auto* notebook = new wxSimplebook(this, wxID_ANY);
    notebook->SetBackgroundColour(DialogStyle::Surface());
    auto* printerPage = new PrinterRelatePanel(notebook, *filters);
    auto* filamentPage = new MaterialRelatePanel(notebook, *filters);
    notebook->AddPage(printerPage, _L("Printer"), true);
    notebook->AddPage(filamentPage, _L("Filament"));
    filamentPage->loadBundle(m_relateBundle);

    scope->Bind(wxEVT_TOGGLEBUTTON, [filters, notebook](wxCommandEvent& event) {
        ComboBox::DismissActiveDropDown();
        const int index = event.IsChecked() ? 1 : 0;
        filters->SetSelection(index);
        notebook->SetSelection(index);
    });
    printerPage->selectTab(0);
    filamentPage->selectTab(0);

    auto* layout = new wxBoxSizer(wxVERTICAL);
    layout->Add(navigation, 0, wxEXPAND);
    layout->Add(make_divider(this), 0, wxEXPAND);
    layout->Add(notebook, 1, wxEXPAND);
    SetDialogContentSizer(layout, true);
    update_window_size();
    // Reveal the active printer using the final viewport height.
    printerPage->loadBundle(m_relateBundle);
    CenterOnParent();
}

void ConfigRelateDialog::resetLayout()
{

}

ConfigRelateDialog::~ConfigRelateDialog()
{
    m_radio_group.DeleteContents(true);
    m_hash_selector.clear();
}

void ConfigRelateDialog::update_window_size(const wxSize& requested)
{
    const auto* anchor = IsShown() || !GetParent() ? this : GetParent();
    const int display = wxDisplay::GetFromWindow(anchor);
    const wxSize available = wxDisplay(display == wxNOT_FOUND ? 0 : display).GetClientArea().GetSize();
    const wxSize minimum = FromDIP(minimumWindowSize);
    SetMinSize(wxSize(std::min(minimum.x, available.x), std::min(minimum.y, available.y)));
    const wxSize target = requested.IsFullySpecified() ? requested : FromDIP(windowSize);
    SetSize(wxSize(std::min(target.x, available.x), std::min(target.y, available.y)));
    Layout();
}

void ConfigRelateDialog::on_dpi_changed(const wxRect& suggested_rect)
{
    ConfigRelateGUI::rescaleTabs(this);
    update_window_size(suggested_rect.GetSize());
    RefreshDialogChrome();
}

void ConfigRelateDialog::Split(const std::string &src, const std::string &separator, std::vector<wxString> &dest)
{
    std::string            str = src;
    std::string            substring;
    std::string::size_type start = 0, index;
    dest.clear();
    index = str.find_first_of(separator, start);
    do {
        if (index != std::string::npos) {
            substring = str.substr(start, index - start);
            dest.push_back(substring);
            start = index + separator.size();
            index = str.find(separator, start);
            if (start == std::string::npos) break;
        }
    } while (index != std::string::npos);

    substring = str.substr(start);
    dest.push_back(substring);
}



void ConfigRelateDialog::notify_preferences_changed()
{
    if(!app_config)
        return;

    std::vector<wxString> prefs;

    wxString strlang = wxGetApp().current_language_code_safe();
    std::string country_code = app_config->get("region");
    std::string use_inches = app_config->get("use_inches");

    prefs.push_back(strlang);
    prefs.push_back(wxString(country_code));
    prefs.push_back(wxString(use_inches));

    if(Slic3r::GUI::wxGetApp().mainframe->m_webview)
    {
        Slic3r::GUI::wxGetApp().mainframe->m_webview->sync_preferences(prefs);
    }
    

}

}} // namespace Slic3r::GUI
