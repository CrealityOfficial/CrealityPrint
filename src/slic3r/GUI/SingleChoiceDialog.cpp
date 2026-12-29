#include "SingleChoiceDialog.hpp"
#include "Widgets/DialogScroll.hpp"

#include "GUI_App.hpp"
#include "MainFrame.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/Label.hpp"
#include <algorithm>
#include <wx/scrolwin.h>
#include <wx/sizer.h>

namespace Slic3r::GUI {

SingleChoiceDialog::SingleChoiceDialog(const wxString& message, const wxString& caption, const wxArrayString& choices,
                                       int initial_selection, wxWindow* parent)
    : StyledInputDialog(parent ? parent : static_cast<wxWindow*>(wxGetApp().mainframe), caption, message)
{
    m_choices = new ComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, FromDIP(wxSize(340, 30)), 0, nullptr, wxCB_READONLY);
    for (const auto& choice : choices)
        m_choices->Append(choice);
    if (!choices.empty())
        m_choices->SetSelection(initial_selection >= 0 && size_t(initial_selection) < choices.size() ? initial_selection : 0);
    SetInput(*m_choices)->Enable(!choices.empty());
}

int SingleChoiceDialog::GetSingleChoiceIndex()
{
    return ShowModal() == wxID_OK ? m_choices->GetSelection() : wxNOT_FOUND;
}

MultiChoiceDialog::MultiChoiceDialog(wxWindow* parent, const wxString& message, const wxString& title,
                                     const wxArrayString& choices)
    : StyledInputDialog(parent, title, message)
{
    auto* list = new DialogStyle::ScrollView(this, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                      wxBORDER_NONE | wxHSCROLL | wxVSCROLL | wxTAB_TRAVERSAL);
    list->SetBackgroundColour(DialogStyle::Sidebar());
    list->SetScrollRate(FromDIP(10), FromDIP(12));
    auto* rows = new wxBoxSizer(wxVERTICAL);
    m_choices.reserve(choices.size());
    for (const auto& label : choices) {
        auto* option = new CheckBox(list);
        option->SetFont(::Label::Body_14);
        option->SetLabel(label);
        option->SetParameterSwitch();
        rows->Add(option, 0, wxALL, FromDIP(7));
        m_choices.push_back(option);
    }
    list->SetSizer(rows);
    const wxSize size = rows->GetMinSize() + FromDIP(wxSize(20, 16));
    list->SetMinSize(wxSize(std::clamp(size.x, FromDIP(360), FromDIP(560)),
                            std::clamp(size.y, FromDIP(60), FromDIP(300))));
    list->FitInside();
    SetInput(*list);
}

void MultiChoiceDialog::SetSelections(const wxArrayInt& selections)
{
    for (auto* choice : m_choices)
        choice->SetValue(false);
    for (int index : selections)
        if (index >= 0 && size_t(index) < m_choices.size())
            m_choices[index]->SetValue(true);
}

wxArrayInt MultiChoiceDialog::GetSelections() const
{
    wxArrayInt selections;
    for (size_t i = 0; i < m_choices.size(); ++i)
        if (m_choices[i]->GetValue())
            selections.Add(int(i));
    return selections;
}

} // namespace Slic3r::GUI
