#include "TextureMappingDialog.hpp"
#include "Widgets/DialogScroll.hpp"
#include "Widgets/DialogList.hpp"
#include "Widgets/DialogWindow.hpp"

#include "I18N.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <set>
#include <utility>

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/dataview.h>
#include <wx/choice.h>
#include <wx/filedlg.h>
#include <wx/image.h>
#include <wx/simplebook.h>
#include <wx/spinctrl.h>
#include <wx/msgdlg.h>
#include <wx/sizer.h>
#include <wx/stattext.h>

namespace Slic3r {
namespace GUI {

namespace {

wxString from_utf8(const std::string &value)
{
    return wxString::FromUTF8(value.c_str());
}

wxString join_components(const std::vector<unsigned int> &components)
{
    wxString text;
    for (size_t index = 0; index < components.size(); ++index) {
        if (index != 0)
            text += ", ";
        text += wxString::Format("%u", components[index]);
    }
    return text;
}

wxString join_diagnostics(const std::vector<std::string> &diagnostics)
{
    wxString text;
    for (const std::string &diagnostic : diagnostics) {
        if (!text.empty())
            text += "\n";
        text += from_utf8(diagnostic);
    }
    return text;
}

void remap_zone_component_options(
    TextureMappingZone &zone,
    const std::vector<unsigned int> &new_component_ids)
{
    const std::vector<unsigned int> old_component_ids = zone.component_ids;
    const TextureMappingSidewallOptions old_options = zone.sidewall_options;
    const auto remap = [&old_component_ids, &new_component_ids](
        const std::vector<float> &old_values, float default_value) {
        if (old_values.empty())
            return std::vector<float>();
        std::vector<float> values;
        values.reserve(new_component_ids.size());
        for (unsigned int component_id : new_component_ids) {
            const auto found = std::find(old_component_ids.begin(),
                                         old_component_ids.end(), component_id);
            const size_t old_index = found != old_component_ids.end() ?
                size_t(std::distance(old_component_ids.begin(), found)) :
                size_t(-1);
            values.emplace_back(old_index < old_values.size() ?
                old_values[old_index] : default_value);
        }
        return values;
    };

    zone.component_ids = new_component_ids;
    zone.sidewall_options.component_transmission_distances_mm = remap(
        old_options.component_transmission_distances_mm, 0.f);
    zone.sidewall_options.component_surface_offsets_mm = remap(
        old_options.component_surface_offsets_mm,
        old_options.maximum_inset_mm);
    zone.sidewall_options.component_angles_deg = remap(
        old_options.component_angles_deg, 0.f);
    zone.sidewall_options.component_strength_pct = remap(
        old_options.component_strength_pct, 100.f);
    zone.sidewall_options.component_minimum_offset_pct = remap(
        old_options.component_minimum_offset_pct, 0.f);
}

class TextureMappingComponentDialog final : public DPIDialog
{
public:
    TextureMappingComponentDialog(wxWindow                       *parent,
                                  const wxString                  &title,
                                  const std::vector<std::string>  &physical_names,
                                  const std::vector<std::string>  &physical_colors,
                                  const std::vector<unsigned int> &initial)
        : DPIDialog(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize,
                    wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
    {
        auto *top = new wxBoxSizer(wxVERTICAL);
        top->Add(new wxStaticText(this, wxID_ANY,
            _L("Choose one to four physical filaments. Component order follows physical ID.")),
            0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));

        auto* components = new DialogStyle::ScrollView(this, wxID_ANY, wxDefaultPosition,
                                                        FromDIP(wxSize(430, 260)), wxBORDER_NONE | wxTAB_TRAVERSAL);
        components->SetScrollRate(FromDIP(8), FromDIP(8));
        auto* choices = new wxBoxSizer(wxVERTICAL);
        const std::set<unsigned int> checked(initial.begin(), initial.end());
        for (size_t index = 0; index < physical_names.size(); ++index) {
            wxString label = wxString::Format("%u", static_cast<unsigned int>(index + 1));
            if (!physical_names[index].empty())
                label += " - " + from_utf8(physical_names[index]);
            if (index < physical_colors.size() && !physical_colors[index].empty())
                label += "  [" + from_utf8(physical_colors[index]) + "]";
            auto* choice = new wxCheckBox(components, wxID_ANY, wxEmptyString);
            choice->SetLabelText(label);
            choice->SetValue(checked.count(static_cast<unsigned int>(index + 1)) != 0);
            choice->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) { refresh_selection_state(); });
            m_components.push_back(choice);
            choices->Add(choice, 0, wxEXPAND | wxALL, FromDIP(4));
        }
        components->SetSizer(choices);
        components->FitInside();
        top->Add(DialogStyle::ScrollArea(*components, true), 1, wxEXPAND | wxALL, FromDIP(12));

        m_selection_status = new wxStaticText(this, wxID_ANY, wxEmptyString);
        top->Add(m_selection_status, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(12));

        auto *buttons = new wxStdDialogButtonSizer;
        m_ok = new wxButton(this, wxID_OK, _L("OK"));
        buttons->AddButton(m_ok);
        buttons->AddButton(new wxButton(this, wxID_CANCEL, _L("Cancel")));
        buttons->Realize();
        top->Add(buttons, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(12));

