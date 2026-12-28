#ifndef slic3r_LegacyK3Project_hpp_
#define slic3r_LegacyK3Project_hpp_

#include "PrintConfig.hpp"
#include <functional>
#include <map>
#include <set>

namespace Slic3r {

// One report per editable native archive. Keep original 1-based row numbers
// and no parameter values (they may include scripts or connection details).
struct LegacyProjectRecovery {
    bool k3 = false;
    bool object_exclusion_disabled_for_flush = false;
    std::map<std::string, std::set<size_t>> skipped;
    void skip(const std::string &key, size_t row = 0) {
        auto &rows = skipped[key];
        if (row) rows.insert(row);
    }
};

bool is_legacy_project_metadata(const std::string &key);
bool can_recover_legacy_project_setting(const std::string &key);
enum class LegacyProjectSettingSource { Project, EmbeddedPreset, Local };
ConfigBase::OptionReader legacy_project_reader(DynamicPrintConfig &config, LegacyProjectRecovery &recovery,
                                               LegacyProjectSettingSource source);
bool read_legacy_project_setting(DynamicPrintConfig &config, const std::string &key, const std::string &value,
                                 ConfigSubstitutionContext &substitutions, LegacyProjectRecovery &recovery, bool local = false);

void reconcile_legacy_project_overrides(DynamicPrintConfig &config, size_t filaments, LegacyProjectRecovery &recovery);
void legacy_k3_hardware(const DynamicPrintConfig &config, std::vector<double> &diameters, std::vector<int> &flows);
void recover_legacy_k3_filament_map(DynamicPrintConfig &config, const std::vector<std::string> &cells,
                                    LegacyProjectRecovery &recovery);

enum class LegacyK3PresetSource { ProjectAggregate, EmbeddedPreset };

enum class LegacyK3ScopeKind { Object, Volume, HeightRange, Material };

struct LegacyK3Scope {
    LegacyK3ScopeKind kind = LegacyK3ScopeKind::Object;
    std::string object_name;
    size_t object_number = 0;
    std::string part_name;
    size_t part_number = 0;
    double min_height = 0.;
    double max_height = 0.;
};

struct LegacyK3CandidateSource {
    size_t nozzle; // Physical nozzle number in the old project, starting at 1.
    std::string type;
};

struct LegacyK3LocalCandidate {
    std::string value;
    bool inherited;
    std::vector<LegacyK3CandidateSource> sources;
};

struct LegacyK3LocalConflict {
    LegacyK3Scope scope;
    std::string key;
    std::string nozzle_type; // Empty for a parameter shared by all types.
    double diameter;
    std::vector<LegacyK3LocalCandidate> candidates;
};

using LegacyK3ChooseLocalValue = std::function<size_t(const LegacyK3LocalConflict &)>;
using LegacyK3ConflictResolver = std::function<bool(const std::vector<LegacyK3LocalConflict> &, std::vector<size_t> &)>;

void apply_legacy_k3_preset_values(
    DynamicPrintConfig &target, const DynamicPrintConfig &source, NozzleParameterTable table,
    const DynamicPrintConfig &project, const DynamicPrintConfig &printer, size_t filament_slot,
    const std::vector<size_t> &filament_rows, bool multi,
    LegacyK3PresetSource source_kind = LegacyK3PresetSource::ProjectAggregate,
    LegacyProjectRecovery *recovery = nullptr);

DynamicPrintConfig migrate_legacy_k3_local_process(
    const DynamicPrintConfig &local, const DynamicPrintConfig &project, const DynamicPrintConfig &printer,
    const DynamicPrintConfig &process, bool multi, const LegacyK3ChooseLocalValue &choose = {},
    LegacyProjectRecovery *recovery = nullptr);

class Model;
void migrate_legacy_k3_model_process(Model &model, const DynamicPrintConfig &project,
    const DynamicPrintConfig &printer, const DynamicPrintConfig &process, bool multi,
    const LegacyK3ConflictResolver &resolve = {}, LegacyProjectRecovery *recovery = nullptr);

} // namespace Slic3r

#endif
