#ifndef slic3r_IndependentIslandAnalysis_hpp_
#define slic3r_IndependentIslandAnalysis_hpp_

#include "ExPolygon.hpp"
#include <cstddef>
#include <functional>
#include <optional>
#include <vector>

namespace Slic3r::IndependentIslands {

enum class Status { Complete, NoPlatformSource, RaftUnsupported };
enum class State { Reliable, Independent, Connecting };

// Input owns geometry: no Layer pointers survive reslicing or perimeter generation.
struct Slice
{
    double     print_z = 0.;
    double     height  = 0.;
    ExPolygons regions;
};
struct Options
{
    bool   has_raft     = false;
    double z_epsilon_mm = 1e-5;
    // Physical area tolerance; converted using the active SCALING_FACTOR.
    // Numerical tolerance only, not a mechanical strength threshold.
    double overlap_epsilon_mm2 = 1e-12;
};
struct Node
{
    size_t                layer  = 0;
    size_t                region = 0;
    std::vector<size_t>   parents;                              // indices in Analysis::nodes, previous layer only
    State                 state           = State::Independent; // immutable snapshot at this layer's completion
    bool                  platform_source = false;
    std::optional<size_t> birth_track;
    std::optional<size_t> island_group; // independent history only; never includes reliable material
    bool                  protection_candidate = false;
};
struct Track
{
    size_t                id          = 0;
    size_t                birth_node  = 0;
    size_t                birth_layer = 0;
    std::optional<size_t> connection_layer;
    size_t                island_group = 0;
};
struct IslandGroup
{
    size_t                id          = 0;
    size_t                birth_layer = 0;
    size_t                last_layer  = 0;
    std::vector<size_t>   tracks;
    std::optional<size_t> connection_layer;
    std::optional<double> independent_height_mm; // connection Z minus earliest birth Z
    bool                  candidate = false;     // eventually connects to reliable model material; no height cutoff
};
struct Analysis
{
    Status                   status = Status::Complete;
    std::vector<Slice>       slices;
    std::vector<size_t>      layer_offsets; // size = slices.size() + 1
    std::vector<Node>        nodes;
    std::vector<Track>       tracks;
    std::vector<IslandGroup> island_groups;
    size_t                   candidate_groups = 0;
    size_t                   platform_sources = 0;
    size_t                   overlap_tests    = 0;
    size_t                   edges            = 0;
    double                   geometry_ms      = 0.;
    double                   propagation_ms   = 0.;
    double                   filter_ms        = 0.;
};

Analysis analyze(std::vector<Slice> slices, const Options& options = {}, const std::function<void()>& cancel = [] {});

} // namespace Slic3r::IndependentIslands
#endif