        SetSizerAndFit(top);
        SetMinSize(wxSize(FromDIP(470), FromDIP(370)));
        CentreOnParent();

        refresh_selection_state();
    }

    std::vector<unsigned int> selected_components() const
    {
        std::vector<unsigned int> result;
        result.reserve(4);
        for (unsigned int index = 0; index < m_components.size(); ++index)
            if (m_components[index]->GetValue())
                result.emplace_back(index + 1);
        return result;
    }

protected:
    void on_dpi_changed(const wxRect &) override
    {
        SetMinSize(wxSize(FromDIP(470), FromDIP(370)));
        Layout();
    }

private:
    void refresh_selection_state()
    {
        const size_t count = selected_components().size();
        const bool valid = count >= 1 && count <= 4;
        m_ok->Enable(valid);
        if (valid)
            m_selection_status->SetLabel(wxString::Format(
                _L("%zu components selected."), count));
        else if (count == 0)
            m_selection_status->SetLabel(_L("Select at least one physical filament."));
        else
            m_selection_status->SetLabel(_L("Select no more than four physical filaments."));
    }

    std::vector<wxCheckBox*> m_components;
    wxStaticText   *m_selection_status { nullptr };
    wxButton       *m_ok { nullptr };
};

} // namespace

TextureMappingDialog::TextureMappingDialog(
    wxWindow                         *parent,
    TextureMappingManager             draft,
    TextureMappingGlobalSettings      global_settings,
    TextureMappingIdContext           id_context,
    std::vector<std::string>          physical_names,
    std::vector<std::string>          physical_colors,
    std::optional<uint64_t>           initial_selection,
    bool                              project_immediately)
    : DPIDialog(parent, wxID_ANY, _L("Texture Mapping Zones"), wxDefaultPosition,
                wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
    , m_draft(std::move(draft))
    , m_global_settings(std::move(global_settings))
    , m_id_context(id_context)
    , m_physical_names(std::move(physical_names))
    , m_physical_colors(std::move(physical_colors))
    , m_project_immediately(project_immediately)
{
    // Names are the authoritative physical-channel count supplied to the picker.
    // Fill missing display names without inventing or parsing filament IDs.
    m_physical_names.resize(id_context.num_physical);
    m_physical_colors.resize(id_context.num_physical);
    m_draft.rebuild_layout(m_id_context);
    m_initial_definitions = m_draft.serialize_definitions();
    m_initial_global_settings = m_global_settings.serialize();
    m_initial_zone_stable_ids.reserve(m_draft.zone_count());
    for (const TextureMappingZone &zone : m_draft.zones())
        m_initial_zone_stable_ids.emplace_back(zone.stable_id);
    build_ui();
    rebuild_zone_list(initial_selection);
    CentreOnParent();
    if (m_project_immediately)
        CallAfter([this]() { on_project_image(); });
}

// Image projection is a separate Prepare-canvas edit session. The modal returns
// a dedicated result code instead of retaining a callback into its stack frame.

void TextureMappingDialog::on_dpi_changed(const wxRect &)
{
    SetMinSize(wxSize(FromDIP(760), FromDIP(430)));
    if (m_status != nullptr)
        m_status->Wrap(FromDIP(730));
    Layout();
}

void TextureMappingDialog::build_ui()
{
    auto *top = new wxBoxSizer(wxVERTICAL);

    auto *description = new wxStaticText(this, wxID_ANY,
        _L("Texture zones use physical filament IDs only. FullSpectrum virtual slots remain reserved before these zones."));
    description->Wrap(FromDIP(730));
    top->Add(description, 0, wxEXPAND | wxALL, FromDIP(12));

    m_zone_list = DialogStyle::CreateList(this, FromDIP(wxSize(730, 245)));
    const auto column = [this](const wxString& label, int width) {
        DialogStyle::AppendTextColumn(*m_zone_list, label,
            std::max(FromDIP(width), m_zone_list->GetTextExtent(label).x + FromDIP(16)));
    };
    column(_L("Stable ID"), 95);
    column(_L("Enabled"), 75);
    column(_L("Physical components"), 235);
    column(_L("Runtime ID"), 95);
    column(_L("Definition"), 145);
    top->Add(DialogStyle::ScrollArea(*m_zone_list, true), 1, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(12));

    auto *actions = new wxBoxSizer(wxHORIZONTAL);
    m_add = new wxButton(this, wxID_ANY, _L("Add"));
    m_duplicate = new wxButton(this, wxID_ANY, _L("Duplicate"));
    m_edit = new wxButton(this, wxID_ANY, _L("Edit components"));
    m_toggle_enabled = new wxButton(this, wxID_ANY, _L("Enable"));
    m_delete = new wxButton(this, wxID_ANY, _L("Delete"));
    m_project = new wxButton(this, wxID_ANY, _L("Project image..."));
    for (wxButton *button : { m_add, m_duplicate, m_edit, m_toggle_enabled,
                              m_delete, m_project })
        actions->Add(button, 0, wxRIGHT, FromDIP(6));
    top->Add(actions, 0, wxEXPAND | wxALL, FromDIP(12));

    m_preview_result_colors = new wxCheckBox(
        this, wxID_ANY, _L("Preview Result Colors"));
    m_preview_result_colors->SetValue(m_global_settings.preview_simulate_colors);
    m_preview_result_colors->SetToolTip(
        _L("Show predicted printable mixture colors in the Prepare preview."));
    top->Add(m_preview_result_colors, 0,
             wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(12));

    m_status = new wxStaticText(this, wxID_ANY, wxEmptyString);
    m_status->Wrap(FromDIP(730));
    top->Add(m_status, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(12));

    auto *footer = new wxBoxSizer(wxHORIZONTAL);
    m_reset = new wxButton(this, wxID_ANY, _L("Reset protected data"));
    footer->Add(m_reset, 0, wxALIGN_CENTER_VERTICAL);
    footer->AddStretchSpacer();

    m_apply = new wxButton(this, wxID_APPLY, _L("Apply"));
    m_ok = new wxButton(this, wxID_OK, _L("OK"));
    auto *cancel = new wxButton(this, wxID_CANCEL, _L("Cancel"));
    footer->Add(m_apply, 0, wxLEFT, FromDIP(6));
    footer->Add(m_ok, 0, wxLEFT, FromDIP(6));
    footer->Add(cancel, 0, wxLEFT, FromDIP(6));
    top->Add(footer, 0, wxEXPAND | wxALL, FromDIP(12));

    SetSizerAndFit(top);
    SetMinSize(wxSize(FromDIP(760), FromDIP(430)));
    SetSize(wxSize(FromDIP(790), FromDIP(530)));

    m_zone_list->Bind(wxEVT_DATAVIEW_SELECTION_CHANGED, [this](wxDataViewEvent&) { refresh_state(); });
    m_zone_list->Bind(wxEVT_DATAVIEW_ITEM_ACTIVATED, [this](wxDataViewEvent&) { on_edit(); });
    m_add->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { on_add(); });
    m_duplicate->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { on_duplicate(); });
    m_edit->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { on_edit(); });
    m_toggle_enabled->Bind(wxEVT_BUTTON,
        [this](wxCommandEvent &) { on_toggle_enabled(); });
    m_delete->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { on_delete(); });
    m_project->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { on_project_image(); });
    m_preview_result_colors->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent &) {
        m_global_settings.preview_simulate_colors =
            m_preview_result_colors->GetValue();
        m_global_settings.preview_simulate_color_zone_ids.clear();
        refresh_state();
    });
    m_reset->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { on_reset_protected(); });
    m_apply->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { on_accept(wxID_APPLY); });
    m_ok->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { on_accept(wxID_OK); });
}

