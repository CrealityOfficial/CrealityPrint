#include "Program.hpp"
#include "Motion.hpp"
#include "../../ClipperUtils.hpp"
#include "../../ExtrusionEntityCollection.hpp"
#include "../../Layer.hpp"
#include "../../Print.hpp"
#include "../../support_new/SupportParameters.hpp"
#include "Plan.hpp"
#include "ProgramInternal.hpp"
#include "Support.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <tbb/parallel_for.h>
#include <tbb/task_arena.h>

namespace Slic3r {
// Immutable native SOURCE evidence, not an execution receipt. It owns values
// and pointer identities only; the original SupportLayer still owns all paths.
// Every guard/root is included so a protected-source mutation cannot leave a
// member-only snapshot apparently valid. No nominal domain supplies plastic.
struct NativeSupportNativeSnapshot {
    struct Root {
        const ExtrusionEntity* entity = nullptr;
        std::uint64_t fingerprint = 0;
        SupportFlushPathSource source = SupportFlushPathSource::Unknown;
        std::uint32_t identity_end = 0;
    };
    struct Layer {
        const SupportLayer* layer = nullptr;
        std::size_t id = 0, interface_id = 0;
        double print_z = 0., slice_z = 0., height = 0.;
        SupportInnerType type = stInnerNormal;
        bool no_sort = false, has_metadata = false;
        std::uint32_t identity_begin = 0;
        std::vector<Root> roots;
        std::vector<const ExtrusionEntity*> producer_roots;
        std::vector<std::size_t> member_indices;
        std::vector<const ExtrusionEntity*> excluded_producer_roots;
        std::vector<std::size_t> excluded_indices;
        std::vector<const ExtrusionEntity*> repair_protected_roots;
        std::vector<std::size_t> repair_protected_indices;
        std::vector<const ExtrusionEntity*> ordinary_transition_roots;
        double minimum_section_area_mm2 = 0.;
        TreeReceiverRejection organic_overhang_rejections = TreeReceiverRejection::UnknownDependency;
        // Indexed by stable program ID minus one; rejected islands have no members.
        std::vector<std::vector<std::size_t>> program_members;
        std::uint64_t organic_island_fingerprint = 0;
        std::uint64_t dependency_fingerprint = 0;
        std::shared_ptr<const std::vector<NativeSupportDependencyDomain>> dependency_domains;
        NativeSupportDependencies dependencies;
    };
    const PrintObject* owner = nullptr;
    std::uint64_t owner_id = 0, generation = 0, seam_contract = 0, configuration_contract = 0;
    NativeSupportProducer producer = NativeSupportProducer::OrdinaryBase;
    TreeProgramAdmission admission = TreeProgramAdmission::StrictGeometry;
    SupportType support_type = stNormalAuto;
    SupportMaterialStyle support_style = smsDefault;
    // One bounded image shared by all layers and instances of this Organic source.
    std::vector<unsigned char> identity_bytes;
    std::vector<Layer> layers;
};

// The definition is intentionally private to this translation unit. Metadata
// can share a const receipt with clones, but a receiver finalizer cannot edit
// its native geometry or mint a new stamp after an unexpected source mutation.
struct TreeNativeContinuity {
    struct Root {
        std::uint64_t geometry = 0;
        // Equality of these values proves only uniqueness, never geometry.
        std::uintptr_t slot = 0;
        SupportFlushPathSource source = SupportFlushPathSource::Unknown;
        std::uint32_t identity_end = 0;
    };
    struct Record {
        std::size_t root = 0;
        std::uint64_t facts = 0;
    };
    struct Layer {
        std::size_t id = 0, interface_id = 0;
        double print_z = 0., slice_z = 0., height = 0.;
        SupportInnerType type = stInnerNormal;
        bool has_metadata = false, no_sort = false;
        std::uint64_t producer_facts = 0;
        std::uint32_t identity_begin = 0;
        std::vector<Root> roots;
        std::vector<Record> records;
    };
    const PrintObject* object = nullptr;
    std::uint64_t object_id = 0;
    // Shared by every copy and batch using this receipt. Each root with
    // an empty range falls back to its original content fingerprint.
    std::vector<unsigned char> identity_bytes;
    PrintObjectConfig configuration;
    bool variable_layer_heights = false;
    std::uint64_t epoch = 0;
    TreeProgramAdmission admission = TreeProgramAdmission::StrictGeometry;
    double seam_value = 0.;
    bool seam_percent = false;
    std::uint64_t seam_contract = 0;
    std::vector<Layer> layers;
};

namespace FlushReceiver {

namespace detail {
struct TreeValidationBatchState {
    struct Source {
        const PrintObject* object;
        const SupportLayer* anchor;
        std::shared_ptr<const TreeNativeContinuity> receipt;
    };
    struct NativeSource {
        const PrintObject* object;
        const SupportLayer* anchor;
        std::shared_ptr<const NativeSupportNativeSnapshot> snapshot;
        std::vector<const SupportLayer*> checked_organic_layers;
    };
    static thread_local TreeValidationBatchState* current;
    TreeValidationBatchState* previous = current;
    std::vector<Source> sources;
    std::vector<NativeSource> native_sources;
    bool finished = false;
    bool checking_reservations = false;

    void begin_reservation_phase(bool active)
    {
        for (auto& source : native_sources) source.checked_organic_layers.clear();
        checking_reservations = active;
    }
};

thread_local TreeValidationBatchState* TreeValidationBatchState::current = nullptr;

OrganicReservationValidation::OrganicReservationValidation() : m_batch(TreeValidationBatchState::current)
{
    if (m_batch) {
        m_previous = m_batch->checking_reservations;
        m_batch->begin_reservation_phase(true);
    }
}

OrganicReservationValidation::~OrganicReservationValidation()
{
    if (m_batch) m_batch->begin_reservation_phase(m_previous);
}
} // namespace detail

double tree_receiver_section_area_mm2(const ExPolygon& polygon)
{
    if (!polygon.is_valid()) return 0.;
    const double area = polygon.area() * SCALING_FACTOR * SCALING_FACTOR;
    return std::isfinite(area) && area > 0. ? area : 0.;
}

bool tree_receiver_section_eligible(double area_mm2) noexcept
{
    return std::isfinite(area_mm2) && area_mm2 >= minimum_tree_receiver_section_area_mm2;
}

bool tree_receiver_nominal_bearing_supported(const ExPolygons& current,
    const ExPolygons& lower, double extrusion_width_mm)
{
    if (current.empty() || lower.empty() || !std::isfinite(extrusion_width_mm) ||
        extrusion_width_mm <= 0. || extrusion_width_mm > 100.) return false;
    const auto valid = [](const ExPolygons& polygons) {
        return std::all_of(polygons.begin(), polygons.end(), [](const ExPolygon& polygon) {
            return tree_receiver_section_area_mm2(polygon) > 0.;
        });
    };
    if (!valid(current) || !valid(lower)) return false;
    // Only integer-coordinate rounding is tolerated. This is not an allowed
    // unsupported-area ratio: a narrow projecting fork must not hide in a
    // large supported island. Holes in the nominal domain remain holes.
    const auto supported = offset_ex(lower, scale_(extrusion_width_mm * .5) + 2.);
    return diff_ex(current, supported).empty();
}

namespace {

std::atomic<std::uint64_t> next_native_support_generation{1};

struct NativeProgramHash {
    std::uint64_t value = 1469598103934665603ULL;
    template<class T> void add(const T& item) {
        const auto* bytes = reinterpret_cast<const unsigned char*>(&item);
        for (std::size_t i = 0; i < sizeof(T); ++i) {
            value ^= bytes[i];
            value *= 1099511628211ULL;
        }
    }
};

std::uint64_t dependency_domains_fingerprint(const std::vector<NativeSupportDependencyDomain>& domains)
{
    NativeProgramHash hash;
    hash.add(domains.size());
    for (const auto& domain : domains) {
        hash.add(domain.regions.size());
        for (const auto& polygon : domain.regions) {
            const auto append = [&](const Polygon& ring) {
                hash.add(ring.points.size());
                for (const auto& point : ring.points) { hash.add(point.x()); hash.add(point.y()); }
            };
            append(polygon.contour);
            hash.add(polygon.holes.size());
            for (const auto& hole : polygon.holes) append(hole);
        }
        hash.add(domain.interface_only);
        hash.add(domain.roots.size());
        for (const auto* root : domain.roots) hash.add(reinterpret_cast<std::uintptr_t>(root));
    }
    return hash.value;
}

bool interface_neighborhood_source(SupportFlushPathSource source)
{
    switch (source) {
    case SupportFlushPathSource::TopContact:
    case SupportFlushPathSource::BottomContact:
    case SupportFlushPathSource::Interface:
    case SupportFlushPathSource::InterfaceAsBase:
    case SupportFlushPathSource::BaseInterface:
    case SupportFlushPathSource::Transition:
    case SupportFlushPathSource::Mixed: // Accepted below only with producer-owned interface evidence.
        return true;
    default:
        return false;
    }
}

NativeSupportDependencies whole_layer_dependencies(const NativeSupportNativeSnapshot::Layer& event)
{
    NativeSupportDependencies fallback;
    fallback.root_components.assign(event.roots.size(), 0);
    fallback.components.resize(1);
    for (std::size_t i = 0; i < event.roots.size(); ++i) fallback.components.front().push_back(i);
    return fallback;
}

NativeSupportDependencies capture_dependencies(const NativeSupportNativeSnapshot::Layer& event,
    const std::vector<NativeSupportDependencyDomain>& inputs, NativeSupportProducer producer,
    double support_width)
{
    auto fallback = whole_layer_dependencies(event);
    if (event.no_sort || inputs.empty()) return fallback;
    // No protected source means no deadline to localize; avoid unused footprints.
    if (producer == NativeSupportProducer::OrganicTreeBase && event.repair_protected_indices.empty() &&
        std::all_of(event.roots.begin(), event.roots.end(), [](const auto& root) {
            return root.source == SupportFlushPathSource::OrganicContour;
        })) return fallback;

    std::unordered_map<const ExtrusionEntity*, std::size_t> ordinals;
    std::vector<ExPolygons> footprints(event.roots.size());
    for (std::size_t i = 0; i < event.roots.size(); ++i) {
        const auto& root = event.roots[i];
        switch (root.source) {
        case SupportFlushPathSource::OrganicContour:
            if (producer != NativeSupportProducer::OrganicTreeBase ||
                (!std::binary_search(event.member_indices.begin(), event.member_indices.end(), i) &&
                 !std::binary_search(event.repair_protected_indices.begin(), event.repair_protected_indices.end(), i))) return fallback;
            break;
        case SupportFlushPathSource::TreeRepair:
            if (producer != NativeSupportProducer::OrganicTreeBase ||
                !std::binary_search(event.repair_protected_indices.begin(), event.repair_protected_indices.end(), i)) return fallback;
            break;
        case SupportFlushPathSource::BodyInfill:
        case SupportFlushPathSource::BodyShell:
        case SupportFlushPathSource::TopContact:
        case SupportFlushPathSource::BottomContact:
        case SupportFlushPathSource::Interface:
        case SupportFlushPathSource::InterfaceAsBase:
        case SupportFlushPathSource::BaseInterface:
        case SupportFlushPathSource::Transition: break;
        case SupportFlushPathSource::Mixed:
            // Mixed remains protected. Only the producer can prove its local
            // interface provenance; a role/tag restored from cache is insufficient.
            if (root.entity->role() != erSupportMaterialInterface ||
                std::none_of(inputs.begin(), inputs.end(), [&](const auto& input) {
                    return input.interface_only &&
                        std::find(input.roots.begin(), input.roots.end(), root.entity) != input.roots.end();
                })) return fallback;
            break;
        default: return fallback;
        }
        ordinals.emplace(root.entity, i);
        Polygons footprint;
        if (!receiver_motion_footprint(*root.entity, footprint) || footprint.empty()) return fallback;
        footprints[i] = union_ex(footprint);
        if (footprints[i].empty()) return fallback;
    }

    std::vector<ExPolygons> domains;
    std::vector<std::vector<std::size_t>> owners(event.roots.size());
    for (const auto& input : inputs) {
        if (input.regions.empty() || input.roots.empty()) return fallback;
        const auto first = domains.size();
        for (const auto& polygon : input.regions) {
            if (!polygon.is_valid() || polygon.area() <= 0.) return fallback;
            domains.push_back({polygon});
        }
        // The same original domain is queried by every root of this input.
        // Keep its roundoff expansion only for this ownership pass.
        std::vector<ExPolygons> expanded_domains;
        for (const auto* root : input.roots) {
            const auto found = ordinals.find(root);
            if (found == ordinals.end() || !owners[found->second].empty()) return fallback;
            if (expanded_domains.empty()) {
                expanded_domains.reserve(domains.size() - first);
                for (std::size_t j = first; j < domains.size(); ++j)
                    expanded_domains.push_back(offset_ex(domains[j], 2.));
            }
            for (std::size_t j = first; j < domains.size(); ++j)
                if (!intersection_ex(expanded_domains[j - first], footprints[found->second]).empty())
                    owners[found->second].push_back(j);
            if (owners[found->second].empty()) return fallback;
        }
    }
    // Grow only original interface domains and their deposited footprints, once.
    // Do not grow newly protected body groups: a chain of nearby branches must
    // not turn local protection into a blanket exclusion of the whole layer.
    ExPolygons interface_regions;
    std::vector<bool> interface_domains(domains.size(), false);
    for (std::size_t i = 0; i < event.roots.size(); ++i)
        if (interface_neighborhood_source(event.roots[i].source)) {
            for (const auto owner : owners[i]) interface_domains[owner] = true;
            interface_regions.insert(interface_regions.end(), footprints[i].begin(), footprints[i].end());
        }
    for (std::size_t i = 0; i < domains.size(); ++i)
        if (interface_domains[i])
            interface_regions.insert(interface_regions.end(), domains[i].begin(), domains[i].end());
    // A local scheduling margin, not an extra deposited width or purge volume.
    if (!interface_regions.empty())
        interface_regions = offset_ex(union_ex(interface_regions), scale_(2. * support_width));

    std::vector<std::size_t> parent(domains.size());
    for (std::size_t i = 0; i < parent.size(); ++i) parent[i] = i;
    const auto find = [&](std::size_t i) {
        while (parent[i] != i) { parent[i] = parent[parent[i]]; i = parent[i]; }
        return i;
    };
    const auto join = [&](std::size_t a, std::size_t b) {
        a = find(a); b = find(b);
        if (a != b) parent[std::max(a, b)] = std::min(a, b);
    };
    for (std::size_t i = 0; i < owners.size(); ++i) {
        if (owners[i].empty()) return fallback; // E.g. ironing appended outside the captured buckets.
        for (const auto owner : owners[i]) {
            join(owners[i].front(), owner); // A shared root cannot be independently reordered.
            domains[owner].insert(domains[owner].end(), footprints[i].begin(), footprints[i].end());
        }
    }
    std::vector<BoundingBox> bounds;
    for (auto& domain : domains) {
        domain = offset_ex(union_ex(domain), 2.); // Integer geometry roundoff only.
        bounds.push_back(get_extents(domain));
    }
    for (std::size_t i = 0; i < domains.size(); ++i)
        for (std::size_t j = i + 1; j < domains.size(); ++j)
            if (find(i) != find(j) && bounds[i].overlap(bounds[j]) &&
                !intersection_ex(domains[i], domains[j]).empty()) join(i, j);

    NativeSupportDependencies result;
    result.region_scoped = true;
    result.root_components.resize(event.roots.size());
    std::unordered_map<std::size_t, std::size_t> components;
    for (std::size_t i = 0; i < owners.size(); ++i) {
        const auto inserted = components.emplace(find(owners[i].front()), result.components.size());
        if (inserted.second) result.components.emplace_back();
        const auto component = inserted.first->second;
        result.root_components[i] = component;
        result.components[component].push_back(i);
    }
    result.interface_protected_components.assign(result.components.size(), false);
    if (!interface_regions.empty()) {
        const auto interface_bounds = get_extents(interface_regions);
        for (std::size_t i = 0; i < domains.size(); ++i) {
            const auto found = components.find(find(i));
            if (found == components.end() || result.interface_protected_components[found->second]) continue;
            if (bounds[i].overlap(interface_bounds) && !intersection_ex(domains[i], interface_regions).empty())
                result.interface_protected_components[found->second] = true;
        }
    }
    return result;
}

bool native_program_positive(double value) { return std::isfinite(value) && value > 0.; }

TreeReceiverRejection tree_rejections_for_admission(TreeReceiverRejection raw,
    TreeProgramAdmission admission, TreeReceiverCoolingStatus cooling_status = TreeReceiverCoolingStatus::NotRequired) noexcept
{
    auto result = std::uint32_t(raw);
    if (tree_program_uses_native_receipt(admission))
        result &= ~(std::uint32_t(TreeReceiverRejection::CoolingObligation) |
                    std::uint32_t(TreeReceiverRejection::StructuralObligation));
    else if (admission == TreeProgramAdmission::StrictGeometry) {
        if (cooling_status == TreeReceiverCoolingStatus::Clear)
            result &= ~std::uint32_t(TreeReceiverRejection::CoolingObligation);
    } else result |= std::uint32_t(TreeReceiverRejection::UnknownDependency);
    return TreeReceiverRejection(result);
}

bool known_producer(NativeSupportProducer producer)
{
    return producer == NativeSupportProducer::OrdinaryBase || producer == NativeSupportProducer::OrganicTreeBase;
}

std::unique_ptr<NativeSupportReceiverMetadata>& metadata_slot(SupportLayer& layer, NativeSupportProducer producer)
{
    return producer == NativeSupportProducer::OrganicTreeBase ? layer.organic_receiver_metadata : layer.ordinary_receiver_metadata;
}

const NativeSupportReceiverMetadata* metadata_for(const SupportLayer& layer, NativeSupportProducer producer)
{
    if (!known_producer(producer)) return nullptr;
    return producer == NativeSupportProducer::OrganicTreeBase ? layer.organic_receiver_metadata.get() : layer.ordinary_receiver_metadata.get();
}

SupportFlushPathSource member_source(NativeSupportProducer producer)
{
    return producer == NativeSupportProducer::OrganicTreeBase ? SupportFlushPathSource::OrganicContour : SupportFlushPathSource::BodyShell;
}

// Resolve Default exactly as the active generator, while retaining the raw
// option as a separate identity. A normal-layer Organic producer is NOT a 2D
// Strong/Hybrid layer and must never be relabeled to enter another contract.
bool configuration_contract(const PrintObject& object, NativeSupportProducer producer, std::uint64_t& value)
{
    if (!known_producer(producer)) return false;
    const auto& config = object.config();
    const auto resolved = SupportParameters::resolve_style(object);
    if (producer == NativeSupportProducer::OrdinaryBase) {
        if (is_tree(config.support_type.value)) return false;
    } else if (!is_tree(config.support_type.value) || resolved != smsTreeOrganic) return false;
    NativeProgramHash hash;
    hash.add(producer);
    hash.add(config.support_type.value);
    hash.add(config.support_style.value);
    hash.add(resolved);
    hash.add(config.tree_support_organic_validate_repair.value);
    hash.add(config.raft_layers.value);
    // Interface neighborhood protection and repair proofs depend on this width.
    const auto width = support_material_flow(&object, float(object.slicing_parameters().layer_height)).width();
    if (!std::isfinite(width) || width <= 0.) return false;
    hash.add(width);
    if (producer == NativeSupportProducer::OrganicTreeBase && config.tree_support_organic_validate_repair.value) {
        // The repair partition is derived from these effective planner inputs.
        // Toggling a threshold or nozzle-dependent width must not reuse the old
        // owner/alias proof, even if all native path pointers still match.
        const auto bridge_length = config.max_bridge_length.value;
        if (!std::isfinite(bridge_length) || bridge_length < 0.) return false;
        hash.add(bridge_length);
    }
    value = hash.value;
    return value != 0;
}

// Native ordinary contours are usually already seam-clipped open Paths. Do not
// close them, flatten no_sort collections, infer missing segments or substitute
// a positive sibling for an unsupported/empty leaf. Complete native Loops are
// accepted as Loops; the shared metrics/export contract accounts for clipping.
bool native_leaves(const ExtrusionEntity& entity, double z, unsigned depth = 0)
{
    if (depth > 128 || support_receiver_entity_fingerprint(entity) == 0) return false;
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity))
        return path->role() == erSupportMaterial && native_program_positive(z - double(path->height));
    if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity)) {
        if (loop->paths.empty() || loop->paths.front().first_point() != loop->paths.back().last_point()) return false;
        for (std::size_t i = 1; i < loop->paths.size(); ++i)
            if (loop->paths[i - 1].last_point() != loop->paths[i].first_point()) return false;
        for (const auto& path : loop->paths)
            if (!native_leaves(path, z, depth + 1)) return false;
        return true;
    }
    if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity)) {
        if (multi->paths.empty()) return false;
        for (const auto& path : multi->paths)
            if (!native_leaves(path, z, depth + 1)) return false;
        return true;
    }
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        if (collection->empty()) return false;
        for (const auto* child : collection->entities)
            if (child == nullptr || !native_leaves(*child, z, depth + 1)) return false;
        return true;
    }
    return false;
}

