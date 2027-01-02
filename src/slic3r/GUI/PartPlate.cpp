#include <cstddef>
#include <algorithm>
#include <numeric>
#include <vector>
#include <string>
#include <regex>
#include <future>
#include <filesystem>
#include <glad/gl.h>
#include <boost/algorithm/string.hpp>
#include <boost/optional.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/cstdio.hpp>
#include <boost/algorithm/string/predicate.hpp>

#include "libslic3r/libslic3r.h"
#include "libslic3r/Polygon.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/Tesselate.hpp"
#include "libslic3r/GCode/ThumbnailData.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Slicing.hpp"
#include "../Config/DispConfig.h"
#include "I18N.hpp"
#include "GUI_App.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/VirtualFilamentResolver.hpp"
#include "libslic3r/Geometry/ConvexHull.hpp"
#include "BackgroundSlicingProcess.hpp"
#include "Widgets/Label.hpp"
#include "3DBed.hpp"
#include "Plater.hpp"
#include "PartPlate.hpp"
#include "ConfigManipulation.hpp"
#include "Camera.hpp"
#include "GUI_Colors.hpp"
#include "GUI_ObjectList.hpp"
#include "MsgDialog.hpp"
#include "Tab.hpp"
#include "format.hpp"
#include "slic3r/GUI/GUI.hpp"
#include <imgui/imgui_internal.h>
#include <wx/dcgraph.h>
using boost::optional;
namespace fs = boost::filesystem;

static const float GROUND_Z = -0.03f;
static const float GROUND_Z_GRIDLINE = -0.26f;
static const float GRABBER_X_FACTOR = 0.20f;
static const float GRABBER_Y_FACTOR = 0.03f;
static const float GRABBER_Z_VALUE = 0.5f;
static unsigned int GLOBAL_PLATE_INDEX = 0;

static const double LOGICAL_PART_PLATE_GAP = 1. / 5.;
static const int PARTPLATE_ICON_SIZE = 16;
static constexpr int PARTPLATE_BELT_EDIT_ICON_SIZE = 12;

// The plate uses half a geometry unit per design pixel.
static constexpr double PARTPLATE_EDIT_ICON_GAP_TOP = 10.0 / 2.0;
static const int PARTPLATE_ICON_GAP_LEFT = 8;
static const int PARTPLATE_ICON_GAP_Y = 5;
// The 32 px design button maps to 16 units in the plate geometry.
static constexpr int PARTPLATE_ACTION_GAP_LEFT = 6;
static constexpr int PARTPLATE_ACTION_INSET_TOP = 4;
static constexpr int PARTPLATE_ACTION_PITCH = 24;
// The visible panel overlaps the plate by 16 design pixels at the rounded corner.
static constexpr int PARTPLATE_ACTION_PANEL_OVERLAP = 8;
static constexpr int PARTPLATE_ACTION_PANEL_RIGHT_EXTENT = 28;
static constexpr int PARTPLATE_ACTION_PANEL_HEIGHT = 240 / 2;
static constexpr double PARTPLATE_ACTION_PANEL_SHADOW_PADDING = 3.0 / 2.0;

static const int PARTPLATE_TEXT_OFFSET_X1 = 3;
static const int PARTPLATE_TEXT_OFFSET_X2 = 1;
static const int PARTPLATE_TEXT_OFFSET_Y = 8;
static const int PARTPLATE_PLATENAME_OFFSET_Y  = 10;

const float WIPE_TOWER_DEFAULT_X_POS = 165.;
const float WIPE_TOWER_DEFAULT_Y_POS = 250.;  // Max y

const float I3_WIPE_TOWER_DEFAULT_X_POS = 0.;
const float I3_WIPE_TOWER_DEFAULT_Y_POS = 250.; // Max y

std::array<unsigned char, 4>  PlateTextureForeground = {0x0, 0xae, 0x42, 0xff};

namespace Slic3r {
namespace GUI { void NotifyAIChatSceneChanged(); }
namespace GUI {

class Bed3D;

// Body tool ownership is shared with PrintApply. Plate membership, support
// and structured/custom tool changes remain the caller's responsibility.
static void append_object_body_extruders(
    std::vector<int> &extruders, const ModelObject &object,
    const DynamicPrintConfig &global_config, const TextureMappingManager &texture_mapping)
{
    const std::vector<unsigned int> body_extruders =
        collect_object_body_runtime_filaments(object, global_config, texture_mapping);
    extruders.insert(extruders.end(), body_extruders.begin(), body_extruders.end());
}

static TextureMappingManager texture_mapping_snapshot_from_config(const DynamicPrintConfig &config)
{
    std::vector<std::string> colors;
    if (const ConfigOptionStrings *option = config.option<ConfigOptionStrings>("filament_colour"))
        colors = option->values;
    const ConfigOptionFloats *diameters = config.option<ConfigOptionFloats>("filament_diameter");
    const size_t num_physical = diameters != nullptr ? diameters->values.size() : colors.size();
    colors.resize(num_physical, "#26A69A");
    MixedFilamentManager mixed_snapshot;
    mixed_snapshot.load_custom_entries(config.has("mixed_filament_definitions") ?
        config.opt_string("mixed_filament_definitions") : std::string(), colors);
    TextureMappingManager texture_snapshot;
    texture_snapshot.load_definitions(config.has("texture_mapping_definitions") ?
        config.opt_string("texture_mapping_definitions") : std::string(),
        texture_mapping_id_context(num_physical, mixed_snapshot));
    return texture_snapshot;
}

// Structured/custom tool-change UI remains a physical-or-FullSpectrum path.
// TextureMapping runtime IDs are spatial assignments and must never be exposed
// here as direct machine tools.
static size_t structured_tool_filaments_count(const PresetBundle *bundle,
                                              size_t fallback_num_physical)
{
    if (bundle == nullptr)
        return fallback_num_physical;
    return bundle->mixed_filaments.total_filaments(
        bundle->filament_presets.size());
}

static size_t structured_tool_filaments_count(
    const DynamicPrintConfig &config)
{
    size_t num_physical = 0;
    if (const ConfigOptionFloats *diameters =
            config.option<ConfigOptionFloats>("filament_diameter");
        diameters != nullptr && !diameters->values.empty())
        num_physical = diameters->values.size();

    std::vector<std::string> colors;
    if (const ConfigOptionStrings *color_option =
            config.option<ConfigOptionStrings>("filament_colour"))
        colors = color_option->values;
    if (num_physical == 0)
        num_physical = colors.size();
    colors.resize(num_physical, "#26A69A");

    MixedFilamentManager mixed_filaments;
    if (const ConfigOptionString *definitions =
            config.option<ConfigOptionString>("mixed_filament_definitions");
        definitions != nullptr && !definitions->value.empty())
        mixed_filaments.load_custom_entries(definitions->value, colors);
    return mixed_filaments.total_filaments(num_physical);
}

static std::vector<int> potential_physical_extruders_from_runtime_ids(
    const std::vector<int> &runtime_ids_1based,
    bool                    already_physical)
{
    if (already_physical)
        return runtime_ids_1based;

    const PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return {};

    std::vector<unsigned int> runtime_ids;
    runtime_ids.reserve(runtime_ids_1based.size());
    for (const int runtime_id_1based : runtime_ids_1based)
        if (runtime_id_1based > 0)
            runtime_ids.emplace_back(static_cast<unsigned int>(runtime_id_1based));

    const PhysicalFilamentCandidateResolution resolved =
        resolve_runtime_filament_candidates(runtime_ids,
                                             bundle->filament_presets.size(),
                                             bundle->mixed_filaments,
                                             bundle->texture_mapping);
    std::vector<int> physical_ids;
    physical_ids.reserve(resolved.physical_ids_1based.size());
    for (const unsigned int physical_id_1based : resolved.physical_ids_1based)
        physical_ids.emplace_back(static_cast<int>(physical_id_1based));
    std::sort(physical_ids.begin(), physical_ids.end());
    return physical_ids;
}

static const ConfigOption* find_config_option(std::initializer_list<const ConfigBase*> configs, const char* key)
{
    for (auto it = configs.end(); it != configs.begin();) {
        --it;
        if (*it == nullptr)
            continue;
        if (const ConfigOption* opt = (*it)->option(key))
            return opt;
    }
    return nullptr;
}

static int config_int(std::initializer_list<const ConfigBase*> configs, const char* key, int default_value = 0)
{
    if (const ConfigOption* opt = find_config_option(configs, key))
        return opt->getInt();
    return default_value;
}

static double config_float(std::initializer_list<const ConfigBase*> configs, const char* key, double default_value = 0.0)
{
    if (const ConfigOption* opt = find_config_option(configs, key))
        return opt->getFloat();
    return default_value;
}

static bool is_explicit_role_filament(int extruder)
{
    return extruder > 0;
}

static void append_role_extruders(std::vector<int>& extruders, std::initializer_list<const ConfigBase*> configs)
{
    const bool has_brim = config_int(configs, "brim_type", int(btNoBrim)) != int(btNoBrim);
    if (config_int(configs, "wall_loops") > 0 || has_brim) {
        const int extruder = config_int(configs, "wall_filament");
        if (is_explicit_role_filament(extruder))
            extruders.push_back(extruder);
    }
    if (config_float(configs, "sparse_infill_density") > 0.0) {
        const int extruder = config_int(configs, "sparse_infill_filament");
        if (is_explicit_role_filament(extruder))
            extruders.push_back(extruder);
    }
    if (config_int(configs, "top_shell_layers") > 0 || config_int(configs, "bottom_shell_layers") > 0) {
        const int extruder = config_int(configs, "solid_infill_filament");
        if (is_explicit_role_filament(extruder))
            extruders.push_back(extruder);
    }
}

static void append_support_extruders(std::vector<int>& extruders, std::initializer_list<const ConfigBase*> configs)
{
    const auto* support = find_config_option(configs, "enable_support");
    if ((support && support->getBool()) || config_int(configs, "raft_layers") > 0) {
        for (const char* key : {"support_filament", "support_interface_filament"})
            if (const int id = config_int(configs, key); id > 0)
                extruders.push_back(id);
    }
}

ColorRGBA PartPlate::SELECT_COLOR        = {0.2666f, 0.2784f, 0.2784f, 1.0f}; //{ 0.4196f, 0.4235f, 0.4235f, 1.0f };
ColorRGBA PartPlate::UNSELECT_COLOR      = {0.82f, 0.82f, 0.82f, 1.0f};
ColorRGBA PartPlate::UNSELECT_DARK_COLOR = {0.384f, 0.384f, 0.412f, 1.0f};
ColorRGBA PartPlate::DEFAULT_COLOR		= { 0.5f, 0.5f, 0.5f, 1.0f };

static ColorRGBA MODEL_SELECT_COLOR            = {0.607f, 0.607f, 0.6313f, 1.0f};
static ColorRGBA MODEL_UNSELECT_COLOR          = {0.8823f, 0.8823f, 0.9019f, 1.0f};
static ColorRGBA MODEL_SELECT_DARK_COLOR       = {0.2901f, 0.2901f, 0.3098, 1.0f};
static ColorRGBA MODEL_UNSELECT_DARK_COLOR     = {0.2235f, 0.2235f, 0.2314f, 1.0f};

ColorRGBA PartPlate::LINE_BOTTOM_COLOR	= { 0.8f, 0.8f, 0.8f, 0.4f };
ColorRGBA PartPlate::HEIGHT_LIMIT_TOP_COLOR		= { 0.6f, 0.6f, 1.0f, 1.0f };
ColorRGBA PartPlate::HEIGHT_LIMIT_BOTTOM_COLOR	= { 0.4f, 0.4f, 1.0f, 1.0f };

// get text extent with wxMemoryDC
void get_text_extent(const wxString &msg, wxCoord &w, wxCoord &h, wxFont *font)
{
  wxMemoryDC memDC;
  if (font)
    memDC.SetFont(*font);
  memDC.GetTextExtent(msg, &w, &h);
}


wxFont* find_font(const std::string& text_str, int max_size = 32)
{
  auto is_font_suitable = [](std::string str, wxFont &font, int max_size) {
    wxString msg(str);
	wxCoord w, h;
	get_text_extent(msg, w, h, &font);

    if (w <= max_size)
      return true;
    else
      return false;
  };
  wxFont *font = nullptr;
  if (is_font_suitable(text_str, Label::Head_24, max_size))
    font = &Label::Head_24;
  else if (is_font_suitable(text_str, Label::Head_20, max_size))
    font = &Label::Head_20;
  else if (is_font_suitable(text_str, Label::Head_18, max_size))
    font = &Label::Head_18;
  else if (is_font_suitable(text_str, Label::Head_16, max_size))
    font = &Label::Head_16;
  else if (is_font_suitable(text_str, Label::Head_14, max_size))
    font = &Label::Head_14;
  else
    font = &Label::Head_12;

  return font;
}
void PartPlate::update_render_colors()
{
	PartPlate::SELECT_COLOR			= ImGuiWrapper::from_ImVec4(RenderColor::colors[RenderCol_Plate_Selected]);
    PartPlate::UNSELECT_COLOR		= ImGuiWrapper::from_ImVec4(RenderColor::colors[RenderCol_Plate_Unselected]);
    PartPlate::DEFAULT_COLOR        = ImGuiWrapper::from_ImVec4(RenderColor::colors[RenderCol_Plate_Default]);
    PartPlate::LINE_BOTTOM_COLOR    = ImGuiWrapper::from_ImVec4(RenderColor::colors[RenderCol_Plate_Line_Bottom]);
}

void PartPlate::load_render_colors()
{
    RenderColor::colors[RenderCol_Plate_Selected]    = ImGuiWrapper::to_ImVec4(SELECT_COLOR);
    RenderColor::colors[RenderCol_Plate_Unselected]  = ImGuiWrapper::to_ImVec4(UNSELECT_COLOR);
    RenderColor::colors[RenderCol_Plate_Default]     = ImGuiWrapper::to_ImVec4(DEFAULT_COLOR);
    RenderColor::colors[RenderCol_Plate_Line_Bottom] = ImGuiWrapper::to_ImVec4(LINE_BOTTOM_COLOR);
}


PartPlate::PartPlate()
	: ObjectBase(-1), m_plater(nullptr), m_model(nullptr), m_quadric(nullptr)
{
	assert(this->id().invalid());
	init();
}

PartPlate::PartPlate(PartPlateList *partplate_list, Vec3d origin, int width, int depth, int height, Plater* platerObj, Model* modelObj, bool printable, PrinterTechnology tech)
	:m_partplate_list(partplate_list), m_plater(platerObj), m_model(modelObj), printer_technology(tech), m_origin(origin), m_width(width), m_depth(depth), m_height(height),  m_printable(printable)
{
	init();
}

PartPlate::~PartPlate()
{
	clear();
	//if (m_quadric != nullptr)
	//	::gluDeleteQuadric(m_quadric);

	//boost::nowide::remove(m_tmp_gcode_path.c_str());
}

void PartPlate::init()
{
	m_plate_index = -1;
	m_locked = false;
	m_ready_for_slice = true;
	m_slice_result_valid = false;
	m_slice_percent = 0.0f;
	m_hover_id = -1;
	m_selected = false;
	//m_quadric = ::gluNewQuadric();
	//if (m_quadric != nullptr)
	//	::gluQuadricDrawStyle(m_quadric, GLU_FILL);

	m_print_index = -1;
	m_print = nullptr;
	m_gcode_result = nullptr;
}

BedType PartPlate::get_bed_type(bool load_from_project) const
{
	std::string bed_type_key = "curr_bed_type";

	if (m_config.has(bed_type_key)) {
		BedType bed_type = m_config.opt_enum<BedType>(bed_type_key);
		return bed_type;
	}

	if (!load_from_project || !m_plater || !wxGetApp().preset_bundle)
		return btDefault;

	DynamicConfig& proj_cfg = wxGetApp().preset_bundle->project_config;
	if (proj_cfg.has(bed_type_key))
		return proj_cfg.opt_enum<BedType>(bed_type_key);
	return btDefault;
}

void PartPlate::set_bed_type(BedType bed_type)
{
    std::string bed_type_key = "curr_bed_type";

    // should be called in GUI context
    assert(m_plater != nullptr);

    // update slice state
    BedType old_real_bed_type = get_bed_type();
    if (old_real_bed_type == btDefault) {
        DynamicConfig& proj_cfg = wxGetApp().preset_bundle->project_config;
        if (proj_cfg.has(bed_type_key))
            old_real_bed_type = proj_cfg.opt_enum<BedType>(bed_type_key);
    }
    BedType new_real_bed_type = bed_type;
    if (bed_type == BedType::btDefault) {
        DynamicConfig& proj_cfg = wxGetApp().preset_bundle->project_config;
        if (proj_cfg.has(bed_type_key))
            new_real_bed_type = proj_cfg.opt_enum<BedType>(bed_type_key);
    }
    if (old_real_bed_type != new_real_bed_type) {
        update_slice_result_valid_state(false);
    }

    if (bed_type == BedType::btDefault)
        m_config.erase(bed_type_key);
    else
        m_config.set_key_value("curr_bed_type", new ConfigOptionEnum<BedType>(bed_type));
}

void PartPlate::reset_bed_type()
{
    m_config.erase("curr_bed_type");
}

void PartPlate::set_print_seq(PrintSequence print_seq)
{
    std::string print_seq_key = "print_sequence";

    // should be called in GUI context
    assert(m_plater != nullptr);

    // update slice state
    PrintSequence old_real_print_seq = get_print_seq();
    if (old_real_print_seq == PrintSequence::ByDefault) {
        auto curr_preset_config = wxGetApp().preset_bundle->prints.get_edited_preset().config;
        if (curr_preset_config.has(print_seq_key))
            old_real_print_seq = curr_preset_config.option<ConfigOptionEnum<PrintSequence>>(print_seq_key)->value;
    }

    PrintSequence new_real_print_seq = print_seq;

    if (print_seq == PrintSequence::ByDefault) {
        auto curr_preset_config = wxGetApp().preset_bundle->prints.get_edited_preset().config;
        if (curr_preset_config.has(print_seq_key))
            new_real_print_seq = curr_preset_config.option<ConfigOptionEnum<PrintSequence>>(print_seq_key)->value;
    }

    if (old_real_print_seq != new_real_print_seq) {
        update_slice_result_valid_state(false);
    }

    //print_seq_same_global = same_global;
    if (print_seq == PrintSequence::ByDefault)
        m_config.erase(print_seq_key);
    else
        m_config.set_key_value(print_seq_key, new ConfigOptionEnum<PrintSequence>(print_seq));
}

PrintSequence PartPlate::get_print_seq() const
{
    std::string print_seq_key = "print_sequence";

    if (m_config.has(print_seq_key)) {
        PrintSequence print_seq = m_config.opt_enum<PrintSequence>(print_seq_key);
        return print_seq;
    }

    return PrintSequence::ByDefault;
}

PrintSequence PartPlate::get_real_print_seq(bool* plate_same_as_global) const
{
	PrintSequence global_print_seq = wxGetApp().global_print_sequence();
    PrintSequence curr_plate_seq = get_print_seq();
    if (curr_plate_seq == PrintSequence::ByDefault) {
		curr_plate_seq = global_print_seq;
    }

	if(plate_same_as_global)
		*plate_same_as_global = (curr_plate_seq == global_print_seq);

    return curr_plate_seq;
}

bool PartPlate::has_spiral_mode_config() const
{
	std::string key = "spiral_mode";
	return m_config.has(key);
}

bool PartPlate::get_spiral_vase_mode() const
{
	std::string key = "spiral_mode";
	if (m_config.has(key)) {
		return m_config.opt_bool(key);
	}
	else {
		DynamicPrintConfig* global_config = &wxGetApp().preset_bundle->prints.get_edited_preset().config;
		if (global_config->has(key))
			return global_config->opt_bool(key);
	}
	return false;
}

bool PartPlate::set_spiral_vase_mode(bool spiral_mode, bool as_global, bool conflict_already_handled)
{
	const std::string key = "spiral_mode";
	DynamicPrintConfig* global_config = &wxGetApp().preset_bundle->prints.get_edited_preset().config;
	const bool has_before_override = m_config.has(key);
	const bool before_override = has_before_override && m_config.opt_bool(key);
	const bool global_value = global_config->has(key) && global_config->opt_bool(key);
	const PlateSpiralModeTransition transition = plan_plate_spiral_mode_transition(
		has_before_override, before_override, !as_global, spiral_mode, global_value);

	if (transition.enables_spiral() && !conflict_already_handled) {
		Plater* plater = wxGetApp().plater();
		auto* plate_tab = dynamic_cast<TabPrintPlate*>(wxGetApp().plate_tab);
		if (plater == nullptr || plate_tab == nullptr)
			return false;

		const ModelObjectPtrs scoped_objects = get_objects_on_this_plate();
		const ZaaUiNormalizationRequest request {key, ZaaUiChangeScope::Plate, true};
		DynamicPrintConfig requested_config = m_config;
		if (as_global)
			requested_config.erase(key);
		else
			requested_config.set_key_value(key, new ConfigOptionBool(spiral_mode));

		bool conflict_unresolvable = false;
		const wxString conflict_message = plater->get_zaa_ui_conflict_message(
			request, scoped_objects, &requested_config, &conflict_unresolvable);
		if (conflict_unresolvable) {
			bool rejected = false;
			plater->apply_zaa_ui_normalization(
				request, scoped_objects, &requested_config, false, &rejected, true);
			return false;
		}

		// Keep the existing Spiral vase recommendation dialog as the only
		// confirmation path, with the mutual-exclusion changes appended.
		if (plate_tab->show_spiral_mode_settings_dialog(false, conflict_message) != wxID_YES)
			return false;

		// The Plate settings dialog does not provide its own snapshot. Take it
		// only after confirmation so cancelling the nested dialog is a no-op.
		plater->take_snapshot("Change Option spiral_mode");
		bool rejected = false;
		plater->apply_zaa_ui_normalization(
			request, scoped_objects, &requested_config, true, &rejected, true);
		if (rejected)
			return false;
	}

	if (as_global)
		m_config.erase(key);
	else
		m_config.set_key_value(key, new ConfigOptionBool(spiral_mode));

	if (transition.enables_spiral())
		set_vase_mode_related_object_config();
	return true;
}

bool PartPlate::valid_instance(int obj_id, int instance_id)
{
	if ((obj_id >= 0) && (obj_id < m_model->objects.size()))
	{
		ModelObject* object = m_model->objects[obj_id];
		if ((instance_id >= 0) && (instance_id < object->instances.size()))
			return true;
	}

	return false;
}

void PartPlate::calc_bounding_boxes() const {
	BoundingBoxf3* bounding_box = const_cast<BoundingBoxf3*>(&m_bounding_box);
	*bounding_box = BoundingBoxf3();
	for (const Vec2d& p : m_shape) {
		bounding_box->merge({ p(0), p(1), 0.0 });
	}

	BoundingBoxf3* extended_bounding_box = const_cast<BoundingBoxf3*>(&m_extended_bounding_box);
	*extended_bounding_box = m_bounding_box;

	double half_x = bounding_box->size().x() * GRABBER_X_FACTOR;
	double half_y = bounding_box->size().y() * 1.0f * GRABBER_Y_FACTOR;
	double half_z = GRABBER_Z_VALUE;
	Vec3d center(bounding_box->center().x(), bounding_box->min(1) -half_y, GROUND_Z);
	m_grabber_box.min = Vec3d(center.x() - half_x, center.y() - half_y, center.z() - half_z);
	m_grabber_box.max = Vec3d(center.x() + half_x, center.y() + half_y, center.z() + half_z);
	m_grabber_box.defined = true;
	extended_bounding_box->merge(m_grabber_box);

    //calc exclude area bounding box
    m_exclude_bounding_box.clear();
    BoundingBoxf3 exclude_bb;
    for (int index = 0; index < m_exclude_area.size(); index ++) {
		const Vec2d& p = m_exclude_area[index];

		if (index % 4 == 0)
			exclude_bb = BoundingBoxf3();

		exclude_bb.merge({ p(0), p(1), 0.0 });

		if (index % 4 == 3)
		{
			exclude_bb.max(2) = m_depth;
			exclude_bb.min(2) = GROUND_Z;
			m_exclude_bounding_box.emplace_back(exclude_bb);
		}
	}
}

void PartPlate::calc_triangles(const ExPolygon &poly)
{
    m_action_icon[e_at_unlock_triangle].reset();
    if (!init_model_from_poly(m_action_icon[e_at_unlock_triangle].model, poly, GROUND_Z))
		BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":Unable to create plate triangles\n";
}

void PartPlate::calc_exclude_triangles(const ExPolygon &poly)
{
    m_exclude_triangles.reset();

    if (!init_model_from_poly(m_exclude_triangles, poly, GROUND_Z))
		BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":Unable to create exclude triangles\n";
}

static bool init_model_from_lines(GLModel &model, const Lines &lines, float z)
{

    GLModel::Geometry init_data;
    init_data.format = { GLModel::Geometry::EPrimitiveType::Lines, GLModel::Geometry::EVertexLayout::P3 };
    init_data.reserve_vertices(2 * lines.size());
    init_data.reserve_indices(2 * lines.size());

    for (const auto &l : lines) {
        init_data.add_vertex(Vec3f(unscale<float>(l.a.x()), unscale<float>(l.a.y()), z));
        init_data.add_vertex(Vec3f(unscale<float>(l.b.x()), unscale<float>(l.b.y()), z));
        const unsigned int vertices_counter = (unsigned int)init_data.vertices_count();
        init_data.add_line(vertices_counter - 2, vertices_counter - 1);
    }

    model.init_from(std::move(init_data));

    return true;
}

static bool init_model_from_lines(GLModel &model, const Lines3 &lines)
{

    GLModel::Geometry init_data;
    init_data.format = { GLModel::Geometry::EPrimitiveType::Lines, GLModel::Geometry::EVertexLayout::P3 };
    init_data.reserve_vertices(2 * lines.size());
    init_data.reserve_indices(2 * lines.size());

    for (const auto &l : lines) {
        init_data.add_vertex(Vec3f(unscale<float>(l.a.x()), unscale<float>(l.a.y()), unscale<float>(l.a.z())));
        init_data.add_vertex(Vec3f(unscale<float>(l.b.x()), unscale<float>(l.b.y()), unscale<float>(l.b.z())));
        const unsigned int vertices_counter = (unsigned int) init_data.vertices_count();
        init_data.add_line(vertices_counter - 2, vertices_counter - 1);
    }

    model.init_from(std::move(init_data));

    return true;
}

static void init_raycaster_from_model(PickingModel& model)
{
    assert(model.mesh_raycaster == nullptr);

	const GLModel::Geometry &geometry = model.model.get_geometry();

    indexed_triangle_set its;
    its.vertices.reserve(geometry.vertices_count());
    for (size_t i = 0; i < geometry.vertices_count(); ++i) {
        its.vertices.emplace_back(geometry.extract_position_3(i));
    }
    its.indices.reserve(geometry.indices_count() / 3);
    for (size_t i = 0; i < geometry.indices_count() / 3; ++i) {
        const size_t tri_id = i * 3;
        its.indices.emplace_back(geometry.extract_index(tri_id), geometry.extract_index(tri_id + 1), geometry.extract_index(tri_id + 2));
    }

    model.mesh_raycaster = std::make_unique<MeshRaycaster>(std::make_shared<const TriangleMesh>(std::move(its)));
}

static int plate_grid_step(double shorter_side_mm)
{
    const int units = static_cast<int>(shorter_side_mm / 500.0);
    return units > 1 ? (units + 1) * 10 : 10;
}

// Keep the original plate artwork: the front right corner is square.
// Use local coordinates for the radii so all copies of a plate look alike.
static bool round_plate_grid(const Pointfs& shape, const Vec2d& position, ExPolygon& grid)
{
    if (shape.size() != 4)
        return false;
    const Vec2d& bl = shape[0];
    const Vec2d& br = shape[1];
    const Vec2d& tr = shape[2];
    const Vec2d& tl = shape[3];
    if (bl.x() != tl.x() || br.x() != tr.x() || bl.y() != br.y() || tl.y() != tr.y())
        return false;

    const auto rear_radius = [](const Vec2d& p) {
        return double(std::max(5, std::min(int(p.x()) % 10, int(p.y()) % 10)));
    };
    const double left = rear_radius(tl);
    const double right = rear_radius(tr);
    if (tr.x() - bl.x() <= left + right || tr.y() - bl.y() <= std::max(left + 5.0, right))
        return false;

    grid.contour.points.clear();
    const auto arc = [&](const Vec2d& center, double radius, double start) {
        constexpr int segments = 7;
        for (int i = 0; i <= segments; ++i) {
            const double angle = start + i * (0.5 * PI / segments);
            const Vec2d point = position + center + radius * Vec2d(std::cos(angle), std::sin(angle));
            grid.contour.append({scale_(point.x()), scale_(point.y())});
        }
    };
    arc(bl + Vec2d(5.0, 5.0), 5.0, PI);
    grid.contour.append({scale_(br.x() + position.x()), scale_(br.y() + position.y())});
    arc(tr - Vec2d(right, right), right, 0.0);
    arc(tl + Vec2d(left, -left), left, 0.5 * PI);
    return true;
}

void PartPlate::calc_gridlines(const ExPolygon& poly, const BoundingBox& pp_bbox) {
    m_gridlines.reset();
    m_gridlines_bolder.reset();

	Polylines axes_lines, axes_lines_bolder;
	int count = 0;
    const int step = plate_grid_step(unscale<double>(pp_bbox.size().minCoeff()));
    for (coord_t x = pp_bbox.min(0); x <= pp_bbox.max(0); x += scale_(step)) {
		Polyline line;
		line.append(Point(x, pp_bbox.min(1)));
		line.append(Point(x, pp_bbox.max(1)));

		if ( (count % 5) == 0 )
			axes_lines_bolder.push_back(line);
		else
			axes_lines.push_back(line);
		count ++;
	}
	count = 0;
	for (coord_t y = pp_bbox.min(1); y <= pp_bbox.max(1); y += scale_(step)) {
		Polyline line;
		line.append(Point(pp_bbox.min(0), y));
		line.append(Point(pp_bbox.max(0), y));

		if ( (count % 5) == 0 )
			axes_lines_bolder.push_back(line);
		else
			axes_lines.push_back(line);
		count ++;
	}

	// clip with a slightly grown expolygon because our lines lay on the contours and may get erroneously clipped
	Lines gridlines = to_lines(intersection_pl(axes_lines, offset(poly, (float)SCALED_EPSILON)));
	Lines gridlines_bolder = to_lines(intersection_pl(axes_lines_bolder, offset(poly, (float)SCALED_EPSILON)));

	// append bed contours
	Lines contour_lines = to_lines(poly);
	std::copy(contour_lines.begin(), contour_lines.end(), std::back_inserter(gridlines));

	if (!init_model_from_lines(m_gridlines, gridlines, GROUND_Z_GRIDLINE+0.01))
		BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << "Unable to create bed grid lines\n";

	if (!init_model_from_lines(m_gridlines_bolder, gridlines_bolder, GROUND_Z_GRIDLINE + 0.01))
		BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << "Unable to create bed grid lines\n";
}

void PartPlate::calc_height_limit() {
    m_height_limit_common.reset();
    m_height_limit_bottom.reset();
    m_height_limit_top.reset();

	Lines3 bottom_h_lines, top_lines, top_h_lines, common_lines;
	int shape_count = m_shape.size();
	float first_z = 0.02f;
	for (int i = 0; i < shape_count; i++) {
		auto &cur_p = m_shape[i];
		Vec3crd p1(scale_(cur_p.x()), scale_(cur_p.y()), scale_(first_z));
		Vec3crd p2(scale_(cur_p.x()), scale_(cur_p.y()), scale_(m_height_to_rod));
		Vec3crd p3(scale_(cur_p.x()), scale_(cur_p.y()), scale_(m_height_to_lid));

		common_lines.emplace_back(p1, p2);
		top_lines.emplace_back(p2, p3);

		Vec2d next_p;
		if (i < (shape_count - 1)) {
			next_p = m_shape[i+1];

		}
		else {
			next_p = m_shape[0];
		}
		Vec3crd p4(scale_(cur_p.x()), scale_(cur_p.y()), scale_(m_height_to_rod));
		Vec3crd p5(scale_(next_p.x()), scale_(next_p.y()), scale_(m_height_to_rod));
		bottom_h_lines.emplace_back(p4, p5);

		Vec3crd p6(scale_(cur_p.x()), scale_(cur_p.y()), scale_(m_height_to_lid));
		Vec3crd p7(scale_(next_p.x()), scale_(next_p.y()), scale_(m_height_to_lid));
		top_h_lines.emplace_back(p6, p7);
	}
	//std::copy(bottom_lines.begin(), bottom_lines.end(), std::back_inserter(bottom_h_lines));
	std::copy(top_lines.begin(), top_lines.end(), std::back_inserter(top_h_lines));

	if (!init_model_from_lines(m_height_limit_common, common_lines))
		BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << "Unable to create height limit bottom lines\n";

	if (!init_model_from_lines(m_height_limit_bottom, bottom_h_lines))
		BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << "Unable to create height limit bottom lines\n";

	if (!init_model_from_lines(m_height_limit_top, top_h_lines))
		BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << "Unable to create height limit top lines\n";
}

void PartPlate::calc_vertex_for_number(bool one_number, GLModel &buffer)
{
    buffer.reset();
	ExPolygon poly;
	auto bed_ext = get_extents(m_shape);
    auto  p = bed_ext.max;
	float offset_x = one_number?PARTPLATE_TEXT_OFFSET_X1: PARTPLATE_TEXT_OFFSET_X2;
	p(1) += PARTPLATE_TEXT_OFFSET_Y;
	poly.contour.append({ scale_(p(0) - (PARTPLATE_ICON_SIZE - offset_x)), scale_(p(1)) });
	poly.contour.append({ scale_(p(0) - offset_x), scale_(p(1)) });
	poly.contour.append({ scale_(p(0) - offset_x), scale_(p(1)+ PARTPLATE_ICON_SIZE)});
	poly.contour.append({ scale_(p(0) - (PARTPLATE_ICON_SIZE - offset_x)), scale_(p(1)+ PARTPLATE_ICON_SIZE) });

    if (!init_model_from_poly(buffer, poly, GROUND_Z))
		BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << "Unable to generate geometry buffers for icons\n";
}

int PartPlate::calc_vertex_for_plate_name_edit_icon(int w,PickingModel &model) {
    model.reset();
	auto    bed_ext = get_extents(m_shape);
	ExPolygon poly;
    const double ypos = bed_ext.max.y() + PARTPLATE_EDIT_ICON_GAP_TOP;
    const int sz = wxGetApp().preset_bundle->machine_is_belt() ? PARTPLATE_BELT_EDIT_ICON_SIZE : PARTPLATE_ICON_SIZE;
	poly.contour.append({scale_(w), scale_(ypos)});
    poly.contour.append({scale_(w + sz), scale_(ypos)});
    poly.contour.append({scale_(w + sz), scale_(ypos+sz)});
    poly.contour.append({scale_(w), scale_(ypos+sz)});
    if (!init_model_from_poly(model.model, poly, GROUND_Z))
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << "Unable to generate geometry buffers for icons\n";

    init_raycaster_from_model(model);
    return w + sz + PARTPLATE_ICON_GAP_LEFT;
}

void PartPlate::calc_vertex_for_name_background(int w, int h,GLModel& buffer) {
	ExPolygon poly;
    buffer.reset();
    auto      bed_ext = get_extents(m_shape);
    Vec2d p = bed_ext[3];
	p(0) -= PARTPLATE_ICON_GAP_LEFT;
    h += PARTPLATE_ICON_GAP_LEFT;
	w += PARTPLATE_ICON_GAP_LEFT;
    poly.contour.append({scale_(p(0)), scale_(p(1))});
    poly.contour.append({scale_(w + p(0)), scale_(p(1))});
    poly.contour.append({scale_(w + p(0)), scale_(p(1)+h)});
    poly.contour.append({scale_(p(0)), scale_(p(1)+h)});
    if (!init_model_from_poly(buffer, poly, GROUND_Z))
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << "Unable to generate geometry buffers for icons\n";
}

Vec2d PartPlate::action_panel_anchor() const
{
    const auto bounds = get_extents(m_shape);
    Vec2d anchor = bounds[2];
    if (m_plater && m_plater->get_build_volume_type() == BuildVolume_Type::Circle)
        anchor.y() -= std::max(0.0, (bounds.size().y() - PARTPLATE_ACTION_PANEL_HEIGHT) / 2);
    return anchor;
}

void PartPlate::calc_vertex_for_icons(int index, PickingModel& model, bool reverse_position_y)
{
    model.reset();
    Vec2d p = action_panel_anchor();
    if (reverse_position_y) {
        p.x() += PARTPLATE_ICON_GAP_LEFT;
        p.y() = index * (PARTPLATE_ICON_SIZE + PARTPLATE_ICON_GAP_Y);
    } else {
        p.x() += PARTPLATE_ACTION_GAP_LEFT;
        p.y() -= PARTPLATE_ACTION_INSET_TOP + index * PARTPLATE_ACTION_PITCH;
    }

    ExPolygon poly;
    poly.contour.append({scale_(p.x()), scale_(p.y() - PARTPLATE_ICON_SIZE)});
    poly.contour.append({scale_(p.x() + PARTPLATE_ICON_SIZE), scale_(p.y() - PARTPLATE_ICON_SIZE)});
    poly.contour.append({scale_(p.x() + PARTPLATE_ICON_SIZE), scale_(p.y())});
    poly.contour.append({scale_(p.x()), scale_(p.y())});
    if (!init_model_from_poly(model.model, poly, GROUND_Z))
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << "Unable to generate geometry buffers for icons\n";
    init_raycaster_from_model(model);
}

void PartPlate::calc_vertex_for_icons_background()
{
    m_action_panel.reset();
    const Vec2d anchor = action_panel_anchor();
    const double left = anchor.x() - PARTPLATE_ACTION_PANEL_OVERLAP;
    const double right = anchor.x() + PARTPLATE_ACTION_PANEL_RIGHT_EXTENT + PARTPLATE_ACTION_PANEL_SHADOW_PADDING;
    const double top = anchor.y();
    const double bottom = top - PARTPLATE_ACTION_PANEL_HEIGHT - PARTPLATE_ACTION_PANEL_SHADOW_PADDING;
    ExPolygon poly;
    poly.contour.append({scale_(left), scale_(bottom)});
    poly.contour.append({scale_(right), scale_(bottom)});
    poly.contour.append({scale_(right), scale_(top)});
    poly.contour.append({scale_(left), scale_(top)});
    // Recess the backplate so the beveled bed frame occludes the overlap.
    constexpr float panel_depth = 0.5f;
    if (!init_model_from_poly(m_action_panel, poly, GROUND_Z - panel_depth))
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << "Unable to generate geometry buffers for the plate action panel\n";
}

namespace {
struct PlateGridColors {
    ColorRGBA top, bottom, minor, major;
};

const PlateGridColors& plate_grid_colors(bool selected = true)
{
    static const PlateGridColors dark {
        {35.f / 255.f, 40.f / 255.f, 48.f / 255.f, 1.f},
        {41.f / 255.f, 47.f / 255.f, 55.f / 255.f, 1.f},
        {57.f / 255.f, 64.f / 255.f, 75.f / 255.f, 0.5f},
        {72.f / 255.f, 81.f / 255.f, 94.f / 255.f, 0.5f}
    };
    static const PlateGridColors light {
        {238.f / 255.f, 240.f / 255.f, 245.f / 255.f, 1.f},
        {231.f / 255.f, 233.f / 255.f, 240.f / 255.f, 1.f},
        {182.f / 255.f, 186.f / 255.f, 198.f / 255.f, 1.f},
        {185.f / 255.f, 189.f / 255.f, 202.f / 255.f, 1.f}
    };
    static const PlateGridColors light_unselected {
        light.top, light.bottom,
        {136.f / 255.f, 139.f / 255.f, 147.f / 255.f, 1.f},
        {53.f / 255.f, 56.f / 255.f, 65.f / 255.f, 1.f}
    };
    if (wxGetApp().dark_mode())
        return dark;
    return selected ? light : light_unselected;
}
}

void PartPlate::render_background()
{
    auto& surface = m_action_icon[e_at_unlock_triangle].model;
    glsafe(::glDepthMask(GL_FALSE));
    surface.set_color(plate_grid_colors().top);
    surface.render();
    glsafe(::glDepthMask(GL_TRUE));
}

void PartPlate::render_logo_texture(GLTexture &logo_texture, GLModel& logo_buffer, bool bottom)
{
	//check valid
	if (logo_texture.unsent_compressed_data_available()) {
		// sends to gpu the already available compressed levels of the main texture
		logo_texture.send_compressed_data_to_gpu();
	}

	if (logo_buffer.is_initialized()) {
		GLShaderProgram* shader = wxGetApp().get_shader("printbed");
		if (shader != nullptr) {
			shader->start_using();
            const Camera &camera = wxGetApp().plater()->get_camera();
            shader->set_uniform("view_model_matrix", camera.get_view_matrix());
            shader->set_uniform("projection_matrix", camera.get_projection_matrix());
			shader->set_uniform("transparent_background", 0);
			shader->set_uniform("svg_source", 0);

			//glsafe(::glEnable(GL_DEPTH_TEST));
			glsafe(::glDepthMask(GL_FALSE));
			glsafe(::glDisable(GL_POLYGON_SMOOTH));
			glsafe(::glEnable(GL_MULTISAMPLE));
			glsafe(::glEnable(GL_BLEND));
            glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));

			if (bottom)
				glsafe(::glFrontFace(GL_CW));

			// show the temporary texture while no compressed data is available
			GLuint tex_id = (GLuint)logo_texture.get_id();

			glsafe(::glBindTexture(GL_TEXTURE_2D, tex_id));
            logo_buffer.render();
			glsafe(::glBindTexture(GL_TEXTURE_2D, 0));

			if (bottom)
				glsafe(::glFrontFace(GL_CCW));

            glsafe(::glDisable(GL_BLEND));

			glsafe(::glDepthMask(GL_TRUE));

			shader->stop_using();
		}
	}
}