void TextureMappingDialog::rebuild_zone_list(std::optional<uint64_t> preferred_selection)
{
    if (!preferred_selection)
        preferred_selection = selected_stable_id();

    m_zone_list->Freeze();
    m_zone_list->DeleteAllItems();
    m_row_stable_ids.clear();
    m_row_stable_ids.reserve(m_draft.zone_count());

    long selected_row = -1;
    const std::vector<TextureMappingZone> &zones = m_draft.zones();
    for (size_t index = 0; index < zones.size(); ++index) {
        const TextureMappingZone &zone = zones[index];
        m_zone_list->AppendItem({
            wxString::Format("%llu", static_cast<unsigned long long>(zone.stable_id)),
            zone.enabled ? _L("Yes") : _L("No"),
            join_components(zone.component_ids),
            zone.zone_id_1based ? wxString::Format("%u", *zone.zone_id_1based) : _L("Unavailable"),
            zone.definition_executable() ? _L("Ready") : _L("Needs repair")
        });
        m_row_stable_ids.emplace_back(zone.stable_id);
        if (preferred_selection && *preferred_selection == zone.stable_id)
            selected_row = static_cast<long>(index);
    }
    if (selected_row < 0 && !zones.empty()) {
        const auto ready = std::find_if(
            zones.begin(), zones.end(),
            [](const TextureMappingZone &zone) {
                return zone.ready_for_assignment();
            });
        selected_row = ready != zones.end() ?
            static_cast<long>(std::distance(zones.begin(), ready)) : 0;
    }
    if (selected_row >= 0) {
        const auto item = m_zone_list->RowToItem(static_cast<int>(selected_row));
        m_zone_list->Select(item);
        m_zone_list->EnsureVisible(item);
    }
    m_zone_list->Thaw();
    refresh_state();
}

