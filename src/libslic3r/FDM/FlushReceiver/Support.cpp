#include "Support.hpp"
#include "Motion.hpp"
#include "../../BoundingBox.hpp"
#include "../../ClipperUtils.hpp"
#include "../../ExtrusionEntity.hpp"
#include "../../ExtrusionEntityCollection.hpp"
#include "../../Geometry.hpp"
#include "../../GCode/ToolOrdering.hpp"
#include "../../Layer.hpp"
#include "../../Print.hpp"
#include "../../support_new/SupportParameters.hpp"
#include "../../support_new/SupportReceiverMetadata.hpp"
#include "Plan.hpp"
#include "Program.hpp"
#include "ProgramInternal.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <functional>
#include <stdexcept>
#include <tbb/parallel_for.h>

namespace Slic3r {
namespace FlushReceiver {

bool validate_receiver_partitions(const Print& print, const LayerTools& tools, const LayerPlan& plan)
{
    // Check ownership before dereferencing borrowed pointers, including normal
    // remainders which do not otherwise pass through GCode's receiver loop.
    const auto native_source = [&](const ReceiverReservation& r) {
        if (!r.object || r.object_id >= print.objects().size() || print.objects()[r.object_id] != r.object ||
            r.instance_id >= r.object->instances().size() || !r.source_layer || !r.entity) return false;
        if (r.kind == ReceiverKind::SupportBody) {
            const auto& layers = r.object->support_layers();
            if (!r.support_layer || r.source_layer != r.support_layer ||
                std::find(layers.begin(), layers.end(), r.support_layer) == layers.end()) return false;
            const auto& fills = r.support_layer->support_fills.entities;
            if (r.source_entity_index >= fills.size() || fills[r.source_entity_index] != r.entity) return false;
        } else {
            const auto& layers = r.object->layers();
            if (std::find(layers.begin(), layers.end(), r.source_layer) == layers.end()) return false;
            const auto& regions = r.source_layer->regions();
            if (!r.region || r.region_id >= regions.size() || regions[r.region_id] != r.region) return false;
            const auto& fills = r.region->fills.entities;
            if (r.source_entity_index >= fills.size() || fills[r.source_entity_index] != r.entity) return false;
        }
        return r.source_layer_id == r.source_layer->id() && std::abs(r.source_layer->print_z - tools.print_z) <= EPSILON;
    };
    using SourceKey = std::tuple<const PrintObject*, std::size_t, const Layer*, std::size_t, std::size_t, ReceiverKind>;
    using ProgramKey = std::tuple<const PrintObject*, std::size_t, const Layer*, std::size_t, SupportReceiverSource>;
    struct Part { const ReceiverReservation* receiver; unsigned tool; bool remainder; };
    std::map<SourceKey, std::vector<Part>> sources;
    std::map<ProgramKey, std::vector<Part>> programs;
    for (const auto& transition : plan.transitions)
        for (const auto& r : transition.receivers) {
            if (!native_source(r)) return false;
            if (is_support_program_source(r.support_source))
                programs[{r.object, r.instance_id, r.source_layer, r.support_program_id, r.support_source}].push_back({&r, transition.new_filament_id, false});
            else
                sources[{r.object, r.instance_id, r.source_layer, r.region_id, r.source_entity_index, r.kind}].push_back({&r, transition.new_filament_id, false});
        }
    for (const auto& r : plan.remainders) {
        if (!native_source(r) || !r.output || is_support_program_source(r.support_source)) return false;
        sources[{r.object, r.instance_id, r.source_layer, r.region_id, r.source_entity_index, r.kind}].push_back({&r, r.original_extruder, true});
    }
    if (!validate_ordinary_support_windows(print, tools, plan)) return false;
    using FoundationKey = std::tuple<const PrintObject*, const SupportLayer*, const ExtrusionEntity*>;
    std::map<FoundationKey, std::vector<SupportFoundationInterval>> foundation_cache;
    for (auto& entry : sources) {
        auto& parts = entry.second;
        if (std::none_of(parts.begin(), parts.end(), [](const Part& p) { return bool(p.receiver->output); })) continue;
        std::sort(parts.begin(), parts.end(), [](const Part& a, const Part& b) {
            return a.receiver->source_begin_mm3 < b.receiver->source_begin_mm3;
        });
        const bool partial = parts.front().receiver->ordinary_partial;
        if (parts.front().remainder && !partial) return false;
        const auto* source = parts.front().receiver->entity;
        if (!source) return false;
        const auto fingerprint = support_receiver_entity_fingerprint(*source);
        if (!fingerprint) return false;
        double position = 0.;
        std::size_t id = 0;
        std::set<std::size_t> ids;
        const std::vector<SupportFoundationInterval>* eligible = nullptr;
        if (partial) {
            const auto& first = *parts.front().receiver;
            if (first.kind != ReceiverKind::SupportBody || !first.support_layer) return false;
            const auto spacing = support_material_flow(first.object,
                float(first.object->slicing_parameters().layer_height)).spacing();
            const FoundationKey key{first.object, first.support_layer, source};
            auto found = foundation_cache.find(key);
            if (found == foundation_cache.end())
                found = foundation_cache.emplace(key, support_foundation_intervals(
                    *source, *first.support_layer, *first.object, spacing)).first;
            eligible = &found->second;
        }
        for (const auto& part : parts) {
            const auto& r = *part.receiver;
            if (!r.output || r.entity != source || r.ordinary_partial != partial ||
                !ids.insert(r.fragment_id).second || (!partial && r.fragment_id != id++) || r.source_fingerprint != fingerprint ||
                !std::isfinite(r.source_begin_mm3) || !std::isfinite(r.source_end_mm3) ||
                std::abs(r.source_begin_mm3 - position) > 1e-8 || r.source_end_mm3 <= position ||
                r.source_end_mm3 > receiver_motion_volume(*source) + 1e-8 ||
                (part.remainder && ((!partial && &part != &parts.back()) || r.credit_mm3 != 0.))) return false;
            if (partial && (r.kind != ReceiverKind::SupportBody || r.support_source != SupportReceiverSource::Ordinary ||
                r.support_layer->support_fills.support_flush_source(r.source_entity_index) != SupportFlushPathSource::BodyInfill)) return false;
            const auto geometry = receiver_source_interval(*source, r.source_begin_mm3, r.source_end_mm3, partial);
            if (!geometry || !r.output_fingerprint ||
                support_receiver_entity_fingerprint(*geometry) != r.output_fingerprint ||
                support_receiver_entity_fingerprint(*r.output) != r.output_fingerprint) return false;
            if (!part.remainder) {
                if (partial) {
                    if (std::none_of(eligible->begin(), eligible->end(), [&](const auto& interval) {
                        return interval.begin_mm3 == r.source_begin_mm3 && interval.end_mm3 == r.source_end_mm3;
                    })) return false;
                }
                const double flow = (r.region ? r.region->region().config().print_flow_ratio.value :
                    print.default_region_config().print_flow_ratio.value) * print.config().filament_flow_ratio.get_at(part.tool);
                const double actual = receiver_motion_volume(*r.output) * flow;
                if (!std::isfinite(actual) || actual <= 0. ||
                    std::abs(actual - r.expected_print_mm3) > std::max(1e-5, actual * 1e-5)) return false;
            }
            position = r.source_end_mm3;
        }
        if (std::abs(position - receiver_motion_volume(*source)) > 1e-8) return false;
    }
    // Reuse only successful whole-layer seals within this immutable plan.
    // Every copy and fragment still checks its own program, tool and guards.
    detail::OrganicReservationValidation organic_validation;
    std::set<std::pair<const SupportLayer*, std::uint64_t>> validated_tree_seals;
    for (const auto& entry : programs) {
        std::size_t position = 0, total = 0;
        const ReceiverReservation* previous = nullptr;
        for (const auto& part : entry.second) {
            const auto& r = *part.receiver;
            if (!r.support_layer || r.support_members.empty() || r.support_member_begin != position) return false;
            if (previous) {
                if (!r.previous_part || *r.previous_part < previous->key() || previous->key() < *r.previous_part) return false;
            } else if (r.previous_part) return false;
            if (r.support_source == SupportReceiverSource::TreeProgram) {
                const auto key = std::make_pair(r.support_layer, r.source_generation);
                const bool seal_valid = validated_tree_seals.count(key) != 0;
                if (!validate_tree_protection_reservation(print, tools, r, part.tool, seal_valid)) return false;
                if (!seal_valid) validated_tree_seals.insert(key);
                const auto* native = tree_receiver_program(*r.support_layer, r.support_program_id, r.source_generation);
                if (!native) return false;
                total = native->members.size();
            } else {
                const bool organic = r.support_source == SupportReceiverSource::OrganicShellProgram;
                if (!organic && r.support_source != SupportReceiverSource::OrdinaryShellProgram) return false;
                if (!(organic ? validate_organic_support_reservation(print, tools, r, part.tool) :
                    validate_ordinary_support_reservation(print, tools, r, part.tool))) return false;
                const auto* native = organic ? organic_support_program(*r.support_layer, r.support_program_id, r.source_generation) :
                    ordinary_support_program(*r.support_layer, r.support_program_id, r.source_generation);
                if (!native) return false;
                total = native->members.size();
            }
            position += r.support_members.size();
            previous = &r;
        }
        if (position != total) return false;
    }
    return true;
}

std::shared_ptr<ExtrusionEntity> receiver_source_interval(
    const ExtrusionEntity& source, double begin, double end, bool allow_support_cut)
{
    const double volume = receiver_motion_volume(source);
    if (!std::isfinite(begin) || !std::isfinite(end) || !std::isfinite(volume) ||
        begin < 0. || end <= begin || end > volume + 1e-8 || volume <= 0.)
        return {};
    if (begin == 0. && end >= volume)
        return std::shared_ptr<ExtrusionEntity>(source.clone());
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&source)) {
        auto result = std::make_shared<ExtrusionEntityCollection>();
        result->no_sort = collection->no_sort;
        if (!collection->can_reverse()) result->set_reverse();
        double position = 0.;
        for (const auto* child : collection->entities) {
            if (!child) return {};
            const double child_volume = receiver_motion_volume(*child);
            const double first = std::max(begin, position), last = std::min(end, position + child_volume);
            if (last > first) {
                // Preserve exact whole-child boundaries. Subtracting the
                // accumulated prefix can turn a full support line into an
                // illegal partial cut through floating-point cancellation.
                const double local_begin = begin <= position ? 0. : first - position;
                const double local_end = end >= position + child_volume ? child_volume : last - position;
                auto part = receiver_source_interval(*child, local_begin, local_end, allow_support_cut);
                if (!part) return {};
                result->append(*part);
            }
            position += child_volume;
        }
        return result->empty() ? std::shared_ptr<ExtrusionEntity>{} : result;
    }
    const auto* path = dynamic_cast<const ExtrusionPath*>(&source);
    if (!path || !((path->role() == erInternalInfill && path->is_locked_zag_skeleton()) ||
                   (allow_support_cut && path->role() == erSupportMaterial &&
                    path->first_point() != path->last_point())) ||
        path->path3() || path->is_force_no_extrusion() || path->mm3_per_mm <= 0. ||
        path->zaa_path_policy() != ZaaPathPolicy::Conventional ||
        dynamic_cast<const ExtrusionPathSloped*>(path) || path->polyline.size() < 2)
        return {};
    Polyline selected;
    if (!receiver_motion_slice(path->polyline, begin / path->mm3_per_mm, end / path->mm3_per_mm, selected))
        return {};
    auto result = std::shared_ptr<ExtrusionEntity>(path->clone());
    static_cast<ExtrusionPath&>(*result).polyline = std::move(selected);
    return result;
}

std::shared_ptr<ExtrusionEntity> receiver_source_complement(const ExtrusionEntity& source,
    const std::vector<std::pair<double, double>>& claims, bool allow_support_cut)
{
    const double total = receiver_motion_volume(source);
    auto result = std::make_shared<ExtrusionEntityCollection>();
    result->no_sort = true;
    double position = 0.;
    const auto append = [&](double first, double last) {
        if (last <= first) return;
        auto part = receiver_source_interval(source, first, last, allow_support_cut);
        if (!part) throw std::logic_error("A receiver partition lost a normal interval.");
        result->append(*part);
    };
    for (const auto& claim : claims) {
        if (!std::isfinite(claim.first) || !std::isfinite(claim.second) ||
            claim.first < position || claim.second <= claim.first || claim.second > total)
            throw std::logic_error("Invalid receiver interval ownership.");
        append(position, claim.first);
        position = claim.second;
    }
    append(position, total);
    if (result->empty()) return {};
    if (result->size() == 1) return std::shared_ptr<ExtrusionEntity>(result->entities.front()->clone());
    return result;
}

