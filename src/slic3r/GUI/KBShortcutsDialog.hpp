#ifndef slic3r_GUI_KBShortcutsDialog_hpp_
#define slic3r_GUI_KBShortcutsDialog_hpp_

#include <wx/wx.h>
#include "Widgets/StyledDialog.hpp"
#include <map>
#include <vector>

#include "GUI_Utils.hpp"
#include "wxExtensions.hpp"
#include <wx/simplebook.h>

namespace Slic3r {
namespace GUI {

wxDECLARE_EVENT(EVT_MOUSE_SCHEME_CHANGED, wxCommandEvent);
class SelectableCard;
class KBShortcutsDialog : public StyledDialog
{
    typedef std::pair<std::string, std::string> Shortcut;
    typedef std::vector<Shortcut> Shortcuts;
    typedef std::pair<std::pair<wxString, wxString>, Shortcuts> ShortcutsItem;
    typedef std::vector<ShortcutsItem> ShortcutsVec;

public:
    KBShortcutsDialog();

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override;

private:
    struct NavigationRow {
        wxWindow* panel;
        wxStaticText* label;
    };

    wxWindow* create_button(const wxString& text);
    void select_tab(size_t index);
    void fill_shortcuts();
    wxPanel* create_page(wxWindow* parent, const ShortcutsItem& shortcuts, const wxFont& font, const wxFont& bold_font);
    void create_mouse_scheme_cards(wxWindow* parent);
    void select_scheme(bool choose_a);

    ShortcutsVec m_full_shortcuts;
    std::vector<NavigationRow> m_navigation;
    wxPanel* m_panel_selects = nullptr;
    wxSimplebook* m_simplebook = nullptr;
    SelectableCard* m_card_scheme_a = nullptr;
    SelectableCard* m_card_scheme_b = nullptr;
};

} // namespace GUI
} // namespace Slic3r

#endif
