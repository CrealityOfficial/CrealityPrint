#ifndef slic3r_FDM_FlushReceiver_Program_hpp_
#define slic3r_FDM_FlushReceiver_Program_hpp_

#include "../../Polygon.hpp"
#include "Plan.hpp"
#include "Support.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

namespace Slic3r {
class PrintObject;
class SupportLayer;
struct NativeSupportNativeSnapshot;

// A producer capability, never a user option or a classification inferred from
// an extrusion role. Organic uses the normal SupportLayer representation while
// retaining its own generation provenance and receiver source family.
enum class NativeSupportProducer : std::uint8_t { OrdinaryBase, OrganicTreeBase };

struct NativeSupportProgramRoot {
    std::size_t root_index = std::numeric_limits<std::size_t>::max();
    const ExtrusionEntity* entity = nullptr;
    std::uint64_t geometry_fingerprint = 0;
    SupportFlushPathSource source = SupportFlushPathSource::Unknown;
};

// One complete, non-owning Ordinary Base program or Organic island. Its roots
// are retained in their final native relative order. An ordered root is
// one member: no child hierarchy, contour, seam or path is split or recreated.
struct NativeSupportProgram {
    std::size_t program_id = 0;
    std::uint64_t source_generation = 0;
    std::uint64_t geometry_fingerprint = 0;
    std::vector<NativeSupportProgramRoot> members;
    NativeSupportProducer producer = NativeSupportProducer::OrdinaryBase;
};

// Ephemeral producer evidence. Cached source tags cannot reconstruct ownership.
// The successful or failed post-simplification capture is irreversible for this
// generation; finalization and a later policy edit cannot mint another receipt.
// Producer-owned nominal regions plus the exact roots generated from them.
// Used only to conservatively associate ordering dependencies, never capacity.
struct NativeSupportDependencyDomain {
    ExPolygons regions;
    std::vector<const ExtrusionEntity*> roots;
    // Producer evidence: every merged generating bucket was a contact/interface.
    bool interface_only = false;
};

// Immutable after capture. Unknown ownership has one global component;
// complete ownership may separate unrelated interface and body regions.
struct NativeSupportDependencies {
    std::uint64_t generation = 0;
    bool region_scoped = false;
    std::vector<std::size_t> root_components;
    std::vector<std::vector<std::size_t>> components;
    // Entire components near contact/interface/transition sources stay normal.
    // Empty for the conservative global-deadline fallback.
    std::vector<bool> interface_protected_components;
};

// One generating island, including all its original roots and ordered children.
// Failed islands retain source identity but do not become excluded mixed guards.
struct OrganicSupportIsland {
    std::vector<const ExtrusionEntity*> roots;
    double section_area_mm2 = 0.;
    TreeReceiverRejection rejections = TreeReceiverRejection::UnknownDependency;
};

struct NativeSupportReceiverMetadata {
    std::vector<OrganicSupportIsland> organic_islands;
    // Producer input is consumed at capture. The published domains are immutable,
    // allowing scoped queries to bind identity without rescanning every vertex.
    std::vector<NativeSupportDependencyDomain> dependency_domains;
    std::shared_ptr<const std::vector<NativeSupportDependencyDomain>> frozen_dependency_domains;
    std::vector<const ExtrusionEntity*> producer_roots;
    // Minimum nominal connected section over every Organic generating island.
    // Aggregate diagnostics only; eligibility uses each island's own evidence.
    double minimum_section_area_mm2 = 0.;
    // Aggregate producer risks for diagnostics; individual island risks are sealed below.
    TreeReceiverRejection organic_overhang_rejections = TreeReceiverRejection::UnknownDependency;
    // Explicitly excluded native producer buckets remain normal-print guards.
    // Each producer records this partition at generation time; a later tag scan may
    // verify completeness but may never promote excluded roots to receivers.
    std::vector<const ExtrusionEntity*> excluded_producer_roots;
    // Known repair patches and complete affected islands stay in native printing.
    // Unlike unknown exclusions, these have producer-proven local dependencies.
    std::vector<const ExtrusionEntity*> repair_protected_roots;
    // Ordinary-only provenance: native transitions merged AFTER a pure body
    // was extruded. These guards stay normal; their bodies require local proof.
    std::vector<const ExtrusionEntity*> ordinary_transition_roots;
    bool generation_complete = true;
    bool capture_attempted = false;
    std::uint64_t source_generation = 0;
    // Bound by the trusted producer before simplification/capture. Changing a
    // family/style/repair option in that interval cannot recharacterize paths.
    std::uint64_t producer_configuration_fingerprint = 0;
    std::shared_ptr<const NativeSupportNativeSnapshot> native_snapshot;
    std::vector<NativeSupportProgram> programs;
    NativeSupportProducer producer = NativeSupportProducer::OrdinaryBase;
};

using OrdinarySupportNativeSnapshot = NativeSupportNativeSnapshot;
using OrdinarySupportProgramRoot = NativeSupportProgramRoot;
using OrdinarySupportProgram = NativeSupportProgram;
using OrdinarySupportReceiverMetadata = NativeSupportReceiverMetadata;

using OrganicSupportProgramRoot = NativeSupportProgramRoot;
using OrganicSupportProgram = NativeSupportProgram;
using OrganicSupportReceiverMetadata = NativeSupportReceiverMetadata;

struct TreeNativeContinuity;
struct TreeProgramRoot;
struct TreeProgramFoundationRoot;
struct TreeProgramNativeRootProof;
struct TreeReceiverProgram;

namespace FlushReceiver {

constexpr double minimum_tree_receiver_section_area_mm2 = 4.;
// Nominal XY area after subtracting holes; this is not deposited plastic area.
double tree_receiver_section_area_mm2(const ExPolygon& polygon);
bool tree_receiver_section_eligible(double area_mm2) noexcept;
// Producer-only nominal envelope test, not deposited-plastic coverage. Allows
// half a bead width of outward growth; sparse-grid voids are not support holes.
bool tree_receiver_nominal_bearing_supported(const ExPolygons& current,
    const ExPolygons& lower, double extrusion_width_mm);

// Shared implementation for independently trusted generator hooks. This API
// records existing roots only. The caller must prove a pure, complete, non-bed
// Base bucket at its real post-modulation append, rather than discover one by
// scanning tags. Wrappers keep the ordinary and organic call sites explicit.
void record_native_support_body_program(SupportLayer& layer, std::size_t first,
    std::size_t end, NativeSupportProducer producer, double minimum_section_area_mm2 = 0.,
    TreeReceiverRejection organic_overhang_rejections = TreeReceiverRejection::UnknownDependency);
bool capture_native_support_programs(PrintObject& object, NativeSupportProducer producer);
const NativeSupportProgram* native_support_program(const SupportLayer& layer,
    std::size_t program_id, std::uint64_t expected_generation, NativeSupportProducer producer) noexcept;
bool validate_native_support_program(const PrintObject& object, const SupportLayer& layer,
    std::size_t program_id, std::uint64_t expected_generation,
    std::uint64_t expected_fingerprint, NativeSupportProducer producer);
std::vector<const NativeSupportProgram*> collect_native_support_receiver_programs(
    const PrintObject& object, const SupportLayer& layer, NativeSupportProducer producer);
// False means unknown/stale provenance, not an empty guard set. On success the
// result replaces output and can be empty even on a metadata-free stack event.
bool native_support_excluded_roots(const PrintObject& object, const SupportLayer& layer,
    NativeSupportProducer producer, std::vector<const ExtrusionEntity*>& output);

// Trusted producer hook: only an ordinary, pure sltBase, non-bed-start complete
// BodyShell bucket may call this, AFTER modulation and final-layer append. The
// hook records ownership, not permission, and cannot add or relabel any path.
void record_ordinary_support_body_program(SupportLayer& layer, std::size_t first, std::size_t end);
// Trusted producer hook for the complete, post-extrusion BodyShell/BaseInterface
// merge, with its original partition intact after modulation. Records ownership
// only; unknown dependencies still exclude the entire layer from receiving.
void record_ordinary_support_transition_program(SupportLayer& layer, std::size_t first, std::size_t end);
// Trusted producer hook for a complete Base bucket that lost eligibility
// through native merging/modulation. Preserve all of its final roots and
// close the whole layer to receiving; other captured layers remain usable.
void record_ordinary_support_excluded_roots(SupportLayer& layer, std::size_t first, std::size_t end);

// Called by the ordinary generator for every final native bucket. Source tags
// or cached geometry alone cannot recreate these ownership records.
void record_ordinary_support_dependencies(SupportLayer& layer, std::size_t first,
    std::size_t end, const Polygons& nominal_regions, bool interface_only = false);
const NativeSupportDependencies* ordinary_support_dependencies(const PrintObject& object,
    const SupportLayer& layer, std::uint64_t expected_generation = 0);
// Organic records each complete island separately and each native guard bucket.
// Missing ownership preserves the conservative whole-layer deadline.
void record_organic_support_dependencies(SupportLayer& layer, std::size_t first,
    std::size_t end, const Polygons& nominal_regions, bool interface_only = false);
const NativeSupportDependencies* organic_support_dependencies(const PrintObject& object,
    const SupportLayer& layer, std::uint64_t expected_generation = 0);

// Capture the native stack ONCE after ordinary support simplification. A failed
// or existing capture is never reminted; fresh generation must create metadata.
// This inherits native legality, not actual deposited coverage, and never adds
// support, changes its density or treats nominal support polygons as plastic.
bool capture_native_ordinary_support_programs(PrintObject& object);

const OrdinarySupportProgram* ordinary_support_program(const SupportLayer& layer,
    std::size_t program_id, std::uint64_t expected_generation = 0) noexcept;

// Complete source-stack snapshot includes ALL native roots and guard sources,
// not just program members. Shared followers are accepted only when their whole
// support stack aliases the captured representative; instance consumption stays
// separate in the planner/export ledger. Public validation is always read-only.
bool validate_ordinary_support_program(const PrintObject& object, const SupportLayer& layer,
    std::size_t program_id, std::uint64_t expected_generation, std::uint64_t expected_fingerprint);

std::vector<const OrdinarySupportProgram*> collect_ordinary_support_receiver_programs(
    const PrintObject& object, const SupportLayer& layer);

// Trusted organic producer hook: one complete island of a pure sltBase bucket after native
// height modulation and append. Original OrganicContour tags and normal layer
// type remain unchanged. Repair-protected, merged/mixed and incomplete buckets cannot call
// this hook; a source tag is never enough to recreate its authority later.
// Missing evidence fails closed for this island; all roots in the range stay together.
void record_organic_support_body_program(SupportLayer& layer, std::size_t first, std::size_t end,
    double minimum_section_area_mm2 = 0.,
    TreeReceiverRejection organic_overhang_rejections = TreeReceiverRejection::UnknownDependency);
// The producer explicitly excludes a merged/mixed/incomplete native bucket.
// Any such bucket closes this WHOLE event to receiving; all paths stay normal.
void record_organic_support_excluded_roots(SupportLayer& layer, std::size_t first, std::size_t end);
// Trusted repair producer only: an entire affected island or native patch range.
// It can never receive credit, even under NativeResearch admission.
void record_organic_support_repair_roots(SupportLayer& layer, std::size_t first, std::size_t end);
bool capture_native_organic_support_programs(PrintObject& object);
const OrganicSupportProgram* organic_support_program(const SupportLayer& layer,
    std::size_t program_id, std::uint64_t expected_generation = 0) noexcept;
bool validate_organic_support_program(const PrintObject& object, const SupportLayer& layer,
    std::size_t program_id, std::uint64_t expected_generation, std::uint64_t expected_fingerprint);
std::vector<const OrganicSupportProgram*> collect_organic_support_receiver_programs(
    const PrintObject& object, const SupportLayer& layer);
bool organic_support_excluded_roots(const PrintObject& object, const SupportLayer& layer,
    std::vector<const ExtrusionEntity*>& output);

enum class FoundationResult;

// Seal the COMPLETE native support stack once, after ordinary simplification
// and before receiver finalization.
// The receipt owns compact value identities, never cloned extrusion paths.
// A receipt already present anywhere in this stack is NEVER replaced, including
// after a failed validation. Regeneration must create fresh native metadata.
bool capture_native_tree_continuity(PrintObject& object,
    TreeProgramAdmission admission = TreeProgramAdmission::StrictGeometry);

// Check one source layer against that immutable native epoch. Ordinary final
// metadata generations may change. Every native root and producer fact must
// survive exactly, in the same original order and with its original geometry.
// Strict receipts retain the uniform-seam contract. Research receipts freeze
// every actual Print seam value AND percent unit without requiring them equal.
// This is source continuity evidence, not a cooling or extrusion receipt.
bool native_tree_continuity_valid(const PrintObject& object, const SupportLayer& layer);

// Validate the complete immutable native stack, including protected and
// metadata-free events. This grants source identity, never deposited
// foundation or receiver capacity.
bool native_tree_continuity_stack_valid(const PrintObject& object, const SupportLayer& anchor);

// One owner during a single geometry pass. The density trial and the final
// ledger can share frozen strong-tree results only within this preparation.
class TreeReceiverPreparation {
public:
    void finalize(PrintObject& object);

private:
    std::vector<std::uint64_t> m_generations;
};

namespace detail { struct TreeValidationBatchState; }

// One synchronous group of layers with immutable source objects. Tree continuity
// and organic/ordinary native snapshots share successful remote stack checks;
// current-layer/program checks stay fresh. Validate all sources before publication.
// Destruction only discards state, including on cancellation or exceptions.
class TreeValidationBatch {
public:
    TreeValidationBatch();
    ~TreeValidationBatch();
    TreeValidationBatch(const TreeValidationBatch&) = delete;
    TreeValidationBatch& operator=(const TreeValidationBatch&) = delete;
    TreeValidationBatch(TreeValidationBatch&&) = delete;
    TreeValidationBatch& operator=(TreeValidationBatch&&) = delete;