double receiver_source_interval_end(const ExtrusionEntity& source, double begin,
    double requested, bool allow_path_cut)
{
    const double volume = receiver_motion_volume(source);
    if (!std::isfinite(begin) || !std::isfinite(requested) || !std::isfinite(volume) ||
        begin < 0. || requested <= 0. || begin >= volume) return begin;
    const double target = std::min(volume, begin + requested);
    if (allow_path_cut) return target;
    // An ordered root is atomic. Do not turn its internal bridge/contour
    // connections into newly invented support start points.
    const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&source);
    if (!collection || !collection->can_sort()) return volume;
    double position = 0.;
    for (const auto* child : collection->entities) {
        if (!child) return volume;
        position += receiver_motion_volume(*child);
        if (position >= target) return position;
    }
    return volume;
}

namespace {

bool support_foundation_positive_finite(double value)
{
    return std::isfinite(value) && value > 0.;
}

// PrintObject owns a sorted, non-null support stack. Keep logarithmic lookup and
// fail closed if a malformed entry is encountered, rather than dereferencing it
// in std::lower_bound's comparator. The stack remains read-only throughout a query.
template<class Layers>
bool checked_lower_bound(const Layers& layers, double z, std::size_t& result)
{
    std::size_t first = 0, last = layers.size();
    while (first < last) {
        const std::size_t middle = first + (last - first) / 2;
        const SupportLayer* layer = layers[middle];
        if (layer == nullptr || !std::isfinite(layer->print_z))
            return false;
        if (layer->print_z < z)
            first = middle + 1;
        else
            last = middle;
    }
    result = first;
    return true;
}

bool ordinary_foundation_within_tolerance(const ExtrusionPath& path, const ExPolygons& lower,
                                          float nominal_radius, const Polygons& strict_footprint)
{
    // Round caps bound the same arc motion without spreading tangent-cap error
    // along the entire root. Sampling and integer margins remain conservative.
    const bool has_arcs = receiver_motion_has_arcs(path.polyline);
    const Polygons round_footprint = has_arcs ? receiver_motion_footprint(path, nominal_radius,
        MotionFootprintBound::Outer, ClipperLib::etOpenRound) : Polygons{};
    const Polygons& footprint = has_arcs ? round_footprint : strict_footprint;
    if (footprint.empty()) return false;
    const Polygons outside = diff(footprint, lower);
    if (outside.empty()) return true;

    // Engineering allowance for ordinary body continuity, not a floating-point
    // epsilon: cap both lateral reach and the fraction of unsupported footprint.
    constexpr double maximum_overhang_mm = 0.02;
    constexpr double maximum_spacing_fraction = 0.05;
    constexpr double maximum_outside_fraction = 0.01;
    const double footprint_area = area(footprint), outside_area = area(outside);
    if (!support_foundation_positive_finite(footprint_area) || !std::isfinite(outside_area) ||
        outside_area < 0. || outside_area > footprint_area * maximum_outside_fraction)
        return false;
    const auto allowance = coord_t(std::min(scale_(maximum_overhang_mm),
        double(nominal_radius) * 2. * maximum_spacing_fraction));
    if (allowance <= 0 || !diff(outside,
        offset_ex(lower, float(allowance), ClipperLib::jtRound, 1.)).empty())
        return false;

    // Never bridge a real centerline gap or erase an island hole by dilation.
    // This tiny outer band also covers arc-sampling error around the centerline.
    const Polygons centerline = receiver_motion_footprint(path, 1., MotionFootprintBound::Outer,
                                                        ClipperLib::etOpenRound);
    return !centerline.empty() && diff(centerline, lower).empty();
}

FoundationResult evaluate_path(const ExtrusionPath& path, const SupportLayer& current,
                               const PrintObject& object, std::size_t current_index,
                               float scaled_reference_radius, bool cut_endpoints = false)
{
    if (path.role() != erSupportMaterial || path.is_force_no_extrusion() ||
        path.path3() != nullptr || dynamic_cast<const ExtrusionPathSloped*>(&path) != nullptr ||
        path.zaa_path_policy() != ZaaPathPolicy::Conventional || path.polyline.size() < 2 ||
        !support_foundation_positive_finite(path.height) || !support_foundation_positive_finite(path.width) ||
        !support_foundation_positive_finite(path.mm3_per_mm) || !support_foundation_positive_finite(receiver_motion_volume(path)))
        return FoundationResult::UnsupportedGeometry;

    const double bottom_z = current.print_z - double(path.height);
    if (!std::isfinite(bottom_z) || bottom_z <= EPSILON)
        return FoundationResult::VerticalGap;

    const auto layers = object.support_layers();
    std::size_t first = 0;
    if (!checked_lower_bound(layers, bottom_z - EPSILON, first))
        return FoundationResult::UnsupportedGeometry;

    const SupportLayer* lower = nullptr;
    bool touching_event = false;
    for (std::size_t index = first; index < layers.size(); ++index) {
        const SupportLayer* candidate = layers[index];
        if (candidate == nullptr || !std::isfinite(candidate->print_z))
            return FoundationResult::UnsupportedGeometry;
        if (candidate->print_z > bottom_z + EPSILON)
            break;
        if (index >= current_index || candidate->print_z >= current.print_z)
            continue;
        touching_event = true;
        if (candidate->support_type == stInnerNormal && !candidate->support_fills.empty() &&
            !candidate->support_islands.empty()) {
            lower = candidate;
            break;
        }
    }
    if (lower == nullptr)
        return touching_event ? FoundationResult::MissingLayer : FoundationResult::VerticalGap;

    // The fill generator insets its centerlines by half its reference spacing,
    // while the actual extrudate width is larger. Comparing width coverage
    // with a nominal support island rejects ordinary aligned body layers merely
    // because their lateral footprint extends by (width - spacing) / 2. The
    // existing polyline-offset API uses butt end caps for both representations.
    // Compare like representations before applying the bounded ordinary-body
    // allowance; nominal continuity is not dense physical contact coverage.
    const Polygons footprint = receiver_motion_footprint(path, scaled_reference_radius, MotionFootprintBound::Outer,
        cut_endpoints ? ClipperLib::etOpenRound : DefaultEndType);
    if (footprint.empty())
        return FoundationResult::UnsupportedGeometry;
    if (diff(footprint, lower->support_islands).empty()) return FoundationResult::Supported;
    // Apply the allowance only to the intact native path. Fragment recovery
    // stays strict, so tolerance cannot manufacture new receiver cut points.
    return !cut_endpoints && ordinary_foundation_within_tolerance(path, lower->support_islands,
        scaled_reference_radius, footprint) ? FoundationResult::Supported : FoundationResult::OutsideRegion;
}

FoundationResult evaluate_entity(const ExtrusionEntity& entity, const SupportLayer& current,
                                 const PrintObject& object, std::size_t current_index,
                                 float scaled_reference_radius, unsigned int depth)
{
    // Owning extrusion trees are shallow. Bound malformed recursive collections
    // as well, so an invalid source cannot make a qualification query recurse
    // indefinitely. Ordered groups are only inspected; they are never flattened.
    if (depth > 128)
        return FoundationResult::UnsupportedGeometry;
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity))
        return evaluate_path(*path, current, object, current_index, scaled_reference_radius);
    if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity)) {
        if (multi->paths.empty())
            return FoundationResult::UnsupportedGeometry;
        for (const ExtrusionPath& path : multi->paths) {
            const FoundationResult result = evaluate_path(path, current, object, current_index, scaled_reference_radius);
            if (result != FoundationResult::Supported)
                return result;
        }
        return FoundationResult::Supported;
    }
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        if (collection->entities.empty())
            return FoundationResult::UnsupportedGeometry;
        for (const ExtrusionEntity* child : collection->entities) {
            if (child == nullptr)
                return FoundationResult::UnsupportedGeometry;
            const FoundationResult result = evaluate_entity(*child, current, object, current_index,
                                                             scaled_reference_radius, depth + 1);
            if (result != FoundationResult::Supported)
                return result;
        }
        return FoundationResult::Supported;
    }
    return FoundationResult::UnsupportedGeometry;
}

} // namespace

namespace {
bool entity_above_raft(const ExtrusionEntity& entity, double print_z, double raft_top, unsigned depth)
{
    if (depth > 128) return false;
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity)) {
        // Unknown non-planar motion has no single, proven extrusion bottom.
        return path->path3() == nullptr && dynamic_cast<const ExtrusionPathSloped*>(path) == nullptr &&
            path->zaa_path_policy() == ZaaPathPolicy::Conventional &&
            std::isfinite(path->height) && path->height > 0. &&
            print_z - double(path->height) > raft_top + EPSILON;
    }
    if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity))
        return !multi->paths.empty() && std::all_of(multi->paths.begin(), multi->paths.end(),
            [&](const auto& path) { return entity_above_raft(path, print_z, raft_top, depth + 1); });
    if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity))
        return !loop->paths.empty() && std::all_of(loop->paths.begin(), loop->paths.end(),
            [&](const auto& path) { return entity_above_raft(path, print_z, raft_top, depth + 1); });
    if (const auto* group = dynamic_cast<const ExtrusionEntityCollection*>(&entity))
        return !group->entities.empty() && std::all_of(group->entities.begin(), group->entities.end(),
            [&](const auto* child) { return child && entity_above_raft(*child, print_z, raft_top, depth + 1); });
    return false;
}
} // namespace

bool support_receiver_above_raft(const ExtrusionEntity& entity, const SupportLayer& layer,
                                 const PrintObject& object)
{
    if (object.config().raft_layers.value == 0) return true;
    const auto& slicing = object.slicing_parameters();
    double raft_top = slicing.raft_contact_top_z;
    if (!std::isfinite(raft_top) || raft_top <= EPSILON) return false;
    if (layer.support_type == stInnerTree) {
        // TreeSupport::create_tree_support_layers uses native base/interface
        // heights even for the first raft layer. Its actual raft top can be
        // higher than SlicingParameters' initial-layer-based estimate.
        const auto& layers = object.support_layers();
        const auto count = slicing.raft_layers();
        if (count == 0 || count > layers.size() || !layers[count - 1] ||
            layers[count - 1]->id() != count - 1 || !std::isfinite(layers[count - 1]->print_z)) return false;
        raft_top = std::max(raft_top, layers[count - 1]->print_z);
    }
    return std::isfinite(layer.print_z) &&
        entity_above_raft(entity, layer.print_z, raft_top, 0);
}

FoundationResult evaluate_support_foundation(const ExtrusionEntity& group,
                                             const SupportLayer& current,
                                             const PrintObject& object,
                                             double reference_spacing)
{
    if (!support_receiver_above_raft(group, current, object))
        return FoundationResult::VerticalGap;
    const double scaled_radius = scale_(reference_spacing * 0.5);
    const float generator_radius = float(scaled_radius);
    if (!support_foundation_positive_finite(reference_spacing) || !support_foundation_positive_finite(scaled_radius) ||
        !support_foundation_positive_finite(generator_radius) ||
        double(generator_radius) >= double(std::numeric_limits<coord_t>::max()) ||
        current.object() == nullptr ||
        (current.object() != &object &&
         (object.get_shared_support_object() != current.object() || current.object()->print() != object.print())) ||
        current.support_type != stInnerNormal ||
        !support_foundation_positive_finite(current.print_z))
        return FoundationResult::UnsupportedGeometry;

    // FillSupportBase passes float(scale_(-spacing / 2)) into the coord_t
    // ExPolygonWithOffset constructor. That negative inset is truncated toward
    // zero before Clipper sees it. Use the identical integer nominal radius in
    // the reverse comparison: passing the unquantized positive float directly
    // to Clipper would round a fractional radius >= 0.5 upward, creating a
    // one-coordinate overhang which the generator never requested. This is the
    // generator's representation, not an added coverage tolerance or an island
    // inflation. Validate the float range before the integer conversion.
    const coord_t nominal_radius = coord_t(generator_radius);
    if (nominal_radius <= 0)
        return FoundationResult::UnsupportedGeometry;
    if (current.id() == 0)
        return FoundationResult::VerticalGap;

    // Native shared objects alias their representative's exact support layers.
    // Keep object/instance ownership in the receiver ledger, and require this
    // exact source to be present in the receiving object's real layer stack.
    // Equal geometry or an unrelated object's layer is never sufficient.
    const auto layers = object.support_layers();
    std::size_t first = 0;
    if (!checked_lower_bound(layers, current.print_z - EPSILON, first))
        return FoundationResult::UnsupportedGeometry;
    std::size_t current_index = layers.size();
    for (std::size_t index = first; index < layers.size(); ++index) {
        const SupportLayer* layer = layers[index];
        if (layer == nullptr || !std::isfinite(layer->print_z))
            return FoundationResult::UnsupportedGeometry;
        if (layer->print_z > current.print_z + EPSILON)
            break;
        if (layer == &current) {
            current_index = index;
            break;
        }
    }
    if (current_index == layers.size())
        return FoundationResult::UnsupportedGeometry;
    if (current_index == 0)
        return FoundationResult::VerticalGap;

    return evaluate_entity(group, current, object, current_index, float(nominal_radius), 0);
}

