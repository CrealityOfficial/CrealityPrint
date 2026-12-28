#include "NoWipeTowerMaterialChange.hpp"
#include "FlushReceiver/Plan.hpp"
#include "FlushReceiver/Motion.hpp"

#include "../Color.hpp"
#include "../ExtrusionEntityCollection.hpp"
#include "../Print.hpp"
#include "../Utils.hpp"
#include "../Layer.hpp"
#include "../PrintConfig.hpp"
#include "../Model.hpp"
#include "../ShortestPath.hpp"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <memory>
#include <set>
#include <sstream>

namespace Slic3r {

// Layer hooks execute both before and after the generated layer-change moves,
// outside set_extruder's state synchronizer. Admit only commands whose complete
// state change the hook emitter can mirror: literal E-only G92 E0. This changes
// an extrusion coordinate, never physical filament, retraction debt, addressing
// mode or XYZ. In particular, do not treat a reset as retraction recovery.
//
// Inspect the raw template for eligibility and the expanded script immediately
// before emission with the same parser. Template expressions and other commands
// cannot introduce untracked movement or persistent modes after plan creation.
bool support_flush_receiver_layer_hook_is_supported(const std::string& script, bool* resets_e)
{
    if (resets_e != nullptr)
        *resets_e = false;
    bool has_reset = false;
    std::istringstream lines(script);
    std::string line;
    while (std::getline(lines, line)) {
        line.erase(line.find(';') == std::string::npos ? line.size() : line.find(';'));
        size_t pos = line.find_first_not_of(" \t\r");
        if (pos == std::string::npos)
            continue;
        if (line.size() - pos < 4 || (line[pos] != 'G' && line[pos] != 'g') ||
            line[pos + 1] != '9' || line[pos + 2] != '2' ||
            line.find_first_of(" \t\r", pos + 3) != pos + 3)
            return false;
        pos = line.find_first_not_of(" \t\r", pos + 3);
        if (pos == std::string::npos || (line[pos] != 'E' && line[pos] != 'e'))
            return false;
        ++pos;
        if (pos < line.size() && (line[pos] == '+' || line[pos] == '-'))
            ++pos;
        // A decimal zero is intentionally narrower than strtod: hexadecimal,
        // exponents, NaN, placeholders, a second axis and concatenated commands
        // are outside the first adapter's literal G92 E0 capability contract.
        bool has_digit = false, has_decimal_point = false;
        while (pos < line.size()) {
            if (line[pos] == '0')
                has_digit = true;
            else if (line[pos] == '.' && !has_decimal_point)
                has_decimal_point = true;
            else
                break;
            ++pos;
        }
        if (!has_digit || line.find_first_not_of(" \t\r", pos) != std::string::npos)
            return false;
        has_reset = true;
    }
    if (resets_e != nullptr)
        *resets_e = has_reset;
    return true;
}

// Startup commands run before the ordinary writer preamble and before any
// receiver can be consumed. As with ordinary slicing, named initialization
// macros use the printer profile's standard firmware ABI: calibrated linear E,
// stable print coordinates, synchronous return and the declared tool mapping.
// Requiring a macro body here would also reject the factory startup used by
// normal printing, without proving the semantics of T or other firmware code.
//
// Export establishes a G21/G90/E-mode/flow/XY-plane boundary after startup.
// Visible calibration, coordinate-offset or untracked modal changes remain
// ineligible. Unknown macros INSIDE the later tool-change lifecycle are still
// rejected by its much narrower execution-state validator.
static bool receiver_start_script_is_supported(const std::string& script)
{
    std::istringstream lines(script);
    std::string line;
    while (std::getline(lines, line)) {
        line.erase(line.find(';') == std::string::npos ? line.size() : line.find(';'));
        const size_t first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos)
            continue;
        if (line[first] == '{') {
            const size_t last = line.find_last_not_of(" \t\r");
            const bool directive = line.compare(first, 4, "{if ") == 0 ||
                line.compare(first, 8, "{elseif ") == 0 ||
                line.compare(first, 6, "{else}") == 0 || line.compare(first, 7, "{endif}") == 0;
            if (!directive || last == std::string::npos || line[last] != '}' ||
                line.find('}', first) != last)
                return false;
            continue;
        }
        std::string command = line.substr(first, line.find_first_of(" \t\r", first) - first);
        std::transform(command.begin(), command.end(), command.begin(),
            [](unsigned char c) { return char(std::toupper(c)); });
        const bool numeric = command.size() > 1 &&
            (command[0] == 'G' || command[0] == 'M' || command[0] == 'T') &&
            std::isdigit(static_cast<unsigned char>(command[1]));
        if (!numeric) {
            // Startup tool selection can use a slicer placeholder. It is
            // expanded by the normal startup pipeline before the preamble.
            const bool template_tool = command.size() > 3 && command[0] == 'T' &&
                ((command[1] == '[' && command.back() == ']') ||
                 (command[1] == '{' && command.back() == '}'));
            if (template_tool)
                continue;
            if (command.empty() || !(std::isalpha(static_cast<unsigned char>(command[0])) || command[0] == '_') ||
                !std::all_of(command.begin(), command.end(), [](unsigned char c) { return std::isalnum(c) || c == '_'; }))
                return false;
            // These built-ins explicitly depart from the standard profile ABI;
            // ordinary named startup macros are not qualified by printer/name.
            if (command == "SET_GCODE_OFFSET" || command == "SET_KINEMATIC_POSITION" ||
                command == "SET_EXTRUDER_ROTATION_DISTANCE" || command == "SYNC_EXTRUDER_MOTION" ||
                command == "SAVE_GCODE_STATE" || command == "RESTORE_GCODE_STATE")
                return false;
            continue;
        }
        char* end = nullptr;
        const long number = std::strtol(command.c_str() + 1, &end, 10);
        if (*end != '\0')
            return false;
        if (command[0] == 'G') {
            switch (number) {
            case 0: case 1: case 2: case 3: case 4: case 17: case 21:
            case 28: case 29: case 90: case 91: case 92:
                break;
            default: return false;
            }
            if (number == 92 && line.find_first_of("XxYyZz", first + 1) != std::string::npos)
                return false;
        }
        if (command[0] == 'M') {
            if (number == 18 || number == 84 || number == 92 || number == 98 || number == 99 ||
                number == 120 || number == 121 || number == 206 || number == 218 || number == 290 ||
                number == 428 || number == 600 || number == 701 || number == 702 ||
                (number >= 810 && number <= 819))
                return false;
            if (number == 200 || number == 221) {
                const char axis = number == 200 ? 'D' : 'S';
                const size_t parameter = line.find_first_of(axis == 'D' ? "Dd" : "Ss", first + 1);
                if (parameter == std::string::npos)
                    return false;
                char* value_end = nullptr;
                const double value = std::strtod(line.c_str() + parameter + 1, &value_end);
                if (value_end == line.c_str() + parameter + 1 ||
                    (*value_end != '\0' && !std::isspace(static_cast<unsigned char>(*value_end))) ||
                    !std::isfinite(value) ||
                    std::abs(value - (number == 200 ? 0. : 100.)) > 1e-6)
                    return false;
            }
        }
    }
    return true;
}