void PartPlate::render_size_label(const Vec2d& top_left, double text_height)
{
    const Vec2d size = get_extents(m_shape).size();
    const std::string label = std::to_string(std::lround(size.x())) + "\xC3\x97" +
                              std::to_string(std::lround(size.y())) + " mm";
    const bool is_dark = m_partplate_list->m_is_dark;
    if (label != m_size_label_text || m_size_label_texture.get_id() == 0 || m_size_label_dark != is_dark) {
        m_size_label_texture.reset();
        m_size_label_model.reset();
        wxFont font = Label::Body_14;
        // Rasterize for close-up views. The quad below keeps the height in plate units.
        font.SetPixelSize(wxSize(0, 160));
        const wxColour ink = is_dark ? wxColour(0xA5, 0xAD, 0xBA) : wxColour(0x32, 0x36, 0x40);
        if (!m_size_label_texture.generate_from_text(label, font, *wxBLACK, ink, true))
            return;
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_size_label_texture.get_id()));
        glsafe(::glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_LOD_BIAS, -0.5f));
        glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
        m_size_label_text = label;
        m_size_label_dark = is_dark;
    }

    if (!m_size_label_model.is_initialized() || m_size_label_top_left != top_left ||
        m_size_label_height != text_height) {
        const double scale = text_height / m_size_label_texture.m_original_height;
        const double right = top_left.x() + scale * m_size_label_texture.get_width();
        const double bottom = top_left.y() - scale * m_size_label_texture.get_height();
        ExPolygon quad;
        quad.contour.append({scale_(top_left.x()), scale_(bottom)});
        quad.contour.append({scale_(right), scale_(bottom)});
        quad.contour.append({scale_(right), scale_(top_left.y())});
        quad.contour.append({scale_(top_left.x()), scale_(top_left.y())});
        m_size_label_model.reset();
        if (!init_model_from_poly(m_size_label_model, quad, GROUND_Z))
            return;
        m_size_label_top_left = top_left;
        m_size_label_height = text_height;
    }

    render_logo_texture(m_size_label_texture, m_size_label_model, false);
}

void PartPlate::render_logo(bool bottom, int verder)
{
	if (verder == int(VendorType::Marlin_BBL))
	{
        m_partplate_list->load_bedtype_textures();
        m_partplate_list->load_cali_textures();

        // btDefault should be skipped
        auto curr_bed_type = get_bed_type();
        if (curr_bed_type == btDefault) {
            DynamicConfig& proj_cfg = wxGetApp().preset_bundle->project_config;
            if (proj_cfg.has(std::string("curr_bed_type")))
                curr_bed_type = proj_cfg.opt_enum<BedType>(std::string("curr_bed_type"));
        }
        int bed_type_idx = (int)curr_bed_type;
        // render bed textures
        for (auto& part : m_partplate_list->bed_texture_info[bed_type_idx].parts) {
            if (part.texture) {
                if (part.buffer && part.buffer->is_initialized()
                    //&& part.vbo_id != 0
                    ) {
                    if (part.offset.x() != m_origin.x() || part.offset.y() != m_origin.y()) {
                        part.offset = Vec2d(m_origin.x(), m_origin.y());
                        part.update_buffer();
                    }
                    render_logo_texture(*(part.texture), *(part.buffer), bottom);
                }
            }
        }

        for (int i = 0; i < m_partplate_list->cali_texture_info.parts.size(); ++i) {
            if (verder == int(VendorType::Creality)) {
                if (m_partplate_list->m_is_dark && i >= 2)
                    continue;
                if (!m_partplate_list->m_is_dark && i < 2)
                    continue;
            }
            auto& part = m_partplate_list->cali_texture_info.parts[i];
			// if(verder == int(VendorType::Marlin_BBL) && (m_width != 256))  //256 is X1C bed width
			// {
			// 	part.w = 224.0f * (float)m_width / 256.0f;
			// 	part.update_buffer();
			// }

            if (part.texture) {
                if (part.buffer && part.buffer->is_initialized()) {
                    if (part.offset.x() != m_origin.x() || part.offset.y() != m_origin.y()) {
                        part.offset = Vec2d(m_origin.x(), m_origin.y());
                        part.update_buffer();
                    }
					
					const DynamicPrintConfig& full_cfg = wxGetApp().preset_bundle->full_config();
					std::string printer_model_key = full_cfg.option<ConfigOptionString>("printer_model")->value;

					if(boost::contains(printer_model_key.c_str(), "A1 mini"))
					{
						//nothing to do, invisible
					}else
                    	render_logo_texture(*(part.texture), *(part.buffer), bottom);
                }
            }
        }

	}
	else if (verder == int(VendorType::Creality)) {

        m_partplate_list->load_bedtype_textures();
        auto curr_bed_type = get_bed_type();
        if (curr_bed_type == btDefault) {
            DynamicConfig& proj_cfg = wxGetApp().preset_bundle->project_config;
            if (proj_cfg.has(std::string("curr_bed_type")))
                curr_bed_type = proj_cfg.opt_enum<BedType>(std::string("curr_bed_type"));
        }
        if (curr_bed_type > btPC && curr_bed_type != btER && curr_bed_type != btDEF)
		{
            auto& part = m_partplate_list->bed_texture_info[curr_bed_type].parts[0];
            if (part.buffer && part.buffer->is_initialized()) {
                if (part.offset.x() != m_origin.x() || part.offset.y() != m_origin.y()) {
                    part.offset = Vec2d(m_origin.x(), m_origin.y());
                    part.update_buffer();
                }
				auto tindex = DispConfig::TextureType(DispConfig::e_tt_bed_custom+curr_bed_type - btEP);

                if (wxGetApp().preset_bundle->machine_is_belt()) 
				{
                    auto tex = DispConfig().getTexture(tindex, false, false, 1);
                    render_logo_texture(*tex, *(part.buffer), bottom);
				}
				else
				{
                    auto tex = DispConfig().getTexture(tindex);
                    render_logo_texture(*tex, *(part.buffer), bottom);
                    if ((tindex == DispConfig::e_tt_bed_smooth || tindex == DispConfig::e_tt_bed_texture) &&
                        boost::algorithm::iends_with(tex->get_source(), ".svg")) {
                        // Match the label box on the front rim, to the left of the logo.
                        const double text_height = part.w * (22.58 / 732.0);
                        const Vec2d top_left = part.offset + Vec2d(part.x + part.w * 0.235,
                            part.y + part.h * 0.079 + text_height * 0.5);
                        render_size_label(top_left, text_height);
                    }
				}
            }
		}
	}
    else {
		if (m_partplate_list->m_logo_texture_filename.empty()) {
			m_partplate_list->m_logo_texture.reset();
			return;
		}
		if (m_partplate_list->m_logo_texture.get_id() == 0 || m_partplate_list->m_logo_texture.get_source() != m_partplate_list->m_logo_texture_filename) {
			m_partplate_list->m_logo_texture.reset();

			if (boost::algorithm::iends_with(m_partplate_list->m_logo_texture_filename, ".svg")) {
				/*// use higher resolution images if graphic card and opengl version allow
				GLint max_tex_size = OpenGLManager::get_gl_info().get_max_tex_size();
				if (temp_texture->get_id() == 0 || temp_texture->get_source() != m_texture_filename) {
					// generate a temporary lower resolution texture to show while no main texture levels have been compressed
					if (!temp_texture->load_from_svg_file(m_texture_filename, false, false, false, max_tex_size / 8)) {
						render_default(bottom, false);
						return;
					}
					canvas.request_extra_frame();
				}*/

				// starts generating the main texture, compression will run asynchronously
				GLint max_tex_size = OpenGLManager::get_gl_info().get_max_tex_size();
				GLint logo_tex_size = (max_tex_size < 2048) ? max_tex_size : 2048;
				if (!m_partplate_list->m_logo_texture.load_from_svg_file(m_partplate_list->m_logo_texture_filename, true, true, true, logo_tex_size)) {
					BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(": load logo texture from %1% failed!") % m_partplate_list->m_logo_texture_filename;
					return;
				}
			}
			else if (boost::algorithm::iends_with(m_partplate_list->m_logo_texture_filename, ".png")) {
				// generate a temporary lower resolution texture to show while no main texture levels have been compressed
				/* if (temp_texture->get_id() == 0 || temp_texture->get_source() != m_logo_texture_filename) {
					if (!temp_texture->load_from_file(m_logo_texture_filename, false, GLTexture::None, false)) {
						render_default(bottom, false);
						return;
					}
					canvas.request_extra_frame();
				}*/

				// starts generating the main texture, compression will run asynchronously
				if (!m_partplate_list->m_logo_texture.load_from_png_file(m_partplate_list->m_logo_texture_filename, true, GLTexture::None, true)) {
					BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(": load logo texture from %1% failed!") % m_partplate_list->m_logo_texture_filename;
					return;
				}
			}
			else {
				BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(": can not load logo texture from %1%, unsupported format") % m_partplate_list->m_logo_texture_filename;
				return;
			}
		}
		else if (m_partplate_list->m_logo_texture.unsent_compressed_data_available())
			m_partplate_list->m_logo_texture.send_compressed_data_to_gpu();
		if (m_logo_triangles.is_initialized())
			render_logo_texture(m_partplate_list->m_logo_texture, m_logo_triangles, bottom);
	}
}

void PartPlate::render_exclude_area() {
	ColorRGBA select_color{ 0.765f, 0.7686f, 0.7686f, 1.0f };
	ColorRGBA unselect_color{ 0.9f, 0.9f, 0.9f, 1.0f };
	//ColorRGBA default_color{ 0.9f, 0.9f, 0.9f, 1.0f };

	// draw exclude area
	glsafe(::glDepthMask(GL_FALSE));

#if ENABLE_RENDERDOC_CAPTURE
#else

	if (m_selected) {
		glsafe(::glColor4fv(select_color.data()));
	}
	else {
		glsafe(::glColor4fv(unselect_color.data()));
	}

#endif  //ENABLE_RENDERDOC_CAPTURE

	m_exclude_triangles.set_color(m_selected ? select_color : unselect_color);
    m_exclude_triangles.render();
	glsafe(::glDepthMask(GL_TRUE));
}


/*void PartPlate::render_background_for_picking(const ColorRGBA render_color) const
{
	unsigned int triangles_vcount = m_triangles.get_vertices_count();

	glsafe(::glDepthMask(GL_FALSE));
	glsafe(::glColor4fv(render_color));
	glsafe(::glNormal3d(0.0f, 0.0f, 1.0f));
	glsafe(::glVertexPointer(3, GL_FLOAT, m_triangles.get_vertex_data_size(), (GLvoid*)m_triangles.get_vertices_data()));
	glsafe(::glDrawArrays(GL_TRIANGLES, 0, (GLsizei)triangles_vcount));
	glsafe(::glDepthMask(GL_TRUE));
}*/

void PartPlate::render_grid(bool bottom) {
    const auto& colors = plate_grid_colors(m_selected);
    ColorRGBA minor = bottom ? LINE_BOTTOM_COLOR : colors.minor;
    ColorRGBA major = bottom ? LINE_BOTTOM_COLOR : colors.major;
    const bool inactive_surface = !bottom && !m_selected;
    if (inactive_surface) {
        minor.a(0.5f);
        major.a(0.5f);
    }

    glsafe(::glEnable(GL_LINE_SMOOTH));
    glsafe(::glLineWidth(m_scale_factor));
    m_gridlines.set_color(minor);
    m_gridlines.render();
    if (!inactive_surface) {
        glsafe(::glLineWidth((bottom ? 2.0f : 1.6f) * m_scale_factor));
    }
    m_gridlines_bolder.set_color(major);
    m_gridlines_bolder.render();
}

void PartPlate::render_height_limit(PartPlate::HeightLimitMode mode)
{
	if (m_print && m_print->config().print_sequence == PrintSequence::ByObject && mode != HEIGHT_LIMIT_NONE)
	{
		// draw lower limit
		glsafe(::glLineWidth(3.0f * m_scale_factor));
        m_height_limit_common.set_color(HEIGHT_LIMIT_BOTTOM_COLOR);
        m_height_limit_common.render();

		if ((mode == HEIGHT_LIMIT_BOTTOM) || (mode == HEIGHT_LIMIT_BOTH)) {
			glsafe(::glLineWidth(3.0f * m_scale_factor));
            m_height_limit_bottom.set_color(HEIGHT_LIMIT_BOTTOM_COLOR);
            m_height_limit_bottom.render();
		}

		// draw upper limit
		if ((mode == HEIGHT_LIMIT_TOP) || (mode == HEIGHT_LIMIT_BOTH)){
            glsafe(::glLineWidth(3.0f * m_scale_factor));
            m_height_limit_top.set_color(HEIGHT_LIMIT_TOP_COLOR);
            m_height_limit_top.render();
		}
	}
}

void PartPlate::render_icon_texture(GLModel &buffer, GLTexture &texture)
{
	GLuint tex_id = (GLuint)texture.get_id();
	glsafe(::glBindTexture(GL_TEXTURE_2D, tex_id));
    buffer.render();
	glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
}

void PartPlate::show_tooltip(const std::string tooltip)
{
    const auto scale = m_plater->get_current_canvas3D()->get_scale();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {6 * scale, 3 * scale});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, {3 * scale});
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGuiWrapper::COL_WINDOW_BACKGROUND);
    ImGui::PushStyleColor(ImGuiCol_Border, {0, 0, 0, 0});
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.00f, 1.00f, 1.00f, 1.00f));
    ImGui::BeginTooltip();
    ImGui::TextUnformatted(tooltip.c_str());
    ImGui::EndTooltip();
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(2);
}

void PartPlate::show_home_icon() {
    

}

void PartPlate::render_icons(bool bottom, bool only_name, int hover_id)
{
	GLShaderProgram* shader = wxGetApp().get_shader("printbed");
	if (shader != nullptr) {
        bool machine_is_belt = false;
        if (Slic3r::GUI::wxGetApp().preset_bundle)
            machine_is_belt = Slic3r::GUI::wxGetApp().preset_bundle->machine_is_belt();

		shader->start_using();
        const Camera &camera = wxGetApp().plater()->get_camera();
        shader->set_uniform("view_model_matrix", camera.get_view_matrix());
        shader->set_uniform("projection_matrix", camera.get_projection_matrix());
		shader->set_uniform("transparent_background", bottom);
		//shader->set_uniform("svg_source", boost::algorithm::iends_with(m_partplate_list->m_del_texture.get_source(), ".svg"));
		shader->set_uniform("svg_source", 0);

        //if (bottom)
        //    glsafe(::glFrontFace(GL_CW));
        glsafe(::glDepthMask(GL_FALSE));

        glsafe(::glEnable(GL_BLEND));
        glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));

        if (!only_name) {
            const bool is_current_plate = m_plate_index == m_partplate_list->get_curr_plate_index();
            const bool dark = m_partplate_list->m_is_dark;
            Transform3d edit_view = camera.get_view_matrix();
            if (is_current_plate && m_plater)
                edit_view = edit_view * m_plater->bed().plate_name_edit_transform();
            Transform3d action_view = camera.get_view_matrix();
            if (is_current_plate && m_plater && !machine_is_belt)
                action_view = action_view * m_plater->bed().plate_action_transform();
            auto load_action_texture = [this](const char* filename, bool panel = false) -> GLTexture& {
                auto& texture = m_partplate_list->m_plate_action_textures[filename];
                if (texture.get_id() != 0)
                    return texture;

                const std::string path = resources_dir() + "/images/" + filename;
                // Plate controls can cover many more pixels as the camera zooms in.
                const bool loaded = !panel && boost::algorithm::iends_with(path, ".svg")
                    ? texture.load_from_svg_file(path, true, false, true, 0, 256)
                    : texture.load_from_png_svg_file(path, true, false, true);
                if (loaded) {
                    glsafe(::glBindTexture(GL_TEXTURE_2D, texture.get_id()));
                    if (panel) {
                        // Keep the left edge of the panel out of the opposite gutter.
                        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
                        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
                    } else {
                        // Preserve fine strokes between mip levels in oblique views.
                        glsafe(::glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_LOD_BIAS, -0.5f));
                    }
                    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
                }
                return texture;
            };
            GLTexture* action_circle = nullptr;
            if (is_current_plate && !machine_is_belt) {
                auto& panel = load_action_texture(dark ? "plate_action_panel.svg" : "plate_action_panel_light.svg", true);
                if (panel.get_id() != 0) {
                    Transform3d panel_view = camera.get_view_matrix();
                    if (m_plater)
                        panel_view = panel_view * m_plater->bed().plate_action_transform(true);
                    shader->set_uniform("view_model_matrix", panel_view);
                    const GLboolean depth_test = ::glIsEnabled(GL_DEPTH_TEST);
                    glsafe(::glEnable(GL_DEPTH_TEST));
                    shader->set_uniform("plate_action_backplate", true);
                    render_icon_texture(m_action_panel, panel);
                    shader->set_uniform("plate_action_backplate", false);
                    if (!depth_test)
                        glsafe(::glDisable(GL_DEPTH_TEST));
                    shader->set_uniform("view_model_matrix", camera.get_view_matrix());
                }
            }
            if (!machine_is_belt)
                action_circle = &load_action_texture(dark ? "plate_action_circle.svg" : "plate_action_circle_light.svg");
            const auto* canvas = hover_id >= 0 && m_plater ? m_plater->get_current_canvas3D() : nullptr;
			
             const std::string s_u8l[] = {
                _u8L("Edit current plate name"), _u8L("Remove current plate (if not last one)"), _u8L("Arrange objects on current plate"),
                _u8L("Auto orient objects on current plate"), _u8L("Lock current plate"), _u8L("Customize current plate"),
                _u8L("Unlock current plate"),
            };
			for(int i=0;i<e_at_unlock_triangle;++i)
			{
				if (machine_is_belt)
				{
					// cr30 machine plate button show set
					bool bshow = false;
					for (auto it : m_cr30_show_action_btns)
					{
						if (it == (decltype(e_at_unlock_triangle))i)
						{
                            bshow = true;
                            break;
						}
					}
                    if (bshow == false)
                        continue;
				}
                const Transform3d& button_view = i == e_at_edit ? edit_view : action_view;
                if (i == e_at_edit || i == e_at_close)
                    shader->set_uniform("view_model_matrix", button_view);
                auto& md = m_action_icon[i].model;
				bool hover = hover_id == i;
                auto texture_type = DispConfig::TextureType(DispConfig::e_tt_edit + i);
                if (i == e_at_lock && m_locked)
                    texture_type = DispConfig::e_tt_lock;
                else if (i == e_at_set && !m_config.keys().empty())
                    texture_type = DispConfig::e_tt_setting_dirty;

                const bool dark_edit = dark && i == e_at_edit;
                GLTexture* surface = action_circle;
                if (dark_edit && !machine_is_belt)
                    surface = &load_action_texture("plate_edit_circle_dark.svg");

                GLTexture* glyph = nullptr;
                if (surface && surface->get_id() != 0) {
                    static constexpr const char* glyphs[] = {
                        "plate_action_edit.png", "plate_action_close.svg", "plate_action_arrange.svg",
                        "plate_action_orient.svg", "plate_action_unlock.svg", "plate_action_setting.svg"
                    };
                    const char* filename = texture_type == DispConfig::e_tt_lock ? "plate_action_lock.png" :
                        texture_type == DispConfig::e_tt_setting_dirty ? "plate_action_setting_dirty.svg" : glyphs[i - e_at_edit];
                    auto& texture = load_action_texture(filename);
                    if (texture.get_id() != 0)
                        glyph = &texture;
                }
                const bool padded_surface = glyph && (!dark || dark_edit) && md.is_initialized();
                const bool show_feedback = hover && (dark || padded_surface);
                if (show_feedback) {
                    const bool pressed = canvas && canvas->is_plate_action_pressed(PLATE_BASE_ID - picking_id_component(i));
                    const float feedback = dark ? (pressed ? -0.14f : 0.06f) : (pressed ? -0.06f : 0.20f);
                    shader->set_uniform("plate_action_feedback", feedback);
                }
                if (padded_surface) {
                    // The texture has 4 px of shadow padding around the 32 px button.
                    const Vec3d center = md.get_bounding_box().center();
                    Transform3d surface_view = button_view;
                    surface_view.translate(center);
                    surface_view.scale(Vec3d(40.0 / 32.0, 40.0 / 32.0, 1.0));
                    surface_view.translate(-center);
                    shader->set_uniform("view_model_matrix", surface_view);
                    if (show_feedback)
                        shader->set_uniform("plate_action_padded_surface", true);
                    render_icon_texture(md, *surface);
                    if (show_feedback)
                        shader->set_uniform("plate_action_padded_surface", false);
                    shader->set_uniform("view_model_matrix", button_view);
                } else {
                    auto* base = glyph ? surface : DispConfig().getTexture(texture_type, hover && !dark, m_selected);
                    const bool dark_surface_feedback = dark && glyph && show_feedback;
                    if (dark_surface_feedback)
                        shader->set_uniform("plate_action_dark_surface", true);
                    render_icon_texture(md, *base);
                    if (dark_surface_feedback)
                        shader->set_uniform("plate_action_dark_surface", false);
                }
                if (show_feedback)
                    shader->set_uniform("plate_action_feedback", 0.0f);
                if (glyph) {
                    const bool tint_light_glyph = !dark && texture_type != DispConfig::e_tt_lock &&
                        texture_type != DispConfig::e_tt_setting_dirty;
                    const int glyph_tint = tint_light_glyph ? 1 : dark_edit ? 2 : 0;
                    if (glyph_tint != 0)
                        shader->set_uniform("plate_action_glyph_tint", glyph_tint);
                    render_icon_texture(md, *glyph);
                    if (glyph_tint != 0)
                        shader->set_uniform("plate_action_glyph_tint", 0);
                }
                if (hover)
					show_tooltip(s_u8l[i]);
			}
            shader->set_uniform("view_model_matrix", camera.get_view_matrix());
        }

        if (!m_name.empty()) {
            if (m_name_texture.get_id() == 0)
                generate_plate_name_texture();
            render_icon_texture(m_plate_name_icon, m_partplate_list->m_is_dark ? m_name_texture_dark : m_name_texture);
        }

		glsafe(::glDisable(GL_BLEND));
        glsafe(::glDepthMask(GL_TRUE));
        shader->stop_using();
    }
}

void PartPlate::render_only_numbers(bool bottom)
{
	GLShaderProgram* shader = wxGetApp().get_shader("printbed");
	if (shader != nullptr) {
		shader->start_using();
        const Camera &camera = wxGetApp().plater()->get_camera();
        shader->set_uniform("view_model_matrix", camera.get_view_matrix());
        shader->set_uniform("projection_matrix", camera.get_projection_matrix());
		shader->set_uniform("transparent_background", bottom);
		shader->set_uniform("svg_source", 0);
        //if (bottom)
        //    glsafe(::glFrontFace(GL_CW));
        glsafe(::glDepthMask(GL_FALSE));
        glsafe(::glEnable(GL_BLEND));
        glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
        if (m_plate_index >=0 && m_plate_index < MAX_PLATE_COUNT)
            render_icon_texture(m_plate_idx_icon, m_partplate_list->m_idx_textures[m_plate_index]);
        glsafe(::glDisable(GL_BLEND));

        //if (bottom)
        //    glsafe(::glFrontFace(GL_CCW));

        glsafe(::glDepthMask(GL_TRUE));
        shader->stop_using();
    }
}

