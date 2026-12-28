#include "GUI.hpp"
#include "SidebarLayout.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "Field.hpp"
#include "ParameterSwitchTrace.hpp"
#include "libslic3r/GCode/Thumbnails.hpp"
#include "wxExtensions.hpp"
#include "Plater.hpp"
#include "MainFrame.hpp"
#include "format.hpp"

#include "libslic3r/PrintConfig.hpp"

#include <regex>
#include <unordered_map>
#include <wx/numformatter.h>
#include <wx/valtext.h>
#include <wx/tooltip.h>
#include <wx/notebook.h>
#include <wx/listbook.h>
#include <wx/tokenzr.h>
#include <wx/dcgraph.h>
#include <wx/dcclient.h>
#include <boost/algorithm/string/predicate.hpp>
#include "OG_CustomCtrl.hpp"
#include "MsgDialog.hpp"
#include "BitmapComboBox.hpp"

// BBS
#include "Notebook.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/TextInput.hpp"
#include "Widgets/InputMetrics.hpp"
#include "Widgets/SpinInput.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/TextCtrl.h"

#include "../Utils/ColorSpaceConvert.hpp"
#include "Widgets/TextInputCtrl.hpp"
#ifdef __WXOSX__
#define wxOSX true
#else
#define wxOSX false
#endif

namespace Slic3r { namespace GUI {

wxString double_to_string(double const value, const int max_precision /*= 4*/)
{
// Style_NoTrailingZeroes does not work on OSX. It also does not work correctly with some locales on Windows.
//	return wxNumberFormatter::ToString(value, max_precision, wxNumberFormatter::Style_NoTrailingZeroes);

	wxString s = wxNumberFormatter::ToString(value, max_precision, wxNumberFormatter::Style_None);

	// The following code comes from wxNumberFormatter::RemoveTrailingZeroes(wxString& s)
	// with the exception that here one sets the decimal separator explicitely to dot.
    // If number is in scientific format, trailing zeroes belong to the exponent and cannot be removed.
    if (s.find_first_of("eE") == wxString::npos) {
        char dec_sep = is_decimal_separator_point() ? '.' : ',';
        const size_t posDecSep = s.find(dec_sep);
	    // No decimal point => removing trailing zeroes irrelevant for integer number.
	    if (posDecSep != wxString::npos) {
		    // Find the last character to keep.
		    size_t posLastNonZero = s.find_last_not_of("0");
            // If it's the decimal separator itself, don't keep it either.
		    if (posLastNonZero == posDecSep)
		        -- posLastNonZero;
		    s.erase(posLastNonZero + 1);
		    // Remove sign from orphaned zero.
		    if (s.compare("-0") == 0)
		        s = "0";
		}
	}

    return s;
}

wxString get_thumbnail_string(const Vec2d& value)
{
    wxString ret_str = wxString::Format("%.2fx%.2f", value[0], value[1]);
    return ret_str;
}

wxString get_thumbnails_string(const std::vector<Vec2d>& values)
{
    wxString ret_str;
	for (size_t i = 0; i < values.size(); ++ i) {
		const Vec2d& el = values[i];
		ret_str += wxString::Format((i == 0) ? "%ix%i" : ", %ix%i", int(el[0]), int(el[1]));
	}
    return ret_str;
}

ThumbnailErrors validate_thumbnails_string(wxString& str, const wxString& def_ext = "PNG")
{
    std::string input_string = into_u8(str);

    str.Clear();

    auto [thumbnails_list, errors] = GCodeThumbnails::make_and_check_thumbnail_list(input_string);
    if (!thumbnails_list.empty()) {
        const auto& extentions = ConfigOptionEnum<GCodeThumbnailsFormat>::get_enum_names();
        for (const auto& [format, size] : thumbnails_list)
            str += format_wxstr("%1%x%2%/%3%, ", size.x(), size.y(), extentions[int(format)]);
        str.resize(str.Len() - 2);
    }

    return errors;
}

Field::~Field()
{
	if (m_on_kill_focus)
		m_on_kill_focus = nullptr;
	if (m_on_change)
		m_on_change = nullptr;
	if (m_back_to_initial_value)
		m_back_to_initial_value = nullptr;
	if (m_back_to_sys_value)
		m_back_to_sys_value = nullptr;
}

void Field::PostInitialize()
{
	auto color = wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOW);

	switch (m_opt.type)
	{
	case coPercents:
    case coFloatsOrPercents:
	case coFloats:
	case coStrings:
	case coBools:
	case coInts:
    // BBS
    case coEnums: {
		auto tag_pos = m_opt_id.find("#");
		if (tag_pos != std::string::npos)
			m_opt_idx = stoi(m_opt_id.substr(tag_pos + 1, m_opt_id.size()));
		break;
	}
	default:
		break;
	}

    // initialize m_unit_value
    m_em_unit = em_unit(m_parent);
    parent_is_custom_ctrl = dynamic_cast<OG_CustomCtrl*>(m_parent) != nullptr;

	BUILD();

