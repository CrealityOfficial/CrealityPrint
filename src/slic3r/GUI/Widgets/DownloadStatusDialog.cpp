#include "DownloadStatusDialog.hpp"
#include "DialogRaster.hpp"

#include "Button.hpp"
#include "Label.hpp"
#include "ProgressBar.hpp"
#include "../I18N.hpp"

#include <wx/arrstr.h>
#include <wx/dcclient.h>
#include <wx/panel.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <algorithm>

namespace Slic3r::GUI {

DownloadStatusDialog::DownloadStatusDialog(wxWindow* parent, const wxString& title, long style)
    : StyledDialog(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, style)
{
    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_body = new wxBoxSizer(wxVERTICAL);
    m_target_text = new wxStaticText(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxST_NO_AUTORESIZE);
    m_status_text = new wxStaticText(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxST_NO_AUTORESIZE);
    m_body->Add(m_target_text, 0, wxEXPAND | wxBOTTOM, FromDIP(8));
    m_body->Add(m_status_text, 0, wxEXPAND | wxBOTTOM, FromDIP(14));
    m_bar = new ::ProgressBar(this);
    m_body->Add(m_bar, 0, wxEXPAND);
    layout->Add(m_body, 1, wxEXPAND | wxALL, FromDIP(20));

    auto* footer = new wxPanel(this);
    DialogStyle::StyleFooter(*footer);
    auto* row = new wxBoxSizer(wxHORIZONTAL);
    row->AddStretchSpacer();
    m_cancel = new Button(footer, _L("Cancel"), wxEmptyString, 0, 0, wxID_CANCEL);
    DialogStyle::StyleAction(*m_cancel);
    row->Add(m_cancel, 0, wxALIGN_CENTER_VERTICAL);
    DialogStyle::SetFooterActions(*footer, row, 12);
    layout->Add(footer, 0, wxEXPAND);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    RefreshDownloadTheme();
}

void DownloadStatusDialog::SetDownloadStatus(const wxString& target, const wxString& status, int percent)
{
    m_bar->SetValue(std::clamp(percent, 0, 100));
    if (m_target == target && m_status == status)
        return;
    // Percentage-only changes must not resize or repaint the whole window.
    if (IsShown() && m_bar->IsShown() && m_target == target && !m_status_text->GetLabelText().Contains("\n") &&
        !status.Contains("\n") && m_status_text->GetTextExtent(status).x <= m_status_text->GetMinWidth() - FromDIP(4)) {
        m_status = status;
        m_status_text->SetLabelText(status);
        return;
    }
    m_target = target;
    m_status = status;
    FitDownloadText();
}

void DownloadStatusDialog::RefreshDownloadTheme()
{
    m_target_text->SetFont(::Label::Head_16);
    m_status_text->SetFont(::Label::Body_14);
    for (auto* label : {m_target_text, m_status_text}) {
        label->SetForegroundColour(DialogStyle::Text());
        label->SetBackgroundColour(DialogStyle::Surface());
    }
    m_bar->SetHeight(FromDIP(8));
    m_bar->SetBackgroundColour(DialogStyle::Surface());
    m_bar->SetProgressForedColour(DialogStyle::Divider());
    m_bar->SetProgressBackgroundColour(wxColour("#1FCA63"));
    m_cancel->SetPaddingSize(FromDIP(wxSize(10, 0)));
    m_cancel->SetMinSize(FromDIP(DialogStyle::action_size_dip()));
    FitDownloadText();
    RefreshDialogChrome();
}

void DownloadStatusDialog::FitDownloadText()
{
    // The progress bar constrains its height only. Always reserve space for
    // three-digit percentages and size the name using its own (larger) font.
    wxClientDC dc(this);
    dc.SetFont(m_target_text->GetFont());
    int width = dc.GetTextExtent(m_target).x;
    dc.SetFont(m_status_text->GetFont());
    const wxString full = wxString::Format(_L("%s (%d%% Completed)"), _L("Downloading"), 100);
    width = std::clamp(std::max(width, dc.GetTextExtent(full).x) + FromDIP(6), FromDIP(360), FromDIP(520));
    const auto wrap = [&](wxStaticText* label, const wxString& message) {
        dc.SetFont(label->GetFont());
        wxString text;
        const int limit = width - FromDIP(4);
        const wxSize size = ::Label::split_lines(dc, limit, message, text);
        if (label == m_target_text && text.Contains("\n") && !message.Contains("\n")) {
            // Balance an unbroken filename across the same number of lines
            // instead of leaving just the last few extension characters below.
            int low = limit / 2, high = limit;
            while (high - low > FromDIP(4)) {
                const int mid = (high + low) / 2;
                wxString candidate;
                if (::Label::split_lines(dc, mid, message, candidate).y > size.y)
                    low = mid;
                else {
                    high = mid;
                    text = std::move(candidate);
                }
            }
            // Prefer a break after a filename separator over splitting a word.
            auto lines = wxSplit(text, '\n', '\0');
            for (size_t i = 1; i < lines.size(); ++i) {
                auto& left = lines[i - 1];
                auto& right = lines[i];
                const auto separator = left.find_last_of("_-");
                if (separator == wxString::npos || separator + 1 == left.size() ||
                    separator < left.size() / 2 || !message.Contains(left + right))
                    continue;
                const wxString next = left.Mid(separator + 1) + right;
                if (dc.GetTextExtent(next).x <= limit) {
                    left.Truncate(separator + 1);
                    right = next;
                }
            }
            text = wxJoin(lines, '\n', '\0');
        }
        if (text != label->GetLabelText())
            label->SetLabelText(text);
        label->SetMinSize(wxSize(width, size.y + FromDIP(2)));
    };
    m_target_text->Show(!m_target.empty());
    wrap(m_target_text, m_target);
    wrap(m_status_text, m_status);
    const wxSize required = GetSizer()->GetMinSize();
    if (GetClientSize() != required)
        SetClientSize(required);
    Layout();
}

void DownloadStatusDialog::on_dpi_changed(const wxRect&)
{
    RefreshDownloadTheme();
}

} // namespace Slic3r::GUI