bool seam_contract(const PrintObject& owner, std::uint64_t& value)
{
    if (owner.print() == nullptr) return false;
    NativeProgramHash hash;
    const auto append = [&](const ConfigOptionFloatOrPercent& seam) {
        if (!std::isfinite(seam.value) || seam.value < 0.) return false;
        hash.add(seam.value);
        hash.add(seam.percent);
        return true;
    };
    if (!append(owner.print()->default_region_config().seam_gap)) return false;
    hash.add(owner.print()->objects().size());
    for (const auto* object : owner.print()->objects()) {
        if (object == nullptr) return false;
        hash.add(object->id().id);
        const auto regions = object->all_regions();
        hash.add(regions.size());
        for (const auto& region : regions)
            if (!append(region.get().config().seam_gap)) return false;
    }
    value = hash.value;
    return value != 0;
}

bool native_program_frame_matches(const NativeSupportNativeSnapshot::Layer& native, const SupportLayer& layer,
                   NativeSupportProducer producer)
{
    return native.layer == &layer && native.id == layer.id() && native.interface_id == layer.interface_id() &&
        native.print_z == layer.print_z && native.slice_z == layer.slice_z && native.height == layer.height &&
        native.type == layer.support_type && native.no_sort == layer.support_fills.no_sort &&
        native.has_metadata == (metadata_for(layer, producer) != nullptr);
}

bool stack_aliases(const PrintObject& object, const NativeSupportNativeSnapshot& native)
{
    if (native.owner == nullptr || native.owner->get_shared_support_object() != nullptr ||
        native.owner->id().id != native.owner_id || object.print() != native.owner->print() ||
        (&object != native.owner && object.get_shared_support_object() != native.owner)) return false;
    const auto layers = object.support_layers();
    const auto owner_layers = native.owner->support_layers();
    if (layers.size() != native.layers.size() || owner_layers.size() != native.layers.size()) return false;
    for (std::size_t i = 0; i < layers.size(); ++i)
        if (layers[i] != native.layers[i].layer || owner_layers[i] != layers[i]) return false;
    return true;
}

bool tree_generation_config_equal(const PrintObjectConfig& left, const PrintObjectConfig& right)
{
    // Freeze native support inputs, including the support fingerprint fields.
    // Export-only speed/receiver settings must not retire unchanged geometry.
    static const t_config_option_keys keys{
        "enable_support", "support_type", "support_style", "support_angle", "overhang_optimization",
        "layer_height", "initial_layer_print_height", "independent_support_layer_height", "raft_layers",
        "support_on_build_plate_only", "support_critical_regions_only", "support_remove_small_overhang",
        "enforce_support_layers", "support_filament", "support_line_width", "support_interface_filament",
        "support_interface_top_layers", "support_interface_bottom_layers", "support_interface_pattern",
        "support_interface_min_area", "support_interface_loop_pattern", "support_interface_not_for_body",
        "support_interface_spacing", "support_bottom_interface_spacing", "support_base_pattern",
        "support_base_pattern_tree", "support_object_xy_distance", "support_object_first_layer_gap",
        "support_base_pattern_spacing", "support_expansion", "ironing_support_layer", "tree_hybrid_cross_height",
        "support_threshold_angle", "support_top_z_distance", "support_bottom_z_distance", "raft_expansion",
        "raft_first_layer_density", "raft_first_layer_expansion", "bridge_no_support", "max_bridge_length",
        "initial_layer_line_width", "tree_support_adaptive_layer_height", "tree_support_auto_brim",
        "tree_support_brim_width", "tree_support_top_rate", "tree_support_branch_distance",
        "tree_support_branch_distance_organic", "tree_support_tip_diameter", "tree_support_branch_diameter",
        "tree_support_branch_diameter_organic", "tree_support_branch_diameter_angle",
        "tree_support_branch_diameter_double_wall", "tree_support_branch_angle", "tree_support_branch_angle_organic",
        "tree_support_angle_slow", "tree_support_organic_validate_repair", "tree_support_wall_count",
        "tree_support_wall_count_tree",
        "brim_object_gap",
        "brim_type",
        "brim_width",
        "line_width",
        "min_feature_size",
        "minimum_support_area",
        "support_closing_radius",
        "support_ironing",
        "support_ironing_flow",
        "support_ironing_pattern",
        "support_ironing_spacing",
        "support_xy_overrides_z",
        "thick_bridges",
        "tree_support_with_infill"
    };
    for (const auto& key : keys) {
        const auto* a = left.option(key);
        const auto* b = right.option(key);
        if ((a == nullptr) != (b == nullptr) || (a != nullptr && *a != *b)) return false;
    }
    return true;
}

// Geometry belongs to the producer; each verified alias still owns its own
// physical reservations and output. Never turn a foreign stack into an alias.
const PrintObject* tree_source_owner(const PrintObject& object, const SupportLayer& layer)
{
    const auto* owner = layer.object();
    if (owner == nullptr || owner->print() == nullptr || owner->get_shared_support_object() != nullptr ||
        object.print() != owner->print() || (&object != owner && object.get_shared_support_object() != owner))
        return nullptr;
    const auto& objects = owner->print()->objects();
    if (std::find(objects.begin(), objects.end(), owner) == objects.end() ||
        std::find(objects.begin(), objects.end(), &object) == objects.end()) return nullptr;
    if (&object != owner && (!tree_generation_config_equal(object.config(), owner->config()) ||
        object.has_variable_layer_heights != owner->has_variable_layer_heights)) return nullptr;
    const auto& layers = object.support_layers();
    const auto& original = owner->support_layers();
    if (layers.size() != original.size()) return nullptr;
    bool found = false;
    for (std::size_t i = 0; i < layers.size(); ++i) {
        if (layers[i] == nullptr || layers[i] != original[i] || layers[i]->object() != owner) return nullptr;
        found = found || layers[i] == &layer;
    }
    return found ? owner : nullptr;
}

// Original pointer identity, ordinal, geometry and source bind EVERY guard
// and producer root; an arbitrary append cannot become a native member.
bool native_roots_match(const NativeSupportNativeSnapshot::Layer& native, const SupportLayer& layer,
                        const std::vector<unsigned char>& bytes, bool geometry_checked)
{
    if (layer.support_fills.size() != native.roots.size()) return false;
    std::size_t begin = native.identity_begin;
    for (std::size_t i = 0; i < native.roots.size(); ++i) {
        const auto* root = layer.support_fills.entities[i];
        const auto& original = native.roots[i];
        const std::size_t end = original.identity_end;
        if (!root || original.entity != root || original.fingerprint == 0 ||
            original.source != layer.support_fills.support_flush_source(i) ||
            end < begin || end > bytes.size()) return false;
        if (geometry_checked) {
            begin = end;
            continue;
        }
        if (end == begin) {
            if (support_receiver_entity_fingerprint(*root) != original.fingerprint) return false;
        } else if (!detail::matches_tree_root_identity(*root, bytes.data() + begin, end - begin))
            return false;
        begin = end;
    }
    return true;
}

std::uint64_t organic_islands_fingerprint(const std::vector<OrganicSupportIsland>& islands)
{
    NativeProgramHash hash;
    hash.add(islands.size());
    for (const auto& island : islands) {
        hash.add(island.section_area_mm2);
        hash.add(island.rejections);
        hash.add(island.roots.size());
        for (const auto* root : island.roots) hash.add(reinterpret_cast<std::uintptr_t>(root));
    }
    return hash.value;
}

std::size_t native_program_count(const NativeSupportNativeSnapshot::Layer& event)
{
    return std::count_if(event.program_members.begin(), event.program_members.end(),
        [](const auto& members) { return !members.empty(); });
}

// Full checks stay fresh outside a frozen collection or layer-export batch.
// Reuse skips only remote geometry; current source contracts remain fresh, and
// export rechecks the complete snapshot before publishing the layer result.
bool native_matches(const PrintObject& object, const NativeSupportNativeSnapshot& native,
                    const SupportLayer* anchor = nullptr,
                    const NativeSupportNativeSnapshot* validated_source = nullptr,
                    const SupportLayer* local_query = nullptr, bool geometry_checked = false)
{
    if (!local_query) local_query = anchor;
    if (validated_source && (validated_source != &native || !anchor)) return false;
    if (native.generation == 0 || !known_producer(native.producer) || native.owner == nullptr ||
        (native.admission != TreeProgramAdmission::StrictGeometry &&
         native.admission != TreeProgramAdmission::NativeResearch) ||
        (native.producer != NativeSupportProducer::OrganicTreeBase &&
         native.admission != TreeProgramAdmission::StrictGeometry) ||
        native.owner->id().id != native.owner_id ||
        !stack_aliases(object, native) ||
        native.owner->config().support_type.value != native.support_type ||
        native.owner->config().support_style.value != native.support_style) return false;
    std::uint64_t owner_config = 0;
    if (!configuration_contract(*native.owner, native.producer, owner_config) ||
        owner_config != native.configuration_contract) return false;
    if (&object != native.owner) {
        std::uint64_t current_config = 0;
        if (!configuration_contract(object, native.producer, current_config) || current_config != owner_config)
            return false;
    }
    std::uint64_t seam = 0;
    if (!seam_contract(*native.owner, seam) || seam != native.seam_contract) return false;
    // stack_aliases already verified the complete live pointer sequence.
    const auto layers = native.owner->support_layers();
    std::size_t first = 0, end = layers.size();
    if (validated_source) {
        const auto pos = std::find(layers.begin(), layers.end(), local_query);
        if (pos == layers.end()) return false;
        first = std::size_t(pos - layers.begin());
        end = first + 1;
    }
    for (std::size_t i = first; i < end; ++i) {
        if (!layers[i]) return false;
        const auto& event = native.layers[i];
        const auto& layer = *layers[i];
        if (layer.object() != native.owner || !native_program_frame_matches(event, layer, native.producer)) return false;
        if (!native_roots_match(event, layer, native.identity_bytes, validated_source && geometry_checked)) return false;
        if (event.has_metadata) {
            const auto& metadata = *metadata_for(layer, native.producer);
            if (metadata.producer != native.producer || metadata.producer_configuration_fingerprint != native.configuration_contract ||
                !metadata.generation_complete || !metadata.capture_attempted || metadata.source_generation != native.generation ||
                metadata.native_snapshot.get() != &native || metadata.producer_roots != event.producer_roots ||
                metadata.excluded_producer_roots != event.excluded_producer_roots ||
                metadata.repair_protected_roots != event.repair_protected_roots ||
                metadata.ordinary_transition_roots != event.ordinary_transition_roots ||
                (native.producer == NativeSupportProducer::OrganicTreeBase &&
                    (metadata.minimum_section_area_mm2 != event.minimum_section_area_mm2 ||
                     metadata.organic_overhang_rejections != event.organic_overhang_rejections ||
                      organic_islands_fingerprint(metadata.organic_islands) != event.organic_island_fingerprint)) ||
                metadata.programs.size() != native_program_count(event) ||
                !metadata.dependency_domains.empty() ||
                metadata.frozen_dependency_domains != event.dependency_domains) return false;
        }
    }
    return true;
}


// The batch owns the immutable snapshot, not a collector's private scope.
// This stores source-check success only; callers still validate each query.
bool native_matches_for_export(const PrintObject& object,
    const std::shared_ptr<const NativeSupportNativeSnapshot>& snapshot,
    const SupportLayer& anchor, const SupportLayer& query)
{
    auto* batch = detail::TreeValidationBatchState::current;
    if (batch && batch->finished) batch = nullptr;
    if (!batch) return native_matches(object, *snapshot, &anchor);
    auto source = std::find_if(batch->native_sources.begin(), batch->native_sources.end(),
        [&](const auto& entry) { return entry.object == &object && entry.snapshot == snapshot; });
    const bool reuse = source != batch->native_sources.end();
    // Multiple islands on the same layer query the same three layers. Share
    // only path geometry within this read-only pass. Root order, source tags,
    // producer metadata and each program's own fingerprint remain live checks.
    const bool organic_phase = batch->checking_reservations && snapshot->producer == NativeSupportProducer::OrganicTreeBase;
    const bool checked = organic_phase && reuse && std::find(source->checked_organic_layers.begin(),
        source->checked_organic_layers.end(), &query) != source->checked_organic_layers.end();
    if (!native_matches(object, *snapshot, &anchor, reuse ? snapshot.get() : nullptr, &query, checked)) return false;
    if (!reuse) {
        batch->native_sources.push_back({&object, &anchor, snapshot, {}});
        source = std::prev(batch->native_sources.end());
    }
    if (organic_phase && !checked) source->checked_organic_layers.push_back(&query);
    return true;
}

std::uint64_t native_program_fingerprint(const NativeSupportNativeSnapshot& native,
    const NativeSupportNativeSnapshot::Layer& event, const NativeSupportProgram& program,
    const SupportLayer* source = nullptr)
{
    if (!source) source = event.layer;
    // Capture just froze every root; validation callers have already checked
    // native_matches. Do not hash the same layer again for every island.
    if (!source || !native_program_frame_matches(event, *source, native.producer) ||
        source->support_fills.size() != event.roots.size()) return 0;
    if (!event.excluded_indices.empty() || program.producer != native.producer ||
        program.program_id == 0 || program.program_id > event.program_members.size() ||
        program.source_generation != native.generation) return 0;
    const auto& expected_members = event.program_members[program.program_id - 1];
    if (expected_members.empty() || program.members.size() != expected_members.size()) return 0;
    NativeProgramHash hash;
    hash.add(native.owner_id);
    hash.add(native.producer);
    hash.add(native.configuration_contract);
    hash.add(native.generation);
    hash.add(native.seam_contract);
    hash.add(reinterpret_cast<std::uintptr_t>(source));
    hash.add(event.print_z);
    hash.add(event.dependency_fingerprint);
    if (native.producer == NativeSupportProducer::OrganicTreeBase) {
        hash.add(native.admission);
        hash.add(event.minimum_section_area_mm2);
        hash.add(event.organic_overhang_rejections);
        hash.add(event.organic_island_fingerprint);
    }
    hash.add(program.program_id);
    hash.add(program.members.size());
    for (std::size_t i = 0; i < program.members.size(); ++i) {
        const auto& member = program.members[i];
        const auto ordinal = expected_members[i];
        const auto index = ordinal;
        const auto& root = event.roots[ordinal];
        if (member.root_index != index || member.entity != source->support_fills.entities[index] ||
            member.geometry_fingerprint != root.fingerprint || member.source != member_source(native.producer) ||
            member.source != root.source) return 0;
        hash.add(index);
        hash.add(reinterpret_cast<std::uintptr_t>(member.entity));
        hash.add(member.geometry_fingerprint);
        hash.add(member.source);
    }
    return hash.value;
}

} // namespace

void record_native_support_body_program(SupportLayer& layer, std::size_t first, std::size_t end,
                                        NativeSupportProducer producer, double minimum_section_area_mm2,
                                        TreeReceiverRejection organic_overhang_rejections)
{
    if (!known_producer(producer)) return;
    auto& slot = metadata_slot(layer, producer);
    if (!slot) {
        slot = std::make_unique<NativeSupportReceiverMetadata>();
        slot->producer = producer;
    }
    auto& metadata = *slot;
    std::uint64_t config = 0;
    if (metadata.producer != producer || metadata.capture_attempted || metadata.native_snapshot ||
        first >= end || end > layer.support_fills.size() || layer.object() == nullptr ||
        layer.support_type != stInnerNormal || !configuration_contract(*layer.object(), producer, config)) {
        metadata.generation_complete = false;
        return;
    }
    if (metadata.producer_configuration_fingerprint == 0) metadata.producer_configuration_fingerprint = config;
    if (metadata.producer_configuration_fingerprint != config) {
        metadata.generation_complete = false;
        return;
    }
    const bool first_bucket = metadata.producer_roots.empty();
    std::unordered_set<const ExtrusionEntity*> unique(metadata.producer_roots.begin(), metadata.producer_roots.end());
    unique.insert(metadata.excluded_producer_roots.begin(), metadata.excluded_producer_roots.end());
    unique.insert(metadata.repair_protected_roots.begin(), metadata.repair_protected_roots.end());
    unique.insert(metadata.ordinary_transition_roots.begin(), metadata.ordinary_transition_roots.end());
    for (std::size_t i = first; i < end; ++i) {
        const auto* root = layer.support_fills.entities[i];
        if (root == nullptr || layer.support_fills.support_flush_source(i) != member_source(producer) ||
            !native_leaves(*root, layer.print_z) || !unique.insert(root).second) {
            metadata.generation_complete = false;
            return;
        }
        metadata.producer_roots.push_back(root);
    }
    if (producer == NativeSupportProducer::OrganicTreeBase) {
        const double area = native_program_positive(minimum_section_area_mm2) ? minimum_section_area_mm2 : 0.;
        metadata.minimum_section_area_mm2 = first_bucket ? area : std::min(metadata.minimum_section_area_mm2, area);
        metadata.organic_overhang_rejections = first_bucket ? organic_overhang_rejections :
            metadata.organic_overhang_rejections | organic_overhang_rejections;
        OrganicSupportIsland island;
        island.roots.assign(layer.support_fills.entities.begin() + first, layer.support_fills.entities.begin() + end);
        island.section_area_mm2 = area;
        island.rejections = organic_overhang_rejections;
        metadata.organic_islands.push_back(std::move(island));
    }
}