	// For the mode, when settings are in non-modal dialog, neither dialog nor tabpanel doesn't receive wxEVT_KEY_UP event, when some field is selected.
	// So, like a workaround check wxEVT_KEY_UP event for the Filed and switch between tabs if Ctrl+(1-4) was pressed
    if (getWindow()) {
        toggle(true);
		getWindow()->Bind(wxEVT_KEY_UP, [](wxKeyEvent& evt) {
		    if ((evt.GetModifiers() & wxMOD_CONTROL) != 0) {
			    int tab_id = -1;
			    switch (evt.GetKeyCode()) {
			    case '1': { tab_id = 0; break; }
			    case '2': { tab_id = 1; break; }
				case '3': { tab_id = 2; break; }
				case '4': { tab_id = 3; break; }
#ifdef __APPLE__
				case 'f':
#else /* __APPLE__ */
				case WXK_CONTROL_F:
#endif /* __APPLE__ */
                case 'F': {
                    //wxGetApp().plater()->search(false, Preset::TYPE_MODEL, nullptr, nullptr);
                    break;
                }
			    default: break;
			    }
			    if (tab_id >= 0)
					wxGetApp().mainframe->select_tab(tab_id);
				if (tab_id > 0)
					// tab panel should be focused for correct navigation between tabs
				    wxGetApp().tab_panel()->SetFocus();
		    }

		    evt.Skip();
	    }, getWindow()->GetId());
    }
}

// Values of width to alignments of fields
int Field::def_width()			{ return 8; }
int Field::def_width_wider()	{ return 12; }
int Field::def_width_thinner()	{ return 4; }

void Field::on_kill_focus()
{
	// call the registered function if it is available
    if (m_on_kill_focus!=nullptr)
        m_on_kill_focus(m_opt_id);
}

void Field::on_change_field()
{
//       std::cerr << "calling Field::_on_change \n";
    if (m_on_change != nullptr && !m_disable_change_event) {
        // Updating the group can delete this Field. Neither the executing
        // callback nor its reference arguments may live in the retired Field.
        auto on_change = m_on_change;
        const auto opt_id = m_opt_id;
        const boost::any value = get_value();
        on_change(opt_id, value);
    }
}

void Field::on_back_to_initial_value()
{
    ScopedPaResetTrace reset_scope(is_pa_reset_key(m_opt_id));
    ParameterSwitchTrace trace("PAReset.click", this, trace_pa_reset(m_opt_id) ? 4 : 6);
    if (trace_pa_reset(m_opt_id))
        trace.note("DISPATCH", " key=", m_opt_id, " modified=", m_is_modified_value,
                   " callback=", bool(m_back_to_initial_value), " enabled=", is_enabled(),
                   " ui_available=", m_ui_available, " requested_enabled=", m_requested_enabled);
    if (m_back_to_initial_value != nullptr && m_is_modified_value) {
        auto callback = m_back_to_initial_value;
        const auto opt_id = m_opt_id;
        callback(opt_id);
        trace.note("CALLBACK_RETURNED"); // The callback may have destroyed this Field.
    } else {
        trace.note("BLOCKED", " reason=", m_back_to_initial_value == nullptr ? "missing_callback" : "not_modified");
    }
}

void Field::on_back_to_sys_value()
{
    ScopedPaResetTrace reset_scope(is_pa_reset_key(m_opt_id));
    ParameterSwitchTrace trace("PAReset.system_click", this, trace_pa_reset(m_opt_id) ? 4 : 6);
    if (trace_pa_reset(m_opt_id))
        trace.note("DISPATCH", " key=", m_opt_id, " nonsys=", m_is_nonsys_value,
                   " callback=", bool(m_back_to_sys_value), " enabled=", is_enabled());
    if (m_back_to_sys_value != nullptr && m_is_nonsys_value) {
        auto callback = m_back_to_sys_value;
        const auto opt_id = m_opt_id;
        callback(opt_id);
    }
}

void Field::on_edit_value()
{
    if (m_fn_edit_value)
        m_fn_edit_value(m_opt_id);
}

void Field::initField()
{
    if (getWindow())
        toggle(true);
}
/// Fires the enable or disable function, based on the input.

void Field::toggle(bool en)
{
    m_requested_enabled = en;
    en && m_ui_available && !m_opt.readonly ? enable() : disable();
}

void Field::set_ui_available(bool available)
{
    if (m_ui_available == available)
        return;
    m_ui_available = available;
    m_requested_enabled && available && !m_opt.readonly ? enable() : disable();
}

bool Field::is_enabled()
{
    if (wxWindow* window = getWindow())
        return window->IsEnabled();
    if (wxSizer* sizer = getSizer()) {
        for (wxSizerItem* item : sizer->GetChildren())
            if (item->IsWindow())
                return item->GetWindow()->IsEnabled();
    }
    return true;
}

wxString Field::get_tooltip_text(const wxString &default_string)
{
	wxString tooltip_text("");
#ifdef NDEBUG
	wxString tooltip = _(m_opt.tooltip);
    ::edit_tooltip(tooltip);

    std::string opt_id = m_opt_id;
    auto hash_pos = opt_id.find("#");
    if (hash_pos != std::string::npos) {
        opt_id.replace(hash_pos, 1,"[");
        opt_id += "]";
    }

	if (tooltip.length() > 0)
        tooltip_text = tooltip + "\n" + 
        _(L("parameter name")) + "\t: " + opt_id;
 #endif
	return tooltip_text;
}

bool Field::is_matched(const std::string& string, const std::string& pattern)
{
	std::regex regex_pattern(pattern, std::regex_constants::icase); // use ::icase to make the matching case insensitive like /i in perl
	return std::regex_match(string, regex_pattern);
}


void Field::get_value_by_opt_type(wxString& str, const bool check_value/* = true*/)
{
	switch (m_opt.type) {
    case coInt: {
        long val = 0;
        if (!str.ToLong(&val)) {
            if (!check_value) {
                m_value.clear();
                break;
            }
            show_error(m_parent, _(L("Invalid numeric.")));
            set_value(int(val), true);
        }
        m_value = int(val);
        break;
    }
	case coPercent:
	case coPercents:
	case coFloats:
	case coFloat:{
		if (m_opt.type == coPercent && !str.IsEmpty() &&  str.Last() == '%')
			str.RemoveLast();
		else if (!str.IsEmpty() && str.Last() == '%')
        {
            if (!check_value) {
                m_value.clear();
                break;
            }

			wxString label = m_opt.full_label.empty() ? _(m_opt.label) : _(m_opt.full_label);
            show_error(m_parent, from_u8((boost::format(_utf8(L("%s can't be percentage"))) % into_u8(label)).str()));
			set_value(double_to_string(m_opt.min), true);
			m_value = double(m_opt.min);
			break;
		}
        double val;

        bool is_na_value = m_opt.nullable && str == m_na_value;

        const char dec_sep = is_decimal_separator_point() ? '.' : ',';
        const char dec_sep_alt = dec_sep == '.' ? ',' : '.';
        // Replace the first incorrect separator in decimal number, 
        // if this value doesn't "N/A" value in some language
        if (!is_na_value && str.Replace(dec_sep_alt, dec_sep, false) != 0)
            set_value(str, false);

        if (str == dec_sep)
            val = 0.0;
        else
        {
            if (is_na_value)
                val = ConfigOptionFloatsNullable::nil_value();
            else if (!str.ToDouble(&val))
            {
                if (!check_value) {
                    m_value.clear();
                    break;
                }
                show_error(m_parent, _(L("Invalid numeric.")));
                val = (m_value.empty() ? m_opt.min : boost::any_cast<double>(m_value));
                set_value(double_to_string(val), true);
            } else if (m_opt.opt_key == "filament_diameter" && val < 1e-4) {
                show_error(m_parent, _(L("Invalid numeric.")));
                val = boost::any_cast<double>(m_value);
                set_value(double_to_string(val), false);
            }

            if (m_opt.min > val || val > m_opt.max)
            {
                if (!check_value) {
                    m_value.clear();
                    break;
                }
                std::string opt_key_without_idx = m_opt_id.substr(0, m_opt_id.find('#'));
                if (m_opt_id == "filament_flow_ratio") {
                    if (m_value.empty() || boost::any_cast<double>(m_value) != val) {
                        wxString msg_text = format_wxstr(_L("Value %s is out of range, continue?"), str);
//                        wxMessageDialog dialog(m_parent, msg_text, _L("Parameter validation") + ": " + m_opt_id, wxICON_WARNING | wxYES | wxNO);
                        WarningDialog dialog(m_parent, msg_text, _L("Parameter validation") + ": " + m_opt_id, wxYES | wxNO);
                        if (dialog.ShowModal() == wxID_NO) {
                            if (m_value.empty()) {
                                if (m_opt.min > val) val = m_opt.min;
                                if (val > m_opt.max) val = m_opt.max;
                            }
                            else
                                val = boost::any_cast<double>(m_value);
                            set_value(double_to_string(val), true);
                        }
                    }
                }
                else if(m_opt_id == "filament_retraction_distances_when_cut" || opt_key_without_idx == "retraction_distances_when_cut"){
                    if (m_value.empty() || boost::any_cast<double>(m_value) != val) {
                        wxString msg_text = format_wxstr(_L("Value %s is out of range. The valid range is from %d to %d."), str, m_opt.min, m_opt.max);
                        WarningDialog dialog(m_parent, msg_text, _L("Parameter validation") + ": " + m_opt_id, wxYES);
                        if (dialog.ShowModal()) {
                            if (m_value.empty()) {
                                if (m_opt.min > val) val = m_opt.min;
                                if (val > m_opt.max) val = m_opt.max;
                            }
                            else
                                val = boost::any_cast<double>(m_value);
                            set_value(double_to_string(val), true);
                        }
                    }
                }
                else {
                    show_error(m_parent, _L("Value is out of range."));
                    if (m_opt.min > val) val = m_opt.min;
                    if (val > m_opt.max) val = m_opt.max;
                    set_value(double_to_string(val), true);
                }
            }
        }
        m_value = val;
		break; }
	case coString:
	case coStrings:
    case coFloatOrPercent:
    case coFloatsOrPercents: {
        if ((m_opt.type == coFloatOrPercent || m_opt.type == coFloatsOrPercents) &&
            !str.IsEmpty() && str.Last() != '%')
        {
            double val = 0.;
            const char dec_sep = is_decimal_separator_point() ? '.' : ',';
            const char dec_sep_alt = dec_sep == '.' ? ',' : '.';
            // Replace the first incorrect separator in decimal number.
            if (str.Replace(dec_sep_alt, dec_sep, false) != 0)
                set_value(str, false);


            // remove space and "mm" substring, if any exists
            str.Replace(" ", "", true);
            str.Replace("m", "", true);

            if (!str.ToDouble(&val))
            {
                if (!check_value) {
                    m_value.clear();
                    break;
                }
                show_error(m_parent, _L("Invalid numeric."));
                set_value(double_to_string(val), true);
            }
            else if (((m_opt.sidetext.rfind("mm/s") != std::string::npos && val > m_opt.max) ||
                     (m_opt.sidetext.rfind("mm ") != std::string::npos && val > /*1*/m_opt.max_literal)) &&
                     (m_value.empty() || into_u8(str) != boost::any_cast<std::string>(m_value)))
            {
                if (!check_value) {
                    m_value.clear();
                    break;
                }

                const std::string sidetext = m_opt.sidetext.rfind("mm/s") != std::string::npos ? "mm/s" : "mm";
                const wxString stVal = double_to_string(val, 2);
                const wxString msg_text = from_u8((boost::format(_utf8(L("Is it %s%% or %s %s?\n"
                    "YES for %s%%, \n"
                    "NO for %s %s."))) % stVal % stVal % sidetext % stVal % stVal % sidetext).str());
                WarningDialog dialog(m_parent, msg_text, _L("Parameter validation") + ": " + m_opt_id, wxYES | wxNO);
                if ((val > 100) && dialog.ShowModal() == wxID_YES) {
                    set_value(from_u8((boost::format("%s%%") % stVal).str()), false/*true*/);
                    str += "%%";
                }
				else
					set_value(stVal, false); // it's no needed but can be helpful, when inputted value contained "," instead of "."
            }
        }
        if (m_opt.opt_key == "thumbnails") {
            wxString        str_out = str;
            ThumbnailErrors errors  = validate_thumbnails_string(str_out);
            if (errors != enum_bitmask<ThumbnailError>()) {
                set_value(str_out, true);
                wxString error_str;
                if (errors.has(ThumbnailError::InvalidVal))
                    error_str += format_wxstr(_L("Invalid input format. Expected vector of dimensions in the following format: \"%1%\""),
                                              "XxY/EXT, XxY/EXT, ...");
                if (errors.has(ThumbnailError::OutOfRange)) {
                    if (!error_str.empty())
                        error_str += "\n\n";
                    error_str += _L("Input value is out of range");
                }
                if (errors.has(ThumbnailError::InvalidExt)) {
                    if (!error_str.empty())
                        error_str += "\n\n";
                    error_str += _L("Some extension in the input is invalid");
                }
                show_error(m_parent, error_str);
            } else if (str_out != str) {
                str = str_out;
                set_value(str, true);
            }
        }
        if (m_opt.opt_key == "small_area_infill_flow_compensation_model") {
            ConfigOptionStrings option_strings;
            std::string error;
            SmallAreaInfillFlowCompensationModel model;
            if (!option_strings.deserialize(into_u8(str)) ||
                !parse_small_area_infill_flow_compensation_model(option_strings.values, model, &error)) {
                if (check_value)
                    show_error(m_parent, from_u8(error));
                if (!m_value.empty())
                    set_value(from_u8(boost::any_cast<std::string>(m_value)), false);
                else
                    m_value = std::string();
                break;
            }
        }

        m_value = into_u8(str);
		break; }
    case coPoint:{
        Vec2d out_value;
        str.Replace(" ", wxEmptyString, true);
        if (!str.IsEmpty()) {
            bool              invalid_val      = true;
            double            x, y;
            wxStringTokenizer thumbnail(str, "x");
            if (thumbnail.HasMoreTokens()) {
                wxString x_str = thumbnail.GetNextToken();
                if (x_str.ToDouble(&x) && thumbnail.HasMoreTokens()) {
                    wxString y_str = thumbnail.GetNextToken();
                    if (y_str.ToDouble(&y) && !thumbnail.HasMoreTokens()) {
                        out_value  = Vec2d(x, y);
                        invalid_val = false;
                    }
                }
            }

            if (invalid_val) {
                wxString text_value;
                if (!m_value.empty()) text_value = get_thumbnail_string(boost::any_cast<Vec2d>(m_value));
                set_value(text_value, true);
                show_error(m_parent, format_wxstr(_L("Invalid format. Expected vector format: \"%1%\""), "XxY, XxY, ..."));
            }
        }

        m_value = out_value;
        break; }

    case coPoints: {
        std::vector<Vec2d> out_values;
        str.Replace(" ", wxEmptyString, true);
        if (!str.IsEmpty()) {
            bool invalid_val = false;
            bool out_of_range_val = false;
            wxStringTokenizer points(str, ",");
            while (points.HasMoreTokens()) {
                wxString token = points.GetNextToken();
                double x, y;
                wxStringTokenizer _point(token, "x");
                if (_point.HasMoreTokens()) {
                    wxString x_str = _point.GetNextToken();
                    if (x_str.ToDouble(&x) && _point.HasMoreTokens()) {
                        wxString y_str = _point.GetNextToken();
                        if (y_str.ToDouble(&y) && !_point.HasMoreTokens()) {
                            if (m_opt_id == "bed_exclude_area") {
                                if (0 <= x &&  0 <= y) {
                                    out_values.push_back(Vec2d(x, y));
                                    continue;
                                }
                            }
                            else if (m_opt_id == "printable_area") {
                                if (0 <= x && x <= 1000 && 0 <= y && y <= 1000) {
                                    out_values.push_back(Vec2d(x, y));
                                    continue;
                                }
                            }
                            else {
                                if (0 < x && x < 1000 && 0 < y && y < 1000) {
                                    out_values.push_back(Vec2d(x, y));
                                    continue;
                                }
                            }
                            out_of_range_val = true;
                            break;
                        }
                    }
                }
                invalid_val = true;
                break;
            }

            if (out_of_range_val) {
                wxString text_value;
                if (!m_value.empty())
                    text_value = get_thumbnails_string(boost::any_cast<std::vector<Vec2d>>(m_value));
                set_value(text_value, true);
                show_error(m_parent, _L("Value is out of range."));
            }
            else if (invalid_val) {
                wxString text_value;
                if (!m_value.empty())
                    text_value = get_thumbnails_string(boost::any_cast<std::vector<Vec2d>>(m_value));
                set_value(text_value, true);
                show_error(m_parent, format_wxstr(_L("Invalid format. Expected vector format: \"%1%\""),"XxY, XxY, ..." ));
            }
        }

        m_value = out_values;
        break; }

	default:
		break;
	}
}

void Field::msw_rescale()
{
	// update em_unit value
	m_em_unit = em_unit(m_parent);
}

void Field::sys_color_changed()
{
#ifdef _WIN32
	if (wxWindow* win = this->getWindow())
		wxGetApp().UpdateDarkUI(win);
#endif
}

std::vector<std::deque<wxWindow *>**> spools;
std::vector<std::deque<wxWindow *>*> spools2;
std::unordered_map<const wxWindow*, wxSize> s_pooled_window_dpi;
bool s_pooled_window_dpi_mismatch = false;

bool consume_pooled_window_dpi_mismatch()
{
    const bool mismatch = s_pooled_window_dpi_mismatch;
    s_pooled_window_dpi_mismatch = false;
    return mismatch;
}

void switch_window_pools()
{
    for (auto p : spools) {
        spools2.push_back(*p);
        *p = new std::deque<wxWindow*>;
    }
}

void release_window_pools()
{
    for (auto p : spools2) {
        delete p;
    }
    spools2.clear();
    s_pooled_window_dpi.clear();
    s_pooled_window_dpi_mismatch = false;
}

template<typename T>
struct Builder
{
    Builder()
    {
        pool_ = new std::deque<wxWindow*>;
        spools.push_back(&pool_);
    }