void TextureMappingDialog::refresh_state()
{
    const bool protected_document = m_draft.read_only_protected();
    const std::optional<uint64_t> selected = selected_stable_id();
    const bool has_selection = selected.has_value();
    const TextureMappingZone *selected_zone = has_selection ?
        m_draft.zone_from_stable_id(*selected) : nullptr;

    bool all_definitions_ready = true;
    for (const TextureMappingZone &zone : m_draft.zones())
        all_definitions_ready = all_definitions_ready && zone.definition_executable();

    const bool layout_ready = m_draft.layout().executable();
    const bool can_edit = !protected_document;
    const bool can_commit = can_edit && layout_ready && all_definitions_ready;
    const bool global_settings_changed =
        m_global_settings.serialize() != m_initial_global_settings;
    const bool count_can_grow = m_draft.zone_count() < std::numeric_limits<size_t>::max();
    const bool has_channel_for_zone = count_can_grow &&
        checked_texture_mapping_layout(m_id_context, m_draft.zone_count() + 1).executable();

    m_add->Enable(can_edit && m_id_context.num_physical >= 1 && has_channel_for_zone);
    m_duplicate->Enable(can_edit && has_selection && has_channel_for_zone);
    m_edit->Enable(can_edit && has_selection);
    m_toggle_enabled->Enable(can_edit && has_selection);
    m_delete->Enable(can_edit && has_selection);
    const bool projection_layout_ready = projection_layout_unchanged();
    m_project->Enable(can_commit && projection_layout_ready &&
                      selected_zone != nullptr &&
                      selected_zone->ready_for_assignment());
    m_reset->Enable(protected_document);
    m_apply->Enable(can_commit || global_settings_changed);
    m_ok->Enable(can_commit || global_settings_changed);
    m_toggle_enabled->SetLabel(selected_zone != nullptr && selected_zone->enabled ?
        _L("Disable") : _L("Enable"));

    wxString status;
    if (protected_document) {
        status = _L("Read-only protection is active. The original definitions are preserved byte-for-byte. Only an explicit reset can discard them.");
    } else if (!layout_ready) {
        status = _L("Texture zones cannot be applied: ");
        status += from_utf8(m_draft.layout().diagnostic);
    } else if (!all_definitions_ready) {
        status = _L("One or more zone definitions need repair before Apply or OK is available.");
    } else {
        status = wxString::Format(
            _L("Ready: %zu physical + %zu FullSpectrum virtual + %zu texture zone channels."),
            m_id_context.num_physical, m_id_context.mixed_virtual_count, m_draft.zone_count());
        if (m_draft.zones().empty()) {
            status += "\n" +
                (m_id_context.num_physical >= 1 ?
                    _L("Add a Texture Mapping zone, then use 'Project image...' to open the Prepare editor.") :
                    _L("Image Projection needs at least one physical filament before a Texture Mapping zone can be added."));
        } else if (!has_selection) {
            status += "\n" + _L("Select a ready Texture Mapping zone to project an image.");
        } else if (selected_zone != nullptr &&
                   !selected_zone->ready_for_assignment()) {
            status += "\n" + _L("Enable or repair the selected zone before projecting an image.");
        }
        if (!has_channel_for_zone)
            status += "\n" + _L("The runtime filament channel limit is reached; delete a zone before adding or duplicating one.");
        if (!projection_layout_ready)
            status += "\n" + _L("Apply zone deletions or reordering before projecting an image, then reopen this editor.");
    }

    const wxString diagnostics = join_diagnostics(m_draft.diagnostics());
    if (!diagnostics.empty()) {
        status += "\n";
        status += diagnostics;
    }
    if (selected_zone != nullptr && !selected_zone->definition_diagnostics.empty()) {
        status += "\n";
        status += join_diagnostics(selected_zone->definition_diagnostics);
    }
    m_status->SetLabel(status);
    m_status->Wrap(FromDIP(730));
    Layout();
}

bool TextureMappingDialog::projection_layout_unchanged() const
{
    if (m_draft.zone_count() < m_initial_zone_stable_ids.size())
        return false;
    for (size_t index = 0; index < m_initial_zone_stable_ids.size(); ++index) {
        if (m_draft.zones()[index].stable_id !=
            m_initial_zone_stable_ids[index])
            return false;
    }
    return true;
}

std::optional<uint64_t> TextureMappingDialog::selected_stable_id() const
{
    const long row = m_zone_list->GetSelectedRow();
    if (row < 0 || static_cast<size_t>(row) >= m_row_stable_ids.size())
        return std::nullopt;
    return m_row_stable_ids[static_cast<size_t>(row)];
}

std::optional<size_t> TextureMappingDialog::zone_index(uint64_t stable_id) const
{
    const std::vector<TextureMappingZone> &zones = m_draft.zones();
    const auto found = std::find_if(zones.begin(), zones.end(),
        [stable_id](const TextureMappingZone &zone) {
            return zone.stable_id == stable_id;
        });
    if (found == zones.end())
        return std::nullopt;
    return static_cast<size_t>(std::distance(zones.begin(), found));
}

bool TextureMappingDialog::edit_components(std::vector<unsigned int> &components,
                                           const wxString             &title)
{
    TextureMappingComponentDialog dialog(this, title, m_physical_names,
                                         m_physical_colors, components);
    if (dialog.ShowModal() != wxID_OK)
        return false;
    components = dialog.selected_components();
    return true;
}