bool capture_native_support_programs(PrintObject& object, NativeSupportProducer producer)
{
    std::uint64_t config = 0;
    if (object.get_shared_support_object() != nullptr || object.support_layers().empty() ||
        !configuration_contract(object, producer, config)) return false;
    bool recorded = false;
    for (const auto* layer : object.support_layers())
        if (layer != nullptr && metadata_for(*layer, producer)) {
            const auto& metadata = *metadata_for(*layer, producer);
            if (metadata.producer != producer || metadata.capture_attempted || metadata.native_snapshot || metadata.source_generation != 0 || !metadata.programs.empty()) return false;
            recorded = true;
        }
    if (!recorded) return false;
    // Attempt is irreversible even on failure. Only freshly generated metadata
    // can establish another native epoch; editing/re-finalizing stale paths is
    // not a source of new provenance or replacement permission.
    for (auto* layer : object.support_layers())
        if (layer != nullptr && metadata_slot(*layer, producer)) metadata_slot(*layer, producer)->capture_attempted = true;

    auto native = std::make_shared<NativeSupportNativeSnapshot>();
    native->owner = &object;
    native->owner_id = object.id().id;
    native->producer = producer;
    if (producer == NativeSupportProducer::OrganicTreeBase)
        native->admission = production_tree_program_admission();
    native->configuration_contract = config;
    native->support_type = object.config().support_type.value;
    native->support_style = object.config().support_style.value;
    if (!seam_contract(object, native->seam_contract)) return false;
    // Each Organic island checks the complete current and neighboring layers.
    // Capture only whole roots, then fall back to the original fingerprint.
    constexpr std::size_t identity_limit = 8u * 1024u * 1024u;
    bool capture_identity = producer == NativeSupportProducer::OrganicTreeBase;
    auto& bytes = native->identity_bytes;
    const double support_width = support_material_flow(&object, float(object.slicing_parameters().layer_height)).width();
    for (const auto* layer : object.support_layers()) {
        if (layer == nullptr || layer->object() != &object || layer->support_type != stInnerNormal ||
            !native_program_positive(layer->print_z) || !native_program_positive(layer->height) || !std::isfinite(layer->slice_z) ||
            (!native->layers.empty() && native->layers.back().print_z >= layer->print_z)) return false;
        NativeSupportNativeSnapshot::Layer event;
        event.layer = layer;
        event.id = layer->id(); event.interface_id = layer->interface_id();
        event.print_z = layer->print_z; event.slice_z = layer->slice_z; event.height = layer->height;
        event.type = layer->support_type; event.no_sort = layer->support_fills.no_sort;
        event.has_metadata = metadata_for(*layer, producer) != nullptr;
        event.identity_begin = static_cast<std::uint32_t>(bytes.size());
        std::unordered_map<const ExtrusionEntity*, std::size_t> indices;
        for (std::size_t i = 0; i < layer->support_fills.size(); ++i) {
            const auto* root = layer->support_fills.entities[i];
            if (root == nullptr || !indices.emplace(root, i).second) return false;
            const auto begin = bytes.size();
            const auto fingerprint = capture_identity ?
                detail::capture_tree_root_identity(*root, bytes, identity_limit) : support_receiver_entity_fingerprint(*root);
            if (fingerprint == 0) return false;
            capture_identity = bytes.size() > begin;
            event.roots.push_back({root, fingerprint, layer->support_fills.support_flush_source(i),
                                   static_cast<std::uint32_t>(bytes.size())});
        }
        if (event.has_metadata) {
            const auto& metadata = *metadata_for(*layer, producer);
            if (metadata.producer != producer || metadata.producer_configuration_fingerprint != config ||
                !metadata.generation_complete || metadata.frozen_dependency_domains || event.no_sort ||
                (metadata.producer_roots.empty() && metadata.excluded_producer_roots.empty() &&
                    metadata.repair_protected_roots.empty() && metadata.dependency_domains.empty()) ||
                (producer == NativeSupportProducer::OrdinaryBase && !metadata.repair_protected_roots.empty()) ||
                (producer != NativeSupportProducer::OrdinaryBase && !metadata.ordinary_transition_roots.empty()) ||
                (!metadata.repair_protected_roots.empty() && !object.config().tree_support_organic_validate_repair.value)) return false;
            event.producer_roots = metadata.producer_roots;
            event.minimum_section_area_mm2 = metadata.minimum_section_area_mm2;
            event.organic_overhang_rejections = metadata.organic_overhang_rejections;
            event.excluded_producer_roots = metadata.excluded_producer_roots;
            event.repair_protected_roots = metadata.repair_protected_roots;
            event.ordinary_transition_roots = metadata.ordinary_transition_roots;
            for (const auto* root : metadata.producer_roots) {
                const auto found = indices.find(root);
                if (found == indices.end() || event.roots[found->second].source != member_source(producer) ||
                    !native_leaves(*root, layer->print_z)) return false;
                event.member_indices.push_back(found->second);
            }
            std::sort(event.member_indices.begin(), event.member_indices.end());
            if (std::adjacent_find(event.member_indices.begin(), event.member_indices.end()) != event.member_indices.end()) return false;
            for (const auto* root : metadata.excluded_producer_roots) {
                const auto found = indices.find(root);
                if (found == indices.end()) return false;
                event.excluded_indices.push_back(found->second);
            }
            std::sort(event.excluded_indices.begin(), event.excluded_indices.end());
            if (std::adjacent_find(event.excluded_indices.begin(), event.excluded_indices.end()) != event.excluded_indices.end()) return false;
            for (const auto index : event.excluded_indices)
                if (std::binary_search(event.member_indices.begin(), event.member_indices.end(), index)) return false;
            for (const auto* root : metadata.repair_protected_roots) {
                const auto found = indices.find(root);
                if (found == indices.end() ||
                    (event.roots[found->second].source != SupportFlushPathSource::OrganicContour &&
                     event.roots[found->second].source != SupportFlushPathSource::TreeRepair)) return false;
                event.repair_protected_indices.push_back(found->second);
            }
            std::sort(event.repair_protected_indices.begin(), event.repair_protected_indices.end());
            if (std::adjacent_find(event.repair_protected_indices.begin(), event.repair_protected_indices.end()) !=
                event.repair_protected_indices.end()) return false;
            for (const auto index : event.repair_protected_indices)
                if (std::binary_search(event.member_indices.begin(), event.member_indices.end(), index) ||
                    std::binary_search(event.excluded_indices.begin(), event.excluded_indices.end(), index)) return false;
            std::unordered_set<const ExtrusionEntity*> transition_roots;
            for (const auto* root : event.ordinary_transition_roots) {
                const auto found = indices.find(root);
                if (found == indices.end() || !transition_roots.insert(root).second ||
                    event.roots[found->second].source != SupportFlushPathSource::BaseInterface ||
                    root->role() != erSupportTransition ||
                    std::binary_search(event.member_indices.begin(), event.member_indices.end(), found->second) ||
                    std::binary_search(event.excluded_indices.begin(), event.excluded_indices.end(), found->second)) return false;
            }
            event.dependency_fingerprint = dependency_domains_fingerprint(metadata.dependency_domains);
            event.dependency_domains = std::make_shared<const std::vector<NativeSupportDependencyDomain>>(metadata.dependency_domains);
            // Organic dependencies are computed after all layer identities are frozen.
            if (producer != NativeSupportProducer::OrganicTreeBase)
                event.dependencies = capture_dependencies(event, *event.dependency_domains, producer, support_width);
            // A trusted hook, not a tag scan, creates both sides of the producer
            // partition. This scan only detects missing ownership. An excluded
            // mixed root keeps its own original source and complete hierarchy.
            for (std::size_t i = 0; i < event.roots.size(); ++i)
                if ((event.roots[i].source == member_source(producer) ||
                     (producer == NativeSupportProducer::OrganicTreeBase && event.roots[i].source == SupportFlushPathSource::TreeRepair)) &&
                    !std::binary_search(event.member_indices.begin(), event.member_indices.end(), i) &&
                    !std::binary_search(event.excluded_indices.begin(), event.excluded_indices.end(), i) &&
                    !std::binary_search(event.repair_protected_indices.begin(), event.repair_protected_indices.end(), i)) return false;
            if (producer == NativeSupportProducer::OrganicTreeBase) {
                event.organic_island_fingerprint = organic_islands_fingerprint(metadata.organic_islands);
                std::vector<std::size_t> island_roots;
                for (const auto& island : metadata.organic_islands) {
                    if (island.roots.empty()) return false;
                    std::vector<std::size_t> members;
                    for (const auto* root : island.roots) {
                        const auto found = indices.find(root);
                        if (found == indices.end() || !std::binary_search(event.member_indices.begin(),
                                event.member_indices.end(), found->second) ||
                            (!members.empty() && found->second != members.back() + 1)) return false;
                        members.push_back(found->second);
                    }
                    island_roots.insert(island_roots.end(), members.begin(), members.end());
                    // Reject independent of geometry first. Repair connectivity is
                    // checked after the layer-local dependency pass below.
                    if (!event.excluded_indices.empty() || !tree_receiver_section_eligible(island.section_area_mm2) ||
                        tree_rejections_for_admission(island.rejections, native->admission) != TreeReceiverRejection::None)
                        members.clear();
                    event.program_members.push_back(std::move(members));
                }
                if (island_roots != event.member_indices) return false;
            } else if (!event.member_indices.empty() && event.excluded_indices.empty() &&
                       (event.ordinary_transition_roots.empty() || event.dependencies.region_scoped)) {
                if (!event.dependencies.region_scoped) {
                    // Unknown dependency ownership keeps the whole cohort.
                    event.program_members.push_back(event.member_indices);
                } else {
                    // Only producer-proven independent components may move separately.
                    // Shared roots join components in capture_dependencies; keep every
                    // root (including no_sort subtrees) intact and in native member order.
                    // Assign IDs on first encounter, independent of hash iteration order.
                    std::unordered_map<std::size_t, std::size_t> component_programs;
                    for (const auto index : event.member_indices) {
                        const auto inserted = component_programs.emplace(
                            event.dependencies.root_components[index], event.program_members.size());
                        if (inserted.second) event.program_members.emplace_back();
                        event.program_members[inserted.first->second].push_back(index);
                    }
                }
            }
        } else if (producer == NativeSupportProducer::OrganicTreeBase) {
            for (const auto& root : event.roots)
                if (root.source == member_source(producer) || root.source == SupportFlushPathSource::TreeRepair) return false;
        }
        native->layers.push_back(std::move(event));
    }
    if (producer == NativeSupportProducer::OrganicTreeBase) {
        // Identity bytes, root ownership and island IDs were built serially above.
        // Each worker now owns one event; publication waits for the whole pass.
        tbb::parallel_for(std::size_t(0), native->layers.size(), [&](std::size_t index) {
            auto& event = native->layers[index];
            if (!event.has_metadata) return;
            const bool has_candidate = std::any_of(event.program_members.begin(), event.program_members.end(),
                [](const auto& members) { return !members.empty(); });
            if (!has_candidate) {
                // No Organic program can consume a scheduling window on this layer.
                // Keep all native roots and frozen domains for source validation.
                event.dependencies = whole_layer_dependencies(event);
                return;
            }
            event.dependencies = capture_dependencies(event, *event.dependency_domains, producer, support_width);
            for (auto& members : event.program_members) {
                const bool touches_repair = std::any_of(members.begin(), members.end(), [&](std::size_t member) {
                    return std::any_of(event.repair_protected_indices.begin(), event.repair_protected_indices.end(),
                        [&](std::size_t guard) {
                            return event.dependencies.root_components[member] == event.dependencies.root_components[guard];
                        });
                });
                if (touches_repair) members.clear();
            }
        });
    }
    if (bytes.empty())
        std::vector<unsigned char>().swap(bytes);
    native->generation = next_native_support_generation.fetch_add(1, std::memory_order_relaxed);
    if (native->generation == 0) native->generation = next_native_support_generation.fetch_add(1, std::memory_order_relaxed);
    for (auto& event : native->layers)
        if (event.has_metadata)
            event.dependencies.generation = native->generation;
    std::vector<std::pair<NativeSupportReceiverMetadata*, NativeSupportProgram>> pending;
    for (const auto& event : native->layers) {
        for (std::size_t island = 0; island < event.program_members.size(); ++island) {
            if (event.program_members[island].empty()) continue;
            NativeSupportProgram program;
            program.producer = producer;
            program.program_id = island + 1;
            program.source_generation = native->generation;
            for (const auto index : event.program_members[island]) {
                const auto& root = event.roots[index];
                program.members.push_back({index, root.entity, root.fingerprint, root.source});
            }
            program.geometry_fingerprint = native_program_fingerprint(*native, event, program);
            if (program.geometry_fingerprint == 0) return false;
            pending.emplace_back(metadata_slot(*const_cast<SupportLayer*>(event.layer), producer).get(), std::move(program));
        }
    }
    // Allocate every member vector before publishing any successful epoch.
    for (const auto& event : native->layers)
        if (event.has_metadata)
            metadata_slot(*const_cast<SupportLayer*>(event.layer), producer)->programs.reserve(native_program_count(event));
    for (const auto& event : native->layers)
        if (event.has_metadata) {
            auto& metadata = *metadata_slot(*const_cast<SupportLayer*>(event.layer), producer);
            metadata.source_generation = native->generation;
            metadata.native_snapshot = native;
            metadata.frozen_dependency_domains = event.dependency_domains;
            metadata.dependency_domains.clear();
        }
    for (auto& item : pending)
        item.first->programs.push_back(std::move(item.second));
    return true;
}

const NativeSupportProgram* native_support_program(const SupportLayer& layer,
    std::size_t id, std::uint64_t generation, NativeSupportProducer producer) noexcept
{
    const auto* metadata = metadata_for(layer, producer);
    if (metadata == nullptr || metadata->producer != producer || !metadata->generation_complete ||
        !metadata->capture_attempted || !metadata->native_snapshot || metadata->source_generation == 0 ||
        metadata->native_snapshot->producer != producer ||
        (generation != 0 && generation != metadata->source_generation)) return nullptr;
    for (const auto& program : metadata->programs)
        if (program.producer == producer && program.program_id == id &&
            program.source_generation == metadata->source_generation) return &program;
    return nullptr;
}

static bool validate_native_support_program_impl(const PrintObject& object, const SupportLayer& layer,
    std::size_t id, std::uint64_t generation, std::uint64_t fingerprint, NativeSupportProducer producer,
    const NativeSupportNativeSnapshot* validated_source, const SupportLayer* source_anchor = nullptr)
{
    const auto* program = native_support_program(layer, id, generation, producer);
    const auto* metadata = metadata_for(layer, producer);
    if (program == nullptr || metadata == nullptr || generation == 0 || fingerprint == 0 ||
        program->geometry_fingerprint != fingerprint) return false;
    const auto& native = *metadata->native_snapshot;
    if (validated_source) {
        if (!native_matches(object, native, source_anchor ? source_anchor : &layer, validated_source, &layer)) return false;
    } else if (!native_matches_for_export(object, metadata->native_snapshot, layer, layer)) return false;
    const auto event = std::find_if(native.layers.begin(), native.layers.end(), [&](const auto& value) {
        return native_program_frame_matches(value, layer, producer);
    });
    if (event == native.layers.end() || native_program_fingerprint(native, *event, *program, &layer) != fingerprint)
        return false;
    return true;
}

bool validate_native_support_program(const PrintObject& object, const SupportLayer& layer,
    std::size_t id, std::uint64_t generation, std::uint64_t fingerprint, NativeSupportProducer producer)
{
    return validate_native_support_program_impl(object, layer, id, generation, fingerprint, producer, nullptr);
}

static std::vector<const NativeSupportProgram*> collect_native_support_receiver_programs_impl(
    const PrintObject& object, const SupportLayer& layer, NativeSupportProducer producer,
    const NativeSupportNativeSnapshot* validated_source, const SupportLayer* source_anchor)
{
    std::vector<const NativeSupportProgram*> result;
    const auto* metadata = metadata_for(layer, producer);
    if (!metadata || metadata->programs.empty() || !metadata->native_snapshot) return result;
    const auto& native = *metadata->native_snapshot;
    if (validated_source) {
        if (!native_matches(object, native, source_anchor, validated_source, &layer)) return result;
    } else if (!native_matches_for_export(object, metadata->native_snapshot, layer, layer)) return result;
    const auto event = std::find_if(native.layers.begin(), native.layers.end(), [&](const auto& value) {
        return native_program_frame_matches(value, layer, producer);
    });
    if (event == native.layers.end()) return result;
    for (const auto& program : metadata->programs) {
        // An ID lookup must validate this exact record, never a duplicate's roots.
        if (native_support_program(layer, program.program_id, program.source_generation, producer) != &program)
            return {};
        if (program.geometry_fingerprint != 0 &&
            native_program_fingerprint(native, *event, program, &layer) == program.geometry_fingerprint)
            result.push_back(&program);
    }
    return result;
}

std::vector<const NativeSupportProgram*> collect_native_support_receiver_programs(
    const PrintObject& object, const SupportLayer& layer, NativeSupportProducer producer)
{
    return collect_native_support_receiver_programs_impl(object, layer, producer, nullptr, nullptr);
}

static bool native_support_excluded_roots_impl(const PrintObject& object, const SupportLayer& layer,
    NativeSupportProducer producer, std::vector<const ExtrusionEntity*>& output,
    const NativeSupportNativeSnapshot* validated_source = nullptr, const SupportLayer* source_anchor = nullptr)
{
    if (!known_producer(producer)) return false;
    // A flange/interface-only event intentionally has no family metadata. The
    // SAME immutable whole-stack receipt may be obtained from another event;
    // the exact requested layer still has to belong to that validated stack.
    const NativeSupportNativeSnapshot* native = validated_source;
    std::shared_ptr<const NativeSupportNativeSnapshot> snapshot;
    const auto* anchor = source_anchor ? source_anchor : &layer;
    if (!native) {
        for (const auto* source : object.support_layers()) {
            if (source == nullptr) return false;
            const auto* metadata = metadata_for(*source, producer);
            if (metadata != nullptr && metadata->native_snapshot) {
                snapshot = metadata->native_snapshot;
                native = snapshot.get();
                anchor = source;
                break;
            }
        }
    }
    if (native == nullptr || native->producer != producer) return false;
    if (validated_source) {
        if (!native_matches(object, *native, anchor, validated_source, &layer)) return false;
    } else if (!native_matches_for_export(object, snapshot, *anchor, layer)) return false;
    const auto event = std::find_if(native->layers.begin(), native->layers.end(),
        [&](const auto& value) { return native_program_frame_matches(value, layer, producer); });
    if (event == native->layers.end()) return false;
    // Both matching paths above have just verified this layer's roots, even
    // when the snapshot came from a different (metadata-bearing) anchor.
    output = event->excluded_producer_roots;
    return true;
}