    template<typename... Args>
    T *build(wxWindow * p, Args ...args)
    {
        if (pool_->empty()) {
            auto t = new T(p, args...);
            t->SetClientData(pool_);
            return t;
        }
        auto t = dynamic_cast<T*>(pool_->front());
        pool_->pop_front();
        if (auto dpi_it = s_pooled_window_dpi.find(t); dpi_it != s_pooled_window_dpi.end()) {
            if (dpi_it->second != p->GetDPI())
                s_pooled_window_dpi_mismatch = true;
            s_pooled_window_dpi.erase(dpi_it);
        }
        t->Reparent(p);
        t->Enable();
        t->Show();
        return t;
    }
    std::deque<wxWindow*>* pool_;
};

struct wxEventFunctorRef
{
    wxEventFunctor * func;
};

wxEventFunctor & wxMakeEventFunctor(const int, wxEventFunctorRef func)
{
    return *func.func;
}

struct myEvtHandler : wxEvtHandler
{
    void UnbindAll()
    {
        size_t cookie;
        for (wxDynamicEventTableEntry *entry = GetFirstDynamicEntry(cookie);
                entry;
                entry = GetNextDynamicEntry(cookie)) {
            // In Field, All Bind has id, but for TextInput, ComboBox, SpinInput, all not
            if (entry->m_id != wxID_ANY && entry->m_lastId == wxID_ANY)
                Unbind(entry->m_eventType,
                    wxEventFunctorRef{entry->m_fn}, 
                    entry->m_id, 
                    entry->m_lastId, 
                    entry->m_callbackUserData);
            //DoUnbind(entry->m_id, entry->m_lastId, entry->m_eventType, *entry->m_fn, entry->m_callbackUserData);
        }
    }
};

static void unbind_events(wxEvtHandler *h)
{
    static_cast<myEvtHandler *>(h)->UnbindAll();
}

void free_window(wxWindow *win)
{
// #if !defined(__WXGTK__)
    if(win->IsBeingDeleted())
        return;
    unbind_events(win);
    for (auto c : win->GetChildren())
        if (dynamic_cast<wxTextCtrl*>(c))
            unbind_events(c);
    const wxSize dpi = win->GetDPI();
    win->Hide();
    if (auto sizer = win->GetContainingSizer())
        sizer->Clear();
    win->Reparent(wxGetApp().mainframe);
    if (win->GetClientData()) {
        reinterpret_cast<std::deque<wxWindow *>*>(win->GetClientData())->push_back(win);
        s_pooled_window_dpi[win] = dpi;
    }
// #else
//     delete win; // Calling this will result in a secondary release of memory
// #endif
}

template<class T>
bool is_defined_input_value(wxWindow* win, const ConfigOptionType& type)
{
    if (!win || (static_cast<T*>(win)->GetValue().empty() && type != coString && type != coStrings && type != coPoints && type != coPoint))
        return false;
    return true;
}

wxSize Field::process_input_size() const
{
    if (!m_opt.multiline && !m_opt.full_width && m_opt.width < 0 && m_opt.height < 0) {
        if (preset_parameter_surface(m_parent))
            return preset_input_size(*m_parent);
        if (in_process_parameter_list(m_parent))
            return m_parent->FromDIP(wxSize(settings_process_input_width, settings_process_input_height));
    }
    return wxDefaultSize;
}

namespace {

bool is_preset_editor(const wxWindow* parent, const ConfigOptionDef& option)
{
    return option.multiline && option.full_width && preset_parameter_surface(parent);
}

bool is_process_full_width_editor(const wxWindow* parent, const ConfigOptionDef& option)
{
    return option.multiline && option.full_width && in_process_parameter_list(parent);
}

void size_process_text_input(::TextInput& input, wxSize size)
{
    auto* editor = input.GetTextCtrl();
    const int editor_height = editor->GetBestSize().y;
    const wxSize editor_size = editor->GetSize();
    if (editor_size.y != editor_height)
        editor->SetSize(wxSize(editor_size.x, editor_height));
    size.y = std::max(size.y, editor_height + 2 * input.FromDIP(1));
    input.SetMinSize(size);
    input.SetSize(size);
}

} // namespace

void TextCtrl::BUILD() {
    const wxSize process_size = process_input_size();
    auto size = process_size == wxDefaultSize ? wxSize(def_width_wider() * m_em_unit, wxDefaultCoord) : process_size;
    const bool preset_editor = is_preset_editor(m_parent, m_opt);
    if (preset_editor)
        size.y = m_parent->FromDIP(settings_process_input_height);
    else if (m_opt.height >= 0)
        size.y = m_opt.height * m_em_unit;
    if (m_opt.width >= 0) size.SetWidth(m_opt.width*m_em_unit);

	wxString text_value = wxString("");

	switch (m_opt.type) {
	case coFloatOrPercent:
	{
		text_value = double_to_string(m_opt.default_value->getFloat());
		if (m_opt.get_default_value<ConfigOptionFloatOrPercent>()->percent)
			text_value += "%";
		break;
	}
	case coPercent:
	{
		text_value = wxString::Format(_T("%i"), int(m_opt.default_value->getFloat()));
		text_value += "%";
		break;
	}
	case coPercents:
	case coFloats:
	case coFloat:
	{
		double val = m_opt.type == coFloats ?
			m_opt.get_default_value<ConfigOptionFloats>()->get_at(m_opt_idx) :
			m_opt.type == coFloat ?
				m_opt.default_value->getFloat() :
				m_opt.get_default_value<ConfigOptionPercents>()->get_at(m_opt_idx);
		text_value = double_to_string(val);
        m_last_meaningful_value = text_value;
		break;
	}
	case coString:
		text_value = m_opt.get_default_value<ConfigOptionString>()->value;
		break;
	case coStrings:
	{
		const ConfigOptionStrings *vec = m_opt.get_default_value<ConfigOptionStrings>();
		if (vec == nullptr || vec->empty()) break; //for the case of empty default value
		text_value = vec->get_at(m_opt_idx);
		break;
	}
    case coPoint:
        text_value = get_thumbnail_string(m_opt.get_default_value<ConfigOptionPoint>()->value);
        break;
    case coPoints:
        text_value = get_thumbnails_string(m_opt.get_default_value<ConfigOptionPoints>()->values);
        break;
	default:
		break;
	}

	// BBS: new param ui style
    // const long style = m_opt.multiline ? wxTE_MULTILINE : wxTE_PROCESS_ENTER/*0*/;
    static Builder<::TextInputCtrl> builder1;
#ifdef __WXMSW__
    static Builder<::TextInputCtrl> themed_multiline_builder;
    const bool use_custom_scrollbar = m_opt.multiline &&
        (preset_parameter_surface(m_parent) || in_process_parameter_list(m_parent));
    auto& multiline_builder = use_custom_scrollbar ? themed_multiline_builder : builder1;
#else
    constexpr bool use_custom_scrollbar = false;
    auto& multiline_builder = builder1;
#endif
    static Builder<::TextInput> builder2;
    // Keep the fixed-size process inputs separate from other pooled text inputs.
    static Builder<::TextInput> process_builder;
    auto& single_line_builder = process_size == wxDefaultSize ? builder2 : process_builder;
    auto temp = m_opt.multiline
        ? (wxWindow*)multiline_builder.build(m_parent, wxID_ANY, "", wxDefaultPosition, size,
              wxTE_MULTILINE | (use_custom_scrollbar ? wxTE_NO_VSCROLL : 0))
        : single_line_builder.build(m_parent, "", "", "", wxDefaultPosition, size, wxTE_PROCESS_ENTER);
    // The generic "min" translation means "minimum". Keep the minute symbol literal.
    temp->SetLabel(m_opt.sidetext == "min" ? wxString("min") : _L(m_opt.sidetext));
	auto text_ctrl = m_opt.multiline ? ((TextInputCtrl *)temp)->text_ctrl : ((TextInput *) temp)->GetTextCtrl();
            // Use SetValue to initialize the visible text of the input control.
            // SetLabel does not reliably set the content for text-entry widgets.
            text_ctrl->SetValue(text_value);
    if (preset_editor || is_process_full_width_editor(m_parent, m_opt)) {
        // Reused editors may still have the height of a previous preset.
        if (!preset_editor && m_opt.height < 0)
            size.y = temp->FromDIP(settings_process_input_height);
        temp->SetMinSize(wxSize(-1, size.y));
    }
    if (process_size == wxDefaultSize)
        temp->SetSize(size);
    m_combine_side_text = !m_opt.multiline;
    if (parent_is_custom_ctrl && m_opt.height < 0)
        opt_height = (double) text_ctrl->GetSize().GetHeight() / m_em_unit;
    if (m_opt.is_code)
        temp->SetFont(Label::Body_13);

    text_ctrl->SetFont(Label::Body_14);
    if (process_size != wxDefaultSize) {
        text_ctrl->InvalidateBestSize();
        size_process_text_input(*static_cast<::TextInput*>(temp), process_size);
    }
    temp->SetForegroundColour(StateColor::darkModeColorFor(*wxBLACK));
	wxGetApp().UpdateDarkUI(temp);

    if (! m_opt.multiline && !wxOSX)
		// Only disable background refresh for single line input fields, as they are completely painted over by the edit control.
		// This does not apply to the multi-line edit field, where the last line and a narrow frame around the text is not cleared.
		temp->SetBackgroundStyle(wxBG_STYLE_PAINT);
#ifdef __WXOSX__
    text_ctrl->OSXDisableAllSmartSubstitutions(); // BBS
#endif // __WXOSX__

    temp->SetToolTip(get_tooltip_text(text_value));

    if (!m_opt.multiline) {
        text_ctrl->Bind(wxEVT_TEXT_ENTER, ([this, temp](wxEvent &e)
        {
#if !defined(__WXGTK__)
            e.Skip();
            temp->GetToolTip()->Enable(true);
#endif // __WXGTK__
            EnterPressed enter(this);
            propagate_value();
        }), text_ctrl->GetId());
    } else if (!use_custom_scrollbar) {
        // Orca: adds logic that scrolls the parent if the text control doesn't have focus
        text_ctrl->Bind(wxEVT_MOUSEWHEEL, [text_ctrl](wxMouseEvent& event) {
            if (text_ctrl->HasFocus() && text_ctrl->GetScrollRange(wxVERTICAL) != 1)
                event.Skip(); // don't consume the event so that the text control will scroll
            else
                text_ctrl->GetParent()->ScrollLines((event.GetWheelRotation() > 0 ? -1 : 1) * event.GetLinesPerAction());
        });
    }

	text_ctrl->Bind(wxEVT_LEFT_DOWN, ([temp](wxEvent &event)
	{
		//! to allow the default handling
		event.Skip();
		//! eliminating the g-code pop up text description
		bool flag = false;
#ifdef __WXGTK__
		// I have no idea why, but on GTK flag works in other way
		flag = true;
#endif // __WXGTK__
		temp->GetToolTip()->Enable(flag);
	}), text_ctrl->GetId());

	temp->Bind(wxEVT_KILL_FOCUS, ([this, temp](wxEvent &e)
	{
		e.Skip();
#if !defined(__WXGTK__)
		temp->GetToolTip()->Enable(true);
#endif // __WXGTK__
        if (!bEnterPressed)
            propagate_value();
	}), temp->GetId());
        /*
	// select all text using Ctrl+A
	temp->Bind(wxEVT_CHAR, ([temp](wxKeyEvent& event)
	{
		if (wxGetKeyState(wxKeyCode('A')) && wxGetKeyState(WXK_CONTROL))
			temp->SetSelection(-1, -1); //select all
		event.Skip();
	}));
*/

    // recast as a wxWindow to fit the calling convention
    window = dynamic_cast<wxWindow*>(temp);

    // Initialize internal value from the default text without validation.
    // This prevents an empty read (e.g. during page switch) from falling back to min
    // and popping an error dialog.
    {
        wxString init_str = text_ctrl->GetValue();
        get_value_by_opt_type(init_str, false);
    }
}

bool TextCtrl::value_was_changed()
{
    if (m_value.empty())
        return true;

    boost::any val = m_value;
    wxString   ret_str = text_ctrl()->GetValue(); // BBS
    // update m_value!
    // ret_str might be changed inside get_value_by_opt_type
    get_value_by_opt_type(ret_str);

    switch (m_opt.type) {
    case coInt:
        return boost::any_cast<int>(m_value) != boost::any_cast<int>(val);
    case coPercent:
    case coPercents:
    case coFloats:
    case coFloat: {
        if (m_opt.nullable && std::isnan(boost::any_cast<double>(m_value)) &&
                              std::isnan(boost::any_cast<double>(val)))
            return false;
        return boost::any_cast<double>(m_value) != boost::any_cast<double>(val);
    }
    case coString:
    case coStrings:
    case coFloatOrPercent:
    case coFloatsOrPercents:
        return boost::any_cast<std::string>(m_value) != boost::any_cast<std::string>(val);
    default:
        return true;
    }
}

void TextCtrl::propagate_value()
{
    
    if (!is_defined_input_value<wxTextCtrl>(text_ctrl(), m_opt.type)) { // BBS
		// on_kill_focus() cause a call of OptionsGroup::reload_config(),
		// Thus, do it only when it's really needed (when undefined value was input)
        if (!m_value.empty()) // BBS: null value
            on_kill_focus();
	} else if (value_was_changed())
        on_change_field();
}

void TextCtrl::set_value(const boost::any& value, bool change_event/* = false*/) {
    m_disable_change_event = !change_event;
    if (value.empty()) {
        // An empty value represents a mixed selection in the object/process UI.
        // Handle it before any_cast so nullable vector fields may be cleared safely.
        text_ctrl()->SetValue("");
    }
    else if (m_opt.nullable) {
        if (boost::any_cast<wxString>(value) != _(L("N/A")))
            m_last_meaningful_value = value;

        text_ctrl()->SetValue(boost::any_cast<wxString>(value)); // BBS
    }
    else
        text_ctrl()->SetValue(value.empty() ? "" : boost::any_cast<wxString>(value)); // BBS // BBS: null value
    m_disable_change_event = false;

    if (!change_event) {
        wxString ret_str = text_ctrl()->GetValue();
        /* Update m_value to correct work of next value_was_changed().
         * But after checking of entered value, don't fix the "incorrect" value and don't show a warning message,
         * just clear m_value in this case.
         */
        get_value_by_opt_type(ret_str, false);
    }
}

void TextCtrl::set_last_meaningful_value()
{
    text_ctrl()->SetValue(boost::any_cast<wxString>(m_last_meaningful_value)); // BBS
    //propagate_value();
    get_value();
    on_change_field();
}

void TextCtrl::update_na_value(const boost::any& value)
{
    m_na_value = boost::any_cast<wxString>(value);
}

void TextCtrl::set_na_value(bool change_event)
{
    m_disable_change_event = true;
    text_ctrl()->SetValue(m_na_value); // BBS
    //propagate_value();
    get_value();
    m_disable_change_event = false;
    if (change_event)
        on_change_field();
}

boost::any& TextCtrl::get_value()
{
    wxString ret_str = text_ctrl()->GetValue(); // BBS
    // When the control is empty (e.g. freshly switched page), don't validate to avoid spurious errors.
    // Keep the last meaningful/default value in m_value.
    get_value_by_opt_type(ret_str, !ret_str.IsEmpty());

    return m_value;
}

void TextCtrl::msw_rescale()
{
    Field::msw_rescale();
    const wxSize process_size = process_input_size();
    if (process_size != wxDefaultSize) {
        auto& input = *static_cast<::TextInput*>(window);
        input.Rescale();
        size_process_text_input(input, process_size);
        return;
    }

    const bool preset_editor = is_preset_editor(m_parent, m_opt);
    if (preset_editor || is_process_full_width_editor(m_parent, m_opt)) {
        auto& input = *static_cast<::TextInputCtrl*>(window);
        input.Rescale();
        const int height = preset_editor || m_opt.height < 0 ? input.GetContentHeight() : m_opt.height * m_em_unit;
        input.SetMinSize(wxSize(-1, height));
        input.SetSize(wxSize(input.GetSize().x, height));
        return;
    }

    auto size = wxSize(def_width_wider() * m_em_unit, wxDefaultCoord);

    if (m_opt.height >= 0)
        size.SetHeight(m_opt.height*m_em_unit);
    else if (parent_is_custom_ctrl && opt_height > 0)
        size.SetHeight(lround(opt_height*m_em_unit));
    if (m_opt.width >= 0) size.SetWidth(m_opt.width*m_em_unit);

    if (size != wxDefaultSize)
    {
        wxTextCtrl *field = text_ctrl(); // BBS
        if (parent_is_custom_ctrl)
            field->SetSize(size);
        else
            field->SetMinSize(size);
        if (field != window)
        {
            if (auto* input = dynamic_cast<::TextInput *>(window))
            {
                input->Rescale();

                // The current window height may still be the physical height from
                // the previous monitor. Derive the single-line height again from
                // the text control so a 300% -> 100% move can shrink the field.
                wxSize input_size = size;
                // opt_height is captured from the inner wxTextCtrl. It must not
                // be reused as the outer TextInput height or the child covers
                // the top and bottom border. Only m_opt.height is an explicit
                // outer height; otherwise rebuild it from current text metrics.
                if (m_opt.height < 0)
                    input_size.SetHeight(field->GetBestSize().GetHeight() + input->FromDIP(8));
                input->SetMinSize(input_size);
                input->SetSize(input_size);
                input->Refresh();
            }
            else if (auto* input = dynamic_cast<::TextInputCtrl*>(window))
            {
                input->Rescale();
            }
        }
    }
}

void TextCtrl::enable()
{
    window->Enable();
    text_ctrl()->SetEditable(true); // BBS
}
void TextCtrl::disable()
{
    window->Disable();
    text_ctrl()->SetEditable(false); // BBS
}

