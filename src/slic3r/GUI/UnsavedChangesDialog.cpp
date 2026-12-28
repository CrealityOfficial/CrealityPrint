#include "UnsavedChangesDialog.hpp"
#include "Widgets/DialogRaster.hpp"
#include "Widgets/ButtonPaint.hpp"
#include "Widgets/DialogScroll.hpp"

#include <cstddef>
#include <exception>
#include <set>
#include <string>
#include <vector>
#include <boost/algorithm/string.hpp>
#include <boost/optional.hpp>
#include <boost/log/trivial.hpp>

#include <wx/tokenzr.h>
#include <wx/display.h>
#include <wx/dcclient.h>

#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Color.hpp"
#include "format.hpp"
#include "GUI_App.hpp"
#include "Plater.hpp"
#include "Tab.hpp"
#include "ExtraRenderers.hpp"
#include "wxExtensions.hpp"
#include "SavePresetDialog.hpp"
#include "MainFrame.hpp"
#include "MsgDialog.hpp"
#include "TestHelper.hpp"

#include "PresetComboBoxes.hpp"
#include "Widgets/RoundedRectangle.hpp"
#include "Widgets/CheckBox.hpp"
#include "libslic3r/common_header/common_header.h"
using boost::optional;

#ifdef __linux__
#define wxLinux true
#else
#define wxLinux false
#endif