bool native_support_excluded_roots(const PrintObject& object, const SupportLayer& layer,
    NativeSupportProducer producer, std::vector<const ExtrusionEntity*>& output)
{
    return native_support_excluded_roots_impl(object, layer, producer, output);
}

// Keep family-specific producer and consumer entry points explicit. Sharing
// snapshot mechanics cannot turn an ordinary tag into organic authority, or
// let a normal-layer organic program borrow the 2D Strong/Hybrid tree proof.
static void record_native_support_dependencies(SupportLayer& layer, std::size_t first,
    std::size_t end, const Polygons& nominal_regions, bool interface_only, NativeSupportProducer producer)
{
    if (!layer.object() || layer.id() == 0 || first == end) return;
    std::uint64_t config = 0;
    if (!configuration_contract(*layer.object(), producer, config)) return;
    auto& slot = metadata_slot(layer, producer);
    if (!slot) {
        slot = std::make_unique<NativeSupportReceiverMetadata>();
        slot->producer = producer;
    }
    auto& metadata = *slot;
    if (metadata.producer != producer || metadata.capture_attempted ||
        metadata.native_snapshot || first > end || end > layer.support_fills.size() ||
        (metadata.producer_configuration_fingerprint && metadata.producer_configuration_fingerprint != config)) {
        metadata.generation_complete = false;
        return;
    }
    metadata.producer_configuration_fingerprint = config;
    NativeSupportDependencyDomain domain;
    domain.regions = union_ex(nominal_regions);
    domain.interface_only = interface_only;
    domain.roots.assign(layer.support_fills.entities.begin() + first, layer.support_fills.entities.begin() + end);
    metadata.dependency_domains.push_back(std::move(domain));
}

void record_ordinary_support_dependencies(SupportLayer& layer, std::size_t first,
    std::size_t end, const Polygons& nominal_regions, bool interface_only)
{ record_native_support_dependencies(layer, first, end, nominal_regions, interface_only, NativeSupportProducer::OrdinaryBase); }

void record_organic_support_dependencies(SupportLayer& layer, std::size_t first,
    std::size_t end, const Polygons& nominal_regions, bool interface_only)
{ record_native_support_dependencies(layer, first, end, nominal_regions, interface_only, NativeSupportProducer::OrganicTreeBase); }

static const NativeSupportDependencies* native_support_dependencies(const PrintObject& object,
    const SupportLayer& layer, std::uint64_t expected_generation, NativeSupportProducer producer,
    const NativeSupportNativeSnapshot* validated_source = nullptr, const SupportLayer* anchor = nullptr)
{
    const auto* metadata = metadata_for(layer, producer);
    if (!metadata || !metadata->native_snapshot ||
        (expected_generation && metadata->source_generation != expected_generation)) return nullptr;
    if (validated_source) {
        if (!native_matches(object, *metadata->native_snapshot, anchor, validated_source, &layer)) return nullptr;
    } else if (!native_matches_for_export(object, metadata->native_snapshot, layer, layer)) return nullptr;
    for (const auto& event : metadata->native_snapshot->layers)
        if (event.layer == &layer) return &event.dependencies;
    return nullptr;
}

const NativeSupportDependencies* ordinary_support_dependencies(const PrintObject& object,
    const SupportLayer& layer, std::uint64_t generation)
{ return native_support_dependencies(object, layer, generation, NativeSupportProducer::OrdinaryBase); }

const NativeSupportDependencies* organic_support_dependencies(const PrintObject& object,
    const SupportLayer& layer, std::uint64_t generation)
{ return native_support_dependencies(object, layer, generation, NativeSupportProducer::OrganicTreeBase); }

void record_ordinary_support_body_program(SupportLayer& layer, std::size_t first, std::size_t end)
{ record_native_support_body_program(layer, first, end, NativeSupportProducer::OrdinaryBase); }
bool capture_native_ordinary_support_programs(PrintObject& object)
{ return capture_native_support_programs(object, NativeSupportProducer::OrdinaryBase); }
const OrdinarySupportProgram* ordinary_support_program(const SupportLayer& layer, std::size_t id, std::uint64_t generation) noexcept
{ return native_support_program(layer, id, generation, NativeSupportProducer::OrdinaryBase); }
bool validate_ordinary_support_program(const PrintObject& object, const SupportLayer& layer,
    std::size_t id, std::uint64_t generation, std::uint64_t fingerprint)
{ return validate_native_support_program(object, layer, id, generation, fingerprint, NativeSupportProducer::OrdinaryBase); }
std::vector<const OrdinarySupportProgram*> collect_ordinary_support_receiver_programs(const PrintObject& object, const SupportLayer& layer)
{ return collect_native_support_receiver_programs(object, layer, NativeSupportProducer::OrdinaryBase); }

void record_organic_support_body_program(SupportLayer& layer, std::size_t first, std::size_t end,
                                        double minimum_section_area_mm2, TreeReceiverRejection organic_overhang_rejections)
{ record_native_support_body_program(layer, first, end, NativeSupportProducer::OrganicTreeBase,
    minimum_section_area_mm2, organic_overhang_rejections); }
void record_ordinary_support_transition_program(SupportLayer& layer, std::size_t first, std::size_t end)
{
    constexpr auto producer = NativeSupportProducer::OrdinaryBase;
    auto& slot = metadata_slot(layer, producer);
    if (!slot) slot = std::make_unique<NativeSupportReceiverMetadata>();
    auto& metadata = *slot;
    std::uint64_t config = 0;
    if (metadata.producer != producer || metadata.capture_attempted || metadata.native_snapshot ||
        first >= end || end > layer.support_fills.size() || layer.object() == nullptr ||
        layer.support_type != stInnerNormal || !configuration_contract(*layer.object(), producer, config) ||
        (metadata.producer_configuration_fingerprint != 0 && metadata.producer_configuration_fingerprint != config)) {
        metadata.generation_complete = false;
        return;
    }
    std::unordered_set<const ExtrusionEntity*> unique(metadata.producer_roots.begin(), metadata.producer_roots.end());
    unique.insert(metadata.excluded_producer_roots.begin(), metadata.excluded_producer_roots.end());
    unique.insert(metadata.ordinary_transition_roots.begin(), metadata.ordinary_transition_roots.end());
    std::vector<const ExtrusionEntity*> bodies, transitions;
    for (std::size_t index = first; index < end; ++index) {
        const auto* root = layer.support_fills.entities[index];
        const auto source = layer.support_fills.support_flush_source(index);
        if (root == nullptr || !unique.insert(root).second ||
            (source != SupportFlushPathSource::BodyShell && source != SupportFlushPathSource::BaseInterface) ||
            (source == SupportFlushPathSource::BodyShell && !native_leaves(*root, layer.print_z)) ||
            (source == SupportFlushPathSource::BaseInterface && root->role() != erSupportTransition)) {
            metadata.generation_complete = false;
            return;
        }
        (source == SupportFlushPathSource::BodyShell ? bodies : transitions).push_back(root);
    }
    if (bodies.empty() || transitions.empty()) {
        metadata.generation_complete = false;
        return;
    }
    // Publish the entire partition atomically. Source tags alone cannot create it.
    metadata.producer_configuration_fingerprint = config;
    metadata.producer_roots.insert(metadata.producer_roots.end(), bodies.begin(), bodies.end());
    metadata.ordinary_transition_roots.insert(metadata.ordinary_transition_roots.end(), transitions.begin(), transitions.end());
}

static void record_native_support_guard_roots(SupportLayer& layer, std::size_t first, std::size_t end,
                                              NativeSupportProducer producer, bool repair_protected)
{
    if (!known_producer(producer)) return;
    auto& slot = metadata_slot(layer, producer);
    if (!slot) {
        slot = std::make_unique<NativeSupportReceiverMetadata>();
        slot->producer = producer;
    }
    auto& metadata = *slot;
    std::uint64_t config = 0;
    if (metadata.producer != producer || metadata.capture_attempted || metadata.native_snapshot ||
        first >= end || end > layer.support_fills.size() || layer.object() == nullptr ||
        layer.support_type != stInnerNormal || !configuration_contract(*layer.object(), producer, config) ||
        (repair_protected && (producer != NativeSupportProducer::OrganicTreeBase ||
                              !layer.object()->config().tree_support_organic_validate_repair.value))) {
        metadata.generation_complete = false;
        return;
    }
    if (metadata.producer_configuration_fingerprint == 0) metadata.producer_configuration_fingerprint = config;
    if (metadata.producer_configuration_fingerprint != config) {
        metadata.generation_complete = false;
        return;
    }
    std::unordered_set<const ExtrusionEntity*> unique(metadata.producer_roots.begin(), metadata.producer_roots.end());
    unique.insert(metadata.excluded_producer_roots.begin(), metadata.excluded_producer_roots.end());
    unique.insert(metadata.repair_protected_roots.begin(), metadata.repair_protected_roots.end());
    unique.insert(metadata.ordinary_transition_roots.begin(), metadata.ordinary_transition_roots.end());
    for (std::size_t index = first; index < end; ++index) {
        const auto* root = layer.support_fills.entities[index];
        const auto source = layer.support_fills.support_flush_source(index);
        if (root == nullptr || !unique.insert(root).second ||
            (repair_protected && source != SupportFlushPathSource::OrganicContour && source != SupportFlushPathSource::TreeRepair)) {
            metadata.generation_complete = false;
            return;
        }
        (repair_protected ? metadata.repair_protected_roots : metadata.excluded_producer_roots).push_back(root);
    }
}
void record_ordinary_support_excluded_roots(SupportLayer& layer, std::size_t first, std::size_t end)
{ record_native_support_guard_roots(layer, first, end, NativeSupportProducer::OrdinaryBase, false); }
void record_organic_support_excluded_roots(SupportLayer& layer, std::size_t first, std::size_t end)
{ record_native_support_guard_roots(layer, first, end, NativeSupportProducer::OrganicTreeBase, false); }
void record_organic_support_repair_roots(SupportLayer& layer, std::size_t first, std::size_t end)
{ record_native_support_guard_roots(layer, first, end, NativeSupportProducer::OrganicTreeBase, true); }
bool capture_native_organic_support_programs(PrintObject& object)
{ return capture_native_support_programs(object, NativeSupportProducer::OrganicTreeBase); }
const OrganicSupportProgram* organic_support_program(const SupportLayer& layer, std::size_t id, std::uint64_t generation) noexcept
{ return native_support_program(layer, id, generation, NativeSupportProducer::OrganicTreeBase); }
bool validate_organic_support_program(const PrintObject& object, const SupportLayer& layer,
    std::size_t id, std::uint64_t generation, std::uint64_t fingerprint)
{ return validate_native_support_program(object, layer, id, generation, fingerprint, NativeSupportProducer::OrganicTreeBase); }
std::shared_ptr<const NativeSupportNativeSnapshot> detail::validate_organic_source_view_for_scope(
    const PrintObject& object, const SupportLayer& anchor)
{
    const auto& layers = object.support_layers();
    if (std::find(layers.begin(), layers.end(), &anchor) == layers.end()) return {};
    for (const auto* layer : layers) {
        if (!layer) return {};
        const auto* metadata = metadata_for(*layer, NativeSupportProducer::OrganicTreeBase);
        if (!metadata) continue;
        const auto native = metadata->native_snapshot;
        return native && native_matches(object, *native, &anchor) ? native : nullptr;
    }
    return {};
}

bool detail::organic_source_current_layer_valid_for_scope(const PrintObject& object,
    const SupportLayer& layer, const NativeSupportNativeSnapshot& source, const SupportLayer& anchor)
{
    return source.producer == NativeSupportProducer::OrganicTreeBase &&
        native_matches(object, source, &anchor, &source, &layer);
}

bool detail::validate_organic_support_program_scoped(const PrintObject& object, const SupportLayer& layer,
    std::size_t id, std::uint64_t generation, std::uint64_t fingerprint,
    const detail::NativeTreeValidationScope* scope)
{
    const NativeSupportNativeSnapshot* validated = nullptr;
    const SupportLayer* anchor = nullptr;
    if (scope && !native_tree_scoped_organic_source(object, layer, scope, validated, anchor)) return false;
    if (!validated) return validate_organic_support_program(object, layer, id, generation, fingerprint);
    return validate_native_support_program_impl(object, layer, id, generation, fingerprint,
        NativeSupportProducer::OrganicTreeBase, validated, anchor);
}

std::vector<const NativeSupportProgram*> detail::collect_organic_support_receiver_programs_scoped(
    const PrintObject& object, const SupportLayer& layer, const NativeTreeValidationScope* scope)
{
    const NativeSupportNativeSnapshot* validated = nullptr;
    const SupportLayer* anchor = nullptr;
    if (scope && !native_tree_scoped_organic_source(object, layer, scope, validated, anchor)) return {};
    return collect_native_support_receiver_programs_impl(object, layer,
        NativeSupportProducer::OrganicTreeBase, validated, anchor);
}

const NativeSupportDependencies* detail::organic_support_dependencies_scoped(const PrintObject& object,
    const SupportLayer& layer, const NativeTreeValidationScope* scope)
{
    const NativeSupportNativeSnapshot* validated = nullptr;
    const SupportLayer* anchor = nullptr;
    if (scope && !native_tree_scoped_organic_source(object, layer, scope, validated, anchor)) return nullptr;
    return native_support_dependencies(object, layer, 0, NativeSupportProducer::OrganicTreeBase, validated, anchor);
}

bool detail::organic_support_excluded_roots_scoped(const PrintObject& object, const SupportLayer& layer,
    std::vector<const ExtrusionEntity*>& output, const NativeTreeValidationScope* scope)
{
    const NativeSupportNativeSnapshot* validated = nullptr;
    const SupportLayer* anchor = nullptr;
    if (scope && !native_tree_scoped_organic_source(object, layer, scope, validated, anchor)) return false;
    if (!validated) return organic_support_excluded_roots(object, layer, output);
    return native_support_excluded_roots_impl(object, layer, NativeSupportProducer::OrganicTreeBase,
        output, validated, anchor);
}

std::vector<const OrganicSupportProgram*> collect_organic_support_receiver_programs(const PrintObject& object, const SupportLayer& layer)
{ return collect_native_support_receiver_programs(object, layer, NativeSupportProducer::OrganicTreeBase); }

bool organic_support_excluded_roots(const PrintObject& object, const SupportLayer& layer,
    std::vector<const ExtrusionEntity*>& output)
{ return native_support_excluded_roots(object, layer, NativeSupportProducer::OrganicTreeBase, output); }

namespace {

struct TreeProgramHash {
    std::uint64_t value = 1469598103934665603ULL;
    template<class T> void add(const T& item) {
        const auto* bytes = reinterpret_cast<const unsigned char*>(&item);
        for (std::size_t i = 0; i < sizeof(T); ++i) { value ^= bytes[i]; value *= 1099511628211ULL; }
    }
};

bool tree_program_positive(double v) { return std::isfinite(v) && v > 0.; }

bool program_owns_region(const TreeReceiverProgram& program, std::size_t region)
{
    return program.region_indices.empty() ? program.region_index == region :
        std::find(program.region_indices.begin(), program.region_indices.end(), region) != program.region_indices.end();
}

bool program_style_supported(SupportMaterialStyle style, TreeProgramAdmission admission) noexcept
{
    return style == smsTreeStrong || style == smsTreeHybrid ||
        ((style == smsTreeSlim || style == smsTreeOrganic) &&
         admission == TreeProgramAdmission::NativeResearch);
}

bool program_layer_supported(const SupportLayer& layer) noexcept
{
    return layer.tree_receiver_metadata &&
        layer.support_type == (layer.tree_receiver_metadata->resolved_style == smsTreeOrganic ? stInnerNormal : stInnerTree);
}

void trace_foundation(const SupportLayer& layer, const TreeReceiverProgram& program, const TreeProgramRoot& member,
    const ExtrusionPath& path, double bottom, const Polygons& query, const ExPolygons& actual, const ExPolygons& difference)
{
    const char* enabled = std::getenv("SLIC3R_TREE_PROGRAM_TRACE");
    if (enabled == nullptr || enabled[0] != '1') return;
    double area = 0.;
    for (const auto& item : difference) area += std::abs(item.area());
    const auto query_box = get_extents(query);
    const auto lower_box = get_extents(actual);
    const auto difference_box = get_extents(difference);
    std::ostringstream line;
    line << std::setprecision(17) << "[TREE_FOUNDATION_TRACE] z=" << layer.print_z << " bottom=" << bottom
         << " program=" << program.program_id << " root=" << member.root_index << " source=" << int(member.source)
         << " width=" << path.width << " height=" << path.height << " points=" << path.polyline.points.size()
         << " diff_mm2=" << area * SCALING_FACTOR * SCALING_FACTOR
         << " query_box=" << query_box.min.x() << ',' << query_box.min.y() << ',' << query_box.max.x() << ',' << query_box.max.y()
         << " lower_box=" << lower_box.min.x() << ',' << lower_box.min.y() << ',' << lower_box.max.x() << ',' << lower_box.max.y()
         << " diff_box=" << difference_box.min.x() << ',' << difference_box.min.y() << ',' << difference_box.max.x() << ',' << difference_box.max.y()
         << " first=" << path.polyline.points.front().x() << ',' << path.polyline.points.front().y()
         << " last=" << path.polyline.points.back().x() << ',' << path.polyline.points.back().y() << '\n';
    std::cerr << line.str();
}

// Ordered collections are accepted only as COMPLETE roots. Every terminal is
// checked: a positive sibling must not hide a protected, empty or no-E child.
bool program_leaves(const ExtrusionEntity& entity, std::vector<const ExtrusionPath*>& leaves,
                    bool allow_loops, unsigned depth = 0, bool allow_native_markers = false)
{
    if (depth > 128 || tree_support_entity_fingerprint(entity) == 0)
        return false;
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity)) {
        if (path->role() != erSupportMaterial || (!allow_native_markers && path->overhang_degree != 0.)) return false;
        const double fence = double(std::numeric_limits<coord_t>::max()) / 4.;
        if (scale_(double(path->width)) >= fence) return false;
        for (const auto& point : path->polyline.points)
            if (std::abs(double(point.x())) >= fence || std::abs(double(point.y())) >= fence) return false;
        leaves.push_back(path);
        return true;
    }
    if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity)) {
        if (multi->paths.empty()) return false;
        for (const ExtrusionPath& path : multi->paths)
            if (!program_leaves(path, leaves, false, depth + 1, allow_native_markers)) return false;
        return true;
    }
    if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity)) {
        if (!allow_loops || loop->paths.empty()) return false;
        if (allow_native_markers) {
            // Research preserves a COMPLETE continuous closed native Loop,
            // including all its leaf paths. Native seam clipping/output and
            // capacity already support this aggregate; never split it into
            // independently reservable walls or infer an unrecorded join.
            if (loop->paths.front().first_point() != loop->paths.back().last_point()) return false;
            for (std::size_t i = 1; i < loop->paths.size(); ++i)
                if (loop->paths[i - 1].last_point() != loop->paths[i].first_point()) return false;
            for (const auto& path : loop->paths)
                if (!program_leaves(path, leaves, false, depth + 1, true)) return false;
            return true;
        }
        // Keep the original strict one-leaf seam/terminal contract unchanged.
        if (loop->paths.size() != 1 || loop->paths.front().polyline.points.size() < 4 ||
            loop->paths.front().polyline.points.front() != loop->paths.front().polyline.points.back()) return false;
        return program_leaves(loop->paths.front(), leaves, false, depth + 1);
    }
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        if (collection->empty()) return false;
        for (const ExtrusionEntity* child : collection->entities)
            if (child == nullptr || !program_leaves(*child, leaves, allow_loops, depth + 1, allow_native_markers)) return false;
        return true;
    }
    return false;
}