 // BBS
wxTextCtrl *TextCtrl::text_ctrl()
{
    wxTextCtrl *ctrl = nullptr;
    auto mutl_ctrl = dynamic_cast<::TextInputCtrl *>(window);
    if(nullptr != mutl_ctrl)
    {
        ctrl = mutl_ctrl->text_ctrl;
    }
    else
    {
        ctrl = dynamic_cast<::TextInput *>(window)->GetTextCtrl();
    }

    return ctrl;
}

#ifdef __WXGTK__
void TextCtrl::change_field_value(wxEvent& event)
{
    if ((bChangedValueEvent = (event.GetEventType()==wxEVT_KEY_UP)))
		on_change_field();
    event.Skip();
};
#endif //__WXGTK__

void CheckBox::BUILD() {
	auto size = wxSize(wxDefaultSize);
	if (m_opt.height >= 0) size.SetHeight(m_opt.height*m_em_unit);
	if (m_opt.width >= 0) size.SetWidth(m_opt.width*m_em_unit);

	bool check_value =	m_opt.type == coBool ?
						m_opt.default_value->getBool() : m_opt.type == coBools ?
							m_opt.get_default_value<ConfigOptionBools>()->get_at(m_opt_idx) :
    						false;

    m_last_meaningful_value = static_cast<unsigned char>(check_value);

	// BBS: use ::CheckBox
    static Builder<::CheckBox> builder;
	auto temp = builder.build(m_parent);
    temp->SetParameterSwitch();
	if (!wxOSX) temp->SetBackgroundStyle(wxBG_STYLE_PAINT);
	//temp->SetBackgroundColour(*wxWHITE);
	temp->SetValue(check_value);

	temp->Bind(wxEVT_TOGGLEBUTTON, ([this](wxCommandEvent & e) {
        m_is_na_val = false;
	    on_change_field();
		e.Skip();
	}), temp->GetId());

	temp->SetToolTip(get_tooltip_text(check_value ? "true" : "false"));

	// recast as a wxWindow to fit the calling convention
	window = dynamic_cast<wxWindow*>(temp);
}

void CheckBox::set_value(const bool value, bool change_event)
{
	m_disable_change_event = !change_event;
    dynamic_cast<::CheckBox *>(window)->SetValue(value); // BBS
	m_disable_change_event = false;
}

void CheckBox::set_value(const boost::any& value, bool change_event)
{
    m_disable_change_event = !change_event;
    if (value.empty()) {
        // Empty means that the selected objects have different values.
        m_is_na_val = false;
        dynamic_cast<::CheckBox*>(window)->SetValue(false);
    }
    else if (m_opt.nullable) {
        const bool is_value_unsigned_char = value.type() == typeid(unsigned char);
        m_is_na_val = is_value_unsigned_char && boost::any_cast<unsigned char>(value) == ConfigOptionBoolsNullable::nil_value();
        if (!m_is_na_val)
            m_last_meaningful_value = is_value_unsigned_char ? value : static_cast<unsigned char>(boost::any_cast<bool>(value));

        const auto bool_value = is_value_unsigned_char ? boost::any_cast<unsigned char>(value) != 0 : boost::any_cast<bool>(value);
        dynamic_cast<::CheckBox*>(window)->SetValue(m_is_na_val ? false : bool_value); // BBS
    }
    else if (!value.empty()) // BBS: null value
        dynamic_cast<::CheckBox*>(window)->SetValue(boost::any_cast<bool>(value)); // BBS
    dynamic_cast<::CheckBox*>(window)->SetHalfChecked(value.empty());
    m_disable_change_event = false;
}

void CheckBox::set_last_meaningful_value()
{
    if (m_opt.nullable) {
        m_is_na_val = false;
        auto* checkbox = dynamic_cast<::CheckBox*>(window);
        checkbox->SetValue(boost::any_cast<unsigned char>(m_last_meaningful_value) != 0); // BBS
        checkbox->SetHalfChecked(false);
        on_change_field();
    }
}

void CheckBox::set_na_value(bool change_event)
{
    if (m_opt.nullable) {
        m_disable_change_event = true;
        m_is_na_val = true;
        auto* checkbox = dynamic_cast<::CheckBox*>(window);
        checkbox->SetValue(false); // BBS
        checkbox->SetHalfChecked(true);
        get_value();
        m_disable_change_event = false;
        if (change_event)
            on_change_field();
    }
}

boost::any& CheckBox::get_value()
{
// 	boost::any m_value;
	bool value = dynamic_cast<::CheckBox*>(window)->GetValue(); // BBS
	if (m_opt.type == coBool)
		m_value = static_cast<bool>(value);
	else
		m_value = m_is_na_val ? ConfigOptionBoolsNullable::nil_value() : static_cast<unsigned char>(value);
 	return m_value;
}

void CheckBox::msw_rescale()
{
    Field::msw_rescale();

	// BBS: new param style
	::CheckBox* field = dynamic_cast<::CheckBox*>(window);
    //field->SetMinSize(wxSize(-1, int(1.5f*field->GetFont().GetPixelSize().y +0.5f)));
    field->Rescale();
}


void SpinCtrl::BUILD() {
    const wxSize process_size = process_input_size();
    auto size = process_size == wxDefaultSize ? wxSize(def_width_wider() * m_em_unit, wxDefaultCoord) : process_size;
    if (m_opt.height >= 0) size.SetHeight(m_opt.height*m_em_unit);
    if (m_opt.width >= 0) size.SetWidth(m_opt.width*m_em_unit);

	wxString	text_value = wxString("");
	int			default_value = 0;

	switch (m_opt.type) {
	case coInt:
		default_value = m_opt.default_value->getInt();
		text_value = wxString::Format(_T("%i"), default_value);
		break;
	case coInts:
	{
		const ConfigOptionInts *vec = m_opt.get_default_value<ConfigOptionInts>();
		if (vec == nullptr || vec->empty()) break;
		for (size_t id = 0; id < vec->size(); ++id)
		{
			default_value = vec->get_at(id);
			text_value += wxString::Format(_T("%i"), default_value);
		}
		break;
	}
	default:
		break;
	}

    const int min_val = m_opt.min == INT_MIN
#ifdef __WXOSX__
    // We will forcibly set the input value for SpinControl, since the value
    // inserted from the keyboard is not updated under OSX.
    // So, we can't set min control value bigger then 0.
    // Otherwise, it couldn't be possible to input from keyboard value
    // less then min_val.
    || m_opt.min > 0
#endif
    ? 0 : m_opt.min;
	const int max_val = m_opt.max < 2147483647 ? m_opt.max : 2147483647;

    static Builder<SpinInput> builder;
    static Builder<SpinInput> process_builder;
    auto& spin_builder = process_size == wxDefaultSize ? builder : process_builder;
    auto* temp = spin_builder.build(m_parent, "", "", wxDefaultPosition, size, wxSP_ARROW_KEYS);
    temp->SetSize(size);
    temp->SetLabel(_L(m_opt.sidetext));
        // Ensure the text control shows the default value using SetValue.
        temp->GetTextCtrl()->SetValue(text_value);
    temp->SetRange(min_val, max_val);
    temp->SetValue(default_value);
    m_combine_side_text = true;
#ifdef __WXGTK3__
	wxSize best_sz = temp->GetBestSize();
    if (process_size == wxDefaultSize && best_sz.x > size.x)
        temp->SetSize(wxSize(size.x + 2 * best_sz.y, best_sz.y));
#endif //__WXGTK3__
	// temp->SetFont(Slic3r::GUI::wxGetApp().normal_font()); // BBS
    if (process_size != wxDefaultSize)
        temp->SetMinSize(temp->GetSize());
    if (!wxOSX) temp->SetBackgroundStyle(wxBG_STYLE_PAINT);
	wxGetApp().UpdateDarkUI(temp);

    if (m_opt.height < 0 && parent_is_custom_ctrl)
        opt_height = (double)temp->GetTextCtrl()->GetSize().GetHeight() / m_em_unit;

    temp->Bind(wxEVT_KILL_FOCUS, ([this](wxEvent &e)
	{
        e.Skip();
        if (bEnterPressed) {
            bEnterPressed = false;
            return;
        }

        propagate_value();
	}), temp->GetId());

    temp->Bind(wxEVT_SPINCTRL, ([this](wxCommandEvent e) {  propagate_value();  }), temp->GetId()); 
    
    temp->Bind(wxEVT_TEXT_ENTER, ([this](wxCommandEvent & e)
    {
        e.Skip();
        propagate_value();
        bEnterPressed = true;
    }), temp->GetId());

	temp->GetTextCtrl()->Bind(wxEVT_TEXT, ([this, temp](wxCommandEvent e)
	{
// 		# On OSX / Cocoa, SpinInput::GetValue() doesn't return the new value
// 		# when it was changed from the text control, so the on_change callback
// 		# gets the old one, and on_kill_focus resets the control to the old value.
// 		# As a workaround, we get the new value from $event->GetString and store
// 		# here temporarily so that we can return it from get_value()

		long value;
		const bool parsed = e.GetString().ToLong(&value);
        if (!parsed || value < INT_MIN || value > INT_MAX)
            tmp_value = UNDEF_VALUE;
        else {
            tmp_value = std::min(std::max((int)value, m_opt.min), m_opt.max);
#ifdef __WXOSX__
#ifdef UNDEFINED__WXOSX__ // BBS
            // Forcibly set the input value for SpinControl, since the value
            // inserted from the keyboard or clipboard is not updated under OSX
            SpinInput* spin = static_cast<SpinInput*>(window);
            spin->SetValue(tmp_value);
            // But in SetValue() is executed m_text_ctrl->SelectAll(), so
            // discard this selection and set insertion point to the end of string
            // temp->GetText()->SetInsertionPointEnd();
#endif
#else
            // update value for the control only if it was changed in respect to the Min/max values
            if (tmp_value != (int)value) {
                temp->SetValue(tmp_value);
                // But after SetValue() cursor ison the first position
                // so put it to the end of string
                // int pos = std::to_string(tmp_value).length();
                // temp->SetSelection(pos, pos);
            }
#endif
        }
	}), temp->GetTextCtrl()->GetId());

	temp->SetToolTip(get_tooltip_text(text_value));

	// recast as a wxWindow to fit the calling convention
	window = dynamic_cast<wxWindow*>(temp);
}

void SpinCtrl::propagate_value()
{
    if (suppress_propagation)
        return;

    suppress_propagation = true;
    if (tmp_value == UNDEF_VALUE) {
        if (!m_value.empty()) // BBS: null value
            on_kill_focus();
	} else {
#ifdef __WXOSX__
        // check input value for minimum
        if (m_opt.min > 0 && tmp_value < m_opt.min) {
            SpinInput* spin = static_cast<SpinInput*>(window);
            spin->SetValue(m_opt.min);
            // spin->GetText()->SetInsertionPointEnd(); // BBS
        }
#endif
        auto ctrl = dynamic_cast<SpinInput *>(window);
        if (m_value.empty() 
            ? !ctrl->GetTextCtrl()->GetLabel().IsEmpty()
            : ctrl->GetValue() != boost::any_cast<int>(m_value))
            on_change_field();
    }
    suppress_propagation = false;
}

void SpinCtrl::set_value(const boost::any& value, bool change_event) {
    m_disable_change_event = !change_event;
    m_value = value;
    if (value.empty()) { // BBS: null value
        dynamic_cast<SpinInput*>(window)->SetValue(m_opt.min);
        dynamic_cast<SpinInput*>(window)->GetTextCtrl()->SetValue("");
    }
    else {
        tmp_value = boost::any_cast<int>(value);
        dynamic_cast<SpinInput*>(window)->SetValue(tmp_value);
    }
    m_disable_change_event = false;
}

void SpinCtrl::msw_rescale()
{
    Field::msw_rescale();

    SpinInput* field = dynamic_cast<SpinInput*>(window);
    const wxSize process_size = process_input_size();
    if (process_size != wxDefaultSize) {
        field->SetSize(process_size);
        field->SetMinSize(field->GetSize());
        return;
    }
    if (parent_is_custom_ctrl) {
        field->GetTextCtrl()->SetSize(wxSize(def_width_wider() * m_em_unit, lround(opt_height * m_em_unit)));
    } else {
        field->GetTextCtrl()->SetMinSize(wxSize(def_width_wider() * m_em_unit, int(1.9f * field->GetFont().GetPixelSize().y)));
    }
    field->SetSize(wxSize(def_width_wider() * m_em_unit, lround(opt_height * m_em_unit)));
}

#ifdef __WXOSX__
using choice_ctrl = ::ComboBox; // BBS
#else
using choice_ctrl = ::ComboBox; // BBS
#endif // __WXOSX__

static bool has_param_enum_icon(const std::string& icon_name)
{
    static std::unordered_map<std::string, bool> cache;
    auto [it, inserted] = cache.emplace(icon_name, false);
    if (inserted) {
        boost::filesystem::path image_path(Slic3r::resources_dir());
        image_path /= "images";
        it->second = boost::filesystem::exists(image_path / (icon_name + ".svg"));
    }
    return it->second;
}

static std::map<std::string, DynamicList*> dynamic_lists;

void Choice::register_dynamic_list(std::string const &optname, DynamicList *list) { dynamic_lists.emplace(optname, list); }

void DynamicList::update()
{
    for (auto c : m_choices) apply_on(c);
}

void DynamicList::add_choice(Choice *choice)
{
    auto iter = std::find(m_choices.begin(), m_choices.end(), choice);
    if (iter != m_choices.end()) return;
    apply_on(choice);
    m_choices.push_back(choice);
}

void DynamicList::remove_choice(Choice *choice)
{
    auto iter = std::find(m_choices.begin(), m_choices.end(), choice);
    if (iter != m_choices.end()) m_choices.erase(iter);
}

Choice::~Choice()
{
    if (m_list) { m_list->remove_choice(this); }
}

void Choice::BUILD()
{
    const wxSize process_size = process_input_size();
    wxSize size = process_size == wxDefaultSize ? wxSize(def_width_wider() * m_em_unit, wxDefaultCoord) : process_size;
    if (m_opt.height >= 0) size.SetHeight(m_opt.height*m_em_unit);
    if (m_opt.width >= 0) size.SetWidth(m_opt.width*m_em_unit);

    if (m_opt.nullable)
        m_last_meaningful_value = dynamic_cast<ConfigOptionEnumsGenericNullable const *>(m_opt.default_value.get())->get_at(0);

    choice_ctrl *              temp;
    auto         dynamic_list = dynamic_lists.find(m_opt.opt_key);
    if (dynamic_list != dynamic_lists.end())
        m_list = dynamic_list->second;
    if (m_opt.gui_type != ConfigOptionDef::GUIType::undefined && m_opt.gui_type != ConfigOptionDef::GUIType::select_open 
            && m_list == nullptr) {
        m_is_editable = true;
        static Builder<choice_ctrl> builder1;
        static Builder<choice_ctrl> process_builder1;
        auto& builder = process_size == wxDefaultSize ? builder1 : process_builder1;
        if ("filament_type" == m_opt_id)
        {
            temp = builder.build(m_parent, wxID_ANY, wxString(""), wxDefaultPosition, size, 0, nullptr, wxCB_READONLY);
        }
        else
        {
            temp = builder.build(m_parent, wxID_ANY, wxString(""), wxDefaultPosition, size, 0, nullptr, wxTE_PROCESS_ENTER);
        }
    }
    else {
#ifdef UNDEIFNED__WXOSX__ // __WXOSX__ // BBS
        /* wxBitmapComboBox with wxCB_READONLY style return NULL for GetTextCtrl(),
         * so ToolTip doesn't shown.
         * Next workaround helps to solve this problem
         */
        temp = new choice_ctrl();
        temp->SetTextCtrlStyle(wxTE_READONLY);
        temp->Create(m_parent, wxID_ANY, wxString(""), wxDefaultPosition, size, 0, nullptr);
#else
        static Builder<choice_ctrl> builder2;
        static Builder<choice_ctrl> process_builder2;
        auto& builder = process_size == wxDefaultSize ? builder2 : process_builder2;
        temp = builder.build(m_parent, wxID_ANY, wxString(""), wxDefaultPosition, size, 0, nullptr, wxCB_READONLY);
#endif //__WXOSX__
    }
    // temp->SetSize(size);
    temp->Clear();
    temp->GetDropDown().SetUseContentWidth(true);
    if (parent_is_custom_ctrl && m_opt.height < 0)
        opt_height = (double) temp->GetTextCtrl()->GetSize().GetHeight() / m_em_unit;

    // BBS
    temp->SetTextLabel(_L(m_opt.sidetext));
    temp->SetFont(Label::Body_14);
    m_combine_side_text = true;

#ifdef __WXGTK3__
    wxSize best_sz = temp->GetBestSize();
    if (process_size == wxDefaultSize && best_sz.x > size.x)
        temp->SetSize(best_sz);
#endif //__WXGTK3__

    if (process_size != wxDefaultSize) {
        size_process_text_input(*temp, process_size);
    } else if (size != wxDefaultSize) {
        if (m_opt.height < 0 && parent_is_custom_ctrl && opt_height > 0)
            size.SetHeight(lround(opt_height * m_em_unit));
        if (temp->GetSize() != size)
            temp->SetSize(size);
        if (temp->GetMinSize() != size)
            temp->SetMinSize(size);
    }

	//temp->SetFont(Slic3r::GUI::wxGetApp().normal_font());
    if (!wxOSX) temp->SetBackgroundStyle(wxBG_STYLE_PAINT);

	// recast as a wxWindow to fit the calling convention
	window = dynamic_cast<wxWindow*>(temp);

	if (! m_opt.enum_labels.empty() || ! m_opt.enum_values.empty()) {
		if (m_opt.enum_labels.empty()) {
			// Append non-localized enum_values
			for (auto el : m_opt.enum_values)
				temp->Append(el);
		} else {
			// Append localized enum_labels
            int i = 0;
            for (auto el : m_opt.enum_labels) {
                auto icon_name = "param_" + m_opt.enum_values[i];
                if (has_param_enum_icon(icon_name)) {
                    ScalableBitmap bm(temp, icon_name, in_process_parameter_list(temp) ? process_choice_icon_size : 24);
				    temp->Append(_(el), bm.bmp());
                } else {
                    temp->Append(_(el));
                }
                ++i;
            }
		}
		set_selection();
    } else if (m_list) {
        m_list->add_choice(this);
        set_selection();
    }

    temp->Bind(wxEVT_MOUSEWHEEL, [this](wxMouseEvent& e) {
        if (m_suppress_scroll && !m_is_dropped)
            e.StopPropagation();
        else
            e.Skip();
        }, temp->GetId());
    temp->Bind(wxEVT_COMBOBOX_DROPDOWN, [this](wxCommandEvent&) { m_is_dropped = true; }, temp->GetId());
    temp->Bind(wxEVT_COMBOBOX_CLOSEUP,  [this](wxCommandEvent&) { m_is_dropped = false; }, temp->GetId());

    temp->Bind(wxEVT_COMBOBOX,          [this](wxCommandEvent&) { on_change_field(); }, temp->GetId());

    if (m_is_editable) {
        temp->Bind(wxEVT_KILL_FOCUS, [this](wxEvent& e) {
            e.Skip();
            if (!bEnterPressed)
                propagate_value();
        }, temp->GetId() );

        temp->Bind(wxEVT_TEXT_ENTER, [this](wxEvent& e) {
            EnterPressed enter(this);
            propagate_value();
        }, temp->GetId() );
    }

	//temp->SetToolTip(get_tooltip_text(temp->GetValue()));
}

void Choice::propagate_value()
{
    if (m_opt.type == coStrings) {
        on_change_field();
        return;
    }

    if (is_defined_input_value<choice_ctrl>(window, m_opt.type)) {
        switch (m_opt.type) {
        case coFloatOrPercent:
        {
            std::string old_val = !m_value.empty() ? boost::any_cast<std::string>(m_value) : "";
            if (old_val == boost::any_cast<std::string>(get_value()))
                return;
            break;
        }
        case coInt:
        {
            int old_val = !m_value.empty() ? boost::any_cast<int>(m_value) : 0;
            if (old_val == boost::any_cast<int>(get_value()))
                return;
            break;
        }
        default:
        {
            double old_val = !m_value.empty() ? boost::any_cast<double>(m_value) : -99999;
            if (fabs(old_val - boost::any_cast<double>(get_value())) <= 0.0001)
                return;
        }
        }
        on_change_field();
    }
    else if (!m_value.empty()) // BBS: null value
        on_kill_focus();
}

void Choice::suppress_scroll()
{
    m_suppress_scroll = true;
}

void Choice::set_selection()
{
    /* To prevent earlier control updating under OSX set m_disable_change_event to true
     * (under OSX wxBitmapComboBox send wxEVT_COMBOBOX even after SetSelection())
     */
    //m_disable_change_event = true;

	wxString text_value = wxString("");

    choice_ctrl* field = dynamic_cast<choice_ctrl*>(window);
	switch (m_opt.type) {
	case coEnum:{
        field->SetSelection(m_opt.default_value->getInt());
		break;
	}
	case coFloat:
	case coPercent:	{
		double val = m_opt.default_value->getFloat();
		text_value = val - int(val) == 0 ? wxString::Format(_T("%i"), int(val)) : wxNumberFormatter::ToString(val, 1);
		break;
	}
	case coInt:{
		text_value = wxString::Format(_T("%i"), int(m_opt.default_value->getInt()));
		break;
	}
	case coStrings:{
		text_value = m_opt.get_default_value<ConfigOptionStrings>()->get_at(m_opt_idx);
		break;
	}
	case coFloatOrPercent: {
		text_value = double_to_string(m_opt.default_value->getFloat());
		if (m_opt.get_default_value<ConfigOptionFloatOrPercent>()->percent)
			text_value += "%";
		break;
	}
    default: break;
	}

	if (!text_value.IsEmpty()) {
        size_t idx = 0;
		for (auto el : m_opt.enum_values) {
			if (el == text_value)
				break;
			++idx;
		}
		idx == m_opt.enum_values.size() ? field->SetValue(text_value) : field->SetSelection(idx);
	}
}

void Choice::set_value(const std::string& value, bool change_event)  //! Redundant?
{
    m_disable_change_event = !change_event;

	size_t idx=0;
	for (auto el : m_opt.enum_values)
	{
		if (el == value)
			break;
		++idx;
	}

    choice_ctrl* field = dynamic_cast<choice_ctrl*>(window);
	idx == m_opt.enum_values.size() ?
		field->SetValue(value) :
		field->SetSelection(idx);

	m_disable_change_event = false;
}

void Choice::set_value(const boost::any& value, bool change_event)
{
	m_disable_change_event = !change_event;

    choice_ctrl* field = dynamic_cast<choice_ctrl*>(window);

    // BBS: null value
    if (value.empty()) {
        field->SetValue("");
        m_value = value;
        m_disable_change_event = false;
        return;
    }

	switch (m_opt.type) {
	case coInt:
	case coFloat:
	case coPercent:
	case coFloatOrPercent:
	case coString:
	case coStrings: {
		wxString text_value;
		if (m_opt.type == coInt)
			text_value = wxString::Format(_T("%i"), int(boost::any_cast<int>(value)));
		else
			text_value = boost::any_cast<wxString>(value);
        size_t idx = 0;
        const std::vector<std::string>& enums = m_opt.enum_values.empty() ? m_opt.enum_labels : m_opt.enum_values;
		for (auto el : enums)
		{
			if (el == text_value)
				break;
			++idx;
		}
        if (m_list)
			field->SetSelection(m_list->index_of(text_value));
        else if (idx == enums.size()) {
            // For editable Combobox under OSX is needed to set selection to -1 explicitly,
            // otherwise selection doesn't be changed
            field->SetSelection(-1);
            field->SetValue(text_value);
        }
        else
			field->SetSelection(idx);

        if (!m_value.empty() && m_opt.opt_key == "sparse_infill_density") {
            // If m_value was changed before, then update m_value here too to avoid case 
            // when control's value is already changed from the ConfigManipulation::update_print_fff_config(),
            // but m_value doesn't respect it.
            if (double val; text_value.ToDouble(&val))
                m_value = val;
        }

		break;
	}
	case coEnum:
    // BBS
    case coEnums: {
		int val = boost::any_cast<int>(value);

        // Support ThirdPartyPrinter
        if (m_opt_id.compare("host_type") == 0 && val != 0 &&
			m_opt.enum_values.size() > field->GetCount()) // for case, when PrusaLink isn't used as a HostType
			val--;
        if (m_opt_id == "top_surface_pattern" || m_opt_id == "bottom_surface_pattern" || m_opt_id == "internal_solid_infill_pattern" ||
            m_opt_id == "sparse_infill_pattern" || m_opt_id == "support_style" || m_opt_id == "curr_bed_type" ||
            m_opt_id == "locked_skin_infill_pattern" || m_opt_id == "locked_skeleton_infill_pattern") {
			std::string key;
			const t_config_enum_values& map_names = *m_opt.enum_keys_map;
			for (auto it : map_names)
				if (val == it.second) {
					key = it.first;
					break;
				}

			const std::vector<std::string>& values = m_opt.enum_values;
			auto it = std::find(values.begin(), values.end(), key);
			val = it == values.end() ? 0 : it - values.begin();
		}
        if (m_opt.nullable) {
            if (val != ConfigOptionEnumsGenericNullable::nil_value())
                m_last_meaningful_value = value;
            else
                val = -1;
        }
		field->SetSelection(val);
		break;
	}
	default:
		break;
	}

	m_disable_change_event = false;
}

//! it's needed for _update_serial_ports()
void Choice::set_values(const std::vector<std::string>& values)
{
	if (values.empty())
		return;
	m_disable_change_event = true;

// 	# it looks that Clear() also clears the text field in recent wxWidgets versions,
// 	# but we want to preserve it
	auto ww = dynamic_cast<choice_ctrl*>(window);
	auto value = ww->GetValue();
	ww->Clear();
	ww->Append("");
	for (const auto &el : values)
		ww->Append(wxString(el));
	ww->SetValue(value);

	m_disable_change_event = false;
}

void Choice::set_values(const wxArrayString &values)
{
	if (values.empty())
		return;

	m_disable_change_event = true;

	// 	# it looks that Clear() also clears the text field in recent wxWidgets versions,
	// 	# but we want to preserve it
	auto ww = dynamic_cast<choice_ctrl*>(window);
	auto value = ww->GetValue();
	ww->Clear();
//	ww->Append("");
	for (const auto &el : values)
		ww->Append(el);
	ww->SetValue(value);

	m_disable_change_event = false;
}

boost::any& Choice::get_value()
{
    choice_ctrl* field = dynamic_cast<choice_ctrl*>(window);

	wxString ret_str = field->GetValue();

	// options from right panel
	std::vector <std::string> right_panel_options{ "support", "pad", "scale_unit" };
	for (auto rp_option: right_panel_options)
		if (m_opt_id == rp_option)
			return m_value = boost::any(ret_str);

    // BBS
	if (m_opt.type == coEnum || m_opt.type == coEnums)
	{
        if (m_opt.nullable && field->GetSelection() == -1)
            m_value = ConfigOptionEnumsGenericNullable::nil_value();
        else if (m_opt_id == "top_surface_pattern" || m_opt_id == "bottom_surface_pattern" || m_opt_id == "internal_solid_infill_pattern" ||
                 m_opt_id == "sparse_infill_pattern" || m_opt_id == "support_style" || m_opt_id == "curr_bed_type" ||
                 m_opt_id == "locked_skin_infill_pattern" || m_opt_id == "locked_skeleton_infill_pattern") {
			const std::string& key = m_opt.enum_values[field->GetSelection()];
			m_value = int(m_opt.enum_keys_map->at(key));
		}
        // Support ThirdPartyPrinter
        else if (m_opt_id.compare("host_type") == 0 && m_opt.enum_values.size() > field->GetCount()) {
            // for case, when PrusaLink isn't used as a HostType
            m_value = field->GetSelection() + 1;
        } else
			m_value = field->GetSelection();
	}
    else if (m_opt.gui_type == ConfigOptionDef::GUIType::f_enum_open || m_opt.gui_type == ConfigOptionDef::GUIType::i_enum_open) {
        const int ret_enum = field->GetSelection();
        if (m_list) {
            ret_str = m_list->get_value(ret_enum);
            get_value_by_opt_type(ret_str);
        } else if (ret_enum < 0 || m_opt.enum_values.empty() || m_opt.type == coStrings ||
            (ret_str != m_opt.enum_values[ret_enum] && ret_str != _(m_opt.enum_labels[ret_enum])))
			// modifies ret_string!
            get_value_by_opt_type(ret_str);
        else if (m_opt.type == coFloatOrPercent)
            m_value = m_opt.enum_values[ret_enum];
        else if (m_opt.type == coInt)
            m_value = atoi(m_opt.enum_values[ret_enum].c_str());
        else
            m_value = string_to_double_decimal_point(m_opt.enum_values[ret_enum]);
    }
	else
		// modifies ret_string!
        get_value_by_opt_type(ret_str);

	return m_value;
}

void Choice::set_last_meaningful_value()
{
    if (m_opt.nullable) {
        set_value(m_last_meaningful_value, false);
        on_change_field();
    }
}

void Choice::update_na_value(const boost::any& value)
{
    m_na_value = boost::any_cast<wxString>(value);
}

void Choice::set_na_value(bool change_event)
{
    m_disable_change_event = true;
    auto* field = dynamic_cast<choice_ctrl*>(window);
    field->SetSelection(-1);
    field->SetValue(m_na_value);
    get_value();
    m_disable_change_event = false;
    if (change_event)
        on_change_field();
}

void Choice::enable()  { dynamic_cast<choice_ctrl*>(window)->Enable(); }
void Choice::disable() { dynamic_cast<choice_ctrl*>(window)->Disable(); }

void Choice::msw_rescale()
{
    Field::msw_rescale();

    auto* combo = static_cast<choice_ctrl*>(window);
    auto* field = combo->GetTextCtrl();
#ifdef UNDEFINED__WXOSX__ // BBS
    const wxString selection = field->GetValue();// field->GetString(index);

	/* To correct scaling (set new controll size) of a wxBitmapCombobox
	 * we need to refill control with new bitmaps. So, in our case :
	 * 1. clear control
	 * 2. add content
	 * 3. add scaled "empty" bitmap to the at least one item
	 */
    field->Clear();
    wxSize size(wxDefaultSize);
    size.SetWidth((m_opt.width > 0 ? m_opt.width : def_width_wider()) * m_em_unit);

    // Set rescaled min height to correct layout
    field->SetMinSize(wxSize(-1, int(1.5f*field->GetFont().GetPixelSize().y + 0.5f)));
    // Set rescaled size
    field->SetSize(size);

    size_t idx = 0;
    if (! m_opt.enum_labels.empty() || ! m_opt.enum_values.empty()) {
    	size_t counter = 0;
    	bool   labels = ! m_opt.enum_labels.empty();
        for (const std::string &el : labels ? m_opt.enum_labels : m_opt.enum_values) {
        	wxString text = labels ? _(el) : from_u8(el);
            field->Append(text);
            if (text == selection)
                idx = counter;
            ++ counter;
        }
    }

    idx == m_opt.enum_values.size() ?
        field->SetValue(selection) :
        field->SetSelection(idx);
#else
    if (!m_opt.enum_labels.empty()) {
        int i = 0;
        auto temp = dynamic_cast<choice_ctrl *>(window);
        for (auto el : m_opt.enum_values) {
            auto icon_name = "param_" + m_opt.enum_values[i];
            if (has_param_enum_icon(icon_name)) {
                ScalableBitmap bm(window, icon_name, in_process_parameter_list(window) ? process_choice_icon_size : 24);
                temp->SetItemBitmap(i, bm.bmp());
            }
            ++i;
        }
    }
    const wxSize process_size = process_input_size();
    if (process_size != wxDefaultSize) {
        combo->Rescale();
        size_process_text_input(*combo, process_size);
        return;
    }

    auto size = wxSize(def_width_wider() * m_em_unit, wxDefaultCoord);
    if (m_opt.height >= 0)
        size.SetHeight(m_opt.height * m_em_unit);
    else if (parent_is_custom_ctrl && opt_height > 0)
        size.SetHeight(lround(opt_height * m_em_unit));
    if (m_opt.width >= 0) size.SetWidth(m_opt.width * m_em_unit);

    if (parent_is_custom_ctrl)
        field->SetSize(size);
    else
        field->SetMinSize(size);
    window->SetSize(size);
    window->SetMinSize(size);
    dynamic_cast<choice_ctrl*>(window)->Rescale();
#endif
}

void ColourPicker::BUILD()
{
	auto size = wxSize(def_width() * m_em_unit, wxDefaultCoord);
    if (m_opt.height >= 0) size.SetHeight(m_opt.height*m_em_unit);
    if (m_opt.width >= 0) size.SetWidth(m_opt.width*m_em_unit);

	// Validate the color
	wxString clr_str(m_opt.type == coString ? m_opt.get_default_value<ConfigOptionString>()->value : m_opt.get_default_value<ConfigOptionStrings>()->get_at(m_opt_idx));
	wxColour clr(clr_str);
	if (clr_str.IsEmpty() || !clr.IsOk()) {
		clr = wxTransparentColour;
	}

	auto temp = new wxColourPickerCtrl(m_parent, wxID_ANY, clr, wxDefaultPosition, size);
    if (parent_is_custom_ctrl && m_opt.height < 0)
        opt_height = (double)temp->GetSize().GetHeight() / m_em_unit;
    temp->SetFont(Slic3r::GUI::wxGetApp().normal_font());
    convert_to_picker_widget(temp);
    if (!wxOSX) temp->SetBackgroundStyle(wxBG_STYLE_PAINT);

	wxGetApp().UpdateDarkUI(temp->GetPickerCtrl());

	// 	// recast as a wxWindow to fit the calling convention
	window = dynamic_cast<wxWindow*>(temp);

	temp->Bind(wxEVT_COLOURPICKER_CHANGED, ([this](wxCommandEvent e) { on_change_field(); }), temp->GetId());

	temp->SetToolTip(get_tooltip_text(clr_str));
}

void ColourPicker::set_undef_value(wxColourPickerCtrl* field)
{
    field->SetColour(wxTransparentColour);

    wxButton* btn = dynamic_cast<wxButton*>(field->GetPickerCtrl());
    if (!btn->GetBitmap().IsOk()) return;

    wxImage image(btn->GetBitmap().GetSize());
    image.InitAlpha();
    memset(image.GetAlpha(), 0, image.GetWidth() * image.GetHeight());
    wxBitmap   bmp(std::move(image));
    wxMemoryDC dc(bmp);
    if (!dc.IsOk()) return;
#ifdef __WXMSW__
    wxGCDC dc2(dc);
#else
    wxDC &dc2(dc);
#endif
    dc2.SetPen(wxPen("#F1754E", 1));

    const wxRect rect = wxRect(0, 0, bmp.GetWidth(), bmp.GetHeight());
    dc2.DrawLine(rect.GetLeftBottom(), rect.GetTopRight());

    dc.SelectObject(wxNullBitmap);
    btn->SetBitmapLabel(bmp);
}

void ColourPicker::set_value(const boost::any& value, bool change_event)
{
    m_disable_change_event = !change_event;
    const wxString clr_str(boost::any_cast<wxString>(value));
    auto field = dynamic_cast<wxColourPickerCtrl*>(window);

    wxColour clr(clr_str);
    if (clr_str.IsEmpty() || !clr.IsOk())
        set_undef_value(field);
    else
        field->SetColour(clr);

    m_disable_change_event = false;
}

boost::any& ColourPicker::get_value()
{
    save_colors_to_config();
	auto colour = static_cast<wxColourPickerCtrl*>(window)->GetColour();
    if (colour == wxTransparentColour)
        m_value = std::string("");
    else {
        m_value = encode_color(ColorRGB(colour.Red(), colour.Green(), colour.Blue()));
    }
	return m_value;
}

void ColourPicker::msw_rescale()
{
    Field::msw_rescale();

	wxColourPickerCtrl* field = dynamic_cast<wxColourPickerCtrl*>(window);
    auto size = wxSize(def_width() * m_em_unit, wxDefaultCoord);
    if (m_opt.height >= 0)
        size.SetHeight(m_opt.height * m_em_unit);
    else if (parent_is_custom_ctrl && opt_height > 0)
        size.SetHeight(lround(opt_height * m_em_unit));
    if (m_opt.width >= 0) size.SetWidth(m_opt.width * m_em_unit);
    if (parent_is_custom_ctrl)
        field->SetSize(size);
    else
        field->SetMinSize(size);

    if (field->GetColour() == wxTransparentColour)
        set_undef_value(field);
}

void ColourPicker::sys_color_changed()
{
#ifdef _WIN32
	if (wxWindow* win = this->getWindow())
		if (wxColourPickerCtrl* picker = dynamic_cast<wxColourPickerCtrl*>(win))
			wxGetApp().UpdateDarkUI(picker->GetPickerCtrl(), true);
#endif
}

void ColourPicker::on_button_click(wxCommandEvent &event) {
#if !defined(__linux__) && !defined(__LINUX__)
    if (m_clrData) {
        std::vector<std::string> colors = wxGetApp().app_config->get_custom_color_from_config();
        for (int i = 0; i < colors.size(); i++) {
            m_clrData->SetCustomColour(i, string_to_wxColor(colors[i]));
        }
    }
    m_picker_widget->OnButtonClick(event);
#endif
}

void ColourPicker::convert_to_picker_widget(wxColourPickerCtrl *widget)
{
#if !defined(__linux__) && !defined(__LINUX__)
    m_picker_widget = dynamic_cast<wxColourPickerWidget*>(widget->GetPickerCtrl());
    if (m_picker_widget) {
        m_picker_widget->Bind(wxEVT_BUTTON, &ColourPicker::on_button_click, this);
        m_clrData = m_picker_widget->GetColourData();
    }
#endif
}

void ColourPicker::save_colors_to_config() {
#if !defined(__linux__) && !defined(__LINUX__)
    if (m_clrData) {
        std::vector<std::string> colors;
        if (colors.size() != CUSTOM_COLOR_COUNT) {
            colors.resize(CUSTOM_COLOR_COUNT);
        }
        for (int i = 0; i < CUSTOM_COLOR_COUNT; i++) {
            colors[i] = color_to_string(m_clrData->GetCustomColour(i));
        }
        wxGetApp().app_config->save_custom_color_to_config(colors);
    }
#endif
}

void PointCtrl::BUILD()
{
	auto temp = new wxBoxSizer(wxHORIZONTAL);
	m_combine_side_text = true; // Prefer using side text in input box

    //const wxSize field_size(4 * m_em_unit, -1);
    const wxSize  field_size((m_opt.width >= 0 ? m_opt.width : def_width_wider()) * m_em_unit, -1); // ORCA match width with other components
    Slic3r::Vec2d default_pt;
    if(m_opt.type == coPoints)
	    default_pt = m_opt.get_default_value<ConfigOptionPoints>()->values.at(0);
    else
        default_pt = m_opt.get_default_value<ConfigOptionPoint>()->value;
	double val = default_pt(0);
	wxString X = val - int(val) == 0 ? wxString::Format(_T("%i"), int(val)) : wxNumberFormatter::ToString(val, 2, wxNumberFormatter::Style_None);
	val = default_pt(1);
	wxString Y = val - int(val) == 0 ? wxString::Format(_T("%i"), int(val)) : wxNumberFormatter::ToString(val, 2, wxNumberFormatter::Style_None);

	long style = wxTE_PROCESS_ENTER;
//#ifdef _WIN32
//	style |= wxBORDER_SIMPLE;
//#endif
    // ORCA add icons to point control boxes instead of using text for X / Y
    x_input = new ::TextInput(m_parent, X, m_opt.sidetext, "inputbox_x", wxDefaultPosition, field_size, style);
    y_input = new ::TextInput(m_parent, Y, m_opt.sidetext, "inputbox_y", wxDefaultPosition, field_size, style);
    x_textctrl = x_input->GetTextCtrl();
    y_textctrl = y_input->GetTextCtrl();
    x_textctrl->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    y_textctrl->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    if (parent_is_custom_ctrl && m_opt.height < 0)
        opt_height = (double)x_textctrl->GetSize().GetHeight() / m_em_unit;

    x_input->SetFont(Slic3r::GUI::wxGetApp().normal_font());
    x_input->SetBackgroundStyle(wxBG_STYLE_PAINT);
    y_input->SetFont(Slic3r::GUI::wxGetApp().normal_font());
    y_input->SetBackgroundStyle(wxBG_STYLE_PAINT);

	//auto static_text_x = new wxStaticText(m_parent, wxID_ANY, "x : ");
	//auto static_text_y = new wxStaticText(m_parent, wxID_ANY, "   y : ");
	//static_text_x->SetFont(Slic3r::GUI::wxGetApp().normal_font());
	//static_text_x->SetBackgroundStyle(wxBG_STYLE_PAINT);
	//static_text_y->SetFont(Slic3r::GUI::wxGetApp().normal_font());
	//static_text_y->SetBackgroundStyle(wxBG_STYLE_PAINT);

	wxGetApp().UpdateDarkUI(x_input);
	wxGetApp().UpdateDarkUI(y_input);
	//wxGetApp().UpdateDarkUI(static_text_x, false, true);
	//wxGetApp().UpdateDarkUI(static_text_y, false, true);

	//temp->Add(static_text_x, 0, wxALIGN_CENTER_VERTICAL, 0);
	temp->Add(x_input);
	//temp->Add(static_text_y, 0, wxALIGN_CENTER_VERTICAL, 0);
	temp->Add(y_input);

    x_textctrl->Bind(wxEVT_TEXT_ENTER, ([this](wxCommandEvent e) { propagate_value(x_textctrl); }), x_textctrl->GetId());
	y_textctrl->Bind(wxEVT_TEXT_ENTER, ([this](wxCommandEvent e) { propagate_value(y_textctrl); }), y_textctrl->GetId());

    x_textctrl->Bind(wxEVT_KILL_FOCUS, ([this](wxEvent& e) { e.Skip(); propagate_value(x_textctrl); }), x_textctrl->GetId());
    y_textctrl->Bind(wxEVT_KILL_FOCUS, ([this](wxEvent& e) { e.Skip(); propagate_value(y_textctrl); }), y_textctrl->GetId());
    // Commit shared coordinates only on Enter or focus loss. A partial number must not overwrite all slots.
    for (auto* input : {x_textctrl, y_textctrl})
        input->Bind(wxEVT_TEXT, [this, input](wxCommandEvent& e) {
            e.Skip();
            if (m_value.type() != typeid(std::vector<Vec2d>))
                propagate_value(input);
        });

	// 	// recast as a wxWindow to fit the calling convention
	sizer = dynamic_cast<wxSizer*>(temp);

	x_textctrl->SetToolTip(get_tooltip_text(X+", "+Y));
	y_textctrl->SetToolTip(get_tooltip_text(X+", "+Y));
}

void PointCtrl::msw_rescale()
{
    Field::msw_rescale();

    //wxSize field_size(4 * m_em_unit, -1);
    wxSize field_size((m_opt.width >= 0 ? m_opt.width : def_width_wider()) * m_em_unit, -1); // ORCA match width with other components
    if (parent_is_custom_ctrl)
        field_size.SetHeight(lround(opt_height * m_em_unit));

    // Refresh the child font/icon metrics first, then use a concrete height. Passing
    // wxDefaultCoord (-1) back to SetSize() during a DPI transition may collapse the
    // X/Y controls to zero height on Windows.
    for (TextInput* input : {x_input, y_input}) {
        input->Rescale();

        wxSize scaled_size = field_size;
        if (m_opt.height < 0) {
            wxTextCtrl* text = input->GetTextCtrl();
            scaled_size.SetHeight(text ? text->GetBestSize().GetHeight() + input->FromDIP(8)
                                       : (m_parent ? m_parent->FromDIP(24) : 24));
        }
        input->SetMinSize(scaled_size);
        input->SetSize(scaled_size);
        input->Refresh();
    }

    // OG_CustomCtrl positions both inputs directly. Its detached field sizer
    // has no allocated size, so Layout() would collapse the inputs to 0x0.
    if (!parent_is_custom_ctrl)
        sizer->Layout();
    if (m_parent)
        m_parent->Layout();
}

void PointCtrl::sys_color_changed()
{
#ifdef _WIN32
    for (wxSizerItem* item: sizer->GetChildren())
        if (item->IsWindow())
            wxGetApp().UpdateDarkUI(item->GetWindow());
#endif
}

bool PointCtrl::value_was_changed(wxTextCtrl* win)
{
	if (m_value.empty())
		return true;

	boost::any val = m_value;
	// update m_value!
	get_value();

	return boost::any_cast<Vec2d>(m_value) != boost::any_cast<Vec2d>(val);
}

void PointCtrl::propagate_value(wxTextCtrl* win)
{
    if (auto* offsets = boost::any_cast<std::vector<Vec2d>>(&m_value)) {
        if (!win->IsModified() || m_disable_change_event)
            return;
        double value = 0.;
        const bool valid = win->GetValue().ToDouble(&value) && std::isfinite(value);
        if (!valid || value < m_opt.min || value > m_opt.max) {
            const bool empty = win->GetValue().empty();
            set_value(m_value, false);
            if (!empty)
                show_error(m_parent, valid ? _L("Value is out of range.") : _L("Invalid numeric."));
            return;
        }
        const int axis = win == x_textctrl ? 0 : 1;
        bool changed = false;
        for (auto& offset : *offsets) {
            changed |= offset[axis] != value;
            offset[axis] = value;
        }
        set_value(m_value, false);
        if (changed)
            on_change_field();
        return;
    }
    if (win->GetValue().empty())
        on_kill_focus();
	else if (value_was_changed(win))
        on_change_field();
}

void PointCtrl::set_value(const Vec2d& value, bool change_event)
{
	m_disable_change_event = !change_event;

	double val = value(0);
    double x, y;
    x_textctrl->GetValue().ToDouble(&x);
    if(fabs(x - val) > 0.0001)
	    x_textctrl->SetValue(val - int(val) == 0 ? wxString::Format(_T("%i"), int(val)) : wxNumberFormatter::ToString(val, 2, wxNumberFormatter::Style_None));
	val = value(1);
    y_textctrl->GetValue().ToDouble(&y);
    if(fabs(y - val) > 0.0001)
	    y_textctrl->SetValue(val - int(val) == 0 ? wxString::Format(_T("%i"), int(val)) : wxNumberFormatter::ToString(val, 2, wxNumberFormatter::Style_None));

	m_disable_change_event = false;
}

void PointCtrl::set_value(const boost::any& value, bool change_event)
{
    if (const auto* offsets = boost::any_cast<std::vector<Vec2d>>(&value)) {
        wxString tip = _L("Changing X or Y applies that coordinate to all nozzles.");
        bool mixed = false;
        for (int axis : {0, 1}) {
            auto* input = axis == 0 ? x_textctrl : y_textctrl;
            const bool common = !offsets->empty() && std::all_of(offsets->begin(), offsets->end(),
                [&](const Vec2d& pt) { return pt[axis] == offsets->front()[axis]; });
            mixed |= !common;
            input->ChangeValue(common ? double_to_string(offsets->front()[axis]) : wxString());
            input->SetHint(common ? wxString() : _L("Multiple values"));
        }
        if (mixed) {
            for (size_t slot = 0; slot < offsets->size(); ++slot) {
                const auto& pt = (*offsets)[slot];
                tip += "\n" + wxString::Format(_L("Nozzle %d"), int(slot + 1)) +
                       "   X " + double_to_string(pt.x()) + "   Y " + double_to_string(pt.y()) + " mm";
            }
        }
        x_textctrl->SetToolTip(tip);
        y_textctrl->SetToolTip(tip);
        if (&value != &m_value)
            m_value = value;
        return;
    }
	Vec2d pt(Vec2d::Zero());
    const Vec2d* ptf = boost::any_cast<Vec2d>(&value);
    if (!ptf) {
        if (m_opt.type == coPoint) {
            ConfigOptionPoint* pts = boost::any_cast<ConfigOptionPoint*>(value);
            pt = pts->value;
        }
        else {
            ConfigOptionPoints* pts = boost::any_cast<ConfigOptionPoints*>(value);
            pt = pts->values.at(0);
        }
    }
    else
        pt = *ptf;
    if (m_value.type() == typeid(std::vector<Vec2d>)) {
        // A reused page has switched back to a single physical slot.
        m_value = pt;
        for (int axis : {0, 1}) {
            auto* input = axis == 0 ? x_textctrl : y_textctrl;
            input->SetHint(wxEmptyString);
            input->ChangeValue(double_to_string(pt[axis]));
            input->SetToolTip(get_tooltip_text(double_to_string(pt.x()) + ", " + double_to_string(pt.y())));
        }
        return;
    }
	set_value(pt, change_event);
}

boost::any& PointCtrl::get_value()
{
    if (m_value.type() == typeid(std::vector<Vec2d>))
        return m_value;
	double x, y;
	if (!x_textctrl->GetValue().ToDouble(&x) ||
		!y_textctrl->GetValue().ToDouble(&y))
	{
		set_value(m_value.empty() ? Vec2d(0.0, 0.0) : m_value, true);
        show_error(m_parent, _L("Invalid numeric."));
	}
	else
	if (m_opt.min > x || x > m_opt.max ||
		m_opt.min > y || y > m_opt.max)
	{
		if (m_opt.min > x) x = m_opt.min;
		if (x > m_opt.max) x = m_opt.max;
		if (m_opt.min > y) y = m_opt.min;
		if (y > m_opt.max) y = m_opt.max;
		set_value(Vec2d(x, y), true);

		show_error(m_parent, _L("Value is out of range."));
	}

	return m_value = Vec2d(x, y);
}

void StaticText::BUILD()
{
	auto size = wxSize(wxDefaultSize);
    if (m_opt.height >= 0) size.SetHeight(m_opt.height*m_em_unit);
    if (m_opt.width >= 0) size.SetWidth(m_opt.width*m_em_unit);

    const wxString legend = from_u8(m_opt.get_default_value<ConfigOptionString>()->value);
    auto temp = new wxStaticText(m_parent, wxID_ANY, legend, wxDefaultPosition, size, wxST_ELLIPSIZE_MIDDLE);
	temp->SetFont(Slic3r::GUI::wxGetApp().normal_font());
	temp->SetBackgroundStyle(wxBG_STYLE_PAINT);
    temp->SetFont(wxGetApp().bold_font());

	wxGetApp().UpdateDarkUI(temp);

	// 	// recast as a wxWindow to fit the calling convention
	window = dynamic_cast<wxWindow*>(temp);

	temp->SetToolTip(get_tooltip_text(legend));
}

void StaticText::msw_rescale()
{
    Field::msw_rescale();

    auto size = wxSize(wxDefaultSize);
    if (m_opt.height >= 0) size.SetHeight(m_opt.height*m_em_unit);
    if (m_opt.width >= 0) size.SetWidth(m_opt.width*m_em_unit);

    if (size != wxDefaultSize)
    {
        wxStaticText* field = dynamic_cast<wxStaticText*>(window);
        field->SetSize(size);
        field->SetMinSize(size);
    }
}

void SliderCtrl::BUILD()
{
	auto size = wxSize(wxDefaultSize);
	if (m_opt.height >= 0) size.SetHeight(m_opt.height);
	if (m_opt.width >= 0) size.SetWidth(m_opt.width);

	auto temp = new wxBoxSizer(wxHORIZONTAL);

	auto def_val = m_opt.get_default_value<ConfigOptionInt>()->value;
	auto min = m_opt.min == INT_MIN ? 0 : m_opt.min;
	auto max = m_opt.max == INT_MAX ? 100 : m_opt.max;

	m_slider = new wxSlider(m_parent, wxID_ANY, def_val * m_scale,
							min * m_scale, max * m_scale,
							wxDefaultPosition, size);
	m_slider->SetFont(Slic3r::GUI::wxGetApp().normal_font());
	m_slider->SetBackgroundStyle(wxBG_STYLE_PAINT);
 	wxSize field_size(40, -1);

	m_textctrl = new wxTextCtrl(m_parent, wxID_ANY, wxString::Format("%d", m_slider->GetValue()/m_scale),
								wxDefaultPosition, field_size);
	m_textctrl->SetFont(Slic3r::GUI::wxGetApp().normal_font());
	m_textctrl->SetBackgroundStyle(wxBG_STYLE_PAINT);

	temp->Add(m_slider, 1, wxEXPAND | wxALIGN_CENTER_VERTICAL, 0);
	temp->Add(m_textctrl, 0, wxALIGN_CENTER_VERTICAL, 0);

	m_slider->Bind(wxEVT_SLIDER, ([this](wxCommandEvent e) {
		if (!m_disable_change_event) {
			int val = boost::any_cast<int>(get_value());
			m_textctrl->SetLabel(wxString::Format("%d", val));
			on_change_field();
		}
	}), m_slider->GetId());

	m_textctrl->Bind(wxEVT_TEXT, ([this](wxCommandEvent e) {
		std::string value = e.GetString().utf8_str().data();
		if (is_matched(value, "^-?\\d+(\\.\\d*)?$")) {
			m_disable_change_event = true;
			m_slider->SetValue(stoi(value)*m_scale);
			m_disable_change_event = false;
			on_change_field();
		}
	}), m_textctrl->GetId());

	m_sizer = dynamic_cast<wxSizer*>(temp);
}

void SliderCtrl::set_value(const boost::any& value, bool change_event)
{
	m_disable_change_event = !change_event;

	m_slider->SetValue(boost::any_cast<int>(value)*m_scale);
	int val = boost::any_cast<int>(get_value());
	m_textctrl->SetLabel(wxString::Format("%d", val));

	m_disable_change_event = false;
}

boost::any& SliderCtrl::get_value()
{
// 	int ret_val;
// 	x_textctrl->GetValue().ToDouble(&val);
	return m_value = int(m_slider->GetValue()/m_scale);
}

t_field MultiVariantField::create_field(int opt_index, wxWindow* parent)
{
    ConfigOptionDef child_opt = m_opt;
    child_opt.gui_type = ConfigOptionDef::GUIType::undefined;
    if (child_opt.gui_flags == "filament_override")
        child_opt.gui_flags.clear();
    const std::string indexed_id = m_opt_id + "#" + std::to_string(opt_index);
    t_field field;
    switch (child_opt.type) {
    case coFloatOrPercent:
    case coFloatsOrPercents:
    case coFloat:
    case coFloats:
    case coPercent:
    case coPercents:
    case coString:
    case coStrings:
        field = TextCtrl::Create<TextCtrl>(parent, child_opt, indexed_id);
        break;
    case coBool:
    case coBools:
        field = CheckBox::Create<CheckBox>(parent, child_opt, indexed_id);
        break;
    case coInt:
    case coInts:
        field = SpinCtrl::Create<SpinCtrl>(parent, child_opt, indexed_id);
        break;
    case coEnum:
    case coEnums:
        field = Choice::Create<Choice>(parent, child_opt, indexed_id);
        break;
    default:
        throw Slic3r::LogicError("Unsupported nozzle-variant field type");
    }

    field->m_opt_idx = opt_index;
    field->m_on_change = [this, indexed_id, opt_index](const t_config_option_key&, const boost::any& value) {
        if (is_index_available(opt_index) && m_on_change && !m_disable_change_event)
            m_on_change(indexed_id, value);
    };
    field->m_on_kill_focus = [this, indexed_id, opt_index](const std::string&) {
        if (is_index_available(opt_index) && m_on_kill_focus && !m_disable_change_event)
            m_on_kill_focus(indexed_id);
    };
    field->m_back_to_initial_value = [this, indexed_id, opt_index](std::string) {
        ParameterSwitchTrace trace("PAReset.child_callback", this, trace_pa_reset(indexed_id) ? 4 : 6);
        const bool available = is_index_available(opt_index);
        trace.note("INITIAL_GATE", " key=", indexed_id, " index=", opt_index,
                   " available=", available, " callback=", bool(m_back_to_initial_value));
        if (available && m_back_to_initial_value)
            m_back_to_initial_value(indexed_id);
    };
    field->m_back_to_sys_value = [this, indexed_id, opt_index](std::string) {
        ParameterSwitchTrace trace("PAReset.child_callback", this, trace_pa_reset(indexed_id) ? 4 : 6);
        const bool available = is_index_available(opt_index);
        trace.note("SYSTEM_GATE", " key=", indexed_id, " index=", opt_index,
                   " available=", available, " callback=", bool(m_back_to_sys_value));
        if (available && m_back_to_sys_value)
            m_back_to_sys_value(indexed_id);
    };
    return field;
}

MultiVariantField::VariantControl MultiVariantField::create_control(int opt_index, const wxString& label_text)
{
    auto* row = new wxPanel(m_panel, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL | wxCLIP_CHILDREN);
    row->SetBackgroundColour(m_panel->GetBackgroundColour());
    auto* label = new wxStaticText(row, wxID_ANY, wxEmptyString);
    label->SetForegroundColour(StateColor::darkModeColorFor("#6B6B6B"));
    if (preset_parameter_surface(row)) {
        bind_settings_panel_background(*row);
        bind_settings_label_background(*label);
    }
    // Keep the label hoverable while the editor parent also locks overrides.
    // The child Field combines compatibility with its business enable state.
    auto* editor = new wxPanel(row, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL);
    editor->SetBackgroundColour(row->GetBackgroundColour());
    t_field field = create_field(opt_index, editor);

    // OG_CustomCtrl paints process captions to the left of the reset column.
    // Keep only the editor in the panel so it cannot cover the reset targets.
    auto* row_sizer = new wxBoxSizer(wxHORIZONTAL);
    if (in_process_parameter_list(row))
        label->Hide();
    else
        row_sizer->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, m_panel->FromDIP(4));
    auto* editor_sizer = new wxBoxSizer(wxHORIZONTAL);
    ::CheckBox* override_checkbox = nullptr;
    if (m_opt.gui_flags == "filament_override" && m_opt.nullable) {
        override_checkbox = new ::CheckBox(editor);
        override_checkbox->SetFont(wxGetApp().normal_font());
        override_checkbox->SetLabel(_(L("Override")));
        override_checkbox->SetParameterSwitch();
        if (!wxOSX)
            override_checkbox->SetBackgroundStyle(wxBG_STYLE_PAINT);
        editor_sizer->Add(override_checkbox, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, m_panel->FromDIP(8));
        override_checkbox->Bind(wxEVT_TOGGLEBUTTON, [this, opt_index](wxCommandEvent& event) {
            if (m_disable_change_event || !is_index_available(opt_index))
                return;
            if (Field* child = get_field(opt_index)) {
                child->toggle(event.IsChecked());
                child->update_na_value(_(L("N/A")));
                // The child emits key#source_index, including when clearing an override.
                if (event.IsChecked())
                    child->set_last_meaningful_value();
                else
                    child->set_na_value();
            }
        });
    }
    if (wxWindow* window = field->getWindow())
        editor_sizer->Add(window, 0, wxALIGN_CENTER_VERTICAL);
    editor->SetSizer(editor_sizer);
    row_sizer->Add(editor, 0, wxALIGN_CENTER_VERTICAL);
    row->SetSizer(row_sizer);
    VariantControl control(std::move(field), row, label, opt_index, label_text);
    control.editor = editor;
    control.override_checkbox = override_checkbox;
    return control;
}