std::vector<SupportFoundationInterval> support_foundation_intervals(const ExtrusionEntity& source,
    const SupportLayer& layer, const PrintObject& object, double spacing)
{
    const auto result = evaluate_support_foundation(source, layer, object, spacing);
    if (result == FoundationResult::Supported) return {{0., receiver_motion_volume(source)}};
    if (result != FoundationResult::OutsideRegion) return {};
    const auto* path = dynamic_cast<const ExtrusionPath*>(&source);
    if (!path || !path->can_reverse() || layer.support_fills.no_sort ||
        path->first_point() == path->last_point()) return {};
    // Collections, loops and modulated MultiPaths keep their native atomicity.
    const auto layers = object.support_layers();
    const auto found = std::find(layers.begin(), layers.end(), &layer);
    if (found == layers.end()) return {};
    const auto index = std::size_t(found - layers.begin());
    const float radius = float(coord_t(float(scale_(spacing * .5))));
    const double length = receiver_motion_length(path->polyline);
    if (!std::isfinite(length) || length <= 0.) return {};
    const double minimum_length = std::max(1., 2. * double(path->width));
    std::vector<std::pair<double, double>> intervals;
    std::size_t queries = 0;
    const auto covered = [&](double begin, double end) {
        ExtrusionPath part = *path;
        return receiver_motion_slice(path->polyline, begin, end, part.polyline) &&
            evaluate_path(part, layer, object, index, radius, true) == FoundationResult::Supported;
    };
    std::function<void(double, double)> inspect = [&](double begin, double end) {
        // Bound work on long unsupported curves. Unproven pieces remain normal.
        if (end - begin < minimum_length || queries++ >= 4096) return;
        if (covered(begin, end)) {
            if (!intervals.empty() && intervals.back().second == begin && covered(intervals.back().first, end))
                intervals.back().second = end;
            else intervals.emplace_back(begin, end);
        } else {
            const double middle = (begin + end) * .5;
            inspect(begin, middle);
            inspect(middle, end);
        }
    };
    inspect(0., length);
    std::vector<SupportFoundationInterval> output;
    for (const auto& interval : intervals) {
        const double begin = interval.first * path->mm3_per_mm, end = interval.second * path->mm3_per_mm;
        // Recheck the exact volume-addressed copy used by allocation/export:
        // converting length to volume and back may round a boundary coordinate.
        if (covered(begin / path->mm3_per_mm, end / path->mm3_per_mm)) output.push_back({begin, end});
    }
    return output;
}

std::vector<TreeSupportReceiverGroup> collect_tree_support_groups(
    const PrintObject& object, const SupportLayer& layer, QualificationAudit& audit, bool metadata_already_validated)
{
    std::vector<TreeSupportReceiverGroup> result;
    // Resolve Default through the same parameters as the active generator.
    // Organic also produces support-role paths, but has a different geometry
    // contract and must never enter the two-dimensional polygon proof.
    const SupportMaterialStyle resolved_style = SupportParameters::resolve_style(object);
    if (resolved_style != smsTreeHybrid && resolved_style != smsTreeStrong) {
        audit.record(QualificationReason::TreeStyle);
        return result;
    }
    if (!layer.tree_receiver_metadata || !layer.tree_receiver_metadata->finalized) {
        audit.record(QualificationReason::TreeMetadataMissing);
        return result;
    }
    if (!metadata_already_validated && !validate_tree_protection_metadata(layer)) {
        audit.record(QualificationReason::TreeProtectionIdentity);
        return result;
    }
    bool has_interior = false;
    for (std::size_t index = 0; index < layer.support_fills.entities.size(); ++index) {
        if (layer.support_fills.support_flush_source(index) != SupportFlushPathSource::TreeBodyInfill)
            continue;
        has_interior = true;
        const auto* descriptor = tree_receiver_descriptor(layer, index);
        if (descriptor == nullptr) {
            audit.record(QualificationReason::TreeIdentityBinding);
            continue;
        }
        // One first-rejection check per source group. The producer retains all
        // facts in flags, while audit counters remain mutually exclusive at
        // this stage. Never reverse-engineer cooling from detachable=false.
        const auto facts = tree_receiver_effective_rejections(*descriptor);
        QualificationReason first_reason = QualificationReason::Count;
        if (tree_receiver_has_rejection(facts, TreeReceiverRejection::IdentityBinding))
            first_reason = QualificationReason::TreeIdentityBinding;
        else if (tree_receiver_has_rejection(facts, TreeReceiverRejection::SmallCrossSection))
            first_reason = QualificationReason::TreeSmallCrossSection;
        else if (tree_receiver_has_rejection(facts, TreeReceiverRejection::InsufficientBearing))
            first_reason = QualificationReason::TreeInsufficientBearing;
        else if (tree_receiver_has_rejection(facts, TreeReceiverRejection::CoolingObligation))
            first_reason = QualificationReason::TreeCoolingObligation;
        else if (tree_receiver_has_rejection(facts, TreeReceiverRejection::StructuralObligation))
            first_reason = QualificationReason::TreeStructuralObligation;
        else if (tree_receiver_has_rejection(facts, TreeReceiverRejection::OrderedDependency) ||
                 descriptor->dependency == TreeReceiverDependency::OrderedAncestor)
            first_reason = QualificationReason::TreeOrderedDependency;
        else if (tree_receiver_has_rejection(facts, TreeReceiverRejection::UnknownDependency) ||
                 descriptor->dependency == TreeReceiverDependency::Unknown)
            first_reason = QualificationReason::TreeUnknownDependency;
        else if (tree_receiver_has_rejection(facts, TreeReceiverRejection::UnsupportedStyle))
            first_reason = QualificationReason::TreeStyle;
        else if (tree_receiver_has_rejection(facts, TreeReceiverRejection::UnsupportedPattern))
            first_reason = QualificationReason::SupportImpureGroup;
        if (first_reason != QualificationReason::Count) {
            audit.record(first_reason);
            continue;
        }
        if (!descriptor->detachable ||
            (descriptor->dependency != TreeReceiverDependency::None &&
             descriptor->dependency != TreeReceiverDependency::SameLayerPredecessor)) {
            audit.record(QualificationReason::TreeUnknownDependency);
            continue;
        }
        const FoundationResult foundation = evaluate_tree_support_foundation(object, layer, index);
        if (foundation != FoundationResult::Supported) {
            if (foundation == FoundationResult::UnsupportedGeometry &&
                !validate_tree_receiver_predecessors(layer, index, descriptor->source_generation)) {
                audit.record(QualificationReason::TreeIdentityBinding);
                continue;
            }
            audit.record(foundation == FoundationResult::MissingLayer ? QualificationReason::TreeFoundationMissing :
                foundation == FoundationResult::VerticalGap ? QualificationReason::TreeFoundationZContact :
                foundation == FoundationResult::OutsideRegion ? QualificationReason::TreeFoundationCoverage :
                QualificationReason::SupportImpureGroup);
            continue;
        }
        if (!validate_tree_receiver_protection(layer, index, descriptor->source_generation, 0, true)) {
            audit.record(QualificationReason::TreeProtectionIdentity);
            continue;
        }
        result.push_back({layer.support_fills.entities[index], index, descriptor->source_generation, descriptor->predecessors,
                          tree_receiver_protection(layer, index, descriptor->source_generation)});
    }
    if (!has_interior)
        audit.record(QualificationReason::TreeNoInfill);
    return result;
}

namespace {

constexpr double numerical_clearance_mm = 0.01;

// The integer segment-contact predicate uses signed cross products. Keeping
// coordinates inside this fence also protects Point subtraction on the current
// 32-bit coordinate build. A source outside the proved arithmetic range is
// unavailable to this optional receiver query, never silently rounded inward.
constexpr double safe_coordinate = double(std::numeric_limits<coord_t>::max()) / 4.;

bool tree_cooling_positive_finite(double value)
{
    return std::isfinite(value) && value > 0.;
}

bool safe_point(const Point& point)
{
    return std::abs(double(point.x())) < safe_coordinate &&
        std::abs(double(point.y())) < safe_coordinate;
}

bool valid_ring(const Polygon& polygon)
{
    if (!polygon.is_valid() || !std::isfinite(polygon.area()) || polygon.area() == 0.)
        return false;
    return std::all_of(polygon.points.begin(), polygon.points.end(), safe_point);
}

bool valid_domain(const TreeReceiverCoolingDomain& domain)
{
    if (!domain.complete)
        return false;
    // The producer has already unioned this domain. Check the representation
    // here rather than repairing/re-unioning it independently for every root;
    // repairing invalid evidence could remove a real protected area. Winding
    // matters because clipping must retain holes rather than fill them in.
    for (const ExPolygon& region : domain.regions) {
        if (!region.is_valid() || !tree_cooling_positive_finite(region.area()) || !valid_ring(region.contour))
            return false;
        for (const Polygon& hole : region.holes)
            if (!valid_ring(hole) || !Slic3r::contains(region.contour, hole.points.front(), false))
                return false;
    }
    return true;
}

bool valid_leaf(const ExtrusionPath* path)
{
    if (path == nullptr || path->role() != erSupportMaterial || path->is_force_no_extrusion() ||
        path->path3() != nullptr || dynamic_cast<const ExtrusionPathSloped*>(path) != nullptr ||
        path->zaa_path_policy() != ZaaPathPolicy::Conventional || path->overhang_degree != 0. ||
        path->polyline.points.size() < 2 || !tree_cooling_positive_finite(path->width) ||
        !tree_cooling_positive_finite(path->height) || !tree_cooling_positive_finite(path->mm3_per_mm) ||
        !tree_cooling_positive_finite(receiver_motion_volume(*path)))
        return false;
    if (!std::all_of(path->polyline.points.begin(), path->polyline.points.end(), safe_point))
        return false;
    // receiver_motion_volume above validates the complete fitted motion.
    return true;
}

bool append_segment_envelope(const Point& first, const Point& last, double radius,
                             Polygons& envelopes)
{
    if (first == last)
        return true; // Duplicate points add no motion; the whole leaf is positive.
    const double dx = double(last.x()) - double(first.x());
    const double dy = double(last.y()) - double(first.y());
    const double length = std::hypot(dx, dy);
    if (!tree_cooling_positive_finite(length) || !tree_cooling_positive_finite(radius))
        return false;
    const double tx = dx / length, ty = dy / length;
    const double nx = -ty, ny = tx;

    // A segment plus a radius-R disk is contained in this oriented rectangle:
    // extend both ends by R and both sides by R. The UNION of these rectangles
    // therefore contains every round cap and every joint disk of the polyline.
    // Unlike etOpenButt, it cannot miss a cooling area just beyond an endpoint;
    // unlike an inscribed arc approximation, no unproved chord gap is accepted.
    // The square corner surplus is intentional conservative rejection, not an
    // alteration of the native path or an approximation used for printing.
    const double x[4] = {
        double(first.x()) - radius * tx - radius * nx,
        double(last.x())  + radius * tx - radius * nx,
        double(last.x())  + radius * tx + radius * nx,
        double(first.x()) - radius * tx + radius * nx
    };
    const double y[4] = {
        double(first.y()) - radius * ty - radius * ny,
        double(last.y())  + radius * ty - radius * ny,
        double(last.y())  + radius * ty + radius * ny,
        double(first.y()) - radius * ty + radius * ny
    };
    Polygon envelope;
    envelope.points.reserve(4);
    for (unsigned index = 0; index != 4; ++index) {
        if (!std::isfinite(x[index]) || !std::isfinite(y[index]) ||
            std::abs(x[index]) >= safe_coordinate || std::abs(y[index]) >= safe_coordinate)
            return false;
        envelope.points.emplace_back(coord_t(std::llround(x[index])), coord_t(std::llround(y[index])));
    }
    if (!valid_ring(envelope) || !envelope.is_counter_clockwise())
        return false;
    envelopes.emplace_back(std::move(envelope));
    return true;
}

bool boundaries_touch(const Polygons& envelopes, const ExPolygons& domain)
{
    // Boolean intersection reports positive-area overlap, but an exact edge or
    // point touch may have zero area. Keep that contact protected as well. All
    // rings, including hole boundaries, participate; the bbox is only a broad
    // phase and can never authorize a clear result on its own.
    struct Boundary {
        BoundingBox bounds;
        Lines lines;
    };
    std::vector<Boundary> boundaries;
    boundaries.reserve(domain.size());
    for (const ExPolygon& region : domain)
        boundaries.push_back({get_extents(region.contour.points), region.lines()});
    for (const Polygon& envelope : envelopes) {
        const BoundingBox bounds = get_extents(envelope.points);
        const Lines lines = envelope.lines();
        for (const Boundary& boundary : boundaries) {
            if (!bounds.overlap(boundary.bounds))
                continue;
            for (const Line& first : lines)
                for (const Line& second : boundary.lines)
                    if (first.a != first.b && second.a != second.b &&
                        Geometry::segments_intersect(first.a, first.b, second.a, second.b))
                        return true;
        }
    }
    return false;
}

} // namespace

