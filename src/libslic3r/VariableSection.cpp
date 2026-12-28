#include "VariableSection.hpp"
#include "ClipperUtils.hpp"
#include "BoundingBox.hpp"
#include "Layer.hpp"
#include "Print.hpp"

#include <algorithm>
#include <cmath>

namespace Slic3r::VariableSection {

bool enabled()
{
#ifndef SLIC3R_ENABLE_VARIABLE_SECTION_DETECTION
#define SLIC3R_ENABLE_VARIABLE_SECTION_DETECTION 0
#endif
    return SLIC3R_ENABLE_VARIABLE_SECTION_DETECTION != 0;
}

bool contours_aligned(const Polygons &top, const Polygons &upper, coord_t tolerance)
{
    return !top.empty() && !upper.empty() &&
        diff(upper, offset(top, float(tolerance))).empty() &&
        diff(top, offset(upper, float(tolerance))).empty();
}

static bool matches_impl(const LayerPair &pair, const Parameters &p, bool outer_contours_checked)
{
    if (!std::isfinite(p.reference_width_mm) || p.reference_width_mm <= 0. ||
        !std::isfinite(p.max_upper_area_ratio) || p.max_upper_area_ratio < 0. || p.max_upper_area_ratio > 1. ||
        !std::isfinite(p.min_area_width_squared_factor) || p.min_area_width_squared_factor <= 0. ||
        !std::isfinite(p.contour_tolerance_factor) || p.contour_tolerance_factor < 0. ||
        !std::isfinite(p.contact_tolerance_factor) || p.contact_tolerance_factor < 0. ||
        !std::isfinite(p.min_feature_width_factor) || p.min_feature_width_factor <= 0. ||
        !std::isfinite(pair.solid_spacing_mm) || pair.solid_spacing_mm < 0. ||
        !std::isfinite(pair.perimeter_spacing_mm) || pair.perimeter_spacing_mm < 0. ||
        pair.top_mask.empty() || pair.top_fill.empty() || pair.perimeter_coverage.empty())
        return false;

    const double scaled_width = scale_(p.reference_width_mm);
    const coord_t contour_tolerance = std::max<coord_t>(1, coord_t(scaled_width * p.contour_tolerance_factor));
    // Check before clipping too: a query crop must not hide a distant protrusion.
    if (!outer_contours_checked &&
        !contours_aligned(pair.top_outer_contours, pair.upper_outer_contours, contour_tolerance))
        return false;
    const coord_t contact_tolerance = std::max<coord_t>(1, coord_t(scaled_width * p.contact_tolerance_factor));
    const coord_t half_width = std::max<coord_t>(1, coord_t(scaled_width * p.min_feature_width_factor * 0.5));
    const double min_area = p.min_area_width_squared_factor * scaled_width * scaled_width;
    const double capture_margin = std::max(
        p.reference_width_mm + pair.solid_spacing_mm,
        std::max(0, pair.wall_loops) * pair.perimeter_spacing_mm);
    const Polygons query = offset(pair.top_mask, float(contour_tolerance + scale_(capture_margin)));
    const Polygons top_outer = intersection(pair.top_outer_contours, query);
    const Polygons upper_outer = intersection(pair.upper_outer_contours, query);
    if (!contours_aligned(top_outer, upper_outer, contour_tolerance))
        return false;

    const ExPolygons anchor = offset_ex(intersection_ex(pair.perimeter_coverage, query), float(contact_tolerance));
    if (anchor.empty())
        return false;
    const ExPolygons top_fill = union_ex(intersection_ex(pair.top_fill, query));
    const ExPolygons upper_fill = union_ex(intersection_ex(
        intersection_ex(pair.upper_fill, query), offset(top_outer, float(contour_tolerance))));

    // Keep every component in the correspondence test, including ones that fail
    // the area/width/anchor gates: they can still make an upper island ambiguous.
    std::vector<ExPolygons> contact_zones(top_fill.size());
    std::vector<BoundingBox> contact_bounds(top_fill.size());
    std::vector<bool> contact_ready(top_fill.size(), false);
    auto touches = [&](size_t top_id, size_t upper_id, const BoundingBox &upper_bounds) {
        if (!contact_ready[top_id]) {
            contact_zones[top_id] = offset_ex(top_fill[top_id], float(contact_tolerance));
            contact_bounds[top_id] = get_extents(contact_zones[top_id]);
            contact_ready[top_id] = true;
        }
        return !contact_zones[top_id].empty() && contact_bounds[top_id].overlap(upper_bounds) &&
            !intersection_ex(upper_fill[upper_id], contact_zones[top_id]).empty();
    };
    // Resolve each upper island's owner once. Two contacts suffice to establish
    // ambiguity; additional contacts are tested only if a later candidate needs them.
    const size_t no_owner = top_fill.size();
    const size_t ambiguous_owner = no_owner + 1;
    const size_t unknown_owner = no_owner + 2;
    std::vector<size_t> upper_owners(upper_fill.size(), unknown_owner);
    std::vector<BoundingBox> upper_bounds;
    std::vector<double> upper_areas;
    upper_bounds.reserve(upper_fill.size());
    upper_areas.reserve(upper_fill.size());
    for (const ExPolygon &component : upper_fill) {
        upper_bounds.push_back(get_extents(component));
        upper_areas.push_back(component.area());
    }

    // A union produces independent ExPolygon components; holes stay with their contour.
    for (size_t i = 0; i < top_fill.size(); ++i) {
        const ExPolygon &component = top_fill[i];
        const double top_area = component.area();
        if (top_area < min_area || offset_ex(component, -float(half_width)).empty() ||
            intersection_ex(component, anchor).empty())
            continue;

        double upper_area = 0.;
        bool ambiguous = false;
        for (size_t u = 0; u < upper_fill.size(); ++u) {
            size_t &owner = upper_owners[u];
            if (owner == unknown_owner) {
                owner = no_owner;
                for (size_t j = 0; j < top_fill.size(); ++j) {
                    if (!touches(j, u, upper_bounds[u]))
                        continue;
                    if (owner != no_owner) {
                        owner = ambiguous_owner;
                        break;
                    }
                    owner = j;
                }
            }
            if (owner == ambiguous_owner && touches(i, u, upper_bounds[u])) {
                ambiguous = true;
                break;
            }
            if (owner == i)
                upper_area += upper_areas[u];
        }
        if (!ambiguous && upper_area / top_area <= p.max_upper_area_ratio)
            return true;
    }
    return false;
}

bool matches(const LayerPair &pair, const Parameters &parameters)
{
    return matches_impl(pair, parameters, false);
}

} // namespace Slic3r::VariableSection

