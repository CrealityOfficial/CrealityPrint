#include "LegacyK3Project.hpp"

#include <algorithm>
#include <boost/algorithm/string.hpp>
#include <boost/log/trivial.hpp>
#include <cmath>
#include <iterator>
#include <locale>
#include <numeric>
#include <set>
#include <sstream>

namespace Slic3r {

bool is_legacy_project_metadata(const std::string &key)
{
    static const std::set<std::string> keys {
        "inherits", "inherits_group", "renamed_from", "compatible_printers", "compatible_printers_condition",
        "compatible_prints", "compatible_prints_condition", "printer_model", "printer_variant", "printer_technology",
        "print_settings_id", "filament_settings_id", "printer_settings_id", "filament_ids", "filament_self_index",
        "default_print_profile", "default_filament_profile", "default_sla_print_profile", "default_sla_material_profile",
        "print_host", "print_host_webui", "printhost_apikey", "printhost_cafile", "printhost_user",
        "printhost_password", "printhost_port", "variant_id", "variant_index", "machine_limits_per_nozzle",
        "filament_map", "filament_map_2", "filament_map_mode", "filament_volume_map",
        "filament_colour", "filament_colour_type", "filament_multi_colour", "different_settings_to_system",
        // These describe the resolved physical selection supplied by the caller.
        "nozzle_diameter", "nozzle_volume_type", "default_nozzle_volume_type", "extruder_type", "extruder_variant_list"
    };
    return keys.count(key) != 0 || key.compare(0, 15, "nozzle_variant_") == 0;
}

namespace {

// The generic vector readers accept partial numbers (and may turn invalid
// text into zero). Check the complete token before handing it to them.
bool valid_number(const ConfigOptionDef &def, std::string token)
{
    const int type = int(def.type) & ~int(coVectorType);
    if (type != coInt && type != coFloat && type != coPercent && type != coFloatOrPercent)
        return true;
    if ((type == coPercent || type == coFloatOrPercent) && !token.empty() && token.back() == '%')
        token.pop_back();
    std::istringstream input(token);
    input.imbue(std::locale::classic());
    double value;
    if (type == coInt) {
        int integer;
        if (!(input >> integer)) return false;
        value = integer;
    } else if (!(input >> value)) {
        return false;
    }
    return input.eof() && std::isfinite(value) && value >= def.min && value <= def.max;
}

// A missing cell must not become a selectable "inherit" value. Keep the
// original holes with this option across model copies, only until K3 migration.
struct InvalidLocalRows { std::set<size_t> rows; };

template<class Option> struct PartialLocalOption final : Option, InvalidLocalRows {
    explicit PartialLocalOption(std::set<size_t> invalid) : InvalidLocalRows{std::move(invalid)} {}
    ConfigOption *clone() const override { return new PartialLocalOption(*this); }
};

std::unique_ptr<ConfigOption> partial_local_option(ConfigOptionType type, std::set<size_t> rows)
{
    switch (type) {
    case coFloats:           return std::make_unique<PartialLocalOption<ConfigOptionFloatsNullable>>(std::move(rows));
    case coInts:             return std::make_unique<PartialLocalOption<ConfigOptionIntsNullable>>(std::move(rows));
    case coBools:            return std::make_unique<PartialLocalOption<ConfigOptionBoolsNullable>>(std::move(rows));
    case coPercents:         return std::make_unique<PartialLocalOption<ConfigOptionPercentsNullable>>(std::move(rows));
    case coFloatsOrPercents: return std::make_unique<PartialLocalOption<ConfigOptionFloatsOrPercentsNullable>>(std::move(rows));
    default:                 throw ConfigurationError("Unsupported legacy local process parameter type");
    }
}

std::unique_ptr<ConfigOption> parse_setting(const ConfigOptionDef &def, const std::string &value, bool local,
                                             LegacyProjectRecovery &recovery)
{
    std::unique_ptr<ConfigOption> option(def.create_default_option());
    if (def.is_scalar() || def.type == coStrings || def.type == coPoints) {
        std::string scalar = value;
        if (def.is_scalar() && def.type != coString && def.type != coPoint && def.type != coPoint3 &&
            value.find(',') != std::string::npos) {
            std::vector<std::string> cells;
            boost::split(cells, value, boost::is_any_of(","));
            if (!std::all_of(cells.begin(), cells.end(), [&](const std::string &cell) { return cell == cells.front(); }))
                return nullptr;
            scalar = cells.front();
        }
        if (valid_number(def, boost::trim_copy(scalar)) && option->deserialize(scalar))
            return option;
        return nullptr;
    }

    // Preserve the row indices. An invalid cell of a non-nullable material
    // setting can inherit its own preset without shifting any other slots.
    const bool local_rows = local && print_options_with_variant.count(def.opt_key);
    const bool allow_holes = local_rows || (!option->nullable() &&
        (filament_options_with_variant.count(def.opt_key) ||
         nozzle_type_parameter_storage(NozzleParameterTable::Filament, def.opt_key) == NozzleTypeParameterStorage::Common));
    std::vector<std::string> tokens;
    boost::split(tokens, value, boost::is_any_of(","));
    bool sparse = false;
    std::set<size_t> invalid_local_rows;
    for (size_t row = 0; row < tokens.size(); ++row) {
        std::string &token = tokens[row];
        boost::trim(token);
        if (token == "nil" && (option->nullable() || local_rows)) {
            sparse |= local_rows;
            continue;
        }
        if (def.type == coBools && (token == "true" || token == "false"))
            token = token == "true" ? "1" : "0";
        if (!token.empty() && token != "nil" && valid_number(def, token) &&
            (def.type != coBools || token == "0" || token == "1"))
            continue;
        if (!allow_holes || tokens.size() == 1 || def.type == coEnums)
            return nullptr;
        BOOST_LOG_TRIVIAL(warning) << "Legacy project: ignored invalid " << def.opt_key << " row " << row + 1;
        recovery.skip(def.opt_key, row + 1);
        if (recovery.k3 && local_rows)
            invalid_local_rows.insert(row);
        if (recovery.k3 || local_rows) {
            token = "nil";
            sparse = true;
        } else {
            // Ordinary project tables are consumed directly, without the K3
            // preset merge. Never pass a synthetic nil to a non-nullable option.
            const auto *defaults = dynamic_cast<const ConfigOptionVectorBase *>(def.default_value.get());
            if (!defaults || defaults->size() != 1)
                return nullptr;
            token = defaults->serialize();
        }
    }
    if (!invalid_local_rows.empty())
        option = partial_local_option(def.type, std::move(invalid_local_rows));
    else if (sparse)
        option = make_nil_local_process_parameter(def.type, tokens.size());
    if (!option->deserialize(boost::join(tokens, ",")))
        return nullptr;
    return option;
}

[[noreturn]] void invalid_legacy_value(const std::string &key)
{
    throw ConfigurationError("Invalid legacy K3 project parameter: " + key);
}

struct LegacyRow {
    size_t index;
    size_t physical;
    std::string type;
    double diameter;
    NozzleVolumeType flow;
};

struct LegacyRowSelection {
    size_t source_rows;
    size_t physical_count;
    size_t materials;
    double preferred_diameter;
    std::vector<LegacyRow> rows;
};

int hardware_enum(const DynamicPrintConfig &printer, const char *key, size_t physical, int fallback)
{
    const auto *values = dynamic_cast<const ConfigOptionVector<int> *>(printer.option(key));
    if (values == nullptr || values->empty())
        return fallback;
    if (values->size() != 1 && physical >= values->size())
        invalid_legacy_value(key);
    return values->get_at(physical);
}

LegacyRowSelection select_legacy_rows(const DynamicPrintConfig &source, NozzleParameterTable table,
    const DynamicPrintConfig &project, const DynamicPrintConfig &printer, size_t slot,
    const std::vector<size_t> &filament_rows, bool multi, bool aggregate)
{
    const bool material = table == NozzleParameterTable::Filament;
    const char *prefix = material ? "filament" : table == NozzleParameterTable::Printer ? "printer" : "print";
    const auto *types = source.option<ConfigOptionStrings>(std::string(prefix) + "_extruder_variant");
    const auto *indices = source.option<ConfigOptionInts>(std::string(prefix) + "_nozzle_variant");
    const auto *ids = material ? nullptr : source.option<ConfigOptionInts>(std::string(prefix) + "_extruder_id");
    const auto *hardware = printer.option<ConfigOptionFloats>("nozzle_diameter");
    const auto *materials = project.option<ConfigOptionStrings>("filament_settings_id");
    if (hardware == nullptr || hardware->empty() || (material && (materials == nullptr || slot >= materials->size())))
        invalid_legacy_value(material ? "filament_settings_id" : "nozzle_diameter");
    const size_t count = material ? materials->size() : hardware->size();
    const bool selectors = types != nullptr && !types->empty();
    if (selectors != (indices != nullptr && !indices->empty()) ||
        (selectors && (types->size() != indices->size() || (ids != nullptr && ids->size() != types->size()))))
        invalid_legacy_value(std::string(prefix) + " selectors");

    const auto *mapping = project.option<ConfigOptionInts>("filament_map");
    const int mapped = material && mapping && slot < mapping->size() ? mapping->values[slot] : 0;
    if (mapped < 0 || size_t(mapped) > hardware->size())
        invalid_legacy_value("filament_map");
    const size_t material_head = mapped == 0 ? 0 : size_t(mapped - 1);
    double preferred = multi && (!material || mapped == 0) ? 0.4 : hardware->values[material ? material_head : 0];
    const auto *targets = project.option<ConfigOptionStrings>("filament_diameter_map");
    if (material && multi && targets && slot < targets->size() && !targets->values[slot].empty()) {
        std::istringstream input(targets->values[slot]);
        input.imbue(std::locale::classic());
        if (!(input >> std::noskipws >> preferred) || !input.eof() || !std::isfinite(preferred) || preferred <= 0.)
            invalid_legacy_value("filament_diameter_map");
    }
    LegacyRowSelection selection {selectors ? types->size() : (material && !aggregate ? 1 : count), hardware->size(),
                                  material ? count : 0, preferred, {}};
    const auto *source_diameters = source.option<ConfigOptionFloats>("nozzle_variant_diameters");
    const DynamicPrintConfig &catalog = source_diameters && !source_diameters->empty() ? source : project;
    const auto *catalog_diameters = catalog.option<ConfigOptionFloats>("nozzle_variant_diameters");
    const auto *catalog_ids = catalog.option<ConfigOptionInts>("nozzle_variant_extruder_ids");
    const auto *catalog_indices = catalog.option<ConfigOptionInts>("nozzle_variant_indices");
    const bool has_catalog = catalog_diameters != nullptr && !catalog_diameters->empty();
    if (has_catalog && (!catalog_ids || catalog_ids->size() != catalog_diameters->size() ||
                        (catalog_indices && !catalog_indices->empty() && catalog_indices->size() != catalog_diameters->size())))
        invalid_legacy_value("nozzle_variant_diameters");

    std::vector<size_t> owned;
    if (material && aggregate)
        owned = filament_rows.empty() ? std::vector<size_t>{slot} : filament_rows;
    else {
        owned.resize(selection.source_rows);
        std::iota(owned.begin(), owned.end(), size_t(0));
    }
    for (size_t row : owned) {
        if (row >= selection.source_rows)
            invalid_legacy_value("filament_self_index");
        size_t physical = material ? material_head : row;
        if (ids && !ids->empty()) {
            if (ids->values[row] < 1)
                invalid_legacy_value(std::string(prefix) + "_extruder_id");
            physical = size_t(ids->values[row] - 1);
        }
        if (physical >= hardware->size())
            invalid_legacy_value(std::string(prefix) + "_extruder_id");
        const auto drive = ExtruderType(hardware_enum(printer, "extruder_type", physical, etDirectDrive));
        auto flow = NozzleVolumeType(hardware_enum(printer, "default_nozzle_volume_type", physical, nvtStandard));
        std::string type = selectors ? types->values[row] : nozzle_parameter_variant_name(drive, flow);
        // A saved target may already differ from this compact row's original
        // physical mapping. Never label the old value with the requested diameter.
        double diameter = hardware->values[physical];
        if (material && mapped == 0 && std::any_of(hardware->values.begin(), hardware->values.end(),
                [&](double other) { return std::abs(other - diameter) >= EPSILON; }))
            diameter = 0.; // Mixed hardware without a mapping needs an identified catalog row.
        if (selectors && has_catalog) {
            bool found = false;
            for (size_t spec = 0; spec < catalog_diameters->size(); ++spec) {
                const int head = catalog_ids->values[spec];
                if (head < 1 || size_t(head) > hardware->size())
                    invalid_legacy_value("nozzle_variant_extruder_ids");
                const int local = catalog_indices && !catalog_indices->empty() ? catalog_indices->values[spec] :
                    int(std::count(catalog_ids->values.begin(), catalog_ids->values.begin() + spec, head));
                const int id = material ? filament_nozzle_variant_index(catalog, size_t(head - 1), local) : local;
                if (id != indices->values[row] || (!material && size_t(head - 1) != physical))
                    continue;
                diameter = catalog_diameters->values[spec];
                // Old material/print selectors spelled Hybrid as Standard. The
                // catalog still distinguishes the installed flow specification.
                flow = NozzleVolumeType(hardware_enum(catalog, "nozzle_variant_volume_types", spec, flow));
                const auto source_drive = type.compare(0, 6, "Bowden") == 0 ? etBowden : etDirectDrive;
                if (type == get_extruder_variant_string(source_drive, flow))
                    type = nozzle_parameter_variant_name(source_drive, flow);
                found = true;
                break;
            }
            if (!found)
                invalid_legacy_value(std::string(prefix) + "_nozzle_variant");
        } else if (selectors && indices->values[row] != 0 &&
                   !(aggregate && (material ? owned.size() == 1 : selection.source_rows == hardware->size()))) {
            // Without a catalog an inactive specification has no recoverable diameter.
            invalid_legacy_value(std::string(prefix) + "_nozzle_variant");
        }
        selection.rows.push_back({row, physical, std::move(type), diameter, flow});
    }
    return selection;
}

bool shared_legacy_value(const ConfigOptionVectorBase &values)
{
    if (values.empty())
        return false;
    if (values.is_nil())
        return true;
    // Compare typed values, including percent flags, without rounding via serialize().
    std::unique_ptr<ConfigOptionVectorBase> repeated(static_cast<ConfigOptionVectorBase *>(values.clone()));
    repeated->resize(1);
    repeated->resize(values.size());
    return *repeated == values;
}

void skip_legacy_setting(const std::string &key, const char *reason, LegacyProjectRecovery *recovery)
{
    if (!can_recover_legacy_project_setting(key))
        invalid_legacy_value(key);
    if (recovery)
        recovery->skip(key);
    BOOST_LOG_TRIVIAL(warning) << "Legacy K3: keeping inherited " << key << " (" << reason << ")";
}

struct LocalValueChoices {
    std::vector<LegacyK3LocalCandidate> candidates;
    std::vector<size_t> source_indices;