TreeReceiverCoolingStatus prove_tree_receiver_cooling(
    const TreeReceiverCoolingDomain& domain,
    const std::vector<const ExtrusionPath*>& leaves,
    double reference_spacing_mm)
{
    if (leaves.empty() || !tree_cooling_positive_finite(reference_spacing_mm) || !valid_domain(domain))
        return TreeReceiverCoolingStatus::Unproven;

    double maximum_width_mm = 0.;
    for (const ExtrusionPath* path : leaves) {
        if (!valid_leaf(path))
            return TreeReceiverCoolingStatus::Unproven;
        maximum_width_mm = std::max(maximum_width_mm, double(path->width));
    }
    const double isolation_mm = std::max(reference_spacing_mm, maximum_width_mm);
    const double scaled_clearance = scale_(isolation_mm + numerical_clearance_mm);
    if (!tree_cooling_positive_finite(scaled_clearance) || scaled_clearance >= safe_coordinate)
        return TreeReceiverCoolingStatus::Unproven;

    Polygons envelopes;
    for (const ExtrusionPath* path : leaves) {
        // Two integer coordinate units cover inward rounding of a rotated
        // rectangle's vertices. This is additional to the documented 0.01 mm
        // numerical allowance; neither term is a thermal safety assertion.
        Polyline sampled;
        double error = 0.;
        if (!receiver_motion_sample(path->polyline, sampled, error))
            return TreeReceiverCoolingStatus::Unproven;
        const double radius = scale_(double(path->width) * 0.5) + scaled_clearance + error + 2.;
        if (!tree_cooling_positive_finite(radius) || radius >= safe_coordinate)
            return TreeReceiverCoolingStatus::Unproven;
        for (std::size_t index = 1; index < sampled.points.size(); ++index)
            if (!append_segment_envelope(sampled.points[index - 1], sampled.points[index], radius, envelopes))
                return TreeReceiverCoolingStatus::Unproven;
    }
    if (envelopes.empty())
        return TreeReceiverCoolingStatus::Unproven;
    if (domain.regions.empty())
        return TreeReceiverCoolingStatus::Clear;

    // All original envelopes are valid. Use every domain vertex, including
    // holes beyond their contour; closed box overlap preserves boundary touch.
    BoundingBox domain_bounds;
    for (const ExPolygon& region : domain.regions) {
        domain_bounds.merge(region.contour.points);
        for (const Polygon& hole : region.holes)
            domain_bounds.merge(hole.points);
    }
    envelopes.erase(std::remove_if(envelopes.begin(), envelopes.end(),
        [&domain_bounds](const Polygon& envelope) {
            return !get_extents(envelope.points).overlap(domain_bounds);
        }), envelopes.end());
    if (envelopes.empty())
        return TreeReceiverCoolingStatus::Clear;

    try {
        // Keep one boolean clipping operation for the COMPLETE root, not one
        // query per leaf/transition/copy. Positive rectangle winding represents
        // their union without needing another union pass. The original domain
        // is passed as ExPolygons so a legitimate hole remains a legal hole.
        if (!intersection_ex(envelopes, domain.regions).empty() || boundaries_touch(envelopes, domain.regions))
            return TreeReceiverCoolingStatus::Intersects;
    } catch (const ClipperLib::clipperException&) {
        // A clipping failure proves neither separation nor a smaller domain.
        return TreeReceiverCoolingStatus::Unproven;
    }
    return TreeReceiverCoolingStatus::Clear;
}

namespace {
bool add_finite(double value, double& total)
{
    if (!std::isfinite(value) || value < 0. || value > std::numeric_limits<double>::max() - total)
        return false;
    total += value;
    return true;
}

bool add_path(const ExtrusionPath& path, ReceiverRootMetrics& metrics, bool may_split)
{
    if (path.path3() != nullptr || dynamic_cast<const ExtrusionPathSloped*>(&path) != nullptr ||
        path.is_force_no_extrusion() || path.zaa_path_policy() != ZaaPathPolicy::Conventional ||
        !std::isfinite(path.mm3_per_mm) || path.mm3_per_mm <= 0. ||
        !std::isfinite(path.width) || path.width <= 0. ||
        !std::isfinite(path.height) || path.height <= 0. || path.polyline.points.size() < 2)
        return false;
    if (!std::isfinite(receiver_motion_length(path.polyline))) return false;
    std::size_t count = receiver_motion_point_count(path.polyline);
    // split_at can insert a seam point and create an additional output leaf.
    // Four extra points per original leaf overbound both insertions and the
    // extra terminal allowance in the common quantization accounting.
    if (may_split) {
        if (count > std::numeric_limits<std::size_t>::max() - 4)
            return false;
        count += 4;
    }
    const double volume = receiver_motion_volume(path);
    return volume > 0. && add_finite(volume, metrics.nominal_mm3) &&
        add_finite(receiver_motion_rounding_loss(path), metrics.xy_rounding_loss_mm3) &&
        accumulate_receiver_e_quantization_steps(count, metrics.e_quantization_steps);
}

bool measure(const ExtrusionEntity& entity, double clip_mm, ReceiverRootMetrics& metrics, unsigned depth)
{
    if (depth > 128)
        return false;
    if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity)) {
        if (loop->paths.empty())
            return false;
        for (std::size_t i = 0; i < loop->paths.size(); ++i) {
            const auto& path = loop->paths[i];
            const auto& next = loop->paths[(i + 1) % loop->paths.size()];
            if (path.polyline.points.empty() || next.polyline.points.empty() ||
                path.polyline.points.back() != next.polyline.points.front())
                return false;
        }
        double maximum_flow = 0.;
        double volume = 0.;
        for (const auto& path : loop->paths) {
            if (!add_path(path, metrics, true) || !add_finite(receiver_motion_volume(path), volume))
                return false;
            maximum_flow = std::max(maximum_flow, path.mm3_per_mm);
        }
        if (!std::isfinite(clip_mm * maximum_flow))
            return false;
        // Every mandatory loop needs its own positive output guarantee. A
        // positive sibling cannot hide a small loop that may be clipped away.
        if (volume <= clip_mm * maximum_flow)
            return false;
        // Whichever legal seam is selected, removing at most clip_mm cannot
        // lose more than that length times the largest local volumetric flow.
        const bool curved = std::any_of(loop->paths.begin(), loop->paths.end(), [](const ExtrusionPath& path) {
            return receiver_motion_has_arcs(path.polyline);
        });
        // Arc seam rotation avoids sub-output-resolution pieces. End clipping
        // may leave one tiny minor arc (or line); .0032 mm bounds its complete
        // length, including chord replacement, not just rounded E.
        if (curved && clip_mm > 0. && !add_finite(.0032 * maximum_flow, metrics.xy_rounding_loss_mm3)) return false;
        return add_finite(clip_mm * maximum_flow, metrics.seam_clip_loss_mm3);
    }
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity))
        return add_path(*path, metrics, false);
    if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity)) {
        if (multi->paths.empty())
            return false;
        for (const auto& path : multi->paths)
            if (!add_path(path, metrics, false))
                return false;
        return true;
    }
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        if (collection->entities.empty())
            return false;
        for (const auto* child : collection->entities)
            if (child == nullptr || !measure(*child, clip_mm, metrics, depth + 1))
                return false;
        return true;
    }
    return false;
}
} // namespace

bool measure_receiver_root(const ExtrusionEntity& root, double maximum_loop_clip_mm,
                           ReceiverRootMetrics& result) noexcept
{
    if (!std::isfinite(maximum_loop_clip_mm) || maximum_loop_clip_mm < 0.)
        return false;
    ReceiverRootMetrics measured;
    if (!measure(root, maximum_loop_clip_mm, measured, 0) || measured.nominal_mm3 <= 0. ||
        measured.e_quantization_steps == 0)
        return false;
    result = measured;
    return true;
}

namespace {
struct SourceIdentityFingerprint {
    bool needs_motion_check(const Polyline&) const { return true; }
    std::uint64_t value = 1469598103934665603ULL;
    template<class T> void add(const T& item)
    {
        const auto* bytes = reinterpret_cast<const unsigned char*>(&item);
        for (std::size_t index = 0; index < sizeof(T); ++index) {
            value ^= bytes[index];
            value *= 1099511628211ULL;
        }
    }
    void points(const Points& points)
    {
        add(points.size());
        for (const Point& point : points) {
            add(point.x());
            add(point.y());
        }
    }
};

// Capture and compare use the same traversal as the published fingerprint.
// Read the live points in bulk when a Point is just its two coordinates.
// Never compare a whole path object, its padding or any owning pointers.
template<bool Capture, class Consume>
struct SourceIdentityImage {
    Consume& consume;
    SourceIdentityFingerprint hash;

    // A linear path's length and volume are pure functions of its ordered
    // points and flow. Capture validates them once. On a match every byte
    // of both inputs must agree. Always validate fitted motion in full.
    bool needs_motion_check(const Polyline& path)
    {
        const auto count = path.fitting_result.size();
        consume(&count, sizeof(count)); // Frame the image without changing the published hash.
        return Capture || count != 0;
    }