// Obstacle roles must not be confused with executable receiver roles. An
// interface, transition, ironing path or marked native bead still occupies
// space even though it can never join a TreeProgram. Inspect each conventional
// terminal of complete roots, including compound Loops and ordered/mixed
// collections. The public caller first validates their full typed fingerprint,
// so invalid fitted/3D/sloped/no-E motion cannot borrow an old mirror envelope.
bool append_query_footprints(const std::vector<const ExtrusionPath*>& leaves, Polygons& footprint)
{
    Polygons result;
    for (const auto* path : leaves) {
        const bool closed = path->polyline.points.size() >= 2 && path->polyline.points.front() == path->polyline.points.back();
        auto polygons = receiver_motion_footprint(*path, scale_(double(path->width) * .5), MotionFootprintBound::Outer,
            closed ? ClipperLib::etClosedLine : ClipperLib::etOpenSquare);
        if (polygons.empty()) return false;
        result.insert(result.end(), polygons.begin(), polygons.end());
    }
    footprint.insert(footprint.end(), result.begin(), result.end());
    return !result.empty();
}

double seam_setting(const PrintObject& object)
{
    double maximum = object.print()->default_region_config().seam_gap.value;
    if (!std::isfinite(maximum) || maximum < 0.) return -1.;
    // Normal support applies ObjectConfig without selecting its own RegionConfig.
    // Its seam setting may therefore be inherited from ANY previously printed
    // model region on this Print, including a different object. A zero-gap
    // setting on this tree alone cannot prove a closed lower Loop was deposited
    // without clipping. Do not change normal export: conservatively exclude
    // lower Loops whenever any reachable region could request a positive gap.
    for (const auto* source : object.print()->objects())
        for (const auto& region : source->all_regions()) {
            const double value = region.get().config().seam_gap.value;
            if (!std::isfinite(value) || value < 0.) return -1.;
            maximum = std::max(maximum, value);
        }
    // Only the zero/nonzero distinction is used. A percentage is not converted
    // with a guessed nozzle diameter: every positive setting protects Loops.
    return maximum;
}

// Lower Loop seam location is chosen during export. With a positive clip gap
// its closed mirror polyline is NOT proof of deposited material everywhere.
// Exclude that Loop; other fixed open paths may still cover the entire query.
bool lower_footprints(const ExtrusionEntity& entity, double seam,
                      Polygons& polygons, unsigned depth = 0, bool native_markers = false)
{
    if (depth > 128) return false;
    if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity)) {
        if (seam > 0.) return true;
        std::vector<const ExtrusionPath*> leaves;
        if (!program_leaves(*loop, leaves, true, 0, native_markers)) return false;
        for (const auto* path : leaves) {
            // A zero-gap Loop includes its closing joint. etClosedLine creates
            // the swept BAND, unlike offset(Polygon), which would fill a trunk.
            const auto footprint = receiver_motion_footprint(*path, scale_(double(path->width) * .5),
                MotionFootprintBound::Inner,
                path->first_point() == path->last_point() ? ClipperLib::etClosedLine : ClipperLib::etOpenButt);
            polygons.insert(polygons.end(), footprint.begin(), footprint.end());
        }
        return true;
    }
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        if (collection->empty()) return false;
        for (const auto* child : collection->entities)
            if (child == nullptr || !lower_footprints(*child, seam, polygons, depth + 1, native_markers)) return false;
        return true;
    }
    std::vector<const ExtrusionPath*> leaves;
    if (!program_leaves(entity, leaves, false, 0, native_markers)) return false;
    for (const auto* path : leaves) {
        const bool closed = path->polyline.points.size() >= 2 && path->polyline.points.front() == path->polyline.points.back();
        const auto footprint = receiver_motion_footprint(*path, scale_(double(path->width) * .5),
            MotionFootprintBound::Inner, closed ? ClipperLib::etClosedLine : ClipperLib::etOpenButt);
        polygons.insert(polygons.end(), footprint.begin(), footprint.end());
    }
    return true;
}

bool actual_source(const SupportLayer& layer, SupportFlushPathSource source)
{
    if (!layer.tree_receiver_metadata) return false;
    const auto shell = layer.tree_receiver_metadata->resolved_style == smsTreeOrganic ?
        SupportFlushPathSource::OrganicContour : SupportFlushPathSource::TreeBranchShell;
    return source == shell || source == SupportFlushPathSource::TreeBodyInfill ||
        source == SupportFlushPathSource::FirstLayerFlange;
}

FoundationResult prove_foundation(const PrintObject& object, const SupportLayer& current,
    const TreeReceiverProgram& program, std::vector<TreeProgramFoundationRoot>* used,
    std::vector<TreeProgramNativeRootProof>* inherited = nullptr)
{
    if (!current.tree_receiver_metadata || tree_source_owner(object, current) == nullptr)
        return FoundationResult::UnsupportedGeometry;
    const std::vector<const SupportLayer*> layers(object.support_layers().begin(), object.support_layers().end());
    const auto current_it = std::find(layers.begin(), layers.end(), &current);
    if (current_it == layers.end()) return FoundationResult::UnsupportedGeometry;
    if (current_it == layers.begin() || current.id() == 0) return FoundationResult::VerticalGap;
    const double seam = seam_setting(object);
    if (seam < 0.) return FoundationResult::UnsupportedGeometry;

    std::unordered_set<const ExtrusionEntity*> recorded;
    for (const auto& member : program.members) {
        std::vector<const ExtrusionPath*> leaves;
        if (member.root_index >= current.support_fills.size() || member.entity == nullptr ||
            current.support_fills.entities[member.root_index] != member.entity || !program_leaves(*member.entity, leaves, true))
            return FoundationResult::UnsupportedGeometry;
        bool requires_actual = member.source == SupportFlushPathSource::TreeBranchShell;
        bool native_wall = requires_actual;
        double reference_spacing = 0.;
        for (const auto& record : current.tree_receiver_metadata->generated_entities)
            if (record.entity == member.entity && program_owns_region(program, record.region_index)) {
                reference_spacing = record.reference_spacing;
            }
        if (!tree_program_positive(reference_spacing)) return FoundationResult::UnsupportedGeometry;
        const float nominal_radius = float(scale_(reference_spacing * .5));
        if (!tree_program_positive(nominal_radius) || double(nominal_radius) >= double(std::numeric_limits<coord_t>::max()))
            return FoundationResult::UnsupportedGeometry;
        for (const auto* path : leaves) {
            const double bottom = current.print_z - double(path->height);
            if (!std::isfinite(bottom) || bottom <= EPSILON) return FoundationResult::VerticalGap;
            const auto first = std::lower_bound(layers.begin(), current_it, bottom - EPSILON,
                [](const SupportLayer* layer, double z) { return layer->print_z < z; });
            bool touching = false, available = false, native_supported = false;
            Polygons actual;
            ExPolygons nominal;
            for (auto it = first; it != current_it && (*it)->print_z <= bottom + EPSILON; ++it) {
                const SupportLayer* lower = *it;
                touching = true;
                if (lower->print_z >= current.print_z || !program_layer_supported(*lower) ||
                    !lower->tree_receiver_metadata->finalized)
                    continue;
                const auto& lower_meta = *lower->tree_receiver_metadata;
                // An unchanged native shell may inherit its original small
                // overhang and seam policy. This is a separate typed contract:
                // it grants no deposited area and cannot support added infill.
                const bool inherited_here = native_wall && native_tree_wall_continuity(
                    object, current, member, *lower, nullptr);
                native_supported = native_supported || inherited_here;
                if (inherited_here && inherited != nullptr &&
                    std::none_of(inherited->begin(), inherited->end(), [&](const TreeProgramNativeRootProof& proof) {
                        return proof.root_index == member.root_index && proof.lower_layer == lower;
                    }))
                    inherited->push_back({member.root_index, lower});
                for (std::size_t index = 0; index < lower->support_fills.size(); ++index) {
                    const auto* entity = lower->support_fills.entities[index];
                    if (entity == nullptr || !actual_source(*lower, lower->support_fills.support_flush_source(index))) continue;
                    const auto fp = tree_support_entity_fingerprint(*entity);
                    if (fp == 0) return FoundationResult::UnsupportedGeometry;
                    available = true;
                    if (requires_actual && !inherited_here && !lower_footprints(*entity, seam, actual))
                        return FoundationResult::UnsupportedGeometry;
                    if (used != nullptr && recorded.insert(entity).second)
                        used->push_back({lower, index, fp, lower_meta.source_generation, lower_meta.protection_seal});
                }
                if (!requires_actual)
                    for (const auto& region : lower_meta.regions)
                        if (region.kind == TreeReceiverRegionKind::Base && region.has_generated_structure &&
                            !region.structure_record_indices.empty())
                            nominal.push_back(region.nominal_region);
            }
            if (!touching) return FoundationResult::VerticalGap;
            if (!available) return FoundationResult::MissingLayer;
            if (native_supported) continue;
            // Native sparse infill retains its established nominal continuity
            // contract. Uncertified walls require actual full-width deposited
            // coverage. A failed or absent
            // native receipt can never turn a nominal hollow body into plastic.
            const float radius = requires_actual ? float(scale_(double(path->width) * .5)) : float(coord_t(nominal_radius));
            // Query the COMPLETE upper bead, including open end caps. Lower
            // open supply stays butt-clipped, so no foundation is inflated to
            // pass. A closed zero-gap motion uses its real closing joint.
            const bool closed = path->polyline.points.size() >= 2 && path->polyline.points.front() == path->polyline.points.back();
            const auto footprint = receiver_motion_footprint(*path, radius, MotionFootprintBound::Outer,
                requires_actual ? (closed ? ClipperLib::etClosedLine : ClipperLib::etOpenSquare) : DefaultEndType);
            if (footprint.empty()) return FoundationResult::UnsupportedGeometry;
            if (requires_actual) {
                const auto coverage = union_ex(actual);
                const auto difference = diff_ex(footprint, coverage);
                if (coverage.empty() || !difference.empty()) {
                    trace_foundation(current, program, member, *path, bottom, footprint, coverage, difference);
                    return FoundationResult::OutsideRegion;
                }
            } else if (nominal.empty() || !diff(footprint, nominal).empty()) {
                return FoundationResult::OutsideRegion;
            }
        }
    }
    return FoundationResult::Supported;
}

std::uint64_t tree_program_fingerprint(const SupportLayer& layer, const TreeReceiverProgram& program,
    const detail::NativeTreeValidationScope* native_scope = nullptr)
{
    if (!layer.tree_receiver_metadata || program.region_index >= layer.tree_receiver_metadata->regions.size() ||
        program.region_index >= layer.tree_receiver_metadata->protection_proofs.size()) return 0;
    const auto& metadata = *layer.tree_receiver_metadata;
    const auto& region = metadata.regions[program.region_index];
    TreeProgramHash hash;
    hash.add(metadata.protection_seal); hash.add(program.program_id); hash.add(program.region_index);
    hash.add(program.region_indices.size());
    for (const auto index : program.region_indices) {
        if (index >= metadata.regions.size() || index >= metadata.protection_proofs.size()) return 0;
        const auto& component = metadata.regions[index];
        hash.add(index); hash.add(component.geometry_fingerprint);
        hash.add(component.program_generation_complete); hash.add(component.native_infill_generation_complete);
        hash.add(component.program_obligations); hash.add(metadata.protection_proofs[index].geometry_fingerprint);
    }
    hash.add(program.source_generation); hash.add(region.geometry_fingerprint);
    hash.add(region.program_generation_complete); hash.add(region.native_infill_generation_complete);
    hash.add(region.program_obligations); hash.add(program.raw_obligations);
    hash.add(program.admission); hash.add(program.obligations); hash.add(program.cooling_status);
    hash.add(program.foundation_proven); hash.add(program.foundation_result);
    hash.add(program.foundation_seam_gap); hash.add(program.members.size());
    if (program.obligations != tree_program_effective_rejections(program)) return 0;
    std::vector<TreeProgramNativeRootProof> research_proofs;
    if (tree_program_uses_native_receipt(program.admission)) {
        if (layer.object() == nullptr || !program.foundation_proven ||
            program.foundation_result != int(FoundationResult::Supported) || !program.foundation_roots.empty() ||
            (native_scope != nullptr ?
                detail::native_tree_program_continuity_scoped(*layer.object(), layer, program, native_scope, nullptr, &research_proofs) :
                native_tree_program_continuity(*layer.object(), layer, program, nullptr, &research_proofs)) != FoundationResult::Supported ||
            research_proofs.size() != program.native_continuity_proofs.size()) return 0;
    } else if (program.admission != TreeProgramAdmission::StrictGeometry) return 0;
    hash.add(program.native_continuity_proofs.size());
    for (std::size_t i = 0; i < program.native_continuity_proofs.size(); ++i) {
        const auto& proof = program.native_continuity_proofs[i];
        const auto member = std::find_if(program.members.begin(), program.members.end(),
            [&](const TreeProgramRoot& value) { return value.root_index == proof.root_index; });
        if (member == program.members.end()) return 0;
        if (tree_program_uses_native_receipt(program.admission)) {
            const auto& expected = research_proofs[i];
            if (proof.root_index != expected.root_index || proof.lower_layer != nullptr ||
                proof.native_layer != &layer || proof.native_layer != expected.native_layer) return 0;
        } else if (layer.object() == nullptr || proof.native_layer != nullptr || proof.lower_layer == nullptr ||
            !native_tree_wall_continuity(*layer.object(), layer, *member, *proof.lower_layer, nullptr)) return 0;
        hash.add(proof.root_index);
        hash.add(reinterpret_cast<std::uintptr_t>(proof.lower_layer));
        if (proof.lower_layer != nullptr) hash.add(proof.lower_layer->print_z);
        hash.add(reinterpret_cast<std::uintptr_t>(proof.native_layer));
        if (proof.native_layer != nullptr) hash.add(proof.native_layer->print_z);
    }
    for (const auto& member : program.members) {
        if (member.root_index >= layer.support_fills.size() || member.entity == nullptr ||
            layer.support_fills.entities[member.root_index] != member.entity) return 0;
        const auto fp = tree_support_entity_fingerprint(*member.entity);
        if (fp == 0 || fp != member.geometry_fingerprint ||
            layer.support_fills.support_flush_source(member.root_index) != member.source) return 0;
        hash.add(member.root_index); hash.add(reinterpret_cast<std::uintptr_t>(member.entity));
        hash.add(fp); hash.add(member.source);
    }
    hash.add(program.external_predecessors.size());
    for (const auto& predecessor : program.external_predecessors) {
        hash.add(predecessor.root_index); hash.add(predecessor.geometry_fingerprint);
    }
    hash.add(program.foundation_roots.size());
    std::unordered_set<const SupportLayer*> validated_lower_layers;
    for (const auto& root : program.foundation_roots) {
        if (root.layer == nullptr || root.root_index >= root.layer->support_fills.size() ||
            !root.layer->tree_receiver_metadata ||
            root.layer->tree_receiver_metadata->source_generation != root.source_generation ||
            root.layer->tree_receiver_metadata->protection_seal != root.source_seal ||
            (validated_lower_layers.insert(root.layer).second &&
                !validate_tree_protection_metadata(*root.layer, root.source_generation))) return 0;
        const auto* entity = root.layer->support_fills.entities[root.root_index];
        if (entity == nullptr || tree_support_entity_fingerprint(*entity) != root.geometry_fingerprint) return 0;
        hash.add(reinterpret_cast<std::uintptr_t>(root.layer)); hash.add(root.layer->print_z);
        hash.add(root.root_index); hash.add(root.geometry_fingerprint);
        hash.add(root.source_generation); hash.add(root.source_seal);
        hash.add(root.layer->support_fills.support_flush_source(root.root_index));
    }
    if (program.protection == nullptr || program.protection != &metadata.protection_proofs[program.region_index]) return 0;
    hash.add(program.protection->geometry_fingerprint);
    return hash.value;
}

bool complete_members(const SupportLayer& layer, const TreeReceiverProgram& program)
{
    const auto& metadata = *layer.tree_receiver_metadata;
    const bool organic = metadata.resolved_style == smsTreeOrganic;
    const auto shell_source = organic ? SupportFlushPathSource::OrganicContour : SupportFlushPathSource::TreeBranchShell;
    if (program.region_index >= metadata.regions.size() || program.members.empty() || layer.support_fills.no_sort)
        return false;
    std::vector<std::size_t> regions;
    if (organic) {
        for (std::size_t i = 0; i < metadata.regions.size(); ++i)
            if (metadata.regions[i].kind == TreeReceiverRegionKind::Base) regions.push_back(i);
        if (regions.empty() || program.region_indices != regions || program.region_index != regions.front()) return false;
    } else {
        if (!program.region_indices.empty()) return false;
        regions.push_back(program.region_index);
    }
    for (std::size_t i = 0; i < regions.size(); ++i) {
        const auto& region = metadata.regions[regions[i]];
        if (!region.program_generation_complete || !region.native_infill_generation_complete ||
            region.kind != TreeReceiverRegionKind::Base) return false;
        // Independent component cores may touch, but cannot duplicate an area.
        for (std::size_t j = 0; organic && j < i; ++j)
            if (!intersection_ex(ExPolygons{region.nominal_region},
                ExPolygons{metadata.regions[regions[j]].nominal_region}).empty()) return false;
    }
    std::vector<std::size_t> expected;
    for (const auto& record : metadata.generated_entities)
        if (program_owns_region(program, record.region_index)) {
            if (!record.complete_region_mapping || record.entity == nullptr ||
                record.finalized_root_index >= layer.support_fills.size() ||
                layer.support_fills.entities[record.finalized_root_index] != record.entity ||
                (record.source != SupportFlushPathSource::TreeBodyInfill && record.source != shell_source) ||
                record.finalized_geometry_fingerprint == 0)
                return false;
            expected.push_back(record.finalized_root_index);
        }
    std::sort(expected.begin(), expected.end());
    if (expected.size() != program.members.size() || std::adjacent_find(expected.begin(), expected.end()) != expected.end()) return false;
    for (std::size_t i = 0; i < expected.size(); ++i) {
        if (program.members[i].root_index != expected[i]) return false;
        for (const auto& record : metadata.generated_entities)
            if (record.entity == program.members[i].entity &&
                !program_owns_region(program, record.region_index)) return false;
        std::vector<const ExtrusionPath*> leaves;
        if (!program_leaves(*program.members[i].entity, leaves,
                            program.members[i].source == shell_source, 0,
                            tree_program_uses_native_receipt(program.admission))) return false;
    }
    return true;
}

} // namespace

