#include "slic3r/Utils/Bonjour.hpp"
#include "Widgets/DialogWindow.hpp"   // On Windows, boost needs to be included before wxWidgets headers

#include "BonjourDialog.hpp"
#include "Widgets/DialogScroll.hpp"
#include "Widgets/DialogList.hpp"

#include <set>
#include <mutex>

#include <algorithm>

#include <wx/sizer.h>
#include <wx/button.h>
#include <wx/dataview.h>
#include <wx/stattext.h>
#include <wx/timer.h>
#include <wx/wupdlock.h>

#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/format.hpp"
#include "slic3r/Utils/Bonjour.hpp"

namespace Slic3r {


class BonjourReplyEvent : public wxEvent
{
public:
	BonjourReply reply;

	BonjourReplyEvent(wxEventType eventType, int winid, BonjourReply &&reply) :
		wxEvent(winid, eventType),
		reply(std::move(reply))
	{}

	virtual wxEvent *Clone() const
	{
		return new BonjourReplyEvent(*this);
	}
};

wxDEFINE_EVENT(EVT_BONJOUR_REPLY, BonjourReplyEvent);

wxDECLARE_EVENT(EVT_BONJOUR_COMPLETE, wxCommandEvent);
wxDEFINE_EVENT(EVT_BONJOUR_COMPLETE, wxCommandEvent);

class ReplySet: public std::set<BonjourReply> {};

struct LifetimeGuard
{
	std::mutex mutex;
	BonjourDialog *dialog;

