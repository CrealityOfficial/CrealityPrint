#include "Search.hpp"

#include <vector>
#include <cstddef>
#include <string>
#include <boost/algorithm/string.hpp>
#include <boost/optional.hpp>
#include <boost/nowide/convert.hpp>

#include "wx/dataview.h"
#include "wx/numformatter.h"
#include "Widgets/Label.hpp"
#include "Widgets/PopupListStyle.hpp"
#include <wx/dcbuffer.h>
#include <wx/display.h>
#include <wx/dcclient.h>
#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#elif defined(__WXOSX__)
#include "slic3r/Utils/MacDarkMode.hpp"
#endif

#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "GUI_App.hpp"
#include "Plater.hpp"
#include "Tab.hpp"

#define FTS_FUZZY_MATCH_IMPLEMENTATION
#include "fts_fuzzy_match.h"

#include "imgui/imconfig.h"

using boost::optional;

namespace Slic3r {

wxDEFINE_EVENT(wxCUSTOMEVT_JUMP_TO_OPTION, wxCommandEvent);
wxDEFINE_EVENT(wxCUSTOMEVT_EXIT_SEARCH, wxCommandEvent);
wxDEFINE_EVENT(wxCUSTOMEVT_JUMP_TO_OBJECT, wxCommandEvent);

using GUI::from_u8;
using GUI::into_u8;

namespace Search {

static char marker_by_type(Preset::Type type, PrinterTechnology pt)
{
    switch (type) {
    case Preset::TYPE_PRINT:
    case Preset::TYPE_SLA_PRINT: return ImGui::PrintIconMarker;
    case Preset::TYPE_FILAMENT: return ImGui::FilamentIconMarker;
    case Preset::TYPE_SLA_MATERIAL: return ImGui::MaterialIconMarker;
    case Preset::TYPE_PRINTER: return pt == ptSLA ? ImGui::PrinterSlaIconMarker : ImGui::PrinterIconMarker;
    default: return ' ';
    }
}

std::string Option::opt_key() const { return boost::nowide::narrow(key).substr(2); }

void FoundOption::get_marked_label_and_tooltip(const char **label_, const char **tooltip_) const
{
    *label_   = marked_label.c_str();
    *tooltip_ = tooltip.c_str();
}

template<class T>
// void change_opt_key(std::string& opt_key, DynamicPrintConfig* config)
void change_opt_key(std::string &opt_key, DynamicPrintConfig *config, int &cnt)
{
    T *opt_cur = static_cast<T *>(config->option(opt_key));
    cnt        = opt_cur->values.size();
    return;

    if (opt_cur->values.size() > 0) opt_key += "#" + std::to_string(0);
}

static std::string get_key(const std::string &opt_key, Preset::Type type) { return std::to_string(int(type)) + ";" + opt_key; }

void OptionsSearcher::append_options(DynamicPrintConfig *config, Preset::Type type, ConfigOptionMode mode)
{
    auto emplace = [this, type](const std::string key, const wxString &label) {
        const GroupAndCategory &gc = groups_and_categories[key];
        if (gc.group.IsEmpty() || gc.category.IsEmpty()) return;

        wxString suffix;
        wxString suffix_local;
        if (gc.category == "Machine limits") {
            //suffix       = key.back() == '1' ? L("Stealth") : L("Normal");
            suffix       = key.back() == '1' ? wxEmptyString : wxEmptyString;
            suffix_local = " " + _(suffix);
            suffix       = " " + suffix;
        }

        if (!label.IsEmpty())
            options.emplace_back(Option{boost::nowide::widen(key), type, (label + suffix).ToStdWstring(), (_(label) + suffix_local).ToStdWstring(), gc.group.ToStdWstring(),
                                        _(gc.group).ToStdWstring(), gc.category.ToStdWstring(), GUI::Tab::translate_category(gc.category, type).ToStdWstring()});
    };

    for (std::string opt_key : config->keys()) {
        const ConfigOptionDef &opt = config->def()->options.at(opt_key);
        if (opt.mode > mode) continue;

        int cnt = 0;

        if ((type == Preset::TYPE_SLA_MATERIAL || type == Preset::TYPE_PRINTER) && opt_key != "printable_area")
            switch (config->option(opt_key)->type()) {
            case coInts: change_opt_key<ConfigOptionInts>(opt_key, config, cnt); break;
            case coBools: change_opt_key<ConfigOptionBools>(opt_key, config, cnt); break;
            case coFloats: change_opt_key<ConfigOptionFloats>(opt_key, config, cnt); break;
            case coStrings: change_opt_key<ConfigOptionStrings>(opt_key, config, cnt); break;
            case coPercents: change_opt_key<ConfigOptionPercents>(opt_key, config, cnt); break;
            case coPoints: change_opt_key<ConfigOptionPoints>(opt_key, config, cnt); break;
            // BBS
            case coEnums: change_opt_key<ConfigOptionInts>(opt_key, config, cnt); break;
            default: break;
            }

        wxString label = opt.full_label.empty() ? opt.label : opt.full_label;

        std::string key = get_key(opt_key, type);
        if (cnt == 0)
            emplace(key, label);
        else
            for (int i = 0; i < cnt; ++i)
                // ! It's very important to use "#". opt_key#n is a real option key used in GroupAndCategory
                emplace(key + "#" + std::to_string(i), label);
    }
}

// Mark a string using ColorMarkerStart and ColorMarkerEnd symbols
static std::wstring mark_string(const std::wstring &str, const std::vector<uint16_t> &matches, Preset::Type type, PrinterTechnology pt)
{
    std::wstring out;
    out += marker_by_type(type, pt);
    if (matches.empty())
        out += str;
    else {
        out.reserve(str.size() * 2);
        if (matches.front() > 0) out += str.substr(0, matches.front());
        for (size_t i = 0;;) {
            // Find the longest string of successive indices.
            size_t j = i + 1;
            while (j < matches.size() && matches[j] == matches[j - 1] + 1) ++j;
            out += ImGui::ColorMarkerStart;
            out += str.substr(matches[i], matches[j - 1] - matches[i] + 1);
            out += ImGui::ColorMarkerEnd;
            if (j == matches.size()) {
                out += str.substr(matches[j - 1] + 1);
                break;
            }
            out += str.substr(matches[j - 1] + 1, matches[j] - matches[j - 1] - 1);
            i = j;
        }
    }
    return out;
}

bool OptionsSearcher::search() { return search(search_line, true); }

static bool fuzzy_match(const std::wstring &search_pattern, const std::wstring &label, int &out_score, std::vector<uint16_t> &out_matches)
{
    uint16_t matches[fts::max_matches + 1]; // +1 for the stopper
    int      score;
    if (fts::fuzzy_match(search_pattern.c_str(), label.c_str(), score, matches)) {
        size_t cnt = 0;
        for (; matches[cnt] != fts::stopper; ++cnt)
            ;
        out_matches.assign(matches, matches + cnt);
        out_score = score;
        return true;
    } else
        return false;
}

bool OptionsSearcher::search(const std::string &search, bool force /* = false*/, Preset::Type type/* = Preset::TYPE_INVALID*/)
{
    if (search_line == search && search_type == type && !force) return false;

    found.clear();

    bool         full_list = search.empty();
    std::wstring sep       = L" : ";

    auto get_label = [this, &sep](const Option &opt, bool marked = true) {
        std::wstring out;
        if (marked) out += marker_by_type(opt.type, printer_technology);
        const std::wstring *prev = nullptr;
        for (const std::wstring *const s : {view_params.category ? &opt.category_local : nullptr, &opt.group_local, &opt.label_local})
            if (s != nullptr && (prev == nullptr || *prev != *s)) {
                if (out.size() > 2) out += sep;
                out += *s;
                prev = s;
            }
        return out;
    };

    auto get_label_english = [this, &sep](const Option &opt, bool marked = true) {
        std::wstring out;
        if (marked) out += marker_by_type(opt.type, printer_technology);
        const std::wstring *prev = nullptr;
        for (const std::wstring *const s : {view_params.category ? &opt.category : nullptr, &opt.group, &opt.label})
            if (s != nullptr && (prev == nullptr || *prev != *s)) {
                if (out.size() > 2) out += sep;
                out += *s;
                prev = s;
            }
        return out;
    };

    auto get_tooltip = [this, &sep](const Option &opt) {
        return wxString(marker_by_type(opt.type, printer_technology)) + opt.category_local + sep + opt.group_local + sep + opt.label_local;
    };

    auto need_add = [](const std::wstring& string, wchar_t delimiter)->bool {

        function split = [](const std::wstring& s, wchar_t delimiter)-> std::vector<std::wstring> {
            std::vector<std::wstring> tokens;
            boost::split(tokens, s, boost::is_any_of(std::wstring(1, delimiter)));
            return tokens;
        };

        std::vector<std::wstring> result = split(string, delimiter);
        bool is_creality_vendor = GUI::wxGetApp().preset_bundle->is_cx_vendor();
        if (is_creality_vendor && result.size() > 1)
        {
            if (wxString("eng_plate_temp_initial_layer") == result.at(1)
                || wxString("eng_plate_temp") == result.at(1))
            {
                return false;
            }
        }
        else if (result.size() > 1)
        {
            if (wxString("epoxy_resin_plate_temp_initial_layer") == result.at(1)
                || wxString("epoxy_resin_plate_temp") == result.at(1))
            {
                return false;
            }
        }

        return true;
    };

    std::vector<uint16_t> matches, matches2;
    for (size_t i = 0; i < options.size(); i++) {
        const Option &opt = options[i];
        if (full_list) {
            std::string label = into_u8(get_label(opt));
            //all
            wxString str = from_u8(label).Remove(0, 1);
            bool res = need_add(opt.key, L';');
            if (!res)
                continue;

            if (type == Preset::TYPE_INVALID) { 
                found.emplace_back(FoundOption{label, label, boost::nowide::narrow(get_tooltip(opt)), i, 0});
            } else if (type == opt.type){
                found.emplace_back(FoundOption{label, label, boost::nowide::narrow(get_tooltip(opt)), i, 0});
            }
            
            continue;
        }

        std::wstring wsearch = boost::nowide::widen(search);
        boost::trim_left(wsearch);
        std::wstring label         = get_label(opt, false);
        std::wstring label_english = get_label_english(opt, false);
        int          score         = std::numeric_limits<int>::min();
        int          score2;
        matches.clear();
        fuzzy_match(wsearch, label, score, matches);
        // bbs hide the contents in parentheses
        /* if (fuzzy_match(wsearch, opt.key, score2, matches2) && score2 > score) {
             for (fts::pos_type &pos : matches2) pos += label.size() + 1;
             label += L"(" + opt.key + L")";
             append(matches, matches2);
             score = score2;
         }*/
        if (view_params.english && fuzzy_match(wsearch, label_english, score2, matches2) && score2 > score) {
            label   = std::move(label_english);
            matches = std::move(matches2);
            score   = score2;
        }
        if (score > 90 /*std::numeric_limits<int>::min()*/) {
            label = mark_string(label, matches, opt.type, printer_technology);
            //label += L"  [" + std::to_wstring(score) + L"]"; // add score value
            std::string label_u8    = into_u8(label);
            std::string label_plain = label_u8;

#ifdef SUPPORTS_MARKUP
            boost::replace_all(label_plain, std::string(1, char(ImGui::ColorMarkerStart)), "<b>");
            boost::replace_all(label_plain, std::string(1, char(ImGui::ColorMarkerEnd)), "</b>");
#else
            boost::erase_all(label_plain, std::string(1, char(ImGui::ColorMarkerStart)));
            boost::erase_all(label_plain, std::string(1, char(ImGui::ColorMarkerEnd)));
#endif

            bool res = need_add(opt.key, L';');
            if (!res)
                continue;

            if (type == Preset::TYPE_INVALID) {
                found.emplace_back(FoundOption{label_plain, label_u8, boost::nowide::narrow(get_tooltip(opt)), i, score});
            } else if (type == opt.type) {
                found.emplace_back(FoundOption{label_plain, label_u8, boost::nowide::narrow(get_tooltip(opt)), i, score});
            }
            
        }
    }

    if (!full_list) sort_found();

    if (search_line != search) search_line = search;
    if (search_type != type) search_type = type;

    return true;
}

OptionsSearcher::OptionsSearcher() {}

OptionsSearcher::~OptionsSearcher() {}

void OptionsSearcher::init(std::vector<InputInfo> input_values)
{
    options.clear();
    for (auto i : input_values) append_options(i.config, i.type, i.mode);
    sort_options();

    search(search_line, true, search_type);
}

void OptionsSearcher::apply(DynamicPrintConfig *config, Preset::Type type, ConfigOptionMode mode)
{
    if (options.empty()) return;

    options.erase(std::remove_if(options.begin(), options.end(), [type](Option opt) { return opt.type == type; }), options.end());

    append_options(config, type, mode);

    sort_options();

    search(search_line, true, search_type);
}

const Option &OptionsSearcher::get_option(size_t pos_in_filter) const
{
    assert(pos_in_filter != size_t(-1) && found[pos_in_filter].option_idx != size_t(-1));
    return options[found[pos_in_filter].option_idx];
}

const Option &OptionsSearcher::get_option(const std::string &opt_key, Preset::Type type) const
{
    auto it = std::lower_bound(options.begin(), options.end(), Option({boost::nowide::widen(get_key(opt_key, type))}));
    // BBS: return the 0th option when not found in searcher caused by mode difference
    // assert(it != options.end());
    if (it == options.end()) return options[0];

    return options[it - options.begin()];
}

static Option create_option(const std::string &opt_key, const wxString &label, Preset::Type type, const GroupAndCategory &gc)
{
    wxString suffix;
    wxString suffix_local;
    if (gc.category == "Machine limits") {
        //suffix       = opt_key.back() == '1' ? L("Stealth") : L("Normal");
        suffix       = opt_key.back() == '1' ? wxEmptyString : wxEmptyString;
        suffix_local = " " + _(suffix);
        suffix       = " " + suffix;
    }

    wxString category = gc.category;
    if (type == Preset::TYPE_PRINTER && category.Contains("Extruder ")) {
        std::string opt_idx = opt_key.substr(opt_key.find("#") + 1);
        category            = wxString::Format("%s %d", "Extruder", atoi(opt_idx.c_str()) + 1);
    }

    return Option{boost::nowide::widen(get_key(opt_key, type)),
                  type,
                  (label + suffix).ToStdWstring(),
                  (_(label) + suffix_local).ToStdWstring(),
                  gc.group.ToStdWstring(),
                  _(gc.group).ToStdWstring(),
                  gc.category.ToStdWstring(),
                  GUI::Tab::translate_category(category, type).ToStdWstring()};
}

Option OptionsSearcher::get_option(const std::string &opt_key, const wxString &label, Preset::Type type) const
{
    std::string key = get_key(opt_key, type);
    auto        it  = std::lower_bound(options.begin(), options.end(), Option({boost::nowide::widen(key)}));
    // BBS: return the 0th option when not found in searcher caused by mode difference
    if (it == options.end()) return options[0];
    if (it->key == boost::nowide::widen(key)) return options[it - options.begin()];
    if (groups_and_categories.find(key) == groups_and_categories.end()) {
        size_t pos = key.find('#');
        if (pos == std::string::npos) return options[it - options.begin()];

        std::string zero_opt_key = key.substr(0, pos + 1) + "0";

        if (groups_and_categories.find(zero_opt_key) == groups_and_categories.end()) return options[it - options.begin()];

        return create_option(opt_key, label, type, groups_and_categories.at(zero_opt_key));
    }

    const GroupAndCategory &gc = groups_and_categories.at(key);
    if (gc.group.IsEmpty() || gc.category.IsEmpty()) return options[it - options.begin()];

    return create_option(opt_key, label, type, gc);
}

void OptionsSearcher::show_dialog(Preset::Type type, wxWindow *parent, TextInput *input, wxWindow* ssearch_btn)
{
    if (parent == nullptr || input == nullptr) return;
    auto* popup = new SearchDialog(this, type, parent, input, ssearch_btn);
    popup->Popup();
}

void OptionsSearcher::dlg_sys_color_changed()
{
    /*if (search_dialog)
        search_dialog->on_sys_color_changed();*/
}

void OptionsSearcher::dlg_msw_rescale()
{
    if (search_dialog) search_dialog->msw_rescale();
}

void OptionsSearcher::add_key(const std::string &opt_key, Preset::Type type, const wxString &group, const wxString &category)
{
    groups_and_categories[get_key(opt_key, type)] = GroupAndCategory{group, category};
}
//------------------------------------------
//          SearchItem
//------------------------------------------

SearchItem::SearchItem(wxWindow* parent, wxString text, SearchObjectDialog* search_dialog, wxString tooltip)
    : wxWindow(parent, wxID_ANY, wxDefaultPosition, wxSize(parent->GetSize().GetWidth(), 3 * GUI::wxGetApp().em_unit()))
{
    m_search_object_dialog = search_dialog;
    m_text = text;

    this->SetToolTip(tooltip);

    SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
    Bind(wxEVT_ENTER_WINDOW, &SearchItem::on_mouse_enter, this);
    Bind(wxEVT_LEAVE_WINDOW, &SearchItem::on_mouse_leave, this);
    Bind(wxEVT_LEFT_DOWN, &SearchItem::on_mouse_left_down, this);
    Bind(wxEVT_LEFT_UP, &SearchItem::on_mouse_left_up, this);
    Bind(wxEVT_PAINT, &SearchItem::OnPaint, this);
}

wxSize SearchItem::DrawTextString(wxDC &dc, const wxString &text, const wxPoint &pt, bool bold)
{
    if (bold) {
        dc.SetFont(Label::Head_13);
    } else {
        dc.SetFont(Label::Body_13);
    }

    dc.SetBackgroundMode(wxTRANSPARENT);
    dc.SetTextForeground(StateColor::darkModeColorFor(wxColour("#323A3C")));
    dc.DrawText(text, pt);
    return dc.GetTextExtent(text);
}

void SearchItem::OnPaint(wxPaintEvent &event)
{
    wxPaintDC dc(this);
    auto      top  = 5;
    int       left = 20;

    auto bold_pair = std::vector<std::pair<int, int>>();
    
    auto index     = 0;

    auto b_first_list  = std::vector<int>();
    auto b_second_list = std::vector<int>();

    auto position      = 0;
    while ((position = m_text.find("<b>", position)) != wxString::npos) {
        b_first_list.push_back(position);
        position++;
    }

    position = 0;
    while ((position = m_text.find("</b>", position)) != wxString::npos) {
        b_second_list.push_back(position + 3);
        position++;
    }

    if (b_first_list.size() != b_second_list.size()) { return; }

    for (auto i = 0; i < b_first_list.size(); i++) {
        auto pair = std::make_pair(b_first_list[i], b_second_list[i]);
        bold_pair.push_back(pair);
    }

    //DrawTextString(dc, m_text, wxPoint(left, top), false);
    /*if (bold_pair.size() <= 0) {
        DrawTextString(dc, m_text, wxPoint(left, top), false);
    } else {
        auto index = 0;
        for (auto i = 0; i < bold_pair.size(); i++) { DrawTextString(dc, m_text.SubString(index, bold_pair[i].second), wxPoint(left, top), true); }
    }*/
    auto str = wxString("");
    for (auto c = 0; c < m_text.length(); c++) {
        str = m_text[c];

        auto inset = false;
        auto pair_index = 0;
        for (auto o = 0; o < bold_pair.size(); o++) {
            if (c >= bold_pair[o].first && c <= bold_pair[o].second) { 
                pair_index = o;
                inset = true;
                break;
            }
        }

        if (!inset) { 
            left += DrawTextString(dc, str, wxPoint(left, top), false).GetWidth();
        } else {
            //str = str.erase(bold_pair[pair_index].first, 3);
            //str = str.erase(bold_pair[pair_index].second, 4);
            if (c - bold_pair[pair_index].first >= 3 && bold_pair[pair_index].second - c > 3) { 
                left += DrawTextString(dc, str, wxPoint(left, top), true).GetWidth();
            }
        }
    }
}

void SearchItem::on_mouse_enter(wxMouseEvent &evt)
{
    SetBackgroundColour(StateColor::darkModeColorFor(wxColour(238, 238, 238)));
    Refresh();
}

void SearchItem::on_mouse_leave(wxMouseEvent &evt)
{
    SetBackgroundColour(StateColor::darkModeColorFor(wxColour(255, 255, 255)));
    Refresh();
}

void SearchItem::on_mouse_left_down(wxMouseEvent &evt)
{
    SetBackgroundColour(StateColor::darkModeColorFor(wxColour(228, 228, 228)));
    Refresh();
}

void SearchItem::on_mouse_left_up(wxMouseEvent &evt)
{

    if (m_search_object_dialog) {
        m_search_object_dialog->Dismiss();
        wxCommandEvent event(wxCUSTOMEVT_JUMP_TO_OBJECT);
        event.SetClientData(m_item);
        wxPostEvent(GUI::wxGetApp().plater(), event);
    }
}

//------------------------------------------
//          SearchDialog
//------------------------------------------

static const std::map<const char, int> icon_idxs = {
    {ImGui::PrintIconMarker, 0}, {ImGui::PrinterIconMarker, 1}, {ImGui::PrinterSlaIconMarker, 2}, {ImGui::FilamentIconMarker, 3}, {ImGui::MaterialIconMarker, 4},
};

namespace popup_style = GUI::PopupListStyle;

SearchDialog::SearchDialog(OptionsSearcher* searcher, Preset::Type type, wxWindow* parent,
                           TextInput* input, wxWindow* search_btn)
    : PopupWindow(parent, wxBORDER_NONE | wxPU_CONTAINS_CONTROLS),
      m_searcher(searcher), m_search_type(type), m_trigger(input),
      m_input(input->GetTextCtrl()),
      m_anchor(search_btn && search_btn->IsShownOnScreen() ? search_btn : input->GetParent())
{
    SetFont(popup_style::ListFont(*input, m_input->GetFont()));
    SetBackgroundStyle(wxBG_STYLE_PAINT);
#ifdef __WXGTK__
    m_popup_input = new TextInput(this, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, wxDefaultSize, 0);
    m_popup_input->GetTextCtrl()->SetFont(GetFont());
    m_input = m_popup_input->GetTextCtrl();
#endif
    m_input->Bind(wxEVT_TEXT, &SearchDialog::OnInputText, this);
    Bind(wxEVT_PAINT, &SearchDialog::paint, this);
    Bind(wxEVT_MOTION, [this](wxMouseEvent& event) {
        if (m_thumb_grab >= 0) {
            const auto view = popup_style::Viewport(*this, GetClientSize(), header_height());
            const auto bar = popup_style::ScrollbarRects(*this, view, content_height(), m_scroll);
            set_scroll(popup_style::ScrollForThumb(bar, content_height(), event.GetY() - m_thumb_grab));
            return;
        }
        const int hover = item_at(event.GetPosition());
        if (m_hover != hover) {
            m_hover = hover;
            Refresh(false);
        }
    });
    Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent&) {
        m_hover = -1;
        Refresh(false);
    });
    Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& event) {
        const auto view = popup_style::Viewport(*this, GetClientSize(), header_height());
        const auto bar = popup_style::ScrollbarRects(*this, view, content_height(), m_scroll);
        if (!bar.track.IsEmpty() && bar.track.Contains(event.GetPosition())) {
            m_thumb_grab = bar.thumb.Contains(event.GetPosition()) ? event.GetY() - bar.thumb.y : bar.thumb.height / 2;
            m_hover = -1;
            set_scroll(popup_style::ScrollForThumb(bar, content_height(), event.GetY() - m_thumb_grab));
            if (!HasCapture())
                CaptureMouse();
        } else {
            m_pressed = m_hover = item_at(event.GetPosition());
        }
        Refresh(false);
    });
    Bind(wxEVT_LEFT_UP, [this](wxMouseEvent& event) {
        if (m_thumb_grab >= 0) {
            m_thumb_grab = -1;
            if (HasCapture())
                ReleaseMouse();
            Refresh(false);
            return;
        }
        const int index = item_at(event.GetPosition());
        const bool select = index >= 0 && index == m_pressed;
        m_pressed = -1;
        if (!select) {
            Refresh(false);
            return;
        }
        wxCommandEvent jump(wxCUSTOMEVT_JUMP_TO_OPTION);
        jump.SetInt(index);
        Die();
        wxPostEvent(GUI::wxGetApp().plater(), jump);
    });
    Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent&) {
        m_thumb_grab = m_pressed = m_hover = -1;
        Refresh(false);
    });
    Bind(wxEVT_MOUSEWHEEL, [this](wxMouseEvent& event) {
        if (event.GetWheelAxis() == wxMOUSE_WHEEL_VERTICAL)
            set_scroll(m_scroll - event.GetWheelRotation());
    });
    GUI::wxGetApp().UpdateDarkUIWin(this);
