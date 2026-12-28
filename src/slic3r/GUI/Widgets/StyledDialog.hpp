#pragma once

#include "../GUI_Utils.hpp"

class wxStaticText;
class wxTextCtrl;
class ProgressBar;

namespace Slic3r::GUI {

namespace DialogStyle {
// Use the primary action face only while the button is checked.
void StyleToggleAction(Button& button);
}

class StyledDialog : public DPIDialog
{
public:
    StyledDialog(wxWindow* parent, wxWindowID id, const wxString& title,
                 const wxPoint& pos, const wxSize& size, long style);
};

class StyledInputDialog : public StyledDialog
{
protected:
    StyledInputDialog(wxWindow* parent, const wxString& title, const wxString& message);
    Button* SetInput(wxWindow& control);
    void on_dpi_changed(const wxRect&) override;

private:
    wxBoxSizer* m_layout;
};

class StyledTextEntryDialog final : public StyledInputDialog
{
public:
    StyledTextEntryDialog(wxWindow* parent, const wxString& message, const wxString& title,
                          const wxString& initial, bool multiline = false);
    wxString GetValue() const;

private:
    wxTextCtrl* m_text;
};

class StyledProgressDialog final : public StyledDialog
{
public:
    enum class Mode { Rebuild, FileImport, ModifierImport };
    StyledProgressDialog(wxWindow* parent, const wxString& title, Mode mode);
    ~StyledProgressDialog() override;
    bool SetProgress(int value, const wxString& message = wxEmptyString);
    bool WasCancelled() const { return m_cancelled; }
    void CancelForExit();

private:
    void Cancel();
    void FitContent();
    void on_dpi_changed(const wxRect&) override;

    const Mode m_mode;
    wxStaticText* m_message;
    ::ProgressBar* m_bar;
    Button* m_cancel = nullptr;
    wxString m_full_message;
    bool m_cancelled = false;
    bool m_finished = false;
};

} // namespace Slic3r::GUI