bool with_tower_skeleton_capability(const PrintConfig& config) noexcept
{
    return with_tower_skeleton_capability(config.enable_prime_tower.value, config.prime_tower_toolchange_at_start.value);
}

bool no_tower_flush_capability(bool tower, bool in_plate) noexcept
{
    return !tower && in_plate;
}

NoTowerReceiverSelection no_tower_receiver_selection(const PrintConfig& config, const PrintObjectConfig& object)
{
    if (!no_tower_flush_capability(config.enable_prime_tower.value, config.prime_tower_toolchange_at_start.value))
        return {};
    // Ordinary infill flushing belongs to the with-tower pipeline. Ignore
    // stale project/object values here; they neither authorize model paths nor
    // conflict with the independent no-tower skeleton/support permissions.
    const auto model = object.flush_into_skeleton.value ? NoTowerModelReceiver::Skeleton : NoTowerModelReceiver::None;
    return {object.flush_into_support.value, model};
}

bool automatic_no_wipe_tower_model_receiving_enabled(const Print& print, const PrintObject& object)
{
    return no_tower_receiver_selection(print.config(), object.config()).model_enabled() &&
        automatic_no_wipe_tower_mode_enabled(print);
}

// Source permissions do not change this route: all-off and ineligible execution
// retain the full external fallback, never a legacy wipe override.
bool legacy_wiping_extrusions_enabled(const Print& print)
{
    // A camera-only tower must not reintroduce purge paths on skippable objects.
    return print.config().enable_prime_tower.value ||
        (!print.config().exclude_object.value && print.config().prime_tower_toolchange_at_start.value &&
         print.needs_timelapse_tower());
}

