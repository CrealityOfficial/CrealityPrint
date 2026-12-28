#ifndef slic3r_MultiDiameterModel_hpp_
#define slic3r_MultiDiameterModel_hpp_

#include "AdaptiveLayerMerge.hpp"
#include "BoundingBox.hpp"
#include "ExPolygon.hpp"
#include "ExtrusionEntityCollection.hpp"
#include "PrintConfig.hpp"
#include "SurfaceCollection.hpp"
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <unordered_map>
#include <utility>

namespace Slic3r {
class Flow;
class ModelObject;
class Print;
class PrintObject;
class PrintRegion;

namespace FillAdaptive { struct Octree; }
namespace FillLightning { class Generator; }

namespace MultiDiameter {

struct SupportMergePlan;

// Controlled native output uses loop clipping and excludes spiral/ZAA modes.
// Remove point moves and separate disconnected planar runs before computing
// footprints and binding events. Retain all original moving segments.
// Count only loops consumed by native seam-gap clipping. A surviving loop may
// still use a scarf after seam placement.
size_t remove_native_empty_loops(ExtrusionEntityCollection &paths,
    const PrintRegionConfig &config, double nozzle_diameter, bool bed_contact,
    const std::function<void()> &cancel);

// Detached model geometry and paths. Nothing here replaces live Layer geometry
// or authorizes export: event binding follows in step 6.
enum class ModelDispositionKind { BandSampling, ThinTransfer, BandProjection, Suppressed, JointWallCoverage };
enum class ModelRecoveryKind {
    Independent, AbsorbUp, AbsorbDown, Repartition, DiameterUp, DiameterDown,
    SuppressedFloatingBase, SuppressedUnresolved, SuppressedNoPath,
    SuppressedPrecision
};

constexpr bool is_precision_suppression(ModelRecoveryKind kind)
{
    return kind == ModelRecoveryKind::SuppressedPrecision;
}

constexpr bool is_model_suppression(ModelRecoveryKind kind)
{
    return kind == ModelRecoveryKind::SuppressedFloatingBase ||
           kind == ModelRecoveryKind::SuppressedUnresolved ||
           kind == ModelRecoveryKind::SuppressedNoPath || is_precision_suppression(kind);
}

struct ModelRecoveryRecord {
    ModelRecoveryKind kind = ModelRecoveryKind::Independent;
    size_t region = invalid_index;
    LayerBand source_band;
    ExPolygons area;
    std::vector<PlanId> result_patch_ids; // Empty for a deliberate suppression.
};

struct ModelDisposition {
    ModelDispositionKind kind = ModelDispositionKind::BandSampling;
    size_t source_region = invalid_index;
    size_t target_region = invalid_index; // invalid for suppression.
    LayerBand band;
    ExPolygons area;
};

struct ModelRegionGeometry {
    RegionRef source;
    PrintRegionConfig config;
    NozzleAssignment nozzle;
    size_t transfer_group = invalid_index;
    // Indexed by object-local fine layer. Empty original geometry is meaningful.
    std::vector<ExPolygons> original;
    // Coordinated fine-layer classification reference. Settled patches own
    // deposition; recovery/suppression never rewrites this reference.
    std::vector<ExPolygons> effective;
    std::vector<unsigned char> active;
    // Proposals only: unresolved short tails/oversized cells are not deposition.
    std::vector<LayerBand> candidates;
};

struct ModelWallPatch {
    PlanId id = 0;
    size_t region = invalid_index; // Effective, not original, material/config owner.
    LayerBand band;
    ExPolygons area;
    ModelHeightPolicy height_policy = ModelHeightPolicy::Normal;
    bool bed_contact = false;
    std::optional<size_t> recovery_index;
};

struct ModelWallOutput {
    PlanId patch_id = 0;
    PlanId wall_carrier_patch_id = 0; // Shared walls reference a real output here.
    // Native paths retain their roles, widths, actual heights and mm3_per_mm.
    ExtrusionEntityCollection perimeters;
    ExtrusionEntityCollection thin_fills;
    SurfaceCollection fill_surfaces;
    ExPolygons fill_no_overlap;
    std::vector<LoopNode> loop_nodes;
};

enum class ModelResidualKind { NoBand, TooThin };

struct ModelWallResidual {
    size_t region = invalid_index;
    LayerBand band;
    ExPolygons area;
    // Explicit orphan from planning, never a raw-slice minus output fringe.
    ModelResidualKind kind = ModelResidualKind::NoBand;
    bool floating = false;
};

struct ModelFineSurfaces {
    SurfaceCollection surfaces;
    ExPolygons no_overlap;
};

using ModelFillCrossSection = DepositionCrossSection;
// Settled material/configuration volume. Surface roles partition this domain;
// they do not independently re-plan material ownership or nozzle-height phase.
struct ModelFillBand {
    PlanId id = 0;
    size_t region = invalid_index;
    LayerBand band;
    ExPolygons area;
    ExPolygons solid_required; // Independent source demand, never replaced with final surface output.
    NozzleAssignment nozzle;
    ModelHeightPolicy height_policy = ModelHeightPolicy::Normal;
    std::optional<size_t> recovery_index;
    PlanId wall_patch_id = 0;
    bool includes_sparse = false;
    bool includes_solid = false;
};

struct ModelFillPatch {
    PlanId id = 0;
    PlanId fill_band_id = 0;
    size_t region = invalid_index;
    PlanId wall_patch_id = 0; // Optional source, never a claim of fill coverage.
    LayerBand band;
    // Final role partition for this domain, including native safety edge handling.
    // Different Flow groups must consume it without a second safety expansion.
    Surface surface;
    ExPolygons no_overlap;
    NozzleAssignment nozzle;
    ModelHeightPolicy height_policy = ModelHeightPolicy::Normal;
    bool bed_contact = false;
    std::optional<size_t> recovery_index;
    // Set only after checking the round bead's lower envelope and anchoring.
    bool allow_round_bridge = false;
    std::string bridge_policy_reason;
};

struct ModelFillOutput {
    PlanId patch_id = 0;
    PlanId fill_carrier_patch_id = 0; // Native group paths are emitted once by this member.
    double actual_height = 0.;
    ModelFillCrossSection cross_section = ModelFillCrossSection::Ordinary;
    ExtrusionEntityCollection fills;
};

// A model fill may consume support only after its native paths exist. Keep the
// exact supporting task identities; candidate support polygons are not proof.
struct ModelSupportContact {
    PlanId fill_patch_id = 0;
    std::vector<PlanId> support_task_ids;
    bool fully_supported = false;
};

struct ModelFillSuppression {
    size_t region = invalid_index;
    LayerBand band;
    ExPolygons area;
    ModelRecoveryKind reason = ModelRecoveryKind::SuppressedUnresolved;
};

// Uncovered solid area remaining after actual wall and fill deposition.
struct ModelSolidInfillGap {
    PlanId carrier_id;
    size_t region;
    size_t filament_id;
    LayerBand band;
    double spacing_mm;
    ExPolygons uncovered;
};

bool is_tower_placement_option(const std::string &key);

using ConfigEvidence = std::vector<std::pair<std::string, std::string>>;
struct PlacedSliceSource {
    size_t object_id;
    size_t slice_timestamp;
    Point shift;
    bool operator==(const PlacedSliceSource &other) const
    {
        return object_id == other.object_id && slice_timestamp == other.slice_timestamp && shift == other.shift;
    }
};

struct ModelSourceEvidence {
    size_t print_id = 0;
    size_t object_id = 0;
    size_t slice_timestamp = 0;
    ConfigEvidence print_config;
    ConfigEvidence object_config;
    std::vector<ConfigEvidence> region_configs;
    std::vector<double> transform;
    std::vector<PlacedSliceSource> placed_slices;
    bool interlocking_wall_shells = false;
    bool fixed_volume_materials = false;
};

using ModelLayerGeometry = std::vector<std::vector<ExPolygons>>; // Region x object-local fine layer.
struct ModelWallPlan;
namespace ModelPlanning {
// One read-only coverage per finalized wall plan, indexed by region and fine layer.
struct SettledModelGeometry;
ValidationResult publish_settled_model_geometry(ModelWallPlan &plan, const std::function<void()> &cancel = {});
ValidationResult validate_settled_model_geometry(const ModelWallPlan &plan);
const ModelLayerGeometry &settled_model_geometry(const ModelWallPlan &plan);
}

// Built during fine-layer bridge analysis. The trees own their geometry and
// can be read by parallel fill groups after the surface workspace is gone.
struct ModelFillTrees {
    std::shared_ptr<FillAdaptive::Octree> adaptive;
    std::shared_ptr<FillAdaptive::Octree> support;
    std::shared_ptr<FillLightning::Generator> lightning;
};

struct ModelWallPlan {
    PlanStamp stamp;
    ModelSourceEvidence evidence;
    LayerGrid grid;
    std::vector<double> slice_z;
    std::vector<float> outer_wall_width;
    std::vector<ModelRegionGeometry> regions;
    std::vector<ModelDisposition> dispositions;
    std::vector<ModelRecoveryRecord> recoveries;
    const std::vector<ModelWallPatch> &wall_patches() const { return m_wall_patches; }
    void add_wall_patch(ModelWallPatch patch)
    {
        m_wall_patches.push_back(std::move(patch));
        m_settled_geometry.reset();
    }
    void replace_wall_patches(std::vector<ModelWallPatch> patches)
    {
        m_wall_patches = std::move(patches);
        m_settled_geometry.reset();
    }
    std::vector<ModelWallResidual> residuals;
    std::vector<ModelWallOutput> walls; // One entry per patch, same order.
    std::vector<std::vector<ModelFineSurfaces>> fine_surfaces; // Region x fine layer.
    ModelFillTrees fill_trees;
    std::vector<ModelFillBand> fill_bands;
    std::vector<ModelFillPatch> fill_patches;
    std::vector<ModelFillOutput> fills;
    std::vector<ModelRecoveryRecord> fill_recoveries;
    std::vector<ModelFillSuppression> fill_suppressions;
    std::vector<ModelSolidInfillGap> omitted_solid_infill;
    std::vector<ModelSupportContact> support_contacts;
    // All fine-grid source geometry remains available for step 5. No live
    // fill_surfaces are cleared, and missing output is never called coverage.
private:
    std::vector<ModelWallPatch> m_wall_patches;
    std::shared_ptr<const ModelPlanning::SettledModelGeometry> m_settled_geometry;
    friend ValidationResult ModelPlanning::publish_settled_model_geometry(ModelWallPlan &, const std::function<void()> &);
    friend ValidationResult ModelPlanning::validate_settled_model_geometry(const ModelWallPlan &);
    friend const ModelLayerGeometry &ModelPlanning::settled_model_geometry(const ModelWallPlan &);
};

using ModelWallPlanningResult = std::variant<ModelWallPlan, PlanError>;

namespace ModelPlanning {
// Bounds from the same compensated raw slices as the model plan, valid only
// during one plate build on its owning slicing thread.
class PlacedModelSlices {
public:
    PlacedModelSlices(Print &print, const std::function<void()> &cancel);
    // Completed support plans are owned by the plate bindings. Only a support
    // query includes their footprints; wall planning still sees models alone.
    void record_support(const PrintObject &object, const SupportMergePlan &plan);
    std::vector<ExPolygons> neighbors(const PrintObject &object, const LayerGrid &grid,
                                      const std::function<void()> &cancel, const BoundingBox *support_bounds = nullptr) const;

private:
    std::unordered_map<const PrintObject *, BoundingBox> m_object_bounds;
    std::unordered_map<const ExPolygon *, BoundingBox> m_island_bounds;
    std::unordered_map<const PrintObject *, const SupportMergePlan *> m_support;
};
}

// Explicit engineering entry. Calls slice(), snapshots raw_slices, coordinates
// ownership, plans actual wall patches and invokes native wall generators.
// Call on the owning slicing thread; no concurrent apply()/geometry mutation.
// Cancellation propagates; all intermediate results stay local to this call.
ModelWallPlanningResult build_model_wall_plan(PrintObject &object, PlanStamp stamp,
                                              const std::function<void()> &throw_if_canceled = {});
// Complete model geometry/path stage; still detached from execution events.
ModelWallPlanningResult build_model_plan(PrintObject &object, PlanStamp stamp,
                                         const std::function<void()> &throw_if_canceled = {});
ValidationResult validate_model_wall_plan_source(const PrintObject &object, const ModelWallPlan &plan);
// Wall support for an interlocking object is independent of beam generation.
bool requests_interlocking_wall_shells(const ModelObject &object, bool object_default);

namespace ModelPlanning {
// Object-local evidence from the final model or a partially completed failing stage.
void write_model_diagnostics(const PrintObject &object, const ModelWallPlan &plan,
                             const char *stage, const PlanError *error = nullptr);
// Set relations use a two-coordinate-unit boundary tolerance for Clipper
// rounding. Geometry returned by difference keeps original meaningful pieces;
// expanded/shrunken envelopes are probes only, never extrusion footprints.
inline constexpr coord_t model_geometry_tolerance = 2;
// Use the same units for line width and geometry (mm or scaled coordinates).
inline constexpr double sub_bead_area_budget(double line_width) { return 0.01 * line_width * line_width; }
// Scaled upper bound for an invalid contour that collapses at clipping precision.
double collapsed_ring_bound(const Polygon &ring);
// Upper bound in scaled area units, including every hole regardless of winding.
double degenerate_cut_bound(const ExPolygon &part);
// A folded component from a Boolean operation may have either winding.
// Original islands, printable components and over-budget cuts must survive.
void trim_degenerate_wall_cuts(const ModelWallPlan &plan, size_t region, const LayerBand &band, ExPolygons &area,
                               std::vector<double> &used_mm2, const std::function<void()> &cancel);
// Empty is allowed. Every stored polygon must have valid ring orientations and positive finite area.
bool valid_footprint(const ExPolygons &area);
bool geometry_is_covered(const ExPolygons &subject, const ExPolygons &cover);
bool geometry_has_overlap(const ExPolygons &a, const ExPolygons &b);
// Verify an ambiguous aggregate contact against the original fill owners.
bool fill_domains_share_interior(const ExPolygons &a, const ExPolygons &b);
// Only for an established contact. The result is the fraction of one fine
// layer's sub-bead budget, or nullopt for a substantive ownership conflict.
// The optional flags identify individually admissible contacts even in a mixed
// set. They guide clipping only; acceptance still requires the whole layer.
std::optional<double> fill_boundary_fraction(const ModelFillBand &incoming, const ModelFillBand &owner,
                                             const std::function<void()> &cancel, std::vector<bool> *boundary_islands = nullptr);
// Exact common interior of three positive-winding footprints before accepting a reconstructed piece.
bool has_positive_material_intersection(const ExPolygon &island, const ExPolygons &a, const ExPolygons &b);
// Both windings of a folded cut must retain the positive material shared by its source surfaces.
bool mask_cut_is_covered(const ExPolygon &cut, const ExPolygons &a, const ExPolygons &b, const ExPolygons &restored);
// Intersect derived solid demand while preserving positive material in sub-grid folds.
ExPolygons clip_solid_demand(const ExPolygons &area, const ExPolygons &demand);
// Test the native solid groups against the independent pre-partition demand.
bool solid_fill_is_covered(const ExPolygons &required, const SurfaceCollection &published, const ExPolygons &internal);
// Sparse material starts beyond the native safety edge of the source solid demand.
ExPolygons sparse_fill_outside_solid(const ExPolygons &area, const ExPolygons &solid_required);
void remove_sparse_clip_artifacts(ExPolygons &pieces, const ExPolygons &source,
                                  const ModelFillBand &domain, const SurfaceCollection &published,
                                  double scaled_width, const std::function<void()> &cancel);
// A batch union keeps only islands with interior area in a contributing wall patch.
ExPolygons merged_wall_coverage(const std::vector<const ExPolygons *> &sources);
// Register stable wall-patch footprints in deposition order for this layer.
void extend_occupancy(ExPolygons &occupied, std::vector<const ExPolygons *> &sources, const ExPolygons &next);
// For relation probes and callers that do not remove pending model volume.
ExPolygons geometry_difference(const ExPolygons &subject, const ExPolygons &cover);
// Keep a rounded remainder island only if it contains some real source area outside removed.
ExPolygons recovery_remainder(const ExPolygons &source, const ExPolygons &removed);
// Record the rounded overlap of an existing layer-band assignment. An island
// needs some common solid material in both the original and the assigned region.
ExPolygons sampled_material_intersection(const ExPolygons &source, const ExPolygons &assigned);
// Return only integer footprints contained in both inputs and the optional
// current donor. Unrepresentable boundary fragments remain with the donor.
ExPolygons ownership_intersection(const ExPolygons &a, const ExPolygons &b, const ExPolygons *owner = nullptr);
// Recover a coordinate-thin, self-crossing boolean result as pending material demand.
std::optional<ExPolygons> recover_wall_winding(const ExPolygon &island, const ExPolygons &source);
// Subtract taller wall bands, retaining only real source remainders.
ExPolygons unassigned_wall_area(const ExPolygons &eligible, const ExPolygons &assigned);
// Resolve a zero-area sibling cut using the source and the last released blocker.
std::optional<ExPolygon> resolve_released_wall_fold(const ExPolygon &fold, const ExPolygons &source,
    const ExPolygons &released, const ExPolygons &assigned);

// Validate both integer clipping orders against already registered wall volume.
bool wall_occupancy_conflicts(const ExPolygons &area, const ExPolygons &occupied);
bool wall_occupancy_conflicts(const ExPolygons &area, const ExPolygons &occupied,
    const std::vector<const ExPolygons *> &sources, double line_width, double &rounding_mm2);
// Prefer the earlier wall at a sub-bead contact. Both incident islands must
// survive and the result must be disjoint under the normal occupancy test.
std::optional<ExPolygons> trim_minor_wall_overlap(const ExPolygons &area, const ExPolygons &occupied,
                                                 double line_width_mm);
// One transient budget for the two stages that can produce a physical wall.
struct WallSeamRepair {
    const PrintObject *object = nullptr;
    std::vector<double> trimmed_mm2;