    void add(const LegacyRow &row, const std::string &value, bool inherited, size_t source_index)
    {
        auto candidate = std::find_if(candidates.begin(), candidates.end(), [&](const LegacyK3LocalCandidate &item) {
            return item.value == value && item.inherited == inherited;
        });
        if (candidate == candidates.end()) {
            candidates.push_back({value, inherited, {}});
            source_indices.push_back(source_index);
            candidate = std::prev(candidates.end());
        }
        const size_t nozzle = row.physical + 1;
        if (std::none_of(candidate->sources.begin(), candidate->sources.end(), [&](const LegacyK3CandidateSource &source) {
                return source.nozzle == nozzle && source.type == row.type;
            }))
            candidate->sources.push_back({nozzle, row.type});
    }
};

void apply_selected_values(ConfigOptionVectorBase &destination, const ConfigOptionVectorBase &values,
    const LegacyRowSelection &rows, const ConfigOptionStrings &types, size_t source_stride, size_t target_stride,
    const std::string &key, bool common, LegacyProjectRecovery *recovery, const LegacyK3ChooseLocalValue &choose = {})
{
    const auto eligible = [&](const LegacyRow &row) {
        return std::abs(row.diameter - rows.preferred_diameter) < EPSILON &&
            (common || std::find(types.values.begin(), types.values.end(), row.type) != types.values.end());
    };
    if (std::none_of(rows.rows.begin(), rows.rows.end(), eligible))
        return; // E.g. an old mixed-diameter process with no saved 0.4 reference.
    const size_t count = common ? 1 : types.size();
    const size_t n = values.size();
    enum class Layout { Single, SharedModes, SourceRows, PhysicalNozzles };
    Layout layout;
    if (n == 1)
        layout = Layout::Single;
    else if (n == source_stride)
        layout = Layout::SharedModes;
    else if (n == rows.source_rows * source_stride)
        layout = Layout::SourceRows;
    else if (rows.materials == 0 && n == rows.physical_count * source_stride)
        layout = Layout::PhysicalNozzles;
    // Only a single-mode setting with identical cells is unambiguous without a row map.
    else if (source_stride == 1 && target_stride == 1 && can_recover_legacy_project_setting(key) && shared_legacy_value(values))
        layout = Layout::Single;
    else {
        skip_legacy_setting(key, "unresolved row count", recovery);
        return;
    }
    const auto *invalid = dynamic_cast<const InvalidLocalRows *>(&values);
    const auto serialized = values.vserialize();
    const size_t unassigned = size_t(-1), ambiguous = size_t(-2);
    std::vector<size_t> assigned(count * target_stride, unassigned);
    std::vector<LocalValueChoices> choices(choose ? assigned.size() : 0);
    for (const LegacyRow &row : rows.rows) {
        if (!eligible(row))
            continue;
        const auto type = std::find(types.values.begin(), types.values.end(), row.type);
        const size_t target_row = common ? 0 : size_t(type - types.values.begin());
        size_t offset = 0;
        if (layout == Layout::SourceRows)
            offset = row.index * source_stride;
        else if (layout == Layout::PhysicalNozzles)
            offset = row.physical * source_stride;
        for (size_t mode = 0; mode < target_stride; ++mode) {
            const size_t from = layout == Layout::Single ? 0 : offset + mode;
            if ((invalid && invalid->rows.count(from)) || (values.is_nil(from) && !destination.nullable()))
                continue;
            const size_t to = target_row * target_stride + mode;
            if (choose)
                choices[to].add(row, serialized[from], values.is_nil(from), from);
            else if (assigned[to] == ambiguous)
                continue;
            else if (assigned[to] != unassigned && serialized[assigned[to]] != serialized[from]) {
                skip_legacy_setting(key, "conflicting values for the same nozzle type", recovery);
                assigned[to] = ambiguous;
                continue;
            }
            assigned[to] = from;
        }
    }
    // Resolve all rows before touching the valid preset. A skipped override must
    // not expand the original singleton or partially replace an earlier layer.
    if (std::none_of(assigned.begin(), assigned.end(), [n](size_t i) { return i < n; }))
        return;
    if (destination.size() != count * target_stride) {
        if (destination.size() != 1 && destination.size() != target_stride)
            invalid_legacy_value(key);
        const size_t original_size = destination.size();
        std::unique_ptr<ConfigOption> original(destination.clone());
        destination.resize(count * target_stride);
        for (size_t i = 0; i < destination.size(); ++i)
            destination.set_at(original.get(), i, i % original_size);
    }
    for (size_t to = 0; to < assigned.size(); ++to) {
        if (assigned[to] == unassigned || assigned[to] == ambiguous)
            continue;
        if (choose && choices[to].candidates.size() > 1) {
            auto &group = choices[to];
            const LegacyK3LocalConflict conflict {{}, key, common ? std::string{} : types.values[to / target_stride],
                                                   rows.preferred_diameter, std::move(group.candidates)};
            const size_t selected = choose(conflict);
            if (selected >= group.source_indices.size())
                throw ConfigurationError("Invalid legacy K3 conflict selection for " + key);
            assigned[to] = group.source_indices[selected];
        }
        destination.set_at(&values, to, assigned[to]);
    }
}

} // namespace

void reconcile_legacy_project_overrides(DynamicPrintConfig &config, size_t filaments, LegacyProjectRecovery &recovery)
{
    // K3 resolves each row against its own typed preset later. Other legacy
    // projects merge with the selected preset using different_settings_to_system.
    if (recovery.k3 || !filaments)
        return;
    const auto *heads = config.option<ConfigOptionFloats>("nozzle_diameter");
    const size_t physical = heads ? heads->size() : 0;
    for (const auto &key : config.keys()) {
        auto *values = dynamic_cast<ConfigOptionVectorBase *>(config.option(key));
        if (!values || values->size() <= 1 || !can_recover_legacy_project_setting(key))
            continue;
        const bool material = filament_options_with_variant.count(key) && !is_filament_variant_selector(key);
        const bool process = print_options_with_variant.count(key) && !is_process_variant_selector(key);
        if (!material && !process && !printer_options_with_variant_1.count(key))
            continue; // Motion mode pairs, identities and free-form lists have their own layouts.
        const auto *selectors = config.option<ConfigOptionStrings>(
            material ? "filament_extruder_variant" : process ? "print_extruder_variant" : "printer_extruder_variant");
        if (values->size() == (material ? filaments : physical) || (selectors && values->size() == selectors->size()))
            continue;
        if (shared_legacy_value(*values)) {
            values->resize(1);
        } else {
            recovery.skip(key);
            config.erase(key);
            BOOST_LOG_TRIVIAL(warning) << "Legacy project: ignored ambiguous rows for " << key;
        }
    }

    auto *changes = config.option<ConfigOptionStrings>("different_settings_to_system");
    if (!changes || recovery.skipped.empty())
        return;
    // A stale edit marker would copy the generic default back over the matched
    // preset. Index 0 is the process, 1..N the materials, N+1 the printer.
    for (size_t i = 0; i < changes->size(); ++i) {
        auto &entry = changes->values[i];
        std::vector<std::string> keys;
        if (entry.empty() || !unescape_strings_cstyle(entry, keys))
            continue;
        auto keep_end = std::remove_if(keys.begin(), keys.end(), [&](const std::string &key) {
            const auto found = recovery.skipped.find(key);
            if (found == recovery.skipped.end())
                return false;
            if (!config.has(key))
                return true;
            const auto *values = dynamic_cast<const ConfigOptionVectorBase *>(config.option(key));
            return i > 0 && i <= filaments && values && values->size() == filaments && found->second.count(i) != 0;
        });
        if (keep_end != keys.end()) {
            keys.erase(keep_end, keys.end());
            entry = escape_strings_cstyle(keys);
        }
    }
}

void recover_legacy_k3_filament_map(DynamicPrintConfig &config, const std::vector<std::string> &cells,
                                    LegacyProjectRecovery &recovery)
{
    const auto *names = config.option<ConfigOptionStrings>("filament_settings_id");
    const auto *sizes = config.option<ConfigOptionFloats>("nozzle_diameter");
    if (!names || names->empty() || !sizes || sizes->empty())
        invalid_legacy_value("filament or nozzle identities");
    const size_t count = names->size(), heads = sizes->size();
    const auto *mode = config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode");
    const auto *enabled = config.option<ConfigOptionBool>("support_filament_nozzle_mapping");
    const auto *catalog = config.option<ConfigOptionFloats>("nozzle_variant_diameters");
    const auto *saved_targets = config.option<ConfigOptionStrings>("filament_diameter_map");
    // Before independent mapping, Tn used physical nozzle n. Some writers
    // serialized only the default [1]. Recover this *source* association before
    // selecting preset rows, never for a damaged cell or an explicit target.
    const bool positional = (!enabled || !enabled->value) && (!mode || mode->value == fmmAutoForSaving) &&
        (!catalog || catalog->empty()) && (cells.empty() || (cells.size() == 1 && boost::trim_copy(cells.front()) == "1"));
    std::vector<int> mapping(count, 0);
    for (size_t slot = 0; slot < count; ++slot) {
        if (slot < cells.size()) {
            std::istringstream input(boost::trim_copy(cells[slot]));
            input.imbue(std::locale::classic());
            int head = 0;
            if ((input >> head) && input.eof() && head >= 0 && size_t(head) <= heads) {
                mapping[slot] = head;
                continue;
            }
        }
        if (slot >= cells.size() && positional && slot < heads &&
            (!saved_targets || slot >= saved_targets->size() || saved_targets->values[slot].empty()))
            mapping[slot] = int(slot + 1);
        else
            recovery.skip("filament_map", slot + 1);
    }
    if (cells.size() > count)
        recovery.skip("filament_map");
    config.set_key_value("filament_map", new ConfigOptionInts(mapping));

    // Preserve the distinction between an explicit Standard (0) and a
    // missing flow before the generic reader pads short vectors with zero.
    const auto *saved_volumes = config.option<ConfigOptionInts>("filament_volume_map");
    const size_t saved_flows = saved_volumes ? saved_volumes->size() : 0;
    auto &flows = config.option<ConfigOptionInts>("filament_volume_map", true)->values;
    flows.resize(count, int(nvtStandard));
    if (saved_flows < count) {
        // A catalog selector can override a physical nozzle's factory flow.
        std::vector<double> diameters;
        std::vector<int> installed;
        legacy_k3_hardware(config, diameters, installed);
        for (size_t slot = saved_flows; slot < count; ++slot)
            if (mapping[slot] > 0)
                flows[slot] = installed[mapping[slot] - 1];
    }

    // Missing and damaged positions are resolved against the recovered recipe
    // and process later. Neither changes the author's grouping mode by itself.
    const auto *variants = config.option<ConfigOptionInts>("filament_nozzle_variant");
    if (std::find(mapping.begin(), mapping.end(), 0) == mapping.end() ||
        !catalog || catalog->empty() || !variants || variants->size() != count)
        return;
    const auto *owners = config.option<ConfigOptionInts>("filament_self_index");
    auto &targets = config.option<ConfigOptionStrings>("filament_diameter_map", true)->values;
    if (targets.empty() || (targets.size() == 1 && targets[0].empty()))
        targets.resize(count);
    if (targets.size() != count)
        invalid_legacy_value("filament_diameter_map");
    for (size_t slot = 0; slot < count; ++slot) {
        if (mapping[slot] || (!targets[slot].empty() && slot < saved_flows) ||
            (owners && owners->size() > 1 && (owners->size() != count || owners->values[slot] != int(slot + 1))))
            continue;
        const auto selection = select_legacy_rows(config, NozzleParameterTable::Filament, config, config, slot, {}, true, true);
        if (selection.rows.size() == 1 && selection.rows.front().diameter > 0.) {
            const auto &row = selection.rows.front();
            if (targets[slot].empty())
                targets[slot] = ConfigOptionFloat(row.diameter).serialize();
            if (slot >= saved_flows)
                flows[slot] = int(row.flow);
        }
    }
}

static bool recover_project_setting(DynamicPrintConfig &config, const std::string &key, const std::string &value,
                                    LegacyProjectRecovery &recovery, bool local)
{
    // Never let a failed parse or enum substitution overwrite a valid lower layer.
    std::unique_ptr<ConfigOption> option;
    try {
        option = parse_setting(*print_config_def.get(key), value, local, recovery);
    } catch (const ConfigurationError &e) {
        recovery.skip(key);
        BOOST_LOG_TRIVIAL(warning) << "Legacy project: ignored " << key << ": " << e.what();
        return false;
    }
    if (!option) {
        recovery.skip(key);
        BOOST_LOG_TRIVIAL(warning) << "Legacy project: ignored invalid " << (local ? "local " : "") << key;
        return false;
    }
    config.set_key_value(key, option.release());
    return true;
}

ConfigBase::OptionReader legacy_project_reader(DynamicPrintConfig &config, LegacyProjectRecovery &recovery,
                                               LegacyProjectSettingSource source)
{
    const auto deferred = [aggregate = recovery.k3 && source == LegacyProjectSettingSource::Project](const std::string &key) {
        // Read the original JSON positions once the physical counts are known.
        return aggregate && (key == "filament_map" || key == "filament_map_mode");
    };
    return {
        [deferred](const std::string &key) {
            return deferred(key) || can_recover_legacy_project_setting(key);
        },
        [&config, &recovery, source, deferred](const std::string &key, const std::string &value) {
            return deferred(key) || recover_project_setting(config, key, value, recovery, source == LegacyProjectSettingSource::Local);
        },
        [&recovery](const std::string &key) { recovery.skip(key); }
    };
}

bool read_legacy_project_setting(DynamicPrintConfig &config, const std::string &key, const std::string &value,
                                 ConfigSubstitutionContext &substitutions, LegacyProjectRecovery &recovery, bool local)
{
    const auto source = local ? LegacyProjectSettingSource::Local : LegacyProjectSettingSource::EmbeddedPreset;
    return config.read_option(key, value, substitutions, legacy_project_reader(config, recovery, source));
}

void apply_legacy_k3_preset_values(
    DynamicPrintConfig &target, const DynamicPrintConfig &source, NozzleParameterTable table,
    const DynamicPrintConfig &project, const DynamicPrintConfig &printer, size_t filament_slot,
    const std::vector<size_t> &filament_rows, bool multi, LegacyK3PresetSource source_kind, LegacyProjectRecovery *recovery)
{
    const bool aggregate = source_kind == LegacyK3PresetSource::ProjectAggregate;
    const bool material = table == NozzleParameterTable::Filament;
    const auto rows = select_legacy_rows(source, table, project, printer, filament_slot, filament_rows, multi, aggregate);
    const auto *types = target.option<ConfigOptionStrings>(nozzle_type_parameter_key(table));
    if (types == nullptr || types->empty())
        invalid_legacy_value(nozzle_type_parameter_key(table));
    if (material)
        validate_filament_constraint_cardinality(source, aggregate ? rows.materials : 1);
    // The active motion stride depends on the saved silent-mode setting.
    if (table == NozzleParameterTable::Printer && source.has("silent_mode"))
        target.set_key_value("silent_mode", source.option("silent_mode")->clone());
    const bool legacy_motion_pairs = table == NozzleParameterTable::Printer &&
        !source.printer_motion_options_per_nozzle() && !project.printer_motion_options_per_nozzle();
    for (const std::string &key : target.keys()) {
        const ConfigOption *input = source.option(key);
        const auto storage = nozzle_type_parameter_storage(table, key);
        // The matched current printer owns this capability. An obsolete
        // project or embedded preset may describe a pre-mapping firmware.
        if (table == NozzleParameterTable::Printer && key == "support_filament_nozzle_mapping")
            continue;
        if (!input || is_legacy_project_metadata(key) || storage == NozzleTypeParameterStorage::Identity ||
            storage == NozzleTypeParameterStorage::ProjectState)
            continue;
        if (input->type() != target.option(key)->type()) {
            skip_legacy_setting(key, "incompatible option type", recovery);
            continue;
        }
        auto *destination = dynamic_cast<ConfigOptionVectorBase *>(target.option(key));
        if (!destination) {
            target.option(key)->set(input);
            continue;
        }
        const auto *values = dynamic_cast<const ConfigOptionVectorBase *>(input);
        if (!values)
            invalid_legacy_value(key);
        if (storage == NozzleTypeParameterStorage::Type || storage == NozzleTypeParameterStorage::TypeAndMode ||
            (table == NozzleParameterTable::Process && print_options_with_variant.count(key))) {
            const bool common = storage == NozzleTypeParameterStorage::Common;
            const size_t target_stride = common ? 1 : nozzle_type_parameter_option_stride(target, table, key);
            const size_t value_count = values->size();
            // Old motion tables may store a shared Normal/Silent pair or a pair per row.
            // Preserve existing single-mode row layouts when their length is ambiguous.
            const bool use_motion_pairs = legacy_motion_pairs && storage == NozzleTypeParameterStorage::TypeAndMode &&
                (value_count == 2 || (value_count != rows.source_rows && value_count != rows.physical_count));
            const size_t source_stride = use_motion_pairs ? 2 : target_stride;
            apply_selected_values(*destination, *values, rows, *types, source_stride, target_stride, key, common, recovery);
        } else if (material) {
            const size_t count = aggregate ? rows.materials : 1;
            if (values->size() != count && values->size() != 1 &&
                (!can_recover_legacy_project_setting(key) || !shared_legacy_value(*values))) {
                skip_legacy_setting(key, "unresolved material count", recovery);
                continue;
            }
            const size_t index = values->size() == count ? filament_slot : 0;
            if (values->is_nil(index) && !destination->nullable())
                continue;
            destination->resize(1, values);
            destination->set_at(values, 0, index);
        } else if (storage == NozzleTypeParameterStorage::Physical && values->size() > 1 &&
                   values->size() == rows.source_rows && rows.source_rows != printer.option<ConfigOptionFloats>("nozzle_diameter")->size()) {
            // Older K3 printer tables stored e.g. min/max layer height by physical nozzle AND specification.
            const auto &diameters = printer.option<ConfigOptionFloats>("nozzle_diameter")->values;
            destination->resize(diameters.size(), values);
            for (const LegacyRow &row : rows.rows) {
                const auto drive = ExtruderType(hardware_enum(printer, "extruder_type", row.physical, etDirectDrive));
                const auto flow = NozzleVolumeType(hardware_enum(printer, "default_nozzle_volume_type", row.physical, nvtStandard));
                if (row.type == nozzle_parameter_variant_name(drive, flow) &&
                    std::abs(row.diameter - diameters[row.physical]) < EPSILON)
                    destination->set_at(values, row.physical, row.index);
            }
        } else {
            destination->set(input);
        }
    }
}

DynamicPrintConfig migrate_legacy_k3_local_process(
    const DynamicPrintConfig &local, const DynamicPrintConfig &project, const DynamicPrintConfig &printer,
    const DynamicPrintConfig &process, bool multi, const LegacyK3ChooseLocalValue &choose,
    LegacyProjectRecovery *recovery)
{
    // Distinct local choices (including inheritance) require an explicit selection.
    static const LegacyK3ChooseLocalValue reject_conflict = [](const LegacyK3LocalConflict &conflict) -> size_t {
        throw ConfigurationError("Conflicting legacy K3 values for " + conflict.key + " (" + conflict.nozzle_type + ")");
    };
    DynamicPrintConfig result(local);
    const bool local_ids = local.has("print_extruder_id") || local.has("print_extruder_variant") ||
                           local.has("print_nozzle_variant");
    if (local_ids && (!local.has("print_extruder_id") || !local.has("print_extruder_variant") ||
                      !local.has("print_nozzle_variant")))
        invalid_legacy_value("local process selectors");
    for (const char *key : {"print_extruder_id", "print_extruder_variant", "print_nozzle_variant"})
        result.erase(key);
    const auto *types = process.option<ConfigOptionStrings>("print_nozzle_types");
    bool typed_values = false;
    for (const std::string &key : local.keys()) {
        if (!print_options_with_variant.count(key) || is_process_variant_selector(key))
            continue;
        const auto *value = dynamic_cast<const ConfigOptionVectorBase *>(local.option(key));
        if (value == nullptr || value->empty()) {
            skip_legacy_setting(key, "invalid local override", recovery);
            result.erase(key);
            continue;
        }
        if (value->is_nil()) {
            result.erase(key);
            continue;
        }
        if (value->size() == 1 && !local_ids)
            continue; // A plain, unbound override applies to every type.
        if (!types || types->empty())
            invalid_legacy_value("print_nozzle_types");
        const auto rows = select_legacy_rows(local_ids ? local : project, NozzleParameterTable::Process,
                                             project, printer, 0, {}, multi, false);
        const bool common = nozzle_type_parameter_storage(NozzleParameterTable::Process, key) ==
                            NozzleTypeParameterStorage::Common;
        auto converted = make_nil_local_process_parameter(value->type(), common ? 1 : types->size());
        apply_selected_values(*static_cast<ConfigOptionVectorBase *>(converted.get()), *value, rows,
                              *types, 1, 1, key, common, recovery, choose ? choose : reject_conflict);
        if (converted->is_nil())
            result.erase(key); // No value at the selected process reference diameter.
        else {
            typed_values = typed_values || !common;
            result.set_key_value(key, converted.release());
        }
    }
    if (typed_values) {
        // A singleton without identities originally applied to every type. Adding
        // identities retains that rule (one value is a shared override).
        result.set_key_value("print_nozzle_types", types->clone());
    }
    return result;
}

} // namespace Slic3r