bool automatic_no_wipe_tower_mode_enabled(const Print& print)
{
    const auto& config = print.config();
    return no_tower_flush_capability(config.enable_prime_tower.value, config.prime_tower_toolchange_at_start.value) &&
        config.timelapse_type.value == TimelapseType::tlClose && print.no_tower_purge_extruder_count() > 1;
}

float no_wipe_tower_skin_infill_depth(float configured_depth_mm, float grayscale)
{
    return grayscale > 0.85f ? std::max(0.f, configured_depth_mm) : 0.f;
}

float no_wipe_tower_skin_infill_depth(const PrintConfig& print_config, const PrintRegionConfig& region_config, int wall_filament)
{
    const float configured_depth_mm = std::max(0.f, float(region_config.skin_infill_depth.value));
    if (configured_depth_mm == 0.f)
        return 0.f;

    // Always use the model's wall color, not an infill tool reassigned for purge.
    if (wall_filament <= 0 || size_t(wall_filament) > print_config.filament_colour.values.size())
        return 0.f;
    ColorRGB color;
    if (!decode_color(print_config.filament_colour.values[size_t(wall_filament - 1)], color))
        return 0.f;

    const float grayscale = std::clamp(0.2126f * color.r() + 0.7152f * color.g() + 0.0722f * color.b(), 0.f, 1.f);
    return no_wipe_tower_skin_infill_depth(configured_depth_mm, grayscale);
}

float no_wipe_tower_skin_infill_depth(const PrintConfig& print_config, const PrintRegionConfig& region_config)
{
    return no_wipe_tower_skin_infill_depth(print_config, region_config, region_config.wall_filament.value);
}

int no_wipe_tower_host_wall_filament(const LayerRegion& region)
{
    const int mapped_tool = region.perimeters.texture_mapping_extruder_override;
    return mapped_tool < 0 ? region.region().config().wall_filament.value : mapped_tool + 1;
}

float no_wipe_tower_skin_infill_depth(const PrintConfig& print_config, const LayerRegion& region)
{
    return no_wipe_tower_skin_infill_depth(print_config, region.region().config(), no_wipe_tower_host_wall_filament(region));
}

// The producer needs the plate's physical material set before parallel slicing.
// Delivery permissions, timelapse and material restrictions only affect execution.
struct NoTowerMaterialUsage {
    size_t purge_extruders = 0;
    bool   collect_support = false;
};

static NoTowerMaterialUsage no_tower_material_usage(const Print& print)
{
    const auto& config = print.config();
    const bool capable = no_tower_flush_capability(config.enable_prime_tower.value, config.prime_tower_toolchange_at_start.value);
    // Single-filament skin also uses the purge count on printers without in-plate changes.
    const bool count_for_purge = !config.enable_prime_tower.value &&
        config.print_sequence.value == PrintSequence::ByLayer && !config.spiral_mode.value;
    if (!capable && !count_for_purge)
        return {};

    const auto filaments = print.used_physical_extruders();
    NoTowerMaterialUsage usage;
    usage.collect_support = capable && filaments.size() > 1;
    if (!count_for_purge || config.filament_soluble.values.empty() || config.filament_is_support.values.empty())
        return usage;
    for (unsigned int filament : filaments)
        if (filament == 0 || filament > config.filament_diameter.size() ||
            config.filament_soluble.get_at(filament - 1) || config.filament_is_support.get_at(filament - 1))
            return usage;
    usage.purge_extruders = filaments.size();
    return usage;
}

bool Print::should_collect_support_receiver_metadata() const
{
    const int cached = m_cached_support_receiver_collection.load(std::memory_order_relaxed);
    return cached >= 0 ? cached != 0 : no_tower_material_usage(*this).collect_support;
}