    template<class T> void add(const T& item)
    {
        if constexpr (Capture) hash.add(item);
        consume(&item, sizeof(item));
    }
    void points(const Points& points)
    {
        if constexpr (sizeof(Point) == 2 * sizeof(coord_t)) {
            if constexpr (Capture) hash.points(points);
            const auto count = points.size();
            consume(&count, sizeof(count));
            consume(points.data(), count * sizeof(Point));
        } else {
            add(points.size());
            for (const Point& point : points) {
                add(point.x());
                add(point.y());
            }
        }
    }
};

bool source_identity_positive_finite(double value) { return std::isfinite(value) && value > 0.; }

// Bind both the mirror and the executed fitted motion, including cached arc
// fields. Validation must never silently repair stale geometry before hashing.
template<class Identity>
bool source_identity_hash_path(const ExtrusionPath& path, Identity& result)
{
    if (path.path3() != nullptr || dynamic_cast<const ExtrusionPathSloped*>(&path) != nullptr ||
        path.zaa_path_policy() != ZaaPathPolicy::Conventional || path.is_force_no_extrusion() ||
        path.polyline.size() < 2 || !source_identity_positive_finite(path.width) || !source_identity_positive_finite(path.height) ||
        !source_identity_positive_finite(path.mm3_per_mm) || !std::isfinite(path.overhang_degree) ||
        (result.needs_motion_check(path.polyline) && !source_identity_positive_finite(receiver_motion_volume(path))) ||
        !std::isfinite(scale_(double(path.width))) || scale_(double(path.width)) >= double(std::numeric_limits<coord_t>::max()))
        return false;
    for (const PathFittingData& fitting : path.polyline.fitting_result) {
        result.add(fitting.start_point_index);
        result.add(fitting.end_point_index);
        result.add(fitting.path_type);
        if (fitting.path_type != EMovePathType::Linear_move) {
            const auto& arc = fitting.arc_data;
            result.add(arc.center.x()); result.add(arc.center.y());
            result.add(arc.radius);
            result.add(arc.start_point.x()); result.add(arc.start_point.y());
            result.add(arc.end_point.x()); result.add(arc.end_point.y());
            result.add(arc.direction); result.add(arc.is_arc);
            result.add(arc.length); result.add(arc.angle_radians);
            result.add(arc.polar_start_theta); result.add(arc.polar_end_theta);
        }
    }
    result.add(path.role());
    result.add(path.width);
    result.add(path.height);
    result.add(path.mm3_per_mm);
    result.add(path.overhang_degree);
    result.add(path.curve_degree);
    result.add(path.can_reverse());
    result.points(path.polyline.points);
    return true;
}

template<class Identity>
bool source_identity_hash_entity(const ExtrusionEntity& entity, Identity& result, unsigned depth = 0)
{
    if (depth > 128)
        return false;
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity)) {
        result.add(std::uint8_t(1)); // Executable root kind is part of identity.
        return source_identity_hash_path(*path, result);
    }
    if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity)) {
        if (multi->paths.empty())
            return false;
        result.add(std::uint8_t(2));
        result.add(multi->can_reverse());
        result.add(multi->paths.size());
        for (const ExtrusionPath& path : multi->paths)
            if (!source_identity_hash_path(path, result))
                return false;
        return true;
    }
    if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity)) {
        if (loop->paths.empty())
            return false;
        // A closed MultiPath prints its complete fixed motion, while a Loop
        // may split and clip a native seam. Equal points are NOT equal source
        // identities for actual foundation or conservative purge capacity.
        result.add(std::uint8_t(3));
        result.add(loop->loop_role());
        result.add(loop->paths.size());
        for (const ExtrusionPath& path : loop->paths)
            if (!source_identity_hash_path(path, result))
                return false;
        return true;
    }
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        if (collection->entities.empty())
            return false;
        result.add(std::uint8_t(4));
        result.add(collection->can_reverse());
        result.add(collection->no_sort);
        result.add(collection->entities.size());
        for (const ExtrusionEntity* child : collection->entities)
            if (child == nullptr || !source_identity_hash_entity(*child, result, depth + 1))
                return false;
        return true;
    }
    return false;
}

} // namespace

namespace detail {
std::uint64_t capture_tree_root_identity(const ExtrusionEntity& root,
    std::vector<unsigned char>& bytes, std::size_t byte_limit)
{
    const std::size_t start = bytes.size();
    bool complete = true;
    auto append = [&](const void* data, std::size_t size) {
        if (!complete) return;
        if (bytes.size() >= byte_limit || size > byte_limit - bytes.size()) {
            complete = false;
            return;
        }
        const std::size_t needed = bytes.size() + size;
        if (needed > bytes.capacity()) {
            const auto growth = std::max<std::size_t>(1024, 2 * bytes.capacity());
            try {
                bytes.reserve(std::min(byte_limit, std::max(needed, growth)));
            } catch (const std::bad_alloc&) {
                complete = false;
                return;
            }
        }
        const auto* first = static_cast<const unsigned char*>(data);
        bytes.insert(bytes.end(), first, first + size);
    };
    SourceIdentityImage<true, decltype(append)> image{append, {}};
    const bool valid = source_identity_hash_entity(root, image) && image.hash.value != 0;
    if (!complete || !valid) bytes.resize(start);
    return valid ? image.hash.value : 0;
}

bool matches_tree_root_identity(const ExtrusionEntity& root, const unsigned char* bytes, std::size_t count)
{
    bool equal = true;
    auto compare = [&](const void* data, std::size_t size) {
        if (!equal) return;
        if (size > count || std::memcmp(bytes, data, size) != 0) {
            equal = false;
            return;
        }
        bytes += size;
        count -= size;
    };
    SourceIdentityImage<false, decltype(compare)> image{compare, {}};
    return source_identity_hash_entity(root, image) && equal && count == 0;
}

bool append_support_receiver_entity_identity(const ExtrusionEntity& entity, std::uint64_t& state)
{
    SourceIdentityFingerprint result;
    result.value = state;
    if (!source_identity_hash_entity(entity, result)) return false;
    state = result.value;
    return true;
}
} // namespace detail

std::uint64_t support_receiver_entity_fingerprint(const ExtrusionEntity& entity)
{
    std::uint64_t value = 1469598103934665603ULL;
    return detail::append_support_receiver_entity_identity(entity, value) ? value : 0;
}

namespace {

std::atomic<std::uint64_t> next_generation{1};

struct TreeFoundationFingerprint {
    std::uint64_t value = 1469598103934665603ULL;
    template<class T> void add(const T& item)
    {
        const auto* bytes = reinterpret_cast<const unsigned char*>(&item);
        for (std::size_t index = 0; index < sizeof(T); ++index) {
            value ^= bytes[index];
            value *= 1099511628211ULL;
        }
    }
    void points(const Points& points)
    {
        add(points.size());
        for (const Point& point : points) {
            add(point.x());
            add(point.y());
        }
    }
};

bool tree_foundation_positive_finite(double value) { return std::isfinite(value) && value > 0.; }

std::uint64_t region_fingerprint(const ExPolygon& polygon)
{
    TreeFoundationFingerprint result;
    result.points(polygon.contour.points);
    result.add(polygon.holes.size());
    for (const Polygon& hole : polygon.holes)
        result.points(hole.points);
    return result.value;
}

void hash_cooling_domain(const TreeReceiverCoolingDomain& domain, TreeFoundationFingerprint& hash)
{
    hash.add(domain.complete);
    hash.add(domain.regions.size());
    for (const ExPolygon& region : domain.regions)
        hash.add(region_fingerprint(region));
}

// Compatibility streaming adapter: preserve every existing descriptor hash
// byte while sharing one executable-identity encoder with ordinary programs.
bool tree_foundation_hash_entity(const ExtrusionEntity& entity, TreeFoundationFingerprint& result)
{
    return detail::append_support_receiver_entity_identity(entity, result.value);
}

bool tree_foundation_hash_path(const ExtrusionPath& path, TreeFoundationFingerprint& result)
{
    return tree_foundation_hash_entity(path, result);
}

std::uint64_t entity_fingerprint(const ExtrusionEntity& entity)
{
    return support_receiver_entity_fingerprint(entity);
}

std::uint64_t descriptor_fingerprint(const TreeReceiverDescriptor& descriptor, const SupportLayer& layer)
{
    const auto& metadata = *layer.tree_receiver_metadata;
    if (descriptor.entity == nullptr || descriptor.region_index >= metadata.regions.size())
        return 0;
    TreeFoundationFingerprint result;
    if (!tree_foundation_hash_entity(*descriptor.entity, result))
        return 0;
    result.add(layer.print_z);
    result.add(descriptor.region_index);
    result.add(region_fingerprint(metadata.regions[descriptor.region_index].nominal_region));
    result.add(metadata.regions[descriptor.region_index].has_generated_structure);
    result.add(descriptor.reference_spacing);
    result.add(descriptor.fill_pattern);
    result.add(descriptor.node_type);
    result.add(descriptor.dependency);
    result.add(descriptor.detachable);
    result.add(descriptor.resolved_style);
    result.add(descriptor.generation_rejections);
    result.add(descriptor.finalization_rejections);
    result.add(descriptor.complete_region_mapping);
    result.add(descriptor.cooling_status);
    hash_cooling_domain(metadata.cooling_domain, result);
    result.add(descriptor.protection_index);
    result.add(descriptor.protection_index < metadata.protection_proofs.size() ?
        metadata.protection_proofs[descriptor.protection_index].geometry_fingerprint : std::uint64_t(0));
    result.add(descriptor.predecessors.size());
    for (const TreeReceiverPredecessor& predecessor : descriptor.predecessors) {
        result.add(predecessor.root_index);
        result.add(predecessor.geometry_fingerprint);
    }
    return result.value;
}

bool pure_planar_body(const ExtrusionEntity& entity, std::vector<const ExtrusionPath*>& leaves, unsigned depth = 0)
{
    if (depth > 128)
        return false;
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity)) {
        TreeFoundationFingerprint unused;
        // Inspect final metadata as well as the producer's local eligibility
        // facts. The general set_overhang_degree() API intentionally ignores
        // erSupportMaterial, so an unexpected direct marker must not quietly
        // impersonate a conventional interior after loading or post-processing.
        if (path->role() != erSupportMaterial || path->overhang_degree != 0. || !tree_foundation_hash_path(*path, unused))
            return false;
        leaves.push_back(path);
        return true;
    }
    if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity)) {
        if (multi->paths.empty())
            return false;
        for (const ExtrusionPath& path : multi->paths)
            if (!pure_planar_body(path, leaves, depth + 1))
                return false;
        return true;
    }
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        if (collection->no_sort || collection->entities.empty())
            return false;
        for (const ExtrusionEntity* child : collection->entities)
            if (child == nullptr || !pure_planar_body(*child, leaves, depth + 1))
                return false;
        return true;
    }
    return false; // A loop is a wall, even if its extrusion role says support.
}

bool pure_planar_shell(const ExtrusionEntity& entity, unsigned depth = 0)
{
    if (depth > 128)
        return false;
    if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity)) {
        // _make_loops emits one conventional path per root loop. A compound
        // loop is a different execution contract: aggregate positive E cannot
        // prove that each constituent wall actually completed. Keep the first
        // receipt adapter on the native single-path root representation.
        if (loop->paths.size() != 1)
            return false;
        for (const ExtrusionPath& path : loop->paths) {
            TreeFoundationFingerprint unused;
            if (path.role() != erSupportMaterial || path.overhang_degree != 0. || !tree_foundation_hash_path(path, unused))
                return false;
        }
        return true;
    }
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        if (collection->no_sort || collection->empty())
            return false;
        for (const ExtrusionEntity* child : collection->entities)
            if (child == nullptr || !pure_planar_shell(*child, depth + 1))
                return false;
        return true;
    }
    std::vector<const ExtrusionPath*> leaves;
    return pure_planar_body(entity, leaves, depth);
}

bool region_has_structure(const SupportLayer& layer, std::size_t region_index)
{
    const auto& metadata = *layer.tree_receiver_metadata;
    const TreeReceiverRegion& region = metadata.regions[region_index];
    if (region.kind != TreeReceiverRegionKind::Base || !region.has_generated_structure || region.nominal_region.empty() ||
        region.geometry_fingerprint != region_fingerprint(region.nominal_region))
        return false;
    // Match the same island's generated structure. A different printed island
    // cannot turn an empty or filtered region into a valid nominal foundation.
    for (const std::size_t record_index : region.structure_record_indices) {
        if (record_index >= metadata.generated_entities.size())
            return false;
        const TreeReceiverGeneratedEntity& record = metadata.generated_entities[record_index];
        if (record.region_index != region_index || record.entity == nullptr ||
            record.finalized_geometry_fingerprint == 0)
            continue;
        if (record.finalized_root_index < layer.support_fills.size() &&
            layer.support_fills.entities[record.finalized_root_index] == record.entity &&
            record.finalized_geometry_fingerprint == entity_fingerprint(*record.entity))
            return true;
    }
    return false;
}

bool upper_guard_source(SupportFlushPathSource source)
{
    switch (source) {
    case SupportFlushPathSource::TopContact:
    case SupportFlushPathSource::BottomContact:
    case SupportFlushPathSource::Interface:
    case SupportFlushPathSource::InterfaceAsBase:
    case SupportFlushPathSource::BaseInterface:
    case SupportFlushPathSource::Transition:
    case SupportFlushPathSource::Ironing:
    case SupportFlushPathSource::Unknown:
    case SupportFlushPathSource::Mixed:
    case SupportFlushPathSource::TreeRepair:
        return true;
    default:
        return false;
    }
}

bool upper_guard(const SupportLayer& layer, std::size_t root)
{
    const ExtrusionEntity* entity = layer.support_fills.entities[root];
    return entity == nullptr || entity->role() == erSupportMaterialInterface ||
        upper_guard_source(layer.support_fills.support_flush_source(root));
}

