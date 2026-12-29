#include "libslic3r/libslic3r.h"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/NozzlePreset.hpp"
#include "libslic3r/FilamentCompatibility.hpp"
#include "libslic3r/Utils.hpp"
#include "GUI_ObjectList.hpp"
#include "PrepareToolbarLayout.hpp"
#include "Widgets/ControlAppearance.hpp"
#include "imgui/control_feedback.h"
#include "FilamentSelection.hpp"
#include <cfloat>
#include "slic3r/Utils/PrinterCover.hpp"
#include "OfficialFilamentColorDialog.hpp"
#include "GUI_Factories.hpp"
// #include "GUI_ObjectLayers.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "GUI_Colors.hpp"
#include "UITour.hpp"
#include "I18N.hpp"
#include "Plater.hpp"
#include "BitmapComboBox.hpp"
#include "BitmapCache.hpp"
#include "MainFrame.hpp"
#include "AnalyticsDataUploadManager.hpp"

#include "slic3r/Utils/UndoRedo.hpp"

#include "OptionsGroup.hpp"
#include "Tab.hpp"
#include "wxExtensions.hpp"
#include "libslic3r/Model.hpp"
#include "GLCanvas3D.hpp"
#include "Selection.hpp"
#include "PartPlate.hpp"
#include "format.hpp"
#include "NotificationManager.hpp"
#include "MsgDialog.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/StyledDialog.hpp"
#include "Widgets/ButtonPaint.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/ProgressDialog.hpp"
#include "Widgets/PopupWindow.hpp"
#include "Widgets/PopupListStyle.hpp"
#include "Widgets/Label.hpp"
#include "SingleChoiceDialog.hpp"

#include <boost/algorithm/string.hpp>
#include <boost/log/utility/setup/common_attributes.hpp>
#include <boost/log/trivial.hpp>
#include <algorithm>
#include <cmath>  // for std::isnan, std::isinf
#include <cstdint>

#include <wx/bmpbndl.h>
#include <wx/button.h>
#include <wx/dialog.h>
#include <wx/dcbuffer.h>
#include <wx/dcgraph.h>
#include <wx/display.h>
#include <wx/graphics.h>
#include <wx/toplevel.h>
#include <wx/sizer.h>
#include <wx/control.h>
#include <wx/image.h>
#include <wx/panel.h>
#include <functional>
#include <map>
#include <wx/progdlg.h>
#include <wx/listbook.h>
#include <wx/numformatter.h>
#include <wx/headerctrl.h>
#include <glad/gl.h>
#include <wx/glcanvas.h>
#include <cstring>
#include <optional>

#include "slic3r/Utils/FixModelByWin10.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/PrintConfig.hpp"

#ifdef __WXMSW__
#include "wx/uiaction.h"
#include <wx/renderer.h>
#include <wx/weakref.h>
#endif /* __WXMSW__ */
#include "Gizmos/GLGizmoScale.hpp"

#include "PhysicalPrinterDialog.hpp"
#include "ParamsDialog.hpp"

#include "simple/DeviceListSimple.hpp"


#ifndef IMGUI_DEFINE_MATH_OPERATORS
#define IMGUI_DEFINE_MATH_OPERATORS
#endif
#include <imgui/imgui_internal.h>
#include "slic3r/Config/DispConfig.h"
#include "print_manage/data/DataCenter.hpp"
#include "GLTexture.hpp"
#include "print_manage/Utils.hpp"

#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/ModelInstance.hpp"

namespace Slic3r
{
namespace GUI
{
wxDEFINE_EVENT(EVT_OBJ_LIST_OBJECT_SELECT, SimpleEvent);
wxDEFINE_EVENT(EVT_OBJ_LIST_COLUMN_SELECT, IntEvent);
wxDEFINE_EVENT(EVT_PARTPLATE_LIST_PLATE_SELECT, IntEvent);
wxDEFINE_EVENT(EVT_UPDATE_DEVICES, wxCommandEvent);
wxDEFINE_EVENT(EVT_OPEN_DEVICE_LIST, wxCommandEvent);

static PrinterTechnology printer_technology() { return wxGetApp().preset_bundle->printers.get_selected_preset().printer_technology(); }

static const Selection& scene_selection()
{
    // BBS AssembleView canvas has its own selection
    if (wxGetApp().plater()->get_current_canvas3D()->get_canvas_type() == GLCanvas3D::ECanvasType::CanvasAssembleView)
        return wxGetApp().plater()->get_assmeble_canvas3D()->get_selection();

    return wxGetApp().plater()->get_view3D_canvas3D()->get_selection();
}

// Config from current edited printer preset
static DynamicPrintConfig& printer_config() { return wxGetApp().preset_bundle->printers.get_edited_preset().config; }

static size_t current_physical_filaments_count()
{
    if (const PresetBundle *bundle = wxGetApp().preset_bundle;
        bundle != nullptr)
        return bundle->filament_presets.size();
    const int count = wxGetApp().filaments_cnt();
    return count > 0 ? size_t(count) : size_t(0);
}

static size_t structured_filaments_count(size_t num_physical)
{
    const PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return num_physical;

    const size_t mixed_count = bundle->mixed_filaments.public_virtual_span();
    if (num_physical > kMaxPhysicalFilaments ||
        mixed_count > kMaxPaintFilamentId - num_physical)
        return num_physical;
    return num_physical + mixed_count;
}

static int filaments_count()
{
    return int(structured_filaments_count(
        current_physical_filaments_count()));
}

static bool structured_filament_id_is_assignable(int filament_id_1based)
{
    if (filament_id_1based <= 0)
        return true;

    const PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return size_t(filament_id_1based) <= current_physical_filaments_count();

    const size_t num_physical = current_physical_filaments_count();
    if (size_t(filament_id_1based) <= num_physical)
        return true;
    if (!bundle->mixed_filaments.is_mixed(
            unsigned(filament_id_1based), num_physical))
        return false;
    const MixedFilament *mixed =
        bundle->mixed_filaments.mixed_filament_from_id(
            unsigned(filament_id_1based), num_physical);
    return mixed != nullptr && mixed->is_available(num_physical) &&
        is_user_visible_filament(unsigned(filament_id_1based), num_physical, bundle->mixed_filaments);
}

// Keep the source identity columns with shared business values even when the
// settings menu filters those internal columns out of its visible option list.
static bool merge_object_setting_options(DynamicPrintConfig& target, const DynamicPrintConfig& source,
                                         const t_config_option_keys& keys, bool copy_nil = true)
{
    try {
        const auto& reference = wxGetApp().preset_bundle->prints.get_edited_preset().config;
        if (printer_technology() == ptFFF &&
            has_nozzle_type_parameters(reference))
            merge_local_process_parameter_overrides(target, source, reference, keys, copy_nil);
        else
            target.apply_only(source, keys, true);
        return true;
    } catch (const ConfigurationError& error) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": " << error.what();
        show_error(nullptr, wxString::FromUTF8(error.what()));
        return false;
    }
}

// Whether the last ImGui item asks for its context menu. On GTK a popup menu opened while the right
// button is still down closes when that button is released, so the menu only stayed open while the
// button was held: open it on release there, as the 3D scene does. Elsewhere it opens on press, as before.
static bool imgui_item_context_menu_requested()
{
#ifdef __WXGTK__
    return ImGui::IsItemHovered() && ImGui::IsMouseReleased(ImGuiMouseButton_Right);
#else
    return ImGui::IsItemClicked(ImGuiMouseButton_Right);
#endif
}

static void take_snapshot(const std::string& snapshot_name)
{
    Plater* plater = wxGetApp().plater();
    if (plater)
        plater->take_snapshot(snapshot_name);
}

// Track the cell rectangle instead of retaining a data item across reloads.
// Native data views already send their own pointer feedback.
void bind_checkbox_column(wxDataViewCtrl& view, unsigned int column)
{
#ifdef __WXMSW__
    auto* body = view.GetMainWindow();
    auto previous = std::make_shared<wxRect>();
    const auto update = [&view, body, column, previous](wxMouseEvent& event) {
        wxRect next;
        if (!event.Leaving()) {
            wxDataViewItem item;
            wxDataViewColumn* hit = nullptr;
            view.HitTest(view.ScreenToClient(body->ClientToScreen(event.GetPosition())), item, hit);
            if (item.IsOk() && hit && hit->GetModelColumn() == column) {
                next = view.GetItemRect(item, hit);
                next.SetPosition(body->ScreenToClient(view.ClientToScreen(next.GetPosition())));
            }
        }
        if (next != *previous || event.LeftDown() || event.LeftUp()) {
            if (!previous->IsEmpty())
                body->RefreshRect(*previous, false);
            if (!next.IsEmpty() && next != *previous)
                body->RefreshRect(next, false);
            *previous = next;
        }
        event.Skip();
    };
    body->Bind(wxEVT_MOTION, update);
    body->Bind(wxEVT_LEFT_DOWN, update);
    body->Bind(wxEVT_LEFT_UP, update);
    body->Bind(wxEVT_LEAVE_WINDOW, update);
#endif
}

static void draw_checkbox_cell(wxDataViewCtrl& view, wxDC& dc, const wxRect& rect, int flags)
{
#ifdef __WXMSW__
    auto* body = view.GetMainWindow();
    const auto mouse = wxGetMouseState();
    const wxPoint pos = body->ScreenToClient(mouse.GetPosition());
    if (view.IsEnabled() && body->GetClientRect().Contains(pos) && rect.Contains(dc.DeviceToLogical(pos))) {
        flags |= wxCONTROL_CURRENT;
        if (mouse.LeftIsDown())
            flags |= wxCONTROL_PRESSED;
    }
#endif
    paint_dialog_checkbox(dc, view, rect, flags);
}

// ObjectList handles selection and activation. Store the three printable
// states in the model and draw at the current DPI, including after a theme change.
class PrintableRenderer final : public wxDataViewCustomRenderer
{
public:
    PrintableRenderer()
        : wxDataViewCustomRenderer("long", wxOSX ? wxDATAVIEW_CELL_EDITABLE : wxDATAVIEW_CELL_INERT, wxALIGN_CENTER)
    {}
    bool SetValue(const wxVariant& value) override
    {
        m_printable = static_cast<PrintIndicator>(value.GetLong());
        return true;
    }
    bool GetValue(wxVariant& value) const override
    {
        value = static_cast<long>(m_printable);
        return true;
    }
    wxSize GetSize() const override { return GetView()->FromDIP(wxSize(16, 16)); }
    bool Render(wxRect rect, wxDC* dc, int state) override
    {
        if (m_printable != piUndef) {
            int flags = m_printable == piPrintable ? wxCONTROL_CHECKED : 0;
            if (!enabled_for_paint(*GetView()) || !GetEnabled())
                flags |= wxCONTROL_DISABLED;
            if (state & wxDATAVIEW_CELL_PRELIT)
                flags |= wxCONTROL_CURRENT;
            draw_checkbox_cell(*GetView(), *dc, rect, flags);
        }
        return true;
    }
private:
    PrintIndicator m_printable = piUndef;
};

#ifdef __WXMSW__
class wxRenderer : public wxDelegateRendererNative
{
    // wx installs this renderer application-wide. A generic data view may
    // pass either its control or the internal scrolling window to it.
    static bool dialog_view(wxWindow* win)
    {
        return win && (dynamic_cast<wxDataViewCtrl*>(win) || dynamic_cast<wxDataViewCtrl*>(win->GetParent())) &&
               DialogStyle::IsStyled(win);
    }

public:
    wxRenderer() : wxDelegateRendererNative(wxRendererNative::Get()) {}

    void DrawItemSelectionRect(wxWindow* win, wxDC& dc, const wxRect& rect, int flags) override
    {
        if (dialog_view(win) && (flags & wxCONTROL_SELECTED)) {
            wxDCPenChanger pen(dc, *wxTRANSPARENT_PEN);
            wxDCBrushChanger brush(dc, wxBrush(DialogStyle::SelectedRow()));
            dc.DrawRectangle(rect);
            return;
        }
        GetGeneric().DrawItemSelectionRect(win, dc, rect, flags);
    }

    wxSize GetCheckBoxSize(wxWindow* win, int flags) override
    {
        return dialog_view(win) ? win->FromDIP(wxSize(16, 16)) : wxDelegateRendererNative::GetCheckBoxSize(win, flags);
    }

    void DrawCheckBox(wxWindow* win, wxDC& dc, const wxRect& rect, int flags) override
    {
        if (auto* view = dynamic_cast<wxDataViewCtrl*>(win); view && dialog_view(win))
            draw_checkbox_cell(*view, dc, rect, flags);
        else
            wxDelegateRendererNative::DrawCheckBox(win, dc, rect, flags);
    }

    void DrawTreeItemButton(wxWindow* win, wxDC& dc, const wxRect& rect, int flags) override
    {
        if (!dialog_view(win)) {
            wxDelegateRendererNative::DrawTreeItemButton(win, dc, rect, flags);
            return;
        }

        const int d = win->FromDIP(3);
        const wxPoint centre(rect.x + rect.width / 2, rect.y + rect.height / 2);
        wxDCPenChanger pen(dc, wxPen(DialogStyle::Text(), win->FromDIP(1)));
        if (flags & wxCONTROL_EXPANDED) {
            wxPoint arrow[]{{-d, -d / 2}, {0, d / 2}, {d, -d / 2}};
            dc.DrawLines(3, arrow, centre.x, centre.y);
        } else {
            wxPoint arrow[]{{-d / 2, -d}, {d / 2, 0}, {-d / 2, d}};
            dc.DrawLines(3, arrow, centre.x, centre.y);
        }
    }
};
#endif

ObjectList::ObjectList(wxWindow* parent) : wxDataViewCtrl(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxDV_MULTIPLE)
{
    wxGetApp().UpdateDVCDarkUI(this, true);

#ifdef __linux__
    // Temporary fix for incorrect dark mode application regarding list item's text color.
    // See: https://github.com/SoftFever/CrealityPrint/issues/2086
    this->SetForegroundColour(*wxBLACK);
#endif

    SetFont(Label::sysFont(13));
#ifdef __WXMSW__
    GenericGetHeader()->SetFont(Label::sysFont(13));
    static auto render = new wxRenderer;
    wxRendererNative::Set(render);
#endif

    // create control
    create_objects_ctrl();
    bind_checkbox_column(*this, colPrint);

    m_device_list_data.set_object_list(this);

    m_png_textures.reset(new ObjList_Png_Texture_Wrapper);

    //BBS: add part plate related event
    //Bind(EVT_PARTPLATE_LIST_PLATE_SELECT, &ObjectList::on_select_plate, this);

    // describe control behavior
    Bind(wxEVT_DATAVIEW_SELECTION_CHANGED, [this](wxDataViewEvent& event) {
        // detect the current mouse position here, to pass it to list_manipulation() method
        // if we detect it later, the user may have moved the mouse pointer while calculations are performed, and this would mess-up the
        // HitTest() call performed into list_manipulation()
        if (!GetScreenRect().Contains(wxGetMousePosition())) {
            return;
        }
#ifndef __WXOSX__
        const wxPoint mouse_pos = this->get_mouse_position_in_control();
#endif

#ifndef __APPLE__
        // On Windows and Linux:
        // It's not invoked KillFocus event for "temporary" panels (like "Manipulation panel", "Settings", "Layer ranges"),
        // if we change selection in object list.
        // But, if we call SetFocus() for ObjectList it will cause an invoking of a KillFocus event for "temporary" panels
        this->SetFocus();
#else
        // To avoid selection update from SetSelection() and UnselectAll() under osx
        if (m_prevent_list_events)
            return;
#endif // __APPLE__

        /* For multiple selection with pressed SHIFT,
         * event.GetItem() returns value of a first item in selection list
         * instead of real last clicked item.
         * So, let check last selected item in such strange way
         */
#ifdef __WXMSW__
        // Workaround for entering the column editing mode on Windows. Simulate keyboard enter when another column of the active line is selected.
        int new_selected_column = -1;
#endif //__WXMSW__
        if (wxGetKeyState(WXK_SHIFT)) {
            wxDataViewItemArray sels;
            GetSelections(sels);
            if (!sels.empty() && sels.front() == m_last_selected_item)
                m_last_selected_item = sels.back();
            else
                m_last_selected_item = event.GetItem();
        } else {
            wxDataViewItem new_selected_item = event.GetItem();
            // BBS: use wxDataViewCtrl's internal mechanism
#if 0
#ifdef __WXMSW__
			// Workaround for entering the column editing mode on Windows. Simulate keyboard enter when another column of the active line is selected.
		    wxDataViewItem    item;
		    wxDataViewColumn *col;
		    this->HitTest(this->get_mouse_position_in_control(), item, col);
		    new_selected_column = (col == nullptr) ? -1 : (int)col->GetModelColumn();
	        if (new_selected_item == m_last_selected_item && m_last_selected_column != -1 && m_last_selected_column != new_selected_column) {
	        	// Mouse clicked on another column of the active row. Simulate keyboard enter to enter the editing mode of the current column.
	        	wxUIActionSimulator sim;
				sim.Char(WXK_RETURN);
	        }
#endif //__WXMSW__
#endif
            m_last_selected_item = new_selected_item;
        }
#ifdef __WXMSW__
        m_last_selected_column = new_selected_column;
#endif //__WXMSW__

        ObjectDataViewModelNode* sel_node = (ObjectDataViewModelNode*) event.GetItem().GetID();
        if (sel_node && (sel_node->GetType() & ItemType::itPlate)) {
            if (wxGetApp().plater()->is_preview_shown()) {
                wxGetApp().plater()->select_sliced_plate(sel_node->GetPlateIdx());
            } else {
                wxGetApp().plater()->select_plate(sel_node->GetPlateIdx());
            }
            wxGetApp().plater()->deselect_all();
        } else {
            selection_changed();
        }
#ifndef __WXMSW__
        set_tooltip_for_item(this->get_mouse_position_in_control());
#endif //__WXMSW__

#ifndef __WXOSX__
        list_manipulation(mouse_pos);
#endif //__WXOSX__
    });

#ifdef __WXOSX__
    // Key events are not correctly processed by the wxDataViewCtrl on OSX.
    // Our patched wxWidgets process the keyboard accelerators.
    // On the other hand, using accelerators will break in-place editing on Windows & Linux/GTK (there is no in-place editing working on OSX
    // for wxDataViewCtrl for now).
    //    Bind(wxEVT_KEY_DOWN, &ObjectList::OnChar, this);
    {
        // Accelerators
        // 	wxAcceleratorEntry entries[25];
        wxAcceleratorEntry entries[26];
        int                index = 0;
        entries[index++].Set(wxACCEL_CTRL, (int) 'C', wxID_COPY);
        entries[index++].Set(wxACCEL_CTRL, (int) 'X', wxID_CUT);
        entries[index++].Set(wxACCEL_CTRL, (int) 'V', wxID_PASTE);
        entries[index++].Set(wxACCEL_CTRL, (int) 'M', wxID_DUPLICATE);
        entries[index++].Set(wxACCEL_CTRL, (int) 'A', wxID_SELECTALL);
        entries[index++].Set(wxACCEL_CTRL, (int) 'Z', wxID_UNDO);
        entries[index++].Set(wxACCEL_CTRL, (int) 'Y', wxID_REDO);
        entries[index++].Set(wxACCEL_NORMAL, WXK_BACK, wxID_DELETE);
        // entries[index++].Set(wxACCEL_NORMAL, int('+'), wxID_ADD);
        // entries[index++].Set(wxACCEL_NORMAL, WXK_NUMPAD_ADD, wxID_ADD);
        // entries[index++].Set(wxACCEL_NORMAL, int('-'), wxID_REMOVE);
        // entries[index++].Set(wxACCEL_NORMAL, WXK_NUMPAD_SUBTRACT, wxID_REMOVE);
        // entries[index++].Set(wxACCEL_NORMAL, int('p'), wxID_PRINT);

        int numbers_cnt = 0;
        for (auto char_number : {'1', '2', '3', '4', '5', '6', '7', '8', '9'}) {
            entries[index + numbers_cnt].Set(wxACCEL_NORMAL, int(char_number), wxID_LAST + numbers_cnt + 1);
            entries[index + 9 + numbers_cnt].Set(wxACCEL_NORMAL, WXK_NUMPAD0 + numbers_cnt - 1, wxID_LAST + numbers_cnt + 1);
            numbers_cnt++;
            // index++;
        }
        wxAcceleratorTable accel(26, entries);
        SetAcceleratorTable(accel);

        this->Bind(wxEVT_MENU, [this](wxCommandEvent& evt) { this->copy(); }, wxID_COPY);
        this->Bind(wxEVT_MENU, [this](wxCommandEvent& evt) { this->paste(); }, wxID_PASTE);
        this->Bind(wxEVT_MENU, [this](wxCommandEvent& evt) { this->select_item_all_children(); }, wxID_SELECTALL);
        this->Bind(wxEVT_MENU, [this](wxCommandEvent& evt) { this->remove(); }, wxID_DELETE);
        this->Bind(wxEVT_MENU, [this](wxCommandEvent& evt) { this->undo(); }, wxID_UNDO);
        this->Bind(wxEVT_MENU, [this](wxCommandEvent& evt) { this->redo(); }, wxID_REDO);
        this->Bind(wxEVT_MENU, [this](wxCommandEvent& evt) { this->cut(); }, wxID_CUT);
        this->Bind(wxEVT_MENU, [this](wxCommandEvent& evt) { this->clone(); }, wxID_DUPLICATE);
        // this->Bind(wxEVT_MENU, [this](wxCommandEvent &evt) { this->increase_instances();        }, wxID_ADD);
        // this->Bind(wxEVT_MENU, [this](wxCommandEvent &evt) { this->decrease_instances();        }, wxID_REMOVE);
        // this->Bind(wxEVT_MENU, [this](wxCommandEvent &evt) { this->toggle_printable_state();    }, wxID_PRINT);

        for (int i = 1; i < 10; i++)
            this->Bind(
                wxEVT_MENU,
                [this, i](wxCommandEvent& evt) {
                    if (filaments_count() > 1 && i <= filaments_count() &&
                        structured_filament_id_is_assignable(i))
                        this->set_extruder_for_selected_items(i);
                },
                wxID_LAST + i);

        m_accel = accel;
    }
#else //__WXOSX__
    Bind(wxEVT_CHAR, [this](wxKeyEvent& event) { key_event(event); }); // doesn't work on OSX
#endif

#ifdef __WXMSW__
    GetMainWindow()->Bind(wxEVT_MOTION, [this](wxMouseEvent& event) {
        // BBS
        // this->SetFocus();
        set_tooltip_for_item(this->get_mouse_position_in_control());
        event.Skip();
    });
#endif //__WXMSW__

    Bind(wxEVT_DATAVIEW_ITEM_CONTEXT_MENU, &ObjectList::OnContextMenu, this);

    // BBS
    Bind(wxEVT_DATAVIEW_ITEM_BEGIN_DRAG, &ObjectList::OnBeginDrag, this);
    Bind(wxEVT_DATAVIEW_ITEM_DROP_POSSIBLE, &ObjectList::OnDropPossible, this);
    Bind(wxEVT_DATAVIEW_ITEM_DROP, &ObjectList::OnDrop, this);

    Bind(wxEVT_DATAVIEW_ITEM_START_EDITING, &ObjectList::OnStartEditing, this);
    Bind(wxEVT_DATAVIEW_ITEM_EDITING_STARTED, &ObjectList::OnEditingStarted, this);
    Bind(wxEVT_DATAVIEW_ITEM_EDITING_DONE, &ObjectList::OnEditingDone, this);

    Bind(wxEVT_DATAVIEW_ITEM_VALUE_CHANGED, &ObjectList::ItemValueChanged, this);

    // BBS: dont need to do extra setting for a deleted object
    // Bind(wxCUSTOMEVT_LAST_VOLUME_IS_DELETED, [this](wxCommandEvent& e)   { last_volume_is_deleted(e.GetInt()); });

    Bind(wxEVT_SIZE, ([this](wxSizeEvent& e) {
             if (m_last_size == this->GetSize()) {
                 e.Skip();
                 return;
             } else {
                 m_last_size = this->GetSize();
             }
#ifdef __WXGTK__
             // On GTK, the EnsureVisible call is postponed to Idle processing (see wxDataViewCtrl::m_ensureVisibleDefered).
             // So the postponed EnsureVisible() call is planned for an item, which may not exist at the Idle processing time, if this
             // wxEVT_SIZE event is succeeded by a delete of the currently active item. We are trying our luck by postponing the wxEVT_SIZE
             // triggered EnsureVisible(), which seems to be working as of now.
             this->CallAfter([this]() { ensure_current_item_visible(); });
#else
             update_name_column_width();

             // BBS
             this->CallAfter([this]() { ensure_current_item_visible(); });
#endif
             e.Skip();
         }));

    Bind(EVT_OBJ_LIST_COLUMN_SELECT, [this](IntEvent& event) {
        int type = event.get_data();

        if (type == 0) {
            show_context_menu(true);
        } else if (type == ObjList_Texture::IM_TEXTURE_NAME::texSupportPainting) {
            GLGizmosManager& gizmos_mgr = wxGetApp().plater()->get_view3D_canvas3D()->get_gizmos_manager();
            if (gizmos_mgr.get_current_type() != GLGizmosManager::EType::FdmSupports)
                gizmos_mgr.open_gizmo(GLGizmosManager::EType::FdmSupports);
            else
                gizmos_mgr.reset_all_states();

        } else if (type == ObjList_Texture::IM_TEXTURE_NAME::texColorPainting) {
            GLGizmosManager& gizmos_mgr = wxGetApp().plater()->get_view3D_canvas3D()->get_gizmos_manager();
            if (gizmos_mgr.get_current_type() != GLGizmosManager::EType::MmuSegmentation)
                gizmos_mgr.open_gizmo(GLGizmosManager::EType::MmuSegmentation);
            else
                gizmos_mgr.reset_all_states();
        }
    });

    Bind(EVT_UPDATE_DEVICES, [this](wxCommandEvent& evt) { 
        // mark to update device list
        m_device_list_dirty_mark = true;
        m_device_list_dirty_mark_fluidd = true;

        auto *bundle = wxGetApp().preset_bundle;
        auto *app_config = wxGetApp().app_config;
        const auto *printer = bundle != nullptr ? &bundle->printers.get_selected_preset() : nullptr;
        if (DM::k3_cfs_grouping_enabled && printer && has_independent_nozzle_mapping(printer->config) && app_config) {
            const std::string mac = get_preset_bound_device_mac(*printer);
            const auto saved = app_config->get_k3_offline_cfs_connection(*printer, mac);
            const auto reported = DM::DataCenter::Ins().reported_cfs_connection(mac);
            if (reported.has_value() && reported != saved)
                app_config->set_k3_offline_cfs_connection(*printer, mac, reported);
        }

        if (m_pending_nozzle_sync_request_id != 0) {
            const bool response_handled = sync_nozzle_information_from_bound_device();
            if (response_handled || --m_pending_nozzle_sync_updates_left <= 0) {
                m_pending_nozzle_sync_device_mac.clear();
                m_pending_nozzle_sync_request_id = 0;
                m_pending_nozzle_sync_updates_left = 0;
                m_filament_menu_nozzles_ready = {};
            }
        }

        if(wxGetApp().easy_mode()) {
            Slic3r::GUI::SimpleDeviceMgr::instance().get_device_list_data_simple(true);
        }
        
        if (m_device_list_popup_opened) {
            wxGetApp().plater()->get_current_canvas3D()->render();
        }
    });

    Bind(EVT_OPEN_DEVICE_LIST, [this](wxCommandEvent& evt) {
        // open device list
        if (!m_device_list_popup_opened) {
            m_device_list_popup_open_request = true;
            wxGetApp().plater()->set_current_canvas_as_dirty();
            wxGetApp().plater()->get_current_canvas3D()->render();
        }
    });

    m_last_size = this->GetSize();
}

ObjectList::~ObjectList()
{
    if (m_objects_model)
        m_objects_model->DecRef();
    m_png_textures.reset();
    IMTexture::release_texture(m_toolbar_printer_edit_texture);
    IMTexture::release_texture(m_toolbar_printer_settings_texture);
    IMTexture::release_texture(m_printer_setting_svg_texture);
    IMTexture::release_texture(m_printer_collapse_svg_texture);
    IMTexture::release_texture(m_nozzle_card_svg_texture);
    IMTexture::release_texture(m_nozzle_sync_svg_texture);
    IMTexture::release_texture(m_nozzle_setting_svg_texture);
}

bool ObjectList::ObjList_Texture::init_svg_texture()
{
    bool        is_dark = wxGetApp().dark_mode();
    std::string svg     = is_dark ? "/images/obj_list_integrate_icon_dark.svg" : "/images/obj_list_integrate_icon_light.svg";
    m_custom_texture_ids.fill(nullptr);
    m_custom_texture_ids_selected.fill(nullptr);

    const bool atlas_ok = IMTexture::load_from_svg_file(Slic3r::resources_dir() + svg, texCount * 20, 40, m_texture_id);

    auto load_custom = [&](IM_TEXTURE_NAME name, const std::string& filename, bool recolor_selected) {
        // Render larger and let ImGui downscale.
        constexpr unsigned kIconTexSizePx = 64;

        ImTextureID normal_id = nullptr;
        if (!IMTexture::load_from_svg_file(Slic3r::resources_dir() + filename, kIconTexSizePx, kIconTexSizePx, normal_id))
            return;
        m_custom_texture_ids[name] = normal_id;

        if (recolor_selected) {
            ImTextureID selected_id = nullptr;
            if (IMTexture::load_from_svg_file_recolor_green(Slic3r::resources_dir() + filename, kIconTexSizePx, kIconTexSizePx, selected_id, /*to_white*/ is_dark))
                m_custom_texture_ids_selected[name] = selected_id;
        }

        if (!m_custom_texture_ids_selected[name])
            m_custom_texture_ids_selected[name] = m_custom_texture_ids[name];
    };

    load_custom(texNormalPart, "/images/menu_add_part.svg", true);
    load_custom(texNegativePart, "/images/menu_add_negative.svg", true);
    load_custom(texModifier, "/images/menu_add_modifier.svg", true);
    load_custom(texSupportBlock, "/images/menu_support_blocker.svg", true);
    load_custom(texSupportEnforcer, "/images/menu_support_enforcer.svg", true);
    load_custom(texLayerRoot, "/images/height_range_modifier.svg", true);

    m_valid = atlas_ok;

    return m_valid;
}

ImTextureID ObjectList::ObjList_Texture::get_custom_texture_id(IM_TEXTURE_NAME name, bool selected) const
{
    if (name >= texNormalPart && name <= texSupportEnforcer)
        return nullptr;

    const auto& arr = selected ? m_custom_texture_ids_selected : m_custom_texture_ids;
    if (size_t(name) >= arr.size())
        return nullptr;
    return arr[name];
}

void ObjectList::set_min_height()
{
    // BBS
#if 0
    if (m_items_count == size_t(-1))
        m_items_count = 7;
    int list_min_height = lround(2.25 * (m_items_count + 1) * wxGetApp().em_unit()); // +1 is for height of control header
    this->SetMinSize(wxSize(1, list_min_height));
#endif
}

void ObjectList::update_min_height()
{
    wxDataViewItemArray all_items;
    m_objects_model->GetAllChildren(wxDataViewItem(nullptr), all_items);
    size_t items_cnt = all_items.Count();
#if 0
    if (items_cnt < 7)
        items_cnt = 7;
    else if (items_cnt >= 15)
        items_cnt = 15;
#else
    items_cnt = 8;
#endif

    if (m_items_count == items_cnt)
        return;

    m_items_count = items_cnt;
    set_min_height();
}

void ObjectList::create_objects_ctrl()
{
    // BBS
#if 0
    /* Temporary workaround for the correct behavior of the Scrolled sidebar panel:
     * 1. set a height of the list to some big value
     * 2. change it to the normal(meaningful) min value after first whole Mainframe updating/layouting
     */
    SetMinSize(wxSize(-1, 3000));
#endif

    m_objects_model = new ObjectDataViewModel;
    AssociateModel(m_objects_model);
    m_objects_model->SetAssociatedControl(this);
#if wxUSE_DRAG_AND_DROP && wxUSE_UNICODE
    EnableDragSource(wxDF_UNICODETEXT);
    EnableDropTarget(wxDF_UNICODETEXT);
#endif // wxUSE_DRAG_AND_DROP && wxUSE_UNICODE

    const int em = wxGetApp().em_unit();

    m_columns_width.resize(colCount);
    m_columns_width[colName]         = 22;
    m_columns_width[colPrint]        = 3;
    m_columns_width[colFilament]     = 5;
    m_columns_width[colSupportPaint] = 3;
    m_columns_width[colSinking]      = 3;
    m_columns_width[colColorPaint]   = 3;
    m_columns_width[colEditing]      = 3;

    // column ItemName(Icon+Text) of the view control:
    // And Icon can be consisting of several bitmaps
    BitmapTextRenderer* bmp_text_renderer = new BitmapTextRenderer();
    bmp_text_renderer->set_can_create_editor_ctrl_function([this]() {
        auto type = m_objects_model->GetItemType(GetSelection());
        return type & (itVolume | itObject | itPlate);
    });

    // BBS
    wxDataViewColumn* name_col = new wxDataViewColumn(_L("Name"), bmp_text_renderer, colName, m_columns_width[colName] * em, wxALIGN_LEFT,
                                                      wxDATAVIEW_COL_RESIZABLE);
    // name_col->SetBitmap(create_scaled_bitmap("organize", nullptr, FromDIP(18)));
    AppendColumn(name_col);

    AppendColumn(new wxDataViewColumn(" ", new PrintableRenderer(), colPrint, 3 * em, wxALIGN_CENTER_HORIZONTAL, 0));

    // column Extruder of the view control:
    BitmapChoiceRenderer* bmp_choice_renderer = new BitmapChoiceRenderer();
    bmp_choice_renderer->set_can_create_editor_ctrl_function(
        [this]() { return m_objects_model->GetItemType(GetSelection()) & (itVolume | itLayer | itObject); });
    bmp_choice_renderer->set_default_extruder_idx([this]() { return m_objects_model->GetDefaultExtruderIdx(GetSelection()); });
    bmp_choice_renderer->set_has_default_extruder([this]() {
        return m_objects_model->GetVolumeType(GetSelection()) == ModelVolumeType::PARAMETER_MODIFIER ||
               m_objects_model->GetItemType(GetSelection()) == itLayer;
    });
    AppendColumn(new wxDataViewColumn(_L("Fila."), bmp_choice_renderer, colFilament, m_columns_width[colFilament] * em,
                                      wxALIGN_CENTER_HORIZONTAL, 0));

    // BBS
    AppendBitmapColumn(" ", colSupportPaint, wxOSX ? wxDATAVIEW_CELL_EDITABLE : wxDATAVIEW_CELL_INERT,
                       m_columns_width[colSupportPaint] * em, wxALIGN_CENTER_HORIZONTAL, 0);
    AppendBitmapColumn(" ", colColorPaint, wxOSX ? wxDATAVIEW_CELL_EDITABLE : wxDATAVIEW_CELL_INERT, m_columns_width[colColorPaint] * em,
                       wxALIGN_CENTER_HORIZONTAL, 0);
    AppendBitmapColumn(" ", colSinking, wxOSX ? wxDATAVIEW_CELL_EDITABLE : wxDATAVIEW_CELL_INERT, m_columns_width[colSinking] * em,
                       wxALIGN_CENTER_HORIZONTAL, 0);

    // column ItemEditing of the view control:
    AppendBitmapColumn(" ", colEditing, wxOSX ? wxDATAVIEW_CELL_EDITABLE : wxDATAVIEW_CELL_INERT, m_columns_width[colEditing] * em,
                       wxALIGN_CENTER_HORIZONTAL, 0);

    // for (int cn = colName; cn < colCount; cn++) {
    //     GetColumn(cn)->SetResizeable(cn == colName);
    // }

    // For some reason under OSX on 4K(5K) monitors in wxDataViewColumn constructor doesn't set width of column.
    // Therefore, force set column width.
    if (wxOSX) {
        for (int cn = colName; cn < colCount; cn++)
            GetColumn(cn)->SetWidth(m_columns_width[cn] * em);
    }
}

void ObjectList::get_selected_item_indexes(int& obj_idx, int& vol_idx, const wxDataViewItem& input_item /* = wxDataViewItem(nullptr)*/)
{
    const wxDataViewItem item = input_item == wxDataViewItem(nullptr) ? GetSelection() : input_item;

    if (!item) {
        obj_idx = vol_idx = -1;
        return;
    }

    const ItemType type = m_objects_model->GetItemType(item);

    obj_idx = type & itObject ? m_objects_model->GetIdByItem(item) :
              type & itVolume ? m_objects_model->GetIdByItem(m_objects_model->GetObject(item)) :
                                -1;

    vol_idx = type & itVolume ? m_objects_model->GetVolumeIdByItem(item) : -1;
}

void ObjectList::get_selection_indexes(std::vector<int>& obj_idxs, std::vector<int>& vol_idxs)
{
    wxDataViewItemArray sels;
    GetSelections(sels);
    if (sels.IsEmpty())
        return;

    if (m_objects_model->GetItemType(sels[0]) & itVolume ||
        (sels.Count() == 1 && m_objects_model->GetItemType(m_objects_model->GetParent(sels[0])) & itVolume)) {
        for (wxDataViewItem item : sels) {
            obj_idxs.emplace_back(m_objects_model->GetIdByItem(m_objects_model->GetObject(item)));

            if (sels.Count() == 1 && m_objects_model->GetItemType(m_objects_model->GetParent(item)) & itVolume)
                item = m_objects_model->GetParent(item);

            assert(m_objects_model->GetItemType(item) & itVolume);
            vol_idxs.emplace_back(m_objects_model->GetVolumeIdByItem(item));
        }
    } else {
        for (wxDataViewItem item : sels) {
            const ItemType type = m_objects_model->GetItemType(item);
            obj_idxs.emplace_back(type & itObject ? m_objects_model->GetIdByItem(item) :
                                                    m_objects_model->GetIdByItem(m_objects_model->GetObject(item)));
        }
    }

    std::sort(obj_idxs.begin(), obj_idxs.end(), std::less<int>());
    obj_idxs.erase(std::unique(obj_idxs.begin(), obj_idxs.end()), obj_idxs.end());
}

static bool get_mesh_stats_for_object_list(const ModelObject* object, const int vol_idx, TriangleMeshStats& stats)
{
    if (object == nullptr)
        return false;

    if (vol_idx >= 0) {
        const size_t volume_idx = static_cast<size_t>(vol_idx);
        if (volume_idx >= object->volumes.size())
            return false;

        const ModelVolume* volume = object->volumes[volume_idx];
        if (volume == nullptr)
            return false;

        std::shared_ptr<const TriangleMesh> mesh = volume->mesh_ptr();
        if (!mesh)
            return false;

        stats = mesh->stats();
        return true;
    }

    stats.volume = 0.f;
    for (const ModelVolume* volume : object->volumes) {
        if (volume == nullptr)
            continue;

        std::shared_ptr<const TriangleMesh> mesh = volume->mesh_ptr();
        if (!mesh)
            continue;

        const TriangleMeshStats& volume_stats = mesh->stats();
        stats.open_edges += volume_stats.open_edges;
        stats.repaired_errors.merge(volume_stats.repaired_errors);

        if (volume->is_model_part()) {
            Transform3d trans = object->instances.empty() ? volume->get_matrix() : (volume->get_matrix() * object->instances[0]->get_matrix());
            stats.volume += volume_stats.volume * std::fabs(trans.matrix().block(0, 0, 3, 3).determinant());
            stats.number_of_parts += volume_stats.number_of_parts;
        }
    }

    return true;
}

int ObjectList::get_repaired_errors_count(const int obj_idx, const int vol_idx /*= -1*/) const
{
    if (m_objects == nullptr || obj_idx < 0 || static_cast<size_t>(obj_idx) >= m_objects->size())
        return 0;

    const ModelObject* object = (*m_objects)[obj_idx];
    if (object == nullptr)
        return 0;

    TriangleMeshStats stats;
    if (!get_mesh_stats_for_object_list(object, vol_idx, stats))
        return 0;

    const RepairedMeshErrors& repaired_errors = stats.repaired_errors;
    return repaired_errors.degenerate_facets + repaired_errors.edges_fixed + repaired_errors.facets_removed +
           repaired_errors.facets_reversed + repaired_errors.backwards_edges;
}

static std::string get_warning_icon_name(const TriangleMeshStats& stats)
{
    return stats.manifold() ? (stats.repaired() ? "obj_warning" : "") : "obj_warning";
}

MeshErrorsInfo ObjectList::get_mesh_errors_info(const int obj_idx,
                                                const int vol_idx /*= -1*/,
                                                wxString* sidebar_info /*= nullptr*/,
                                                int*      non_manifold_edges) const
{
    if (obj_idx < 0)
        return {{}, {}}; // hide tooltip
    if (m_objects == nullptr || static_cast<size_t>(obj_idx) >= m_objects->size())
        return {{}, {}}; // hide tooltip

    TriangleMeshStats stats;
    if (!get_mesh_stats_for_object_list((*m_objects)[obj_idx], vol_idx, stats))
        return {{}, {}}; // hide tooltip

    if (!stats.repaired() && stats.manifold()) {
        // if (sidebar_info)
        //     *sidebar_info = _L("No errors");
        return {{}, {}}; // hide tooltip
    }

    wxString tooltip, auto_repaired_info, remaining_info;

    // Create tooltip string, if there are errors
    if (stats.repaired()) {
        const int errors   = get_repaired_errors_count(obj_idx, vol_idx);
        auto_repaired_info = format_wxstr(_L_PLURAL("%1$d error repaired", "%1$d errors repaired", errors), errors);
        tooltip += auto_repaired_info + "\n";
    }
    if (!stats.manifold()) {
        remaining_info = format_wxstr(_L_PLURAL("%1$d non-manifold edge", "%1$d non-manifold edges", stats.open_edges),
                                      stats.open_edges);

        tooltip += _L("Remaining errors") + ":\n";
        tooltip += "\t" + remaining_info + "\n";
    }

    if (sidebar_info) {
        *sidebar_info = stats.manifold() ? auto_repaired_info : (remaining_info + (stats.repaired() ? ("\n" + auto_repaired_info) : ""));
    }

    if (non_manifold_edges)
        *non_manifold_edges = stats.open_edges;

    if (has_mesh_repair_backend() && !sidebar_info)
        tooltip += "\n" + _L("Left click the icon to fix model object");

    return {tooltip, get_warning_icon_name(stats)};
}

MeshErrorsInfo ObjectList::get_mesh_errors_info(wxString* sidebar_info /*= nullptr*/, int* non_manifold_edges)
{
    wxDataViewItem item = GetSelection();
    if (!item)
        return {"", ""};

    int obj_idx, vol_idx;
    get_selected_item_indexes(obj_idx, vol_idx);

    if (obj_idx < 0) { // child of ObjectItem is selected
        if (sidebar_info)
            obj_idx = m_objects_model->GetObjectIdByItem(item);
        else
            return {"", ""};
    }

    if (obj_idx < 0) {
        return {"", ""};
    }
    // assert(obj_idx >= 0);

    return get_mesh_errors_info(obj_idx, vol_idx, sidebar_info, non_manifold_edges);
}

void ObjectList::set_tooltip_for_item(const wxPoint& pt)
{
    wxDataViewItem    item;
    wxDataViewColumn* col;
    HitTest(pt, item, col);

    /* GetMainWindow() return window, associated with wxDataViewCtrl.
     * And for this window we should to set tooltips.
     * Just this->SetToolTip(tooltip) => has no effect.
     */

    if (!item || GetSelectedItemsCount() > 1) {
        GetMainWindow()->SetToolTip(""); // hide tooltip
        return;
    }

    wxString                 tooltip = "";
    ObjectDataViewModelNode* node    = (ObjectDataViewModelNode*) item.GetID();

    if (col->GetModelColumn() == (unsigned int) colEditing) {
        if (node->IsActionEnabled())
#ifdef __WXOSX__
            tooltip = _(L("Right button click the icon to drop the object settings"));
#else
            tooltip = _(L("Click the icon to reset all settings of the object"));
#endif //__WXMSW__
    } else if (col->GetModelColumn() == (unsigned int) colPrint)
#ifdef __WXOSX__
        tooltip = _(L("Right button click the icon to drop the object printable property"));
#else
        tooltip = _(L("Click the icon to toggle printable property of the object"));
#endif //__WXMSW__
    // BBS
    else if (col->GetModelColumn() == (unsigned int) colSupportPaint) {
        if (node->HasSupportPainting())
            tooltip = _(L("Click the icon to edit support painting of the object"));

    } else if (col->GetModelColumn() == (unsigned int) colColorPaint) {
        if (node->HasColorPainting())
            tooltip = _(L("Click the icon to edit color painting of the object"));
    } else if (col->GetModelColumn() == (unsigned int) colSinking) {
        if (node->HasSinking())
            tooltip = _(L("Click the icon to shift this object to the bed"));
    } else if (col->GetModelColumn() == (unsigned int) colName && (pt.x >= 2 * wxGetApp().em_unit() && pt.x <= 4 * wxGetApp().em_unit())) {
        if (const ItemType type = m_objects_model->GetItemType(item); type & (itObject | itVolume)) {
            int obj_idx = m_objects_model->GetObjectIdByItem(item);
            int vol_idx = type & itVolume ? m_objects_model->GetVolumeIdByItem(item) : -1;
            tooltip     = get_mesh_errors_info(obj_idx, vol_idx).tooltip;
        }
    }

    GetMainWindow()->SetToolTip(tooltip);
}

int ObjectList::get_selected_obj_idx() const
{
    if (GetSelectedItemsCount() == 1)
        return m_objects_model->GetIdByItem(m_objects_model->GetObject(GetSelection()));

    return -1;
}

ModelConfig& ObjectList::get_item_config(const wxDataViewItem& item) const
{
    static ModelConfig s_empty_config;

    assert(item);
    const ItemType type = m_objects_model->GetItemType(item);

    if (type & itPlate)
        return s_empty_config;

    const int obj_idx = m_objects_model->GetObjectIdByItem(item);
    const int vol_idx = type & itVolume ? m_objects_model->GetVolumeIdByItem(item) : -1;

    assert(obj_idx >= 0 || ((type & itVolume) && vol_idx >= 0));
    return type & itVolume ? (*m_objects)[obj_idx]->volumes[vol_idx]->config :
           type & itLayer  ? (*m_objects)[obj_idx]->layer_config_ranges[m_objects_model->GetLayerRangeByItem(item)] :
                             (*m_objects)[obj_idx]->config;
}

void ObjectList::update_filament_values_for_items(const size_t filaments_count)
{
    // Generic object, volume, layer and support assignments use the structured
    // N+M namespace only. Texture Mapping IDs are valid solely for wall roles
    // and must never be exposed through the generic extruder column.
    const size_t structured_filaments =
        structured_filaments_count(filaments_count);
    const PresetBundle *bundle = wxGetApp().preset_bundle;
    const bool preserve_unknown_texture_assignments =
        bundle != nullptr && bundle->texture_mapping.read_only_protected();
    for (size_t i = 0; i < m_objects->size(); ++i) {
        wxDataViewItem item = m_objects_model->GetItemById(i);
        if (!item)
            continue;

        auto     object = (*m_objects)[i];
        wxString extruder;
        if (!object->config.has("extruder") ||
            (!preserve_unknown_texture_assignments &&
             size_t(object->config.extruder()) > structured_filaments)) {
            extruder = "1";
            if (!preserve_unknown_texture_assignments)
                object->config.set_key_value("extruder", new ConfigOptionInt(1));
        } else {
            extruder = wxString::Format("%d", object->config.extruder());
        }
        m_objects_model->SetExtruder(extruder, item);

        static const char* keys[] = {"support_filament", "support_interface_filament"};
        for (auto key : keys)
            if (!preserve_unknown_texture_assignments &&
                object->config.has(key) &&
                object->config.opt_int(key) > structured_filaments)
                object->config.erase(key);

        if (object->volumes.size() > 1) {
            for (size_t id = 0; id < object->volumes.size(); id++) {
                item = m_objects_model->GetItemByVolumeId(i, id);
                if (!item)
                    continue;
                if (!object->volumes[id]->config.has("extruder") ||
                    (!preserve_unknown_texture_assignments &&
                     size_t(object->volumes[id]->config.extruder()) >
                         structured_filaments)) {
                    const int object_extruder = object->config.has("extruder") ? object->config.extruder() : 1;
                    extruder = wxString::Format("%d", object_extruder);
                } else {
                    extruder = wxString::Format("%d", object->volumes[id]->config.extruder());
                }

                m_objects_model->SetExtruder(extruder, item);

                for (auto key : keys)
                    if (!preserve_unknown_texture_assignments &&
                        object->volumes[id]->config.has(key) &&
                        object->volumes[id]->config.opt_int(key) >
                            structured_filaments)
                        object->volumes[id]->config.erase(key);
            }
        }

        // Refresh the displayed filament for height-range (layer) modifier items.
        // The underlying layer_config_ranges "extruder" values are already
        // remapped in the model config (e.g. by remap_model_filament_assignments
        // after a mixed-filament merge). This loop only syncs the tree node
        // display to those config values; without it the height modifier keeps
        // showing a stale filament color even though slicing is correct.
        wxDataViewItem obj_item = m_objects_model->GetItemById(i);
        ObjectDataViewModelNode* object_node = static_cast<ObjectDataViewModelNode*>(obj_item.GetID());
        if (object_node && object_node->GetChildCount() > 0) {
            for (size_t c = 0; c < object_node->GetChildCount(); c++) {
                ObjectDataViewModelNode* layer_root_node = object_node->GetNthChild(c);
                if (layer_root_node->GetType() != ItemType::itLayerRoot)
                    continue;
                for (size_t j = 0; j < layer_root_node->GetChildCount(); j++) {
                    ObjectDataViewModelNode* layer_node = layer_root_node->GetNthChild(j);
                    auto layer_item = wxDataViewItem((void*) layer_node);
                    if (!layer_item)
                        continue;
                    auto l_iter = object->layer_config_ranges.find(layer_node->GetLayerRange());
                    if (l_iter == object->layer_config_ranges.end())
                        continue;
                    auto& layer_range_cfg = l_iter->second;
                    if (!layer_range_cfg.has("extruder"))
                        continue;
                    int layer_extruder = layer_range_cfg.option("extruder")->getInt();
                    // Bound check against the current total filament count; an
                    // out-of-range id falls back to the object default.
                    if (!preserve_unknown_texture_assignments &&
                        (layer_extruder < 0 ||
                         size_t(layer_extruder) > structured_filaments)) {
                        layer_extruder = 0;
                        layer_range_cfg.set("extruder", 0);
                    }
                    wxString layer_extruder_str = layer_extruder <= 1 ? _(L("default"))
                                                                      : wxString::Format("%d", layer_extruder);
                    m_objects_model->SetExtruder(layer_extruder_str, layer_item);
                }
            }
        }
    }

    // BBS
    wxGetApp().plater()->update();
}

void ObjectList::update_filament_values_for_items_when_delete_filament(const size_t filament_id, const int replace_id)
{
    int replace_filament_id = replace_id == -1 ? 1 : (replace_id + 1);
    for (size_t i = 0; i < m_objects->size(); ++i) {
        wxDataViewItem item = m_objects_model->GetItemById(i);
        if (!item)
            continue;

        auto     object = (*m_objects)[i];
        wxString extruder;
        if (!object->config.has("extruder")) {
            extruder = std::to_string(1);
            object->config.set_key_value("extruder", new ConfigOptionInt(1));
        } else if (size_t(object->config.extruder()) == filament_id + 1) {
            extruder = std::to_string(replace_filament_id);
            object->config.set_key_value("extruder", new ConfigOptionInt(replace_filament_id));
        } else {
            int new_extruder = object->config.extruder() > filament_id ? object->config.extruder() - 1 : object->config.extruder();
            extruder         = wxString::Format("%d", new_extruder);
            object->config.set_key_value("extruder", new ConfigOptionInt(new_extruder));
        }
        m_objects_model->SetExtruder(extruder, item);

        static const char* keys[] = {"support_filament", "support_interface_filament"};
        for (auto key : keys) {
            if (object->config.has(key)) {
                if (object->config.opt_int(key) == filament_id + 1)
                    object->config.erase(key);
                else {
                    int new_value = object->config.opt_int(key) > filament_id ? object->config.opt_int(key) - 1 :
                                                                                object->config.opt_int(key);
                    object->config.set_key_value(key, new ConfigOptionInt(new_value));
                }
            }
        }

        // if (object->volumes.size() > 1) {
        for (size_t id = 0; id < object->volumes.size(); id++) {
            item = m_objects_model->GetItemByVolumeId(i, id);
            if (!item)
                continue;

            for (auto key : keys) {
                if (object->volumes[id]->config.has(key)) {
                    if (object->volumes[id]->config.opt_int(key) == filament_id + 1)
                        object->volumes[id]->config.erase(key);
                    else {
                        int new_value = object->volumes[id]->config.opt_int(key) > filament_id ?
                                            object->volumes[id]->config.opt_int(key) - 1 :
                                            object->volumes[id]->config.opt_int(key);
                        object->config.set_key_value(key, new ConfigOptionInt(new_value));
                    }
                }
            }

            if (!object->volumes[id]->config.has("extruder")) {
                continue;
            } else if (size_t(object->volumes[id]->config.extruder()) == filament_id + 1) {
                object->volumes[id]->config.set_key_value("extruder", new ConfigOptionInt(replace_filament_id));
            } else {
                int new_extruder = object->volumes[id]->config.extruder() > filament_id ? object->volumes[id]->config.extruder() - 1 :
                                                                                          object->volumes[id]->config.extruder();
                extruder         = wxString::Format("%d", new_extruder);
                object->volumes[id]->config.set_key_value("extruder", new ConfigOptionInt(new_extruder));
            }

            m_objects_model->SetExtruder(extruder, item);
        }
        //}

        item                                 = m_objects_model->GetItemById(i);
        ObjectDataViewModelNode* object_node = static_cast<ObjectDataViewModelNode*>(item.GetID());
        if (object_node->GetChildCount() == 0)
            continue;

        // update height_range
        for (size_t i = 0; i < object_node->GetChildCount(); i++) {
            ObjectDataViewModelNode* layer_root_node = object_node->GetNthChild(i);
            if (layer_root_node->GetType() != ItemType::itLayerRoot)
                continue;
            for (size_t j = 0; j < layer_root_node->GetChildCount(); j++) {
                ObjectDataViewModelNode* layer_node = layer_root_node->GetNthChild(j);
                auto                     layer_item = wxDataViewItem((void*) layer_root_node->GetNthChild(j));
                if (!layer_item)
                    continue;
                auto l_iter = object->layer_config_ranges.find(layer_node->GetLayerRange());
                if (l_iter != object->layer_config_ranges.end()) {
                    auto& layer_range_item = *(l_iter);
                    if (layer_range_item.second.has("extruder") && layer_range_item.second.option("extruder")->getInt() == filament_id + 1) {
                        int new_extruder = replace_id == -1 ? 0 : (replace_id + 1);
                        extruder         = new_extruder <= 1 ? _(L("default")) : wxString::Format("%d", new_extruder);
                        layer_range_item.second.set("extruder", new_extruder);
                    } else {
                        int layer_filament_id = layer_range_item.second.option("extruder")->getInt();
                        int new_extruder      = layer_filament_id > filament_id ? layer_filament_id - 1 : layer_filament_id;
                        extruder = new_extruder <= 1 ? _(L("default")) : wxString::Format("%d", new_extruder);
                        layer_range_item.second.set("extruder", new_extruder);
                    }
                    m_objects_model->SetExtruder(extruder, layer_item);
                }
            }
        }
    }
    // BBS
    wxGetApp().plater()->update();
}

void ObjectList::update_plate_values_for_items()
{
#ifdef __WXOSX__
    AssociateModel(nullptr);
#endif
    PartPlateList& list = wxGetApp().plater()->get_partplate_list();
    for (size_t i = 0; i < m_objects->size(); ++i) {
        wxDataViewItem item = m_objects_model->GetItemById(i);
        if (!item)
            continue;

        int                      plate_idx       = list.find_instance_belongs(i, 0);
        wxDataViewItem           old_parent      = m_objects_model->GetParent(item);
        ObjectDataViewModelNode* old_parent_node = (ObjectDataViewModelNode*) old_parent.GetID();
        int                      old_plate_idx   = old_parent_node->GetPlateIdx();
        if (plate_idx == old_plate_idx)
            continue;

        // hotfix for wxDataViewCtrl selection not updated after wxDataViewModel::ItemDeleted()
        Unselect(item);

        bool is_old_parent_expanded = IsExpanded(old_parent);
        bool is_expanded            = IsExpanded(item);
        m_objects_model->OnPlateChange(plate_idx, item);
        if (is_old_parent_expanded)
            Expand(old_parent);
        ExpandAncestors(item);
        Expand(item);
        Select(item);
    }
#ifdef __WXOSX__
    AssociateModel(m_objects_model);
#endif
}

// BBS
void ObjectList::update_name_for_items()
{
    m_objects_model->UpdateItemNames();

    wxGetApp().plater()->update();
}

void ObjectList::object_config_options_changed(const ObjectVolumeID& ov_id)
{
    if (ov_id.object == nullptr)
        return;

    ModelObjectPtrs& objects = wxGetApp().model().objects;
    ModelObject*     mo      = ov_id.object;
    ModelVolume*     mv      = ov_id.volume;

    wxDataViewItem obj_item = m_objects_model->GetObjectItem(mo);
    if (mv != nullptr) {
        size_t vol_idx;
        for (vol_idx = 0; vol_idx < mo->volumes.size(); vol_idx++) {
            if (mo->volumes[vol_idx] == mv)
                break;
        }
        assert(vol_idx < mo->volumes.size());

        SettingsFactory::Bundle cat_options = SettingsFactory::get_bundle(&mv->config.get(), false);
        wxDataViewItem          vol_item    = m_objects_model->GetVolumeItem(obj_item, vol_idx);
        if (cat_options.size() > 0) {
            add_settings_item(vol_item, &mv->config.get());
        } else {
            m_objects_model->DeleteSettings(vol_item);
        }
    } else {
        SettingsFactory::Bundle cat_options = SettingsFactory::get_bundle(&mo->config.get(), true);
        if (cat_options.size() > 0) {
            add_settings_item(obj_item, &mo->config.get());
        } else {
            m_objects_model->DeleteSettings(obj_item);
        }
    }
}

void ObjectList::printable_state_changed(const std::vector<ObjectVolumeID>& ov_ids)
{
    std::vector<size_t> obj_idxs;
    for (const ObjectVolumeID ov_id : ov_ids) {
        if (ov_id.object == nullptr)
            continue;

        ModelInstance* mi       = ov_id.object->instances[0];
        wxDataViewItem obj_item = m_objects_model->GetObjectItem(ov_id.object);
        m_objects_model->SetObjectPrintableState(mi->printable ? piPrintable : piUnprintable, obj_item);

        int obj_idx = m_objects_model->GetObjectIdByItem(obj_item);
        obj_idxs.emplace_back(static_cast<size_t>(obj_idx));
    }

    sort(obj_idxs.begin(), obj_idxs.end());
    obj_idxs.erase(unique(obj_idxs.begin(), obj_idxs.end()), obj_idxs.end());

    // update printable state on canvas
    wxGetApp().plater()->get_view3D_canvas3D()->update_instance_printable_state_for_objects(obj_idxs);

    // update scene
    wxGetApp().plater()->update();
}

void ObjectList::assembly_plate_object_name() { m_objects_model->assembly_name(); }

void ObjectList::selected_object(ObjectDataViewModelNode* item)
{
    if (!item) {
        return;
    }
    this->SetFocus();
    select_item(wxDataViewItem(item));
    ensure_current_item_visible();
    selection_changed();
}

void ObjectList::update_objects_list_filament_column(size_t filaments_count)
{
    assert(filaments_count >= 1);

    if (printer_technology() == ptSLA)
        filaments_count = 1;

    m_prevent_update_filament_in_config = true;

    // BBS: update extruder values even when filaments_count is 1, because it may be reduced from value greater than 1
    if (m_objects)
        update_filament_values_for_items(filaments_count);

    update_filament_colors();

    // set show/hide for this column
    const size_t visible_filaments = printer_technology() == ptSLA ?
        size_t(1) : structured_filaments_count(filaments_count);
    set_filament_column_hidden(visible_filaments == 1);
    // a workaround for a wrong last column width updating under OSX
    GetColumn(colEditing)->SetWidth(25);

    m_prevent_update_filament_in_config = false;
}
void ObjectList::update_objects_list_filament_column_when_delete_filament(size_t filament_id,
                                                                          size_t filaments_count,
                                                                          int    replace_filament_id)
{
    m_prevent_update_filament_in_config = true;

    // BBS: update extruder values even when filaments_count is 1, because it may be reduced from value greater than 1
    if (m_objects)
        update_filament_values_for_items_when_delete_filament(filament_id, replace_filament_id);

    update_filament_colors();

    // set show/hide for this column
    const size_t visible_filaments = printer_technology() == ptSLA ?
        size_t(1) : structured_filaments_count(filaments_count);
    set_filament_column_hidden(visible_filaments == 1);
    // a workaround for a wrong last column width updating under OSX
    GetColumn(colEditing)->SetWidth(25);

    m_prevent_update_filament_in_config = false;
}

void ObjectList::update_filament_colors()
{
    m_objects_model->UpdateColumValues(colFilament);
    // BBS: fix color not refresh
    Refresh();
}

void ObjectList::update_name_column_width() const
{
    wxSize client_size = this->GetClientSize();
    bool   p_vbar      = this->GetParent()->HasScrollbar(wxVERTICAL);
    bool   p_hbar      = this->GetParent()->HasScrollbar(wxHORIZONTAL);

    auto em = em_unit(const_cast<ObjectList*>(this));
    // BBS: walkaround for wxDataViewCtrl::HasScrollbar() does not return correct status
    int others_width = 0;
    for (int cn = colName; cn < colCount; cn++) {
        if (cn != colName) {
            if (!GetColumn(cn)->IsHidden())
                others_width += m_columns_width[cn];
        }
    }

    GetColumn(colName)->SetWidth(client_size.x - (others_width) *em);
}

void ObjectList::set_filament_column_hidden(const bool hide) const
{
    GetColumn(colFilament)->SetHidden(hide);
    update_name_column_width();
}

// BBS
void ObjectList::set_color_paint_hidden(const bool hide) const
{
    GetColumn(colColorPaint)->SetHidden(hide);
    update_name_column_width();
}

void ObjectList::set_support_paint_hidden(const bool hide) const
{
    GetColumn(colSupportPaint)->SetHidden(hide);
    update_name_column_width();
}

void GUI::ObjectList::set_sinking_hidden(const bool hide) const
{
    GetColumn(colSinking)->SetHidden(hide);
    update_name_column_width();
}

void ObjectList::update_filament_in_config(const wxDataViewItem& item)
{
    if (m_prevent_update_filament_in_config)
        return;

    const ItemType item_type = m_objects_model->GetItemType(item);
    if (item_type & itObject) {
        const int obj_idx = m_objects_model->GetIdByItem(item);
        m_config          = &(*m_objects)[obj_idx]->config;
    } else {
        const int obj_idx = m_objects_model->GetIdByItem(m_objects_model->GetObject(item));
        if (item_type & itVolume) {
            const int volume_id = m_objects_model->GetVolumeIdByItem(item);
            if (obj_idx < 0 || volume_id < 0)
                return;
            m_config = &(*m_objects)[obj_idx]->volumes[volume_id]->config;
        } else if (item_type & itLayer)
            m_config = &get_item_config(item);
    }

    if (!m_config)
        return;

    const int extruder = m_objects_model->GetExtruderNumber(item);
    if (!structured_filament_id_is_assignable(extruder)) {
        const int previous = m_config->has("extruder") ? m_config->extruder() :
            ((item_type & (itVolume | itLayer)) ? 0 : 1);
        m_objects_model->SetExtruder(previous <= 0 ? _(L("default")) : wxString::Format("%d", previous), item);
        return;
    }

    take_snapshot("Change Filament");
    m_config->set_key_value("extruder", new ConfigOptionInt(extruder));

    // BBS
    if (item_type & itObject) {
        const int obj_idx = m_objects_model->GetIdByItem(item);
        for (ModelVolume* mv : (*m_objects)[obj_idx]->volumes) {
            if (mv->type() == ModelVolumeType::MODEL_PART && mv->config.has("extruder"))
                mv->config.erase("extruder");
        }
    }

    // update scene
    wxGetApp().plater()->update();
}

void ObjectList::update_name_in_model(const wxDataViewItem& item) const
{
    if (m_objects_model->GetItemType(item) & itPlate) {
        std::string    name      = m_objects_model->GetName(item).ToUTF8().data();
        int            plate_idx = -1;
        const ItemType type0     = m_objects_model->GetItemType(item, plate_idx);
        if (plate_idx >= 0) {
            auto plate = wxGetApp().plater()->get_partplate_list().get_plate(plate_idx);
            if (plate->get_plate_name() != name) {
                plate->set_plate_name(name);
            }
            m_objects_model->SetCurSelectedPlateFullName(plate_idx, name);
        }
        return;
    }

    const int obj_idx = m_objects_model->GetObjectIdByItem(item);
    if (obj_idx < 0)
        return;
    const int volume_id = m_objects_model->GetVolumeIdByItem(item);

    take_snapshot(volume_id < 0 ? "Rename Object" : "Rename Part");

    ModelObject* obj = object(obj_idx);
    if (m_objects_model->GetItemType(item) & itObject) {
        std::string name = m_objects_model->GetName(item).ToUTF8().data();
        if (obj->name != name) {
            obj->name = name;
            // if object has just one volume, rename this volume too
            if (obj->volumes.size() == 1)
                obj->volumes[0]->name = obj->name;
            Slic3r::save_object_mesh(*obj);
            wxGetApp().sidebar().refresh_texture_mapping_object_list();
        }
        return;
    }

    if (volume_id < 0)
        return;
    obj->volumes[volume_id]->name = m_objects_model->GetName(item).ToUTF8().data();
}

void ObjectList::update_name_in_list(int obj_idx, int vol_idx) const
{
    if (obj_idx < 0)
        return;
    wxDataViewItem item = GetSelection();
    if (!item || !(m_objects_model->GetItemType(item) & (itVolume | itObject)))
        return;

    wxString new_name = from_u8(object(obj_idx)->volumes[vol_idx]->name);
    if (new_name.IsEmpty() || m_objects_model->GetName(item) == new_name)
        return;

    m_objects_model->SetName(new_name, item);
}

void ObjectList::sync_name_from_model(int obj_idx, int vol_idx)
{
    if (m_objects_model == nullptr || m_objects == nullptr || obj_idx < 0 || obj_idx >= static_cast<int>(m_objects->size()))
        return;
    ModelObject* object = (*m_objects)[obj_idx];
    if (object == nullptr)
        return;

    wxDataViewItem item;
    wxString new_name;
    if (vol_idx < 0) {
        item = m_objects_model->GetItemById(obj_idx);
        new_name = from_u8(object->name);
    } else {
        if (vol_idx >= static_cast<int>(object->volumes.size()) || object->volumes[vol_idx] == nullptr)
            return;
        item = m_objects_model->GetItemByVolumeId(obj_idx, vol_idx);
        if (!item)
            item = m_objects_model->GetItemById(obj_idx);
        new_name = from_u8(object->volumes[vol_idx]->name);
    }
    if (item && !new_name.IsEmpty() && m_objects_model->GetName(item) != new_name)
        m_objects_model->SetName(new_name, item);
}

void ObjectList::sync_filament_from_model()
{
    if (m_objects_model == nullptr || m_objects == nullptr)
        return;

    auto extruder_str = [](const ModelConfig& cfg, int fallback) {
        if (!cfg.has("extruder"))
            return wxString::Format("%d", fallback);
        const int extruder = cfg.extruder();
        return wxString::Format("%d", extruder <= 0 ? fallback : extruder);
    };

    for (size_t object_idx = 0; object_idx < m_objects->size(); ++object_idx) {
        ModelObject* object = (*m_objects)[object_idx];
        if (object == nullptr)
            continue;

        wxDataViewItem object_item = m_objects_model->GetItemById(static_cast<int>(object_idx));
        if (!object_item)
            continue;
        const wxString object_extruder = extruder_str(object->config, 1);
        m_objects_model->SetExtruder(object_extruder, object_item);

        if (object->volumes.size() <= 1)
            continue;
        const int fallback = wxAtoi(object_extruder);
        for (size_t volume_idx = 0; volume_idx < object->volumes.size(); ++volume_idx) {
            ModelVolume* volume = object->volumes[volume_idx];
            if (volume == nullptr)
                continue;
            const int ui_volume_idx = m_objects_model->get_real_volume_index_in_ui(static_cast<int>(volume_idx));
            wxDataViewItem volume_item = m_objects_model->GetItemByVolumeId(
                static_cast<int>(object_idx), ui_volume_idx);
            if (volume_item)
                m_objects_model->SetExtruder(extruder_str(volume->config, fallback), volume_item);
        }
    }
    Refresh();
}

void ObjectList::selection_changed()
{
    if (m_prevent_list_events)
        return;

    fix_multiselection_conflicts();

    fix_cut_selection();

    // update object selection on Plater
    if (!m_prevent_canvas_selection_update)
        update_selections_on_canvas();

    // to update the toolbar and info sizer
    if (!GetSelection() || m_objects_model->GetItemType(GetSelection()) == itObject) {
        auto event = SimpleEvent(EVT_OBJ_LIST_OBJECT_SELECT);
        event.SetEventObject(this);
        wxPostEvent(this, event);
    }

    if (const wxDataViewItem item = GetSelection()) {
        const ItemType type = m_objects_model->GetItemType(item);
        // to correct visual hints for layers editing on the Scene
        if (type & (itLayer | itLayerRoot)) {
            wxGetApp().obj_layers()->reset_selection();

            if (type & itLayerRoot)
                wxGetApp().plater()->canvas3D()->handle_sidebar_focus_event("", false);
            else {
                wxGetApp().obj_layers()->set_selectable_range(m_objects_model->GetLayerRangeByItem(item));
                wxGetApp().obj_layers()->update_scene_from_editor_selection();
            }
        }
    }

    part_selection_changed();
}

void ObjectList::copy_layers_to_clipboard()
{
    wxDataViewItemArray sel_layers;
    GetSelections(sel_layers);

    const int obj_idx = m_objects_model->GetObjectIdByItem(sel_layers.front());
    if (obj_idx < 0 || (int) m_objects->size() <= obj_idx)
        return;

    const t_layer_config_ranges& ranges       = object(obj_idx)->layer_config_ranges;
    t_layer_config_ranges&       cache_ranges = m_clipboard.get_ranges_cache();

    if (sel_layers.Count() == 1 && m_objects_model->GetItemType(sel_layers.front()) & itLayerRoot) {
        cache_ranges.clear();
        cache_ranges = ranges;
        return;
    }

    for (const auto& layer_item : sel_layers)
        if (m_objects_model->GetItemType(layer_item) & itLayer) {
            auto range = m_objects_model->GetLayerRangeByItem(layer_item);
            auto it    = ranges.find(range);
            if (it != ranges.end())
                cache_ranges[it->first] = it->second;
        }
}

void ObjectList::paste_layers_into_list()
{
    const int              obj_idx      = m_objects_model->GetObjectIdByItem(GetSelection());
    t_layer_config_ranges& cache_ranges = m_clipboard.get_ranges_cache();

    if (obj_idx < 0 || (int) m_objects->size() <= obj_idx || cache_ranges.empty() || printer_technology() == ptSLA)
        return;

    const wxDataViewItem object_item = m_objects_model->GetItemById(obj_idx);
    wxDataViewItem       layers_item = m_objects_model->GetLayerRootItem(object_item);
    if (layers_item)
        m_objects_model->Delete(layers_item);

    t_layer_config_ranges& ranges = object(obj_idx)->layer_config_ranges;

    // and create Layer item(s) according to the layer_config_ranges
    for (const auto& range : cache_ranges)
        ranges.emplace(range);

    layers_item = add_layer_root_item(object_item);

    changed_object(obj_idx);

    select_item(layers_item);
#ifndef __WXOSX__
    selection_changed();
#endif // no __WXOSX__
}

void ObjectList::copy_settings_to_clipboard()
{
    wxDataViewItem item = GetSelection();
    assert(item.IsOk());
    if (m_objects_model->GetItemType(item) & itSettings)
        item = m_objects_model->GetParent(item);

    m_clipboard.get_config_cache() = get_item_config(item).get();
}

void ObjectList::paste_settings_into_list()
{
    wxDataViewItem item = GetSelection();
    assert(item.IsOk());
    if (m_objects_model->GetItemType(item) & itSettings)
        item = m_objects_model->GetParent(item);

    ItemType item_type = m_objects_model->GetItemType(item);
    if (!(item_type & (itObject | itVolume | itLayer)))
        return;

    DynamicPrintConfig& config_cache = m_clipboard.get_config_cache();
    assert(!config_cache.empty());

    auto keys         = config_cache.keys();
    auto part_options = SettingsFactory::get_options(true);

    t_config_option_keys copied_keys;
    for (const std::string& opt_key : keys) {
        if (item_type & (itVolume | itLayer) && std::find(part_options.begin(), part_options.end(), opt_key) == part_options.end())
            continue; // we can't to add object specific options for the part's(itVolume | itLayer) config
        copied_keys.push_back(opt_key);
    }
    ModelConfig& target = get_item_config(item);
    DynamicPrintConfig updated = target.get();
    if (!merge_object_setting_options(updated, config_cache, copied_keys))
        return;
    target.assign_config(std::move(updated));
    m_config = &target;

    // Add settings item for object/sub-object and show them
    show_settings(add_settings_item(item, &m_config->get()));
}

void ObjectList::paste_volumes_into_list(int obj_idx, const ModelVolumePtrs& volumes)
{
    if ((obj_idx < 0) || ((int) m_objects->size() <= obj_idx))
        return;

    if (volumes.empty())
        return;

    wxDataViewItemArray items = reorder_volumes_and_get_selection(obj_idx, [volumes](const ModelVolume* volume) {
        return std::find(volumes.begin(), volumes.end(), volume) != volumes.end();
    });
    if (items.size() > 1) {
        m_selection_mode     = smVolume;
        m_last_selected_item = wxDataViewItem(nullptr);
    }

    select_items(items);
    selection_changed();

    // BBS: notify partplate the modify
    notify_instance_updated(obj_idx);
}

void ObjectList::paste_objects_into_list(const std::vector<size_t>& object_idxs)
{
    if (object_idxs.empty())
        return;

    wxDataViewItemArray items;
    for (const size_t object : object_idxs) {
        add_object_to_list(object);
        items.Add(m_objects_model->GetItemById(object));
    }

    wxGetApp().plater()->changed_objects(object_idxs);

    select_items(items); // Do not change the geometric selection status of the current plate
    selection_changed();
}

#ifdef __WXOSX__
/*
void ObjectList::OnChar(wxKeyEvent& event)
{
    if (event.GetKeyCode() == WXK_BACK){
        remove();
    }
    else if (wxGetKeyState(wxKeyCode('A')) && wxGetKeyState(WXK_SHIFT))
        select_item_all_children();

    event.Skip();
}
*/
#endif /* __WXOSX__ */

void ObjectList::OnContextMenu(wxDataViewEvent& evt)
{
    // The mouse position returned by get_mouse_position_in_control() here is the one at the time the mouse button is released (mouse up event)
    wxPoint mouse_pos = this->get_mouse_position_in_control();

    // Do not show the context menu if the user pressed the right mouse button on the 3D scene and released it on the objects list
    GLCanvas3D* canvas           = wxGetApp().plater()->canvas3D();
    bool        evt_context_menu = (canvas != nullptr) ? !canvas->is_mouse_dragging() : true;
    if (!evt_context_menu)
        canvas->mouse_up_cleanup();

    list_manipulation(mouse_pos, evt_context_menu);
}

void ObjectList::list_manipulation(const wxPoint& mouse_pos, bool evt_context_menu /* = false*/)
{
    // Interesting fact: when mouse_pos.x < 0, HitTest(mouse_pos, item, col) returns item = null, but column = last column.
    // So, when mouse was moved to scene immediately after clicking in ObjectList, in the scene will be shown context menu for the Editing column.
    if (mouse_pos.x < 0)
        return;

    wxDataViewItem    item;
    wxDataViewColumn* col = nullptr;
    HitTest(mouse_pos, item, col);

    if (m_extruder_editor)
        m_extruder_editor->Hide();

    /* Note: Under OSX right click doesn't send "selection changed" event.
     * It means that Selection() will be return still previously selected item.
     * Thus under OSX we should force UnselectAll(), when item and col are nullptr,
     * and select new item otherwise.
     */

    // BBS
    // if (!item)
    {
        if (col == nullptr) {
            if (wxOSX && !multiple_selection())
                UnselectAll();
            else if (!evt_context_menu)
                // Case, when last item was deleted and under GTK was called wxEVT_DATAVIEW_SELECTION_CHANGED,
                // which invoked next list_manipulation(false)
                return;
        }

        if (evt_context_menu) {
            show_context_menu(evt_context_menu);
            return;
        }
    }

    if (wxOSX && item && col) {
        wxDataViewItemArray sels;
        GetSelections(sels);
        UnselectAll();
        if (sels.Count() > 1)
            SetSelections(sels);
        else
            Select(item);
    }

    if (col != nullptr) {
        const wxString title   = col->GetTitle();
        ColumnNumber   col_num = (ColumnNumber) col->GetModelColumn();
        if (col_num == colPrint)
            toggle_printable_state();
        else if (col_num == colSupportPaint) {
            ObjectDataViewModelNode* node = (ObjectDataViewModelNode*) item.GetID();
            if (node && node->HasSupportPainting()) {
                GLGizmosManager& gizmos_mgr = wxGetApp().plater()->get_view3D_canvas3D()->get_gizmos_manager();
                if (gizmos_mgr.get_current_type() != GLGizmosManager::EType::FdmSupports)
                    gizmos_mgr.open_gizmo(GLGizmosManager::EType::FdmSupports);
                else
                    gizmos_mgr.reset_all_states();
            }
        } else if (col_num == colColorPaint) {
            if (wxGetApp().plater()->get_current_canvas3D()->get_canvas_type() != GLCanvas3D::CanvasAssembleView) {
                ObjectDataViewModelNode* node = (ObjectDataViewModelNode*) item.GetID();
                if (node && node->HasColorPainting()) {
                    GLGizmosManager& gizmos_mgr = wxGetApp().plater()->get_view3D_canvas3D()->get_gizmos_manager();
                    if (gizmos_mgr.get_current_type() != GLGizmosManager::EType::MmuSegmentation)
                        gizmos_mgr.open_gizmo(GLGizmosManager::EType::MmuSegmentation);
                    else
                        gizmos_mgr.reset_all_states();
                }
            }
        } else if (col_num == colSinking) {
            Plater*     plater = wxGetApp().plater();
            GLCanvas3D* cnv    = plater->canvas3D();
            int         obj_idx, vol_idx;
            get_selected_item_indexes(obj_idx, vol_idx, item);
            if (obj_idx != -1) {
                Plater::TakeSnapshot(plater, "Shift objects to bed");
                (*m_objects)[obj_idx]->ensure_on_bed();
                cnv->reload_scene(true, true);
                update_info_items(obj_idx);
                notify_instance_updated(obj_idx);
            }
        } else if (col_num == colEditing) {
            // show_context_menu(evt_context_menu);
            int obj_idx, vol_idx;

            get_selected_item_indexes(obj_idx, vol_idx, item);
            // wxGetApp().plater()->PopupObjectTable(obj_idx, vol_idx, mouse_pos);
            if (m_objects_model->GetItemType(item) & itPlate)
                dynamic_cast<TabPrintPlate*>(wxGetApp().get_plate_tab())->reset_model_config();
            else if (m_objects_model->GetItemType(item) & itLayer)
                dynamic_cast<TabPrintLayer*>(wxGetApp().get_layer_tab())->reset_model_config();
            else
                dynamic_cast<TabPrintModel*>(wxGetApp().get_model_tab(vol_idx >= 0))->reset_model_config();
        } else if (col_num == colName) {
            if (has_mesh_repair_backend() && m_objects_model->HasWarningIcon(item) && mouse_pos.x > 2 * wxGetApp().em_unit() &&
                mouse_pos.x < 4 * wxGetApp().em_unit())
                fix_through_netfabb();
            else if (evt_context_menu)
                show_context_menu(evt_context_menu); // show context menu for "Name" column too
        }
        // workaround for extruder editing under OSX
        else if (wxOSX && evt_context_menu && col_num == colFilament)
            extruder_editing();
    }

#ifndef __WXMSW__
    GetMainWindow()->SetToolTip(""); // hide tooltip
#endif                               //__WXMSW__
}

void ObjectList::show_context_menu(const bool evt_context_menu)
{
    // BBS Disable menu popup if current canvas is Preview
    if (wxGetApp().plater()->get_current_canvas3D()->get_canvas_type() == GLCanvas3D::ECanvasType::CanvasPreview)
        return;

    // unregister all extra render event(render-fill-in-bed or render-object-clone) when show right click menu
    wxGetApp().plater()->get_current_canvas3D()->unregister_all_extra_render_event();

    wxMenu* menu{nullptr};
    Plater* plater = wxGetApp().plater();

    if (multiple_selection()) {
        if (selected_instances_of_same_object())
            menu = plater->instance_menu();
        else
            menu = plater->multi_selection_menu();
    } else {
        const auto item = GetSelection();
        if (item) {
            const ItemType type = m_objects_model->GetItemType(item);
            if (!(type & (itPlate | itObject | itVolume | itInstance)))
                return;
            if (type & itVolume) {
                int obj_idx, vol_idx;
                get_selected_item_indexes(obj_idx, vol_idx, item);
                if (obj_idx < 0 || vol_idx < 0)
                    return;
                const ModelVolume* volume = object(obj_idx)->volumes[vol_idx];

                menu = volume->is_text() ? plater->text_part_menu() :
			volume->is_svg() ? plater->svg_part_menu() : // ORCA fixes missing "Edit SVG" item for Add/Negative/Modifier SVG objects in object list
                    plater->part_menu();
            } else
                menu = type & itPlate                ? plater->plate_menu() :
                       type & itInstance             ? plater->instance_menu() :
                       printer_technology() == ptFFF ? plater->object_menu() :
                                                       plater->sla_object_menu();
            plater->SetPlateIndexByRightMenuInLeftUI(-1);
            if (type & itPlate) {
                int            plate_idx = -1;
                const ItemType type0     = m_objects_model->GetItemType(item, plate_idx);
                if (plate_idx >= 0) {
                    plater->SetPlateIndexByRightMenuInLeftUI(plate_idx);
                }
            }
        } else if (evt_context_menu)
            menu = plater->default_menu();
    }

    if (menu)
        plater->PopupMenu(menu);
}

void ObjectList::extruder_editing()
{
    wxDataViewItem item = GetSelection();
    if (!item || !(m_objects_model->GetItemType(item) & (itVolume | itObject)))
        return;

    const int column_width = GetColumn(colFilament)->GetWidth() + wxSystemSettings::GetMetric(wxSYS_VSCROLL_X) + 5;

    wxPoint pos  = this->get_mouse_position_in_control();
    wxSize  size = wxSize(column_width, -1);
    pos.x        = GetColumn(colName)->GetWidth() + GetColumn(colPrint)->GetWidth() + 5;
    pos.y -= GetTextExtent("m").y;

    const bool has_default = m_objects_model->GetVolumeType(item) == ModelVolumeType::PARAMETER_MODIFIER;
    apply_extruder_selector(&m_extruder_editor, this, has_default ? "default" : "", pos, size);

    const int current_filament = m_objects_model->GetExtruderNumber(item);
    int selected_row = wxNOT_FOUND;
    for (unsigned int row = 0; row < m_extruder_editor->GetCount(); ++row) {
        const int filament_id = static_cast<int>(reinterpret_cast<std::uintptr_t>(m_extruder_editor->GetClientData(row)));
        if (filament_id == current_filament) {
            selected_row = static_cast<int>(row);
            break;
        }
    }
    m_extruder_editor->SetSelection(selected_row);
    m_extruder_editor->Show();

    auto set_extruder = [this]() {
        wxDataViewItem item = GetSelection();
        if (!item)
            return;

        const int selection = m_extruder_editor->GetSelection();
        m_extruder_editor->Hide();
        if (selection < 0)
            return;

        const int filament_id = static_cast<int>(reinterpret_cast<std::uintptr_t>(m_extruder_editor->GetClientData(selection)));
        m_objects_model->SetExtruder(filament_id == 0 ? _(L("default")) : wxString::Format("%d", filament_id), item);
        update_filament_in_config(item);
    };

    // to avoid event propagation to other sidebar items
    m_extruder_editor->Bind(wxEVT_COMBOBOX, [set_extruder](wxCommandEvent& evt) {
        set_extruder();
        evt.StopPropagation();
    });
}

void ObjectList::copy() { wxPostEvent((wxEvtHandler*) wxGetApp().plater()->canvas3D()->get_wxglcanvas(), SimpleEvent(EVT_GLTOOLBAR_COPY)); }

void ObjectList::paste()
{
    wxPostEvent((wxEvtHandler*) wxGetApp().plater()->canvas3D()->get_wxglcanvas(), SimpleEvent(EVT_GLTOOLBAR_PASTE));
}

void ObjectList::cut() { wxPostEvent((wxEvtHandler*) wxGetApp().plater()->canvas3D()->get_wxglcanvas(), SimpleEvent(EVT_GLTOOLBAR_CUT)); }

void ObjectList::clone()
{
    wxPostEvent((wxEvtHandler*) wxGetApp().plater()->canvas3D()->get_wxglcanvas(), SimpleEvent(EVT_GLTOOLBAR_CLONE));
}

bool ObjectList::cut_to_clipboard() { return copy_to_clipboard(); }

bool ObjectList::copy_to_clipboard()
{
    wxDataViewItemArray sels;
    GetSelections(sels);
    if (sels.IsEmpty())
        return false;
    ItemType type = m_objects_model->GetItemType(sels.front());
    if (!(type & (itSettings | itLayer | itLayerRoot))) {
        m_clipboard.reset();
        return false;
    }

    if (type & itSettings)
        copy_settings_to_clipboard();
    if (type & (itLayer | itLayerRoot))
        copy_layers_to_clipboard();

    m_clipboard.set_type(type);
    return true;
}

bool ObjectList::paste_from_clipboard()
{
    if (!(m_clipboard.get_type() & (itSettings | itLayer | itLayerRoot))) {
        m_clipboard.reset();
        return false;
    }

    if (m_clipboard.get_type() & itSettings)
        paste_settings_into_list();
    if (m_clipboard.get_type() & (itLayer | itLayerRoot))
        paste_layers_into_list();

    return true;
}

void ObjectList::undo() { wxGetApp().plater()->undo(); }

void ObjectList::redo() { wxGetApp().plater()->redo(); }

void ObjectList::increase_instances() { wxGetApp().plater()->increase_instances(1); }

void ObjectList::decrease_instances() { wxGetApp().plater()->decrease_instances(1); }

#ifndef __WXOSX__
void ObjectList::key_event(wxKeyEvent& event)
{
    // if (event.GetKeyCode() == WXK_TAB)
    //     Navigate(event.ShiftDown() ? wxNavigationKeyEvent::IsBackward : wxNavigationKeyEvent::IsForward);
    // else
    if (event.GetKeyCode() == WXK_DELETE /*|| event.GetKeyCode() == WXK_BACK*/)
        remove();
    // else if (event.GetKeyCode() == WXK_F5)
    //     wxGetApp().plater()->reload_all_from_disk();
    else if (wxGetKeyState(wxKeyCode('A')) && wxGetKeyState(WXK_CONTROL /*WXK_SHIFT*/))
        select_item_all_children();
    else if (wxGetKeyState(wxKeyCode('C')) && wxGetKeyState(WXK_CONTROL))
        copy();
    else if (wxGetKeyState(wxKeyCode('V')) && wxGetKeyState(WXK_CONTROL))
        paste();
    else if (wxGetKeyState(wxKeyCode('Y')) && wxGetKeyState(WXK_CONTROL))
        redo();
    else if (wxGetKeyState(wxKeyCode('Z')) && wxGetKeyState(WXK_CONTROL))
        undo();
    else if (wxGetKeyState(wxKeyCode('X')) && wxGetKeyState(WXK_CONTROL))
        cut();
    else if (wxGetKeyState(wxKeyCode('K')) && wxGetKeyState(WXK_CONTROL))
        clone();
    // else if (event.GetUnicodeKey() == '+')
    //     increase_instances();
    // else if (event.GetUnicodeKey() == '-')
    //     decrease_instances();
    // else if (event.GetUnicodeKey() == 'p')
    //     toggle_printable_state();
    else if (filaments_count() > 1) {
        std::vector<wxChar> numbers  = {'0', '1', '2', '3', '4', '5', '6', '7', '8', '9'};
        wxChar              key_char = event.GetUnicodeKey();
        if (std::find(numbers.begin(), numbers.end(), key_char) != numbers.end()) {
            long extruder_number;
            if (wxNumberFormatter::FromString(wxString(key_char), &extruder_number) &&
                filaments_count() >= extruder_number &&
                structured_filament_id_is_assignable(int(extruder_number)))
                set_extruder_for_selected_items(int(extruder_number));
        } else
            event.Skip();
    } else
        event.Skip();
}
#endif /* __WXOSX__ */

void ObjectList::OnBeginDrag(wxDataViewEvent& event)
{
    const bool mult_sel = multiple_selection();
    if (mult_sel) {
        event.Veto();
        return;
    }

    const wxDataViewItem item(event.GetItem());
    const ItemType&      type = m_objects_model->GetItemType(item);
    if (!(type & (itVolume | itObject))) {
        event.Veto();
        return;
    }

    if (type & itObject) {
        m_dragged_data.init(m_objects_model->GetIdByItem(item), type);
    } else if (type & itVolume) {
        m_dragged_data.init(m_objects_model->GetObjectIdByItem(item), m_objects_model->GetVolumeIdByItem(item), type);
    }
#if 0
    if ((mult_sel && !selected_instances_of_same_object()) ||
        (!mult_sel && (GetSelection() != item)) ) {
        event.Veto();
        return;
    }

    if (!(type & (itVolume | itObject | itInstance))) {
        event.Veto();
        return;
    }

    if (mult_sel)
    {
        m_dragged_data.init(m_objects_model->GetObjectIdByItem(item),type);
        std::set<int>& sub_obj_idxs = m_dragged_data.inst_idxs();
        wxDataViewItemArray sels;
        GetSelections(sels);
        for (auto sel : sels )
            sub_obj_idxs.insert(m_objects_model->GetInstanceIdByItem(sel));
    }
    else if (type & itObject)
        m_dragged_data.init(m_objects_model->GetIdByItem(item), type);
    else
        m_dragged_data.init(m_objects_model->GetObjectIdByItem(item),
                            type&itVolume ? m_objects_model->GetVolumeIdByItem(item) :
                                        m_objects_model->GetInstanceIdByItem(item),
                            type);
#endif

    /* Under MSW or OSX, DnD moves an item to the place of another selected item
     * But under GTK, DnD moves an item between another two items.
     * And as a result - call EVT_CHANGE_SELECTION to unselect all items.
     * To prevent such behavior use m_prevent_list_events
     **/
    m_prevent_list_events = true; // it's needed for GTK

    /* Under GTK, DnD requires to the wxTextDataObject been initialized with some valid value,
     * so set some nonempty string
     */
    wxTextDataObject* obj = new wxTextDataObject;
    obj->SetText("Some text"); // it's needed for GTK

    event.SetDataObject(obj);
    event.SetDragFlags(wxDrag_DefaultMove); // allows both copy and move;
}

bool ObjectList::can_drop(const wxDataViewItem& item, int& src_obj_id, int& src_plate, int& dest_obj_id, int& dest_plate) const
{
    if (!item.IsOk() || (m_objects_model->GetItemType(item) != m_dragged_data.type()) || !(m_dragged_data.type() & (itVolume | itObject)))
        return false;

    if (m_dragged_data.type() & itObject) {
        int            from_obj_id    = m_dragged_data.obj_idx();
        int            to_obj_id      = m_objects_model->GetIdByItem(item);
        PartPlateList& partplate_list = wxGetApp().plater()->get_partplate_list();

        int from_plate = partplate_list.find_instance(from_obj_id, 0);
        if (from_plate == -1)
            return false;
        int to_plate = partplate_list.find_instance(to_obj_id, 0);
        if ((to_plate == -1) || (from_plate != to_plate))
            return false;

        src_obj_id  = from_obj_id;
        dest_obj_id = to_obj_id;
        src_plate   = from_plate;
        dest_plate  = to_plate;

        // move instance(s) or object on "empty place" of ObjectList
        // if ( (m_dragged_data.type() & (itInstance | itObject)) && !item.IsOk() )
        //    return true;
    } else if (m_dragged_data.type() & itVolume) { // move volumes inside one object only
        if (m_dragged_data.obj_idx() != m_objects_model->GetObjectIdByItem(item))
            return false;
        wxDataViewItem dragged_item = m_objects_model->GetItemByVolumeId(m_dragged_data.obj_idx(), m_dragged_data.sub_obj_idx());
        if (!dragged_item)
            return false;
        ModelVolumeType item_v_type         = m_objects_model->GetVolumeType(item);
        ModelVolumeType dragged_item_v_type = m_objects_model->GetVolumeType(dragged_item);

        if (dragged_item_v_type == item_v_type && dragged_item_v_type != ModelVolumeType::MODEL_PART)
            return true;
        if ((dragged_item_v_type != item_v_type) ||          // we can't reorder volumes outside of types
            item_v_type >= ModelVolumeType::SUPPORT_BLOCKER) // support blockers/enforcers can't change its place
            return false;

        bool  only_one_solid_part = true;
        auto& volumes             = (*m_objects)[m_dragged_data.obj_idx()]->volumes;
        for (size_t cnt, id = cnt = 0; id < volumes.size() && cnt < 2; id++)
            if (volumes[id]->type() == ModelVolumeType::MODEL_PART) {
                if (++cnt > 1)
                    only_one_solid_part = false;
            }

        if (dragged_item_v_type == ModelVolumeType::MODEL_PART) {
            if (only_one_solid_part)
                return false;
            return (m_objects_model->GetVolumeIdByItem(item) == 0 ||
                    (m_dragged_data.sub_obj_idx() == 0 && volumes[1]->type() == ModelVolumeType::MODEL_PART) ||
                    (m_dragged_data.sub_obj_idx() != 0 && volumes[0]->type() == ModelVolumeType::MODEL_PART));
        }
        if ((dragged_item_v_type == ModelVolumeType::NEGATIVE_VOLUME || dragged_item_v_type == ModelVolumeType::PARAMETER_MODIFIER)) {
            if (only_one_solid_part)
                return false;
            return m_objects_model->GetVolumeIdByItem(item) != 0;
        }
        return false;
    }
    return true;
}

void ObjectList::OnDropPossible(wxDataViewEvent& event)
{
    const wxDataViewItem& item = event.GetItem();

    int src_obj_id, src_plate, dest_obj_id, dest_plate;
    if (!can_drop(item, src_obj_id, src_plate, dest_obj_id, dest_plate)) {
        event.Veto();
        m_prevent_list_events = false;
    }
}

void ObjectList::OnDrop(wxDataViewEvent& event)
{
    const wxDataViewItem& item = event.GetItem();

    int src_obj_id, src_plate, dest_obj_id, dest_plate;
    if (!can_drop(item, src_obj_id, src_plate, dest_obj_id, dest_plate)) {
        event.Veto();
        m_dragged_data.clear();
        return;
    }

    // #if 1
    take_snapshot("Object order changed");

    if (m_dragged_data.type() & itObject) {
        int            delta          = dest_obj_id < src_obj_id ? -1 : 1;
        PartPlateList& partplate_list = wxGetApp().plater()->get_partplate_list();
        /*int cnt = 0, cur_id = src_obj_id, next_id, total = abs(src_obj_id - dest_obj_id);
        //for (cur_id = src_obj_id; cnt < total; id += delta, cnt++)
        next_id = src_obj_id + delta;
        while (cnt < total)
        {
            int cur_plate = partplate_list.find_instance(next_id, 0);
            if (cur_plate != src_plate) {
                cnt ++;
                next_id += delta;
                continue;
            }
            std::swap((*m_objects)[cur_id], (*m_objects)[next_id]);
            cur_id = next_id;
            cnt ++;
            next_id += delta;
        }*/

        int cnt = 0;
        for (int id = src_obj_id; cnt < abs(src_obj_id - dest_obj_id); id += delta, cnt++)
            std::swap((*m_objects)[id], (*m_objects)[id + delta]);

        select_item(m_objects_model->ReorganizeObjects(src_obj_id, dest_obj_id));

        partplate_list.reload_all_objects(false, src_plate);
        changed_object(src_obj_id);
    } else if (m_dragged_data.type() & itVolume) {
        int from_volume_id = m_dragged_data.sub_obj_idx();
        int to_volume_id   = m_objects_model->GetVolumeIdByItem(item);
        int delta          = to_volume_id < from_volume_id ? -1 : 1;

        auto& volumes = (*m_objects)[m_dragged_data.obj_idx()]->volumes;

        int cnt = 0;
        for (int id = from_volume_id; cnt < abs(from_volume_id - to_volume_id); id += delta, cnt++)
            std::swap(volumes[id], volumes[id + delta]);

        select_item(m_objects_model->ReorganizeChildren(from_volume_id, to_volume_id, m_objects_model->GetParent(item)));

        changed_object(m_dragged_data.obj_idx());
    }

    m_dragged_data.clear();

    wxGetApp().plater()->set_current_canvas_as_dirty();
}

void ObjectList::add_category_to_settings_from_selection(const std::vector<std::pair<std::string, bool>>& category_options,
                                                         wxDataViewItem                                   item)
{
    if (category_options.empty())
        return;

    const ItemType item_type = m_objects_model->GetItemType(item);

    if (!m_config)
        m_config = &get_item_config(item);

    assert(m_config);

    const std::string snapshot_text = item_type & itLayer  ? "Layer setting added" :
                                      item_type & itVolume ? "Part setting added" :
                                                             "Object setting added";
    take_snapshot(snapshot_text);

    const DynamicPrintConfig& from_config = printer_technology() == ptFFF ? wxGetApp().preset_bundle->prints.get_edited_preset().config :
                                                                            wxGetApp().preset_bundle->sla_prints.get_edited_preset().config;

    DynamicPrintConfig updated = m_config->get();
    DynamicPrintConfig source = from_config;
    t_config_option_keys added_keys;
    for (const auto& opt : category_options) {
        const auto& opt_key = opt.first;
        if (!opt.second)
            updated.erase(opt_key);
        else if (!updated.has(opt_key)) {
            if (!source.has(opt_key)) {
                const auto* definition = print_config_def.get(opt_key);
                if (definition && definition->default_value)
                    source.set_key_value(opt_key, definition->default_value->clone());
            }
            added_keys.push_back(opt_key);
        }
    }
    if (!merge_object_setting_options(updated, source, added_keys))
        return;
    m_config->assign_config(std::move(updated));

    // Add settings item for object/sub-object and show them
    if (!(item_type & (itPlate | itObject | itVolume | itLayer)))
        item = m_objects_model->GetObject(item);
    show_settings(add_settings_item(item, &m_config->get()));
}

void ObjectList::add_category_to_settings_from_frequent(const std::vector<std::string>& options, wxDataViewItem item)
{
    const ItemType item_type = m_objects_model->GetItemType(item);

    if (!m_config)
        m_config = &get_item_config(item);

    assert(m_config);

    const std::string snapshot_text = item_type & itLayer  ? "Height range settings added" :
                                      item_type & itVolume ? "Part settings added" :
                                                             "Object settings added";
    take_snapshot(snapshot_text);

    const DynamicPrintConfig& from_config = wxGetApp().preset_bundle->prints.get_edited_preset().config;
    DynamicPrintConfig updated = m_config->get();
    DynamicPrintConfig source = from_config;
    t_config_option_keys added_keys;
    for (const auto& opt_key : options) {
        if (!updated.has(opt_key)) {
            if (!source.has(opt_key)) {
                const auto* definition = print_config_def.get(opt_key);
                if (definition && definition->default_value)
                    source.set_key_value(opt_key, definition->default_value->clone());
            }
            added_keys.push_back(opt_key);
        }
    }
    if (!merge_object_setting_options(updated, source, added_keys))
        return;
    m_config->assign_config(std::move(updated));

    // Add settings item for object/sub-object and show them
    if (!(item_type & (itPlate | itObject | itVolume | itLayer)))
        item = m_objects_model->GetObject(item);

    show_settings(add_settings_item(item, &m_config->get()));
}

void ObjectList::show_settings(const wxDataViewItem settings_item)
{
    if (!settings_item)
        return;

    select_item(settings_item);

    // update object selection on Plater
    if (!m_prevent_canvas_selection_update)
        update_selections_on_canvas();
}

bool ObjectList::is_instance_or_object_selected()
{
    const Selection& selection = scene_selection();
    return selection.is_single_full_instance() || selection.is_single_full_object();
}

void ObjectList::load_subobject(ModelVolumeType type, bool from_galery /* = false*/)
{
    wxDataViewItem item = GetSelection();
    // we can add volumes for Object or Instance
    if (!item || !(m_objects_model->GetItemType(item) & (itObject | itInstance)))
        return;
    const int obj_idx = m_objects_model->GetObjectIdByItem(item);

    if (obj_idx < 0)
        return;

    // Get object item, if Instance is selected
    if (m_objects_model->GetItemType(item) & itInstance)
        item = m_objects_model->GetItemById(obj_idx);

    wxArrayString input_files;
    /*if (from_galery) {
        GalleryDialog dlg(this);
        if (dlg.ShowModal() != wxID_CLOSE)
            dlg.get_input_files(input_files);
    }
    else*/
    wxGetApp().import_model(wxGetApp().tab_panel()->GetPage(0), input_files);

    if (input_files.IsEmpty())
        return;

    take_snapshot((type == ModelVolumeType::MODEL_PART) ? "Load Part" : "Load Modifier");

    std::vector<ModelVolume*> volumes;
    // ! ysFIXME - delete commented code after testing and rename "load_modifier" to something common
    /*
    if (type == ModelVolumeType::MODEL_PART)
        load_part(*(*m_objects)[obj_idx], volumes, type, from_galery);
    else*/
    load_modifier(input_files, *(*m_objects)[obj_idx], volumes, type, from_galery);

    if (volumes.empty())
        return;

    wxDataViewItemArray items = reorder_volumes_and_get_selection(obj_idx, [volumes](const ModelVolume* volume) {
        return std::find(volumes.begin(), volumes.end(), volume) != volumes.end();
    });

    if (type == ModelVolumeType::MODEL_PART)
        // update printable state on canvas
        wxGetApp().plater()->get_view3D_canvas3D()->update_instance_printable_state_for_object((size_t) obj_idx);

    if (items.size() > 1) {
        m_selection_mode     = smVolume;
        m_last_selected_item = wxDataViewItem(nullptr);
    }
    select_items(items);

    selection_changed();

    // BBS: notify partplate the modify
    notify_instance_updated(obj_idx);
    
    // 【新增】标记几何体修改（按类型区分）
    {
        using MT = AnalyticsDataUploadManager::ModelModifyType;
        auto& tracker = AnalyticsDataUploadManager::ProjectModificationTracker::getInstance();
        switch (type) {
            case ModelVolumeType::MODEL_PART:        tracker.mark_modified(MT::ADD_PART); break;
            case ModelVolumeType::NEGATIVE_VOLUME:   tracker.mark_modified(MT::ADD_NEGATIVE_VOLUME); break;
            case ModelVolumeType::SUPPORT_BLOCKER:   tracker.mark_modified(MT::ADD_SUPPORT_BLOCKER); break;
            case ModelVolumeType::SUPPORT_ENFORCER:  tracker.mark_modified(MT::ADD_SUPPORT_ENFORCER); break;
            default: break;
        }
    }
}
/*
void ObjectList::load_part(ModelObject& model_object, std::vector<ModelVolume*>& added_volumes, ModelVolumeType type, bool from_galery = false)
{
    if (type != ModelVolumeType::MODEL_PART)
        return;

    wxWindow* parent = wxGetApp().tab_panel()->GetPage(0);

    wxArrayString input_files;

    if (from_galery) {
        GalleryDialog dlg(this);
        if (dlg.ShowModal() == wxID_CLOSE)
            return;
        dlg.get_input_files(input_files);
        if (input_files.IsEmpty())
            return;
    }
    else
        wxGetApp().import_model(parent, input_files);

    ProgressDialog dlg(_L("Loading") + dots, "", 100, wxGetApp().mainframe wxPD_AUTO_HIDE);
    wxBusyCursor busy;

    for (size_t i = 0; i < input_files.size(); ++i) {
        std::string input_file = input_files.Item(i).ToUTF8().data();

        dlg.Update(static_cast<int>(100.0f * static_cast<float>(i) / static_cast<float>(input_files.size())),
            _L("Loading file") + ": " + from_path(boost::filesystem::path(input_file).filename()));
        dlg.Fit();

        Model model;
        try {
            model = Model::read_from_file(input_file);
        }
        catch (std::exception &e) {
            auto msg = _L("Error!") + " " + input_file + " : " + e.what() + ".";
            show_error(parent, msg);
            exit(1);
        }

        for (auto object : model.objects) {
            Vec3d delta = Vec3d::Zero();
            if (model_object.origin_translation != Vec3d::Zero()) {
                object->center_around_origin();
                delta = model_object.origin_translation - object->origin_translation;
            }
            for (auto volume : object->volumes) {
                volume->translate(delta);
                auto new_volume = model_object.add_volume(*volume, type);
                new_volume->name = boost::filesystem::path(input_file).filename().string();
                // set a default extruder value, since user can't add it manually
                // BBS
                new_volume->config.set_key_value("extruder", new ConfigOptionInt(1));

                added_volumes.push_back(new_volume);
            }
        }
    }
}
*/
void ObjectList::load_modifier(const wxArrayString&       input_files,
                               ModelObject&               model_object,
                               std::vector<ModelVolume*>& added_volumes,
                               ModelVolumeType            type,
                               bool                       from_galery)
{
    // ! ysFIXME - delete commented code after testing and rename "load_modifier" to something common
    // if (type == ModelVolumeType::MODEL_PART)
    //    return;

    wxWindow* parent = wxGetApp().tab_panel()->GetPage(0);

    StyledProgressDialog dlg(wxGetApp().mainframe, _L("Loading") + dots, StyledProgressDialog::Mode::ModifierImport);

    wxBusyCursor busy;

    const int obj_idx = get_selected_obj_idx();
    if (obj_idx < 0)
        return;

    const Selection& selection = scene_selection();
    assert(obj_idx == selection.get_object_idx());

    /** Any changes of the Object's composition is duplicated for all Object's Instances
     * So, It's enough to take a bounding box of a first selected Instance and calculate Part(generic_subobject) position
     */
    int instance_idx = *selection.get_instance_idxs().begin();
    assert(instance_idx != -1);
    if (instance_idx == -1)
        return;

    // Bounding box of the selected instance in world coordinate system including the translation, without modifiers.
    const BoundingBoxf3 instance_bb = model_object.instance_bounding_box(instance_idx);

    // First (any) GLVolume of the selected instance. They all share the same instance matrix.
    const GLVolume*                v                  = selection.get_first_volume();
    const Geometry::Transformation inst_transform     = v->get_instance_transformation();
    const Transform3d              inv_inst_transform = inst_transform.get_matrix_no_offset().inverse();
    const Vec3d                    instance_offset    = v->get_instance_offset();

    for (size_t i = 0; i < input_files.size(); ++i) {
        const std::string input_file = input_files.Item(i).ToUTF8().data();

        dlg.SetProgress(static_cast<int>(100.0f * static_cast<float>(i) / static_cast<float>(input_files.size())),
                        _L("Loading file") + ": " + from_path(boost::filesystem::path(input_file).filename()));

        Model model;
        try {
            model = Model::read_from_file(input_file, nullptr, nullptr, LoadStrategy::LoadModel);
        } catch (std::exception& e) {
            // auto msg = _L("Error!") + " " + input_file + " : " + e.what() + ".";
            auto msg = _L("Error!") + " " + _L("Failed to get the model data in the current file.");
            show_error(parent, msg);
            return;
        }

        if (from_galery)
            model.center_instances_around_point(Vec2d::Zero());
        else {
            for (auto object : model.objects) {
                if (model_object.origin_translation != Vec3d::Zero()) {
                    object->center_around_origin();
                    const Vec3d delta = model_object.origin_translation - object->origin_translation;
                    for (auto volume : object->volumes) {
                        volume->translate(delta);
                    }
                }
            }
        }

        model.add_default_instances();
        TriangleMesh mesh = model.mesh();
        // Mesh will be centered when loading.
        ModelVolume* new_volume = model_object.add_volume(std::move(mesh), type);
        new_volume->name        = boost::filesystem::path(input_file).filename().string();

        // adjust offset as prusaslicer ObjectList::load_from_files does (works) instead of BBS method
        //// BBS: object_mesh.get_init_shift() keep the relative position
        // TriangleMesh object_mesh = model_object.volumes[0]->mesh();
        // new_volume->set_offset(new_volume->mesh().get_init_shift() - object_mesh.get_init_shift());

        // set a default extruder value, since user can't add it manually
        // BBS
        int extruder_id = 0;
        if (new_volume->type() == ModelVolumeType::MODEL_PART && model_object.config.has("extruder"))
            extruder_id = model_object.config.opt_int("extruder");
        new_volume->config.set_key_value("extruder", new ConfigOptionInt(extruder_id));
        // update source data
        new_volume->source.input_file = input_file;
        new_volume->source.object_idx = obj_idx;
        new_volume->source.volume_idx = int(model_object.volumes.size()) - 1;
        if (model.objects.size() == 1 && model.objects.front()->volumes.size() == 1)
            new_volume->source.mesh_offset = model.objects.front()->volumes.front()->source.mesh_offset;

        if (from_galery) {
            // Transform the new modifier to be aligned with the print bed.
            const BoundingBoxf3 mesh_bb = new_volume->mesh().bounding_box();
            new_volume->set_transformation(Geometry::Transformation::volume_to_bed_transformation(inst_transform, mesh_bb));
            // Set the modifier position.
            // Translate the new modifier to be pickable: move to the left front corner of the instance's bounding box, lift to print bed.
            const Vec3d offset = Vec3d(instance_bb.max.x(), instance_bb.min.y(), instance_bb.min.z()) + 0.5 * mesh_bb.size() -
                                 instance_offset;
            new_volume->set_offset(inv_inst_transform * offset);
        } else
            new_volume->set_offset(new_volume->source.mesh_offset - model_object.volumes.front()->source.mesh_offset);

        added_volumes.push_back(new_volume);
    }
}

static TriangleMesh create_mesh(const std::string& type_name, const BoundingBoxf3& bb)
{
    double side = wxGetApp().plater()->canvas3D()->get_size_proportional_to_max_bed_size(0.1);
    if(side>100)
    {
        side = 20;
    }
    TriangleMesh mesh;
    if (type_name == "Cube")
        // Sitting on the print bed, left front front corner at (0, 0).
        mesh = TriangleMesh(its_make_cube(side, side, side));
    else if (type_name == "Cylinder")
        // Centered around 0, sitting on the print bed.
        // The cylinder has the same volume as the box above.
        mesh = TriangleMesh(its_make_cylinder(0.5 * side, side));
    else if (type_name == "Sphere")
        // Centered around 0, half the sphere below the print bed, half above.
        // The sphere has the same volume as the box above.
        mesh = TriangleMesh(its_make_sphere(0.5 * side, PI / 90));
    else if (type_name == "Slab")
        // Sitting on the print bed, left front front corner at (0, 0).
        mesh = TriangleMesh(its_make_cube(bb.size().x() * 1.5, bb.size().y() * 1.5, bb.size().z() * 0.5));
    else if (type_name == "Cone")
        mesh = TriangleMesh(its_make_cone(0.5 * side, side));
    else if (type_name == "Disc")
        // mesh.ReadSTLFile((Slic3r::resources_dir() + "/creality_models/helper_disk.stl").c_str(), true, nullptr);
        mesh = TriangleMesh(its_make_cylinder(5.0f, 0.3f));
    else if (type_name == "Torus")
        mesh.ReadSTLFile((Slic3r::resources_dir() + "/creality_models/torus.stl").c_str(), true, nullptr);
    else if (type_name == "Prism")
        mesh = TriangleMesh(its_make_cylinder(20.0f, 30.0f, 2.0 * PI / 3.0));
    else if (type_name == "Truncated Cone")
        mesh = TriangleMesh(its_make_frustum(20.0f, 30.0f));
    else if (type_name == "Pyramid")
        mesh = TriangleMesh(its_make_cone(20.0f, 30.0f, 0.50 * PI));

    return TriangleMesh(mesh);
}

void ObjectList::load_generic_subobject(const std::string& type_name, const ModelVolumeType type)
{
    // BBS: single snapshot
    Plater::SingleSnapshot single(wxGetApp().plater());

    if (type == ModelVolumeType::INVALID) {
        load_shape_object(type_name);
        return;
    }

    const int obj_idx = get_selected_obj_idx();
    if (obj_idx < 0)
        return;

    const Selection& selection = scene_selection();
    assert(obj_idx == selection.get_object_idx());

    /** Any changes of the Object's composition is duplicated for all Object's Instances
     * So, It's enough to take a bounding box of a first selected Instance and calculate Part(generic_subobject) position
     */
    int instance_idx = *selection.get_instance_idxs().begin();
    assert(instance_idx != -1);
    if (instance_idx == -1)
        return;

    take_snapshot("Add primitive");

    // Selected object
    ModelObject& model_object = *(*m_objects)[obj_idx];
    // Bounding box of the selected instance in world coordinate system including the translation, without modifiers.
    BoundingBoxf3 instance_bb = model_object.instance_bounding_box(instance_idx);

    TriangleMesh mesh = create_mesh(type_name, instance_bb);

    // Mesh will be centered when loading.
    ModelVolume* new_volume = model_object.add_volume(std::move(mesh), type);

    // First (any) GLVolume of the selected instance. They all share the same instance matrix.
    const GLVolume* v = selection.get_first_volume();
    // Transform the new modifier to be aligned with the print bed.
    new_volume->set_transformation(v->get_instance_transformation().get_matrix_no_offset().inverse());
    const BoundingBoxf3 mesh_bb = new_volume->mesh().bounding_box();
    // Set the modifier position.
    auto offset =
        (type_name == "Slab") ?
            // Slab: Lift to print bed
            Vec3d(0., 0., 0.5 * mesh_bb.size().z() + instance_bb.min.z() - v->get_instance_offset().z()) :
            // Translate the new modifier to be pickable: move to the left front corner of the instance's bounding box, lift to print bed.
            Vec3d(instance_bb.max.x(), instance_bb.min.y(), instance_bb.min.z()) + 0.5 * mesh_bb.size() - v->get_instance_offset();
    new_volume->set_offset(v->get_instance_transformation().get_matrix_no_offset().inverse() * offset);

    // BBS: backup
    Slic3r::save_object_mesh(model_object);

    const wxString name = _L("Generic") + "-" + _(type_name);
    new_volume->name    = into_u8(name);

    // set a default extruder value, since user can't add it manually
    // BBS
    int extruder_id = 0;
    if (new_volume->type() == ModelVolumeType::MODEL_PART && model_object.config.has("extruder"))
        extruder_id = model_object.config.opt_int("extruder");
    new_volume->config.set_key_value("extruder", new ConfigOptionInt(extruder_id));
    new_volume->source.is_from_builtin_objects = true;

    select_item([this, obj_idx, new_volume]() {
        wxDataViewItem sel_item;

        wxDataViewItemArray items = reorder_volumes_and_get_selection(obj_idx, [new_volume](const ModelVolume* volume) {
            return volume == new_volume;
        });
        if (!items.IsEmpty())
            sel_item = items.front();

        return sel_item;
    });
    if (type == ModelVolumeType::MODEL_PART)
        // update printable state on canvas
        wxGetApp().plater()->get_view3D_canvas3D()->update_instance_printable_state_for_object((size_t) obj_idx);

    // apply the instance transform to all volumes and reset instance transform except the offset
    apply_object_instance_transfrom_to_all_volumes(&model_object);

    selection_changed();

    // BBS: notify partplate the modify
    notify_instance_updated(obj_idx);

    // BBS Switch to Objects List after add a modifier
    wxGetApp().params_panel()->switch_to_object(true);

    // 【新增】标记几何体修改（按类型区分）
    {
        using MT = AnalyticsDataUploadManager::ModelModifyType;
        auto& tracker = AnalyticsDataUploadManager::ProjectModificationTracker::getInstance();
        switch (type) {
            case ModelVolumeType::MODEL_PART:        tracker.mark_modified(MT::ADD_PART); break;
            case ModelVolumeType::NEGATIVE_VOLUME:   tracker.mark_modified(MT::ADD_NEGATIVE_VOLUME); break;
            case ModelVolumeType::SUPPORT_BLOCKER:   tracker.mark_modified(MT::ADD_SUPPORT_BLOCKER); break;
            case ModelVolumeType::SUPPORT_ENFORCER:  tracker.mark_modified(MT::ADD_SUPPORT_ENFORCER); break;
            default: break;
        }
    }

    // Show Dialog
    if (wxGetApp().app_config->get("do_not_show_modifer_tips").empty()) {
        TipsDialog dlg(wxGetApp().mainframe, _L("Add Modifier"), _L("Switch to per-object setting mode to edit modifier settings."),
                       "do_not_show_modifer_tips");
        dlg.ShowModal();
    }
}

void ObjectList::switch_to_object_process()
{
    wxGetApp().params_panel()->switch_to_object(true);

    // Show Dialog
    if (wxGetApp().app_config->get("do_not_show_object_process_tips").empty()) {
        TipsDialog dlg(wxGetApp().mainframe, _L("Edit Process Settings"),
                       _L("Switch to per-object setting mode to edit process settings of selected objects."),
                       "do_not_show_object_process_tips");
        dlg.ShowModal();
    }
}

void ObjectList::load_shape_object(const std::string& type_name)
{
    const Selection& selection = wxGetApp().plater()->canvas3D()->get_selection();
    // assert(selection.get_object_idx() == -1); // Add nothing is something is selected on 3DScene
    //     if (selection.get_object_idx() != -1) // Add new geometry without affecting the state of existing geometry
    //         return;

    const int obj_idx = m_objects->size();
    if (obj_idx < 0)
        return;

    Plater::TakeSnapshot snapshot(wxGetApp().plater(), "Add Primitive");

    // Create mesh
    BoundingBoxf3 bb;
    TriangleMesh  mesh = create_mesh(type_name, bb);
    // BBS: remove "Shape" prefix
    load_mesh_object(mesh, _(type_name));
    wxGetApp().mainframe->update_title();
}

void ObjectList::load_mesh_object(const TriangleMesh& mesh, const wxString& name, bool center)
{
    // Add mesh to model as a new object
    Model& model = wxGetApp().plater()->model();

#ifdef _DEBUG
    check_model_ids_validity(model);
#endif /* _DEBUG */

    std::vector<size_t> object_idxs;
    auto                bb         = mesh.bounding_box();
    ModelObject*        new_object = model.add_object();
    new_object->name               = into_u8(name);
    new_object->add_instance(); // each object should have at least one instance

    ModelVolume* new_volume = new_object->add_volume(mesh);
    new_object->sort_volumes(true);
    new_volume->name = into_u8(name);
    // set a default extruder value, since user can't add it manually
    // BBS
    new_object->config.set_key_value("extruder", new ConfigOptionInt(1));
    new_object->invalidate_bounding_box();
    new_object->translate(-bb.center());

    // BBS: backup
    Slic3r::save_object_mesh(*new_object);

    //// BBS: find an empty cell to put the copied object
    // auto start_point = wxGetApp().plater()->build_volume().bounding_volume2d().center();

    // BoundingBoxf3 bbox;
    // bbox.merge(new_volume->get_convex_hull().bounding_box());

    // Vec2f bbox_size = { bbox.size().x() + 1.0, bbox.size().y() + 1.0 };

    // auto empty_cell  = wxGetApp().plater()->canvas3D()->get_nearest_empty_cell({start_point(0), start_point(1)}, bbox_size);

    // new_object->instances[0]->set_offset(center ? to_3d(Vec2d(empty_cell(0), empty_cell(1)), -new_object->origin_translation.z()) : bb.center());

    wxGetApp().plater()->arrange_loaded_object_to_new_position(new_object->instances[0]);
    
    new_object->ensure_on_bed();

    // The assembly preview is project-wide and must not inherit a plate offset.
    model.set_assembly_pos(new_object);

    object_idxs.push_back(model.objects.size() - 1);
#ifdef _DEBUG
    check_model_ids_validity(model);
#endif /* _DEBUG */

    paste_objects_into_list(object_idxs);

#ifdef _DEBUG
    check_model_ids_validity(model);
#endif /* _DEBUG */
}

// BBS
bool ObjectList::del_object(const int obj_idx, bool refresh_immediately)
{
    return wxGetApp().plater()->delete_object_from_model(obj_idx, refresh_immediately);
}

// Delete subobject
void ObjectList::del_subobject_item(wxDataViewItem& item)
{
    if (!item)
        return;

    int      obj_idx, idx;
    ItemType type;

    m_objects_model->GetItemInfo(item, type, obj_idx, idx);
    if (type == itUndef)
        return;

    wxDataViewItem parent = m_objects_model->GetParent(item);

    InfoItemType item_info_type = m_objects_model->GetInfoItemType(item);
    if (type & itSettings)
        del_settings_from_config(parent);
    else if (type & itInstanceRoot && obj_idx != -1)
        del_instances_from_object(obj_idx);
    else if (type & itLayerRoot && obj_idx != -1)
        del_layers_from_object(obj_idx);
    else if (type & itLayer && obj_idx != -1)
        del_layer_from_object(obj_idx, m_objects_model->GetLayerRangeByItem(item));
    else if (type & itInfo && obj_idx != -1)
        del_info_item(obj_idx, item_info_type);
    else if (idx == -1)
        return;
    else if (!del_subobject_from_object(obj_idx, idx, type))
        return;

    // If last volume item with warning was deleted, unmark object item
    if (type & itVolume) {
        const std::string& icon_name = get_warning_icon_name(object(obj_idx)->get_object_stl_stats());
        m_objects_model->UpdateWarningIcon(parent, icon_name);
    }

    if (!(type & itInfo) || item_info_type != InfoItemType::CutConnectors) {
        // Connectors Item is already updated/deleted inside the del_info_item()
        m_objects_model->Delete(item);
        update_info_items(obj_idx);
    }
}

void ObjectList::del_info_item(const int obj_idx, InfoItemType type)
{
    Plater*     plater = wxGetApp().plater();
    GLCanvas3D* cnv    = plater->canvas3D();

    switch (type) {
    case InfoItemType::CustomSupports:
        cnv->get_gizmos_manager().reset_all_states();
        Plater::TakeSnapshot(plater, "Remove support painting");
        for (ModelVolume* mv : (*m_objects)[obj_idx]->volumes)
            mv->supported_facets.reset();
        break;

    // BBS: remove CustomSeam
    case InfoItemType::MmuSegmentation:
        cnv->get_gizmos_manager().reset_all_states();
        Plater::TakeSnapshot(plater, "Remove color painting");
        for (ModelVolume* mv : (*m_objects)[obj_idx]->volumes)
            mv->mmu_segmentation_facets.reset();
        break;

    case InfoItemType::CutConnectors:
        if (!del_from_cut_object(true)) {
            // there is no need to post EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS if nothing was changed
            return;
        }
        break;

    case InfoItemType::FuzzySkin:
        cnv->get_gizmos_manager().reset_all_states();
        Plater::TakeSnapshot(plater, _u8L("Remove paint-on fuzzy skin"));
        for (ModelVolume* mv : (*m_objects)[obj_idx]->volumes)
            mv->fuzzy_skin_facets.reset();
        break;

    // BBS: remove Sinking
    case InfoItemType::Undef: assert(false); break;
    }
    cnv->post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
}

void ObjectList::del_settings_from_config(const wxDataViewItem& parent_item)
{
    const bool is_layer_settings = m_objects_model->GetItemType(parent_item) == itLayer;

    const size_t opt_cnt = m_config->keys().size();
    if ((opt_cnt == 1 && m_config->has("extruder")) ||
        (is_layer_settings && opt_cnt == 2 && m_config->has("extruder") && m_config->has("layer_height")))
        return;

    take_snapshot("Delete Settings");

    int extruder = m_config->has("extruder") ? m_config->extruder() : -1;

    coordf_t layer_height = 0.0;
    if (is_layer_settings)
        layer_height = m_config->opt_float("layer_height");

    m_config->reset();

    if (extruder >= 0)
        m_config->set_key_value("extruder", new ConfigOptionInt(extruder));
    if (is_layer_settings)
        m_config->set_key_value("layer_height", new ConfigOptionFloat(layer_height));

    changed_object();
}

void ObjectList::del_instances_from_object(const int obj_idx)
{
    auto& instances = (*m_objects)[obj_idx]->instances;
    if (instances.size() <= 1)
        return;

    // BBS: remove snapshot name "Delete All Instances from Object"
    take_snapshot("");

    while (instances.size() > 1)
        instances.pop_back();

    (*m_objects)[obj_idx]->invalidate_bounding_box(); // ? #ys_FIXME

    changed_object(obj_idx);
}

void ObjectList::del_layer_from_object(const int obj_idx, const t_layer_height_range& layer_range)
{
    const auto del_range = object(obj_idx)->layer_config_ranges.find(layer_range);
    if (del_range == object(obj_idx)->layer_config_ranges.end())
        return;

    take_snapshot("Remove height range");

    // Diagnostics: log before erase to ease postmortem analysis
    auto &ranges = object(obj_idx)->layer_config_ranges;
    ModelConfig *victim_cfg_ptr = &del_range->second;
    BOOST_LOG_TRIVIAL(warning) << "[LayerRangeErase] obj_idx=" << obj_idx
                            //<< ", range=[" << del_range->first.lower << "," << del_range->first.upper << "]"
                            << ", victim_cfg_ptr=" << victim_cfg_ptr
                            << ", ranges_size_before=" << ranges.size();

    // Minimal safety: clear layer tab configs to avoid dangling UI pointers
    if (auto tab_layer = dynamic_cast<TabPrintLayer*>(wxGetApp().get_layer_tab())) {
        tab_layer->set_layer_configs({});
        BOOST_LOG_TRIVIAL(warning) << "[LayerRangeErase] Cleared TabPrintLayer m_object_configs before erase";
    }

    object(obj_idx)->layer_config_ranges.erase(del_range);

    BOOST_LOG_TRIVIAL(warning) << "[LayerRangeErase] ranges_size_after=" << ranges.size();

    changed_object(obj_idx);
}

void ObjectList::del_layers_from_object(const int obj_idx)
{
    // Ensure UI layer settings do not hold dangling pointers into layer_config_ranges we are about to clear.
    if (auto tab_layer = dynamic_cast<TabPrintLayer*>(wxGetApp().get_layer_tab()))
        tab_layer->set_layer_configs({});

    auto &ranges = object(obj_idx)->layer_config_ranges;
    BOOST_LOG_TRIVIAL(warning) << "[LayerRangesClear] obj_idx=" << obj_idx
                            << ", ranges_size_before=" << ranges.size();

    ranges.clear();

    BOOST_LOG_TRIVIAL(info) << "[LayerRangesClear] ranges_size_after=" << ranges.size();

    changed_object(obj_idx);
}

bool ObjectList::del_from_cut_object(bool is_cut_connector, bool is_model_part /* = false*/, bool is_negative_volume /* = false*/)
{
    const long buttons_style = is_cut_connector ? (wxYES | wxNO | wxCANCEL) : (wxYES | wxCANCEL);

    const wxString title = is_cut_connector   ? _L("Delete connector from object which is a part of cut") :
                           is_model_part      ? _L("Delete solid part from object which is a part of cut") :
                           is_negative_volume ? _L("Delete negative volume from object which is a part of cut") :
                                                "";

    const wxString msg_end = is_cut_connector ?
                                 ("\n" + _L("To save cut correspondence you can delete all connectors from all related objects.")) :
                                 "";

    InfoDialog dialog(wxGetApp().plater(), title,
                      (_L("This action will break a cut correspondence.\n"
                          "After that model consistency can't be guaranteed .\n"
                          "\n"
                          "To manipulate with solid parts or negative volumes you have to invalidate cut infornation first.") +
                       msg_end),
                      false, buttons_style | wxCANCEL_DEFAULT | wxICON_WARNING);

    dialog.SetButtonLabel(wxID_YES, _L("Invalidate cut info"));
    if (is_cut_connector)
        dialog.SetButtonLabel(wxID_NO, _L("Delete all connectors"));

    const int answer = dialog.ShowModal();
    if (answer == wxID_CANCEL)
        return false;

    if (answer == wxID_YES)
        invalidate_cut_info_for_selection();
    else if (answer == wxID_NO)
        delete_all_connectors_for_selection();
    return true;
}

bool ObjectList::del_subobject_from_object(const int obj_idx, const int idx, const int type)
{
    assert(idx >= 0);

    // BBS: support partplage logic
    int n_plates = wxGetApp().plater()->get_partplate_list().get_plate_count();
    if ((obj_idx >= 1000 && obj_idx < 1000 + n_plates) || idx < 0)
        // Cannot delete a wipe tower or volume with negative id
        return false;

    ModelObject* object = (*m_objects)[obj_idx];

    if (type == itVolume) {
        const auto volume = object->volumes[idx];

        // if user is deleting the last solid part, throw error
        int solid_cnt = 0;
        for (auto vol : object->volumes)
            if (vol->is_model_part())
                ++solid_cnt;
        if (volume->is_model_part() && solid_cnt == 1) {
            Slic3r::GUI::show_error(nullptr, _L("Deleting the last solid part is not allowed."));
            return false;
        }
        if (object->is_cut() && (volume->is_model_part() || volume->is_negative_volume())) {
            del_from_cut_object(volume->is_cut_connector(), volume->is_model_part(), volume->is_negative_volume());
            // in any case return false to break the deletion
            return false;
        }

        DynamicPrintConfig remaining_settings;
        if (object->volumes.size() == 2) {
            const auto* remaining = object->volumes[idx == 0 ? 1 : 0];
            remaining_settings = object->config.get();
            if (!merge_object_setting_options(remaining_settings, remaining->config.get(), remaining->config.keys(), false))
                return false;
        }
        take_snapshot("Delete part");

        object->delete_volume(idx);

        if (object->volumes.size() == 1) {
            const auto last_volume = object->volumes[0];
            if (!last_volume->config.empty()) {
                object->config.assign_config(std::move(remaining_settings));
                last_volume->config.reset();

                // update extruder color in ObjectList
                wxDataViewItem obj_item = m_objects_model->GetItemById(obj_idx);
                if (obj_item) {
                    // BBS
                    if (last_volume->config.has("extruder")) {
                        int extruder_id = last_volume->config.opt_int("extruder");
                        object->config.set("extruder", extruder_id);
                    }
                    wxString extruder = object->config.has("extruder") ? wxString::Format("%d", object->config.extruder()) : _devL("1");
                    m_objects_model->SetExtruder(extruder, obj_item);
                }
                // add settings to the object, if it has them
                add_settings_item(obj_item, &object->config.get());
            }
        }
        // BBS: notify partplate the modify
        notify_instance_updated(obj_idx);
        
        // 【新增】标记几何体修改（删除部件成功）
        if (volume->is_model_part()) {
            AnalyticsDataUploadManager::ProjectModificationTracker::getInstance()
                .mark_modified(AnalyticsDataUploadManager::ModelModifyType::DELETE_PART);
        }
    } else if (type == itInstance) {
        if (object->instances.size() == 1) {
            // BBS: remove snapshot name "Last instance of an object cannot be deleted."
            Slic3r::GUI::show_error(nullptr, "");
            return false;
        }

        // BBS: remove snapshot name "Delete Instance"
        take_snapshot("");
        object->delete_instance(idx);
    } else
        return false;

    changed_object(obj_idx);

    return true;
}

void ObjectList::split()
{
    const auto item    = GetSelection();
    const int  obj_idx = get_selected_obj_idx();
    if (!item || obj_idx < 0)
        return;

    ModelVolume* volume;
    if (!get_volume_by_item(item, volume))
        return;
    DynamicPrintConfig& config = printer_config();
    // BBS
    const ConfigOptionStrings* filament_colors = config.option<ConfigOptionStrings>("filament_colour", false);
    const auto                 filament_cnt    = (filament_colors == nullptr) ? size_t(1) : filament_colors->size();
    if (!volume->is_splittable()) {
        show_dialog_message(_(L("The target object contains only one part and can not be splited.")));
        return;
    }

    take_snapshot("Split to parts");

    volume->split(filament_cnt);

    wxBusyCursor wait;

    auto model_object = (*m_objects)[obj_idx];

    auto parent = m_objects_model->GetObject(item);
    if (parent)
        m_objects_model->DeleteVolumeChildren(parent);
    else
        parent = item;

    for (const ModelVolume* volume : model_object->volumes) {
        const wxDataViewItem& vol_item = m_objects_model->AddVolumeChild(
            parent, from_u8(volume->name),
            volume->type(), // is_modifier() ? ModelVolumeType::PARAMETER_MODIFIER : ModelVolumeType::MODEL_PART,
            volume->is_text(), volume->is_svg(), get_warning_icon_name(volume->mesh().stats()),
            volume->config.has("extruder") ? volume->config.extruder() : 0, false);
        // add settings to the part, if it has those
        add_settings_item(vol_item, &volume->config.get());
    }

    model_object->input_file.clear();

    if (parent == item)
        Expand(parent);

    changed_object(obj_idx);

    // BBS: notify partplate the modify
    notify_instance_updated(obj_idx);
    
    // 【新增】标记几何体修改（拆分到部件成功）
    AnalyticsDataUploadManager::ProjectModificationTracker::getInstance()
        .mark_modified(AnalyticsDataUploadManager::ModelModifyType::SPLIT_PARTS);
    
    update_info_items(obj_idx);
}

void ObjectList::merge(bool to_multipart_object)
{
    // merge selected objects to the multipart object
    if (to_multipart_object) {
        auto get_object_idxs = [this](std::vector<int>& obj_idxs, wxDataViewItemArray& sels) {
            // check selections and split instances to the separated objects...
            bool instance_selection = false;
            for (wxDataViewItem item : sels)
                if (m_objects_model->GetItemType(item) & itInstance) {
                    instance_selection = true;
                    break;
                }

            if (!instance_selection) {
                for (wxDataViewItem item : sels) {
                    assert(m_objects_model->GetItemType(item) & itObject);
                    obj_idxs.emplace_back(m_objects_model->GetIdByItem(item));
                }
                return;
            }

            // map of obj_idx -> set of selected instance_idxs
            std::map<int, std::set<int>> sel_map;
            std::set<int>                empty_set;
            for (wxDataViewItem item : sels) {
                if (m_objects_model->GetItemType(item) & itObject) {
                    int obj_idx  = m_objects_model->GetIdByItem(item);
                    int inst_cnt = (*m_objects)[obj_idx]->instances.size();
                    if (inst_cnt == 1)
                        sel_map.emplace(obj_idx, empty_set);
                    else
                        for (int i = 0; i < inst_cnt; i++)
                            sel_map[obj_idx].emplace(i);
                    continue;
                }
                int obj_idx = m_objects_model->GetIdByItem(m_objects_model->GetObject(item));
                sel_map[obj_idx].emplace(m_objects_model->GetInstanceIdByItem(item));
            }

            // all objects, created from the instances will be added to the end of list
            int new_objects_cnt = 0; // count of this new objects

            for (auto map_item : sel_map) {
                int obj_idx = map_item.first;
                // object with just 1 instance
                if (map_item.second.empty()) {
                    obj_idxs.emplace_back(obj_idx);
                    continue;
                }

                // object with selected all instances
                if ((*m_objects)[map_item.first]->instances.size() == map_item.second.size()) {
                    instances_to_separated_objects(obj_idx);
                    // first instance stay on its own place and another all add to the end of list :
                    obj_idxs.emplace_back(obj_idx);
                    new_objects_cnt += map_item.second.size() - 1;
                    continue;
                }

                // object with selected some of instances
                instances_to_separated_object(obj_idx, map_item.second);

                if (map_item.second.size() == 1)
                    new_objects_cnt += 1;
                else { // we should split to separate instances last object
                    instances_to_separated_objects(m_objects->size() - 1);
                    // all instances will stay at the end of list :
                    new_objects_cnt += map_item.second.size();
                }
            }

            // all instatnces are extracted to the separate objects and should be selected
            m_prevent_list_events = true;
            sels.Clear();
            for (int obj_idx : obj_idxs)
                sels.Add(m_objects_model->GetItemById(obj_idx));
            int obj_cnt = m_objects->size();
            for (int obj_idx = obj_cnt - new_objects_cnt; obj_idx < obj_cnt; obj_idx++) {
                sels.Add(m_objects_model->GetItemById(obj_idx));
                obj_idxs.emplace_back(obj_idx);
            }
            UnselectAll();
            SetSelections(sels);
            assert(!sels.IsEmpty());
            m_prevent_list_events = false;
        };

        std::vector<int>    obj_idxs;
        wxDataViewItemArray sels;
        GetSelections(sels);
        assert(!sels.IsEmpty());

        Plater::TakeSnapshot snapshot(wxGetApp().plater(), "Assemble");

        get_object_idxs(obj_idxs, sels);

        // Validate the complete settings merge before adding or deleting objects.
        DynamicPrintConfig assembly_settings;
        const auto& process = wxGetApp().preset_bundle->prints.get_edited_preset().config;
        if (printer_technology() == ptFFF &&
            has_nozzle_type_parameters(process)) {
            // First object wins on the same identity; distinct specification
            // overrides from later objects must not be discarded with the whole key.
            for (auto it = obj_idxs.rbegin(); it != obj_idxs.rend(); ++it) {
                const auto& source = (*m_objects)[*it]->config.get();
                if (!merge_object_setting_options(assembly_settings, source, source.keys(), false))
                    return;
            }
        } else {
            for (int obj_idx : obj_idxs) {
                const auto& source = (*m_objects)[obj_idx]->config.get();
                t_config_option_keys missing_keys;
                for (const auto& key : source.keys())
                    if (!assembly_settings.has(key))
                        missing_keys.push_back(key);
                if (!merge_object_setting_options(assembly_settings, source, missing_keys))
                    return;
            }
        }

        // resulted objects merge to the one
        Model*       model      = (*m_objects)[0]->get_model();
        ModelObject* new_object = model->add_object();
        new_object->name        = _u8L("Assembly");
        ModelConfig& config     = new_object->config;
        config.assign_config(std::move(assembly_settings));

        Slic3r::SaveObjectGaurd gaurd(*new_object);

        for (int obj_idx : obj_idxs) {
            ModelObject* object = (*m_objects)[obj_idx];
            new_object->ai_recommendation.inherit_unknown(object->ai_recommendation);

            const Geometry::Transformation& transformation = object->instances[0]->get_transformation();
            // const Vec3d scale     = transformation.get_scaling_factor();
            // const Vec3d mirror    = transformation.get_mirror();
            // const Vec3d rotation  = transformation.get_rotation();

            if (object->id() == (*m_objects)[obj_idxs.front()]->id())
                new_object->add_instance();
            const Transform3d& transformation_matrix = transformation.get_matrix();

            // merge volumes
            for (const ModelVolume* volume : object->volumes) {
                ModelVolume* new_volume = new_object->add_volume(*volume);

                // BBS: keep volume's transform
                const Transform3d& volume_matrix = new_volume->get_matrix();
                Transform3d        new_matrix    = transformation_matrix * volume_matrix;
                new_volume->set_transformation(new_matrix);
                // set rotation
                /*const Vec3d vol_rot = new_volume->get_rotation() + rotation;
                new_volume->set_rotation(vol_rot);

                // set scale
                const Vec3d vol_sc_fact = new_volume->get_scaling_factor().cwiseProduct(scale);
                new_volume->set_scaling_factor(vol_sc_fact);

                // set mirror
                const Vec3d vol_mirror = new_volume->get_mirror().cwiseProduct(mirror);
                new_volume->set_mirror(vol_mirror);

                // set offset
                const Vec3d vol_offset = volume_offset_correction* new_volume->get_offset();
                new_volume->set_offset(vol_offset);*/

                // BBS: add config from old objects
                // for object config, it has settings of PrintObjectConfig and PrintRegionConfig
                // for volume config, it only has settings of PrintRegionConfig
                // so we can not copy settings from object to volume
                // but we can copy settings from volume to object
                if (object->volumes.size() > 1) {
                    new_volume->config.assign_config(volume->config);
                }

                // Bake inherited extruder into the new volume so it survives reparenting.
                // Without this, a volume whose color came from its parent object would re-inherit
                // from the new Assembly object and lose its color on a subsequent combine.
                if (!new_volume->config.has("extruder")) {
                    const ConfigOption* obj_extruder = object->config.option("extruder");
                    if (obj_extruder && obj_extruder->getInt() != 0)
                        new_volume->config.set_key_value("extruder", obj_extruder->clone());
                }

                new_volume->mmu_segmentation_facets.assign(std::move(volume->mmu_segmentation_facets));
            }
            new_object->sort_volumes(true);

            // Shared rows were merged by identity before constructing the assembly.
            const ModelConfig& from_config = object->config;
            const auto opt_keys = from_config.keys();
            // save extruder value if it was set
            if (object->volumes.size() == 1 && find(opt_keys.begin(), opt_keys.end(), "extruder") != opt_keys.end()) {
                ModelVolume*        volume = new_object->volumes.back();
                const ConfigOption* option = from_config.option("extruder");
                if (option)
                    volume->config.set_key_value("extruder", option->clone());
            }

            // merge layers
            for (const auto& range : object->layer_config_ranges)
                new_object->layer_config_ranges.emplace(range);
        }

        // BBS: ensure on bed, and no need to center around origin
        new_object->ensure_on_bed();
        new_object->center_around_origin();
        new_object->translate_instances(-new_object->origin_translation);
        new_object->origin_translation = Vec3d::Zero();
        // BBS init asssmble transformation
        Geometry::Transformation t = new_object->instances[0]->get_transformation();
        new_object->instances[0]->set_assemble_transformation(t);
        // BBS: notify it before remove
        notify_instance_updated(m_objects->size() - 1);

        // remove selected objects
        remove();

        // Add new object(merged) to the object_list
        add_object_to_list(m_objects->size() - 1);
        select_item(m_objects_model->GetItemById(m_objects->size() - 1));
        update_selections_on_canvas();
    }
    // merge all parts to the one single object
    // all part's settings will be lost
    else {
        wxDataViewItem item = GetSelection();
        if (!item)
            return;
        const int obj_idx = m_objects_model->GetIdByItem(item);
        if (obj_idx == -1)
            return;

        Plater::TakeSnapshot snapshot(wxGetApp().plater(), "Merge parts to an object");

        ModelObject* model_object = (*m_objects)[obj_idx];
        model_object->merge();

        m_objects_model->DeleteVolumeChildren(item);

        changed_object(obj_idx);
    }
}

void ObjectList::merge_objects(const std::vector<size_t>& obj_idxs)
{
    if (obj_idxs.size() <= 1)
        return;

    wxDataViewItemArray selections;
    for (const size_t obj_idx : obj_idxs) {
        if (obj_idx >= m_objects->size())
            continue;
        const wxDataViewItem item = m_objects_model->GetItemById(static_cast<int>(obj_idx));
        if (item.IsOk())
            selections.Add(item);
    }
    if (selections.GetCount() < 2)
        return;

    select_items(selections);
    merge(true);
}

/*void ObjectList::merge_volumes()
{
    std::vector<int> obj_idxs, vol_idxs;
    get_selection_indexes(obj_idxs, vol_idxs);
    if (obj_idxs.empty() && vol_idxs.empty())
        return;

    wxBusyCursor wait;
#if 0
    ModelObjectPtrs objects;
    for (int obj_idx : obj_idxs) {
        ModelObject* object = (*m_objects)[obj_idx];
        object->merge_volumes(vol_idxs);
        //changed_object(obj_idx);
        //remove();
    }
   /* wxGetApp().plater()->load_model_objects(objects);

    Selection& selection = p->view3D->get_canvas3d()->get_selection();
    size_t last_obj_idx = p->model.objects.size() - 1;

    if (vol_idxs.empty()) {
        for (size_t i = 0; i < objects.size(); ++i)
            selection.add_object((unsigned int)(last_obj_idx - i), i == 0);
    }
    else {
        for (int vol_idx : vol_idxs)
            selection.add_volume(last_obj_idx, vol_idx, 0, false);
    }#1#
#else
    wxGetApp().plater()->merge(obj_idxs[0], vol_idxs);
#endif
}*/

void ObjectList::layers_editing()
{
    // Variable layer height combined with mixed color sublayer produces a
    // visibly choppy gradient. Warn the user when they add a layer range
    // from the object list while mixed color sublayer is on. Mirrors the
    // second call site in BambuStudio.
    ConfigManipulation::warn_mixed_sublayer_variable_layer(this);

    const Selection& selection = scene_selection();
    const int        obj_idx   = selection.get_object_idx();
    wxDataViewItem   item      = obj_idx >= 0 && GetSelectedItemsCount() > 1 && selection.is_single_full_object() ?
                                     m_objects_model->GetItemById(obj_idx) :
                                     GetSelection();

    if (!item)
        return;

    const wxDataViewItem obj_item    = m_objects_model->GetObject(item);
    wxDataViewItem       layers_item = m_objects_model->GetLayerRootItem(obj_item);

    // if it doesn't exist now
    if (!layers_item.IsOk()) {
        t_layer_config_ranges& ranges = object(obj_idx)->layer_config_ranges;

        // set some default value
        if (ranges.empty()) {
            // BBS: remove snapshot name "Add layers"
            take_snapshot("Add layers");
            ranges[{0.0f, 2.0f}].assign_config(get_default_layer_config(obj_idx));
        }

        // create layer root item
        layers_item = add_layer_root_item(obj_item);
    }
    if (!layers_item.IsOk())
        return;

    // to correct visual hints for layers editing on the Scene, reset previous selection
    wxGetApp().obj_layers()->reset_selection();
    wxGetApp().plater()->canvas3D()->handle_sidebar_focus_event("", false);

    // 【新增】标记几何体修改（开启高度范围修改器）
    AnalyticsDataUploadManager::ProjectModificationTracker::getInstance()
        .mark_modified(AnalyticsDataUploadManager::ModelModifyType::HEIGHT_RANGE);

    // select LayerRoor item and expand
    select_item(layers_item);
    Expand(layers_item);
}

// BBS: merge parts of a single object into one volume, similar to export_stl, but no need to export and then import
void ObjectList::boolean()
{
    std::vector<int> obj_idxs, vol_idxs;
    get_selection_indexes(obj_idxs, vol_idxs);
    if (obj_idxs.empty() && vol_idxs.empty())
        return;

    Plater::TakeSnapshot snapshot(wxGetApp().plater(), "boolean");

    ModelObject* object = (*m_objects)[obj_idxs.front()];
    TriangleMesh mesh   = Plater::combine_mesh_fff(*object, -1, [this](const std::string& msg) {
        return wxGetApp().notification_manager()->push_plater_error_notification(msg);
    });

    // add mesh to model as a new object, keep the original object's name and config
    Model*       model      = object->get_model();
    ModelObject* new_object = model->add_object();
    new_object->name        = object->name;
    new_object->config.assign_config(object->config);
    new_object->ai_recommendation.inherit_unknown(object->ai_recommendation);
    if (new_object->instances.empty())
        new_object->add_instance();
    ModelVolume* new_volume = new_object->add_volume(mesh);

    // BBS: ensure on bed but no need to ensure locate in the center around origin
    new_object->ensure_on_bed();
    new_object->center_around_origin();
    new_object->translate_instances(-new_object->origin_translation);
    new_object->origin_translation = Vec3d::Zero();

    // BBS: notify it before move
    notify_instance_updated(m_objects->size() - 1);

    // remove selected objects
    remove();

    // Add new object(UNION) to the object_list
    add_object_to_list(m_objects->size() - 1);
    select_item(m_objects_model->GetItemById(m_objects->size() - 1));
    update_selections_on_canvas();
}

wxDataViewItem ObjectList::add_layer_root_item(const wxDataViewItem obj_item)
{
    const int obj_idx = m_objects_model->GetIdByItem(obj_item);
    if (obj_idx < 0 || object(obj_idx)->layer_config_ranges.empty() || printer_technology() == ptSLA)
        return wxDataViewItem(nullptr);

    // create LayerRoot item
    wxDataViewItem layers_item = m_objects_model->AddLayersRoot(obj_item);

    // and create Layer item(s) according to the layer_config_ranges
    for (const auto& range : object(obj_idx)->layer_config_ranges)
        add_layer_item(range.first, layers_item);

    Expand(layers_item);
    return layers_item;
}

DynamicPrintConfig ObjectList::get_default_layer_config(const int obj_idx)
{
    DynamicPrintConfig config;
    coordf_t           layer_height = object(obj_idx)->config.has("layer_height") ?
                                          object(obj_idx)->config.opt_float("layer_height") :
                                          wxGetApp().preset_bundle->prints.get_edited_preset().config.opt_float("layer_height");
    config.set_key_value("layer_height", new ConfigOptionFloat(layer_height));
    // BBS
    int extruder = object(obj_idx)->config.has("extruder") ?
                       object(obj_idx)->config.opt_int("extruder") :
                       wxGetApp().preset_bundle->prints.get_edited_preset().config.opt_float("extruder");
    config.set_key_value("extruder", new ConfigOptionInt(0));

    return config;
}

bool ObjectList::get_volume_by_item(const wxDataViewItem& item, ModelVolume*& volume)
{
    auto obj_idx = get_selected_obj_idx();
    if (!item || obj_idx < 0)
        return false;
    const auto volume_id  = m_objects_model->GetVolumeIdByItem(item);
    const bool split_part = m_objects_model->GetItemType(item) == itVolume;

    // object is selected
    if (volume_id < 0) {
        if (split_part || (*m_objects)[obj_idx]->volumes.size() > 1)
            return false;
        volume = (*m_objects)[obj_idx]->volumes[0];
    }
    // volume is selected
    else
        volume = (*m_objects)[obj_idx]->volumes[volume_id];

    return true;
}

bool ObjectList::is_splittable(bool to_objects)
{
    const wxDataViewItem item = GetSelection();
    if (!item)
        return false;

    if (to_objects) {
        ItemType type = m_objects_model->GetItemType(item);
        if (type == itVolume)
            return false;
        if (type == itObject || m_objects_model->GetItemType(m_objects_model->GetParent(item)) == itObject) {
            auto obj_idx = get_selected_obj_idx();
            if (obj_idx < 0)
                return false;
            if ((*m_objects)[obj_idx]->volumes.size() > 1)
                return true;
            return (*m_objects)[obj_idx]->volumes[0]->is_splittable();
        }
        return false;
    }

    ModelVolume* volume;
    if (!get_volume_by_item(item, volume) || !volume)
        return false;

    return volume->is_splittable();
}

bool ObjectList::selected_instances_of_same_object()
{
    wxDataViewItemArray sels;
    GetSelections(sels);

    const int obj_idx = m_objects_model->GetObjectIdByItem(sels.front());

    for (auto item : sels) {
        if (!(m_objects_model->GetItemType(item) & itInstance) || obj_idx != m_objects_model->GetObjectIdByItem(item))
            return false;
    }
    return true;
}

bool ObjectList::can_split_instances()
{
    const Selection& selection = scene_selection();
    return selection.is_multiple_full_instance() || selection.is_single_full_instance();
}

bool ObjectList::has_selected_cut_object() const
{
    wxDataViewItemArray sels;
    GetSelections(sels);
    if (sels.IsEmpty())
        return false;

    for (wxDataViewItem item : sels) {
        const int obj_idx = m_objects_model->GetObjectIdByItem(item);
        // ys_FIXME: The obj_idx<size condition is a workaround for https://github.com/prusa3d/PrusaSlicer/issues/11186,
        // but not the correct fix. The deleted item probably should not be in sels in the first place.
        if (obj_idx >= 0 && obj_idx < int(m_objects->size()) && object(obj_idx)->is_cut())
            return true;
    }

    return false;
}

void ObjectList::invalidate_cut_info_for_selection()
{
    const wxDataViewItem item = GetSelection();
    if (item) {
        const int obj_idx = m_objects_model->GetObjectIdByItem(item);
        if (obj_idx >= 0)
            invalidate_cut_info_for_object(size_t(obj_idx));
    }
}

void ObjectList::invalidate_cut_info_for_object(int obj_idx)
{
    ModelObject* init_obj = object(obj_idx);
    if (!init_obj->is_cut())
        return;

    take_snapshot(_u8L("Invalidate cut info"));

    const CutObjectBase cut_id = init_obj->cut_id;
    // invalidate cut for related objects (which have the same cut_id)
    for (size_t idx = 0; idx < m_objects->size(); idx++)
        if (ModelObject* obj = object(int(idx)); obj->cut_id.is_equal(cut_id)) {
            obj->invalidate_cut();
            update_info_items(idx);
            add_volumes_to_object_in_list(idx);
        }

    update_lock_icons_for_model();
}

void ObjectList::delete_all_connectors_for_selection()
{
    const wxDataViewItem item = GetSelection();
    if (item) {
        const int obj_idx = m_objects_model->GetObjectIdByItem(item);
        if (obj_idx >= 0)
            delete_all_connectors_for_object(size_t(obj_idx));
    }
}

void ObjectList::delete_all_connectors_for_object(int obj_idx)
{
    ModelObject* init_obj = object(obj_idx);
    if (!init_obj->is_cut())
        return;

    take_snapshot(_u8L("Delete all connectors"));

    const CutObjectBase cut_id = init_obj->cut_id;
    // Delete all connectors for related objects (which have the same cut_id)
    Model& model = wxGetApp().plater()->model();
    for (int idx = int(m_objects->size()) - 1; idx >= 0; idx--)
        if (ModelObject* obj = object(idx); obj->cut_id.is_equal(cut_id)) {
            obj->delete_connectors();

            if (obj->volumes.empty() || !obj->has_solid_mesh()) {
                model.delete_object(idx);
                m_objects_model->Delete(m_objects_model->GetItemById(idx));
                continue;
            }

            update_info_items(idx);
            add_volumes_to_object_in_list(idx);
            changed_object(int(idx));
        }

    update_lock_icons_for_model();
}

bool ObjectList::can_merge_to_multipart_object() const
{
    if (has_selected_cut_object())
        return false;

    if (printer_technology() == ptSLA)
        return false;

    wxDataViewItemArray sels;
    GetSelections(sels);
    if (sels.IsEmpty())
        return false;

    // should be selected just objects
    for (wxDataViewItem item : sels)
        if (!(m_objects_model->GetItemType(item) & (itObject | itInstance)))
            return false;

    return true;
}

bool ObjectList::can_merge_to_single_object() const
{
    int obj_idx = get_selected_obj_idx();
    if (obj_idx < 0)
        return false;

    // selected object should be multipart
    return (*m_objects)[obj_idx]->volumes.size() > 1;
}

bool ObjectList::can_mesh_boolean() const
{
    int obj_idx = get_selected_obj_idx();
    if (obj_idx < 0)
        return false;

    // selected object should be multi mesh
    return (*m_objects)[obj_idx]->volumes.size() > 1 ||
           ((*m_objects)[obj_idx]->volumes.size() == 1 && (*m_objects)[obj_idx]->volumes[0]->is_splittable());
}

// NO_PARAMETERS function call means that changed object index will be determine from Selection()
void ObjectList::changed_object(const int obj_idx /* = -1*/) const
{
    wxGetApp().plater()->changed_object(obj_idx < 0 ? get_selected_obj_idx() : obj_idx);
}

void ObjectList::part_selection_changed()
{
    if (m_extruder_editor)
        m_extruder_editor->Hide();
    int obj_idx      = -1;
    int volume_id    = -1;
    m_config         = nullptr;
    wxString og_name = wxEmptyString;

    bool update_and_show_manipulations = false;
    bool update_and_show_settings      = false;
    bool update_and_show_layers        = false;

    bool enable_manipulation{true};
    bool disable_ss_manipulation{false};
    bool disable_ununiform_scale{false};

    const auto item = GetSelection();
    if (item && m_objects_model->GetItemType(item) == itInfo && m_objects_model->GetInfoItemType(item) == InfoItemType::CutConnectors) {
        og_name = _L("Cut Connectors information");

        update_and_show_manipulations = true;
        enable_manipulation           = false;
        disable_ununiform_scale       = true;
    } else if (item && (m_objects_model->GetItemType(item) & itPlate)) {
        // BBS
        // TODO: og for plate
    } else if (multiple_selection() || (item && m_objects_model->GetItemType(item) == itInstanceRoot)) {
        const Selection& selection = scene_selection();

        if (selection.is_single_full_object()) {
            og_name                       = _L("Object manipulation");
            update_and_show_manipulations = true;

            obj_idx                 = selection.get_object_idx();
            ModelObject* object     = (*m_objects)[obj_idx];
            m_config                = &object->config;
            disable_ss_manipulation = object->is_cut();
        } else {
            og_name = _L("Group manipulation");

            // don't show manipulation panel for case of all Object's parts selection
            update_and_show_manipulations = !selection.is_single_full_instance();

            if (int obj_idx = selection.get_object_idx(); obj_idx >= 0) {
                if (selection.is_any_volume() || selection.is_any_modifier())
                    enable_manipulation = !(*m_objects)[obj_idx]->is_cut();
                else // if (item && m_objects_model->GetItemType(item) == itInstanceRoot)
                    disable_ss_manipulation = (*m_objects)[obj_idx]->is_cut();
            } else {
                wxDataViewItemArray sels;
                GetSelections(sels);
                if (selection.is_single_full_object() || selection.is_multiple_full_instance()) {
                    int obj_idx             = m_objects_model->GetObjectIdByItem(sels.front());
                    disable_ss_manipulation = (*m_objects)[obj_idx]->is_cut();
                } else if (selection.is_mixed() || selection.is_multiple_full_object()) {
                    std::map<CutObjectBase, std::set<int>> cut_objects;

                    // find cut objects
                    for (auto item : sels) {
                        int                obj_idx = m_objects_model->GetObjectIdByItem(item);
                        const ModelObject* obj     = object(obj_idx);
                        if (obj && obj->is_cut()) {
                            if (cut_objects.find(obj->cut_id) == cut_objects.end())
                                cut_objects[obj->cut_id] = std::set<int>{obj_idx};
                            else
                                cut_objects.at(obj->cut_id).insert(obj_idx);
                        }
                    }

                    // check if selected cut objects are "full selected"
                    for (auto cut_object : cut_objects)
                        if (cut_object.first.check_sum() != cut_object.second.size()) {
                            disable_ss_manipulation = true;
                            break;
                        }
                    disable_ununiform_scale = !cut_objects.empty();
                }
            }
        }

        // BBS: multi config editing
        update_and_show_settings = true;
    } else {
        if (item) {
            // BBS
            const ItemType       type        = m_objects_model->GetItemType(item);
            const wxDataViewItem parent      = m_objects_model->GetParent(item);
            const ItemType       parent_type = m_objects_model->GetItemType(parent);
            obj_idx                          = m_objects_model->GetObjectIdByItem(item);

            if ((type & itObject) || type == itInfo) {
                m_config                      = &(*m_objects)[obj_idx]->config;
                update_and_show_manipulations = true;

                if (type == itInfo) {
                    InfoItemType info_type = m_objects_model->GetInfoItemType(item);
                    switch (info_type) {
                    case InfoItemType::CustomSupports:
                    // BBS: remove CustomSeam
                    // case InfoItemType::CustomSeam:
                    case InfoItemType::MmuSegmentation:
                    case InfoItemType::FuzzySkin: {
                        GLGizmosManager::EType gizmo_type = info_type == InfoItemType::CustomSupports ?
                                                                GLGizmosManager::EType::FdmSupports :
                                                                /*info_type == InfoItemType::CustomSeam ? GLGizmosManager::EType::Seam :*/
                                                                info_type == InfoItemType::FuzzySkin        ? GLGizmosManager::EType::FuzzySkin :
                                                                GLGizmosManager::EType::MmuSegmentation;
                        GLGizmosManager&       gizmos_mgr = wxGetApp().plater()->get_view3D_canvas3D()->get_gizmos_manager();
                        if (gizmos_mgr.get_current_type() != gizmo_type)
                            gizmos_mgr.open_gizmo(gizmo_type);
                        break;
                    }
                    // BBS: remove Sinking
                    // case InfoItemType::Sinking: { break; }
                    default: {
                        break;
                    }
                    }
                } else {
                    // BBS: select object to edit config
                    m_config                 = &(*m_objects)[obj_idx]->config;
                    update_and_show_settings = true;
                    disable_ss_manipulation  = (*m_objects)[obj_idx]->is_cut();
                }
            } else {
                if (type & itSettings) {
                    if (parent_type & itObject) {
                        og_name  = _L("Object Settings to modify");
                        m_config = &(*m_objects)[obj_idx]->config;
                    } else if (parent_type & itVolume) {
                        og_name   = _L("Part Settings to modify");
                        volume_id = m_objects_model->GetVolumeIdByItem(parent);
                        m_config  = &(*m_objects)[obj_idx]->volumes[volume_id]->config;
                    } else if (parent_type & itLayer) {
                        og_name  = _L("Layer range Settings to modify");
                        m_config = &get_item_config(parent);
                    }
                    update_and_show_settings = true;
                } else if (type & itVolume) {
                    og_name                       = _L("Part manipulation");
                    volume_id                     = m_objects_model->GetVolumeIdByItem(item);
                    m_config                      = &(*m_objects)[obj_idx]->volumes[volume_id]->config;
                    update_and_show_manipulations = true;
                    m_config                      = &(*m_objects)[obj_idx]->volumes[volume_id]->config;
                    update_and_show_settings      = true;

                    const ModelVolume* volume = (*m_objects)[obj_idx]->volumes[volume_id];
                    enable_manipulation = !((*m_objects)[obj_idx]->is_cut() && (volume->is_cut_connector() || volume->is_model_part()));
                } else if (type & itInstance) {
                    og_name                       = _L("Instance manipulation");
                    update_and_show_manipulations = true;

                    // fill m_config by object's values
                    m_config                = &(*m_objects)[obj_idx]->config;
                    disable_ss_manipulation = (*m_objects)[obj_idx]->is_cut();
                } else if (type & (itLayerRoot | itLayer)) {
                    og_name                  = type & itLayerRoot ? _L("Height ranges") : _L("Settings for height range");
                    update_and_show_layers   = true;
                    update_and_show_settings = true;

                    if (type & itLayer)
                        m_config = &get_item_config(item);
                }
            }
        }
    }

    m_selected_object_id = obj_idx;

    if (update_and_show_manipulations) {
        // BBS
        // wxGetApp().obj_manipul()->get_og()->set_name(" " + og_name + " ");

        if (item) {
            // wxGetApp().obj_manipul()->get_og()->set_value("object_name", m_objects_model->GetName(item));
            // BBS
            // wxGetApp().obj_manipul()->update_item_name(m_objects_model->GetName(item));
            // wxGetApp().obj_manipul()->update_warning_icon_state(get_mesh_errors_info(obj_idx, volume_id));
        }

        GLGizmosManager& gizmos_mgr = wxGetApp().plater()->canvas3D()->get_gizmos_manager();

        if (GLGizmoScale3D* scale = dynamic_cast<GLGizmoScale3D*>(gizmos_mgr.get_gizmo(GLGizmosManager::Scale)))
            scale->enable_ununiversal_scale(!disable_ununiform_scale);
    }

#if !NEW_OBJECT_SETTING
    if (update_and_show_settings)
        wxGetApp().obj_settings()->get_og()->set_name(" " + og_name + " ");
#endif

    /*if (!this->IsShown())
        update_and_show_layers = false;*/
    if (printer_technology() == ptSLA)
        update_and_show_layers = false;
    else if (update_and_show_layers) {
        ; // wxGetApp().obj_layers()->get_og()->set_name(" " + og_name + " ");
    }

    update_min_height();

    const ItemType type = m_objects_model->GetItemType(item);
    if (!(type & itLayer)) {
        wxGetApp().plater()->canvas3D()->handle_sidebar_focus_event("", false);
    }

    // if selected item is volume, update toolbar(hide the "Support" Page)
    wxPanel* atab    = wxGetApp().params_panel()->get_current_tab();
    Tab*     cur_tab = dynamic_cast<Tab*>(atab);
    wxGetApp().plater()->get_process_toolbar().on_params_panel_tab_changed(cur_tab);

    // BBS
    // wxGetApp().obj_manipul() ->UpdateAndShow(update_and_show_manipulations);
    wxGetApp().obj_settings()->UpdateAndShow(update_and_show_settings);
    wxGetApp().obj_layers()->UpdateAndShow(update_and_show_layers);
    wxGetApp().plater()->show_object_info();

    // Thawing the entire sidebar invalidates even the unchanged preset and filament controls.
    wxGetApp().sidebar().Layout();
}

// Add new SettingsItem for parent_item if it doesn't exist, or just update a digest according to new config
wxDataViewItem ObjectList::add_settings_item(wxDataViewItem parent_item, const DynamicPrintConfig* config)
{
    wxDataViewItem ret = wxDataViewItem(nullptr);

    if (!parent_item)
        return ret;

    const bool is_object_settings = m_objects_model->GetItemType(parent_item) == itObject;
    const bool is_volume_settings = m_objects_model->GetItemType(parent_item) == itVolume;
    const bool is_layer_settings  = m_objects_model->GetItemType(parent_item) == itLayer;
    if (!is_object_settings) {
        ModelVolumeType volume_type = m_objects_model->GetVolumeType(parent_item);
        if (volume_type == ModelVolumeType::NEGATIVE_VOLUME || volume_type == ModelVolumeType::SUPPORT_BLOCKER ||
            volume_type == ModelVolumeType::SUPPORT_ENFORCER)
            return ret;
    }

    SettingsFactory::Bundle cat_options = SettingsFactory::get_bundle(config, is_object_settings, is_layer_settings);
    if (is_layer_settings) {
        auto tab_object = dynamic_cast<TabPrintModel*>(wxGetApp().get_model_tab());
        auto object_cfg = tab_object->get_config();
        if (config->opt_float("layer_height") == object_cfg->opt_float("layer_height")) {
            SettingsFactory::Bundle new_cat_options;
            for (auto cat_opt : cat_options) {
                std::vector<string> temp;
                for (auto value : cat_opt.second) {
                    if (value != "layer_height")
                        temp.push_back(value);
                }
                if (!temp.empty())
                    new_cat_options[cat_opt.first] = temp;
            }
            cat_options = new_cat_options;
        }
    }

    if (cat_options.empty()) {
#if NEW_OBJECT_SETTING
        ObjectDataViewModelNode* node = static_cast<ObjectDataViewModelNode*>(parent_item.GetID());
        if (node)
            node->set_action_icon(false);
        m_objects_model->ItemChanged(parent_item);
        return parent_item;
#else
        return ret;
#endif
    }

    std::vector<std::string> categories;
    categories.reserve(cat_options.size());
    for (auto& cat : cat_options)
        categories.push_back(cat.first);

    if (m_objects_model->GetItemType(parent_item) & itInstance)
        parent_item = m_objects_model->GetObject(parent_item);

#if NEW_OBJECT_SETTING
    ObjectDataViewModelNode* node = static_cast<ObjectDataViewModelNode*>(parent_item.GetID());
    if (node)
        node->set_action_icon(true);
    m_objects_model->ItemChanged(parent_item);
    return parent_item;
#else
    ret = m_objects_model->IsSettingsItem(parent_item) ? parent_item : m_objects_model->GetSettingsItem(parent_item);

    if (!ret)
        ret = m_objects_model->AddSettingsChild(parent_item);

    m_objects_model->UpdateSettingsDigest(ret, categories);
    Expand(parent_item);

    return ret;
#endif
}

void ObjectList::update_info_items(size_t obj_idx, wxDataViewItemArray* selections /* = nullptr*/, bool added_object /* = false*/)
{
    // BBS
    if (obj_idx >= m_objects->size())
        return;

    const ModelObject* model_object = (*m_objects)[obj_idx];
    wxDataViewItem     item_obj     = m_objects_model->GetItemById(obj_idx);
   // assert(item_obj.IsOk());
    if (!item_obj.IsOk()) {
        // Boolean / rebuild 后 UI 尚未同步，跳过本次 info 更新
        return;
    }


    // Cut connectors
    {
        wxDataViewItem item        = m_objects_model->GetInfoItemByType(item_obj, InfoItemType::CutConnectors);
        bool           shows       = item.IsOk();
        bool           should_show = model_object->is_cut() && model_object->has_connectors() && model_object->volumes.size() > 1;

        if (!shows && should_show) {
            m_objects_model->AddInfoChild(item_obj, InfoItemType::CutConnectors);
            Expand(item_obj);
            if (added_object)
                wxGetApp().notification_manager()->push_updated_item_info_notification(InfoItemType::CutConnectors);
        } else if (shows && !should_show) {
            if (!selections)
                Unselect(item);
            m_objects_model->Delete(item);
            if (selections) {
                if (selections->Index(item) != wxNOT_FOUND) {
                    // If info item was deleted from the list,
                    // it's need to be deleted from selection array, if it was there
                    selections->Remove(item);
                    // Select item_obj, if info_item doesn't exist for item anymore, but was selected
                    if (selections->Index(item_obj) == wxNOT_FOUND)
                        selections->Add(item_obj);
                }
            } else
                Select(item_obj);
        }
    }

    {
        bool shows       = m_objects_model->IsSupportPainted(item_obj);
        bool should_show = printer_technology() == ptFFF &&
                           std::any_of(model_object->volumes.begin(), model_object->volumes.end(),
                                       [](const ModelVolume* mv) { return !mv->supported_facets.empty(); });
        if (shows && !should_show) {
            m_objects_model->SetSupportPaintState(false, item_obj);
        } else if (!shows && should_show) {
            m_objects_model->SetSupportPaintState(true, item_obj);
        }
    }

    {
        bool shows       = m_objects_model->IsColorPainted(item_obj);
        bool should_show = printer_technology() == ptFFF &&
                           std::any_of(model_object->volumes.begin(), model_object->volumes.end(),
                                       [](const ModelVolume* mv) { return !mv->mmu_segmentation_facets.empty(); });
        if (shows && !should_show) {
            m_objects_model->SetColorPaintState(false, item_obj);
        } else if (!shows && should_show) {
            m_objects_model->SetColorPaintState(true, item_obj);
        }
    }

    {
        bool shows       = m_objects_model->IsSinked(item_obj);
        bool should_show = printer_technology() == ptFFF && wxGetApp().plater()->canvas3D()->is_object_sinking(obj_idx);
        if (shows && !should_show) {
            m_objects_model->SetSinkState(false, item_obj);
        } else if (!shows && should_show) {
            m_objects_model->SetSinkState(true, item_obj);
        }
    }

    {
        bool shows       = this->GetColumn(colSupportPaint)->IsShown();
        bool should_show = false;
        for (ModelObject* mo : *m_objects) {
            for (ModelVolume* mv : mo->volumes) {
                if (!mv->supported_facets.empty()) {
                    should_show = true;
                    break;
                }
            }
            if (should_show)
                break;
        }

        if (shows && !should_show) {
            this->set_support_paint_hidden(true);
        } else if (!shows && should_show) {
            this->set_support_paint_hidden(false);
        }
    }

    {
        bool shows       = this->GetColumn(colColorPaint)->IsShown();
        bool should_show = false;
        for (ModelObject* mo : *m_objects) {
            for (ModelVolume* mv : mo->volumes) {
                if (!mv->mmu_segmentation_facets.empty()) {
                    should_show = true;
                    break;
                }
            }
            if (should_show)
                break;
        }

        if (shows && !should_show) {
            this->set_color_paint_hidden(true);
        } else if (!shows && should_show) {
            this->set_color_paint_hidden(false);
        }
    }

    {
        bool shows       = this->GetColumn(colSinking)->IsShown();
        bool should_show = false;
        for (int i = 0; i < m_objects->size(); ++i) {
            if (wxGetApp().plater()->canvas3D()->is_object_sinking(i)) {
                should_show = true;
                break;
            }
            if (should_show)
                break;
        }

        if (shows && !should_show) {
            this->set_sinking_hidden(true);
        } else if (!shows && should_show) {
            this->set_sinking_hidden(false);
        }
    }
}

void ObjectList::add_objects_to_list(std::vector<size_t> obj_idxs, bool call_selection_changed, bool notify_partplate, bool do_info_update)
{
#ifdef __WXOSX__
    AssociateModel(nullptr);
#endif
    for (const size_t idx : obj_idxs) {
        add_object_to_list(idx, call_selection_changed, notify_partplate, do_info_update);
    }
#ifdef __WXOSX__
    AssociateModel(m_objects_model);
#endif
}

void ObjectList::add_object_to_list(size_t obj_idx, bool call_selection_changed, bool notify_partplate, bool do_info_update)
{
    auto model_object = (*m_objects)[obj_idx];
    // BBS start add obj_idx for debug
    PartPlateList& list = wxGetApp().plater()->get_partplate_list();
    if (notify_partplate) {
        list.notify_instance_update(obj_idx, 0, true);
    }
    // int plate_idx = list.find_instance_belongs(obj_idx, 0);
    // std::string item_name_str = (boost::format("[P%1%][O%2%]%3%") % plate_idx % std::to_string(obj_idx) % model_object->name).str();
    // std::string item_name_str = (boost::format("[P%1%]%2%") % plate_idx  % model_object->name).str();
    // const wxString& item_name = from_u8(item_name_str);
    const wxString& item_name      = from_u8(model_object->name);
    // The warning icon only needs topology and repair counters. Reuse the
    // per-volume statistics instead of assembling a transformed object mesh.
    std::string     warning_bitmap = get_warning_icon_name(model_object->get_object_stl_stats());
    const auto      item           = m_objects_model->AddObject(model_object, warning_bitmap, model_object->is_cut());
    Expand(m_objects_model->GetParent(item));

    if (!do_info_update)
        return;

    update_info_items(obj_idx, nullptr, call_selection_changed);

    add_volumes_to_object_in_list(obj_idx);

    // add instances to the object, if it has those
    if (model_object->instances.size() > 1) {
        std::vector<bool> print_idicator(model_object->instances.size());
        std::vector<int>  plate_idicator(model_object->instances.size());
        for (size_t i = 0; i < model_object->instances.size(); ++i) {
            print_idicator[i] = model_object->instances[i]->printable;
            plate_idicator[i] = list.find_instance_belongs(obj_idx, i);
        }

        const wxDataViewItem object_item = m_objects_model->GetItemById(obj_idx);
        m_objects_model->AddInstanceChild(object_item, print_idicator, plate_idicator);
        Expand(m_objects_model->GetInstanceRootItem(object_item));
    } else
        m_objects_model->SetPrintableState(model_object->instances[0]->printable ? piPrintable : piUnprintable, obj_idx);

    // add settings to the object, if it has those
    add_settings_item(item, &model_object->config.get());

    // Add layers if it has
    add_layer_root_item(item);

#ifndef __WXOSX__
    if (call_selection_changed) {
        //         UnselectAll();//Add new geometry without affecting the state of existing geometry
        //         Select(item);
        //         selection_changed();
    }
#endif //__WXMSW__
}

static bool can_add_volumes_to_object(const ModelObject* object)
{
    bool can = object->volumes.size() > 1;

    if (can && object->is_cut()) {
        int no_connectors_cnt = 0;
        for (const ModelVolume* v : object->volumes)
            if (!v->is_cut_connector()) {
                if (!v->is_model_part())
                    return true;
                no_connectors_cnt++;
            }
        can = no_connectors_cnt > 1;
    }

    return can;
}

wxDataViewItemArray ObjectList::add_volumes_to_object_in_list(size_t                                  obj_idx,
                                                              std::function<bool(const ModelVolume*)> add_to_selection /* = nullptr*/)
{
    const bool is_prevent_list_events = m_prevent_list_events;
    m_prevent_list_events             = true;

    wxDataViewItem object_item = m_objects_model->GetItemById(int(obj_idx));
    m_objects_model->DeleteVolumeChildren(object_item);

    wxDataViewItemArray items;

    const ModelObject* object = (*m_objects)[obj_idx];
    // add volumes to the object
    if (can_add_volumes_to_object(object)) {
        if (object->volumes.size() > 1) {
            wxString obj_item_name = from_u8(object->name);
            if (m_objects_model->GetName(object_item) != obj_item_name)
                m_objects_model->SetName(obj_item_name, object_item);
        }

        int   volume_idx{-1};
        auto& ui_and_3d_volume_map = m_objects_model->get_ui_and_3d_volume_map();
        ui_and_3d_volume_map.clear();
        int ui_volume_idx = 0;
        for (const ModelVolume* volume : object->volumes) {
            ++volume_idx;
            if (object->is_cut() && volume->is_cut_connector())
                continue;

            const wxDataViewItem& vol_item      = m_objects_model->AddVolumeChild(object_item, from_u8(volume->name), volume->type(),
                                                                                  volume->is_text(), volume->is_svg(),
                                                                                  get_warning_icon_name(volume->mesh().stats()),
                                                                             volume->config.has("extruder") ? volume->config.extruder() : 0,
                                                                                  false);
            ui_and_3d_volume_map[ui_volume_idx] = volume_idx;
            ui_volume_idx++;
            add_settings_item(vol_item, &volume->config.get());

            if (add_to_selection && add_to_selection(volume))
                items.Add(vol_item);
        }
        Expand(object_item);
    }

    m_prevent_list_events = is_prevent_list_events;
    return items;
}

void ObjectList::delete_object_from_list()
{
    auto item = GetSelection();
    if (!item)
        return;
    if (m_objects_model->GetParent(item) == wxDataViewItem(nullptr))
        select_item([this, item]() { return m_objects_model->Delete(item); });
    else
        select_item([this, item]() { return m_objects_model->Delete(m_objects_model->GetParent(item)); });
}

void ObjectList::delete_object_from_list(const size_t obj_idx)
{
    select_item([this, obj_idx]() { return m_objects_model->Delete(m_objects_model->GetItemById(obj_idx)); });
}

void ObjectList::delete_volume_from_list(const size_t obj_idx, const size_t vol_idx)
{
    select_item([this, obj_idx, vol_idx]() { return m_objects_model->Delete(m_objects_model->GetItemByVolumeId(obj_idx, vol_idx)); });
}

void ObjectList::delete_instance_from_list(const size_t obj_idx, const size_t inst_idx)
{
    select_item([this, obj_idx, inst_idx]() { return m_objects_model->Delete(m_objects_model->GetItemByInstanceId(obj_idx, inst_idx)); });
}

void ObjectList::delete_from_model_and_list(const ItemType type, const int obj_idx, const int sub_obj_idx)
{
    if (!(type & (itObject | itVolume | itInstance)))
        return;

    // Log deletion operation
    if (obj_idx >= 0 && objects() && obj_idx < (int)objects()->size()) {
        const ModelObject* obj = (*objects())[obj_idx];
        if (type & itObject) {
            BOOST_LOG_TRIVIAL(warning) << "ObjectList::delete_from_model_and_list() - Object deletion: name='" << obj->name << "', ID=" << obj->id().id << ", volumes=" << obj->volumes.size() << ", instances=" << obj->instances.size() << ", layer_config_ranges=" << obj->layer_config_ranges.size();
        } else if (type & itVolume) {
            BOOST_LOG_TRIVIAL(warning) << "ObjectList::delete_from_model_and_list() - Volume deletion: object_name='" << obj->name << "', object_ID=" << obj->id().id << ", volume_idx=" << sub_obj_idx << ", total_volumes=" << obj->volumes.size();
        } else if (type & itInstance) {
            BOOST_LOG_TRIVIAL(warning) << "ObjectList::delete_from_model_and_list() - Instance deletion: object_name='" << obj->name << "', object_ID=" << obj->id().id << ", instance_idx=" << sub_obj_idx << ", total_instances=" << obj->instances.size();
        }
    }

    take_snapshot("Delete selected");

    if (type & itObject) {
        bool was_cut = object(obj_idx)->is_cut();
        if (del_object(obj_idx)) {
            delete_object_from_list(obj_idx);
            if (was_cut)
                update_lock_icons_for_model();
        }
    } else {
        del_subobject_from_object(obj_idx, sub_obj_idx, type);

        type == itVolume ? delete_volume_from_list(obj_idx, sub_obj_idx) : delete_instance_from_list(obj_idx, sub_obj_idx);
    }
}

void ObjectList::delete_from_model_and_list(const std::vector<ItemForDelete>& items_for_delete)
{
    if (items_for_delete.empty())
        return;

    BOOST_LOG_TRIVIAL(warning) << "ObjectList::delete_from_model_and_list() - Batch deletion: items_count=" << items_for_delete.size();

    m_prevent_list_events = true;
    // BBS
    bool need_update = false;

    std::set<size_t> modified_objects_ids;
    for (std::vector<ItemForDelete>::const_reverse_iterator item = items_for_delete.rbegin(); item != items_for_delete.rend(); ++item) {
        // Log each item being deleted
        if (item->obj_idx >= 0 && objects() && item->obj_idx < (int)objects()->size()) {
            const ModelObject* obj = (*objects())[item->obj_idx];
            if (item->type & itObject) {
                BOOST_LOG_TRIVIAL(warning) << "ObjectList::delete_from_model_and_list() - Batch object deletion: name='" << obj->name << "', ID=" << obj->id().id << ", volumes=" << obj->volumes.size() << ", instances=" << obj->instances.size() << ", layer_config_ranges=" << obj->layer_config_ranges.size();
            } else if (item->type & itVolume) {
                BOOST_LOG_TRIVIAL(warning) << "ObjectList::delete_from_model_and_list() - Batch volume deletion: object_name='" << obj->name << "', object_ID=" << obj->id().id << ", volume_idx=" << item->sub_obj_idx << ", total_volumes=" << obj->volumes.size();
            } else if (item->type & itInstance) {
                BOOST_LOG_TRIVIAL(warning) << "ObjectList::delete_from_model_and_list() - Batch instance deletion: object_name='" << obj->name << "', object_ID=" << obj->id().id << ", instance_idx=" << item->sub_obj_idx << ", total_instances=" << obj->instances.size();
            }
        }
        if (!(item->type & (itObject | itVolume | itInstance)))
            continue;
        if (item->type & itObject) {
            // refresh after del_object
            need_update              = true;
            bool refresh_immediately = false;
            bool was_cut             = object(item->obj_idx)->is_cut();
            if (!del_object(item->obj_idx, refresh_immediately))
                return;
            m_objects_model->Delete(m_objects_model->GetItemById(item->obj_idx));
            if (was_cut)
                update_lock_icons_for_model();
        } else {
            if (!del_subobject_from_object(item->obj_idx, item->sub_obj_idx, item->type))
                return; // continue;
            if (item->type & itVolume) {
                m_objects_model->Delete(m_objects_model->GetItemByVolumeId(item->obj_idx, item->sub_obj_idx));
                // BBS
#if 0
                ModelObject* obj = object(item->obj_idx);
                if (obj->volumes.size() == 1) {
                    wxDataViewItem parent = m_objects_model->GetItemById(item->obj_idx);
                    if (obj->config.has("extruder")) {
                        const wxString extruder = wxString::Format("%d", obj->config.extruder());
                        m_objects_model->SetExtruder(extruder, parent);
                    }
                    // If last volume item with warning was deleted, unmark object item
                    m_objects_model->UpdateWarningIcon(parent, get_warning_icon_name(obj->get_object_stl_stats()));
                }
#endif
                wxGetApp().plater()->canvas3D()->ensure_on_bed(item->obj_idx, printer_technology() != ptSLA);
            } else
                m_objects_model->Delete(m_objects_model->GetItemByInstanceId(item->obj_idx, item->sub_obj_idx));
        }

        modified_objects_ids.insert(static_cast<size_t>(item->obj_idx));
    }

    if (need_update) {
        wxGetApp().plater()->update();
        wxGetApp().plater()->object_list_changed();
    }

    for (size_t id : modified_objects_ids) {
        update_info_items(id);
    }

    m_prevent_list_events = true;
    part_selection_changed();
}

void ObjectList::update_lock_icons_for_model()
{
    // update the icon for cut object
    for (size_t obj_idx = 0; obj_idx < (*m_objects).size(); ++obj_idx)
        if (!(*m_objects)[obj_idx]->is_cut())
            m_objects_model->UpdateCutObjectIcon(m_objects_model->GetItemById(int(obj_idx)), false);
}

void ObjectList::delete_all_objects_from_list()
{
    m_prevent_list_events = true;
    reload_all_plates();
    m_prevent_list_events = false;
    part_selection_changed();
}

void ObjectList::increase_object_instances(const size_t obj_idx, const size_t num)
{
    select_item([this, obj_idx, num]() { return m_objects_model->AddInstanceChild(m_objects_model->GetItemById(obj_idx), num); });
    selection_changed();
}

void ObjectList::decrease_object_instances(const size_t obj_idx, const size_t num)
{
    select_item([this, obj_idx, num]() { return m_objects_model->DeleteLastInstance(m_objects_model->GetItemById(obj_idx), num); });
}

void ObjectList::unselect_objects()
{
    if (!GetSelection())
        return;

    m_prevent_list_events = true;
    UnselectAll();
    part_selection_changed();
    m_prevent_list_events = false;
}

void ObjectList::select_object_item(bool is_msr_gizmo)
{
    if (wxDataViewItem item = GetSelection()) {
        ItemType type           = m_objects_model->GetItemType(item);
        bool     is_volume_item = type == itVolume ||
                              (type == itSettings && m_objects_model->GetItemType(m_objects_model->GetParent(item)) == itVolume);
        if ((is_msr_gizmo && is_volume_item) || type == itObject)
            return;

        if (wxDataViewItem obj_item = m_objects_model->GetTopParent(item)) {
            m_prevent_list_events = true;
            UnselectAll();
            Select(obj_item);
            part_selection_changed();
            m_prevent_list_events = false;
        }
    }
}

static void update_selection(wxDataViewItemArray& sels, ObjectList::SELECTION_MODE mode, ObjectDataViewModel* model)
{
    if (mode == ObjectList::smInstance) {
        for (auto& item : sels) {
            ItemType type = model->GetItemType(item);
            if (type == itObject)
                continue;
            if (type == itInstanceRoot) {
                wxDataViewItem obj_item = model->GetParent(item);
                sels.Remove(item);
                sels.Add(obj_item);
                update_selection(sels, mode, model);
                return;
            }
            if (type == itInstance) {
                wxDataViewItemArray instances;
                model->GetChildren(model->GetParent(item), instances);
                assert(instances.Count() > 0);
                size_t selected_instances_cnt = 0;
                for (auto& inst : instances) {
                    if (sels.Index(inst) == wxNOT_FOUND)
                        break;
                    selected_instances_cnt++;
                }

                if (selected_instances_cnt == instances.Count()) {
                    wxDataViewItem obj_item = model->GetObject(item);
                    for (auto& inst : instances)
                        sels.Remove(inst);
                    sels.Add(obj_item);
                    update_selection(sels, mode, model);
                    return;
                }
            } else
                return;
        }
    }
}

void ObjectList::remove()
{
    if (GetSelectedItemsCount() == 0)
        return;

    auto delete_item = [this](wxDataViewItem item) {
        wxDataViewItem parent = m_objects_model->GetParent(item);
        ItemType       type   = m_objects_model->GetItemType(item);
        if (type & itObject)
            delete_from_model_and_list(itObject, m_objects_model->GetIdByItem(item), -1);
        else {
            if (type & (itLayer | itInstance)) {
                // In case there is just one layer or two instances and we delete it, del_subobject_item will
                // also remove the parent item. Selection should therefore pass to the top parent (object).
                wxDataViewItemArray children;
                if (m_objects_model->GetChildren(parent, children) == (type & itLayer ? 1 : 2))
                    parent = m_objects_model->GetObject(item);
            }

            del_subobject_item(item);
        }

        return parent;
    };

    wxDataViewItemArray sels;
    GetSelections(sels);

    wxDataViewItem parent = wxDataViewItem(nullptr);

    if (sels.Count() == 1)
        parent = delete_item(GetSelection());
    else {
        SELECTION_MODE sels_mode = m_selection_mode;
        UnselectAll();
        update_selection(sels, sels_mode, m_objects_model);

        Plater::TakeSnapshot snapshot = Plater::TakeSnapshot(wxGetApp().plater(), "Delete selected");

        for (auto& item : sels) {
            if (m_objects_model->InvalidItem(item)) // item can be deleted for this moment (like last 2 Instances or Volumes)
                continue;
            parent = delete_item(item);
        }
    }

    if (parent && !m_objects_model->InvalidItem(parent)) {
        select_item(parent);
        update_selections_on_canvas();
    }
}

void ObjectList::del_layer_range(const t_layer_height_range& range)
{
    const int obj_idx = get_selected_obj_idx();
    if (obj_idx < 0)
        return;

    t_layer_config_ranges& ranges = object(obj_idx)->layer_config_ranges;

    wxDataViewItem selectable_item = GetSelection();

    if (ranges.size() == 1)
        selectable_item = m_objects_model->GetParent(selectable_item);

    wxDataViewItem layer_item = m_objects_model->GetItemByLayerRange(obj_idx, range);
    del_subobject_item(layer_item);

    select_item(selectable_item);
}

static double get_min_layer_height(const int extruder_idx)
{
    const DynamicPrintConfig& config = wxGetApp().preset_bundle->printers.get_edited_preset().config;
    return config.opt_float("min_layer_height", std::max(0, extruder_idx - 1));
}

static double get_max_layer_height(const int extruder_idx)
{
    const DynamicPrintConfig& config                  = wxGetApp().preset_bundle->printers.get_edited_preset().config;
    int                       extruder_idx_zero_based = std::max(0, extruder_idx - 1);
    double                    max_layer_height        = config.opt_float("max_layer_height", extruder_idx_zero_based);

    // In case max_layer_height is set to zero, it should default to 75 % of nozzle diameter:
    if (max_layer_height < EPSILON)
        max_layer_height = 0.75 * config.opt_float("nozzle_diameter", extruder_idx_zero_based);

    return max_layer_height;
}

// When editing this function, please synchronize the conditions with can_add_new_range_after_current().
void ObjectList::add_layer_range_after_current(const t_layer_height_range current_range)
{
    const int obj_idx = get_selected_obj_idx();
    assert(obj_idx >= 0);
    if (obj_idx < 0)
        // This should not happen.
        return;

    const wxDataViewItem layers_item = GetSelection();

    auto& ranges   = object(obj_idx)->layer_config_ranges;
    auto  it_range = ranges.find(current_range);
    assert(it_range != ranges.end());
    if (it_range == ranges.end())
        // This shoudl not happen.
        return;

    auto it_next_range = it_range;
    bool changed       = false;
    if (++it_next_range == ranges.end()) {
        // Adding a new layer height range after the last one.
        // BBS: remove snapshot name "Add Height Range"
        take_snapshot("");
        changed = true;

        const t_layer_height_range new_range = {current_range.second, current_range.second + 2.};
        ranges[new_range].assign_config(get_default_layer_config(obj_idx));
        add_layer_item(new_range, layers_item);
    } else if (const std::pair<coordf_t, coordf_t>& next_range = it_next_range->first; current_range.second <= next_range.first) {
        const int layer_idx = m_objects_model->GetItemIdByLayerRange(obj_idx, next_range);
        assert(layer_idx >= 0);
        if (layer_idx >= 0) {
            if (current_range.second == next_range.first) {
                // Splitting the next layer height range to two.
                const auto     old_config = ranges.at(next_range);
                const coordf_t delta      = next_range.second - next_range.first;
                // Layer height of the current layer.
                const coordf_t old_min_layer_height = get_min_layer_height(old_config.opt_int("extruder"));
                // Layer height of the layer to be inserted.
                const coordf_t new_min_layer_height = get_min_layer_height(0);
                if (delta >= old_min_layer_height + new_min_layer_height - EPSILON) {
                    const coordf_t       middle_layer_z = (new_min_layer_height > 0.5 * delta) ?
                                                              next_range.second - new_min_layer_height :
                                                              next_range.first + std::max(old_min_layer_height, 0.5 * delta);
                    t_layer_height_range new_range      = {middle_layer_z, next_range.second};

                    // BBS: remove snapshot name "Add Height Range"
                    Plater::TakeSnapshot snapshot(wxGetApp().plater(), "");
                    changed = true;

                    // create new 2 layers instead of deleted one
                    // delete old layer

                    wxDataViewItem layer_item = m_objects_model->GetItemByLayerRange(obj_idx, next_range);
                    del_subobject_item(layer_item);

                    ranges[new_range] = old_config;
                    add_layer_item(new_range, layers_item, layer_idx);

                    new_range = {current_range.second, middle_layer_z};
                    ranges[new_range].assign_config(get_default_layer_config(obj_idx));
                    add_layer_item(new_range, layers_item, layer_idx);
                }
            } else if (next_range.first - current_range.second >= get_min_layer_height(0) - EPSILON) {
                // Filling in a gap between the current and a new layer height range with a new one.
                // BBS: remove snapshot name "Add Height Range"
                take_snapshot("");
                changed = true;

                const t_layer_height_range new_range = {current_range.second, next_range.first};
                ranges[new_range].assign_config(get_default_layer_config(obj_idx));
                add_layer_item(new_range, layers_item, layer_idx);
            }
        }
    }

    if (changed)
        changed_object(obj_idx);

    // The layer range panel is updated even if this function does not change the layer ranges, as the panel update
    // may have been postponed from the "kill focus" event of a text field, if the focus was lost for the "add layer" button.
    // select item to update layers sizer
    select_item(layers_item);
}

// Returning an empty string means that the layer could be added after the current layer.
// Otherwise an error tooltip is returned.
// When editing this function, please synchronize the conditions with add_layer_range_after_current().
wxString ObjectList::can_add_new_range_after_current(const t_layer_height_range current_range)
{
    const int obj_idx = get_selected_obj_idx();
    assert(obj_idx >= 0);
    if (obj_idx < 0)
        // This should not happen.
        return "ObjectList assert";

    auto& ranges   = object(obj_idx)->layer_config_ranges;
    auto  it_range = ranges.find(current_range);
    assert(it_range != ranges.end());
    if (it_range == ranges.end())
        // This shoudl not happen.
        return "ObjectList assert";

    auto it_next_range = it_range;
    if (++it_next_range == ranges.end())
        // Adding a layer after the last layer is always possible.
        return "";

    // BBS: remove all layer range message

    // All right, new layer height range could be inserted.
    return "";
}

void ObjectList::add_layer_item(const t_layer_height_range& range, const wxDataViewItem layers_item, const int layer_idx /* = -1*/)
{
    const int obj_idx = m_objects_model->GetObjectIdByItem(layers_item);
    if (obj_idx < 0)
        return;

    const DynamicPrintConfig& config = object(obj_idx)->layer_config_ranges[range].get();
    if (!config.has("extruder"))
        return;

    const auto layer_item = m_objects_model->AddLayersChild(layers_item, range, config.opt_int("extruder"), layer_idx);
    add_settings_item(layer_item, &config);
}

bool ObjectList::edit_layer_range(const t_layer_height_range& range, coordf_t layer_height)
{
    // Use m_selected_object_id instead of get_selected_obj_idx()
    // because of get_selected_obj_idx() return obj_idx for currently selected item.
    // But edit_layer_range(...) function can be called, when Selection in ObjectList could be changed
    const int obj_idx = m_selected_object_id;
    if (obj_idx < 0)
        return false;

    ModelConfig* config = &object(obj_idx)->layer_config_ranges[range];
    if (fabs(layer_height - config->opt_float("layer_height")) < EPSILON)
        return false;

    const int extruder_idx = config->opt_int("extruder");

    if (layer_height >= get_min_layer_height(extruder_idx) && layer_height <= get_max_layer_height(extruder_idx)) {
        config->set_key_value("layer_height", new ConfigOptionFloat(layer_height));
        changed_object(obj_idx);
        return true;
    }

    return false;
}

bool ObjectList::edit_layer_range(const t_layer_height_range& range, const t_layer_height_range& new_range, bool dont_update_ui)
{
    // Use m_selected_object_id instead of get_selected_obj_idx()
    // because of get_selected_obj_idx() return obj_idx for currently selected item.
    // But edit_layer_range(...) function can be called, when Selection in ObjectList could be changed
    const int obj_idx = m_selected_object_id;
    if (obj_idx < 0)
        return false;

    // BBS: remove snapeshot name "Edit Height Range"
    take_snapshot("");

    const ItemType sel_type = m_objects_model->GetItemType(GetSelection());

    auto& ranges = object(obj_idx)->layer_config_ranges;

    // Moving a range erases its map node and invalidates the ModelConfig*
    // retained by the Layer tab. Clear those bindings before the node moves;
    // the normal selection refresh will bind the newly inserted range again.
    if (auto* tab_layer = dynamic_cast<TabPrintLayer*>(wxGetApp().get_layer_tab()))
        tab_layer->set_layer_configs({});

    {
        ModelConfig config = std::move(ranges[range]);
        ranges.erase(range);
        ranges[new_range] = std::move(config);
    }

    changed_object(obj_idx);

    wxDataViewItem root_item = m_objects_model->GetLayerRootItem(m_objects_model->GetItemById(obj_idx));
    // To avoid update selection after deleting of a selected item (under GTK)
    // set m_prevent_list_events to true
    m_prevent_list_events = true;
    m_objects_model->DeleteChildren(root_item);

    if (root_item.IsOk()) {
        // create Layer item(s) according to the layer_config_ranges
        for (const auto& r : ranges)
            add_layer_item(r.first, root_item);
    }

    // if this function was invoked from wxEVT_CHANGE_SELECTION selected item could be other than itLayer or itLayerRoot
    if (!dont_update_ui && (sel_type & (itLayer | itLayerRoot)))
        select_item(sel_type & itLayer ? m_objects_model->GetItemByLayerRange(obj_idx, new_range) : root_item);

    Expand(root_item);

    m_prevent_list_events = false;
    return true;
}

void ObjectList::init()
{
    m_objects_model->Init();
    m_objects = &wxGetApp().model().objects;
}

bool ObjectList::multiple_selection() const { return GetSelectedItemsCount() > 1; }

bool ObjectList::is_selected(const ItemType type) const
{
    const wxDataViewItem& item = GetSelection();
    if (item)
        return m_objects_model->GetItemType(item) == type;

    return false;
}

bool ObjectList::is_connectors_item_selected() const
{
    const wxDataViewItem& item = GetSelection();
    if (item)
        return m_objects_model->GetItemType(item) == itInfo && m_objects_model->GetInfoItemType(item) == InfoItemType::CutConnectors;

    return false;
}

bool ObjectList::is_connectors_item_selected(const wxDataViewItemArray& sels) const
{
    for (auto item : sels)
        if (m_objects_model->GetItemType(item) == itInfo && m_objects_model->GetInfoItemType(item) == InfoItemType::CutConnectors)
            return true;

    return false;
}

int ObjectList::get_selected_layers_range_idx() const
{
    const wxDataViewItem& item = GetSelection();
    if (!item)
        return -1;

    const ItemType type = m_objects_model->GetItemType(item);
    if (type & itSettings && m_objects_model->GetItemType(m_objects_model->GetParent(item)) != itLayer)
        return -1;

    return m_objects_model->GetLayerIdByItem(type & itLayer ? item : m_objects_model->GetParent(item));
}

void ObjectList::update_selections()
{
    const Selection&    selection = scene_selection();
    wxDataViewItemArray sels;
    wxDataViewItemArray previous_selection;
    GetSelections(previous_selection);

#if 0
    if (m_selection_mode == smUndef) {
        PartPlate* pp = wxGetApp().plater()->get_partplate_list().get_selected_plate();
        assert(pp != nullptr);
        wxDataViewItem sel_plate = m_objects_model->GetItemByPlateId(pp->get_index());
        sels.Add(sel_plate);
        select_items(sels);

        // Scroll selected Item in the middle of an object list
        ensure_current_item_visible();
        return;
    }
#endif

    if ((m_selection_mode & (smSettings | smLayer | smLayerRoot | smVolume)) == 0)
        m_selection_mode = smInstance;

    // We doesn't update selection if itSettings | itLayerRoot | itLayer Item for the current object/part is selected
    if (GetSelectedItemsCount() == 1 && m_objects_model->GetItemType(GetSelection()) & (itSettings | itLayerRoot | itLayer)) {
        const auto item = GetSelection();
        if (selection.is_single_full_object()) {
            if (m_objects_model->GetItemType(m_objects_model->GetParent(item)) & itObject &&
                m_objects_model->GetObjectIdByItem(item) == selection.get_object_idx())
                return;
            sels.Add(m_objects_model->GetItemById(selection.get_object_idx()));
        } else if (selection.is_single_volume() || selection.is_any_modifier()) {
            const auto gl_vol = selection.get_first_volume();
            if (m_objects_model->GetVolumeIdByItem(m_objects_model->GetParent(item)) == gl_vol->volume_idx())
                return;
        }
        // but if there is selected only one of several instances by context menu,
        // then select this instance in ObjectList
        else if (selection.is_single_full_instance())
            sels.Add(m_objects_model->GetItemByInstanceId(selection.get_object_idx(), selection.get_instance_idx()));
        // Can be the case, when we have selected itSettings | itLayerRoot | itLayer in the ObjectList and selected object/instance in the
        // Scene and then select some object/instance in 3DScene using Ctrt+left click
        else {
            // Unselect all items in ObjectList
            m_last_selected_item  = wxDataViewItem(nullptr);
            m_prevent_list_events = true;
            UnselectAll();
            m_prevent_list_events = false;
            // call this function again to update selection from the canvas
            update_selections();
            return;
        }
    } else if (selection.is_single_full_object() || selection.is_multiple_full_object()) {
        const Selection::ObjectIdxsToInstanceIdxsMap& objects_content = selection.get_content();
        // it's impossible to select Settings, Layer or LayerRoot for several objects
        if (!selection.is_multiple_full_object() && (m_selection_mode & (smSettings | smLayer | smLayerRoot))) {
            auto           obj_idx  = objects_content.begin()->first;
            wxDataViewItem obj_item = m_objects_model->GetItemById(obj_idx);
            if (m_selection_mode & smSettings) {
                if (m_selected_layers_range_idx < 0)
                    sels.Add(m_objects_model->GetSettingsItem(obj_item));
                else
                    sels.Add(m_objects_model->GetSettingsItem(m_objects_model->GetItemByLayerId(obj_idx, m_selected_layers_range_idx)));
            } else if (m_selection_mode & smLayerRoot)
                sels.Add(m_objects_model->GetLayerRootItem(obj_item));
            else if (m_selection_mode & smLayer) {
                if (m_selected_layers_range_idx >= 0)
                    sels.Add(m_objects_model->GetItemByLayerId(obj_idx, m_selected_layers_range_idx));
                else
                    sels.Add(obj_item);
            }
        } else {
            for (const auto& object : objects_content) {
                if (object.second.size() == 1) // object with 1 instance
                    sels.Add(m_objects_model->GetItemById(object.first));
                else if (object.second.size() > 1) // object with several instances
                {
                    wxDataViewItemArray current_sels;
                    GetSelections(current_sels);
                    const wxDataViewItem frst_inst_item = m_objects_model->GetItemByInstanceId(object.first, 0);

                    bool root_is_selected = false;
                    for (const auto& item : current_sels)
                        if (item == m_objects_model->GetParent(frst_inst_item) || item == m_objects_model->GetObject(frst_inst_item)) {
                            root_is_selected = true;
                            sels.Add(item);
                            break;
                        }
                    if (root_is_selected)
                        continue;

                    const Selection::InstanceIdxsList& instances = object.second;
                    for (const auto& inst : instances)
                        sels.Add(m_objects_model->GetItemByInstanceId(object.first, inst));
                }
            }
        }
    } else if (selection.is_any_volume() || selection.is_any_modifier()) {
        if (m_selection_mode & smSettings) {
            const auto gl_vol = selection.get_first_volume();
            if (gl_vol->volume_idx() >= 0) {
                // Only add GLVolumes with non-negative volume_ids. GLVolumes with negative volume ids
                // are not associated with ModelVolumes, but they are temporarily generated by the backend
                // (for example, SLA supports or SLA pad).
                wxDataViewItem vol_item = m_objects_model->GetItemByVolumeId(gl_vol->object_idx(), gl_vol->volume_idx());
                sels.Add(m_objects_model->GetSettingsItem(vol_item));
            }
        } else {
            for (auto idx : selection.get_volume_idxs()) {
                const auto gl_vol = selection.get_volume(idx);
                if (gl_vol->volume_idx() >= 0) {
                    // Only add GLVolumes with non-negative volume_ids. GLVolumes with negative volume ids
                    // are not associated with ModelVolumes, but they are temporarily generated by the backend
                    // (for example, SLA supports or SLA pad).
                    int obj_idx = gl_vol->object_idx();
                    int vol_idx = gl_vol->volume_idx();
                    assert(obj_idx >= 0 && vol_idx >= 0);
                    // Defensive bounds check: after arrange/reload, GLVolume indices may be stale
                    if (obj_idx >= (int)m_objects->size())
                        continue;
                    if (vol_idx >= (int)object(obj_idx)->volumes.size())
                        continue;
                    if (object(obj_idx)->volumes[vol_idx]->is_cut_connector())
                        sels.Add(m_objects_model->GetInfoItemByType(m_objects_model->GetItemById(obj_idx), InfoItemType::CutConnectors));
                    else {
                        vol_idx = m_objects_model->get_real_volume_index_in_ui(vol_idx);
                        sels.Add(m_objects_model->GetItemByVolumeId(obj_idx, vol_idx));
                    }
                }
            }
            m_selection_mode = smVolume;
        }
    } else if (selection.is_single_full_instance() || selection.is_multiple_full_instance()) {
        for (auto idx : selection.get_instance_idxs()) {
            sels.Add(m_objects_model->GetItemByInstanceId(selection.get_object_idx(), idx));
        }
    } else if (selection.is_mixed()) {
        const Selection::ObjectIdxsToInstanceIdxsMap& objects_content_list = selection.get_content();

        for (auto idx : selection.get_volume_idxs()) {
            const auto  gl_vol      = selection.get_volume(idx);
            const auto& glv_obj_idx = gl_vol->object_idx();
            const auto& glv_ins_idx = gl_vol->instance_idx();

            // Defensive bounds check: GLVolume indices may be stale after arrange/reload
            if (glv_obj_idx < 0 || glv_obj_idx >= (int)m_objects->size())
                continue;

            bool is_selected = false;

            for (auto obj_ins : objects_content_list) {
                if (obj_ins.first == glv_obj_idx) {
                    if (obj_ins.second.find(glv_ins_idx) != obj_ins.second.end() &&
                        !selection.is_from_single_instance()) // a case when volumes of different types are selected
                    {
                        if (glv_ins_idx == 0 && (*m_objects)[glv_obj_idx]->instances.size() == 1)
                            sels.Add(m_objects_model->GetItemById(glv_obj_idx));
                        else
                            sels.Add(m_objects_model->GetItemByInstanceId(glv_obj_idx, glv_ins_idx));

                        is_selected = true;
                        break;
                    }
                }
            }

            if (is_selected)
                continue;

            const auto& glv_vol_idx = gl_vol->volume_idx();
            if (glv_vol_idx >= 0 && glv_vol_idx < (int)(*m_objects)[glv_obj_idx]->volumes.size() &&
                glv_vol_idx == 0 && (*m_objects)[glv_obj_idx]->volumes.size() == 1)
                sels.Add(m_objects_model->GetItemById(glv_obj_idx));
            else
                sels.Add(m_objects_model->GetItemByVolumeId(glv_obj_idx, glv_vol_idx));
        }
    }

    // If scene selection is empty, sync selected plate into object list selection.
    if (sels.empty()) {
        if (PartPlate* pp = wxGetApp().plater()->get_partplate_list().get_selected_plate(); pp != nullptr) {
            wxDataViewItem sel_plate = m_objects_model->GetItemByPlateId(pp->get_index());
            if (sel_plate.IsOk())
                sels.Add(sel_plate);
        }
    }

    if (sels.size() == 0 || m_selection_mode & smSettings)
        m_selection_mode = smUndef;

    if (fix_cut_selection(sels) || is_connectors_item_selected(sels)) {
        m_prevent_list_events = true;

        // If some part is selected, unselect all items except of selected parts of the current object
        UnselectAll();
        SetSelections(sels);

        m_prevent_list_events = false;

        // update object selection on Plater
        if (!m_prevent_canvas_selection_update)
            update_selections_on_canvas();

        // to update the toolbar and info sizer
        if (!GetSelection() || m_objects_model->GetItemType(GetSelection()) == itObject || is_connectors_item_selected()) {
            auto event = SimpleEvent(EVT_OBJ_LIST_OBJECT_SELECT);
            event.SetEventObject(this);
            wxPostEvent(this, event);
        }
        part_selection_changed();
    } else {
        select_items(sels);

        // Scroll selected Item in the middle of an object list
        ensure_current_item_visible();
    }

    wxDataViewItemArray current_selection;
    GetSelections(current_selection);
    if (!std::is_permutation(previous_selection.begin(), previous_selection.end(),
                            current_selection.begin(), current_selection.end()))
        request_scroll_to_node_imgui(sels.empty() ? nullptr : static_cast<ObjectDataViewModelNode*>(sels.back().GetID()));
}

void ObjectList::update_selections_on_canvas()
{
    auto        canvas_type = wxGetApp().plater()->get_current_canvas3D()->get_canvas_type();
    GLCanvas3D* canvas      = canvas_type == GLCanvas3D::ECanvasType::CanvasAssembleView ? wxGetApp().plater()->get_current_canvas3D() :
                                                                                           wxGetApp().plater()->get_view3D_canvas3D();
    Selection&  selection   = canvas->get_selection();

    const int sel_cnt = GetSelectedItemsCount();
    if (sel_cnt == 0) {
        selection.remove_all();
        if (canvas_type != GLCanvas3D::ECanvasType::CanvasPreview)
            wxGetApp().plater()->get_current_canvas3D()->update_gizmos_on_off_state();
        return;
    }

    std::vector<unsigned int> volume_idxs;
    Selection::EMode          mode             = Selection::Volume;
    bool                      single_selection = sel_cnt == 1;
    auto add_to_selection = [this, &volume_idxs, &single_selection](const wxDataViewItem& item, const Selection& selection,
                                                                    int instance_idx, Selection::EMode& mode) {
        const ItemType& type    = m_objects_model->GetItemType(item);
        const int       obj_idx = m_objects_model->GetObjectIdByItem(item);

        if (type == itVolume) {
            int vol_idx                    = m_objects_model->GetVolumeIdByItem(item);
            vol_idx                        = m_objects_model->get_real_volume_index_in_3d(vol_idx);
            std::vector<unsigned int> idxs = selection.get_volume_idxs_from_volume(obj_idx, std::max(instance_idx, 0), vol_idx);
            volume_idxs.insert(volume_idxs.end(), idxs.begin(), idxs.end());
        } else if (type == itInstance) {
            const int inst_idx             = m_objects_model->GetInstanceIdByItem(item);
            mode                           = Selection::Instance;
            std::vector<unsigned int> idxs = selection.get_volume_idxs_from_instance(obj_idx, inst_idx);
            volume_idxs.insert(volume_idxs.end(), idxs.begin(), idxs.end());
        } else if (type == itInfo) {
            if (m_objects_model->GetInfoItemType(item) == InfoItemType::CutConnectors) {
                mode = Selection::Volume;

                // When selecting CutConnectors info item, select all object volumes, which are marked as a connector
                const ModelObject* obj = object(obj_idx);
                for (unsigned int vol_idx = 0; vol_idx < obj->volumes.size(); vol_idx++)
                    if (obj->volumes[vol_idx]->is_cut_connector()) {
                        std::vector<unsigned int> idxs = selection.get_volume_idxs_from_volume(obj_idx, std::max(instance_idx, 0), vol_idx);
                        volume_idxs.insert(volume_idxs.end(), idxs.begin(), idxs.end());
                    }
            } else {
                // When selecting an info item, select one instance of the
                // respective object - a gizmo may want to be opened.
                int inst_idx      = selection.get_instance_idx();
                int scene_obj_idx = selection.get_object_idx();
                mode              = Selection::Instance;
                // select first instance, unless an instance of the object is already selected
                if (scene_obj_idx == -1 || inst_idx == -1 || scene_obj_idx != obj_idx)
                    inst_idx = 0;
                std::vector<unsigned int> idxs = selection.get_volume_idxs_from_instance(obj_idx, inst_idx);
                volume_idxs.insert(volume_idxs.end(), idxs.begin(), idxs.end());
            }
        } else {
            mode = Selection::Instance;
            single_selection &= (obj_idx != selection.get_object_idx());
            std::vector<unsigned int> idxs = selection.get_volume_idxs_from_object(obj_idx);
            volume_idxs.insert(volume_idxs.end(), idxs.begin(), idxs.end());
        }
    };

    // stores current instance idx before to clear the selection
    int instance_idx = selection.get_instance_idx();

    if (sel_cnt == 1) {
        wxDataViewItem item = GetSelection();
        if (m_objects_model->GetInfoItemType(item) == InfoItemType::CutConnectors)
            selection.remove_all();

        if (m_objects_model->GetItemType(item) & (itSettings | itInstanceRoot | itLayerRoot | itLayer))
            add_to_selection(m_objects_model->GetParent(item), selection, instance_idx, mode);
        else
            add_to_selection(item, selection, instance_idx, mode);
    } else {
        wxDataViewItemArray sels;
        GetSelections(sels);

        // clear selection before adding new elements
        selection.clear(); // OR remove_all()?

        for (auto item : sels) {
            add_to_selection(item, selection, instance_idx, mode);
        }
    }

    if (selection.contains_all_volumes(volume_idxs)) {
        // remove
        volume_idxs = selection.get_missing_volume_idxs_from(volume_idxs);
        if (volume_idxs.size() > 0) {
            Plater::TakeSnapshot snapshot(wxGetApp().plater(), "Remove selected from list", UndoRedo::SnapshotType::Selection);
            selection.remove_volumes(mode, volume_idxs);
        }
    } else {
        // add
        // to avoid lost of some volumes in selection
        // check non-selected volumes only if selection mode wasn't changed
        // OR there is no single selection
        if (selection.get_mode() == mode || !single_selection)
            volume_idxs = selection.get_unselected_volume_idxs_from(volume_idxs);
        Plater::TakeSnapshot snapshot(wxGetApp().plater(), "Add selected to list", UndoRedo::SnapshotType::Selection);
        selection.add_volumes(mode, volume_idxs, single_selection);
    }

    if (canvas_type != GLCanvas3D::ECanvasType::CanvasPreview)
        wxGetApp().plater()->get_current_canvas3D()->on_object_list_selected();
    wxGetApp().plater()->canvas3D()->render();
}

void ObjectList::select_item(const wxDataViewItem& item)
{
    if (!item.IsOk()) {
        return;
    }

    m_prevent_list_events = true;

    UnselectAll();
    Select(item);
    part_selection_changed();

    m_prevent_list_events = false;
}

void ObjectList::select_item(std::function<wxDataViewItem()> get_item)
{
    if (!get_item)
        return;

    m_prevent_list_events = true;

    wxDataViewItem item = get_item();
    if (item.IsOk()) {
        UnselectAll();
        Select(item);
        part_selection_changed();
    }

    m_prevent_list_events = false;
}

// BBS
void ObjectList::select_item(const ObjectVolumeID& ov_id)
{
    std::vector<ObjectVolumeID> ov_ids;
    ov_ids.push_back(ov_id);
    select_items(ov_ids);
}

void ObjectList::select_items(const std::vector<ObjectVolumeID>& ov_ids)
{
    ModelObjectPtrs& objects = wxGetApp().model().objects;

    wxDataViewItemArray sel_items;
    for (auto ov_id : ov_ids) {
        if (ov_id.object == nullptr)
            continue;

        ModelObject* mo = ov_id.object;
        ModelVolume* mv = ov_id.volume;

        wxDataViewItem obj_item = m_objects_model->GetObjectItem(mo);
        if (mv != nullptr) {
            size_t vol_idx;
            for (vol_idx = 0; vol_idx < mo->volumes.size(); vol_idx++) {
                if (mo->volumes[vol_idx] == mv)
                    break;
            }
            assert(vol_idx < mo->volumes.size());

            wxDataViewItem vol_item = m_objects_model->GetVolumeItem(obj_item, vol_idx);
            if (vol_item.GetID() != nullptr) {
                sel_items.push_back(vol_item);
            } else {
                sel_items.push_back(obj_item);
            }
        } else {
            sel_items.push_back(obj_item);
        }
    }

    select_items(sel_items);
    selection_changed();
}

void ObjectList::select_items(const wxDataViewItemArray& sels)
{
    m_prevent_list_events = true;
    m_last_selected_item  = sels.empty() ? wxDataViewItem(nullptr) : sels.back();

    UnselectAll();

    if (!sels.empty()) {
        SetSelections(sels);
    } else {
        int curr_plate_idx = wxGetApp().plater()->get_partplate_list().get_curr_plate_index();
        on_plate_selected(curr_plate_idx);
    }

    part_selection_changed();

    m_prevent_list_events = false;
}

void ObjectList::select_all()
{
    SelectAll();
    selection_changed();
}

void ObjectList::select_item_all_children()
{
    wxDataViewItemArray sels;

    // There is no selection before OR some object is selected   =>  select all objects
    if (!GetSelection() || m_objects_model->GetItemType(GetSelection()) == itObject) {
        for (size_t i = 0; i < m_objects->size(); i++)
            sels.Add(m_objects_model->GetItemById(i));
        m_selection_mode = smInstance;
    } else {
        const auto     item      = GetSelection();
        const ItemType item_type = m_objects_model->GetItemType(item);
        // Some volume/layer/instance is selected    =>  select all volumes/layers/instances inside the current object
        if (item_type & (itVolume | itInstance | itLayer))
            m_objects_model->GetChildren(m_objects_model->GetParent(item), sels);

        m_selection_mode = item_type & itVolume ? smVolume : item_type & itLayer ? smLayer : smInstance;
    }

    SetSelections(sels);
    selection_changed();
}

// update selection mode for non-multiple selection
void ObjectList::update_selection_mode()
{
    m_selected_layers_range_idx = -1;
    // All items are unselected
    if (!GetSelection()) {
        m_last_selected_item = wxDataViewItem(nullptr);
        m_selection_mode     = smUndef;
        return;
    }

    const ItemType type = m_objects_model->GetItemType(GetSelection());
    m_selection_mode    = type & itSettings ? smUndef : type & itLayer ? smLayer : type & itVolume ? smVolume : smInstance;
}

// check last selected item. If is it possible to select it
bool ObjectList::check_last_selection(wxString& msg_str)
{
    if (!m_last_selected_item)
        return true;

    const bool is_shift_pressed = wxGetKeyState(WXK_SHIFT);

    /* We can't mix Volumes, Layers and Objects/Instances.
     * So, show information about it
     */
    const ItemType type = m_objects_model->GetItemType(m_last_selected_item);

    // check a case of a selection of the same type items from different Objects
    auto impossible_multi_selection = [type, this](const ItemType item_type, const SELECTION_MODE selection_mode) {
        if (!(type & item_type && m_selection_mode & selection_mode))
            return false;

        wxDataViewItemArray sels;
        GetSelections(sels);
        for (const auto& sel : sels)
            if (sel != m_last_selected_item && m_objects_model->GetObject(sel) != m_objects_model->GetObject(m_last_selected_item))
                return true;

        return false;
    };

    if (impossible_multi_selection(itVolume, smVolume) || impossible_multi_selection(itLayer, smLayer) || type & itSettings ||
        (type & itVolume && !(m_selection_mode & smVolume)) || (type & itLayer && !(m_selection_mode & smLayer)) ||
        (type & itInstance && !(m_selection_mode & smInstance))) {
        // Inform user why selection isn't completed
        // BBS: change "Object or Instance" to "Object"
        const wxString item_type = m_selection_mode & smInstance ? _(L("Object")) :
                                   m_selection_mode & smVolume   ? _(L("Part")) :
                                                                   _(L("Layer"));

        if (m_selection_mode == smInstance) {
            msg_str = wxString::Format(_(L("Selection conflicts")) + "\n\n" +
                                       _(L("If first selected item is an object, the second one should also be object.")) + "\n");
        } else {
            msg_str = wxString::Format(_(L("Selection conflicts")) + "\n\n" +
                                       _(L("If first selected item is a part, the second one should be part in the same object.")) + "\n");
        }

        // Unselect last selected item, if selection is without SHIFT
        if (!is_shift_pressed) {
            Unselect(m_last_selected_item);
            show_info(wxGetApp().plater(), msg_str, _(L("Info")));
        }

        return is_shift_pressed;
    }

    return true;
}

void ObjectList::fix_multiselection_conflicts()
{
    if (GetSelectedItemsCount() <= 1) {
        update_selection_mode();
        return;
    }

    wxString msg_string;
    if (!check_last_selection(msg_string))
        return;

    m_prevent_list_events = true;

    wxDataViewItemArray sels;
    GetSelections(sels);

    if (m_selection_mode & (smVolume | smLayer)) {
        // identify correct parent of the initial selected item
        const wxDataViewItem& parent = m_objects_model->GetParent(m_last_selected_item == sels.front() ? sels.back() : sels.front());

        sels.clear();
        wxDataViewItemArray children; // selected volumes from current parent
        m_objects_model->GetChildren(parent, children);

        const ItemType item_type = m_selection_mode & smVolume ? itVolume : itLayer;

        for (const auto& child : children)
            if (IsSelected(child) && m_objects_model->GetItemType(child) & item_type)
                sels.Add(child);

        // If some part is selected, unselect all items except of selected parts of the current object
        UnselectAll();
        SetSelections(sels);
    } else {
        for (const auto& item : sels) {
            if (!IsSelected(item)) // if this item is unselected now (from previous actions)
                continue;

            if (m_objects_model->GetItemType(item) & itSettings) {
                Unselect(item);
                continue;
            }

            const wxDataViewItem& parent = m_objects_model->GetParent(item);
            if (parent != wxDataViewItem(nullptr) && IsSelected(parent))
                Unselect(parent);
            else {
                wxDataViewItemArray unsels;
                m_objects_model->GetAllChildren(item, unsels);
                for (const auto& unsel_item : unsels)
                    Unselect(unsel_item);
            }

            if (m_objects_model->GetItemType(item) & itVolume)
                Unselect(item);

            m_selection_mode = smInstance;
        }
    }

    if (!msg_string.IsEmpty())
        show_info(wxGetApp().plater(), msg_string, _(L("Info")));

    if (!IsSelected(m_last_selected_item))
        m_last_selected_item = wxDataViewItem(nullptr);

    m_prevent_list_events = false;
}

void ObjectList::fix_cut_selection()
{
    wxDataViewItemArray sels;
    GetSelections(sels);
    if (fix_cut_selection(sels)) {
        m_prevent_list_events = true;

        // If some part is selected, unselect all items except of selected parts of the current object
        UnselectAll();
        SetSelections(sels);

        m_prevent_list_events = false;
    }
}

bool ObjectList::fix_cut_selection(wxDataViewItemArray& sels)
{
    if (wxGetApp().plater()->canvas3D()->get_gizmos_manager().get_current_type() == GLGizmosManager::Scale) {
        for (const auto& item : sels) {
            if (m_objects_model->GetItemType(item) & (itInstance | itObject) ||
                (m_objects_model->GetItemType(item) & itSettings &&
                 m_objects_model->GetItemType(m_objects_model->GetParent(item)) & itObject)) {
                bool is_instance_selection = m_objects_model->GetItemType(item) & itInstance;

                int object_idx = m_objects_model->GetObjectIdByItem(item);
                int inst_idx   = is_instance_selection ? m_objects_model->GetInstanceIdByItem(item) : 0;

                if (auto obj = object(object_idx); obj->is_cut()) {
                    sels.Clear();

                    auto cut_id = obj->cut_id;

                    int objects_cnt = int((*m_objects).size());
                    for (int obj_idx = 0; obj_idx < objects_cnt; ++obj_idx) {
                        auto object = (*m_objects)[obj_idx];
                        if (object->is_cut() && object->cut_id.has_same_id(cut_id))
                            sels.Add(is_instance_selection ? m_objects_model->GetItemByInstanceId(obj_idx, inst_idx) :
                                                             m_objects_model->GetItemById(obj_idx));
                    }
                    return true;
                }
            }
        }
    }
    return false;
}

ModelVolume* ObjectList::get_selected_model_volume()
{
    wxDataViewItem item = GetSelection();
    if (!item)
        return nullptr;
    if (m_objects_model->GetItemType(item) != itVolume) {
        if (m_objects_model->GetItemType(m_objects_model->GetParent(item)) == itVolume)
            item = m_objects_model->GetParent(item);
        else
            return nullptr;
    }

    const auto vol_idx = m_objects_model->GetVolumeIdByItem(item);
    const auto obj_idx = get_selected_obj_idx();
    if (vol_idx < 0 || obj_idx < 0)
        return nullptr;

    return (*m_objects)[obj_idx]->volumes[vol_idx];
}

bool ObjectList::can_change_part_type()
{
    ModelVolume* volume = get_selected_model_volume();
    if (!volume)
        return false;

    const int obj_idx = get_selected_obj_idx();
    if (obj_idx < 0)
        return false;

    const ModelVolumeType type = volume->type();
    if (type == ModelVolumeType::MODEL_PART) {
        int model_part_cnt = 0;
        for (auto vol : (*m_objects)[obj_idx]->volumes) {
            if (vol->type() == ModelVolumeType::MODEL_PART)
                ++model_part_cnt;
        }

        if (model_part_cnt == 1) {
            // Slic3r::GUI::show_error(nullptr, _(L("The type of the last solid object part is not to be changed.")));
            return false;
        }
    }

    return true;
}

void ObjectList::do_change_part_type(ModelVolumeType new_type)
{
    ModelVolume* volume = get_selected_model_volume();
    if (!volume)
        return;

    const int obj_idx = get_selected_obj_idx();
    if (obj_idx < 0)
        return;

    const ModelVolumeType type = volume->type();
    if (new_type == type || new_type == ModelVolumeType::INVALID)
        return;

    take_snapshot("Change part type");

    volume->set_type(new_type);
    wxDataViewItemArray sel = reorder_volumes_and_get_selection(obj_idx, [volume](const ModelVolume* vol) { return vol == volume; });
    if (!sel.IsEmpty())
        select_item(sel.front());
}

void ObjectList::change_part_type()
{
    ModelVolume* volume = get_selected_model_volume();
    if (!volume)
        return;

    const int obj_idx = get_selected_obj_idx();
    if (obj_idx < 0)
        return;

    const ModelVolumeType type = volume->type();
    if (type == ModelVolumeType::MODEL_PART) {
        int model_part_cnt = 0;
        for (auto vol : (*m_objects)[obj_idx]->volumes) {
            if (vol->type() == ModelVolumeType::MODEL_PART)
                ++model_part_cnt;
        }

        if (model_part_cnt == 1) {
            Slic3r::GUI::show_error(nullptr, _(L("The type of the last solid object part is not to be changed.")));
            return;
        }
    }

    // ORCA: Fix crash when changing type of svg / text modifier
    wxArrayString names;
    names.Add(_L("Part"));
    names.Add(_L("Negative Part"));
    names.Add(_L("Modifier"));
    if (!volume->is_svg() && !volume->is_text()) {
        names.Add(_L("Support Blocker"));
        names.Add(_L("Support Enforcer"));
    }

    SingleChoiceDialog dlg(_L("Type:"), _L("Choose part type"), names, int(type));
    auto               new_type = ModelVolumeType(dlg.GetSingleChoiceIndex());

    if (new_type == type || new_type == ModelVolumeType::INVALID)
        return;

    take_snapshot("Change part type");

    volume->set_type(new_type);
    wxDataViewItemArray sel = reorder_volumes_and_get_selection(obj_idx, [volume](const ModelVolume* vol) { return vol == volume; });
    if (!sel.IsEmpty())
        select_item(sel.front());
}

void ObjectList::last_volume_is_deleted(const int obj_idx)
{
    // BBS: object (obj_idx calc in obj list) is already removed from m_objects in Plater::priv::remove().
#if 0
    if (obj_idx < 0 || size_t(obj_idx) >= m_objects->size() || (*m_objects)[obj_idx]->volumes.size() != 1)
        return;

    auto volume = (*m_objects)[obj_idx]->volumes.front();

    // clear volume's config values
    volume->config.reset();

    // set a default extruder value, since user can't add it manually
    // BBS
    volume->config.set_key_value("extruder", new ConfigOptionInt(1));
#endif
}

void ObjectList::update_and_show_object_settings_item()
{
    // const wxDataViewItem item = GetSelection();
    // if (!item) return;

    // const wxDataViewItem& obj_item = m_objects_model->IsSettingsItem(item) ? m_objects_model->GetParent(item) : item;
    // select_item([this, obj_item](){ return add_settings_item(obj_item, &get_item_config(obj_item).get()); });
    part_selection_changed();
}

// Update settings item for item had it
void ObjectList::update_settings_item_and_selection(wxDataViewItem item, wxDataViewItemArray& selections)
{
    const wxDataViewItem old_settings_item = m_objects_model->GetSettingsItem(item);
    const wxDataViewItem new_settings_item = add_settings_item(item, &get_item_config(item).get());

    if (!new_settings_item && old_settings_item)
        m_objects_model->Delete(old_settings_item);

    // if ols settings item was is selected area
    if (selections.Index(old_settings_item) != wxNOT_FOUND) {
        // If settings item was just updated
        if (old_settings_item == new_settings_item) {
            Sidebar& panel = wxGetApp().sidebar();
            panel.Freeze();

            // update settings list
            wxGetApp().obj_settings()->UpdateAndShow(true);

            panel.Layout();
            panel.Thaw();
        } else
        // If settings item was deleted from the list,
        // it's need to be deleted from selection array, if it was there
        {
            selections.Remove(old_settings_item);

            // Select item, if settings_item doesn't exist for item anymore, but was selected
            if (selections.Index(item) == wxNOT_FOUND) {
                selections.Add(item);
                select_item(item); // to correct update of the SettingsList and ManipulationPanel sizers
            }
        }
    }
}

void ObjectList::update_object_list_by_printer_technology()
{
    m_prevent_canvas_selection_update = true;
    wxDataViewItemArray sel;
    GetSelections(sel); // stash selection

    wxDataViewItemArray object_items;
    m_objects_model->GetChildren(wxDataViewItem(nullptr), object_items);

    for (auto& object_item : object_items) {
        // update custom supports info
        update_info_items(m_objects_model->GetObjectIdByItem(object_item), &sel);

        // Update Settings Item for object
        update_settings_item_and_selection(object_item, sel);

        // Update settings for Volumes
        wxDataViewItemArray all_object_subitems;
        m_objects_model->GetChildren(object_item, all_object_subitems);
        for (auto item : all_object_subitems)
            if (m_objects_model->GetItemType(item) & itVolume)
                // update settings for volume
                update_settings_item_and_selection(item, sel);

        // Update Layers Items
        wxDataViewItem layers_item = m_objects_model->GetLayerRootItem(object_item);
        if (!layers_item)
            layers_item = add_layer_root_item(object_item);
        else if (printer_technology() == ptSLA) {
            // If layers root item will be deleted from the list, so
            // it's need to be deleted from selection array, if it was there
            wxDataViewItemArray del_items;
            bool                some_layers_was_selected = false;
            m_objects_model->GetAllChildren(layers_item, del_items);
            for (auto& del_item : del_items)
                if (sel.Index(del_item) != wxNOT_FOUND) {
                    some_layers_was_selected = true;
                    sel.Remove(del_item);
                }
            if (sel.Index(layers_item) != wxNOT_FOUND) {
                some_layers_was_selected = true;
                sel.Remove(layers_item);
            }

            // delete all "layers" items
            m_objects_model->Delete(layers_item);

            // Select object_item, if layers_item doesn't exist for item anymore, but was some of layer items was/were selected
            if (some_layers_was_selected)
                sel.Add(object_item);
        } else {
            wxDataViewItemArray all_obj_layers;
            m_objects_model->GetChildren(layers_item, all_obj_layers);

            for (auto item : all_obj_layers)
                // update settings for layer
                update_settings_item_and_selection(item, sel);
        }
    }

    // restore selection:
    SetSelections(sel);
    m_prevent_canvas_selection_update = false;
}

void ObjectList::instances_to_separated_object(const int obj_idx, const std::set<int>& inst_idxs)
{
    if ((*m_objects)[obj_idx]->instances.size() == inst_idxs.size()) {
        instances_to_separated_objects(obj_idx);
        return;
    }

    // create new object from selected instance
    ModelObject* model_object = (*m_objects)[obj_idx]->get_model()->add_object(*(*m_objects)[obj_idx]);
    for (int inst_idx = int(model_object->instances.size()) - 1; inst_idx >= 0; inst_idx--) {
        if (find(inst_idxs.begin(), inst_idxs.end(), inst_idx) != inst_idxs.end())
            continue;
        model_object->delete_instance(inst_idx);
    }

    // Add new object to the object_list
    const size_t new_obj_indx = static_cast<size_t>(m_objects->size() - 1);
    add_object_to_list(new_obj_indx);

    for (std::set<int>::const_reverse_iterator it = inst_idxs.rbegin(); it != inst_idxs.rend(); ++it) {
        // delete selected instance from the object
        del_subobject_from_object(obj_idx, *it, itInstance);
        delete_instance_from_list(obj_idx, *it);
    }

    // update printable state for new volumes on canvas3D
    wxGetApp().plater()->get_view3D_canvas3D()->update_instance_printable_state_for_object(new_obj_indx);
    update_info_items(new_obj_indx);
}

void ObjectList::instances_to_separated_objects(const int obj_idx)
{
    const int inst_cnt = (*m_objects)[obj_idx]->instances.size();

    std::vector<size_t> object_idxs;

    for (int i = inst_cnt - 1; i > 0; i--) {
        // create new object from initial
        ModelObject* object = (*m_objects)[obj_idx]->get_model()->add_object(*(*m_objects)[obj_idx]);
        for (int inst_idx = object->instances.size() - 1; inst_idx >= 0; inst_idx--) {
            if (inst_idx == i)
                continue;
            // delete unnecessary instances
            object->delete_instance(inst_idx);
        }

        // Add new object to the object_list
        const size_t new_obj_indx = static_cast<size_t>(m_objects->size() - 1);
        add_object_to_list(new_obj_indx);
        object_idxs.push_back(new_obj_indx);

        // delete current instance from the initial object
        del_subobject_from_object(obj_idx, i, itInstance);
        delete_instance_from_list(obj_idx, i);
    }

    // update printable state for new volumes on canvas3D
    wxGetApp().plater()->get_view3D_canvas3D()->update_instance_printable_state_for_objects(object_idxs);
    for (size_t object : object_idxs)
        update_info_items(object);
}

void ObjectList::split_instances()
{
    const Selection& selection = scene_selection();
    const int        obj_idx   = selection.get_object_idx();
    if (obj_idx == -1)
        return;

    Plater::TakeSnapshot snapshot(wxGetApp().plater(), "Instances to Separated Objects");

    if (selection.is_single_full_object()) {
        instances_to_separated_objects(obj_idx);
        return;
    }

    const int           inst_idx  = selection.get_instance_idx();
    const std::set<int> inst_idxs = inst_idx < 0 ? selection.get_instance_idxs() : std::set<int>{inst_idx};

    instances_to_separated_object(obj_idx, inst_idxs);
}

void ObjectList::rename_item()
{
    const wxDataViewItem item = GetSelection();
    if (!item || !(m_objects_model->GetItemType(item) & (itVolume | itObject)))
        return;

    StyledTextEntryDialog dialog(this, _(L("Enter new name")) + ":", _(L("Renaming")), m_objects_model->GetName(item));
    if (dialog.ShowModal() != wxID_OK)
        return;
    const wxString new_name = dialog.GetValue();

    if (new_name.IsEmpty())
        return;

    if (Plater::has_illegal_filename_characters(new_name)) {
        Plater::show_illegal_characters_warning(this);
        return;
    }

    if (m_objects_model->SetName(new_name, item))
        update_name_in_model(item);
}

void GUI::ObjectList::rename_plate()
{
    const wxDataViewItem item = GetSelection();
    if (!item || !(m_objects_model->GetItemType(item) & (itPlate)))
        return;

    ObjectDataViewModelNode* node = (ObjectDataViewModelNode*) item.GetID();
    if (node->GetType() & itPlate) {
        int     plate_idx  = node->GetPlateIdx();
        Plater* the_plater = wxGetApp().plater();
        if (plate_idx >= 0 && the_plater) {
            the_plater->select_plate_by_hover_id(plate_idx * PartPlate::GRABBER_COUNT + PartPlate::e_at_edit, false, false);
            the_plater->get_current_canvas3D()->post_event(SimpleEvent(EVT_GLCANVAS_PLATE_NAME_CHANGE));
        }
    }
}

void ObjectList::fix_through_netfabb()
{
    // Do not fix anything when a gizmo is open. There might be issues with updates
    // and what is worse, the snapshot time would refer to the internal stack.
    if (!wxGetApp().plater()->get_view3D_canvas3D()->get_gizmos_manager().check_gizmos_closed_except(GLGizmosManager::Undefined))
        return;
    // Failed publication can release the logical painter while retaining an
    // exact Page newer than Model. Do not reproject its stale annotation.
    if (!wxGetApp().plater()->gpu_paint_legacy_annotation_consumer_admitted())
        return;

    //          model_name
    std::vector<std::string> succes_models;
    //                   model_name     failing reason
    std::vector<std::pair<std::string, std::string>> failed_models;

    std::vector<int> obj_idxs, vol_idxs;
    get_selection_indexes(obj_idxs, vol_idxs);

    std::vector<std::string> model_names;

    // clear selections from the non-broken models if any exists
    // and than fill names of models to repairing
    if (vol_idxs.empty()) {
#if !FIX_THROUGH_NETFABB_ALWAYS
        for (int i = int(obj_idxs.size()) - 1; i >= 0; --i)
            if (object(obj_idxs[i])->get_repaired_errors_count() == 0)
                obj_idxs.erase(obj_idxs.begin() + i);
#endif // FIX_THROUGH_NETFABB_ALWAYS
        for (int obj_idx : obj_idxs)
            if (object(obj_idx))
                model_names.push_back(object(obj_idx)->name);
    } else {
        ModelObject* obj = object(obj_idxs.front());
        if (obj) {
#if !FIX_THROUGH_NETFABB_ALWAYS
            for (int i = int(vol_idxs.size()) - 1; i >= 0; --i)
                if (obj->get_repaired_errors_count(vol_idxs[i]) == 0)
                    vol_idxs.erase(vol_idxs.begin() + i);
#endif // FIX_THROUGH_NETFABB_ALWAYS
            for (int vol_idx : vol_idxs)
                model_names.push_back(obj->volumes[vol_idx]->name);
        }
    }

    // Repair rebuilds the mesh. Ask for confirmation only when one of the
    // selected repair targets actually carries painted surface data.
    bool has_paint = false;
    if (vol_idxs.empty()) {
        for (int obj_idx : obj_idxs) {
            const ModelObject *obj = object(obj_idx);
            if (obj != nullptr && (obj->is_mm_painted() || obj->is_fuzzy_skin_painted() ||
                                   obj->is_fdm_support_painted() || obj->is_seam_painted())) {
                has_paint = true;
                break;
            }
        }
    } else if (const ModelObject *obj = object(obj_idxs.front())) {
        for (int vol_idx : vol_idxs) {
            const ModelVolume *volume = obj->volumes[vol_idx];
            if (volume != nullptr && (volume->is_mm_painted() || volume->is_fuzzy_skin_painted() ||
                                      volume->is_fdm_support_painted() || volume->is_seam_painted())) {
                has_paint = true;
                break;
            }
        }
    }
    if (has_paint && !wxGetApp().confirm_mesh_paint_warning())
        return;

    auto plater = wxGetApp().plater();

    auto fix_and_update_progress = [this, plater, model_names](const int obj_idx, const int vol_idx, int model_idx,
                                                               ProgressDialog& progress_dlg, std::vector<std::string>& succes_models,
                                                               std::vector<std::pair<std::string, std::string>>& failed_models) {
        if (!object(obj_idx))
            return false;

        const std::string& model_name = model_names[model_idx];
        wxString           msg        = _L("Repairing model object");
        if (model_names.size() == 1)
            msg += ": " + from_u8(model_name) + "\n";
        else {
            msg += ":\n";
            for (int i = 0; i < int(model_names.size()); ++i)
                msg += (i == model_idx ? " > " : "   ") + from_u8(model_names[i]) + "\n";
            msg += "\n";
        }

        // Repair now re-projects all paint layers onto the rebuilt mesh.
        // Clearing them here would discard the source data before that happens.
        std::string res;
        if (!fix_model(*(object(obj_idx)), vol_idx, progress_dlg, msg, res))
            return false;
        // wxGetApp().plater()->changed_mesh(obj_idx);
        object(obj_idx)->ensure_on_bed();
        plater->changed_mesh(obj_idx);

        plater->get_partplate_list().notify_instance_update(obj_idx, 0);
        plater->sidebar().obj_list()->update_plate_values_for_items();

        if (res.empty())
            succes_models.push_back(model_name);
        else
            failed_models.push_back({model_name, res});

        update_item_error_icon(obj_idx, vol_idx);
        update_info_items(obj_idx);

        return true;
    };

    Plater::TakeSnapshot snapshot(plater, "Repairing model object");

    // Open a progress dialog.
    ProgressDialog progress_dlg(_L("Repairing model object"), "", 100, find_toplevel_parent(plater),
                                wxPD_AUTO_HIDE | wxPD_APP_MODAL | wxPD_CAN_ABORT);
    int            model_idx{0};
    if (vol_idxs.empty()) {
        int vol_idx{-1};
        for (int obj_idx : obj_idxs) {
#if !FIX_THROUGH_NETFABB_ALWAYS
            if (object(obj_idx)->get_repaired_errors_count(vol_idx) == 0)
                continue;
#endif // FIX_THROUGH_NETFABB_ALWAYS
            if (!fix_and_update_progress(obj_idx, vol_idx, model_idx, progress_dlg, succes_models, failed_models))
                break;
            model_idx++;
        }
    } else {
        int obj_idx{obj_idxs.front()};
        for (int vol_idx : vol_idxs) {
            if (!fix_and_update_progress(obj_idx, vol_idx, model_idx, progress_dlg, succes_models, failed_models))
                break;
            model_idx++;
        }
    }
    // Close the progress dialog
    progress_dlg.Update(100, "");

    // Show info notification
    wxString msg;
    wxString bullet_suf = "\n   - ";
    if (!succes_models.empty()) {
        msg = _L_PLURAL("Following model object has been repaired", "Following model objects have been repaired", succes_models.size()) +
              ":";
        for (auto& model : succes_models)
            msg += bullet_suf + from_u8(model);
        msg += "\n\n";
    }
    if (!failed_models.empty()) {
        msg += _L_PLURAL("Failed to repair folowing model object", "Failed to repair folowing model objects", failed_models.size()) + ":\n";
        for (auto& model : failed_models)
            msg += bullet_suf + from_u8(model.first) + ": " + _(model.second);
    }
    if (msg.IsEmpty())
        msg = _L("Repairing was canceled");
    plater->get_notification_manager()->push_notification(NotificationType::NetfabbFinished,
                                                          NotificationManager::NotificationLevel::PrintInfoShortNotificationLevel,
                                                          boost::nowide::narrow(msg));
    
    // 【新增】标记几何体修改（有成功的模型就标记）
    if (!succes_models.empty()) {
        AnalyticsDataUploadManager::ProjectModificationTracker::getInstance()
            .mark_modified(AnalyticsDataUploadManager::ModelModifyType::REPAIR);
    }
}

void ObjectList::simplify()
{
    auto             plater     = wxGetApp().plater();
    GLGizmosManager& gizmos_mgr = plater->get_view3D_canvas3D()->get_gizmos_manager();

    // Do not simplify when a gizmo is open. There might be issues with updates
    // and what is worse, the snapshot time would refer to the internal stack.
    if (!gizmos_mgr.check_gizmos_closed_except(GLGizmosManager::EType::Simplify))
        return;

    if (gizmos_mgr.get_current_type() == GLGizmosManager::Simplify) {
        // close first
        gizmos_mgr.open_gizmo(GLGizmosManager::EType::Simplify);
    }
    gizmos_mgr.open_gizmo(GLGizmosManager::EType::Simplify);
}

void ObjectList::update_item_error_icon(const int obj_idx, const int vol_idx) const
{
    auto obj = object(obj_idx);
    if (wxDataViewItem obj_item = m_objects_model->GetItemById(obj_idx)) {
        const std::string& icon_name = get_warning_icon_name(obj->get_object_stl_stats());
        m_objects_model->UpdateWarningIcon(obj_item, icon_name);
    }

    if (vol_idx < 0)
        return;

    if (wxDataViewItem vol_item = m_objects_model->GetItemByVolumeId(obj_idx, vol_idx)) {
        const std::string& icon_name = get_warning_icon_name(obj->volumes[vol_idx]->mesh().stats());
        m_objects_model->UpdateWarningIcon(vol_item, icon_name);
    }
}

void ObjectList::msw_rescale()
{
    set_min_height();

    const int em = wxGetApp().em_unit();

    GetColumn(colName)->SetWidth(20 * em);
    GetColumn(colPrint)->SetWidth(3 * em);
    GetColumn(colFilament)->SetWidth(5 * em);
    // BBS
    GetColumn(colSupportPaint)->SetWidth(3 * em);
    GetColumn(colColorPaint)->SetWidth(3 * em);
    GetColumn(colSinking)->SetWidth(3 * em);
    GetColumn(colEditing)->SetWidth(3 * em);

    // rescale/update existing items with bitmaps
    m_objects_model->Rescale();

    Layout();
}

void ObjectList::sys_color_changed()
{
    wxGetApp().UpdateDVCDarkUI(this, true);

    msw_rescale();

    if (m_objects_model) {
        m_objects_model->sys_color_changed();
    }

    // A system-colour event may be delivered while no OpenGL context is current
    // (for example while restoring the main window onto another display on macOS).
    m_texture.invalidate();
}

void ObjectList::ItemValueChanged(wxDataViewEvent& event)
{
    if (event.GetColumn() == colName)
        update_name_in_model(event.GetItem());
    else if (event.GetColumn() == colFilament) {
        wxDataViewItem item = event.GetItem();
        if (m_objects_model->GetItemType(item) == itObject)
            m_objects_model->UpdateVolumesExtruderBitmap(item, true);
        update_filament_in_config(item);
    }
}

void GUI::ObjectList::OnStartEditing(wxDataViewEvent& event)
{
    auto col  = event.GetColumn();
    auto item = event.GetItem();
    if (col == colName) {
        ObjectDataViewModelNode* node = (ObjectDataViewModelNode*) item.GetID();
        if (node->GetType() & itPlate) {
            int plate_idx = node->GetPlateIdx();
            if (plate_idx >= 0) {
                auto plate = wxGetApp().plater()->get_partplate_list().get_plate(plate_idx);
                m_objects_model->SetName(from_u8(plate->get_plate_name()), GetSelection());
            }
        }
    }
}

// Workaround for entering the column editing mode on Windows. Simulate keyboard enter when another column of the active line is selected.
// Here the last active column is forgotten, so when leaving the editing mode, the next mouse click will not enter the editing mode of the
// newly selected column.
void ObjectList::OnEditingStarted(wxDataViewEvent& event)
{
#ifdef __WXMSW__
    m_last_selected_column = -1;
#else
    event.Veto(); // Not edit with NSTableView's text
    auto col  = event.GetColumn();
    auto item = event.GetItem();
    if (col == colPrint) {
        toggle_printable_state();
        return;
    } else if (col == colSupportPaint) {
        ObjectDataViewModelNode* node = (ObjectDataViewModelNode*) item.GetID();
        if (node->HasSupportPainting()) {
            GLGizmosManager& gizmos_mgr = wxGetApp().plater()->get_view3D_canvas3D()->get_gizmos_manager();
            if (gizmos_mgr.get_current_type() != GLGizmosManager::EType::FdmSupports)
                gizmos_mgr.open_gizmo(GLGizmosManager::EType::FdmSupports);
            else
                gizmos_mgr.reset_all_states();
        }
        return;
    } else if (col == colColorPaint) {
        ObjectDataViewModelNode* node = (ObjectDataViewModelNode*) item.GetID();
        if (node->HasColorPainting()) {
            GLGizmosManager& gizmos_mgr = wxGetApp().plater()->get_view3D_canvas3D()->get_gizmos_manager();
            if (gizmos_mgr.get_current_type() != GLGizmosManager::EType::MmuSegmentation)
                gizmos_mgr.open_gizmo(GLGizmosManager::EType::MmuSegmentation);
            else
                gizmos_mgr.reset_all_states();
        }
        return;
    } else if (col == colSinking) {
        Plater*     plater = wxGetApp().plater();
        GLCanvas3D* cnv    = plater->canvas3D();
        Plater::TakeSnapshot(plater, "Shift objects to bed");
        int obj_idx, vol_idx;
        get_selected_item_indexes(obj_idx, vol_idx, item);
        (*m_objects)[obj_idx]->ensure_on_bed();
        cnv->reload_scene(true, true);
        update_info_items(obj_idx);
        notify_instance_updated(obj_idx);
    } else if (col == colEditing) {
        // show_context_menu(evt_context_menu);
        int obj_idx, vol_idx;

        get_selected_item_indexes(obj_idx, vol_idx, item);
        // wxGetApp().plater()->PopupObjectTable(obj_idx, vol_idx, mouse_pos);
        dynamic_cast<TabPrintModel*>(wxGetApp().get_model_tab(vol_idx >= 0))->reset_model_config();
        return;
    }
    if (col != colFilament && col != colName)
        return;
    auto       column   = GetColumn(col);
    const auto renderer = column->GetRenderer();
    if (!renderer->GetEditorCtrl()) {
        renderer->StartEditing(item, GetItemRect(item, column));
        if (col == colName) // TODO: for colName editing, disable shortcuts
            SetAcceleratorTable(wxNullAcceleratorTable);
    }
#ifdef __WXOSX__
    SetCustomRendererPtr(dynamic_cast<wxDataViewCustomRenderer*>(renderer));
#endif
#endif //__WXMSW__
}

void ObjectList::OnEditingDone(wxDataViewEvent& event)
{
    if (event.GetColumn() != colName)
        return;

    if (event.IsEditCancelled()) {
        if (m_objects_model->GetItemType(event.GetItem()) & itPlate) {
            int plate_idx = -1;
            m_objects_model->GetItemType(event.GetItem(), plate_idx);
            if (plate_idx >= 0) {
                auto plate = wxGetApp().plater()->get_partplate_list().get_plate(plate_idx);
                m_objects_model->SetCurSelectedPlateFullName(plate_idx, plate->get_plate_name());
            }
        }
    }

    const auto renderer = dynamic_cast<BitmapTextRenderer*>(GetColumn(colName)->GetRenderer());
#if __WXOSX__
    SetAcceleratorTable(m_accel);
#endif

    if (renderer->WasCanceled())
        wxTheApp->CallAfter([this] { Plater::show_illegal_characters_warning(this); });

#ifdef __WXMSW__
    // Workaround for entering the column editing mode on Windows. Simulate keyboard enter when another column of the active line is
    // selected. Here the last active column is forgotten, so when leaving the editing mode, the next mouse click will not enter the editing
    // mode of the newly selected column.
    m_last_selected_column = -1;
#endif //__WXMSW__

    Plater* plater = wxGetApp().plater();
    if (plater)
        plater->set_current_canvas_as_dirty();
}

// BBS: remove "const" qualifier
void ObjectList::set_extruder_for_selected_items(const int extruder)
{
    // Generic assignments accept physical and available FullSpectrum slots.
    // Texture slots remain addressable for persistence but are sidewall-only.
    std::vector<std::string> colors = wxGetApp().plater()->get_extruder_colors_from_plater_config();
    if (extruder < 0 || size_t(extruder) > colors.size() ||
        !structured_filament_id_is_assignable(extruder))
        return;

    wxDataViewItemArray sels;
    GetSelections(sels);

    if (sels.empty())
        return;

    take_snapshot("Change Filaments");

    for (const wxDataViewItem& sel_item : sels) {
        /* We can change extruder for Object/Volume only.
         * So, if Instance is selected, get its Object item and change it
         */
        ItemType       sel_item_type = m_objects_model->GetItemType(sel_item);
        wxDataViewItem item          = (sel_item_type & itInstance) ? m_objects_model->GetObject(item) : sel_item;
        ItemType       type          = m_objects_model->GetItemType(item);
        if (type & itVolume) {
            const int obj_idx = m_objects_model->GetObjectIdByItem(item);
            const int vol_idx = m_objects_model->GetVolumeIdByItem(item);

            if ((obj_idx < m_objects->size()) && (obj_idx < (*m_objects)[obj_idx]->volumes.size())) {
                auto volume_type = (*m_objects)[obj_idx]->volumes[vol_idx]->type();
                if (volume_type != ModelVolumeType::MODEL_PART && volume_type != ModelVolumeType::PARAMETER_MODIFIER)
                    continue;
            }
        }

        if (type & itLayerRoot)
            continue;

        // BBS: handle extruder 0 for part, use it's parent extruder
        int new_extruder = extruder;
        if (extruder == 0) {
            if (type & itObject) {
                new_extruder = 1;
            } else if ((type & itVolume) && (m_objects_model->GetVolumeType(sel_item) == ModelVolumeType::MODEL_PART)) {
                new_extruder = m_objects_model->GetExtruderNumber(m_objects_model->GetParent(sel_item));
            }
        }

        ModelConfig& config = get_item_config(item);
        if (config.has("extruder"))
            config.set("extruder", new_extruder);
        else
            config.set_key_value("extruder", new ConfigOptionInt(new_extruder));

        // for object, clear all its part volume's extruder config
        if (type & itObject) {
            ObjectDataViewModelNode* node = (ObjectDataViewModelNode*) item.GetID();
            for (ModelVolume* mv : node->m_model_object->volumes) {
                if (mv->type() == ModelVolumeType::MODEL_PART && mv->config.has("extruder"))
                    mv->config.erase("extruder");
            }
        }

        const wxString extruder_str = wxString::Format("%d", new_extruder);
        m_objects_model->SetExtruder(extruder_str, item);
    }

    // update scene
    wxGetApp().plater()->update(false, true);

    // BBS: update extruder/filament column
    Refresh();
}

void ObjectList::on_plate_added(PartPlate* part_plate) { wxDataViewItem plate_item = m_objects_model->AddPlate(part_plate); }

void ObjectList::on_plate_deleted(int plate_idx)
{
    m_objects_model->DeletePlate(plate_idx);

    wxDataViewItemArray top_list;
    m_objects_model->GetChildren(wxDataViewItem(nullptr), top_list);
    for (wxDataViewItem item : top_list) {
        Expand(item);
    }
}

void ObjectList::reload_all_plates(bool notify_partplate, bool do_info_update)
{
    m_prevent_canvas_selection_update = true;

    // Unselect all objects before deleting them, so that no change of selection is emitted during deletion.

    /* To avoid execution of selection_changed()
     * from wxEVT_DATAVIEW_SELECTION_CHANGED emitted from DeleteAll(),
     * wrap this two functions into m_prevent_list_events *
     * */
    m_prevent_list_events = true;
    this->UnselectAll();
    m_objects_model->ResetAll();
    m_prevent_list_events = false;

    PartPlateList& ppl = wxGetApp().plater()->get_partplate_list();
    for (int i = 0; i < ppl.get_plate_count(); i++) {
        PartPlate* pp = ppl.get_plate(i);
        m_objects_model->AddPlate(pp, wxEmptyString);
    }

    size_t              obj_idx = 0;
    std::vector<size_t> obj_idxs;
    obj_idxs.reserve(m_objects->size());
    while (obj_idx < m_objects->size()) {
        add_object_to_list(obj_idx, false, notify_partplate, do_info_update);
        obj_idxs.push_back(obj_idx);
        ++obj_idx;
    }

    update_selections();

    m_prevent_canvas_selection_update = false;

    // update scene
    wxGetApp().plater()->update();
    // update printable states on canvas
    wxGetApp().plater()->get_view3D_canvas3D()->update_instance_printable_state_for_objects(obj_idxs);
}

void ObjectList::on_plate_selected(int plate_index)
{
    wxDataViewItem item = m_objects_model->GetItemByPlateId(plate_index);
    wxDataViewItem sel  = GetSelection();

    if (sel == item)
        return;

    UnselectAll();
    Select(item);
}

// BBS: notify partplate the instance added/updated
void ObjectList::notify_instance_updated(int obj_idx)
{
    const int      inst_cnt = (*m_objects)[obj_idx]->instances.size();
    PartPlateList& list     = wxGetApp().plater()->get_partplate_list();
    for (int index = 0; index < inst_cnt; index++)
        list.notify_instance_update(obj_idx, index);
}

void ObjectList::update_after_undo_redo()
{
    Plater::SuppressSnapshots suppress(wxGetApp().plater());
    // BBS: undo/redo will rebuild all the plates before
    // no need to notify instance to partplate
    reload_all_plates(false);
}

wxDataViewItemArray ObjectList::reorder_volumes_and_get_selection(int                                     obj_idx,
                                                                  std::function<bool(const ModelVolume*)> add_to_selection /* = nullptr*/)
{
    wxDataViewItemArray items;
    if (obj_idx < 0 || obj_idx >= (*m_objects).size())
        return items;

    ModelObject* object = (*m_objects)[obj_idx];
    if (object->volumes.size() <= 1)
        return items;

    object->sort_volumes(true);
    update_info_items(obj_idx, nullptr, true);
    items = add_volumes_to_object_in_list(obj_idx, std::move(add_to_selection));

    changed_object(obj_idx);
    return items;
}

void ObjectList::apply_volumes_order()
{
    if (!m_objects)
        return;

    for (size_t obj_idx = 0; obj_idx < m_objects->size(); obj_idx++)
        reorder_volumes_and_get_selection(obj_idx);
}

void ObjectList::update_printable_state(int obj_idx, int instance_idx)
{
    ModelObject* object = (*m_objects)[obj_idx];

    const PrintIndicator printable = object->instances[instance_idx]->printable ? piPrintable : piUnprintable;
    if (object->instances.size() == 1)
        instance_idx = -1;

    m_objects_model->SetPrintableState(printable, obj_idx, instance_idx);
}

void ObjectList::toggle_printable_state()
{
    wxDataViewItemArray sels;
    GetSelections(sels);
    if (sels.IsEmpty())
        return;

    wxDataViewItem frst_item = sels[0];

    ItemType type = m_objects_model->GetItemType(frst_item);
    if (!(type & (itObject | itInstance)))
        return;

    int  obj_idx   = m_objects_model->GetObjectIdByItem(frst_item);
    int  inst_idx  = type == itObject ? 0 : m_objects_model->GetInstanceIdByItem(frst_item);
    bool printable = !object(obj_idx)->instances[inst_idx]->printable;

    // BBS: remove snapshot name "Set Printable group", "Set Unprintable group", "Set Printable"...
    take_snapshot("");

    std::vector<size_t> obj_idxs;
    for (auto item : sels) {
        type = m_objects_model->GetItemType(item);
        if (!(type & (itObject | itInstance)))
            continue;

        obj_idx          = m_objects_model->GetObjectIdByItem(item);
        ModelObject* obj = object(obj_idx);

        obj_idxs.emplace_back(static_cast<size_t>(obj_idx));

        // set printable value for selected instance/instances in object
        if (type == itInstance) {
            inst_idx                                                              = m_objects_model->GetInstanceIdByItem(item);
            obj->instances[m_objects_model->GetInstanceIdByItem(item)]->printable = printable;
        } else
            for (auto inst : obj->instances)
                inst->printable = printable;

        // update printable state in ObjectList
        m_objects_model->SetObjectPrintableState(printable ? piPrintable : piUnprintable, item);
    }

    sort(obj_idxs.begin(), obj_idxs.end());
    obj_idxs.erase(unique(obj_idxs.begin(), obj_idxs.end()), obj_idxs.end());

    // update printable state on canvas
    wxGetApp().plater()->get_view3D_canvas3D()->update_instance_printable_state_for_objects(obj_idxs);

    // update scene
    wxGetApp().plater()->update();
    wxGetApp().plater()->reload_paint_after_background_process_apply();
}

static std::vector<int> selected_object_idxs(const ObjectList* list, const ObjectDataViewModel* model)
{
    wxDataViewItemArray sels;
    list->GetSelections(sels);
    std::vector<int> obj_idxs;
    for (const wxDataViewItem& item : sels) {
        if (model->GetItemType(item) & (itObject | itInstance))
            obj_idxs.emplace_back(model->GetObjectIdByItem(item));
    }
    sort(obj_idxs.begin(), obj_idxs.end());
    obj_idxs.erase(unique(obj_idxs.begin(), obj_idxs.end()), obj_idxs.end());
    return obj_idxs;
}

bool ObjectList::get_auto_drop_state() const
{
    for (int obj_idx : selected_object_idxs(this, m_objects_model)) {
        const ModelObject* obj = object(obj_idx);
        if (obj == nullptr)
            continue;
        for (const ModelInstance* inst : obj->instances)
            if (!inst->auto_drop)
                return false;
    }
    return true;
}

void ObjectList::toggle_auto_drop_state()
{
    const std::vector<int> obj_idxs = selected_object_idxs(this, m_objects_model);
    if (obj_idxs.empty())
        return;

    const bool auto_drop = !get_auto_drop_state();
    take_snapshot(auto_drop ? "Enable Auto-Drop" : "Disable Auto-Drop");

    for (int obj_idx : obj_idxs) {
        ModelObject* obj = object(obj_idx);
        if (obj == nullptr)
            continue;
        for (ModelInstance* inst : obj->instances)
            inst->auto_drop = auto_drop;
        if (auto_drop) {
            // Put the object back on the bed now, as it would have been after its last move.
            obj->invalidate_bounding_box();
            obj->ensure_on_bed();
            wxGetApp().plater()->changed_object(*obj);
        }
    }
}

ModelObject* ObjectList::object(const int obj_idx) const
{
    if (obj_idx < 0 || obj_idx >= (int)m_objects->size())
        return nullptr;

    return (*m_objects)[obj_idx];
}

bool ObjectList::has_paint_on_segmentation() { return m_objects_model->HasInfoItem(InfoItemType::MmuSegmentation); }

void ObjectList::apply_object_instance_transfrom_to_all_volumes(ModelObject* model_object, bool need_update_assemble_matrix)
{
    const Geometry::Transformation& instance_transformation  = model_object->instances[0]->get_transformation();
    Vec3d                           original_instance_center = instance_transformation.get_offset();

    if (need_update_assemble_matrix) {
        // apply the instance_transform(except offset) to assemble_transform
        Geometry::Transformation instance_transformation_copy = instance_transformation;
        instance_transformation_copy.set_offset(Vec3d(0, 0, 0)); // remove the effect of offset
        const Transform3d& instance_inverse_matrix = instance_transformation_copy.get_matrix().inverse();
        const Transform3d& assemble_matrix         = model_object->instances[0]->get_assemble_transformation().get_matrix();
        Transform3d        new_assemble_transform  = assemble_matrix * instance_inverse_matrix;
        model_object->instances[0]->set_assemble_from_transform(new_assemble_transform);
    }

    // apply the instance_transform to volumn
    const Transform3d& transformation_matrix = instance_transformation.get_matrix();
    for (ModelVolume* volume : model_object->volumes) {
        const Transform3d& volume_matrix = volume->get_matrix();
        Transform3d        new_matrix    = transformation_matrix * volume_matrix;
        volume->set_transformation(new_matrix);
    }
    model_object->instances[0]->set_transformation(Geometry::Transformation());

    model_object->ensure_on_bed();
    // keep new instance center the same as the original center
    model_object->translate(-original_instance_center);
    model_object->translate_instances(original_instance_center);

    // update the cache data in selection to keep the data of ModelVolume and GLVolume are consistent
    wxGetApp().plater()->update();
}

void ObjectList::render_plate_tree_by_ImGui(float height_limit)
{
    wxDataViewItemArray all_plates;
    m_objects_model->GetChildren(wxDataViewItem(nullptr), all_plates);
    if (all_plates.IsEmpty()) {
        m_table_data = {};
        return;
    }

    ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_Header, ImGuiWrapper::COL_CREALITY);

    const GLCanvas3D* canvas = wxGetApp().plater()->get_current_canvas3D();
    const auto type = canvas->get_canvas_type();
    const float view_scale = canvas->get_scale();
    const bool in_drawer = std::strcmp(ImGui::GetCurrentWindow()->Name, "##obj_drawer") == 0;
    const bool fit_content = !in_drawer && (type == GLCanvas3D::CanvasView3D || type == GLCanvas3D::CanvasPreview);
    ImGuiStorage* const panel_state = ImGui::GetStateStorage();
    const ImGuiID height_id = ImGui::GetID("##object_table_content_height");
    float max_height = 0.0f;
    float table_height = 0.0f;
    if (in_drawer) {
        table_height = std::max(120.0f * view_scale, ImGui::GetContentRegionAvail().y);
    } else if (fit_content) {
        const float fraction = type == GLCanvas3D::CanvasView3D ? 0.65f : 0.4f;
        const float limit = height_limit >= 0.0f ? height_limit :
            canvas->get_canvas_size().get_height() * fraction - ImGui::GetCursorPosY();
        max_height = std::max(1.0f, std::floor(limit));
        const float row_height = std::max(ImGui::GetFrameHeight(), 20.0f * view_scale) + 2.0f * ImGui::GetStyle().CellPadding.y;
        const float initial_height = std::ceil(all_plates.size() * row_height);
        table_height = std::min(max_height, panel_state->GetFloat(height_id, initial_height));
    }

    static ImGuiTableFlags flags = ImGuiTableFlags_None | ImGuiTableFlags_RowBg | ImGuiTableFlags_Hideable | ImGuiTableFlags_ScrollY;

    auto get_a_node_valid_column = [](ObjectDataViewModelNode* node) {
        if (node == NULL)
            return 0;

        int init_column = 0;

        if (node->HasSupportPainting()) {
            init_column++;
        }
        if (node->HasColorPainting()) {
            init_column++;
        }
        if (node->HasSinking()) {
            init_column++;
        }
        if (node->IsActionEnabled()) {
            init_column++;
        }
        return init_column;
    };

    std::function<int(ObjectDataViewModelNode * node)> get_node_and_children_max_valid_column;
    get_node_and_children_max_valid_column = [&](ObjectDataViewModelNode* node) {
        if (node == NULL)
            return 0;

        int sub_column = get_a_node_valid_column(node);

        if (node->get_open() && node->GetChildCount() > 0) {
            MyObjectTreeModelNodePtrArray& sub_nodes = node->GetChildren();
            for (int child_n = 0; child_n < sub_nodes.size(); child_n++) {
                int c      = get_node_and_children_max_valid_column(sub_nodes[child_n]);
                sub_column = std::max(c, sub_column);
            }
        }
        return sub_column;
    };

    int num_var_column = 0;

    for (size_t i = 0; i < all_plates.size(); i++) {
        wxDataViewItem&          p    = all_plates[i];
        ObjectDataViewModelNode* node = static_cast<ObjectDataViewModelNode*>(p.GetID());

        num_var_column = std::max(get_node_and_children_max_valid_column(node), num_var_column);
    }

    const float table_width = height_limit >= 0.0f ? ImGui::GetContentRegionAvail().x :
        ImGui::GetWindowWidth() - 15.0f * view_scale;
    if (ImGui::BeginTable("##obj_table", num_var_column + 2, flags, ImVec2(table_width, table_height))) {
        // Manual scrolling takes precedence over a queued selection reveal.
        if (ImGui::GetIO().MouseWheel != 0.0f && ImGui::IsWindowHovered())
            request_scroll_to_node_imgui(nullptr);

        // The first column will use the default _WidthStretch when ScrollX is Off and _WidthFixed when ScrollX is On
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_NoHide | ImGuiTableColumnFlags_WidthStretch);

        ImGuiTableColumnFlags flags     = ImGuiTableColumnFlags_NoHide | ImGuiTableColumnFlags_WidthFixed;
        const float           icon_size = 20.0f * view_scale;

        for (size_t i = 0; i < num_var_column; i++) {
            ImGui::TableSetupColumn(("Column_" + std::to_string(i)).c_str(), flags, icon_size);
        }

        // ImGui::TableSetupColumn("Support", flags, icon_size);
        ////ImGui::TableSetupColumn("Seam", flags, icon_size);
        // ImGui::TableSetupColumn("Mmu", flags, icon_size);
        // ImGui::TableSetupColumn("Sinking", flags, icon_size);
        // ImGui::TableSetupColumn("UndoSettings", flags, icon_size);

        ImGui::TableSetupColumn("Extruder", flags, 44.0f * view_scale);

        for (size_t i = 0; i < all_plates.size(); i++) {
            wxDataViewItem&          p    = all_plates[i];
            ObjectDataViewModelNode* node = static_cast<ObjectDataViewModelNode*>(p.GetID());
            render_plate(node);
        }

        const ImGuiWindow* table_window = ImGui::GetCurrentWindow();
        ImGui::EndTable();

        if (fit_content) {
            // EndTable finalizes the content extent of the scrolling child, including clipped rows.
            const float content_height = std::max(1.0f, std::ceil(table_window->DC.CursorMaxPos.y - table_window->DC.CursorStartPos.y));
            panel_state->SetFloat(height_id, content_height);
            if (table_height != std::min(max_height, content_height))
                wxGetApp().imgui()->set_requires_extra_frame();
        }
    }

    const float new_height = ImGui::GetItemRectSize().y;
    if (fit_content && m_table_data.table_height != new_height)
        wxGetApp().imgui()->set_requires_extra_frame();
    m_table_data.table_height = new_height;
    m_table_data.table_offset_y = ImGui::GetItemRectMin().y;
    ImGui::PopStyleColor(3);
}

// Normalize only the rendered label. Keep the original name for editing and serialization.
static std::string object_list_display_name(std::string name)
{
    if (std::any_of(name.begin(), name.end(), [](unsigned char c) { return c >= 0x80; })) {
        try {
            return normalize_utf8_nfc(name.c_str());
        } catch (const std::exception&) {
            // A missing locale backend must not prevent rendering the object tree.
        }
    }
    return name;
}

void ObjectList::render_plate(ObjectDataViewModelNode* plate)
{
    if (plate == nullptr)
        return;
    wxDataViewItemArray sels;
    GetSelections(sels);

    bool plate_selected = false;
    {
        for (wxDataViewItem& item : sels) {
            ObjectDataViewModelNode* node = static_cast<ObjectDataViewModelNode*>(item.GetID());
            ItemType                 type = node->GetType();

            if (type & ItemType::itVolume) {
            } else if (type & ItemType::itObject) {
            } else if (type & ItemType::itPlate) {
                if (node == plate) {
                    plate_selected = true;
                }
            }
        }
    }

    MyObjectTreeModelNodePtrArray& objects = plate->GetChildren();

    ImGui::TableNextRow();

    if (plate_selected) {
        bool focused = get_object_list_window_focus();
        if (focused) {
            ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, ImGui::GetColorU32(ImGuiWrapper::COL_CREALITY));
            ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, ImGui::GetColorU32(ImGuiWrapper::COL_CREALITY));
        } else {
            ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, ImGui::GetColorU32(ImVec4{0.090f, 0.80f, 0.373, 0.15f}));
            ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, ImGui::GetColorU32(ImVec4{0.090f, 0.80f, 0.373, 0.15f}));
        }
    } else {
        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, IM_COL32_BLACK_TRANS);
        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, IM_COL32_BLACK_TRANS);
    }

    ImGui::TableNextColumn();
    ImGuiTreeNodeFlags tree_node_flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth;

    if (!objects.IsEmpty()) {
        tree_node_flags |= ImGuiTreeNodeFlags_DefaultOpen;
    }
    /*if (plate_selected) {
        tree_node_flags |= ImGuiTreeNodeFlags_Framed | ImGuiTreeNodeFlags_Selected;
    }*/

    float row_start_y = ImGui::GetCursorPosY();
    ImGui::AlignTextToFramePadding();
    Plater*     the_plater      = wxGetApp().plater();
    std::string plate_full_name = plate->GetName().ToUTF8().data();

    int plate_idx = plate->GetPlateIdx();
    if (plate_idx >= 0) {
        auto the_plate = the_plater->get_partplate_list().get_plate(plate_idx);
        if (the_plate) {
            plate_full_name = _u8L("Plate");
            plate_full_name += " " + std::to_string(plate_idx + 1);
            std::string custom_name = the_plate->get_plate_name();
            if (!custom_name.empty()) {
                plate_full_name += " (" + custom_name + ")";
            }
        }
    }

    bool   is_dark    = wxGetApp().dark_mode();
    ImVec4 text_color = is_dark ? ImVec4(1.0f, 1.0f, 1.0, 1.0f) :
                                  (plate_selected ? ImVec4(1.0f, 1.0f, 1.0, 1.0f) : ImVec4(0.2f, 0.2f, 0.2f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, text_color);

    const std::string plate_label = object_list_display_name(plate_full_name);
    bool open = ImGui::TreeNodeEx(plate_full_name.c_str(), tree_node_flags, "%s", plate_label.c_str());

    consume_scroll_request_imgui(plate);

    ImGui::PopStyleColor(1);

    bool left_clicked  = ImGui::IsItemClicked(ImGuiMouseButton_Left);
    bool right_clicked = ImGui::IsItemClicked(ImGuiMouseButton_Right);
    const bool open_context_menu = plate_idx >= 0 && imgui_item_context_menu_requested() && !ImGui::IsItemToggledOpen();

    if (plate_idx >= 0 && (left_clicked || right_clicked) && !ImGui::IsItemToggledOpen()) {
        if (the_plater->is_preview_shown()) {
            the_plater->select_sliced_plate(plate_idx);
        } else {
            the_plater->select_plate(plate_idx);
        }

        the_plater->deselect_all();

        // rename plate
        if (plate_selected && left_clicked && sels.size() == 1) {
            rename_plate();
        }
    }

    if (open_context_menu) {
        auto event = IntEvent(EVT_OBJ_LIST_COLUMN_SELECT, 0);
        event.SetEventObject(this);
        wxPostEvent(this, event);
    }

    float  view_scale = wxGetApp().plater()->get_current_canvas3D()->get_scale();
    ImVec2 icon_size  = ImVec2(20 * view_scale, 20 * view_scale);

#if 0
    // Support
    ImGui::TableNextColumn();

    // Seam
    // ImGui::TableNextColumn();

    // Mmu
    ImGui::TableNextColumn();

    // Sinking
    ImGui::TableNextColumn();

    // extruder
    ImGui::TableNextColumn();
#endif //  0

    for (size_t i = 0; i < ImGui::TableGetColumnCount() - 2; i++) {
        ImGui::TableNextColumn();
    }

    // undo settings
    ImGui::TableNextColumn();
    if (plate->IsActionEnabled()) {
        ImTextureID normal_id = m_texture.get_texture_id();

        ImGui::PushID((plate_full_name + "undo_settings" + std::to_string(ObjList_Texture::IM_TEXTURE_NAME::texEditing)).c_str());

        if (ImGui::ImageButton(normal_id, icon_size, m_texture.get_texture_uv0(ObjList_Texture::IM_TEXTURE_NAME::texEditing, false),
                               m_texture.get_texture_uv1(ObjList_Texture::IM_TEXTURE_NAME::texEditing, false), 0)) {
            if (wxGetApp().plater()->get_current_canvas3D()->get_canvas_type() != GLCanvas3D::CanvasAssembleView) {
                if (plate && plate->IsActionEnabled()) {
                    // select_node_func(plate);

                    int            obj_idx, vol_idx;
                    wxDataViewItem item = wxDataViewItem(plate);
                    get_selected_item_indexes(obj_idx, vol_idx, item);
                    // wxGetApp().plater()->PopupObjectTable(obj_idx, vol_idx, mouse_pos);
                    if (m_objects_model->GetItemType(item) & itPlate)
                        dynamic_cast<TabPrintPlate*>(wxGetApp().get_plate_tab())->reset_model_config();
                    else if (m_objects_model->GetItemType(item) & itLayer)
                        dynamic_cast<TabPrintLayer*>(wxGetApp().get_layer_tab())->reset_model_config();
                    else
                        dynamic_cast<TabPrintModel*>(wxGetApp().get_model_tab(vol_idx >= 0))->reset_model_config();
                }
            }
        }

        if (ImGui::IsItemHovered()) {
            ImVec4 text_color = is_dark ? ImVec4(1.0, 1.0, 1.0, 1.0) : ImVec4(0.2, 0.2, 0.2, 1.0);
            ImGui::PushStyleColor(ImGuiCol_Text, text_color);
            ImGui::SetTooltip(_u8L("Click the icon to reset all settings of the object").c_str());
            ImGui::PopStyleColor();
        }

        ImGui::PopID();
    }

    if (plate_selected) {
        ensure_current_item_visible_imgui();
    }

    if (open) {
        for (int child_n = 0; child_n < objects.size(); child_n++)
            render_object(objects[child_n]);
        ImGui::TreePop();
    }

    plate->set_open(open);
}

void ObjectList::render_object(ObjectDataViewModelNode* object)
{
    if (object == nullptr)
        return;

    MyObjectTreeModelNodePtrArray& volumes = object->GetChildren();
    size_t                         count   = volumes.size();
    if (count == 0) {
        render_volume(object);
        return;
    }

    ImGui::TableNextRow();
    render_generic_columns(object);
}

void ObjectList::render_volume(ObjectDataViewModelNode* volume)
{
    ImGui::TableNextRow();
    render_generic_columns(volume);
}

void ObjectList::render_generic_columns(ObjectDataViewModelNode* node)
{
    if (node == nullptr)
        return;

    if (!m_texture.valid()) {
        m_texture.init_svg_texture();
    }
    if (!m_texture.valid())
        return;

    float  view_scale = wxGetApp().plater()->get_current_canvas3D()->get_scale();
    ImVec2 icon_size  = ImVec2(20 * view_scale, 20 * view_scale);

    ImGuiContext& g = *GImGui;
    // ImGuiWindow* window = g.CurrentWindow;
    const ImGuiStyle& style = g.Style;

    ImTextureID normal_id = m_texture.get_texture_id();

    char unique_label[128] = {"##"};
    sprintf(&unique_label[2], "%p_", node);
    const std::string node_label(unique_label);

    bool is_view3D = wxGetApp().plater()->get_current_canvas3D()->get_canvas_type() == GLCanvas3D::CanvasView3D;

    wxDataViewItemArray sels;
    GetSelections(sels);

    bool node_selected = false;
    {
        for (wxDataViewItem& item : sels) {
            ObjectDataViewModelNode* sel  = static_cast<ObjectDataViewModelNode*>(item.GetID());
            ItemType                 type = sel->GetType();

            if (sel == node) {
                node_selected = true;
            }
            /*if (type & ItemType::itVolume) {
                if (sel == node) {
                    node_selected = true;
                }
            } else if (type & ItemType::itObject) {
                if (sel == node) {
                    node_selected = true;
                }
            } else if (type & ItemType::itPlate) {
            }*/
        }
    }

    bool   is_dark    = wxGetApp().dark_mode();
    ImVec4 text_color = is_dark ? ImVec4(1.0f, 1.0f, 1.0, 1.0f) :
                                  (node_selected ? ImVec4(1.0f, 1.0f, 1.0, 1.0f) : ImVec4(0.2f, 0.2f, 0.2f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, text_color);

    if (node_selected) {
        bool focused = get_object_list_window_focus();
        if (focused) {
            ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, ImGui::GetColorU32(ImGuiWrapper::COL_CREALITY));
            ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, ImGui::GetColorU32(ImGuiWrapper::COL_CREALITY));
        } else {
            ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, ImGui::GetColorU32(ImVec4{0.090f, 0.80f, 0.373, 0.15f}));
            ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, ImGui::GetColorU32(ImVec4{0.090f, 0.80f, 0.373, 0.15f}));
        }

    } else {
        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, IM_COL32_BLACK_TRANS);
        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, IM_COL32_BLACK_TRANS);
    }

    MyObjectTreeModelNodePtrArray& children = node->GetChildren();
    size_t                         count    = children.size();

    ImGui::TableNextColumn();

    ImGui::AlignTextToFramePadding();

    ImGuiTreeNodeFlags tree_node_flags = ImGuiTreeNodeFlags_None;
    if (count == 0) {
        // tree_node_flags |= ImGuiTreeNodeFlags_Leaf;
    } else {
        tree_node_flags |= ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_OpenOnArrow;
    }

    if (node_selected) {
        // tree_node_flags |= ImGuiTreeNodeFlags_Selected;
    }

    bool open = false;
    if (tree_node_flags != ImGuiTreeNodeFlags_None) {
        open = ImGui::TreeNodeEx((node_label + "tree_node").c_str(), tree_node_flags);
        ImGui::SameLine();
    }

    /// render printable icon
    PrintIndicator                   p              = node->IsPrintable();
    ObjList_Texture::IM_TEXTURE_NAME printable_name = ObjList_Texture::IM_TEXTURE_NAME::texCount;
    switch (p) {
    case Slic3r::GUI::piUndef: break;
    case Slic3r::GUI::piPrintable: {
        printable_name = ObjList_Texture::IM_TEXTURE_NAME::texPrintable;
    } break;
    case Slic3r::GUI::piUnprintable: {
        printable_name = ObjList_Texture::IM_TEXTURE_NAME::texUnprintable;
    } break;
    default: break;
    }

    if (printable_name != ObjList_Texture::IM_TEXTURE_NAME::texCount) {
        ImGui::PushID((node_label + "printable").c_str());
        bool result = ImGui::ImageButton(normal_id, icon_size, m_texture.get_texture_uv0(printable_name, false),
                                         m_texture.get_texture_uv1(printable_name, false), 0);
        if (result) {
            select_node(node, node_selected);
            toggle_printable_state();
        }
        ImGui::PopID();
        if (ImGui::IsItemHovered()) {
            // Safety check: ensure window size is valid before showing tooltip (fix crash #Top1)
            ImVec2 window_size = ImGui::GetWindowSize();
            if (window_size.x > 0.0f && window_size.y > 0.0f && 
                !std::isnan(window_size.x) && !std::isnan(window_size.y) &&
                !std::isinf(window_size.x) && !std::isinf(window_size.y)) {
                ImVec4 text_color = is_dark ? ImVec4(1.0, 1.0, 1.0, 1.0) : ImVec4(0.2, 0.2, 0.2, 1.0);
                ImGui::PushStyleColor(ImGuiCol_Text, text_color);
                ImGui::SetTooltip(_u8L("Click the icon to toggle printable property of the object").c_str());
                ImGui::PopStyleColor();
            }
        }
        ImGui::SameLine(0, 0);
    }

    // render repair icon
    if (node->has_warning_icon()) {
        ImGui::PushID((node_label + "repair").c_str());

        const ObjList_Texture::IM_TEXTURE_NAME repair_name = ObjList_Texture::IM_TEXTURE_NAME::texMeshRepair;
        bool result = ImGui::ImageButton(normal_id, icon_size, m_texture.get_texture_uv0(repair_name, true),
                                         m_texture.get_texture_uv1(repair_name, true), 0);
        if (result) {
            select_node(node, node_selected);

            if (has_mesh_repair_backend())
                fix_through_netfabb();
        }
        ImGui::PopID();

        wxDataViewItem item    = wxDataViewItem(node);
        wxString       tooltip = "";
        if (const ItemType type = m_objects_model->GetItemType(item); type & (itObject | itVolume)) {
            int obj_idx = m_objects_model->GetObjectIdByItem(item);
            int vol_idx = type & itVolume ? m_objects_model->GetVolumeIdByItem(item) : -1;
            tooltip     = get_mesh_errors_info(obj_idx, vol_idx).tooltip;
        }

        if (tooltip.length() > 0 && ImGui::IsItemHovered()) {
            // Safety check: ensure window size is valid before showing tooltip (fix crash #Top1)
            ImVec2 window_size = ImGui::GetWindowSize();
            if (window_size.x > 0.0f && window_size.y > 0.0f && 
                !std::isnan(window_size.x) && !std::isnan(window_size.y) &&
                !std::isinf(window_size.x) && !std::isinf(window_size.y)) {
                ImVec4 text_color = is_dark ? ImVec4(1.0, 1.0, 1.0, 1.0) : ImVec4(0.2, 0.2, 0.2, 1.0);
                ImGui::PushStyleColor(ImGuiCol_Text, text_color);
                ImGui::SetTooltip("%s", tooltip.ToUTF8().data());
                ImGui::PopStyleColor();
            }
        }
        ImGui::SameLine(0, 0);
    }

    // render part type icon + name
    ModelVolumeType volume_type = ModelVolumeType::INVALID;
    ItemType        type        = node->GetType();
    if (type & ItemType::itVolume) {
        volume_type = node->GetVolumeType();
    }

    const std::string name_utf8 = object_list_display_name(node->GetName().ToUTF8().data());
    const char* node_name = name_utf8.c_str();
    auto        make_drag_drop_payload_label = [type, volume_type](ObjectDataViewModelNode* n) {
        std::string label;
        if (n == nullptr)
            return label;

        label += "plate" + std::to_string(n->GetPlateIdx()) + "_";
        if (type == ItemType::itObject) {
            label += "object";
        } else if (type == ItemType::itVolume) {
            label += "volume";
            label += std::to_string((int) volume_type);
        } else {
            // assert(0, "unsuport type!");
        }

        return label;
    };

    const bool shift_press  = wxGetKeyState(WXK_SHIFT);
    bool       left_clicked = false;
    if (type & ItemType::itVolume && volume_type != ModelVolumeType::INVALID) {
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0, 0.0));

        if (m_texture.valid()) {
            ImTextureID                      normal_id = m_texture.get_texture_id();
            int                              off       = int(volume_type) - int(ModelVolumeType::MODEL_PART);
            int                              idx       = ObjList_Texture::texNormalPart + off;
            ObjList_Texture::IM_TEXTURE_NAME name      = ObjList_Texture::IM_TEXTURE_NAME(idx);
            ImVec2                           type_icon_size(16.0f * view_scale, 16.0f * view_scale);

            ImTextureID icon_id = m_texture.get_custom_texture_id(name, node_selected);
            ImVec2      uv0(0.0f, 0.0f);
            ImVec2      uv1(1.0f, 1.0f);
            if (!icon_id) {
                icon_id = normal_id;
                uv0     = m_texture.get_texture_uv0(name, node_selected);
                uv1     = m_texture.get_texture_uv1(name, node_selected);
            }

            ImGui::PushID((node_label + "name_button").c_str());

            left_clicked       = ImGui::ImageTextButton(ImVec2(-FLT_MIN, type_icon_size.y), node_name, icon_id, type_icon_size, uv0, uv1, 0);
            bool right_clicked = ImGui::IsItemClicked(ImGuiMouseButton_Right);
            const bool open_context_menu = imgui_item_context_menu_requested();
            bool left_draged   = false;

            // Our buttons are both drag sources and drag targets here!
            if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_None)) {
                // Set payload to carry the index of our item (could be anything)
                ImGui::SetDragDropPayload(make_drag_drop_payload_label(node).c_str(), &node, sizeof(node));

                // Display preview (could be anything, e.g. when dragging an image we could decide to display
                // the filename and a small preview of the image, etc.)
                ImTextureID drag_id = m_texture.get_custom_texture_id(name, /*selected*/ false);
                ImVec2      drag_uv0(0.0f, 0.0f);
                ImVec2      drag_uv1(1.0f, 1.0f);
                if (!drag_id) {
                    drag_id  = normal_id;
                    drag_uv0 = m_texture.get_texture_uv0(name, false);
                    drag_uv1 = m_texture.get_texture_uv1(name, false);
                }
                ImGui::ImageTextButton(type_icon_size, node_name, drag_id, type_icon_size, drag_uv0, drag_uv1, 0);

                ImGui::EndDragDropSource();

                wxDataViewEvent ev(wxEVT_DATAVIEW_ITEM_BEGIN_DRAG, this, wxDataViewItem(node));
                OnBeginDrag(ev);

                left_draged = true;
            }

            if (ImGui::BeginDragDropTarget()) {
                const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(make_drag_drop_payload_label(node).c_str());
                if (payload) {
                    wxDataViewEvent ev(wxEVT_DATAVIEW_ITEM_DROP, this, wxDataViewItem(node));
                    OnDrop(ev);
                }
                ImGui::EndDragDropTarget();
            }

            if (ImGui::IsItemHovered()) {
                ImVec4 text_color = is_dark ? ImVec4(1.0, 1.0, 1.0, 1.0) : ImVec4(0.2, 0.2, 0.2, 1.0);
                ImGui::PushStyleColor(ImGuiCol_Text, text_color);
                ImGui::SetTooltip("%s", node_name);
                ImGui::PopStyleColor();
            }

            ImGui::PopID();

            // --- auto scroll to selection (one-shot) ---
            consume_scroll_request_imgui(node);

            handle_obj_list_select_event(left_clicked, right_clicked, open_context_menu, left_draged, shift_press, node_selected, node, sels);
        }

        ImGui::PopStyleVar(1);

    } else if (type & ItemType::itLayerRoot || type & ItemType::itLayer || type & ItemType::itInfo) {
        ObjList_Texture::IM_TEXTURE_NAME name;
        if (type & ItemType::itLayerRoot) {
            name = ObjList_Texture::texLayerRoot;
        } else if (type & ItemType::itLayer) {
            name = ObjList_Texture::texLayerLeaf;
        } else {
            name = ObjList_Texture::texCutConnector;
        }

        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0, 0.0));

        ImTextureID normal_id = m_texture.get_texture_id();

        ImTextureID icon_id = (name == ObjList_Texture::texLayerRoot) ? m_texture.get_custom_texture_id(name, node_selected) : nullptr;
        ImVec2      uv0(0.0f, 0.0f);
        ImVec2      uv1(1.0f, 1.0f);
        if (!icon_id) {
            icon_id = normal_id;
            uv0     = m_texture.get_texture_uv0(name, node_selected);
            uv1     = m_texture.get_texture_uv1(name, node_selected);
        }

        ImGui::PushID((node_label + "name_button").c_str());

        ImVec2 type_icon_size(16.0f * view_scale, 16.0f * view_scale);
        // Keep the original (larger) icon size for layer range items under the height range modifier.
        const ImVec2& label_icon_size = (type & ItemType::itLayer) ? icon_size : type_icon_size;
        ImGui::ImageTextButton(ImVec2(-FLT_MIN, label_icon_size.y), node_name, icon_id, label_icon_size, uv0, uv1, 0);

        left_clicked       = ImGui::IsItemClicked(ImGuiMouseButton_Left);
        bool right_clicked = ImGui::IsItemClicked(ImGuiMouseButton_Right);

        if (ImGui::IsItemHovered()) {
            ImVec4 text_color = is_dark ? ImVec4(1.0, 1.0, 1.0, 1.0) : ImVec4(0.2, 0.2, 0.2, 1.0);
            ImGui::PushStyleColor(ImGuiCol_Text, text_color);
            ImGui::SetTooltip("%s", node_name);
            ImGui::PopStyleColor();
        }

        ImGui::PopID();

        // --- auto scroll to selection (one-shot) ---
        consume_scroll_request_imgui(node);

        if (left_clicked || right_clicked) {
            select_node(node, node_selected);
        }
        ImGui::PopStyleVar(1);

    } else {
        // name

        ImVec2 fp = style.FramePadding;

        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, fp.y));

        if (type & ItemType::itObject && node->has_lock()) {
            ImGui::PushID((node_label + "cut_button").c_str());

            ObjList_Texture::IM_TEXTURE_NAME name = ObjList_Texture::IM_TEXTURE_NAME::texCut;
            left_clicked                          = ImGui::ImageTextButton(ImVec2(-FLT_MIN, icon_size.y), node_name, normal_id, icon_size,
                                                                           m_texture.get_texture_uv0(name, node_selected),
                                                                           m_texture.get_texture_uv1(name, node_selected), 0);
            ImGui::PopID();
        } 
        else {
            ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
            left_clicked = ImGui::Button((node_name + node_label + "name_button").c_str(), ImVec2(-FLT_MIN, 0));

            // --- auto scroll to selection (one-shot) ---
            consume_scroll_request_imgui(node);

            ImGui::PopStyleVar(1);
        }

        if (ImGui::IsItemHovered()) {
            ImVec4 text_color = is_dark ? ImVec4(1.0, 1.0, 1.0, 1.0) : ImVec4(0.2, 0.2, 0.2, 1.0);
            ImGui::PushStyleColor(ImGuiCol_Text, text_color);
            ImGui::SetTooltip("%s", node_name);
            ImGui::PopStyleColor();
        }

        bool right_clicked = ImGui::IsItemClicked(ImGuiMouseButton_Right);
        const bool open_context_menu = imgui_item_context_menu_requested();
        bool left_draged   = false;
        if (type & ItemType::itObject) {
            // Our buttons are both drag sources and drag targets here!
            if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_None)) {
                // Set payload to carry the index of our item (could be anything)
                ImGui::SetDragDropPayload(make_drag_drop_payload_label(node).c_str(), &node, sizeof(node));

                // Display preview (could be anything, e.g. when dragging an image we could decide to display
                // the filename and a small preview of the image, etc.)

                if (printable_name != ObjList_Texture::IM_TEXTURE_NAME::texCount) {
                    ImGui::ImageTextButton(icon_size, node_name, normal_id, icon_size, m_texture.get_texture_uv0(printable_name, false),
                                           m_texture.get_texture_uv1(printable_name, false), 0);
                }

                ImGui::EndDragDropSource();

                wxDataViewEvent ev(wxEVT_DATAVIEW_ITEM_BEGIN_DRAG, this, wxDataViewItem(node));
                OnBeginDrag(ev);

                left_draged = true;
            }

            if (ImGui::BeginDragDropTarget()) {
                const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(make_drag_drop_payload_label(node).c_str());
                if (payload) {
                    wxDataViewEvent ev(wxEVT_DATAVIEW_ITEM_DROP, this, wxDataViewItem(node));
                    OnDrop(ev);
                }
                ImGui::EndDragDropTarget();
            }
        }

        handle_obj_list_select_event(left_clicked, right_clicked, open_context_menu, left_draged, shift_press, node_selected, node, sels);

        ImGui::PopStyleVar(1);
    }

    int column_count = 2;
    if (node->HasSupportPainting()) {
        column_count++;
    }
    if (node->HasColorPainting()) {
        column_count++;
    }
    if (node->HasSinking()) {
        column_count++;
    }
    if (node->IsActionEnabled()) {
        column_count++;
    }

    if (ImGui::TableGetColumnCount() > column_count) {
        for (size_t i = 0; i < ImGui::TableGetColumnCount() - column_count; i++) {
            ImGui::TableNextColumn();
        }
    }

    // Support

    if (node->HasSupportPainting()) {
        ImGui::TableNextColumn();

        if (m_texture.valid()) {
            ImTextureID normal_id = m_texture.get_texture_id();

            ImGui::PushID((node_label + "support" + std::to_string(ObjList_Texture::IM_TEXTURE_NAME::texSupportPainting)).c_str());

            if (ImGui::ImageButton(normal_id, icon_size,
                                   m_texture.get_texture_uv0(ObjList_Texture::IM_TEXTURE_NAME::texSupportPainting, node_selected),
                                   m_texture.get_texture_uv1(ObjList_Texture::IM_TEXTURE_NAME::texSupportPainting, node_selected), 0) &&
                is_view3D) {
                select_node(node, node_selected);

                auto event = IntEvent(EVT_OBJ_LIST_COLUMN_SELECT, ObjList_Texture::IM_TEXTURE_NAME::texSupportPainting);
                event.SetEventObject(this);
                wxPostEvent(this, event);
            }

            if (is_view3D && ImGui::IsItemHovered()) {
                // Safety check: ensure window size is valid before showing tooltip (fix crash #Top1)
                ImVec2 window_size = ImGui::GetWindowSize();
                if (window_size.x > 0.0f && window_size.y > 0.0f && 
                    !std::isnan(window_size.x) && !std::isnan(window_size.y) &&
                    !std::isinf(window_size.x) && !std::isinf(window_size.y)) {
                    ImVec4 text_color = is_dark ? ImVec4(1.0, 1.0, 1.0, 1.0) : ImVec4(0.2, 0.2, 0.2, 1.0);
                    ImGui::PushStyleColor(ImGuiCol_Text, text_color);
                    ImGui::SetTooltip(_u8L("Click the icon to edit support painting of the object").c_str());
                    ImGui::PopStyleColor();
                }
            }

            ImGui::PopID();
        }
    }

    // Seam
    /*ImGui::TableNextColumn();
    {
        if (ImGui::Button("Seam")) {


        }
    }*/

    // Mmu
    if (node->HasColorPainting()) {
        ImGui::TableNextColumn();

        if (m_texture.valid()) {
            ImTextureID normal_id = m_texture.get_texture_id();

            ImGui::PushID((node_label + "Mmu" + std::to_string(ObjList_Texture::IM_TEXTURE_NAME::texColorPainting)).c_str());

            if (ImGui::ImageButton(normal_id, icon_size,
                                   m_texture.get_texture_uv0(ObjList_Texture::IM_TEXTURE_NAME::texColorPainting, node_selected),
                                   m_texture.get_texture_uv1(ObjList_Texture::IM_TEXTURE_NAME::texColorPainting, node_selected), 0)) {
                if (is_view3D) {
                    if (node && node->HasColorPainting()) {
                        select_node(node, node_selected);

                        auto event = IntEvent(EVT_OBJ_LIST_COLUMN_SELECT, ObjList_Texture::IM_TEXTURE_NAME::texColorPainting);
                        event.SetEventObject(this);
                        wxPostEvent(this, event);
                    }
                }
            }

            if (is_view3D && ImGui::IsItemHovered()) {
                // Safety check: ensure window size is valid before showing tooltip (fix crash #Top1)
                ImVec2 window_size = ImGui::GetWindowSize();
                if (window_size.x > 0.0f && window_size.y > 0.0f && 
                    !std::isnan(window_size.x) && !std::isnan(window_size.y) &&
                    !std::isinf(window_size.x) && !std::isinf(window_size.y)) {
                    ImVec4 text_color = is_dark ? ImVec4(1.0, 1.0, 1.0, 1.0) : ImVec4(0.2, 0.2, 0.2, 1.0);
                    ImGui::PushStyleColor(ImGuiCol_Text, text_color);
                    ImGui::SetTooltip(_u8L("Click the icon to edit color painting of the object").c_str());
                    ImGui::PopStyleColor();
                }
            }

            ImGui::PopID();
        }
    }

    // Sinking
    if (node->HasSinking()) {
        ImGui::TableNextColumn();

        ImTextureID normal_id = m_texture.get_texture_id();

        ImGui::PushID((node_label + "Sinking" + std::to_string(ObjList_Texture::IM_TEXTURE_NAME::texSinking)).c_str());

        if (ImGui::ImageButton(normal_id, icon_size, m_texture.get_texture_uv0(ObjList_Texture::IM_TEXTURE_NAME::texSinking, node_selected),
                               m_texture.get_texture_uv1(ObjList_Texture::IM_TEXTURE_NAME::texSinking, node_selected), 0)) {
            if (is_view3D) {
                if (node && node->HasSinking()) {
                    select_node(node, node_selected);

                    /* auto event = IntEvent(EVT_OBJ_LIST_COLUMN_SELECT, ObjList_Texture::IM_TEXTURE_NAME::texColorPainting);
                     event.SetEventObject(this);
                     wxPostEvent(this, event);*/
                    wxDataViewItem item   = wxDataViewItem(node);
                    Plater*        plater = wxGetApp().plater();
                    GLCanvas3D*    cnv    = plater->canvas3D();
                    int            obj_idx, vol_idx;
                    get_selected_item_indexes(obj_idx, vol_idx, item);
                    if (obj_idx != -1) {
                        Plater::TakeSnapshot(plater, "Shift objects to bed");
                        (*m_objects)[obj_idx]->ensure_on_bed();
                        cnv->reload_scene(true, true);
                        update_info_items(obj_idx);
                        notify_instance_updated(obj_idx);
                    }
                }
            }
        }

        if (is_view3D && ImGui::IsItemHovered()) {
            // Safety check: ensure window size is valid before showing tooltip (fix crash #Top1)
            ImVec2 window_size = ImGui::GetWindowSize();
            if (window_size.x > 0.0f && window_size.y > 0.0f && 
                !std::isnan(window_size.x) && !std::isnan(window_size.y) &&
                !std::isinf(window_size.x) && !std::isinf(window_size.y)) {
                ImVec4 text_color = is_dark ? ImVec4(1.0, 1.0, 1.0, 1.0) : ImVec4(0.2, 0.2, 0.2, 1.0);
                ImGui::PushStyleColor(ImGuiCol_Text, text_color);
                ImGui::SetTooltip(_u8L("Click the icon to shift this object to the bed").c_str());
                ImGui::PopStyleColor();
            }
        }

        ImGui::PopID();
    }

    // undo settings

    if (node->IsActionEnabled()) {
        ImGui::TableNextColumn();

        ImTextureID normal_id = m_texture.get_texture_id();

        ImGui::PushID((node_label + "undo_settings" + std::to_string(ObjList_Texture::IM_TEXTURE_NAME::texEditing)).c_str());

        if (ImGui::ImageButton(normal_id, icon_size, m_texture.get_texture_uv0(ObjList_Texture::IM_TEXTURE_NAME::texEditing, node_selected),
                               m_texture.get_texture_uv1(ObjList_Texture::IM_TEXTURE_NAME::texEditing, node_selected), 0)) {
            if (is_view3D) {
                if (node && node->IsActionEnabled()) {
                    select_node(node, node_selected);

                    /* auto event = IntEvent(EVT_OBJ_LIST_COLUMN_SELECT, ObjList_Texture::IM_TEXTURE_NAME::texColorPainting);
                     event.SetEventObject(this);
                     wxPostEvent(this, event);*/

                    int            obj_idx, vol_idx;
                    wxDataViewItem item = wxDataViewItem(node);
                    get_selected_item_indexes(obj_idx, vol_idx, item);
                    // wxGetApp().plater()->PopupObjectTable(obj_idx, vol_idx, mouse_pos);
                    if (m_objects_model->GetItemType(item) & itPlate)
                        dynamic_cast<TabPrintPlate*>(wxGetApp().get_plate_tab())->reset_model_config();
                    else if (m_objects_model->GetItemType(item) & itLayer)
                        dynamic_cast<TabPrintLayer*>(wxGetApp().get_layer_tab())->reset_model_config();
                    else
                        dynamic_cast<TabPrintModel*>(wxGetApp().get_model_tab(vol_idx >= 0))->reset_model_config();
                }
            }
        }

        if (is_view3D && ImGui::IsItemHovered()) {
            // Safety check: ensure window size is valid before showing tooltip (fix crash #Top1)
            ImVec2 window_size = ImGui::GetWindowSize();
            if (window_size.x > 0.0f && window_size.y > 0.0f && 
                !std::isnan(window_size.x) && !std::isnan(window_size.y) &&
                !std::isinf(window_size.x) && !std::isinf(window_size.y)) {
                ImVec4 text_color = is_dark ? ImVec4(1.0, 1.0, 1.0, 1.0) : ImVec4(0.2, 0.2, 0.2, 1.0);
                ImGui::PushStyleColor(ImGuiCol_Text, text_color);
                ImGui::SetTooltip(_u8L("Click the icon to reset all settings of the object").c_str());
                ImGui::PopStyleColor();
            }
        }

        ImGui::PopID();
    }

    // extruder
    ImGui::TableNextColumn();
    {
        wxString ext = node->GetExtruder();
        if (!ext.empty()) {
            std::vector<std::string> extruder_colors;
            std::vector<std::string> ext_names;
            std::vector<ImVec4>      color_values;
            std::vector<ImVec4>      text_colors;
            std::vector<FilamentColorAppearance::Appearance> appearances;
            const auto draw_appearance = [](const FilamentColorAppearance::Appearance& appearance,
                                            ImVec2 origin, float width, float height, bool rounded) {
                if (!appearance.special()) return;
                auto* draw = ImGui::GetWindowDrawList();
                const int w = std::max(1, static_cast<int>(width));
                const int h = std::max(1, static_cast<int>(height));
                const float radius = rounded ? height / 2.f : 0.f;
                for (int y = 0; y < h; ++y) {
                    const float dy = y + 0.5f - radius;
                    const float inset = rounded ? radius - std::sqrt(std::max(0.f, radius * radius - dy * dy)) : 0.f;
                    const int left = std::max(0, static_cast<int>(std::ceil(inset)));
                    const int right = std::min(w, static_cast<int>(std::floor(width - inset)));
                    for (int x = left; x < right;) {
                        const auto c = FilamentColorAppearance::pixel(appearance, x, y, w, std::max(2, h / 4));
                        int end = x + 1;
                        while (end < right && FilamentColorAppearance::equal(c,
                            FilamentColorAppearance::pixel(appearance, end, y, w, std::max(2, h / 4)))) ++end;
                        draw->AddRectFilled(ImVec2(origin.x + x, origin.y + y), ImVec2(origin.x + end, origin.y + y + 1), IM_COL32(c.Red(), c.Green(), c.Blue(), 255));
                        x = end;
                    }
                }
            };
            const auto draw_outlined_text = [](ImVec2 position, ImU32 color, const char* label) {
                auto* draw = ImGui::GetWindowDrawList();
                const ImVec4 foreground = ImGui::ColorConvertU32ToFloat4(color);
                const ImU32 outline = (foreground.x + foreground.y + foreground.z < 1.5f)
                    ? IM_COL32(255, 255, 255, 255) : IM_COL32(0, 0, 0, 255);
                draw->AddText(ImVec2(position.x - 1, position.y), outline, label);
                draw->AddText(ImVec2(position.x + 1, position.y), outline, label);
                draw->AddText(ImVec2(position.x, position.y - 1), outline, label);
                draw->AddText(ImVec2(position.x, position.y + 1), outline, label);
                draw->AddText(position, color, label);
            };

            if (volume_type == ModelVolumeType::PARAMETER_MODIFIER || type & ItemType::itLayer) {
                appearances.push_back({});
                extruder_colors.emplace_back("#ffffff");
                ext_names.emplace_back(_u8L("default"));
                color_values.emplace_back(ImVec4(0.0, 0.0, 0.0, 0.0));
                text_colors.emplace_back(ImVec4(0.0, 0.0, 0.0, 1.0));
            }
            std::vector<std::string> config_extruder_colors =
                wxGetApp().plater()->get_extruder_colors_from_plater_config(); // like "#0834f1", ...
            const size_t structured_count = std::min(
                config_extruder_colors.size(), size_t(filaments_count()));
            for (size_t i = 0; i < structured_count; i++) {
                const std::string& sub_string = config_extruder_colors.at(i);
                extruder_colors.emplace_back(sub_string);

                size_t t = i + 1;
                ext_names.emplace_back(std::to_string(t));

                wxColor wxc = FilamentColorAppearance::parse(sub_string);
                appearances.push_back(FilamentColorAppearance::resolve(i, wxc));
                if (appearances.back().special())
                    wxc = FilamentColorAppearance::pixel(appearances.back(), 25, 10, 50, 5);
                ImVec4 color_v4 = ImVec4(wxc.Red() / 255.0, wxc.Green() / 255.0, wxc.Blue() / 255.0, 1.0);
                color_values.emplace_back(color_v4);

                if (appearances.back().special()) {
                    const wxColour foreground = FilamentColorAppearance::foreground(appearances.back());
                    const float gray = foreground == *wxBLACK ? 0.0f : 1.0f;
                    text_colors.emplace_back(ImVec4(gray, gray, gray, 1.0f));
                } else {
                    const float gray = color_v4.x * 0.299f + color_v4.y * 0.587f + color_v4.z * 0.114f;
                    text_colors.emplace_back(gray > 0.5f ? ImVec4(0, 0, 0, 1) : ImVec4(1, 1, 1, 1));
                }
            }

            int ext_idx = 0;

            if (volume_type == ModelVolumeType::PARAMETER_MODIFIER || type & ItemType::itLayer) {
                if (ext == _(L("default"))) {
                    ext_idx = 0;
                } else {
                    int k   = atoi(ext.c_str());
                    ext_idx = std::clamp<int>(k, 1, (int) extruder_colors.size() - 1);
                }

            } else {
                int k   = atoi(ext.c_str());
                ext_idx = k > 0 ? (k - 1) : 0;
                ext_idx = std::min<int>(ext_idx, (int) extruder_colors.size() - 1);
            }

            ImVec2 pos   = ImGui::GetCursorPos();
            ImVec2 p_min = ImGui::GetCursorScreenPos();

            const ImVec4& filament_color = color_values.at(ext_idx);
            const ImVec4& title_color    = text_colors.at(ext_idx);

            ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, filament_color);
            ImGui::PushStyleColor(ImGuiCol_FrameBg, filament_color);
            ImGui::PushStyleColor(ImGuiCol_Text, title_color);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ImGui::GetFrameHeight() / 2.0);

            const float ext_column_width = ImGui::GetColumnWidth();
            ImGui::PushItemWidth(ext_column_width);

            if (ImGui::BeginCombo((std::string(unique_label) + "_combo").c_str(), "",
                                  ImGuiComboFlags_NoArrowButton | ImGuiComboFlags_HeightLargest)) {
                ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0);

                for (int n = 0; n < ext_names.size(); n++) {
                    const std::string& cur_name = ext_names[n];
                    const auto *bundle = wxGetApp().preset_bundle;
                    if (cur_name != _u8L("default") && bundle != nullptr &&
                        !is_user_visible_filament(unsigned(atoi(cur_name.c_str())),
                                                  bundle->filament_presets.size(), bundle->mixed_filaments))
                        continue;

                    const bool is_selected = (ext_idx == n);
                    const int runtime_id = cur_name == _u8L("default") ? 0 : std::atoi(cur_name.c_str());
                    const bool is_assignable =
                        structured_filament_id_is_assignable(runtime_id);

                    const ImVec4  sub_color  = cur_name == _u8L("default") ? ImVec4(0, 0, 0, 0) : color_values.at(n);
                    const ImVec4& text_color = text_colors.at(n);

                    ImGui::PushStyleColor(ImGuiCol_Button, sub_color);
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, sub_color);
                    ImGui::PushStyleColor(ImGuiCol_ButtonActive, sub_color);
                    ImGui::PushStyleColor(ImGuiCol_Text, text_color);
                    ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0, 0, 0, 0));

                    float w     = ImGui::CalcTextSize(_u8L("default").c_str()).x + ImGui::GetStyle().FramePadding.x * 2.0;
                    w           = std::max(w, 50.0f * view_scale);
                    ImVec2 size = ImVec2(w, ImGui::GetFrameHeight());

                    ImVec2 sel_pos = ImGui::GetCursorPos();

                    if (!is_assignable) {
                        ImGui::PushItemFlag(ImGuiItemFlags_Disabled, true);
                        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * 0.5f);
                    }

                    if (ImGui::Selectable(("##" + cur_name).c_str(), is_selected, ImGuiSelectableFlags_None, size) && is_assignable) {
                        if (cur_name == _u8L("default")) {
                            node->SetExtruder(_(L("default")));
                        } else {
                            node->SetExtruder(ext_names[n]);
                        }

                        wxDataViewItem item = wxDataViewItem(node);
                        if (m_objects_model->GetItemType(item) == ItemType::itObject)
                            m_objects_model->UpdateVolumesExtruderBitmap(item, true);
                        update_filament_in_config(item);
                    }

                    ImGui::SetCursorPos(sel_pos);

                    if (cur_name == _u8L("default")) {
                        ImVec2 pp     = ImGui::GetCursorPos();
                        auto   tex_id = DispConfig().getTextureId(DispConfig::e_tt_retangle_transparent, false, false);
                        ImGui::Image(tex_id, size);
                        ImGui::SetCursorPos(pp);
                    }

                    const ImVec2 badge_pos = ImGui::GetCursorScreenPos();
                    ImGui::Button(cur_name.c_str(), size);
                    if (appearances[n].special()) {
                        draw_appearance(appearances[n], badge_pos, size.x, size.y, false);
                        const ImVec2 text_size = ImGui::CalcTextSize(cur_name.c_str());
                        draw_outlined_text(ImVec2(badge_pos.x + (size.x - text_size.x) / 2,
                            badge_pos.y + (size.y - text_size.y) / 2), ImGui::ColorConvertFloat4ToU32(text_color), cur_name.c_str());
                    }

                    if (!is_assignable) {
                        ImGui::PopStyleVar();
                        ImGui::PopItemFlag();
                    }
                    ImGui::PopStyleColor(5);

                    // Set the initial focus when opening the combo (scrolling + keyboard navigation focus)
                    if (is_selected)
                        ImGui::SetItemDefaultFocus();
                }
                ImGui::PopStyleVar(1);
                ImGui::EndCombo();
            }

            draw_appearance(appearances.at(ext_idx), p_min, ext_column_width, ImGui::GetFrameHeight(), true);

            // draw border for default extruder
            if (ext == _(L("default"))) {
                /*ImVec4 border_color = ImVec4(110.0f / 255.0f, 110.0f / 255.0f, 114.0f / 255.0f, 1.0f);
                ImGui::PushStyleColor(ImGuiCol_Border, border_color);
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0);

                float rounding = 9;

                ImVec2 p_max = ImVec2(p_min.x + 40.0f * view_scale, p_min.y + ImGui::GetFrameHeight());
                ImGui::RenderFrameBorder(p_min, p_max, rounding);*/

                ImGui::SetCursorPos(pos);
                auto tex_id = DispConfig().getTextureId(DispConfig::e_tt_rounding_transparent, false, false);
                ImGui::Image(tex_id, ImVec2(ext_column_width, ImGui::GetFrameHeight()));

                /*ImGui::PopStyleColor(1);
                ImGui::PopStyleVar(1);*/
            }

            // draw text
            {
                float       item_width    = ImGui::CalcItemWidth();
                std::string ext_name      = ext_names[ext_idx];
                ImVec2      text_size     = ImGui::CalcTextSize(ext_name.c_str());
                bool        need_tooltips = false;
                if (text_size.x > item_width) {
                    const char* ellipsis       = "...";
                    const float ellipsis_width = ImGui::CalcTextSize(ellipsis).x;
                    size_t      name_length    = ext_name.length();
                    for (size_t i = name_length - 1; i >= 0; i--) {
                        std::string sub_name           = ext_name.substr(0, i);
                        std::string name_with_ellipsis = sub_name + ellipsis;
                        const float sub_width          = ImGui::CalcTextSize((name_with_ellipsis).c_str()).x;
                        if (sub_width <= item_width) {
                            ext_name      = name_with_ellipsis;
                            text_size.x   = sub_width;
                            need_tooltips = true;
                            break;
                        }
                    }
                }

                float x = pos.x + (item_width - text_size.x) * 0.5f;
                ImGui::SetCursorPos(ImVec2(x, pos.y + style.FramePadding.y));

                if (appearances.at(ext_idx).special()) {
                    const ImVec2 text_pos = ImGui::GetCursorScreenPos();
                    draw_outlined_text(text_pos, ImGui::ColorConvertFloat4ToU32(title_color), ext_name.c_str());
                }
                ImGui::Text("%s", ext_name.c_str());

                if (need_tooltips) {
                    if (ImGui::IsItemHovered()) {
                        // Safety check: ensure window size is valid before showing tooltip (fix crash #Top1)
                        ImVec2 window_size = ImGui::GetWindowSize();
                        if (window_size.x > 0.0f && window_size.y > 0.0f && 
                            !std::isnan(window_size.x) && !std::isnan(window_size.y) &&
                            !std::isinf(window_size.x) && !std::isinf(window_size.y)) {
                            ImVec4 text_color = is_dark ? ImVec4(1.0, 1.0, 1.0, 1.0) : ImVec4(0.2, 0.2, 0.2, 1.0);
                            ImGui::PushStyleColor(ImGuiCol_Text, text_color);

                            ImGui::SetTooltip("%s", ext_names[ext_idx].c_str());

                            ImGui::PopStyleColor();
                        }
                    }
                }

                ImGui::PopItemWidth();
                ImGui::PopStyleVar(1);
                ImGui::PopStyleColor(3);
            }
        }
    }

    //if (node_selected) {
    //    ensure_current_item_visible_imgui();
    //}

    if (open) {
        auto type = node->GetType();

        if (type & ItemType::itObject || type & ItemType::itLayerRoot) {
            for (int child_n = 0; child_n < count; child_n++)
                render_volume(children[child_n]);
        }

        ImGui::TreePop();
    }

    ImGui::PopStyleColor(1);

    node->set_open(open);
}

void ObjectList::handle_obj_list_select_event(bool                     left_clicked,
                                              bool                     right_clicked,
                                              bool                     open_context_menu,
                                              bool                     left_draged,
                                              bool                     shift_press,
                                              bool                     node_selected,
                                              ObjectDataViewModelNode* node,
                                              wxDataViewItemArray&     selecteds)
{
    if ((left_clicked || left_draged) && !shift_press) {
        select_node(node, node_selected);
    }

    // multi selection when press shift key
    if (left_clicked && shift_press && !node_selected && m_last_selected_item) {
        // has same parent
        ObjectDataViewModelNode* sel        = static_cast<ObjectDataViewModelNode*>(m_last_selected_item.GetID());
        ObjectDataViewModelNode* the_parent = node->GetParent();
        if (the_parent && the_parent == sel->GetParent()) {
            int idx0 = the_parent->GetChildIndex(sel);
            int idx1 = the_parent->GetChildIndex(node);

            int  start       = std::min(idx0, idx1);
            int  end         = std::max(idx0, idx1);
            bool need_update = false;
            for (int j = start; j <= end; j++) {
                ObjectDataViewModelNode* sub_child = the_parent->GetNthChild(j);
                wxDataViewItem           sub_item  = wxDataViewItem(sub_child);
                if (std::find(selecteds.begin(), selecteds.end(), sub_item) == selecteds.end()) {
                    selecteds.push_back(sub_item);
                    need_update = true;
                }
            }
            if (need_update) {
                select_items(selecteds);
                selection_changed();
            }
        }
    }

    // Select on press; the menu may come on release (see imgui_item_context_menu_requested()), for the item under the pointer.
    if ((right_clicked || open_context_menu) && !node_selected)
        select_node(node, node_selected);

    if (open_context_menu) {
        auto event = IntEvent(EVT_OBJ_LIST_COLUMN_SELECT, 0);
        event.SetEventObject(this);
        wxPostEvent(this, event);
    }

    if (left_clicked && node_selected && selecteds.size() == 1 && !shift_press) {
        rename_item();
    }
}

void ObjectList::select_node(ObjectDataViewModelNode* node, bool node_select_state)
{
    if (node != nullptr) {
        m_last_selected_item = wxDataViewItem(node);
#ifdef __WXMSW__
        m_last_selected_column = -1;
#endif //__WXMSW__

        // multi select when CONTROL key press
        if (wxGetKeyState(WXK_CONTROL)) {
            if (node_select_state) {
                Unselect(m_last_selected_item);
            } else {
                Select(m_last_selected_item);
            }
            selection_changed();
        } else {
            // selected_object(n); // avoid set wxwidget focus
            select_item(wxDataViewItem(node));
            // ensure_current_item_visible();
            selection_changed();
        }
    }
}

void GUI::ObjectList::render_current_device_name(const float max_right)
{
    const DM::Device& current_device = DM::DataCenter::Ins().get_current_device_data();
    if (!current_device.valid)
        return;

    std::string device_name             = current_device.name;
    auto        remake_text_to_fit_size = [max_right](const std::string& input_text) {
        const float device_label_max_right   = max_right;
        const float device_label_max_width   = device_label_max_right - ImGui::GetCursorPosX() - ImGui::GetStyle().ItemSpacing.x;
        const float origin_device_name_width = ImGui::CalcTextSize(input_text.c_str()).x;

        if (origin_device_name_width <= device_label_max_width) {
            return input_text;
        } else {
            const char* ellipsis       = "...";
            const float ellipsis_width = ImGui::CalcTextSize(ellipsis).x;
            size_t      name_length    = input_text.length();

            for (size_t i = name_length - 1; i >= 0; i--) {
                std::string sub_name           = input_text.substr(0, i);
                std::string name_with_ellipsis = sub_name + ellipsis;
                const float sub_width          = ImGui::CalcTextSize((name_with_ellipsis).c_str()).x;
                if (sub_width <= device_label_max_width) {
                    return name_with_ellipsis;
                }
            }
        }
        return input_text;
    };

    // display current device name
    /*std::string device_name = RemotePrint::DeviceDB::getInstance().get_current_device_name();
    if (device_name.empty()) {
        std::string tips        = _u8L("No current device");
        std::string remake_text = remake_text_to_fit_size(tips);

        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.0f, 1.0f), remake_text.c_str());

        if (remake_text != tips && ImGui::IsItemHovered()) {
            ImGui::SetTooltip(tips.c_str());
        }

        return;
    }*/

    std::string show_text   = _u8L("Current device:") + " " + device_name;
    std::string remake_text = remake_text_to_fit_size(show_text);

    ImGui::TextColored(ImGuiWrapper::COL_CREALITY, "%s", remake_text.c_str());

    if (ImGui::IsItemHovered()) {
        bool   is_dark    = wxGetApp().dark_mode();
        ImVec4 text_color = is_dark ? ImVec4(1.0, 1.0, 1.0, 1.0) : ImVec4(0.2, 0.2, 0.2, 1.0);
        ImGui::PushStyleColor(ImGuiCol_Text, text_color);
        ImGui::SetTooltip(_u8L("Can be set in the \"Worktop\" or \"Device\"").c_str());
        ImGui::PopStyleColor();
    }
}

static std::string bound_device_mac_for_current_printer_preset()
{
    return get_preset_bound_device_mac(wxGetApp().preset_bundle->printers.get_selected_preset());
}

static void ensure_printer_svg_texture(ImTextureID& texture, unsigned& cached_size, const std::string& resource,
                                       unsigned raster_size, bool linear_filter = false)
{
    if (texture != nullptr && cached_size == raster_size)
        return;

    IMTexture::release_texture(texture);
    cached_size = 0;
    if (!IMTexture::load_from_svg_file(Slic3r::resources_dir() + resource, raster_size, raster_size, texture))
        return;
    cached_size = raster_size;
    if (linear_filter) {
        GLint previous = 0;
        glsafe(::glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous));
        glsafe(::glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(reinterpret_cast<intptr_t>(texture))));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
        glsafe(::glBindTexture(GL_TEXTURE_2D, previous));
    }
}

static void draw_printer_hover_border(ImDrawList* draw_list, const ImVec2& min, const ImVec2& max, float scale)
{
    draw_list->AddRect(min, max, IM_COL32(21, 191, 89, 255),
        6.0f * scale, ImDrawFlags_RoundCornersAll, 1.0f * scale);
}

static std::string fit_legacy_printer_combo_text(const char* value, float scale)
{
    const float width = 225.0f * scale - ImGui::GetCursorPosX() - ImGui::GetStyle().ItemSpacing.x;
    if (ImGui::CalcTextSize(value).x <= width)
        return value;

    wxString text = from_u8(value);
    while (!text.empty()) {
        text.RemoveLast();
        const std::string shortened = into_u8(text) + "...";
        if (ImGui::CalcTextSize(shortened.c_str()).x <= width)
            return shortened;
    }
    return value;
}

static size_t configurable_nozzle_count(const DynamicPrintConfig &printer)
{
    if (!has_nozzle_type_parameters(printer) || !supports_filament_nozzle_constraints(printer))
        return 0;
    const size_t count = physical_nozzle_count(printer);
    return valid_compatibility_nozzle_count(count) && count > 1 ? count : 0;
}

void ObjectList::render_printer_preset_by_ImGui(bool folded_view, bool toolbar_summary, float* nozzle_top)
{
    auto*  canvas    = wxGetApp().plater()->get_current_canvas3D();
    float  scale     = canvas->get_scale();
    ImVec2 icon_size = ImVec2(22 * scale, 22 * scale);

    const ImVec4 transparent(0.0f, 0.0f, 0.0f, 0.0f);
    bool         is_dark = wxGetApp().dark_mode();
    const ImGuiWrapper::ComboListStyle combo_style(scale, is_dark);
    ImGui::PushStyleColor(ImGuiCol_Header, ImGuiWrapper::COL_CREALITY);
    ImVec4 text_color = is_dark ? ImVec4(1.0, 1.0, 1.0, 1.0) : ImVec4(0.2, 0.2, 0.2, 1.0);
    ImGui::PushStyleColor(ImGuiCol_Text, text_color);

    // Check if should disable printer preset selection (for gcode/gcode.3mf mode)
    bool should_disable_combo = wxGetApp().plater()->only_gcode_mode() || wxGetApp().plater()->using_exported_file();

    // set preset bundle device by mac
    auto cur_frame_preset_name = wxGetApp().preset_bundle->printers.get_selected_preset_name();
    const bool changed_preset = !cur_frame_preset_name.empty() && m_last_preset_name != cur_frame_preset_name;
    if (changed_preset) {
        const bool first_rendered_preset = m_last_preset_name.empty();
        m_last_preset_name = cur_frame_preset_name;
        m_device_list_dirty_mark = m_device_list_dirty_mark_fluidd = true;
        // The first rendered preset is startup state, not a user preset switch.
        // Keep changed_preset true so the device list is loaded, but do not let an
        // unbound preset overwrite the device restored from deviceInfo.json.
        if (!first_rendered_preset)
            set_cur_device_by_cur_preset();
    }

    static bool                    next_loop_open = false;
    static PrinterMachineKey       pending_machine_key;
    static bool                    management_action_pending = false;
    static PrinterManagementAction pending_management_action = PrinterManagementAction::ManagePrinters;
    if (next_loop_open) {
        next_loop_open = false;
        wxGetApp().plater()->sidebar_printer().select_machine(pending_machine_key);
    }
    if (management_action_pending) {
        const PrinterManagementAction action = pending_management_action;
        management_action_pending = false;
        wxGetApp().plater()->sidebar_printer().execute_printer_management(action);
    }
    const auto draw_printer_options = [&](const PrinterSelectorModel& selector_model) {
        for (const PrinterSelectorSection& section : selector_model.sections) {
            ImGui::PushID(static_cast<int>(section.origin));
            ImGui::Selectable(section.display_name.c_str(), false, ImGuiSelectableFlags_Disabled);
            for (const PrinterMachineItem& item : section.machines) {
                const bool is_selected = selector_model.has_selected_machine && item.key == selector_model.selected_machine;
                ImGui::PushID(item.key.machine_id.c_str());
                if (ImGui::Selectable(item.display_name.c_str(), is_selected)) {
                    next_loop_open      = true;
                    pending_machine_key = item.key;
                }

                if (is_selected)
                    ImGui::SetItemDefaultFocus();
                ImGui::PopID();
            }
            ImGui::PopID();
        }
        for (const PrinterManagementItem& item : selector_model.management_items) {
            ImGui::PushID(static_cast<int>(item.action));
            if (ImGui::Selectable(item.display_name.c_str())) {
                pending_management_action = item.action;
                management_action_pending = true;
                ImGui::CloseCurrentPopup();
                wxGetApp().imgui()->set_requires_extra_frame();
            }
            ImGui::PopID();
        }
    };

    const bool preview = canvas->get_canvas_type() == GLCanvas3D::ECanvasType::CanvasPreview;
    const bool prepare_toolbar = toolbar_summary && !preview;
    const float disclosure_size = (toolbar_summary && preview ? 26.0f : panel_disclosure_icon_size) * scale;
    const unsigned disclosure_raster_size = std::max(1u, static_cast<unsigned>(std::ceil(disclosure_size)));
    if (m_printer_collapse_svg_dark != is_dark) {
        m_printer_collapse_svg_size = 0;
        m_printer_collapse_svg_dark = is_dark;
    }
    if (m_printer_collapse_svg_size != disclosure_raster_size)
        ensure_printer_svg_texture(m_printer_collapse_svg_texture, m_printer_collapse_svg_size,
            std::string("/images/") + panel_disclosure_icon(false, is_dark) + ".svg", disclosure_raster_size);

    const auto draw_disclosure = [&](ImDrawList* draw, const ImVec2& button_pos, const ImVec2& button_size, bool collapsed) {
        const ImVec2 glyph_size(disclosure_size, disclosure_size);
        const ImVec2 glyph_pos = button_pos + (button_size - glyph_size) * 0.5f;
        draw->AddImage(m_printer_collapse_svg_texture, glyph_pos, glyph_pos + glyph_size,
            ImVec2(0.0f, collapsed ? 1.0f : 0.0f), ImVec2(1.0f, collapsed ? 0.0f : 1.0f));
    };

    if (folded_view || toolbar_summary) {
        // Preview keeps the selector and options in one glass window.
        const bool inline_options = !folded_view;
        const ImVec2 start = ImGui::GetCursorScreenPos();
        const float heading_height = GLToolbar::Group_Heading_Height * scale;
        const float model_font_size = 14.0f * scale;
        const float row_width = ImGui::GetContentRegionAvail().x;
        const std::string heading = _u8L("Printer settings");
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const ImU32 heading_color = is_dark ? IM_COL32(255, 255, 255, 255) :
            ImGui::ColorConvertFloat4ToU32(LightTheme::imgui(LightTheme::Role::TextSecondary));
        const float button_side = 28.0f * scale;
        const float gap = GLToolbar::Prepare_Gap * scale;
        const float toolbar_height = GLToolbar::Prepare_Height * scale;
        const float icon_side = PreparePrinterLayout::action_side * scale;
        const ImVec2 control_size = prepare_toolbar ? ImVec2(icon_side, icon_side) : ImVec2(button_side, heading_height);
        const float controls_y = prepare_toolbar ? (toolbar_height - icon_side) * 0.5f : 0.0f;
        const float rightmost_x = row_width - control_size.x;
        const float disclosure_x = prepare_toolbar ? rightmost_x : rightmost_x - control_size.x;
        const float gear_x = prepare_toolbar ? disclosure_x - gap - icon_side : rightmost_x;
        const float wifi_x = prepare_toolbar ? gear_x - gap - icon_side : rightmost_x;
        const bool folded_preview = preview && folded_view;
        const float image_side = (prepare_toolbar ? PreparePrinterLayout::image_side : 38.0f) * scale;
        const ImVec2 image_slot(image_side, image_side);
        const float row_padding = (toolbar_height - image_side) * 0.5f;
        if (prepare_toolbar) {
            ImGui::SetCursorScreenPos(start + ImVec2(0, row_padding));
        } else {
            if (preview && !folded_view) {
                wxGetApp().imgui()->draw_preview_heading(heading, start + ImVec2(0, heading_height * 0.5f),
                                                        disclosure_x - gap, heading_color);
            } else if (!preview) {
                ImFont* font = ImGui::GetFont();
                const ImVec2 size = font->CalcTextSizeA(model_font_size, FLT_MAX, 0.0f, heading.c_str());
                const float x = std::max(0.0f, (row_width - size.x) * 0.5f);
                draw->PushClipRect(start, start + ImVec2(row_width, heading_height), true);
                draw->AddText(font, model_font_size, start + ImVec2(x, (heading_height - size.y) * 0.5f), heading_color, heading.c_str());
                draw->PopClipRect();
            }
            ImGui::Dummy(ImVec2(row_width, folded_preview ? 8.0f * scale : heading_height));
            if (toolbar_summary)
                ImGui::SetCursorScreenPos(start + ImVec2(0.0f, heading_height + 2.0f * scale));
        }
        const ImVec2 row_start = ImGui::GetCursorScreenPos();

        // Preserve the printer image's aspect ratio within its square slot.
        update_printer_model_texture();
        auto& texture = m_png_textures->get(ObjList_Png_Texture_Wrapper::pngTexPrinterModel);
        if (!texture->vaild())
            texture->load_from_png_file(Slic3r::resources_dir() + "/images/printer_default.png", true, GLTexture::None, false);
        if (texture->vaild()) {
            // Covers have different transparent margins. Align the visible printer
            // with the action icons inside the 28 DIP slot on the Prepare toolbar.
            const int w = texture->get_width(), h = texture->get_height();
            const bool fit_cover = prepare_toolbar && !m_printer_cover_bounds.IsEmpty();
            const wxRect source = fit_cover ? m_printer_cover_bounds : wxRect(0, 0, w, h);
            const float image_scale = (fit_cover ? icon_side : image_side) / std::max(source.width, source.height);
            const ImVec2 image_size(source.width * image_scale, source.height * image_scale);
            const ImVec2 image_pos = row_start + (image_slot - image_size) * 0.5f;
            const ImVec2 uv_min(float(source.x) / w, float(source.y) / h);
            const ImVec2 uv_max(float(source.x + source.width) / w, float(source.y + source.height) / h);
            draw->AddImage((ImTextureID) texture->get_id(), image_pos, image_pos + image_size, uv_min, uv_max);
        }

        const PrinterSelectorModel selector = wxGetApp().plater()->sidebar_printer().printer_selector_model();
        const PrinterMachineItem* selected = selector.selected_machine_item();
        const std::string model_name = selected != nullptr ? selected->display_name : cur_frame_preset_name;
        const auto icon_feedback = [&](bool hovered, bool pressed) -> ImU32 {
            if (pressed)
                return is_dark ? IM_COL32(0, 0, 0, 36) : IM_COL32(31, 202, 99, 26);
            if (hovered)
                return is_dark ? IM_COL32(255, 255, 255, 15) : IM_COL32(0, 0, 0, 10);
            return 0;
        };
        const auto draw_icon_feedback = [&](const ImVec2& pos, const ImVec2& size) {
            const ImU32 feedback = icon_feedback(ImGui::IsItemHovered(), ImGui::IsItemActive());
            if (feedback != 0)
                draw->AddRectFilled(pos, pos + size, feedback, 4.0f * scale);
        };
        m_WifiBtn = wxRect();
        m_PrintCombo = wxRect();
        float options_y = row_start.y;

        const auto guide_rect = [&](const ImVec2& pos, const ImVec2& size) {
            const float dpi = canvas->get_canvas_size().get_scale_factor();
            const wxPoint screen = canvas->get_wxglcanvas()->ClientToScreen(
                wxPoint(int(std::round(pos.x / dpi)), int(std::round(pos.y / dpi))));
            return wxRect(wxGetApp().mainframe->ScreenToClient(screen),
                wxSize(int(std::round(size.x / dpi)), int(std::round(size.y / dpi))));
        };
        const float button_y = (image_slot.y - button_side) * 0.5f;
        const float input_height = std::max(settings_process_input_height * scale, ImGui::GetTextLineHeight() + 2.0f * scale);
        const ImVec2 frame_inset(0.0f, prepare_toolbar ? 0.0f : std::max(0.0f, (button_side - input_height) * 0.5f));
        const auto draw_toolbar_button = [&](ImVec2 lo, ImVec2 hi, ImU32 feedback, bool focused, bool disabled) {
            if (prepare_toolbar) {
                if (feedback != 0)
                    draw->AddRectFilled(lo, hi, feedback, 4.0f * scale);
                return;
            }
            lo += frame_inset;
            hi -= frame_inset;
            ImGuiWrapper::draw_panel_input(draw, lo, hi, scale, is_dark, focused, false, disabled);
            if (feedback != 0) {
                const ImVec2 inset(scale, scale);
                draw->AddRectFilled(lo + inset, hi - inset, feedback, 3.0f * scale);
            }
        };
        if (toolbar_summary) {
            const float field_x = image_side + (prepare_toolbar ? gap : 6.0f * scale);
            const float field_width = std::min((prepare_toolbar ? PreparePrinterLayout::field_width : 208.0f) * scale,
                                               wifi_x - gap - field_x);
            if (field_width >= (prepare_toolbar ? 36.0f : 52.0f) * scale) {
                const ImVec2 lo = row_start + ImVec2(field_x, button_y);
                const ImVec2 hi = lo + ImVec2(field_width, button_side);
                const float edit_width = prepare_toolbar ? std::min(button_side, field_width * 0.5f) : button_side;
                const ImVec2 edit_lo(hi.x - edit_width, lo.y);
                const ImVec2 field_hi(edit_lo.x, hi.y);
                if (prepare_toolbar) {
                    m_PrintCombo = guide_rect(lo, field_hi - lo);
                } else if (inline_options) {
                    const float dpi = canvas->get_canvas_size().get_scale_factor();
                    m_PrintCombo = wxRect(int(lo.x / dpi), int((hi.y + 8.0f * scale) / dpi),
                                          int((field_hi.x - lo.x) / dpi), int((hi.y - lo.y) / dpi));
                }
                const ImRect field_frame(lo + frame_inset, field_hi - frame_inset);
                const auto button_flags = should_disable_combo ? ImGuiButtonFlags_Disabled : ImGuiButtonFlags_None;
                ImGui::PushItemFlag(ImGuiItemFlags_Disabled, should_disable_combo);
                ImGui::SetCursorScreenPos(lo);
                const bool open = ImGui::InvisibleButton("##toolbar_printers", field_hi - lo, button_flags);
                const bool hovered = !should_disable_combo && ImGui::IsItemHovered();
                const bool pressed = hovered && ImGui::IsItemActive();

                ImGui::SetCursorScreenPos(edit_lo);
                const bool edit_clicked = ImGui::InvisibleButton("##toolbar_edit_printer", hi - edit_lo, button_flags);
                const bool edit_hovered = !should_disable_combo && ImGui::IsItemHovered();
                const bool edit_pressed = !should_disable_combo && ImGui::IsItemActive();
                ImGui::PopItemFlag();

                if (open)
                    ImGui::OpenPopup("##toolbar_printer_list");
                const bool popup_open = ImGui::IsPopupOpen("##toolbar_printer_list");
                if (prepare_toolbar) {
                    // The selector and pencil share one input frame but keep independent hit targets.
                    ImGuiWrapper::draw_panel_input(draw, lo, hi, scale, is_dark, popup_open, pressed || edit_pressed, should_disable_combo);
                    if ((hovered && !pressed && !popup_open) || edit_hovered) {
                        const ImVec2 inset(scale, scale);
                        draw->AddRectFilled((edit_hovered ? edit_lo : lo) + inset, (edit_hovered ? hi : field_hi) - inset,
                                            icon_feedback(true, pressed || edit_pressed), 3.0f * scale);
                    }
                    const ImVec2 text_pos(lo.x + gap, lo.y + (button_side - ImGui::GetTextLineHeight()) * 0.5f);
                    const float text_end = field_hi.x - icon_side;
                    if (should_disable_combo)
                        ImGui::PushStyleColor(ImGuiCol_Text, is_dark ? IM_COL32(124, 135, 148, 255) : IM_COL32(145, 153, 166, 255));
                    if (text_end > text_pos.x)
                        ImGui::RenderTextEllipsis(draw, text_pos, ImVec2(text_end, hi.y), text_end, text_end, model_name.c_str(), nullptr, nullptr);
                    const ImVec2 arrow(field_hi.x - icon_side * 0.5f, lo.y + button_side * 0.5f);
                    const ImVec2 chevron[] = {arrow + ImVec2(-4, -2) * scale, arrow + ImVec2(0, 2) * scale,
                                             arrow + ImVec2(4, -2) * scale};
                    const ImU32 arrow_ink = should_disable_combo
                        ? (is_dark ? IM_COL32(66, 76, 89, 255) : IM_COL32(197, 209, 220, 255))
                        : ImGui::GetColorU32(ImGuiCol_Text);
                    draw->AddPolyline(chevron, 3, arrow_ink, 0, scale);
                    if (should_disable_combo)
                        ImGui::PopStyleColor();
                    if (hovered && !popup_open && ImGui::CalcTextSize(model_name.c_str()).x > text_end - text_pos.x)
                        ImGui::SetTooltip("%s", model_name.c_str());
                    draw->AddLine(edit_lo + ImVec2(0, gap), ImVec2(edit_lo.x, hi.y - gap),
                                  is_dark ? IM_COL32(61, 71, 84, 255) : IM_COL32(214, 217, 226, 255), scale);
                } else {
                    ImGuiWrapper::draw_panel_selector(draw, field_frame.Min, field_frame.Max, scale, is_dark, model_name.c_str(),
                        {hovered, pressed, popup_open, should_disable_combo});
                    draw_toolbar_button(edit_lo, hi, icon_feedback(edit_hovered, edit_pressed), false, should_disable_combo);
                }
                if (!should_disable_combo && !popup_open)
                    ImGui::RenderNavHighlight(field_frame, ImGui::GetID("##toolbar_printers"), ImGuiNavHighlightFlags_TypeThin);

                if (popup_open) {
                    const float popup_y = prepare_toolbar ? start.y + toolbar_height : field_frame.Max.y + 8.0f * scale;
                    ImGui::SetNextWindowPos(ImVec2(field_frame.Min.x, popup_y), ImGuiCond_Appearing);
                    ImGui::SetNextWindowSizeConstraints(ImVec2(field_hi.x - lo.x, 0.0f),
                        ImVec2(FLT_MAX, ImGui::CalcComboListMaxHeight(13)));
                    if (ImGuiWrapper::begin_combo_list_popup("##toolbar_printer_list")) {
                        if (should_disable_combo)
                            ImGui::CloseCurrentPopup();
                        else
                            draw_printer_options(selector);
                        ImGui::EndPopup();
                    }
                }
                // The pencil occupies 11.7 of its 20 viewBox units. Match the visible
                // Wi-Fi/text height, keeping the full button as the hit target.
                const float edit_side = std::max(1.0f, std::round(prepare_toolbar ? std::min(edit_width, icon_side) : 18.0f * scale));
                // At an integral 2:1 reduction each sample averages four SVG texels.
                ensure_printer_svg_texture(m_toolbar_printer_edit_texture, m_toolbar_printer_edit_size,
                    "/images/prepare_printer_edit.svg", 2u * static_cast<unsigned>(edit_side), true);
                if (m_toolbar_printer_edit_texture != nullptr) {
                    const ImVec2 glyph_min(std::round(edit_lo.x + (edit_width - edit_side) * 0.5f),
                                           std::round(edit_lo.y + (button_side - edit_side) * 0.5f));
                    const ImU32 edit_color = is_dark ? IM_COL32(219, 219, 219, 255) : IM_COL32(65, 69, 80, 255);
                    draw->AddImage(m_toolbar_printer_edit_texture, glyph_min, glyph_min + ImVec2(edit_side, edit_side),
                                   ImVec2(0, 0), ImVec2(1, 1), edit_color);
                }
                if (edit_clicked)
                    wxGetApp().plater()->sidebar_printer().edit_filament();
            }
        } else {
            wxString short_name = from_u8(model_name);
            const float label_width = std::max(1.0f, row_width - 80.0f * scale);
            bool shortened = false;
            while (!short_name.empty()) {
                const std::string candidate = into_u8(short_name) + (shortened ? "..." : "");
                if (ImGui::GetFont()->CalcTextSizeA(model_font_size, FLT_MAX, 0.0f, candidate.c_str()).x <= label_width)
                    break;
                short_name.RemoveLast();
                shortened = true;
            }
            const std::string label = into_u8(short_name) + (shortened ? "..." : "");
            const ImVec2 label_min = row_start + ImVec2(48.0f * scale, 0.0f);
            const ImVec2 label_max = label_min + ImVec2(label_width, image_slot.y);
            draw->PushClipRect(label_min, label_max, true);
            draw->AddText(ImGui::GetFont(), model_font_size,
                label_min + ImVec2(0.0f, (image_slot.y - model_font_size) * 0.5f), ImGui::GetColorU32(ImGuiCol_Text), label.c_str());
            draw->PopClipRect();
        }

        if (toolbar_summary) {
            const ImVec2 wifi_min = prepare_toolbar ? start + ImVec2(wifi_x, controls_y) : row_start + ImVec2(wifi_x, button_y);
            const ImVec2 wifi_size(control_size.x, control_size.x);
            const ImVec2 wifi_max = wifi_min + wifi_size;
            options_y = prepare_toolbar ? start.y + toolbar_height : wifi_max.y + 8.0f * scale;
            // The bed selector occupies the same first row when there is no nozzle group.
            if (nozzle_top)
                *nozzle_top = options_y;
            ImGui::SetCursorScreenPos(wifi_min);
            const bool wifi_clicked = ImGui::InvisibleButton("##toolbar_connect_device", wifi_size);
            const bool wifi_hovered = ImGui::IsItemHovered();
            const bool wifi_pressed = ImGui::IsItemActive();

            if (wxGetApp().preset_bundle->is_cx_vendor())
                update_printer_device_list_data("Creality", changed_preset);
            else
                update_other_printer_device_list_data(changed_preset);

            const DM::Device& device = DM::DataCenter::Ins().get_current_device_data();
            const bool has_device = device.valid && !device.address.empty();
            if (wifi_clicked) {
                ADD_TEST_RESPONE("WIFI", "ENTRY", 0, "");
                ImGui::OpenPopup("##DeviceList");
            } else if (m_device_list_popup_open_request && !has_device) {
                ImGui::OpenPopup("##DeviceList");
            }
            m_device_list_popup_open_request = false;

            const bool wifi_open = ImGui::IsPopupOpen("##DeviceList");
            const ImU32 wifi_feedback = icon_feedback(wifi_hovered || (prepare_toolbar && wifi_open), wifi_pressed);
            draw_toolbar_button(wifi_min, wifi_max, wifi_feedback, wifi_open, false);

            // Match the Prepare panel's disclosure chevrons. The dark Wi-Fi bitmap is a white mask.
            const ImU32 action_color = is_dark ? IM_COL32(178, 186, 198, 255) : IM_COL32(51, 51, 51, 255);
            const bool show_bound_icon = has_device && !m_device_list_data.datas.empty();
            const bool use_white_wifi = prepare_toolbar || is_dark;
            const auto wifi_icon = show_bound_icon ? ObjList_Png_Texture_Wrapper::pngTexOnlineDevice :
                (use_white_wifi ? ObjList_Png_Texture_Wrapper::pngTexOnlineDeviceDarkGray : ObjList_Png_Texture_Wrapper::pngTexOnlineDeviceGray);
            const char* wifi_resource = show_bound_icon ? "/images/wifi.png" : (use_white_wifi ? "/images/wifi_dark_gray.png" : "/images/wifi_gray.png");
            auto& wifi_texture = m_png_textures->get(wifi_icon);
            if (!wifi_texture->vaild())
                wifi_texture->load_from_png_file(Slic3r::resources_dir() + wifi_resource, true, GLTexture::None, false);
            if (wifi_texture->vaild()) {
                const ImVec2 glyph_size(icon_side, icon_side);
                const ImVec2 glyph_min = wifi_min + (wifi_size - glyph_size) * 0.5f;
                draw->AddImage((ImTextureID)wifi_texture->get_id(), glyph_min, glyph_min + glyph_size,
                               ImVec2(0, 0), ImVec2(1, 1), prepare_toolbar && !show_bound_icon ? action_color : IM_COL32_WHITE);
            }
            if (wifi_hovered && !wifi_open) {
                const auto current = std::find_if(m_device_list_data.datas.begin(), m_device_list_data.datas.end(),
                    [](const auto& item) { return item.second.isCurrent; });
                const std::string tooltip = current == m_device_list_data.datas.end() ? _u8L("Click to bind the device") :
                    (current->second.name.empty() ? current->second.address : current->second.name);
                ImGui::SetTooltip("%s", tooltip.c_str());
            }
            m_WifiBtn = guide_rect(wifi_min, wifi_size);
            render_device_list_popup(ImVec2(wifi_min.x, prepare_toolbar ? options_y : wifi_max.y), scale, is_dark);

            const ImVec2 gear_min = start + ImVec2(gear_x, controls_y);
            ImGui::SetCursorScreenPos(gear_min);
            const bool gear_clicked = ImGui::InvisibleButton("##toolbar_manage_printers", control_size);
            draw_icon_feedback(gear_min, control_size);
            if (prepare_toolbar && ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", heading.c_str());

            ensure_printer_svg_texture(m_toolbar_printer_settings_texture, m_toolbar_printer_settings_size,
                "/images/prepare_printer_settings.svg",
                std::max(1u, static_cast<unsigned>(std::ceil(icon_side))));
            if (m_toolbar_printer_settings_texture != nullptr) {
                const ImVec2 glyph_size(icon_side, icon_side);
                const ImVec2 glyph_min = gear_min + (control_size - glyph_size) * 0.5f;
                draw->AddImage(m_toolbar_printer_settings_texture, glyph_min, glyph_min + glyph_size,
                    ImVec2(0, 0), ImVec2(1, 1), prepare_toolbar ? action_color : heading_color);
            }
            if (prepare_toolbar) {
                const float divider_x = ImGui::GetWindowPos().x + ImGui::GetWindowWidth();
                const float divider_width = prepare_separator_line_width(scale);
                const ImU32 divider_color = is_dark ? IM_COL32(61, 71, 84, 128) : IM_COL32(214, 217, 226, 128);
                ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(divider_x, wifi_min.y),
                    ImVec2(divider_x + divider_width, wifi_max.y), divider_color);
            }

            if (gear_clicked)
                wxGetApp().run_wizard(ConfigWizard::RR_USER, ConfigWizard::SP_PRINTERS);
        }
        const ImVec2 expand_pos = toolbar_summary ? start + ImVec2(disclosure_x, controls_y) :
            row_start + ImVec2(row_width - 26.0f * scale, 0);
        ImGui::SetCursorScreenPos(expand_pos);
        const ImVec2 expand_size = toolbar_summary ? control_size : ImVec2(26, 38) * scale;
        const bool expand = ImGui::InvisibleButton("##expand_printer_settings", expand_size);
        const ImVec2 button_min = ImGui::GetItemRectMin();
        draw_icon_feedback(button_min, expand_size);
        if (m_printer_collapse_svg_texture != nullptr)
            draw_disclosure(draw, button_min, expand_size, m_left_panel_fold);
        if (expand) {
            m_left_panel_fold = !m_left_panel_fold;
            canvas->set_as_dirty();
            canvas->request_extra_frames(3);
            wxGetApp().imgui()->set_requires_extra_frame();
        }
        if (inline_options) {
            ImGui::PopStyleColor(2);
            ImGui::SetCursorScreenPos(ImVec2(row_start.x, options_y));
            render_printer_options_by_ImGui(true);
            return;
        }
        ImGui::SetCursorScreenPos(row_start + ImVec2(0.0f, image_side));
        ImGui::Dummy(ImVec2(row_width, prepare_toolbar ? row_padding : (folded_preview ? 8.0f : 10.0f) * scale));
        ImGui::PopStyleColor(2);
        return;
    }

    // The expanded panel retains all original printer controls.
    float row_start_y = ImGui::GetCursorPosY();
    ImGui::AlignTextToFramePadding();
    ImGui::SetWindowFontScale(1.2f);
    wxGetApp().imgui()->title(_u8L("Printer"), true);
    ImGui::SetWindowFontScale(1.0f);

    ImVec2 collapse_size = ImVec2(24.0f * scale, 24.0f * scale);
    float  buttons_width = icon_size.x + collapse_size.x + ImGui::GetStyle().ItemSpacing.x;
    float  right_edge    = ImGui::GetWindowContentRegionMax().x;
    const float header_height = ImGui::GetFrameHeight();

    ImGui::SameLine();

    float setting_y  = row_start_y + (header_height - icon_size.y) * 0.5f;
    float collapse_y = row_start_y + (header_height - collapse_size.y) * 0.5f;

    ImGui::SetCursorPos(ImVec2(right_edge - buttons_width, setting_y));

    // Setting
    if (!m_texture.valid()) {
        m_texture.init_svg_texture();
    }
    ImTextureID normal_id = m_texture.get_texture_id();
    const ImU32 icon_tint = is_dark ? IM_COL32(214, 214, 220, 255) : IM_COL32(51, 51, 51, 255);


    const float setting_glyph_size = 18.0f * scale;
    const unsigned setting_raster_size = std::max(1u, static_cast<unsigned>(std::ceil(setting_glyph_size)));
    ensure_printer_svg_texture(m_printer_setting_svg_texture, m_printer_setting_svg_size, "/images/setting_dark_default.svg", setting_raster_size);

    ImDrawList* header_draw_list = ImGui::GetWindowDrawList();
    const ImVec2 setting_btn_pos = ImGui::GetCursorScreenPos();
    ImGui::PushID(ObjList_Texture::IM_TEXTURE_NAME::texSetting);
    bool setting_pressed = false;
    bool setting_hovered = false;
    if (m_printer_setting_svg_texture != nullptr) {
        setting_pressed = ImGui::InvisibleButton("##printer_setting_svg", icon_size);
        setting_hovered = ImGui::IsItemHovered();
        const float glyph_inset = (icon_size.x - setting_glyph_size) * 0.5f;
        const ImVec2 glyph_min = setting_btn_pos + ImVec2(glyph_inset, glyph_inset);
        const ImVec2 glyph_max = glyph_min + ImVec2(setting_glyph_size, setting_glyph_size);
        header_draw_list->AddImage(m_printer_setting_svg_texture, glyph_min, glyph_max,
            ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), icon_tint);
    } else if (m_texture.valid()) {
        setting_pressed = ImGui::ImageButton(normal_id, icon_size,
            m_texture.get_texture_uv0(ObjList_Texture::IM_TEXTURE_NAME::texSetting, false),
            m_texture.get_texture_uv1(ObjList_Texture::IM_TEXTURE_NAME::texSetting, false), 0);
        setting_hovered = ImGui::IsItemHovered();
    }

    if (setting_hovered) {
        const ImVec2 setting_btn_max(setting_btn_pos.x + icon_size.x, setting_btn_pos.y + icon_size.y);
        draw_printer_hover_border(header_draw_list, setting_btn_pos, setting_btn_max, scale);
    }

    if (setting_pressed)
        wxGetApp().run_wizard(ConfigWizard::RR_USER, ConfigWizard::SP_PRINTERS);
    ImGui::PopID();

    ImGui::SameLine();
    ImGui::SetCursorPosY(collapse_y);

    // collapse button
    ImGui::PushID(ObjList_Texture::IM_TEXTURE_NAME::texCollapse);
    ImVec2 btn_pos = ImGui::GetCursorScreenPos();
    ImVec2 btn_size = collapse_size;
    bool pressed = ImGui::InvisibleButton("##collapse_btn_rotated", btn_size);
    const bool hovered = ImGui::IsItemHovered();
    if (m_printer_collapse_svg_texture != nullptr) {
        draw_disclosure(header_draw_list, btn_pos, btn_size, false);
    } else if (m_texture.valid()) {
        ImVec2 uv0 = m_texture.get_texture_uv0(ObjList_Texture::IM_TEXTURE_NAME::texCollapse, false);
        ImVec2 uv1 = m_texture.get_texture_uv1(ObjList_Texture::IM_TEXTURE_NAME::texCollapse, false);
        if (folded_view)
            std::swap(uv0.x, uv1.x);
        const ImVec2 uv_tl = uv0;
        const ImVec2 uv_tr(uv1.x, uv0.y);
        const ImVec2 uv_br = uv1;
        const ImVec2 uv_bl(uv0.x, uv1.y);
        header_draw_list->AddImageQuad(normal_id, btn_pos, btn_pos + ImVec2(btn_size.x, 0.0f), btn_pos + btn_size,
            btn_pos + ImVec2(0.0f, btn_size.y), uv_bl, uv_tl, uv_tr, uv_br);
    }
    if (hovered) {
        const ImVec2 btn_max(btn_pos.x + btn_size.x, btn_pos.y + btn_size.y);
        draw_printer_hover_border(header_draw_list, btn_pos, btn_max, scale);
    }
    if (pressed) {
        m_left_panel_fold = !folded_view;
        auto* canvas      = wxGetApp().plater()->get_current_canvas3D();
        if (canvas != nullptr) {
            canvas->set_left_panel_fold(GLCanvas3D::CanvasPreview, m_left_panel_fold);
            canvas->set_as_dirty();
            canvas->request_extra_frames(3);
        }
        wxGetApp().imgui()->set_requires_extra_frame();
    }
    ImGui::PopID();

    const float device_name_max_right = 300.0f * scale;
    //render_current_device_name(device_name_max_right);

    ImGui::Dummy(ImVec2(0, 0));

    /**************************************************************************************/
    // is Creality vendor
    bool isCrealityVendor = wxGetApp().preset_bundle->is_cx_vendor();
    const float wifi_icon_width = icon_size.x;


    // printer model img
    update_printer_model_texture();
    auto& printerTextures = m_png_textures->get(ObjList_Png_Texture_Wrapper::pngTexPrinterModel);
    if (!printerTextures->vaild())
        printerTextures->load_from_png_file(Slic3r::resources_dir() + "/images/printer_default.png", true, GLTexture::None, false);
    ImVec2 modelIconSize   = {24 * scale, 32 * scale};
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {0, 0});
    if (printerTextures->vaild())
    {
        float printer_scale         = std::min(
            modelIconSize.x / printerTextures->get_width(), 
            modelIconSize.y / printerTextures->get_height());
        float scaled_width  = printerTextures->get_width() * printer_scale;
        float scaled_height = printerTextures->get_height() * printer_scale;
        modelIconSize       = {scaled_width, scaled_height};
        ImGui::Image((ImTextureID) printerTextures->get_id(), modelIconSize);
    }
    else
        ImGui::Dummy(modelIconSize);
    ImGui::PopStyleVar(1);
        
    ImGui::SameLine();

    // Printer
    SidebarPrinter&            bar              = wxGetApp().plater()->sidebar_printer();
    const PrinterSelectorModel selector_model   = bar.printer_selector_model();
    const PrinterMachineItem*  selected_machine = selector_model.selected_machine_item();
    
    // Pass in the preview value visible before opening the combo (it could technically be different contents or not pulled from items[])

    ImGuiContext&     g      = *GImGui;
    ImGuiWindow*      window = g.CurrentWindow;
    const ImGuiStyle& style  = g.Style;
    ImVec4 border_color = ImVec4(110.0f / 255.0f, 110.0f / 255.0f, 114.0f / 255.0f, 1.0f);
    // ImGui::PushStyleColor(ImGuiCol_Border, border_color);

    float  rounding            = 4.0f * scale;
    float  item_height         = 22.0f * scale;
    float  pading              = 2.0f * scale;
    float  printer_combo_width = (250.0f * scale - modelIconSize[0] - wifi_icon_width);

    window->DC.CursorPos += {0, modelIconSize[1] / 2 - (item_height + pading * 2.0f) / 2};
    ImVec2 p_min = window->DC.CursorPos; 
    ImVec2 p_max = ImVec2(p_min.x + (280 * scale - modelIconSize[0] - wifi_icon_width), p_min.y + item_height + pading * 2.0f);
    // ImGui::RenderFrameBorder(p_min, p_max, rounding);

    window->DrawList->AddLine(ImVec2(p_min.x + printer_combo_width + 1, p_min.y), ImVec2(p_min.x + printer_combo_width + 1, p_max.y - 1.0),
                              ImGui::GetColorU32(border_color), 1.0f);

    window->DC.CursorPos = window->DC.CursorPos + ImVec2(pading, pading);

    const char* combo_preview_value = "";
    if (selected_machine != nullptr)
        combo_preview_value = selected_machine->display_name.c_str();

    ImGui::PushItemWidth(printer_combo_width);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, transparent);
    ImGui::PushStyleColor(ImGuiCol_Header, ImGuiWrapper::COL_CREALITY);

    bool selected_match = false;

    auto match_func = [](const std::string& device_model, const std::string& preset_model) {
        bool result = (device_model == preset_model);
        if (!result) {
            if (preset_model.length() > device_model.length()) {
                std::string sub = preset_model.substr(preset_model.length() - device_model.length(), device_model.length());
                result          = (sub == device_model);
            }
        }
        return result;
    };

    const DM::Device& current_device = DM::DataCenter::Ins().get_current_device_data();
    std::string       model_name     = current_device.modelName;

    std::string selected_preset_model = (&Slic3r::GUI::wxGetApp().preset_bundle->printers.get_selected_preset().config)
                                            ->opt_string("printer_model");

    if (!model_name.empty() && !selected_preset_model.empty()) {
        selected_match = match_func(model_name, selected_preset_model);
    }

    if (selected_match) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGuiWrapper::COL_CREALITY);
    }

    auto   p  = ImGui::GetCursorScreenPos(); // ImGui::GetCursorPos();
    #ifdef __APPLE__
    p = ImVec2(p.x/scale,p.y/scale);
    auto   p2 = ImVec2(p.x + 200, p.y + 30.0f);
    wxRect rect(p.x, p.y + 34, p2.x - p.x, p2.y - p.y);
    #else
    auto   p2 = ImVec2(p.x + 200 * scale, p.y + 30.0f * scale);
    wxRect rect(p.x, p.y + 34 * scale, p2.x - p.x, p2.y - p.y);
    #endif
  /*  UITour::Instance().AddStep(0, rect, _L("Here you can select and add your printer presets"), "", "userGuide_step1", "", wxRIGHT);*/
    
    // Disable combo when in gcode-only or exported file mode
    // For older ImGui versions, we skip the combo rendering entirely but still show the preview text
    bool click = false;
    if (!should_disable_combo) {
        click = ImGui::CPBBLBeginCombo("##combo_printer", fit_legacy_printer_combo_text(combo_preview_value, scale).c_str(),
                                            ImGuiComboFlags_HeightLargest, 225.0f * scale, 30.0f * scale);
    } else {
        // Show disabled preview text (gray color)
        ImVec4 disabled_color = is_dark ? ImVec4(0.4f, 0.4f, 0.4f, 1.0f) : ImVec4(0.5f, 0.5f, 0.5f, 1.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, disabled_color);
        float current_y = ImGui::GetCursorPosY();
        float target_y  = current_y + (30.0f * scale - ImGui::GetTextLineHeight()) * 0.3f;
        ImGui::SetCursorPosY(target_y);
        // Add left padding to align with the combo box text (accounting for the dropdown arrow area)
        float current_x = ImGui::GetCursorPosX();
        ImGui::SetCursorPosX(current_x + 8.0f * scale);
        ImGui::TextUnformatted(fit_legacy_printer_combo_text(combo_preview_value, scale).c_str());
        ImGui::SetCursorPosY(current_y + 30.0f * scale);
        ImGui::PopStyleColor();
    }
    if (selected_match) {
        ImGui::PopStyleColor();
    }
    m_PrintCombo = rect;
    if (click) {
        draw_printer_options(selector_model);
        ImGui::EndCombo();
    }

    ImGui::PopStyleColor(2);
    ImGui::PopItemWidth();

    {
        if (ImGui::IsItemHovered()) {
            ImGui::PushStyleColor(ImGuiCol_Border, ImGuiWrapper::COL_CREALITY);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Border, border_color);
        }

        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0);
        ImGui::RenderFrameBorder(p_min, p_max, rounding);

        ImGui::PopStyleVar(1);
        ImGui::PopStyleColor();
    }

    ImGui::SameLine();
    auto editWidth = p_max.x - p_min.x - printer_combo_width;
    window->DC.CursorPos.x = p_max.x - editWidth / 2 - icon_size.x / 2;
    window->DC.CursorPos.y = p_min.y + (30.0f * scale - icon_size.y) * 0.3f;
    ImGui::PushID(ObjList_Texture::IM_TEXTURE_NAME::texEdit);

    
    auto itemSize1 = ImGui::GetCursorScreenPos(); // ImGui::GetCursorPos();
    ImTextureID edit_id = normal_id;
    if (m_png_textures) {
        const bool is_dark = wxGetApp().dark_mode();
        const auto tex_idx = is_dark ? ObjList_Png_Texture_Wrapper::pngTexEditDark : ObjList_Png_Texture_Wrapper::pngTexEditLight;
        auto& tex = m_png_textures->get(tex_idx);
        if (tex && !tex->vaild()) {
            const auto png_path =
                is_dark ? (Slic3r::resources_dir() + "/images/edit_dark.png") : (Slic3r::resources_dir() + "/images/edit_light.png");
            tex->load_from_png_file(png_path, true, GLTexture::None, false);
        }
        if (tex && tex->vaild()) {
            edit_id = (ImTextureID) tex->get_id();
        }
    }

    const bool edit_pressed = ImGui::ImageButton(edit_id, icon_size, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), 0);
    const bool edit_hovered = ImGui::IsItemHovered();

    // While the preset settings dialog is open the main window is disabled, so the
    // 3D canvas stops receiving mouse move events and ImGui keeps reporting this
    // button as hovered. Both the hover border and the tooltip would then be redrawn
    // on every frame and stay on screen, so suppress them while the dialog is shown.
    ParamsDialog* params_dlg = wxGetApp().params_dialog();
    const bool edit_hover_active = edit_hovered && !should_disable_combo &&
                                   !(params_dlg != nullptr && params_dlg->IsShown());

    if (edit_hover_active) {
        draw_printer_hover_border(header_draw_list, ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), scale);
    }

    if (edit_pressed) {
        // Only allow editing when not in gcode-only or exported file mode
        if (!should_disable_combo) {
            SidebarPrinter& bar = wxGetApp().plater()->sidebar_printer();
            bar.edit_filament();
        }
    }

    
    if (edit_hover_active) {
        ImVec4 text_color = is_dark ? ImVec4(1.0, 1.0, 1.0, 1.0) : ImVec4(0.2, 0.2, 0.2, 1.0);
        ImGui::PushStyleColor(ImGuiCol_Text, text_color);
        ImGui::SetTooltip(_u8L("Click to edit preset").c_str());
        ImGui::PopStyleColor();
    }

    ImGui::PopID();
    ImVec2 itemSitemSizeize = ImGui::GetItemRectSize();
    #ifdef __APPLE__
    itemSize1 = ImVec2(itemSize1.x/scale,itemSize1.y/scale);
    itemSitemSizeize = ImVec2(itemSitemSizeize.x/scale,itemSitemSizeize.y/scale);
    rect                    = wxRect(itemSize1.x+28 , itemSize1.y + 37 , itemSitemSizeize.x, itemSitemSizeize.y);
    #else
    rect                    = wxRect(itemSize1.x+28 * scale, itemSize1.y + 37 * scale, itemSitemSizeize.x, itemSitemSizeize.y);
    #endif

    m_WifiBtn = rect; 
    // wifi

    auto& wifiTexture = m_png_textures->get(ObjList_Png_Texture_Wrapper::pngTexOnlineDevice);
    if (!wifiTexture->vaild())
    {
        wifiTexture->load_from_png_file(Slic3r::resources_dir() + "/images/wifi.png", true, GLTexture::None, false);
        update_printer_device_list_data("Creality", true);
    }

    auto  texture_type = is_dark ? ObjList_Png_Texture_Wrapper::pngTexOnlineDeviceDarkGray :
                                   ObjList_Png_Texture_Wrapper::pngTexOnlineDeviceGray;
    auto  png_path = is_dark ? Slic3r::resources_dir() + "/images/wifi_dark_gray.png" : Slic3r::resources_dir() + "/images/wifi_gray.png";
    auto& wifiTextureGray = m_png_textures->get(texture_type);
    if (!wifiTextureGray->vaild()) {
        wifiTextureGray->load_from_png_file(png_path, true, GLTexture::None, false);
    }
     
    auto deviceListID = "##DeviceList";
    if (isCrealityVendor) {
        update_printer_device_list_data("Creality",
                                        changed_preset); // changed_preset, when web data drump and changed preset, need update now
    } else {
        update_other_printer_device_list_data(changed_preset);
    }
        ImGui::SameLine();
        auto originCursorY     = window->DC.CursorPos.y;
        window->DC.CursorPos.x = p_max.x + 2.0f * scale;
        window->DC.CursorPos.y = p_min.y + (p_max.y - p_min.y) / 2 - (20.0f * scale)/2;
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {0, 0});
        auto wifi_id = (ImTextureID) wifiTexture->get_id();
        if (m_device_list_data.datas.empty() || 
            !(current_device.valid && !current_device.address.empty()))
            wifi_id = (ImTextureID) wifiTextureGray->get_id();

        const bool wifi_pressed = ImGui::ImageButton(wifi_id, {20.0f * scale, 20.0f * scale});
        const bool wifi_hovered = ImGui::IsItemHovered();
        const ImVec2 wifi_btn_min = ImGui::GetItemRectMin();
        const ImVec2 wifi_btn_max = ImGui::GetItemRectMax();

        if (wifi_pressed)
        {
            ADD_TEST_RESPONE("WIFI", "ENTRY", 0, "");
            // update printer list
            ImGui::OpenPopup(deviceListID);
        }

        if (m_device_list_popup_open_request)
        {
            if (!(current_device.valid && !current_device.address.empty()))
                ImGui::OpenPopup(deviceListID);
            m_device_list_popup_open_request = false;
        }
   
        if (m_device_list_popup_opened)
        {
            ImVec4 mask_col    = is_dark ? ImVec4{0.8588, 0.8588, 0.8588, 0.1} : ImVec4{0.5294, 0.5569, 0.6039, 0.1};
            ImU32  mask_colu32 = IM_COL32(mask_col.x * 255, mask_col.y * 255, mask_col.z * 255, mask_col.w * 255);
            ImGui::GetCurrentWindow()->DrawList->AddRectFilled(wifi_btn_min, wifi_btn_max, mask_colu32, 4.0 * scale);
        }
        ImGui::PopStyleVar(1);
        if (wifi_hovered) {
            draw_printer_hover_border(header_draw_list, wifi_btn_min, wifi_btn_max, scale);
        }
        const auto current_item = std::find_if(
            m_device_list_data.datas.begin(), m_device_list_data.datas.end(),
            [](const auto& item) { return item.second.isCurrent; });
        if (wifi_hovered) {
            if (current_item != m_device_list_data.datas.end()) {
                const auto& device  = current_item->second;
                const auto& tooltip = device.name.empty() ? device.address : device.name;
                ImGui::SetTooltip("%s", tooltip.c_str());
            } else {
                const auto tooltip = _u8L("Click to bind the device");
                ImGui::SetTooltip("%s", tooltip.c_str());
            }
        }
        
        render_device_list_popup(ImVec2(p_max.x, window->DC.CursorPos.y - 5.0f * scale), scale, is_dark);

        window->DC.CursorPos.y = originCursorY;
        ImGui::Dummy(ImVec2{0, p_max.y - p_min.y});


    /*ImGui::SameLine();

    if (ImGui::Button("##connection_btn", ImVec2(15, 15))) {
        wxWindow* w = dynamic_cast<wxWindow*>(Slic3r::GUI::wxGetApp().mainframe);
        if (w) {
            PhysicalPrinterDialog dlg(w);
            dlg.ShowModal();
        }
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(_u8L("Connection").c_str());
    }*/

    ImGui::Dummy(ImVec2(0, 0));

    ImGui::PopStyleColor(2);
    render_printer_options_by_ImGui(false);
}

void ObjectList::render_printer_options_by_ImGui(bool attached)
{
    const float scale = wxGetApp().plater()->get_current_canvas3D()->get_scale();
    const bool is_dark = wxGetApp().dark_mode();
    const ImGuiWrapper::ComboListStyle combo_style(scale, is_dark);
    const bool should_disable_combo = wxGetApp().plater()->only_gcode_mode() || wxGetApp().plater()->using_exported_file();
    SidebarPrinter& bar = wxGetApp().plater()->sidebar_printer();
    const ImVec4 transparent;
    const ImGuiStyle& style = ImGui::GetStyle();
    const float rounding = 4.0f * scale;
    const float item_height = 22.0f * scale;
    const float padding = 2.0f * scale;
    const ImVec4 border_color(110.0f / 255.0f, 110.0f / 255.0f, 114.0f / 255.0f, 1.0f);
    const ImVec4 text_color = is_dark ? ImVec4(1.0f, 1.0f, 1.0f, 1.0f) : ImVec4(0.2f, 0.2f, 0.2f, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_Header, ImGuiWrapper::COL_CREALITY);
    ImGui::PushStyleColor(ImGuiCol_Text, text_color);

    // Type-based printers show the nozzle group above the bed selector.
    const bool type_nozzle_controls = render_type_nozzle_controls(scale, is_dark);
    if (type_nozzle_controls)
        ImGui::SetCursorPosY(ImGui::GetItemRectMax().y - ImGui::GetWindowPos().y + ImGui::GetScrollY() + 8.0f * scale);
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    const ImVec2 t_pos = window->DC.CursorPos;
    if (!attached)
        window->DC.CursorPos.y += padding;

    const std::string bed_label = _u8L("Bed type");
    const std::string nozzle_label_text = _u8L("Nozzle diameter");
    const float content_width = ImGui::GetContentRegionAvail().x;
    const float combo_height = std::max(26.0f * scale, ImGui::GetTextLineHeight() + 2.0f * scale);
    const float label_width = std::min(
        std::max({ImGui::CalcTextSize(bed_label.c_str()).x + 10.0f * scale,
                  ImGui::CalcTextSize(nozzle_label_text.c_str()).x + 10.0f * scale, content_width * 0.40f}),
        content_width * 0.52f);
    const auto draw_field_label = [&](const std::string& label) {
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const float text_end = pos.x + label_width - 6.0f * scale;
        const bool clipped = ImGui::CalcTextSize(label.c_str()).x > text_end - pos.x;
        ImGui::PushStyleColor(ImGuiCol_Text, is_dark ? IM_COL32(183, 191, 201, 255) :
            ImGui::ColorConvertFloat4ToU32(LightTheme::imgui(LightTheme::Role::TextSecondary)));
        ImGui::RenderTextEllipsis(window->DrawList,
            pos + ImVec2(0.0f, (combo_height - ImGui::GetTextLineHeight()) * 0.5f),
            ImVec2(text_end, pos.y + combo_height), text_end, text_end, label.c_str(), nullptr, nullptr);
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(label_width, combo_height));
        if (clipped && ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", label.c_str());
        ImGui::SameLine(0.0f, 0.0f);
    };

    const auto begin_attached_combo = [&](const char* id, const char* preview, float width, bool enabled) {
        return ImGuiWrapper::begin_panel_combo(id, preview, width, scale, is_dark, enabled, ImGuiComboFlags_HeightLargest);
    };

    std::vector<std::string> bed_types = bar.texts_of_bed_type_list();
    if (!bed_types.empty()) {
        // Bed type
        if (attached) {
            draw_field_label(bed_label);
        } else {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(bed_label.c_str());
            ImGui::SameLine();
        }
        const float bed_type_combo_width = attached ? content_width - label_width :
            280.0f * scale - ImGui::GetItemRectSize().x - style.FramePadding.x * 2.0f;
        {
            ImGui::PushItemWidth(bed_type_combo_width);
            ImGui::PushStyleColor(ImGuiCol_FrameBg, transparent);
            ImGui::PushStyleColor(ImGuiCol_Header, ImGuiWrapper::COL_CREALITY);

            int bed_type_selected_idx = bar.get_selection_bed_type(); // Here we store our selection data as an index.
            // Pass in the preview value visible before opening the combo (it could technically be different contents or not pulled
            // from items[])
            const char* combo_preview_value = "";
            if (0 <= bed_type_selected_idx && bed_type_selected_idx < bed_types.size()) {
                combo_preview_value = bed_types[bed_type_selected_idx].c_str();
            } else {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " bed_type_selected_idx out of bed_types.size!!"
                                         << "bed_types.size=" << bed_types.size();
                for (int i = 0; i < bed_types.size(); i++) {
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " bed_types[" << i << "]=" << bed_types[i];
                }
                boost::log::core::get()->flush();
            }

            bool bed_type_enabled = bar.get_bed_type_enable_status();
            if (!attached && !bed_type_enabled) {
                ImGui::PushItemFlag(ImGuiItemFlags_Disabled, true);
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.4, 0.4, 0.4, 1.0));
            }

            const bool bed_open = attached
                ? begin_attached_combo("##combo_bed_type", combo_preview_value, bed_type_combo_width, bed_type_enabled)
                : ImGui::BBLBeginCombo("##combo_bed_type", fit_legacy_printer_combo_text(combo_preview_value, scale).c_str(),
                                     ImGuiComboFlags_HeightLargest, 200.0f * scale, 30.0f * scale);
            if (bed_open) {
                for (int n = 0; n < bed_types.size(); n++) {
                    const bool is_selected = (bed_type_selected_idx == n);
                    if (ImGui::Selectable(bed_types[n].c_str(), is_selected)) {
                        BOOST_LOG_TRIVIAL(warning) << "n=" << n << "; bed_types=" << bed_types[n].c_str();
                        bar.select_bed_type(n);
                    }
                    // Set the initial focus when opening the combo (scrolling + keyboard navigation focus)
                    if (is_selected)
                        ImGui::SetItemDefaultFocus();
                }

                ImGui::EndCombo();
            }
            if (!attached && !bed_type_enabled) {
                ImGui::PopStyleColor();
                ImGui::PopItemFlag();
            }

            ImGui::PopStyleColor(2);
            ImGui::PopItemWidth();

            if (!attached) {
                const ImVec2 min = ImGui::GetItemRectMin();
                const bool hovered = ImGui::IsItemHovered();
                if (hovered)
                    ImGui::SetTooltip("%s", combo_preview_value);

                ImGui::PushStyleColor(ImGuiCol_Border, hovered ? ImGuiWrapper::COL_CREALITY : border_color);
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
                const ImVec2 frame_min(min.x - 1.0f, t_pos.y);
                const ImVec2 frame_max = frame_min + ImVec2(bed_type_combo_width + 2.0f, item_height + padding * 2.0f);
                ImGui::RenderFrameBorder(frame_min, frame_max, rounding);
                ImGui::PopStyleVar();
                ImGui::PopStyleColor();
            }
        }
    }

    if (type_nozzle_controls) {
        ImGui::PopStyleColor(2);
        return;
    }

    // Nozzle diameter selection. A single-extruder selection switches the
    // actual printer preset; multi-extruder selections update each physical
    // extruder's project variant without changing the printer preset.
    const int nozzle_extruder_count = std::max(1, wxGetApp().preset_bundle->get_printer_extruder_count());
    const bool multi_nozzle_printer = bar.is_multi_extruder();

    const bool legacy_single_nozzle = !multi_nozzle_printer && !wxGetApp().preset_bundle->has_structured_nozzle_variants();
    auto nozzle_label = [legacy_single_nozzle](const NozzleVariantInfo &variant) {
        const std::string specification = legacy_single_nozzle ? variant.variant_id :
            (boost::format("%.1f") % variant.nozzle_diameter).str();
        return specification + "-" + _u8L("Standard");
    };
    const float nozzle_combo_height = attached ? combo_height : 24.0f * scale;
    auto draw_nozzle_combo = [&](int physical_extruder_id, float width) {
        const std::vector<NozzleVariantInfo> variants = bar.nozzle_items(physical_extruder_id);
        if (variants.empty()) {
            ImGui::Dummy(ImVec2(width, nozzle_combo_height));
            return;
        }

        const int selected_variant = bar.get_selection_nozzle_variant(physical_extruder_id);
        const auto selected = std::find_if(variants.begin(), variants.end(), [selected_variant](const NozzleVariantInfo &item) {
            return item.variant_index == selected_variant;
        });
        const std::string preview = selected == variants.end() ? std::string() : nozzle_label(*selected);

        ImGui::PushID(physical_extruder_id);
        bool combo_open = false;
        if (attached) {
            combo_open = begin_attached_combo("##combo_nozzle_variant", preview.c_str(), width, !should_disable_combo);
        } else {
            const ImVec4 combo_border = is_dark ? ImVec4(0.39f, 0.40f, 0.43f, 1.0f)
                                                 : ImVec4(0.64f, 0.67f, 0.71f, 1.0f);
            const float vertical_padding = std::max(1.0f, (nozzle_combo_height - ImGui::GetTextLineHeight()) * 0.5f);
            ImGui::SetNextItemWidth(width);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f * scale, vertical_padding));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 4.0f * scale);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f * scale);
            // Match the printer and bed selectors by showing the sidebar background.
            ImGui::PushStyleColor(ImGuiCol_FrameBg, transparent);
            ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, transparent);
            ImGui::PushStyleColor(ImGuiCol_FrameBgActive, transparent);
            ImGui::PushStyleColor(ImGuiCol_Border, combo_border);
            ImGui::PushStyleColor(ImGuiCol_Button, transparent);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, transparent);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, transparent);
            ImGui::PushStyleColor(ImGuiCol_Header, ImGuiWrapper::COL_CREALITY);
            if (should_disable_combo) {
                ImGui::PushItemFlag(ImGuiItemFlags_Disabled, true);
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            }
            const ImVec2 combo_min = ImGui::GetCursorScreenPos();
            const ImVec2 combo_max = combo_min + ImVec2(width, nozzle_combo_height);
            const float arrow_half_width = 4.0f * scale;
            const float arrow_half_height = 2.5f * scale;
            const ImVec2 arrow_center(combo_max.x - 11.0f * scale, (combo_min.y + combo_max.y) * 0.5f);
            const ImU32 arrow_color = ImGui::GetColorU32(should_disable_combo ? ImGuiCol_TextDisabled : ImGuiCol_Text);
            const float arrow_thickness = std::max(1.0f, 1.4f * scale);
            ImDrawList *combo_draw_list = ImGui::GetWindowDrawList();
            combo_open = ImGui::BeginCombo("##combo_nozzle_variant", preview.c_str(),
                                                      ImGuiComboFlags_HeightLargest | ImGuiComboFlags_NoArrowButton);
            combo_draw_list->AddLine(arrow_center + ImVec2(-arrow_half_width, -arrow_half_height),
                                     arrow_center + ImVec2(0.0f, arrow_half_height), arrow_color, arrow_thickness);
            combo_draw_list->AddLine(arrow_center + ImVec2(0.0f, arrow_half_height),
                                     arrow_center + ImVec2(arrow_half_width, -arrow_half_height), arrow_color, arrow_thickness);
        }
        if (combo_open) {
            for (const NozzleVariantInfo &variant : variants) {
                const bool is_selected = variant.variant_index == selected_variant;
                const std::string label = nozzle_label(variant);
                if (ImGui::Selectable(label.c_str(), is_selected)) {
                    const int target_extruder = physical_extruder_id;
                    const int target_variant = variant.variant_index;
                    wxGetApp().CallAfter([target_extruder, target_variant]() {
                        if (wxGetApp().plater() != nullptr)
                            wxGetApp().plater()->sidebar_printer().select_nozzle_variant(target_extruder,
                                                                                       target_variant);
                    });
                }
                if (is_selected)
                    ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        if (!attached) {
            if (should_disable_combo) {
                ImGui::PopStyleColor();
                ImGui::PopItemFlag();
            }
            ImGui::PopStyleColor(8);
            ImGui::PopStyleVar(3);
        }
        ImGui::PopID();
    };

    auto draw_nozzle_index_badge = [scale](int index, float row_height) {
        const float badge_diameter = 16.0f * scale;
        const float badge_offset_y = std::max(0.0f, (row_height - badge_diameter) * 0.5f);
        const ImVec2 badge_pos = ImGui::GetCursorScreenPos() + ImVec2(0.0f, badge_offset_y);
        const ImVec2 badge_center = badge_pos + ImVec2(badge_diameter * 0.5f, badge_diameter * 0.5f);
        ImGui::Dummy(ImVec2(badge_diameter, row_height));

        ImDrawList *draw_list = ImGui::GetWindowDrawList();
        draw_list->AddCircleFilled(badge_center, badge_diameter * 0.5f, IM_COL32(142, 150, 161, 255), 24);

        const std::string index_text = std::to_string(index + 1);
        const ImVec2 text_size = ImGui::CalcTextSize(index_text.c_str());
        draw_list->AddText(badge_center - text_size * 0.5f, IM_COL32_WHITE, index_text.c_str());
    };

    if (!attached)
        ImGui::Dummy(ImVec2(0.0f, 8.0f * scale));
    if (!multi_nozzle_printer) {
        if (attached) {
            draw_field_label(nozzle_label_text);
            draw_nozzle_combo(0, content_width - label_width);
        } else {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(nozzle_label_text.c_str());
            ImGui::SameLine();
            draw_nozzle_combo(0, 280.0f * scale - ImGui::CalcTextSize(nozzle_label_text.c_str()).x - style.FramePadding.x * 2.0f);
        }
    } else {
        const float total_width = attached ? content_width : 280.0f * scale;
        const float row_start_x = ImGui::GetCursorPosX();
        float header_y = ImGui::GetCursorPosY();
        ImGui::TextUnformatted(nozzle_label_text.c_str());

        const std::string bound_device_mac  = bound_device_mac_for_current_printer_preset();
        const DM::Device& bound_device      = DM::DataCenter::Ins().get_current_device_data();
        const bool        has_bound_device  = !bound_device_mac.empty() && bound_device.valid &&
                                               !bound_device.address.empty() &&
                                               bound_device.mac == bound_device_mac;
        const std::string sync_text         = _u8L("Sync information");
        const float  sync_icon_size = 14.0f * scale;
        const float  sync_spacing   = 5.0f * scale;
        const float  sync_padding_x = 7.0f * scale;
        const float  sync_padding_y = 4.0f * scale;
        const ImVec2 sync_text_size = ImGui::CalcTextSize(sync_text.c_str());
        const ImVec2 sync_content_size(sync_icon_size + sync_spacing + sync_text_size.x,
                                       std::max(sync_icon_size, sync_text_size.y));
        const ImVec2 sync_button_size(sync_content_size.x + sync_padding_x * 2.0f,
                                      sync_content_size.y + sync_padding_y * 2.0f);
        const ImVec4 sync_color = has_bound_device ? ImVec4(21.0f / 255.0f, 192.0f / 255.0f, 89.0f / 255.0f, 1.0f) :
            (is_dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.4f) : ImVec4(0.188f, 0.216f, 0.239f, 0.4f));

        if (attached && ImGui::GetItemRectSize().x + 8.0f * scale + sync_button_size.x > total_width)
            header_y = ImGui::GetCursorPosY();
        ImGui::SetCursorPos(ImVec2(row_start_x + std::max(0.0f, total_width - sync_button_size.x), header_y));
        ImGui::PushID("nozzle_sync_information");
        const bool   sync_pressed = ImGui::InvisibleButton("##button", sync_button_size);
        const bool   sync_hovered = ImGui::IsItemHovered();
        const ImVec2 sync_min     = ImGui::GetItemRectMin();
        const ImVec2 sync_max     = ImGui::GetItemRectMax();

        if (sync_hovered && has_bound_device)
            draw_printer_hover_border(window->DrawList, sync_min, sync_max, scale);

        const unsigned sync_raster_size = std::max(1u, static_cast<unsigned>(std::ceil(sync_icon_size)));
        static ImTextureID sync_texture      = nullptr;
        static unsigned    sync_texture_size = 0;
        ensure_printer_svg_texture(sync_texture, sync_texture_size, "/images/nozzle_sync.svg", sync_raster_size);

        if (sync_texture != nullptr) {
            const float icon_offset_y = std::max(0.0f, (sync_content_size.y - sync_icon_size) * 0.5f);
            const ImVec2 icon_min     = sync_min + ImVec2(sync_padding_x, sync_padding_y + icon_offset_y);
            ImGui::GetWindowDrawList()->AddImage(sync_texture, icon_min,
                                                  icon_min + ImVec2(sync_icon_size, sync_icon_size),
                                                  ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                                                  ImGui::GetColorU32(sync_color));
        }

        const float text_offset_y = std::max(0.0f, (sync_content_size.y - sync_text_size.y) * 0.5f);
        const ImVec2 text_pos = sync_min + ImVec2(sync_padding_x + sync_icon_size + sync_spacing,
                                                  sync_padding_y + text_offset_y);
        ImGui::GetWindowDrawList()->AddText(text_pos, ImGui::GetColorU32(sync_color), sync_text.c_str());
        if (sync_pressed && has_bound_device)
            request_nozzle_information_from_bound_device();
        ImGui::PopID();

        ImGui::SetCursorPosY(header_y + sync_button_size.y);
        const float cell_spacing = 14.0f * scale;
        const int columns = attached && total_width < 194.0f * scale ? 1 : 2;
        const float cell_width = (total_width - (columns - 1) * cell_spacing) / columns;
        const float grid_start_y = ImGui::GetCursorPosY() + 8.0f * scale;
        const float combo_height = nozzle_combo_height;
        const float row_spacing = 6.0f * scale;
        const float badge_width = 16.0f * scale;
        const float badge_combo_spacing = 7.0f * scale;
        for (int i = 0; i < nozzle_extruder_count; ++i) {
            const int row = i / columns;
            const int column = i % columns;
            ImGui::SetCursorPos(ImVec2(row_start_x + column * (cell_width + cell_spacing),
                                      grid_start_y + row * (combo_height + row_spacing)));
            ImGui::BeginGroup();
            draw_nozzle_index_badge(i, combo_height);
            ImGui::SameLine(0.0f, badge_combo_spacing);
            draw_nozzle_combo(i, cell_width - badge_width - badge_combo_spacing);
            ImGui::EndGroup();
        }

        const int nozzle_rows = (nozzle_extruder_count + columns - 1) / columns;
        const float grid_bottom_y = grid_start_y + nozzle_rows * combo_height +
                                    std::max(0, nozzle_rows - 1) * row_spacing;
        ImGui::SetCursorPosY(grid_bottom_y + (attached ? style.ItemSpacing.y : 0.0f));
    }

    ImGui::PopStyleColor(2);
}

static std::string nozzle_diameter_text(double diameter)
{
    return (boost::format("%.1f") % diameter).str();
}

static wxString nozzle_flow_label(NozzleVolumeType flow)
{
    switch (flow) {
    case nvtStandard: return _L("Standard");
    case nvtHighFlow: return _L("High Flow");
    case nvtTPUHighFlow: return _L("TPU High Flow");
    default: return _L("Unknown");
    }
}

class NozzleVariantMenu final : public PopupWindow
{
public:
    using SelectionHandler = std::function<void(const NozzleVariantInfo &)>;

    NozzleVariantMenu(wxWindow *card, std::vector<NozzleVariantInfo> options, const std::string &selected,
                      const wxFont &font, bool is_dark, SelectionHandler on_select)
        : PopupWindow(card, wxBORDER_NONE | wxFRAME_SHAPED | wxPU_CONTAINS_CONTROLS | wxWANTS_CHARS),
          m_selected(selected), m_on_select(std::move(on_select)), m_dark(is_dark)
    {
        SetFont(font);
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        std::stable_sort(options.begin(), options.end(), [](const auto &a, const auto &b) {
            return a.nozzle_diameter < b.nozzle_diameter;
        });
        for (auto &option : options) {
            if (m_rows.empty() || std::abs(option.nozzle_diameter - m_rows.back().front().nozzle_diameter) >= EPSILON)
                m_rows.emplace_back();
            m_rows.back().push_back(std::move(option));
        }

        const int display = wxDisplay::GetFromWindow(card);
        const wxRect work = wxDisplay(display == wxNOT_FOUND ? 0 : display).GetClientArea();
        std::vector<int> type_counts;
        type_counts.reserve(m_rows.size());
        int diameter_width = 0, type_width = 0;
        for (const auto &row : m_rows) {
            type_counts.push_back(int(row.size()));
            diameter_width = std::max(diameter_width, GetTextExtent(diameter_label(row)).x);
            for (const auto &option : row)
                type_width = std::max(type_width, GetTextExtent(nozzle_flow_label(option.nozzle_volume_type)).x);
        }
        m_layout.position(*this, card->GetScreenRect(), work, type_counts, false, NozzleMenuAnchor::BesideCard,
                          diameter_width, type_width);

        Bind(wxEVT_PAINT, &NozzleVariantMenu::paint, this);
#ifdef __WXOSX__
        // Cocoa may deliver motion to the modal owner until the popup becomes key.
        m_pointer_timer.Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
            const auto point = ScreenToClient(wxGetMousePosition());
            if (point != m_last_point) {
                m_last_point = point;
                update_pointer(point);
            }
        });
        Bind(wxEVT_ACTIVATE, [this](wxActivateEvent& event) {
            m_popup_active = event.GetActive();
            if (!m_popup_active && IsShown() && !m_closing)
                DismissAndNotify();
            event.Skip();
        });
#else
        Bind(wxEVT_MOTION, &NozzleVariantMenu::move_pointer, this);
        Bind(wxEVT_ENTER_WINDOW, &NozzleVariantMenu::move_pointer, this);
        Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent &) {
            const wxPoint point = ScreenToClient(wxGetMousePosition());
            if (m_active_diameter < 0 || m_types.Contains(point) || m_type_bridge.Contains(point)) return;
            activate(-1);
            m_highlight_diameter = false;
            m_keyboard_in_types = false;
            Refresh(false);
        });
#endif
        Bind(wxEVT_LEFT_UP, &NozzleVariantMenu::click, this);
        Bind(wxEVT_KEY_DOWN, &NozzleVariantMenu::key_down, this);
    }

    void show()
    {
        SetSize(m_layout.bounds);
        m_layout.shape(*this, m_types, m_type_bridge);
        PopupWindow::Popup(this);
#ifdef __WXOSX__
        m_pointer_timer.Start(20);
#else
        // Match the requested screen position after the window is mapped.
        SetSize(m_layout.bounds);
#endif
        Refresh(false);
    }

protected:
    void OnDismiss() override
    {
        if (m_closing) return;
        m_closing = true;
#ifdef __WXOSX__
        m_pointer_timer.Stop();
#endif
        Destroy();
    }

#ifdef __WXOSX__
    bool ShouldDismissOnTopWindowDeactivate() override
    {
        // The modal owner deactivates before the clicked popup receives activation.
        CallAfter([this] {
            if (!m_closing && IsShown() && !m_popup_active)
                DismissAndNotify();
        });
        return false;
    }
#endif

private:
    using Variants = std::vector<NozzleVariantInfo>;

    static wxString diameter_label(const Variants &row)
    {
        return wxString::FromUTF8(nozzle_diameter_text(row.front().nozzle_diameter)) + " mm";
    }

    int type_count() const { return m_active_diameter < 0 ? 0 : int(m_rows[m_active_diameter].size()); }

    void activate(int row)
    {
        if (m_active_diameter == row) return;
        m_active_diameter = row;
        m_hover_type = -1;
        m_types = m_layout.type_panel(row, type_count());
        m_type_bridge = m_layout.type_bridge(row, m_types);
        m_layout.shape(*this, m_types, m_type_bridge);
    }

    void move_pointer(wxMouseEvent &event) { update_pointer(event.GetPosition()); }

    void update_pointer(const wxPoint& point)
    {
        const int previous_diameter = m_active_diameter;
        const int previous_type = m_hover_type;
        const bool previous_highlight = m_highlight_diameter;
        const int row = m_layout.hit(m_layout.diameters, int(m_rows.size()), point);
        if (row >= 0)
            activate(row);
        else if (!m_types.Contains(point) && !m_type_bridge.Contains(point))
            activate(-1);
        m_highlight_diameter = row >= 0;
        m_hover_type = m_layout.hit(m_types, type_count(), point);
        m_keyboard_in_types = m_hover_type >= 0;
        if (m_active_diameter != previous_diameter || m_hover_type != previous_type || m_highlight_diameter != previous_highlight)
            Refresh(false);
    }

    void select(int row)
    {
        if (m_closing) return;
        const auto option = m_rows[m_active_diameter][row];
        const auto on_select = m_on_select;
        DismissAndNotify();
        on_select(option);
    }

    void click(wxMouseEvent &event)
    {
        const int type = m_layout.hit(m_types, type_count(), event.GetPosition());
        if (type >= 0) {
            select(type);
            return;
        }
        const int diameter = m_layout.hit(m_layout.diameters, int(m_rows.size()), event.GetPosition());
        if (diameter >= 0) {
            activate(diameter);
            m_highlight_diameter = true;
            m_hover_type = -1;
            m_keyboard_in_types = false;
            Refresh(false);
        }
    }

    void key_down(wxKeyEvent &event)
    {
        const int key = event.GetKeyCode();
        if (key == WXK_ESCAPE) {
            DismissAndNotify();
            return;
        }
        if (m_rows.empty()) {
            event.Skip();
            return;
        }
        switch (key) {
        case WXK_UP:
        case WXK_DOWN: {
            const int step = key == WXK_UP ? -1 : 1;
            const int types = type_count();
            if (m_keyboard_in_types && types > 0) {
                m_hover_type = m_hover_type < 0 ? (step > 0 ? 0 : types - 1) : (m_hover_type + step + types) % types;
            } else {
                const int count = int(m_rows.size());
                activate(m_active_diameter < 0 ? (step > 0 ? 0 : count - 1) : (m_active_diameter + step + count) % count);
            }
            break;
        }
        case WXK_RETURN:
        case WXK_NUMPAD_ENTER:
            if (m_keyboard_in_types && m_hover_type >= 0) {
                select(m_hover_type);
                return;
            }
            [[fallthrough]];
        case WXK_RIGHT:
            if (m_active_diameter < 0) activate(0);
            m_keyboard_in_types = true;
            m_hover_type = 0;
            break;
        case WXK_LEFT:
            m_keyboard_in_types = false;
            m_hover_type = -1;
            break;
        default:
            event.Skip();
            return;
        }
        m_highlight_diameter = !m_keyboard_in_types;
        Refresh(false);
    }

    void paint(wxPaintEvent &)
    {
        wxAutoBufferedPaintDC paint(this);
        paint.SetBackground(wxBrush(nozzle_menu_background(m_dark)));
        paint.Clear();
        paint.SetFont(GetFont());
        wxGCDC dc(paint);
        NozzleMenuPainter painter(dc, m_layout, m_dark);

        painter.panel(m_layout.diameters);
        for (size_t i = 0; i < m_rows.size(); ++i) {
            const auto &row = m_rows[i];
            const bool selected = std::any_of(row.begin(), row.end(), [&](const auto &option) { return option.variant_id == m_selected; });
            painter.row(m_layout.item_rect(m_layout.diameters, int(i)), diameter_label(row),
                        NozzleMenuRow::Diameter, selected, m_highlight_diameter && m_active_diameter == int(i), true);
        }

        if (m_active_diameter >= 0) {
            painter.panel(m_types);
            const auto &row = m_rows[m_active_diameter];
            for (size_t i = 0; i < row.size(); ++i)
                painter.row(m_layout.item_rect(m_types, int(i)), nozzle_flow_label(row[i].nozzle_volume_type),
                            NozzleMenuRow::Type, row[i].variant_id == m_selected, m_hover_type == int(i), true);
        }
        painter.draw_labels(paint);
    }

    std::vector<Variants> m_rows;
    std::string m_selected;
    SelectionHandler m_on_select;
    bool m_dark;
    NozzleMenuLayout m_layout;
    wxRect m_types, m_type_bridge;
    int m_active_diameter = -1;
    int m_hover_type = -1;
    bool m_closing = false;
#ifdef __WXOSX__
    wxTimer m_pointer_timer;
    wxPoint m_last_point = wxDefaultPosition;
    bool m_popup_active = false;
#endif
    bool m_highlight_diameter = false;
    bool m_keyboard_in_types = false;
};

static void draw_nozzle_settings_text(wxDC &dc, const wxString &label, const wxFont &font,
                                      const wxColour &color, const wxRect &rect, int align = wxALIGN_LEFT)
{
    if (rect.IsEmpty()) return;
    dc.SetFont(font);
    dc.SetBackgroundMode(wxTRANSPARENT);
    dc.SetTextForeground(color);
    const wxString text = wxControl::Ellipsize(label, dc, wxELLIPSIZE_END, rect.width);
    const wxSize extent = dc.GetTextExtent(text);
    int x = rect.x;
    if (align == wxALIGN_RIGHT)
        x += rect.width - extent.x;
    else if (align == wxALIGN_CENTER_HORIZONTAL)
        x += (rect.width - extent.x) / 2;
    dc.DrawText(text, x, rect.y + (rect.height - extent.y) / 2);
}

struct NozzleSettingsButtonColors
{
    wxColour fill, hover, pressed, border, text, disabled;
    bool show_focus_outline = true;
};

class NozzleSettingsButton final : public wxButton
{
public:
    NozzleSettingsButton(wxWindow *parent, wxWindowID id, const wxString &label, const wxSize &size,
                         const NozzleSettingsButtonColors &colors, const wxBitmapBundle &icon = wxBitmapBundle())
        : wxButton(parent, id, label, wxDefaultPosition, size, wxBORDER_NONE | wxBU_EXACTFIT),
          m_colors(colors), m_icon(icon)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetMinSize(size);
        Bind(wxEVT_PAINT, &NozzleSettingsButton::paint, this);
        Bind(wxEVT_ENTER_WINDOW, [this](wxMouseEvent &event) { m_hover = true; Refresh(); event.Skip(); });
        Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent &event) { m_hover = m_pressed = false; Refresh(); event.Skip(); });
        Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent &event) { m_pressed = true; Refresh(); event.Skip(); });
        Bind(wxEVT_LEFT_UP, [this](wxMouseEvent &event) { m_pressed = false; Refresh(); event.Skip(); });
        Bind(wxEVT_SET_FOCUS, [this](wxFocusEvent &event) { Refresh(); event.Skip(); });
        Bind(wxEVT_KILL_FOCUS, [this](wxFocusEvent &event) { m_pressed = false; Refresh(); event.Skip(); });
    }

private:
    void paint(wxPaintEvent &)
    {
        wxAutoBufferedPaintDC paint(this);
        paint.SetBackground(wxBrush(GetParent()->GetBackgroundColour()));
        paint.Clear();
        const wxRect rect = GetClientRect();
        const wxColour fill = !Slic3r::GUI::enabled_for_paint(*this) ? m_colors.disabled :
            IsEnabled() && m_pressed ? m_colors.pressed : IsEnabled() && m_hover ? m_colors.hover : m_colors.fill;
        const wxColour border = m_colors.show_focus_outline && HasFocus() ? wxColour("#1FCA63") : m_colors.border;
        {
            wxGCDC dc(paint);
            paint_nozzle_rounded_surface(dc, rect, fill, border, border.IsOk() ? FromDIP(1) : 0, FromDIP(4));
            if (m_icon.IsOk()) {
                const wxBitmap bitmap = m_icon.GetBitmapFor(this);
                const int size = FromDIP(16);
                dc.GetGraphicsContext()->DrawBitmap(bitmap, (rect.width - size) / 2, (rect.height - size) / 2, size, size);
            }
        }
        if (!m_icon.IsOk())
            draw_nozzle_settings_text(paint, GetLabel(), ::Label::Body_14, m_colors.text, rect, wxALIGN_CENTER_HORIZONTAL);
    }

    NozzleSettingsButtonColors m_colors;
    wxBitmapBundle m_icon;
    bool m_hover = false;
    bool m_pressed = false;
};

class NozzleSettingsCard final : public wxPanel
{
public:
    NozzleSettingsCard(wxWindow *parent, size_t index, const wxBitmapBundle &icon, bool is_dark)
        : wxPanel(parent, wxID_ANY), m_number(wxString::Format("%u", static_cast<unsigned>(index + 1))),
          m_icon(icon), m_dark(is_dark)
    {
        SetName(_L("Nozzle") + " " + m_number);
        SetFont(::Label::Body_12);
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetBackgroundColour(DialogStyle::Sidebar());
        SetMinSize(FromDIP(wxSize(102, 112)));
        Bind(wxEVT_PAINT, &NozzleSettingsCard::paint, this);
    }

    void set_variant(const NozzleVariantInfo &variant)
    {
        m_diameter = wxString::FromUTF8(nozzle_diameter_text(variant.nozzle_diameter));
        m_type = nozzle_flow_label(variant.nozzle_volume_type);
        SetToolTip(m_type);
        Refresh();
    }

private:
    void paint(wxPaintEvent &)
    {
        wxAutoBufferedPaintDC paint(this);
        paint.SetBackground(wxBrush(GetParent()->GetBackgroundColour()));
        paint.Clear();
        const wxColour fg = DialogStyle::Text();
        const wxColour muted(m_dark ? "#B2BAC6" : "#546275");
        const wxColour border = DialogStyle::Divider();
        const wxPoint icon_pos = FromDIP(wxPoint(6, 8));
        {
            wxGCDC dc(paint);
            paint_nozzle_rounded_surface(dc, GetClientRect(), GetBackgroundColour(), border, FromDIP(1), FromDIP(6));
            if (m_icon.IsOk()) {
                const wxBitmap bitmap = m_icon.GetBitmapFor(this);
                const int icon_size = FromDIP(32);
                dc.GetGraphicsContext()->DrawBitmap(bitmap, icon_pos.x, icon_pos.y, icon_size, icon_size);
            } else {
                dc.SetPen(*wxTRANSPARENT_PEN);
                dc.SetBrush(*wxWHITE_BRUSH);
                dc.DrawCircle(icon_pos + FromDIP(wxPoint(16, 18)), FromDIP(7));
            }
        }
        // The supplied SVG's white disk is centred at (15.9, 18.2) in its 32-unit viewbox.
        const wxSize number_size = FromDIP(wxSize(14, 16));
        const wxPoint number_pos = icon_pos + FromDIP(wxPoint(16, 18)) - wxPoint(number_size.x / 2, number_size.y / 2);
        draw_nozzle_settings_text(paint, m_number, ::Label::Body_10, wxColour("#383D40"),
                                   wxRect(number_pos, number_size), wxALIGN_CENTER_HORIZONTAL);

        const int card_width = GetClientSize().x;
        auto value_row = [&](const wxString &label, const wxString &value, int y) {
            const int x = FromDIP(8);
            const int height = FromDIP(20);
            const int gap = FromDIP(4);
            const int text_width = card_width - 2 * x - gap;
            if (text_width <= 0) return;
            const int label_extent = paint.GetTextExtent(label).x + 1;
            const int value_extent = paint.GetTextExtent(value).x + 1;
            const int label_width = std::min(label_extent, std::max(text_width / 3, text_width - value_extent));
            draw_nozzle_settings_text(paint, label, GetFont(), muted, wxRect(x, FromDIP(y), label_width, height));
            draw_nozzle_settings_text(paint, value, GetFont(), fg,
                                       wxRect(x + label_width + gap, FromDIP(y), text_width - label_width, height), wxALIGN_RIGHT);
        };
        paint.SetFont(GetFont());
        value_row(_L("Diameter"), m_diameter, 46);
        const int inset = FromDIP(6);
        const int width = card_width - 2 * inset;
        if (paint.GetTextExtent(_L("Type")).x + paint.GetTextExtent(m_type).x + FromDIP(22) <= card_width) {
            value_row(_L("Type"), m_type, 74);
        } else {
            draw_nozzle_settings_text(paint, _L("Type"), ::Label::Body_12, muted,
                                      wxRect(inset, FromDIP(68), width, FromDIP(18)));
            draw_nozzle_settings_text(paint, m_type, ::Label::Body_12, fg,
                                      wxRect(inset, FromDIP(86), width, FromDIP(20)), wxALIGN_RIGHT);
        }
    }

    wxString m_number, m_diameter, m_type;
    wxBitmapBundle m_icon;
    bool m_dark;
};

static size_t nozzle_card_columns(size_t count)
{
    // At the existing panel width four cards fit per row. Balance partial rows.
    constexpr size_t max_columns = 4;
    const size_t rows = std::max<size_t>(1, (count + max_columns - 1) / max_columns);
    return (count + rows - 1) / rows;
}

class NozzleSettingsDialog final : public StyledDialog
{
public:
    explicit NozzleSettingsDialog(wxWindow* parent)
        : StyledDialog(parent, wxID_ANY, _L("Nozzle settings"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    {}

    Button* finish_layout(wxSizer* layout)
    {
        auto* ok = AddConfirmFooter(*layout, _L("OK"), true);
        ok->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_OK); });
        SetDialogContentSizer(layout, true);
        SetDefaultItem(ok);
        return ok;
    }

private:
    void on_dpi_changed(const wxRect&) override
    {
        Fit();
        RefreshDialogChrome();
    }
};

static void show_native_nozzle_settings(const std::string &printer_name, const std::vector<std::string> &original)
{
    auto matching_plater = [&]() -> Plater * {
        auto *plater = wxGetApp().plater();
        auto *presets = wxGetApp().preset_bundle;
        if (plater == nullptr || presets == nullptr || plater->only_gcode_mode() || plater->using_exported_file() ||
            presets->printers.get_selected_preset_name() != printer_name ||
            configurable_nozzle_count(presets->printers.get_edited_preset().config) != original.size())
            return nullptr;
        for (size_t i = 0; i < original.size(); ++i)
            if (presets->get_selected_nozzle_variant(i).variant_id != original[i])
                return nullptr;
        return plater;
    };

    auto *plater = matching_plater();
    auto *parent = wxGetApp().mainframe;
    const wxString dialog_name("nozzle_settings_dialog");
    if (plater == nullptr || parent == nullptr || wxWindow::FindWindowByName(dialog_name, parent) != nullptr) return;

    auto &app_config = *wxGetApp().app_config;
    const auto &opened_preset = wxGetApp().preset_bundle->printers.get_selected_preset();
    const std::string device_mac = get_preset_bound_device_mac(opened_preset);
    const bool cfs_supply = DM::k3_cfs_grouping_enabled && has_independent_nozzle_mapping(opened_preset.config);
    const auto reported_cfs = cfs_supply ? DM::DataCenter::Ins().reported_cfs_connection(device_mac) : std::nullopt;
    const auto configured_cfs = cfs_supply ? app_config.get_k3_offline_cfs_connection(opened_preset, device_mac) : std::nullopt;

    auto targets = original;
    std::vector<bool> valid_choices(original.size());
    NozzleSettingsDialog dialog(parent);
    dialog.SetName(dialog_name);
    const bool is_dark = wxGetApp().dark_mode();
    const wxColour foreground = DialogStyle::Text();
    const wxColour muted(is_dark ? "#B2BAC6" : "#546275");

    auto *outer = new wxBoxSizer(wxVERTICAL);
    auto *hint = new wxStaticText(&dialog, wxID_ANY, _L("Set printer nozzle status"));
    hint->SetFont(::Label::Body_13);
    hint->SetForegroundColour(muted);
    hint->SetBackgroundColour(DialogStyle::Surface());
    outer->Add(hint, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, dialog.FromDIP(20));
    outer->AddSpacer(dialog.FromDIP(12));

    // The project disables wxWidgets' SVG backend; use the application's NanoSVG cache.
    BitmapCache icon_cache;
    auto load_icon = [&](const std::string &name, int size, const wxColour &tint = wxColour()) {
        const auto *cached = icon_cache.load_svg(name, 0, dialog.FromDIP(size));
        if (cached == nullptr || !cached->IsOk()) return wxBitmapBundle();

        wxBitmap bitmap = *cached;
        if (tint.IsOk()) {
            wxImage image = bitmap.ConvertToImage();
            if (image.IsOk()) {
                // The pencil is monochrome. Replace its RGB and preserve the alpha edges.
                image.SetRGB(wxRect(wxPoint(0, 0), image.GetSize()), tint.Red(), tint.Green(), tint.Blue());
                bitmap = wxBitmap(image, -1, bitmap.GetScaleFactor());
            }
        }
#ifdef __WXMSW__
        bitmap.SetScaleFactor(dialog.GetDPIScaleFactor());
#endif
        return wxBitmapBundle::FromBitmap(bitmap);
    };
    const wxBitmapBundle nozzle_icon = load_icon("nozzle_cartridge", 32);
    const wxBitmapBundle edit_icon = load_icon("nozzle_edit", 16, is_dark ? wxColour() : muted);

    auto *cards = new wxGridSizer(int(nozzle_card_columns(original.size())), dialog.FromDIP(8), dialog.FromDIP(8));
    outer->Add(cards, 0, wxALIGN_CENTER_HORIZONTAL | wxLEFT | wxRIGHT, dialog.FromDIP(20));

    ComboBox *supply = nullptr;
    if (cfs_supply) {
        auto *supply_row = new wxBoxSizer(wxHORIZONTAL);
        auto *supply_label = new wxStaticText(&dialog, wxID_ANY, _L("Filament supply"));
        supply_label->SetFont(::Label::Body_14);
        supply_label->SetForegroundColour(foreground);
        supply_label->SetBackgroundColour(DialogStyle::Surface());
        supply_row->Add(supply_label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, dialog.FromDIP(12));
        const wxString supply_labels[] = { _L("Direct feed (no CFS)"), _L("CFS attached") };
        supply = new ComboBox(&dialog, wxID_ANY, wxEmptyString, wxDefaultPosition,
                              dialog.FromDIP(wxSize(192, 28)), 2, supply_labels, wxCB_READONLY);
        supply->SetSelection(reported_cfs.value_or(configured_cfs.value_or(false)) ? 1 : 0);
        supply->Enable(!reported_cfs.has_value());
        supply->SetToolTip(_L("Uses the printer's report when available. You can change the saved setting offline."));
        supply_row->Add(supply, 0, wxALIGN_CENTER_VERTICAL);
        outer->Add(supply_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, dialog.FromDIP(20));
    }
    outer->AddSpacer(dialog.FromDIP(20));

    auto *ok = dialog.finish_layout(outer);
    auto *footer = ok->GetParent();
    const NozzleSettingsButtonColors edit_colors{
        DialogStyle::Sidebar(), is_dark ? wxColour("#343C46") : wxColour("#E3E8EF"),
        DialogStyle::SelectedRow(), wxColour(), muted, DialogStyle::Sidebar(), false};

    const auto update_confirm = [&]() {
        ok->Enable(std::all_of(valid_choices.begin(), valid_choices.end(), [](bool valid) { return valid; }));
        ok->Refresh();
    };

    for (size_t i = 0; i < original.size(); ++i) {
        auto choices = plater->sidebar_printer().nozzle_items(int(i));
        valid_choices[i] = std::any_of(choices.begin(), choices.end(), [&](const NozzleVariantInfo &choice) {
            return choice.variant_id == targets[i] && choice.variant_index >= 0;
        });

        auto *card = new NozzleSettingsCard(&dialog, i, nozzle_icon, is_dark);
        card->set_variant(wxGetApp().preset_bundle->get_selected_nozzle_variant(i));
        cards->Add(card, 0);
        footer->MoveAfterInTabOrder(card);
        auto *edit = new NozzleSettingsButton(card, wxID_ANY, _L("Edit"), card->FromDIP(wxSize(24, 24)), edit_colors, edit_icon);
        edit->Move(card->FromDIP(wxPoint(74, 4)));
        edit->SetToolTip(_L("Edit"));
        edit->Enable(!choices.empty());
        edit->Bind(wxEVT_BUTTON,
            [card, &targets, &valid_choices, update_confirm, i, is_dark,
             choices = std::move(choices)](wxCommandEvent &) {
                auto *menu = new NozzleVariantMenu(card, choices, targets[i], card->GetFont(), is_dark,
                    [card, &targets, &valid_choices, update_confirm, i](const NozzleVariantInfo &selected) {
                        targets[i] = selected.variant_id;
                        valid_choices[i] = selected.variant_index >= 0;
                        update_confirm();
                        card->set_variant(selected);
                    });
                menu->show();
            });
    }
    if (supply != nullptr)
        supply->MoveBeforeInTabOrder(footer);

#ifdef __WXGTK__
    // GTK may not know the title bar height yet on the first dialog.
    // Fit the client area so the window decorations cannot clip the footer.
    dialog.GetSizer()->Fit(&dialog);
#else
    dialog.Fit();
#endif
    dialog.SetAffirmativeId(wxID_OK);
    dialog.SetEscapeId(wxID_CANCEL);
    update_confirm();
    dialog.CentreOnParent();
    if (dialog.ShowModal() != wxID_OK) return;

    plater = matching_plater();
    if (plater == nullptr) return;
    const auto &bundle = *wxGetApp().preset_bundle;
    const auto &current_preset = bundle.printers.get_selected_preset();
    if (get_preset_bound_device_mac(current_preset) != device_mac) return;

    const int selection = supply != nullptr ? supply->GetSelection() : wxNOT_FOUND;
    const std::optional<bool> selected_cfs = selection >= 0 ? std::optional<bool>(selection == 1) : std::nullopt;
    if (selected_cfs && !reported_cfs.has_value() && selected_cfs != configured_cfs &&
        !DM::DataCenter::Ins().reported_cfs_connection(device_mac).has_value()) {
        app_config.set_k3_offline_cfs_connection(current_preset, device_mac, selected_cfs);
        plater->schedule_background_process();
    }
    if (targets == original) return;

    auto &sidebar = plater->sidebar_printer();
    const bool multi = multi_nozzle_diameter_mode_enabled(bundle.project_config);
    std::vector<NozzleVariantInfo> nozzles;
    bool diameter_changed = false;
    for (size_t i = 0; i < targets.size(); ++i) {
        const auto choices = sidebar.nozzle_items(int(i));
        const auto chosen = std::find_if(choices.begin(), choices.end(), [&](const NozzleVariantInfo &choice) {
            return choice.variant_id == targets[i];
        });
        if (chosen == choices.end() || chosen->variant_index < 0) return;
        nozzles.push_back(*chosen);
        if (multi && std::abs(chosen->nozzle_diameter - bundle.get_selected_nozzle_variant(i).nozzle_diameter) >= EPSILON)
            diameter_changed = true;
    }
    if (diameter_changed && nozzles.size() > 1) {
        const double diameter = nozzles.front().nozzle_diameter;
        if (std::all_of(nozzles.begin(), nozzles.end(), [diameter](const NozzleVariantInfo &nozzle) {
                return std::abs(nozzle.nozzle_diameter - diameter) < EPSILON;
            })) {
            plater->set_nozzle_diameter_mode(false, nozzle_diameter_text(diameter), {}, &nozzles);
            return;
        }
    }
    sidebar.apply_manual_nozzle_settings(nozzles);
}

void ObjectList::open_nozzle_settings()
{
    auto* plater = wxGetApp().plater();
    const auto* bundle = wxGetApp().preset_bundle;
    if (m_nozzle_settings_dialog_active || plater == nullptr || bundle == nullptr ||
        plater->only_gcode_mode() || plater->using_exported_file())
        return;

    const auto& printer = bundle->printers.get_edited_preset();
    const size_t count = configurable_nozzle_count(printer.config);
    if (count == 0)
        return;

    const wxWeakRef<ObjectList> owner(this);
    m_nozzle_settings_dialog_active = true;
    wxGetApp().CallAfter([owner, printer_name = printer.name, count] {
        auto* list = owner.get();
        if (list == nullptr || list->IsBeingDeleted())
            return;
        const Slic3r::ScopeGuard reset_dialog([owner] {
            if (auto* object_list = owner.get())
                object_list->m_nozzle_settings_dialog_active = false;
            if (auto* current_plater = wxGetApp().plater())
                current_plater->set_current_canvas_as_dirty();
        });

        auto* current_plater = wxGetApp().plater();
        auto* presets = wxGetApp().preset_bundle;
        if (current_plater == nullptr || presets == nullptr ||
            presets->printers.get_selected_preset_name() != printer_name)
            return;

        try {
            if (configurable_nozzle_count(presets->printers.get_edited_preset().config) != count)
                return;
            std::vector<std::string> original;
            original.reserve(count);
            for (size_t i = 0; i < count; ++i)
                original.push_back(presets->get_selected_nozzle_variant(i).variant_id);

            // Paint without the old hover overlay before the modal disables the canvas.
            if (auto* canvas = current_plater->get_current_canvas3D()) {
                canvas->set_as_dirty();
                canvas->render();
            }
            show_native_nozzle_settings(printer_name, original);
        } catch (const ConfigurationError& error) {
            MessageDialog(current_plater, from_u8(error.what()), _L("Nozzle settings"),
                          wxOK | wxICON_ERROR).ShowModal();
        }
    });
}

bool ObjectList::render_type_nozzle_controls(float scale, bool is_dark)
{
    auto *plater = wxGetApp().plater();
    auto *bundle = wxGetApp().preset_bundle;
    const auto &printer = bundle->printers.get_edited_preset();
    const size_t count = configurable_nozzle_count(printer.config);
    if (count == 0)
        return false;

    SidebarPrinter &bar = plater->sidebar_printer();
    const std::string printer_name = printer.name;
    const bool multi = multi_nozzle_diameter_mode_enabled(bundle->project_config);
    const bool read_only = plater->only_gcode_mode() || plater->using_exported_file();
    const auto *base = printer.config.option<ConfigOptionString>("printer_variant");
    const std::string base_diameter = base == nullptr ? std::string() : base->value;
    std::vector<NozzleVariantInfo> installed;
    std::vector<double> diameters;
    for (size_t nozzle = 0; nozzle < count; ++nozzle) {
        installed.push_back(bundle->get_selected_nozzle_variant(nozzle));
        if (multi) continue;
        for (const auto &variant : bar.nozzle_items(int(nozzle))) {
            if (std::none_of(diameters.begin(), diameters.end(), [&](double diameter) {
                    return std::abs(diameter - variant.nozzle_diameter) < EPSILON;
                }))
                diameters.push_back(variant.nozzle_diameter);
        }
    }
    std::sort(diameters.begin(), diameters.end());

    // All writes happen after the ImGui frame; changing the bundle here would
    // invalidate the preset and option references used by the rest of this frame.
    auto request_mode = [printer_name](bool use_multi, const std::string &diameter) {
        wxGetApp().CallAfter([printer_name, use_multi, diameter]() {
            auto *current = wxGetApp().plater();
            if (current != nullptr && wxGetApp().preset_bundle->printers.get_selected_preset_name() == printer_name)
                current->set_nozzle_diameter_mode(use_multi, diameter);
        });
    };
    const float width = ImGui::GetContentRegionAvail().x;
    const float gap = 8.0f * scale;
    const float inset = 8.0f * scale;
    const float inner_width = width - inset * 2.0f;
    const float header_y = inset;
    const float header_height = 24.0f * scale;
    const float diameter_y = header_y + header_height + inset;
    const float diameter_height = 26.0f * scale;
    const bool show_diameter_row = !multi && !diameters.empty();
    const float cards_y = diameter_y + (show_diameter_row ? diameter_height + inset : 0.0f);
    const float card_height = 99.0f * scale;
    const float card_rounding = 4.0f * scale;
    const size_t columns = nozzle_card_columns(count);
    const size_t rows = (count + columns - 1) / columns;
    const float group_height = cards_y + rows * card_height + (rows - 1) * gap + inset;
    const ImU32 accent = IM_COL32(31, 202, 99, 255);
    const ImU32 border = is_dark ? IM_COL32(67, 77, 89, 255) : IM_COL32(214, 224, 233, 255);
    const ImU32 card_bg = is_dark ? IM_COL32(255, 255, 255, 15) : IM_COL32(32, 35, 45, 10);
    const auto feedback = [is_dark](bool selected, bool pressed) {
        const wxColour tint = selected ? scope_switch_feedback_colour(is_dark, true, pressed)
                                       : toolbar_button_feedback_colour(is_dark, pressed);
        return IM_COL32(tint.Red(), tint.Green(), tint.Blue(), tint.Alpha());
    };
    const std::string device_mac = bound_device_mac_for_current_printer_preset();
    const DM::Device &device = DM::DataCenter::Ins().get_current_device_data();
    const bool can_sync = !read_only && !device_mac.empty() && device.valid &&
                          !device.address.empty() && device.mac == device_mac;
    const auto is_nozzle_hovered = [this](ImGuiHoveredFlags flags = ImGuiHoveredFlags_None) {
        return !m_nozzle_settings_dialog_active && ImGui::IsItemHovered(flags);
    };
    ImGui::PushID("type_nozzle_controls");
    const ImVec2 group_start = ImGui::GetCursorScreenPos();
    auto *draw = ImGui::GetWindowDrawList();
    const ImVec2 group_end = group_start + ImVec2(width, group_height);
    // Let the parent glass show through the nozzle group, including its corners.
    draw->AddRect(group_start, group_end, ImGui::GetColorU32(border), card_rounding, 0, scale);
    ImGui::BeginGroup();
    if (read_only) ImGui::PushItemFlag(ImGuiItemFlags_Disabled, true);
    ImGui::SetCursorScreenPos(group_start + ImVec2(inset, header_y));
    const std::string nozzle_title = _u8L("Nozzle");
    draw->AddText(ImGui::GetCursorScreenPos() + ImVec2(0.0f, (header_height - ImGui::GetTextLineHeight()) * 0.5f),
                  ImGui::GetColorU32(ImGuiCol_Text), nozzle_title.c_str());
    const float title_width = ImGui::CalcTextSize(nozzle_title.c_str()).x;
    const std::string single_label = _CTX_utf8(L_CONTEXT("Single", "Nozzle diameter mode"), "Nozzle diameter mode");
    const std::string multiple_label = _CTX_utf8(L_CONTEXT("Multiple", "Nozzle diameter mode"), "Nozzle diameter mode");
    const float settings_size = 22.0f * scale;
    const float header_actions_width = 2.0f * settings_size + gap;
    const float single_width = ImGui::CalcTextSize(single_label.c_str()).x + 12.0f * scale;
    const float multiple_width = ImGui::CalcTextSize(multiple_label.c_str()).x + 12.0f * scale;
    const float pill_width = std::min(inner_width - title_width - header_actions_width - 18.0f * scale,
                                     single_width + multiple_width);
    const ImVec2 pill_start = group_start + ImVec2(inset + title_width + 8.0f * scale, header_y);
    const ImVec2 pill_end = pill_start + ImVec2(pill_width, header_height);
    const ImVec2 rim(scale, scale);
    ImGuiWrapper::draw_scope_switch_capsule(*draw, pill_start, pill_end,
        is_dark ? IM_COL32(86, 99, 114, 255) : IM_COL32(219, 221, 229, 255));
    ImGuiWrapper::draw_scope_switch_capsule(*draw, pill_start + rim, pill_end - rim,
        is_dark ? IM_COL32(37, 42, 50, 255) : IM_COL32(247, 248, 250, 255));
    const float first_segment = pill_width * single_width / (single_width + multiple_width);
    for (int mode = 0; mode < 2; ++mode) {
        const float offset = mode == 0 ? 0.0f : first_segment;
        const float segment_width = mode == 0 ? first_segment : pill_width - first_segment;
        ImGui::SetCursorScreenPos(pill_start + ImVec2(offset, 0.0f));
        ImGui::PushID(mode);
        const bool clicked = ImGui::InvisibleButton("##mode", ImVec2(segment_width, header_height));
        const bool selected = multi == (mode == 1);
        const ImVec2 min = ImGui::GetItemRectMin() + ImVec2(2.0f * scale, 2.0f * scale);
        const ImVec2 max = ImGui::GetItemRectMax() - ImVec2(2.0f * scale, 2.0f * scale);
        if (selected) {
            ImGuiWrapper::draw_scope_switch_capsule(*draw, min, max, accent);
        }
        const bool hovered = is_nozzle_hovered();
        const bool pressed = hovered && ImGui::IsItemActive();
        if (hovered && (selected || pressed)) {
            const wxColour tint = scope_switch_feedback_colour(is_dark, selected, pressed);
            ImGuiWrapper::draw_scope_switch_capsule(*draw, min, max,
                IM_COL32(tint.Red(), tint.Green(), tint.Blue(), tint.Alpha()));
        }
        const std::string &label = mode == 0 ? single_label : multiple_label;
        const float font_size = ImGui::GetFontSize() * std::min(1.0f,
            (segment_width - 6.0f * scale) / std::max(1.0f, ImGui::CalcTextSize(label.c_str()).x));
        auto* font = ImGui::GetFont();
        const ImVec2 extent = font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, label.c_str());
        const auto text_color = ControlFeedback::scope_text(is_dark, hovered && !pressed);
        const ImU32 ink = selected ? IM_COL32_WHITE : IM_COL32(text_color.r, text_color.g, text_color.b, 255);
        draw->AddText(font, font_size, (min + max - extent) * 0.5f, ImGui::GetColorU32(ink), label.c_str());
        if (clicked && !selected) request_mode(mode == 1, {});
        ImGui::PopID();
    }
    const ImVec2 settings_pos = group_start + ImVec2(width - inset - settings_size, header_y);
    const ImVec2 sync_pos = settings_pos - ImVec2(settings_size + gap, 0.0f);
    ImGui::SetCursorScreenPos(sync_pos);
    if (!can_sync && !read_only) ImGui::PushItemFlag(ImGuiItemFlags_Disabled, true);
    if (ImGui::InvisibleButton("##sync_nozzles", ImVec2(settings_size, header_height)) && can_sync)
        request_nozzle_information_from_bound_device();
    if (!can_sync && !read_only) ImGui::PopItemFlag();
    const bool sync_hovered = is_nozzle_hovered(ImGuiHoveredFlags_AllowWhenDisabled);
    const auto draw_feedback = [&](bool selected) {
        draw->AddRectFilled(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                            feedback(selected, ImGui::IsItemActive()), card_rounding);
    };
    if (sync_hovered && can_sync)
        draw_feedback(false);
    if (sync_hovered) ImGui::SetTooltip("%s", _u8L("Sync information").c_str());
    const unsigned icon_raster_size = std::max(1u, unsigned(std::lround(16.0f * scale)));
    if (m_nozzle_sync_svg_texture == nullptr || m_nozzle_sync_svg_size != icon_raster_size) {
        IMTexture::release_texture(m_nozzle_sync_svg_texture);
        m_nozzle_sync_svg_size = 0;
        if (IMTexture::load_from_svg_file_recolor_green(resources_dir() + "/images/refresh.svg",
                icon_raster_size, icon_raster_size, m_nozzle_sync_svg_texture, true))
            m_nozzle_sync_svg_size = icon_raster_size;
    }
    if (m_nozzle_setting_svg_texture == nullptr || m_nozzle_setting_svg_size != icon_raster_size) {
        IMTexture::release_texture(m_nozzle_setting_svg_texture);
        m_nozzle_setting_svg_size = 0;
        if (IMTexture::load_from_svg_file(resources_dir() + "/images/setting_dark_default.svg",
                icon_raster_size, icon_raster_size, m_nozzle_setting_svg_texture))
            m_nozzle_setting_svg_size = icon_raster_size;
    }
    const auto draw_header_icon = [&](ImTextureID texture, const ImVec2 &button_pos, ImU32 color) {
        if (texture == nullptr) return;
        const float size = float(icon_raster_size);
        const ImVec2 pos(
            std::round(button_pos.x + (settings_size - size) * 0.5f),
            std::round(button_pos.y + (header_height - size) * 0.5f));
        draw->AddImage(texture, pos, pos + ImVec2(size, size), ImVec2(0, 0), ImVec2(1, 1), color);
    };
    const ImU32 sync_color = can_sync ? ImGui::GetColorU32(accent) :
                                       ImGui::GetColorU32(ImGuiCol_TextDisabled);
    draw_header_icon(m_nozzle_sync_svg_texture, sync_pos, sync_color);
    ImGui::SetCursorScreenPos(settings_pos);
    if (ImGui::InvisibleButton("##settings", ImVec2(settings_size, header_height))) open_nozzle_settings();
    if (!read_only && is_nozzle_hovered()) {
        draw_feedback(false);
        ImGui::SetTooltip("%s", _u8L("Nozzle settings").c_str());
    }
    draw_header_icon(m_nozzle_setting_svg_texture, settings_pos, ImGui::GetColorU32(ImGuiCol_Text));

    if (show_diameter_row) {
        const float button_width = (inner_width - gap * (diameters.size() - 1)) / diameters.size();
        for (size_t i = 0; i < diameters.size(); ++i) {
            ImGui::SetCursorScreenPos(group_start + ImVec2(inset + i * (button_width + gap), diameter_y));
            const std::string label = nozzle_diameter_text(diameters[i]);
            const bool selected = label == base_diameter;
            const bool available = std::any_of(installed.begin(), installed.end(), [&](const NozzleVariantInfo &nozzle) {
                return std::abs(nozzle.nozzle_diameter - diameters[i]) < EPSILON;
            });
            if (!available) {
                ImGui::PushItemFlag(ImGuiItemFlags_Disabled, true);
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * 0.35f);
            }
            const bool clicked = ImGui::InvisibleButton(label.c_str(), ImVec2(button_width, diameter_height));
            const ImVec2 lo = ImGui::GetItemRectMin();
            const ImVec2 hi = ImGui::GetItemRectMax();
            if (selected)
                draw->AddRectFilled(lo, hi, ImGui::GetColorU32(accent), card_rounding);
            else
                draw->AddRect(lo, hi, ImGui::GetColorU32(border), card_rounding, 0, scale);
            if (available && !read_only && is_nozzle_hovered())
                draw_feedback(selected);
            const ImVec2 text_pos = (lo + hi - ImGui::CalcTextSize(label.c_str())) * 0.5f;
            draw->AddText(text_pos, selected ? ImGui::GetColorU32(IM_COL32_WHITE) : ImGui::GetColorU32(ImGuiCol_Text), label.c_str());
            if (clicked && !selected && available && !read_only)
                request_mode(false, label);
            if (!available) {
                ImGui::PopStyleVar();
                ImGui::PopItemFlag();
                if (is_nozzle_hovered(ImGuiHoveredFlags_AllowWhenDisabled))
                    ImGui::SetTooltip("%s", into_u8(wxString::Format(
                        _L("The current printer has no %s mm nozzle configured. Configure it in Settings before slicing."), from_u8(label))).c_str());
            }
        }
    }

    const float card_width = (inner_width - (columns - 1) * gap) / columns;
    const unsigned raster_size = std::max(1u, unsigned(std::ceil(36.0f * scale)));
    if (m_nozzle_card_svg_texture == nullptr || m_nozzle_card_svg_size != raster_size) {
        IMTexture::release_texture(m_nozzle_card_svg_texture);
        m_nozzle_card_svg_size = 0;
        if (IMTexture::load_from_svg_file(resources_dir() + "/images/nozzle_cartridge.svg", raster_size, raster_size, m_nozzle_card_svg_texture))
            m_nozzle_card_svg_size = raster_size;
    }
    auto draw_nozzle_icon = [&](ImDrawList *list, ImVec2 pos, float size, size_t index, float opacity = 1.0f) {
        // Center the position number on the white disk in the 32-unit SVG.
        const ImVec2 center = pos + ImVec2(15.9f, 18.22f) * (size / 32.0f);
        const ImU32 tint = ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, opacity));
        if (m_nozzle_card_svg_texture != nullptr)
            list->AddImage(m_nozzle_card_svg_texture, pos, pos + ImVec2(size, size), ImVec2(0, 0), ImVec2(1, 1), tint);
        else
            list->AddCircleFilled(center, size * (6.7f / 32.0f), tint);
        const std::string number = std::to_string(index + 1);
        const float font_size = size * (10.0f / 32.0f);
        ImFont *font = ImGui::GetFont();
        const ImVec2 extent = font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, number.c_str());
        list->AddText(font, font_size, center - extent * 0.5f,
                      ImGui::GetColorU32(ImVec4(0.22f, 0.24f, 0.25f, opacity)), number.c_str());
    };
    bool any_available = multi;
    for (size_t i = 0; i < installed.size(); ++i) {
        const auto &nozzle = installed[i];
        const std::string diameter = nozzle_diameter_text(nozzle.nozzle_diameter);
        const bool active = multi || diameter == base_diameter;
        any_available |= active;
        ImGui::SetCursorScreenPos(group_start + ImVec2(inset + (i % columns) * (card_width + gap),
                                                        cards_y + (i / columns) * (card_height + gap)));
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(card_width, card_height));
        const float opacity = active ? 1.0f : 0.28f;
        ImVec4 background = ImGui::ColorConvertU32ToFloat4(card_bg);
        if (!active)
            background.w *= 0.35f;
        ImVec4 foreground = ImGui::GetStyleColorVec4(ImGuiCol_Text);
        foreground.w *= opacity;
        const ImU32 text = ImGui::GetColorU32(foreground);
        draw->AddRectFilled(pos, pos + ImVec2(card_width, card_height), ImGui::GetColorU32(background), card_rounding);
        const float center = pos.x + card_width * 0.5f;
        auto centered_text = [&](const std::string &value, float y, ImU32 color) {
            draw->AddText(ImVec2(center - ImGui::CalcTextSize(value.c_str()).x * 0.5f, pos.y + y * scale), color, value.c_str());
        };
        const float icon_size = 32.0f * scale;
        const float icon_y = pos.y + 10.0f * scale;
        draw_nozzle_icon(draw, ImVec2(center - icon_size * 0.5f, icon_y), icon_size, i, opacity);
        centered_text(diameter, 56.0f, text);
        const std::string flow = into_u8(nozzle_flow_label(nozzle.nozzle_volume_type));
        const float flow_size = std::min(ImGui::GetFontSize(), ImGui::GetFontSize() *
            (card_width - 6.0f * scale) / std::max(1.0f, ImGui::CalcTextSize(flow.c_str()).x));
        const ImVec2 flow_extent = ImGui::GetFont()->CalcTextSizeA(flow_size, FLT_MAX, 0.0f, flow.c_str());
        const float flow_y = pos.y + 78.0f * scale;
        draw->AddText(ImGui::GetFont(), flow_size, ImVec2(center - flow_extent.x * 0.5f, flow_y), text, flow.c_str());
        if (!active && is_nozzle_hovered())
            ImGui::SetTooltip("%s", _u8L("Not used at the selected single diameter.").c_str());
    }
    ImGui::SetCursorScreenPos(group_start + ImVec2(0.0f, group_height));
    ImGui::Dummy(ImVec2(width, 0.0f));
    if (!any_available) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "%s", _u8L("No installed nozzle matches the selected diameter.").c_str());
        ImGui::PopTextWrapPos();
    }
    if (read_only) ImGui::PopItemFlag();
    ImGui::EndGroup();

    ImGui::PopID();
    return true;
}

void ObjectList::request_bound_device_nozzles_for_filament_menu(std::function<void()> on_ready)
{
    const std::string mac = bound_device_mac_for_current_printer_preset();
    if (mac.empty()) return;
    const auto device = DM::DataCenter::Ins().find_printer_by_mac(mac);
    if (!device.is_object()) return;
    const auto list = device.find("nozzleList");
    if (list != device.end() && list->is_object() && list->contains("nozzles") &&
        (*list)["nozzles"].is_array() && !(*list)["nozzles"].empty())
        return;
    if (m_pending_nozzle_sync_request_id != 0 && m_pending_nozzle_sync_device_mac == mac &&
        std::chrono::steady_clock::now() - m_nozzle_request_time < std::chrono::seconds(10)) {
        m_filament_menu_nozzles_ready = std::move(on_ready);
        return;
    }
    request_nozzle_information_from_bound_device(false);
    if (m_pending_nozzle_sync_request_id != 0 && m_pending_nozzle_sync_device_mac == mac)
        m_filament_menu_nozzles_ready = std::move(on_ready);
}

void ObjectList::request_nozzle_information_from_bound_device(bool apply_to_project)
{
    const std::string device_mac = bound_device_mac_for_current_printer_preset();
    if (device_mac.empty() || wxGetApp().mainframe == nullptr ||
        wxGetApp().mainframe->get_printer_mgr_view() == nullptr)
        return;
    const DM::Device& current_device = DM::DataCenter::Ins().get_current_device_data();
    if (apply_to_project && (!current_device.valid || current_device.address.empty() || current_device.mac != device_mac))
        return;

    m_apply_nozzle_sync_to_project = apply_to_project;
    m_nozzle_request_time = std::chrono::steady_clock::now();
    if (++m_nozzle_sync_request_serial == 0)
        ++m_nozzle_sync_request_serial;
    m_pending_nozzle_sync_device_mac  = device_mac;
    m_pending_nozzle_sync_request_id  = m_nozzle_sync_request_serial;
    m_pending_nozzle_sync_updates_left = 10;

    nlohmann::json command_json;
    command_json["command"] = "request_nozzle_list";
    command_json["data"] = {
        {"device_id", device_mac},
        {"request_id", m_pending_nozzle_sync_request_id}
    };
    const std::string encoded_command = RemotePrint::Utils::url_encode(command_json.dump(-1, ' ', true));
    wxGetApp().mainframe->get_printer_mgr_view()->ExecuteScriptCommand(encoded_command);
}

bool ObjectList::sync_nozzle_information_from_bound_device()
{
    const DM::Device& current_device = DM::DataCenter::Ins().get_current_device_data();
    if (m_pending_nozzle_sync_request_id == 0 ||
        bound_device_mac_for_current_printer_preset() != m_pending_nozzle_sync_device_mac ||
        (m_apply_nozzle_sync_to_project && (!current_device.valid || current_device.address.empty() ||
            current_device.mac != m_pending_nozzle_sync_device_mac)))
        return true;

    const nlohmann::json device = DM::DataCenter::Ins().find_printer_by_mac(m_pending_nozzle_sync_device_mac);
    if (!device.is_object() || !device.contains("nozzleSyncRequestId") ||
        !device["nozzleSyncRequestId"].is_number_integer() ||
        device["nozzleSyncRequestId"].get<std::uint64_t>() != m_pending_nozzle_sync_request_id)
        return false;

    if (!device.is_object() || !device.contains("nozzleList") || !device["nozzleList"].is_object() ||
        !device["nozzleList"].contains("nozzles") || !device["nozzleList"]["nozzles"].is_array())
        return false;

    const nlohmann::json& device_nozzles = device["nozzleList"]["nozzles"];
    if (auto refresh_menu = std::move(m_filament_menu_nozzles_ready))
        CallAfter(std::move(refresh_menu));
    if (!m_apply_nozzle_sync_to_project)
        return true;
    SidebarPrinter&       bar             = wxGetApp().plater()->sidebar_printer();
    const int extruder_count = std::max(1, wxGetApp().preset_bundle->get_printer_extruder_count());
    if (device_nozzles.size() < size_t(extruder_count))
        return true;

    std::vector<int> target_variant_indices(size_t(extruder_count), -1);
    for (int extruder_id = 0; extruder_id < extruder_count; ++extruder_id) {
        const nlohmann::json& nozzle = device_nozzles[size_t(extruder_id)];
        if (!nozzle.is_object() || !nozzle.contains("flow") || !nozzle["flow"].is_number() ||
            !nozzle.contains("diameter") || !nozzle["diameter"].is_number())
            return true;
        const double diameter = nozzle["diameter"].get<double>();
        const int flow = nozzle["flow"].get<int>();
        const NozzleVolumeType desired_volume_type = flow == 1 ? nvtHighFlow : nvtStandard;
        const std::vector<NozzleVariantInfo> variants = bar.nozzle_items(extruder_id);
        const auto target = std::find_if(variants.begin(), variants.end(), [diameter, desired_volume_type](const NozzleVariantInfo& item) {
            return std::abs(item.nozzle_diameter - diameter) < EPSILON &&
                   item.nozzle_volume_type == desired_volume_type;
        });
        if (target == variants.end())
            return true;
        target_variant_indices[size_t(extruder_id)] = target->variant_index;
    }

    bar.select_nozzle_variants(target_variant_indices);
    return true;
}

void ObjectList::render_unfold_button()
{
    float scale = wxGetApp().plater()->get_current_canvas3D()->get_scale();
    if (!m_texture.valid()) {
        m_texture.init_svg_texture();
    }

    if (m_texture.valid()) {
        ImTextureID normal_id = m_texture.get_texture_id();

        ImGui::PushID(ObjList_Texture::IM_TEXTURE_NAME::texCollapse);

        ImVec2 uv0 = m_texture.get_texture_uv0(ObjList_Texture::IM_TEXTURE_NAME::texCollapse, false);
        ImVec2 uv1 = m_texture.get_texture_uv1(ObjList_Texture::IM_TEXTURE_NAME::texCollapse, false);
        // mirror:left to right
        if (ImGui::ImageButton(normal_id, ImVec2(22 * scale, 22 * scale), ImVec2(uv1.x, uv0.y), ImVec2(uv0.x, uv1.y), 0)) {
            m_left_panel_fold = false;
            wxGetApp().plater()->get_current_canvas3D()->set_left_panel_fold(GLCanvas3D::CanvasView3D, false);
            wxGetApp().imgui()->set_requires_extra_frame();
        }

        ImGui::PopID();
    }
}

bool ObjectList::get_object_list_window_focus() { return m_obj_list_window_focus; }

void ObjectList::set_object_list_window_focus(bool f)
{
    if (m_obj_list_window_focus != f)
        m_obj_list_window_focus = f;
}

bool ObjectList::on_char(wxKeyEvent& evt)
{
    bool can_edit = wxGetApp().plater()->get_current_canvas3D()->get_canvas_type() != GLCanvas3D::CanvasAssembleView;
    if (!can_edit)
        return false;

    if (!get_object_list_window_focus())
        return false;

    int keyCode   = evt.GetKeyCode();
    int ctrlMask  = wxMOD_CONTROL;
    int shiftMask = wxMOD_SHIFT;

    // CTRL is pressed
    bool CTRL_pressed = ((evt.GetModifiers() & ctrlMask) != 0);
    bool processed    = false;
    switch (keyCode) {
    case WXK_RETURN:
    case WXK_SPACE: {
        wxDataViewItemArray sels;
        GetSelections(sels);
        if (!CTRL_pressed && sels.size() == 1) {
            rename_plate();
            rename_item();
            processed = true;
        }
        break;
    }

    case WXK_DELETE: {
        // process item(itLayer, itLayerRoot) delete event
        // others will pass by: EVT_GLTOOLBAR_DELETE -> Plater::remove_selected -> GLCanvas3D::delete_selected -> Selection::erase
        wxDataViewItemArray sels;
        GetSelections(sels);
        if (!sels.IsEmpty()) {
            auto& f = sels.front();
            if (f.IsOk()) {
                ItemType type = m_objects_model->GetItemType(f);
                if (type == ItemType::itLayer || type == ItemType::itLayerRoot) {
                    remove();
                    processed = true;
                }
            }
        }
    }
    }

    return processed;
}

void ObjectList::on_key(wxKeyEvent& evt)
{
    bool can_edit = wxGetApp().plater()->get_current_canvas3D()->get_canvas_type() != GLCanvas3D::CanvasAssembleView;
    if (!can_edit)
        return;

    if (!get_object_list_window_focus())
        return;

    const int keyCode = evt.GetKeyCode();

    bool node_selected    = false;
    auto select_node_func = [this, node_selected](ObjectDataViewModelNode* n) {
        if (n != nullptr) {
            m_last_selected_item = wxDataViewItem(n);
#ifdef __WXMSW__
            m_last_selected_column = -1;
#endif //__WXMSW__

            {
                // selected_object(n); // will set wxwidget focus
                select_item(wxDataViewItem(n));
                // ensure_current_item_visible();
                selection_changed();
            }
        }
    };

    auto select_plate_by_key = [this, keyCode](ObjectDataViewModelNode* plate) {
        if (plate->GetType() & ItemType::itPlate) {
            int     new_plate_idx = keyCode == WXK_UP ? plate->GetPlateIdx() - 1 : plate->GetPlateIdx() + 1;
            Plater* the_plater    = wxGetApp().plater();
            if (the_plater->is_preview_shown()) {
                the_plater->select_sliced_plate(new_plate_idx);
            } else {
                the_plater->select_plate(new_plate_idx);
            }

            the_plater->deselect_all();
        }
    };

    if (keyCode == WXK_UP || keyCode == WXK_DOWN) {
        // up or down to active item

        wxDataViewItemArray sels;
        GetSelections(sels);

        if (sels.IsEmpty())
            return;

        wxDataViewItem&          the_item = sels.Last();
        ObjectDataViewModelNode* the_node = static_cast<ObjectDataViewModelNode*>(the_item.GetID());

        wxDataViewItemArray children;
        m_objects_model->GetChildren(the_item, children);
        wxDataViewItem           parent      = m_objects_model->GetParent(the_item);
        ObjectDataViewModelNode* parent_node = nullptr;
        if (parent != nullptr && parent.IsOk()) {
            parent_node = static_cast<ObjectDataViewModelNode*>(parent.GetID());
        }
        int current_idx = -1;
        if (parent_node) {
            current_idx = parent_node->GetChildIndex(the_node);
        }

        if (keyCode == WXK_DOWN) {
            // selecte first child
            if (!children.IsEmpty() && the_node->get_open()) {
                wxDataViewItem&          front_item = children.front();
                ObjectDataViewModelNode* node       = static_cast<ObjectDataViewModelNode*>(front_item.GetID());
                select_node_func(node);
                return;
            }

            if (parent_node) {
                size_t next_idx = current_idx + 1;
                if (next_idx < parent_node->GetChildCount()) {
                    // select next brother
                    ObjectDataViewModelNode* new_node = parent_node->GetNthChild(next_idx);
                    select_node_func(new_node);

                } else {
                    // select next parent
                    ObjectDataViewModelNode* tmp_parent = parent_node;
                    ObjectDataViewModelNode* tmp_child  = the_node;
                    while (tmp_parent->GetParent() && next_idx >= tmp_parent->GetChildCount()) {
                        tmp_child  = tmp_parent;
                        tmp_parent = tmp_child->GetParent();
                        next_idx   = tmp_parent->GetChildIndex(tmp_child) + 1;
                    }

                    if (next_idx < tmp_parent->GetChildCount()) {
                        ObjectDataViewModelNode* node = tmp_parent->GetNthChild(next_idx);
                        select_node_func(node);
                    } else if (tmp_parent->GetType() & ItemType::itPlate) {
                        select_plate_by_key(tmp_parent);
                    }
                }
            } else {
                select_plate_by_key(the_node);
            }
        } else {
            // WXK_UP
            if (parent_node) {
                int pre_idx = current_idx - 1;
                if (pre_idx >= 0) {
                    // select pre brother
                    ObjectDataViewModelNode* new_node = parent_node->GetNthChild(pre_idx);
                    int                      n        = new_node->GetChildCount();
                    if (n > 0 && new_node->get_open()) {
                        ObjectDataViewModelNode* last_child = new_node->GetNthChild(n - 1);
                        while (last_child->GetChildCount() > 0 && last_child->get_open()) {
                            ObjectDataViewModelNode* new_last_node = last_child->GetNthChild(last_child->GetChildCount() - 1);
                            last_child                             = new_last_node;
                        }
                        select_node_func(last_child);

                    } else {
                        select_node_func(new_node);
                    }
                } else {
                    select_node_func(parent_node);
                }
            } else {
                if (the_node->GetType() & ItemType::itPlate) {
                    // pre plate
                    wxDataViewItemArray all_plates;
                    m_objects_model->GetChildren(wxDataViewItem(nullptr), all_plates);

                    ObjectDataViewModelNode* pre_plate = nullptr;
                    int                      pre_idx   = the_node->GetPlateIdx() - 1;
                    if (pre_idx >= 0 && pre_idx < all_plates.size()) {
                        wxDataViewItem& p = all_plates[pre_idx];
                        pre_plate         = static_cast<ObjectDataViewModelNode*>(p.GetID());
                        if (pre_plate->GetChildCount() == 0 || !pre_plate->get_open()) {
                            select_plate_by_key(the_node);
                        } else {
                            // last item
                            ObjectDataViewModelNode* last_node = pre_plate->GetNthChild(pre_plate->GetChildCount() - 1);
                            while (last_node->GetChildCount() > 0 && last_node->get_open()) {
                                ObjectDataViewModelNode* new_last_node = last_node->GetNthChild(last_node->GetChildCount() - 1);
                                last_node                              = new_last_node;
                            }
                            select_node_func(last_node);
                        }
                    }
                }
            }
        }
    }
}

void ObjectList::ensure_current_item_visible_imgui()
{
    // if (wxGetKeyState(WXK_DOWN) || wxGetKeyState(WXK_UP)) {
    if (ImGui::IsKeyDown(ImGui::GetKeyIndex(ImGuiKey_UpArrow)) || ImGui::IsKeyDown(ImGui::GetKeyIndex(ImGuiKey_DownArrow))) {
    } else {
        return;
    }

    if (!m_table_data.valid())
        return;

    const float table_start_y = m_table_data.table_offset_y;
    const float table_height  = m_table_data.table_height;
    const float table_endy    = table_start_y + table_height;
    {
        ImVec2 min = ImGui::GetItemRectMin();
        ImVec2 max = ImGui::GetItemRectMax();

        float scroll_y = ImGui::GetScrollY();
        float maxy     = ImGui::GetScrollMaxY();

        float table_content_height = maxy + table_height;
        float item_content_off     = min.y + scroll_y - table_start_y;

        if (min.y < table_start_y) {
            ImGui::SetScrollY(table_start_y + item_content_off - table_start_y);

        } else if (max.y > table_endy) {
            const float k = table_start_y + table_height - (max.y - min.y);
            ImGui::SetScrollY(table_start_y + item_content_off - k);
        }
    }
}

// Updating model texture may fail; call GLTexture::valid() to check it
void ObjectList::update_printer_model_texture()
{ 
    PresetBundle& preset_bundle = *wxGetApp().preset_bundle;
    auto          preset        = preset_bundle.printers.get_edited_preset();
    auto          printer_model = preset.config.opt_string("printer_model");

    if (printer_model.empty())
        return;

    const auto revision = printer_cover_revision();
    auto& printer_texture = m_png_textures->get(ObjList_Png_Texture_Wrapper::pngTexPrinterModel);
    if (printer_model != m_last_printer_model || revision != m_last_printer_cover_revision)
    {
        m_last_printer_model = printer_model;
        m_last_printer_cover_revision = revision;
        m_device_list_dirty_mark = m_device_list_dirty_mark_fluidd = true;
        printer_texture->reset();
        const auto cover = wxGetApp().app_config->get_printer_cover(printer_model);
        if (!printer_texture->load_from_png_file(cover, true, GLTexture::None, false, &m_printer_cover_bounds))
            printer_texture->load_from_png_file(Slic3r::resources_dir() + "/images/printer_default.png",
                                                true, GLTexture::None, false);
    }
}

void ObjectList::update_printer_device_list_data(std::string vendor, bool bForce)
{
    if (bForce == false && m_device_list_dirty_mark == false)
        return;

    std::srand(std::time(nullptr));
    auto devicesData = DM::DataCenter::Ins().GetData();
    if (!devicesData.contains("data") || !devicesData["data"].is_object() ||
        !devicesData["data"].contains("printerList") || !devicesData["data"]["printerList"].is_array())
        return;

    m_device_list_dirty_mark = false;
    const auto& printerData = devicesData["data"];
    PresetBundle& preset_bundle       = *wxGetApp().preset_bundle;
    auto          preset              = preset_bundle.printers.get_edited_preset();
    auto          current_printer_model       = preset.config.opt_string("printer_model");

    m_device_list_data.clear();
    for (const auto& group : printerData["printerList"]) 
    {
        if (!group.contains("list")) 
        {
            continue;
        }
        for (const auto& printer : group["list"]) 
        {
            DM::Device device = DM::Device::deserialize(const_cast<nlohmann::json&>(printer));
            // model img
            auto printer_model = vendor + " " + device.modelName;

            if (printer_model != current_printer_model &&
                device.modelName != current_printer_model)
            {
                if ((device.oldPrinter) && (device.name == "Morandi") && (current_printer_model == "Creality Sermoon D3 Pro"))
                {
                    //device.modelName = Creality Sermoon D3 Pro;
                }
                else
                {
                    continue;
                }
            }
            auto coverPath = wxGetApp().app_config->get_printer_cover(current_printer_model);
            bool              is_current     = false;
            const DM::Device& current_device = DM::DataCenter::Ins().get_current_device_data();
            if (current_device.valid)
            {
                is_current = current_device.mac == device.mac;
            }
            // Device names are not unique (for example, multiple printers may all
            // be named "creality"). Include stable device identity fields so a
            // later entry is not silently rejected by datas.insert().
            auto key_name = (device.name.empty() ? device.modelName : device.name) +
                            "_" + device.mac + "_" + device.address + "_" + std::to_string(device.deviceType);
            if (device.deviceType == 1)
            {
                key_name += "_##CXYDevice##_" + std::to_string(std::rand());
            }
            m_device_list_data.push(key_name, 
                {device.name, coverPath, device.modelName, 
                device.address, device.mac, device.deviceState, 
                device.online, is_current, device.deviceType});
        }
    }
}

void ObjectList::update_other_printer_device_list_data(bool bForce)
{
    if (bForce == false && m_device_list_dirty_mark_fluidd == false)
        return;

    std::srand(std::time(nullptr));
    auto devicesData = DM::DataCenter::Ins().GetData();
    if (!devicesData.contains("data") || !devicesData["data"].is_object() ||
        !devicesData["data"].contains("printerList") || !devicesData["data"]["printerList"].is_array())
        return;

    m_device_list_dirty_mark_fluidd = false;
    const auto& printerData = devicesData["data"];
    PresetBundle& preset_bundle       = *wxGetApp().preset_bundle;
    auto          preset              = preset_bundle.printers.get_edited_preset();
    auto          current_printer_model       = preset.config.opt_string("printer_model");
    auto          current_printer_address      = preset.config.opt_string("print_host");

    m_device_list_data.clear();
    for (const auto& group : printerData["printerList"]) 
    {
        if (!group.contains("list")) 
        {
            continue;
        }
        int key_index = 0;
        for (const auto& printer : group["list"]) 
        {
            DM::Device device = DM::Device::deserialize(const_cast<nlohmann::json&>(printer));
            // model img
            //auto printer_model = vendor + " " + device.modelName;

            if (device.deviceType != 1001) // fluidd机型
            {
                continue;
            }

            auto coverPath = wxGetApp().app_config->get_printer_cover(current_printer_model);
            bool              is_current     = false;
            const DM::Device& current_device = DM::DataCenter::Ins().get_current_device_data();
            if (current_device.valid)
            {
                is_current = current_device.mac == device.mac;
            }
            auto key_name = device.name.empty() ? (device.modelName + device.mac + device.address) : device.name;
            if (device.deviceType == 1)
            {
                key_name += "_##CXYDevice##_" + std::to_string(std::rand());
            }
            key_name += "_" + std::to_string(key_index++);
            m_device_list_data.push(key_name, 
                {device.name, coverPath, device.modelName, 
                device.address, device.mac, device.deviceState, 
                device.online, is_current, device.deviceType, true,
                device.apiKey, device.deviceUI, device.caFile, device.hostType, device.ignoreCertRevocation});

            if (is_current && current_printer_address.empty()){
                set_cur_device_by_attribute(device.apiKey, device.address, device.caFile, device.hostType, device.ignoreCertRevocation);
            }

        }
    }
}

namespace {
constexpr float device_popup_padding = 8.0f;
constexpr float device_popup_header = 34.0f;
constexpr float device_row_height = 52.0f;

std::vector<std::string> device_popup_messages(bool empty)
{
    if (empty)
        return {_u8L("There is no device of this type available at present."), _u8L("Please go to the device page to")};

    std::vector<std::string> lines;
    const bool creality = wxGetApp().preset_bundle->is_cx_vendor();
    const DM::Device& current = DM::DataCenter::Ins().get_current_device_data();
    if (!current.valid || current.address.empty()) {
        if (!creality)
            lines.emplace_back(_u8L("*After binding an \"Other\" device, you can send G-code files to the printer"));
        lines.emplace_back(creality ? _u8L("Device List Not Connect Warning") :
                                      _u8L("Note: \"Other\" devices do not support filament sync or mapping"));
    }
    return lines;
}
} // namespace

void ObjectList::render_device_list_popup(const ImVec2& position, float scale, bool is_dark)
{
    if (!ImGui::IsPopupOpen("##DeviceList")) {
        m_device_list_popup_opened = false;
        return;
    }

    const ImGuiWrapper::ToolPopupStyle popup_style(scale, is_dark);
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float padding = std::round(device_popup_padding * scale);
    const float width = std::min(viewport->WorkSize.x, std::round(320.0f * scale));
    const auto& devices = m_device_list_data.datas;
    const auto visible = std::count_if(devices.begin(), devices.end(), [](const auto& item) { return item.second.visible; });
    const auto messages = device_popup_messages(devices.empty());
    const float font_size = ImGui::ToolPopupFontPixelSize(scale);
    const float wrap_width = std::max(1.0f, width - (devices.empty() ? 2 : 4) * padding);
    float content_height = std::min(static_cast<float>(visible), 5.0f) * std::round(device_row_height * scale);
    for (const auto& message : messages)
        content_height += ImGui::GetFont()->CalcTextSizeA(font_size, FLT_MAX, wrap_width, message.c_str()).y;
    if (devices.empty())
        content_height += font_size + 2 * std::round(6 * scale);
    else if (!messages.empty())
        content_height += padding;
    const float height = std::round(device_popup_header * scale) + 2 * padding + content_height;
    const ImVec2 size(width, std::min(viewport->WorkSize.y, height));
    ImGui::SetNextWindowPos(ImClamp(position, viewport->WorkPos, viewport->WorkPos + viewport->WorkSize - size));
    ImGui::SetNextWindowSize(size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padding, padding));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 8.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 4.0f * scale);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, IM_COL32_BLACK_TRANS);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, is_dark ? IM_COL32(102, 113, 126, 255) : IM_COL32(171, 180, 193, 255));
    ImGui::PushStyleColor(ImGuiCol_Text, is_dark ? ImGui::TOOL_POPUP_DARK_TEXT : ImGui::TOOL_POPUP_TEXT_COLOR);
    // ToolPopupModal enables the shared chrome. BeginPopup keeps click-away dismissal.
    m_device_list_popup_opened = ImGui::BeginPopup("##DeviceList", ImGuiWindowFlags_ToolPopupModal | ImGuiWindowFlags_NoMove |
                                                                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (m_device_list_popup_opened) {
        draw_device_list_popup();
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(4);
}

void ObjectList::draw_device_list_popup()
{
    const float scale = ImGui::GetStyle().ToolPopupScale;
    const float header_height = std::round(device_popup_header * scale);
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    ImDrawList* draw = window->DrawList;
    draw->PushClipRect(window->OuterRectClipped.Min, window->OuterRectClipped.Max);
    ImGui::RenderToolPopupTitle(draw, ImRect(window->Pos, window->Pos + ImVec2(window->Size.x, header_height)), scale);
    ImGui::PushToolPopupTitleText();
    draw->AddText(window->Pos + ImVec2(12 * scale, (header_height - ImGui::GetFontSize()) * 0.5f),
                  ImGui::GetColorU32(ImGuiCol_Text), _u8L("Device Lists").c_str());
    ImGui::PopToolPopupTitleText();
    draw->PopClipRect();

    ImGui::SetCursorPosY(header_height + ImGui::GetStyle().WindowPadding.y);
    ImGui::BeginChild("##ScrollableContent", ImVec2(0, 0), false, ImGuiWindowFlags_NoBackground);
    if (m_device_list_data.datas.empty()) {
        const std::string link = _u8L(" add printer");
        const float width = ImGui::GetContentRegionAvail().x;
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, std::round(6 * scale)));
        for (const auto& line : device_popup_messages(true)) {
            ImGui::SetCursorPosX(std::max(0.0f, (width - ImGui::CalcTextSize(line.c_str()).x) * 0.5f));
            ImGui::TextWrapped("%s", line.c_str());
        }
        const ImVec2 link_size = ImGui::CalcTextSize(link.c_str());
        ImGui::SetCursorPosX(std::max(0.0f, (width - link_size.x) * 0.5f));
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const bool clicked = ImGui::InvisibleButton("##add_printer", link_size);
        const ImU32 color = ImGui::GetStyle().ToolPopupDark > 0 ? IM_COL32(32, 216, 115, 255) : IM_COL32(0, 128, 67, 255);
        ImGui::GetWindowDrawList()->AddText(pos, color, link.c_str());
        if (ImGui::IsItemHovered())
            ImGui::GetWindowDrawList()->AddLine(pos + ImVec2(0, link_size.y), pos + link_size, color, scale);
        ImGui::PopStyleVar();
        if (clicked) {
            ImGui::CloseCurrentPopup();
            // click device mgr page button back home
            if (wxGetApp().mainframe->get_printer_mgr_view())
            {
                nlohmann::json commandJson;
                nlohmann::json dataJson;
                commandJson["command"] = "backhome";
                commandJson["data"]    = dataJson;
                auto jsonStr           = RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true));
                wxGetApp().mainframe->get_printer_mgr_view()->ExecuteScriptCommand(jsonStr);
            }
            // jump to device page
            wxGetApp().mainframe->select_tab((int) MainFrame::tpDeviceMgr); 
        }
    } else {
        draw_device_list_content();
    }
    ImGui::EndChild();
}

// Simple UI accessor: prepare and expose current device list
const ObjectList::device_list_data& ObjectList::get_device_list_data(bool force_refresh)
{
    // Vendor currently fixed as Creality for this UI flow
    update_printer_device_list_data("Creality", force_refresh);
    return m_device_list_data;
}

void ObjectList::draw_device_list_content()
{
    const float scale = ImGui::GetStyle().ToolPopupScale;
    const bool dark = ImGui::GetStyle().ToolPopupDark > 0;
    const ImU32 warning = dark ? IM_COL32(255, 165, 70, 255) : IM_COL32(177, 83, 0, 255);
    const auto messages = device_popup_messages(false);
    if (!messages.empty()) {
        const float padding = std::round(device_popup_padding * scale);
        ImGui::Indent(padding);
        ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x - padding);
        if (messages.size() > 1)
            ImGui::TextUnformatted(messages.front().c_str());
        ImGui::PushStyleColor(ImGuiCol_Text, warning);
        ImGui::TextUnformatted(messages.back().c_str());
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
        ImGui::Unindent(padding);
        ImGui::Dummy(ImVec2(0, padding));
    }

    const bool creality = wxGetApp().preset_bundle->is_cx_vendor();
    const std::string online = _u8L("Online");
    const std::string offline = _u8L("Offline");
    const float width = ImGui::GetContentRegionAvail().x;
    const float height = std::round(device_row_height * scale);
    const ImU32 accent = dark ? IM_COL32(24, 211, 110, 255) : IM_COL32(0, 145, 75, 255);
    const ImU32 secondary = dark ? ImGui::TOOL_POPUP_DARK_DISABLED_TEXT : IM_COL32(86, 97, 112, 255);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    for (const auto* devices : {&m_device_list_data.online_device_list, &m_device_list_data.offline_device_list}) {
        for (const auto& key : *devices) {
            const auto& device = m_device_list_data.datas.at(key);
            if (!device.visible)
                continue;

            const ImVec2 pos = ImGui::GetCursorScreenPos();
            const ImVec2 end = pos + ImVec2(width, height);
            if (ImGui::InvisibleButton(("##device_" + key).c_str(), ImVec2(width, height))) {
                set_cur_device_by_mac(device.mac);
                if (!creality)
                    set_cur_device_by_attribute(device.apiKey, device.address, device.caFile, device.hostType, device.ignoreCertRevocation);
            }
            if (!ImGui::IsItemVisible())
                continue;
            const bool hovered = ImGui::IsItemHovered();
            if (device.isCurrent || hovered) {
                const ImU32 fill = device.isCurrent ? IM_COL32(15, 194, 100, hovered ? 50 : 32) :
                                   dark ? IM_COL32(255, 255, 255, 18) : IM_COL32(30, 45, 65, 16);
                draw->AddRectFilled(pos, end, fill, 6 * scale);
            }

            const float center = pos.y + height * 0.5f;
            const ImVec2 radio(pos.x + 18 * scale, center);
            draw->AddCircle(radio, 6.5f * scale, device.isCurrent ? accent : secondary, 0, 1.5f * scale);
            if (device.isCurrent)
                draw->AddCircleFilled(radio, 3.5f * scale, accent);
            const auto texture = m_device_list_data.get_texture_id(device.cover_path);
            if (texture != GLTexture::INVAILD_ID)
                draw->AddImage(reinterpret_cast<ImTextureID>(static_cast<uintptr_t>(texture)), pos + ImVec2(30, 3) * scale, pos + ImVec2(70, 49) * scale);

            const auto& state = device.online ? online : offline;
            const float state_x = end.x - 12 * scale - ImGui::CalcTextSize(state.c_str()).x;
            const float line = ImGui::GetTextLineHeight();
            draw->AddText(ImVec2(state_x, center - line * 0.5f), device.online ? accent : warning, state.c_str());

            const float left = pos.x + 78 * scale;
            const float right = state_x - 10 * scale;
            auto draw_label = [&](const std::string& text, float y, ImU32 color) {
                if (right <= left)
                    return;
                ImGui::PushStyleColor(ImGuiCol_Text, color);
                ImGui::RenderTextEllipsis(draw, ImVec2(left, y), ImVec2(right, y + line), right, right,
                                          text.c_str(), text.c_str() + text.size(), nullptr);
                ImGui::PopStyleColor();
            };
            if (!device.name.empty())
                draw_label(device.name, center - line - scale, ImGui::GetColorU32(ImGuiCol_Text));
            draw_label(device.address, device.name.empty() ? center - line * 0.5f : center + scale, secondary);
        }
    }
}

bool ObjectList::set_cur_device_by_cur_preset()
{
    const std::string selected_mac = bound_device_mac_for_current_printer_preset();

    nlohmann::json commandJson;
    nlohmann::json dataJson;
    dataJson["device_id"]  = selected_mac;
    commandJson["command"] = "set_current_device";
    commandJson["data"]    = dataJson;
    auto jsonStr           = RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true));
    wxGetApp().mainframe->get_printer_mgr_view()->ExecuteScriptCommand(jsonStr);

    return !selected_mac.empty();
}

bool ObjectList::set_cur_device_by_mac(std::string mac_addr)
{
    nlohmann::json commandJson;
    nlohmann::json dataJson;
    dataJson["device_id"]  = mac_addr;
    commandJson["command"] = "set_current_device";
    commandJson["data"]    = dataJson;
    auto jsonStr           = RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true));
    wxGetApp().mainframe->get_printer_mgr_view()->ExecuteScriptCommand(jsonStr);

    auto& printer_collection = wxGetApp().preset_bundle->printers;
    if (printer_collection.get_edited_preset().is_system) {
        // use local cache
        auto& cache         = EasyCache::get_instance().data();
        auto  preset_name   = printer_collection.get_edited_preset().name;
        auto  printer_model = printer_collection.get_edited_preset().config.opt_string("printer_model");
        auto  nozzle_dia    = printer_collection.get_edited_preset().config.opt_serialize("nozzle_diameter");
        if (nozzle_preset_capabilities(printer_collection.get_edited_preset().config).supports_multi_diameter()) {
            cache["system_preset_bundle_deivce"][printer_model]["nozzle_modes"] = mac_addr;
        } else if (nozzle_dia.empty()) {
            cache["system_preset_bundle_deivce"][printer_model]["unique"] = mac_addr;
        } else {
            cache["system_preset_bundle_deivce"][printer_model][nozzle_dia] = mac_addr;
        }
        EasyCache::get_instance().flush();
    } else {
        auto& seled_config = printer_collection.get_edited_preset().config;
        seled_config.set_key_value("printer_select_mac", new ConfigOptionString(mac_addr));
        auto preset_name = printer_collection.get_edited_preset().name;
        printer_collection.save_current_preset(preset_name, false, true);
        auto new_preset       = printer_collection.find_preset(preset_name, false, true);
        new_preset->sync_info = "update";
        new_preset->save_info();
    }
    return true;
}

bool ObjectList::set_cur_device_by_attribute(std::string apiKey, std::string deviceAddress, std::string caFile, int hostType, bool ignoreCertRevocation)
{
    DynamicPrintConfig* config  = &wxGetApp().preset_bundle->printers.get_edited_preset().config;
    if (!config)  
        return false;
    PrintHostType type = static_cast<PrintHostType>(hostType);
    config->erase("host_type");
    config->set_key_value("host_type", new ConfigOptionEnum<PrintHostType>(type));
    config->opt_string("printhost_apikey") = apiKey;
    config->opt_string("print_host")       = deviceAddress;
    config->set_key_value("printhost_ssl_ignore_revoke",new ConfigOptionBool(ignoreCertRevocation));
    config->opt_string("printhost_cafile") = caFile;

    return true;
}


bool ObjectList::bind_phy_printer_by_ip_or_name(std::string ip_or_name)
{
    for (const auto& it : m_device_list_data.datas)
    {
        if (it.second.address == ip_or_name || it.second.name == ip_or_name)
        {
            set_cur_device_by_mac(it.second.mac);
            return true;
        }
    }
    return false;
}

void ObjectList::set_last_preset_name(const std::string& preset_name)
{
    m_last_preset_name = preset_name;
}

ObjectList::ObjList_Png_Texture_Wrapper::ObjList_Png_Texture_Wrapper()
{
    for (auto i = 0; i < ObjList_Png_Texture_Wrapper::pngTexCount; ++i) {
        textures.push_back(std::move(std::unique_ptr<GLTexture>{new GLTexture}));
    }
}

ObjectList::ObjList_Png_Texture_Wrapper::~ObjList_Png_Texture_Wrapper() 
{ 
    textures.clear(); 
}

void ObjectList::device_list_data::push(std::string name, device_list_item_data item)
{
    const auto revision = printer_cover_revision();
    if (cover_revision != revision) {
        for (const auto& entry : cover2textureId)
            if (entry.second != GLTexture::INVAILD_ID)
                glsafe(::glDeleteTextures(1, &entry.second));
        cover2textureId.clear();
        cover_revision = revision;
    }
    if (cover2textureId.find(item.cover_path) == cover2textureId.end())
    {
        auto& texture = objPtr->m_png_textures->get(ObjList_Png_Texture_Wrapper::pngTexDeviceListIItem);
        if (!texture->load_from_png_file(item.cover_path, true, GLTexture::None, false))
            texture->load_from_png_file(Slic3r::resources_dir() + "/images/printer_default.png",
                                       true, GLTexture::None, false);
        cover2textureId.insert({item.cover_path, texture->get_id()});
        texture->reset(true); // delay until ~device_list_data() releases the id
    }
    datas.insert({name, item}); 
    if (item.online)
        online_device_list.insert(name);
    else
        offline_device_list.insert(name);

    if (mac_2_key_map.find(item.mac) == mac_2_key_map.end())
    {
        mac_2_key_map[item.mac] = item.device_type == 1 ? std::pair{name, std::vector<std::string>{}} :
                                                          std::pair{"", std::vector<std::string>{name}};
    }
    else
    {
        if (item.device_type == 1)
            mac_2_key_map[item.mac].first = name;
        else
            mac_2_key_map[item.mac].second.push_back(name);
        manager_duplicate_deivce(mac_2_key_map[item.mac]);
    }
}

// Manage duplicate devices, such as both WAN and LAN device entries existing
void ObjectList::device_list_data::manager_duplicate_deivce(std::pair<std::string, std::vector<std::string>>& cloud_local_pair)
{
    // duplicate removal
    std::string online_local_device_key;
    std::string cloud_key = cloud_local_pair.first;
    for (auto local_key : cloud_local_pair.second) {
        if (datas[local_key].online) {
            online_local_device_key = local_key;
        } else {
            datas[local_key].visible = false;
        }
    }
    if (online_local_device_key.empty())
    {
        auto local_key = cloud_local_pair.second[0];
        datas[local_key].visible = true;
        if (!cloud_key.empty())
        {
            datas[cloud_key].visible = true;
            datas[local_key].visible = false;
        }
    }
    else
    {
        datas[online_local_device_key].visible = true;
        if (!cloud_key.empty())
            datas[cloud_key].visible = false;
    }
}

ObjectList::device_list_data::~device_list_data()
{ 
    for (auto it : cover2textureId)
    {
        if (it.second != GLTexture::INVAILD_ID)
            glsafe(::glDeleteTextures(1, &it.second));
    }
}

void ObjectList::request_scroll_to_node_imgui(ObjectDataViewModelNode* node)
{
    m_scroll_target_imgui = node;
    m_scroll_req_imgui = (node != nullptr);
}

void ObjectList::consume_scroll_request_imgui(ObjectDataViewModelNode* node, float center)
{
    if (!m_scroll_req_imgui || m_scroll_target_imgui != node)
        return;

    // 必须在该 node 的“主 item”绘制完成之后调用
    ImGui::SetScrollHereY(center);

    m_scroll_req_imgui = false;
    m_scroll_target_imgui = nullptr;
}

} //namespace GUI
} //namespace Slic3r