#ifdef __WXMSW__
    const HWND hwnd = GetHandle();
    ::SetWindowLongPtr(hwnd, GWL_EXSTYLE, ::GetWindowLongPtr(hwnd, GWL_EXSTYLE) | WS_EX_NOACTIVATE);
    m_layered = popup_style::EnableRoundedPopup(*this, true);
    wxEvtHandler::AddFilter(this);
    Bind(wxEVT_SHOW, [this](wxShowEvent& event) {
        if (!event.IsShown())
            m_light_shadow.Hide();
        event.Skip();
    });
#elif defined(__WXOSX__)
    GUI::set_panel_key_only_if_needed(GetHandle());
    wxEvtHandler::AddFilter(this);
#endif
}

SearchDialog::~SearchDialog()
{
#if defined(__WXMSW__) || defined(__WXOSX__)
    wxEvtHandler::RemoveFilter(this);
#endif
    detach_input();
}

void SearchDialog::Popup(wxWindow*)
{
    const wxString query = m_trigger->GetTextCtrl()->GetValue();
    if (m_popup_input) {
        m_input->ChangeValue(query);
        m_input->SetInsertionPointEnd();
    }
    m_searcher->search(into_u8(query), true, m_search_type);
    update_list();
#ifdef __WXGTK__
    if (m_anchor)
        m_anchor->Hide();
#endif
#ifdef __WXMSW__
    // Native transient popups activate on show and dismiss when the editor
    // takes focus back. The result list must leave focus in the search field.
    m_input->SetFocus();
    wxWindowBase::Show(true);
    ::ShowWindow(GetHandle(), SW_SHOWNOACTIVATE);
    if (m_layered)
        present_layered();
    else
        m_light_shadow.Sync(*this, FromDIP(popup_style::frame_radius));
#elif defined(__WXOSX__)
    // Cocoa shows the list without activation. The transient Popup() would
    // capture clicks in the editor and dismiss the list on ordinary characters.
    wxPopupWindow::Show(true);
    m_input->SetFocus();
#else
    PopupWindow::Popup(m_input.get());
    m_input->SetFocus();
#endif
}