TreeReceiverRejection tree_program_effective_rejections(const TreeReceiverProgram& program) noexcept
{
    return tree_rejections_for_admission(program.raw_obligations, program.admission, program.cooling_status);
}

static void finalize_tree_receiver_programs_impl(SupportLayer& layer,
    const detail::NativeTreeValidationScope* native_scope)
{
    if (!layer.tree_receiver_metadata || !layer.tree_receiver_metadata->finalized) return;
    auto& metadata = *layer.tree_receiver_metadata;
    metadata.programs.clear();
    std::vector<std::size_t> cohort;
    if (metadata.resolved_style == smsTreeOrganic)
        for (std::size_t i = 0; i < metadata.regions.size(); ++i)
            if (metadata.regions[i].kind == TreeReceiverRegionKind::Base) cohort.push_back(i);
    for (std::size_t region_index = 0; region_index < metadata.regions.size(); ++region_index) {
        const auto& region = metadata.regions[region_index];
        if (region.kind != TreeReceiverRegionKind::Base || !region.program_generation_complete ||
            (!cohort.empty() && region_index != cohort.front())) continue;
        TreeReceiverProgram program;
        program.program_id = region_index + 1;
        program.region_index = region_index;
        program.raw_obligations = region.program_obligations;
        if (!tree_receiver_section_eligible(tree_receiver_section_area_mm2(region.nominal_region)))
            program.raw_obligations |= TreeReceiverRejection::SmallCrossSection;
        program.region_indices = cohort;
        program.source_generation = metadata.source_generation;
        double cooling_spacing = 0.;
        for (const auto index : cohort) {
            program.raw_obligations |= metadata.regions[index].program_obligations;
            if (!tree_receiver_section_eligible(tree_receiver_section_area_mm2(metadata.regions[index].nominal_region)))
                program.raw_obligations |= TreeReceiverRejection::SmallCrossSection;
        }
        if (native_tree_continuity_admission(layer) == TreeProgramAdmission::NativeResearch)
            program.admission = TreeProgramAdmission::NativeResearch;
        for (const auto& record : metadata.generated_entities)
            if (program_owns_region(program, record.region_index)) {
                // Preserve explicit facts. A shell's default dependency enum
                // alone is not an unknown rejection: complete native order is
                // its new protocol. Explicit Unknown/Structural facts remain.
                program.raw_obligations |= record.generation_rejections;
                cooling_spacing = std::max(cooling_spacing, record.reference_spacing);
                program.members.push_back({record.finalized_root_index, record.entity,
                    record.finalized_geometry_fingerprint, record.source});
            }
        std::sort(program.members.begin(), program.members.end(),
            [](const TreeProgramRoot& a, const TreeProgramRoot& b) { return a.root_index < b.root_index; });
        if (region_index < metadata.protection_proofs.size()) program.protection = &metadata.protection_proofs[region_index];
        if (!complete_members(layer, program)) program.raw_obligations |= TreeReceiverRejection::IdentityBinding;
        std::vector<const ExtrusionPath*> leaves;
        for (const auto& member : program.members)
            if (member.root_index >= layer.support_fills.size() || member.entity == nullptr ||
                layer.support_fills.entities[member.root_index] != member.entity ||
                !program_leaves(*member.entity, leaves, true, 0, tree_program_uses_native_receipt(program.admission)))
                program.raw_obligations |= TreeReceiverRejection::UnknownDependency;
        program.cooling_status = prove_tree_receiver_cooling(metadata.cooling_domain, leaves, cooling_spacing);
        if (program.cooling_status != TreeReceiverCoolingStatus::Clear)
            program.raw_obligations |= TreeReceiverRejection::CoolingObligation;
        if (layer.object() == nullptr ||
            !program_style_supported(SupportParameters::resolve_style(*layer.object()), program.admission))
            program.raw_obligations |= TreeReceiverRejection::UnsupportedStyle;
        program.obligations = tree_program_effective_rejections(program);
        if (layer.object() != nullptr && program.obligations == TreeReceiverRejection::None) {
            program.foundation_seam_gap = seam_setting(*layer.object());
            const auto result = tree_program_uses_native_receipt(program.admission) ?
                detail::native_tree_program_continuity_scoped(*layer.object(), layer, program, native_scope,
                    &program.foundation_roots, &program.native_continuity_proofs) :
                prove_foundation(*layer.object(), layer, program,
                    &program.foundation_roots, &program.native_continuity_proofs);
            program.foundation_result = int(result);
            program.foundation_proven = result == FoundationResult::Supported;
            if (tree_program_uses_native_receipt(program.admission) && !program.foundation_proven) {
                // A stale/missing native source cannot fall back to borrowing
                // physical exemptions as if this were a freshly strict source.
                program.raw_obligations |= TreeReceiverRejection::IdentityBinding;
                program.obligations = tree_program_effective_rejections(program);
            }
        }
        program.geometry_fingerprint = tree_program_fingerprint(layer, program, native_scope);
        metadata.programs.push_back(std::move(program));
    }
}

void finalize_tree_receiver_programs(SupportLayer& layer)
{
    // Independent callers always perform the complete source-stack check.
    const auto scope = layer.object() != nullptr &&
        native_tree_continuity_admission(layer) == TreeProgramAdmission::NativeResearch ?
        detail::make_native_tree_validation_scope(*layer.object(), layer) : nullptr;
    finalize_tree_receiver_programs_impl(layer, scope.get());
}

void detail::finalize_tree_receiver_programs_scoped(SupportLayer& layer,
    const detail::NativeTreeValidationScope* scope)
{
    finalize_tree_receiver_programs_impl(layer, scope);
}

const TreeReceiverProgram* tree_receiver_program(const SupportLayer& layer, std::size_t id, std::uint64_t generation) noexcept
{
    if (!layer.tree_receiver_metadata || !layer.tree_receiver_metadata->finalized) return nullptr;
    const auto& metadata = *layer.tree_receiver_metadata;
    if (generation != 0 && generation != metadata.source_generation) return nullptr;
    for (const auto& program : metadata.programs)
        if (program.program_id == id && program.source_generation == metadata.source_generation) return &program;
    return nullptr;
}

const TreeReceiverProgram* tree_receiver_program_for_region(const SupportLayer& layer, std::size_t region) noexcept
{
    if (!layer.tree_receiver_metadata || !layer.tree_receiver_metadata->finalized) return nullptr;
    const TreeReceiverProgram* found = nullptr;
    for (const auto& program : layer.tree_receiver_metadata->programs) if (program_owns_region(program, region)) {
        if (found != nullptr) return nullptr;
        found = &program;
    }
    return found;
}

bool tree_program_root_query_footprint(const ExtrusionEntity& entity, Polygons& footprint)
{
    std::vector<const ExtrusionPath*> leaves;
    if (!program_leaves(entity, leaves, true)) return false;
    return append_query_footprints(leaves, footprint);
}

FoundationResult evaluate_tree_program_foundation(const PrintObject& object, const SupportLayer& layer,
    const TreeReceiverProgram& program)
{
    if (!program_style_supported(SupportParameters::resolve_style(object), program.admission) ||
        program.obligations != tree_program_effective_rejections(program) ||
        program.obligations != TreeReceiverRejection::None) return FoundationResult::UnsupportedGeometry;
    if (tree_program_uses_native_receipt(program.admission))
        return native_tree_program_continuity(object, layer, program);
    return prove_foundation(object, layer, program, nullptr);
}

static bool validate_tree_receiver_program_impl(const PrintObject& object, const SupportLayer& layer, std::size_t id,
    std::uint64_t generation, std::uint64_t fingerprint, bool seal_valid,
    const detail::NativeTreeValidationScope* native_scope)
{
    const auto* program = tree_receiver_program(layer, id, generation);
    const auto style = SupportParameters::resolve_style(object);
    if (generation == 0 || fingerprint == 0 || program == nullptr || tree_source_owner(object, layer) == nullptr ||
        !program_layer_supported(layer) ||
        !is_tree(object.config().support_type.value) || object.config().support_filament.value != 0 ||
        object.config().tree_support_wall_count.value < 0 || object.config().tree_support_wall_count.value > 2 ||
        object.config().tree_support_wall_count_tree.value < 0 || object.config().tree_support_wall_count_tree.value > 2 ||
        !program_style_supported(style, program->admission) ||
        style != layer.tree_receiver_metadata->resolved_style ||
        program->obligations != tree_program_effective_rejections(*program) ||
        program->obligations != TreeReceiverRejection::None || !program->foundation_proven ||
        program->foundation_seam_gap != seam_setting(object) ||
        (!seal_valid && !validate_tree_protection_metadata(layer, generation)) || !complete_members(layer, *program) ||
        program->geometry_fingerprint != fingerprint || tree_program_fingerprint(layer, *program, native_scope) != fingerprint ||
        program->protection == nullptr || program->protection->source_generation != generation ||
        program->protection->geometry_fingerprint == 0)
        return false;
    if (std::any_of(program->members.begin(), program->members.end(), [&](const auto& member) {
            return !member.entity || !support_receiver_above_raft(*member.entity, layer, object);
        })) return false;
    // Reuse the identical component/hash/completeness validator as the old
    // interior protocol. Hollow programs need no invented TreeBody anchor.
    if (!validate_tree_region_protection(layer, program->region_index, generation,
        program->protection->geometry_fingerprint, true)) return false;
    for (const auto index : program->region_indices)
        if (index >= layer.tree_receiver_metadata->protection_proofs.size() ||
            !validate_tree_region_protection(layer, index, generation,
                layer.tree_receiver_metadata->protection_proofs[index].geometry_fingerprint, true)) return false;
    return true;
}

bool detail::validate_tree_receiver_program_scoped(const PrintObject& object, const SupportLayer& layer,
    std::size_t id, std::uint64_t generation, std::uint64_t fingerprint,
    bool seal_valid, const detail::NativeTreeValidationScope* scope)
{
    return validate_tree_receiver_program_impl(object, layer, id, generation, fingerprint, seal_valid, scope);
}

bool validate_tree_receiver_program(const PrintObject& object, const SupportLayer& layer, std::size_t id,
    std::uint64_t generation, std::uint64_t fingerprint, bool seal_valid)
{
    // The public API deliberately carries no reusable scope. Export and direct
    // validators must detect mutations ANYWHERE in the native source stack,
    // including another layer, on every independent invocation.
    return validate_tree_receiver_program_impl(object, layer, id, generation, fingerprint, seal_valid, nullptr);
}

std::vector<TreeReceiverProgram> collect_tree_receiver_programs(const PrintObject& object, const SupportLayer& layer,
    QualificationAudit& audit, bool seal_valid)
{
    std::vector<TreeReceiverProgram> result;
    if (!layer.tree_receiver_metadata || !layer.tree_receiver_metadata->finalized) {
        audit.record(QualificationReason::TreeMetadataMissing); return result;
    }
    if (!seal_valid && !validate_tree_protection_metadata(layer)) {
        audit.record(QualificationReason::TreeProtectionIdentity); return result;
    }
    const bool needs_native_scope = std::any_of(layer.tree_receiver_metadata->programs.begin(),
        layer.tree_receiver_metadata->programs.end(), [](const TreeReceiverProgram& program) {
            return tree_program_uses_native_receipt(program.admission) &&
                program.obligations == TreeReceiverRejection::None && program.foundation_proven;
        });
    const auto native_scope = needs_native_scope ? detail::make_native_tree_validation_scope(object, layer) : nullptr;
    // Source paths are immutable throughout this synchronous collection. This
    // capability expires at return; it is never stored with the returned recipe.
    for (const auto& program : layer.tree_receiver_metadata->programs) {
        QualificationReason reason = QualificationReason::Count;
        const auto flags = program.obligations;
        if (tree_receiver_has_rejection(flags, TreeReceiverRejection::IdentityBinding)) reason = QualificationReason::TreeIdentityBinding;
        else if (tree_receiver_has_rejection(flags, TreeReceiverRejection::SmallCrossSection)) reason = QualificationReason::TreeSmallCrossSection;
        else if (tree_receiver_has_rejection(flags, TreeReceiverRejection::InsufficientBearing)) reason = QualificationReason::TreeInsufficientBearing;
        else if (tree_receiver_has_rejection(flags, TreeReceiverRejection::CoolingObligation)) reason = QualificationReason::TreeCoolingObligation;
        else if (tree_receiver_has_rejection(flags, TreeReceiverRejection::StructuralObligation)) reason = QualificationReason::TreeStructuralObligation;
        else if (tree_receiver_has_rejection(flags, TreeReceiverRejection::OrderedDependency)) reason = QualificationReason::TreeOrderedDependency;
        else if (tree_receiver_has_rejection(flags, TreeReceiverRejection::UnknownDependency)) reason = QualificationReason::TreeUnknownDependency;
        else if (tree_receiver_has_rejection(flags, TreeReceiverRejection::UnsupportedStyle)) reason = QualificationReason::TreeStyle;
        else if (tree_receiver_has_rejection(flags, TreeReceiverRejection::UnsupportedPattern)) reason = QualificationReason::SupportImpureGroup;
        else if (!program.foundation_proven) reason = program.foundation_result == int(FoundationResult::VerticalGap) ?
            QualificationReason::TreeFoundationZContact : program.foundation_result == int(FoundationResult::MissingLayer) ?
            QualificationReason::TreeFoundationMissing : QualificationReason::TreeFoundationCoverage;
        else if (std::any_of(program.members.begin(), program.members.end(), [&](const auto& member) {
            return !member.entity || !support_receiver_above_raft(*member.entity, layer, object);
        })) reason = QualificationReason::SupportRaft;
        else if (tree_program_uses_native_receipt(program.admission) && !native_scope)
            reason = QualificationReason::TreeIdentityBinding;
        else if (!validate_tree_receiver_program_impl(object, layer, program.program_id, program.source_generation,
            program.geometry_fingerprint, true, native_scope.get())) reason = QualificationReason::TreeIdentityBinding;
        if (reason != QualificationReason::Count) audit.record(reason);
        else result.push_back(program);
    }
    return result;
}