namespace Slic3r {

namespace GUI {

wxDEFINE_EVENT(EVT_DIFF_DIALOG_TRANSFER, SimpleEvent);


// ----------------------------------------------------------------------------
//                  ModelNode: a node inside DiffModel
// ----------------------------------------------------------------------------

static const std::map<Preset::Type, std::string> type_icon_names = {
    {Preset::TYPE_PRINT,        "cog"           },
    {Preset::TYPE_SLA_PRINT,    "cog"           },
    {Preset::TYPE_FILAMENT,     "spool"         },
    {Preset::TYPE_SLA_MATERIAL, "blank_16"      },
    {Preset::TYPE_PRINTER,      "printer"       },
};

static std::string get_icon_name(Preset::Type type, PrinterTechnology pt) {
    return pt == ptSLA && type == Preset::TYPE_PRINTER ? "sla_printer" : type_icon_names.at(type);
}

static std::string def_text_color()
{
    wxColour def_colour = wxGetApp().get_label_clr_default();//wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOWTEXT);
    return encode_color(ColorRGB(def_colour.Red(), def_colour.Green(), def_colour.Blue()));
}
static std::string grey     = "#808080";
static std::string orange   = "#ed6b21";

static void color_string(wxString& str, const std::string& color)
{
#if defined(SUPPORTS_MARKUP) && !defined(__APPLE__)
    str = from_u8((boost::format("<span color=\"%1%\">%2%</span>") % color % into_u8(str)).str());
#endif
}

static void make_string_bold(wxString& str)
{
#if defined(SUPPORTS_MARKUP) && !defined(__APPLE__)
    str = from_u8((boost::format("<b>%1%</b>") % into_u8(str)).str());
#endif
}

// preset(root) node
ModelNode::ModelNode(Preset::Type preset_type, wxWindow* parent_win, const wxString& text, const std::string& icon_name) :
    m_parent_win(parent_win),
    m_parent(nullptr),
    m_preset_type(preset_type),
    m_icon_name(icon_name),
    m_text(text)
{
    UpdateIcons();
}

// category node
ModelNode::ModelNode(ModelNode* parent, const wxString& text, const std::string& icon_name) :
    m_parent_win(parent->m_parent_win),
    m_parent(parent),
    m_icon_name(icon_name),
    m_text(text)
{
    UpdateIcons();
}

// group node
ModelNode::ModelNode(ModelNode* parent, const wxString& text) :
    m_parent_win(parent->m_parent_win),
    m_parent(parent),
    m_icon_name("node_dot"),
    m_text(text)
{
    UpdateIcons();
}

#ifdef __linux__
wxIcon ModelNode::get_bitmap(const wxString& color)
#else
wxBitmap ModelNode::get_bitmap(const wxString& color)
#endif // __linux__
{
    /* It's supposed that standard size of an icon is 48px*16px for 100% scaled display.
     * So set sizes for solid_colored icons used for filament preset
     * and scale them in respect to em_unit value
     */
    const double em = em_unit(m_parent_win);
    const int icon_width    = lround(6.4 * em);
    const int icon_height   = lround(1.6 * em);

    BitmapCache bmp_cache;
    ColorRGB rgb;
    decode_color(into_u8(color), rgb);
    // there is no need to scale created solid bitmap
#ifndef __linux__
    return bmp_cache.mksolid(icon_width, icon_height, rgb, true);
#else
    wxIcon icon;
    icon.CopyFromBitmap(bmp_cache.mksolid(icon_width, icon_height, rgb, true));
    return icon;
#endif // __linux__
}

// option node
ModelNode::ModelNode(ModelNode* parent, const wxString& text, const wxString& old_value, const wxString& new_value) :
    m_parent(parent),
    m_old_color(old_value.StartsWith("#") ? old_value : ""),
    m_new_color(new_value.StartsWith("#") ? new_value : ""),
    m_icon_name("empty"),
    m_text(text),
    m_old_value(old_value),
    m_new_value(new_value),
    m_container(false)
{
    // check if old/new_value is color
    if (m_old_color.IsEmpty()) {
        if (!m_new_color.IsEmpty())
            m_old_value = _L("Undef");
    }
    else {
        m_old_color_bmp = get_bitmap(m_old_color);
        m_old_value.Clear();
    }

    if (m_new_color.IsEmpty()) {
        if (!m_old_color.IsEmpty())
            m_new_value = _L("Undef");
    }
    else {
        m_new_color_bmp = get_bitmap(m_new_color);
        m_new_value.Clear();
    }

    // "color" strings
    color_string(m_old_value, def_text_color());
    color_string(m_new_value, orange);

    UpdateIcons();
}

void ModelNode::UpdateEnabling()
{
    auto change_text_color = [](wxString& str, const std::string& clr_from, const std::string& clr_to)
    {
#if defined(SUPPORTS_MARKUP) && !defined(__APPLE__)
        std::string old_val = into_u8(str);
        boost::replace_all(old_val, clr_from, clr_to);
        str = from_u8(old_val);
#endif
    };

    if (!m_toggle) {
        change_text_color(m_text,      def_text_color(), grey);
        change_text_color(m_old_value, def_text_color(), grey);
        change_text_color(m_new_value, orange,grey);
    }
    else {
        change_text_color(m_text,      grey, def_text_color());
        change_text_color(m_old_value, grey, def_text_color());
        change_text_color(m_new_value, grey, orange);
    }
    // update icons for the colors
    UpdateIcons();
}

void ModelNode::UpdateIcons()
{
    // update icons for the colors, if any exists
    if (!m_old_color.IsEmpty())
        m_old_color_bmp = get_bitmap(m_toggle ? m_old_color : wxString::FromUTF8(grey.c_str()));
    if (!m_new_color.IsEmpty())
        m_new_color_bmp = get_bitmap(m_toggle ? m_new_color : wxString::FromUTF8(grey.c_str()));

    // update main icon, if any exists
    if (m_icon_name.empty())
        return;

#ifdef __linux__
    m_icon.CopyFromBitmap(create_scaled_bitmap(m_icon_name, m_parent_win, 16, !m_toggle));
#else
    m_icon = create_scaled_bitmap(m_icon_name, m_parent_win, 16, !m_toggle);
#endif //__linux__
}


// ----------------------------------------------------------------------------
//                          DiffModel
// ----------------------------------------------------------------------------

DiffModel::DiffModel(wxWindow* parent) :
    m_parent_win(parent)
{
}

wxDataViewItem DiffModel::AddPreset(Preset::Type type, wxString preset_name, PrinterTechnology pt)
{
    // "color" strings
    color_string(preset_name, def_text_color());
    make_string_bold(preset_name);

    auto preset = new ModelNode(type, m_parent_win, preset_name, get_icon_name(type, pt));
    m_preset_nodes.emplace_back(preset);

    wxDataViewItem child((void*)preset);
    wxDataViewItem parent(nullptr);

    ItemAdded(parent, child);
    return child;
}

ModelNode* DiffModel::AddOption(ModelNode* group_node, wxString option_name, wxString old_value, wxString new_value)
{
    group_node->Append(std::make_unique<ModelNode>(group_node, option_name, old_value, new_value));
    ModelNode* option = group_node->GetChildren().back().get();
    wxDataViewItem group_item = wxDataViewItem((void*)group_node);
    ItemAdded(group_item, wxDataViewItem((void*)option));

    m_ctrl->Expand(group_item);
    return option;
}

ModelNode* DiffModel::AddOptionWithGroup(ModelNode* category_node, wxString group_name, wxString option_name, wxString old_value, wxString new_value)
{
    category_node->Append(std::make_unique<ModelNode>(category_node, group_name));
    ModelNode* group_node = category_node->GetChildren().back().get();
    ItemAdded(wxDataViewItem((void*)category_node), wxDataViewItem((void*)group_node));

    return AddOption(group_node, option_name, old_value, new_value);
}

ModelNode* DiffModel::AddOptionWithGroupAndCategory(ModelNode* preset_node, wxString category_name, wxString group_name,
                                            wxString option_name, wxString old_value, wxString new_value, const std::string category_icon_name)
{
    preset_node->Append(std::make_unique<ModelNode>(preset_node, category_name, category_icon_name));
    ModelNode* category_node = preset_node->GetChildren().back().get();
    ItemAdded(wxDataViewItem((void*)preset_node), wxDataViewItem((void*)category_node));

    return AddOptionWithGroup(category_node, group_name, option_name, old_value, new_value);
}

wxDataViewItem DiffModel::AddOption(Preset::Type type, wxString category_name, wxString group_name, wxString option_name,
                                              wxString old_value, wxString new_value, const std::string category_icon_name)
{
    // "color" strings
    color_string(category_name, def_text_color());
    color_string(group_name,    def_text_color());
    color_string(option_name,   def_text_color());

    // "make" strings bold
    make_string_bold(category_name);
    make_string_bold(group_name);

    // add items
    for (std::unique_ptr<ModelNode>& preset : m_preset_nodes)
        if (preset->type() == type)
        {
            for (std::unique_ptr<ModelNode> &category : preset->GetChildren())
                if (category->text() == category_name)
                {
                    for (std::unique_ptr<ModelNode> &group : category->GetChildren())
                        if (group->text() == group_name)
                            return wxDataViewItem((void*)AddOption(group.get(), option_name, old_value, new_value));

                    return wxDataViewItem((void*)AddOptionWithGroup(category.get(), group_name, option_name, old_value, new_value));
                }

            return wxDataViewItem((void*)AddOptionWithGroupAndCategory(preset.get(), category_name, group_name, option_name, old_value, new_value, category_icon_name));
        }

    return wxDataViewItem(nullptr);
}

static void update_children(ModelNode* parent)
{
    if (parent->IsContainer()) {
        bool toggle = parent->IsToggled();
        for (std::unique_ptr<ModelNode> &child : parent->GetChildren()) {
            child->Toggle(toggle);
            child->UpdateEnabling();
            update_children(child.get());
        }
    }
}

static void update_parents(ModelNode* node)
{
    ModelNode* parent = node->GetParent();
    if (parent) {
        bool toggle = false;
        for (std::unique_ptr<ModelNode> &child : parent->GetChildren()) {
            if (child->IsToggled()) {
                toggle = true;
                break;
            }
        }
        parent->Toggle(toggle);
        parent->UpdateEnabling();
        update_parents(parent);
    }
}

void DiffModel::UpdateItemEnabling(wxDataViewItem item)
{
    assert(item.IsOk());
    ModelNode* node = static_cast<ModelNode*>(item.GetID());
    node->UpdateEnabling();

    update_children(node);
    update_parents(node);
}

bool DiffModel::IsEnabledItem(const wxDataViewItem& item)
{
    assert(item.IsOk());
    ModelNode* node = static_cast<ModelNode*>(item.GetID());
    return node->IsToggled();
}

void DiffModel::GetValue(wxVariant& variant, const wxDataViewItem& item, unsigned int col) const
{
    assert(item.IsOk());

    ModelNode* node = static_cast<ModelNode*>(item.GetID());
    switch (col)
    {
    case colToggle:
        variant = node->m_toggle;
        break;
#ifdef __linux__
    case colIconText:
        variant << wxDataViewIconText(node->m_text, node->m_icon);
        break;
    case colOldValue:
        variant << wxDataViewIconText(node->m_old_value, node->m_old_color_bmp);
        break;
    case colNewValue:
        variant << wxDataViewIconText(node->m_new_value, node->m_new_color_bmp);
        break;
#else
    case colIconText:
        variant << DataViewBitmapText(node->m_text, node->m_icon);
        break;
    case colOldValue:
        variant << DataViewBitmapText(node->m_old_value, node->m_old_color_bmp);
        break;
    case colNewValue:
        variant << DataViewBitmapText(node->m_new_value, node->m_new_color_bmp);
        break;
#endif //__linux__

    default:
        wxLogError("DiffModel::GetValue: wrong column %d", col);
    }
}

bool DiffModel::SetValue(const wxVariant& variant, const wxDataViewItem& item, unsigned int col)
{
    assert(item.IsOk());

    ModelNode* node = static_cast<ModelNode*>(item.GetID());
    switch (col)
    {
    case colToggle:
        node->m_toggle = variant.GetBool();
        return true;
#ifdef __linux__
    case colIconText: {
        wxDataViewIconText data;
        data << variant;
        node->m_icon = data.GetIcon();
        node->m_text = data.GetText();
        return true; }
    case colOldValue: {
        wxDataViewIconText data;
        data << variant;
        node->m_old_color_bmp   = data.GetIcon();
        node->m_old_value       = data.GetText();
        return true; }
    case colNewValue: {
        wxDataViewIconText data;
        data << variant;
        node->m_new_color_bmp   = data.GetIcon();
        node->m_new_value       = data.GetText();
        return true; }
#else
    case colIconText: {
        DataViewBitmapText data;
        data << variant;
        node->m_icon = data.GetBitmap();
        node->m_text = data.GetText();
        return true; }
    case colOldValue: {
        DataViewBitmapText data;
        data << variant;
        node->m_old_color_bmp   = data.GetBitmap();
        node->m_old_value       = data.GetText();
        return true; }
    case colNewValue: {
        DataViewBitmapText data;
        data << variant;
        node->m_new_color_bmp   = data.GetBitmap();
        node->m_new_value       = data.GetText();
        return true; }
#endif //__linux__
    default:
        wxLogError("DiffModel::SetValue: wrong column");
    }
    return false;
}

bool DiffModel::IsEnabled(const wxDataViewItem& item, unsigned int col) const
{
    assert(item.IsOk());
    if (col == colToggle)
        return true;

    // disable unchecked nodes
    return (static_cast<ModelNode*>(item.GetID()))->IsToggled();
}

wxDataViewItem DiffModel::GetParent(const wxDataViewItem& item) const
{
    // the invisible root node has no parent
    if (!item.IsOk())
        return wxDataViewItem(nullptr);

    ModelNode* node = static_cast<ModelNode*>(item.GetID());

    if (node->IsRoot())
        return wxDataViewItem(nullptr);

    return wxDataViewItem((void*)node->GetParent());
}

bool DiffModel::IsContainer(const wxDataViewItem& item) const
{
    // the invisble root node can have children
    if (!item.IsOk())
        return true;

    ModelNode* node = static_cast<ModelNode*>(item.GetID());
    return node->IsContainer();
}

unsigned int DiffModel::GetChildren(const wxDataViewItem& parent, wxDataViewItemArray& array) const
{
    ModelNode* parent_node = (ModelNode*)parent.GetID();

    const ModelNodePtrArray& children = parent_node ? parent_node->GetChildren() : m_preset_nodes;
    for (const std::unique_ptr<ModelNode>& child : children)
        array.Add(wxDataViewItem((void*)child.get()));

    return array.Count();
}


wxString DiffModel::GetColumnType(unsigned int col) const
{
    switch (col)
    {
    case colToggle:
        return "bool";
    case colIconText:
    case colOldValue:
    case colNewValue:
    default:
        return "DataViewBitmapText";//"string";
    }
}

static void rescale_children(ModelNode* parent)
{
    if (parent->IsContainer()) {
        for (std::unique_ptr<ModelNode> &child : parent->GetChildren()) {
            child->UpdateIcons();
            rescale_children(child.get());
        }
    }
}

void DiffModel::Rescale()
{
    for (std::unique_ptr<ModelNode> &node : m_preset_nodes) {
        node->UpdateIcons();
        rescale_children(node.get());
    }
}

wxDataViewItem DiffModel::Delete(const wxDataViewItem& item)
{
    auto ret_item = wxDataViewItem(nullptr);
    ModelNode* node = static_cast<ModelNode*>(item.GetID());
    if (!node)      // happens if item.IsOk()==false
        return ret_item;

    // first remove the node from the parent's array of children;
    // NOTE: m_preset_nodes is only a vector of _pointers_
    //       thus removing the node from it doesn't result in freeing it
    ModelNodePtrArray& children = node->GetChildren();
    // Delete all children
    while (!children.empty())
        Delete(wxDataViewItem(children.back().get()));

    auto node_parent = node->GetParent();
    wxDataViewItem parent(node_parent);

    ModelNodePtrArray& parents_children = node_parent ? node_parent->GetChildren() : m_preset_nodes;
    auto it = find_if(parents_children.begin(), parents_children.end(),
                      [node](std::unique_ptr<ModelNode>& child) { return child.get() == node; });
    assert(it != parents_children.end());
    it = parents_children.erase(it);

    if (it != parents_children.end())
        ret_item = wxDataViewItem(it->get());

    // set m_container to FALSE if parent has no child
    if (node_parent) {
#ifndef __WXGTK__
        if (node_parent->GetChildCount() == 0)
            node_parent->m_container = false;
#endif //__WXGTK__
        ret_item = parent;
    }

    // notify control
    ItemDeleted(parent, item);
    return ret_item;
}

void DiffModel::Clear()
{
    while (!m_preset_nodes.empty())
        Delete(wxDataViewItem(m_preset_nodes.back().get()));
}


static std::string get_pure_opt_key(std::string opt_key)
{
    const int pos = opt_key.find("#");
    if (pos > 0)
        boost::erase_tail(opt_key, opt_key.size() - pos);
    return opt_key;
}

// ----------------------------------------------------------------------------
//                  DiffViewCtrl
// ----------------------------------------------------------------------------

DiffViewCtrl::DiffViewCtrl(wxWindow* parent, wxSize size)
    : wxDataViewCtrl(parent, wxID_ANY, wxDefaultPosition, size, wxDV_VARIABLE_LINE_HEIGHT | wxDV_ROW_LINES
#ifdef _WIN32
        | wxBORDER_SIMPLE
#endif
    ),
    m_em_unit(em_unit(parent))
{
    model = new DiffModel(parent);
    this->AssociateModel(model);
    model->SetAssociatedControl(this);

    this->Bind(wxEVT_DATAVIEW_ITEM_CONTEXT_MENU, &DiffViewCtrl::context_menu, this);
    this->Bind(wxEVT_DATAVIEW_ITEM_ACTIVATED,    &DiffViewCtrl::context_menu, this);
    this->Bind(wxEVT_DATAVIEW_ITEM_VALUE_CHANGED, &DiffViewCtrl::item_value_changed, this);
}

DiffViewCtrl::~DiffViewCtrl() { 
    this->AssociateModel(nullptr);
    delete model;
}

void DiffViewCtrl::AppendBmpTextColumn(const wxString& label, unsigned model_column, int width, bool set_expander/* = false*/)
{
    m_columns_width.emplace(this->GetColumnCount(), width);
#ifdef __linux__
    wxDataViewIconTextRenderer* rd = new wxDataViewIconTextRenderer();
#ifdef SUPPORTS_MARKUP
    rd->EnableMarkup(true);
#endif
    wxDataViewColumn* column = new wxDataViewColumn(label, rd, model_column, width * m_em_unit, wxALIGN_TOP, wxDATAVIEW_COL_RESIZABLE | wxDATAVIEW_CELL_INERT);
#else
    wxDataViewColumn* column = new wxDataViewColumn(label, new BitmapTextRenderer(true, wxDATAVIEW_CELL_INERT), model_column, width * m_em_unit, wxALIGN_TOP, wxDATAVIEW_COL_RESIZABLE);
#endif //__linux__
    this->AppendColumn(column);
    if (set_expander)
        this->SetExpanderColumn(column);

}

void DiffViewCtrl::AppendToggleColumn_(const wxString& label, unsigned model_column, int width)
{
    m_columns_width.emplace(this->GetColumnCount(), width);
    AppendToggleColumn(label, model_column, wxDATAVIEW_CELL_ACTIVATABLE, width * m_em_unit);
    bind_checkbox_column(*this, model_column);
}

void DiffViewCtrl::Rescale(int em /*= 0*/)
{
    if (em > 0) {
        for (auto item : m_columns_width)
            GetColumn(item.first)->SetWidth(item.second * em);
        m_em_unit = em;
    }

    model->Rescale();
    Refresh();
}


void DiffViewCtrl::Append(  const std::string& opt_key, Preset::Type type,
                            wxString category_name, wxString group_name, wxString option_name,
                            wxString old_value, wxString new_value, const std::string category_icon_name,
                            bool preserve_option_index)
{
    ItemData item_data = { opt_key, option_name, old_value, new_value, type };
    item_data.preserve_option_index = preserve_option_index;

    wxString old_val = get_short_string(item_data.old_val);
    wxString new_val = get_short_string(item_data.new_val);
    if (old_val != item_data.old_val || new_val != item_data.new_val)
        item_data.is_long = true;

    m_items_map.emplace(model->AddOption(type, category_name, group_name, option_name, old_val, new_val, category_icon_name), item_data);

}

void DiffViewCtrl::Clear()
{
    model->Clear();
    m_items_map.clear();
}

wxString DiffViewCtrl::get_short_string(wxString full_string)
{
    size_t max_len = 30;
    if (full_string.IsEmpty() || full_string.StartsWith("#") ||
        (full_string.Find("\n") == wxNOT_FOUND && full_string.Length() < max_len))
        return full_string;

    m_has_long_strings = true;

    int n_pos = full_string.Find("\n");
    if (n_pos != wxNOT_FOUND && n_pos < (int)max_len)
        max_len = n_pos;

    full_string.Truncate(max_len);
    return full_string + dots;
}

void DiffViewCtrl::context_menu(wxDataViewEvent& event)
{
    if (!m_has_long_strings)
        return;

    wxDataViewItem item = event.GetItem();
    if (!item) {
        wxPoint mouse_pos = wxGetMousePosition() - this->GetScreenPosition();
        wxDataViewColumn* col = nullptr;
        this->HitTest(mouse_pos, item, col);

        if (!item)
            item = this->GetSelection();

        if (!item)
            return;
    }

    auto it = m_items_map.find(item);
    if (it == m_items_map.end() || !it->second.is_long)
        return;

    size_t column_cnt = this->GetColumnCount();
    const wxString old_value_header = this->GetColumn(column_cnt - 2)->GetTitle();
    const wxString new_value_header = this->GetColumn(column_cnt - 1)->GetTitle();
    FullCompareDialog(wxGetTopLevelParent(this), it->second.opt_name, it->second.old_val, it->second.new_val,
                      old_value_header, new_value_header).ShowModal();

#ifdef __WXOSX__
    wxWindow* parent = this->GetParent();
    if (parent && parent->IsShown()) {
        // if this dialog is shown it have to be Hide and show again to be placed on the very Top of windows
        parent->Hide();
        parent->Show();
    }
#endif // __WXOSX__
}

void DiffViewCtrl::item_value_changed(wxDataViewEvent& event)
{
    if (event.GetColumn() != DiffModel::colToggle)
        return;

    wxDataViewItem item = event.GetItem();

    model->UpdateItemEnabling(item);
    Refresh();

    // update an enabling of the "save/move" buttons
    m_empty_selection = selected_options().empty();
}

bool DiffViewCtrl::has_unselected_options()
{
    for (auto item : m_items_map)
        if (!model->IsEnabledItem(item.first))
            return true;

    return false;
}

std::vector<std::string> DiffViewCtrl::options(Preset::Type type, bool selected)
{
    std::vector<std::string> ret;

    for (auto item : m_items_map) {
        if (item.second.type == type && model->IsEnabledItem(item.first) == selected)
            ret.emplace_back(item.second.preserve_option_index ? item.second.opt_key : get_pure_opt_key(item.second.opt_key));
    }

    return ret;
}

std::vector<std::string> DiffViewCtrl::selected_options()
{
    std::vector<std::string> ret;

    for (auto item : m_items_map)
        if (model->IsEnabledItem(item.first))
            ret.emplace_back(item.second.preserve_option_index ? item.second.opt_key : get_pure_opt_key(item.second.opt_key));

    return ret;
}


//------------------------------------------
//          UnsavedChangesDialog
//------------------------------------------

static std::string none{"none"};
#define UNSAVE_CHANGE_DIALOG_BUTTON_SIZE wxSize(FromDIP(70), FromDIP(24))

namespace {
constexpr int changes_scrollbar_width = 12;

class ChangesList final : public SettingsScrolledWindow
{
public:
    ChangesList(wxWindow* parent, wxWindow* scrollbar)
        : SettingsScrolledWindow(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxVSCROLL)
    {
        SetBackgroundColour(DialogStyle::Surface());
        AttachScrollbar(scrollbar, 1, true, ScrollBackground::Solid);
#ifdef __WXMSW__
        SetScrollRate(0, 1);
        const auto wheel = [this](wxMouseEvent& event) {
            if (!HandlePixelScrollWheel(event)) event.Skip();
        };
        Bind(wxEVT_MOUSEWHEEL, wheel);
        scrollbar->Bind(wxEVT_MOUSEWHEEL, wheel);
#else
        SetScrollRate(0, FromDIP(8));
#endif
    }
};

wxPanel* change_row(wxWindow* parent, const wxColour& background, int height)
{
    auto* row = new wxPanel(parent);
    row->SetBackgroundColour(background);
    row->SetMinSize(wxSize(0, parent->FromDIP(height)));
    row->SetSizer(new wxBoxSizer(wxHORIZONTAL));
    return row;
}

void change_cell(wxPanel* row, const wxString& value, const wxFont& font, const wxColour& colour,
                 int weight, int inset = 0, bool centered = false)
{
    auto* text = new wxStaticText(row, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize,
                                  wxST_ELLIPSIZE_END | (centered ? wxALIGN_CENTER_HORIZONTAL : wxALIGN_LEFT));
    wxString label = value;
    label.Replace("\r", "");
    label.Replace("\n", " ");
    text->SetFont(font);
    text->SetLabelText(label);
    text->SetForegroundColour(colour);
    text->SetBackgroundColour(row->GetBackgroundColour());
    text->SetMinSize(wxSize(0, -1));
    if (!value.empty()) text->SetToolTip(value);
    // Indent inside the column so category depth never moves the value columns.
    auto* cell = new wxBoxSizer(wxHORIZONTAL);
    if (inset) cell->AddSpacer(row->FromDIP(inset));
    cell->Add(text, 1, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, row->FromDIP(6));
    row->GetSizer()->Add(cell, weight, wxEXPAND);
}
} // namespace

static size_t printer_extruder_count(const Preset& preset)
{
    const auto* nozzle_diameters = dynamic_cast<const ConfigOptionFloats*>(preset.config.option("nozzle_diameter"));
    return nozzle_diameters == nullptr || nozzle_diameters->empty() ? 1 : nozzle_diameters->size();
}


UnsavedChangesDialog::UnsavedChangesDialog(const wxString &caption, const wxString &header, const std::string &app_config_key, int act_buttons)
    : StyledDialog(static_cast<wxWindow *>(wxGetApp().mainframe),
                wxID_ANY,
                caption + ": " + _L("Unsaved Changes"),
                wxDefaultPosition,
                wxDefaultSize,
                wxCAPTION | wxCLOSE_BOX)
    , m_app_config_key(app_config_key)
    , m_buttons(act_buttons)
{
    build(Preset::TYPE_INVALID, nullptr, "", header);
    this->CenterOnScreen();
}

UnsavedChangesDialog::UnsavedChangesDialog(Preset::Type type, PresetCollection *dependent_presets, const std::string &new_selected_preset, bool no_transfer)
    : StyledDialog(static_cast<wxWindow *>(wxGetApp().mainframe),
                wxID_ANY,
                _L("Transfer or discard changes"),
                wxDefaultPosition,
                wxDefaultSize,
                wxCAPTION | wxCLOSE_BOX)
    , m_new_selected_preset_name(new_selected_preset)
{
    if (new_selected_preset.empty() || no_transfer)
        m_buttons &= ~ActionButtons::TRANSFER;
    build(type, dependent_presets, new_selected_preset);
    this->CenterOnScreen();
    // 绑定窗口关闭事件
    Bind(wxEVT_CLOSE_WINDOW, &UnsavedChangesDialog::OnClose, this);
}


inline int UnsavedChangesDialog::ShowModal()
{
    auto choise_key = "save_preset_choise"; 
    auto choise     = wxGetApp().app_config->get(choise_key);
    long result = 0;
    if ((m_buttons & REMEMBER_CHOISE) && !choise.empty() && wxString(choise).ToLong(&result) && (1 << result) & (m_buttons | DONT_SAVE)) {
        m_exit_action = Action(result);
        return 0;
    }
#if AUTOMATION_TOOL

#ifdef _WIN32
    if (AutomationMgr::enabled()) { // Skip dialog when automation script is running
        return 0;
    }
#endif

#endif // AUTOMATION_TOOL
    if (Test::enable_test) {
        if (Test::Visitor().call_cmd("is_ban_dialog", "") == "y")
            return 0;
    }

    int r = wxDialog::ShowModal();
    if (r != wxID_CANCEL && m_remember_choice && m_remember_choice->GetValue()) {
        wxGetApp().app_config->set(choise_key, std::to_string(int(m_exit_action)));
    }
    return r;
}

void UnsavedChangesDialog::build(Preset::Type type, PresetCollection *dependent_presets, const std::string &new_selected_preset, const wxString &header)
{
    if (type == Preset::TYPE_PRINTER && dependent_presets != nullptr &&
        dependent_presets->type() == Preset::TYPE_PRINT && wxGetApp().preset_bundle != nullptr) {
        const Preset& current_printer = wxGetApp().preset_bundle->printers.get_edited_preset();
        const Preset* target_printer = wxGetApp().preset_bundle->printers.find_preset(new_selected_preset);
        // Type-aware switches report unmatched process and filament changes together.
        m_warn_process_transfer_to_single_extruder = target_printer != nullptr &&
            !has_nozzle_type_parameters(current_printer.config) && !has_nozzle_type_parameters(target_printer->config) &&
            printer_extruder_count(current_printer) > 1 && printer_extruder_count(*target_printer) == 1;
    }

    auto* layout = new wxBoxSizer(wxVERTICAL);
    auto* content = new wxBoxSizer(wxVERTICAL);
    m_action_line = new wxStaticText(this, wxID_ANY, wxEmptyString);
    m_action_line->SetFont(::Label::Body_13);
    m_action_line->SetForegroundColour(DialogStyle::Text());
    m_action_line->SetBackgroundColour(DialogStyle::Surface());
    content->Add(m_action_line, 0, wxEXPAND | wxBOTTOM, FromDIP(14));

    auto* columns = change_row(this, DialogStyle::Sidebar(), 32);
    change_cell(columns, _L("Settings"), ::Label::Head_13, DialogStyle::Text(), 4, 6);
    change_cell(columns, _L("Old Value"), ::Label::Head_13, DialogStyle::Text(), 3, 0, true);
    change_cell(columns, _L("New Value"), ::Label::Head_13, DialogStyle::Text(), 3, 0, true);
    columns->GetSizer()->AddSpacer(FromDIP(changes_scrollbar_width));
    content->Add(columns, 0, wxEXPAND);

    auto* body = new wxBoxSizer(wxHORIZONTAL);
    auto* scrollbar = new wxWindow(this, wxID_ANY);
    scrollbar->SetBackgroundColour(DialogStyle::Surface());
    scrollbar->SetMinSize(wxSize(FromDIP(changes_scrollbar_width), -1));
    m_scrolledWindow = new ChangesList(this, scrollbar);
    body->Add(m_scrolledWindow, 1, wxEXPAND);
    body->Add(scrollbar, 0, wxEXPAND);
    content->Add(body, 1, wxEXPAND);
    layout->Add(content, 1, wxEXPAND | wxALL, FromDIP(16));

    auto* footer = new wxPanel(this);
    DialogStyle::StyleFooter(*footer);
    auto* actions = new wxBoxSizer(wxHORIZONTAL);
    if (m_buttons & REMEMBER_CHOISE) {
        m_remember_choice = new ::CheckBox(footer, wxID_APPLY);
        m_remember_choice->SetFont(::Label::Body_13);
        m_remember_choice->SetLabel(_L("Remember my choice."));
        m_remember_choice->SetParameterSwitch();
        actions->Add(m_remember_choice, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(16));
    }
    actions->AddStretchSpacer();
    auto add_btn = [this, footer, actions, dependent_presets](Button*& btn, Action close_act, const wxString& label) {
        btn = new Button(footer, label);
        DialogStyle::StyleAction(*btn, close_act == Action::Save);
        btn->SetPaddingSize(FromDIP(wxSize(10, 0)));
        btn->SetMinSize(FromDIP(DialogStyle::action_size_dip()));
        btn->Bind(wxEVT_BUTTON, [this, close_act, dependent_presets](wxCommandEvent&) {
            const bool save_names_and_types = close_act == Action::Save ||
                (close_act == Action::Transfer && (ActionButtons::KEEP & m_buttons));
            if (save_names_and_types && !save(dependent_presets, close_act == Action::Save)) return;
            close(close_act);
        });
        actions->Add(btn, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, FromDIP(8));
    };

    // "Transfer" / "Keep" button
    if (ActionButtons::TRANSFER & m_buttons) {
        const PresetCollection* switched_presets = type == Preset::TYPE_INVALID ? nullptr : wxGetApp().get_tab(type)->get_presets();
        const Preset* new_selected = nullptr;
        if (dependent_presets && switched_presets)
            new_selected = type == dependent_presets->type() ?
                dependent_presets->find_preset(new_selected_preset) :
                switched_presets->find_preset(new_selected_preset);
        if (dependent_presets && switched_presets && new_selected && (type == dependent_presets->type() ?
            dependent_presets->get_edited_preset().printer_technology() == new_selected->printer_technology() :
            switched_presets->get_edited_preset().printer_technology() == new_selected->printer_technology()))
            add_btn(m_transfer_btn, Action::Transfer, _L("Transfer"));
    }
    if (!m_transfer_btn && (ActionButtons::KEEP & m_buttons))
        add_btn(m_transfer_btn, Action::Transfer, _L("Transfer"));
    add_btn(m_discard_btn, Action::Discard, (ActionButtons::DONT_SAVE & m_buttons) ? _L("Don't save") : _L("Discard"));
    if (ActionButtons::SAVE & m_buttons)
        add_btn(m_save_btn, Action::Save, _L("Save"));

    actions->AddSpacer(FromDIP(12));
    DialogStyle::SetFooterActions(*footer, actions);
    layout->Add(footer, 0, wxEXPAND);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    update(type, dependent_presets, new_selected_preset, header);
}

void UnsavedChangesDialog::close(Action action)
{
    if (action == Action::Transfer) {
        if (m_warn_process_transfer_to_single_extruder) {
            MessageDialog warning(
                this,
                _L("When switching to a printer with a different extruder type or count, changes to extruder or multi-nozzle related settings will be discarded or reset."),
                _L("Use modified values of process preset"),
                wxOK | wxICON_WARNING);
            warning.ShowModal();
        }
        check_option_valid();
    }
    m_exit_action = action;
    this->EndModal(wxID_CLOSE);
}

void UnsavedChangesDialog::OnClose(wxCloseEvent& event)
{
    // 在这里处理窗口关闭时的逻辑
    if (event.CanVeto()) {
        // 如果需要阻止关闭，可以调用event.Veto()
        // event.Veto();
    }

    // 调用默认的关闭处理
    event.Skip();
}

bool UnsavedChangesDialog::save(PresetCollection* dependent_presets, bool show_save_preset_dialog/* = true*/)
{
    names_and_types.clear();

    // save one preset
    if (dependent_presets) {
        const Preset& preset = dependent_presets->get_edited_preset();
        std::string name = preset.name;

        // for system/default/external presets we should take an edited name
        //BBS: add project embedded preset logic and refine is_external
        bool save_to_project = false;
        if (preset.is_system || preset.is_default) {
        //if (preset.is_system || preset.is_default || preset.is_external) {
            SavePresetDialog save_dlg(this, preset.type);
            if (save_dlg.ShowModal() != wxID_OK) {
                m_exit_action = Action::Discard;
                return false;
            }
            name = save_dlg.get_name();
            save_to_project = save_dlg.get_save_to_project_selection(preset.type);
        }

        //BBS: add project embedded preset relate logic
        PresetData preset_data(name, preset.type, save_to_project);
        names_and_types.emplace_back(preset_data);
        //names_and_types.emplace_back(make_pair(name, preset.type));
    }
    // save all presets
    else
    {
        std::vector<Preset::Type> types_for_save;

        PrinterTechnology printer_technology = wxGetApp().preset_bundle->printers.get_edited_preset().printer_technology();

        for (Tab* tab : wxGetApp().tabs_list)
            if (tab->supports_printer_technology(printer_technology) && tab->current_preset_is_dirty()) {
                const Preset& preset = tab->get_presets()->get_edited_preset();
                //BBS: add project embedded preset logic and refine is_external
                if (preset.is_system || preset.is_default)
                //if (preset.is_system || preset.is_default || preset.is_external)
                    types_for_save.emplace_back(preset.type);

                //BBS: add project embedded preset relate logic
                PresetData preset_data(preset.name, preset.type, preset.is_project_embedded);
                names_and_types.emplace_back(preset_data);
                //names_and_types.emplace_back(make_pair(preset.name, preset.type));
            }


        if (show_save_preset_dialog && !types_for_save.empty()) {
            SavePresetDialog save_dlg(this, types_for_save);
            if (save_dlg.ShowModal() != wxID_OK) {
                m_exit_action = Action::Discard;
                return false;
            }

            //BBS: add project embedded preset relate logic
            for (PresetData& nt : names_and_types) {
                const std::string& name = save_dlg.get_name(nt.type);
                if (!name.empty())
                    nt.name = name;
                nt.save_to_project = save_dlg.get_save_to_project_selection(nt.type);
            }
            //for (std::pair<std::string, Preset::Type>& nt : names_and_types) {
            //    const std::string& name = save_dlg.get_name(nt.second);
            //    if (!name.empty())
            //        nt.first = name;
            //}
        }
    }
    return true;
}

wxString get_string_from_enum(const std::string& opt_key, const DynamicPrintConfig& config, bool is_infill = false, int idx = -1)
{
    const ConfigOptionDef& def = config.def()->options.at(opt_key);
    const std::vector<std::string>& names = def.enum_labels;//ConfigOptionEnum<T>::get_enum_names();
    int val = 0;

    if (idx >= 0)
        val = dynamic_cast<const ConfigOptionInts*>(config.option(opt_key))->get_at(idx);
    else
        val = config.option(opt_key)->getInt();

    // Each infill doesn't use all list of infill declared in PrintConfig.hpp.
    // So we should "convert" val to the correct one
    if (is_infill) {
        for (auto key_val : *def.enum_keys_map)
            if (int(key_val.second) == val) {
                auto it = std::find(def.enum_values.begin(), def.enum_values.end(), key_val.first);
                if (it == def.enum_values.end()) {
                    BOOST_LOG_TRIVIAL(error) << "get_string_from_enum: enum_values missing key for opt_key="
                                             << opt_key << ", val=" << val;
                    return _L("Undef");
                }
                size_t index = static_cast<size_t>(it - def.enum_values.begin());
                if (index >= names.size()) {
                    BOOST_LOG_TRIVIAL(error) << "get_string_from_enum: enum_labels index out of range for opt_key="
                                             << opt_key << ", index=" << index << ", labels_size=" << names.size();
                    return _L("Undef");
                }
                return from_u8(_utf8(names[index]));
            }
        return _L("Undef");
    }
    if (val < 0 || static_cast<size_t>(val) >= names.size()) {
        BOOST_LOG_TRIVIAL(error) << "get_string_from_enum: enum value out of range for opt_key="
                                 << opt_key << ", val=" << val << ", labels_size=" << names.size();
        return _L("Undef");
    }
    return from_u8(_utf8(names[val]));
}

// BBS
#if 0
static size_t get_id_from_opt_key(std::string opt_key)
{
    int pos = opt_key.find("#");
    if (pos > 0) {
        boost::erase_head(opt_key, pos + 1);
        return static_cast<size_t>(atoi(opt_key.c_str()));
    }
    return 0;
}
#endif

static wxString get_full_label(std::string opt_key, const DynamicPrintConfig& config)
{
    opt_key = get_pure_opt_key(opt_key);

    if (config.option(opt_key)->is_nil())
        return _L("N/A");

    const ConfigOptionDef* opt = config.def()->get(opt_key);
    return opt->full_label.empty() ? opt->label : opt->full_label;
}

static wxString get_string_value(std::string opt_key, const DynamicPrintConfig& config)
{
    const size_t pos = opt_key.find("#");
    const bool indexed = pos != std::string::npos;
    size_t opt_idx = 0;
    if (indexed) {
        const std::string index = opt_key.substr(pos + 1);
        if (index.empty() || index.find_first_not_of("0123456789") != std::string::npos)
            return _L("Undef");
        try {
            opt_idx = std::stoul(index);
        } catch (const std::exception&) {
            return _L("Undef");
        }
    }
    opt_key = get_pure_opt_key(opt_key);
    const ConfigOption* value = config.option(opt_key);
    const ConfigOptionDef* opt = config.def()->get(opt_key);
    if (value == nullptr || opt == nullptr)
        return _L("Undef");

    if (const auto* values = dynamic_cast<const ConfigOptionVectorBase*>(value)) {
        // These options describe a complete list or geometry, not nozzle rows.
        if (opt_key == "compatible_printers" || opt_key == "compatible_prints") {
            if (values->empty())
                return _L("All");
            wxString out;
            for (const std::string& item : values->vserialize()) {
                if (!out.IsEmpty())
                    out += "\n";
                out += from_u8(item);
            }
            return out;
        }
        if (opt->type == coPoints && (opt_key == "printable_area" || opt_key == "thumbnails" ||
            opt_key == "bed_exclude_area" || opt_key == "head_wrap_detect_zone"))
            return get_thumbnails_string(config.option<ConfigOptionPoints>(opt_key)->values);

        if (values->empty() || (indexed && opt_idx >= values->size()))
            return _L("Undef");
        const std::vector<std::string> serialized = opt->type == coEnums ?
            std::vector<std::string>() : values->vserialize();
        auto format_item = [&](size_t index) -> wxString {
            if (values->is_nil(index))
                return _L("N/A");
            if (opt->type == coEnums)
                return get_string_from_enum(opt_key, config,
                    opt_key == "top_surface_pattern" || opt_key == "bottom_surface_pattern" ||
                    opt_key == "internal_solid_infill_pattern" || opt_key == "sparse_infill_pattern",
                    static_cast<int>(index));
            if (index >= serialized.size())
                return _L("Undef");
            if (opt->type == coBools)
                return serialized[index] == "0" ? "false" : "true";
            if (opt->type == coPoints) {
                const Vec2d point = config.option<ConfigOptionPoints>(opt_key)->get_at(index);
                return from_u8((boost::format("[%1%]") % ConfigOptionPoint(point).serialize()).str());
            }
            // Use the option's serializer for all numeric/string vector types,
            // including nullable floats-or-percents, preserving each item's unit.
            return from_u8(serialized[index]);
        };
        if (indexed || values->size() == 1)
            return format_item(indexed ? opt_idx : 0);
        wxString out = "[";
        for (size_t index = 0; index < values->size(); ++index) {
            if (index > 0)
                out += ", ";
            out += format_item(index);
        }
        return out + "]";
    }

    if (value->is_nil())
        return _L("N/A");
    wxString out;

    switch (opt->type) {
    case coInt:
        return from_u8((boost::format("%1%") % config.opt_int(opt_key)).str());
    case coBool:
        return config.opt_bool(opt_key) ? "true" : "false";
    case coPercent:
        return from_u8((boost::format("%1%%%") % int(config.optptr(opt_key)->getFloat())).str());
    case coFloat:
        return double_to_string(config.opt_float(opt_key));
    case coString:
        return from_u8(config.opt_string(opt_key));
    case coFloatOrPercent: {
        const ConfigOptionFloatOrPercent* opt = config.opt<ConfigOptionFloatOrPercent>(opt_key);
        if (opt)
            out = double_to_string(opt->value) + (opt->percent ? "%" : "");
        return out;
    }
    case coEnum: {
        return get_string_from_enum(opt_key, config,
            opt_key == "top_surface_pattern" ||
            opt_key == "bottom_surface_pattern" ||
            opt_key == "internal_solid_infill_pattern" ||
            opt_key == "sparse_infill_pattern");
    }
    case coPoint: {
        Vec2d val = config.opt<ConfigOptionPoint>(opt_key)->value;
        return from_u8((boost::format("[%1%]") % ConfigOptionPoint(val).serialize()).str());
    }
    default:
        break;
    }
    return out;
}

void UnsavedChangesDialog::update(Preset::Type type, PresetCollection* dependent_presets, const std::string& new_selected_preset, const wxString& header)
{
    PresetCollection* presets = dependent_presets;

    wxString action_msg;
    if (dependent_presets) {
        action_msg = format_wxstr(_L("You have changed some settings of preset \"%1%\". "), dependent_presets->get_edited_preset().name);
        if (!m_transfer_btn) {
            action_msg += _L("\nYou can save or discard the preset values you have modified.");
        } else {
            action_msg += _L("\nYou can save or discard the preset values you have modified, or choose to transfer the values you have modified to the new preset.");
        }
    } else {
        action_msg = _L("You have previously modified your settings.");
        if (m_transfer_btn)
            action_msg += _L("\nYou can discard the preset values you have modified, or choose to transfer the modified values to the new project");
        else
            action_msg += _L("\nYou can save or discard the preset values you have modified.");
    }

    m_action_message = action_msg;

    update_tree(type, presets);
    update_list();
}

void UnsavedChangesDialog::update_list()
{
    auto* rows = new wxBoxSizer(wxVERTICAL);
    const wxColour muted(wxGetApp().dark_mode() ? "#B2BAC6" : "#546275");
    const wxColour category_bg(wxGetApp().dark_mode() ? "#303740" : "#F5F7FA");
    std::map<wxString, std::vector<const PresetItem*>> categories;
    for (const auto& item : m_presetitems)
        categories[item.category_name].push_back(&item);

    for (const auto& category : categories) {
        auto* heading = change_row(m_scrolledWindow, category_bg, 28);
        change_cell(heading, category.first, ::Label::Head_13, DialogStyle::Text(), 1, 6);
        rows->Add(heading, 0, wxEXPAND);

        // Keep the original group order, scoped to this category.
        std::set<wxString> seen;
        for (const auto* first : category.second) {
            if (!seen.insert(first->group_name).second) continue;
            if (!first->group_name.empty()) {
                auto* group = change_row(m_scrolledWindow, DialogStyle::Surface(), 26);
                change_cell(group, first->group_name, ::Label::Head_13, DialogStyle::Text(), 1, 16);
                rows->Add(group, 0, wxEXPAND);
            }
            for (const auto* item : category.second) {
                if (item->group_name != first->group_name) continue;
                auto* row = change_row(m_scrolledWindow, DialogStyle::Surface(), 26);
                change_cell(row, item->option_name, ::Label::Body_13, DialogStyle::Text(), 4, 26);
                change_cell(row, item->old_value, ::Label::Body_13, muted, 3, 0, true);
                change_cell(row, item->new_value, ::Label::Body_13, DialogStyle::Text(), 3, 0, true);
                rows->Add(row, 0, wxEXPAND);
            }
        }
    }
    m_scrolledWindow->SetSizer(rows);
    fit_content();
}

void UnsavedChangesDialog::fit_content()
{
    const int width = FromDIP(520);
    wxClientDC dc(m_action_line);
    dc.SetFont(m_action_line->GetFont());
    wxString wrapped;
    const auto extent = ::Label::split_lines(dc, width, m_action_message, wrapped);
    m_action_line->SetLabelText(wrapped);
    m_action_line->SetMinSize(wxSize(width, extent.y));
    const int content_height = m_scrolledWindow->GetSizer()->GetMinSize().y;
    const int display = wxDisplay::GetFromWindow(this);
    const int available = wxDisplay(display == wxNOT_FOUND ? 0 : display).GetClientArea().height;
    const int limit = std::min(FromDIP(374), available - FromDIP(190) - extent.y);
    const int height = std::max(FromDIP(80), std::min(content_height, limit));
    m_scrolledWindow->SetMinSize(wxSize(0, height));
    Fit();
    Layout();
    m_scrolledWindow->FitInside();
    m_scrolledWindow->Layout();
    m_scrolledWindow->RefreshScrollbar();
}

static wxString unsaved_changes_nozzle_volume_label(NozzleVolumeType type)
{
    switch (type) {
    case nvtHighFlow:    return _L("High Flow");
    case nvtHybrid:      return _L("Hybrid");
    case nvtTPUHighFlow: return _L("TPU High Flow");
    case nvtStandard:
    default:             return _L("Standard");
    }
}

struct PresetVariantRowDisplay
{
    std::string key;
    wxString    label;
};

static PresetVariantRowDisplay shared_nozzle_row_display(
    const DynamicPrintConfig& config, const DynamicPrintConfig& printer,
    NozzleParameterTable table, const std::string& option_key, size_t value_index)
{
    const size_t stride = nozzle_parameter_option_stride(config, table, option_key);
    const size_t row = stride == 0 ? value_index : value_index / stride;
    const size_t mode = stride == 0 ? 0 : value_index % stride;
    PresetVariantRowDisplay result{
        "row:" + std::to_string(row) + ":mode:" + std::to_string(mode),
        _L("Variant") + wxString::Format(" %d", int(row + 1))
    };
    const auto* variants = config.option<ConfigOptionStrings>(nozzle_type_parameter_key(table));
    if (variants != nullptr && row < variants->size()) {
        result.key = variants->values[row] + ":mode:" + std::to_string(mode);
        result.label = from_u8(variants->values[row]);
    }
    if (stride > 1)
        result.label += " / " + (mode == 0 ? _L("Normal") : _L("Silent"));
    return result;
}

static PresetVariantRowDisplay preset_variant_row_display(
    const DynamicPrintConfig& config, Preset::Type type, size_t row)
{
    PresetVariantRowDisplay result{
        "row:" + std::to_string(row),
        _L("Variant") + wxString::Format(" %d", int(row + 1))
    };

    const bool is_filament = type == Preset::TYPE_FILAMENT;
    const auto* extruder_ids = is_filament ? nullptr : config.option<ConfigOptionInts>("print_extruder_id");
    const auto* nozzle_variants = config.option<ConfigOptionInts>(
        is_filament ? "filament_nozzle_variant" : "print_nozzle_variant");
    const auto* extruder_variants = config.option<ConfigOptionStrings>(
        is_filament ? "filament_extruder_variant" : "print_extruder_variant");
    if (nozzle_variants == nullptr || row >= nozzle_variants->size())
        return result;

    const int variant_index = nozzle_variants->get_at(row);
    const std::string extruder_variant = extruder_variants != nullptr && row < extruder_variants->size()
        ? extruder_variants->get_at(row) : std::string();
    result.key = "variant:" + std::to_string(variant_index) + ":" + extruder_variant;
    if (wxGetApp().preset_bundle == nullptr)
        return result;

    const int extruder_count = wxGetApp().preset_bundle->get_printer_extruder_count();
    const int physical_extruder = extruder_ids != nullptr && row < extruder_ids->size()
        ? extruder_ids->get_at(row) - 1 : -1;
    NozzleVariantInfo matched_variant;
    bool found = false;
    auto find_variant = [variant_index, &matched_variant, &found](const std::vector<NozzleVariantInfo>& variants) {
        const auto variant = std::find_if(variants.begin(), variants.end(), [variant_index](const NozzleVariantInfo& item) {
            return item.variant_index == variant_index;
        });
        if (variant != variants.end()) {
            matched_variant = *variant;
            found = true;
        }
    };

    ExtruderType matched_drive = etDirectDrive;
    if (is_filament) {
        const auto& printer = wxGetApp().preset_bundle->printers.get_edited_preset().config;
        const auto* drives = printer.option<ConfigOptionEnumsGeneric>("extruder_type");
        try {
            for (int extruder = 0; !found && extruder < extruder_count; ++extruder) {
                const auto drive = drives == nullptr || drives->empty() ? etDirectDrive : ExtruderType(drives->get_at(size_t(extruder)));
                for (const auto& candidate : wxGetApp().preset_bundle->get_nozzle_variants(size_t(extruder))) {
                    if (get_extruder_variant_string(drive, candidate.nozzle_volume_type) == extruder_variant &&
                        filament_nozzle_variant_index(printer, size_t(extruder), candidate.variant_index) == variant_index) {
                        matched_variant = candidate;
                        matched_drive = drive;
                        found = true;
                        break;
                    }
                }
            }
        } catch (const std::exception&) {
            // An invalid machine catalog cannot supply a trustworthy row label.
            return result;
        }
    } else {
        if (physical_extruder >= 0 && physical_extruder < extruder_count)
            find_variant(wxGetApp().preset_bundle->get_nozzle_variants(size_t(physical_extruder)));
        for (int extruder = 0; !found && extruder < extruder_count; ++extruder)
            find_variant(wxGetApp().preset_bundle->get_nozzle_variants(size_t(extruder)));
    }
    if (!found)
        return result;

    wxString diameter = wxString::Format("%.2f", matched_variant.nozzle_diameter);
    while (diameter.EndsWith("0"))
        diameter.RemoveLast();
    if (diameter.EndsWith("."))
        diameter.RemoveLast();

    result.label = wxString::Format("%s-%s", diameter,
                                    unsaved_changes_nozzle_volume_label(matched_variant.nozzle_volume_type));
    if (is_filament) {
        wxString drive = matched_drive == etBowden ? _L("Bowden") : _L("Direct Drive");
        if (matched_drive == etDirectDrive4IN1)
            drive += " 4IN1";
        result.label = wxString::Format("%s / %s", drive, result.label);
    }
    return result;
}

void UnsavedChangesDialog::update_tree(Preset::Type type, PresetCollection* presets_)
{
    Search::OptionsSearcher& searcher = wxGetApp().sidebar().get_searcher();
    searcher.sort_options_by_key();

    // list of the presets with unsaved changes
    std::vector<PresetCollection*> presets_list;
    if (type == Preset::TYPE_INVALID)
    {
        PrinterTechnology printer_technology = wxGetApp().preset_bundle->printers.get_edited_preset().printer_technology();

        for (Tab* tab : wxGetApp().tabs_list)
            if (tab->supports_printer_technology(printer_technology) && tab->current_preset_is_dirty())
                presets_list.emplace_back(tab->get_presets());
    }
    else
        presets_list.emplace_back(presets_);

    // Display a dialog showing the dirty options in a human readable form.
    for (PresetCollection* presets : presets_list)
    {
        std::optional<Preset> storage;
        const Preset &reference = presets->current_dirty_reference(storage);
        const DynamicPrintConfig& old_config = reference.config;
        const PrinterTechnology&  old_pt     = presets->get_selected_preset().printer_technology();
        const DynamicPrintConfig& new_config = presets->get_edited_preset().config;
        type = presets->type();

        const std::map<wxString, std::string>& category_icon_map = wxGetApp().get_tab(type)->get_category_icon_map();

        //m_tree->model->AddPreset(type, from_u8(presets->get_edited_preset().name), old_pt);

        // Collect dirty options.
        const bool deep_compare = (type == Preset::TYPE_PRINTER || type == Preset::TYPE_SLA_MATERIAL);
        auto dirty_options = presets->dirty_options(&presets->get_edited_preset(), &reference, deep_compare);

        // process changes of extruders count
        if (type == Preset::TYPE_PRINTER && old_pt == ptFFF &&
            old_config.opt<ConfigOptionStrings>("extruder_colour")->values.size() != new_config.opt<ConfigOptionStrings>("extruder_colour")->values.size()) {
            wxString local_label = _L("Extruders count");
            wxString old_val = from_u8((boost::format("%1%") % old_config.opt<ConfigOptionStrings>("extruder_colour")->values.size()).str());
            wxString new_val = from_u8((boost::format("%1%") % new_config.opt<ConfigOptionStrings>("extruder_colour")->values.size()).str());

            //BBS: the page "General" changed to "Basic information" instead
            //m_tree->Append("extruders_count", type, _L("General"), _L("Capabilities"), local_label, old_val, new_val, category_icon_map.at("Basic information"));
            //m_tree->Append("extruders_count", type, _L("General"), _L("Capabilities"), local_label, old_val, new_val, category_icon_map.at("General"));

            PresetItem pi = {type, "extruders_count", _L("General"), _L("Capabilities"), local_label, old_val, new_val};
            m_presetitems.push_back(pi);
        }

        const bool shared_schema = has_nozzle_type_parameters(new_config) &&
            (type == Preset::TYPE_PRINTER || type == Preset::TYPE_PRINT || type == Preset::TYPE_FILAMENT);
        const NozzleParameterTable table = type == Preset::TYPE_PRINTER ? NozzleParameterTable::Printer :
            type == Preset::TYPE_PRINT ? NozzleParameterTable::Process : NozzleParameterTable::Filament;
        std::set<std::string> displayed_shared_options;
        for (const std::string& dirty_key : dirty_options) {
            const std::string base_key = get_pure_opt_key(dirty_key);
            const bool shared_option = shared_schema && nozzle_parameter_option_stride(new_config, table, base_key) != 0;
            const std::string opt_key = shared_option ? base_key : dirty_key;
            if (shared_option && !displayed_shared_options.emplace(opt_key).second)
                continue;
            const Search::Option& option = searcher.get_option(opt_key, type);
            if (shared_option ? get_pure_opt_key(option.opt_key()) != opt_key : option.opt_key() != opt_key) {
                // When founded option isn't the correct one.
                // It can be for dirty_options: "default_print_profile", "printer_model", "printer_settings_id",
                // because of they don't exist in searcher
                continue;
            }

            if (shared_option && wxGetApp().preset_bundle != nullptr) {
                const DynamicPrintConfig& printer = wxGetApp().preset_bundle->printers.get_edited_preset().config;
                const DynamicPrintConfig& reference_printer = type == Preset::TYPE_PRINTER ? old_config : printer;
                const DynamicPrintConfig& edited_printer = type == Preset::TYPE_PRINTER ? new_config : printer;
                std::vector<PresetVariantOptionDiff> differences;
                if (compare_nozzle_parameter_option_by_identity(old_config, reference_printer,
                    new_config, edited_printer, table, opt_key, differences)) {
                    const size_t stride = nozzle_parameter_option_stride(new_config, table, opt_key);
                    for (const PresetVariantOptionDiff& difference : differences) {
                        const size_t row = difference.edited_index / stride;
                        const size_t mode = difference.edited_index % stride;
                        const int value_index = nozzle_parameter_value_index(new_config, table, opt_key, row, mode);
                        if (value_index < 0)
                            continue;
                        const PresetVariantRowDisplay variant = shared_nozzle_row_display(
                            new_config, edited_printer, table, opt_key, difference.edited_index);
                        const std::string changed_key = opt_key + "#" + std::to_string(difference.edited_index);
                        const wxString option_name = wxString(option.label_local) + "(" + variant.label + ")";
                        m_presetitems.push_back({type, changed_key, option.category_local, option.group_local,
                            option_name, get_string_value(opt_key + "#" + std::to_string(difference.reference_index), old_config),
                            get_string_value(opt_key + "#" + std::to_string(value_index), new_config)});
                    }
                    continue;
                }
                // Keep an unmatched complete table visible without inventing row
                // correspondence or transferring a value to an unrelated identity.
                m_presetitems.push_back({type, opt_key, option.category_local, option.group_local, option.label_local,
                    get_string_value(opt_key, old_config), get_string_value(opt_key, new_config)});
                continue;
            }

            // Process and filament nozzle variants share one vector option. Expand the
            // changed rows here so edits made to multiple variants are not
            // collapsed into a single entry that always displays row zero.
            const bool show_preset_variants =
                (type == Preset::TYPE_PRINT || type == Preset::TYPE_FILAMENT) &&
                wxGetApp().preset_bundle != nullptr &&
                wxGetApp().preset_bundle->get_printer_extruder_count() > 1;
            const bool is_variant_option = type == Preset::TYPE_PRINT ?
                print_options_with_variant.count(opt_key) != 0 :
                type == Preset::TYPE_FILAMENT && filament_options_with_variant.count(opt_key) != 0;
            if (show_preset_variants && is_variant_option) {
                std::vector<PresetVariantOptionDiff> differences;
                const bool compared = type == Preset::TYPE_PRINT ?
                    compare_process_variant_option_by_identity(
                        old_config, new_config, opt_key, differences) :
                    compare_filament_variant_option_by_identity(
                        old_config, new_config, opt_key, differences);
                if (compared) {
                    const auto* old_option = dynamic_cast<const ConfigOptionVectorBase*>(old_config.option(opt_key));
                    const auto* new_option = dynamic_cast<const ConfigOptionVectorBase*>(new_config.option(opt_key));
                    std::set<std::string> displayed_variants;
                    bool expanded = false;
                    for (const PresetVariantOptionDiff& difference : differences) {
                        if (difference.nozzle_variant < 0 || old_option == nullptr || new_option == nullptr)
                            continue;

                        const bool display_edited_row = new_option->size() > 1;
                        const DynamicPrintConfig& display_config = display_edited_row ? new_config : old_config;
                        const size_t display_row = display_edited_row ?
                            difference.edited_index : difference.reference_index;
                        const PresetVariantRowDisplay variant =
                            preset_variant_row_display(display_config, type, display_row);
                        if (!displayed_variants.emplace(variant.key).second)
                            continue;

                        const std::string old_opt_key = opt_key + "#" +
                            std::to_string(difference.reference_index);
                        const std::string new_opt_key = opt_key + "#" +
                            std::to_string(difference.edited_index);
                        const wxString option_name = wxString(option.label_local) + "(" + variant.label + ")";
                        m_presetitems.push_back({type, opt_key, option.category_local, option.group_local,
                            option_name, get_string_value(old_opt_key, old_config),
                            get_string_value(new_opt_key, new_config)});
                        expanded = true;
                    }
                    if (expanded || differences.empty())
                        continue;
                }
            }

            /*m_tree->Append(opt_key, type, option.category_local, option.group_local, option.label_local,
                get_string_value(opt_key, old_config), get_string_value(opt_key, new_config), category_icon_map.at(option.category));*/


            //PresetItem pi = {opt_key, type, 1983};
            //m_presetitems.push_back()
            PresetItem pi = {type, opt_key, option.category_local, option.group_local, option.label_local, get_string_value(opt_key, old_config), get_string_value(opt_key, new_config)};
            m_presetitems.push_back(pi);

        }
    }

    // Revert sort of searcher back
    searcher.sort_options_by_label();
}

void UnsavedChangesDialog::on_dpi_changed(const wxRect&)
{
    for (auto* btn : {m_transfer_btn, m_discard_btn, m_save_btn})
        if (btn) btn->SetMinSize(FromDIP(DialogStyle::action_size_dip()));
    if (m_scrolledWindow && m_scrolledWindow->GetSizer())
        fit_content();
    RefreshDialogChrome();
}

void UnsavedChangesDialog::on_sys_color_changed()
{
    RefreshDialogChrome();
    Refresh();
}

bool UnsavedChangesDialog::check_option_valid()
{
    return true;
}


//------------------------------------------
//          FullCompareDialog
//------------------------------------------

FullCompareDialog::FullCompareDialog(wxWindow* parent, const wxString& option_name, const wxString& old_value, const wxString& new_value,
                                     const wxString& old_value_header, const wxString& new_value_header)
    : DialogWindow(parent, wxID_ANY, option_name, wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
{
    SetFont(::Label::Body_14);
    SetBackgroundColour(DialogStyle::Surface());
    const int border = FromDIP(8);
    wxFlexGridSizer* grid_sizer = new wxFlexGridSizer(2, 2, 1, 0);
    grid_sizer->SetFlexibleDirection(wxBOTH);
    grid_sizer->AddGrowableCol(0,1);
    grid_sizer->AddGrowableCol(1,1);
    grid_sizer->AddGrowableRow(1,1);

    auto add_header = [grid_sizer, border, this](wxString label) {
        wxStaticText* text = new wxStaticText(this, wxID_ANY, label);
        text->SetFont(::Label::Head_14);
        grid_sizer->Add(text, 0, wxALL, border);
    };

    add_header(old_value_header);
    add_header(new_value_header);

    auto get_set_from_val = [](wxString str) {
        if (str.Find("\n") == wxNOT_FOUND)
            str.Replace(" ", "\n");

        std::set<wxString> str_set;

        wxStringTokenizer strings(str, "\n");
        while (strings.HasMoreTokens())
            str_set.emplace(strings.GetNextToken());

        return str_set;
    };

    std::set<wxString> old_set = get_set_from_val(old_value);
    std::set<wxString> new_set = get_set_from_val(new_value);
    std::set<wxString> old_new_diff_set;
    std::set<wxString> new_old_diff_set;

    std::set_difference(old_set.begin(), old_set.end(), new_set.begin(), new_set.end(), std::inserter(old_new_diff_set, old_new_diff_set.begin()));
    std::set_difference(new_set.begin(), new_set.end(), old_set.begin(), old_set.end(), std::inserter(new_old_diff_set, new_old_diff_set.begin()));

    auto add_value = [grid_sizer, border, this](wxString label, const std::set<wxString>& diff_set, bool is_colored = false) {
        auto* text = DialogStyle::MultilineText(this, label, wxTE_READONLY | wxBORDER_NONE | wxTE_RICH);
        text->SetMinSize(FromDIP(wxSize(200, 120)));
        text->SetBackgroundColour(DialogStyle::Chrome());
        text->SetForegroundColour(DialogStyle::Text());
        text->SetFont(GetFont());
        text->SetStyle(0, label.Len(), wxTextAttr(is_colored ? wxColour(orange) : DialogStyle::Text(), wxNullColour, GetFont()));

        for (const wxString& str : diff_set) {
            int pos = label.First(str);
            if (pos == wxNOT_FOUND)
                continue;
            text->SetStyle(pos, pos + (int)str.Len(), wxTextAttr(is_colored ? wxColour(orange) : wxNullColour, wxNullColour, this->GetFont().Bold()));
        }

        grid_sizer->Add(DialogStyle::ScrollArea(*text), 1, wxALL | wxEXPAND, border);
    };
    add_value(old_value, old_new_diff_set);
    add_value(new_value, new_old_diff_set, true);

    auto* topSizer = new wxBoxSizer(wxVERTICAL);
    topSizer->Add(grid_sizer, 1, wxEXPAND | wxALL, border);
    topSizer->Add(CreateStdDialogButtonSizer(wxOK), 0, wxEXPAND | wxALL, border);

    SetSizerAndFit(topSizer);
    SetSize(FromDIP(wxSize(760, 440)));
    CentreOnParent();
}


static PresetCollection* get_preset_collection(Preset::Type type, PresetBundle* preset_bundle = nullptr) {
    if (!preset_bundle)
        preset_bundle = wxGetApp().preset_bundle;
    return  type == Preset::Type::TYPE_PRINT        ? &preset_bundle->prints :
            type == Preset::Type::TYPE_SLA_PRINT    ? &preset_bundle->sla_prints :
            type == Preset::Type::TYPE_FILAMENT     ? &preset_bundle->filaments :
            type == Preset::Type::TYPE_SLA_MATERIAL ? &preset_bundle->sla_materials :
            type == Preset::Type::TYPE_PRINTER      ? &preset_bundle->printers :
            nullptr;
}

//------------------------------------------
//          DiffPresetDialog
//------------------------------------------
static std::string get_selection(PresetComboBox* preset_combo)
{
    return into_u8(preset_combo->GetString(preset_combo->GetSelection()));
}

void DiffPresetDialog::create_presets_sizer()
{
    m_presets_sizer = new wxBoxSizer(wxVERTICAL);

    for (auto new_type : { Preset::TYPE_PRINT, Preset::TYPE_SLA_PRINT, Preset::TYPE_FILAMENT, Preset::TYPE_SLA_MATERIAL, Preset::TYPE_PRINTER })
    {
        const PresetCollection* collection = get_preset_collection(new_type);
        wxBoxSizer* sizer = new wxBoxSizer(wxHORIZONTAL);
        PresetComboBox* presets_left;
        PresetComboBox* presets_right;
        ScalableButton* equal_bmp = new ScalableButton(this, wxID_ANY, "equal");

        auto add_preset_combobox = [collection, sizer, new_type, this](PresetComboBox** cb_, PresetBundle* preset_bundle) {
            *cb_ = new PresetComboBox(this, new_type, wxSize(em_unit() * 35, -1), preset_bundle);
            PresetComboBox* cb = (*cb_);
            cb->set_selection_changed_function([this, new_type, preset_bundle, cb](int selection) {
                if (m_view_type == Preset::TYPE_INVALID) {
                    std::string preset_name = Preset::remove_suffix_modified(cb->GetString(selection).ToUTF8().data());
                    update_compatibility(preset_name, new_type, preset_bundle);
                }
                update_tree();
            });
            if (collection->get_selected_idx() != (size_t)-1)
                cb->update(collection->get_selected_preset().name);

            sizer->Add(cb, 1, wxALIGN_CENTER_VERTICAL);
            cb->Show(new_type == Preset::TYPE_PRINTER);
        };
        add_preset_combobox(&presets_left, m_preset_bundle_left.get());
        sizer->Add(equal_bmp, 0, wxRIGHT | wxLEFT | wxALIGN_CENTER_VERTICAL, FromDIP(6));
        add_preset_combobox(&presets_right, m_preset_bundle_right.get());
        m_presets_sizer->Add(sizer, 0, wxTOP | wxEXPAND, FromDIP(6));
        equal_bmp->Show(new_type == Preset::TYPE_PRINTER);

        m_preset_combos.push_back({ presets_left, equal_bmp, presets_right });

        equal_bmp->Bind(wxEVT_BUTTON, [presets_left, presets_right, this](wxEvent&) {
            std::string preset_name = get_selection(presets_left);
            presets_right->update(preset_name);
            if (m_view_type == Preset::TYPE_INVALID)
                update_compatibility(Preset::remove_suffix_modified(preset_name), presets_right->get_type(), m_preset_bundle_right.get());
            update_tree();
        });
    }
}

void DiffPresetDialog::create_show_all_presets_chb()
{
    m_show_all_presets = new ::CheckBox(this);
    m_show_all_presets->SetFont(::Label::Body_14);
    m_show_all_presets->SetLabel(_L("Show all presets (including incompatible)"));
    m_show_all_presets->setItemClickedCb([this]() {
        bool show_all = m_show_all_presets->GetValue();
        for (auto preset_combos : m_preset_combos) {
            if (preset_combos.presets_left->get_type() == Preset::TYPE_PRINTER)
                continue;
            preset_combos.presets_left->show_all(show_all);
            preset_combos.presets_right->show_all(show_all);
        }
        if (m_view_type == Preset::TYPE_INVALID)
            update_tree();
    });
    m_show_all_presets->SetParameterSwitch();
}

void DiffPresetDialog::create_info_lines()
{
    m_top_info_line = new wxStaticText(this, wxID_ANY, _L("Select presets to compare"));
    m_top_info_line->SetFont(::Label::Head_14);

    m_bottom_info_line = new wxStaticText(this, wxID_ANY, "");
    m_bottom_info_line->SetFont(::Label::Body_14);
}

void DiffPresetDialog::create_tree()
{
    m_tree = new DiffViewCtrl(this, wxSize(em_unit() * 65, em_unit() * 40));
    m_tree->AppendToggleColumn_(L"\u2714", DiffModel::colToggle, wxLinux ? 9 : 6);
    m_tree->AppendBmpTextColumn("",                      DiffModel::colIconText, 35);
    m_tree->AppendBmpTextColumn(_L("Left Preset Value"), DiffModel::colOldValue, 15);
    m_tree->AppendBmpTextColumn(_L("Right Preset Value"), DiffModel::colNewValue, 15);
    m_tree->Hide();
    m_tree->GetColumn(DiffModel::colToggle)->SetHidden(true);
}

std::array<Preset::Type, 3> DiffPresetDialog::types_list() const
{
    return PresetBundle::types_list(m_pr_technology);
}

void DiffPresetDialog::create_buttons()
{
    m_buttons = new wxBoxSizer(wxHORIZONTAL);

    // Transfer
    m_transfer_btn = new Button(this, _L("Transfer"));
    DialogStyle::StyleAction(*m_transfer_btn, true);
    // Hover help must not move the button out from under the mouse.
    m_transfer_btn->SetToolTip(_L("Transfer the selected options from left preset to the right.\n"
                                  "Note: New modified presets will be selected in settings tabs after close this dialog."));

    m_transfer_btn->Bind(wxEVT_BUTTON, [this](wxEvent&) { button_event(Action::Transfer);});


    auto enable_transfer = [this](const Preset::Type& type) {
        const Preset& main_edited_preset = get_preset_collection(type, wxGetApp().preset_bundle)->get_edited_preset();
        if (main_edited_preset.is_dirty)
            return main_edited_preset.name == get_right_preset_name(type);
        return true;
    };
    m_transfer_btn->Bind(wxEVT_UPDATE_UI, [this, enable_transfer](wxUpdateUIEvent& evt) {
        bool enable = m_tree->has_selection();
        if (enable) {
            if (m_view_type == Preset::TYPE_INVALID) {
                for (const Preset::Type& type : types_list())
                    if (!enable_transfer(type)) {
                        enable = false;
                        break;
                    }
            }
            else
                enable = enable_transfer(m_view_type);
        }
        const bool blocked = m_tree->has_selection() && !enable && m_transfer_btn->IsShown();
        if (m_tree->IsShown() && blocked != m_bottom_info_line->IsShown()) {
            if (blocked)
                m_bottom_info_line->SetLabel(_L("You can only transfer to current active profile because it has been modified."));
            m_bottom_info_line->Show(blocked);
            Layout();
        }
        evt.Enable(enable);
    });

    // Cancel
    m_cancel_btn = new Button(this, _L("Cancel"));
    DialogStyle::StyleAction(*m_cancel_btn);

    m_cancel_btn->Bind(wxEVT_BUTTON, [this](wxEvent&) { button_event(Action::Discard);});

    for (Button* btn : {m_cancel_btn, m_transfer_btn})
        m_buttons->Add(btn, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, FromDIP(8));

    m_buttons->Show(false);
}

// A difference can add a full table below an already centred, compact dialog.
// Keep its actions on the current monitor and let the table scroll instead.
static void fit_comparison(wxDialog& dialog, wxDataViewCtrl& tree)
{
    const wxDisplay display(dialog.IsShown() ? &dialog : dialog.GetParent());
    wxRect work = display.IsOk() ? display.GetClientArea() : wxGetClientDisplayRect();
    work.Deflate(dialog.FromDIP(12));
    const int row_height = dialog.FromDIP(26);
    tree.SetMinSize(wxSize(0, 5 * row_height));
    wxSize size = dialog.ClientToWindowSize(dialog.GetSizer()->GetMinSize());
    size.DecTo(work.GetSize());
    dialog.SetMinSize(size);
    if (tree.IsShown()) {
        int header = row_height;
#ifdef __WXMSW__
        header = tree.GetMainWindow()->GetPosition().y + tree.GetWindowBorderSize().y;
#endif
        const int available = work.height - size.y - header;
        size.y += std::max(0, std::min(9, available / row_height)) * row_height + header;
    }
    if (dialog.IsShown())
        size.x = std::max(size.x, dialog.GetSize().x);
    size.DecTo(work.GetSize());
    wxPoint pos = dialog.GetPosition();
    pos.x = std::clamp(pos.x, work.x, work.x + work.width - size.x);
    pos.y = std::clamp(pos.y, work.y, work.y + work.height - size.y);
    dialog.SetSize(wxRect(pos, size));
    dialog.Layout();
}

void DiffPresetDialog::create_edit_sizer()
{
    // Add check box for the edit mode
    m_use_for_transfer = new ::CheckBox(this);
    m_use_for_transfer->SetFont(::Label::Body_14);
    m_use_for_transfer->SetLabel(_L("Transfer values from left to right"));
    m_use_for_transfer->SetParameterSwitch();
    m_use_for_transfer->SetToolTip(_L("If enabled, this dialog can be used for transfer selected values from left to right preset."));
    m_use_for_transfer->setItemClickedCb([this]() {
        bool use = m_use_for_transfer->GetValue();
        m_tree->GetColumn(DiffModel::colToggle)->SetHidden(!use);
        if (m_tree->IsShown()) {
            m_buttons->Show(use);
            fit_comparison(*this, *m_tree);
        }
        else
            this->Layout();
    });

    // Add Buttons 
    create_buttons();

    // Create and fill edit sizer
    m_edit_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_edit_sizer->Add(m_use_for_transfer, 0, wxALIGN_CENTER_VERTICAL);
    m_edit_sizer->AddStretchSpacer();
    m_edit_sizer->Add(m_buttons, 0, wxALIGN_CENTER_VERTICAL);
    m_edit_sizer->Show(false);
}

void DiffPresetDialog::complete_dialog_creation()
{
    wxBoxSizer* topSizer = new wxBoxSizer(wxVERTICAL);

    const int border = FromDIP(16);
    const int sides = wxLEFT | wxRIGHT;
    topSizer->Add(m_top_info_line,    0, wxEXPAND | sides | wxTOP, border);
    topSizer->Add(m_presets_sizer,    0, wxEXPAND | sides, border);
    topSizer->Add(m_show_all_presets, 0, sides | wxTOP, border);
    topSizer->Add(DialogStyle::ScrollArea(*m_tree, true), 1, wxEXPAND | sides | wxTOP, border);
    topSizer->Add(m_bottom_info_line, 0, wxEXPAND | sides | wxTOP, border);
    topSizer->Add(m_edit_sizer,       0, wxEXPAND | sides | wxTOP, border);
    topSizer->AddSpacer(border);
    m_bottom_info_line->Hide();

    SetDialogContentSizer(topSizer);
    GetSizer()->SetSizeHints(this);
}

DiffPresetDialog::DiffPresetDialog(MainFrame* mainframe)
    : StyledDialog(mainframe, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER),
    m_pr_technology(wxGetApp().preset_bundle->printers.get_edited_preset().printer_technology())
{
    SetFont(::Label::Body_14);

    // Init bundles

    assert(wxGetApp().preset_bundle);

    m_preset_bundle_left  = std::make_unique<PresetBundle>(*wxGetApp().preset_bundle);
    m_preset_bundle_right = std::make_unique<PresetBundle>(*wxGetApp().preset_bundle);

    SetBackgroundColour(DialogStyle::Surface());

    create_info_lines();

    create_presets_sizer();

    create_show_all_presets_chb();

    create_tree();

    create_edit_sizer();

    complete_dialog_creation();
}

void DiffPresetDialog::update_controls_visibility(Preset::Type type /* = Preset::TYPE_INVALID*/)
{
    for (auto preset_combos : m_preset_combos) {
        Preset::Type cb_type = preset_combos.presets_left->get_type();
        bool show = type != Preset::TYPE_INVALID    ? type == cb_type :
                    cb_type == Preset::TYPE_PRINTER ? true :
                    m_pr_technology == ptFFF        ? cb_type == Preset::TYPE_PRINT || cb_type == Preset::TYPE_FILAMENT :
                                                      cb_type == Preset::TYPE_SLA_PRINT || cb_type == Preset::TYPE_SLA_MATERIAL;
        preset_combos.presets_left->Show(show);
        preset_combos.equal_bmp->Show(show);
        preset_combos.presets_right->Show(show);

        if (show) {
            preset_combos.presets_left->update_from_bundle();
            preset_combos.presets_right->update_from_bundle();
        }
    }

    m_show_all_presets->Show(type != Preset::TYPE_PRINTER);
}

void DiffPresetDialog::update_bundles_from_app()
{
    *m_preset_bundle_left  = *wxGetApp().preset_bundle;
    *m_preset_bundle_right = *wxGetApp().preset_bundle;

    m_pr_technology = m_preset_bundle_left.get()->printers.get_edited_preset().printer_technology();
}

void DiffPresetDialog::show(Preset::Type type /* = Preset::TYPE_INVALID*/)
{
    if (IsShown()) {
        Raise();
        return;
    }

    this->SetTitle(_L("Compare presets"));
    m_view_type = type;

    update_bundles_from_app();
    update_controls_visibility(type);
    update_appearance();
    update_tree();
    fit_comparison(*this, *m_tree);
    CentreOnParent();
    ShowModal();
}

void DiffPresetDialog::update_presets(Preset::Type type)
{
    update_bundles_from_app();
    update_controls_visibility(type);

    if (type == Preset::TYPE_INVALID)
        for (auto preset_combos : m_preset_combos) {
            if (preset_combos.presets_left->get_type() == Preset::TYPE_PRINTER) {
                preset_combos.presets_left->update_from_bundle ();
                preset_combos.presets_right->update_from_bundle();
                break;
            }
        }
    else
        for (auto preset_combos : m_preset_combos) {
            if (preset_combos.presets_left->get_type() == type) {
                preset_combos.presets_left->update();
                preset_combos.presets_right->update();
                break;
            }
        }

    update_tree();
}

void DiffPresetDialog::update_bottom_info(wxString bottom_info)
{
    const bool show_bottom_info = !m_tree->IsShown() && !bottom_info.empty();
    if (show_bottom_info)
        m_bottom_info_line->SetLabel(bottom_info);
    m_bottom_info_line->Show(show_bottom_info);
}

void DiffPresetDialog::update_tree()
{
    Search::OptionsSearcher& searcher = wxGetApp().sidebar().get_searcher();
    searcher.sort_options_by_key();

    m_tree->Clear();
    wxString bottom_info = "";
    bool show_tree = false;

    for (auto preset_combos : m_preset_combos)
    {
        if (!preset_combos.presets_left->IsShown())
            continue;
        Preset::Type type = preset_combos.presets_left->get_type();

        const PresetCollection* presets = get_preset_collection(type);
        const Preset* left_preset  = presets->find_preset(get_selection(preset_combos.presets_left));
        const Preset* right_preset = presets->find_preset(get_selection(preset_combos.presets_right));
        if (!left_preset || !right_preset) {
            bottom_info = "One of the presets does not exist";
            preset_combos.equal_bmp->SetBitmap_(ScalableBitmap(this, "question"));
            preset_combos.equal_bmp->SetToolTip(bottom_info);
            continue;
        }

        const DynamicPrintConfig& left_config   = left_preset->config;
        const PrinterTechnology&  left_pt       = left_preset->printer_technology();
        const DynamicPrintConfig& right_congig  = right_preset->config;
        const bool shared_schema = has_nozzle_type_parameters(left_config) &&
            (type == Preset::TYPE_PRINTER || type == Preset::TYPE_PRINT || type == Preset::TYPE_FILAMENT);
        const NozzleParameterTable table = type == Preset::TYPE_PRINTER ? NozzleParameterTable::Printer :
            type == Preset::TYPE_PRINT ? NozzleParameterTable::Process : NozzleParameterTable::Filament;
        const DynamicPrintConfig& source_printer = type == Preset::TYPE_PRINTER ? left_config :
            m_preset_bundle_left->printers.get_edited_preset().config;
        const DynamicPrintConfig& target_printer = type == Preset::TYPE_PRINTER ? right_congig :
            m_preset_bundle_right->printers.get_edited_preset().config;

        if (left_pt != right_preset->printer_technology()) {
            bottom_info = "Compared presets has different printer technology";
            preset_combos.equal_bmp->SetBitmap_(ScalableBitmap(this, "question"));
            preset_combos.equal_bmp->SetToolTip(bottom_info);
            continue;
        }

        // Collect dirty options.
        const bool deep_compare = (type == Preset::TYPE_PRINTER || type == Preset::TYPE_SLA_MATERIAL);
        auto dirty_options = type == Preset::TYPE_PRINTER && left_pt == ptFFF &&
                             left_config.opt<ConfigOptionStrings>("extruder_colour")->values.size() < right_congig.opt<ConfigOptionStrings>("extruder_colour")->values.size() ?
                             presets->dirty_options(right_preset, left_preset, deep_compare) :
                             presets->dirty_options(left_preset, right_preset, deep_compare);
        if (shared_schema) {
            // The comparison dialog may select different printers on each side.
            // Recompare shared rows against those catalogs, not the active printer.
            dirty_options.erase(std::remove_if(dirty_options.begin(), dirty_options.end(), [&](const std::string& key) {
                return nozzle_parameter_option_stride(left_config, table, get_pure_opt_key(key)) != 0;
            }), dirty_options.end());
            for (const std::string& key : left_config.keys()) {
                if (nozzle_parameter_option_stride(left_config, table, key) == 0)
                    continue;
                std::vector<PresetVariantOptionDiff> differences;
                if (!compare_nozzle_parameter_option_by_identity(right_congig, target_printer,
                    left_config, source_printer, table, key, differences) || !differences.empty())
                    dirty_options.emplace_back(key);
            }
        }

        if (dirty_options.empty()) {
            //bottom_info = _L("Presets are the same");
            bottom_info = wxEmptyString;
            preset_combos.equal_bmp->SetBitmap_(ScalableBitmap(this, "equal"));
            preset_combos.equal_bmp->SetToolTip(bottom_info);
            continue;
        }

        show_tree = true;
        preset_combos.equal_bmp->SetBitmap_(ScalableBitmap(this, "not_equal"));
        /*preset_combos.equal_bmp->SetToolTip(_L("Presets are different.\n"
                                               "Click this button to select the same preset for the right and left preset."));*/

        preset_combos.equal_bmp->SetToolTip(wxEmptyString);

        // The two full names are already in the selectors above the table.
        const wxString group = type == Preset::TYPE_PRINTER ? _L("Printer") :
                               type == Preset::TYPE_FILAMENT ? _L("Filament") :
                               type == Preset::TYPE_SLA_MATERIAL ? _L("Material") : _L("Process");
        m_tree->model->AddPreset(type, group, left_pt);

        const std::map<wxString, std::string>& category_icon_map = wxGetApp().get_tab(type)->get_category_icon_map();

        // process changes of extruders count
        if (type == Preset::TYPE_PRINTER && left_pt == ptFFF &&
            left_config.opt<ConfigOptionStrings>("extruder_colour")->values.size() != right_congig.opt<ConfigOptionStrings>("extruder_colour")->values.size()) {
            wxString local_label = _L("Extruders count");
            wxString left_val = from_u8((boost::format("%1%") % left_config.opt<ConfigOptionStrings>("extruder_colour")->values.size()).str());
            wxString right_val = from_u8((boost::format("%1%") % right_congig.opt<ConfigOptionStrings>("extruder_colour")->values.size()).str());
            std::string icon = "";
            if(category_icon_map.count("Extruder 1"))
                icon = category_icon_map.at("Extruder 1");
            m_tree->Append("extruders_count", type, "General", "Capabilities", local_label, left_val, right_val, icon);
        }

        std::set<std::string> displayed_shared_options;
        for (const std::string& dirty_key : dirty_options) {
            const std::string base_key = get_pure_opt_key(dirty_key);
            const bool shared_option = shared_schema && nozzle_parameter_option_stride(left_config, table, base_key) != 0;
            const std::string opt_key = shared_option ? base_key : dirty_key;
            if (shared_option && !displayed_shared_options.emplace(opt_key).second)
                continue;
            wxString left_val = get_string_value(opt_key, left_config);
            wxString right_val = get_string_value(opt_key, right_congig);

            Search::Option option = searcher.get_option(opt_key, get_full_label(opt_key, left_config), type);
            if (shared_option ? get_pure_opt_key(option.opt_key()) != opt_key : option.opt_key() != opt_key) {
                // temporary solution, just for testing
                m_tree->Append(opt_key, type, "Undef category", "Undef group", opt_key, left_val, right_val, "undefined"); // ORCA: use low resolution compatible icon
                // When founded option isn't the correct one.
                // It can be for dirty_options: "default_print_profile", "printer_model", "printer_settings_id",
                // because of they don't exist in searcher
                continue;
            }
            std::string icon = "";
            if(category_icon_map.count(option.category))
                icon = category_icon_map.at(option.category);
            if (shared_option) {
                std::vector<PresetVariantOptionDiff> differences;
                // Transfer goes from left to right. Keep source logical indices so
                // the receiver can resolve each selected row by its real identity.
                if (compare_nozzle_parameter_option_by_identity(right_congig, target_printer,
                    left_config, source_printer, table, opt_key, differences)) {
                    const size_t stride = nozzle_parameter_option_stride(left_config, table, opt_key);
                    for (const PresetVariantOptionDiff& difference : differences) {
                        const int source_index = nozzle_parameter_value_index(left_config, table, opt_key,
                            difference.edited_index / stride, difference.edited_index % stride);
                        if (source_index < 0)
                            continue;
                        const PresetVariantRowDisplay variant = shared_nozzle_row_display(
                            left_config, source_printer, table, opt_key, difference.edited_index);
                        m_tree->Append(opt_key + "#" + std::to_string(difference.edited_index), type,
                            option.category_local, option.group_local, wxString(option.label_local) + "(" + variant.label + ")",
                            get_string_value(opt_key + "#" + std::to_string(source_index), left_config),
                            get_string_value(opt_key + "#" + std::to_string(difference.reference_index), right_congig), icon, true);
                    }
                    continue;
                }
            }
            m_tree->Append(opt_key, type, option.category_local, option.group_local, option.label_local,
                left_val, right_val, icon);
        }
    }

    bool tree_was_shown = m_tree->IsShown();
    m_tree->Show(show_tree);

    bool can_transfer_options = m_view_type == Preset::TYPE_INVALID || get_left_preset_name(m_view_type) != get_right_preset_name(m_view_type);
    m_edit_sizer->Show(show_tree && can_transfer_options);
    m_buttons->Show(m_edit_sizer->IsShown(size_t(0)) && m_use_for_transfer->GetValue());
   
    update_bottom_info(bottom_info);

    if (IsShown() && tree_was_shown != m_tree->IsShown())
        fit_comparison(*this, *m_tree);
    else
        Layout();

    // Revert sort of searcher back
    searcher.sort_options_by_label();
}

void DiffPresetDialog::update_appearance()
{
    // This dialog is created at startup and can be reopened after a theme change.
    wxGetApp().UpdateDlgDarkUI(this);
    SetBackgroundColour(DialogStyle::Surface());
    SetForegroundColour(DialogStyle::Text());
    for (auto* label : {m_top_info_line, m_bottom_info_line}) {
        label->SetBackgroundColour(GetBackgroundColour());
        label->SetForegroundColour(GetForegroundColour());
    }
    for (const auto& row : m_preset_combos)
        row.equal_bmp->SetBackgroundColour(GetBackgroundColour());

    m_tree->SetFont(::Label::Body_14);
    wxGetApp().UpdateDVCDarkUI(m_tree);
    m_tree->SetHeaderAttr(wxItemAttr(DialogStyle::Text(), DialogStyle::Chrome(), ::Label::Body_14));
    m_tree->SetRowHeight(FromDIP(26));
    m_tree->SetBackgroundColour(DialogStyle::Chrome());
    m_tree->SetAlternateRowColour(DialogStyle::Surface());
    m_tree->SetForegroundColour(DialogStyle::Text());
    for (Button* button : {m_cancel_btn, m_transfer_btn}) {
        const int width = button->GetTextExtent(button->GetLabel()).x + FromDIP(20);
        const wxSize size = FromDIP(DialogStyle::action_size_dip());
        button->SetMinSize(wxSize(std::max(size.x, width), size.y));
    }
    RefreshDialogChrome();
}

void DiffPresetDialog::on_dpi_changed(const wxRect&)
{
    for (const auto& row : m_preset_combos) {
        row.presets_left->msw_rescale();
        row.equal_bmp->msw_rescale();
        row.presets_right->msw_rescale();
    }

    m_show_all_presets->Rescale();
    m_use_for_transfer->Rescale();
    m_tree->Rescale(em_unit());
    update_appearance();
    fit_comparison(*this, *m_tree);
}

void DiffPresetDialog::on_sys_color_changed()
{
    for (const auto& row : m_preset_combos) {
        row.presets_left->msw_rescale();
        row.equal_bmp->msw_rescale();
        row.presets_right->msw_rescale();
    }
    m_tree->Rescale();
    update_appearance();
}

void DiffPresetDialog::update_compatibility(const std::string& preset_name, Preset::Type type, PresetBundle* preset_bundle)
{
    PresetCollection* presets = get_preset_collection(type, preset_bundle);

    bool print_tab = type == Preset::TYPE_PRINT || type == Preset::TYPE_SLA_PRINT;
    bool printer_tab = type == Preset::TYPE_PRINTER;
    bool technology_changed = false;

    if (printer_tab) {
        const Preset& new_printer_preset = *presets->find_preset(preset_name, true);
        PrinterTechnology    old_printer_technology = presets->get_selected_preset().printer_technology();
        PrinterTechnology    new_printer_technology = new_printer_preset.printer_technology();

        technology_changed = old_printer_technology != new_printer_technology;
    }

    // select preset
    presets->select_preset_by_name(preset_name, false);

    // Mark the print & filament enabled if they are compatible with the currently selected preset.
    // The following method should not discard changes of current print or filament presets on change of a printer profile,
    // if they are compatible with the current printer.
    auto update_compatible_type = [](bool technology_changed, bool on_page, bool show_incompatible_presets) {
        return  technology_changed ? PresetSelectCompatibleType::Always :
            on_page ? PresetSelectCompatibleType::Never :
            show_incompatible_presets ? PresetSelectCompatibleType::OnlyIfWasCompatible : PresetSelectCompatibleType::Always;
    };
    if (print_tab || printer_tab)
        preset_bundle->update_compatible(
            update_compatible_type(technology_changed, print_tab, true),
            update_compatible_type(technology_changed, false, true));

    bool is_left_presets = preset_bundle == m_preset_bundle_left.get();
    PrinterTechnology pr_tech = preset_bundle->printers.get_selected_preset().printer_technology();

    // update preset comboboxes
    for (auto preset_combos : m_preset_combos)
    {
        PresetComboBox* cb = is_left_presets ? preset_combos.presets_left : preset_combos.presets_right;
        Preset::Type presets_type = cb->get_type();
        if ((print_tab && (
                (pr_tech == ptFFF && presets_type == Preset::TYPE_FILAMENT) ||
                (pr_tech == ptSLA && presets_type == Preset::TYPE_SLA_MATERIAL) )) ||
            (printer_tab && (
                (pr_tech == ptFFF && (presets_type == Preset::TYPE_PRINT || presets_type == Preset::TYPE_FILAMENT) ) ||
                (pr_tech == ptSLA && (presets_type == Preset::TYPE_SLA_PRINT || presets_type == Preset::TYPE_SLA_MATERIAL) )) ))
            cb->update();
    }

    if (technology_changed &&
        m_preset_bundle_left.get()->printers.get_selected_preset().printer_technology() ==
        m_preset_bundle_right.get()->printers.get_selected_preset().printer_technology())
    {
        m_pr_technology = m_preset_bundle_left.get()->printers.get_edited_preset().printer_technology();
        update_controls_visibility();
    }
}

void DiffPresetDialog::button_event(Action act)
{
    EndModal(act == Action::Transfer ? wxID_OK : wxID_CANCEL);
    if (act == Action::Transfer)
        wxPostEvent(this, SimpleEvent(EVT_DIFF_DIALOG_TRANSFER));
}

std::string DiffPresetDialog::get_left_preset_name(Preset::Type type)
{
    PresetComboBox* cb = m_preset_combos[int(type - Preset::TYPE_PRINT)].presets_left;
    return Preset::remove_suffix_modified(get_selection(cb));
}

std::string DiffPresetDialog::get_right_preset_name(Preset::Type type)
{
    PresetComboBox* cb = m_preset_combos[int(type - Preset::TYPE_PRINT)].presets_right;
    return Preset::remove_suffix_modified(get_selection(cb));
}

}

}    // namespace Slic3r::GUI
