#ifndef slic3r_FilamentCompatibility_hpp_
#define slic3r_FilamentCompatibility_hpp_

#include "PrintConfig.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r {

// Both are zero-based. A real filament slot is not a physical nozzle or a variant row.
struct RealFilamentId {
    explicit RealFilamentId(size_t index) : value(index) {}
    size_t value;
};

struct PhysicalNozzleIndex {
    explicit PhysicalNozzleIndex(size_t index) : value(index) {}
    size_t value;
};

// The legacy signed integer stores three bits per physical position, low position first.
inline constexpr size_t compatibility_bits_per_nozzle = 3;
inline constexpr size_t max_compatibility_nozzles = std::numeric_limits<int32_t>::digits / compatibility_bits_per_nozzle;
inline constexpr bool valid_compatibility_nozzle_count(size_t count) { return count > 0 && count <= max_compatibility_nozzles; }

// Count installed positions, even when several positions share a parameter row.
size_t physical_nozzle_count(const ConfigOptionResolver &printer);
bool supports_filament_nozzle_constraints(const ConfigOptionResolver &printer);
std::string filament_compatibility_nozzle_count_error();

enum class FilamentCompatibilityStatus {
    Allowed,
    Warning,
    SevereWarning,
    Forbidden,
    InvalidConfiguration
};

// Stable, non-localized reasons. The caller owns presentation and interaction.
enum class FilamentCompatibilityReason {
    None,
    PositionForbidden,
    PositionWarning,
    PositionSevereWarning,
    NozzleVariantNotAllowed,
    NegativeCompatibilityEncoding,
    CompatibilityEncodingOutOfRange,
    ReservedCompatibilityLevel,
    EmptyNozzleVariantEntry,
    MalformedNozzleVariantEntry,
    InvalidAllowedNozzleDiameter,
    UnknownAllowedNozzleVolumeType,
    InvalidPhysicalNozzleCount,
    InvalidPhysicalNozzleIndex,
    InvalidPhysicalNozzleDiameter,
    InvalidPhysicalNozzleVolumeType,
    SelectedNozzleMismatch,
    MissingNozzleParameters
};

struct FilamentNozzleVariant {
    double diameter;
    NozzleVolumeType volume_type;
};

struct FilamentCompatibilityDiagnostic {
    FilamentCompatibilityReason reason {FilamentCompatibilityReason::None};
    std::optional<PhysicalNozzleIndex> encoded_nozzle;
    std::optional<size_t> whitelist_entry; // Zero-based entry in the original string.
    std::string value; // Offending input, encoded level, or the unmatched whitelist.
    std::optional<FilamentNozzleVariant> selection {}; // Requested diameter and flow on a mismatched assignment.
};

struct PhysicalNozzleSpec {
    PhysicalNozzleIndex index;
    double diameter;
    // Raw NozzleVolumeType code, checked before any conversion to that enum.
    int volume_type;
};

// Only the parser can populate this value, so evaluation can reuse validated rules.
class ParsedFilamentRule {
public:
    bool valid() const { return !m_error.has_value(); }
    const std::optional<FilamentCompatibilityDiagnostic>& error() const { return m_error; }
    const std::vector<FilamentCompatibilityStatus>& nozzle_statuses() const { return m_nozzle_statuses; }
    const std::vector<FilamentNozzleVariant>& allowed_variants() const { return m_allowed_variants; }
    const std::string& allowed_variants_text() const { return m_allowed_variants_text; }

private:
    ParsedFilamentRule() = default;
    std::vector<FilamentCompatibilityStatus> m_nozzle_statuses;
    std::vector<FilamentNozzleVariant> m_allowed_variants;
    std::string m_allowed_variants_text;
    std::optional<FilamentCompatibilityDiagnostic> m_error;

    friend ParsedFilamentRule parse_filament_rule(int, const std::string&, size_t);
};

struct FilamentCompatibilityResult {
    RealFilamentId filament_id;
    PhysicalNozzleSpec nozzle;
    FilamentCompatibilityStatus status {FilamentCompatibilityStatus::InvalidConfiguration};
    std::vector<FilamentCompatibilityDiagnostic> diagnostics;

    bool can_use() const;
    bool has_warning() const;
};

// Direct feed is mapped again by the printer. Only different slicing
// specifications require a choice. A newly introduced risk needs review.
enum class DirectFeedGrouping { Unavailable, Ready, ChooseSpecification, ReviewRisk };

// One immutable UI/grouping snapshot; malformed single-filament option arrays
// keep a row-level error instead of making an unused spare prevent project load.
struct FilamentCompatibilityMatrix {
    std::vector<PhysicalNozzleSpec> nozzles;
    std::vector<std::vector<FilamentCompatibilityResult>> results;
    std::vector<std::string> filament_errors;

    bool empty() const { return results.empty(); }
    const FilamentCompatibilityResult* result(size_t filament, size_t nozzle) const;
    std::vector<std::vector<FilamentCompatibilityStatus>> statuses() const;

    DirectFeedGrouping direct_feed_grouping(size_t filament, int saved_nozzle, const std::vector<bool> &allowed) const;
    bool needs_direct_feed_grouping(const std::vector<int> &saved, const std::vector<bool> &allowed,
                                    const std::vector<std::vector<size_t>> &plate_filaments) const;

    // Use a matrix filtered by the selected nozzle specification. Keep usable
    // assignments and leave unresolved slots to the caller's validation.
    std::vector<int> remap_compatible_nozzles(const std::vector<int> &saved,
                                              const std::vector<bool> &allowed,
                                              const std::vector<bool> &recommended) const;
};

// Supply all physical positions. For a single candidate, parse with the full count and evaluate its index.
FilamentCompatibilityMatrix build_filament_compatibility_matrix(
    const std::vector<DynamicPrintConfig> &filament_configs,
    const std::vector<PhysicalNozzleSpec> &nozzles);

// Invalid input is reported in the parsed value, never converted to unrestricted.
ParsedFilamentRule parse_filament_rule(int encoded_levels, const std::string &allowed_variants, size_t nozzle_count);
// A single material preset may omit both fields. Malformed option arrays throw ConfigurationError.
ParsedFilamentRule parse_filament_rule(const DynamicPrintConfig &filament, size_t nozzle_count);

// Uses the selected physical nozzle's real specification; no parameter-row fallback.
FilamentCompatibilityResult evaluate_filament_nozzle(RealFilamentId filament_id,
                                                     const ParsedFilamentRule &rule,
                                                     const PhysicalNozzleSpec &nozzle);

// Lower priority is preferable. This is independent of the serialized 0/1/2/3 codes.
int filament_compatibility_priority(FilamentCompatibilityStatus status);

} // namespace Slic3r

#endif // slic3r_FilamentCompatibility_hpp_