/*
void PartPlate::render_label(GLCanvas3D& canvas) const {
	std::string label = (boost::format("Plate %1%") % (m_plate_index + 1)).str();
	const Camera& camera = wxGetApp().plater()->get_camera();
	Transform3d world_to_eye = camera.get_view_matrix();
	Transform3d world_to_screen = camera.get_projection_matrix() * world_to_eye;
	const std::array<int, 4>& viewport = camera.get_viewport();

	BoundingBoxf3* bounding_box = const_cast<BoundingBoxf3*>(&m_bounding_box);
	Vec3d screen_box_center = world_to_screen * bounding_box->min;

	float x = 0.0f;
	float y = 0.0f;
	if (camera.get_type() == Camera::EType::Perspective) {
		x = (0.5f + 0.001f * 0.5f * (float)screen_box_center(0)) * viewport[2];
		y = (0.5f - 0.001f * 0.5f * (float)screen_box_center(1)) * viewport[3];
	}
	else {
		x = (0.5f + 0.5f * (float)screen_box_center(0)) * viewport[2];
		y = (0.5f - 0.5f * (float)screen_box_center(1)) * viewport[3];
	}

	ImGuiWrapper& imgui = *wxGetApp().imgui();
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
	ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.75f, 0.75f, 0.75f, 1.0f));
	imgui.set_next_window_pos(x, y, ImGuiCond_Always, 0.5f, 0.5f);
	imgui.begin(label, ImGuiWindowFlags_NoMouseInputs | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove);
	ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
	float win_w = ImGui::GetWindowWidth();
	float label_len = imgui.calc_text_size(label).x;
	ImGui::SetCursorPosX(0.5f * (win_w - label_len));
	ImGui::AlignTextToFramePadding();
	imgui.text(label);

	// force re-render while the windows gets to its final size (it takes several frames)
	if (ImGui::GetWindowContentRegionWidth() + 2.0f * ImGui::GetStyle().WindowPadding.x != ImGui::CalcWindowNextAutoFitSize(ImGui::GetCurrentWindow()).x)
		canvas.request_extra_frame();

	imgui.end();
	ImGui::PopStyleColor();
	ImGui::PopStyleVar(2);

}

void PartPlate::render_grabber(const ColorRGBA render_color, bool use_lighting) const
{
	BoundingBoxf3* bounding_box = const_cast<BoundingBoxf3*>(&m_bounding_box);
	const Vec3d& center = m_grabber_box.center();

	if (use_lighting)
		glsafe(::glEnable(GL_LIGHTING));
	glsafe(::glColor4fv(render_color.data()));
	glsafe(::glPushMatrix());

	glsafe(::glTranslated(center(0), center(1), center(2)));

	Vec3d angles(Vec3d::Zero());
	glsafe(::glRotated(Geometry::rad2deg(angles(2)), 0.0, 0.0, 1.0));
	glsafe(::glRotated(Geometry::rad2deg(angles(1)), 0.0, 1.0, 0.0));
	glsafe(::glRotated(Geometry::rad2deg(angles(0)), 1.0, 0.0, 0.0));

	float half_x = bounding_box->size().x() * GRABBER_X_FACTOR;
	float half_y = bounding_box->size().y() * GRABBER_Y_FACTOR;
	float half_z = GRABBER_Z_VALUE;
	// face min x
	glsafe(::glPushMatrix());
	glsafe(::glTranslatef(-(GLfloat)half_x, 0, 0.0f));
	glsafe(::glRotatef(-90.0f, 0.0f, 1.0f, 0.0f));
	render_face(half_z, half_y);
	glsafe(::glPopMatrix());

	// face max x
	glsafe(::glPushMatrix());
	glsafe(::glTranslatef((GLfloat)half_x, 0, 0.0f));
	glsafe(::glRotatef(90.0f, 0.0f, 1.0f, 0.0f));
	render_face(half_z, half_y);
	glsafe(::glPopMatrix());

	// face min y
	glsafe(::glPushMatrix());
	glsafe(::glTranslatef(0.0f, -(GLfloat)half_y, 0.0f));
	glsafe(::glRotatef(90.0f, 1.0f, 0.0f, 0.0f));
	render_face(half_x, half_z);
	glsafe(::glPopMatrix());

	// face max y
	glsafe(::glPushMatrix());
	glsafe(::glTranslatef(0.0f, (GLfloat)half_y, 0.0f));
	glsafe(::glRotatef(-90.0f, 1.0f, 0.0f, 0.0f));
	render_face(half_x, half_z);
	glsafe(::glPopMatrix());

	// face min z
	glsafe(::glPushMatrix());
	glsafe(::glTranslatef(0.0f, 0.0f, -(GLfloat)half_z));
	glsafe(::glRotatef(180.0f, 1.0f, 0.0f, 0.0f));
	render_face(half_x, half_y);
	glsafe(::glPopMatrix());

	// face max z
	glsafe(::glPushMatrix());
	glsafe(::glTranslatef(0.0f, 0.0f, (GLfloat)half_z));
	render_face(half_x, half_y);
	glsafe(::glPopMatrix());

	glsafe(::glPopMatrix());

	if (use_lighting)
		glsafe(::glDisable(GL_LIGHTING));
}

void PartPlate::render_face(float x_size, float y_size) const
{
	::glBegin(GL_TRIANGLES);
	::glNormal3f(0.0f, 0.0f, 1.0f);
	::glVertex3f(-(GLfloat)x_size, -(GLfloat)y_size, 0.0f);
	::glVertex3f((GLfloat)x_size, -(GLfloat)y_size, 0.0f);
	::glVertex3f((GLfloat)x_size, (GLfloat)y_size, 0.0f);
	::glVertex3f((GLfloat)x_size, (GLfloat)y_size, 0.0f);
	::glVertex3f(-(GLfloat)x_size, (GLfloat)y_size, 0.0f);
	::glVertex3f(-(GLfloat)x_size, -(GLfloat)y_size, 0.0f);
	glsafe(::glEnd());
}

void PartPlate::render_arrows(const ColorRGBA render_color, bool use_lighting) const
{
#if 0
	if (m_quadric == nullptr)
		return;
	double radius = m_grabber_box.size().y() * 0.5f;
	double height = radius * 2.0f;
	double position = m_grabber_box.size().x() * 0.8f;
	if (use_lighting)
		glsafe(::glEnable(GL_LIGHTING));

	glsafe(::glColor4fv(render_color));
	glsafe(::glPushMatrix());
	glsafe(::glTranslated(m_grabber_box.center().x(), m_grabber_box.center().y(), m_grabber_box.center().z()));
	glsafe(::glRotated(90.0, 0.0, 1.0, 0.0));
	glsafe(::glTranslated(0.0, 0.0, position));

	::gluQuadricOrientation(m_quadric, GLU_OUTSIDE);
	::gluCylinder(m_quadric, 0.9 * radius, 0.0, height, 36, 1);
	::gluQuadricOrientation(m_quadric, GLU_INSIDE);
	::gluDisk(m_quadric, 0.0, 0.9 * radius, 36, 1);
	glsafe(::glPopMatrix());

	glsafe(::glPushMatrix());
	glsafe(::glTranslated(m_grabber_box.center().x(), m_grabber_box.center().y(), m_grabber_box.center().z()));
	glsafe(::glRotated(-90.0, 0.0, 1.0, 0.0));
	glsafe(::glTranslated(0.0, 0.0, position));
	::gluQuadricOrientation(m_quadric, GLU_OUTSIDE);
	::gluCylinder(m_quadric, 0.9 * radius, 0.0, height, 36, 1);
	::gluQuadricOrientation(m_quadric, GLU_INSIDE);
	::gluDisk(m_quadric, 0.0, 0.9 * radius, 36, 1);
	glsafe(::glPopMatrix());

	if (use_lighting)
		glsafe(::glDisable(GL_LIGHTING));
#endif
}

void PartPlate::render_left_arrow(const ColorRGBA render_color, bool use_lighting) const
{
#if 0
	if (m_quadric == nullptr)
		return;
	double radius = m_grabber_box.size().y() * 0.5f;
	double height = radius * 2.0f;
	double position = m_grabber_box.size().x() * 0.8f;
	if (use_lighting)
		glsafe(::glEnable(GL_LIGHTING));

	glsafe(::glColor4fv(render_color));

	glsafe(::glPushMatrix());
	glsafe(::glTranslated(m_grabber_box.center().x(), m_grabber_box.center().y(), m_grabber_box.center().z()));
	glsafe(::glRotated(-90.0, 0.0, 1.0, 0.0));
	glsafe(::glTranslated(0.0, 0.0, position));
	::gluQuadricOrientation(m_quadric, GLU_OUTSIDE);
	::gluCylinder(m_quadric, 0.9 * radius, 0.0, height, 36, 1);
	::gluQuadricOrientation(m_quadric, GLU_INSIDE);
	::gluDisk(m_quadric, 0.0, 0.9 * radius, 36, 1);
	glsafe(::glPopMatrix());

	if (use_lighting)
		glsafe(::glDisable(GL_LIGHTING));
#endif
}
void PartPlate::render_right_arrow(const ColorRGBA render_color, bool use_lighting) const
{
#if 0
	if (m_quadric == nullptr)
		return;
	double radius = m_grabber_box.size().y() * 0.5f;
	double height = radius * 2.0f;
	double position = m_grabber_box.size().x() * 0.8f;
	if (use_lighting)
		glsafe(::glEnable(GL_LIGHTING));

	glsafe(::glColor4fv(render_color));
	glsafe(::glPushMatrix());
	glsafe(::glTranslated(m_grabber_box.center().x(), m_grabber_box.center().y(), m_grabber_box.center().z()));
	glsafe(::glRotated(90.0, 0.0, 1.0, 0.0));
	glsafe(::glTranslated(0.0, 0.0, position));
	::gluQuadricOrientation(m_quadric, GLU_OUTSIDE);
	::gluCylinder(m_quadric, 0.9 * radius, 0.0, height, 36, 1);
	::gluQuadricOrientation(m_quadric, GLU_INSIDE);
	::gluDisk(m_quadric, 0.0, 0.9 * radius, 36, 1);
	glsafe(::glPopMatrix());

	if (use_lighting)
		glsafe(::glDisable(GL_LIGHTING));
#endif
}
*/

void PartPlate::register_raycasters_for_picking(GLCanvas3D &canvas)
{
    for (int i = 0; i < e_at_count; ++i) {
        int id = picking_id_component(i);
		canvas.remove_raycasters_for_picking(SceneRaycaster::EType::Bed, id);
		canvas.add_raycaster_for_picking(SceneRaycaster::EType::Bed, id, *m_action_icon[i].mesh_raycaster);
	}	
}

int PartPlate::picking_id_component(int idx) const
{
	unsigned int id = PLATE_BASE_ID - this->m_plate_index * GRABBER_COUNT - idx;
	return id;
}

const BoundingBoxf3& PartPlate::color_bed_exclude_area(bool* valid)
{
	if (valid)
        *valid = false;
    m_cache_is_multi_color = false;

	m_color_bed_exclude_area = BoundingBoxf3();
    bool is_multi_color = get_potential_physical_extruders().size() > 1;
	if (!is_multi_color)
		return m_color_bed_exclude_area;

	const Preset& preset = Slic3r::GUI::wxGetApp().preset_bundle->printers.get_selected_preset();
	const ConfigOptionString* vec = static_cast<const ConfigOptionString*>(preset.config.option("color_bed_exclude_area"));
	if (!vec) 
		return m_color_bed_exclude_area;

	std::string area = vec->serialize();
    if (area.empty())
        return m_color_bed_exclude_area;
	size_t start = 0, end = area.find(',');
	float min_x = 10000, max_x = 0, min_y =10000, max_y = 0;
	auto parse_point_item = [&](bool is_end = false) {
		std::string part;
		if (!is_end) part = area.substr(start, end - start);
		else part = area.substr(start);
		size_t x_pos = part.find('x');
		float x = std::stof(part.substr(0, x_pos));
		min_x = min_x < x ? min_x : x;
		max_x = max_x > x ? max_x : x;
		float y = std::stof(part.substr(x_pos + 1));
		min_y = min_y < y ? min_y : y;
		max_y = max_y > y ? max_y : y;
	};
	while (end != std::string::npos) {
		parse_point_item();
		start = end + 1;
		end   = area.find(',', start);
	}
	parse_point_item(true);

	float offset_x = m_bounding_box.min.x();
    float offset_y = m_bounding_box.min.y();
    min_x += offset_x;
    max_x += offset_x;
    min_y += offset_y;
    max_y += offset_y;

	//double printable_height = build_volume.printable_height();
	m_color_bed_exclude_area.min = {min_x, min_y, 0};
    m_color_bed_exclude_area.max = {max_x, max_y, (float)m_height};
	
	if (valid)
		*valid = true;

	m_cache_is_multi_color = true;
	return m_color_bed_exclude_area;
}

const BoundingBoxf3& PartPlate::get_color_bed_exclude_area_cache(bool* valid) 
{
    if (valid != NULL)
        *valid = m_cache_is_multi_color;
    return m_color_bed_exclude_area;
}

void PartPlate::check_gcode_path_contain_in_bed()
{
	if (!m_gcode_result || m_gcode_result->moves.size() <= 0)
		return;

	auto compute_start = std::chrono::high_resolution_clock::now();

	const BuildVolume& bed_build_volume = wxGetApp().plater()->build_volume();

	m_gcode_paths_bounding_box = BoundingBoxf3();

	// extract approximate paths bounding box from result
	for (const GCodeProcessorResult::MoveVertex& move : m_gcode_result->moves) {
		if (move.type == EMoveType::Extrude && move.extrusion_role != erCustom && move.width != 0.0f && move.height != 0.0f) {
			m_gcode_paths_bounding_box.merge(move.position.cast<double>());
			//use convex_hull for toolpath outside check
			//pts.emplace_back(Point(scale_(move.position.x()), scale_(move.position.y())));
		}
	}

	// also merge the point on arc to bounding box
	for (const GCodeProcessorResult::MoveVertex& move : m_gcode_result->moves) {
		// continue if not arc path
		if (!move.is_arc_move_with_interpolation_points())
			continue;

		if (move.type == EMoveType::Extrude && move.width != 0.0f && move.height != 0.0f)
			for (int i = 0; i < move.interpolation_points.size(); i++) {
				m_gcode_paths_bounding_box.merge(move.interpolation_points[i].cast<double>());
				//use convex_hull for toolpath outside check
				//pts.emplace_back(Point(scale_(move.interpolation_points[i].x()), scale_(move.interpolation_points[i].y())));
			}
		//}
	}

	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(",paths_bounding_box {%1%, %2%}-{%3%, %4%}\n")
		% m_gcode_paths_bounding_box.min.x() % m_gcode_paths_bounding_box.min.y() % m_gcode_paths_bounding_box.max.x() % m_gcode_paths_bounding_box.max.y();

		//// if is cr30, gcode bounding box need calc inverse matrix, because it will effect collsion check between bed and toolpath
	 //   if (wxGetApp().preset_bundle->machine_is_belt()) {
	 //       Transform3d transform = Transform3d::Identity();
	 //       transform             = m_plater->get_current_canvas3D()->get_preview_extra_transform();

	 //       auto min  = transform * m_gcode_paths_bounding_box.min;
	 //       auto max  = transform * m_gcode_paths_bounding_box.max;
	 //       m_gcode_paths_bounding_box.reset();
	 //       m_gcode_paths_bounding_box.max = max;
	 //       m_gcode_paths_bounding_box.min = min;
	 //   }

	// use convex_hull for toolpath outside check
    bool contained_in_bed = bed_build_volume.all_paths_inside(*m_gcode_result, m_gcode_paths_bounding_box);

    if (contained_in_bed) {
        const std::vector<BoundingBoxf3>& exclude_bounding_box = get_exclude_areas();
        if (exclude_bounding_box.size() > 0) {

			// use convex_hull for toolpath outside check
            Points pts;
#if 0 
			for (const GCodeProcessorResult::MoveVertex& move : m_gcode_result->moves) {
                if (move.type == EMoveType::Extrude && move.extrusion_role != erCustom && move.width != 0.0f && move.height != 0.0f) {
                    // use convex_hull for toolpath outside check
                     pts.emplace_back(Point(scale_(move.position.x()), scale_(move.position.y())));
                }
            }

			for (const GCodeProcessorResult::MoveVertex& move : m_gcode_result->moves) {
                // continue if not arc path
                if (!move.is_arc_move_with_interpolation_points())
                    continue;

                if (move.type == EMoveType::Extrude && move.width != 0.0f && move.height != 0.0f)
                    for (int i = 0; i < move.interpolation_points.size(); i++) {
                        
                        // use convex_hull for toolpath outside check
                        pts.emplace_back(Point(scale_(move.interpolation_points[i].x()), scale_(move.interpolation_points[i].y())));
                    }
                //}
            }
#else
            for (const GCodeProcessorResult::MoveVertex& move : m_gcode_result->moves) {
                bool valid_extrude = (move.type == EMoveType::Extrude && move.width != 0.0f && move.height != 0.0f);
                if (valid_extrude && move.extrusion_role != erCustom) {
                    // use convex_hull for toolpath outside check
                    pts.emplace_back(Point(scale_(move.position.x()), scale_(move.position.y())));
                }

				// continue if not arc path
                if (!move.is_arc_move_with_interpolation_points())
                    continue;

                if (valid_extrude) {
                    for (int i = 0; i < move.interpolation_points.size(); i++) {
                        // use convex_hull for toolpath outside check
                        pts.emplace_back(Point(scale_(move.interpolation_points[i].x()), scale_(move.interpolation_points[i].y())));
                    }
                }
            }
#endif
		
            int             index;
            Slic3r::Polygon convex_hull_2d = Slic3r::Geometry::convex_hull(std::move(pts));
            for (index = 0; index < exclude_bounding_box.size(); index++) {
                Slic3r::Polygon p = exclude_bounding_box[index].polygon(true); // instance convex hull is scaled, so we need to scale here
                if (intersection({p}, {convex_hull_2d}).empty() == false) {
                    contained_in_bed = false;
                    break;
                }
            }
        }
    }

    m_gcode_result->toolpath_outside = !contained_in_bed;

    auto compute_end = std::chrono::high_resolution_clock::now();

	std::chrono::duration<double> elapsed = compute_end - compute_start;
	auto duration = std::chrono::duration_cast<std::chrono::microseconds>(elapsed);
	//std::cout << "Code execution time: " << elapsed.count() << " seconds, " << duration.count() << " micro seconds." << std::endl;
	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(":Code execution time:  %1%  micro seconds.") % duration.count();
}

std::vector<int> PartPlate::get_model_volume_extruders() const
{
	std::vector<int> plate_extruders;
	// if gcode.3mf file
	if (m_model->objects.empty()) {
		for (int i = 0; i < slice_filaments_info.size(); i++) {
			plate_extruders.push_back(slice_filaments_info[i].id + 1);
		}
		return plate_extruders;
	}

	for (int obj_idx = 0; obj_idx < m_model->objects.size(); obj_idx++) {
		if (!contain_instance_totally(obj_idx, 0))
			continue;

		ModelObject* mo = m_model->objects[obj_idx];
		for (ModelVolume* mv : mo->volumes) {
			if (!mv->is_model_part())
				continue;
			std::vector<int> volume_extruders = mv->get_extruders();
			plate_extruders.insert(plate_extruders.end(), volume_extruders.begin(), volume_extruders.end());
		}
	}

	std::sort(plate_extruders.begin(), plate_extruders.end());
	auto it_end = std::unique(plate_extruders.begin(), plate_extruders.end());
	plate_extruders.resize(std::distance(plate_extruders.begin(), it_end));
	return plate_extruders;
}

std::set<int> PartPlate::printable_object_indices() const
{
    std::set<int> objects;
    for (const auto& [object_id, instance_id] : obj_to_instance_set) {
        if (object_id < 0 || size_t(object_id) >= m_model->objects.size() || objects.count(object_id) != 0)
            continue;
        const ModelObject& object = *m_model->objects[size_t(object_id)];
        if (object.printable && instance_id >= 0 && size_t(instance_id) < object.instances.size() &&
            object.instances[size_t(instance_id)]->printable && contain_instance_totally(object_id, instance_id))
            objects.insert(object_id);
    }
    return objects;
}

std::vector<int> PartPlate::get_extruders(bool conside_custom_gcode, bool printable_instances_only) const
{
	std::vector<int> plate_extruders;
	// if gcode.3mf file
	if (m_model->objects.empty()) {
		for (int i = 0; i < slice_filaments_info.size(); i++) {
			plate_extruders.push_back(slice_filaments_info[i].id + 1);
		}
		return plate_extruders;
	}

	// if 3mf file
	const DynamicPrintConfig& glb_config = wxGetApp().preset_bundle->prints.get_edited_preset().config;
	int glb_support_intf_extr = glb_config.opt_int("support_interface_filament");
	int glb_support_extr = glb_config.opt_int("support_filament");
	bool glb_support = glb_config.opt_bool("enable_support");
    glb_support |= glb_config.opt_int("raft_layers") > 0;
    double max_model_height = 0.0;
    const auto printable_objects = printable_instances_only ? printable_object_indices() : std::set<int>{};
    if (printable_instances_only && printable_objects.empty())
        return plate_extruders;

	for (int obj_idx = 0; obj_idx < m_model->objects.size(); obj_idx++) {
		if (printable_instances_only ? printable_objects.count(obj_idx) == 0 : !contain_instance_totally(obj_idx, 0))
			continue;

		ModelObject* mo = m_model->objects[obj_idx];
        if (mo->instances.empty() || (!printable_instances_only && !mo->instances.front()->printable))
            continue;
        BoundingBoxf3 bbox = mo->bounding_box_exact();
        max_model_height = std::max(max_model_height, bbox.size().z());
        append_object_body_extruders(plate_extruders, *mo, glb_config,
                                     wxGetApp().preset_bundle->texture_mapping);

        if (printable_instances_only) {
            append_support_extruders(plate_extruders, {&glb_config, &mo->config.get()});
            continue;
        }

		bool obj_support = false;
		const ConfigOption* obj_support_opt = mo->config.option("enable_support");
        const ConfigOption *obj_raft_opt    = mo->config.option("raft_layers");
		if (obj_support_opt != nullptr || obj_raft_opt != nullptr) {
            if (obj_support_opt != nullptr)
				obj_support = obj_support_opt->getBool();
            if (obj_raft_opt != nullptr)
				obj_support |= obj_raft_opt->getInt() > 0;
        }
		else
			obj_support = glb_support;

		if (!obj_support)
			continue;

		int obj_support_intf_extr = 0;
		const ConfigOption* support_intf_extr_opt = mo->config.option("support_interface_filament");
		if (support_intf_extr_opt != nullptr)
			obj_support_intf_extr = support_intf_extr_opt->getInt();
		if (obj_support_intf_extr != 0)
			plate_extruders.push_back(obj_support_intf_extr);
		else if (glb_support_intf_extr != 0)
			plate_extruders.push_back(glb_support_intf_extr);

		int obj_support_extr = 0;
		const ConfigOption* support_extr_opt = mo->config.option("support_filament");
		if (support_extr_opt != nullptr)
			obj_support_extr = support_extr_opt->getInt();
		if (obj_support_extr != 0)
			plate_extruders.push_back(obj_support_extr);
		else if (glb_support_extr != 0)
			plate_extruders.push_back(glb_support_extr);
	}

	if (conside_custom_gcode) {
		//BBS
        const PresetBundle *bundle = wxGetApp().preset_bundle;
        const int nums_extruders = int(structured_tool_filaments_count(
            bundle, bundle != nullptr ? bundle->filament_presets.size() : 0));
        if (nums_extruders > 0) {
			if (m_model->plates_custom_gcodes.find(m_plate_index) != m_model->plates_custom_gcodes.end()) {
				for (auto item : m_model->plates_custom_gcodes.at(m_plate_index).gcodes) {
					if (item.type == CustomGCode::Type::ToolChange &&
                        item.extruder > 0 &&
                        item.extruder <= nums_extruders &&
                        item.print_z <= max_model_height + 1e-6)
						plate_extruders.push_back(item.extruder);
				}
			}
		}
	}

	std::sort(plate_extruders.begin(), plate_extruders.end());
	auto it_end = std::unique(plate_extruders.begin(), plate_extruders.end());
	plate_extruders.resize(std::distance(plate_extruders.begin(), it_end));
	return plate_extruders;
}

std::vector<int> PartPlate::get_potential_physical_extruders(bool conside_custom_gcode) const
{
    return potential_physical_extruders_from_runtime_ids(
        get_extruders(conside_custom_gcode), m_model->objects.empty());
}

std::vector<int> PartPlate::get_potential_physical_extruders_without_support(
    bool conside_custom_gcode) const
{
    return potential_physical_extruders_from_runtime_ids(
        get_extruders_without_support(conside_custom_gcode), m_model->objects.empty());
}

std::vector<int> PartPlate::get_extruders_under_cli(bool conside_custom_gcode, DynamicPrintConfig& full_config) const
{
    std::vector<int> plate_extruders;
    const TextureMappingManager texture_snapshot = texture_mapping_snapshot_from_config(full_config);

    // if 3mf file
    int glb_support_intf_extr = full_config.opt_int("support_interface_filament");
    int glb_support_extr = full_config.opt_int("support_filament");
    bool glb_support = full_config.opt_bool("enable_support");
    glb_support |= full_config.opt_int("raft_layers") > 0;

    for (std::set<std::pair<int, int>>::iterator it = obj_to_instance_set.begin(); it != obj_to_instance_set.end(); ++it)
    {
        int obj_id = it->first;
        int instance_id = it->second;

        if ((obj_id >= 0) && (obj_id < m_model->objects.size()))
        {
            ModelObject* object = m_model->objects[obj_id];
            ModelInstance* instance = object->instances[instance_id];

            if (!instance->printable)
                continue;

            append_object_body_extruders(plate_extruders, *object, full_config, texture_snapshot);

            bool obj_support = false;
            const ConfigOption* obj_support_opt = object->config.option("enable_support");
            const ConfigOption *obj_raft_opt    = object->config.option("raft_layers");
            if (obj_support_opt != nullptr || obj_raft_opt != nullptr) {
                if (obj_support_opt != nullptr)
                    obj_support = obj_support_opt->getBool();
                if (obj_raft_opt != nullptr)
                    obj_support |= obj_raft_opt->getInt() > 0;
            }
            else
                obj_support = glb_support;

            if (!obj_support)
                continue;

            int obj_support_intf_extr = 0;
            const ConfigOption* support_intf_extr_opt = object->config.option("support_interface_filament");
            if (support_intf_extr_opt != nullptr)
                obj_support_intf_extr = support_intf_extr_opt->getInt();
            if (obj_support_intf_extr != 0)
                plate_extruders.push_back(obj_support_intf_extr);
            else if (glb_support_intf_extr != 0)
                plate_extruders.push_back(glb_support_intf_extr);

            int obj_support_extr = 0;
            const ConfigOption* support_extr_opt = object->config.option("support_filament");
            if (support_extr_opt != nullptr)
                obj_support_extr = support_extr_opt->getInt();
            if (obj_support_extr != 0)
                plate_extruders.push_back(obj_support_extr);
            else if (glb_support_extr != 0)
                plate_extruders.push_back(glb_support_extr);
        }
    }

    if (conside_custom_gcode) {
        //BBS
        const int nums_extruders =
            int(structured_tool_filaments_count(full_config));
        if (nums_extruders > 0) {
            if (m_model->plates_custom_gcodes.find(m_plate_index) != m_model->plates_custom_gcodes.end()) {
                for (auto item : m_model->plates_custom_gcodes.at(m_plate_index).gcodes) {
                    if (item.type == CustomGCode::Type::ToolChange &&
                        item.extruder > 0 &&
                        item.extruder <= nums_extruders)
                        plate_extruders.push_back(item.extruder);
                }
            }
        }
    }

    std::sort(plate_extruders.begin(), plate_extruders.end());
    auto it_end = std::unique(plate_extruders.begin(), plate_extruders.end());
    plate_extruders.resize(std::distance(plate_extruders.begin(), it_end));
    return plate_extruders;
}

std::vector<int> PartPlate::get_extruders_without_support(bool conside_custom_gcode) const
{
	std::vector<int> plate_extruders;
	// if gcode.3mf file
	if (m_model->objects.empty()) {
		for (int i = 0; i < slice_filaments_info.size(); i++) {
			plate_extruders.push_back(slice_filaments_info[i].id + 1);
		}
		return plate_extruders;
	}

	// if 3mf file
	const DynamicPrintConfig& glb_config = wxGetApp().preset_bundle->prints.get_edited_preset().config;

	for (int obj_idx = 0; obj_idx < m_model->objects.size(); obj_idx++) {
		if (!contain_instance_totally(obj_idx, 0))
			continue;

		ModelObject* mo = m_model->objects[obj_idx];
        if (mo->instances.empty() || !mo->instances.front()->printable)
            continue;
        append_object_body_extruders(plate_extruders, *mo, glb_config,
                                     wxGetApp().preset_bundle->texture_mapping);
	}

	if (conside_custom_gcode) {
		//BBS
        const PresetBundle *bundle = wxGetApp().preset_bundle;
        const int nums_extruders = int(structured_tool_filaments_count(
            bundle, bundle != nullptr ? bundle->filament_presets.size() : 0));
        if (nums_extruders > 0) {
			if (m_model->plates_custom_gcodes.find(m_plate_index) != m_model->plates_custom_gcodes.end()) {
				for (auto item : m_model->plates_custom_gcodes.at(m_plate_index).gcodes) {
					if (item.type == CustomGCode::Type::ToolChange &&
                        item.extruder > 0 &&
                        item.extruder <= nums_extruders)
						plate_extruders.push_back(item.extruder);
				}
			}
		}
	}

	std::sort(plate_extruders.begin(), plate_extruders.end());
	auto it_end = std::unique(plate_extruders.begin(), plate_extruders.end());
	plate_extruders.resize(std::distance(plate_extruders.begin(), it_end));
	return plate_extruders;
}

std::vector<int> PartPlate::get_filament_constraint_model_extruders() const
{
    std::vector<int> extruders;
    const auto* bundle = wxGetApp().preset_bundle;
    if (m_model == nullptr || bundle == nullptr)
        return extruders;
    const DynamicPrintConfig& global = bundle->prints.get_edited_preset().config;
    for (const int object_id : printable_object_indices()) {
        const ModelObject* object = m_model->objects[size_t(object_id)];
        for (const ModelVolume* volume : object->volumes) {
            if (!volume->is_model_part() && !volume->is_modifier())
                continue;
            const auto volume_extruders = volume->get_extruders();
            extruders.insert(extruders.end(), volume_extruders.begin(), volume_extruders.end());
            append_role_extruders(extruders, {&global, &object->config.get(), &volume->config.get()});
        }
        for (const auto& range : object->layer_config_ranges) {
            if (const auto* extruder = range.second.get().option<ConfigOptionInt>("extruder"))
                if (extruder->value > 0)
                    extruders.emplace_back(extruder->value);
            append_role_extruders(extruders, {&global, &object->config.get(), &range.second.get()});
        }
    }
    std::sort(extruders.begin(), extruders.end());
    extruders.erase(std::unique(extruders.begin(), extruders.end()), extruders.end());
    return extruders;
}

std::vector<int> PartPlate::get_used_extruders()
{
	std::vector<int> used_extruders;
	// if gcode.3mf file
	if (m_model->objects.empty()) {
		for (int i = 0; i < slice_filaments_info.size(); i++) {
			used_extruders.push_back(slice_filaments_info[i].id + 1);
		}
		return used_extruders;
	}

	GCodeProcessorResult* result = get_slice_result();
	if (!result)
		return used_extruders;

	std::set<int> used_extruders_set;
	PrintEstimatedStatistics& ps = result->print_statistics;
	for (const auto& item : ps.total_volumes_per_extruder)
		used_extruders_set.emplace(item.first + 1);

	return std::vector(used_extruders_set.begin(), used_extruders_set.end());
}

WipeTowerPreview PartPlate::estimate_wipe_tower_preview(const DynamicPrintConfig& config, int plate_extruder_size, bool use_global_objects) const
{
    return wipe_tower_preview_input(config, plate_extruder_size, use_global_objects).estimate();
}