void MultiVariantField::BUILD()
{
    m_panel = new wxPanel(m_parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL | wxCLIP_CHILDREN);
    m_panel->SetBackgroundColour(m_parent->GetBackgroundColour());
    if (preset_parameter_surface(m_panel))
        bind_settings_panel_background(*m_panel);
    m_variant_sizer = new wxBoxSizer(wxVERTICAL);
    m_panel->SetSizer(m_variant_sizer);
    refresh_layout();
}

void MultiVariantField::clear_controls()
{
    if (m_variant_sizer != nullptr)
        m_variant_sizer->Clear(false);

    for (VariantControl& control : m_controls) {
        if (control.field != nullptr) {
            if (wxWindow* window = control.field->getWindow();
                window != nullptr && !window->IsBeingDeleted())
                free_window(window);
            control.field.reset();
        }
        if (control.override_checkbox != nullptr)
            unbind_events(control.override_checkbox);
        if (control.row != nullptr && !control.row->IsBeingDeleted())
            control.row->Destroy();
        control.row = nullptr;
        control.editor = nullptr;
        control.label = nullptr;
    }
    m_controls.clear();
}

void MultiVariantField::release_windows()
{
    m_disable_change_event = true;
    clear_controls();

    if (m_panel != nullptr && !m_panel->IsBeingDeleted()) {
        unbind_events(m_panel);
        if (wxSizer* containing_sizer = m_panel->GetContainingSizer())
            containing_sizer->Detach(m_panel);
        m_panel->Destroy();
    }
    m_panel = nullptr;
    m_variant_sizer = nullptr;
}

