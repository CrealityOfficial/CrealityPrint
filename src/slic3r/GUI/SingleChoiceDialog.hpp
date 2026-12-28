#pragma once

#include "Widgets/StyledDialog.hpp"
#include "Widgets/ComboBox.hpp"

#include <vector>

class CheckBox;

namespace Slic3r::GUI {

class SingleChoiceDialog : public StyledInputDialog
{
public:
    SingleChoiceDialog(const wxString& message, const wxString& caption, const wxArrayString& choices,
                       int initial_selection, wxWindow* parent = nullptr);
    int GetSingleChoiceIndex();
    ComboBox* GetTypeComboBox() { return m_choices; }

private:
    ComboBox* m_choices;
};

class MultiChoiceDialog : public StyledInputDialog
{
public:
    MultiChoiceDialog(wxWindow* parent, const wxString& message, const wxString& title, const wxArrayString& choices);
    void SetSelections(const wxArrayInt& selections);
    wxArrayInt GetSelections() const;

private:
    std::vector<CheckBox*> m_choices;
};

} // namespace Slic3r::GUI
