#include "Print.hpp"

#include "Exception.hpp"
#include "I18N.hpp"

#include <algorithm>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

#include <boost/format.hpp>
#include <boost/log/trivial.hpp>

namespace Slic3r {
namespace {

std::string nozzle_volume_name(int value)
{
    switch (value) {
    case nvtStandard:    return _u8L("Standard");
    case nvtHighFlow:    return _u8L("High Flow");
    case nvtHybrid:      return _u8L("Hybrid");
    case nvtTPUHighFlow: return _u8L("TPU High Flow");
    default:            return _u8L("Unknown") + " (" + std::to_string(value) + ")";
    }
}

std::string compatibility_reason(const FilamentCompatibilityDiagnostic &diagnostic)
{
    using Reason = FilamentCompatibilityReason;
    std::string message;
    switch (diagnostic.reason) {
    case Reason::PositionForbidden:
        return _u8L("This filament is forbidden at this nozzle position.");
    case Reason::PositionWarning:
        return _u8L("This filament has a compatibility risk at this nozzle position. Printing may continue.");
    case Reason::PositionSevereWarning:
        return _u8L("This filament has a severe compatibility risk at this nozzle position. Printing may continue.");
    case Reason::NozzleVariantNotAllowed:
        return _u8L("This nozzle specification is not supported.");
    case Reason::SelectedNozzleMismatch:
        return _u8L("The assigned nozzle does not match the selected diameter and flow type.");
    case Reason::MissingNozzleParameters:
        return _u8L("The filament preset has no parameters for this nozzle type.");
    case Reason::NegativeCompatibilityEncoding:
    case Reason::CompatibilityEncodingOutOfRange:
    case Reason::ReservedCompatibilityLevel:
        message = _u8L("Invalid filament_extruder_compatibility. Use levels 0 to 3 only for existing nozzle positions.");
        break;
    case Reason::EmptyNozzleVariantEntry:
    case Reason::MalformedNozzleVariantEntry:
    case Reason::InvalidAllowedNozzleDiameter:
    case Reason::UnknownAllowedNozzleVolumeType:
        message = _u8L("Invalid filament_allowed_nozzle_variants: expected positive diameter:flow entries, such as 0.4:Standard.");
        break;
    case Reason::InvalidPhysicalNozzleCount:
        message = filament_compatibility_nozzle_count_error();
        break;
    case Reason::InvalidPhysicalNozzleIndex:
        return _u8L("The mapped nozzle position is outside the configured nozzle range.");
    case Reason::InvalidPhysicalNozzleDiameter:
        return _u8L("The selected physical nozzle diameter is invalid.");
    case Reason::InvalidPhysicalNozzleVolumeType:
        return _u8L("The selected physical nozzle flow type is invalid.");
    default:
        return _u8L("Invalid filament compatibility configuration.");
    }
    if (diagnostic.encoded_nozzle)
        message += " " + (boost::format(_u8L("Nozzle position: %1%.")) % (diagnostic.encoded_nozzle->value + 1)).str();
    if (diagnostic.whitelist_entry)
        message += " " + (boost::format(_u8L("Specification entry: %1%.")) % (*diagnostic.whitelist_entry + 1)).str();
    if (!diagnostic.value.empty())
        message += " [" + diagnostic.value + "]";
    return message;
}

std::string compatibility_message(const FilamentCompatibilityResult &result, const DynamicPrintConfig &inputs)
{
    const size_t filament = result.filament_id.value;
    const auto *names = inputs.option<ConfigOptionStrings>("filament_settings_id");
    const auto *types = inputs.option<ConfigOptionStrings>("filament_type");
    std::string name;
    if (names != nullptr && filament < names->size())
        name = names->values[filament];
    if (name.empty() && types != nullptr && filament < types->size())
        name = types->values[filament];
    std::ostringstream diameter;
    diameter.imbue(std::locale::classic());
    diameter << std::setprecision(6) << result.nozzle.diameter;
    std::string message = (boost::format(_u8L("Filament %1% (%2%), nozzle %3% (%4% mm, %5%):"))
        % (filament + 1) % name % (result.nozzle.index.value + 1)
        % diameter.str() % nozzle_volume_name(result.nozzle.volume_type)).str();
    for (const auto &diagnostic : result.diagnostics)
        message += "\n" + compatibility_reason(diagnostic);
    if (result.status == FilamentCompatibilityStatus::Forbidden)
        message += "\n" + _u8L("Change the filament assignment, nozzle specification or filament before slicing.");
    return message;
}

} // namespace

void Print::publish_filament_compatibility_warnings()
{
    auto &cache = m_filament_compatibility_cache;
    std::string message;
    for (const auto &result : cache.checked) {
        if (!result || !result->has_warning())
            continue;
        if (!message.empty())
            message += "\n\n";
        message += compatibility_message(*result, cache.inputs);
    }
    if (cache.notification_sent && cache.published_warning == message)
        return;

    // A transient notification avoids both the critical-warning dialog and the
    // generic GUI current_warnings confirmation before export/send.
    SlicingStatus status(*this, message.empty() ? -1 : int(psGCodeExport), message,
        PrintStateBase::SlicingFilamentCompatibility, PrintStateBase::WarningLevel::NON_CRITICAL);
    status.print_config_generation = m_modified_count;
    if (const auto callback = this->status_callback_snapshot())
        callback(status);
    else if (!message.empty())
        BOOST_LOG_TRIVIAL(warning) << message;
    cache.notification_sent = true;
    cache.published_warning = std::move(message);
}

void Print::ensure_filament_nozzle_compatibility(const std::vector<int> &physical_map, bool final_paths)
{
    this->throw_if_canceled();
    if (!supports_filament_nozzle_constraints(m_full_print_config))
        return;
    const size_t nozzle_count = physical_nozzle_count(m_config);
    if (!valid_compatibility_nozzle_count(nozzle_count))
        throw SlicingError(filament_compatibility_nozzle_count_error());

    const size_t filament_count = std::max(m_config.filament_colour.size(), m_config.filament_diameter.size());
    DynamicPrintConfig inputs;
    for (const char *key : {"nozzle_diameter", "nozzle_volume_type", "extruder_type", "printer_model"})
        inputs.set_key_value(key, m_config.option(key)->clone());
    for (const char *key : {"filament_extruder_compatibility", "filament_allowed_nozzle_variants", "filament_settings_id", "filament_type",
                            "multi_diameter_base_variant", "single_extruder_multi_material", "multi_nozzle_diameter_mode",
                            "printer_variant", "filament_diameter_map", "filament_volume_map",
                            "filament_nozzle_types", "printer_nozzle_types", "print_nozzle_types"})
        if (const auto *option = m_full_print_config.option(key))
            inputs.set_key_value(key, option->clone());

    auto &cache = m_filament_compatibility_cache;
    // The manager can also be replaced directly by a library caller without
    // apply(). Track its effective components without serializing/mutating it.
    decltype(cache.mixed_usage) mixed_usage;
    mixed_usage.reserve(m_mixed_filament_mgr.virtual_count());
    for (size_t slot = 0; slot < m_mixed_filament_mgr.virtual_count(); ++slot) {
        const auto expanded = m_mixed_filament_mgr.expand_filament_usage(
            {static_cast<unsigned int>(filament_count + slot + 1)}, filament_count);
        mixed_usage.emplace_back(expanded.physical_filament_ids, expanded.invalid_filament_ids);
    }
    if (!cache.valid || cache.modified_count != m_modified_count || cache.plate_index != m_plate_index ||
        cache.model_id != m_model.id().id || cache.physical_map != physical_map || cache.inputs != inputs ||
        cache.checked.size() != filament_count || cache.mixed_usage != mixed_usage) {
        cache = {};
        cache.modified_count = m_modified_count;
        cache.plate_index = m_plate_index;
        cache.model_id = m_model.id().id;
        cache.inputs = std::move(inputs);
        cache.physical_map = physical_map;
        cache.mixed_usage = std::move(mixed_usage);
        cache.rules.resize(filament_count);
        cache.checked.resize(filament_count);
        // Clear a previous task's transient warning even if this task fails below.
        this->publish_filament_compatibility_warnings();
        try {
            validate_filament_constraint_cardinality(m_full_print_config, filament_count);
        } catch (const ConfigurationError &error) {
            throw SlicingError(_u8L("Invalid filament compatibility configuration.") + "\n" + error.what());
        }
        cache.valid = true;
    }
    // A normal process -> export shares the completed snapshot. A direct export
    // or changed input reaches the same check instead of trusting a success flag.
    if (cache.final_usage_checked)
        return;

    std::vector<unsigned int> filament_ids = this->collect_filament_compatibility_usage(final_paths);
    for (unsigned int &id : filament_ids) {
        if (id == std::numeric_limits<unsigned int>::max())
            throw SlicingError(_u8L("Unable to resolve a mixed filament used by the current plate."));
        ++id;
    }
    const auto usage = m_mixed_filament_mgr.expand_filament_usage(filament_ids, filament_count);
    if (!usage.valid())
        throw SlicingError(_u8L("Unable to resolve a mixed filament used by the current plate."));

    if (has_nozzle_type_parameters(m_full_print_config)) {
        // Validate the resolved real materials, including support and mixed
        // components discovered in the final paths, against the final mapping.
        DynamicPrintConfig runtime(m_full_print_config);
        runtime.set_key_value("filament_map", new ConfigOptionInts(physical_map));
        for (const char *key : {"nozzle_diameter", "nozzle_volume_type", "extruder_type"})
            runtime.set_key_value(key, m_config.option(key)->clone());
        try {
            validate_nozzle_type_runtime_config(runtime, usage.physical_filament_ids);
        } catch (const ConfigurationError &error) {
            throw SlicingError(error.what());
        }
    }

    const auto *levels = m_full_print_config.option<ConfigOptionInts>("filament_extruder_compatibility");
    const auto *variants = m_full_print_config.option<ConfigOptionStrings>("filament_allowed_nozzle_variants");
    const auto &diameters = m_config.nozzle_diameter.values;
    // full_fff_config materializes the selected physical flows here.
    const auto &flows = m_config.nozzle_volume_type.values;
    for (const unsigned int id : usage.physical_filament_ids) {
        this->throw_if_canceled();
        if (id == 0 || id > filament_count)
            throw SlicingError(_u8L("Unable to resolve a mixed filament used by the current plate."));
        const size_t filament = id - 1;
        if (cache.checked[filament])
            continue;
        if (filament >= physical_map.size())
            throw SlicingError(_u8L("Filament nozzle mapping is incomplete."));
        const int mapped_nozzle = physical_map[filament];
        if (mapped_nozzle < 1 || size_t(mapped_nozzle) > diameters.size())
            throw SlicingError(_u8L("Filament nozzle mapping points to an unavailable nozzle."));
        if (flows.empty() || (flows.size() != 1 && flows.size() != diameters.size()))
            throw SlicingError(_u8L("The physical nozzle flow types do not match the nozzle count."));

        if (!cache.rules[filament])
            cache.rules[filament] = parse_filament_rule(levels == nullptr ? 0 : levels->values[filament],
                                                       variants == nullptr ? std::string() : variants->values[filament], nozzle_count);
        const size_t nozzle = size_t(mapped_nozzle - 1);
        const PhysicalNozzleSpec spec {PhysicalNozzleIndex(nozzle), diameters[nozzle], flows[flows.size() == 1 ? 0 : nozzle]};
        cache.checked[filament] = evaluate_filament_nozzle(RealFilamentId(filament), *cache.rules[filament], spec);
        if (!cache.checked[filament]->can_use())
            throw SlicingError(compatibility_message(*cache.checked[filament], cache.inputs));
    }
    cache.final_usage_checked = final_paths;
    this->publish_filament_compatibility_warnings();
}

void Print::ensure_final_filament_nozzle_compatibility()
{
    if (!supports_filament_nozzle_constraints(m_full_print_config))
        return;
    // resolve_filament_mapping keeps this map physical while m_config's map
    // temporarily includes virtual mixed-filament proxies.
    const auto *map = m_full_print_config.option<ConfigOptionInts>("filament_map");
    if (map == nullptr)
        throw SlicingError(_u8L("Filament nozzle mapping is incomplete."));
    this->ensure_filament_nozzle_compatibility(map->values, true);
}

} // namespace Slic3r