std::uint64_t protection_proof_fingerprint(const TreeReceiverProtectionProof& proof, std::uint64_t seal)
{
    TreeFoundationFingerprint hash;
    hash.add(seal);
    hash.add(proof.source_generation);
    hash.add(proof.region_index);
    hash.add(proof.component_id);
    hash.add(proof.region_scoped);
    hash.add(proof.roots.size());
    for (const auto& root : proof.roots) {
        hash.add(root.root_index);
        hash.add(root.geometry_fingerprint);
        hash.add(root.source);
    }
    return hash.value;
}

// A seal is an identity/facts check, NOT a second geometric inference. The
// expensive exact component closure is built once below. Revalidation hashes
// every current root and every producer fact, including roots outside a given
// receiver's local guard list, so a stale mapping cannot keep a valid stamp.
std::uint64_t protection_layer_seal(const SupportLayer& layer)
{
    const auto& metadata = *layer.tree_receiver_metadata;
    TreeFoundationFingerprint hash;
    hash.add(metadata.source_generation);
    hash.add(metadata.resolved_style);
    hash.add(reinterpret_cast<std::uintptr_t>(metadata.native_continuity.get()));
    hash_cooling_domain(metadata.cooling_domain, hash);
    hash.add(layer.print_z);
    hash.add(layer.support_fills.no_sort);
    hash.add(layer.support_fills.size());
    for (std::size_t index = 0; index < layer.support_fills.size(); ++index) {
        const ExtrusionEntity* entity = layer.support_fills.entities[index];
        if (entity == nullptr)
            return 0;
        const auto fingerprint = entity_fingerprint(*entity);
        if (fingerprint == 0)
            return 0;
        hash.add(reinterpret_cast<std::uintptr_t>(entity));
        hash.add(layer.support_fills.support_flush_source(index));
        hash.add(fingerprint);
    }
    hash.add(metadata.regions.size());
    for (const TreeReceiverRegion& region : metadata.regions) {
        hash.add(region_fingerprint(region.nominal_region));
        hash.add(region.kind);
        hash.add(region.has_generated_structure);
        hash.add(region.program_generation_complete);
        hash.add(region.native_infill_generation_complete);
        hash.add(region.program_obligations);
    }
    hash.add(metadata.generated_entities.size());
    for (const TreeReceiverGeneratedEntity& record : metadata.generated_entities) {
        hash.add(reinterpret_cast<std::uintptr_t>(record.entity));
        hash.add(record.source);
        hash.add(record.region_index);
        hash.add(record.reference_spacing);
        hash.add(record.fill_pattern);
        hash.add(record.node_type);
        hash.add(record.dependency);
        hash.add(record.detachable);
        hash.add(record.generation_rejections);
        hash.add(record.complete_region_mapping);
        hash.add(record.finalized_root_index);
        hash.add(record.finalized_geometry_fingerprint);
    }
    // Bind the cached per-root verdict as well as its original domain/facts.
    // Export may reuse an already validated immutable generation, but cannot
    // carry a Clear verdict across changed cooling evidence or final geometry.
    hash.add(metadata.descriptors.size());
    for (const TreeReceiverDescriptor& descriptor : metadata.descriptors) {
        hash.add(descriptor.cooling_status);
    }
    hash.add(metadata.protection_global_fallback);
    for (const auto* indices : {&metadata.protection_region_components,
                                &metadata.protection_root_components, &metadata.protection_guard_indices}) {
        hash.add(indices->size());
        for (const std::size_t index : *indices)
            hash.add(index);
    }
    return hash.value;
}

bool domains_touch(const ExPolygons& lhs, const ExPolygons& rhs)
{
    // Positive-area overlap and containment are handled by exact clipping.
    // Also retain shared edges/points: a zero-area common boundary must not
    // falsely separate a roof from the base domain it was partitioned from.
    if (!intersection_ex(lhs, rhs).empty())
        return true;
    for (const ExPolygon& a : lhs)
        for (const ExPolygon& b : rhs) {
            if (!get_extents(a).overlap(get_extents(b)))
                continue;
            const Lines alines = a.lines(), blines = b.lines();
            for (const Line& first : alines)
                for (const Line& second : blines)
                    if (first.a != first.b && second.a != second.b &&
                        Geometry::segments_intersect(first.a, first.b, second.a, second.b))
                        return true;
        }
    return false;
}

void finalize_protection_metadata(SupportLayer& layer)
{
    auto& metadata = *layer.tree_receiver_metadata;
    const std::size_t missing = std::numeric_limits<std::size_t>::max();
    metadata.protection_seal = 0;
    metadata.protection_proofs.assign(metadata.regions.size(), TreeReceiverProtectionProof{});
    metadata.protection_region_components.assign(metadata.regions.size(), missing);
    metadata.protection_root_components.assign(layer.support_fills.size(), missing);
    metadata.protection_guard_indices.clear();
    // Organic keeps one indivisible Base cohort even across independent cores.
    // Its sole program must retain the protection window of every component.
    metadata.protection_global_fallback = layer.support_fills.no_sort ||
        (metadata.resolved_style == smsTreeOrganic &&
         std::count_if(metadata.regions.begin(), metadata.regions.end(), [](const TreeReceiverRegion& region) {
             return region.kind == TreeReceiverRegionKind::Base;
         }) > 1);
    std::vector<std::vector<std::size_t>> owners(layer.support_fills.size());
    std::vector<bool> complete(layer.support_fills.size(), true);
    std::vector<std::uint64_t> fingerprints(layer.support_fills.size(), 0);
    for (std::size_t root = 0; root < layer.support_fills.size(); ++root) {
        const ExtrusionEntity* entity = layer.support_fills.entities[root];
        if (entity == nullptr || (fingerprints[root] = entity_fingerprint(*entity)) == 0)
            return; // An unhashable protected root cannot become an empty proof.
        if (upper_guard(layer, root))
            metadata.protection_guard_indices.push_back(root);
        const auto source = layer.support_fills.support_flush_source(root);
        if (source == SupportFlushPathSource::Unknown || source == SupportFlushPathSource::Mixed ||
            source == SupportFlushPathSource::TreeRepair || source == SupportFlushPathSource::Transition ||
            entity->role() == erMixed)
            metadata.protection_global_fallback = true;
    }
    for (const TreeReceiverGeneratedEntity& record : metadata.generated_entities) {
        if (record.finalized_root_index >= owners.size() || record.region_index >= metadata.regions.size()) {
            metadata.protection_global_fallback = true;
            continue;
        }
        const std::size_t root = record.finalized_root_index;
        owners[root].push_back(record.region_index);
        complete[root] = complete[root] && record.complete_region_mapping &&
            record.source == layer.support_fills.support_flush_source(root) &&
            record.entity == layer.support_fills.entities[root] &&
            record.finalized_geometry_fingerprint == fingerprints[root];
        if (record.dependency == TreeReceiverDependency::OrderedAncestor ||
            (record.source == SupportFlushPathSource::TreeBodyInfill && record.dependency == TreeReceiverDependency::Unknown))
            metadata.protection_global_fallback = true;
    }
    for (std::size_t root = 0; root < owners.size(); ++root) {
        auto& regions = owners[root];
        std::sort(regions.begin(), regions.end());
        regions.erase(std::unique(regions.begin(), regions.end()), regions.end());
        if (!complete[root] || regions.empty())
            metadata.protection_global_fallback = true;
    }
    for (const TreeReceiverRegion& region : metadata.regions)
        if (region.kind == TreeReceiverRegionKind::Unknown || region.nominal_region.empty())
            metadata.protection_global_fallback = true;

    std::vector<bool> active_regions(metadata.regions.size(), false);
    bool any_active = false;
    for (const TreeReceiverDescriptor& descriptor : metadata.descriptors)
        if (descriptor.source_generation != 0 && descriptor.detachable &&
            tree_receiver_effective_rejections(descriptor) == TreeReceiverRejection::None &&
            descriptor.region_index < active_regions.size()) {
            active_regions[descriptor.region_index] = true;
            any_active = true;
        }
    // Whole Base programs also require protection windows when there is no
    // detachable interior (notably native hollow ordered shells). This only
    // enables proof construction; source, cooling and actual foundation gates
    // remain mandatory in TreeReceiverProgram and authorize no geometry here.
    for (std::size_t region = 0; region < metadata.regions.size(); ++region)
        if (metadata.regions[region].kind == TreeReceiverRegionKind::Base &&
            metadata.regions[region].program_generation_complete &&
            metadata.regions[region].has_generated_structure) {
            active_regions[region] = true;
            any_active = true;
        }
    if (!any_active) {
        // Retain a complete seal for diagnostics, but do not clip a component
        // graph or copy guard recipes for a layer with no detachable interiors.
        metadata.protection_global_fallback = true;
        metadata.protection_seal = protection_layer_seal(layer);
        return;
    }

    if (!metadata.protection_global_fallback) {
        std::vector<ExPolygons> domains(metadata.regions.size());
        std::vector<std::size_t> parent(metadata.regions.size());
        for (std::size_t region = 0; region < domains.size(); ++region) {
            parent[region] = region;
            domains[region].push_back(metadata.regions[region].nominal_region);
        }
        const auto find = [&](std::size_t region) {
            while (parent[region] != region) {
                parent[region] = parent[parent[region]];
                region = parent[region];
            }
            return region;
        };
        const auto join = [&](std::size_t lhs, std::size_t rhs) {
            lhs = find(lhs); rhs = find(rhs);
            if (lhs != rhs)
                parent[std::max(lhs, rhs)] = std::min(lhs, rhs);
        };
        for (std::size_t root = 0; root < owners.size(); ++root) {
            // The complete root footprint is added to EVERY attested owner.
            // This only enlarges conservative ordering associations. It does
            // not enlarge the separate legal nominal foundation domains.
            Polygons query;
            receiver_motion_footprint(*layer.support_fills.entities[root], query);
            const ExPolygons footprint = union_ex(query);
            if (footprint.empty()) {
                metadata.protection_global_fallback = true;
                break;
            }
            for (const std::size_t region : owners[root]) {
                join(owners[root].front(), region); // A shared root closes all owners.
                domains[region].insert(domains[region].end(), footprint.begin(), footprint.end());
            }
        }
        if (!metadata.protection_global_fallback) {
            std::vector<BoundingBox> bounds;
            bounds.reserve(domains.size());
            for (ExPolygons& domain : domains) {
                domain = union_ex(domain);
                bounds.push_back(get_extents(domain));
            }
            for (std::size_t a = 0; a < domains.size(); ++a)
                for (std::size_t b = a + 1; b < domains.size(); ++b)
                    if (find(a) != find(b) && bounds[a].overlap(bounds[b]) && domains_touch(domains[a], domains[b]))
                        join(a, b);
            for (std::size_t region = 0; region < domains.size(); ++region)
                metadata.protection_region_components[region] = find(region);
            for (std::size_t root = 0; root < owners.size(); ++root)
                metadata.protection_root_components[root] = find(owners[root].front());
        }
    }
    metadata.protection_seal = protection_layer_seal(layer);
    if (metadata.protection_seal == 0)
        return;
    for (std::size_t region = 0; region < metadata.regions.size(); ++region) {
        if (!active_regions[region])
            continue;
        TreeReceiverProtectionProof& proof = metadata.protection_proofs[region];
        proof.source_generation = metadata.source_generation;
        proof.region_index = region;
        proof.region_scoped = !metadata.protection_global_fallback;
        proof.component_id = metadata.protection_region_components[region];
        for (const std::size_t root : metadata.protection_guard_indices)
            if (!proof.region_scoped || metadata.protection_root_components[root] == proof.component_id)
                proof.roots.push_back({root, fingerprints[root], layer.support_fills.support_flush_source(root)});
        proof.geometry_fingerprint = protection_proof_fingerprint(proof, metadata.protection_seal);
    }
}

} // namespace

std::uint64_t tree_support_entity_fingerprint(const ExtrusionEntity& entity)
{
    return entity_fingerprint(entity);
}

const TreeReceiverProtectionProof* tree_receiver_protection(const SupportLayer& layer,
    std::size_t root_index, std::uint64_t expected_generation) noexcept
{
    const TreeReceiverDescriptor* descriptor = tree_receiver_descriptor(layer, root_index);
    if (descriptor == nullptr || (expected_generation != 0 && descriptor->source_generation != expected_generation))
        return nullptr;
    const auto& metadata = *layer.tree_receiver_metadata;
    if (descriptor->protection_index >= metadata.protection_proofs.size())
        return nullptr;
    const auto& proof = metadata.protection_proofs[descriptor->protection_index];
    return proof.source_generation == descriptor->source_generation && proof.region_index == descriptor->region_index ?
        &proof : nullptr;
}