	LifetimeGuard(BonjourDialog *dialog) : dialog(dialog) {}
};

BonjourDialog::BonjourDialog(wxWindow *parent, Slic3r::PrinterTechnology tech)
	: Slic3r::GUI::DialogWindow(parent, wxID_ANY, _(L("Network lookup")), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE|wxRESIZE_BORDER)
	, list(GUI::DialogStyle::CreateList(this))
	, replies(new ReplySet)
	, label(new wxStaticText(this, wxID_ANY, ""))
	, timer(new wxTimer())
	, timer_state(0)
	, tech(tech)
{
	const int em = GUI::wxGetApp().em_unit();
	list->SetMinSize(wxSize(80 * em, 30 * em));

	wxBoxSizer *vsizer = new wxBoxSizer(wxVERTICAL);

	vsizer->Add(label, 0, wxEXPAND | wxTOP | wxLEFT | wxRIGHT, em);

	GUI::DialogStyle::AppendTextColumn(*list, _(L("Address")), 5 * em);
	GUI::DialogStyle::AppendTextColumn(*list, _(L("Hostname")), 10 * em);
	GUI::DialogStyle::AppendTextColumn(*list, _(L("Service name")), 20 * em);
	if (tech == ptFFF) {
		GUI::DialogStyle::AppendTextColumn(*list, _(L("OctoPrint version")), 5 * em);
	}

	vsizer->Add(GUI::DialogStyle::ScrollArea(*list, true), 1, wxEXPAND | wxALL, em);

	wxBoxSizer *button_sizer = new wxBoxSizer(wxHORIZONTAL);
	button_sizer->Add(new wxButton(this, wxID_OK, _(L("OK"))), 0, wxALL, em);
	button_sizer->Add(new wxButton(this, wxID_CANCEL, _(L("Cancel"))), 0, wxALL, em);

	vsizer->Add(button_sizer, 0, wxALIGN_CENTER);
	SetSizerAndFit(vsizer);

	Bind(EVT_BONJOUR_REPLY, &BonjourDialog::on_reply, this);

	Bind(EVT_BONJOUR_COMPLETE, [this](wxCommandEvent &) {
		this->timer_state = 0;
	});

	Bind(wxEVT_TIMER, &BonjourDialog::on_timer, this);
	GUI::wxGetApp().UpdateDlgDarkUI(this);
}

BonjourDialog::~BonjourDialog()
{
	// Needed bacuse of forward defs
}

bool BonjourDialog::show_and_lookup()
{
	Show();   // Because we need GetId() to work before ShowModal()

	timer->Stop();
	timer->SetOwner(this);
	timer_state = 1;
	timer->Start(1000);
    on_timer_process();

	// The background thread needs to queue messages for this dialog
	// and for that it needs a valid pointer to it (mandated by the wxWidgets API).
	// Here we put the pointer under a shared_ptr and protect it by a mutex,
	// so that both threads can access it safely.
	auto dguard = std::make_shared<LifetimeGuard>(this);

	// Note: More can be done here when we support discovery of hosts other than Octoprint and SL1
	Bonjour::TxtKeys txt_keys { "version", "model" };

    bonjour = Bonjour("octoprint")
		.set_txt_keys(std::move(txt_keys))
		.set_retries(3)
		.set_timeout(4)
		.on_reply([dguard](BonjourReply &&reply) {
			std::lock_guard<std::mutex> lock_guard(dguard->mutex);
			auto dialog = dguard->dialog;
			if (dialog != nullptr) {
				auto evt = new BonjourReplyEvent(EVT_BONJOUR_REPLY, dialog->GetId(), std::move(reply));
				wxQueueEvent(dialog, evt);
			}
		})
		.on_complete([dguard]() {
			std::lock_guard<std::mutex> lock_guard(dguard->mutex);
			auto dialog = dguard->dialog;
			if (dialog != nullptr) {
				auto evt = new wxCommandEvent(EVT_BONJOUR_COMPLETE, dialog->GetId());
				wxQueueEvent(dialog, evt);
			}
		})
		.lookup();

	bool res = ShowModal() == wxID_OK && list->GetSelectedRow() >= 0;
	{
		// Tell the background thread the dialog is going away...
		std::lock_guard<std::mutex> lock_guard(dguard->mutex);
		dguard->dialog = nullptr;
	}
	return res;
}

wxString BonjourDialog::get_selected() const
{
	auto sel = list->GetSelectedRow();
	return sel >= 0 ? list->GetTextValue(sel, 0) : wxString();
}


// Private

void BonjourDialog::on_reply(BonjourReplyEvent &e)
{
	if (replies->find(e.reply) != replies->end()) {
		// We already have this reply
		return;
	}

	// Filter replies based on selected technology
	const auto model = e.reply.txt_data.find("model");
	const bool sl1 = model != e.reply.txt_data.end() && model->second == "SL1";
	if ((tech == ptFFF && sl1) || (tech == ptSLA && !sl1)) {
		return;
	}

	replies->insert(std::move(e.reply));

	auto selected = get_selected();

	wxWindowUpdateLocker freeze_guard(this);
	(void)freeze_guard;

	list->DeleteAllItems();

	// Preserve descending reply order and restore the selected address after
	// rebuilding the list, even when earlier rows have been inserted.
	const int em = GUI::wxGetApp().em_unit();
	std::vector<int> widths(list->GetColumnCount(), 10 * em);
	for (unsigned i = 0; i < widths.size(); ++i)
		widths[i] = std::max(widths[i], list->GetTextExtent(list->GetColumn(i)->GetTitle()).x + FromDIP(16));
	int selection = wxNOT_FOUND;
	for (auto it = replies->rbegin(); it != replies->rend(); ++it) {
		const auto& reply = *it;
		wxVector<wxVariant> row{GUI::from_u8(reply.full_address), GUI::from_u8(reply.hostname),
		                        GUI::from_u8(reply.service_name)};
		if (tech == ptFFF) {
			const auto version = reply.txt_data.find("version");
			row.emplace_back(version != reply.txt_data.end() ? GUI::from_u8(version->second) : wxString());
		}
		for (size_t i = 0; i < row.size(); ++i)
			widths[i] = std::max(widths[i], list->GetTextExtent(row[i].GetString()).x + FromDIP(16));
		if (!selected.empty() && selected == row.front().GetString())
			selection = int(list->GetItemCount());
		list->AppendItem(row);
	}
	for (unsigned i = 0; i < widths.size(); ++i)
		list->GetColumn(i)->SetWidth(widths[i]);
	if (selection != wxNOT_FOUND)
		list->SelectRow(selection);
}

void BonjourDialog::on_timer(wxTimerEvent &)
{
    on_timer_process();
}

// This is here so the function can be bound to wxEVT_TIMER and also called
// explicitly (wxTimerEvent should not be created by user code).
void BonjourDialog::on_timer_process()
{
    const auto search_str = _L("Searching for devices");

    if (timer_state > 0) {
        const std::string dots(timer_state, '.');
        label->SetLabel(search_str + dots);
        timer_state = (timer_state) % 3 + 1;
    } else {
        label->SetLabel(search_str + ": " + _L("Finished") + ".");
        timer->Stop();
    }
}

IPListDialog::IPListDialog(wxWindow* parent, const wxString& hostname, const std::vector<boost::asio::ip::address>& ips, size_t& selected_index)
	: Slic3r::GUI::DialogWindow(parent, wxID_ANY, _(L("Multiple resolved IP addresses")), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
	, m_list(GUI::DialogStyle::CreateList(this))
	, m_selected_index (selected_index)
{
	const int em = GUI::wxGetApp().em_unit();
	m_list->SetMinSize(wxSize(40 * em, 30 * em));

	wxBoxSizer* vsizer = new wxBoxSizer(wxVERTICAL);

	auto* label = new wxStaticText(this, wxID_ANY, GUI::format_wxstr(_L("There are several IP addresses resolving to hostname %1%.\nPlease select one that should be used."), hostname));
	vsizer->Add(label, 0, wxEXPAND | wxTOP | wxLEFT | wxRIGHT, em);

	GUI::DialogStyle::AppendTextColumn(*m_list, _(L("Address")), wxCOL_WIDTH_AUTOSIZE);
	for (const auto& ip : ips)
		m_list->AppendItem({GUI::from_u8(ip.to_string())});
	if (!ips.empty())
		m_list->SelectRow(0);

	vsizer->Add(GUI::DialogStyle::ScrollArea(*m_list, true), 1, wxEXPAND | wxALL, em);

	wxBoxSizer* button_sizer = new wxBoxSizer(wxHORIZONTAL);
	button_sizer->Add(new wxButton(this, wxID_OK, _(L("OK"))), 0, wxALL, em);
	button_sizer->Add(new wxButton(this, wxID_CANCEL, _(L("Cancel"))), 0, wxALL, em);

	vsizer->Add(button_sizer, 0, wxALIGN_CENTER);
	SetSizerAndFit(vsizer);

	GUI::wxGetApp().UpdateDlgDarkUI(this);
}

IPListDialog::~IPListDialog()
{
}

void IPListDialog::EndModal(int retCode)
{
	if (retCode == wxID_OK) {
		m_selected_index = (size_t)m_list->GetSelectedRow();
	}
	wxDialog::EndModal(retCode);
}

}