    void trim_collapsed_cuts(const ModelWallPlan &plan, ModelWallPatch &patch,
        const std::vector<std::vector<ModelWallPatch *>> &by_layer, const std::function<void()> &cancel);

    template<class Patches>
    bool trim(const ModelWallPlan &plan, size_t region, const LayerBand &band, ExPolygons &area,
              const Patches &patches, const std::vector<ExPolygons> &occupied, const std::function<void()> &cancel)
    {
        std::vector<const ModelWallPatch *> neighbors;
        for (const ModelWallPatch &prior : patches)
            if (prior.band.top_layer >= band.bottom_layer && prior.band.bottom_layer <= band.top_layer)
                neighbors.push_back(&prior);
        return trim_neighbors(plan, region, band, area, neighbors, occupied, cancel);
    }
private:
    bool trim_neighbors(const ModelWallPlan &plan, size_t region, const LayerBand &band, ExPolygons &area,
        const std::vector<const ModelWallPatch *> &neighbors, const std::vector<ExPolygons> &occupied,
        const std::function<void()> &cancel);
};
std::optional<ExPolygons> trim_wall_seam(const ExPolygons &area, const ExPolygons &occupied,
                                         const ExPolygons *source_before_clipping = nullptr);
bool deposited_walls_cover(const ExPolygon &piece, const ExPolygons &deposited);
bool wall_remainder_already_assigned(const ExPolygon &piece, const std::vector<const ExPolygons *> &contributors);
// Only for isolated sub-grid folds with a same-material wall covering their Z span.
bool covered_native_empty_wall_fold(const ExPolygon &piece, const ExPolygons &owner);
// Preserve every representable point of the positive lobe of a coordinate-thin four-edge wall cut.
std::optional<ExPolygon> lattice_wall_fold(const ExPolygon &piece, double diameter);
void settle_generated_wall_folds(const ModelWallPlan &plan, std::deque<ModelWallPatch> &walls, const std::function<void()> &cancel);
ExPolygons exclusive_wall_contact(const ModelWallPlan &plan, const std::vector<const ModelDisposition *> &transfers,
                                 size_t owner, size_t other, size_t layer, const ExPolygons &contact,
                                 const std::function<void()> &checkpoint);
bool wall_fold_is_owned(const ExPolygon &fold, const ExPolygons &original, const ExPolygons &effective,
                        const ExPolygons &same_walls, const ExPolygons &blocked);
bool covered_native_empty_wall_residual(const ExPolygon &piece, const ExPolygons &walls, const ExPolygons &original,
                                        const ExPolygons &effective, const ExPolygons &projections);
// Resolve an aggregate-only, coordinate-precision seam on one fine layer.
// No value preserves the normal overlap error. Otherwise only representable,
// genuinely unallocated parts of the source material may enter recovery.
std::optional<ExPolygons> resolve_wall_seam(const ExPolygon &island, const ExPolygons &slab,
                                            const ExPolygons &material, const std::vector<const ExPolygons *> &contributors);
// Multiple cuts of the same void may return duplicate or nested hole rings.
void remove_redundant_holes(ExPolygons &area);
ExPolygons wall_difference(const ExPolygons &subject, const ExPolygons &occupied);
// Nozzle-scale printability applies only to new recovery candidates. Preserve
// original narrow painted geometry for native variable-width walls / gap fill.
inline double minimum_recovery_area_mm2(double nozzle_diameter) { return 0.25 * nozzle_diameter * nozzle_diameter; }
ExPolygons printable_model_pieces(ExPolygons area, double nozzle_diameter);
ExPolygons printable_model_core(ExPolygons area, double nozzle_diameter);
// Plate preflight must accept its source requests before preparing any missing slices.
ValidationResult validate_source_request(const PrintObject &object, PlanStamp stamp, const std::function<void()> &cancel);
ModelWallPlanningResult build_model_plan_from_validated_source(PrintObject &object, PlanStamp stamp,
    const std::function<void()> &cancel, const PlacedModelSlices &placed_slices);
ModelWallPlanningResult build_model_plan_from_validated_source(PrintObject &object, PlanStamp stamp,
    const std::function<void()> &cancel, const PlacedModelSlices &placed_slices,
    const std::function<void(int, const std::string &)> &report_progress,
    const std::function<void(const ModelWallPlan &)> &walls_ready = {});
ValidationResult capture_validated_source(PrintObject &object, ModelWallPlan &plan, const std::function<void()> &cancel);
// Internal stages are exposed for subsequent fill integration, not GUI options.
ValidationResult capture_source(PrintObject &object, ModelWallPlan &plan,
                                const std::function<void()> &cancel);
ValidationResult plan_wall_patches(ModelWallPlan &plan, const std::function<void()> &cancel,
                                   const std::vector<ExPolygons> &neighbor_slices = {});
ValidationResult coordinate_materials(ModelWallPlan &plan, const std::function<void()> &cancel);
ValidationResult settle_initial_wall_geometry(ModelWallPlan &plan, const std::function<void()> &cancel);
ValidationResult recover_model_residuals(ModelWallPlan &plan, const std::function<void()> &cancel,
    const std::vector<ExPolygons> *floating_base_reference = nullptr);
ValidationResult recover_model_residuals(ModelWallPlan &plan, const std::function<void()> &cancel,
    const std::vector<ExPolygons> *floating_base_reference, WallSeamRepair &seams);
// Exceeding the normal window requires one intact grid cell or a local
// diameter-height recovery record for this exact patch.
ValidationResult validate_patch_height(const ModelWallPlan &plan, const ModelWallPatch &patch);
ValidationResult validate_fill_patch_height(const ModelWallPlan &plan, const ModelFillPatch &patch);
ValidationResult validate_model_geometry(const ModelWallPlan &plan, bool complete,
                                        const std::function<void()> &cancel);
using ModelCountProgress = std::function<void(const char *format, size_t completed, size_t total)>;
ValidationResult validate_model_fill_plan(const ModelWallPlan &plan, const std::function<void()> &cancel,
                                         const PrintObject *object = nullptr, const ModelCountProgress &progress = {});
bool supports_native_fill_pattern(const PrintRegionConfig &config, InfillPattern pattern, bool sparse);
ValidationResult classify_model_surfaces(const PrintObject &object, ModelWallPlan &plan,
                                         const std::function<void()> &cancel);
class FillSurfaceCache;
SurfaceCollection collect_band_surfaces(const PrintObject &object, const ModelWallPlan &plan,
                                       const ModelFillBand &band, const std::function<void()> &cancel = {});
SurfaceCollection collect_band_surfaces(const PrintObject &object, const ModelWallPlan &plan,
                                       const ModelFillBand &band, const std::function<void()> &cancel,
                                       FillSurfaceCache &cache);
// Region -> fine-layer tops where an independent sparse band must meet internal solid above.
using SparseFillFloors = std::map<size_t, std::set<size_t>>;
ValidationResult plan_model_infill(const PrintObject &object, ModelWallPlan &plan,
    const std::function<void()> &cancel, const SparseFillFloors &floors = {},
    const ModelCountProgress &progress = {});
// One-way finalization: keep settled model geometry/bands, then rebuild only
// native fills whose zero-gap support is proved by deposited support paths.
ValidationResult apply_support_contacts(PrintObject &object, ModelWallPlan &model,
    const SupportMergePlan &support, const std::function<void()> &cancel = {});
ValidationResult validate_model_support_contacts(const ModelWallPlan &model,
    const SupportMergePlan &support, const std::function<void()> &cancel = {});
void append_deposited_footprint(const ExtrusionEntity &entity, Polygons &out);
// Planning and validation probe exactly the same set of native solid roles.
inline constexpr SurfaceType solid_fill_roles[] = {stTop, stBottom, stBottomBridge, stInternalBridge, stInternalSolid};
double solid_fill_probe_spacing(const PrintObject &object, const PrintRegion &region, const NozzleAssignment &nozzle,
                                SurfaceType type, double height, bool bed_contact);
bool solid_island_admits_bead(const ExPolygon &island, double spacing_mm);
// Local fill of an ordinary island missed by the native pattern. Angles follow
// the deposited line in XY. A supplied lower footprint must support each centerline.
ExtrusionPaths recover_ordinary_solid(const ModelFillPatch &patch, const Flow &flow,
    const ExPolygons &available, const ExPolygons &gap_mask, double line_angle, bool allow_gap_fill,
    double min_gap_length_mm, const std::function<void()> &cancel, const ExPolygons *center_support = nullptr);
bool bridge_island_filled_by_walls(const ModelWallPlan &plan, const ModelFillPatch &patch, const ExPolygon &island,
                                  double spacing_mm, const std::function<void()> &cancel = {});
// Validate and record the remainder after same-material deposition and local recovery.
bool record_solid_gap(const ModelFillPatch &patch, const ExPolygon &island, ExPolygons remainder,
                      double spacing_mm, bool allow_short_line, std::vector<ModelSolidInfillGap> &gaps);
bool bridge_ends_supported(const Polylines &paths, double width_mm, const ExPolygons &lower_deposition);
bool bridge_fits_material(const Polylines &paths, double width_mm, const ExPolygons &material);
ValidationResult generate_infill(PrintObject &object, ModelWallPlan &plan,
                                 const std::function<void()> &cancel);
ValidationResult generate_infill(PrintObject &object, ModelWallPlan &plan,
    const std::function<void()> &cancel, SparseFillFloors *missing_floors);
ValidationResult generate_walls(const PrintObject &object, ModelWallPlan &plan,
                               const std::function<void()> &cancel);
}

} // namespace MultiDiameter
} // namespace Slic3r
#endif