#ifdef __WXMSW__
void SearchDialog::Refresh(bool erase_background, const wxRect* rect)
{
    if (!m_layered) {
        PopupWindow::Refresh(erase_background, rect);
        return;
    }
    if (IsShown() && !m_repaint_pending) {
        m_repaint_pending = true;
        CallAfter([this] {
            m_repaint_pending = false;
            if (m_layered && IsShown() && !m_finished && !IsBeingDeleted())
                present_layered();
        });
    }
}

void SearchDialog::present_layered()
{
    const int radius = FromDIP(popup_style::frame_radius);
    if (!popup_style::PresentRoundedPopup(*this, radius, [this](wxDC& dc) { render(dc, true); })) {
        popup_style::EnableRoundedPopup(*this, false);
        m_layered = false;
        popup_style::Shape(*this, radius);
        Refresh(false);
        Update();
    }
    m_light_shadow.Sync(*this, radius);
}

WXLRESULT SearchDialog::MSWWindowProc(WXUINT message, WXWPARAM wparam, WXLPARAM lparam)
{
    if (message == WM_MOUSEACTIVATE)
        return MA_NOACTIVATE;
    return PopupWindow::MSWWindowProc(message, wparam, lparam);
}
#endif

#if defined(__WXMSW__) || defined(__WXOSX__)
int SearchDialog::FilterEvent(wxEvent& event)
{
    if (m_finished || !IsShown() || !m_anchor)
        return Event_Skip;

    const auto type = event.GetEventType();
    auto* source = event.GetEventObject();
    auto* owner = wxGetTopLevelParent(m_anchor.get());
    if (source == m_input.get() && type == wxEVT_MOUSEWHEEL && GetScreenRect().Contains(wxGetMousePosition())) {
        const auto& wheel = static_cast<const wxMouseEvent&>(event);
        if (wheel.GetWheelAxis() == wxMOUSE_WHEEL_VERTICAL) {
            set_scroll(m_scroll - wheel.GetWheelRotation());
            return Event_Processed;
        }
    }

    bool dismiss = false;
    if (type == wxEVT_LEFT_DOWN || type == wxEVT_RIGHT_DOWN || type == wxEVT_MIDDLE_DOWN) {
#ifdef __WXOSX__
        // Hit-test the original click even if the pointer has moved since.
        auto* window = dynamic_cast<wxWindow*>(source);
        const auto pos = window ? window->ClientToScreen(static_cast<const wxMouseEvent&>(event).GetPosition())
                                : wxGetMousePosition();
#else
        const auto pos = wxGetMousePosition();
#endif
        dismiss = !GetScreenRect().Contains(pos) && !m_anchor->GetScreenRect().Contains(pos);
    } else if (type == wxEVT_ACTIVATE && source == owner) {
        dismiss = !static_cast<const wxActivateEvent&>(event).GetActive();
    } else if (type == wxEVT_SHOW && (source == owner || source == m_anchor.get())) {
        dismiss = !static_cast<const wxShowEvent&>(event).IsShown();
    } else if (type == wxEVT_KILL_FOCUS && source == m_input.get()) {
        // A native IME candidate window may have no wxWindow counterpart.
        dismiss = static_cast<const wxFocusEvent&>(event).GetWindow() != nullptr;
    } else if (type == wxEVT_CHAR_HOOK && source == m_input.get() &&
               static_cast<const wxKeyEvent&>(event).GetKeyCode() == WXK_ESCAPE) {
#ifdef __WXOSX__
        // Let the input method cancel its composition first.
        if (m_input && GUI::text_input_has_marked_text(m_input->GetHandle()))
            return Event_Skip;
#endif
        CallAfter(&SearchDialog::Die);
        return Event_Processed;
    }

    if (dismiss)
        CallAfter(&SearchDialog::Die);
    return Event_Skip;
}
#endif

