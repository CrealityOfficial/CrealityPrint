#pragma once

#include <wx/app.h>
#include <wx/dialog.h>
#include <wx/weakref.h>

#include <algorithm>
#include <utility>
#include <vector>

namespace Slic3r::GUI {

// ShowModal owns its native modal loop. Dialogs opened with Show() must
// return to their caller while temporarily blocking other windows.
class ModelessDialogs
{
    struct Entry {
        wxWeakRef<wxDialog> dialog;
        std::vector<wxWeakRef<wxWindow>> disabled;
    };
    std::vector<Entry> m_dialogs;

    auto find(wxDialog& dialog)
    {
        return std::find_if(m_dialogs.begin(), m_dialogs.end(), [&dialog](const Entry& entry) {
            return entry.dialog.get() == &dialog;
        });
    }

public:
    void shown(wxDialog& dialog)
    {
        if (dialog.IsModal() || !dialog.IsShown())
            return;
        if (find(dialog) == m_dialogs.end())
            m_dialogs.push_back({&dialog, {}});
        if (m_dialogs.back().dialog.get() != &dialog)
            return;

        auto* parent = dialog.GetParent() ? wxGetTopLevelParent(dialog.GetParent()) : nullptr;
        auto& disabled = m_dialogs.back().disabled;
        for (auto* window : wxTopLevelWindows) {
            if (window == &dialog || window->IsBeingDeleted() || !window->IsShown() || !window->IsEnabled())
                continue;
            if (window != wxTheApp->GetTopWindow() && window != parent && !dynamic_cast<wxDialog*>(window))
                continue;
            if (std::find(disabled.begin(), disabled.end(), window) == disabled.end())
                disabled.emplace_back(window);
            window->Disable();
        }
    }

    void hidden(wxDialog& dialog)
    {
        auto it = find(dialog);
        if (it == m_dialogs.end())
            return;

        auto disabled = std::move(it->disabled);
        auto next = m_dialogs.erase(it);
        if (next != m_dialogs.end()) {
            // A lower dialog closed first. Its successor must keep blocking
            // the same windows, but the hidden dialog may be shown again.
            auto& pending = next->disabled;
            pending.insert(pending.end(), disabled.begin(), disabled.end());
            auto self = std::find(pending.begin(), pending.end(), &dialog);
            if (self != pending.end()) {
                pending.erase(self);
                if (!dialog.IsBeingDeleted())
                    dialog.Enable();
            }
            return;
        }

        // A modal owner (e.g. texture import) isn't on the modeless stack.
        // Restore exactly what this dialog disabled, before it loses focus.
        for (const auto& window : disabled)
            if (window && !window->IsBeingDeleted())
                window->Enable();
    }
};

} // namespace Slic3r::GUI
