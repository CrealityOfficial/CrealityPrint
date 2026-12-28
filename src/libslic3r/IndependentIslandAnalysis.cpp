#include "IndependentIslandAnalysis.hpp"
#include "BoundingBox.hpp"
#include "ClipperUtils.hpp"

#include <boost/geometry.hpp>
#include <boost/geometry/index/rtree.hpp>
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iterator>
#include <limits>
#include <numeric>
#include <stdexcept>

namespace Slic3r::IndependentIslands {
namespace {
using Clock = std::chrono::steady_clock;
double elapsed_ms(Clock::time_point start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); }

struct Groups
{
    std::vector<size_t>                parent, size;
    std::vector<unsigned char>         reliable;
    std::vector<std::vector<size_t>>   pending_tracks;
    std::vector<std::optional<size_t>> joined_at;
    explicit Groups(size_t n) : parent(n), size(n, 1), reliable(n, 0), pending_tracks(n), joined_at(n)
    {
        std::iota(parent.begin(), parent.end(), size_t(0));
    }
    size_t root(size_t n)
    {
        while (parent[n] != n) {
            parent[n] = parent[parent[n]];
            n         = parent[n];
        }
        return n;
    }
    void join(size_t a, size_t b)
    {
        a = root(a);
        b = root(b);
        if (a == b)
            return;
        if (size[a] < size[b])
            std::swap(a, b);
        parent[b] = a;
        size[a] += size[b];
        reliable[a] |= reliable[b];
        if (joined_at[b] && (!joined_at[a] || *joined_at[b] > *joined_at[a]))
            joined_at[a] = joined_at[b];
        if (pending_tracks[a].size() < pending_tracks[b].size())
            pending_tracks[a].swap(pending_tracks[b]);
        pending_tracks[a].insert(pending_tracks[a].end(), pending_tracks[b].begin(), pending_tracks[b].end());
        std::vector<size_t>().swap(pending_tracks[b]);
    }
};
} // namespace

