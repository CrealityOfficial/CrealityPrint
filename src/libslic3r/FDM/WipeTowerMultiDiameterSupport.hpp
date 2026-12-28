#ifndef slic3r_WipeTowerMultiDiameterSupport_hpp_
#define slic3r_WipeTowerMultiDiameterSupport_hpp_

#include "WipeTowerMultiDiameter.hpp"
#include "WipeTowerBrim.hpp"
#include <array>
#include <unordered_set>

namespace Slic3r::MultiDiameter {
// Size an automatic ribbed tower from the purge blocks at the configured reference width.
ValidationResult resolve_tower_width(TowerPlanningInput &input, const std::function<void()> &cancel = {});
TowerPlanningResult build_multi_diameter_tower_plan(const TowerPlanningInput &input,
    const std::function<void()> &cancel, bool *used_shared_slots, std::optional<TowerSlotGroup> *retry_group,
    double *suggested_width, const std::function<ValidationResult(const MultiDiameterTowerPlan &)> &prepare_obstacles);
}

namespace Slic3r::MultiDiameter::TowerPlanning {
// One slot in one scheduling candidate. Traversal owns all referenced bands
// and leaves completed bands unchanged. Validation builds a separate cache.
struct SlotCoverage {
    ExPolygons area;
    const ExPolygons &sweep(const TowerBand &band);
    void add(const TowerBand &band);

private:
    struct Sweep {
        const TowerBand *source = nullptr;
        ExPolygons swept;
    };
    static constexpr size_t capacity = 8;
    std::array<Sweep, capacity> recent{};
    std::array<const ExPolygons *, capacity> absorbed{};
    size_t next_sweep = 0, next_area = 0;
};

struct SourceSupportRun {
    size_t first, last; // Inclusive indices of the uninterrupted supporting material in anchors.
};
std::vector<SourceSupportRun> source_support_runs(const TowerPlanningInput &input, const std::function<void()> &cancel);
bool meaningful_bed_overlap(const ExPolygons &area);
ValidationResult check_bed_boundary(const TowerBand &band, const ExPolygons &bed);
ShellWallLayers shaped_wall_layers(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan);
ValidationResult shaped_wall_outlines(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan,
    const ShellWallLayers &layers, std::map<PlanId, Polyline> &outlines, const std::function<void()> &cancel);
Polygon shell_contour(const TowerSlot &shell, const TowerLayout &layout, float base_height, float z, float first_z, float top_z,
                      const Polygon &previous, double levels = 1.);
struct PreviewDemand {
    unsigned filament;
    double height;
    double volume;
    bool first_layer = false;
    size_t visits = 1;
    double shared_height = 0.;
    bool separate_lane = false;
    size_t lanes = 1;
};
// Peak occupancy per lane, without generating any paths or schedules.
bool size_preview_slots(TowerPlanningInput &input, const std::vector<PreviewDemand> &demands,
                        bool resolve_width, MultiDiameterTowerPlan &blocks);
// One set of offsets per wall ladder. Shrink the first-layer paths in place
// so every chamfer track lands on a real lower bead, even at a new layer height.
struct WallOffsets {
    WipeTowerBrim::Layout brim{};
    Polylines paths;
    int level = 0;
    size_t tracks_per_loop = 1;