void MultiVariantField::refresh_layout()
{
    std::vector<std::pair<int, wxString>> layout = get_multi_variant_input_layout(m_opt_id);
    if (layout.empty())
        layout.emplace_back(0, wxString());

    bool unchanged = layout.size() == m_controls.size();
    if (unchanged) {
        for (size_t index = 0; index < layout.size(); ++index) {
            if (layout[index].first != m_controls[index].opt_index ||
                layout[index].second != m_controls[index].label_text) {
                unchanged = false;
                break;
            }
        }
    }
    if (unchanged) {
        refresh_availability();
        return;
    }

    m_disable_change_event = true;
    m_panel->Freeze();
    clear_controls();

    const bool show_labels = show_variant_labels(layout.size());
    const int row_gap = m_panel->FromDIP(4);
    const bool is_override = m_opt.gui_flags == "filament_override";
    for (const auto& entry : layout) {
        VariantControl control = create_control(entry.first, entry.second);
        control.row->Show();
        control.row->Layout();
        control.row->SetMinSize(control.row->GetSizer()->CalcMin());
        if (is_override && !m_controls.empty())
            m_variant_sizer->AddSpacer(row_gap);
        m_variant_sizer->Add(control.row, 0, is_override ? wxEXPAND : wxEXPAND | wxBOTTOM, is_override ? 0 : row_gap);
        m_controls.emplace_back(std::move(control));
    }

    refresh_availability(true);
    m_panel->Thaw();
    m_disable_change_event = false;
}