bool validate_tree_protection_metadata(const SupportLayer& layer, std::uint64_t expected_generation)
{
    if (!layer.tree_receiver_metadata || !layer.tree_receiver_metadata->finalized)
        return false;
    const auto& metadata = *layer.tree_receiver_metadata;
    return metadata.source_generation != 0 &&
        (expected_generation == 0 || metadata.source_generation == expected_generation) &&
        metadata.protection_seal != 0 && metadata.protection_proofs.size() == metadata.regions.size() &&
        metadata.protection_region_components.size() == metadata.regions.size() &&
        metadata.protection_root_components.size() == layer.support_fills.size() &&
        protection_layer_seal(layer) == metadata.protection_seal;
}

bool validate_tree_region_protection(const SupportLayer& layer, std::size_t region_index,
    std::uint64_t expected_generation, std::uint64_t expected_proof_fingerprint, bool metadata_already_validated)
{
    if (!layer.tree_receiver_metadata || !layer.tree_receiver_metadata->finalized ||
        (!metadata_already_validated && !validate_tree_protection_metadata(layer, expected_generation)))
        return false;
    const auto& metadata = *layer.tree_receiver_metadata;
    if (metadata.source_generation == 0 || (expected_generation != 0 && metadata.source_generation != expected_generation) ||
        region_index >= metadata.protection_proofs.size() || region_index >= metadata.protection_region_components.size())
        return false;
    const auto& proof = metadata.protection_proofs[region_index];
    if (metadata.protection_seal == 0 || proof.geometry_fingerprint == 0 ||
        proof.source_generation != metadata.source_generation || proof.region_index != region_index ||
        (expected_proof_fingerprint != 0 && proof.geometry_fingerprint != expected_proof_fingerprint) ||
        proof.component_id != metadata.protection_region_components[region_index] ||
        proof.region_scoped == metadata.protection_global_fallback ||
        protection_proof_fingerprint(proof, metadata.protection_seal) != proof.geometry_fingerprint)
        return false;
    std::size_t guard_index = 0;
    for (const std::size_t root : metadata.protection_guard_indices) {
        if (root >= layer.support_fills.size() || root >= metadata.protection_root_components.size() || !upper_guard(layer, root))
            return false;
        if (proof.region_scoped && metadata.protection_root_components[root] != proof.component_id)
            continue;
        if (guard_index >= proof.roots.size())
            return false;
        const TreeReceiverProtectionRoot& guard = proof.roots[guard_index++];
        const ExtrusionEntity* entity = layer.support_fills.entities[root];
        if (guard.root_index != root || entity == nullptr || guard.geometry_fingerprint == 0 ||
            guard.source != layer.support_fills.support_flush_source(root) ||
            guard.geometry_fingerprint != entity_fingerprint(*entity))
            return false;
    }
    return guard_index == proof.roots.size();
}

bool validate_tree_receiver_protection(const SupportLayer& layer, std::size_t root_index,
    std::uint64_t expected_generation, std::uint64_t expected_proof_fingerprint, bool metadata_already_validated)
{
    const auto* descriptor = tree_receiver_descriptor(layer, root_index);
    return descriptor != nullptr && descriptor->geometry_fingerprint != 0 &&
        descriptor->geometry_fingerprint == descriptor_fingerprint(*descriptor, layer) &&
        validate_tree_region_protection(layer, descriptor->region_index, expected_generation,
            expected_proof_fingerprint, metadata_already_validated);
}

static std::uint64_t allocate_tree_generation()
{
    const auto generation = next_generation.fetch_add(1, std::memory_order_relaxed);
    return generation != 0 ? generation : next_generation.fetch_add(1, std::memory_order_relaxed);
}

static void finalize_tree_layer(SupportLayer& layer, std::uint64_t generation)
{
    auto& metadata = *layer.tree_receiver_metadata;
    metadata.finalized = false;
    metadata.source_generation = generation;
    metadata.descriptors.assign(layer.support_fills.size(), TreeReceiverDescriptor{});
    std::unordered_map<const ExtrusionEntity*, std::size_t> root_indices;
    for (std::size_t index = 0; index < layer.support_fills.size(); ++index)
        root_indices.emplace(layer.support_fills.entities[index], index);
    for (TreeReceiverRegion& region : metadata.regions) {
        region.geometry_fingerprint = region_fingerprint(region.nominal_region);
        region.nominal_bounds = get_extents(region.nominal_region.contour.points);
        region.structure_record_indices.clear();
        region.shell_record_indices.clear();
    }
    // Default every unrecorded path to Unknown. Protected geometry remains
    // printable, while a missing identity can never impersonate tree infill.
    layer.support_fills.set_support_flush_source(0, layer.support_fills.size(), SupportFlushPathSource::Unknown);
    for (TreeReceiverGeneratedEntity& record : metadata.generated_entities) {
        record.finalized_geometry_fingerprint = 0;
        record.finalized_root_index = std::numeric_limits<std::size_t>::max();
        if (record.region_index < metadata.regions.size() &&
            (record.source == SupportFlushPathSource::TreeBranchShell ||
             (metadata.resolved_style == smsTreeOrganic && record.source == SupportFlushPathSource::OrganicContour)))
            metadata.regions[record.region_index].shell_record_indices.push_back(
                std::size_t(&record - metadata.generated_entities.data()));
        const auto found = root_indices.find(record.entity);
        if (found == root_indices.end() || record.entity == nullptr)
            continue;
        const std::size_t index = found->second;
        record.finalized_root_index = index;
        layer.support_fills.set_support_flush_source(index, index + 1, record.source);
        record.finalized_geometry_fingerprint = entity_fingerprint(*record.entity);
        if (record.region_index < metadata.regions.size() && record.finalized_geometry_fingerprint != 0)
            metadata.regions[record.region_index].structure_record_indices.push_back(
                std::size_t(&record - metadata.generated_entities.data()));
    }
    // Bind descriptors only after every shell has obtained its FINAL root
    // index. Native nearest-neighbor sorting may put a shell on either side of
    // its interior; its generation-time vector position proves no ordering.
    for (const TreeReceiverGeneratedEntity& record : metadata.generated_entities) {
        if (record.source != SupportFlushPathSource::TreeBodyInfill ||
            record.finalized_root_index >= metadata.descriptors.size())
            continue;
        const std::size_t index = record.finalized_root_index;
        TreeReceiverDescriptor& descriptor = metadata.descriptors[index];
        const bool ambiguous_body_owner = descriptor.source_generation != 0;
        static_cast<TreeReceiverGeneratedEntity&>(descriptor) = record;
        descriptor.root_entity_index = index;
        descriptor.source_generation = metadata.source_generation;
        descriptor.resolved_style = metadata.resolved_style;
        if (ambiguous_body_owner) {
            // A future merged interior needs an explicit multi-domain flow and
            // capacity recipe. Sharing a protected root can close components,
            // but multiple independent body producer records cannot silently
            // overwrite one another's spacing/obligations in this descriptor.
            descriptor.detachable = false;
            descriptor.finalization_rejections |= TreeReceiverRejection::IdentityBinding;
        }
        // Scope the original coarse Cooling fact only AFTER simplification
        // and final direct-root binding. The proof covers the WHOLE source
        // group: one crossing leaf protects every leaf in that group. It
        // neither splits native paths nor creates a structural protocol.
        // Missing producer evidence retains every old Cooling rejection.
        if (metadata.cooling_domain.complete || tree_receiver_has_rejection(
                record.generation_rejections, TreeReceiverRejection::CoolingObligation)) {
            descriptor.cooling_status = TreeReceiverCoolingStatus::Unproven;
            std::vector<const ExtrusionPath*> leaves;
            if (record.complete_region_mapping && record.finalized_geometry_fingerprint != 0 &&
                record.region_index < metadata.regions.size() &&
                metadata.regions[record.region_index].kind == TreeReceiverRegionKind::Base &&
                pure_planar_body(*record.entity, leaves))
                descriptor.cooling_status = prove_tree_receiver_cooling(
                    metadata.cooling_domain, leaves, record.reference_spacing);
        }
        // The interior-only fallback obeys the same section gate as complete
        // tree programs. Filtering never removes its original native paths.
        if (record.region_index >= metadata.regions.size() ||
            !tree_receiver_section_eligible(tree_receiver_section_area_mm2(
                metadata.regions[record.region_index].nominal_region)))
            descriptor.finalization_rejections |= TreeReceiverRejection::SmallCrossSection;
        // Whole-island structural/bearing risks also protect the interior-only
        // fallback; a rejected program cannot lend its risky inner paths.
        if (record.region_index < metadata.regions.size())
            descriptor.finalization_rejections |= TreeReceiverRejection(
                std::uint32_t(metadata.regions[record.region_index].program_obligations) &
                (std::uint32_t(TreeReceiverRejection::StructuralObligation) |
                 std::uint32_t(TreeReceiverRejection::InsufficientBearing)));
        if (tree_receiver_effective_rejections(descriptor) != TreeReceiverRejection::None)
            descriptor.detachable = false;
        if (record.finalized_geometry_fingerprint == 0 ||
            layer.support_fills.support_flush_source(index) != SupportFlushPathSource::TreeBodyInfill)
            descriptor.finalization_rejections |= TreeReceiverRejection::IdentityBinding;
        if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(record.entity))
            if (collection->no_sort)
                descriptor.finalization_rejections |= TreeReceiverRejection::OrderedDependency;
        if (descriptor.region_index < metadata.regions.size()) {
            if (metadata.regions[descriptor.region_index].kind != TreeReceiverRegionKind::Base) {
                // Source ownership is explicit: a Roof/Floor domain is never
                // a body producer, even if a malformed record uses that tag.
                descriptor.detachable = false;
                descriptor.finalization_rejections |= TreeReceiverRejection::IdentityBinding;
            }
            const auto& shell_records = metadata.regions[descriptor.region_index].shell_record_indices;
            if (descriptor.dependency == TreeReceiverDependency::SameLayerPredecessor && descriptor.detachable) {
                for (const std::size_t shell_record_index : shell_records) {
                    const TreeReceiverGeneratedEntity& shell = metadata.generated_entities[shell_record_index];
                    if (shell.finalized_root_index >= layer.support_fills.size() ||
                        shell.finalized_geometry_fingerprint == 0 || shell.finalized_root_index == index ||
                        layer.support_fills.entities[shell.finalized_root_index] != shell.entity) {
                        descriptor.detachable = false;
                        descriptor.finalization_rejections |= TreeReceiverRejection::IdentityBinding;
                        break;
                    }
                    descriptor.predecessors.push_back({shell.finalized_root_index, shell.finalized_geometry_fingerprint});
                }
                std::sort(descriptor.predecessors.begin(), descriptor.predecessors.end(),
                    [](const TreeReceiverPredecessor& lhs, const TreeReceiverPredecessor& rhs) {
                        return lhs.root_index < rhs.root_index;
                    });
                if (descriptor.predecessors.empty() ||
                    std::adjacent_find(descriptor.predecessors.begin(), descriptor.predecessors.end(),
                        [](const TreeReceiverPredecessor& lhs, const TreeReceiverPredecessor& rhs) {
                            return lhs.root_index == rhs.root_index;
                        }) != descriptor.predecessors.end())
                {
                    descriptor.detachable = false;
                    descriptor.finalization_rejections |= TreeReceiverRejection::IdentityBinding;
                }
            } else if (descriptor.dependency == TreeReceiverDependency::None && !shell_records.empty()) {
                descriptor.detachable = false;
                descriptor.finalization_rejections |= TreeReceiverRejection::IdentityBinding;
            }
        } else {
            descriptor.detachable = false;
            descriptor.finalization_rejections |= TreeReceiverRejection::IdentityBinding;
        }
    }
    // Protection proofs contain the layer seal, and descriptor hashes contain
    // their proof stamp. Build in this order to avoid sealing an unfinished or
    // self-referential graph. Export only hashes the frozen result.
    finalize_protection_metadata(layer);
    for (TreeReceiverDescriptor& descriptor : metadata.descriptors)
        if (descriptor.source_generation != 0) {
            descriptor.protection_index = descriptor.region_index;
            descriptor.geometry_fingerprint = descriptor_fingerprint(descriptor, layer);
        }
    metadata.finalized = true;
    metadata.programs.clear();
}