void SearchDialog::detach_input()
{
    if (m_input)
        m_input->Unbind(wxEVT_TEXT, &SearchDialog::OnInputText, this);
}

void SearchDialog::OnDismiss()
{
    if (m_finished)
        return;
    m_finished = true;
#ifdef __WXOSX__
    // Dismissal can precede mouse-up while dragging the scrollbar.
    if (HasCapture())
        ReleaseMouse();
#endif
    detach_input();
    if (m_trigger) {
        wxCommandEvent event(wxCUSTOMEVT_EXIT_SEARCH);
        wxPostEvent(m_trigger.get(), event);
    }
    Destroy();
}

void SearchDialog::Die()
{
    if (m_finished)
        return;
    PopupWindow::Dismiss();
    OnDismiss();
}

void SearchDialog::OnInputText(wxCommandEvent&)
{
    const wxString query = m_input->GetValue();
    if (m_popup_input && m_trigger)
        m_trigger->GetTextCtrl()->ChangeValue(query);
    m_searcher->search(into_u8(query), true, m_search_type);
    update_list();
}

int SearchDialog::header_height() const { return m_popup_input ? FromDIP(30 + popup_style::outer_inset) : 0; }

int SearchDialog::row_height() const
{
    return std::max(FromDIP(popup_style::minimum_row_height), GetCharHeight() + FromDIP(8));
}