static bool tower_shape_matches(const DynamicPrintConfig& current, const DynamicPrintConfig& sliced, bool allow_rotation)
{
    // Inactive plates may keep valid results until their next background apply.
    // Compare shape inputs, not backend-derived values such as retraction overrides.
    static const std::set<std::string> shape_keys {
        "printer_model", "printer_variant", "printable_area", "bed_exclude_area", "nozzle_diameter",
        "enable_prime_tower", "single_extruder_multi_material", "purge_in_prime_tower",
        "prime_volume", "timelapse_type", "single_color_time_flush_tower", "time_flush_interval", "time_flush_gcode",
        "layer_height", "initial_layer_print_height",
        "filament_diameter", "filament_flow_ratio", "filament_shrink", "filament_shrinkage_compensation_z",
        "filament_minimal_purge_on_wipe_tower", "filament_adhesiveness_category", "filament_type",
        "filament_map", "multi_nozzle_diameter_mode", "filament_is_support", "filament_soluble",
        "filament_ids",
        "line_width", "outer_wall_line_width", "print_flow_ratio", "min_layer_height", "max_layer_height",
        "single_extruder_multi_material_priming", "first_layer_sequence_choice", "other_layers_sequence_choice",
        "max_bridge_length", "filament_pre_flush_volume",
        "filament_pre_flush_tower_time",
        "filament_pre_flush_tower_volume",
        "filament_ramming_parameters", "enable_filament_ramming", "wiping_volumes_extruders",
        "print_sequence", "first_layer_print_sequence", "other_layers_print_sequence", "other_layers_print_sequence_nums",
        "bottom_fill_flush_layers", "top_fill_flush_layers", "enable_mixed_color_sublayer", "mixed_filament_definitions"
    };
    for (const auto& key : current.keys()) {
        // Positions are applied when loading the mesh; other plates' positions do not change its shape.
        if (key == "wipe_tower_x" || key == "wipe_tower_y" || (allow_rotation && key == "wipe_tower_rotation_angle"))
            continue;
        if (shape_keys.count(key) == 0 && !boost::starts_with(key, "prime_tower_") &&
            !boost::starts_with(key, "wipe_tower_") && !boost::starts_with(key, "filament_wipe_tower_") &&
            !boost::starts_with(key, "flush_"))
            continue;
        const ConfigOption* old_option = sliced.option(key);
        if (old_option == nullptr || *old_option != *current.option(key))
            return false;
    }
    return true;
}

bool PartPlate::can_reuse_wipe_tower_preview(const DynamicPrintConfig& current) const
{
    return is_slice_result_valid() && m_print && m_print->is_step_done(psWipeTower) &&
        tower_shape_matches(current, m_print->full_print_config(), false);
}

bool PartPlate::can_keep_native_tower_preview(const DynamicPrintConfig& current) const
{
    // Applying a position edit invalidates the toolpath without rebuilding the tower.
    if (!m_native_tower_timestamp || !m_print || m_apply_invalid)
        return false;
    const auto step = m_print->step_state_with_timestamp(psWipeTower);
    return step.state == PrintStateBase::DONE && step.timestamp == m_native_tower_timestamp &&
        tower_shape_matches(current, m_print->full_print_config(), false);
}

bool PartPlate::discard_stale_native_tower_preview()
{
    if (!m_native_tower_timestamp ||
        (m_print && m_print->step_state_with_timestamp(psWipeTower).timestamp == m_native_tower_timestamp))
        return false;
    m_native_tower_timestamp = 0;
    return true;
}

std::shared_ptr<const WipeTowerPreview> PartPlate::outside_bed_tower_preview(const DynamicPrintConfig& current) const
{
    auto preview = m_print ? m_print->outside_bed_tower_preview() : nullptr;
    return preview && tower_shape_matches(current, m_print->full_print_config(), true) ? preview : nullptr;
}

WipeTowerPreviewInput PartPlate::wipe_tower_preview_input(const DynamicPrintConfig& config, int plate_extruder_size, bool use_global_objects) const
{
    DynamicPrintConfig merged = config;
    merged.apply(m_config);
    PrintConfig print_config;
    print_config.apply(merged, true);
    double layer_height = merged.opt_float("layer_height");
    double max_height = 0.;
    double max_layer_height = layer_height;
    const bool multi_diameter = is_multi_diameter_execution_candidate(print_config);
    bool simple_stack = multi_diameter;
    std::vector<const ModelInstance*> stack_candidates;
    const size_t num_physical = print_config.filament_diameter.size();
    auto colors = print_config.filament_colour.values;
    colors.resize(num_physical, "#26A69A");
    MixedFilamentManager mixed;
    mixed.load_custom_entries(print_config.mixed_filament_definitions.value, colors);
    TextureMappingManager texture;
    texture.load_definitions(print_config.texture_mapping_definitions.value, texture_mapping_id_context(num_physical, mixed));
    std::map<unsigned int, double> physical_max_z;
    auto include_layer_height = [&layer_height, &max_layer_height](double height) {
        if (std::isfinite(height) && height > EPSILON) {
            layer_height = std::min(layer_height, height);
            max_layer_height = std::max(max_layer_height, height);
        }
    };
    include_layer_height(print_config.initial_layer_print_height.value);
    for (size_t obj_idx = 0; obj_idx < m_model->objects.size(); ++obj_idx) {
        const ModelObject* object = m_model->objects[obj_idx];
        bool on_plate = false;
        double object_height = 0.;
        for (size_t inst_idx = 0; inst_idx < object->instances.size(); ++inst_idx) {
            const ModelInstance* instance = object->instances[inst_idx];
            // is_printable() includes the active plate's print_volume_state. For a
            // per-plate preview, test containment against the plate being estimated.
            const bool printable = use_global_objects ? instance->is_printable() :
                object->printable && instance->printable && contain_instance_totally(int(obj_idx), int(inst_idx));
            if (!printable)
                continue;
            const double max_z = object->instances.size() == 1 ? object->bounding_box_exact().max.z() :
                                                                 object->instance_bounding_box(inst_idx).max.z();
            object_height = std::max(object_height, max_z - m_origin.z());
            if (simple_stack) stack_candidates.push_back(instance);
            on_plate = true;
        }
        if (!on_plate)
            continue;
        max_height = std::max(max_height, object_height);
        // Bound each physical filament by the objects that actually use it.
        // Painting, modifiers and supports conservatively use the full object
        // height; a taller object in another color must not extend this one.
        auto object_ids = collect_object_body_runtime_filaments(*object, merged, texture);
        const auto effective_option = [&](const char* key) {
            const ConfigOption* option = object->config.option(key);
            return option ? option : static_cast<const ConfigBase&>(merged).option(key);
        };
        const auto* support = effective_option("enable_support");
        const auto* raft_layers = effective_option("raft_layers");
        const auto* enforced = effective_option("enforce_support_layers");
        if ((support && support->getBool()) || (raft_layers && raft_layers->getInt() > 0) ||
            (multi_diameter && enforced && enforced->getInt() > 0)) {
            simple_stack = false;
            for (const char* key : {"support_filament", "support_interface_filament"})
                if (const auto* option = effective_option(key); option && option->getInt() > 0)
                    object_ids.push_back(unsigned(option->getInt()));
        }
        for (unsigned int id : resolve_runtime_filament_candidates(object_ids, num_physical, mixed, texture).physical_ids_1based)
            physical_max_z[id] = std::max(physical_max_z[id], object_height);
        if (const auto* option = object->config.option("layer_height"))
            include_layer_height(option->getFloat());
        for (const auto& range : object->layer_config_ranges)
            if (const auto* option = range.second.option("layer_height"))
                include_layer_height(option->getFloat());
        const auto& profile = object->layer_height_profile.get();
        for (size_t i = 1; i < profile.size(); i += 2)
            include_layer_height(profile[i]);
    }
    auto ids = m_plater != nullptr ? get_extruders(true) : get_extruders_under_cli(true, merged);
    std::vector<unsigned int> logical_ids;
    for (int id : ids)
        if (id > 0)
            logical_ids.push_back(unsigned(id));
    auto physical_ids = resolve_runtime_filament_candidates(logical_ids, num_physical, mixed, texture).physical_ids_1based;
    if (multi_diameter && !use_global_objects && (plate_extruder_size == 0 || size_t(plate_extruder_size) == physical_ids.size())) {
        // Keep explicit support/raft roles from the merged plate settings, including forced support layers.
        for (const auto& item : physical_max_z) physical_ids.push_back(item.first);
        sort_remove_duplicates(physical_ids);
        plate_extruder_size = int(physical_ids.size());
    }
    if (plate_extruder_size == 0)
        plate_extruder_size = int(physical_ids.size());
    else if (size_t(plate_extruder_size) != physical_ids.size())
        physical_ids.clear(); // A new plate may need to reserve tools from other plates.
    bool custom_toolchanges = false;
    for (const auto& [plate_id, custom] : m_model->plates_custom_gcodes)
        if (use_global_objects || plate_id == m_plate_index)
            for (const auto& item : custom.gcodes)
                custom_toolchanges |= item.type == CustomGCode::Type::ToolChange;
    if (!simple_stack) stack_candidates.clear();
    WipeTowerPreviewInput input{std::move(print_config), size_t(std::max(0, plate_extruder_size)),
                                layer_height, max_height, std::move(physical_ids)};
    input.prepare_for_plate(merged, physical_max_z, max_layer_height, custom_toolchanges, stack_candidates);
    input.set_mixed_sublayer_groups(merged, mixed, logical_ids);
    return input;
}

arrangement::ArrangePolygon PartPlate::estimate_wipe_tower_polygon(const DynamicPrintConfig& config, int plate_index, int plate_extruder_size, bool use_global_objects) const
{
    return prepare_wipe_tower_polygon(config, plate_index, plate_extruder_size, use_global_objects)();
}

std::function<arrangement::ArrangePolygon()> PartPlate::prepare_wipe_tower_polygon(
    const DynamicPrintConfig& config, int plate_index, int plate_extruder_size, bool use_global_objects) const
{
    auto input = wipe_tower_preview_input(config, plate_extruder_size, use_global_objects);
    const Vec2d position(config.option<ConfigOptionFloats>("wipe_tower_x")->get_at(plate_index),
                         config.option<ConfigOptionFloats>("wipe_tower_y")->get_at(plate_index));
    DynamicPrintConfig merged = config;
    merged.apply(m_config);
    auto sliced = use_global_objects ? nullptr : outside_bed_tower_preview(merged);
    if (!sliced && !use_global_objects && can_reuse_wipe_tower_preview(merged))
        sliced = m_print->sliced_execution_tower_preview();
    return [input = std::move(input), sliced, position, plate_index] {
        arrangement::ArrangePolygon polygon;
        const double angle = input.config.wipe_tower_rotation_angle.value;
        polygon.poly.contour = sliced ? sliced->footprint(angle, position) : input.estimate().footprint(angle, position);
        polygon.bed_idx = plate_index;
        polygon.setter = nullptr;
        polygon.translation = {0, 0};
        polygon.name = "WipeTower";
        polygon.is_virt_object = true;
        polygon.is_wipe_tower = true;
        return polygon;
    };
}

bool PartPlate::operator<(PartPlate& plate) const
{
	int index = plate.get_index();
	return (this->m_plate_index < index);
}

//set the plate's index
void PartPlate::set_index(int index)
{
	m_plate_index = index;
	if(m_print != nullptr)
		m_print->set_plate_index(index);
}

void PartPlate::clear(bool clear_sliced_result)
{
	obj_to_instance_set.clear();
	instance_outside_set.clear();
	if (clear_sliced_result) {
		m_native_tower_timestamp = 0;
		m_ready_for_slice = true;
		update_slice_result_valid_state(false);
	}
	m_name_texture.reset();
	m_name_texture_dark.reset();
}

/* size and position related functions*/
//set position and size
void PartPlate::set_pos_and_size(Vec3d& origin, int width, int depth, int height, bool with_instance_move, bool do_clear)
{
	bool size_changed = false; //size changed means the machine changed
	bool pos_changed = false;

	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": plate_id %1%, before, origin {%2%,%3%,%4%}, plate_width %5%, plate_depth %6%, plate_height %7%")\
		% m_plate_index % m_origin.x() % m_origin.y() % m_origin.z() % m_width % m_depth % m_height;
	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": with_instance_move %1%, after, origin {%2%,%3%,%4%}, plate_width %5%, plate_depth %6%, plate_height %7%")\
		% with_instance_move % origin.x() % origin.y() % origin.z() % width % depth % height;
	size_changed = ((width != m_width) || (depth != m_depth) || (height != m_height));
	pos_changed = (m_origin != origin);

	if ((!size_changed) && (!pos_changed))
	{
		//size and position the same with before, just return
		return;
	}

	if (with_instance_move && m_model)
	{
		for (std::set<std::pair<int, int>>::iterator it = obj_to_instance_set.begin(); it != obj_to_instance_set.end(); ++it) {
			int obj_id = it->first;
			int instance_id = it->second;
			ModelObject* object = m_model->objects[obj_id];
			ModelInstance* instance = object->instances[instance_id];

			//move this instance into the new plate's same position
			Vec3d offset = instance->get_transformation().get_offset();
			int off_x, off_y;

			if (size_changed)
			{
				//change position due to the bed size changes
				//off_x = (width - m_width) * m_plate_index + (width - m_width) / 2;
				//off_y = (depth - m_depth) * m_plate_index + (depth - m_depth) / 2;
				off_x = origin.x() - m_origin.x() + (width - m_width) / 2;
				off_y = origin.y() - m_origin.y() + (depth - m_depth) / 2;
			}
			else
			{
				//change position due to the plate moves
				off_x = origin.x() - m_origin.x();
				off_y = origin.y() - m_origin.y();
			}
			offset.x() = offset.x() + off_x;
			offset.y() = offset.y() + off_y;

			BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": object %1%, instance %2%, moved {%3%,%4%} to {%5%, %6%}")\
				% obj_id % instance_id % off_x % off_y % offset.x() % offset.y();

			instance->set_offset(offset);
			object->invalidate_bounding_box();
		}
	}
	else if (do_clear)
	{
		clear();
	}

    if (m_print)
        m_print->set_plate_origin(origin);

	m_origin = origin;
	m_width = width;
	m_depth = depth;
	m_height = height;

	return;
}

//get the plate's center point origin
Vec3d PartPlate::get_center_origin()
{
	Vec3d origin;

	origin(0) = (m_bounding_box.min(0) + m_bounding_box.max(0)) / 2;//m_origin.x() + m_width / 2;
	origin(1) = (m_bounding_box.min(1) + m_bounding_box.max(1)) / 2; //m_origin.y() + m_depth / 2;
	origin(2) = m_origin.z();

	return origin;
}

void PartPlate::generate_plate_name_texture()
{
    if (!m_partplate_list || !m_partplate_list->m_plater || !wxGetApp().preset_bundle)
        return;

    // generate m_name_texture texture from m_name with generate_from_text_string
    m_name_texture.reset();
	m_name_texture_dark.reset();
    m_plate_name_icon.reset();
    auto bed_ext = get_extents(m_shape);
    auto factor  = bed_ext.size()(1) / 200.0;
    if (wxGetApp().preset_bundle->machine_is_belt())
        factor = 1.0f;
	wxCoord   h        = int(factor * 16);
	int prew = bed_ext[3](0);
    if (!m_name.empty()){
        auto     text = from_u8(m_name);
        auto*    font = &Label::Head_32;
        if (!m_name_texture.generate_from_text_string(text.ToUTF8().data(), *font, *wxBLACK, {125, 125, 130, 0xff}))
            BOOST_LOG_TRIVIAL(error) << "PartPlate::generate_plate_name_texture(): generate_from_text_string() failed";
        if (!m_name_texture_dark.generate_from_text_string(text.ToUTF8().data(), *font, *wxBLACK, {0xB2, 0xBA, 0xC6, 0xff}))
            BOOST_LOG_TRIVIAL(error) << "PartPlate::generate_plate_name_texture(): generate_from_text_string() failed";

        ExPolygon poly;
        float     offset_x = 1;
        wxCoord   w        = int(factor * (m_name_texture.get_width() * 16) / m_name_texture.get_height());
        Vec2d p   = bed_ext[3] + Vec2d(0, PARTPLATE_TEXT_OFFSET_Y + h * m_name_texture.m_original_height / m_name_texture.get_height());
        poly.contour.append({scale_(p(0) + offset_x), scale_(p(1) - h)});
        poly.contour.append({scale_(p(0) + w - offset_x), scale_(p(1) - h)});
        poly.contour.append({scale_(p(0) + w - offset_x), scale_(p(1))});
        poly.contour.append({scale_(p(0) + offset_x), scale_(p(1))});
        if (!init_model_from_poly(m_plate_name_icon, poly, GROUND_Z))
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << "Unable to generate geometry buffers for icons\n";

        w  = int(factor * (m_name_texture.get_original_width() * 16) / m_name_texture.get_height());
		prew  += w + 1;
	}

	prew = calc_vertex_for_plate_name_edit_icon(prew, m_action_icon[e_at_edit]);
    //calc_vertex_for_name_background(prew, h, m_left_top);

	auto canvas = this->m_partplate_list->m_plater->get_view3D_canvas3D();
    canvas->remove_raycasters_for_picking(SceneRaycaster::EType::Bed, picking_id_component(e_at_edit));
    canvas->add_raycaster_for_picking(SceneRaycaster::EType::Bed, picking_id_component(e_at_edit), *m_action_icon[e_at_edit].mesh_raycaster);
}

void PartPlate::set_plate_name(const std::string& name) 
{ 
	// fix:[16411] Limit plate name to 20 characters
	std::string truncated_name = name;
	wxString wx_name = from_u8(name);
	if (wx_name.Length() > 20) {
		wx_name = wx_name.Left(20);
		truncated_name = wx_name.ToUTF8().data();
	}

	// compare if name equal to m_name, case sensitive
    if (boost::equals(m_name, truncated_name))
        return;

	m_name = truncated_name;
    if (m_print != nullptr)
        m_print->set_plate_name(truncated_name);

	generate_plate_name_texture();
}

//get the print's object, result and index
void PartPlate::get_print(PrintBase** print, GCodeResult** result, int* index)
{
	if (print && (printer_technology == PrinterTechnology::ptFFF))
		*print = m_print;

	if (result)
		*result = m_gcode_result;

	if (index)
		*index = m_print_index;

	return;
}

//set the print object, result and it's index
void PartPlate::set_print(PrintBase* print, GCodeResult* result, int index)
{
	if (printer_technology == PrinterTechnology::ptFFF)
		m_print = static_cast<Print*>(print);
	//todo, for other printers

	m_gcode_result = result;
	if (index >= 0)
		m_print_index = index;

	m_print->set_plate_origin(m_origin);

	return;
}


std::string PartPlate::get_ai_recommend_id()
{
    std::string id;
    uint64_t latest = 0;
    for (const auto& instance : obj_to_instance_set) {
        const int object_index = instance.first, instance_index = instance.second;
        if (object_index < 0 || object_index >= int(m_model->objects.size())) continue;
        const auto* object = m_model->objects[object_index];
        if (!object->printable || instance_index < 0 || instance_index >= int(object->instances.size()) ||
            !object->instances[instance_index]->printable || instance_outside_set.count(instance)) continue;
        for (const auto& [key, value] : object->ai_recommendation.values) {
            if (value.apply_seq >= latest) { latest = value.apply_seq; id = value.recommend_id; }
        }
    }
    return id;
}

AIRecommendationMetrics PartPlate::capture_ai_recommendation_metrics(const Model& model) const
{
    AIRecommendationMetrics result;
    try {
        if (!m_print) { result.unknown = true; return result; }
        if (std::none_of(model.objects.begin(), model.objects.end(), [](const ModelObject* object) {
                return !object->ai_recommendation.values.empty(); })) return result;
        // Multiple instances/PrintObjects of one logical object count each key once.
        std::map<size_t, std::vector<const PrintObject*>> objects;
        for (const auto* printed : m_print->objects())
            if (!printed->instances().empty()) objects[printed->model_object()->id().id].push_back(printed);
        for (const auto& object_entry : objects) {
            const auto& id              = object_entry.first;
            const auto& printed_objects = object_entry.second;
            const auto found = std::find_if(model.objects.begin(), model.objects.end(),
                [id](const ModelObject* object) { return object->id().id == id; });
            if (found == model.objects.end()) { result.unknown = true; continue; }
            const auto& object = **found;
            const auto& baseline = object.ai_recommendation;
            // V1 does not infer attribution through topology changes or modifier/range overrides.
            const bool topology_known = !baseline.incomplete && baseline.volume_ids == object.ai_recommendation_volume_ids() &&
                object.volumes.size() == 1 && object.volumes.front()->is_model_part() && object.layer_config_ranges.empty();
            for (const auto& value_entry : baseline.values) {
                const auto& key   = value_entry.first;
                const auto& value = value_entry.second;
                bool comparable = topology_known, matches = true;
                if (key == "layer_height" && !object.layer_height_profile.empty()) comparable = false;
                auto compare = [&](const ConfigOption* option) {
                    const auto comparison = compare_ai_recommendation_option(value, option);
                    if (comparison == AIRecommendationComparison::Unknown) comparable = false;
                    matches = matches && comparison == AIRecommendationComparison::Equal;
                };
                for (const auto* printed : printed_objects) {
                    if (const auto* option = printed->config().option(key)) compare(option);
                    else if (m_print->default_region_config().option(key)) {
                        const auto regions = printed->all_regions();
                        if (regions.empty()) comparable = false;
                        for (const auto& region : regions) compare(region.get().config().option(key));
                    } else comparable = false; // V1 compares only effective object/region parameters.
                }
                result.observe(value, comparable, matches);
            }
        }
    } catch (...) {
        result.unknown = true;
        BOOST_LOG_TRIVIAL(warning) << "[AIRecommendation] slice metrics unavailable";
    }
    return result;
}

void PartPlate::bind_ai_recommendation_file(const AIRecommendationMetrics& metrics, const std::string& path)
{
    m_ai_file_metrics = metrics;
    m_ai_metrics_path.clear();
    try {
        const auto file = std::filesystem::u8path(path);
        if (path.empty() || !std::filesystem::is_regular_file(file)) return;
        m_ai_metrics_size = std::filesystem::file_size(file);
        m_ai_metrics_mtime = std::filesystem::last_write_time(file).time_since_epoch().count();
        m_ai_metrics_path = path;
    } catch (...) { m_ai_file_metrics.unknown = true; }
}

void PartPlate::finish_ai_recommendation_slice(bool success)
{
    if (m_ai_metrics_pending && success)
        bind_ai_recommendation_file(m_ai_pending_metrics, get_tmp_gcode_path());
    m_ai_metrics_pending = false;
}

bool PartPlate::ai_recommendation_file_matches(const std::string& path) const
{
    try {
        const auto file = std::filesystem::u8path(path);
        return !m_ai_metrics_path.empty() && path == m_ai_metrics_path &&
            std::filesystem::is_regular_file(file) && std::filesystem::file_size(file) == m_ai_metrics_size &&
            std::filesystem::last_write_time(file).time_since_epoch().count() == m_ai_metrics_mtime;
    } catch (...) { return false; }
}

AIRecommendationMetrics PartPlate::ai_recommendation_metrics_for_file(const std::string& path) const
{
    if (ai_recommendation_file_matches(path)) return m_ai_file_metrics;
    // Do not use today's live recommendation to attribute a file with no known snapshot.
    AIRecommendationMetrics result;
    result.unknown = true;
    return result;
}

std::string PartPlate::get_gcode_filename()
{
	if (is_slice_result_valid() && get_slice_result()) {
		return m_gcode_result->filename;
	}
	return "";
}

bool PartPlate::is_valid_gcode_file()
{
	if (get_gcode_filename().empty())
		return false;
	boost::filesystem::path gcode_file(m_gcode_result->filename);
	if (!boost::filesystem::exists(gcode_file)) {
		BOOST_LOG_TRIVIAL(info) << "invalid gcode file, file is missing, file = " << m_gcode_result->filename;
		return false;
	}
	return true;
}

ModelObjectPtrs PartPlate::get_objects_on_this_plate() {
    ModelObjectPtrs objects_ptr;
    int obj_id;
    for (auto it = obj_to_instance_set.begin(); it != obj_to_instance_set.end(); it++) {
        obj_id = it->first;
        objects_ptr.push_back(m_model->objects[obj_id]);
    }
    return objects_ptr;
}

ModelInstance* PartPlate::get_instance(int obj_id, int instance_id)
{
	if (!contain_instance(obj_id, instance_id))
		return nullptr;
	else
		return m_model->objects[obj_id]->instances[instance_id];
}

/* instance related operations*/
//judge whether instance is bound in plate or not
bool PartPlate::contain_instance(int obj_id, int instance_id)
{
	bool result = false;
	std::set<std::pair<int, int>>::iterator it;

	it = obj_to_instance_set.find(std::pair(obj_id, instance_id));
	if (it != obj_to_instance_set.end()) {
		result = true;
	}

	return result;
}

//judge whether instance is bound in plate or not
bool PartPlate::contain_instance_totally(ModelObject* object, int instance_id) const
{
	bool result = false;
	int obj_id = -1;

	for (int index = 0; index < m_model->objects.size(); index ++)
	{
		if (m_model->objects[index] == object)
		{
			obj_id = index;
			break;
		}
	}

	if ((obj_id >= 0 ) && (obj_id < m_model->objects.size()))
		result = contain_instance_totally(obj_id, instance_id);

	return result;
}

//judge whether instance is totally included in plate or not
bool PartPlate::contain_instance_totally(int obj_id, int instance_id) const
{
	bool result = false;
	std::set<std::pair<int, int>>::iterator it;

	it = obj_to_instance_set.find(std::pair(obj_id, instance_id));
	if (it != obj_to_instance_set.end()) {
		it = instance_outside_set.find(std::pair(obj_id, instance_id));
		if (it == instance_outside_set.end())
			result = true;
	}

	return result;
}

//check whether instance is outside the plate or not
bool PartPlate::check_outside(int obj_id, int instance_id, BoundingBoxf3* bounding_box)
{
	bool outside = true;

	ModelObject* object = m_model->objects[obj_id];
	ModelInstance* instance = object->instances[instance_id];

	BoundingBoxf3 instance_box = bounding_box? *bounding_box: object->instance_convex_hull_bounding_box(instance_id);
	Polygon hull = instance->convex_hull_2d();
	BoundingBoxf3 plate_box = get_plate_box();
	if (instance_box.max.z() > plate_box.min.z())
		plate_box.min.z() += instance_box.min.z(); // not considering outsize if sinking

	if (plate_box.contains(instance_box))
	{
		if (m_exclude_bounding_box.size() > 0)
		{
			Polygon hull = instance->convex_hull_2d();
			int index;
			for (index = 0; index < m_exclude_bounding_box.size(); index ++)
			{
				Polygon p = m_exclude_bounding_box[index].polygon(true);  // instance convex hull is scaled, so we need to scale here
				if (intersection({ p }, { hull }).empty() == false)
				//if (m_exclude_bounding_box[index].intersects(instance_box))
				{
					break;
				}
			}
			if (index >= m_exclude_bounding_box.size())
				outside = false;
		}
		else
			outside = false;
	}

	return outside;
}

//judge whether instance is intesected with plate or not
bool PartPlate::intersect_instance(int obj_id, int instance_id, BoundingBoxf3* bounding_box)
{
	bool result = false;

	if (!valid_instance(obj_id, instance_id))
	{
		BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": plate_id %1%, invalid obj_id %2%, instance_id %3%") % m_plate_index % obj_id % instance_id;
		return false;
	}

	if (m_printable)
	{
		ModelObject* object = m_model->objects[obj_id];
		ModelInstance* instance = object->instances[instance_id];
		BoundingBoxf3 instance_box = bounding_box? *bounding_box: object->instance_convex_hull_bounding_box(instance_id);
		result = instance->intersects_plate(get_plate_box(), instance_box);
	}
	else
	{
		result = is_left_top_of(obj_id, instance_id);
	}

	return result;
}

//judge whether the plate's origin is at the left of instance or not
bool PartPlate::is_left_top_of(int obj_id, int instance_id)
{
	bool result = false;

	if (!valid_instance(obj_id, instance_id))
	{
		BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": plate_id %1%, invalid obj_id %2%, instance_id %3%") % m_plate_index % obj_id % instance_id;
		return false;
	}

	ModelObject* object = m_model->objects[obj_id];
	ModelInstance* instance = object->instances[instance_id];
	std::pair<int, int> pair(obj_id, instance_id);
	BoundingBoxf3 instance_box = object->instance_convex_hull_bounding_box(instance_id);

	result = (m_origin.x() <= instance_box.min.x()) && (m_origin.y() >= instance_box.min.y());
	return result;
}

//add an instance into plate
int PartPlate::add_instance(int obj_id, int instance_id, bool move_position, BoundingBoxf3* bounding_box)
{
	if (!valid_instance(obj_id, instance_id))
	{
		BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": plate_id %1%, invalid obj_id %2%, instance_id %3%, move_position %4%") % m_plate_index % obj_id % instance_id % move_position;
		return -1;
	}

	ModelObject* object = m_model->objects[obj_id];
	ModelInstance* instance = object->instances[instance_id];
	std::pair<int, int> pair(obj_id, instance_id);

    obj_to_instance_set.insert(pair);

	BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": plate_id %1%, add instance obj_id %2%, instance_id %3%, move_position %4%") % m_plate_index % obj_id % instance_id % move_position;

	if (move_position)
	{
		//move this instance into the new position
		Vec3d center = get_center_origin();
		center.z() = instance->get_transformation().get_offset(Z);

		instance->set_offset(center);
		object->invalidate_bounding_box();
	}

	//need to judge whether this instance has an outer part
	bool outside = check_outside(obj_id, instance_id, bounding_box);
	if (outside)
		instance_outside_set.insert(pair);

	if (m_ready_for_slice && outside)
	{
		m_ready_for_slice = false;
	}
	else if ((obj_to_instance_set.size() == 1) && (!m_ready_for_slice) && !outside)
	{
		m_ready_for_slice = true;
	}

	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": plate %1% , m_ready_for_slice changes to %2%") % m_plate_index %m_ready_for_slice;
	return 0;
}

//remove instance from plate
int PartPlate::remove_instance(int obj_id, int instance_id)
{
	bool result;
	std::set<std::pair<int, int>>::iterator it;

	it = obj_to_instance_set.find(std::pair(obj_id, instance_id));
	if (it != obj_to_instance_set.end()) {
		obj_to_instance_set.erase(it);
		BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(":plate_id %1%, found obj_id %2%, instance_id %3%") % m_plate_index % obj_id % instance_id;
		result = 0;
	}
	else {
		BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": plate_id %1%, can not find obj_id %2%, instance_id %3%") % m_plate_index % obj_id % instance_id;
		result = -1;
		return result;
	}

	it = instance_outside_set.find(std::pair(obj_id, instance_id));
	if (it != instance_outside_set.end()) {
		instance_outside_set.erase(it);
	}
	if (!m_ready_for_slice)
		update_states();

	return result;
}

BoundingBoxf3 PartPlate::get_objects_bounding_box()
{
    BoundingBoxf3 bbox;
    for (std::set<std::pair<int, int>>::iterator it = obj_to_instance_set.begin(); it != obj_to_instance_set.end(); ++it)
    {
        int obj_id = it->first;
        int instance_id = it->second;

        if ((obj_id >= 0) && (obj_id < m_model->objects.size()))
        {
            ModelObject* object = m_model->objects[obj_id];
            if ((instance_id >= 0) && (instance_id < object->instances.size()))
            {
                BoundingBoxf3 instance_bbox = object->instance_bounding_box(instance_id);
                bbox.merge(instance_bbox);
            }
        }
    }
    return bbox;
}

BoundingBoxf3 PartPlate::get_gcode_path_bounding_box()
{
	return m_gcode_paths_bounding_box;
}

//translate instance on the plate
void PartPlate::translate_all_instance(Vec3d position)
{
    for (std::set<std::pair<int, int>>::iterator it = obj_to_instance_set.begin(); it != obj_to_instance_set.end(); ++it)
    {
        int obj_id = it->first;
        int instance_id = it->second;

        if ((obj_id >= 0) && (obj_id < m_model->objects.size()))
        {
            ModelObject* object = m_model->objects[obj_id];
            if ((instance_id >= 0) && (instance_id < object->instances.size()))
            {
                ModelInstance* instance = object->instances[instance_id];
                const Vec3d& offset =  instance->get_offset();
                instance->set_offset(offset + position);
            }
        }
    }
    return;
}