void finalize_tree_receiver_metadata(SupportLayer& layer, bool defer_programs)
{
    if (!layer.tree_receiver_metadata) return;
    finalize_tree_layer(layer, allocate_tree_generation());
    if (!defer_programs) finalize_tree_receiver_programs(layer);
}

void TreeReceiverPreparation::finalize(PrintObject& object)
{
    const auto& layers = object.support_layers();
    const SupportLayer* anchor = nullptr;
    bool unchanged = m_generations.size() == layers.size();
    for (std::size_t i = 0; i < layers.size(); ++i) {
        const auto& layer = *layers[i];
        const auto* metadata = layer.tree_receiver_metadata.get();
        if (metadata) {
            if (layer.object() != &object || metadata->resolved_style != smsTreeStrong ||
                native_tree_continuity_admission(layer) != TreeProgramAdmission::NativeResearch ||
                (anchor && metadata->native_continuity != anchor->tree_receiver_metadata->native_continuity)) {
                anchor = nullptr;
                break;
            }
            anchor = &layer;
        }
        // The seal includes final root identities, producer records, nominal
        // regions, cooling evidence and the protection component mapping.
        unchanged = unchanged && (metadata ?
            m_generations[i] != 0 && validate_tree_protection_metadata(layer, m_generations[i]) :
            m_generations[i] == 0);
    }
    if (anchor && unchanged && native_tree_continuity_stack_valid(object, *anchor))
        return;

    m_generations.clear();
    if (!anchor) {
        for (auto* layer : layers) finalize_tree_receiver_metadata(*layer);
        return;
    }

    // Allocate in layer order. First finish all layer-local bindings and
    // protection proofs, then share one fresh stack check across programs.
    std::vector<std::uint64_t> generations(layers.size());
    for (std::size_t i = 0; i < layers.size(); ++i)
        if (layers[i]->tree_receiver_metadata) generations[i] = allocate_tree_generation();
    tbb::parallel_for(std::size_t(0), layers.size(), [&](std::size_t i) {
        if (object.print()->canceled()) throw CanceledException();
        if (generations[i]) finalize_tree_layer(*layers[i], generations[i]);
    });
    const auto scope = detail::make_native_tree_stack_validation_scope(object, *anchor);
    if (!scope) {
        for (auto* layer : layers) finalize_tree_receiver_programs(*layer);
        return;
    }
    tbb::parallel_for(std::size_t(0), layers.size(), [&](std::size_t i) {
        if (object.print()->canceled()) throw CanceledException();
        if (generations[i]) detail::finalize_tree_receiver_programs_scoped(*layers[i], scope.get());
    });
    m_generations = std::move(generations);
}

bool validate_tree_receiver_predecessors(const SupportLayer& layer, std::size_t root_index,
                                         std::uint64_t expected_generation)
{
    const TreeReceiverDescriptor* descriptor = tree_receiver_descriptor(layer, root_index);
    if (descriptor == nullptr || !descriptor->detachable ||
        (expected_generation != 0 && expected_generation != descriptor->source_generation) ||
        layer.support_fills.support_flush_source(root_index) != SupportFlushPathSource::TreeBodyInfill ||
        descriptor->geometry_fingerprint == 0 ||
        descriptor->geometry_fingerprint != descriptor_fingerprint(*descriptor, layer))
        return false;
    const auto& metadata = *layer.tree_receiver_metadata;
    if (descriptor->region_index >= metadata.regions.size())
        return false;
    const auto& shell_records = metadata.regions[descriptor->region_index].shell_record_indices;
    if (descriptor->dependency == TreeReceiverDependency::None)
        return descriptor->predecessors.empty() && shell_records.empty();
    if (descriptor->dependency != TreeReceiverDependency::SameLayerPredecessor ||
        descriptor->predecessors.empty() || descriptor->predecessors.size() != shell_records.size())
        return false;

    // Validate completeness against producer identities, not merely the list
    // supplied by the reservation. Missing/mixed/self/cross-island shell roots
    // cannot shrink an execution obligation into an apparently valid subset.
    std::size_t previous_index = std::numeric_limits<std::size_t>::max();
    for (const TreeReceiverPredecessor& predecessor : descriptor->predecessors) {
        if (predecessor.root_index >= layer.support_fills.size() || predecessor.root_index == root_index ||
            predecessor.geometry_fingerprint == 0 ||
            (previous_index != std::numeric_limits<std::size_t>::max() && predecessor.root_index <= previous_index) ||
            layer.support_fills.support_flush_source(predecessor.root_index) != SupportFlushPathSource::TreeBranchShell)
            return false;
        previous_index = predecessor.root_index;
        const ExtrusionEntity* shell = layer.support_fills.entities[predecessor.root_index];
        if (shell == nullptr || predecessor.geometry_fingerprint != entity_fingerprint(*shell) ||
            !pure_planar_shell(*shell))
            return false;
    }
    for (const std::size_t record_index : shell_records) {
        if (record_index >= metadata.generated_entities.size())
            return false;
        const TreeReceiverGeneratedEntity& shell = metadata.generated_entities[record_index];
        if (shell.source != SupportFlushPathSource::TreeBranchShell || shell.region_index != descriptor->region_index ||
            shell.finalized_root_index >= layer.support_fills.size() ||
            layer.support_fills.entities[shell.finalized_root_index] != shell.entity)
            return false;
        const auto found = std::lower_bound(descriptor->predecessors.begin(), descriptor->predecessors.end(),
            shell.finalized_root_index, [](const TreeReceiverPredecessor& predecessor, std::size_t index) {
                return predecessor.root_index < index;
            });
        if (found == descriptor->predecessors.end() || found->root_index != shell.finalized_root_index ||
            found->geometry_fingerprint != shell.finalized_geometry_fingerprint)
            return false;
    }
    return true;
}

const TreeReceiverDescriptor* tree_receiver_descriptor(const SupportLayer& layer, std::size_t root_index) noexcept
{
    if (!layer.tree_receiver_metadata || !layer.tree_receiver_metadata->finalized)
        return nullptr;
    const auto& metadata = *layer.tree_receiver_metadata;
    // Legacy single-root borrowing must never publish a prediction-only tree
    // stack. The whole-program API has its own explicit trial opt-in.
    if (root_index >= metadata.descriptors.size() || root_index >= layer.support_fills.size())
        return nullptr;
    const TreeReceiverDescriptor& descriptor = metadata.descriptors[root_index];
    return descriptor.source_generation != 0 && descriptor.source_generation == metadata.source_generation &&
        descriptor.root_entity_index == root_index && descriptor.entity == layer.support_fills.entities[root_index] ?
        &descriptor : nullptr;
}

FoundationResult evaluate_tree_support_foundation(const PrintObject& object, const SupportLayer& current,
                                                  std::size_t root_index, std::uint64_t expected_generation)
{
    const TreeReceiverDescriptor* descriptor = tree_receiver_descriptor(current, root_index);
    const auto& config = object.config();
    const SupportMaterialStyle resolved_style = SupportParameters::resolve_style(object);
    // TreeSupport.hpp's producer enum is eCircle=0, eSquare=1, ePolygon=2.
    // Keep this adapter independent of the large generator header, but reject
    // any future/unknown category until its generation contract is reviewed.
    if (descriptor == nullptr || current.object() != &object || current.support_type != stInnerTree ||
        !is_tree(config.support_type.value) || config.support_filament.value != 0 ||
        (resolved_style != smsTreeHybrid && resolved_style != smsTreeStrong) ||
        (resolved_style == smsTreeStrong && config.tree_support_organic_validate_repair.value) ||
        descriptor->resolved_style != resolved_style || descriptor->node_type < 0 || descriptor->node_type > 2 ||
        descriptor->region_index >= current.tree_receiver_metadata->regions.size() ||
        current.tree_receiver_metadata->regions[descriptor->region_index].kind != TreeReceiverRegionKind::Base ||
        tree_receiver_effective_rejections(*descriptor) != TreeReceiverRejection::None ||
        (descriptor->dependency == TreeReceiverDependency::None &&
            (resolved_style != smsTreeHybrid || descriptor->node_type != 2)) ||
        !validate_tree_receiver_predecessors(current, root_index, expected_generation) ||
        (descriptor->fill_pattern != ipRectilinear && descriptor->fill_pattern != ipSupportBase) ||
        current.support_fills.support_flush_source(root_index) != SupportFlushPathSource::TreeBodyInfill ||
        (expected_generation != 0 && descriptor->source_generation != expected_generation) ||
        !tree_foundation_positive_finite(current.print_z) || !tree_foundation_positive_finite(descriptor->reference_spacing))
        return FoundationResult::UnsupportedGeometry;

    const auto layers = object.support_layers();
    auto current_it = std::lower_bound(layers.begin(), layers.end(), current.print_z - EPSILON,
        [](const SupportLayer* layer, double z) { return layer->print_z < z; });
    while (current_it != layers.end() && (*current_it)->print_z <= current.print_z + EPSILON && *current_it != &current)
        ++current_it;
    if (current_it == layers.end() || *current_it != &current)
        return FoundationResult::UnsupportedGeometry;
    if (current_it == layers.begin() || current.id() == 0)
        return FoundationResult::VerticalGap;
    std::vector<const ExtrusionPath*> leaves;
    if (!support_receiver_above_raft(*descriptor->entity, current, object) || !pure_planar_body(*descriptor->entity, leaves))
        return FoundationResult::UnsupportedGeometry;

    // This branch records the fill generator's real spacing at its source-layer
    // height. FillSupportBase truncates its float inset before Clipper; the dense
    // rectilinear branches use the same integer nominal radius as a strict
    // region-continuity test. Neither the sparse pitch nor a path's recomputed
    // flow spacing may replace this generation fact.
    const float raw_radius = float(scale_(descriptor->reference_spacing * 0.5));
    if (!tree_foundation_positive_finite(raw_radius) || double(raw_radius) >= double(std::numeric_limits<coord_t>::max()))
        return FoundationResult::UnsupportedGeometry;
    const coord_t nominal_radius = coord_t(raw_radius);
    if (nominal_radius <= 0)
        return FoundationResult::UnsupportedGeometry;
    for (const ExtrusionPath* path : leaves) {
        const Polygons footprint = receiver_motion_footprint(*path, float(nominal_radius), MotionFootprintBound::Outer);
        if (footprint.empty())
            return FoundationResult::UnsupportedGeometry;
        const BoundingBox footprint_bounds = get_extents(footprint);
        const double bottom_z = current.print_z - double(path->height);
        if (!std::isfinite(bottom_z) || bottom_z <= EPSILON)
            return FoundationResult::VerticalGap;
        const auto lower_it = std::lower_bound(layers.begin(), current_it, bottom_z - EPSILON,
            [](const SupportLayer* layer, double z) { return layer->print_z < z; });
        bool touching = false;
        bool nominal_region_available = false;
        ExPolygons foundation;
        for (auto it = lower_it; it != current_it && (*it)->print_z <= bottom_z + EPSILON; ++it) {
            const SupportLayer* lower = *it;
            touching = true;
            if (lower->print_z >= current.print_z || lower->support_type != stInnerTree ||
                !lower->tree_receiver_metadata || !lower->tree_receiver_metadata->finalized)
                continue;
            for (const TreeReceiverRegion& region : lower->tree_receiver_metadata->regions)
                nominal_region_available = nominal_region_available ||
                    (region.kind == TreeReceiverRegionKind::Base && region.has_generated_structure &&
                     !region.structure_record_indices.empty());
            for (std::size_t region = 0; region < lower->tree_receiver_metadata->regions.size(); ++region)
                if (lower->tree_receiver_metadata->regions[region].nominal_bounds.overlap(footprint_bounds) &&
                    region_has_structure(*lower, region))
                    foundation.push_back(lower->tree_receiver_metadata->regions[region].nominal_region);
        }
        if (!touching)
            return FoundationResult::VerticalGap;
        if (foundation.empty())
            return nominal_region_available ? FoundationResult::OutsideRegion : FoundationResult::MissingLayer;
        if (!diff(footprint, foundation).empty())
            return FoundationResult::OutsideRegion;
    }
    return FoundationResult::Supported;
}

} // namespace FlushReceiver
} // namespace Slic3r