    void validate_before_publish();

private:
    std::unique_ptr<detail::TreeValidationBatchState> m_state;
};

// Print::apply calls this while holding its state lock. Compare ONLY the
// immutable receipt owner/epoch and reachable configuration, without geometry,
// cancellation/state queries or physical qualification. A true result merely
// avoids needless source regeneration; it NEVER authorizes receiver capacity,
// physical foundation or G-code execution.
bool native_tree_continuity_configuration_valid(const PrintObject& object, const SupportLayer& anchor);

// Inspect the immutable capture policy only; this is not source validation.
TreeProgramAdmission native_tree_continuity_admission(const SupportLayer& layer) noexcept;

// Inherit ONLY an unchanged, complete native Base shell's existing generator
// continuity contract. The supplied earlier layer must touch EVERY leaf bottom
// Z, share the native epoch, and contain bound, real native Base/flange roots.
// This deliberately does not treat nominal polygons as solid plastic or as
// deposited supply for a full-width foundation proof.
// Program admission, protected windows and actual execution remain independent
// mandatory checks performed by the whole-program lifecycle.
bool native_tree_wall_continuity(const PrintObject& object,
    const SupportLayer& current, const TreeProgramRoot& member,
    const SupportLayer& lower, std::vector<TreeProgramFoundationRoot>* used = nullptr);

// Research admission preserves the WHOLE original program, not a per-path flag.
// Every native member must survive in its original order. Unknown/rewritten
// producers and any change to original roots fail source validation.
// Model landings, native bridges and native variable-height
// transitions inherit their original stack contract, rather than requiring a
// separately invented all-support contact event. Returned native-layer proofs
// bind SOURCE identity, NOT deposited area or a physical foundation footprint.
// This deliberately inherits the original generator's existing geometric and
// cooling/reinforcement legality for an explicitly authorized research policy;
// it does not certify thermal behavior or manufacture a Clear cooling verdict.
FoundationResult native_tree_program_continuity(const PrintObject& object,
    const SupportLayer& current, const TreeReceiverProgram& program,
    std::vector<TreeProgramFoundationRoot>* used = nullptr,
    std::vector<TreeProgramNativeRootProof>* inherited = nullptr);

struct QualificationAudit;

// Called by the ordinary tree-metadata finalizer, after ALL direct roots and
// the complete protection graph have been bound. It creates no printable path.
void finalize_tree_receiver_programs(SupportLayer& layer);

// Native-width query footprint of a COMPLETE conventional support root. Open
// paths include conservative square end caps; closed paths retain a closed
// line's joint. This is a swept band, never a filled polygon interior.
bool tree_program_root_query_footprint(const ExtrusionEntity& entity, Polygons& footprint);

const TreeReceiverProgram* tree_receiver_program(const SupportLayer& layer,
    std::size_t program_id, std::uint64_t expected_generation = 0) noexcept;

// A geometric component is not a separately consumable Organic Base cohort.
// This maps a producer region to its complete native cohort.
const TreeReceiverProgram* tree_receiver_program_for_region(const SupportLayer& layer,
    std::size_t region_index) noexcept;

// The complete native region is the unit: every shell and interior root is
// present in native relative order. No ordered root is flattened or split.
std::vector<TreeReceiverProgram> collect_tree_receiver_programs(
    const PrintObject& object, const SupportLayer& layer, QualificationAudit& audit,
    bool metadata_already_validated = false);

bool validate_tree_receiver_program(const PrintObject& object,
    const SupportLayer& layer, std::size_t program_id,
    std::uint64_t expected_generation, std::uint64_t expected_fingerprint,
    bool metadata_already_validated = false);

// Effective rejection policy is explicit and hashed. Research waives only coarse
// cooling/reinforcement hints for complete native programs; all hard facts stay.
// Strict admission requires a spatial Clear proof to discharge coarse cooling.
// Raw evidence stays intact; consumers must separately validate source identity.
TreeReceiverRejection tree_program_effective_rejections(const TreeReceiverProgram& program) noexcept;

// Real leaf heights select the physically touching earlier support event.
// Unchanged native shells with a sealed generator-continuity receipt retain
// their native small-overhang and seam contract. Uncertified shells and ALL
// uncertified walls require ACTUAL full-width coverage. Explicit NativeResearch
// programs may inherit normal native legality for BOTH unchanged walls and
// existing interiors, preserving raw cooling/reinforcement facts. No nominal
// Base polygon is treated as solid material or as supply for new paths.
FoundationResult evaluate_tree_program_foundation(const PrintObject& object,
    const SupportLayer& layer, const TreeReceiverProgram& program);

} // namespace FlushReceiver
} // namespace Slic3r

#endif // slic3r_FDM_FlushReceiver_Program_hpp_