size_t Print::no_tower_purge_extruder_count() const
{
    const int cached = m_cached_no_tower_extruder_count.load(std::memory_order_relaxed);
    return cached >= 0 ? size_t(cached) : no_tower_material_usage(*this).purge_extruders;
}

ScopeGuard Print::cache_no_tower_purge_mode()
{
    // The material count depends only on the model and configuration. All
    // parallel surface generators in this slice/export can share the result.
    if (m_cached_no_tower_extruder_count.load(std::memory_order_relaxed) >= 0)
        return {};
    ScopeGuard restore([this] {
        m_cached_no_tower_extruder_count.store(-1, std::memory_order_relaxed);
        m_cached_support_receiver_collection.store(-1, std::memory_order_relaxed);
    });
    const auto usage = no_tower_material_usage(*this);
    m_cached_support_receiver_collection.store(usage.collect_support, std::memory_order_relaxed);
    m_cached_no_tower_extruder_count.store(int(usage.purge_extruders), std::memory_order_relaxed);
    return restore;
}


bool uses_native_single_filament_skin(const Print& print)
{
    if (print.no_tower_purge_extruder_count() != 1 || print.config().flush_into_solid_skeleton.value ||
        print.has_prime_volume_solid_skeleton())
        return false;
    // A single-filament project may still explicitly request manual skeleton geometry.
    for (const PrintObject* object : print.objects())
        if (object->config().flush_into_objects.value || object->config().flush_into_skeleton.value)
            return false;
    return true;
}

bool FlushReceiver::global_eligibility(const Print& print, EligibilityIssues* issues)
{
    const auto& config = print.config();
    if (!automatic_no_wipe_tower_mode_enabled(print))
        return false;
    bool eligible = true;
    const auto require = [&](bool condition, const char* option, const char* message) {
        if (!condition) {
            eligible = false;
            if (issues != nullptr)
                issues->push_back({option, message});
        }
    };
    require(!config.enable_prime_tower.value, "enable_prime_tower", "Disable the prime tower to use this receiver strategy.");
    require(config.single_extruder_multi_material.value && config.nozzle_diameter.size() == 1,
        "single_extruder_multi_material", "Receivers require a single physical nozzle with multiple filaments.");
    const GCodeFlavor flavor = config.gcode_flavor.value;
    require(flavor == gcfKlipper || flavor == gcfMarlinLegacy || flavor == gcfMarlinFirmware,
        "gcode_flavor", "Receiver state synchronization currently supports Klipper and Marlin G-code.");
    require(config.print_sequence.value == PrintSequence::ByLayer, "print_sequence", "Receivers require printing by layer.");
    require(!config.spiral_mode.value, "spiral_mode", "Spiral mode does not provide receiver execution events.");
    // Printer presets retain this template while timelapse is off; GCode only
    // executes it when timelapse_type is not tlClose.
    require(config.timelapse_type.value == TimelapseType::tlClose,
        "timelapse_type", "Disable timelapse to use receivers.");
    require(!config.use_firmware_retraction.value, "use_firmware_retraction", "Firmware retraction cannot be included in the receiver E accounting.");
    require(receiver_start_script_is_supported(config.machine_start_gcode.value), "machine_start_gcode",
        "Startup G-code contains an unsupported explicit calibration, coordinate or modal change.");
    require(support_flush_receiver_layer_hook_is_supported(config.before_layer_change_gcode.value), "before_layer_change_gcode",
        "Before-layer G-code supports only comments and literal E-only G92 E0 resets.");
    require(support_flush_receiver_layer_hook_is_supported(config.layer_change_gcode.value), "layer_change_gcode",
        "Layer-change G-code supports only comments and literal E-only G92 E0 resets.");
    // ToolOrdering consumes structured layer switches on single-material objects
    // before planning and skips them when assigning executable layer scripts.
    // Keep the entire plate on the external route if any other event is present.
    const auto& model = print.model();
    const auto plate = model.plates_custom_gcodes.find(model.curr_plate_index);
    if (plate != model.plates_custom_gcodes.end() && !plate->second.gcodes.empty()) {
        const auto& events = plate->second.gcodes;
        const bool planned_switches = std::all_of(events.begin(), events.end(), [&](const CustomGCode::Item& event) {
            return event.type == CustomGCode::ToolChange && event.extruder > 0 &&
                size_t(event.extruder) <= config.filament_diameter.size();
        });
        require(planned_switches && print.object_runtime_extruders().size() == 1, "custom_gcode",
            "Only planned layer tool changes are supported by the receiver timeline.");
    }
    const bool have_material_flags = !config.filament_soluble.values.empty() && !config.filament_is_support.values.empty();
    require(have_material_flags, "filament_is_support", "Material compatibility information is incomplete.");
    const auto filaments = print.used_physical_extruders();
    require(filaments.size() >= 2, "filament", "No multi-filament tool-change demand is present.");
    if (have_material_flags) {
        bool compatible = true;
        for (unsigned int filament : filaments)
            compatible = compatible && filament != 0 && filament <= config.filament_diameter.size() &&
                !config.filament_soluble.get_at(filament - 1) && !config.filament_is_support.get_at(filament - 1) &&
                get_physical_nozzle_index(config, filament - 1) == 0;
        require(compatible, "filament_is_support", "Used filaments must be ordinary materials mapped to the same physical nozzle.");
    }
    return eligible;
}

