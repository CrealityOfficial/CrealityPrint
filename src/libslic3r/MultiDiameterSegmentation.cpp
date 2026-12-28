#include "MultiDiameterModel.hpp"

#include "BoundingBox.hpp"
#include "ClipperUtils.hpp"
#include "libslic3r.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <utility>

namespace Slic3r {
namespace MultiDiameter {
namespace ModelPlanning {
namespace {

using GeometryLayers = std::vector<ExPolygons>;
using RegionGeometry = std::vector<GeometryLayers>;

void check_cancel(const std::function<void()> &cancel)
{
    if (cancel)
        cancel();
}

double layer_bottom(const LayerGrid &grid, size_t layer)
{
    return layer == 0 ? grid.bottom_z : grid.print_z[layer - 1];
}

LayerBand single_layer_band(const LayerGrid &grid, size_t layer)
{
    const double bottom = layer_bottom(grid, layer);
    const double top = grid.print_z[layer];
    return LayerBand{layer, layer, ZSpan{bottom, top, top - bottom}};
}

PlanError failure(const ModelWallPlan &plan, size_t region, PlanErrorCode code,
                  const char *message, size_t layer = invalid_index)
{
    PlanError result{code, message, plan.regions[region].source,
                     plan.regions[region].nozzle.filament_id, std::nullopt, 0};
    if (layer < plan.grid.print_z.size())
        result.print_z = plan.grid.print_z[layer];
    return result;
}

ExPolygons combined_area(const ExPolygons &current, const ExPolygons &area)
{
    return current.empty() ? area : union_ex(current, area);
}

void add_area(ExPolygons &destination, const ExPolygons &area)
{
    if (!area.empty())
        destination = combined_area(destination, area);
}

// A Boolean operation on a complete material layer can re-polygonize holes
// on remote islands. If it produced a bad ring, keep those islands verbatim
// and cut only the candidates that could have donated this transfer.
ExPolygons transfer_remainder(const ExPolygons &owner, const ExPolygons &taken)
{
    ExPolygons remaining = recovery_remainder(owner, taken);
    if (valid_footprint(remaining) || owner.size() < 2) return remaining;

    const auto bounds = get_extents(taken);
    ExPolygons local, unchanged;
    for (const ExPolygon &part : owner)
        (bounds.overlap(get_extents(part)) ? local : unchanged).push_back(part);
    if (local.empty() || unchanged.empty()) return remaining;
    append(unchanged, recovery_remainder(local, taken));
    return unchanged;
}

// Rebuild the whole configuration group's layer from immutable sources if a
// sequence of rounded Boolean operations cannot represent an ownership contour.
bool partition_material_layer(const ModelWallPlan &plan, const std::vector<size_t> &members,
                             const std::vector<std::vector<size_t>> &anchors, size_t layer,
                             RegionGeometry &effective, const std::function<void()> &cancel)
{
    namespace bp = boost::polygon;
    using PolygonSet = bp::polygon_set_data<coord_t>;
    const size_t count = members.size();
    const size_t projection_begin = count;
    const size_t recovery_begin = 2 * count;
    bp::property_merge<coord_t, size_t> overlay;
    for (size_t i = 0; i < count; ++i) {
        check_cancel(cancel);
        const size_t region = members[i];
        const size_t anchor = anchors[region][layer];
        const GeometryLayers &original = plan.regions[region].original;
        // Increasing label order is the existing claim priority: current-layer
        // anchor, through-band projection, then the original material.
        const size_t original_label = anchor == layer ? i : recovery_begin + i;
        for (const ExPolygon &island : original[layer])
            overlay.insert(island, original_label);
        if (anchor != invalid_index && anchor != layer)
            for (const ExPolygon &island : original[anchor])
                overlay.insert(island, projection_begin + i);
    }

    // Each face has one set of labels and one winner. A face with only
    // projection labels is outside the original layer and cannot be printed.
    std::map<std::set<size_t>, PolygonSet> faces;
    overlay.merge(faces);
    std::vector<PolygonSet> owners(count);
    for (const auto &[labels, area] : faces) {
        check_cancel(cancel);
        const size_t first = *labels.begin();
        if (first >= projection_begin && *labels.rbegin() < recovery_begin)
            continue;
        owners[first % count].insert(area);
    }

    for (size_t i = 0; i < count; ++i) {
        check_cancel(cancel);
        std::vector<bp::polygon_with_holes_data<coord_t>> polygons;
        owners[i].get(polygons);
        ExPolygons &assigned = effective[members[i]][layer];
        assigned.clear();
        assigned.reserve(polygons.size());
        for (const auto &polygon : polygons) {
            ExPolygon &island = assigned.emplace_back();
            bp::set_points(island.contour, bp::begin_points(polygon), bp::end_points(polygon));
            for (auto h = bp::begin_holes(polygon); h != bp::end_holes(polygon); ++h)
                bp::set_points(island.holes.emplace_back(), bp::begin_points(*h), bp::end_points(*h));
        }
        if (!valid_footprint(assigned))
            return false;
    }
    return true;
}

void record_transfer(std::vector<ModelDisposition> &records, ModelDispositionKind kind,
                     size_t source, size_t target, const LayerGrid &grid, size_t layer,
                     const ExPolygons &area)
{
    if (!area.empty())
        records.push_back(ModelDisposition{kind, source, target, single_layer_band(grid, layer), area});
}

// Return the footprint owned continuously through at least the normal minimum
// height around this layer. Only the shortest sufficient run for each bottom
// is needed: extending it can only shrink its XY intersection.
ExPolygons printable_run_area(const LayerGrid &grid, const GeometryLayers &geometry,
                             const std::vector<unsigned char> &active,
                             size_t layer, size_t domain_bottom, size_t domain_top,
                             double minimum, const std::function<void()> &cancel)
{
    ExPolygons printable;
    for (size_t bottom = layer;; --bottom) {
        check_cancel(cancel);
        const double bottom_z = layer_bottom(grid, bottom);
        size_t top = layer;
        while (top < domain_top && active[top + 1] &&
               grid.print_z[top] - bottom_z < minimum - EPSILON)
            ++top;
        if (grid.print_z[top] - bottom_z >= minimum - EPSILON) {
            ExPolygons run = geometry[layer];
            for (size_t idx = bottom; idx <= top && !run.empty(); ++idx) {
                check_cancel(cancel);
                if (idx != layer)
                    run = intersection_ex(run, geometry[idx]);
            }
            add_area(printable, run);
        }
        if (bottom == domain_bottom || !active[bottom - 1] ||
            grid.print_z[layer] - bottom_z >= minimum - EPSILON)
            break;
    }
    return printable;
}

} // namespace

ValidationResult coordinate_materials(ModelWallPlan &plan, const std::function<void()> &cancel)
{
    check_cancel(cancel);
    if (ValidationResult invalid = validate_layer_grid(plan.grid))
        return invalid;

    const size_t layer_count = plan.grid.print_z.size();
    const size_t region_count = plan.regions.size();
    std::map<size_t, std::vector<size_t>> groups;
    std::vector<std::vector<size_t>> anchors(region_count, std::vector<size_t>(layer_count, invalid_index));
    std::vector<size_t> first_band_top(region_count, invalid_index);

    // A true hard boundary also bounds a continuous run and an adjacent-layer
    // handover. Retractable paint/band marks must not be supplied as hard cuts.
    std::vector<unsigned char> cut_before(layer_count, 0);
    for (const HardBoundary &boundary : plan.grid.hard_boundaries) {
        check_cancel(cancel);
        const auto found = std::lower_bound(plan.grid.print_z.begin(), plan.grid.print_z.end(),
                                            boundary.print_z - EPSILON);
        if (found != plan.grid.print_z.end() && std::abs(*found - boundary.print_z) <= EPSILON) {
            const size_t next = size_t(found - plan.grid.print_z.begin()) + 1;
            if (next < layer_count)
                cut_before[next] = 1;
        }
    }
    std::vector<size_t> domain_bottom(layer_count), domain_top(layer_count);
    for (size_t bottom = 0; bottom < layer_count;) {
        size_t top = bottom;
        while (top + 1 < layer_count && !cut_before[top + 1])
            ++top;
        for (size_t layer = bottom; layer <= top; ++layer) {
            domain_bottom[layer] = bottom;
            domain_top[layer] = top;
        }
        bottom = top + 1;
    }

    for (size_t region = 0; region < region_count; ++region) {
        check_cancel(cancel);
        const ModelRegionGeometry &source = plan.regions[region];
        if (source.original.size() != layer_count || source.effective.size() != layer_count ||
            source.active.size() != layer_count)
            return failure(plan, region, PlanErrorCode::InvalidReference,
                           "Material coordination requires complete source layers.");
        // Unused painted/configuration regions retain their slots, but source
        // capture deliberately does not resolve a nozzle for them. They cannot
        // receive geometry merely because their configuration is active.
        const auto has_geometry = [](const GeometryLayers &layers) {
            return std::any_of(layers.begin(), layers.end(), [](const ExPolygons &area) { return !area.empty(); });
        };
        if (source.candidates.empty() && !has_geometry(source.original) && !has_geometry(source.effective))
            continue;
        if (source.transfer_group == invalid_index)
            return failure(plan, region, PlanErrorCode::InvalidReference,
                           "A used material region requires a transfer group.");
        const NozzleAssignment &nozzle = source.nozzle;
        if (nozzle.filament_id == invalid_tool || nozzle.physical_nozzle_id == invalid_tool ||
            !std::isfinite(nozzle.diameter) || nozzle.diameter <= 0.)
            return failure(plan, region, PlanErrorCode::InvalidNozzle,
                           "Material coordination requires a resolved nozzle assignment.");
        if (!std::isfinite(nozzle.heights.minimum) || !std::isfinite(nozzle.heights.maximum) ||
            nozzle.heights.minimum <= 0. || nozzle.heights.maximum < nozzle.heights.minimum)
            return failure(plan, region, PlanErrorCode::InvalidHeight,
                           "Material coordination requires a valid normal height window.");

        size_t previous_top = invalid_index;
        for (const LayerBand &band : source.candidates) {
            check_cancel(cancel);
            if (band.bottom_layer > band.top_layer || band.top_layer >= layer_count ||
                (previous_top != invalid_index && band.bottom_layer <= previous_top))
                return failure(plan, region, PlanErrorCode::InvalidBand,
                               "Material candidates must be ordered, disjoint grid intervals.");
            const double bottom_z = layer_bottom(plan.grid, band.bottom_layer);
            const double top_z = plan.grid.print_z[band.top_layer];
            if (!std::isfinite(band.span.bottom_z) || !std::isfinite(band.span.top_z) ||
                !std::isfinite(band.span.height) || std::abs(band.span.bottom_z - bottom_z) > EPSILON ||
                std::abs(band.span.top_z - top_z) > EPSILON ||
                std::abs(band.span.height - (top_z - bottom_z)) > EPSILON)
                return failure(plan, region, PlanErrorCode::InvalidBand,
                               "A material candidate differs from its actual grid interval.", band.top_layer);
            const bool bed_band = band.bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON;
            const size_t anchor = bed_band ? band.bottom_layer : band.top_layer;
            for (size_t layer = band.bottom_layer; layer <= band.top_layer; ++layer) {
                if (!source.active[layer])
                    return failure(plan, region, PlanErrorCode::InvalidBand,
                                   "A material candidate crosses an inactive configuration domain.", layer);
                if (layer > band.bottom_layer && cut_before[layer])
                    return failure(plan, region, PlanErrorCode::HardBoundaryCrossed,
                                   "A material candidate crosses a mandatory boundary.", layer);
                anchors[region][layer] = anchor;
            }
            if (bed_band)
                first_band_top[region] = band.top_layer;
            previous_top = band.top_layer;
            // Deliberately do not require the normal minimum: an unresolved
            // candidate tail is ownership input, never proof of deposition.
        }
        for (size_t layer = 0; layer < layer_count; ++layer) {
            if (!source.active[layer] && !source.original[layer].empty())
                return failure(plan, region, PlanErrorCode::InvalidReference,
                               "Source geometry exists outside its active configuration domain.", layer);
        }
        // Volume-assigned regions own their native cross-sections. Use the single-owner
        // path here; later wall occupancy checks still need the original process groups.
        const size_t group = plan.evidence.fixed_volume_materials ? region : source.transfer_group;
        groups[group].push_back(region);
    }

    // Stable material order follows the painted-material precedence. Region
    // index resolves multiple configurations of one material without confusing
    // the logical material ID with its physical nozzle ID.
    for (auto &entry : groups) {
        std::vector<size_t> &members = entry.second;
        std::sort(members.begin(), members.end(), [&](size_t lhs, size_t rhs) {
            const unsigned left = plan.regions[lhs].nozzle.filament_id;
            const unsigned right = plan.regions[rhs].nozzle.filament_id;
            return left != right ? left < right : lhs < rhs;
        });
    }

    // Keep all edits detached, including provenance. Cancellation or a failure
    // must leave both the original snapshots and the prior draft unchanged.
    RegionGeometry effective(region_count, GeometryLayers(layer_count));
    std::vector<double> projection_loss_mm2(layer_count, 0.);
    std::vector<ModelDisposition> records = plan.dispositions;
    for (const auto &entry : groups) {
        const std::vector<size_t> &members = entry.second;
        if (members.size() == 1) {
            // A sole owner keeps its original slices. Cutting and rejoining its own
            // projection can introduce holes along the rounded clipping boundary.
            const size_t region = members.front();
            for (size_t layer = 0; layer < layer_count; ++layer) {
                check_cancel(cancel);
                effective[region][layer] = plan.regions[region].original[layer];
            }
            continue;
        }
        for (size_t layer = 0; layer < layer_count; ++layer) {
            check_cancel(cancel);
            ExPolygons envelope;
            for (size_t region : members)
                add_area(envelope, plan.regions[region].original[layer]);
            if (envelope.empty())
                continue;

            ExPolygons claimed;
            // Anchor claims precede all through-band projections. In this
            // already-segmented representation the unpainted body is an ordinary
            // region, so no synthetic NONE material or fallback nozzle is used.
            for (size_t region : members) {
                check_cancel(cancel);
                if (anchors[region][layer] != layer)
                    continue;
                ExPolygons area = wall_difference(plan.regions[region].original[layer], claimed);
                effective[region][layer] = std::move(area);
                add_area(claimed, effective[region][layer]);
            }
            for (size_t region : members) {
                check_cancel(cancel);
                const size_t anchor = anchors[region][layer];
                if (anchor == invalid_index || anchor == layer)
                    continue;
                ExPolygons area = intersection_ex(plan.regions[region].original[anchor], envelope);
                area = wall_difference(area, claimed);
                effective[region][layer] = std::move(area);
                add_area(claimed, effective[region][layer]);
            }
            // Recover uncovered material from its original owner in priority order.
            for (size_t region : members) {
                check_cancel(cancel);
                // This layer's anchor already assigned the entire original slice
                // to its prior claimants or to this owner. Later claims only grow.
                // Subtracting the rounded union again can create spurious islands.
                if (anchors[region][layer] == layer)
                    continue;
                const ExPolygons &original = plan.regions[region].original[layer];
                ExPolygons &owner = effective[region][layer];
                const ExPolygons recovered = diff_ex(original, claimed);
                if (recovered.empty()) continue;

                ExPolygons next_owner = owner.empty() ? recovered : union_ex(owner, recovered);
                ExPolygons next_claimed = claimed.empty() ? recovered : union_ex(claimed, recovered);
                if (!valid_footprint(next_owner) || !valid_footprint(next_claimed)) {
                    // Subtracting a nearly coincident projection and then adding
                    // it back may invert a contour. Recompute the same partition
                    // from its original inputs, keeping every other region's claim.
                    ExPolygons others;
                    for (size_t other : members) {
                        check_cancel(cancel);
                        if (other != region)
                            add_area(others, effective[other][layer]);
                    }
                    const ExPolygons available = others.empty() ? original : diff_ex(original, others);
                    next_owner = owner;
                    add_area(next_owner, available);
                    // C union (O minus C) equals C union O.
                    next_claimed = claimed;
                    add_area(next_claimed, original);
                    if (!valid_footprint(next_owner) || !valid_footprint(next_claimed)) {
                        if (!partition_material_layer(plan, members, anchors, layer, effective, cancel))
                            return failure(plan, region, PlanErrorCode::ObjectGeometryConflict,
                                           "Material recovery produced invalid ownership contours.", layer);
                        // All owners on this layer are final; record transfers from the shared partition below.
                        break;
                    }
                }
                owner = std::move(next_owner);
                claimed = std::move(next_claimed);
            }
            // A projected owner may need no recovered material. Its Boolean
            // cuts still need checking before recording any transfer or using
            // this layer as the source of another projection.
            for (size_t region : members) {
                ExPolygons &area = effective[region][layer];
                if (valid_footprint(area)) continue;
                trim_degenerate_wall_cuts(plan, region, single_layer_band(plan.grid, layer),
                                          area, projection_loss_mm2, cancel);
                if (valid_footprint(area)) continue;
                if (!partition_material_layer(plan, members, anchors, layer, effective, cancel))
                    return failure(plan, region, PlanErrorCode::ObjectGeometryConflict,
                                   "Material recovery produced invalid ownership contours.", layer);
                break;
            }
            for (size_t source : members) {
                if (plan.regions[source].original[layer].empty())
                    continue;
                for (size_t target : members) {
                    check_cancel(cancel);
                    if (source == target || effective[target][layer].empty())
                        continue;
                    record_transfer(records, ModelDispositionKind::BandSampling, source, target,
                                    plan.grid, layer,
                                    sampled_material_intersection(plan.regions[source].original[layer], effective[target][layer]));
                }
            }
        }

        // One bottom-to-top pass, then stable material order. A footprint may
        // change owner only once per layer in this pass; received fragments are
        // never donated again on that layer. This avoids numerical ping-pong
        // without deleting slivers or iterating to an arbitrary fixed point.
        GeometryLayers transferred(layer_count);
        for (size_t layer = 0; layer < layer_count; ++layer) {
            check_cancel(cancel);
            for (size_t donor : members) {
                check_cancel(cancel);
                const ModelRegionGeometry &source = plan.regions[donor];
                if (effective[donor][layer].empty() ||
                    (first_band_top[donor] != invalid_index && layer <= first_band_top[donor]))
                    continue;
                const double minimum = source.nozzle.heights.minimum;
                if (plan.grid.print_z[layer] - layer_bottom(plan.grid, layer) >= minimum - EPSILON)
                    continue;
                const ExPolygons printable = printable_run_area(plan.grid, effective[donor], source.active, layer,
                                                               domain_bottom[layer], domain_top[layer],
                                                               minimum, cancel);
                // A whole rounded island may lie outside the actual difference.
                // Only a real donor remainder can be offered to another material.
                ExPolygons thin = recovery_remainder(effective[donor][layer], printable);
                if (!transferred[layer].empty())
                    thin = recovery_remainder(thin, transferred[layer]);
                // Leave sub-nozzle slivers with the donor. Filter whole candidates before clipping to a receiver.
                thin = printable_model_pieces(std::move(thin), multi_diameter_grid_nozzle_diameter);
                if (thin.empty())
                    continue;

                const size_t neighbours[2] = {layer + 1 < layer_count ? layer + 1 : invalid_index,
                                               layer > 0 ? layer - 1 : invalid_index};
                for (size_t neighbour : neighbours) {
                    if (neighbour == invalid_index || thin.empty() ||
                        domain_bottom[neighbour] != domain_bottom[layer])
                        continue;
                    for (size_t receiver : members) {
                        check_cancel(cancel);
                        if (thin.empty())
                            break;
                        if (receiver == donor || !plan.regions[receiver].active[layer] ||
                            !plan.regions[receiver].active[neighbour] || effective[receiver][neighbour].empty())
                            continue;
                        const ExPolygons taken = ownership_intersection(thin, effective[receiver][neighbour],
                                                                       &effective[donor][layer]);
                        if (taken.empty() || !valid_footprint(taken))
                            continue;
                        // A rounded cut can invert a hole in an otherwise printable donor.
                        // Commit both owners and the transfer record together, or leave the
                        // original owner available for the next neighbour and wall recovery.
                        ExPolygons remaining = transfer_remainder(effective[donor][layer], taken);
                        if (!valid_footprint(remaining))
                            continue;
                        ExPolygons received = combined_area(effective[receiver][layer], taken);
                        ExPolygons assigned = combined_area(transferred[layer], taken);
                        ExPolygons pending = recovery_remainder(thin, taken);
                        if (!valid_footprint(received) || !valid_footprint(assigned) || !valid_footprint(pending))
                            continue;
                        effective[donor][layer] = std::move(remaining);
                        effective[receiver][layer] = std::move(received);
                        transferred[layer] = std::move(assigned);
                        thin = std::move(pending);
                        record_transfer(records, ModelDispositionKind::ThinTransfer, donor, receiver,
                                        plan.grid, layer, taken);
                    }
                }
                // An owner without an adjacent active receiver retains the
                // remainder for normal/D-height recovery or later suppression.
            }
        }
    }

    check_cancel(cancel);
    for (size_t region = 0; region < region_count; ++region)
        plan.regions[region].effective.swap(effective[region]);
    plan.dispositions.swap(records);
    return std::nullopt;
}

} // namespace ModelPlanning
} // namespace MultiDiameter
} // namespace Slic3r