namespace {

std::atomic<std::uint64_t> next_native_epoch{1};

struct TreeContinuityHash {
    std::uint64_t value = 1469598103934665603ULL;
    template<class T> void add(const T& item) {
        const auto* bytes = reinterpret_cast<const unsigned char*>(&item);
        for (std::size_t i = 0; i < sizeof(T); ++i) {
            value ^= bytes[i]; value *= 1099511628211ULL;
        }
    }
    void polygon(const ExPolygon& polygon) {
        add(polygon.contour.points.size());
        for (const auto& point : polygon.contour.points) { add(point.x()); add(point.y()); }
        add(polygon.holes.size());
        for (const auto& hole : polygon.holes) {
            add(hole.points.size());
            for (const auto& point : hole.points) { add(point.x()); add(point.y()); }
        }
    }
    void polygons(const ExPolygons& polygons) {
        add(polygons.size());
        for (const auto& polygon : polygons) this->polygon(polygon);
    }
};

bool tree_continuity_positive(double value) { return std::isfinite(value) && value > 0.; }

// Whole-program output uses the default region's explicit seam contract.
// Normal native support may inherit ANY model region. Requiring equal raw
// value AND percent mode avoids approving an inherited seam on the strength of
// a closed mirror polyline or a merely equal value in different units.
bool uniform_seam(const PrintObject& object, double& value, bool& percent)
{
    if (object.print() == nullptr) return false;
    const auto& seam = object.print()->default_region_config().seam_gap;
    if (!std::isfinite(seam.value) || seam.value < 0.) return false;
    value = seam.value; percent = seam.percent;
    for (const auto* source : object.print()->objects()) {
        if (source == nullptr) return false;
        for (const auto& region : source->all_regions()) {
            const auto& other = region.get().config().seam_gap;
            if (!std::isfinite(other.value) || other.value != value || other.percent != percent) return false;
        }
    }
    return true;
}

// Research does not confuse differing legal seam settings with missing native
// lineage. Freeze the COMPLETE reachable seam contract instead. The incoming
// program's explicit seam and worst-case clipping loss remain the exporter's
// capacity contract; this signature supplies no deposited footprint or E credit.
bool seam_contract_fingerprint(const PrintObject& object, std::uint64_t& value)
{
    if (object.print() == nullptr) return false;
    TreeContinuityHash hash;
    const auto append = [&](const ConfigOptionFloatOrPercent& seam) {
        if (!std::isfinite(seam.value) || seam.value < 0.) return false;
        hash.add(seam.value);
        hash.add(seam.percent);
        return true;
    };
    if (!append(object.print()->default_region_config().seam_gap)) return false;
    hash.add(object.print()->objects().size());
    for (const auto* source : object.print()->objects()) {
        if (source == nullptr) return false;
        hash.add(source->id().id);
        const auto regions = source->all_regions();
        hash.add(regions.size());
        for (const auto& region : regions)
            if (!append(region.get().config().seam_gap)) return false;
    }
    value = hash.value;
    return value != 0;
}

// Only generation facts are frozen. Final indices, protection seals, cached
// cooling verdicts and receiver epochs are intentionally excluded: they are
// recomputed for an immutable source and checked by their own validators.
std::uint64_t producer_facts(const SupportLayer& layer)
{
    TreeContinuityHash hash;
    hash.add(layer.tree_receiver_cooling_domain.complete);
    hash.polygons(layer.tree_receiver_cooling_domain.regions);
    if (!layer.tree_receiver_metadata) return hash.value;
    const auto& metadata = *layer.tree_receiver_metadata;
    hash.add(metadata.resolved_style);
    hash.add(metadata.cooling_domain.complete);
    hash.polygons(metadata.cooling_domain.regions);
    hash.add(metadata.regions.size());
    for (const auto& region : metadata.regions) {
        hash.polygon(region.nominal_region);
        hash.add(region.kind); hash.add(region.has_generated_structure);
        hash.add(region.program_generation_complete); hash.add(region.native_infill_generation_complete);
        hash.add(region.program_obligations);
    }
    return hash.value;
}

std::uint64_t record_facts(const TreeReceiverGeneratedEntity& record)
{
    TreeContinuityHash hash;
    hash.add(record.source); hash.add(record.region_index);
    hash.add(record.reference_spacing); hash.add(record.fill_pattern); hash.add(record.node_type);
    hash.add(record.dependency); hash.add(record.detachable);
    hash.add(record.generation_rejections); hash.add(record.complete_region_mapping);
    return hash.value;
}

using RootIndices = std::unordered_map<const ExtrusionEntity*, std::size_t>;

bool root_indices(const SupportLayer& layer, RootIndices& indices)
{
    for (std::size_t i = 0; i < layer.support_fills.size(); ++i)
        if (layer.support_fills.entities[i] == nullptr ||
            !indices.emplace(layer.support_fills.entities[i], i).second) return false;
    return true;
}

bool tree_continuity_frame_matches(const TreeNativeContinuity::Layer& native, const SupportLayer& layer)
{
    return native.id == layer.id() && native.interface_id == layer.interface_id() &&
        native.print_z == layer.print_z && native.slice_z == layer.slice_z && native.height == layer.height &&
        native.type == layer.support_type && native.has_metadata == bool(layer.tree_receiver_metadata) &&
        native.no_sort == layer.support_fills.no_sort;
}

bool stack_matches(const PrintObject& object, const SupportLayer& layer,
                   const TreeNativeContinuity& receipt, std::size_t& position)
{
    const auto* owner = tree_source_owner(object, layer);
    if (owner == nullptr || receipt.object != owner || receipt.object_id != owner->id().id || receipt.epoch == 0 ||
        !tree_generation_config_equal(owner->config(), receipt.configuration) ||
        owner->has_variable_layer_heights != receipt.variable_layer_heights) return false;
    const auto layers = object.support_layers();
    if (layers.size() != receipt.layers.size()) return false;
    bool found = false;
    for (std::size_t i = 0; i < layers.size(); ++i) {
        const auto* source = layers[i];
        if (source == nullptr || source->object() != owner || !tree_continuity_frame_matches(receipt.layers[i], *source)) return false;
        if (source->tree_receiver_metadata && source->tree_receiver_metadata->native_continuity.get() != &receipt) return false;
        if (source == &layer) { position = i; found = true; }
    }
    return found;
}

bool layer_matches(const TreeNativeContinuity& receipt, std::size_t index, const SupportLayer& layer)
{
    const auto& native = receipt.layers[index];
    const auto& roots = layer.support_fills.entities;
    if (!tree_continuity_frame_matches(native, layer) || native.roots.size() != roots.size() ||
        producer_facts(layer) != native.producer_facts) return false;
    const auto* metadata = layer.tree_receiver_metadata.get();
    bool original_slots = true;
    std::size_t begin = native.identity_begin;
    for (std::size_t i = 0; i < roots.size(); ++i) {
        const auto* root = roots[i];
        const std::size_t end = native.roots[i].identity_end;
        if (!root || end < begin || end > receipt.identity_bytes.size()) return false;
        if (end == begin) {
            if (tree_support_entity_fingerprint(*root) != native.roots[i].geometry) return false;
        } else if (!detail::matches_tree_root_identity(*root, receipt.identity_bytes.data() + begin, end - begin))
            return false;
        begin = end;
        if (metadata && metadata->finalized &&
            layer.support_fills.support_flush_source(i) != native.roots[i].source) return false;
        original_slots &= reinterpret_cast<std::uintptr_t>(root) == native.roots[i].slot;
    }
    // Capture proved the original slots distinct. A rebound clone must
    // establish uniqueness again, even when all geometry hashes still match.
    if (!original_slots) {
        RootIndices indices;
        if (!root_indices(layer, indices)) return false;
    }
    if (!metadata) return native.records.empty();
    if (metadata->generated_entities.size() != native.records.size()) return false;
    for (std::size_t i = 0; i < native.records.size(); ++i) {
        const auto& record = metadata->generated_entities[i];
        const auto& expected = native.records[i];
        if (expected.root >= roots.size() || roots[expected.root] != record.entity ||
            record_facts(record) != expected.facts) return false;
    }
    return true;
}

// Check the live data at both ends of a batch. Each layer reads only its
// own roots and receipt. Never propagate a thread-local batch to a worker.
bool stack_geometry_matches(const TreeNativeContinuity& receipt, const ConstSupportLayerPtrsAdaptor& layers)
{
    if (layers.size() != receipt.layers.size()) return false;
    if (layers.size() < 64 || !detail::TreeValidationBatchState::current) {
        for (std::size_t i = 0; i < layers.size(); ++i)
            if (!layer_matches(receipt, i, *layers[i])) return false;
        return true;
    }
    std::vector<unsigned char> checked(layers.size(), 0);
    // While waiting, the thread that owns the batch may only help with
    // these reads. Do not let unrelated work borrow its thread-local state.
    tbb::this_task_arena::isolate([&] {
        // Preserve the serial cancellation boundary. A partial scan could
        // otherwise be mistaken for changed geometry and refund a valid plan.
        tbb::task_group_context context(tbb::task_group_context::isolated);
        tbb::parallel_for(tbb::blocked_range<std::size_t>(0, layers.size(), 16),
            [&](const tbb::blocked_range<std::size_t>& range) {
                for (std::size_t i = range.begin(); i < range.end(); ++i)
                    checked[i] = layer_matches(receipt, i, *layers[i]);
            }, context);
    });
    return std::find(checked.begin(), checked.end(), 0) == checked.end();
}

bool normal_leaves(const ExtrusionEntity& root, std::vector<const ExtrusionPath*>& leaves,
                   bool allow_native_markers = false, unsigned depth = 0)
{
    if (depth > 128) return false;
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(&root)) {
        if (path->role() != erSupportMaterial || (!allow_native_markers && path->overhang_degree != 0.) ||
            !tree_continuity_positive(path->height) || !tree_continuity_positive(path->width) || !tree_continuity_positive(receiver_motion_volume(*path))) return false;
        leaves.push_back(path); return true;
    }
    if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&root)) {
        if (loop->paths.empty() || loop->paths.front().first_point() != loop->paths.back().last_point()) return false;
        for (std::size_t i = 1; i < loop->paths.size(); ++i)
            if (loop->paths[i - 1].last_point() != loop->paths[i].first_point()) return false;
        for (const auto& path : loop->paths) if (!normal_leaves(path, leaves, allow_native_markers, depth + 1)) return false;
        return true;
    }
    if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&root)) {
        if (multi->paths.empty()) return false;
        for (const auto& path : multi->paths) if (!normal_leaves(path, leaves, allow_native_markers, depth + 1)) return false;
        return true;
    }
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&root)) {
        if (collection->empty()) return false;
        for (const auto* child : collection->entities)
            if (child == nullptr || !normal_leaves(*child, leaves, allow_native_markers, depth + 1)) return false;
        return true;
    }
    return false;
}

} // namespace

bool capture_native_tree_continuity(PrintObject& object, TreeProgramAdmission admission)
{
    if (object.get_shared_support_object() != nullptr || object.support_layers().empty()) return false;
    // Organic owns a separate native snapshot. With no tree producer metadata,
    // this capture cannot publish a receipt and must not rehash that source.
    if (std::none_of(object.support_layers().begin(), object.support_layers().end(),
        [](const SupportLayer* layer) { return layer && layer->tree_receiver_metadata; })) return false;
    const bool organic = SupportParameters::resolve_style(object) == smsTreeOrganic;
    if (organic) {
        if (admission != TreeProgramAdmission::NativeResearch) return false;
        // The tree view records geometry evidence, never a substitute
        // for Organic's trusted native Base/excluded producer partition.
        std::vector<const ExtrusionEntity*> excluded;
        for (const auto* layer : object.support_layers()) {
            if (!layer || !organic_support_excluded_roots(object, *layer, excluded)) return false;
            const auto* metadata = metadata_for(*layer, NativeSupportProducer::OrganicTreeBase);
            if (metadata && (!metadata->native_snapshot || metadata->native_snapshot->admission != admission)) return false;
        }
    }
    auto receipt = std::make_shared<TreeNativeContinuity>();
    if (admission != TreeProgramAdmission::StrictGeometry && admission != TreeProgramAdmission::NativeResearch) return false;
    receipt->admission = admission;
    if (!seam_contract_fingerprint(object, receipt->seam_contract)) return false;
    if (admission == TreeProgramAdmission::StrictGeometry &&
        !uniform_seam(object, receipt->seam_value, receipt->seam_percent)) return false;
    receipt->object = &object;
    receipt->object_id = object.id().id;
    receipt->configuration = object.config();
    receipt->variable_layer_heights = object.has_variable_layer_heights;
    // Native research repeatedly checks complete stacks. Keep at most 8 MiB
    // per original object and stop recording at the first root that cannot fit.
    constexpr std::size_t identity_limit = 8u * 1024u * 1024u;
    bool capture_identity = admission == TreeProgramAdmission::NativeResearch;
    bool has_metadata = false;
    for (const auto* layer : object.support_layers()) {
        if (layer == nullptr || layer->object() != &object || !tree_continuity_positive(layer->print_z) ||
            !tree_continuity_positive(layer->height) || !std::isfinite(layer->slice_z)) return false;
        const auto* metadata = layer->tree_receiver_metadata.get();
        if (metadata != nullptr && metadata->native_continuity) return false;
        TreeNativeContinuity::Layer snapshot;
        snapshot.id = layer->id(); snapshot.interface_id = layer->interface_id();
        snapshot.print_z = layer->print_z; snapshot.slice_z = layer->slice_z; snapshot.height = layer->height;
        snapshot.type = layer->support_type; snapshot.has_metadata = metadata != nullptr;
        snapshot.no_sort = layer->support_fills.no_sort; snapshot.producer_facts = producer_facts(*layer);
        if (!receipt->layers.empty() && snapshot.print_z <= receipt->layers.back().print_z) return false;
        RootIndices indices;
        if (!root_indices(*layer, indices)) return false;
        auto& bytes = receipt->identity_bytes;
        snapshot.identity_begin = static_cast<std::uint32_t>(bytes.size());
        for (const auto* root : layer->support_fills.entities) {
            const auto begin = bytes.size();
            const auto fingerprint = capture_identity ?
                detail::capture_tree_root_identity(*root, bytes, identity_limit) : tree_support_entity_fingerprint(*root);
            if (fingerprint == 0) return false;
            capture_identity = bytes.size() > begin;
            snapshot.roots.push_back({fingerprint, reinterpret_cast<std::uintptr_t>(root), SupportFlushPathSource::Unknown,
                                      static_cast<std::uint32_t>(bytes.size())});
        }
        if (metadata != nullptr) {
            has_metadata = true;
            for (const auto& record : metadata->generated_entities) {
                const auto found = indices.find(record.entity);
                if (found == indices.end()) return false;
                snapshot.records.push_back({found->second, record_facts(record)});
                // The finalizer applies generation records in this same order.
                snapshot.roots[found->second].source = record.source;
            }
        }
        receipt->layers.push_back(std::move(snapshot));
    }
    if (!has_metadata) return false;
    if (receipt->identity_bytes.empty())
        std::vector<unsigned char>().swap(receipt->identity_bytes);
    receipt->epoch = next_native_epoch.fetch_add(1, std::memory_order_relaxed);
    if (receipt->epoch == 0) receipt->epoch = next_native_epoch.fetch_add(1, std::memory_order_relaxed);
    // All checks and allocations finish before the first metadata mutation.
    // Publishing one const shared receipt gives the entire native stack one
    // epoch. Re-finalization cannot rewrite its values.
    for (auto* layer : object.support_layers())
        if (layer->tree_receiver_metadata) layer->tree_receiver_metadata->native_continuity = receipt;
    return true;
}

bool native_tree_continuity_valid(const PrintObject& object, const SupportLayer& layer)
{
    if (tree_source_owner(object, layer) == nullptr || !layer.tree_receiver_metadata ||
        !layer.tree_receiver_metadata->native_continuity) return false;
    const auto& receipt = *layer.tree_receiver_metadata->native_continuity;
    std::uint64_t seam_contract = 0;
    if (!seam_contract_fingerprint(object, seam_contract) || seam_contract != receipt.seam_contract) return false;
    if (receipt.admission == TreeProgramAdmission::StrictGeometry) {
        double seam = 0.;
        bool percent = false;
        if (!uniform_seam(object, seam, percent) || seam != receipt.seam_value || percent != receipt.seam_percent) return false;
    } else if (receipt.admission != TreeProgramAdmission::NativeResearch) return false;
    std::size_t position = 0;
    return stack_matches(object, layer, receipt, position) && layer_matches(receipt, position, layer);
}

bool native_tree_continuity_stack_valid(const PrintObject& object, const SupportLayer& anchor)
{
    if (!anchor.tree_receiver_metadata || !anchor.tree_receiver_metadata->native_continuity) return false;
    const auto& receipt = *anchor.tree_receiver_metadata->native_continuity;
    return native_tree_continuity_valid(object, anchor) && stack_geometry_matches(receipt, object.support_layers());
}

bool native_tree_continuity_configuration_valid(const PrintObject& object, const SupportLayer& anchor)
{
    const auto* owner = tree_source_owner(object, anchor);
    if (owner == nullptr || !anchor.tree_receiver_metadata ||
        !anchor.tree_receiver_metadata->native_continuity) return false;
    const auto& receipt = *anchor.tree_receiver_metadata->native_continuity;
    if (receipt.object != owner || receipt.object_id != owner->id().id || receipt.epoch == 0 ||
        !tree_generation_config_equal(owner->config(), receipt.configuration) ||
        owner->has_variable_layer_heights != receipt.variable_layer_heights ||
        (receipt.admission != TreeProgramAdmission::StrictGeometry &&
         receipt.admission != TreeProgramAdmission::NativeResearch)) return false;
    std::uint64_t seam_contract = 0;
    return seam_contract_fingerprint(object, seam_contract) && seam_contract == receipt.seam_contract;
}

TreeProgramAdmission native_tree_continuity_admission(const SupportLayer& layer) noexcept
{
    return layer.tree_receiver_metadata && layer.tree_receiver_metadata->native_continuity ?
        layer.tree_receiver_metadata->native_continuity->admission : TreeProgramAdmission::StrictGeometry;
}

static bool native_member_continuity(const PrintObject& object, const SupportLayer& current,
    const TreeProgramRoot& member, const SupportLayer& lower, bool allow_interior,
    std::vector<TreeProgramFoundationRoot>* used)
{
    if ((member.source != SupportFlushPathSource::TreeBranchShell &&
         (!allow_interior || member.source != SupportFlushPathSource::TreeBodyInfill)) || member.entity == nullptr ||
        member.root_index >= current.support_fills.size() || current.support_fills.entities[member.root_index] != member.entity ||
        member.geometry_fingerprint == 0 || tree_support_entity_fingerprint(*member.entity) != member.geometry_fingerprint ||
        current.support_type != stInnerTree || lower.support_type != stInnerTree || lower.print_z >= current.print_z ||
        !native_tree_continuity_valid(object, current) || !native_tree_continuity_valid(object, lower) ||
        current.tree_receiver_metadata->native_continuity != lower.tree_receiver_metadata->native_continuity ||
        !lower.tree_receiver_metadata->finalized || lower.tree_receiver_metadata->source_generation == 0 ||
        lower.tree_receiver_metadata->protection_seal == 0) return false;
    const auto& metadata = *current.tree_receiver_metadata;
    bool native_wall = false;
    std::size_t owner = std::numeric_limits<std::size_t>::max();
    for (const auto& record : metadata.generated_entities)
        if (record.entity == member.entity) {
            if (record.source != member.source ||
                !record.complete_region_mapping || record.region_index >= metadata.regions.size() ||
                (owner != std::numeric_limits<std::size_t>::max() && owner != record.region_index)) return false;
            owner = record.region_index;
            const auto& region = metadata.regions[owner];
            if (region.kind != TreeReceiverRegionKind::Base || !region.program_generation_complete ||
                !region.native_infill_generation_complete || !region.has_generated_structure) return false;
            native_wall = true;
        }
    if (!native_wall) return false;
    std::vector<const ExtrusionPath*> leaves;
    if (!normal_leaves(*member.entity, leaves, allow_interior) || leaves.empty()) return false;
    for (const auto* path : leaves) {
        const double bottom = current.print_z - double(path->height);
        if (!std::isfinite(bottom) || bottom <= EPSILON || std::abs(lower.print_z - bottom) > EPSILON) return false;
    }
    // No lower polygon is unioned here. Bind real native source identities at
    // the touching event, then inherit ONLY the unchanged generator's existing
    // wall continuity/seam allowance. The strict foundation proof keeps
    // its separate swept-bead supply and cannot consume this receipt as area.
    const auto& lower_metadata = *lower.tree_receiver_metadata;
    std::vector<TreeProgramFoundationRoot> bound;
    std::unordered_set<const ExtrusionEntity*> seen;
    for (const auto& record : lower_metadata.generated_entities) {
        if (record.entity == nullptr || !record.complete_region_mapping ||
            record.region_index >= lower_metadata.regions.size()) continue;
        const auto& region = lower_metadata.regions[record.region_index];
        if (region.kind != TreeReceiverRegionKind::Base || !region.has_generated_structure ||
            (record.source != SupportFlushPathSource::TreeBranchShell &&
             record.source != SupportFlushPathSource::TreeBodyInfill &&
             record.source != SupportFlushPathSource::FirstLayerFlange)) continue;
        if (record.finalized_root_index >= lower.support_fills.size() ||
            lower.support_fills.entities[record.finalized_root_index] != record.entity ||
            lower.support_fills.support_flush_source(record.finalized_root_index) != record.source) return false;
        const auto fingerprint = tree_support_entity_fingerprint(*record.entity);
        if (fingerprint == 0 || fingerprint != record.finalized_geometry_fingerprint) return false;
        if (seen.insert(record.entity).second)
            bound.push_back({&lower, record.finalized_root_index, fingerprint,
                lower_metadata.source_generation, lower_metadata.protection_seal});
    }
    if (bound.empty()) return false;
    if (used != nullptr)
        for (const auto& root : bound)
            if (std::none_of(used->begin(), used->end(), [&](const TreeProgramFoundationRoot& existing) {
                return existing.layer == root.layer && existing.root_index == root.root_index;
            })) used->push_back(root);
    return true;
}

bool native_tree_wall_continuity(const PrintObject& object, const SupportLayer& current,
    const TreeProgramRoot& member, const SupportLayer& lower, std::vector<TreeProgramFoundationRoot>* used)
{
    // Preserve the earlier strict wall-only receipt API. A research receipt
    // with heterogeneous inherited seams must not leak into the strict foundation
    // module's deposited-area proof through this compatibility entry point.
    double seam = 0.;
    bool percent = false;
    if (!uniform_seam(object, seam, percent)) return false;
    return native_member_continuity(object, current, member, lower, false, used);
}