int SearchDialog::content_height() const { return int(m_results.size()) * row_height(); }

int SearchDialog::item_at(const wxPoint& point) const
{
    const auto view = popup_style::Viewport(*this, GetClientSize(), header_height());
    const auto bar = popup_style::ScrollbarRects(*this, view, content_height(), m_scroll);
    if (!popup_style::RowBounds(*this, view, bar).Contains(point))
        return -1;
    const int index = (point.y - view.y + m_scroll) / row_height();
    return index >= 0 && index < int(m_results.size()) ? index : -1;
}

void SearchDialog::set_scroll(int offset)
{
    const auto view = popup_style::Viewport(*this, GetClientSize(), header_height());
    offset = std::clamp(offset, 0, std::max(0, content_height() - view.height));
    if (offset != m_scroll) {
        m_scroll = offset;
        m_pressed = -1;
        m_hover = m_thumb_grab >= 0 ? -1 : item_at(ScreenToClient(wxGetMousePosition()));
        Refresh(false);
    }
}

void SearchDialog::msw_rescale() { update_list(); }

void SearchDialog::update_list()
{
    if (!m_anchor)
        return;
    m_results.clear();
    const wxFont font = popup_style::ListFont(*m_anchor.get(), m_trigger ? m_trigger->GetTextCtrl()->GetFont() : GetFont());
    if (GetFont() != font) {
        SetFont(font);
        if (m_popup_input)
            m_popup_input->GetTextCtrl()->SetFont(font);
    }
    wxClientDC measure(m_anchor.get());
    auto bold = GetFont().Bold();
    measure.SetFont(bold);
    const wxRect anchor = m_anchor->GetScreenRect();
    int preferred_width = anchor.width;
    const auto& results = m_searcher->found_options();
    m_results.reserve(results.size());
    for (const FoundOption& item : results) {
        wxString label = from_u8(item.label).Mid(1);
        m_results.push_back(label);
        label.Replace("<b>", "");
        label.Replace("</b>", "");
        const int text_width = measure.GetTextExtent(label).x;
        preferred_width = std::max(preferred_width, text_width + 2 * FromDIP(popup_style::outer_inset + popup_style::text_inset));
    }

    const int display = wxDisplay::GetFromPoint(anchor.GetTopLeft());
    const wxRect screen = wxDisplay(display == wxNOT_FOUND ? 0u : static_cast<unsigned>(display)).GetClientArea();
    const int inset = FromDIP(popup_style::outer_inset);
    const int gap = FromDIP(popup_style::anchor_gap);
    const int desired_rows = std::clamp(int(m_results.size()), 1, 13);
    const int desired_height = 2 * inset + header_height() + desired_rows * row_height();
    const int below_y = m_popup_input ? anchor.y : anchor.GetBottom() + 1 + gap;
    const int below = screen.GetBottom() + 1 - below_y;
    const int above = anchor.y - gap - screen.y;
    const bool open_up = below < desired_height && above > below;
    const int height = std::min(desired_height, std::max(1, open_up ? above : below));
    if (content_height() > height - 2 * inset - header_height())
        preferred_width += FromDIP(popup_style::scrollbar_width + popup_style::scrollbar_gap);
    const int width = std::min(preferred_width, screen.width);
    const int x = std::clamp(anchor.x, screen.x, screen.GetRight() + 1 - width);
    const int y = open_up ? anchor.y - gap - height : below_y;
    SetSize(x, y, width, height);
#ifdef __WXOSX__
    popup_style::Shape(*this, FromDIP(popup_style::frame_radius));
#elif defined(__WXMSW__)
    if (!m_layered) {
        const int radius = FromDIP(popup_style::frame_radius);
        popup_style::Shape(*this, radius);
        if (IsShown())
            m_light_shadow.Sync(*this, radius);
    }
#endif
    if (m_popup_input)
        m_popup_input->SetSize(inset, inset, std::max(1, width - 2 * inset), FromDIP(30));
    m_scroll = 0;
    m_pressed = -1;
    m_hover = IsShown() ? item_at(ScreenToClient(wxGetMousePosition())) : -1;
    Refresh(false);
}