bool TextureMappingDialog::replace_zones(std::vector<TextureMappingZone> zones,
                                         std::optional<uint64_t> preferred_selection)
{
    std::string error;
    if (!m_draft.try_replace_zones(std::move(zones), m_id_context, &error)) {
        show_dialog_message(_L("The texture zone change was rejected:\n") + from_utf8(error),
                     _L("Texture Mapping Zones"), wxOK | wxICON_ERROR, this);
        refresh_state();
        return false;
    }
    rebuild_zone_list(preferred_selection);
    return true;
}

void TextureMappingDialog::on_add()
{
    std::vector<unsigned int> components;
    for (size_t idx = 0; idx < std::min<size_t>(2, m_id_context.num_physical); ++idx)
        components.emplace_back(static_cast<unsigned int>(idx + 1));
    if (!edit_components(components, _L("Add texture zone")))
        return;

    std::vector<TextureMappingZone> zones = m_draft.zones();
    TextureMappingZone zone;
    zone.component_ids = std::move(components);
    zones.emplace_back(std::move(zone));
    if (replace_zones(std::move(zones), std::nullopt) && !m_draft.zones().empty())
        rebuild_zone_list(m_draft.zones().back().stable_id);
}

void TextureMappingDialog::on_duplicate()
{
    const std::optional<uint64_t> stable_id = selected_stable_id();
    if (!stable_id)
        return;
    const std::optional<size_t> index = zone_index(*stable_id);
    if (!index)
        return;

    std::vector<TextureMappingZone> zones = m_draft.zones();
    TextureMappingZone duplicate = zones[*index];
    duplicate.stable_id = 0;
    duplicate.zone_id_1based.reset();
    std::vector<unsigned int> components = duplicate.component_ids;
    if (!edit_components(components, _L("Duplicate texture zone")))
        return;
    remap_zone_component_options(duplicate, components);
    zones.emplace_back(std::move(duplicate));
    if (replace_zones(std::move(zones), std::nullopt) && !m_draft.zones().empty())
        rebuild_zone_list(m_draft.zones().back().stable_id);
}

void TextureMappingDialog::on_edit()
{
    const std::optional<uint64_t> stable_id = selected_stable_id();
    if (!stable_id)
        return;
    const std::optional<size_t> index = zone_index(*stable_id);
    if (!index)
        return;

    std::vector<TextureMappingZone> zones = m_draft.zones();
    std::vector<unsigned int> components = zones[*index].component_ids;
    if (!edit_components(components, _L("Edit texture zone")))
        return;
    remap_zone_component_options(zones[*index], components);
    replace_zones(std::move(zones), stable_id);
}

void TextureMappingDialog::on_toggle_enabled()
{
    const std::optional<uint64_t> stable_id = selected_stable_id();
    if (!stable_id)
        return;
    const std::optional<size_t> index = zone_index(*stable_id);
    if (!index)
        return;
    std::vector<TextureMappingZone> zones = m_draft.zones();
    if (zones[*index].enabled) {
        const int answer = show_dialog_message(
            _L("Disabling keeps every existing assignment to this zone. Slicing will be blocked until the zone is enabled again or those assignments are changed. Continue?"),
            _L("Disable Texture Mapping zone"),
            wxYES_NO | wxNO_DEFAULT | wxICON_WARNING, this);
        if (answer != wxYES)
            return;
    }
    zones[*index].enabled = !zones[*index].enabled;
    replace_zones(std::move(zones), stable_id);
}

void TextureMappingDialog::on_delete()
{
    const std::optional<uint64_t> stable_id = selected_stable_id();
    if (!stable_id)
        return;
    const std::optional<size_t> index = zone_index(*stable_id);
    if (!index)
        return;

    const int answer = show_dialog_message(
        _L("Deleting releases this zone's runtime slot. When the draft is applied, existing references to the deleted zone are cleared or restored to a safe physical default. Continue?"),
        _L("Delete Texture Mapping zone"),
        wxYES_NO | wxNO_DEFAULT | wxICON_WARNING, this);
    if (answer != wxYES)
        return;

    std::vector<TextureMappingZone> zones = m_draft.zones();
    zones.erase(zones.begin() + static_cast<std::ptrdiff_t>(*index));
    std::optional<uint64_t> next_selection;
    if (!zones.empty())
        next_selection = zones[std::min(*index, zones.size() - 1)].stable_id;
    replace_zones(std::move(zones), next_selection);
}