namespace detail {


static bool validate_native_stack_for_export(const PrintObject& object, const SupportLayer& anchor)
{
    const auto receipt = anchor.tree_receiver_metadata->native_continuity;
    auto* batch = TreeValidationBatchState::current;
    if (batch && batch->finished) batch = nullptr;
    if (batch && std::any_of(batch->sources.begin(), batch->sources.end(), [&](const auto& source) {
        return source.object == &object && source.receipt == receipt;
    })) return true;

    if (!stack_geometry_matches(*receipt, object.support_layers())) return false;
    if (batch) batch->sources.push_back({&object, &anchor, receipt});
    return true;
}

struct NativeTreeValidationScope {
    enum class SourceKind { Tree, Organic };
    SourceKind source_kind = SourceKind::Tree;
    struct Binding {
        const SupportLayer* layer = nullptr;
        const TreeSupportReceiverMetadata* metadata = nullptr;
        std::uint64_t generation = 0, protection_seal = 0;
        SupportMaterialStyle style = smsDefault;
        const NativeSupportReceiverMetadata* organic_metadata = nullptr;
        std::uint64_t organic_generation = 0, organic_configuration = 0, organic_islands = 0;
        std::shared_ptr<const std::vector<NativeSupportDependencyDomain>> organic_dependencies;
        std::vector<const ExtrusionEntity*> organic_repair_roots;
        double organic_minimum_section_area_mm2 = 0.;
        TreeReceiverRejection organic_overhang_rejections = TreeReceiverRejection::UnknownDependency;
    };
    const PrintObject* object = nullptr;
    const SupportLayer* layer = nullptr;
    std::shared_ptr<const TreeNativeContinuity> receipt;
    std::shared_ptr<const NativeSupportNativeSnapshot> organic_source;
    std::vector<Binding> bindings;
    bool whole_stack = false;
};

static bool scope_matches(const PrintObject& object, const SupportLayer& current,
    const NativeTreeValidationScope* scope)
{
    if (scope == nullptr || scope->source_kind != NativeTreeValidationScope::SourceKind::Tree ||
        scope->object != tree_source_owner(object, current) || (!scope->whole_stack && scope->layer != &current) ||
        !native_tree_continuity_configuration_valid(object, current) ||
        current.tree_receiver_metadata->native_continuity != scope->receipt) return false;
    if (scope->organic_source && scope->organic_source->admission != scope->receipt->admission) return false;
    const auto sources = scope->whole_stack ? std::vector<const SupportLayer*>(object.support_layers().begin(), object.support_layers().end()) : std::vector<const SupportLayer*>{&current};
    if (sources.size() != scope->bindings.size()) return false;
    bool found = false;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        const auto& binding = scope->bindings[i];
        const auto* source = sources[i];
        if (source != binding.layer || !source || source->object() != scope->object ||
            source->tree_receiver_metadata.get() != binding.metadata) return false;
        if (source == &current) found = true;
        if (scope->organic_source) {
            if (source->organic_receiver_metadata.get() != binding.organic_metadata) return false;
            if (binding.organic_metadata) {
                const auto& organic = *binding.organic_metadata;
                if (organic.producer != NativeSupportProducer::OrganicTreeBase ||
                    !organic.generation_complete || !organic.capture_attempted ||
                    organic.native_snapshot != scope->organic_source ||
                    organic.source_generation != binding.organic_generation ||
                    organic.producer_configuration_fingerprint != binding.organic_configuration ||
                    organic.minimum_section_area_mm2 != binding.organic_minimum_section_area_mm2 ||
                    organic.organic_overhang_rejections != binding.organic_overhang_rejections ||
                    organic_islands_fingerprint(organic.organic_islands) != binding.organic_islands ||
                    organic.repair_protected_roots != binding.organic_repair_roots ||
                    !organic.dependency_domains.empty() || organic.frozen_dependency_domains != binding.organic_dependencies) return false;
            }
        }
        if (!binding.metadata) continue;
        const auto& metadata = *binding.metadata;
        if (!metadata.finalized || metadata.source_generation != binding.generation ||
            metadata.protection_seal != binding.protection_seal || metadata.native_continuity != scope->receipt ||
            metadata.resolved_style != binding.style) return false;
    }
    return found;
}

static std::shared_ptr<const NativeTreeValidationScope> make_native_scope(
    const PrintObject& object, const SupportLayer& current, bool whole_stack, bool bind_organic = true)
{
    if (whole_stack && !current.tree_receiver_metadata &&
        SupportParameters::resolve_style(object) == smsTreeOrganic) {
        // Validate the original Organic source once for this synchronous
        // collection. No 2D tree metadata or derived geometry is required.
        const auto organic = validate_organic_source_view_for_scope(object, current);
        if (!organic) return {};
        auto scope = std::make_shared<NativeTreeValidationScope>();
        scope->source_kind = NativeTreeValidationScope::SourceKind::Organic;
        scope->object = &object;
        scope->layer = &current;
        scope->organic_source = organic;
        scope->whole_stack = true;
        for (const auto* source : object.support_layers()) {
            if (!source) return {};
            NativeTreeValidationScope::Binding binding;
            binding.layer = source;
            binding.organic_metadata = source->organic_receiver_metadata.get();
            if (binding.organic_metadata) {
                binding.organic_generation = binding.organic_metadata->source_generation;
                binding.organic_configuration = binding.organic_metadata->producer_configuration_fingerprint;
                binding.organic_minimum_section_area_mm2 = binding.organic_metadata->minimum_section_area_mm2;
                binding.organic_overhang_rejections = binding.organic_metadata->organic_overhang_rejections;
                binding.organic_islands = organic_islands_fingerprint(binding.organic_metadata->organic_islands);
                binding.organic_dependencies = binding.organic_metadata->frozen_dependency_domains;
                binding.organic_repair_roots = binding.organic_metadata->repair_protected_roots;
            }
            scope->bindings.push_back(std::move(binding));
        }
        return scope;
    }
    if (!current.tree_receiver_metadata || !native_tree_continuity_valid(object, current)) return {};
    const auto& metadata = *current.tree_receiver_metadata;
    if (!metadata.finalized || metadata.source_generation == 0 ||
        metadata.native_continuity->admission != TreeProgramAdmission::NativeResearch) return {};
    // native_tree_continuity_valid checked stack membership, configuration
    // and current geometry above. Only the remote geometry can be shared.
    if (!validate_native_stack_for_export(object, current)) return {};
    auto scope = std::make_shared<NativeTreeValidationScope>();
    scope->object = tree_source_owner(object, current);
    scope->layer = &current;
    scope->receipt = metadata.native_continuity;
    scope->whole_stack = whole_stack;
    if (whole_stack && bind_organic && metadata.resolved_style == smsTreeOrganic) {
        // All producer views are rebound before this one immutable seal call.
        scope->organic_source = validate_organic_source_view_for_scope(object, current);
        if (!scope->organic_source) return {};
    }
    for (const auto* source : whole_stack ? object.support_layers().vector() : std::vector<const SupportLayer*>{&current}) {
        NativeTreeValidationScope::Binding binding;
        binding.layer = source;
        binding.metadata = source->tree_receiver_metadata.get();
        if (scope->organic_source) {
            binding.organic_metadata = source->organic_receiver_metadata.get();
            if (binding.organic_metadata) {
                binding.organic_generation = binding.organic_metadata->source_generation;
                binding.organic_configuration = binding.organic_metadata->producer_configuration_fingerprint;
                binding.organic_minimum_section_area_mm2 = binding.organic_metadata->minimum_section_area_mm2;
                binding.organic_overhang_rejections = binding.organic_metadata->organic_overhang_rejections;
                binding.organic_islands = organic_islands_fingerprint(binding.organic_metadata->organic_islands);
                binding.organic_dependencies = binding.organic_metadata->frozen_dependency_domains;
                binding.organic_repair_roots = binding.organic_metadata->repair_protected_roots;
            }
        }
        if (binding.metadata) {
            const auto& bound = *binding.metadata;
            if (!bound.finalized || bound.source_generation == 0) return {};
            binding.generation = bound.source_generation;
            binding.protection_seal = bound.protection_seal;
            binding.style = bound.resolved_style;
        }
        scope->bindings.push_back(std::move(binding));
    }
    return scope;
}

std::shared_ptr<const NativeTreeValidationScope> make_native_tree_validation_scope(
    const PrintObject& object, const SupportLayer& current)
{
    return make_native_scope(object, current, false);
}

std::shared_ptr<const NativeTreeValidationScope> make_native_tree_stack_validation_scope(
    const PrintObject& object, const SupportLayer& current)
{
    return make_native_scope(object, current, true);
}

bool native_tree_scoped_organic_source(const PrintObject& object, const SupportLayer& current,
    const NativeTreeValidationScope* scope, const NativeSupportNativeSnapshot*& source,
    const SupportLayer*& source_anchor)
{
    source = nullptr;
    source_anchor = nullptr;
    if (!scope || !scope->layer) return false;
    if (scope->source_kind == NativeTreeValidationScope::SourceKind::Organic) {
        if (scope->object != &object || !scope->whole_stack || !scope->organic_source || scope->receipt)
            return false;
        const auto& layers = object.support_layers();
        if (layers.size() != scope->bindings.size()) return false;
        bool anchor_found = false, current_found = false;
        for (std::size_t i = 0; i < layers.size(); ++i) {
            const auto* layer = layers[i];
            const auto& binding = scope->bindings[i];
            if (!layer || layer != binding.layer ||
                layer->organic_receiver_metadata.get() != binding.organic_metadata) return false;
            anchor_found = anchor_found || layer == scope->layer;
            current_found = current_found || layer == &current;
            if (binding.organic_metadata) {
                const auto& metadata = *binding.organic_metadata;
                if (metadata.producer != NativeSupportProducer::OrganicTreeBase ||
                    !metadata.generation_complete || !metadata.capture_attempted ||
                    metadata.native_snapshot != scope->organic_source ||
                    metadata.source_generation != binding.organic_generation ||
                    metadata.producer_configuration_fingerprint != binding.organic_configuration ||
                    metadata.minimum_section_area_mm2 != binding.organic_minimum_section_area_mm2 ||
                    metadata.organic_overhang_rejections != binding.organic_overhang_rejections ||
                    organic_islands_fingerprint(metadata.organic_islands) != binding.organic_islands ||
                    metadata.repair_protected_roots != binding.organic_repair_roots ||
                    !metadata.dependency_domains.empty() || metadata.frozen_dependency_domains != binding.organic_dependencies) return false;
            }
        }
        if (!anchor_found || !current_found || !organic_source_current_layer_valid_for_scope(
            object, current, *scope->organic_source, *scope->layer)) return false;
        source = scope->organic_source.get();
        source_anchor = scope->layer;
        return true;
    }
    // Guard events may have no Tree metadata. Validate the capability through
    // its retained source anchor, then require this exact local query member.
    if (!scope_matches(object, *scope->layer, scope)) return false;
    const auto binding = std::find_if(scope->bindings.begin(), scope->bindings.end(),
        [&](const auto& value) { return value.layer == &current; });
    if (binding == scope->bindings.end()) return false;
    const auto index = std::size_t(binding - scope->bindings.begin());
    if (scope->whole_stack) {
        if (!layer_matches(*scope->receipt, index, current)) return false;
        source = scope->organic_source.get();
        source_anchor = scope->layer;
    }
    return true;
}

FoundationResult native_tree_program_continuity_scoped(const PrintObject& object, const SupportLayer& current,
    const TreeReceiverProgram& program, const NativeTreeValidationScope* scope,
    std::vector<TreeProgramFoundationRoot>* used, std::vector<TreeProgramNativeRootProof>* inherited)
{
    if (!scope_matches(object, current, scope) ||
        !tree_program_uses_native_receipt(program.admission) ||
        !native_tree_continuity_valid(object, current))
        return FoundationResult::UnsupportedGeometry;
    const auto& metadata = *current.tree_receiver_metadata;
    const bool organic = metadata.resolved_style == smsTreeOrganic &&
        SupportParameters::resolve_style(object) == smsTreeOrganic && current.organic_receiver_metadata;
    if (!metadata.finalized || metadata.source_generation == 0 || program.source_generation != metadata.source_generation ||
        metadata.native_continuity->admission != TreeProgramAdmission::NativeResearch ||
        current.support_type != (organic ? stInnerNormal : stInnerTree) ||
        program.region_index >= metadata.regions.size() || program.members.empty())
        return FoundationResult::UnsupportedGeometry;
    std::vector<std::size_t> region_indices{program.region_index};
    if (organic) {
        region_indices.clear();
        for (std::size_t i = 0; i < metadata.regions.size(); ++i)
            if (metadata.regions[i].kind == TreeReceiverRegionKind::Base) region_indices.push_back(i);
        // Geometry may have independent cores, but execution must retain the
        // entire producer-owned Base cohort, including zero-credit components.
        if (region_indices.empty() || program.region_index != region_indices.front() ||
            program.region_indices != region_indices)
            return FoundationResult::UnsupportedGeometry;
    } else if (!program.region_indices.empty())
        return FoundationResult::UnsupportedGeometry;
    const auto in_cohort = [&](std::size_t index) {
        return std::binary_search(region_indices.begin(), region_indices.end(), index);
    };
    // Apply the same complete-program policy without altering sealed facts.
    for (const auto index : region_indices) {
        const auto& region = metadata.regions[index];
        if (region.kind != TreeReceiverRegionKind::Base || !region.program_generation_complete ||
            !region.native_infill_generation_complete || !region.has_generated_structure || current.support_fills.no_sort ||
            !tree_receiver_section_eligible(tree_receiver_section_area_mm2(region.nominal_region)) ||
            tree_rejections_for_admission(region.program_obligations, program.admission, program.cooling_status) != TreeReceiverRejection::None)
            return FoundationResult::UnsupportedGeometry;
    }
    std::vector<std::size_t> expected;
    std::vector<TreeProgramRoot> native_members;
    for (const auto& member : program.members) {
        const auto record = std::find_if(metadata.generated_entities.begin(), metadata.generated_entities.end(),
            [&](const TreeReceiverGeneratedEntity& value) { return value.entity == member.entity; });
        if (record == metadata.generated_entities.end() || !in_cohort(record->region_index))
            return FoundationResult::UnsupportedGeometry;
        native_members.push_back(member);
    }
    if (native_members.empty()) return FoundationResult::UnsupportedGeometry;
    if (organic) {
        // Organic's native producer seals one COMPLETE Base cohort per event.
        // Independent geometry regions may not split that source contract.
        const auto* original = organic_support_program(current, 1);
        if (!original || original->members.size() != native_members.size() ||
            !validate_organic_support_program_scoped(object, current, original->program_id,
                original->source_generation, original->geometry_fingerprint, scope))
            return FoundationResult::UnsupportedGeometry;
        for (std::size_t i = 0; i < native_members.size(); ++i) {
            const auto& member = native_members[i];
            const auto& frozen = original->members[i];
            if (member.root_index != frozen.root_index || member.entity != frozen.entity ||
                member.source != SupportFlushPathSource::OrganicContour || member.source != frozen.source ||
                member.geometry_fingerprint != frozen.geometry_fingerprint)
                return FoundationResult::UnsupportedGeometry;
        }
    }
    for (const auto& record : metadata.generated_entities) {
        if (!in_cohort(record.region_index)) continue;
        if (!record.complete_region_mapping || record.entity == nullptr ||
            record.finalized_root_index >= current.support_fills.size() ||
            current.support_fills.entities[record.finalized_root_index] != record.entity ||
            (record.source != SupportFlushPathSource::TreeBranchShell && record.source != SupportFlushPathSource::TreeBodyInfill &&
             (!organic || record.source != SupportFlushPathSource::OrganicContour)) ||
            tree_rejections_for_admission(record.generation_rejections, program.admission, program.cooling_status) != TreeReceiverRejection::None)
            return FoundationResult::UnsupportedGeometry;
        expected.push_back(record.finalized_root_index);
    }
    std::sort(expected.begin(), expected.end());
    if (expected.size() != native_members.size() || std::adjacent_find(expected.begin(), expected.end()) != expected.end())
        return FoundationResult::UnsupportedGeometry;
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const auto& member = native_members[i];
        if (member.root_index != expected[i] || member.entity == nullptr ||
            current.support_fills.entities[member.root_index] != member.entity ||
            current.support_fills.support_flush_source(member.root_index) != member.source ||
            member.geometry_fingerprint == 0 || tree_support_entity_fingerprint(*member.entity) != member.geometry_fingerprint)
            return FoundationResult::UnsupportedGeometry;
        for (const auto& record : metadata.generated_entities)
            if (record.entity == member.entity && !in_cohort(record.region_index))
                return FoundationResult::UnsupportedGeometry;
    }
    // The scope factory validated the complete native stack, including model
    // landings, bridges and tapers. During this single immutable invocation,
    // native_tree_continuity_valid() above STILL hashes the current layer's
    // complete roots and producer facts for every program. Only other layers'
    // repeated geometry hashing is shared; this supplies no deposited area.
    std::vector<TreeProgramNativeRootProof> proofs;
    for (const auto& member : native_members) {
        std::vector<const ExtrusionPath*> leaves;
        if (!normal_leaves(*member.entity, leaves, true) || leaves.empty())
            return FoundationResult::UnsupportedGeometry;
        proofs.push_back({member.root_index, nullptr, &current});
    }
    // Research source inheritance is deliberately NOT actual lower supply.
    // Empty foundation_roots prevents foundation proofs from treating
    // these native event identities as a deposited union or a contact proof.
    if (used != nullptr) used->clear();
    if (inherited != nullptr) *inherited = std::move(proofs);
    return FoundationResult::Supported;
}

} // namespace detail

TreeValidationBatch::TreeValidationBatch() : m_state(std::make_unique<detail::TreeValidationBatchState>())
{
    detail::TreeValidationBatchState::current = m_state.get();
}

TreeValidationBatch::~TreeValidationBatch()
{
    detail::TreeValidationBatchState::current = m_state->previous;
}

void TreeValidationBatch::validate_before_publish()
{
    if (m_state->finished)
        throw std::logic_error("A tree validation batch cannot publish twice.");
    // Even a failed closing check must permanently stop reuse in this batch.
    m_state->finished = true;
    for (const auto& source : m_state->sources) {
        const auto& layers = source.object->support_layers();
        // Check reachability before dereferencing an anchor that may be gone.
        if (std::find(layers.begin(), layers.end(), source.anchor) == layers.end() ||
            !source.anchor->tree_receiver_metadata ||
            source.anchor->tree_receiver_metadata->native_continuity != source.receipt ||
            !native_tree_continuity_stack_valid(*source.object, *source.anchor))
            throw std::logic_error("Native tree source changed during layer export.");
    }
    for (const auto& source : m_state->native_sources) {
        const auto& layers = source.object->support_layers();
        // Check reachability before reading metadata: cancellation may have
        // removed the anchor. A replacement snapshot cannot inherit success.
        if (std::find(layers.begin(), layers.end(), source.anchor) == layers.end())
            throw std::logic_error("Native support source changed during layer export.");
        const auto* metadata = metadata_for(*source.anchor, source.snapshot->producer);
        if (!metadata || metadata->native_snapshot != source.snapshot ||
            !native_matches(*source.object, *source.snapshot, source.anchor))
            throw std::logic_error("Native support source changed during layer export.");
    }
    m_state->sources.clear();
    m_state->native_sources.clear();
}

FoundationResult native_tree_program_continuity(const PrintObject& object, const SupportLayer& current,
    const TreeReceiverProgram& program, std::vector<TreeProgramFoundationRoot>* used,
    std::vector<TreeProgramNativeRootProof>* inherited)
{
    // Outside a layer export batch the whole stack is checked afresh. Export
    // batches recheck every shared source before publishing the layer result.
    const auto scope = detail::make_native_tree_validation_scope(object, current);
    return detail::native_tree_program_continuity_scoped(object, current, program, scope.get(), used, inherited);
}

} // namespace FlushReceiver
} // namespace Slic3r
