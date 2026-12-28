#ifndef slic3r_FDM_FlushReceiver_Support_hpp_
#define slic3r_FDM_FlushReceiver_Support_hpp_

#include "../../support_new/SupportReceiverMetadata.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>
#include <utility>

namespace Slic3r {
class ExtrusionEntity;

class Print;
class LayerTools;
class PrintObject;
class SupportLayer;

class ExtrusionPath;
struct TreeReceiverCoolingDomain;
enum class TreeReceiverCoolingStatus : std::uint8_t;

namespace FlushReceiver {
class LayerPlan;
bool validate_receiver_partitions(const Print& print, const LayerTools& tools, const LayerPlan& plan);

// Clone a native-volume interval without mutating its source. Partial closed
// loops, multipaths and unsupported geometry are rejected. Support callers
// choose whole-path boundaries unless an ordinary foundation interval explicitly permits an open-path cut.
std::shared_ptr<ExtrusionEntity> receiver_source_interval(
    const ExtrusionEntity& source, double begin_mm3, double end_mm3, bool allow_support_cut = false);
double receiver_source_interval_end(const ExtrusionEntity& source, double begin_mm3,
    double requested_mm3, bool allow_path_cut);

// Complement of sorted, non-overlapping source-volume claims. Empty means no
// normal remainder. Throws on malformed claims or a non-representable cut.
std::shared_ptr<ExtrusionEntity> receiver_source_complement(const ExtrusionEntity& source,
    const std::vector<std::pair<double, double>>& claims, bool allow_support_cut = false);

struct SupportFoundationInterval { double begin_mm3 = 0., end_mm3 = 0.; };
// Whole-first. Partial recovery is limited to freely separable open ordinary
// body paths. Every returned interval has covered rounded start/end footprints.
std::vector<SupportFoundationInterval> support_foundation_intervals(const ExtrusionEntity& source,
    const SupportLayer& layer, const PrintObject& object, double reference_spacing);

// Current typed executable geometry identity, shared by ordinary/tree programs.
// It grants no source, capacity, thermal or ordering permission. Unknown types,
// malformed/empty/no-E/3D/sloped/ZAA motion return zero. The byte sequence
// intentionally matches the established tree hash, including dynamic kind,
// Loop role, complete native path order and collection no_sort/reversal state.
std::uint64_t support_receiver_entity_fingerprint(const ExtrusionEntity& entity);

namespace detail {
// Streaming form preserves existing descriptor hashes which append executable
// identity bytes to an already started FNV stream. Failure leaves state intact.
// This is the same encoder, not another eligibility rule or hash format.
bool append_support_receiver_entity_identity(const ExtrusionEntity& entity, std::uint64_t& state);
}

// Raft protection uses every leaf's actual extrusion bottom, not the aggregate
// SupportLayer height. Touching/straddling the raft protects the entire source.
// This is only a Z boundary: provenance, foundation and ordering checks still apply.
bool support_receiver_above_raft(const ExtrusionEntity& entity, const SupportLayer& layer,
                                 const PrintObject& object);

/// Foundation qualification is separate from source/material/order permission.
/// A supported result never authorizes a protected or untagged receiver group.
enum class FoundationResult {
    Supported,
    // An event exists at the actual bottom Z, but it has no usable normal region.
    MissingLayer,
    // No earlier support event meets the leaf's actual bottom Z (including bed starts).
    VerticalGap,
    OutsideRegion,
    UnsupportedGeometry
};

/// Prove that every conventional body path has an earlier, physically touching
/// ordinary support layer covering its nominal support-generator footprint.
///
/// reference_spacing is the constant spacing used by the body generator, before
/// its Flow is adjusted to the actual source-layer height. It must not be
/// reconstructed from each path's height: independent support layers deliberately
/// keep generator spacing constant while changing extrusion height. The nominal
/// footprint uses offset(polyline, coord_t(float(scale_(reference_spacing / 2)))),
/// matching FillSupportBase's quantized inset and providing a common integer
/// nominal footprint for other body patterns. Compare this with the lower
/// layer's nominal support_islands to check existing support-region continuity,
/// not solid material beneath every point of a sparse support extrusion. Intact
/// ordinary paths may have a lateral fringe of min(0.02 mm, 5% of reference
/// spacing), covering at most 1% of their conservative nominal footprint. Their
/// centerline must remain inside the unexpanded lower region, including holes.
/// This is an engineering allowance, not a numerical-error or physical-contact
/// proof. Fragment recovery does not apply it.
///
/// Each leaf's actual height determines its bottom Z. SupportLayer::height is the
/// minimum of all source heights at that print Z, and an intervening contact-only
/// layer may be unrelated to this path's foundation. No path, source metadata,
/// printing order, layer height, or stored support region is changed by this query.
FoundationResult evaluate_support_foundation(const ExtrusionEntity& group,
                                             const SupportLayer& current,
                                             const PrintObject& object,
                                             double reference_spacing);

// Prove separation from the COMPLETE native cooling domain of this source
// layer. The caller must supply every final leaf of one already qualified body
// root; a subset of a collection cannot prove the collection detachable.
//
// The producer supplies unioned ExPolygons, including their holes. This query
// changes neither that domain nor the printable geometry. It checks the full
// bead width and closed end caps, plus a conservative isolation band of
// max(reference_spacing_mm, maximum leaf width) + 0.01 mm. The 0.01 mm term is
// a geometric allowance, NOT a thermal model or a cooling-time guarantee.
//
// Clear requires complete source evidence and valid conventional positive-E
// leaves. An explicitly complete empty domain is Clear; missing/malformed
// evidence is Unproven. Any overlap or boundary contact is Intersects. This
// function never returns NotRequired: that is a separate producer/caller fact.
TreeReceiverCoolingStatus prove_tree_receiver_cooling(
    const TreeReceiverCoolingDomain& domain,
    const std::vector<const ExtrusionPath*>& leaves,
    double reference_spacing_mm);

// Call after simplification and all permitted geometry post-processing, before
// building the unified ledger. This binds existing entity identities and tags;
// it neither changes owning hierarchy nor generates, clips or reorders paths.
// A construction transaction may defer programs until every layer has its
// final identities. Deferred programs are cleared, never left executable.
void finalize_tree_receiver_metadata(SupportLayer& layer, bool defer_programs = false);

const TreeReceiverDescriptor* tree_receiver_descriptor(const SupportLayer& layer,
                                                       std::size_t root_index) noexcept;

// Fingerprint the CURRENT source entity, returning zero for unsupported or
// malformed geometry. A completion recorder may compare this with the frozen
// selector after normal output succeeds; the hash alone is never a receipt.
std::uint64_t tree_support_entity_fingerprint(const ExtrusionEntity& entity);

const TreeReceiverProtectionProof* tree_receiver_protection(const SupportLayer& layer,
    std::size_t root_index, std::uint64_t expected_generation = 0) noexcept;

// Recompute the complete current layer seal: root list, identity, source,
// executable geometry and all producer-region facts. Export may cache success
// once per immutable prototype layer/generation, never across exports/changes.
bool validate_tree_protection_metadata(const SupportLayer& layer,
    std::uint64_t expected_generation = 0);

// Default is strict. Passing metadata_already_validated=true is legal only
// after the caller validated that same immutable layer/generation seal. The
// local check still verifies the complete component guard recipe and CURRENT
// geometry of every relevant protected root. It performs no new clipping.
bool validate_tree_receiver_protection(const SupportLayer& layer, std::size_t root_index,
    std::uint64_t expected_generation = 0, std::uint64_t expected_proof_fingerprint = 0,
    bool metadata_already_validated = false);

// The same complete protection recipe without requiring an interior anchor.
// Whole native hollow programs may contain only shells. Hash the actual recipe
// as well as its cached stamp; a changed guard list cannot preserve a valid seal.
bool validate_tree_region_protection(const SupportLayer& layer, std::size_t region_index,
    std::uint64_t expected_generation = 0, std::uint64_t expected_proof_fingerprint = 0,
    bool metadata_already_validated = false);

// Validate the frozen, complete same-island shell set without changing it or
// claiming that any shell has printed. None requires an empty set; an explicit
// SameLayerPredecessor requires all recorded normal shell roots and their exact
// fingerprints. Execution receipts remain the planner/G-code lifecycle's job.
bool validate_tree_receiver_predecessors(const SupportLayer& layer,
                                         std::size_t root_index,
                                         std::uint64_t expected_generation = 0);

// A zero expected_generation lets planning inspect the current frozen source.
// Export must supply its nonzero reservation generation. This function is
// strictly read-only, revalidates the final geometry fingerprint and generation
// facts, and rejects missing/legacy metadata rather than manufacturing proof.
FoundationResult evaluate_tree_support_foundation(const PrintObject& object,
                                                  const SupportLayer& current,
                                                  std::size_t root_index,
                                                  std::uint64_t expected_generation = 0);

struct QualificationAudit;

/// A qualified prototype group, before instance expansion and incoming flow.
/// The adapter borrows existing geometry; it never constructs extrusion paths,
/// chooses tools, or owns a second cleaning budget. The planner applies common
/// material, tool-window and instance rules to these values.
struct TreeSupportReceiverGroup {
    const ExtrusionEntity* entity = nullptr;
    std::size_t root_index = 0;
    std::uint64_t source_generation = 0;
    std::vector<TreeReceiverPredecessor> predecessors;
    const TreeReceiverProtectionProof* protection = nullptr;
};

/// Read finalized producer metadata and prove each complete root group. This
/// function runs once per prototype support event, independently of copies and
/// transitions. Its audit counts qualification checks, never unique paths.
std::vector<TreeSupportReceiverGroup> collect_tree_support_groups(
    const PrintObject& object, const SupportLayer& layer, QualificationAudit& audit,
    bool metadata_already_validated = false);

} // namespace FlushReceiver
} // namespace Slic3r

#endif // slic3r_FDM_FlushReceiver_Support_hpp_