bool no_wipe_tower_no_purge_mode_enabled(const Print& print)
{
    // Disabling the printer capability must not revive the retired automatic model route.
    return automatic_no_wipe_tower_mode_enabled(print);
}

bool flush_into_skeleton_packing_mode_enabled(const Print& print)
{
    const auto& config = print.config();
    if (!with_tower_skeleton_capability(config) ||
        config.print_sequence.value != PrintSequence::ByLayer ||
        config.spiral_mode.value)
        return false;

    const auto objects = print.objects();
    if (std::none_of(objects.begin(), objects.end(), [](const PrintObject* object) {
            return object != nullptr && object->config().flush_into_skeleton.value;
        }))
        return false;

    // Called from parallel fill generation as well as tool planning. Reading
    // actual paths here races with other layers clearing/rebuilding their fills.
    const std::set<unsigned int> physical_extruders = print.configured_physical_extruders();
    if (physical_extruders.size() <= 1)
        return false;

    for (unsigned int filament_id : physical_extruders) {
        if (filament_id == 0 ||
            config.filament_soluble.get_at(filament_id - 1) ||
            config.filament_is_support.get_at(filament_id - 1))
            return false;
    }

    return true;
}

bool flush_into_skeleton_force_external_fill_flush(const Print& print, coordf_t print_z)
{
    // Reserve external-purge layers before either packing mode assigns model paths.
    if (print.config().enable_prime_tower.value &&
        !flush_into_skeleton_packing_mode_enabled(print))
        return false;

    const int bottom_flush_layers = print.config().bottom_fill_flush_layers.value;
    const int top_flush_layers = print.config().top_fill_flush_layers.value;
    if (bottom_flush_layers <= 0 && top_flush_layers <= 0)
        return false;

    auto non_negative_layer_count = [](int value) -> size_t {
        return value > 0 ? size_t(value) : size_t(0);
    };

    for (const PrintObject* object : print.objects()) {
        const Layer* layer = object != nullptr ? object->get_layer_at_printz(print_z, EPSILON) : nullptr;
        if (layer == nullptr)
            continue;

        const size_t layer_id = layer->id();
        const size_t layer_count = object->layer_count();
        if (layer_count == 0)
            continue;

        size_t bottom_shell_layers = non_negative_layer_count(print.default_region_config().bottom_shell_layers.value);
        size_t top_shell_layers = non_negative_layer_count(print.default_region_config().top_shell_layers.value);
        for (const LayerRegion* layer_region : layer->regions()) {
            if (layer_region == nullptr)
                continue;
            bottom_shell_layers = std::max(bottom_shell_layers,
                non_negative_layer_count(layer_region->region().config().bottom_shell_layers.value));
            top_shell_layers = std::max(top_shell_layers,
                non_negative_layer_count(layer_region->region().config().top_shell_layers.value));
        }

        const size_t fill_begin = std::min(bottom_shell_layers, layer_count);
        const size_t top_shell_begin = top_shell_layers >= layer_count ? size_t(0) : layer_count - top_shell_layers;
        if (top_shell_begin <= fill_begin)
            continue;
        const size_t fill_end = top_shell_begin;

        if (bottom_flush_layers > 0) {
            const size_t bottom_flush_end = std::min(fill_end, fill_begin + size_t(bottom_flush_layers));
            if (layer_id >= fill_begin && layer_id < bottom_flush_end)
                return true;
        }
        if (top_flush_layers > 0) {
            const size_t fill_layer_count = fill_end - fill_begin;
            const size_t top_flush_start = size_t(top_flush_layers) >= fill_layer_count ?
                fill_begin : fill_end - size_t(top_flush_layers);
            if (layer_id >= top_flush_start && layer_id < fill_end)
                return true;
        }
    }

    return false;
}