    void taper(bool same_depth);
};
ValidationResult first_layer_brim(const TowerLayout &layout, const MultiDiameterTowerPlan &plan,
    size_t index, float height, float top, WallOffsets &offsets);
ValidationResult wall_offsets(const TowerLayout &layout, const MultiDiameterTowerPlan &plan,
    const TowerBand &band, WallOffsets &offsets);
double common_fill_height(const MultiDiameterTowerPlan &plan);
// Use the same bead width at the ends of purge rows and their supporting tracks.
// Convert a standalone purge-block depth to the occupied Y extent of its strip.
double occupied_slot_depth(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan, size_t slot, double depth);
TowerSlot fill_slot(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan, const TowerBand &band);
double fill_edge_spacing(const TowerSlot &slot, double common_edge_height);
struct FittedRows { size_t count; double width; };
std::optional<FittedRows> fitted_purge_rows(const TowerPlanningInput &input, const TowerSlot &slot,
    const TowerBand &band, const TowerMaterial &spec, double edge_height);
// Rebuild only the frozen tower geometry. The original remains usable on rejection.
std::optional<MultiDiameterTowerPlan> purge_grid_candidate(const TowerPlanningInput &input,
    const MultiDiameterTowerPlan &selected, const std::function<void()> &cancel = {}, SignatureMode mode = SignatureMode::Refresh);
bool fit_dense_purge_widths(const TowerPlanningInput &input, MultiDiameterTowerPlan &plan,
    const std::function<void()> &cancel = {}, SignatureMode mode = SignatureMode::Refresh);
double tower_bridge_limit(const TowerPlanningInput &input, const TowerMaterial &material, double layer_height);
std::vector<TowerAnchor>::const_iterator first_structure_anchor(const TowerPlanningInput &input, double z);
bool can_join_change(const TowerBand &band, const TowerAnchor &outgoing, const TowerAnchor &incoming);
// Compare only arithmetic noise at an existing source height, never whole preview layers.
inline constexpr double schedule_z_tolerance = 1e-9;
struct TowerVisitSummary {
    size_t entries = 0, split_groups = 0, material_returns = 0;
    std::set<PlanId> split_anchors;
};
TowerVisitSummary tower_visit_summary(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan,
    const std::function<void()> &cancel = {});
struct TowerSupportOrder {
    std::map<PlanId, const TowerAnchor *> before; // Join the existing tower visit before this source.
    std::map<PlanId, const TowerAnchor *> after;  // Finish the active material while retaining its next anchor.
    std::set<PlanId> leaders; // Existing tower bands at a source with no primary purge.
};
TowerSupportOrder same_layer_support_order(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan);
std::map<PlanId, const TowerBand *> same_anchor_support_targets(const TowerPlanningInput &input,
    const MultiDiameterTowerPlan &plan, const std::map<PlanId, const TowerAnchor *> &joined);
// A contact remains a material boundary even when its structural tail may be thinned.
bool requires_solid_contact(const TowerPlanningInput &input, const TowerBand &lower, const TowerBand &upper);
inline bool can_thin_fill(const TowerPlanningInput &input, TowerPathKind kind, bool has_purge)
{
    return kind == TowerPathKind::SupportFill || (input.sparse_finish_fill && kind == TowerPathKind::FinishFill) ||
           (kind == TowerPathKind::MaterialContact && (!has_purge || input.sparse_finish_fill));
}
// Identify both sides of eligible contacts, including a supporting band
// whose own upper surface has a different filament but no contact path.
template<class Bands>
std::unordered_set<PlanId> contact_bands(const TowerPlanningInput &input, const Bands &bands)
{
    std::unordered_set<PlanId> result;
    for (const auto &[id, upper] : bands) {
        if (upper->kind != TowerBandKind::Interior) continue;
        for (PlanId below : upper->supporting_bands) {
            const auto it = bands.find(below);
            if (it != bands.end() && it->second->filament_id != upper->filament_id &&
                !requires_solid_contact(input, *it->second, *upper)) {
                result.insert(below);
                result.insert(id);
            }
        }
    }
    return result;
}

// Run after order selection, on a copy of the selected grid. Previously
// accepted sparse bands and every non-contact band stay fixed.
bool thin_material_contacts(const TowerPlanningInput &input, MultiDiameterTowerPlan &plan,
    const std::function<void()> &cancel = {}, SignatureMode mode = SignatureMode::Refresh);

struct PurgeStartPoints { Point entry, tip, turn; };
std::optional<PurgeStartPoints> purge_start_points(const Polyline &path, double requested, bool iron);
const Points &support_points(const TowerPath &part, const TowerLayout &layout, bool split_purge, Points &scratch);
struct BridgeBearing {
    Vec2d start, axis, normal, minimum, maximum;
    double length, radius;
    bool round_start;
};
using BridgeBearings = std::vector<BridgeBearing>;
BridgeBearings rounded_bridge_bearings(const TowerBand &band, const std::function<void()> &cancel = {},
    const TowerLayout *split_layout = nullptr);
const char *check_emitted_bridge_support(const TowerPlanningInput &input, const TowerBand &upper,
    const std::vector<const BridgeBearings *> &lower, bool continuous_contact, double &longest_mm,
    const std::function<void()> &cancel = {}, bool split_purge = false);
}
#endif
