#ifndef slic3r_SupportReceiverMetadata_hpp_
#define slic3r_SupportReceiverMetadata_hpp_

#include "../ExPolygon.hpp"
#include "../BoundingBox.hpp"
#include "../ExtrusionEntityCollection.hpp"
#include "../PrintConfig.hpp"
#include "../FDM/FlushReceiver/Plan.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

namespace Slic3r {

class SupportLayer;
struct TreeNativeContinuity;

// These are generation facts, not permissions to spend a flushing budget.
// Unknown dependencies fail closed. None is granted only to a genuine infill-
// only Hybrid polygon. SameLayerPredecessor describes an explicit conservative
// protocol: ALL actual normal shells of this island must finish at their native
// tool before its interior can be borrowed. It is not a claim that every shell
// is physically necessary, nor a wall-order inference from a UI setting.
enum class TreeReceiverDependency : std::uint8_t {
    None, SameLayerPredecessor, OrderedAncestor, Unknown
};

// Independent producer facts. Several obligations can apply to one group;
// diagnostics choose ONE first-rejection reason from the recorded facts instead
// of guessing a cause from detachable=false. The flags retain every fact for
// inspection. Unknown is the fail-closed default for unrecorded producers.
enum class TreeReceiverRejection : std::uint32_t {
    None = 0, CoolingObligation = 1u << 0, StructuralObligation = 1u << 1,
    OrderedDependency = 1u << 2, UnknownDependency = 1u << 3,
    UnsupportedPattern = 1u << 4, UnsupportedStyle = 1u << 5,
    IdentityBinding = 1u << 6, SmallCrossSection = 1u << 7, InsufficientBearing = 1u << 8
};
inline TreeReceiverRejection operator|(TreeReceiverRejection lhs, TreeReceiverRejection rhs)
{ return TreeReceiverRejection(std::uint32_t(lhs) | std::uint32_t(rhs)); }
inline TreeReceiverRejection& operator|=(TreeReceiverRejection& lhs, TreeReceiverRejection rhs)
{ return lhs = lhs | rhs; }
inline bool tree_receiver_has_rejection(TreeReceiverRejection flags, TreeReceiverRejection fact)
{ return (std::uint32_t(flags) & std::uint32_t(fact)) != 0; }

enum class TreeReceiverRegionKind : std::uint8_t { Unknown, Base, Roof, Floor };

// Conservative cooling domains from the actual producer on THIS layer.
// The 2D generator retains native cooling nodes before Base partitioning.
// Organic's separate producer records nominal bearing/bridge evidence in its
// NativeSupportReceiverMetadata; it does not fabricate this cooling domain.
// Only an explicitly complete domain authorizes a Clear geometric query;
// missing data never means empty. This is source evidence, not a thermal
// simulation or permission to bypass native ordering.
struct TreeReceiverCoolingDomain {
    ExPolygons regions;
    bool complete = false;
};

enum class TreeReceiverCoolingStatus : std::uint8_t {
    NotRequired, Unproven, Intersects, Clear
};

// Only upper-window guards belong here. Normal branch shells are earlier-tool
// predecessors, never upper guards. Unknown/repair/cross-root ordering causes
// a COMPLETE global guard list; it must not turn into an empty regional proof.
struct TreeReceiverProtectionRoot {
    std::size_t root_index = std::numeric_limits<std::size_t>::max();
    std::uint64_t geometry_fingerprint = 0;
    SupportFlushPathSource source = SupportFlushPathSource::Unknown;
};
struct TreeReceiverProtectionProof {
    std::uint64_t source_generation = 0;
    std::size_t region_index = std::numeric_limits<std::size_t>::max();
    std::size_t component_id = std::numeric_limits<std::size_t>::max();
    bool region_scoped = false;
    std::uint64_t geometry_fingerprint = 0;
    std::vector<TreeReceiverProtectionRoot> roots;
};

// Value identity of one finalized, normal same-island shell. The containing
// descriptor supplies the support layer and source generation; the G-code
// lifecycle additionally binds object/instance and records actual completion.
struct TreeReceiverPredecessor {
    std::size_t root_index = std::numeric_limits<std::size_t>::max();
    std::uint64_t geometry_fingerprint = 0;
};

struct TreeReceiverRegion {
    ExPolygon nominal_region;
    bool has_generated_structure = false;
    std::uint64_t geometry_fingerprint = 0;
    BoundingBox nominal_bounds;
    // Indices into generated_entities, resolved once after all native reorders.
    std::vector<std::size_t> structure_record_indices;
    // Unlike structure_record_indices, this list also retains shell records
    // whose identities failed to bind. Losing a required shell must invalidate
    // the whole predecessor set instead of silently making it smaller.
    std::vector<std::size_t> shell_record_indices;
    // Protection domains may include ordinary Roof/Floor producers. They must
    // never become body foundation evidence just because they emitted paths.
    TreeReceiverRegionKind kind = TreeReceiverRegionKind::Unknown;
    // Producer completion is explicit. Missing TreeBody records cannot prove
    // that an interior was empty rather than failed/unrecorded, or that every
    // shell and later dependent root was mapped to this region.
    bool program_generation_complete = false;
    bool native_infill_generation_complete = false;
    TreeReceiverRejection program_obligations = TreeReceiverRejection::UnknownDependency;
};

// During generation the owning vector may be reordered repeatedly. Entity
// identity survives those operations; vector indices do not. These records are
// deliberately task-local and are never reconstructed from an extrusion role.
struct TreeReceiverGeneratedEntity {
    const ExtrusionEntity* entity = nullptr;
    SupportFlushPathSource source = SupportFlushPathSource::Unknown;
    std::size_t region_index = std::numeric_limits<std::size_t>::max();
    double reference_spacing = 0.;
    InfillPattern fill_pattern = ipCount;
    int node_type = -1;
    TreeReceiverDependency dependency = TreeReceiverDependency::Unknown;
    // Producer-level structural protocol only. A descriptor can remain
    // non-detachable after final cooling, identity or ordering qualification.
    bool detachable = false;
    TreeReceiverRejection generation_rejections = TreeReceiverRejection::UnknownDependency;
    // This assertion is made at the actual generation call. It means the
    // recorded domains exhaust this root's producer ownership, not that its
    // centerline or bounding box happens to lie in a convenient polygon.
    bool complete_region_mapping = false;
    std::uint64_t finalized_geometry_fingerprint = 0;
    std::size_t finalized_root_index = std::numeric_limits<std::size_t>::max();
};

// Bound only after all geometry finalization. A descriptor belongs to one
// immutable source generation and one DIRECT child. It does not own the entity,
// authorize an instance, or record whether G-code has already consumed it.
struct TreeReceiverDescriptor : TreeReceiverGeneratedEntity {
    std::size_t root_entity_index = std::numeric_limits<std::size_t>::max();
    std::uint64_t source_generation = 0;
    std::uint64_t geometry_fingerprint = 0;
    SupportMaterialStyle resolved_style = smsDefault;
    std::vector<TreeReceiverPredecessor> predecessors;
    TreeReceiverRejection finalization_rejections = TreeReceiverRejection::None;
    std::size_t protection_index = std::numeric_limits<std::size_t>::max();
    // Computed once from the FINAL complete root and the complete native
    // cooling domain. Original generation_rejections remain intact for audit.
    TreeReceiverCoolingStatus cooling_status = TreeReceiverCoolingStatus::NotRequired;
};

// Every consumer must use the same effective gate. A geometric Clear proof
// discharges only the coarse Cooling fact for this root; structural, identity,
// ordering and pattern facts remain mandatory. No caller may infer eligibility
// merely from the producer's potential structural detachability.
inline TreeReceiverRejection tree_receiver_effective_rejections(const TreeReceiverDescriptor& descriptor)
{
    auto facts = descriptor.generation_rejections | descriptor.finalization_rejections;
    if (descriptor.cooling_status == TreeReceiverCoolingStatus::Clear)
        facts = TreeReceiverRejection(std::uint32_t(facts) & ~std::uint32_t(TreeReceiverRejection::CoolingObligation));
    else if (descriptor.cooling_status == TreeReceiverCoolingStatus::Unproven ||
             descriptor.cooling_status == TreeReceiverCoolingStatus::Intersects)
        facts |= TreeReceiverRejection::CoolingObligation;
    return facts;
}

struct TreeProgramRoot {
    std::size_t root_index = std::numeric_limits<std::size_t>::max();
    const ExtrusionEntity* entity = nullptr;
    std::uint64_t geometry_fingerprint = 0;
    SupportFlushPathSource source = SupportFlushPathSource::Unknown;
};
struct TreeProgramFoundationRoot {
    const SupportLayer* layer = nullptr;
    std::size_t root_index = std::numeric_limits<std::size_t>::max();
    std::uint64_t geometry_fingerprint = 0;
    std::uint64_t source_generation = 0;
    std::uint64_t source_seal = 0;
};

// A native-root continuity proof inherits the unchanged native generator's
// local continuity/seam contract. It does not describe deposited coverage.
// The lower source is still bound independently by foundation-root identities.
struct TreeProgramNativeRootProof {
    std::size_t root_index = std::numeric_limits<std::size_t>::max();
    const SupportLayer* lower_layer = nullptr;
    // Research continuity binds the source layer, not deposited lower area.
    // Exactly one of lower_layer (strict shell) and native_layer is present.
    const SupportLayer* native_layer = nullptr;
};

// A non-owning complete Base program. Each direct root stays intact, including
// any internal no_sort hierarchy, and members retain final native relative order.
// These are source facts, never execution receipts or a physical capacity claim.
struct TreeReceiverProgram {
    std::size_t program_id = std::numeric_limits<std::size_t>::max();
    std::size_t region_index = std::numeric_limits<std::size_t>::max();
    // Organic components share one indivisible native Base execution cohort.
    // Empty keeps the existing single-region contract for the other styles.
    std::vector<std::size_t> region_indices;
    std::uint64_t source_generation = 0;
    std::uint64_t geometry_fingerprint = 0;
    std::vector<TreeProgramRoot> members;
    // Shells inside members are NOT external old-tool predecessors: such a
    // requirement would make whole-region reassignment circular.
    std::vector<TreeReceiverPredecessor> external_predecessors;
    const TreeReceiverProtectionProof* protection = nullptr;
    TreeReceiverCoolingStatus cooling_status = TreeReceiverCoolingStatus::Unproven;
    // Retain raw producer facts separately from qualification. Only a complete
    // spatial Clear proof can discharge cooling; neither admission policy
    // waives structural or nominal-bearing risks.
    TreeReceiverRejection raw_obligations = TreeReceiverRejection::UnknownDependency;
    TreeReceiverRejection obligations = TreeReceiverRejection::UnknownDependency;
    TreeProgramAdmission admission = TreeProgramAdmission::StrictGeometry;
    // StrictGeometry proves deposited foundation; NativeResearch binds the
    // unchanged native source program instead. Admission distinguishes these
    // contracts; neither this flag nor a native receipt means physical output.
    // Expensive clipping happens once while finalizing the immutable program.
    // Revalidation hashes these complete lower-root identities and the native
    // seam setting; it never treats a nonzero stamp as a completion receipt.
    bool foundation_proven = false;
    int foundation_result = -1;
    double foundation_seam_gap = -1.;
    std::vector<TreeProgramFoundationRoot> foundation_roots;
    std::vector<TreeProgramNativeRootProof> native_continuity_proofs;
};

struct TreeSupportReceiverMetadata {
    SupportMaterialStyle resolved_style = smsDefault;
    TreeReceiverCoolingDomain cooling_domain;
    std::vector<TreeReceiverRegion> regions;
    std::vector<TreeReceiverGeneratedEntity> generated_entities;
    // Indexed exactly like the final support_fills direct-child vector. Entries
    // without a proven TreeBodyInfill source have generation zero.
    std::vector<TreeReceiverDescriptor> descriptors;
    std::uint64_t source_generation = 0;
    bool finalized = false;
    // One proof per producer region, shared by all its candidate interiors.
    // The component graph joins COMPLETE source domains and every root's full
    // width footprint, including shared roots. It changes no printable shape.
    std::vector<TreeReceiverProtectionProof> protection_proofs;
    std::vector<std::size_t> protection_region_components;
    std::vector<std::size_t> protection_root_components;
    std::vector<std::size_t> protection_guard_indices;
    bool protection_global_fallback = true;
    std::uint64_t protection_seal = 0;
    std::vector<TreeReceiverProgram> programs;
    // Issued only by the native post-simplification pipeline, before planning.
    // Re-finalization never reissues this immutable lineage.
    // Old caches have no such receipt and retain strict deposited coverage.
    std::shared_ptr<const TreeNativeContinuity> native_continuity;
};

} // namespace Slic3r
#endif