void MultiVariantField::refresh_availability(bool force_layout)
{
    bool changed = force_layout;
    const bool process = in_process_parameter_list(m_panel);
    // Leave room for the parameter name even with long nozzle descriptions.
    const int caption_limit = m_panel->FromDIP(116);
    const bool show_labels = show_variant_labels(m_controls.size());
    for (VariantControl& control : m_controls) {
        // Measure and paint secondary captions with the same font after creation or rescaling.
        if (force_layout)
            control.label->SetFont(process ? Label::Body_13 : wxGetApp().normal_font());
        const wxString reason = get_multi_variant_input_unavailable_reason(m_opt_id, control.opt_index);
        const bool available = reason.empty();
        const bool show_label = (show_labels || !available) && !control.label_text.empty();
        wxString label;
        if (show_label) {
            label = available ? control.label_text : wxString::Format(_L("%s (Not supported)"), control.label_text);
            if (!process)
                label += ":";
        }
        if (process && show_label && control.label->GetTextExtent(label).x > caption_limit) {
            wxClientDC dc(control.label);
            dc.SetFont(control.label->GetFont());
            // Prefer whole drive, nozzle and availability descriptions on separate lines.
            wxString suffix;
            if (!available && label.StartsWith(control.label_text, &suffix))
                label = control.label_text + "\n" + suffix.Trim(false);
            if (dc.GetTextExtent(control.label_text).x > caption_limit)
                label.Replace(" / ", " /\n");
            wxString wrapped;
            Label::split_lines(dc, caption_limit, label, wrapped);
            label = wrapped;
        }
        if (!force_layout && control.unavailable_reason == reason &&
            control.label->GetLabel() == label && control.label->IsShown() == (!process && show_label))
            continue;

        changed = true;
        // Publish the lock before disabling the focused editor can emit events.
        control.unavailable_reason = reason;
        control.editor->Enable(available);
        // Use the widget Enable path so custom text/number controls repaint grey.
        control.field->set_ui_available(available);
        control.label->SetLabel(label);
        control.label->Show(!process && show_label);
        control.label->SetToolTip(reason);
        control.row->SetToolTip(reason);
    }
    if (!changed)
        return;

    int label_width = 8 * m_em_unit;
    if (!process) {
        for (const VariantControl& control : m_controls)
            if (control.label->IsShown())
                label_width = std::max(label_width, control.label->GetTextExtent(control.label->GetLabel()).x);
    }
    for (VariantControl& control : m_controls) {
        if (!process)
            control.label->SetMinSize(control.label->IsShown() ? wxSize(label_width, -1) : wxDefaultSize);
        else if (m_opt.gui_flags != "filament_override") {
            // The enclosing parameter row supplies the gap after the final variant.
            const int gap = &control == &m_controls.back() ? 0 : m_panel->FromDIP(settings_process_row_gap_dip);
            m_variant_sizer->GetItem(control.row)->SetBorder(gap);
        }
        control.row->SetMinSize(wxDefaultSize);
        wxSize row_size = control.row->GetSizer()->CalcMin();
        if (process && !control.label->GetLabel().empty())
            row_size.y = std::max(row_size.y, control.label->GetBestSize().y);
        control.row->SetMinSize(row_size);
        control.row->Layout();
    }
    update_panel_size();
}

