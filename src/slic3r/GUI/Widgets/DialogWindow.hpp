#pragma once

#include <wx/dialog.h>
#include <wx/weakref.h>
#include <memory>

class Button;
class wxDC;
class wxBoxSizer;
class wxPanel;

namespace Slic3r::GUI {

class PresetDialogOutline;

namespace DialogStyle {
inline constexpr int header_height_dip = 40;
inline constexpr int footer_height_dip = 36;
inline constexpr int preset_header_height_dip = 54;
inline constexpr int preset_footer_height_dip = 50;

wxColour Surface();
wxColour Sidebar();
wxColour Chrome();
wxColour Divider();
wxColour Text();
wxColour SelectedRow();
bool IsStyled(const wxWindow* window);
void PaintChrome(wxDC& dc, const wxRect& rect);
void PaintControlBackground(wxDC& dc, wxWindow& control);
// Apply the standard palette and text actions once the controls exist.
void StyleContent(wxWindow& root);
void StyleFooter(wxPanel& panel);
void SetFooterActions(wxPanel& panel, wxBoxSizer* actions, int inset_dip = 0);
void StyleAction(Button& button, bool primary = false);
}

// App-owned dialogs share one frame and palette. Native file, colour and
// other platform pickers retain their own window implementations.
class DialogWindow : public wxDialog
{
public:
    using wxDialog::wxDialog;
    DialogWindow() = default;
    ~DialogWindow() override;

    void SetTitle(const wxString& title) override;
    bool Show(bool show = true) override;

protected:
    void InitDialogFrame(long style);
    // Anchored popups supply their own content and have no caption or footer.
    void InitPopupFrame();
    // Only the title font varies. All standard dialogs share the same bar heights.
    enum class HeaderSize { Standard, Compact };

    void SetDialogContentSizer(wxSizer* content, bool footer_chrome = false,
                               HeaderSize header_size = HeaderSize::Standard);
    // Adds the standard cancel action. The caller handles confirmation and validation.
    Button* AddConfirmFooter(wxSizer& layout, const wxString& confirm_label, bool compact = false);
    void RefreshDialogChrome();
    void SetDialogBottomLeftColour(const wxColour& colour);

private:
    void PrepareDialog();
    bool m_dialog_prepared = false;

#ifdef __WXMSW__
protected:
    WXLRESULT MSWWindowProc(WXUINT message, WXWPARAM wparam, WXLPARAM lparam) override;

private:
    int HitTestFrame(const wxPoint& point) const;
    void SyncOutline();
    void UpdateHeaderSize();

    std::shared_ptr<PresetDialogOutline> m_dialog_outline;
    wxWeakRef<wxPanel> m_dialog_header;
    wxWeakRef<Button> m_dialog_close;
    long m_caption_buttons = 0;
    HeaderSize m_header_size = HeaderSize::Standard;
    wxSize m_fallback_size;
    int m_fallback_radius = 0;
#endif
};

// Same flag-based return values as wxMessageBox, distinct from wxID_*.
int show_dialog_message(const wxString& message, const wxString& caption = wxEmptyString,
                        long style = wxOK | wxCENTRE, wxWindow* parent = nullptr,
                        int x = wxDefaultCoord, int y = wxDefaultCoord);

} // namespace Slic3r::GUI