void TextureMappingDialog::on_project_image()
{
    const bool all_definitions_ready = std::all_of(
        m_draft.zones().begin(), m_draft.zones().end(),
        [](const TextureMappingZone &zone) {
            return zone.definition_executable();
        });
    if (m_draft.read_only_protected() ||
        !m_draft.layout().executable() || !all_definitions_ready ||
        !projection_layout_unchanged()) {
        refresh_state();
        return;
    }

    const std::optional<uint64_t> stable_id = selected_stable_id();
    if (!stable_id)
        return;
    const TextureMappingZone *zone = m_draft.zone_from_stable_id(*stable_id);
    if (zone == nullptr || !zone->ready_for_assignment()) {
        refresh_state();
        return;
    }

    wxFileDialog image_dialog(
        this, _L("Load projection image"), wxEmptyString, wxEmptyString,
        _L("PNG/JPEG images (*.png;*.jpg;*.jpeg)|*.png;*.jpg;*.jpeg"),
        wxFD_OPEN | wxFD_FILE_MUST_EXIST);
    if (image_dialog.ShowModal() != wxID_OK) {
        if (m_project_immediately)
            EndModal(wxID_CANCEL);
        return;
    }

    // Validate while the modal editor is still alive. Canceling the picker or
    // choosing an unreadable file therefore keeps the Texture Mapping draft.
    wxImage image(image_dialog.GetPath(), wxBITMAP_TYPE_ANY);
    if (!image.IsOk() || image.GetWidth() <= 0 || image.GetHeight() <= 0) {
        show_dialog_message(_L("Unable to decode the selected image."),
                     _L("Image Projection"), wxOK | wxICON_ERROR, this);
        return;
    }

    m_project_stable_id = *stable_id;
    m_project_image_path = image_dialog.GetPath();
    EndModal(ReturnCodeProjectImage);
}

bool TextureMappingDialog::prepare_direct_projection(
    uint64_t stable_id, const wxString &image_path)
{
    const bool all_definitions_ready = std::all_of(
        m_draft.zones().begin(), m_draft.zones().end(),
        [](const TextureMappingZone &zone) {
            return zone.definition_executable();
        });
    const TextureMappingZone *zone =
        m_draft.zone_from_stable_id(stable_id);
    if (image_path.empty() || zone == nullptr ||
        !zone->ready_for_assignment() || m_draft.read_only_protected() ||
        !m_draft.layout().executable() || !all_definitions_ready ||
        !projection_layout_unchanged())
        return false;

    m_project_stable_id = stable_id;
    m_project_image_path = image_path;
    return true;
}

void TextureMappingDialog::on_reset_protected()
{
    if (!m_draft.read_only_protected())
        return;
    const int answer = show_dialog_message(
        _L("Resetting permanently discards the protected texture mapping definitions. Continue?"),
        _L("Reset protected data"), wxYES_NO | wxNO_DEFAULT | wxICON_WARNING, this);
    if (answer != wxYES)
        return;
    m_draft.reset(m_id_context);
    rebuild_zone_list();
}

void TextureMappingDialog::on_accept(int return_code)
{
    bool all_definitions_ready = true;
    for (const TextureMappingZone &zone : m_draft.zones())
        all_definitions_ready = all_definitions_ready && zone.definition_executable();
    const bool definitions_ready =
        !m_draft.read_only_protected() && m_draft.layout().executable() &&
        all_definitions_ready;
    const bool definitions_changed =
        m_draft.serialize_definitions() != m_initial_definitions;
    const bool global_settings_changed =
        m_global_settings.serialize() != m_initial_global_settings;
    if (!definitions_ready &&
        (definitions_changed || !global_settings_changed))
        return;

    // Both result objects are serialized before leaving the modal so the caller
    // receives canonical schema data. Preview-only changes remain independent
    // when the zone definitions are protected or awaiting repair.
    (void)m_draft.serialize_definitions();
    (void)m_global_settings.serialize();
    EndModal(return_code);
}