void PartPlate::duplicate_all_instance(unsigned int dup_count, bool need_skip, std::map<int, bool>& skip_objects)
{
    std::set<std::pair<int, int>> old_obj_list = obj_to_instance_set;
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": plate_id %1%, dup_count %2%") % m_plate_index % dup_count;
    for (std::set<std::pair<int, int>>::iterator it = old_obj_list.begin(); it != old_obj_list.end(); ++it)
    {
        int obj_id = it->first;
        int instance_id = it->second;

        if ((obj_id >= 0) && (obj_id < m_model->objects.size()))
        {
            ModelObject* object = m_model->objects[obj_id];
            ModelInstance* instance = object->instances[instance_id];

            if (need_skip)
            {
                if (skip_objects.find(instance->loaded_id) != skip_objects.end())
                {
                    instance->printable = false;
                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": skipped object, loaded_id %1%, name %2%, set to unprintable, no need to duplicate") % instance->loaded_id % object->name;
                    continue;
                }
            }
            for (size_t index = 0; index < dup_count; index ++)
            {
                ModelObject* newObj = m_model->add_object(*object);
                newObj->name = object->name +"_"+ std::to_string(index+1);
                int new_obj_id = m_model->objects.size() - 1;
                for ( size_t new_instance_id = 0; new_instance_id < newObj->instances.size(); new_instance_id++ )
                {
                    obj_to_instance_set.emplace(std::pair(new_obj_id, new_instance_id));
                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": duplicate object into plate: index_pair [%1%,%2%], obj_id %3%") % new_obj_id % new_instance_id % newObj->id().id;
                }
            }
        }
    }

    for (std::set<std::pair<int, int>>::iterator it = obj_to_instance_set.begin(); it != obj_to_instance_set.end(); ++it)
    {
        int obj_id = it->first;
        int instance_id = it->second;

        if ((obj_id >= 0) && (obj_id < m_model->objects.size()))
        {
            ModelObject* object = m_model->objects[obj_id];
            ModelInstance* instance = object->instances[instance_id];

            if (instance->printable)
            {
                instance->loaded_id = instance->id().id;
                if (need_skip) {
                    while (skip_objects.find(instance->loaded_id) != skip_objects.end())
                    {
                        instance->loaded_id ++;
                        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": duplicated id %1% with skip, try new one %2%") %instance->id().id  % instance->loaded_id;
                    }
                }
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": set obj %1% instance %2%'s loaded_id to its id %3%, name %4%") % obj_id %instance_id %instance->loaded_id  % object->name;
            }
        }
    }

    return;
}



//update instance exclude state
void PartPlate::update_instance_exclude_status(int obj_id, int instance_id, BoundingBoxf3* bounding_box)
{
	bool outside;
	std::set<std::pair<int, int>>::iterator it;

	outside = check_outside(obj_id, instance_id, bounding_box);

	it = instance_outside_set.find(std::pair(obj_id, instance_id));
	if (it == instance_outside_set.end()) {
		if (outside)
			instance_outside_set.insert(std::pair(obj_id, instance_id));
	}
	else {
		if (!outside)
			instance_outside_set.erase(it);
	}
}

//update object's index caused by original object deleted
void PartPlate::update_object_index(int obj_idx_removed, int obj_idx_max)
{
	std::set<std::pair<int, int>> temp_set;
	std::set<std::pair<int, int>>::iterator it;
	//update the obj_to_instance_set
	for (it = obj_to_instance_set.begin(); it != obj_to_instance_set.end(); ++it)
	{
		if (it->first >= obj_idx_removed)
			temp_set.insert(std::pair(it->first-1, it->second));
		else
			temp_set.insert(std::pair(it->first, it->second));
	}
	obj_to_instance_set.clear();
	obj_to_instance_set = temp_set;

	//update the instance_outside_set
	temp_set.clear();
	for (it = instance_outside_set.begin(); it != instance_outside_set.end(); ++it)
	{
		if (it->first >= obj_idx_removed)
			temp_set.insert(std::pair(it->first - 1, it->second));
		else
			temp_set.insert(std::pair(it->first, it->second));
	}
	instance_outside_set.clear();
	instance_outside_set = temp_set;

}

void PartPlate::set_vase_mode_related_object_config(int obj_id) {
	ModelObjectPtrs obj_ptrs;
	if (obj_id != -1) {
		ModelObject* object = m_model->objects[obj_id];
		obj_ptrs.push_back(object);
	}
	else
		obj_ptrs = get_objects_on_this_plate();

	DynamicPrintConfig* global_config = &wxGetApp().preset_bundle->prints.get_edited_preset().config;
	DynamicPrintConfig new_conf;
	new_conf.set_key_value("wall_loops", new ConfigOptionInt(1));
	new_conf.set_key_value("top_shell_layers", new ConfigOptionInt(0));
	new_conf.set_key_value("sparse_infill_density", new ConfigOptionPercent(0));
	new_conf.set_key_value("enable_support", new ConfigOptionBool(false));
	new_conf.set_key_value("enforce_support_layers", new ConfigOptionInt(0));
	new_conf.set_key_value("detect_thin_wall", new ConfigOptionBool(false));
    // Timelapse is a global print setting, not an object override.
    global_config->set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(tlTraditional));
	new_conf.set_key_value("overhang_reverse", new ConfigOptionBool(false));
	new_conf.set_key_value("wall_direction", new ConfigOptionEnum<WallDirection>(WallDirection::Auto));
	new_conf.set_key_value("z_direction_outwall_speed_continuous", new ConfigOptionBool(false));

	for (ModelObject* object : obj_ptrs) {
		if (object == nullptr)
			continue;
		ModelConfigObject& config = object->config;

		// Match the real slicing precedence: global, then Plate, then object.
		// Reusing one object's diff for later objects made multi-object Plates
		// miss required overrides.
		DynamicPrintConfig effective = *global_config;
		effective.apply(m_config, true);
		effective.apply(config.get(), true);
		for (const std::string& opt_key : effective.diff(new_conf))
			config.set_key_value(opt_key, new_conf.option(opt_key)->clone());
	}
    if (auto *print_tab = wxGetApp().get_tab(Preset::TYPE_PRINT)) {
        print_tab->update_dirty();
        print_tab->reload_config();
    }
	//wxGetApp().obj_list()->update_selections();
}

int PartPlate::printable_instance_size()
{
    int size = 0;
    for (std::set<std::pair<int, int>>::iterator it = obj_to_instance_set.begin(); it != obj_to_instance_set.end(); ++it) {
        int obj_id      = it->first;
        int instance_id = it->second;

        if (obj_id >= m_model->objects.size())
			continue;

        ModelObject *  object   = m_model->objects[obj_id];
        ModelInstance *instance = object->instances[instance_id];

        if ((instance->printable) && (instance_outside_set.find(std::pair(obj_id, instance_id)) == instance_outside_set.end())) {
            size++;
        }
    }
    return size;
}

//whether it is has printable instances
bool PartPlate::has_printable_instances()
{
	bool result = false;

	for (std::set<std::pair<int, int>>::iterator it = obj_to_instance_set.begin(); it != obj_to_instance_set.end(); ++it)
	{
		int obj_id = it->first;
		int instance_id = it->second;

		if (obj_id >= m_model->objects.size())
			continue;

		ModelObject* object = m_model->objects[obj_id];
		ModelInstance* instance = object->instances[instance_id];

		if ((instance->printable)&&(instance_outside_set.find(std::pair(obj_id, instance_id)) == instance_outside_set.end()))
		{
			result = true;
			break;
		}
	}

	return result;
}

bool PartPlate::is_all_instances_unprintable()
{
    bool result = true;

    for (std::set<std::pair<int, int>>::iterator it = obj_to_instance_set.begin(); it != obj_to_instance_set.end(); ++it) {
        int obj_id      = it->first;
        int instance_id = it->second;

        if (obj_id >= m_model->objects.size()) continue;

        ModelObject *  object   = m_model->objects[obj_id];
        ModelInstance *instance = object->instances[instance_id];

        if ((instance->printable)) {
            result = false;
            break;
        }
    }

    return result;
}

bool PartPlate::has_objects_for_arrange()
{
	Model& model = m_plater->model();

    // Go through the objects and check if inside the selection
	for (size_t oidx = 0; oidx < model.objects.size(); ++oidx)
	{
		ModelObject* mo = model.objects[oidx];
		for (size_t inst_idx = 0; inst_idx < mo->instances.size(); ++inst_idx)
		{
			bool in_plate = contain_instance(oidx, inst_idx) || intersect_instance(oidx, inst_idx);

			if(in_plate)
				return true;
		}
	}

	return false;
}

//move instances to left or right PartPlate
void PartPlate::move_instances_to(PartPlate& left_plate, PartPlate& right_plate, BoundingBoxf3* bounding_box)
{
	for (std::set<std::pair<int, int>>::iterator it = obj_to_instance_set.begin(); it != obj_to_instance_set.end(); ++it)
	{
		int obj_id = it->first;
		int instance_id = it->second;

		if (left_plate.intersect_instance(obj_id, instance_id, bounding_box))
			left_plate.add_instance(obj_id, instance_id, false, bounding_box);
		else
			right_plate.add_instance(obj_id, instance_id, false, bounding_box);
	}

	return;
}

void PartPlate::generate_logo_polygon(ExPolygon &logo_polygon)
{
	if (m_shape.size() == 4)
	{
        bool is_bbl_vendor = false;

		if (m_plater) {
            if (auto preset_bundle = wxGetApp().preset_bundle; preset_bundle)
                is_bbl_vendor = preset_bundle->is_bbl_vendor();
		}

        //rectangle case
		for (int i = 0; i < 4; i++)
		{
			const Vec2d& p = m_shape[i];
			if ((i  == 0) || (i  == 1)) {
                logo_polygon.contour.append({scale_(p(0)), scale_(is_bbl_vendor ? p(1) - 12.f : p(1))});
            }
			else {
				logo_polygon.contour.append({ scale_(p(0)), scale_(p(1)) });
			}
		}
	}
	else {
		for (const Vec2d& p : m_shape) {
			logo_polygon.contour.append({ scale_(p(0)), scale_(p(1)) });
		}
	}
}

void PartPlate::generate_exclude_polygon(ExPolygon &exclude_polygon)
{
	auto compute_exclude_points = [&exclude_polygon](Vec2d& center, double radius, double start_angle, double stop_angle, int count)
	{
		double angle, angle_steps;
		angle_steps = (stop_angle - start_angle) / (count - 1);
		for(int j = 0; j < count; j++ )
		{
			double angle = start_angle + j * angle_steps;
			double x = center(0) + ::cos(angle) * radius;
			double y = center(1) + ::sin(angle) * radius;
			exclude_polygon.contour.append({ scale_(x), scale_(y) });
		}
	};

	int points_count = 8;
	if (m_exclude_area.size() == 4)
	{
			//rectangle case
			for (int i = 0; i < 4; i++)
			{
				const Vec2d& p = m_exclude_area[i];
				Vec2d center;
				double start_angle, stop_angle, angle_steps, radius_x, radius_y, radius;
				switch (i) {
					case 0:
						radius = 5.f;
						center(0) = p(0) + radius;
						center(1) = p(1) + radius;
						start_angle = PI;
						stop_angle = 1.5 * PI;
						compute_exclude_points(center, radius, start_angle, stop_angle, points_count);
						break;
					case 1:
						exclude_polygon.contour.append({ scale_(p(0)), scale_(p(1)) });
						break;
					case 2:
						radius = 3.f;
						center(0) = p(0) - radius;
						center(1) = p(1) - radius;
						start_angle = 0;
						stop_angle = 0.5 * PI;
						compute_exclude_points(center, radius, start_angle, stop_angle, points_count);
						break;
					case 3:
						exclude_polygon.contour.append({ scale_(p(0)), scale_(p(1)) });
						break;
				}
			}
	}
	else {
		for (const Vec2d& p : m_exclude_area) {
			exclude_polygon.contour.append({ scale_(p(0)), scale_(p(1)) });
		}
	}
}

bool PartPlate::set_shape(const Pointfs& shape, const Pointfs& exclude_areas, Vec2d position, float height_to_lid, float height_to_rod)
{
	Pointfs new_shape, new_exclude_areas;
	m_raw_shape = shape;
	for (const Vec2d& p : shape) {
		new_shape.push_back(Vec2d(p.x() + position.x(), p.y() + position.y()));
	}

	for (const Vec2d& p : exclude_areas) {
		new_exclude_areas.push_back(Vec2d(p.x() + position.x(), p.y() + position.y()));
	}
	if ((m_shape == new_shape)&&(m_exclude_area == new_exclude_areas)
		&&(m_height_to_lid == height_to_lid)&&(m_height_to_rod == height_to_rod)) {
		BOOST_LOG_TRIVIAL(info) << "PartPlate same shape, skip directly";
		return false;
	}

	m_height_to_lid =  height_to_lid;
	m_height_to_rod =  height_to_rod;
	if ((m_shape != new_shape) || (m_exclude_area != new_exclude_areas))
	{
		m_shape = std::move(new_shape);
		m_exclude_area = std::move(new_exclude_areas);
		calc_bounding_boxes();

		if (!m_plater)
			return true;

		ExPolygon logo_poly;
		generate_logo_polygon(logo_poly);
		m_logo_triangles.reset();
		if (!init_model_from_poly(m_logo_triangles, logo_poly, GROUND_Z + 0.02f))
			BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":Unable to create logo triangles\n";

		ExPolygon poly;
        for (const Vec2d& point : m_shape)
            poly.contour.append({ scale_(point.x()), scale_(point.y()) });
        // Picking uses the exact printable polygon. Only the surface and the
        // fallback grid lines follow the rounded visual contour.
        auto& surface = m_action_icon[e_at_unlock_triangle];
        calc_triangles(poly);
        init_raycaster_from_model(surface);
        if (round_plate_grid(shape, position, poly)) {
            surface.model.reset();
            if (!init_model_from_poly(surface.model, poly, GROUND_Z))
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":Unable to create rounded plate surface\n";
        }

		ExPolygon exclude_poly;
		generate_exclude_polygon(exclude_poly);
		calc_exclude_triangles(exclude_poly);

		const BoundingBox& pp_bbox = poly.contour.bounding_box();
		calc_gridlines(poly, pp_bbox);

		if (m_plater && wxGetApp().preset_bundle) {
			bool machine_is_belt = wxGetApp().preset_bundle->machine_is_belt();

			for (int i=e_at_close;i<=e_at_set;++i)
                calc_vertex_for_icons(i - 1, m_action_icon[i], machine_is_belt);
            if (machine_is_belt)
                m_action_panel.reset();
            else
                calc_vertex_for_icons_background();

			calc_vertex_for_number(false, m_plate_idx_icon);

            generate_plate_name_texture();
		}
	}

	calc_height_limit();

	return true;
}

BoundingBoxf3 PartPlate::get_build_volume()
{
    auto          eps       = Slic3r::BuildVolume::SceneEpsilon;
    Vec3d         up_point  = m_bounding_box.max + Vec3d(eps, eps, m_origin.z() + m_height + eps);
    Vec3d         low_point = m_bounding_box.min + Vec3d(-eps, -eps, m_origin.z() - eps);
    BoundingBoxf3 plate_box(low_point, up_point);
    return plate_box;
}

const BoundingBox PartPlate::get_bounding_box_crd()
{
	const auto plate_shape = Slic3r::Polygon::new_scale(m_shape);

	return plate_shape.bounding_box();
}

bool PartPlate::contains(const Vec3d& point) const
{
	return m_bounding_box.contains(point);
}

bool PartPlate::contains(const GLVolume& v) const
{
	return m_bounding_box.contains(v.bounding_box());
}

bool PartPlate::contains(const BoundingBoxf3& bb) const
{
	// Allow the objects to protrude below the print bed
	BoundingBoxf3 print_volume(Vec3d(m_bounding_box.min(0), m_bounding_box.min(1), 0.0), Vec3d(m_bounding_box.max(0), m_bounding_box.max(1), 1e3));
	print_volume.min(2) = -1e10;
	print_volume.min(0) -= Slic3r::BuildVolume::BedEpsilon;
	print_volume.min(1) -= Slic3r::BuildVolume::BedEpsilon;
	print_volume.max(0) += Slic3r::BuildVolume::BedEpsilon;
	print_volume.max(1) += Slic3r::BuildVolume::BedEpsilon;
	return print_volume.contains(bb);
}

bool PartPlate::intersects(const BoundingBoxf3& bb) const
{
	// Allow the objects to protrude below the print bed
	BoundingBoxf3 print_volume(Vec3d(m_bounding_box.min(0), m_bounding_box.min(1), 0.0), Vec3d(m_bounding_box.max(0), m_bounding_box.max(1), 1e3));
	print_volume.min(2) = -1e10;
	print_volume.min(0) -= Slic3r::BuildVolume::BedEpsilon;
	print_volume.min(1) -= Slic3r::BuildVolume::BedEpsilon;
	print_volume.max(0) += Slic3r::BuildVolume::BedEpsilon;
	print_volume.max(1) += Slic3r::BuildVolume::BedEpsilon;
	return print_volume.intersects(bb);
}

void PartPlate::render(const Transform3d& view_matrix, const Transform3d& projection_matrix
	, bool bottom, bool only_body, HeightLimitMode mode, int hover_id,int vender, bool show_logo, bool show_grid)
{
    glsafe(::glEnable(GL_DEPTH_TEST));
    GLShaderProgram *shader = wxGetApp().get_shader("flat");
    if (shader != nullptr) {
        shader->start_using();
        glsafe(::glEnable(GL_BLEND));
        glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));

        shader->set_uniform("view_model_matrix", view_matrix);
        shader->set_uniform("projection_matrix", projection_matrix);

        bool grid_on_surface = false;
        if (m_selected) {
            if (bottom) {
                auto& surface = m_action_icon[e_at_unlock_triangle].model;
                const bool dark = m_partplate_list->m_is_dark;
                const ColorRGBA bottom_surface_color = dark
                    ? ColorRGBA{78.f / 255.f, 86.f / 255.f, 98.f / 255.f, 0.22f}
                    : ColorRGBA{185.f / 255.f, 189.f / 255.f, 202.f / 255.f, 0.22f};
                glsafe(::glDepthMask(GL_FALSE));
                glsafe(::glFrontFace(GL_CW));
                surface.set_color(bottom_surface_color);
                surface.render();
                glsafe(::glFrontFace(GL_CCW));
                glsafe(::glDepthMask(GL_TRUE));
            } else {
                auto* surface_shader = wxGetApp().get_shader("plate_surface");
                if (surface_shader) {
                    const auto& bounds = m_action_icon[e_at_unlock_triangle].model.get_bounding_box();
                    shader->stop_using();
                    surface_shader->start_using();
                    surface_shader->set_uniform("view_model_matrix", view_matrix);
                    surface_shader->set_uniform("projection_matrix", projection_matrix);
                    surface_shader->set_uniform("plate_y_bounds", Vec2f(float(bounds.min.y()), float(bounds.max.y())));
                    surface_shader->set_uniform("grid_origin", Vec2f(float(bounds.min.x()), float(bounds.min.y())));
                    surface_shader->set_uniform("grid_step", float(plate_grid_step(std::min(bounds.size().x(), bounds.size().y()))));
                    const auto& colors = plate_grid_colors();
                    surface_shader->set_uniform("plate_top_color", colors.top);
                    surface_shader->set_uniform("plate_bottom_color", colors.bottom);
                    surface_shader->set_uniform("minor_grid_color", colors.minor);
                    surface_shader->set_uniform("major_grid_color", colors.major);
                    surface_shader->set_uniform("grid_visible", show_grid);
                    surface_shader->set_uniform("grid_scale", float(m_scale_factor));
                    grid_on_surface = show_grid;
                    render_background();
                    surface_shader->stop_using();
                    shader->start_using();
                } else {
                    render_background();
                }
            }
        }
        if (!bottom)
            render_exclude_area();
		if (show_grid && !grid_on_surface)
			render_grid(bottom);

        render_height_limit(mode);

        glsafe(::glDisable(GL_BLEND));

        shader->stop_using();
    }

    if (!bottom && m_selected && show_logo)
    	render_logo(bottom,vender);
    render_icons(bottom, only_body, hover_id);
    render_only_numbers(bottom);
    glsafe(::glDisable(GL_DEPTH_TEST));
}

void PartPlate::set_selected() {
	m_selected = true;
}

void PartPlate::set_unselected() {
	m_selected = false;
}


/*status related functions*/
//update status
void PartPlate::update_states()
{
	//currently let judge outside partplate when plate is empty
	/*if (obj_to_instance_set.size() == 0)
	{
		m_ready_for_slice = false;
		return;
	}*/
	m_ready_for_slice = true;
	for (std::set<std::pair<int, int>>::iterator it = obj_to_instance_set.begin(); it != obj_to_instance_set.end(); ++it) {
		int obj_id = it->first;
		int instance_id = it->second;

		//if (check_outside(obj_id, instance_id))
		if (instance_outside_set.find(std::pair(obj_id, instance_id)) != instance_outside_set.end())
		{
			m_ready_for_slice = false;
			//currently only check whether ready to slice
			break;
		}
	}

	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": plate %1% , m_ready_for_slice changes to %2%") % m_plate_index %m_ready_for_slice;
	return;
}

/*slice related functions*/
//invalid sliced result
void PartPlate::update_slice_result_valid_state(bool valid)
{
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": plate %1% , update slice result from %2% to %3%") % m_plate_index %m_slice_result_valid %valid;
    m_slice_result_valid = valid;
    if (valid && m_print) {
        const auto step = m_print->step_state_with_timestamp(psWipeTower);
        m_native_tower_timestamp = step.state == PrintStateBase::DONE && !m_print->uses_multi_diameter_execution() &&
            m_print->wipe_tower_data().wipe_tower_mesh_data ? step.timestamp : 0;
    }
    if (valid && m_gcode_result && m_gcode_result->moves.size() > 0)
        m_slice_percent = 100.0f;
    else {
        m_slice_percent = -1.0f;
    }
}

bool PartPlate::can_slice() 
{ 
	bool printable = false;
    ModelObjectPtrs objsInside = get_objects_on_this_plate();
    for (int i = 0, count = objsInside.size(); i < count && !printable; ++i) {
        ModelObject* obj = objsInside[i];
        for (ModelInstance* inst : obj->instances) {
            if (inst->printable) {
                printable = true;
                break;
			}
		}
	}
    return m_ready_for_slice && !m_apply_invalid && printable;
}

//update current slice context into backgroud slicing process
void PartPlate::update_slice_context(BackgroundSlicingProcess & process)
{
	auto statuscb = [this](const Slic3r::PrintBase::SlicingStatus& status) {
		Slic3r::SlicingStatusEvent *event = new Slic3r::SlicingStatusEvent(EVT_SLICING_UPDATE, 0, status);
		//BBS: GUI refactor: add plate info befor message
		if (status.message_type == Slic3r::PrintStateBase::SlicingDefaultNotification) {
			auto temp = Slic3r::format(_u8L(" plate %1%:"), std::to_string(m_plate_index + 1));
			event->status.text = temp + event->status.text;
		}
		wxQueueEvent(m_plater, event);
	};

	m_print->set_plate_index(m_plate_index);
	process.set_fff_print(m_print);
	process.set_gcode_result(m_gcode_result);
	process.select_technology(this->printer_technology);
	process.set_current_plate(this);
	m_print->set_status_callback(statuscb);
	process.switch_print_preprocess();

	return;
}

// BBS: delay calc gcode path in backup dir
std::string PartPlate::get_tmp_gcode_path()
{
    if (m_tmp_gcode_path.empty()) {
        boost::filesystem::path temp_path(m_model->get_backup_path("Metadata"));
        temp_path /= (boost::format(".%1%.%2%.gcode") % get_current_pid() %
                      GLOBAL_PLATE_INDEX++).str();
        m_tmp_gcode_path = temp_path.string();
    }
    return m_tmp_gcode_path;
}

std::string PartPlate::get_temp_config_3mf_path()
{
	if (m_temp_config_3mf_path.empty()) {
		boost::filesystem::path temp_path(m_model->get_backup_path("Metadata"));
		temp_path /= (boost::format(".%1%.%2%_config.3mf") % get_current_pid() %
			GLOBAL_PLATE_INDEX++).str();
		m_temp_config_3mf_path = temp_path.string();

	}
	return m_temp_config_3mf_path;
}

// load gcode from file
int PartPlate::load_gcode_from_file(const std::string& filename)
{
	int ret = 0;

	// process gcode
	DynamicPrintConfig full_config = wxGetApp().preset_bundle->full_config();
	full_config.apply(m_config, true);
	{
		// Print::apply snapshots the active plate's custom G-code. Seed each imported
		// print with its own plate so selecting it later won't invalidate the file.
		const int previous_plate = m_model->curr_plate_index;
		ScopeGuard restore_plate([this, previous_plate] { m_model->curr_plate_index = previous_plate; });
		m_model->curr_plate_index = m_plate_index;
		m_print->apply(*m_model, full_config);
		// The first apply populates print objects used by normalize_fdm on the second pass.
		m_print->apply(*m_model, full_config);
	}

	// BBS: use backup path to save temp gcode
    // auto path = get_tmp_gcode_path();
    // if (boost::filesystem::exists(boost::filesystem::path(path))) {
    //	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": file %1% exists, delete it firstly") % filename.c_str();
    //	boost::nowide::remove(path.c_str());
    //}

    // std::error_code error = rename_file(filename, path);
    // if (error) {
    //	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format("Failed to rename the output G-code file from %1% to %2%, error code %3%") % filename.c_str() % path.c_str() %
    //error.message(); 	return -1;
    //}
	if (boost::filesystem::exists(filename)) {
		assert(m_tmp_gcode_path.empty());
		m_tmp_gcode_path = filename;
		m_gcode_result->filename = filename;
		m_print->set_gcode_file_ready();

		update_slice_result_valid_state(true);

		BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": found valid gcode file %1%") % filename.c_str();
	}
	else {
		BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(": can not find gcode file %1%") % filename.c_str();
		ret = -1;
	}

	m_ready_for_slice = true;
	return ret;
}

int PartPlate::load_thumbnail_data(std::string filename, ThumbnailData& thumb_data)
{
	bool result = true;
	wxImage img;
	if (boost::algorithm::iends_with(filename, ".png")) {
		result = img.LoadFile(wxString::FromUTF8(filename.c_str()), wxBITMAP_TYPE_PNG);
		img = img.Mirror(false);
	}
	if (result) {
		thumb_data.set(img.GetWidth(), img.GetHeight());
		for (int i = 0; i < img.GetWidth() * img.GetHeight(); i++) {
			memcpy(&thumb_data.pixels[4 * i], (unsigned char*)(img.GetData() + 3 * i), 3);
			if (img.HasAlpha()) {
				thumb_data.pixels[4 * i + 3] = *(unsigned char*)(img.GetAlpha() + i);
			}
		}
	} else {
		return -1;
	}
	return 0;
}

int PartPlate::load_pattern_thumbnail_data(std::string filename)
{
	/*bool result = true;
	wxImage img;
	result = load_image(filename, img);
	if (result) {
		cali_thumbnail_data.set(img.GetWidth(), img.GetHeight());
		for (int i = 0; i < img.GetWidth() * img.GetHeight(); i++) {
			memcpy(&cali_thumbnail_data.pixels[4 * i], (unsigned char*)(img.GetData() + 3 * i), 3);
			if (img.HasAlpha()) {
				cali_thumbnail_data.pixels[4 * i + 3] = *(unsigned char*)(img.GetAlpha() + i);
			}
		}
	}
	else {
		return -1;
	}*/
	return 0;
}

//load pattern box data from file
int PartPlate::load_pattern_box_data(std::string filename)
{
    try {
        nlohmann::json j;
        boost::nowide::ifstream ifs(filename);
        ifs >> j;

        PlateBBoxData bbox_data;
        bbox_data.from_json(j);
        cali_bboxes_data = bbox_data;
        return 0;
    }
    catch(std::exception &ex) {
        BOOST_LOG_TRIVIAL(trace) << boost::format("catch an exception %1%")%ex.what();
        return -1;
    }
}

std::vector<int> PartPlate::get_first_layer_print_sequence() const
{
    const ConfigOptionInts *op_print_sequence_1st = m_config.option<ConfigOptionInts>("first_layer_print_sequence");
    if (op_print_sequence_1st)
        return op_print_sequence_1st->values;
    else
        return std::vector<int>();
}

std::vector<LayerPrintSequence> PartPlate::get_other_layers_print_sequence() const
{
	const ConfigOptionInts* other_layers_print_sequence_op = m_config.option<ConfigOptionInts>("other_layers_print_sequence");
	const ConfigOptionInt* other_layers_print_sequence_nums_op = m_config.option<ConfigOptionInt>("other_layers_print_sequence_nums");
	if (other_layers_print_sequence_op && other_layers_print_sequence_nums_op) {
		const std::vector<int>& print_sequence = other_layers_print_sequence_op->values;
		int sequence_nums = other_layers_print_sequence_nums_op->value;
		auto other_layers_seqs = Slic3r::get_other_layers_print_sequence(sequence_nums, print_sequence);
		return other_layers_seqs;
	}
	else
		return {};
}

void PartPlate::set_first_layer_print_sequence(const std::vector<int>& sorted_filaments)
{
    if (sorted_filaments.size() > 0) {
		if (sorted_filaments.size() == 1 && sorted_filaments[0] == 0) {
            m_config.erase("first_layer_print_sequence");
        }
		else {
            ConfigOptionInts *op_print_sequence_1st = m_config.option<ConfigOptionInts>("first_layer_print_sequence");
            if (op_print_sequence_1st)
                op_print_sequence_1st->values = sorted_filaments;
            else
                m_config.set_key_value("first_layer_print_sequence", new ConfigOptionInts(sorted_filaments));
        }
    }
	else {
        m_config.erase("first_layer_print_sequence");
	}
}

void PartPlate::set_other_layers_print_sequence(const std::vector<LayerPrintSequence>& layer_seq_list)
{
	if (layer_seq_list.empty()) {
		m_config.erase("other_layers_print_sequence");
		m_config.erase("other_layers_print_sequence_nums");
		return;
	}

	int sequence_nums;
	std::vector<int> other_layers_seqs;
	Slic3r::get_other_layers_print_sequence(layer_seq_list, sequence_nums, other_layers_seqs);
	ConfigOptionInts* other_layers_print_sequence_op = m_config.option<ConfigOptionInts>("other_layers_print_sequence");
	ConfigOptionInt* other_layers_print_sequence_nums_op = m_config.option<ConfigOptionInt>("other_layers_print_sequence_nums");
	if (other_layers_print_sequence_op)
		other_layers_print_sequence_op->values = other_layers_seqs;
	else
		m_config.set_key_value("other_layers_print_sequence", new ConfigOptionInts(other_layers_seqs));
	if (other_layers_print_sequence_nums_op)
		other_layers_print_sequence_nums_op->value = sequence_nums;
	else
		m_config.set_key_value("other_layers_print_sequence_nums", new ConfigOptionInt(sequence_nums));
}

void PartPlate::update_first_layer_print_sequence(size_t filament_nums)
{
	auto other_layers_seqs = get_other_layers_print_sequence();
	if (!other_layers_seqs.empty()) {
		bool need_update_data = false;
		for (auto& other_layers_seq : other_layers_seqs) {
			std::vector<int>& orders = other_layers_seq.second;
			if (orders.size() > filament_nums) {
				orders.erase(std::remove_if(orders.begin(), orders.end(), [filament_nums](int n) { return n > filament_nums; }), orders.end());
				need_update_data = true;
			}
			if (orders.size() < filament_nums) {
				for (size_t extruder_id = orders.size(); extruder_id < filament_nums; ++extruder_id) {
					orders.push_back(extruder_id + 1);
					need_update_data = true;
				}
			}
		}
		if (need_update_data)
			set_other_layers_print_sequence(other_layers_seqs);
	}


    ConfigOptionInts * op_print_sequence_1st = m_config.option<ConfigOptionInts>("first_layer_print_sequence");
    if (!op_print_sequence_1st) {
		return;
	}

    std::vector<int> &print_sequence_1st = op_print_sequence_1st->values;
    if (print_sequence_1st.size() == 0 || print_sequence_1st[0] == 0)
		return;

	if (print_sequence_1st.size() > filament_nums) {
        print_sequence_1st.erase(std::remove_if(print_sequence_1st.begin(), print_sequence_1st.end(), [filament_nums](int n) { return n > filament_nums; }),
                                 print_sequence_1st.end());
    }
	else if (print_sequence_1st.size() < filament_nums) {
        for (size_t extruder_id = print_sequence_1st.size(); extruder_id < filament_nums; ++extruder_id) {
            print_sequence_1st.push_back(extruder_id + 1);
		}
    }
}