void MultiVariantField::update_panel_size()
{
    if (m_panel == nullptr || m_variant_sizer == nullptr)
        return;
    const wxSize best_size = m_variant_sizer->CalcMin();
    m_panel->SetMinSize(best_size);
    m_panel->SetSize(best_size);
    m_panel->Layout();
    if (m_parent != nullptr)
        m_parent->Layout();
}

Field* MultiVariantField::get_field(int opt_index) const
{
    const auto iter = std::find_if(m_controls.begin(), m_controls.end(), [opt_index](const VariantControl& control) {
        return control.opt_index == opt_index;
    });
    return iter == m_controls.end() ? nullptr : iter->field.get();
}

bool MultiVariantField::is_index_available(int opt_index) const
{
    const auto iter = std::find_if(m_controls.begin(), m_controls.end(), [opt_index](const VariantControl& control) {
        return control.opt_index == opt_index;
    });
    return iter != m_controls.end() && iter->field != nullptr && iter->unavailable_reason.empty();
}

void MultiVariantField::set_index_value(int opt_index, const boost::any& value)
{
    if (Field* field = get_field(opt_index))
        field->set_value(value, false);
}

void MultiVariantField::set_override_state(int opt_index, bool overridden, bool allowed)
{
    for (VariantControl& control : m_controls) {
        if (control.opt_index != opt_index || control.override_checkbox == nullptr)
            continue;
        control.override_allowed = allowed;
        control.override_checkbox->SetValue(overridden);
        control.override_checkbox->Enable(allowed);
        const wxString inheritance_tooltip = _(L("Not overridden (inherits nozzle settings after grouping)"));
        control.override_checkbox->SetToolTip(overridden ? wxString() : inheritance_tooltip);
        control.field->update_na_value(_(L("N/A")));
        if (!overridden)
            control.field->set_na_value(false);
        control.field->toggle(allowed && overridden);
        if (wxWindow* window = control.field->getWindow())
            window->SetToolTip(overridden ? control.field->get_tooltip_text(wxEmptyString) : inheritance_tooltip);
        break;
    }
}

void MultiVariantField::set_value(const boost::any& value, bool change_event)
{
    m_disable_change_event = !change_event;
    m_value = value;
    m_disable_change_event = false;
}

void MultiVariantField::set_na_value(bool change_event)
{
    for (VariantControl& control : m_controls)
        if (!change_event || is_index_available(control.opt_index))
            control.field->set_na_value(change_event);
}

void MultiVariantField::enable()
{
    for (VariantControl& control : m_controls) {
        if (control.override_checkbox != nullptr) {
            control.override_checkbox->Enable(control.override_allowed);
            control.field->toggle(control.override_allowed && control.override_checkbox->GetValue());
        } else
            control.field->toggle(true);
    }
}

void MultiVariantField::disable()
{
    for (VariantControl& control : m_controls) {
        if (control.override_checkbox != nullptr)
            control.override_checkbox->Disable();
        control.field->toggle(false);
    }
}

void MultiVariantField::msw_rescale()
{
    Field::msw_rescale();
    for (VariantControl& control : m_controls) {
        control.field->msw_rescale();
        if (control.label->IsShown())
            control.label->SetMinSize(wxSize(8 * m_em_unit, -1));
        if (control.override_checkbox != nullptr) {
            control.override_checkbox->SetFont(wxGetApp().normal_font());
            control.override_checkbox->Rescale();
        }
        control.row->SetMinSize(control.row->GetSizer()->CalcMin());
        control.row->Layout();
    }
    refresh_availability(true);
}

void MultiVariantField::sys_color_changed()
{
    Field::sys_color_changed();
    if (m_panel != nullptr)
        m_panel->SetBackgroundColour(m_parent->GetBackgroundColour());
    for (VariantControl& control : m_controls) {
        control.row->SetBackgroundColour(m_panel->GetBackgroundColour());
        control.editor->SetBackgroundColour(m_panel->GetBackgroundColour());
        control.label->SetForegroundColour(StateColor::darkModeColorFor("#6B6B6B"));
        control.label->Refresh();
        control.field->sys_color_changed();
        if (control.override_checkbox != nullptr)
            control.override_checkbox->Refresh(false);
    }
}


}} // Slic3r