Analysis analyze(std::vector<Slice> slices, const Options& options, const std::function<void()>& cancel)
{
    if (!std::isfinite(options.z_epsilon_mm) || options.z_epsilon_mm < 0. || !std::isfinite(options.overlap_epsilon_mm2) ||
        options.overlap_epsilon_mm2 < 0.)
        throw std::invalid_argument("Invalid independent-island geometry tolerance");
    Analysis out;
    out.slices = std::move(slices);
    out.layer_offsets.push_back(0);
    for (size_t l = 0; l < out.slices.size(); ++l) {
        cancel();
        const Slice& slice = out.slices[l];
        if (!std::isfinite(slice.print_z) || !std::isfinite(slice.height) || slice.height <= 0. ||
            (l > 0 && slice.print_z <= out.slices[l - 1].print_z))
            throw std::invalid_argument("Invalid independent-island layer schedule");
        for (size_t r = 0; r < slice.regions.size(); ++r) {
            if (slice.regions[r].contour.points.size() < 3)
                throw std::invalid_argument("Invalid independent-island polygon");
            Node node;
            node.layer  = l;
            node.region = r;
            out.nodes.push_back(std::move(node));
        }
        out.layer_offsets.push_back(out.nodes.size());
    }
    if (options.has_raft) {
        out.status = Status::RaftUnsupported;
        return out;
    }

    const auto geometry_start = Clock::now();
    namespace bg              = boost::geometry;
    namespace bgi             = boost::geometry::index;
    using BPoint              = bg::model::point<coord_t, 2, bg::cs::cartesian>;
    using Box                 = bg::model::box<BPoint>;
    using Entry               = std::pair<Box, size_t>;
    const auto box            = [](const ExPolygon& p) {
        const BoundingBox b = get_extents(p);
        return Box(BPoint(b.min.x(), b.min.y()), BPoint(b.max.x(), b.max.y()));
    };
    std::vector<size_t> tests(out.slices.size(), 0);
    const double        area_epsilon = options.overlap_epsilon_mm2 / (SCALING_FACTOR * SCALING_FACTOR);
    // All geometry is immutable. Each task writes only its own current-layer nodes.
    tbb::parallel_for(tbb::blocked_range<size_t>(1, out.slices.size() > 1 ? out.slices.size() : 1),
                      [&](const tbb::blocked_range<size_t>& range) {
                          for (size_t l = range.begin(); l != range.end(); ++l) {
                              cancel();
                              const Slice& lower = out.slices[l - 1];
                              const Slice& upper = out.slices[l];
                              if (std::abs((upper.print_z - upper.height) - lower.print_z) > options.z_epsilon_mm)
                                  continue;
                              std::vector<Entry> entries;
                              entries.reserve(lower.regions.size());
                              for (size_t r = 0; r < lower.regions.size(); ++r)
                                  entries.emplace_back(box(lower.regions[r]), r);
                              bgi::rtree<Entry, bgi::quadratic<16>> index(entries.begin(), entries.end());
                              for (size_t r = 0; r < upper.regions.size(); ++r) {
                                  cancel();
                                  std::vector<Entry> candidates;
                                  index.query(bgi::intersects(box(upper.regions[r])), std::back_inserter(candidates));
                                  Node& node = out.nodes[out.layer_offsets[l] + r];
                                  for (const Entry& candidate : candidates) {
                                      cancel();
                                      ++tests[l];
                                      const ExPolygons overlap = intersection_ex(upper.regions[r], lower.regions[candidate.second],
                                                                                 ApplySafetyOffset::No);
                                      double           area    = 0.;
                                      for (const ExPolygon& p : overlap)
                                          area += p.area();
                                      if (area > area_epsilon)
                                          node.parents.push_back(out.layer_offsets[l - 1] + candidate.second);
                                  }
                                  std::sort(node.parents.begin(), node.parents.end());
                              }
                          }
                      });
    out.overlap_tests = std::accumulate(tests.begin(), tests.end(), size_t(0));
    out.geometry_ms   = elapsed_ms(geometry_start);

    const auto propagation_start = Clock::now();
    Groups     groups(out.nodes.size());
    for (size_t l = 0; l < out.slices.size(); ++l) {
        cancel();
        const bool on_platform = std::abs(out.slices[l].print_z - out.slices[l].height) <= options.z_epsilon_mm;
        for (size_t n = out.layer_offsets[l]; n < out.layer_offsets[l + 1]; ++n) {
            cancel();
            Node& node = out.nodes[n];
            out.edges += node.parents.size();
            node.platform_source = on_platform;
            if (on_platform) {
                groups.reliable[n] = 1;
                ++out.platform_sources;
            } else if (node.parents.empty()) {
                Track track;
                track.id          = out.tracks.size();
                track.birth_node  = n;
                track.birth_layer = l;
                node.birth_track  = track.id;
                groups.pending_tracks[n].push_back(track.id);
                out.tracks.push_back(track);
            }
            for (size_t parent : node.parents)
                groups.join(n, parent);
        }
        // Resolve the whole layer first: a sibling can connect through a printed lower fork.
        for (size_t n = out.layer_offsets[l]; n < out.layer_offsets[l + 1]; ++n) {
            const size_t root = groups.root(n);
            if (groups.reliable[root] && !groups.pending_tracks[root].empty()) {
                for (size_t id : groups.pending_tracks[root])
                    out.tracks[id].connection_layer = l;
                groups.pending_tracks[root].clear();
                groups.joined_at[root] = l;
            }
        }
        for (size_t n = out.layer_offsets[l]; n < out.layer_offsets[l + 1]; ++n) {
            const size_t root  = groups.root(n);
            out.nodes[n].state = !groups.reliable[root] ?
                                     State::Independent :
                                     (groups.joined_at[root] == std::optional<size_t>(l) ? State::Connecting : State::Reliable);
        }
    }
    out.status         = out.platform_sources == 0 ? Status::NoPlatformSource : Status::Complete;
    out.propagation_ms = elapsed_ms(propagation_start);

    const auto filter_start = Clock::now();
    // Group only history that was independent at that time. Joining the same
    // reliable body must not combine unrelated islands or inflate their height.
    std::vector<size_t> parent(out.nodes.size()), sizes(out.nodes.size(), 1);
    std::iota(parent.begin(), parent.end(), size_t(0));
    const auto root = [&parent](size_t n) {
        while (parent[n] != n) {
            parent[n] = parent[parent[n]];
            n         = parent[n];
        }
        return n;
    };
    for (size_t n = 0; n < out.nodes.size(); ++n) {
        cancel();
        if (out.nodes[n].state != State::Independent)
            continue;
        for (size_t p : out.nodes[n].parents) {
            if (out.nodes[p].state != State::Independent)
                continue;
            size_t a = root(n), b = root(p);
            if (a == b)
                continue;
            if (sizes[a] < sizes[b])
                std::swap(a, b);
            parent[b] = a;
            sizes[a] += sizes[b];
        }
    }
    std::vector<std::optional<size_t>> group_ids(out.nodes.size());
    for (size_t n = 0; n < out.nodes.size(); ++n) {
        cancel();
        Node& node = out.nodes[n];
        if (node.state != State::Independent)
            continue;
        auto& id = group_ids[root(n)];
        if (!id) {
            IslandGroup group;
            group.id          = out.island_groups.size();
            group.birth_layer = group.last_layer = node.layer;
            id                                   = group.id;
            out.island_groups.push_back(std::move(group));
        }
        node.island_group                 = *id;
        out.island_groups[*id].last_layer = node.layer;
    }
    for (Track& track : out.tracks) {
        cancel();
        track.island_group = *out.nodes[track.birth_node].island_group;
        IslandGroup& group = out.island_groups[track.island_group];
        group.tracks.push_back(track.id);
        if (track.connection_layer && (!group.connection_layer || *track.connection_layer < *group.connection_layer))
            group.connection_layer = track.connection_layer;
    }
    for (IslandGroup& group : out.island_groups) {
        cancel();
        if (!group.connection_layer)
            continue; // never-connected groups remain diagnostic only
        group.independent_height_mm = out.slices[*group.connection_layer].print_z - out.slices[group.birth_layer].print_z;
        group.candidate             = true;
        ++out.candidate_groups;
    }
    // Backfill the entire independent history without a minimum-height cutoff.
    // Connection-layer material and reliable descendants are not candidates.
    for (Node& node : out.nodes) {
        cancel();
        node.protection_candidate = node.island_group && out.island_groups[*node.island_group].candidate;
    }
    out.filter_ms = elapsed_ms(filter_start);
    return out;
}

} // namespace Slic3r::IndependentIslands