void PartPlate::update_first_layer_print_sequence_when_delete_filament(size_t filament_id)
{
	auto other_layers_seqs = get_other_layers_print_sequence();
	if (!other_layers_seqs.empty()) {
		bool need_update_data = false;
		for (auto& other_layers_seq : other_layers_seqs) {
			std::vector<int>& orders = other_layers_seq.second;
			orders.erase(std::remove_if(orders.begin(), orders.end(), [filament_id](int n) { return n == filament_id + 1; }), orders.end());
			for (auto& order : orders) {
				order = order > filament_id ? order - 1 : order;
			}
			need_update_data = true;
		}
		if (need_update_data)
			set_other_layers_print_sequence(other_layers_seqs);
	}

	ConfigOptionInts* op_print_sequence_1st = m_config.option<ConfigOptionInts>("first_layer_print_sequence");
	if (!op_print_sequence_1st)
		return;

	std::vector<int>& print_sequence_1st = op_print_sequence_1st->values;
	if (print_sequence_1st.size() == 0 || print_sequence_1st[0] == 0)
		return;

	print_sequence_1st.erase(std::remove_if(print_sequence_1st.begin(), print_sequence_1st.end(), [filament_id](int n) { return n == filament_id + 1; }), print_sequence_1st.end());
	for (auto& order : print_sequence_1st) {
		order = order > filament_id ? order - 1 : order;
	}
}

void PartPlate::print() const
{
	unsigned int count=0;

	BOOST_LOG_TRIVIAL(trace) << __FUNCTION__ << boost::format(": plate index %1%, pointer %2%, print_index %3% print pointer %4%") % m_plate_index % this % m_print_index % m_print;
	BOOST_LOG_TRIVIAL(trace) << boost::format("\t origin {%1%,%2%,%3%}, width %4%,  depth %5%, height %6%") % m_origin.x() % m_origin.y() % m_origin.z() % m_width % m_depth % m_height;
	BOOST_LOG_TRIVIAL(trace) << boost::format("\t m_printable %1%, m_locked %2%, m_ready_for_slice %3%, m_slice_result_valid %4%,  m_tmp_gcode_path %5%, set size %6%")\
		% m_printable % m_locked % m_ready_for_slice % m_slice_result_valid % m_tmp_gcode_path % obj_to_instance_set.size();
	/*for (std::set<std::pair<int, int>>::iterator it = obj_to_instance_set.begin(); it != obj_to_instance_set.end(); ++it) {
		int obj_id = it->first;
		int instance_id = it->second;

		BOOST_LOG_TRIVIAL(trace) << boost::format("\t the %1%th instance, obj_id %2%, instance id %3%") % count++ % obj_id % instance_id;
	}*/
	BOOST_LOG_TRIVIAL(trace) << boost::format("excluded instance set size %1%")%instance_outside_set.size();
	/*for (std::set<std::pair<int, int>>::iterator it = instance_outside_set.begin(); it != instance_outside_set.end(); ++it) {
		int obj_id = it->first;
		int instance_id = it->second;

		BOOST_LOG_TRIVIAL(trace) << boost::format("\t obj_id %1%, instance id %2%") % obj_id % instance_id;
	}*/

	return;
}

//when in the only gcode mode, the gcode_result may be possibly not loaded in memory
bool PartPlate::has_tower_overlap() const
{
    // The preview data can be unloaded when another plate is selected.
    const auto blocks_output = [](const ConflictResultOpt &conflict) {
        return conflict && conflict->path_overlap && conflict->_obj1 == nullptr;
    };
    return (m_gcode_result && blocks_output(m_gcode_result->conflict_result)) ||
           (m_print && blocks_output(m_print->get_conflict_result()));
}

bool PartPlate::is_slice_result_valid_and_loaded() const
{
	if(m_slice_result_valid && m_gcode_result) {
		return m_gcode_result->moves.size() > 0;
	}

	return false;
}

/* PartPlate List related functions*/
PartPlateList::PartPlateList(int width, int depth, int height, Plater* platerObj, Model* modelObj, PrinterTechnology tech)
	:m_plate_width(width), m_plate_depth(depth), m_plate_height(height), m_plater(platerObj), m_model(modelObj), printer_technology(tech),
	unprintable_plate(this, Vec3d(0.0 + width * (1. + LOGICAL_PART_PLATE_GAP), 0.0, 0.0), width, depth, height, platerObj, modelObj, false, tech)
{
	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(":plate_width %1%, plate_depth %2%, plate_height %3%") % width % depth % height;

	init();
}
PartPlateList::PartPlateList(Plater* platerObj, Model* modelObj, PrinterTechnology tech)
	:m_plate_width(0), m_plate_depth(0), m_plate_height(0), m_plater(platerObj), m_model(modelObj), printer_technology(tech),
	unprintable_plate(this, Vec3d(0.0, 0.0, 0.0), m_plate_width, m_plate_depth, m_plate_height, platerObj, modelObj, false, tech)
{
	init();
}

PartPlateList::~PartPlateList()
{
	clear(true, true);
	release_icon_textures();
}

void PartPlateList::init()
{
	m_intialized = false;
	PartPlate* first_plate = NULL;
	first_plate = new PartPlate(this, Vec3d(0.0, 0.0, 0.0), m_plate_width, m_plate_depth, m_plate_height, m_plater, m_model, true, printer_technology);
	assert(first_plate != NULL);
	m_plate_list.push_back(first_plate);

	m_print_index = 0;
	if (printer_technology == ptFFF)
	{
		Print* print = new Print();
		GCodeResult* gcode = new GCodeResult();
		m_print_list.emplace(m_print_index, print);
		m_gcode_result_list.emplace(m_print_index, gcode);
		first_plate->set_print(print, gcode, m_print_index);
		m_print_index++;
	}
	first_plate->set_index(0);

	m_plate_count = 1;
	m_plate_cols = 1;
	m_current_plate = 0;

	if (m_plater) {
        // In GUI mode
        set_default_wipe_tower_pos_for_plate(0);
    }

	select_plate(0);
	unprintable_plate.set_index(1);

	m_intialized = true;
}

//compute the origin for printable plate with index i
Vec3d PartPlateList::compute_origin(int i, int cols)
{
	Vec3d origin;
	Vec2d pos = compute_shape_position(i, cols);
	origin    = Vec3d(pos.x(), pos.y(), 0);

	return origin;
}

//compute the origin for printable plate with index i using new width
Vec3d PartPlateList::compute_origin_using_new_size(int i, int new_width, int new_depth)
{
	Vec3d origin;
	int row, col;

	row = i / m_plate_cols;
	col = i % m_plate_cols;

	origin(0) = col * (new_width * (1. + LOGICAL_PART_PLATE_GAP));
	origin(1) = -row * (new_depth * (1. + LOGICAL_PART_PLATE_GAP));
	origin(2) = 0;

	return origin;
}


//compute the origin for printable plate with index i
Vec3d PartPlateList::compute_origin_for_unprintable()
{
	int max_count = m_plate_cols * m_plate_cols;
	if (m_plate_count == max_count)
		return compute_origin(max_count + m_plate_cols - 1, m_plate_cols + 1);
	else
		return compute_origin(m_plate_count, m_plate_cols);
}

//compute shape position
Vec2d PartPlateList::compute_shape_position(int index, int cols)
{
	Vec2d pos;
	int row, col;

	row = index / cols;
	col = index % cols;

	pos(0) = col * plate_stride_x();
	pos(1) = -row * plate_stride_y();

	return pos;
}

//generate icon textures
void PartPlateList::generate_icon_textures()
{
	std::string file_name;
	std::string text_str = "01";
	wxFont* font = find_font(text_str,32);
	for (int i = 0; i < MAX_PLATE_COUNT; i++) {
		if (m_idx_textures[i].get_id() == 0) {
			//file_name = path + (boost::format("plate_%1%.svg") % (i + 1)).str();
			if ( i < 9 )
				file_name = std::string("0") + std::to_string(i+1);
			else
				file_name = std::to_string(i+1);

			wxColour foreground = m_is_dark ? wxColour(23, 204, 95, 0xff) : wxColour(0x4E, 0x59, 0x69, 0xff);
			if (!m_idx_textures[i].generate_from_text_string(file_name, *font, *wxBLACK, foreground)) {
				BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(":load file %1% failed") % file_name;
			}
		}
	}
}

void PartPlateList::release_icon_textures()
{
    m_plate_action_textures.clear();
	m_logo_texture.reset();
	for (int i = 0;i < MAX_PLATE_COUNT; i++) {
		m_idx_textures[i].reset();
	}
	//reset
	PartPlateList::is_load_bedtype_textures = false;
	PartPlateList::is_load_cali_texture = false;
	for (int i = 0; i < btCount; i++) {
		for (auto& part: bed_texture_info[i].parts) {
			if (part.texture) {
				part.texture->reset();
				delete part.texture;
			}
			if (part.buffer) {
				delete part.buffer;
			}
		}
	}
}

void PartPlateList::set_default_wipe_tower_pos_for_plate(int plate_idx)
{
    DynamicConfig &     proj_cfg     = wxGetApp().preset_bundle->project_config;
    ConfigOptionFloats *wipe_tower_x = proj_cfg.opt<ConfigOptionFloats>("wipe_tower_x");
    ConfigOptionFloats *wipe_tower_y = proj_cfg.opt<ConfigOptionFloats>("wipe_tower_y");
    wipe_tower_x->values.resize(m_plate_list.size(), wipe_tower_x->values.front());
    wipe_tower_y->values.resize(m_plate_list.size(), wipe_tower_y->values.front());

	//DynamicConfig&      prints_cfg   = wxGetApp().preset_bundle->prints.select_preset(plate_idx).config;
 //   DynamicConfig&      printers_cfg = wxGetApp().preset_bundle->printers.select_preset(plate_idx).config;
 //   ConfigOptionPoints* points2       = printers_cfg.opt<ConfigOptionPoints>("printable_area");

    const DynamicConfig&          ful_config = wxGetApp().preset_bundle->full_config();
    const ConfigOptionPoints* points       = ful_config.opt<ConfigOptionPoints>("printable_area");
    const ConfigOption*            _tyep        = ful_config.option("prime_tower_position_type");
    const ConfigOptionFloat*       _tower_width = ful_config.opt<ConfigOptionFloat>("prime_tower_width");
    const ConfigOptionFloat*       _rotate = ful_config.opt<ConfigOptionFloat>("wipe_tower_rotation_angle");
	
    ConfigOptionFloat       wt_x_opt(WIPE_TOWER_DEFAULT_X_POS);
    ConfigOptionFloat       wt_y_opt(WIPE_TOWER_DEFAULT_Y_POS);

	if (_rotate->value<=15)
	{
        if (_tyep->getInt() == (int) GCodeFlavorText::Left_Upper) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(3).x() + 15);
                wt_y_opt = ConfigOptionFloat(points->get_at(3).y() - 35);
            }

        } else if (_tyep->getInt() == (int) GCodeFlavorText::Left_Center) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(3).x() + 15);
                wt_y_opt = ConfigOptionFloat(points->get_at(3).y() / 2);
            }
        } else if (_tyep->getInt() == (int) GCodeFlavorText::Left_Below) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(0).x() + 15);
                wt_y_opt = ConfigOptionFloat(points->get_at(0).y() + 15);
            }
        } else if (_tyep->getInt() == (int) GCodeFlavorText::Middle_Upper) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(2).x() / 2 - _tower_width->value / 2);
                wt_y_opt = ConfigOptionFloat(points->get_at(2).y() - 35);
            }
        } else if (_tyep->getInt() == (int) GCodeFlavorText::Middle_Center) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(2).x() / 2 - _tower_width->value / 2);
                wt_y_opt = ConfigOptionFloat(points->get_at(2).y() / 2);
            }
        } else if (_tyep->getInt() == (int) GCodeFlavorText::Middle_Below) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(1).x() / 2 - _tower_width->value / 2);
                wt_y_opt = ConfigOptionFloat(points->get_at(1).y() + 15);
            }
        } else if (_tyep->getInt() == (int) GCodeFlavorText::Right_Upper) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(2).x() - _tower_width->value - 15);
                wt_y_opt = ConfigOptionFloat(points->get_at(2).y() - 35);
            }
        } else if (_tyep->getInt() == (int) GCodeFlavorText::Right_Center) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(2).x() - _tower_width->value - 15);
                wt_y_opt = ConfigOptionFloat(points->get_at(2).y() / 2);
            }
        } else if (_tyep->getInt() == (int) GCodeFlavorText::Right_Below) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(1).x() - _tower_width->value - 15);
                wt_y_opt = ConfigOptionFloat(points->get_at(1).y() + 15);
            }
        }	
	} 
	else
	{
        if (_tyep->getInt() == (int) GCodeFlavorText::Left_Upper) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(3).x() + 35);
                wt_y_opt = ConfigOptionFloat(points->get_at(3).y() -_tower_width->value - 15);
            }

        } else if (_tyep->getInt() == (int) GCodeFlavorText::Left_Center) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(3).x() + 35);
                wt_y_opt = ConfigOptionFloat(points->get_at(3).y() / 2);
            }
        } else if (_tyep->getInt() == (int) GCodeFlavorText::Left_Below) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(0).x() + 35);
                wt_y_opt = ConfigOptionFloat(points->get_at(0).y() + 15);
            }
        } else if (_tyep->getInt() == (int) GCodeFlavorText::Middle_Upper) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(2).x() / 2);
                wt_y_opt = ConfigOptionFloat(points->get_at(2).y() - _tower_width->value - 15);
            }
        } else if (_tyep->getInt() == (int) GCodeFlavorText::Middle_Center) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(2).x() / 2);
                wt_y_opt = ConfigOptionFloat(points->get_at(2).y() / 2);
            }
        } else if (_tyep->getInt() == (int) GCodeFlavorText::Middle_Below) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(1).x() / 2);
                wt_y_opt = ConfigOptionFloat(points->get_at(1).y() + 15);
            }
        } else if (_tyep->getInt() == (int) GCodeFlavorText::Right_Upper) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(2).x()  - 15);
                wt_y_opt = ConfigOptionFloat(points->get_at(2).y() - _tower_width->value - 15);
            }
        } else if (_tyep->getInt() == (int) GCodeFlavorText::Right_Center) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(2).x() - 15);
                wt_y_opt = ConfigOptionFloat(points->get_at(2).y() / 2);
            }
        } else if (_tyep->getInt() == (int) GCodeFlavorText::Right_Below) {
            if (points->size() > 3) {
                wt_x_opt = ConfigOptionFloat(points->get_at(1).x() - 15);
                wt_y_opt = ConfigOptionFloat(points->get_at(1).y() + 15);
            }
        }	
	}



	dynamic_cast<ConfigOptionFloats*>(proj_cfg.option("wipe_tower_x"))->set_at(&wt_x_opt, plate_idx, 0);
    dynamic_cast<ConfigOptionFloats*>(proj_cfg.option("wipe_tower_y"))->set_at(&wt_y_opt, plate_idx, 0);

    //auto printer_structure_opt = wxGetApp().preset_bundle->printers.get_edited_preset().config.option<ConfigOptionEnum<PrinterStructure>>("printer_structure");
    //// set the default position, the same with print config(left top)
    //ConfigOptionFloat wt_x_opt(WIPE_TOWER_DEFAULT_X_POS);
    //ConfigOptionFloat wt_y_opt(WIPE_TOWER_DEFAULT_Y_POS);
    //if (printer_structure_opt && printer_structure_opt->value == PrinterStructure::psI3) {
    //    wt_x_opt = ConfigOptionFloat(I3_WIPE_TOWER_DEFAULT_X_POS);
    //    wt_y_opt = ConfigOptionFloat(I3_WIPE_TOWER_DEFAULT_Y_POS);
    //}
    //dynamic_cast<ConfigOptionFloats *>(proj_cfg.option("wipe_tower_x"))->set_at(&wt_x_opt, plate_idx, 0);
    //dynamic_cast<ConfigOptionFloats *>(proj_cfg.option("wipe_tower_y"))->set_at(&wt_y_opt, plate_idx, 0);
}

//this may be happened after machine changed
void PartPlateList::reset_size(int width, int depth, int height, bool reload_objects, bool update_shapes)
{
	Vec3d origin1, origin2;

	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(":before size: plate_width %1%, plate_depth %2%, plate_height %3%") % m_plate_width % m_plate_depth % m_plate_height;
	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(":after size: plate_width %1%, plate_depth %2%, plate_height %3%") % width % depth % height;
	if ((m_plate_width != width) || (m_plate_depth != depth) || (m_plate_height != height))
	{
		m_plate_width = width;
		m_plate_depth = depth;
		m_plate_height = height;
		update_all_plates_pos_and_size(false, false, true);
		if (update_shapes) {
			set_shapes(m_shape, m_exclude_areas, m_logo_texture_filename, m_height_to_lid, m_height_to_rod);
			//wxGetApp().plater()->update();
		}
		if (reload_objects)
			reload_all_objects();
		else
			clear(false, false, false, -1);
	}

	return;
}

//clear all the instances in the plate, but keep the plates
void PartPlateList::clear(bool delete_plates, bool release_print_list, bool except_locked, int plate_index)
{
	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		PartPlate* plate = m_plate_list[i];
		assert(plate != NULL);

		if (except_locked && plate->is_locked())
			plate->clear(false);
		else if ((plate_index != -1) && (plate_index != i))
			plate->clear(false);
		else
			plate->clear();
		if (delete_plates)
			delete plate;
	}

	if (delete_plates)
	{
		//also delete print related to the plate
		m_plate_list.clear();
		m_current_plate = 0;
	}

	if (release_print_list)
	{
		for (std::map<int, PrintBase*>::iterator it = m_print_list.begin(); it != m_print_list.end(); ++it)
		{
			PrintBase* print = it->second;
			assert(print != NULL);

			delete print;
		}
		m_print_list.clear();
		for (std::map<int, GCodeResult*>::iterator it = m_gcode_result_list.begin(); it != m_gcode_result_list.end(); ++it)
		{
			GCodeResult* gcode = it->second;
			assert(gcode != NULL);

			delete gcode;
		}
		m_gcode_result_list.clear();
	}

	unprintable_plate.clear();
}

//clear all the instances in the plate, and delete the plates, only keep the first default plate
void PartPlateList::reset(bool do_init)
{
	clear(true, false);

	//m_plate_list.clear();

	if (do_init)
		init();

	return;
}

//reset partplate to init states
void PartPlateList::reinit()
{
	clear(true, true);

	init();

	//reset plate 0's position
	Vec2d pos = compute_shape_position(0, m_plate_cols);
	m_plate_list[0]->set_shape(m_shape, m_exclude_areas, pos, m_height_to_lid, m_height_to_rod);
	//reset unprintable plate's position
	Vec3d origin2 = compute_origin_for_unprintable();
	unprintable_plate.set_pos_and_size(origin2, m_plate_width, m_plate_depth, m_plate_height, false);
	//re-calc the bounding boxes
	calc_bounding_boxes();

	return;
}

/*basic plate operations*/
//create an empty plate, and return its index
//these model instances which are not in any plates should not be affected also
int PartPlateList::create_plate(bool adjust_position)
{
	PartPlate* plate = NULL;
	Vec3d origin;
	int new_index;

	// In CLI mode there is no GUI plater/preset bundle yet; skip the GUI-only
	// belt guard and let the loaded print config drive slicing.
	if (m_plater && wxGetApp().preset_bundle && wxGetApp().preset_bundle->machine_is_belt())
		if (m_plate_list.size() >= 1)
			return -1;

	new_index = m_plate_list.size();
	if (new_index >= MAX_PLATES_COUNT)
		return -1;
	int cols = compute_colum_count(new_index + 1);
	int old_cols = compute_colum_count(new_index);

	origin = compute_origin(new_index, cols);
	plate = new PartPlate(this, origin, m_plate_width, m_plate_depth, m_plate_height, m_plater, m_model, true, printer_technology);
	assert(plate != NULL);

	if (printer_technology == ptFFF)
	{
		Print* print = new Print();
		GCodeResult* gcode = new GCodeResult();
		m_print_list.emplace(m_print_index, print);
		m_gcode_result_list.emplace(m_print_index, gcode);
		plate->set_print(print, gcode, m_print_index);
		m_print_index++;
	}

	plate->set_index(new_index);
	Vec2d pos = compute_shape_position(new_index, cols);
	plate->set_shape(m_shape, m_exclude_areas, pos, m_height_to_lid, m_height_to_rod);
	m_plate_list.emplace_back(plate);
	update_plate_cols();
	if (old_cols != cols)
	{
		BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(":old_cols %1% -> new_cols %2%") % old_cols % cols;
		//update the origin of each plate
		update_all_plates_pos_and_size(adjust_position, false);
		set_shapes(m_shape, m_exclude_areas, m_logo_texture_filename, m_height_to_lid, m_height_to_rod);

		if (m_plater) {
			Vec2d pos = compute_shape_position(m_current_plate, cols);
			m_plater->set_bed_position(pos);
		}
	}
	else
	{
		BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": the same cols %1%") % old_cols;
		Vec3d origin2 = compute_origin_for_unprintable();
		unprintable_plate.set_pos_and_size(origin2, m_plate_width, m_plate_depth, m_plate_height, false);

		//update bounding_boxes
		calc_bounding_boxes();
	}

	// update wipe tower config
	if (m_plater) {
		// In GUI mode
        set_default_wipe_tower_pos_for_plate(new_index);
	}

	unprintable_plate.set_index(new_index+1);

	//reload all objects here
	if (adjust_position)
		construct_objects_list_for_new_plate(new_index);

	if (m_plater) {
		// In GUI mode
		wxGetApp().obj_list()->on_plate_added(plate);
	}

	BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(":created a new plate %1%") % new_index;
	return new_index;
}

//destroy print's objects and results
int PartPlateList::destroy_print(int print_index)
{
	int result = 0;

	if (print_index >= 0)
	{
		std::map<int, PrintBase*>::iterator it = m_print_list.find(print_index);
		if (it != m_print_list.end())
		{
			BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(":delete Print %1% for print_index %2%") % it->second % print_index;
			delete it->second;
			m_print_list.erase(it);
		}
		else
		{
			BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":can not find Print for print_index %1%") % print_index;
			result = -1;
		}
		std::map<int, GCodeResult*>::iterator it2 = m_gcode_result_list.find(print_index);
		if (it2 != m_gcode_result_list.end())
		{
			BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(":delete GCodeResult %1% for print_index %2%") % it2->second % print_index;
			delete it2->second;
			m_gcode_result_list.erase(it2);
		}
		else
		{
			BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":can not find GCodeResult for print_index %1%") % print_index;
			result = -1;
		}
	}

	return result;
}

//delete a plate by index
//keep its instance at origin position and add them into next plate if have
//update the plate index and position after it
int PartPlateList::delete_plate(int index)
{
	int ret = 0;
	PartPlate* plate = NULL;

	BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(":delete plate %1%, count %2%") % index % m_plate_list.size();
	if (index >= m_plate_list.size())
	{
		BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":can not find plate");
		return -1;
	}
	if (m_plate_list.size() <= 1)
	{
		BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":only one plate left, can not delete");
		return -1;
	}

	plate = m_plate_list[index];
	if (index != plate->get_index())
	{
		BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":plate %1%, has an invalid index %2%") % index % plate->get_index();
		return -1;
	}

	if (m_plater) {
		// In GUI mode
		// BBS: add wipe tower logic
		DynamicConfig& proj_cfg = wxGetApp().preset_bundle->project_config;
		ConfigOptionFloats* wipe_tower_x = proj_cfg.opt<ConfigOptionFloats>("wipe_tower_x");
		ConfigOptionFloats* wipe_tower_y = proj_cfg.opt<ConfigOptionFloats>("wipe_tower_y");
		// wipe_tower_x and wip_tower_y may be less than plate count in the following case:
		// 1. wipe_tower is enabled after creating new plates
		// 2. wipe tower is not enabled
		if (index < wipe_tower_x->values.size())
			wipe_tower_x->values.erase(wipe_tower_x->values.begin() + index);
		if (index < wipe_tower_y->values.size())
			wipe_tower_y->values.erase(wipe_tower_y->values.begin() + index);
	}

	int cols = compute_colum_count(m_plate_list.size() - 1);
	int old_cols = compute_colum_count(m_plate_list.size());

	m_plate_list.erase(m_plate_list.begin() + index);
	update_plate_cols();
	//update this plate
	//move this plate's instance to the end
	Vec3d current_origin;
	current_origin = compute_origin_for_unprintable();
	plate->set_pos_and_size(current_origin, m_plate_width, m_plate_depth, m_plate_height, true);

	//update the plates after it
	for (unsigned int i = index; i < (unsigned int)m_plate_list.size(); ++i)
	{
		PartPlate* plate = m_plate_list[i];
		assert(plate != NULL);

		plate->set_index(i);
		Vec3d origin = compute_origin(i, m_plate_cols);
		plate->set_pos_and_size(origin, m_plate_width, m_plate_depth, m_plate_height, true);

		//update render shapes
		Vec2d pos = compute_shape_position(i, m_plate_cols);
		plate->set_shape(m_shape, m_exclude_areas, pos, m_height_to_lid, m_height_to_rod);
	}

	//update current_plate if delete current
	if (m_current_plate == index && index == 0) {
		select_plate(0);
	}
	else if (m_current_plate >= index) {
		select_plate(m_current_plate - 1);
	}
	else {
		//delete the plate behind current, just need to update the position of Bed3D
		Vec2d pos = compute_shape_position(m_current_plate, m_plate_cols);
		if (m_plater)
			m_plater->set_bed_position(pos);
	}

	unprintable_plate.set_index(m_plate_list.size());

	if (old_cols != cols)
	{
		//update the origin of each plate
		update_all_plates_pos_and_size();
		set_shapes(m_shape, m_exclude_areas, m_logo_texture_filename, m_height_to_lid, m_height_to_rod);
	}
	else
	{
		//update the position of the unprintable plate
		Vec3d origin2 = compute_origin_for_unprintable();
		unprintable_plate.set_pos_and_size(origin2, m_plate_width, m_plate_depth, m_plate_height, true);

		//update bounding_boxes
		calc_bounding_boxes();
	}

	plate->move_instances_to(*(m_plate_list[m_plate_list.size()-1]), unprintable_plate);
	//destroy the print object
	int print_index;
	plate->get_print(nullptr, nullptr, &print_index);
	destroy_print(print_index);

	delete plate;

    // FIX: context of BackgroundSliceProcess and gcode preview need to be updated before ObjectList::reload_all_plates().
#if 0
	if (m_plater != nullptr) {
		// In GUI mode
		wxGetApp().obj_list()->reload_all_plates();
	}
#endif
	return ret;
}

void PartPlateList::delete_selected_plate()
{
	delete_plate(m_current_plate);
}

//get a plate pointer by index
PartPlate* PartPlateList::get_plate(int index)
{
	PartPlate* plate = NULL;

	if (index >= m_plate_list.size())
	{
		BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":can not find index %1%, size %2%") % index % m_plate_list.size();
		return NULL;
	}

	plate = m_plate_list[index];
	assert(plate != NULL);

	return plate;
}

PartPlate* PartPlateList::get_selected_plate()
{
	if (m_current_plate < 0 || m_current_plate >= m_plate_list.size()) {
		BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":can not find m_current_plate  %1%, size %2%") % m_current_plate % m_plate_list.size();
		return NULL;
	}
	return m_plate_list[m_current_plate];
}

std::vector<PartPlate*> PartPlateList::get_nonempty_plate_list()
{
	std::vector<PartPlate*> nonempty_plate_list;
	for (auto plate : m_plate_list){
		if (plate->get_extruders().size() != 0) {
			nonempty_plate_list.push_back(plate);
		}
	}
	return nonempty_plate_list;
}

std::vector<const GCodeProcessorResult*> PartPlateList::get_nonempty_plates_slice_results() {
	std::vector<const GCodeProcessorResult*> nonempty_plates_slice_result;
	for (auto plate : get_nonempty_plate_list()) {
		nonempty_plates_slice_result.push_back(plate->get_slice_result());
	}
	return nonempty_plates_slice_result;
}

std::set<int> PartPlateList::get_extruders(bool conside_custom_gcode) const
{
    int plate_count = get_plate_count();
    std::set<int> extruder_ids;

    for (size_t i = 0; i < plate_count; i++) {
        auto plate_extruders = m_plate_list[i]->get_extruders(conside_custom_gcode);
        extruder_ids.insert(plate_extruders.begin(), plate_extruders.end());
    }

    return extruder_ids;
}

std::set<int> PartPlateList::get_potential_physical_extruders(bool conside_custom_gcode) const
{
    std::set<int> extruder_ids;
    const int plate_count = get_plate_count();
    for (int i = 0; i < plate_count; ++i) {
        const std::vector<int> plate_extruders =
            m_plate_list[size_t(i)]->get_potential_physical_extruders(conside_custom_gcode);
        extruder_ids.insert(plate_extruders.begin(), plate_extruders.end());
    }
    return extruder_ids;
}


//select plate
int PartPlateList::select_plate(int index)
{
	const std::lock_guard<std::mutex> local_lock(m_plates_mutex);
	if (m_plate_list.empty() || index >= m_plate_list.size()) {
		return -1;
	}

	// BBS: erase unnecessary snapshot
	if (get_curr_plate_index() != index && m_intialized) {
		if (m_plater)
			m_plater->take_snapshot("select partplate!");
	}

	std::vector<PartPlate *>::iterator it = m_plate_list.begin();
	for (it = m_plate_list.begin(); it != m_plate_list.end(); it++) {
		(*it)->set_unselected();
	}

	m_current_plate = index;
	m_plate_list[m_current_plate]->set_selected();

	//BBS
	if(m_model)
		m_model->curr_plate_index = index;

	//BBS update bed origin
	if (m_intialized && m_plater) {
		Vec2d pos = compute_shape_position(index, m_plate_cols);
        m_plater->set_bed_position(pos);
		//wxQueueEvent(m_plater, new SimpleEvent(EVT_GLCANVAS_PLATE_SELECT));
	}

    if (m_plater)
        Slic3r::GUI::NotifyAIChatSceneChanged();
	return 0;
}

void PartPlateList::set_hover_id(int id)
{
	int index = id / PartPlate::GRABBER_COUNT;
	int sub_hover_id = id % PartPlate::GRABBER_COUNT;
	m_plate_list[index]->set_hover_id(sub_hover_id);
}

void PartPlateList::reset_hover_id()
{
	const std::lock_guard<std::mutex> local_lock(m_plates_mutex);
	std::vector<PartPlate*>::iterator it = m_plate_list.begin();
	for (it = m_plate_list.begin(); it != m_plate_list.end(); it++) {
		(*it)->set_hover_id(-1);
	}
}

bool PartPlateList::intersects(const BoundingBoxf3& bb)
{
	bool result = false;
	std::vector<PartPlate*>::iterator it = m_plate_list.begin();
	for (it = m_plate_list.begin(); it != m_plate_list.end(); it++) {
		if ((*it)->intersects(bb)) {
			result = true;
		}
	}
	return result;
}

bool PartPlateList::contains(const BoundingBoxf3& bb)
{
	bool result = false;
	std::vector<PartPlate*>::iterator it = m_plate_list.begin();
	for (it = m_plate_list.begin(); it != m_plate_list.end(); it++) {
		if ((*it)->contains(bb)) {
			result = true;
		}
	}
	return result;
}

double PartPlateList::plate_stride_x()
{
	//const auto plate_shape = Slic3r::Polygon::new_scale(m_shape);
	//double plate_width = plate_shape.bounding_box().size().x();
	//return unscaled<double>((1. + LOGICAL_PART_PLATE_GAP) * plate_width);
	return m_plate_width * (1. + LOGICAL_PART_PLATE_GAP);
}

double PartPlateList::plate_stride_y()
{
	//const auto plate_shape = Slic3r::Polygon::new_scale(m_shape);
	//double plate_depth = plate_shape.bounding_box().size().y();
	//return unscaled<double>((1. + LOGICAL_PART_PLATE_GAP) * plate_depth);
	return m_plate_depth * (1. + LOGICAL_PART_PLATE_GAP);
}

//get the plate counts, not including the invalid plate
int PartPlateList::get_plate_count() const
{
	int ret = 0;

	ret = m_plate_list.size();

	return ret;
}