static void paint_search_label(wxDC& dc, const wxString& label, const wxRect& bounds, const wxFont& font)
{
    // Preserve the fuzzy-match emphasis and clip the result to its text column.
    wxDCClipper clip(dc, bounds);
    const wxFont bold = font.Bold();
    bool emphasized = false;
    int x = bounds.x;
    size_t start = 0;
    while (start < label.length() && x <= bounds.GetRight()) {
        const wxString tag = emphasized ? "</b>" : "<b>";
        const size_t next = label.find(tag, start);
        wxString text = label.Mid(start, next == wxString::npos ? wxString::npos : next - start);
        dc.SetFont(emphasized ? bold : font);
        const int available = bounds.GetRight() + 1 - x;
        const auto size = dc.GetTextExtent(text);
        if (size.x > available)
            text = wxControl::Ellipsize(text, dc, wxELLIPSIZE_END, available);
        dc.DrawText(text, x, bounds.y + (bounds.height - size.y) / 2);
        if (next == wxString::npos || size.x >= available)
            break;
        start = next + tag.length();
        x += size.x;
        emphasized = !emphasized;
    }
}

void SearchDialog::paint(wxPaintEvent&)
{
#ifdef __WXMSW__
    if (m_layered) {
        wxPaintDC dc(this);
        return;
    }
#endif
    wxAutoBufferedPaintDC dc(this);
    render(dc);
}