namespace Slic3r {

void PrintObject::detect_variable_section()
{
    m_has_variable_section = false;
    if (!VariableSection::enabled() || m_layers.size() < 3)
        return;

    const VariableSection::Parameters parameters;
    const coord_t tolerance = std::max<coord_t>(1,
        coord_t(scale_(parameters.reference_width_mm) * parameters.contour_tolerance_factor));
    // Cache object-wide outer contours; holes deliberately do not participate.
    std::vector<Polygons> outer_contours(m_layers.size());
    for (size_t t = 0; t < m_layers.size(); ++t) {
        m_print->throw_if_canceled();
        Polygons contours;
        for (const ExPolygon &island : m_layers[t]->lslices)
            if (!island.contour.empty())
                contours.push_back(island.contour);
        outer_contours[t] = union_(contours);
    }

    // These object-wide pairs are shared by every region and search window.
    // -1 means not evaluated; failed continuity checks are cached as well.
    std::vector<int> aligned(m_layers.size(), -1);
    auto contours_aligned_at = [&](size_t t) {
        if (aligned[t] < 0)
            aligned[t] = VariableSection::contours_aligned(outer_contours[t], outer_contours[t + 1], tolerance) ? 1 : 0;
        return aligned[t] != 0;
    };

    auto collect_fill = [](const LayerRegion &region) {
        ExPolygons fill;
        for (const Surface &surface : region.fill_surfaces) {
            if (surface.expolygon.empty() || surface.surface_type == stInternalVoid ||
                (surface.surface_type == stInternal && region.region().config().sparse_infill_density.value < 50.))
                continue;
            fill.push_back(surface.expolygon);
        }
        return union_ex(fill);
    };

    for (size_t region_id = 0; region_id < num_printing_regions(); ++region_id) {
        const PrintRegionConfig &config = printing_region(region_id).config();
        if (config.top_shell_layers.value <= 0)
            continue;

        std::vector<Polygons> masks(m_layers.size());
        std::vector<bool> tested(m_layers.size(), false);
        for (size_t t = 0; t + 1 < m_layers.size(); ++t) {
            m_print->throw_if_canceled();
            const LayerRegion *region = m_layers[t]->get_region(int(region_id));
            if (region->slices.has(stTop))
                masks[t] = offset(region->slices.filter_by_type(stTop),
                    float(region->flow(frSolidInfill).scaled_spacing()) * 0.05f);
        }

        // The first possible top candidate only moves forward as L increases.
        // An empty/misaligned candidate cannot become valid in a later window.
        size_t t = 1;
        for (size_t l = 0; l + 2 < m_layers.size(); ++l) {
            m_print->throw_if_canceled();
            t = std::max(t, l + 1);
            for (; t + 1 < m_layers.size() &&
                (t - l < size_t(config.top_shell_layers.value) ||
                 m_layers[t]->print_z - m_layers[l]->print_z < config.top_shell_thickness.value - EPSILON); ++t) {
                if (masks[t].empty() || !contours_aligned_at(t))
                    continue;

                // The branch selects only the nearest aligned top candidate for L.
                // With fixed reference thresholds a candidate only needs testing once.
                if (!tested[t]) {
                    tested[t] = true;
                    const LayerRegion &top = *m_layers[t]->get_region(int(region_id));
                    const LayerRegion &upper = *m_layers[t + 1]->get_region(int(region_id));
                    VariableSection::LayerPair pair;
                    pair.top_mask = masks[t];
                    pair.top_outer_contours = outer_contours[t];
                    pair.upper_outer_contours = outer_contours[t + 1];
                    pair.perimeter_coverage = union_ex(top.perimeters.polygons_covered_by_width());
                    pair.top_fill = collect_fill(top);
                    pair.upper_fill = collect_fill(upper);
                    pair.solid_spacing_mm = top.flow(frSolidInfill).spacing();
                    pair.perimeter_spacing_mm = top.flow(frPerimeter).spacing();
                    pair.wall_loops = top.region().config().wall_loops.value;
                    if (VariableSection::matches_impl(pair, parameters, true)) {
                        m_print->throw_if_canceled();
                        m_has_variable_section = true;
                        return;
                    }
                }
                break;
            }
        }
    }
}

bool Print::has_variable_section() const
{
    return std::any_of(m_objects.begin(), m_objects.end(),
        [](const PrintObject *object) { return object->has_variable_section(); });
}

} // namespace Slic3r