//update the plate cols due to plate count change
void PartPlateList::update_plate_cols()
{
	m_plate_count = m_plate_list.size();

	m_plate_cols = compute_colum_count(m_plate_count);
	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(":m_plate_count %1%, m_plate_cols change to %2%") % m_plate_count % m_plate_cols;
	return;
}

void PartPlateList::update_all_plates_pos_and_size(bool adjust_position, bool with_unprintable_move, bool switch_plate_type, bool do_clear)
{
	Vec3d origin1, origin2;
	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		PartPlate* plate = m_plate_list[i];
		assert(plate != NULL);

		//compute origin1 for PartPlate
		origin1 = compute_origin(i, m_plate_cols);
		plate->set_pos_and_size(origin1, m_plate_width, m_plate_depth, m_plate_height, adjust_position, do_clear);

		// set default wipe pos when switch plate
        if (switch_plate_type && m_plater /*&& plate->get_used_extruders().size() <= 0*/) {
			set_default_wipe_tower_pos_for_plate(i);
		}
	}

	origin2 = compute_origin_for_unprintable();
	unprintable_plate.set_pos_and_size(origin2, m_plate_width, m_plate_depth, m_plate_height, with_unprintable_move);
}

//move the plate to position index
int PartPlateList::move_plate_to_index(int old_index, int new_index)
{
	int ret = 0, delta;
	Vec3d origin;


	if (old_index == new_index)
	{
		BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":should not happen, the same index %1%") % old_index;
		return -1;
	}

	if (old_index < new_index)
	{
		delta = 1;
	}
	else
	{
		delta = -1;
	}

	PartPlate* plate = m_plate_list[old_index];
	//update the plates between old_index and new_index
	for (unsigned int i = (unsigned int)old_index; i != (unsigned int)new_index; i = i + delta)
	{
		m_plate_list[i] = m_plate_list[i + delta];
		m_plate_list[i]->set_index(i);

		origin = compute_origin(i, m_plate_cols);
		m_plate_list[i]->set_pos_and_size(origin, m_plate_width, m_plate_depth, m_plate_height, true);
	}
	origin = compute_origin(new_index, m_plate_cols);
	m_plate_list[new_index] = plate;
	plate->set_index(new_index);
	plate->set_pos_and_size(origin, m_plate_width, m_plate_depth, m_plate_height, true);

	//update the new plate index
	m_current_plate = new_index;

	return ret;
}

//lock plate
int PartPlateList::lock_plate(int index, bool state)
{
	int ret = 0;
	PartPlate* plate = NULL;

	plate = get_plate(index);
	if (!plate)
	{
		BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(":can not get plate for index %1%, size %2%") % index % m_plate_list.size();
		return -1;
	}
	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(":lock plate %1%, to state %2%") % index % state;

	plate->lock(state);

	return ret;
}

//find plate by print index, return -1 if not found
int PartPlateList::find_plate_by_print_index(int print_index)
{
	int plate_index = -1;

	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		PartPlate* plate = m_plate_list[i];

		if (plate->m_print_index == print_index)
		{
			plate_index = i;
			break;
		}
	}

	return plate_index;
}

/*instance related operations*/
//find instance in which plate, return -1 when not found
//this function only judges whether it is intersect with plate
int PartPlateList::find_instance(int obj_id, int instance_id)
{
	int ret = -1;

	//update the plates after it
	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		PartPlate* plate = m_plate_list[i];
		assert(plate != NULL);

		if (plate->contain_instance(obj_id, instance_id))
			return i;
	}

	//return -1 for not found
	return ret;
}

/*instance related operations*/
//find instance in which plate, return -1 when not found
//this function only judges whether it is intersect with plate
int PartPlateList::find_instance(BoundingBoxf3& bounding_box)
{
	int ret = -1;

	//update the plates after it
	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		PartPlate* plate = m_plate_list[i];
		assert(plate != NULL);

		if (plate->intersects(bounding_box))
			return i;
	}

	//return -1 for not found
	return ret;
}

//this function not only judges whether it is intersect with plate, but also judges whether it is fully included in plate
//returns -1 when can not find any plate
int PartPlateList::find_instance_belongs(int obj_id, int instance_id)
{
	int ret = -1;

	//update the plates after it
	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		PartPlate* plate = m_plate_list[i];
		assert(plate != NULL);

		if (plate->contain_instance_totally(obj_id, instance_id))
			return i;
	}

	//return -1 for not found
	return ret;
}

// Reconcile settings whenever an object first enters a Plate whose effective
// configuration already enables Spiral vase. Keeping this at PartPlateList
// level covers both canvas movement and direct "move to Plate" entry points
// without affecting low-level add_instance() calls used during model rebuilds.
void PartPlateList::reconcile_spiral_vase_after_instance_added(PartPlate& plate, int obj_id, bool is_new)
{
    if (m_model == nullptr || obj_id < 0 || obj_id >= static_cast<int>(m_model->objects.size()))
        return;

    ModelObject* object = m_model->objects[obj_id];
    if (object == nullptr || !plate.get_spiral_vase_mode())
        return;

    // Mirror the effective configuration used by slicing rather than requiring
    // every compatible value to exist as a raw object override.
    DynamicPrintConfig effective_config =
        wxGetApp().preset_bundle->prints.get_edited_preset().config;
    effective_config.apply(*plate.config(), true);
    effective_config.apply(object->config.get(), true);

    Plater* plater = wxGetApp().plater();
    TabPrintPlate* plate_tab = dynamic_cast<TabPrintPlate*>(wxGetApp().plate_tab);
    const ModelObjectPtrs scoped_objects {object};
    const ZaaUiNormalizationRequest request {"spiral_mode", ZaaUiChangeScope::Plate, true};
    // Rejection must never write spiral_mode=false to the live Plate. The Plate
    // already owns the winning feature; this temporary config only absorbs a
    // defensive rejection from the shared executor.
    DynamicPrintConfig requested_config = *plate.config();
    bool conflict_unresolvable = false;
    const wxString conflict_message = plater == nullptr ? wxString() :
        plater->get_zaa_ui_conflict_message(
            request, scoped_objects, &requested_config, &conflict_unresolvable, true);

    if (conflict_unresolvable) {
        MessageDialog dialog(plater, conflict_message, _L("Resolve process parameter conflicts"), wxICON_WARNING | wxOK);
        dialog.ShowModal();
        return;
    }

    const bool needs_vase_adjustment =
        !(effective_config.opt_int("wall_loops") == 1 &&
          effective_config.opt_int("top_shell_layers") == 0 &&
          effective_config.option<ConfigOptionPercent>("sparse_infill_density")->value == 0 &&
          !effective_config.opt_bool("enable_support") &&
          effective_config.opt_int("enforce_support_layers") == 0 &&
          !effective_config.opt_bool("detect_thin_wall") &&
          !effective_config.opt_bool("overhang_reverse") &&
          effective_config.opt_enum<WallDirection>("wall_direction") == WallDirection::Auto &&
          effective_config.opt_enum<TimelapseType>("timelapse_type") == TimelapseType::tlTraditional &&
          !effective_config.opt_bool("z_direction_outwall_speed_continuous"));

    if (!conflict_message.empty()) {
        // Entering an existing Spiral Plate is a new user intent, but it is not
        // the same event as enabling Spiral. Confirm the complete plan before
        // changing object overrides or a project-wide Mixed setting.
        if (plate_tab == nullptr ||
            plate_tab->show_spiral_mode_settings_dialog(false, conflict_message, true) != wxID_YES)
            return;
    } else if (!is_new && needs_vase_adjustment && plate_tab != nullptr) {
        // Preserve the pre-existing informational path for non-mutex Vase
        // recommendations when an existing object is moved between Plates.
        plate_tab->show_spiral_mode_settings_dialog(true);
    }

    if (!conflict_message.empty() && plater != nullptr) {
        bool rejected = false;
        plater->apply_zaa_ui_normalization(
            request, scoped_objects, &requested_config, true, &rejected, true);
        if (rejected)
            return;
    }

    if (needs_vase_adjustment)
        plate.set_vase_mode_related_object_config(obj_id);
}

//notify instance's update, need to refresh the instance in plates
//newly added or modified
int PartPlateList::notify_instance_update(int obj_id, int instance_id, bool is_new)
{
	int ret = 0, index;
	PartPlate* plate = NULL;
	ModelObject* object = NULL;

	if ((obj_id >= 0) && (obj_id < m_model->objects.size()))
	{
		object = m_model->objects[obj_id];
	}
	else if (obj_id >= 1000 && obj_id < 1000 + m_plate_count) {
		//wipe tower updates
		PartPlate* plate = m_plate_list[obj_id - 1000];
		plate->update_slice_result_valid_state( false );
		plate->thumbnail_data.reset();
        plate->no_light_thumbnail_data.reset();
		plate->top_thumbnail_data.reset();
		plate->pick_thumbnail_data.reset();

		return 0;
	}
    else
		return -1;

	BoundingBoxf3 boundingbox = object->instance_convex_hull_bounding_box(instance_id);

	BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": obj_id %1%, instance_id %2%") % obj_id % instance_id;
	index = find_instance(obj_id, instance_id);
	if (index != -1)
	{
		//found it added before
		BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": found it in previous plate %1%") % index;
		plate = m_plate_list[index];
		if (!plate->intersect_instance(obj_id, instance_id, &boundingbox))
		{
			//not include anymore, remove it from original plate
			BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": not in plate %1% anymore, remove it") % index;
			plate->remove_instance(obj_id, instance_id);
		}
		else
		{
			BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": still in original plate %1%, no need to be updated") % index;
			plate->update_instance_exclude_status(obj_id, instance_id, &boundingbox);
			plate->update_states();
			plate->update_slice_result_valid_state();
			plate->thumbnail_data.reset();
            plate->no_light_thumbnail_data.reset();
			plate->top_thumbnail_data.reset();
			plate->pick_thumbnail_data.reset();
			return 0;
		}
		plate->update_slice_result_valid_state();
		plate->thumbnail_data.reset();
        plate->no_light_thumbnail_data.reset();
		plate->top_thumbnail_data.reset();
		plate->pick_thumbnail_data.reset();
	}
	else if (unprintable_plate.contain_instance(obj_id, instance_id))
	{
		//found it in the unprintable plate
		BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": found it in unprintable plate");
		if (!unprintable_plate.intersect_instance(obj_id, instance_id, &boundingbox))
		{
			//not include anymore, remove it from original plate
			BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": not in unprintable plate anymore, remove it");
			unprintable_plate.remove_instance(obj_id, instance_id);
		}
		else
		{
			BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": still in unprintable plate, no need to be updated");
			return 0;
		}
	}

	//try to find a new plate
	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		PartPlate* plate = m_plate_list[i];
		assert(plate != NULL);

		if (plate->intersect_instance(obj_id, instance_id, &boundingbox))
		{
			//found a new plate, add it to plate
			plate->add_instance(obj_id, instance_id, false, &boundingbox);

			reconcile_spiral_vase_after_instance_added(*plate, obj_id, is_new);

			plate->update_slice_result_valid_state();
			plate->thumbnail_data.reset();
            plate->no_light_thumbnail_data.reset();
			plate->top_thumbnail_data.reset();
			plate->pick_thumbnail_data.reset();
			BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": add it to new plate %1%") % i;
			return 0;
		}
	}

	if (unprintable_plate.intersect_instance(obj_id, instance_id, &boundingbox))
	{
		//found in unprintable plate, add it to plate
		unprintable_plate.add_instance(obj_id, instance_id, false, &boundingbox);
		BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": add it to unprintable plate");
		return 0;
	}

	return 0;
}

//notify instance is removed
int PartPlateList::notify_instance_removed(int obj_id, int instance_id)
{
	int ret = 0, index, instance_to_delete = instance_id;
	PartPlate* plate = NULL;

	BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": obj_id %1%, instance_id %2%") % obj_id % instance_id;
	if (instance_id == -1) {
		instance_to_delete = 0;
	}
	index = find_instance(obj_id, instance_to_delete);
	if (index != -1)
	{
		//found it added before
		BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": found it in plate %1%, remove it") % index;
		plate = m_plate_list[index];
		plate->remove_instance(obj_id, instance_to_delete);
		plate->update_slice_result_valid_state();
		plate->thumbnail_data.reset();
        plate->no_light_thumbnail_data.reset();
		plate->top_thumbnail_data.reset();
		plate->pick_thumbnail_data.reset();
	}

	if (unprintable_plate.contain_instance(obj_id, instance_to_delete))
	{
		//found in unprintable plate, add it to plate
		unprintable_plate.remove_instance(obj_id, instance_to_delete);
		BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": found it in unprintable plate, remove it");
	}

	if (instance_id == -1) {
		//update all the obj_ids which is bigger
		for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
		{
			PartPlate* plate = m_plate_list[i];
			assert(plate != NULL);

			plate->update_object_index(obj_id, m_model->objects.size());
		}
		unprintable_plate.update_object_index(obj_id, m_model->objects.size());
	}

	return 0;
}

//add instance to special plate, need to remove from the original plate
//called from the right-mouse menu when a instance selected
int PartPlateList::add_to_plate(int obj_id, int instance_id, int plate_id)
{
	int ret = 0, index;
	PartPlate* plate = NULL;

	BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": plate_id %1%, found obj_id %2%, instance_id %3%") % plate_id % obj_id % instance_id;
	index = find_instance(obj_id, instance_id);
	if (index != -1)
	{
		//found it added before
		BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": found it in previous plate %1%") % index;
		if (index != plate_id)
		{
			//remove it from original plate first
			plate = m_plate_list[index];
			plate->remove_instance(obj_id, instance_id);
		}
		else
		{
			BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": already in this plate, no need to be added");
			return 0;
		}
	}
	else
	{
		BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": not added to plate before, add it to center");
	}
	plate = get_plate(plate_id);
	if (!plate)
	{
		BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(":can not get plate for index %1%, size %2%") % index % m_plate_list.size();
		return -1;
	}
	ret = plate->add_instance(obj_id, instance_id, true);
	if (ret == 0)
		reconcile_spiral_vase_after_instance_added(*plate, obj_id, false);

	return ret;
}

//reload all objects

void PartPlateList::determine_model_position(bool isClear)
{
    if (isClear)
    {
        for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
        {
            PartPlate* plate = m_plate_list[i];
            if (!plate)
                continue;

            //plate->clear();
            plate->obj_to_instance_set.clear();
            plate->instance_outside_set.clear();
            plate->m_ready_for_slice = true;
            plate->update_slice_result_valid_state(false);
        }
    }

    unsigned int i, j, k;
    for (i = 0; i < (unsigned int)m_model->objects.size(); ++i)
    {
        ModelObject* object = m_model->objects[i];
        for (j = 0; j < (unsigned int)object->instances.size(); ++j)
        {
            ModelInstance* instance = object->instances[j];
            BoundingBoxf3 boundingbox = object->instance_convex_hull_bounding_box(j);
            for (k = 0; k < (unsigned int)m_plate_list.size(); ++k)
            {
                PartPlate* plate = m_plate_list[k];
                assert(plate != NULL);

                if (plate->intersect_instance(i, j, &boundingbox))
                {
                    //found a new plate, add it to plate
                    plate->add_instance(i, j, false, &boundingbox);
                    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": found plate_id %1%, for obj_id %2%, instance_id %3%") % k % i % j;

                    //need to judge whether this instance has an outer part
                    /*if (plate->check_outside(i, j))
                    {
                        plate->m_ready_for_slice = false;
                    }*/
                    break;
                }
            }

            if ((k == m_plate_list.size()) && (unprintable_plate.intersect_instance(i, j, &boundingbox)))
            {
                //found in unprintable plate, add it to plate
                unprintable_plate.add_instance(i, j, false, &boundingbox);
                BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": found in unprintable plate, obj_id %1%, instance_id %2%") % i % j;
            }
        }
    }
}

int PartPlateList::reload_all_objects(bool except_locked, int plate_index)
{
	int ret = 0;
	unsigned int i, j, k;

	clear(false, false, except_locked, plate_index);

	BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": m_model->objects.size() is %1%") % m_model->objects.size();
	//try to find a new plate
    determine_model_position();

	return ret;
}

//reload objects for newly created plate
int PartPlateList::construct_objects_list_for_new_plate(int plate_index)
{
	int ret = 0;
	unsigned int i, j, k;
	PartPlate* new_plate = m_plate_list[plate_index];
	bool already_included;

	BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": m_model->objects.size() is %1%") % m_model->objects.size();
	unprintable_plate.clear();
	//try to find a new plate
	for (i = 0; i < (unsigned int)m_model->objects.size(); ++i)
	{
		ModelObject* object = m_model->objects[i];
		for (j = 0; j < (unsigned int)object->instances.size(); ++j)
		{
			ModelInstance* instance = object->instances[j];
			already_included = false;

			for (k = 0; k < (unsigned int)plate_index; ++k)
			{
				PartPlate* plate = m_plate_list[k];
				if (plate->contain_instance(i, j))
				{
					already_included = true;
					break;
				}
			}

			if (already_included)
				continue;

			BoundingBoxf3 boundingbox = object->instance_convex_hull_bounding_box(j);
			if (new_plate->intersect_instance(i, j, &boundingbox))
			{
				//found a new plate, add it to plate
				ret |= new_plate->add_instance(i, j, false, &boundingbox);
				BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": added to plate_id %1%, for obj_id %2%, instance_id %3%") % plate_index % i % j;

				continue;
			}

			if ( (unprintable_plate.intersect_instance(i, j, &boundingbox)))
			{
				//found in unprintable plate, add it to plate
				unprintable_plate.add_instance(i, j, false, &boundingbox);
				BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": found in unprintable plate, obj_id %1%, instance_id %2%") % i % j;
			}
		}
	}

	return ret;
}


//compute the plate index
int PartPlateList::compute_plate_index(arrangement::ArrangePolygon& arrange_polygon)
{
	int row, col;

	float col_value = (unscale<double>(arrange_polygon.translation(X))) / plate_stride_x();
	float row_value = (plate_stride_y() - unscale<double>(arrange_polygon.translation(Y))) / plate_stride_y();

	row = round(row_value);
	col = round(col_value);

	return row * m_plate_cols + col;
}

//preprocess a arrangement::ArrangePolygon, return true if it is in a locked plate
bool PartPlateList::preprocess_arrange_polygon(int obj_index, int instance_index, arrangement::ArrangePolygon& arrange_polygon, bool selected)
{
	bool locked = false;
	int lockplate_cnt = 0;

	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		if (m_plate_list[i]->contain_instance(obj_index, instance_index))
		{
			if (m_plate_list[i]->is_locked())
			{
				locked = true;
				arrange_polygon.bed_idx = i;
				arrange_polygon.row = i / m_plate_cols;
				arrange_polygon.col = i % m_plate_cols;
				arrange_polygon.translation(X) -= scaled<double>(plate_stride_x() * arrange_polygon.col);
				arrange_polygon.translation(Y) += scaled<double>(plate_stride_y() * arrange_polygon.row);
			}
			else
			{
				if (!selected)
				{
					//will be treated as fixeditem later
					arrange_polygon.bed_idx = i - lockplate_cnt;
					arrange_polygon.row = i / m_plate_cols;
					arrange_polygon.col = i % m_plate_cols;
					arrange_polygon.translation(X) -= scaled<double>(plate_stride_x() * arrange_polygon.col);
					arrange_polygon.translation(Y) += scaled<double>(plate_stride_y() * arrange_polygon.row);
				}
			}
			BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": obj_id %1% instance_id %2% already in plate %3%, locked %4%, row %5%, col %6%\n") % obj_index % instance_index % i % locked % arrange_polygon.row % arrange_polygon.col;
			return locked;
		}
		if (m_plate_list[i]->is_locked())
			lockplate_cnt++;
	}
	//not be contained by any plates
	if (!selected)
		arrange_polygon.bed_idx = PartPlateList::MAX_PLATES_COUNT;

	BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": not in any plates, bed_idx %1%, translation(x) %2%, (y) %3%") % arrange_polygon.bed_idx % unscale<double>(arrange_polygon.translation(X)) % unscale<double>(arrange_polygon.translation(Y));

	return locked;
}

//preprocess a arrangement::ArrangePolygon, return true if it is not in current plate
bool PartPlateList::preprocess_arrange_polygon_other_locked(int obj_index, int instance_index, arrangement::ArrangePolygon& arrange_polygon, bool selected)
{
	bool locked = false;

	if (selected)
	{
		//arrange_polygon.translation(X) -= scaled<double>(plate_stride_x() * m_current_plate);
	}
	else
	{
		locked = true;
		for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
		{
			if (m_plate_list[i]->contain_instance(obj_index, instance_index))
			{
				arrange_polygon.bed_idx = i;
				arrange_polygon.row = i / m_plate_cols;
				arrange_polygon.col = i % m_plate_cols;
				arrange_polygon.translation(X) -= scaled<double>(plate_stride_x() * arrange_polygon.col);
				arrange_polygon.translation(Y) += scaled<double>(plate_stride_y() * arrange_polygon.row);
				//BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": obj_id %1% instance_id %2% in plate %3%, locked %4%, row %5%, col %6%\n") % obj_index % instance_index % i % locked % arrange_polygon.row % arrange_polygon.col;
				return locked;
			}
		}
		arrange_polygon.bed_idx = PartPlateList::MAX_PLATES_COUNT;
	}
	return locked;
}

bool PartPlateList::preprocess_exclude_areas(arrangement::ArrangePolygons& unselected, int num_plates, float inflation)
{
	bool added = false;

	if (m_exclude_areas.size() > 0)
	{
		//has exclude areas
		PartPlate *plate = m_plate_list[0];

		for (int index = 0; index < plate->m_exclude_bounding_box.size(); index ++)
		{
			Polygon ap({
				{scaled(plate->m_exclude_bounding_box[index].min.x()), scaled(plate->m_exclude_bounding_box[index].min.y())},
				{scaled(plate->m_exclude_bounding_box[index].max.x()), scaled(plate->m_exclude_bounding_box[index].min.y())},
				{scaled(plate->m_exclude_bounding_box[index].max.x()), scaled(plate->m_exclude_bounding_box[index].max.y())},
				{scaled(plate->m_exclude_bounding_box[index].min.x()), scaled(plate->m_exclude_bounding_box[index].max.y())}
				});

			for (int j = 0; j < num_plates; j++)
			{
				arrangement::ArrangePolygon ret;
				ret.poly.contour = ap;
				ret.translation  = Vec2crd(0, 0);
				ret.rotation     = 0.0f;
				ret.is_virt_object = true;
				ret.bed_idx      = j;
				ret.height      = 1;
				ret.name = "ExcludedRegion" + std::to_string(index);
				ret.inflation = inflation;

				unselected.emplace_back(std::move(ret));
			}
			added = true;
		}
	}

	return added;
}

bool PartPlateList::preprocess_nonprefered_areas(arrangement::ArrangePolygons& regions, int num_plates, float inflation)
{
	bool added = false;

	std::vector<BoundingBoxf> nonprefered_regions;
	nonprefered_regions.emplace_back(Vec2d{ 18,0 }, Vec2d{ 240,15 }); // new extrusion & hand-eye calibration region

	//has exclude areas
	PartPlate* plate = m_plate_list[0];
	for (int index = 0; index < nonprefered_regions.size(); index++)
	{
		Polygon ap = scaled(nonprefered_regions[index]).polygon();
		for (int j = 0; j < num_plates; j++)
		{
			arrangement::ArrangePolygon ret;
			ret.poly.contour = ap;
			ret.translation = Vec2crd(0, 0);
			ret.rotation = 0.0f;
			ret.is_virt_object = true;
            ret.is_extrusion_cali_object = true;
			ret.bed_idx = j;
			ret.height = 1;
			ret.name = "NonpreferedRegion" + std::to_string(index);
			ret.inflation = inflation;

			regions.emplace_back(std::move(ret));
		}
		added = true;
	}
	return added;
}


//postprocess an arrangement::ArrangePolygon's bed index
void PartPlateList::postprocess_bed_index_for_selected(arrangement::ArrangePolygon& arrange_polygon)
{
	BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": bed_idx %1%, locked_plate %2%, translation(x) %3%, (y) %4%") % arrange_polygon.bed_idx % arrange_polygon.locked_plate % unscale<double>(arrange_polygon.translation(X)) % unscale<double>(arrange_polygon.translation(Y));

	if (arrange_polygon.bed_idx == -1)
	{
		//outarea for large object, can not process here for the plate number maybe increased later
		BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(": can not be arranged inside plate!");
		return;
	}

	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		if (m_plate_list[i]->is_locked())
		{
			BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": found locked_plate %1%, increate index by 1") % i;
			//arrange_polygon.translation(X) += scaled<double>(plate_stride_x());
			arrange_polygon.bed_idx += 1;
			//offset_x += scaled<double>(plate_stride_x());
		}
		else
		{
			//judge whether it is at the left side of the plate border
			if (arrange_polygon.bed_idx <= i)
			{
				BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(":found in plate_index %1%, bed_idx %2%") % i % arrange_polygon.bed_idx;
				return;
			}
		}
	}

	//create a new plate which can hold this arrange_polygon
	int plate_index = create_plate(false);

	while (plate_index != -1)
	{
		if (arrange_polygon.bed_idx <= plate_index)
		{
			BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(":new plate_index %1%, matches bed_idx %2%") % plate_index % arrange_polygon.bed_idx;
			break;
		}

		plate_index = create_plate(false);
	}

	return;
}

//postprocess an arrangement::ArrangePolygon's bed index
void PartPlateList::postprocess_bed_index_for_unselected(arrangement::ArrangePolygon& arrange_polygon)
{
	BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": bed_idx %1%, locked_plate %2%, translation(x) %3%, (y) %4%") % arrange_polygon.bed_idx % arrange_polygon.locked_plate % unscale<double>(arrange_polygon.translation(X)) % unscale<double>(arrange_polygon.translation(Y));

	if (arrange_polygon.bed_idx == PartPlateList::MAX_PLATES_COUNT)
		return;

	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		if (m_plate_list[i]->is_locked())
		{
			BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": found locked_plate %1%, increate index by 1") % i;
			//arrange_polygon.translation(X) += scaled<double>(plate_stride_x());
			arrange_polygon.bed_idx += 1;
			//offset_x += scaled<double>(plate_stride_x());
		}
		else
		{
			//judge whether it is at the left side of the plate border
			if (arrange_polygon.bed_idx <= i)
			{
				BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(":found in plate_index %1%, bed_idx %2%") % i % arrange_polygon.bed_idx;
				return;
			}
		}
	}

	return;
}

//postprocess an arrangement::ArrangePolygon, other instances are under locked states
void PartPlateList::postprocess_bed_index_for_current_plate(arrangement::ArrangePolygon& arrange_polygon)
{
	BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": bed_idx %1%, locked_plate %2%, translation(x) %3%, (y) %4%") % arrange_polygon.bed_idx % arrange_polygon.locked_plate % unscale<double>(arrange_polygon.translation(X)) % unscale<double>(arrange_polygon.translation(Y));

	if (arrange_polygon.bed_idx == -1)
	{
		//outarea for large object
		BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(": can not be arranged inside plate!");
	}
	else if (arrange_polygon.bed_idx == 0)
		arrange_polygon.bed_idx += m_current_plate;
	else
		arrange_polygon.bed_idx = m_plate_list.size();

	return;
}

//postprocess an arrangement::ArrangePolygon
void PartPlateList::postprocess_arrange_polygon(arrangement::ArrangePolygon& arrange_polygon, bool selected)
{
	BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": bed_idx %1%, selected %2%, translation(x) %3%, (y) %4%") % arrange_polygon.bed_idx % selected % unscale<double>(arrange_polygon.translation(X)) % unscale<double>(arrange_polygon.translation(Y));

	if ((selected) || (arrange_polygon.bed_idx != PartPlateList::MAX_PLATES_COUNT))
	{
		if (arrange_polygon.bed_idx == -1)
		{
			// outarea for large object
			arrange_polygon.bed_idx = m_plate_list.size();
			BoundingBox apbox = get_extents(arrange_polygon.transformed_poly());  // the item may have been rotated
			auto        apbox_size = apbox.size();

			arrange_polygon.translation(X) = 0.5 * apbox_size[0];
			arrange_polygon.translation(Y) = scaled<double>(static_cast<double>(m_plate_depth)) - 0.5 * apbox_size[1];
		}

		arrange_polygon.row = arrange_polygon.bed_idx / m_plate_cols;
		arrange_polygon.col = arrange_polygon.bed_idx % m_plate_cols;
		arrange_polygon.translation(X) += scaled<double>(plate_stride_x() * arrange_polygon.col);
		arrange_polygon.translation(Y) -= scaled<double>(plate_stride_y() * arrange_polygon.row);
	}
}

void PartPlateList::on_change_color_mode(bool is_dark)
{
	if (m_is_dark == is_dark)
		return;

	m_is_dark = is_dark;
	for (int i = 0; i < MAX_PLATE_COUNT; ++i) {
		m_idx_textures[i].reset();
	}
	generate_icon_textures();
}

/*rendering related functions*/
//render
void PartPlateList::render(const Transform3d& view_matrix, const Transform3d& projection_matrix, bool bottom, bool only_current, bool only_body, int hover_id,
	bool show_logo, bool show_grid)
{
	const std::lock_guard<std::mutex> local_lock(m_plates_mutex);
	std::vector<PartPlate*>::iterator it = m_plate_list.begin();

	int plate_hover_index = -1;
	int plate_hover_action = -1;
	if (hover_id != -1) {
		plate_hover_index = hover_id / PartPlate::GRABBER_COUNT;
		plate_hover_action = hover_id % PartPlate::GRABBER_COUNT;
	}

	if(m_idx_textures[0].get_id() == 0)
		generate_icon_textures();
	for (it = m_plate_list.begin(); it != m_plate_list.end(); it++) {
		int current_index = (*it)->get_index();
		if (only_current && (current_index != m_current_plate))
			continue;
		if (current_index == m_current_plate) {
			PartPlate::HeightLimitMode height_mode = (only_current)?PartPlate::HEIGHT_LIMIT_NONE:m_height_limit_mode;
			if (plate_hover_index == current_index)
                (*it)->render(view_matrix, projection_matrix, bottom, only_body, height_mode, plate_hover_action,m_verder, show_logo, show_grid);
			else
                (*it)->render(view_matrix, projection_matrix, bottom, only_body, height_mode, -1,m_verder, show_logo, show_grid);
		}
		else {
			if (plate_hover_index == current_index)
				(*it)->render(view_matrix, projection_matrix, bottom, only_body, PartPlate::HEIGHT_LIMIT_NONE, plate_hover_action,m_verder, show_logo, show_grid);
			else
                (*it)->render(view_matrix, projection_matrix, bottom, only_body, PartPlate::HEIGHT_LIMIT_NONE, -1, m_verder, show_logo, show_grid);
		}
	}
}


void PartPlateList::set_verder_type(int tp) {
	is_load_bedtype_textures = false;
	is_load_cali_texture = false;
	m_verder = tp;
}

void PartPlateList::register_raycasters_for_picking(GLCanvas3D& canvas)
{
    for (auto plate : m_plate_list)
        plate->register_raycasters_for_picking(canvas);
}

int PartPlateList::select_plate_by_obj(int obj_index, int instance_index)
{
	int ret = 0, index;
	PartPlate* plate = NULL;

	BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": obj_id %1%, instance_id %2%") % obj_index % instance_index;
	index = find_instance(obj_index, instance_index);
	if (index != -1)
	{
		//found it in plate
		BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": found it in plate %1%") % index;
		select_plate(index);
		return 0;
	}
	return -1;
}

void PartPlateList::calc_bounding_boxes()
{
	m_bounding_box.reset();
	std::vector<PartPlate*>::iterator it = m_plate_list.begin();
	for (it = m_plate_list.begin(); it != m_plate_list.end(); it++) {
		m_bounding_box.merge((*it)->get_bounding_box(true));
	}
}

void PartPlateList::select_plate_view()
{
	if (m_current_plate < 0 || m_current_plate >= m_plate_list.size()) return;

	Vec3d target = m_plate_list[m_current_plate]->get_bounding_box(false).center();
	Vec3d position(target.x(), target.y(), m_plater->get_camera().get_distance());
	m_plater->get_camera().look_at(position, target, Vec3d::UnitY());
	m_plater->get_camera().select_view("topfront");
}