void SearchDialog::render(wxDC& dc, bool composite_corners)
{
    popup_style::PaintFrame(dc, *this, *this, FromDIP(popup_style::frame_radius),
        wxNullColour, wxNullColour, composite_corners);
    const auto view = popup_style::Viewport(*this, GetClientSize(), header_height());
    const auto bar = popup_style::ScrollbarRects(*this, view, content_height(), m_scroll);
    popup_style::PaintThumb(dc, bar.thumb);
    const auto rows = popup_style::RowBounds(*this, view, bar);
    if (rows.IsEmpty())
        return;

    wxDCClipper clip(dc, rows);
    dc.SetTextForeground(popup_style::TextColour());
    dc.SetBackgroundMode(wxTRANSPARENT);
    const int height = row_height();
    for (int i = m_scroll / height; i < int(m_results.size()); ++i) {
        const int y = rows.y + i * height - m_scroll;
        if (y > rows.GetBottom())
            break;
        const wxRect row(rows.x, y, rows.width, height);
        if (i == m_hover)
            popup_style::PaintRow(dc, *this, row, popup_style::HoverColour(i == m_pressed));
        const wxRect text = wxRect(row).Deflate(FromDIP(popup_style::text_inset), 0);
        if (!text.IsEmpty())
            paint_search_label(dc, m_results[i], text, GetFont());
    }
}

// ----------------------------------------------------------------------------
// SearchListModel
// ----------------------------------------------------------------------------

SearchListModel::SearchListModel(wxWindow *parent) : wxDataViewVirtualListModel(0)
{
    int icon_id = 0;
    for (const std::string &icon : {"cog", "printer", "printer", "spool", "blank_16"}) m_icon[icon_id++] = ScalableBitmap(parent, icon);
}

void SearchListModel::Clear()
{
    m_values.clear();
    Reset(0);
}

void SearchListModel::Prepend(const std::string &label)
{
    const char icon_c   = label.at(0);
    int        icon_idx = icon_idxs.at(icon_c);
    wxString   str      = from_u8(label).Remove(0, 1);

    m_values.emplace_back(str, icon_idx);

    RowPrepended();
}

void SearchListModel::msw_rescale()
{
    for (ScalableBitmap &bmp : m_icon) bmp.msw_rescale();
}

wxString SearchListModel::GetColumnType(unsigned int col) const
{
    if (col == colIcon) return "wxBitmap";
    return "string";
}

