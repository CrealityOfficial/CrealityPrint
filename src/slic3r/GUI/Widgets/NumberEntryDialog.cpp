#include "NumberEntryDialog.hpp"
#include <wx/gdicmn.h>
#include <wx/app.h> // Add this line to include the header file for wxGetApp
#include <wx/wx.h>
#include "slic3r/GUI/GUI_App.hpp"
#include <wx/valnum.h>
#ifdef __WXMSW__
#include <wx/dcbuffer.h>
#include "StaticBox.hpp"
#include "Label.hpp"

namespace {
class NumberField final : public wxNavigationEnabled<StaticBox>
{
public:
    explicit NumberField(wxWindow* parent)
    {
        StaticBox::Create(parent, wxID_ANY, wxDefaultPosition, parent->FromDIP(wxSize(300, 30)),
                          wxTAB_TRAVERSAL | wxCLIP_CHILDREN);
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        trackInputStates();
    }

    void SetEditor(wxSpinCtrl* editor)
    {
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        row->Add(editor, 1, wxEXPAND | wxALL, FromDIP(4));
        SetSizer(row);
        Bind(wxEVT_PAINT, [this, editor](wxPaintEvent&) {
            wxAutoBufferedPaintDC dc(this);
            renderInput(dc, editor, Slic3r::GUI::DialogStyle::Text());
        });
        const auto focus = [this](wxFocusEvent& event) { Refresh(false); event.Skip(); };
        editor->Bind(wxEVT_SET_FOCUS, focus);
        editor->Bind(wxEVT_KILL_FOCUS, focus);
    }
};
}
#endif

std::vector<NumberEntryDialog*> NumberEntryDialog::s_openDialogs;

NumberEntryDialog::NumberEntryDialog(wxWindow* parent, const wxString& title,
                                    const wxString& message, int min, int max, int initial, Purpose purpose)
    : StyledInputDialog(parent, title, message), m_purpose(purpose)
{
#ifdef __WXMSW__
    auto* field = new NumberField(this);
    m_spinCtrl = new wxSpinCtrl(field, wxID_ANY, wxString::Format("%d", initial), wxDefaultPosition,
                                FromDIP(wxSize(292, 22)), wxSP_ARROW_KEYS | wxBORDER_NONE, min, max, initial);
    m_spinCtrl->SetFont(Label::Body_14);
    field->SetEditor(m_spinCtrl);
#else
    m_spinCtrl = new wxSpinCtrl(this, wxID_ANY, wxString::Format("%d", initial), wxDefaultPosition,
                                FromDIP(wxSize(300, 30)), wxSP_ARROW_KEYS, min, max, initial);
#endif
    m_spinCtrl->SetBackgroundColour(Slic3r::GUI::DialogStyle::Sidebar());
    m_spinCtrl->SetForegroundColour(Slic3r::GUI::DialogStyle::Text());
    wxIntegerValidator<int> validator;
    validator.SetRange(min, max);
    m_spinCtrl->SetValidator(validator);
#ifdef __WXMSW__
    SetInput(*field);
    m_spinCtrl->SetFocus();
#else
    SetInput(*m_spinCtrl);
#endif
    s_openDialogs.push_back(this);

    m_spinCtrl->Bind(wxEVT_SPINCTRL, &NumberEntryDialog::OnSpinValueChanged, this);
    m_spinCtrl->Bind(wxEVT_TEXT, &NumberEntryDialog::OnTextChanged, this);
}

NumberEntryDialog::~NumberEntryDialog() 
{
    auto it = std::find(s_openDialogs.begin(), s_openDialogs.end(), this);
    if (it != s_openDialogs.end()) {
        s_openDialogs.erase(it);
    }
}


void NumberEntryDialog::SetValueChangedCallback(std::function<void(int)> callback) 
{
    m_callback = callback;
}

void NumberEntryDialog::OnSpinValueChanged(wxSpinEvent& event) 
{
    if (m_callback) {
        m_callback(event.GetValue());
    }
    event.Skip();
}

void NumberEntryDialog::OnTextChanged(wxCommandEvent& event) 
{
    //if(m_spinCtrl) {
    //    m_spinCtrl->SetValue(event.GetInt());
    //}
    //if (m_callback) {
    //    m_callback(m_spinCtrl->GetValue());
    //}

    int value = event.GetInt();

    if(m_callback) {
        m_callback(value);
    }
    event.Skip();
}

bool NumberEntryDialog::IsCloneDialogOpen() 
{
    return std::any_of(
        s_openDialogs.begin(),
        s_openDialogs.end(),
        [](NumberEntryDialog* dlg) {
            return dlg->m_purpose == Purpose::Clone;
        }
    );
}