static bool supports_reverse_wipe(const ExtrusionEntity& entity)
{
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity))
        return !path->has_path3();

    const ExtrusionPaths* paths = nullptr;
    if (const auto* multipath = dynamic_cast<const ExtrusionMultiPath*>(&entity))
        paths = &multipath->paths;
    else if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity))
        paths = &loop->paths;
    if (paths == nullptr || paths->empty())
        return false;

    const ExtrusionPath* previous = nullptr;
    for (const ExtrusionPath& path : *paths) {
        if (path.has_path3() || path.empty() ||
            (previous != nullptr && previous->last_point() != path.first_point()))
            return false;
        previous = &path;
    }
    return true;
}

// A curved approach and reverse wipe follow the executed arc. Sampling is
// used only for the travel/wipe polyline; its terminal lies on the exact cut.
static NoWipeTowerMaterialChangeEntrance arc_entrance_from_paths(
    const std::vector<const ExtrusionPath*>& paths, double distance_mm)
{
    NoWipeTowerMaterialChangeEntrance result;
    if (paths.empty() || !std::isfinite(distance_mm) || distance_mm <= 0.) return result;
    result.start = paths.front()->first_point();
    Polyline prefix;
    for (const auto* path : paths) {
        const double length = FlushReceiver::receiver_motion_length(path->polyline);
        if (path->path3() || dynamic_cast<const ExtrusionPathSloped*>(path) ||
            path->zaa_path_policy() != ZaaPathPolicy::Conventional || !std::isfinite(length)) return {};
        Polyline selected, sampled;
        double error = 0.;
        if (!FlushReceiver::receiver_motion_slice(path->polyline, 0., std::min(distance_mm, length), selected) ||
            !FlushReceiver::receiver_motion_sample(selected, sampled, error)) return {};
        if (!prefix.empty() && prefix.back() != sampled.front()) return {};
        prefix.points.insert(prefix.points.end(), sampled.points.begin() + (prefix.empty() ? 0 : 1), sampled.points.end());
        if (distance_mm <= length) {
            result.toolchange = prefix.back();
            result.valid = result.toolchange != result.start;
            if (result.valid) { prefix.reverse(); result.reverse_wipe = std::move(prefix); }
            return result;
        }
        distance_mm -= length;
    }
    return {};
}