TextureMappingAdvancedOptionsDialog::TextureMappingAdvancedOptionsDialog(
    wxWindow *parent, const TextureMappingZone &zone)
    : DPIDialog(parent, wxID_ANY, _L("Texture Mapping Options"),
                wxDefaultPosition, wxDefaultSize,
                wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
    , m_result(zone)
{
    auto *top = new wxBoxSizer(wxVERTICAL);
    auto *selector_row = new wxBoxSizer(wxHORIZONTAL);
    selector_row->Add(new wxStaticText(this, wxID_ANY, _L("Options")), 0,
                      wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(10));
    auto *page_selector = new wxChoice(this, wxID_ANY);
    page_selector->Append(_L("Image Options"));
    page_selector->Append(_L("Filament Calibration"));
    page_selector->Append(_L("Modulation Mode"));
    page_selector->SetSelection(0);
    selector_row->Add(page_selector, 1, wxALIGN_CENTER_VERTICAL);
    top->Add(selector_row, 0, wxEXPAND | wxALL, FromDIP(12));

    auto *book = new wxSimplebook(this, wxID_ANY, wxDefaultPosition,
                                  wxSize(FromDIP(430), FromDIP(260)));

    auto *image_page = new wxPanel(book);
    auto *image_sizer = new wxBoxSizer(wxVERTICAL);
    auto *target_row = new wxBoxSizer(wxHORIZONTAL);
    target_row->Add(new wxStaticText(image_page, wxID_ANY,
                                    _L("Interpret texture color as")),
                    0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(10));
    auto *target_choice = new wxChoice(image_page, wxID_ANY);
    target_choice->Append(_L("Target color"));
    target_choice->SetSelection(0);
    target_choice->Enable(false);
    target_row->Add(target_choice, 1, wxALIGN_CENTER_VERTICAL);
    image_sizer->Add(target_row, 0, wxEXPAND | wxALL, FromDIP(12));

    auto *metric_row = new wxBoxSizer(wxHORIZONTAL);
    metric_row->Add(new wxStaticText(image_page, wxID_ANY, _L("Color distance")),
                   0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(10));
    auto *metric_choice = new wxChoice(image_page, wxID_ANY);
    metric_choice->Append(_L("Oklab soft cap dark correction"));
    metric_choice->Append(_L("Oklab"));
    metric_choice->Append(_L("RGB"));
    switch (m_result.solver_options.color_metric) {
    case ColorMetric::Oklab: metric_choice->SetSelection(1); break;
    case ColorMetric::RGB:   metric_choice->SetSelection(2); break;
    default:                metric_choice->SetSelection(0); break;
    }
    metric_row->Add(metric_choice, 1, wxALIGN_CENTER_VERTICAL);
    image_sizer->Add(metric_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM,
                     FromDIP(12));
    metric_choice->Bind(wxEVT_CHOICE, [this, metric_choice](wxCommandEvent &) {
        switch (metric_choice->GetSelection()) {
        case 1: m_result.solver_options.color_metric = ColorMetric::Oklab; break;
        case 2: m_result.solver_options.color_metric = ColorMetric::RGB; break;
        default: m_result.solver_options.color_metric = ColorMetric::OklabSoftCap4Dark4; break;
        }
    });

    auto *gamma_row = new wxBoxSizer(wxHORIZONTAL);
    gamma_row->Add(new wxStaticText(image_page, wxID_ANY, _L("Tone gamma")),
                   0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(10));
    auto *gamma = new wxSpinCtrlDouble(image_page, wxID_ANY, wxEmptyString,
                                       wxDefaultPosition, wxSize(FromDIP(110), -1),
                                       wxSP_ARROW_KEYS, 0.5, 3.0,
                                       m_result.sidewall_options.tone_gamma, 0.05);
    gamma->SetDigits(2);
    gamma_row->Add(gamma, 0, wxALIGN_CENTER_VERTICAL);
    gamma_row->Add(new wxStaticText(image_page, wxID_ANY, "x"), 0,
                   wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(6));
    image_sizer->Add(gamma_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM,
                     FromDIP(12));

    auto *dithering = new wxCheckBox(image_page, wxID_ANY,
                                     _L("Enable dithering"));
    dithering->SetValue(m_result.solver_options.dithering_enabled);
    image_sizer->Add(dithering, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(12));
    auto *dither_method = new wxChoice(image_page, wxID_ANY);
    dither_method->Append(_L("Ordered Bayer"));
    dither_method->SetSelection(0);
    dither_method->Enable(dithering->GetValue());
    image_sizer->Add(dither_method, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM,
                     FromDIP(12));
    image_page->SetSizer(image_sizer);
    book->AddPage(image_page, _L("Image Options"));

    auto update_gamma = [this, gamma]() {
        m_result.sidewall_options.tone_gamma = float(gamma->GetValue());
    };
    gamma->Bind(wxEVT_SPINCTRLDOUBLE,
                [update_gamma](wxSpinDoubleEvent &) { update_gamma(); });
    gamma->Bind(wxEVT_TEXT,
                [update_gamma](wxCommandEvent &) { update_gamma(); });
    dithering->Bind(wxEVT_CHECKBOX,
        [this, dithering, dither_method](wxCommandEvent &) {
            m_result.solver_options.dithering_enabled = dithering->GetValue();
            m_result.solver_options.dithering_method =
                ColorDitheringMethod::OrderedBayer;
            dither_method->Enable(dithering->GetValue());
        });

    auto *calibration_page = new wxPanel(book);
    auto *calibration_sizer = new wxBoxSizer(wxVERTICAL);
    auto *calibration_mode = new wxChoice(calibration_page, wxID_ANY);
    calibration_mode->Append(_L("None"));
    calibration_mode->Append(_L("Absolute TD"));
    calibration_mode->Append(_L("Neighbour TD"));
    switch (m_result.sidewall_options.td_calibration_mode) {
    case TextureMappingTDCalibrationMode::None:
        calibration_mode->SetSelection(0);
        break;
    case TextureMappingTDCalibrationMode::Neighbor:
        calibration_mode->SetSelection(2);
        break;
    case TextureMappingTDCalibrationMode::Absolute:
    default:
        calibration_mode->SetSelection(1);
        break;
    }
    calibration_sizer->Add(calibration_mode, 0,
                           wxEXPAND | wxALL, FromDIP(12));

    std::vector<float> td_values =
        m_result.sidewall_options.component_transmission_distances_mm;
    td_values.resize(m_result.component_ids.size(), 0.f);
    m_result.sidewall_options.component_transmission_distances_mm = td_values;
    std::vector<wxSpinCtrlDouble *> td_controls;
    td_controls.reserve(m_result.component_ids.size());
    for (size_t index = 0; index < m_result.component_ids.size(); ++index) {
        auto *row = new wxBoxSizer(wxHORIZONTAL);
        row->Add(new wxStaticText(
                     calibration_page, wxID_ANY,
                     wxString::Format(_L("F%u transmission distance"),
                                      m_result.component_ids[index])),
                 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(10));
        auto *value = new wxSpinCtrlDouble(
            calibration_page, wxID_ANY, wxEmptyString, wxDefaultPosition,
            wxSize(FromDIP(120), -1), wxSP_ARROW_KEYS, 0.0, 50.0,
            td_values[index], 0.10);
        value->SetDigits(2);
        row->Add(value, 0, wxALIGN_CENTER_VERTICAL);
        row->Add(new wxStaticText(calibration_page, wxID_ANY, _L("mm")), 0,
                 wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(6));
        calibration_sizer->Add(row, 0,
                               wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM,
                               FromDIP(12));
        td_controls.emplace_back(value);
    }
    auto *td_notice = new wxStaticText(
        calibration_page, wxID_ANY,
        _L("All TD values are zero. Calibration has no optical effect until non-zero values are entered."));
    td_notice->SetForegroundColour(wxColour(184, 117, 0));
    td_notice->Wrap(FromDIP(400));
    calibration_sizer->Add(td_notice, 0,
                           wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM,
                           FromDIP(12));
    calibration_page->SetSizer(calibration_sizer);
    book->AddPage(calibration_page, _L("Filament Calibration"));

    auto update_td_state = [this, calibration_page, calibration_mode, td_controls, td_notice]() {
        switch (calibration_mode->GetSelection()) {
        case 0:
            m_result.sidewall_options.td_calibration_mode =
                TextureMappingTDCalibrationMode::None;
            break;
        case 2:
            m_result.sidewall_options.td_calibration_mode =
                TextureMappingTDCalibrationMode::Neighbor;
            break;
        case 1:
        default:
            m_result.sidewall_options.td_calibration_mode =
                TextureMappingTDCalibrationMode::Absolute;
            break;
        }
        bool all_zero = true;
        for (size_t index = 0; index < td_controls.size(); ++index) {
            const float value = float(td_controls[index]->GetValue());
            m_result.sidewall_options.component_transmission_distances_mm[index] =
                value;
            all_zero = all_zero && std::abs(value) < 0.0001f;
            td_controls[index]->Enable(calibration_mode->GetSelection() != 0);
        }
        td_notice->Show(calibration_mode->GetSelection() != 0 && all_zero);
        calibration_page->Layout();
    };
    calibration_mode->Bind(wxEVT_CHOICE,
        [update_td_state](wxCommandEvent &) { update_td_state(); });
    for (wxSpinCtrlDouble *value : td_controls) {
        value->Bind(wxEVT_SPINCTRLDOUBLE,
            [update_td_state](wxSpinDoubleEvent &) { update_td_state(); });
        value->Bind(wxEVT_TEXT,
            [update_td_state](wxCommandEvent &) { update_td_state(); });
    }
    update_td_state();

    auto *modulation_page = new wxPanel(book);
    auto *modulation_sizer = new wxBoxSizer(wxVERTICAL);
    modulation_sizer->Add(new wxStaticText(
        modulation_page, wxID_ANY,
        _L("Choose how perimeter geometry carries the sidewall color signal.")),
        0, wxEXPAND | wxALL, FromDIP(12));
    auto *modulation_mode = new wxChoice(modulation_page, wxID_ANY);
    modulation_mode->Append(_L("Line width modulation"));
    modulation_mode->Append(_L("Perimeter path modulation v2"));
    modulation_mode->SetSelection(
        m_result.sidewall_options.modulation_mode ==
                TextureMappingModulationMode::PerimeterPathV2 ? 1 : 0);
    modulation_sizer->Add(modulation_mode, 0,
                          wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM,
                          FromDIP(12));
    modulation_page->SetSizer(modulation_sizer);
    book->AddPage(modulation_page, _L("Modulation Mode"));
    modulation_mode->Bind(wxEVT_CHOICE,
        [this, modulation_mode](wxCommandEvent &) {
            m_result.sidewall_options.modulation_mode =
                modulation_mode->GetSelection() == 1 ?
                    TextureMappingModulationMode::PerimeterPathV2 :
                    TextureMappingModulationMode::LineWidth;
        });

    top->Add(book, 1, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(12));
    auto *buttons = new wxStdDialogButtonSizer;
    buttons->AddButton(new wxButton(this, wxID_OK, _L("OK")));
    buttons->AddButton(new wxButton(this, wxID_CANCEL, _L("Cancel")));
    buttons->Realize();
    top->Add(buttons, 0, wxEXPAND | wxALL, FromDIP(12));

    page_selector->Bind(wxEVT_CHOICE,
        [book, page_selector](wxCommandEvent &) {
            book->SetSelection(page_selector->GetSelection());
        });

    SetSizerAndFit(top);
    SetMinSize(wxSize(FromDIP(500), FromDIP(390)));
    SetSize(wxSize(FromDIP(540), FromDIP(480)));
    CentreOnParent();
}

void TextureMappingAdvancedOptionsDialog::on_dpi_changed(const wxRect &)
{
    SetMinSize(wxSize(FromDIP(500), FromDIP(390)));
    Layout();
}

} // namespace GUI
} // namespace Slic3r
