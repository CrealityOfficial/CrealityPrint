#pragma once

#include "../GUI_App.hpp"
#include "../ImGuiWrapper.hpp"
#include "DialogWindow.hpp"
#include <optional>

namespace Slic3r::GUI {

// Keep the canvas popup's font, colours and frame local to Begin/EndPopup.
// Closed popups still call BeginPopupModal to consume next-window settings.
class ImGuiDialogStyle
{
public:
    ImGuiDialogStyle(float scale, const char* name) : m_name(name)
    {
        if (!ImGui::IsPopupOpen(name))
            return;

        m_style.emplace(scale, wxGetApp().dark_mode());
        const wxColour text = DialogStyle::Text();
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(text.Red(), text.Green(), text.Blue(), 255));
        ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32_WHITE);
    }

    ~ImGuiDialogStyle()
    {
        if (m_style)
            ImGui::PopStyleColor(2);
    }

    bool Begin(ImGuiWindowFlags flags, bool* open = nullptr) const
    {
        return ImGui::BeginPopupModal(m_name, open, flags | ImGuiWindowFlags_ToolPopupModal);
    }

private:
    const char* m_name;
    std::optional<ImGuiWrapper::ToolPopupStyle> m_style;
};

} // namespace Slic3r::GUI