static NoWipeTowerMaterialChangeEntrance entrance_from_entity(const ExtrusionEntity& first_entity, double scaled_distance)
{
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&first_entity)) {
        // Search only within the selected infill island. Do not count travel
        // between separate paths toward the requested distance.
        for (const ExtrusionEntity* entity : collection->entities) {
            NoWipeTowerMaterialChangeEntrance entrance = entrance_from_entity(*entity, scaled_distance);
            if (entrance.valid) {
                // Later paths supply the parking point and their own local
                // reverse wipe only. Retain the original normal print start;
                // the caller uses safe travel for the gap after wiping.
                entrance.start = collection->first_point();
                return entrance;
            }
        }
        return {};
    }

    std::vector<const ExtrusionPath*> paths;
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(&first_entity)) paths.push_back(path);
    else if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&first_entity))
        for (const auto& path : multi->paths) paths.push_back(&path);
    else if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&first_entity))
        for (const auto& path : loop->paths) paths.push_back(&path);
    if (std::any_of(paths.begin(), paths.end(), [](const ExtrusionPath* path) {
            return FlushReceiver::receiver_motion_has_arcs(path->polyline);
        })) return arc_entrance_from_paths(paths, unscale<double>(scaled_distance));

    NoWipeTowerMaterialChangeEntrance entrance;
    Points points;
    first_entity.collect_points(points);
    if (points.size() < 2 || scaled_distance <= EPSILON)
        return entrance;

    entrance.start = first_entity.first_point();
    double remaining_distance = scaled_distance;
    Point  previous           = points.front();

    for (size_t idx = 1; idx < points.size(); ++idx) {
        const Point& point = points[idx];
        if (point == previous)
            continue;

        const Vec2d segment        = (point - previous).cast<double>();
        const double segment_length = segment.norm();
        if (segment_length <= EPSILON) {
            previous = point;
            continue;
        }

        if (remaining_distance <= segment_length + EPSILON) {
            const double take = std::min(remaining_distance, segment_length);
            entrance.toolchange = (previous.cast<double>() + segment * (take / segment_length)).cast<coord_t>();
            entrance.valid      = entrance.toolchange != entrance.start;
            if (entrance.valid && supports_reverse_wipe(first_entity)) {
                // Retain every bend. A straight P-to-start shortcut could leave
                // the skeleton or cross a wall. Do not mutate the print path.
                for (size_t prefix_idx = 0; prefix_idx < idx; ++prefix_idx)
                    entrance.reverse_wipe.append(points[prefix_idx]);
                entrance.reverse_wipe.append(entrance.toolchange);
                entrance.reverse_wipe.reverse();
            }
            return entrance;
        }

        remaining_distance -= segment_length;
        previous = point;
    }

    return entrance;
}

NoWipeTowerMaterialChangeEntrance no_wipe_tower_material_change_entrance(
    const ExtrusionEntity& frozen_output, double scaled_distance)
{
    return entrance_from_entity(frozen_output, scaled_distance);
}

NoWipeTowerMaterialChangeEntrance no_wipe_tower_material_change_entrance(
    ExtrusionEntitiesPtr candidates,
    const Point&         start_near,
    double               scaled_distance)
{
    if (candidates.empty() || scaled_distance <= EPSILON)
        return {};

    // Ordered skin is emitted after the core. Choose the entrance from that
    // first group too; nearest-neighbor chaining across both groups can otherwise
    // select a skin ring which will not be the first printed trajectory.
    const bool ordered_skin = std::any_of(candidates.begin(), candidates.end(),
        [](const ExtrusionEntity* entity) { return entity->role() == erSkinInfill && !entity->can_sort(); });
    const bool has_core = std::any_of(candidates.begin(), candidates.end(),
        [](const ExtrusionEntity* entity) { return entity->role() == erInternalInfill; });
    if (ordered_skin && has_core)
        candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
            [](const ExtrusionEntity* entity) { return entity->role() == erSkinInfill; }), candidates.end());

    const std::vector<std::pair<size_t, bool>> chain = chain_extrusion_entities(candidates, &start_near);
    if (chain.empty())
        return {};

    Point print_start = start_near;
    for (size_t chain_idx = 0; chain_idx < chain.size(); ++chain_idx) {
        const auto& [candidate_idx, reverse] = chain[chain_idx];
        std::unique_ptr<ExtrusionEntity> entity(candidates[candidate_idx]->clone());
        if (reverse)
            entity->reverse();

        NoWipeTowerMaterialChangeEntrance entrance;
        if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(entity.get())) {
            ExtrusionEntityCollection chained = collection->chained_path_from(start_near);
            if (chained.entities.empty())
                continue;
            if (chain_idx == 0)
                print_start = chained.first_point();
            entrance = entrance_from_entity(chained, scaled_distance);
        } else {
            if (chain_idx == 0)
                print_start = entity->first_point();
            entrance = entrance_from_entity(*entity, scaled_distance);
        }
        if (entrance.valid) {
            // A short first path must not reject an otherwise usable receiver.
            // Wipe locally on a later path, then travel to the normal print start.
            entrance.start = print_start;
            return entrance;
        }
    }
    return {};
}

} // namespace Slic3r