bool PartPlateList::set_shapes(const Pointfs& shape, const Pointfs& exclude_areas, const std::string& texture_filename, float height_to_lid, float height_to_rod)
{
	const std::lock_guard<std::mutex> local_lock(m_plates_mutex);
	m_shape = shape;
	m_exclude_areas = exclude_areas;
	m_height_to_lid = height_to_lid;
	m_height_to_rod = height_to_rod;

	double stride_x = plate_stride_x();
	double stride_y = plate_stride_y();

	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		PartPlate* plate = m_plate_list[i];
		assert(plate != NULL);

		Vec2d pos;

		pos = compute_shape_position(i, m_plate_cols);
		plate->set_shape(shape, exclude_areas, pos, height_to_lid, height_to_rod);
	}
	if (wxTheApp && wxGetApp().preset_bundle)
		set_verder_type(wxGetApp().preset_bundle->get_current_vendor_type());
	calc_bounding_boxes();

	update_logo_texture_filename(texture_filename);

	return true;
}

void PartPlateList::update_logo_texture_filename(const std::string &texture_filename)
{
    auto check_texture = [](const std::string &texture) {
        boost::system::error_code ec; // so the exists call does not throw (e.g. after a permission problem)
        return !texture.empty() && (boost::algorithm::iends_with(texture, ".png") || boost::algorithm::iends_with(texture, ".svg")) && boost::filesystem::exists(texture, ec);
    };
    if (!texture_filename.empty() && !check_texture(texture_filename)) {
		m_logo_texture_filename = "";
        BOOST_LOG_TRIVIAL(error) << "Unable to load bed texture: " << texture_filename;
    } else
        m_logo_texture_filename = texture_filename;
}

/*slice related functions*/
//update current slice context into backgroud slicing process
void PartPlateList::update_slice_context_to_current_plate(BackgroundSlicingProcess& process)
{
	PartPlate* current_plate;

	current_plate = m_plate_list[m_current_plate];
	assert(current_plate != NULL);

	current_plate->update_slice_context(process);

	return;
}

//return the current fff print object
Print& PartPlateList::get_current_fff_print() const
{
	PartPlate* current_plate;
	Print* print;

	current_plate = m_plate_list[m_current_plate];
	//BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(":m_current_plate %1%, current_plate %2%") % m_current_plate % current_plate;
	assert(current_plate != NULL);

	current_plate->get_print((PrintBase **)&print, nullptr, nullptr);

	return *print;
}

//return the slice result
GCodeProcessorResult* PartPlateList::get_current_slice_result() const
{
	PartPlate* current_plate;

	current_plate = m_plate_list[m_current_plate];
	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(":m_current_plate %1%, current_plate %2%") % m_current_plate % current_plate;
	assert(current_plate != NULL);

	return current_plate->get_slice_result();
}

//invalid all the plater's slice result
void PartPlateList::invalid_all_slice_result()
{
	BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": plates count %1%") % m_plate_list.size();
	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		m_plate_list[i]->update_slice_result_valid_state(false);
	}

	return;
}

//check whether all plates's slice result valid
bool PartPlateList::is_all_slice_results_valid() const
{
	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		if (!m_plate_list[i]->is_slice_result_valid())
			return false;
	}
	return true;
}

//check whether all plates's slice result valid for print
bool PartPlateList::is_all_slice_results_ready_for_print() const
{
    bool res = false;

    for (unsigned int i = 0; i < (unsigned int) m_plate_list.size(); ++i) {
        if (!m_plate_list[i]->empty()) {
            if (m_plate_list[i]->is_all_instances_unprintable()) {
				continue;
			}
            if (!m_plate_list[i]->is_slice_result_ready_for_print()) {
				return false;
			}
        }
        if (m_plate_list[i]->is_slice_result_ready_for_print()) {
			res = true;
		}
    }

    return res;
}

//check whether all plates' slice result valid for export to file
bool PartPlateList::is_all_slice_result_ready_for_export() const
{
	bool res = false;

    for (unsigned int i = 0; i < (unsigned int) m_plate_list.size(); ++i) {
        if (!m_plate_list[i]->empty()) {
            if (m_plate_list[i]->is_all_instances_unprintable()) {
				continue;
			}
            if (!m_plate_list[i]->is_slice_result_ready_for_print()) {
				return false;
			}
        }
		else if(i == m_current_plate) {
			// if current selected plate is empty, return false
			return false;
		}

        if (m_plate_list[i]->is_slice_result_ready_for_print()) {
			if (!m_plate_list[i]->has_printable_instances()) {
				return false;
			}
			res = true;
		}
    }

    return res;
}

bool PartPlateList::is_are_the_slice_results_ready_to_export() const
{
	bool res = false;

    for (unsigned int i = 0; i < (unsigned int) m_plate_list.size(); ++i) {
        if (!m_plate_list[i]->empty()) {
            if (m_plate_list[i]->is_all_instances_unprintable()) {
				continue;
			}
            //if (!m_plate_list[i]->is_slice_result_ready_for_print()) {
			if(!m_plate_list[i]->is_slice_result_ready_for_export()) {
				continue;
			}
        }
        if (m_plate_list[i]->is_slice_result_ready_for_print()) {
			if (!m_plate_list[i]->has_printable_instances()) {
				continue;
			}
			res = true;
            break;
		}
    }

    return res;
}

//check whether all plates ready for slice
bool PartPlateList::is_all_plates_ready_for_slice() const
{
    for (const auto& plate : m_plate_list) {
        if (!plate->can_slice()) {
            return false;
        }
    }
    return !m_plate_list.empty();
}

//will create a plate and load gcode, return the plate index
int PartPlateList::create_plate_from_gcode_file(const std::string& filename)
{
	int ret = 0;

	return ret;
}

void PartPlateList::get_sliced_result(std::vector<bool>& sliced_result, std::vector<std::string>& gcode_paths)
{
	sliced_result.resize(m_plate_list.size());
	gcode_paths.resize(m_plate_list.size());

	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		sliced_result[i] = m_plate_list[i]->m_slice_result_valid;
		gcode_paths[i] = m_plate_list[i]->m_tmp_gcode_path;
	}
}
//rebuild data which are not serialized after de-serialize
int PartPlateList::rebuild_plates_after_deserialize(std::vector<bool>& previous_sliced_result, std::vector<std::string>& previous_gcode_paths)
{
	int ret = 0;

	// use current bed info to update plate size, fix undo problem when  change different printer
	const DynamicPrintConfig* config       = this->m_plater->config();
	float plate_height                    = config->opt_float("printable_height");

	int plate_width = m_plate_width;
	int plate_depth = m_plate_depth;

	// Keep the restored dimensions if no printable geometry is available. The rendered frame may be larger.
	DynamicPrintConfig fallback_config;
	const ConfigOptionPoints* printable_area = config->opt<ConfigOptionPoints>("printable_area");
	if (printable_area == nullptr && wxGetApp().preset_bundle != nullptr) {
		fallback_config = wxGetApp().preset_bundle->full_config();
		printable_area = fallback_config.opt<ConfigOptionPoints>("printable_area");
	}

	if (printable_area != nullptr && printable_area->size() > 0) {
		const Vec2d bed_size = get_extents(printable_area->values).size();
		plate_width = static_cast<int>(std::lround(bed_size.x()));
		plate_depth = static_cast<int>(std::lround(bed_size.y()));
	} else if (m_plater->bed().build_volume().valid()) {
		const Vec3d bed_size = m_plater->bed().build_volume().bounding_volume().size();
		plate_width = static_cast<int>(std::lround(bed_size.x()));
		plate_depth = static_cast<int>(std::lround(bed_size.y()));
	}

	if ((m_plate_width != plate_width) || (m_plate_depth != plate_depth) || (m_plate_height != plate_height)) {
		m_plate_width = plate_width;
		m_plate_depth = plate_depth;
		m_plate_height = plate_height;
        m_height_to_lid = config->opt_float("extruder_clearance_height_to_lid");
        m_height_to_rod = config->opt_float("extruder_clearance_height_to_rod");
	}

	BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": plates count %1%") % m_plate_list.size();
	// SoftFever: assign plater info first
    for (auto partplate : m_plate_list) {
        partplate->m_plater = this->m_plater;
        partplate->m_partplate_list = this;
        partplate->m_model = this->m_model;
        partplate->printer_technology = this->printer_technology;
    }
	update_plate_cols();
	update_all_plates_pos_and_size(false, false, false, false);
	set_shapes(m_shape, m_exclude_areas, m_logo_texture_filename, m_height_to_lid, m_height_to_rod);
	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		bool need_reset_print = false;
		//check the previous sliced result
		if (m_plate_list[i]->m_slice_result_valid) {
			if ((i >= previous_sliced_result.size()) || !previous_sliced_result[i])
				m_plate_list[i]->update_slice_result_valid_state(false);
		}
		if ((i < previous_gcode_paths.size())
			&& !previous_gcode_paths[i].empty()
			&& (m_plate_list[i]->m_tmp_gcode_path != previous_gcode_paths[i])) {
			if (boost::filesystem::exists(previous_gcode_paths[i])) {
				boost::nowide::remove(previous_gcode_paths[i].c_str());
				need_reset_print = true;
			}
		}

		std::map<int, PrintBase*>::iterator it = m_print_list.find(m_plate_list[i]->m_print_index);
		std::map<int, GCodeResult*>::iterator it2 = m_gcode_result_list.find(m_plate_list[i]->m_print_index);
		if (it != m_print_list.end())
		{
			//find it
			if (it2 == m_gcode_result_list.end())
			{
				//should not happen
				assert(0);
				BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(":can not find gcode result for plate %1%, print index %2%") % i % m_plate_list[i]->m_print_index;
				delete it->second;
				m_print_list.erase(it);
			}
			else
			{
				m_plate_list[i]->set_print(it->second, it2->second, m_plate_list[i]->m_print_index);
				it->second->set_plate_index(i);
				if (need_reset_print) {
					Print *print = dynamic_cast<Print*>(it->second);
					it2->second->reset();
					print->set_gcode_file_invalidated();
					if ((i == m_current_plate)&&m_plater)
						m_plater->reset_gcode_toolpaths();
				}
				continue;
			}
		}

		//can not find, create a new one
		Print* print = new Print();
		GCodeResult* gcode = new GCodeResult();
		m_print_list.emplace(m_print_index, print);
		m_gcode_result_list.emplace(m_print_index, gcode);
		m_plate_list[i]->set_print(print, gcode, m_print_index);
		print->set_plate_index(i);
		m_print_index++;
	}

	//go through the print list, and delete the one not used by plate
	std::map<int, PrintBase*>::iterator it = m_print_list.begin();
	int print_index;
	std::vector<int> delete_list;
	while (it != m_print_list.end())
	{
		print_index = it->first;

		int plate_index = find_plate_by_print_index(print_index);
		if (plate_index < 0)
		{
			delete_list.push_back(print_index);
		}
		it++;
	}

	for (unsigned int index = 0; index < delete_list.size(); index++)
	{
		destroy_print(delete_list[index]);
	}

	//update the bed's position
	Vec2d pos = compute_shape_position(m_current_plate, m_plate_cols);
	m_plater->set_bed_position(pos);

	//not used
	/*if (m_plate_width == 0)
	{
		BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": jump to the first init state, need to re-set size!");
		Vec3d max = m_plater->get_bed().get_bounding_box(false).max;
		Vec3d min = m_plater->get_bed().get_bounding_box(false).min;
		double z = m_plater->config()->opt_float("printable_height");
		reset_size(max.x() - min.x(), max.y() - min.y(), z);
	}*/
	return ret;
}

//retruct plates structures after auto-arrangement
int PartPlateList::rebuild_plates_after_arrangement(bool recycle_plates, bool except_locked, int plate_index)
{
	int ret = 0;

	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(":before rebuild, plates count %1%, recycle_plates %2%") % m_plate_list.size() % recycle_plates;

	// sort by arrange_order
	std::sort(m_model->objects.begin(), m_model->objects.end(), [](auto a, auto b) {return a->instances[0]->arrange_order < b->instances[0]->arrange_order; });
	//for (auto object : m_model->objects)
	//	std::sort(object->instances.begin(), object->instances.end(), [](auto a, auto b) {return a->arrange_order < b->arrange_order; });

	ret = reload_all_objects(except_locked, plate_index);

	if (recycle_plates)
	{
		for (unsigned int i = (unsigned int)m_plate_list.size() - 1; i > 0; --i)
		{
			if (m_plate_list[i]->empty()
				|| !m_plate_list[i]->has_printable_instances())
			{
				//delete it
				BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(":delete plate %1% for empty") % i;
				delete_plate(i);
			}
			else if (m_plate_list[i]->is_locked()) {
				continue;
			}
			else
			{
				break;
			}
		}
	}

#if 0
	if (m_plater != nullptr) {
		// In GUI mode
		wxGetApp().obj_list()->reload_all_plates();
	}
#endif

	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(":after rebuild, plates count %1%") % m_plate_list.size();
	return ret;
}

int PartPlateList::store_to_3mf_structure(PlateDataPtrs& plate_data_list, bool with_slice_info, int plate_idx)
{
	int ret = 0;

	plate_data_list.clear();
	plate_data_list.reserve(m_plate_list.size());
	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		PlateData* plate_data_item = new PlateData();
		plate_data_item->locked = m_plate_list[i]->m_locked;
		plate_data_item->plate_index = m_plate_list[i]->m_plate_index;
		plate_data_item->plate_name = m_plate_list[i]->get_plate_name();
		BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": plate %1% before load, width %2%, height %3%, size %4%!")
			%(i+1) %m_plate_list[i]->thumbnail_data.width %m_plate_list[i]->thumbnail_data.height %m_plate_list[i]->thumbnail_data.pixels.size();
		plate_data_item->plate_thumbnail.load_from(m_plate_list[i]->thumbnail_data);
		BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": plate %1% after load, width %2%, height %3%, size %4%!")
			%(i+1) %plate_data_item->plate_thumbnail.width %plate_data_item->plate_thumbnail.height %plate_data_item->plate_thumbnail.pixels.size();
		plate_data_item->config.apply(*m_plate_list[i]->config());

		if (m_plate_list[i]->no_light_thumbnail_data.is_valid())
			plate_data_item->no_light_thumbnail_file = "valid_no_light";
		if (m_plate_list[i]->top_thumbnail_data.is_valid())
			plate_data_item->top_file = "valid_top";
		if (m_plate_list[i]->pick_thumbnail_data.is_valid())
			plate_data_item->pick_file = "valid_pick";

		if (m_plate_list[i]->obj_to_instance_set.size() > 0)
		{
			for (std::set<std::pair<int, int>>::iterator it = m_plate_list[i]->obj_to_instance_set.begin(); it != m_plate_list[i]->obj_to_instance_set.end(); ++it)
				plate_data_item->objects_and_instances.emplace_back(it->first, it->second);
		}

		BOOST_LOG_TRIVIAL(info) << __FUNCTION__ <<boost::format(": plate %1%, gcode_filename=%2%, with_slice_info=%3%, slice_valid %4%, object item count %5%.")
			%i %m_plate_list[i]->m_gcode_result->filename % with_slice_info %m_plate_list[i]->is_slice_result_valid()%plate_data_item->objects_and_instances.size();

		if (with_slice_info) {
			if (m_plate_list[i]->get_slice_result() && m_plate_list[i]->is_slice_result_valid() &&
                !m_plate_list[i]->has_tower_overlap()) {
				// BBS only include current palte_idx
				if (plate_idx == i || plate_idx == PLATE_CURRENT_IDX || plate_idx == PLATE_ALL_IDX) {
					//load calibration thumbnail
					//if (m_plate_list[i]->cali_thumbnail_data.is_valid())
					//	plate_data_item->pattern_file = "valid_pattern";
					if (m_plate_list[i]->cali_bboxes_data.is_valid())
						plate_data_item->pattern_bbox_file = "valid_pattern_bbox";
					plate_data_item->gcode_file       = m_plate_list[i]->m_gcode_result->filename;
					plate_data_item->is_sliced_valid  = true;
					plate_data_item->gcode_prediction = std::to_string(
						(int) m_plate_list[i]->get_slice_result()->print_statistics.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal)].time);
					plate_data_item->toolpath_outside = m_plate_list[i]->m_gcode_result->toolpath_outside;
                    plate_data_item->timelapse_warning_code = m_plate_list[i]->m_gcode_result->timelapse_warning_code;
                    m_plate_list[i]->set_timelapse_warning_code(plate_data_item->timelapse_warning_code);
					plate_data_item->is_label_object_enabled = m_plate_list[i]->m_gcode_result->label_object_enabled;
					Print *print                      = nullptr;
					m_plate_list[i]->get_print((PrintBase **) &print, nullptr, nullptr);
					if (print) {
						const PrintStatistics &ps = print->print_statistics();
						if (ps.total_weight != 0.0) {
							CNumericLocalesSetter locales_setter;
							plate_data_item->gcode_weight =wxString::Format("%.2f", ps.total_weight).ToStdString();
						}
						plate_data_item->is_support_used = print->is_support_used();
					} else {
						BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format("print is null!");
					}
					//parse filament info
					plate_data_item->parse_filament_info(m_plate_list[i]->get_slice_result());
				} else {
					BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << "slice result = " << m_plate_list[i]->get_slice_result()
										<< ", result valid = " << m_plate_list[i]->is_slice_result_valid();
				}
			}
		}

		plate_data_list.push_back(plate_data_item);
	}
	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(":stored %1% plates!") % m_plate_list.size();

	return ret;
}

int PartPlateList::load_from_3mf_structure(PlateDataPtrs& plate_data_list)
{
	int ret = 0;

	if (plate_data_list.size() <= 0)
	{
		BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(":no plates, should not happen!");
		return -1;
	}
	clear(true, true);
	for (unsigned int i = 0; i < (unsigned int)plate_data_list.size(); ++i)
	{
		int index = create_plate(false);
		if (index == -1)
		{
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":create_plate failed, index=%1%, plate_data_list size=%2%") % i %plate_data_list.size();
            continue;
		}
		m_plate_list[index]->m_locked = plate_data_list[i]->locked;
		m_plate_list[index]->config()->apply(plate_data_list[i]->config);
        // Plate settings cannot override the selected printer's capability.
        m_plate_list[index]->config()->erase("prime_tower_toolchange_at_start");
		m_plate_list[index]->set_plate_name(plate_data_list[i]->plate_name);
		if (plate_data_list[i]->plate_index != index)
		{
			BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":plate index %1% seems invalid, skip it")% plate_data_list[i]->plate_index;
		}
		BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": plate %1%, gcode_file %2%, is_sliced_valid %3%, toolpath_outside %4%, is_support_used %5% is_label_object_enabled %6%")
			%i %plate_data_list[i]->gcode_file %plate_data_list[i]->is_sliced_valid %plate_data_list[i]->toolpath_outside %plate_data_list[i]->is_support_used %plate_data_list[i]->is_label_object_enabled;
		//load object and instance from 3mf
		//just test for file correct or not, we will rebuild later
		/*for (std::vector<std::pair<int, int>>::iterator it = plate_data_list[i]->objects_and_instances.begin(); it != plate_data_list[i]->objects_and_instances.end(); ++it)
			m_plate_list[index]->obj_to_instance_set.insert(std::pair(it->first, it->second));*/
		if (!plate_data_list[i]->gcode_file.empty()) {
			m_plate_list[index]->m_gcode_path_from_3mf = plate_data_list[i]->gcode_file;
		}
		GCodeResult* gcode_result = nullptr;
		PrintBase* fff_print = nullptr;
		m_plate_list[index]->get_print(&fff_print, &gcode_result, nullptr);
		PrintStatistics& ps = (dynamic_cast<Print*>(fff_print))->print_statistics();
		gcode_result->print_statistics.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal)].time = atoi(plate_data_list[i]->gcode_prediction.c_str());
		ps.total_weight = atof(plate_data_list[i]->gcode_weight.c_str());
		ps.total_used_filament = 0.f;
		for (auto filament_item: plate_data_list[i]->slice_filaments_info)
		{
			ps.total_used_filament += filament_item.used_m;
		}
		ps.total_used_filament *= 1000; //koef
		gcode_result->toolpath_outside = plate_data_list[i]->toolpath_outside;
		gcode_result->label_object_enabled = plate_data_list[i]->is_label_object_enabled;
        gcode_result->timelapse_warning_code = plate_data_list[i]->timelapse_warning_code;
        m_plate_list[index]->set_timelapse_warning_code(plate_data_list[i]->timelapse_warning_code);
		m_plate_list[index]->slice_filaments_info = plate_data_list[i]->slice_filaments_info;
		gcode_result->warnings = plate_data_list[i]->warnings;
		if (m_plater && !plate_data_list[i]->thumbnail_file.empty()) {
			BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": plate %1%, load thumbnail from %2%.")%(i+1) %plate_data_list[i]->thumbnail_file;
			if (boost::filesystem::exists(plate_data_list[i]->thumbnail_file)) {
				m_plate_list[index]->thumbnail_file = plate_data_list[i]->thumbnail_file;
				m_plate_list[index]->load_thumbnail_data(plate_data_list[i]->thumbnail_file, m_plate_list[index]->thumbnail_data);
				BOOST_LOG_TRIVIAL(info) << __FUNCTION__ <<boost::format(": plate %1% after load, width %2%, height %3%, size %4%!")
					%(i+1) %m_plate_list[index]->thumbnail_data.width %m_plate_list[index]->thumbnail_data.height %m_plate_list[index]->thumbnail_data.pixels.size();
			}
		}

		if (m_plater && !plate_data_list[i]->no_light_thumbnail_file.empty()) {
			if (boost::filesystem::exists(plate_data_list[i]->no_light_thumbnail_file)) {
				BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": plate %1%, load no_light_thumbnail_file from %2%.")%(i+1) %plate_data_list[i]->no_light_thumbnail_file;
				m_plate_list[index]->load_thumbnail_data(plate_data_list[i]->no_light_thumbnail_file, m_plate_list[index]->no_light_thumbnail_data);
			}
		}

		/*if (m_plater && !plate_data_list[i]->pattern_file.empty()) {
			if (boost::filesystem::exists(plate_data_list[i]->pattern_file)) {
				//no need to load pattern data currently
				//m_plate_list[index]->load_pattern_thumbnail_data(plate_data_list[i]->pattern_file);
			}
		}*/
		if (m_plater && !plate_data_list[i]->top_file.empty()) {
			if (boost::filesystem::exists(plate_data_list[i]->top_file)) {
				BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": plate %1%, load top_thumbnail from %2%.")%(i+1) %plate_data_list[i]->top_file;
				m_plate_list[index]->load_thumbnail_data(plate_data_list[i]->top_file, m_plate_list[index]->top_thumbnail_data);
			}
		}
		if (m_plater && !plate_data_list[i]->pick_file.empty()) {
			if (boost::filesystem::exists(plate_data_list[i]->pick_file)) {
				BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": plate %1%, load pick_thumbnail from %2%.")%(i+1) %plate_data_list[i]->pick_file;
				m_plate_list[index]->load_thumbnail_data(plate_data_list[i]->pick_file, m_plate_list[index]->pick_thumbnail_data);
			}
		}
		if (m_plater && !plate_data_list[i]->pattern_bbox_file.empty()) {
			if (boost::filesystem::exists(plate_data_list[i]->pattern_bbox_file)) {
				m_plate_list[index]->load_pattern_box_data(plate_data_list[i]->pattern_bbox_file);
			}
		}

	}
	print();
	ret = reload_all_objects();
	print();

	return ret;
}

//load gcode files
int PartPlateList::load_gcode_files()
{
	int ret = 0;

	//only do this while m_plater valid for gui mode
	if (!m_plater)
		return ret;

	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		if (!m_plate_list[i]->m_gcode_path_from_3mf.empty()) {
			//the same as plater::priv::update_print_volume_state();
			//BoundingBoxf3   print_volume = m_plate_list[i]->get_bounding_box(false);
			//print_volume.max(2) = this->m_plate_height;
			//print_volume.min(2) = -1e10;
			m_model->update_print_volume_state({m_plate_list[i]->get_shape(), (double)this->m_plate_height });

			if (!m_plate_list[i]->load_gcode_from_file(m_plate_list[i]->m_gcode_path_from_3mf))
				ret ++;
		}
	}

	BOOST_LOG_TRIVIAL(trace) << boost::format("totally got %1% gcode files") % ret;

	return ret;
}

void PartPlateList::print() const
{
	BOOST_LOG_TRIVIAL(trace) << __FUNCTION__ << boost::format("PartPlateList %1%, m_plate_count %2%, current_plate %3%, print_count %4%, current print index %5%, plate cols %6%") % this % m_plate_count % m_current_plate % m_print_list.size() % m_print_index % m_plate_cols;
	BOOST_LOG_TRIVIAL(trace) << boost::format("m_plate_width %1%, m_plate_depth %2%, m_plate_height %3%, plate count %4%\nplate list:") % m_plate_width % m_plate_depth % m_plate_height % m_plate_list.size();
	for (unsigned int i = 0; i < (unsigned int)m_plate_list.size(); ++i)
	{
		BOOST_LOG_TRIVIAL(trace) << boost::format("the %1%th plate") % i;
		m_plate_list[i]->print();
	}
	BOOST_LOG_TRIVIAL(trace) << boost::format("the unprintable plate:");
	unprintable_plate.print();

	flush_logs();
	return;
}

bool PartPlateList::is_load_bedtype_textures = false;
bool PartPlateList::is_load_cali_texture = false;

 PartPlateList::BedTextureInfo::TexturePart::TexturePart(const TexturePart& part)
{
    this->x        = part.x;
    this->y        = part.y;
    this->w        = part.w;
    this->h        = part.h;
    this->offset   = part.offset;
    this->buffer   = part.buffer;
    this->filename = part.filename;
    this->texture  = part.texture;
}

 PartPlateList::BedTextureInfo::TexturePart::TexturePart(float xx, float yy, float ww, float hh, std::string file)
{
    x        = xx;
    y        = yy;
    w        = ww;
    h        = hh;
    filename = file;
    texture  = nullptr;
    buffer   = nullptr;
    offset   = Vec2d(0, 0);
}

void PartPlateList::BedTextureInfo::TexturePart::update_buffer()
{
	if (w == 0 || h == 0) {
		return;
	}

	Pointfs rectangle;
	rectangle.push_back(Vec2d(x, y));
	rectangle.push_back(Vec2d(x+w, y));
	rectangle.push_back(Vec2d(x+w, y+h));
	rectangle.push_back(Vec2d(x, y+h));
	ExPolygon poly;

	for (const Vec2d& corner : rectangle) {
		const Vec2d p = corner + offset;
		poly.contour.append({scale_(p.x()), scale_(p.y())});
	}

	if (!buffer)
        buffer = new GLModel();

	buffer->reset();

	if (!init_model_from_poly(*buffer, poly, GROUND_Z)) {
		BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":Unable to create buffer triangles\n";
	}
}

void PartPlateList::BedTextureInfo::TexturePart::reset()
{
    if (texture) {
        texture->reset();
        delete texture;
    }
    if (buffer)
        delete buffer;
}

void PartPlateList::BedTextureInfo::reset()
{
    for (size_t i = 0; i < parts.size(); i++)
        parts[i].reset();
}

void PartPlateList::load_bedtype_textures()
{
	if (PartPlateList::is_load_bedtype_textures) 
		return;
	for (size_t i = 0; i < btCount; i++) {
        bed_texture_info[i].reset();
        bed_texture_info[i].parts.clear();
    }
	
	float base_width  = 256;
    float base_height = 256;
	auto  bed_ext = get_extents(m_shape);
	if (m_verder == VendorType::Marlin_BBL) {
        BedTextureInfo::TexturePart pc_part1(10, 130, 10, 110, "bbl_bed_pc_left.svg");
        BedTextureInfo::TexturePart pc_part2(74, -10, 148, 12, "bbl_bed_pc_bottom.svg");
        BedTextureInfo::TexturePart ep_part1(7.5, 90, 12.5, 150, "bbl_bed_ep_left.svg");
        BedTextureInfo::TexturePart ep_part2(74, -10, 148, 12, "bbl_bed_ep_bottom.svg");
        BedTextureInfo::TexturePart pei_part1(7.5, 50, 12.5, 190, "bbl_bed_pei_left.svg");
        BedTextureInfo::TexturePart pei_part2(74, -10, 148, 12, "bbl_bed_pei_bottom.svg");
        BedTextureInfo::TexturePart pte_part1(10, 80, 10, 160, "bbl_bed_pte_left.svg");
        BedTextureInfo::TexturePart pte_part2(74, -10, 148, 12, "bbl_bed_pte_bottom.svg");
        bed_texture_info[btPC].parts.push_back(pc_part1);
        bed_texture_info[btPC].parts.push_back(pc_part2);
        bed_texture_info[btEP].parts.push_back(ep_part1);
        bed_texture_info[btEP].parts.push_back(ep_part2);
        bed_texture_info[btPEI].parts.push_back(pei_part1);
        bed_texture_info[btPEI].parts.push_back(pei_part2);
        bed_texture_info[btPTE].parts.push_back(pte_part1);
        bed_texture_info[btPTE].parts.push_back(pte_part2);
	}
	else if (m_verder == VendorType::Creality){
		base_width = 220;
		base_height = 220;
        BedTextureInfo::TexturePart pc_part(-8.3, -22, 235, 250, "");
        bed_texture_info[btPC].parts.push_back(pc_part);
        bed_texture_info[btEP].parts.push_back(pc_part);
        bed_texture_info[btPEI].parts.push_back(pc_part);
        bed_texture_info[btPTE].parts.push_back(pc_part);
        bed_texture_info[btER].parts.push_back(pc_part);
	}

    int   bed_width = bed_ext.size()(0);
    int   bed_height = bed_ext.size()(1);
    float x_rate = bed_width / base_width;
    float y_rate = bed_height / base_height;

	if (wxGetApp().preset_bundle->machine_is_belt()) 
	{
        y_rate = y_rate > 1.0f ? 1.0f : y_rate;
    }

	GLint max_tex_size = OpenGLManager::get_gl_info().get_max_tex_size();
	GLint logo_tex_size = (max_tex_size < 2048) ? max_tex_size : 2048;
	for (int i = 0; i < (unsigned int)btCount; ++i) {
		for (int j = 0; j < bed_texture_info[i].parts.size(); j++) {
            bed_texture_info[i].parts[j].x *= x_rate;
            bed_texture_info[i].parts[j].y *= y_rate;
            bed_texture_info[i].parts[j].w *= x_rate;
            bed_texture_info[i].parts[j].h *= y_rate;
            bed_texture_info[i].parts[j].update_buffer();
			std::string filename = resources_dir() + "/images/" + bed_texture_info[i].parts[j].filename;
			if (boost::filesystem::exists(filename)) {
                auto& textu= PartPlateList::bed_texture_info[i].parts[j].texture;
				textu = new GLTexture();
				textu->load_from_png_svg_file(filename, true, false, true, logo_tex_size);
			}
		}
	}
	PartPlateList::is_load_bedtype_textures = true;
}

void PartPlateList::load_cali_textures()
{
	if (PartPlateList::is_load_cali_texture) 
		return;
    cali_texture_info.reset();
    cali_texture_info.parts.clear();
	if (m_verder==VendorType::Marlin_BBL)
	{
        BedTextureInfo::TexturePart cali_line(18, 2, 224, 16, "bbl_cali_lines.svg");
        cali_texture_info.parts.push_back(cali_line);
        GLint max_tex_size  = OpenGLManager::get_gl_info().get_max_tex_size();
        GLint logo_tex_size = (max_tex_size < 2048) ? max_tex_size : 2048;
        for (int j = 0; j < cali_texture_info.parts.size(); j++) {
            cali_texture_info.parts[j].update_buffer();
            std::string filename = resources_dir() + "/images/" + cali_texture_info.parts[j].filename;
            if (boost::filesystem::exists(filename)) {
                PartPlateList::cali_texture_info.parts[j].texture = new GLTexture();
                if (!PartPlateList::cali_texture_info.parts[j].texture->load_from_png_svg_file(filename, true, false, true, logo_tex_size)) {
                    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(": load cali texture from %1% failed!") % filename;
                }
            } else {
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(": load cali texture from %1% failed!") % filename;
            }
        }
	}
    for (int j = 0; j < cali_texture_info.parts.size(); j++) {
        cali_texture_info.parts[j].update_buffer();
        std::string filename = resources_dir() + "/images/" + cali_texture_info.parts[j].filename;
        if (boost::filesystem::exists(filename)) {
            PartPlateList::cali_texture_info.parts[j].texture = new GLTexture();
			PartPlateList::cali_texture_info.parts[j].texture->load_from_png_svg_file(
				filename, true, false, true, 0);
        }
    }
	PartPlateList::is_load_cali_texture = true;
}

}//end namespace GUI
}//end namespace slic3r