void SearchListModel::GetValueByRow(wxVariant &variant, unsigned int row, unsigned int col) const
{
    switch (col) {
    case colIcon: variant << m_icon[m_values[row].second].bmp(); break;
    case colMarkedText: variant = m_values[row].first; break;
    case colMax: wxFAIL_MSG("invalid column");
    default: break;
    }
}

SearchObjectDialog::SearchObjectDialog(GUI::ObjectList* object_list, wxWindow* parent)
    : PopupWindow(parent, wxBORDER_NONE|wxPU_CONTAINS_CONTROLS), m_object_list(object_list)
{
    Freeze();
    SetBackgroundColour(wxColour(238, 238, 238));

    em = GUI::wxGetApp().em_unit();

    m_text_color = wxColour(38, 46, 48);
    m_bg_color = wxColour(255, 255, 255);
    m_thumb_color = wxColour(196, 196, 196);

    SetFont(Label::Body_13);
    SetSizeHints(wxDefaultSize, wxDefaultSize);

    m_sizer_border = new wxBoxSizer(wxVERTICAL);
    m_sizer_main = new wxBoxSizer(wxVERTICAL);
    m_sizer_body = new wxBoxSizer(wxVERTICAL);

    // border
    m_border_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxSize(POPUP_WIDTH * em, POPUP_HEIGHT * em), wxTAB_TRAVERSAL);
    m_border_panel->SetBackgroundColour(m_bg_color);

    // client
    m_client_panel = new wxPanel(m_border_panel, wxID_ANY, wxDefaultPosition, wxSize(POPUP_WIDTH * em, POPUP_HEIGHT * em), wxTAB_TRAVERSAL);
    m_client_panel->SetBackgroundColour(m_bg_color);

    // scroll window
    m_scrolledWindow = new ScrolledWindow(m_client_panel, wxID_ANY, wxDefaultPosition, wxSize(POPUP_WIDTH * em - (em + em / 2), POPUP_HEIGHT * em), wxVSCROLL, 6, 6);
    m_scrolledWindow->SetMarginColor(m_bg_color);
    m_scrolledWindow->SetScrollbarColor(m_thumb_color);
    m_scrolledWindow->SetBackgroundColour(m_bg_color);
    auto m_listsizer = new wxBoxSizer(wxVERTICAL);
    auto m_listPanel = new wxWindow(m_scrolledWindow->GetPanel(), -1);
    m_listPanel->SetBackgroundColour(m_bg_color);
    m_listPanel->SetSize(wxSize(m_scrolledWindow->GetSize().GetWidth(), -1));

    m_listPanel->SetSizer(m_listsizer);
    m_listPanel->Fit();
    m_scrolledWindow->SetScrollbars(1, 1, 0, m_listPanel->GetSize().GetHeight());

    m_sizer_body->Add(m_scrolledWindow, 0, wxEXPAND | wxALL, em);

    m_client_panel->SetSizer(m_sizer_body);
    m_client_panel->Layout();
    m_sizer_body->Fit(m_client_panel);
    m_sizer_main->Add(m_client_panel, 1, wxEXPAND, 0);

    m_border_panel->SetSizer(m_sizer_main);
    m_border_panel->Layout();
    m_sizer_border->Add(m_border_panel, 1, wxEXPAND | wxALL, 1);

    SetSizer(m_sizer_border);
    Layout();
    m_sizer_border->Fit(this);
    Thaw();

    GUI::wxGetApp().UpdateDarkUIWin(this);
}

SearchObjectDialog::~SearchObjectDialog() {}

void SearchObjectDialog::Popup(wxPoint position /*= wxDefaultPosition*/)
{
    update_list();
    PopupWindow::Popup();
}

void SearchObjectDialog::Dismiss()
{
    auto focus_window = this->GetParent()->HasFocus();
    if (!focus_window)
        PopupWindow::Dismiss();
}

void SearchObjectDialog::update_list()
{
#ifndef __WXGTK__
    Freeze();
#endif
    m_scrolledWindow->Destroy();

    m_scrolledWindow = new ScrolledWindow(m_client_panel, wxID_ANY, wxDefaultPosition, wxSize(POPUP_WIDTH * em - (em + em / 2), POPUP_HEIGHT * em - em), wxVSCROLL, 6, 6);
    m_scrolledWindow->SetMarginColor(StateColor::darkModeColorFor(m_bg_color));
    m_scrolledWindow->SetScrollbarColor(StateColor::darkModeColorFor(m_thumb_color));
    m_scrolledWindow->SetBackgroundColour(StateColor::darkModeColorFor(m_bg_color));

    auto m_listsizer = new wxBoxSizer(wxVERTICAL);
    auto m_listPanel = new wxWindow(m_scrolledWindow->GetPanel(), -1);
    m_listPanel->SetBackgroundColour(StateColor::darkModeColorFor(m_bg_color));
    m_listPanel->SetSize(wxSize(m_scrolledWindow->GetSize().GetWidth(), -1));

    const std::vector<std::tuple<GUI::ObjectDataViewModelNode*, wxString, wxString>>& found = m_object_list->GetModel()->get_found_list();
    for (const auto& [model_node, name, tip] : found) {
        auto* item = new SearchItem(m_listPanel, name, this, tip);
        item->m_item = model_node;
        m_listsizer->Add(item, 0, wxEXPAND, 0);
    }

    m_listPanel->SetSizer(m_listsizer);
    m_listPanel->Fit();
    m_scrolledWindow->SetScrollbars(1, 1, 0, m_listPanel->GetSize().GetHeight());

    m_sizer_body->Add(m_scrolledWindow, 0, wxEXPAND | wxALL, em);
    m_sizer_body->Fit(m_client_panel);
    m_sizer_body->Layout();
#ifndef __WXGTK__
    Thaw();
#endif
}

} // namespace Search

} // namespace Slic3r
