#include "FilamentCompatibility.hpp"
#include "Exception.hpp"
#include "libslic3r.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <locale>
#include <sstream>
#include <string_view>
#include <tuple>
#include <utility>

namespace Slic3r {
namespace {

using Status = FilamentCompatibilityStatus;
using Reason = FilamentCompatibilityReason;

std::string_view trim_ascii(std::string_view text)
{
    constexpr std::string_view whitespace = " \t\r\n\f\v";
    const size_t first = text.find_first_not_of(whitespace);
    if (first == std::string_view::npos)
        return {};
    return text.substr(first, text.find_last_not_of(whitespace) - first + 1);
}

bool valid_volume_type(int type)
{
    switch (type) {
    case nvtStandard:
    case nvtHighFlow:
    case nvtHybrid:
    case nvtTPUHighFlow:
        return true;
    default:
        return false;
    }
}

bool parse_diameter(std::string_view text, double &diameter)
{
    // Neither a translated decimal separator nor a numeric prefix is accepted.
    std::istringstream input{std::string(text)};
    input.imbue(std::locale::classic());
    input >> std::noskipws >> diameter;
    return bool(input) && input.eof() && std::isfinite(diameter) && diameter > 0.;
}

FilamentCompatibilityDiagnostic diagnostic(Reason reason, std::string value = {})
{
    return {reason, std::nullopt, std::nullopt, std::move(value)};
}

} // namespace

size_t physical_nozzle_count(const ConfigOptionResolver &printer)
{
    const auto *diameters = printer.option<ConfigOptionFloats>("nozzle_diameter");
    return diameters == nullptr ? 0 : diameters->size();
}

ParsedFilamentRule parse_filament_rule(int encoded_levels, const std::string &allowed_variants, size_t nozzle_count)
{
    ParsedFilamentRule rule;
    rule.m_allowed_variants_text = allowed_variants;
    const auto fail = [&rule](FilamentCompatibilityDiagnostic error) {
        rule.m_error = std::move(error);
        rule.m_allowed_variants.clear();
        return rule;
    };

    // Validate the whole layout before any shift, even for unrestricted materials.
    if (!valid_compatibility_nozzle_count(nozzle_count))
        return fail(diagnostic(Reason::InvalidPhysicalNozzleCount, std::to_string(nozzle_count)));
    if (encoded_levels < 0)
        return fail(diagnostic(Reason::NegativeCompatibilityEncoding, std::to_string(encoded_levels)));
    const uint32_t encoded = uint32_t(encoded_levels);
    if ((encoded >> (compatibility_bits_per_nozzle * nozzle_count)) != 0)
        return fail(diagnostic(Reason::CompatibilityEncodingOutOfRange, std::to_string(encoded_levels)));
    rule.m_nozzle_statuses.resize(nozzle_count);
    for (size_t index = 0; index < nozzle_count; ++index) {
        const uint32_t level = (encoded >> (compatibility_bits_per_nozzle * index)) & 7u;
        switch (level) {
        case 0: rule.m_nozzle_statuses[index] = Status::Allowed; break;
        case 1: rule.m_nozzle_statuses[index] = Status::Forbidden; break;
        case 2: rule.m_nozzle_statuses[index] = Status::SevereWarning; break;
        case 3: rule.m_nozzle_statuses[index] = Status::Warning; break;
        default: {
            auto error = diagnostic(Reason::ReservedCompatibilityLevel, std::to_string(level));
            error.encoded_nozzle = PhysicalNozzleIndex(index);
            return fail(std::move(error));
        }
        }
    }

    const std::string_view text = trim_ascii(allowed_variants);
    if (text.empty())
        return rule;

    const auto &volume_types = ConfigOptionEnum<NozzleVolumeType>::get_enum_values();
    size_t begin = 0;
    size_t entry_index = 0;
    for (;;) {
        const size_t end = text.find(';', begin);
        const std::string_view entry = trim_ascii(text.substr(begin,
            end == std::string_view::npos ? std::string_view::npos : end - begin));
        const auto entry_error = [&](Reason reason, std::string_view value) {
            auto error = diagnostic(reason, std::string(value));
            error.whitelist_entry = entry_index;
            return fail(std::move(error));
        };
        if (entry.empty())
            return entry_error(Reason::EmptyNozzleVariantEntry, entry);

        const size_t colon = entry.find(':');
        if (colon == std::string_view::npos || entry.find(':', colon + 1) != std::string_view::npos)
            return entry_error(Reason::MalformedNozzleVariantEntry, entry);
        const std::string_view diameter_text = trim_ascii(entry.substr(0, colon));
        const std::string_view volume_text = trim_ascii(entry.substr(colon + 1));
        if (diameter_text.empty() || volume_text.empty())
            return entry_error(Reason::MalformedNozzleVariantEntry, entry);

        double diameter = 0.;
        if (!parse_diameter(diameter_text, diameter))
            return entry_error(Reason::InvalidAllowedNozzleDiameter, diameter_text);
        const auto volume = volume_types.find(std::string(volume_text));
        if (volume == volume_types.end() || !valid_volume_type(volume->second))
            return entry_error(Reason::UnknownAllowedNozzleVolumeType, volume_text);
        const NozzleVolumeType volume_type = static_cast<NozzleVolumeType>(volume->second);

        // Remove numerically identical entries (0.4/0.40), not nearby entries:
        // approximate deduplication can change the matching boundary of a whitelist.
        const bool duplicate = std::any_of(rule.m_allowed_variants.begin(), rule.m_allowed_variants.end(),
            [diameter, volume_type](const FilamentNozzleVariant &variant) {
                return variant.diameter == diameter && variant.volume_type == volume_type;
            });
        if (!duplicate)
            rule.m_allowed_variants.push_back({diameter, volume_type});

        if (end == std::string_view::npos)
            return rule;
        begin = end + 1;
        ++entry_index;
    }
}

ParsedFilamentRule parse_filament_rule(const DynamicPrintConfig &filament, size_t nozzle_count)
{
    validate_filament_constraint_cardinality(filament, 1);
    const auto *levels = filament.option<ConfigOptionInts>("filament_extruder_compatibility");
    const auto *variants = filament.option<ConfigOptionStrings>("filament_allowed_nozzle_variants");
    return parse_filament_rule(levels == nullptr ? 0 : levels->values.front(),
                               variants == nullptr ? std::string() : variants->values.front(), nozzle_count);
}

bool FilamentCompatibilityResult::can_use() const
{
    return status == Status::Allowed || status == Status::Warning || status == Status::SevereWarning;
}

bool FilamentCompatibilityResult::has_warning() const
{
    return status == Status::Warning || status == Status::SevereWarning;
}

int filament_compatibility_priority(FilamentCompatibilityStatus status)
{
    switch (status) {
    case Status::Allowed: return 0;
    case Status::Warning: return 1;
    case Status::SevereWarning: return 2;
    case Status::Forbidden: return 3;
    case Status::InvalidConfiguration: return 4;
    }
    return 4;
}

FilamentCompatibilityResult evaluate_filament_nozzle(RealFilamentId filament_id,
                                                     const ParsedFilamentRule &rule,
                                                     const PhysicalNozzleSpec &nozzle)
{
    FilamentCompatibilityResult result{filament_id, nozzle};
    if (!rule.valid()) {
        result.diagnostics.push_back(*rule.error());
        return result;
    }
    // Unrestricted material data does not make an invalid physical nozzle valid.
    if (nozzle.index.value >= rule.nozzle_statuses().size()) {
        result.diagnostics.push_back(diagnostic(Reason::InvalidPhysicalNozzleIndex, std::to_string(nozzle.index.value)));
        return result;
    }
    if (!std::isfinite(nozzle.diameter) || nozzle.diameter <= 0.) {
        result.diagnostics.push_back(diagnostic(Reason::InvalidPhysicalNozzleDiameter));
        return result;
    }
    if (!valid_volume_type(nozzle.volume_type)) {
        result.diagnostics.push_back(diagnostic(Reason::InvalidPhysicalNozzleVolumeType));
        return result;
    }

    const Status position_status = rule.nozzle_statuses()[nozzle.index.value];
    if (position_status == Status::Forbidden)
        result.diagnostics.push_back(diagnostic(Reason::PositionForbidden, "1"));
    const bool variant_allowed = rule.allowed_variants().empty() ||
        std::any_of(rule.allowed_variants().begin(), rule.allowed_variants().end(),
            [&nozzle](const FilamentNozzleVariant &variant) {
                // Use the same absolute diameter precision as the existing nozzle selectors.
                return variant.volume_type == nozzle.volume_type && std::abs(variant.diameter - nozzle.diameter) < EPSILON;
            });
    if (!variant_allowed)
        result.diagnostics.push_back(diagnostic(Reason::NozzleVariantNotAllowed, rule.allowed_variants_text()));
    if (position_status == Status::Forbidden || !variant_allowed) {
        result.status = Status::Forbidden;
        return result;
    }

    result.status = position_status;
    if (position_status == Status::SevereWarning)
        result.diagnostics.push_back(diagnostic(Reason::PositionSevereWarning, "2"));
    else if (position_status == Status::Warning)
        result.diagnostics.push_back(diagnostic(Reason::PositionWarning, "3"));
    return result;
}

const FilamentCompatibilityResult* FilamentCompatibilityMatrix::result(size_t filament, size_t nozzle) const
{
    return filament < results.size() && nozzle < results[filament].size()
        ? &results[filament][nozzle] : nullptr;
}

std::vector<std::vector<FilamentCompatibilityStatus>> FilamentCompatibilityMatrix::statuses() const
{
    std::vector<std::vector<FilamentCompatibilityStatus>> matrix(
        results.size(), std::vector<FilamentCompatibilityStatus>(nozzles.size(), FilamentCompatibilityStatus::InvalidConfiguration));
    for (size_t filament = 0; filament < results.size(); ++filament)
        for (size_t nozzle = 0; nozzle < results[filament].size() && nozzle < nozzles.size(); ++nozzle)
            matrix[filament][nozzle] = results[filament][nozzle].status;
    return matrix;
}

DirectFeedGrouping FilamentCompatibilityMatrix::direct_feed_grouping(
    size_t filament, int saved_nozzle, const std::vector<bool> &allowed) const
{
    // The recipe matrix already restricts a multi-diameter selection to its
    // chosen diameter and flow, and a single-diameter selection to its diameter.
    const PhysicalNozzleSpec *first = nullptr;
    bool safe_or_retained = false;
    for (size_t n = 0; n < nozzles.size(); ++n) {
        const auto *candidate = result(filament, n);
        if (!candidate || !candidate->can_use() || (!allowed.empty() && (n >= allowed.size() || !allowed[n])))
            continue;
        const auto &spec = nozzles[n];
        if (first && (std::abs(first->diameter - spec.diameter) >= EPSILON || first->volume_type != spec.volume_type))
            return DirectFeedGrouping::ChooseSpecification;
        first = &spec;
        safe_or_retained |= candidate->status == Status::Allowed || saved_nozzle == int(n + 1);
    }
    if (!first)
        return DirectFeedGrouping::Unavailable;
    return safe_or_retained ? DirectFeedGrouping::Ready : DirectFeedGrouping::ReviewRisk;
}

bool FilamentCompatibilityMatrix::needs_direct_feed_grouping(const std::vector<int> &saved,
    const std::vector<bool> &allowed, const std::vector<std::vector<size_t>> &plate_filaments) const
{
    for (const auto &plate : plate_filaments) {
        for (size_t slot : plate) {
            const auto action = direct_feed_grouping(slot, slot < saved.size() ? saved[slot] : 0, allowed);
            if (action == DirectFeedGrouping::ChooseSpecification || action == DirectFeedGrouping::ReviewRisk)
                return true;
        }
    }
    return false;
}

std::vector<int> FilamentCompatibilityMatrix::remap_compatible_nozzles(
    const std::vector<int> &saved, const std::vector<bool> &allowed, const std::vector<bool> &recommended) const
{
    if (empty() || nozzles.empty() || (!allowed.empty() && allowed.size() != nozzles.size()) ||
        (!recommended.empty() && recommended.size() != nozzles.size()))
        return saved;

    std::vector<int> mapping = saved;
    mapping.resize(results.size(), 0);
    std::vector<bool> occupied(nozzles.size(), false);
    std::vector<size_t> displaced;
    std::vector<std::vector<size_t>> candidates(results.size());
    for (size_t slot = 0; slot < results.size(); ++slot) {
        const int id = mapping[slot];
        const auto *current = id > 0 ? result(slot, size_t(id - 1)) : nullptr;
        if (current && current->can_use() && size_t(id) <= nozzles.size() && (allowed.empty() || allowed[id - 1])) {
            occupied[id - 1] = true;
            continue;
        }
        for (size_t n = 0; n < nozzles.size(); ++n) {
            const auto *candidate = result(slot, n);
            // Never introduce a new material warning silently.
            if (candidate && candidate->status == Status::Allowed && (allowed.empty() || allowed[n]))
                candidates[slot].push_back(n);
        }
        if (!candidates[slot].empty())
            displaced.push_back(slot);
    }

    // Reserve scarce positions first, keeping slot order for equal choices.
    std::stable_sort(displaced.begin(), displaced.end(), [&](size_t a, size_t b) {
        return candidates[a].size() < candidates[b].size();
    });

    // Keep a shared nozzle shared after a move. Prefer unused positions for
    // distinct groups, but allow sharing if there are fewer identical nozzles.
    std::vector<int> moved_to(nozzles.size(), 0);
    for (size_t slot : displaced) {
        const int old = mapping[slot];
        const bool known = old > 0 && size_t(old) <= moved_to.size();
        const auto rank = [&](size_t n) {
            return std::make_tuple(known && moved_to[old - 1] == int(n + 1),
                                   !occupied[n], !recommended.empty() && recommended[n]);
        };
        const auto &choices = candidates[slot];
        const size_t best = *std::max_element(choices.begin(), choices.end(), [&](size_t a, size_t b) {
            return rank(a) < rank(b);
        });
        mapping[slot] = int(best + 1);
        occupied[best] = true;
        if (known && !moved_to[old - 1])
            moved_to[old - 1] = mapping[slot];
    }
    return mapping;
}

FilamentCompatibilityMatrix build_filament_compatibility_matrix(
    const std::vector<DynamicPrintConfig> &filament_configs,
    const std::vector<PhysicalNozzleSpec> &nozzles)
{
    FilamentCompatibilityMatrix matrix;
    matrix.nozzles = nozzles;
    matrix.results.resize(filament_configs.size());
    matrix.filament_errors.resize(filament_configs.size());
    for (size_t filament = 0; filament < filament_configs.size(); ++filament) {
        try {
            const ParsedFilamentRule rule = parse_filament_rule(filament_configs[filament], nozzles.size());
            matrix.results[filament].reserve(nozzles.size());
            for (const PhysicalNozzleSpec &nozzle : nozzles)
                matrix.results[filament].emplace_back(evaluate_filament_nozzle(RealFilamentId(filament), rule, nozzle));
        } catch (const ConfigurationError &error) {
            matrix.filament_errors[filament] = error.what();
        }
    }
    return matrix;
}

} // namespace Slic3r
