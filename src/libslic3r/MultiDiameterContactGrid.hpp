#ifndef slic3r_MultiDiameterContactGrid_hpp_
#define slic3r_MultiDiameterContactGrid_hpp_

#include <algorithm>
#include <cmath>
#include <vector>

namespace Slic3r::MultiDiameter {

// Facing mesh planes, expressed in the same Z frame as the source layer grid.
struct ContactInterval {
    double floor_z;
    double roof_z;
};

inline double priority_contact_z(const ContactInterval &contact)
{
    return std::round(contact.floor_z * 1000.) / 1000.;
}

// A measured contact may span the last two fine cells. Each shared cell
// must have the same physical boundaries on both sides. Never move the grid.
inline bool aligned_contact_cap(const std::vector<double> &lower, const std::vector<double> &upper,
                                const ContactInterval &contact, double bottom, double top, double tolerance,
                                double &seam)
{
    if (lower.size() < 4 || upper.size() < 4 || lower.size() % 2 || upper.size() % 2 ||
        top <= bottom + tolerance || std::abs(lower.back() - top) > tolerance)
        return false;
    const auto sample = [](const std::vector<double> &grid, size_t i) { return 0.5 * (grid[i] + grid[i + 1]); };
    // The extended search is limited to one fine layer plus the observed
    // overlap. Reject a deeper stack even if its last two cells happen to match.
    const size_t last = lower.size() - 2;
    size_t first = last;
    if (sample(lower, last) < contact.floor_z || sample(lower, last) >= contact.roof_z)
        return false;
    if (sample(lower, last - 2) >= contact.floor_z)
        first -= 2;
    if (first == 0 || sample(lower, first - 2) >= contact.floor_z ||
        (std::abs(lower[first] - bottom) > tolerance && std::abs(lower[last] - bottom) > tolerance))
        return false;
    size_t j = 0;
    while (j < upper.size() && sample(upper, j) < contact.floor_z)
        j += 2;
    if (j == 0 || upper.size() - j < lower.size() - first)
        return false;
    for (size_t i = first; i < lower.size(); ++i, ++j)
        if (std::abs(upper[j] - lower[i]) > tolerance)
            return false;
    seam = lower[first];
    return true;
}

namespace contact_grid_detail {

enum class Placement { LowerWithCap, UpperAtFloor, UpperAboveLower };

// generate_object_layers() returns touching [bottom, top] pairs. Reposition at
// most three boundaries so the two adjacent slice midpoints sample opposite
// sides of the contact. Preserve the first layer and the rest of the schedule.
// True includes a grid that already satisfies the contact; failure is atomic.
inline bool rephase(std::vector<double> &layers, const ContactInterval &contact, double seam, double min_height,
                    double max_height, bool preserve_final_boundary, Placement placement)
{
    constexpr double plane_clearance = 1e-4;
    constexpr double roundoff = 1e-9;
    if (layers.size() < 4 || layers.size() % 2 != 0 || !(contact.floor_z <= contact.roof_z) ||
        !std::isfinite(contact.floor_z) || !std::isfinite(contact.roof_z) || !std::isfinite(seam) ||
        !(min_height > 0 && max_height >= min_height) || !std::isfinite(max_height))
        return false;

    const size_t count = layers.size() / 2;
    const auto boundary = [&](size_t i) { return i == 0 ? layers.front() : layers[2 * i - 1]; };
    const bool prioritize_floor = placement == Placement::LowerWithCap || placement == Placement::UpperAtFloor;
    // A layer may deposit above the new split even if its original midpoint
    // was below the upper object's floor. Keep its outer top and a sample of
    // the lower mesh so exposed parts outside the priority mask still print.
    size_t cap_top = 0;
    if (placement == Placement::LowerWithCap)
        for (size_t j = count; j > 0 && boundary(j) > seam + roundoff; --j)
            if (0.5 * (boundary(j - 1) + boundary(j)) < contact.roof_z) {
                cap_top = j;
                break;
            }
    const auto found = std::lower_bound(layers.begin(), layers.end(), seam);
    size_t i = std::min(count, (size_t(found - layers.begin()) + 1) / 2);
    if (i < count && boundary(i) < seam)
        ++i;
    if (i > 0 && std::abs(boundary(i - 1) - seam) < std::abs(boundary(i) - seam))
        --i;
    // If the nearest end is pinned, the next interior boundary can still reach
    // the target while retaining a legal first/last layer.
    if (i > 2 && (i == cap_top || i == count) && seam < boundary(i) - roundoff)
        --i;
    if (count > 2 && i == 1 && seam > boundary(1) + roundoff)
        ++i;
    if (i == 0 || (i == 1 && std::abs(seam - boundary(i)) > roundoff) ||
        (i == count && (placement != Placement::LowerWithCap || std::abs(seam - boundary(i)) > roundoff)))
        return false;

    // Compute adjacent layer heights instead of editing endpoints in place.
    // Keep the remote endpoint fixed when legal. If its midpoint would still
    // hit both meshes, prefer the original thickness, bounded by the unchanged
    // outer layer and the clearance required at the contact.
    auto adjacent = [&](size_t j, int side, double plane, double &endpoint) {
        const double original_height = side * (boundary(j) - boundary(i));
        const double unchanged_height = side * (boundary(j) - seam);
        double lo = std::max(min_height, 2. * (side * (plane - seam) + plane_clearance));
        double hi = max_height;
        if (cap_top && side > 0) {
            const double limit = contact.roof_z - roundoff;
            hi = std::min(hi, 2. * (limit - seam));
            if (j + 1 == cap_top)
                hi = std::min(hi, 2. * limit - boundary(cap_top) - seam);
        }
        const bool pinned = j <= 1 || (cap_top && j == cap_top) || (j == count && preserve_final_boundary);
        if (pinned) {
            lo = std::max(lo, unchanged_height);
            hi = std::min(hi, unchanged_height);
        } else if (j < count) {
            const double span = side * (boundary(side < 0 ? j - 1 : j + 1) - seam);
            lo = std::max(lo, span - max_height);
            hi = std::min(hi, span - min_height);
        }
        if (lo > hi + roundoff)
            return false;
        if (unchanged_height >= lo - roundoff && unchanged_height <= hi + roundoff)
            endpoint = boundary(j);
        else
            endpoint = seam + side * std::max(lo, std::min(hi, original_height));
        return true;
    };

    double previous, next;
    if ((cap_top && i >= cap_top) || !adjacent(i - 1, -1, contact.floor_z, previous) ||
        (i < count && !adjacent(i + 1, 1, prioritize_floor ? contact.floor_z : contact.roof_z, next)))
        return false;

    const auto set_boundary = [&](size_t index, double value) {
        if (index > 0)
            layers[2 * index - 1] = value;
        if (index < count)
            layers[2 * index] = value;
    };
    set_boundary(i - 1, previous);
    set_boundary(i, seam);
    if (i < count)
        set_boundary(i + 1, next);
    return true;
}

} // namespace contact_grid_detail

// Align the first upper-object layer to its authored bottom. The lower object
// retains its last plane and any previously sampled cap above the new split.
// Its cap can then be clipped only underneath the upper object's footprint.
inline bool rephase_priority_contact_layers(std::vector<double> &layers, const ContactInterval &contact,
                                            double min_height, double max_height, bool lower,
                                            bool preserve_final_boundary = false)
{
    using contact_grid_detail::Placement;
    return contact_grid_detail::rephase(layers, contact, priority_contact_z(contact), min_height, max_height,
                                        lower || preserve_final_boundary,
                                        lower ? Placement::LowerWithCap : Placement::UpperAtFloor);
}

// Anchor the upper object on the original top actually represented by the
// lower grid. This leaves an uncovered copy of the lower object untouched.
inline bool rephase_upper_above_unchanged_lower(const std::vector<double> &lower, std::vector<double> &upper,
                                               const ContactInterval &contact, double min_height, double max_height,
                                               bool preserve_final_boundary = false, double *chosen_z = nullptr)
{
    if (lower.size() < 2 || lower.size() % 2 != 0)
        return false;
    size_t i = 0;
    while (i < lower.size() && 0.5 * (lower[i] + lower[i + 1]) <= contact.roof_z)
        i += 2;
    if (i == 0)
        return false;
    const double seam = lower[i - 1];
    if (!contact_grid_detail::rephase(upper, contact, seam, min_height, max_height, preserve_final_boundary,
                                      contact_grid_detail::Placement::UpperAboveLower))
        return false;
    if (chosen_z)
        *chosen_z = seam;
    return true;
}

} // namespace Slic3r::MultiDiameter

#endif
