#include "Print.hpp"
#include "../Color.hpp"
#include "ToolOrdering.hpp"
#include "ScopedToolQueries.hpp"
#include "ToolOrderUtils.hpp"
#include "Layer.hpp"
#include "ClipperUtils.hpp"
#include "ParameterUtils.hpp"
#include "ExtrusionEntity.hpp"
#include "ExtrusionEntityCollection.hpp"
#include "ShortestPath.hpp"
#include "libslic3r/FDM/NoWipeTowerMaterialChange.hpp"

// #define SLIC3R_DEBUG

// Make assert active if SLIC3R_DEBUG
#ifdef SLIC3R_DEBUG
    #define DEBUG
    #define _DEBUG
    #undef NDEBUG
#endif

#include <cassert>
#include <cstdlib>
#include <cmath>
#include <limits>
#include <algorithm>
#include <numeric>
#include <unordered_set>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <boost/multiprecision/cpp_int.hpp>

#include <libslic3r.h>
#include <tbb/parallel_for.h>
#include <tbb/task_arena.h>

namespace Slic3r {

const static bool g_wipe_into_objects = false;

unsigned int ToolOrdering::first_non_support_extruder(const PrintConfig& config, unsigned int initial_extruder) const
{
    if (initial_extruder == static_cast<unsigned int>(-1) ||
        !config.filament_is_support.get_at(initial_extruder))
        return initial_extruder;

    for (const LayerTools& layer_tools : m_layer_tools) {
        if (!layer_tools.has_object)
            continue;

        for (unsigned int extruder : layer_tools.extruders)
            if (!config.filament_is_support.get_at(extruder))
                return extruder;
    }

    return initial_extruder;
}

static bool sequence_has_filament_ids(const ConfigOptionInts* sequence)
{
    if (sequence == nullptr)
        return false;
    return std::any_of(sequence->values.begin(), sequence->values.end(), [](int id) { return id > 0; });
}

static LayerSeq layer_sequence_mode(const DynamicPrintConfig* config, const char* key, bool legacy_custom)
{
    if (config != nullptr && config->has(key)) {
        const int value = config->option(key)->getInt();
        if (value == int(flsGraySafe))
            return flsGraySafe;
        if (value == int(flsCutomize))
            return flsCutomize;
        if (value == int(flsAuto))
            return flsAuto;
        throw SlicingError(std::string("Invalid layer print sequence mode: ") + key);
    }
    // Projects created before the mode was persisted only have the sequence
    // array. Preserve that legacy representation as Customize.
    return legacy_custom ? flsCutomize : flsAuto;
}

static float filament_luminance(const PrintConfig& config, unsigned int filament_id_0based)
{
    if (filament_id_0based >= config.filament_colour.values.size())
        return 0.5f;

    ColorRGB color;
    if (!decode_color(config.filament_colour.values[filament_id_0based], color))
        return 0.5f;

    return 0.30f * color.r() + 0.59f * color.g() + 0.11f * color.b();
}

// Prefer a brighter first-layer start when complete plans have equal cost.
// This is a tie-breaking order, not a constraint on the chosen start.
static void sort_tool_order_by_luminance(std::vector<unsigned int>& tool_order, const PrintConfig& config)
{
    std::stable_sort(tool_order.begin(), tool_order.end(),
                     [&config](unsigned int lhs, unsigned int rhs) {
        const float lhs_luminance = filament_luminance(config, lhs);
        const float rhs_luminance = filament_luminance(config, rhs);
        return lhs_luminance > rhs_luminance;
    });
}


// Gray safe uses a directed ring: 0 (black) -> 100 (white) -> 0.
// These constants affect planning only; actual purge volumes stay unchanged.
static constexpr float k_gray_safe_jump_threshold = 30.f;
static constexpr float k_gray_safe_wrap_distance = 1.f;
static constexpr float k_gray_safe_ring_length = 100.f + k_gray_safe_wrap_distance;
static constexpr float k_gray_safe_distance_epsilon = 1e-4f;
// Gray-safe DP carries more than a flushing cost. Bound its memory separately
// from Auto's existing exact solver.
static constexpr int k_gray_safe_exact_max_extruders = 15;

static std::vector<std::vector<float>> make_gray_safe_distances(size_t num_extruders, const PrintConfig& config)
{
    std::vector<float> grays(num_extruders);
    for (size_t i = 0; i < num_extruders; ++i)
        grays[i] = 100.f * std::clamp(filament_luminance(config, static_cast<unsigned int>(i)), 0.f, 1.f);
    std::vector<std::vector<float>> distances(num_extruders, std::vector<float>(num_extruders, 0.f));
    for (size_t from = 0; from < num_extruders; ++from) {
        for (size_t to = 0; to < num_extruders; ++to) {
            const float delta = grays[to] - grays[from];
            distances[from][to] = delta >= 0.f ? delta : k_gray_safe_ring_length + delta;
        }
    }
    return distances;
}

// Excluding the largest gap in a directed circle gives a Hamiltonian path
// whose largest step is the second-largest gap. Any other path must cross
// at least one of these two gaps, so this is the minimum possible maximum.
// Sparse colors may require steps above the threshold; keep that best feasible
// bound instead of making the layer impossible to print.
static float gray_safe_minimum_max_jump(const std::vector<unsigned int>& extruders, const PrintConfig& config)
{
    if (extruders.size() < 2)
        return 0.f;
    std::vector<float> grays;
    grays.reserve(extruders.size());
    for (unsigned int extruder : extruders)
        grays.push_back(100.f * std::clamp(filament_luminance(config, extruder), 0.f, 1.f));
    std::sort(grays.begin(), grays.end());
    float largest = k_gray_safe_ring_length - grays.back() + grays.front();
    float second_largest = 0.f;
    for (size_t i = 1; i < grays.size(); ++i) {
        const float gap = grays[i] - grays[i - 1];
        if (gap > largest) {
            second_largest = largest;
            largest = gap;
        } else {
            second_largest = std::max(second_largest, gap);
        }
    }
    return second_largest;
}

// Lexicographic planning cost. Only Gray safe adds jumps and directed squared
// distance. Auto and Customize contribute their original flushing costs.
// Cross-layer changes also contribute flushing only: they happen before the
// next layer's model extrusion and must not force an unsafe model start.
struct ToolOrderingCost
{
    unsigned int jumps = 0;
    double gray_distance_squared = 0.;
    float flush = std::numeric_limits<float>::max();

    bool reachable() const { return flush != std::numeric_limits<float>::max(); }

    bool less(const ToolOrderingCost& other, float flush_epsilon = 1e-4f) const
    {
        if (!reachable())
            return false;
        if (!other.reachable())
            return true;
        if (jumps != other.jumps)
            return jumps < other.jumps;
        if (gray_distance_squared < other.gray_distance_squared - 1e-6)
            return true;
        if (gray_distance_squared > other.gray_distance_squared + 1e-6)
            return false;
        return flush < other.flush - flush_epsilon;
    }

    bool equivalent(const ToolOrderingCost& other, float flush_epsilon = 1e-4f) const
    {
        return reachable() && other.reachable() && jumps == other.jumps &&
               std::abs(gray_distance_squared - other.gray_distance_squared) <= 1e-6 &&
               std::abs(flush - other.flush) <= flush_epsilon;
    }

    ToolOrderingCost operator+(const ToolOrderingCost& other) const
    {
        return { jumps + other.jumps, gray_distance_squared + other.gray_distance_squared, flush + other.flush };
    }

    ToolOrderingCost with_flush(float volume) const
    {
        return { jumps, gray_distance_squared, flush + volume };
    }
};

// Maximum number of extruders for exact TSP bitmask DP (2^n states).
// Beyond this threshold, use LKH-style local search to avoid std::bad_alloc.
// n=20: 2^20 * 20 * 4B = 80MB per DP array, already near the practical limit.
static constexpr int k_tsp_exact_max_extruders = 20;
// Number of alternative large-layer endpoints exposed to the cross-layer DP.
static constexpr int k_lkh_endpoint_candidates = 16;

struct MixedSlotComponents
{
    std::vector<unsigned int> components_0based;
    std::vector<double>       ratios;
};

// Decode the complete component/ratio definition of a mixed row. Single-color
// custom rows contain one component, two-color rows use component_a/component_b,
// and 3+ color rows use the explicit list written by MixedFilamentDialog.
static MixedSlotComponents mixed_slot_components(const MixedFilament &mixed, size_t num_physical)
{
    MixedSlotComponents out;

    std::vector<unsigned int> component_ids;
    if (mixed.distribution_mode != int(MixedFilament::Simple) && !mixed.gradient_component_ids.empty()) {
        // Support both formats:
        // 1. New '|'-separated format: "1|2|11|12" (supports multi-digit IDs)
        // 2. Old compact format: "123" (single-char IDs 1-9, no separator)
        if (mixed.gradient_component_ids.find('|') != std::string::npos) {
            // New '|'-separated format
            std::string tok;
            for (char c : mixed.gradient_component_ids) {
                if (c >= '0' && c <= '9') {
                    tok.push_back(c);
                } else if (c == '|') {
                    if (!tok.empty()) {
                        try {
                            unsigned int id = std::stoi(tok);
                            if (id >= 1 && id <= num_physical &&
                                std::find(component_ids.begin(), component_ids.end(), id) == component_ids.end()) {
                                component_ids.push_back(id);
                            }
                        } catch (...) {}
                        tok.clear();
                    }
                }
            }
            if (!tok.empty()) {
                try {
                    unsigned int id = std::stoi(tok);
                    if (id >= 1 && id <= num_physical &&
                        std::find(component_ids.begin(), component_ids.end(), id) == component_ids.end()) {
                        component_ids.push_back(id);
                    }
                } catch (...) {}
            }
        } else {
            // Old compact format: single-char IDs '1'-'9'
            for (const char token : mixed.gradient_component_ids) {
                if (token < '1' || token > '9')
                    continue;
                const unsigned int id = unsigned(token - '0');
                if (id > num_physical || std::find(component_ids.begin(), component_ids.end(), id) != component_ids.end())
                    continue;
                component_ids.push_back(id);
            }
        }
    }

    if (component_ids.size() >= 3) {
        std::vector<int> weights;
        std::string      token;
        for (const char c : mixed.gradient_component_weights) {
            if (c >= '0' && c <= '9') {
                token.push_back(c);
            } else if (!token.empty()) {
                weights.push_back(std::atoi(token.c_str()));
                token.clear();
            }
        }
        if (!token.empty())
            weights.push_back(std::atoi(token.c_str()));
        if (weights.size() != component_ids.size())
            weights.assign(component_ids.size(), 1);

        double weight_sum = 0.;
        for (size_t i = 0; i < component_ids.size(); ++i) {
            if (weights[i] <= 0)
                continue;
            out.components_0based.push_back(component_ids[i] - 1u);
            out.ratios.push_back(double(weights[i]));
            weight_sum += double(weights[i]);
        }
        if (out.components_0based.size() >= 2 && weight_sum > 0.) {
            for (double &ratio : out.ratios)
                ratio /= weight_sum;
            return out;
        }
        out = {};
    }

    if (mixed.is_single_component() && mixed.component_a <= num_physical) {
        out.components_0based = {mixed.component_a - 1u};
        out.ratios             = {1.0};
    } else if (mixed.component_a >= 1 && mixed.component_a <= num_physical &&
        mixed.component_b >= 1 && mixed.component_b <= num_physical &&
        mixed.component_a != mixed.component_b) {
        const double ratio_b = std::clamp(double(mixed.mix_b_percent) / 100.0, 0.05, 0.95);
        out.components_0based = {mixed.component_a - 1u, mixed.component_b - 1u};
        out.ratios             = {1.0 - ratio_b, ratio_b};
    }
    return out;
}

// Rebuild the logical order used by mixed-component block expansion. The
// minimum-flush optimizer deliberately operates on one physical representative
// per mixed slot; the logical token puts the complete component block back at
// that representative's optimized position.
static std::vector<unsigned int> logical_mixed_block_order(
    const std::vector<unsigned int>            &physical_order,
    const std::vector<unsigned int>            &raw_mixed_slots_0based,
    const std::map<unsigned int, unsigned int> &slot_anchors_0based)
{
    std::vector<unsigned int> mixed_slots = raw_mixed_slots_0based;
    std::sort(mixed_slots.begin(), mixed_slots.end());
    mixed_slots.erase(std::unique(mixed_slots.begin(), mixed_slots.end()),
                      mixed_slots.end());

    std::vector<unsigned int> logical_order;
    logical_order.reserve(physical_order.size() + mixed_slots.size());
    std::unordered_set<unsigned int> emitted_slots;
    emitted_slots.reserve(mixed_slots.size());

    for (unsigned int physical : physical_order) {
        for (unsigned int mixed_slot : mixed_slots) {
            const auto anchor_it = slot_anchors_0based.find(mixed_slot);
            if (anchor_it != slot_anchors_0based.end() &&
                anchor_it->second == physical &&
                emitted_slots.insert(mixed_slot).second)
                logical_order.emplace_back(mixed_slot);
        }
        logical_order.emplace_back(physical);
    }
    for (unsigned int mixed_slot : mixed_slots)
        if (slot_anchors_0based.count(mixed_slot) != 0 &&
            emitted_slots.insert(mixed_slot).second)
            logical_order.emplace_back(mixed_slot);

    return logical_order;
}

// Expand logical FullSpectrum tokens into unique physical component blocks.
// This is intentionally pure so the minimum-flush optimizer and the final
// LayerTools mutation use exactly the same execution-order projection.
static std::vector<unsigned int> expand_mixed_component_blocks(
    const std::vector<unsigned int>                   &physical_order,
    const std::vector<unsigned int>                   &logical_order,
    const std::vector<LayerTools::MixedSubLayerGroup> &groups)
{
    std::set<unsigned int> executable_set(physical_order.begin(),
                                          physical_order.end());
    for (const LayerTools::MixedSubLayerGroup &group : groups)
        executable_set.insert(group.components_0based.begin(),
                              group.components_0based.end());

    if (groups.empty()) {
        std::vector<unsigned int> ordered;
        ordered.reserve(executable_set.size());
        std::set<unsigned int> emitted;
        for (unsigned int physical : physical_order)
            if (emitted.insert(physical).second)
                ordered.emplace_back(physical);
        return ordered;
    }

    const size_t group_count = groups.size();
    std::vector<size_t> parent(group_count);
    std::iota(parent.begin(), parent.end(), size_t(0));
    auto find_root = [&parent](size_t node) {
        size_t root = node;
        while (parent[root] != root)
            root = parent[root];
        while (parent[node] != node) {
            const size_t next = parent[node];
            parent[node] = root;
            node = next;
        }
        return root;
    };
    auto unite = [&parent, &find_root](size_t lhs, size_t rhs) {
        lhs = find_root(lhs);
        rhs = find_root(rhs);
        if (lhs != rhs)
            parent[rhs] = lhs;
    };

    std::map<unsigned int, size_t> first_group_for_component;
    for (size_t group_idx = 0; group_idx < group_count; ++group_idx) {
        for (unsigned int component : groups[group_idx].components_0based) {
            auto [it, inserted] =
                first_group_for_component.emplace(component, group_idx);
            if (!inserted)
                unite(group_idx, it->second);
        }
    }

    std::map<size_t, std::set<unsigned int>> cluster_components;
    std::map<unsigned int, size_t>           slot_to_cluster;
    std::map<unsigned int, size_t>           component_to_cluster;
    for (size_t group_idx = 0; group_idx < group_count; ++group_idx) {
        const size_t root = find_root(group_idx);
        const LayerTools::MixedSubLayerGroup &group = groups[group_idx];
        slot_to_cluster[group.mixed_slot_0based] = root;
        for (unsigned int component : group.components_0based) {
            cluster_components[root].insert(component);
            component_to_cluster[component] = root;
        }
    }

    const std::vector<unsigned int> &effective_logical_order =
        logical_order.empty() ? physical_order : logical_order;
    std::set<size_t> clusters_with_logical_slot;
    for (unsigned int logical_id : effective_logical_order) {
        const auto slot_it = slot_to_cluster.find(logical_id);
        if (slot_it != slot_to_cluster.end())
            clusters_with_logical_slot.insert(slot_it->second);
    }

    std::vector<unsigned int> ordered;
    ordered.reserve(executable_set.size());
    std::set<unsigned int> emitted_components;
    std::set<size_t>       emitted_clusters;
    auto emit_physical = [&](unsigned int physical) {
        if (executable_set.count(physical) != 0 &&
            emitted_components.insert(physical).second)
            ordered.emplace_back(physical);
    };
    auto emit_cluster = [&](size_t root) {
        if (!emitted_clusters.insert(root).second)
            return;
        const auto cluster_it = cluster_components.find(root);
        if (cluster_it == cluster_components.end())
            return;
        for (unsigned int component : cluster_it->second)
            emit_physical(component);
    };

    for (unsigned int logical_id : effective_logical_order) {
        const auto slot_it = slot_to_cluster.find(logical_id);
        if (slot_it != slot_to_cluster.end()) {
            emit_cluster(slot_it->second);
            continue;
        }

        const auto component_it = component_to_cluster.find(logical_id);
        if (component_it != component_to_cluster.end()) {
            if (clusters_with_logical_slot.count(component_it->second) == 0)
                emit_cluster(component_it->second);
            continue;
        }
        emit_physical(logical_id);
    }

    // Malformed or legacy metadata must not make a component or an unrelated
    // physical tool disappear.
    for (size_t group_idx = 0; group_idx < group_count; ++group_idx)
        emit_cluster(find_root(group_idx));
    for (unsigned int physical : physical_order)
        emit_physical(physical);

    assert(ordered.size() == executable_set.size());
    return ordered;
}

float flush_volume_from_matrix(const PrintConfig& config, unsigned int old_extruder, unsigned int new_extruder)
{
    const size_t number_of_extruders = config.filament_diameter.size();
    if (old_extruder >= number_of_extruders || new_extruder >= number_of_extruders)
        return 0.f;
    const size_t nozzle_count = std::max<size_t>(1, config.nozzle_diameter.size());
    const size_t target_nozzle = std::min<size_t>(get_physical_nozzle_index(config, new_extruder), nozzle_count - 1);
    const std::vector<double> flush_matrix = get_flush_volumes_matrix(
        config.flush_volumes_matrix.values, target_nozzle, nozzle_count, number_of_extruders);
    if (flush_matrix.size() != number_of_extruders * number_of_extruders)
        return 0.f;
    return float(flush_matrix[old_extruder * number_of_extruders + new_extruder] * config.flush_multiplier.value);
}

float flush_volume_from_matrix(const std::vector<double>& flush_volumes_matrix, size_t nozzle_count, double flush_multiplier,
                               unsigned int old_extruder, unsigned int new_extruder)
{
    const std::vector<double> flush_matrix = get_flush_volumes_matrix(flush_volumes_matrix, 0, nozzle_count);
    const unsigned int number_of_extruders = (unsigned int)(std::sqrt(double(flush_matrix.size())) + EPSILON);
    if (number_of_extruders == 0 ||
        flush_matrix.size() < size_t(number_of_extruders) * number_of_extruders ||
        old_extruder >= number_of_extruders || new_extruder >= number_of_extruders)
        return 0.f;

    return float(flush_matrix[old_extruder * number_of_extruders + new_extruder] * flush_multiplier);
}

static double skeleton_wipe_path_width_multiplier(const ExtrusionPath& path, float wipe_line_width)
{
    if (wipe_line_width <= 0.f || path.role() != erInternalInfill || path.width <= 0.f || path.mm3_per_mm <= 0. ||
        dynamic_cast<const ExtrusionPathSloped*>(&path) != nullptr)
        return 1.;

    return std::max(1., double(wipe_line_width) / double(path.width));
}

float skeleton_wipe_line_width(const Print& print, const PrintRegion& region, unsigned int extruder)
{
    const double nozzle_diameter = get_physical_nozzle_diameter(print.config(), extruder);
    return float(std::max(0., region.config().skeleton_wipe_line_width.get_abs_value(nozzle_diameter)));
}

double skeleton_wipe_volume(const ExtrusionEntity& entity, float wipe_line_width)
{
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity); path != nullptr)
        return path->total_volume() * skeleton_wipe_path_width_multiplier(*path, wipe_line_width);

    if (const auto* multipath = dynamic_cast<const ExtrusionMultiPath*>(&entity); multipath != nullptr) {
        double volume = 0.;
        for (const ExtrusionPath& path : multipath->paths)
            volume += path.total_volume() * skeleton_wipe_path_width_multiplier(path, wipe_line_width);
        return volume;
    }

    if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity); loop != nullptr) {
        double volume = 0.;
        for (const ExtrusionPath& path : loop->paths)
            volume += path.total_volume() * skeleton_wipe_path_width_multiplier(path, wipe_line_width);
        return volume;
    }

    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity); collection != nullptr) {
        double volume = 0.;
        for (const ExtrusionEntity* child : collection->entities)
            volume += skeleton_wipe_volume(*child, wipe_line_width);
        return volume;
    }

    return entity.total_volume();
}

float skeleton_wipe_volume(const Print& print, const PrintRegion& region, unsigned int extruder, const ExtrusionEntity& entity)
{
    return float(skeleton_wipe_volume(entity, skeleton_wipe_line_width(print, region, extruder)));
}
// Match Bambu's fixed-layer mixed-filament scheduling: make UI ratios such as
// 0.67/0.33 settle on a short, repeatable 2/1 layer cadence instead of a very
// long 67/33 cycle.
static double snap_mixed_ratio_to_simple_fraction(double ratio, int max_denominator = 10)
{
    double best_ratio = ratio;
    double best_error = 1.0;
    for (int denominator = 1; denominator <= max_denominator; ++denominator) {
        const int numerator = std::clamp(int(std::lround(ratio * denominator)), 0, denominator);
        const double candidate = double(numerator) / denominator;
        const double error = std::abs(candidate - ratio);
        if (error < best_error) {
            best_error = error;
            best_ratio = candidate;
        }
    }
    return best_ratio;
}

// Select one component for a full-height layer using the same deficit
// round-robin policy as BambuStudio. Unlike simple component alternation,
// this preserves the configured mixing ratio (including 3+ color mixes).
static size_t mixed_component_for_full_layer(const MixedSlotComponents &slot,
                                             int                        layer_index,
                                             unsigned int               slot_offset)
{
    if (slot.components_0based.empty() || slot.ratios.size() != slot.components_0based.size())
        return 0;

    std::vector<double> ratios = slot.ratios;
    double ratio_sum = 0.0;
    for (double &ratio : ratios) {
        ratio = snap_mixed_ratio_to_simple_fraction(std::clamp(ratio, 0.0, 1.0));
        ratio_sum += ratio;
    }
    if (ratio_sum <= 0.0)
        return 0;
    for (double &ratio : ratios)
        ratio /= ratio_sum;

    // Integer arithmetic keeps the cadence deterministic across platforms.
    constexpr long long scale = 1000000LL;
    std::vector<long long> weights(ratios.size(), 0LL);
    long long weight_sum = 0LL;
    for (size_t i = 0; i < ratios.size(); ++i) {
        weights[i] = std::llround(ratios[i] * scale);
        weight_sum += weights[i];
    }
    if (weight_sum <= 0LL)
        return 0;
    // Absorb rounding residue into the dominant component so one scheduling
    // cycle always sums to exactly `scale`.
    const size_t dominant = size_t(std::distance(weights.begin(), std::max_element(weights.begin(), weights.end())));
    weights[dominant] += scale - weight_sum;

    long long common_divisor = 0LL;
    for (const long long weight : weights)
        common_divisor = std::gcd(common_divisor, std::abs(weight));
    const size_t cycle_length = common_divisor > 0LL ? size_t(scale / common_divisor) : 1u;
    const size_t target_step = (size_t(std::max(layer_index, 0)) + size_t(slot_offset)) % cycle_length;

    std::vector<long long> deficit(weights.size(), 0LL);
    size_t selected = 0;
    for (size_t step = 0; step <= target_step; ++step) {
        for (size_t i = 0; i < weights.size(); ++i)
            deficit[i] += weights[i];
        selected = 0;
        for (size_t i = 1; i < deficit.size(); ++i)
            if (deficit[i] > deficit[selected])
                selected = i;
        deficit[selected] -= scale;
    }
    return selected;
}

// Helper to resolve a mixed filament ID to a physical extruder, considering
// optional layer-height cadence overrides from the print settings.
static unsigned int resolve_mixed_with_layer_heights(const MixedFilamentManager *mixed_mgr,
                                              size_t                      num_physical,
                                              unsigned int                filament_id_1based,
                                              int                         layer_index,
                                              float                       layer_print_z,
                                              float                       layer_height,
                                              float                       layer_height_a,
                                              float                       layer_height_b,
                                              float                       base_layer_height,
                                              bool                        enable_sublayer = true,
                                              size_t                      total_layer_count = 0,
                                              unsigned int                slot_offset = 0)
{
    if (mixed_mgr == nullptr || filament_id_1based <= num_physical)
        return filament_id_1based;
    if (!mixed_mgr->is_mixed(filament_id_1based, num_physical))
        return filament_id_1based;

    const MixedFilament *mixed_row = mixed_mgr->mixed_filament_from_id(filament_id_1based, num_physical);

    // Sublayer disabled: keep the normal layer height and distribute complete
    // layers according to the configured mix ratio.
    if (!enable_sublayer) {
        if (mixed_row != nullptr) {
            const MixedSlotComponents slot = mixed_slot_components(*mixed_row, num_physical);
            if (slot.components_0based.size() >= 2) {
                const size_t pick = mixed_component_for_full_layer(slot, layer_index, slot_offset);
                return slot.components_0based[pick] + 1u; // convert 0-based ? 1-based
            }
            if (mixed_row->component_a > 0 && mixed_row->component_b > 0)
                return ((layer_index + slot_offset) % 2 == 0) ? mixed_row->component_a : mixed_row->component_b;
        }
        return filament_id_1based;
    }

    // The layer-height/gradient overrides below are two-color algorithms.
    // Preserve the generic N-color resolver for rows containing 3+ members
    // when sublayers ARE enabled (sublayer groups handle the geometry split).
    if (mixed_row != nullptr && mixed_slot_components(*mixed_row, num_physical).components_0based.size() >= 3)
        return mixed_mgr->resolve(filament_id_1based, num_physical, layer_index, layer_print_z, layer_height);

    // Sublayer enabled + gradient active: use run-based linear interpolation
    // (aligned with Bambu's approach).  Bypasses MixedFilamentManager::resolve()
    // which uses height_weighted cadence that degenerates when cycle_h ? layer_height.
    // total_layer_count is passed by the caller (m_layer_tools.size() or LayerTools field).
    if (mixed_row != nullptr && mixed_row->gradient_enabled &&
        mixed_row->component_a > 0 && mixed_row->component_b > 0 &&
        total_layer_count > 1) {
        // Run spans layers 1..N-1 (layer 0 excluded, matching resolve_mixed_sublayers).
        const size_t N = total_layer_count - 1;
        const int grad_idx = layer_index - 1;  // layer 0 excluded
        if (grad_idx >= 0 && static_cast<size_t>(grad_idx) < N) {
            const size_t idx = static_cast<size_t>(grad_idx);
            const double t = (N > 0) ? (2.0 * idx + 1.0) / (2.0 * N) : 0.5;
            // The gradient curve evaluates to component_a's ratio (see
            // MixedFilament.hpp: y = share of A, 1 - y = share of B). Keep
            // ratio_a on that side; swapping the two here makes the printed
            // ramp run opposite to what the dialog curve shows.
            double ratio_a;
            if (!mixed_row->gradient_curve.empty()) {
                ratio_a = sample_gradient_curve(mixed_row->gradient_curve, t);
            } else {
                // Linear fallback for the default A->B direction: mostly A at
                // the bottom, mostly B at the top.
                const double gradient_start = 0.90;
                const double gradient_end   = 0.10;
                ratio_a = gradient_start + (gradient_end - gradient_start) * t;
            }
            ratio_a = std::clamp(ratio_a, 0.0, 1.0);
            const double ratio_b = 1.0 - ratio_a;
            // Quantize to integer cadence
            const int ra = std::max(1, int(std::lround(ratio_a * 100.0)));
            const int rb = std::max(1, int(std::lround(ratio_b * 100.0)));
            const int cycle = ra + rb;
            if (cycle > 0) {
                const int pos = ((layer_index % cycle) + cycle) % cycle;
                const unsigned int selected = (pos < ra) ? mixed_row->component_a : mixed_row->component_b;
                return selected;
            }
        }
        // Cannot compute run-based gradient ? fall through to mixed_mgr->resolve().
    }

    // Sublayer enabled + gradient NOT active: use mix_b_percent for fixed-ratio
    // layer alternation.  Prevents fall-through to height_weighted cadence in
    // MixedFilamentManager::resolve() which may produce non-50:50 ratios.
    if (mixed_row != nullptr && !mixed_row->gradient_enabled &&
        mixed_row->component_a > 0 && mixed_row->component_b > 0) {
        const int rb = std::max(1, int(std::lround(double(mixed_row->mix_b_percent) / 100.0 * 100.0)));
        const int ra = std::max(1, 100 - rb);
        const int cycle = ra + rb;
        if (cycle > 0) {
            const int pos = ((layer_index % cycle) + cycle) % cycle;
            return (pos < ra) ? mixed_row->component_a : mixed_row->component_b;
        }
    }

    const bool can_apply_auto_height_override = mixed_row != nullptr &&
        !mixed_row->custom && mixed_row->is_available(num_physical);

    if (can_apply_auto_height_override && (layer_height_a > 0.f || layer_height_b > 0.f)) {
        const float safe_base = std::max<float>(0.01f, base_layer_height);
        const int ratio_a = std::max(1, int(std::lround((layer_height_a > 0.f ? layer_height_a : safe_base) / safe_base)));
        const int ratio_b = std::max(1, int(std::lround((layer_height_b > 0.f ? layer_height_b : safe_base) / safe_base)));
        const int cycle   = ratio_a + ratio_b;

        if (cycle > 0) {
            const int pos = ((layer_index % cycle) + cycle) % cycle;
            return pos < ratio_a ? mixed_row->component_a : mixed_row->component_b;
        }
    }

    return mixed_mgr->resolve(filament_id_1based, num_physical, layer_index, layer_print_z, layer_height);
}
static bool can_flush_into_skeleton(const ExtrusionEntityCollection& eec, const PrintConfig& print_config, const PrintObject& object)
{
    return with_tower_skeleton_capability(print_config)
        && object.config().flush_into_skeleton.value
        && eec.role() == erInternalInfill;
}
static bool is_layer_filament_wipe_packing_skeleton(const ExtrusionEntity* entity)
{
    if (entity == nullptr || entity->role() != erInternalInfill)
        return false;
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(entity); path != nullptr)
        return path->is_locked_zag_skeleton();
    if (const auto* multipath = dynamic_cast<const ExtrusionMultiPath*>(entity); multipath != nullptr)
        return !multipath->paths.empty() && std::all_of(multipath->paths.begin(), multipath->paths.end(),
            [](const ExtrusionPath& path) { return path.is_locked_zag_skeleton(); });
    if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(entity); loop != nullptr)
        return !loop->paths.empty() && std::all_of(loop->paths.begin(), loop->paths.end(),
            [](const ExtrusionPath& path) { return path.is_locked_zag_skeleton(); });
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(entity); collection != nullptr)
        return !collection->entities.empty() && std::all_of(collection->entities.begin(), collection->entities.end(),
            [](const ExtrusionEntity* child) { return is_layer_filament_wipe_packing_skeleton(child); });
    return false;
}
static ExtrusionEntityCollection* new_collection_like(const ExtrusionEntityCollection& source)
{
    auto* out = new ExtrusionEntityCollection();
    out->no_sort = source.no_sort;
    out->texture_mapping_extruder_override = source.texture_mapping_extruder_override;
    out->loop_node_range = source.loop_node_range;
    if (!source.can_reverse())
        out->set_reverse();
    return out;
}

// Texture Mapping intentionally keeps its virtual runtime ID in the region
// config, while generated sidewall paths carry the executable physical tool.
// Any scheduling logic operating on an already-generated layer must prefer
// that path metadata and leave FullSpectrum's existing resolution unchanged.
static int scheduled_wall_filament_1based(const LayerRegion& layer_region,
                                          size_t             num_physical)
{
    const int physical_tool_0based =
        layer_region.perimeters.texture_mapping_extruder_override;
    if (physical_tool_0based < 0)
        return layer_region.region().config().wall_filament.value;
    if (size_t(physical_tool_0based) >= num_physical)
        throw SlicingError("Texture Mapping wall contains a non-physical tool override.");
    return physical_tool_0based + 1;
}

static unsigned int scheduled_wall_extruder_0based(const LayerTools&  layer_tools,
                                                    const LayerRegion& layer_region)
{
    const int physical_tool_0based =
        layer_region.perimeters.texture_mapping_extruder_override;
    if (physical_tool_0based >= 0) {
        if (size_t(physical_tool_0based) >= layer_tools.num_physical)
            throw SlicingError("Texture Mapping wall contains a non-physical tool override.");
        return unsigned(physical_tool_0based);
    }
    return layer_tools.wall_filament(layer_region.region());
}

static ExtrusionPath* clone_path_with_polyline(const ExtrusionPath& source, Polyline&& polyline)
{
    auto* path = dynamic_cast<ExtrusionPath*>(source.clone());
    if (path != nullptr)
        path->polyline = std::move(polyline);
    return path;
}

bool WipingExtrusions::split_skeleton_collection_for_wipe(ExtrusionEntityCollection& fills, size_t fill_idx, float volume_limit,
                                           ExtrusionEntityCollection*& wipe_collection, float& wipe_volume, float wipe_line_width)
{
    wipe_collection = nullptr;
    wipe_volume = 0.f;

    if (volume_limit <= EPSILON || fill_idx >= fills.entities.size())
        return false;

    auto* source = dynamic_cast<ExtrusionEntityCollection*>(fills.entities[fill_idx]);
    if (source == nullptr)
        return false;

    const double source_volume = skeleton_wipe_volume(*source, wipe_line_width);
    if (source_volume <= double(volume_limit) + EPSILON) {
        wipe_collection = source;
        wipe_volume = float(source_volume);
        return true;
    }

    // Shared PrintObjects and multiple instances may already use this collection
    // for another wipe. Splitting replaces its address and may clone a boundary
    // path, so preserve every object's override and target on both new parts.
    std::vector<std::pair<const PrintObject*, ExtruderPerCopy>> previous_overrides;
    for (const auto& entry : entity_map)
        if (std::get<0>(entry.first) == source)
            previous_overrides.emplace_back(std::get<1>(entry.first), entry.second);

    std::vector<decltype(skeleton_flush_entity_targets)::value_type> previous_targets;
    for (const auto& target : skeleton_flush_entity_targets)
        if (std::get<0>(target) == source)
            previous_targets.push_back(target);

    std::unordered_set<const ExtrusionEntity*> previous_entities;
    auto collect_entities = [&](auto&& self, const ExtrusionEntity* entity) -> void {
        previous_entities.insert(entity);
        if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(entity); collection != nullptr)
            for (const ExtrusionEntity* child : collection->entities)
                self(self, child);
    };
    if (!previous_targets.empty())
        collect_entities(collect_entities, source);

    auto* wipe_part = new_collection_like(*source);
    auto* rest_part = new_collection_like(*source);
    bool put_remaining_to_rest = false;

    for (ExtrusionEntity* entity : source->entities) {
        if (put_remaining_to_rest) {
            rest_part->entities.emplace_back(entity);
            continue;
        }

        const double entity_volume = skeleton_wipe_volume(*entity, wipe_line_width);
        if (double(wipe_volume) + entity_volume <= double(volume_limit) + EPSILON) {
            wipe_part->entities.emplace_back(entity);
            wipe_volume += float(entity_volume);
            continue;
        }

        const double remaining_volume = double(volume_limit) - double(wipe_volume);
        if (remaining_volume > EPSILON) {
            if (auto* path = dynamic_cast<ExtrusionPath*>(entity); path != nullptr && path->mm3_per_mm > 0.) {
                Polyline wipe_polyline;
                Polyline rest_polyline;
                const double split_length = scale_(remaining_volume / (path->mm3_per_mm * skeleton_wipe_path_width_multiplier(*path, wipe_line_width)));
                if (path->polyline.split_at_length(split_length, &wipe_polyline, &rest_polyline)) {
                    if (wipe_polyline.is_valid()) {
                        if (ExtrusionPath* wipe_path = clone_path_with_polyline(*path, std::move(wipe_polyline)); wipe_path != nullptr) {
                            wipe_part->entities.emplace_back(wipe_path);
                            wipe_volume += float(skeleton_wipe_volume(*wipe_path, wipe_line_width));
                        }
                    }
                    if (rest_polyline.is_valid()) {
                        if (ExtrusionPath* rest_path = clone_path_with_polyline(*path, std::move(rest_polyline)); rest_path != nullptr)
                            rest_part->entities.emplace_back(rest_path);
                    }
                    delete entity;
                    put_remaining_to_rest = true;
                    continue;
                }
            }
        }

        rest_part->entities.emplace_back(entity);
        put_remaining_to_rest = true;
    }

    source->entities.clear();

    for (const auto& entry : previous_overrides) {
        entity_map.erase(std::make_tuple(source, entry.first));
        for (const auto* part : {wipe_part, rest_part})
            if (!part->empty())
                entity_map[std::make_tuple(part, entry.first)] = entry.second;
    }
    if (!previous_targets.empty()) {
        for (auto it = skeleton_flush_entity_targets.begin(); it != skeleton_flush_entity_targets.end();) {
            if (previous_entities.find(std::get<0>(*it)) != previous_entities.end())
                it = skeleton_flush_entity_targets.erase(it);
            else
                ++it;
        }
        auto restore_target = [&](auto&& self, const ExtrusionEntity* entity, const auto& target) -> void {
            skeleton_flush_entity_targets.emplace(entity, std::get<1>(target), std::get<2>(target),
                                                   std::get<3>(target), std::get<4>(target));
            if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(entity); collection != nullptr)
                for (const ExtrusionEntity* child : collection->entities)
                    self(self, child, target);
        };
        for (const auto& target : previous_targets)
            for (const auto* part : {wipe_part, rest_part})
                if (!part->empty())
                    restore_target(restore_target, part, target);
    }

    if (wipe_part->empty()) {
        delete wipe_part;
        if (rest_part->empty()) {
            delete rest_part;
            return false;
        }
        fills.entities[fill_idx] = rest_part;
        delete source;
        return false;
    }

    fills.entities[fill_idx] = wipe_part;
    if (rest_part->empty()) {
        delete rest_part;
    } else {
        fills.entities.insert(fills.entities.begin() + fill_idx + 1, rest_part);
    }
    delete source;

    wipe_collection = wipe_part;
    return true;
}

static unsigned int resolve_matrix_extruder_1based(const MixedFilamentManager *mixed_mgr,
                                                   size_t                      num_physical,
                                                   unsigned int                filament_id_1based,
                                                   int                         layer_index,
                                                   float                       layer_print_z,
                                                   float                       layer_height,
                                                   float                       layer_height_a,
                                                   float                       layer_height_b,
                                                   float                       base_layer_height,
                                                   unsigned int                matrix_extruder_count,
                                                   bool                        enable_sublayer = true,
                                                   size_t                      total_layer_count = 0,
                                                   unsigned int                slot_offset = 0)
{
    if (matrix_extruder_count == 0)
        return 0;

    const unsigned int resolved = resolve_mixed_with_layer_heights(mixed_mgr,
                                                                   num_physical,
                                                                   filament_id_1based,
                                                                   layer_index,
                                                                   layer_print_z,
                                                                   layer_height,
                                                                   layer_height_a,
                                                                   layer_height_b,
                                                                   base_layer_height,
                                                                   enable_sublayer,
                                                                   total_layer_count,
                                                                   slot_offset);
    return (resolved >= 1 && resolved <= matrix_extruder_count) ? resolved : 1;
}

// LKH-inspired local search for large layers. The first entry is fixed to keep
// the same start-node contract as the exact bitmask DP below.
static std::vector<unsigned int> solve_extruder_order_with_lkh_local_search(const std::vector<std::vector<float>>& wipe_volumes,
                                                                            const std::vector<unsigned int>&      all_extruders,
                                                                            float*                               min_cost = nullptr)
{
    if (all_extruders.empty()) {
        if (min_cost)
            *min_cost = 0.f;
        return all_extruders;
    }

    constexpr int max_passes = 200;
    constexpr int max_block  = 4;

    auto sequence_cost = [&](const std::vector<unsigned int>& seq) {
        float total = 0.f;
        for (size_t i = 1; i < seq.size(); ++i)
            total += wipe_volumes[seq[i - 1]][seq[i]];
        return total;
    };

    auto greedy_seed = [&]() {
        std::vector<unsigned int> seq;
        seq.reserve(all_extruders.size());
        std::vector<char> used(all_extruders.size(), 0);

        int cur = 0;
        used[cur] = 1;
        seq.emplace_back(all_extruders[cur]);

        while (seq.size() < all_extruders.size()) {
            int   best_idx  = -1;
            float best_cost = std::numeric_limits<float>::max();
            for (int i = 0; i < static_cast<int>(all_extruders.size()); ++i) {
                if (used[i])
                    continue;
                float c = wipe_volumes[all_extruders[cur]][all_extruders[i]];
                if (c < best_cost || (c == best_cost && (best_idx == -1 || all_extruders[i] < all_extruders[best_idx]))) {
                    best_idx  = i;
                    best_cost = c;
                }
            }
            assert(best_idx >= 0);
            used[best_idx] = 1;
            seq.emplace_back(all_extruders[best_idx]);
            cur = best_idx;
        }
        return seq;
    };

    auto consider = [&](const std::vector<unsigned int>& candidate,
                        float&                           best_cost,
                        std::vector<unsigned int>&       best_seq) {
        float c = sequence_cost(candidate);
        if (c < best_cost) {
            best_cost = c;
            best_seq  = candidate;
        }
    };

    auto improve_once = [&](std::vector<unsigned int>& seq, float& cost) {
        const int n = static_cast<int>(seq.size());
        std::vector<unsigned int> best_seq  = seq;
        float                     best_cost = cost;

        for (int i = 1; i < n; ++i) {
            for (int j = i + 1; j < n; ++j) {
                auto candidate = seq;
                std::swap(candidate[i], candidate[j]);
                consider(candidate, best_cost, best_seq);
            }
        }

        for (int i = 1; i + 1 < n; ++i) {
            for (int j = i + 1; j < n; ++j) {
                auto candidate = seq;
                std::reverse(candidate.begin() + i, candidate.begin() + j + 1);
                consider(candidate, best_cost, best_seq);
            }
        }

        const int block_limit = std::min(max_block, n - 1);
        for (int len = 1; len <= block_limit; ++len) {
            for (int i = 1; i + len <= n; ++i) {
                int j = i + len;
                std::vector<unsigned int> rest;
                rest.reserve(n - len);
                for (int p = 0; p < n; ++p) {
                    if (p < i || p >= j)
                        rest.emplace_back(seq[p]);
                }
                std::vector<unsigned int> block(seq.begin() + i, seq.begin() + j);
                for (int pos = 1; pos <= static_cast<int>(rest.size()); ++pos) {
                    auto candidate = rest;
                    candidate.insert(candidate.begin() + pos, block.begin(), block.end());
                    if (candidate != seq)
                        consider(candidate, best_cost, best_seq);
                }
            }
        }

        if (best_cost < cost) {
            seq  = std::move(best_seq);
            cost = best_cost;
            return true;
        }
        return false;
    };

    std::vector<unsigned int> seq       = greedy_seed();
    float                     best_cost = sequence_cost(seq);
    for (int pass = 0; pass < max_passes; ++pass) {
        if (!improve_once(seq, best_cost))
            break;
    }

    if (min_cost)
        *min_cost = best_cost;
    return seq;
}


// Shortest hamilton path problem
static std::vector<unsigned int> solve_extruder_order(const std::vector<std::vector<float>>& wipe_volumes, std::vector<unsigned int> all_extruders, std::optional<unsigned int> start_extruder_id,
                                                    int exact_node_limit = k_tsp_exact_max_extruders)
{
    if (all_extruders.empty())
        return all_extruders;

    bool add_start_extruder_flag = false;

    if (start_extruder_id) {
        auto start_iter = std::find(all_extruders.begin(), all_extruders.end(), *start_extruder_id);
        if (start_iter == all_extruders.end())
            all_extruders.insert(all_extruders.begin(), *start_extruder_id), add_start_extruder_flag = true;
        else
            std::swap(*all_extruders.begin(), *start_iter);
    }
    // When start_extruder_id is nullopt, just treat the first element as start (no swap needed).

    const int n          = (int) all_extruders.size();
    const float INF_COST = std::numeric_limits<float>::max();

    // LKH-style fallback for large n to avoid 2^n memory explosion.
    if (n > exact_node_limit) {
        std::vector<unsigned int> path = solve_extruder_order_with_lkh_local_search(wipe_volumes, all_extruders);
        if (add_start_extruder_flag && !path.empty())
            path.erase(path.begin()); // remove the virtual start node
        return path;
    }

    // Flat 1-D DP arrays: single allocation, cache-friendly.
    const int states = 1 << n;
    std::vector<float>  cache(states * n, INF_COST);
    std::vector<int8_t> dp_prev(states * n, -1);
    cache[1 * n + 0] = 0.f; // start at index 0 with mask=1

    for (int state = 1; state < states; ++state) {
        if (!(state & 1))
            continue; // must include start node (index 0)
        for (int target = 0; target < n; ++target) {
            if (!(state >> target & 1))
                continue;
            float c = cache[state * n + target];
            if (c == INF_COST)
                continue;
            for (int next = 0; next < n; ++next) {
                if (state & (1 << next))
                    continue;
                float        tmp       = c + wipe_volumes[all_extruders[target]][all_extruders[next]];
                int          nxt_state = state | (1 << next);
                float&       slot      = cache[nxt_state * n + next];
                if (tmp < slot) {
                    slot                         = tmp;
                    dp_prev[nxt_state * n + next] = (int8_t) target;
                }
            }
        }
    }

    // Find best end node (prefer not ending on start node to avoid trivial paths).
    float cost      = INF_COST;
    int   final_dst = 0;
    for (int dst = 0; dst < n; ++dst) {
        float c = cache[(states - 1) * n + dst];
        if (c < cost) {
            cost      = c;
            final_dst = dst;
        }
    }

    std::vector<unsigned int> path;
    int curr_state = states - 1;
    int curr_point = final_dst;
    while (curr_point != -1) {
        path.emplace_back(all_extruders[curr_point]);
        int8_t mid = dp_prev[curr_state * n + curr_point];
        curr_state &= ~(1 << curr_point);
        curr_point = (int) mid; // int8_t -1 stays -1 as int
    }

    if (add_start_extruder_flag && !path.empty())
        path.pop_back(); // remove the virtual start node (it was pushed last, reversed to front)

    std::reverse(path.begin(), path.end());
    return path;
}

// Bambu's per-nozzle solver uses exact directed costs up to twenty layer filaments.
std::vector<unsigned int> minimum_flush_nozzle_order(const std::vector<std::vector<float>> &matrix,
    std::vector<unsigned int> filaments, std::optional<unsigned int> resident)
{
    if (filaments.size() <= 1) return filaments;
    if (filaments.size() <= k_tsp_exact_max_extruders)
        return solve_extruder_order(matrix, std::move(filaments), resident, k_tsp_exact_max_extruders + 1);
    unsigned previous = resident.value_or(filaments.front());
    for (auto first = filaments.begin(); first != filaments.end(); ++first) {
        auto best = first;
        for (auto it = first + 1; it != filaments.end(); ++it) {
            const float price = matrix[previous][*it];
            if (price < matrix[previous][*best] || (price == matrix[previous][*best] && *it == previous))
                best = it;
        }
        previous = *best;
        std::rotate(first, best, best + 1);
    }
    return filaments;
}

std::vector<unsigned int> get_extruders_order(const std::vector<std::vector<float>> &wipe_volumes, std::vector<unsigned int> all_extruders, std::optional<unsigned int>start_extruder_id)
{
#define USE_DP_OPTIMIZE
#ifdef USE_DP_OPTIMIZE
    return solve_extruder_order(wipe_volumes, all_extruders, start_extruder_id);
#else
if (all_extruders.size() > 1) {
        int begin_index = 0;
        auto iter = std::find(all_extruders.begin(), all_extruders.end(), start_extruder_id);
        if (iter != all_extruders.end()) {
            for (int i = 0; i < all_extruders.size(); ++i) {
                if (all_extruders[i] == start_extruder_id) {
                    std::swap(all_extruders[i], all_extruders[0]);
                }
            }
            begin_index = 1;
        }

        std::pair<float, std::vector<unsigned int>> volumes_to_extruder_order;
        volumes_to_extruder_order.first = 10000 * all_extruders.size();
        std::sort(all_extruders.begin() + begin_index, all_extruders.end());
        do {
            float flush_volume = 0;
            for (int i = 0; i < all_extruders.size() - 1; ++i) {
                flush_volume += wipe_volumes[all_extruders[i]][all_extruders[i + 1]];
            }
            if (flush_volume < volumes_to_extruder_order.first) {
                volumes_to_extruder_order = std::pair(flush_volume, all_extruders);
            }
        } while (std::next_permutation(all_extruders.begin() + begin_index, all_extruders.end()));

        if (volumes_to_extruder_order.second.size() > 0)
            return volumes_to_extruder_order.second;
    }
    return all_extruders;

#endif // OPTIMIZE
}

static float extruder_sequence_cost(const std::vector<std::vector<float>>& wipe_volumes,
                                    const std::vector<unsigned int>&       extruders)
{
    float cost = 0.f;
    for (size_t i = 1; i < extruders.size(); ++i)
        cost += wipe_volumes[extruders[i - 1]][extruders[i]];
    return cost;
}


static bool contains_extruder(const std::vector<unsigned int>& extruders, unsigned int extruder)
{
    return std::find(extruders.begin(), extruders.end(), extruder) != extruders.end();
}

static std::vector<unsigned int> solve_extruder_order_with_fixed_endpoints(
    const std::vector<std::vector<float>>& wipe_volumes,
    const std::vector<unsigned int>&       extruders,
    unsigned int                          start_extruder,
    unsigned int                          end_extruder)
{
    if (extruders.size() <= 1 || start_extruder == end_extruder ||
        !contains_extruder(extruders, start_extruder) || !contains_extruder(extruders, end_extruder))
        return extruders;

    std::vector<unsigned int> middle;
    middle.reserve(extruders.size());
    for (unsigned int ex : extruders)
        if (ex != start_extruder && ex != end_extruder)
            middle.emplace_back(ex);

    auto order_from_middle = [&](const std::vector<unsigned int>& mid) {
        std::vector<unsigned int> out;
        out.reserve(extruders.size());
        out.emplace_back(start_extruder);
        out.insert(out.end(), mid.begin(), mid.end());
        out.emplace_back(end_extruder);
        return out;
    };

    std::vector<unsigned int> best_middle;
    best_middle.reserve(middle.size());
    for (unsigned int ex : extruders)
        if (ex != start_extruder && ex != end_extruder)
            best_middle.emplace_back(ex);
    std::vector<unsigned int> best_seq  = order_from_middle(best_middle);
    float                     best_cost = extruder_sequence_cost(wipe_volumes, best_seq);

    {
        std::vector<unsigned int> greedy_middle;
        std::vector<char>         used(middle.size(), 0);
        greedy_middle.reserve(middle.size());
        unsigned int current = start_extruder;
        while (greedy_middle.size() < middle.size()) {
            int   best_idx  = -1;
            float best_step = std::numeric_limits<float>::max();
            for (int i = 0; i < static_cast<int>(middle.size()); ++i) {
                if (used[i])
                    continue;
                float step = wipe_volumes[current][middle[i]];
                if (step < best_step || (step == best_step && (best_idx == -1 || middle[i] < middle[best_idx]))) {
                    best_idx  = i;
                    best_step = step;
                }
            }
            if (best_idx == -1)
                break;
            used[best_idx] = 1;
            current        = middle[best_idx];
            greedy_middle.emplace_back(current);
        }
        std::vector<unsigned int> greedy_seq  = order_from_middle(greedy_middle);
        float                     greedy_cost = extruder_sequence_cost(wipe_volumes, greedy_seq);
        if (greedy_cost < best_cost) {
            best_seq  = std::move(greedy_seq);
            best_cost = greedy_cost;
        }
    }

    constexpr int max_passes = 120;
    constexpr int max_block  = 4;
    for (int pass = 0; pass < max_passes; ++pass) {
        bool improved = false;
        const int n = static_cast<int>(best_seq.size());

        for (int i = 1; i + 1 < n; ++i) {
            for (int j = i + 1; j + 1 < n; ++j) {
                std::vector<unsigned int> candidate = best_seq;
                std::swap(candidate[i], candidate[j]);
                float candidate_cost = extruder_sequence_cost(wipe_volumes, candidate);
                if (candidate_cost < best_cost) {
                    best_cost = candidate_cost;
                    best_seq  = std::move(candidate);
                    improved  = true;
                }
            }
        }

        for (int i = 1; i + 2 < n; ++i) {
            for (int j = i + 1; j + 1 < n; ++j) {
                std::vector<unsigned int> candidate = best_seq;
                std::reverse(candidate.begin() + i, candidate.begin() + j + 1);
                float candidate_cost = extruder_sequence_cost(wipe_volumes, candidate);
                if (candidate_cost < best_cost) {
                    best_cost = candidate_cost;
                    best_seq  = std::move(candidate);
                    improved  = true;
                }
            }
        }

        const int block_limit = std::min(max_block, std::max(0, n - 2));
        for (int len = 1; len <= block_limit; ++len) {
            for (int i = 1; i + len < n; ++i) {
                int j = i + len;
                std::vector<unsigned int> rest;
                rest.reserve(n - len);
                for (int p = 0; p < n; ++p)
                    if (p < i || p >= j)
                        rest.emplace_back(best_seq[p]);

                std::vector<unsigned int> block(best_seq.begin() + i, best_seq.begin() + j);
                for (int pos = 1; pos + 1 <= static_cast<int>(rest.size()); ++pos) {
                    std::vector<unsigned int> candidate = rest;
                    candidate.insert(candidate.begin() + pos, block.begin(), block.end());
                    if (candidate == best_seq)
                        continue;
                    float candidate_cost = extruder_sequence_cost(wipe_volumes, candidate);
                    if (candidate_cost < best_cost) {
                        best_cost = candidate_cost;
                        best_seq  = std::move(candidate);
                        improved  = true;
                    }
                }
            }
        }

        if (!improved)
            break;
    }

    return best_seq;
}

// Returns true in case that extruder a comes before b (b does not have to be present). False otherwise.
bool LayerTools::is_extruder_order(unsigned int a, unsigned int b) const
{
    if (a == b)
        return false;

    for (auto extruder : extruders) {
        if (extruder == a)
            return true;
        if (extruder == b)
            return false;
    }

    return false;
}

static size_t inner_wall_index(const ExtrusionEntityCollection &extrusions)
{
    if (extrusions.inset_idx > 0)
        return size_t(extrusions.inset_idx - 1);
    for (const ExtrusionEntity *entity : extrusions.entities)
        if (entity != nullptr && is_inner_wall_extrusion(*entity) && entity->inset_idx > 0)
            return size_t(entity->inset_idx - 1);
    return 0;
}

// Returns a zero based extruder this eec should be printed with, according to PrintRegion config or extruder_override if overriden.
unsigned int LayerTools::extruder(const ExtrusionEntityCollection& extrusions, const PrintRegion& region) const
{
    if (extrusions.texture_mapping_extruder_override >= 0) {
        const unsigned int physical_tool = unsigned(extrusions.texture_mapping_extruder_override);
        assert(physical_tool < num_physical);
        if (physical_tool >= num_physical)
            throw SlicingError("Texture Mapping path contains a non-physical tool override.");
        return physical_tool;
    }

    assert(region.config().wall_filament.value > 0);
    assert(region.config().sparse_infill_filament.value > 0);
    assert(region.config().solid_infill_filament.value > 0);
    // 1 based extruder ID.
    unsigned int extruder = 1;
    if (this->extruder_override == 0) {
        if (extrusions.has_infill()) {
            if (extrusions.has_solid_infill())
                extruder = region.config().solid_infill_filament;
            else
                extruder = region.config().sparse_infill_filament;
            // Infill painted with a virtual mixed filament follows the
            // inner-wall override so the fill matches the inner wall colour.
            if (mixed_mgr != nullptr)
                extruder = mixed_mgr->resolve_infill_filament(extruder, num_physical);
        } else {
            const bool only_inner_walls = !extrusions.entities.empty() &&
                std::all_of(extrusions.entities.begin(), extrusions.entities.end(),
                            [](const ExtrusionEntity *entity) { return is_inner_wall_extrusion(*entity); });
            extruder = region.config().wall_filament.value;
            if (only_inner_walls && mixed_mgr != nullptr)
                extruder = mixed_mgr->resolve_inner_wall_filament(
                    extruder, num_physical, inner_wall_index(extrusions));
        }
    } else
        extruder = this->extruder_override;

    // BBS: Resolve mixed filament ID to actual extruder. Return value must be
    // ZERO-based to match lt.extruders / by_extruder key convention.
    // `extruder` is 1-based from region config.  is_mixed_slot() expects 0-based.
    // Non-sublayer and first-layer slots have a per-layer physical mapping;
    // later sublayer groups keep the virtual ID so their geometry can be replayed.
    if (extruder > 0 && is_mixed_slot(extruder - 1u)) {
        return resolve_mixed_slot(extruder - 1u);
    }
    const unsigned int resolved = (extruder == 0) ? 0u : resolve_mixed_1based(extruder) - 1u;
    return resolved;
}

static double calc_max_layer_height(const PrintConfig &config, double max_object_layer_height)
{
    double max_layer_height = std::numeric_limits<double>::max();
    for (size_t i = 0; i < config.nozzle_diameter.values.size(); ++ i) {
        double mlh = config.max_layer_height.values[i];
        if (mlh == 0.)
            mlh = 0.75 * config.nozzle_diameter.values[i];
        max_layer_height = std::min(max_layer_height, mlh);
    }
    // The Prusa3D Fast (0.35mm layer height) print profile sets a higher layer height than what is normally allowed
    // by the nozzle. This is a hack and it works by increasing extrusion width. See GH #3919.
    return std::max(max_layer_height, max_object_layer_height);
}

// For the use case when each object is printed separately
// (print->config().print_sequence == PrintSequence::ByObject is true).
ToolOrdering::ToolOrdering(const PrintObject &object, unsigned int first_extruder, bool prime_multi_material)
{
    m_initial_extruder = first_extruder;
    m_is_BBL_printer = object.print()->is_BBL_printer();
    m_print_full_config = &object.print()->full_print_config();
    m_print_ptr = object.print();
    m_print_object_ptr = &object;
    // Mixed filament support.
    m_mixed_mgr   = &object.print()->mixed_filament_manager();
    m_num_physical = object.print()->config().filament_diameter.size();
    m_enable_mixed_color_sublayer = read_enable_mixed_color_sublayer();
    BOOST_LOG_TRIVIAL(info) << "[MixedSublayer] ToolOrdering(PrintObject): m_enable_mixed_color_sublayer = "
                            << m_enable_mixed_color_sublayer
                            << ", mixed_mgr virtual_count = " << (m_mixed_mgr ? m_mixed_mgr->virtual_count() : 0);
    // Include all allocated virtual slots, including incomplete rows retained by release logic.
    m_has_mixed_filaments = m_mixed_mgr != nullptr && m_mixed_mgr->virtual_count() > 0;
    update_mixed_layer_height_settings();
    if (object.layers().empty())
        return;

    // Initialize the print layers for just a single object.
    {
        std::vector<coordf_t> zs;
        zs.reserve(zs.size() + object.layers().size() + object.support_layers().size());
        for (auto layer : object.layers())
            zs.emplace_back(layer->print_z);
        for (auto layer : object.support_layers())
            zs.emplace_back(layer->print_z);
        this->initialize_layers(zs);
        this->initialize_mixed_context();
    }
    double max_layer_height = calc_max_layer_height(object.print()->config(), object.config().layer_height);

    // Phase A: build the mixed-sub-layer groups (no-op when
    // enable_mixed_color_sublayer is false / unset).
    //
    // Collect extruders required to print the layers.
    this->collect_extruders(object, std::vector<std::pair<double, unsigned int>>());

    // BBS
    // Reorder the extruders to minimize tool switches.
    std::vector<unsigned int> first_layer_tool_order;
    const auto* first_sequence = m_print_full_config->option<ConfigOptionInts>("first_layer_print_sequence");
    const bool first_layer_customized = layer_sequence_mode(
        m_print_full_config, "first_layer_sequence_choice", sequence_has_filament_ids(first_sequence)) == flsCutomize;
    if (first_extruder == (unsigned int) -1 || first_layer_customized) {
        first_layer_tool_order = generate_first_layer_tool_order(object);
    }

    if (!first_layer_tool_order.empty()) {
        this->reorder_extruders(first_layer_tool_order);
    } else {
        this->reorder_extruders(first_extruder);
    }

    // Phase A: resolve mixed sub-layers AFTER reorder_extruders so that
    // lt.extruders is 0-based.  Scans for virtual slots, builds groups,
    // and appends physical component IDs to lt.extruders.
    // Always call resolve_mixed_sublayers() to handle both sublayer-enabled
    // and DRR (sublayer-disabled) paths.
    this->resolve_mixed_sublayers(object.print()->config());
    this->enforce_mixed_component_order();

    this->fill_wipe_tower_partitions(object.print()->config(), object.layers().front()->print_z - object.layers().front()->height, max_layer_height);
    if (this->insert_wipe_tower_filament(*object.print()))
        this->count_wipe_tower_partitions();

    this->collect_extruder_statistics(prime_multi_material);

    this->mark_skirt_layers(object.print()->config(), max_layer_height);
}

// For the use case when all objects are printed at once.
// (print->config().print_sequence == PrintSequence::ByObject is false).
ToolOrdering::ToolOrdering(const Print &print, unsigned int first_extruder, bool prime_multi_material, bool full_height_tower)
{
    m_initial_extruder = first_extruder;
    m_is_BBL_printer = print.is_BBL_printer();
    m_print_full_config = &print.full_print_config();
    m_print_ptr = &print;
    m_print_config_ptr = &print.config();
    // Mixed filament support.
    m_mixed_mgr   = &print.mixed_filament_manager();
    m_num_physical = print.config().filament_diameter.size();
    m_enable_mixed_color_sublayer = read_enable_mixed_color_sublayer();
    BOOST_LOG_TRIVIAL(info) << "[MixedSublayer] ToolOrdering(Print): m_enable_mixed_color_sublayer = "
                            << m_enable_mixed_color_sublayer
                            << ", mixed_mgr virtual count = " << (m_mixed_mgr ? m_mixed_mgr->virtual_count() : 0);
    // Include all allocated virtual slots, including incomplete rows retained by release logic.
    m_has_mixed_filaments = m_mixed_mgr != nullptr && m_mixed_mgr->virtual_count() > 0;
    update_mixed_layer_height_settings();

    // Initialize the print layers for all objects and all layers.
    coordf_t object_bottom_z = 0.;
    coordf_t max_layer_height = 0.;
    {
        std::vector<coordf_t> zs;
        for (auto object : print.objects()) {
            zs.reserve(zs.size() + object->layers().size() + object->support_layers().size());
            for (auto layer : object->layers())
                zs.emplace_back(layer->print_z);
            for (auto layer : object->support_layers())
                zs.emplace_back(layer->print_z);

            // Find first object layer that is not empty and save its print_z
            for (const Layer* layer : object->layers())
                if (layer->has_extrusions()) {
                    object_bottom_z = layer->print_z - layer->height;
                    break;
                }

            max_layer_height = std::max(max_layer_height, object->config().layer_height.value);
        }
        this->initialize_layers(zs);
        this->initialize_mixed_context();
    }
    max_layer_height = calc_max_layer_height(print.config(), max_layer_height);

	// Use the extruder switches from Model::custom_gcode_per_print_z to override the extruder to print the object.
	// Do it only if all the objects were configured to be printed with a single extruder.
	std::vector<std::pair<double, unsigned int>> per_layer_extruder_switches;

    // BBS
	if (auto num_filaments = unsigned(m_num_physical + (m_mixed_mgr != nullptr ? m_mixed_mgr->virtual_count() : 0));
		num_filaments > 1 && print.object_runtime_extruders().size() == 1
        // the current Print's configuration is CustomGCode::MultiAsSingle
        //BBS: replace model custom gcode with current plate custom gcode
        // && print.model().get_curr_plate_custom_gcodes().mode == CustomGCode::MultiAsSingle
        ) {
		// Printing a single extruder platter on a printer with more than 1 extruder (or single-extruder multi-material).
		// There may be custom per-layer tool changes available at the model.
        per_layer_extruder_switches = custom_tool_changes(print.model().get_curr_plate_custom_gcodes(), num_filaments);
	}

    // Collect extruders required to print the layers.
    for (auto object : print.objects())
        this->collect_extruders(*object, per_layer_extruder_switches);

    // Reorder the extruders to minimize tool switches.
    std::vector<unsigned int> first_layer_tool_order;
    const auto* first_sequence = m_print_full_config->option<ConfigOptionInts>("first_layer_print_sequence");
    const bool first_layer_customized = layer_sequence_mode(
        m_print_full_config, "first_layer_sequence_choice", sequence_has_filament_ids(first_sequence)) == flsCutomize;
    if (first_extruder == (unsigned int)-1 || first_layer_customized) {
        first_layer_tool_order = generate_first_layer_tool_order(print);
    }

    if (!first_layer_tool_order.empty()) {
        this->reorder_extruders(first_layer_tool_order);
    }
    else {
        this->reorder_extruders(first_extruder);
    }

    // Phase A: resolve mixed sub-layers AFTER reorder_extruders so that
    // lt.extruders is 0-based.  Scans for virtual slots, builds groups,
    // and appends physical component IDs to lt.extruders.
    // Always call resolve_mixed_sublayers() to handle both sublayer-enabled
    // and DRR (sublayer-disabled) paths.
    this->resolve_mixed_sublayers(print.config());
    this->enforce_mixed_component_order();

    this->fill_wipe_tower_partitions(print.config(), object_bottom_z, max_layer_height, full_height_tower);
    if (this->insert_wipe_tower_filament(print))
        this->count_wipe_tower_partitions();

    this->collect_extruder_statistics(prime_multi_material);

    this->mark_skirt_layers(print.config(), max_layer_height);
}

static bool other_layer_sequence_overrides_first_layer(
    const DynamicPrintConfig &config)
{
    // Persisted modes make the first-layer choice independent of other-layer
    // ranges. Keep the older array-only projects' overlapping-range priority.
    if (config.has("first_layer_sequence_choice") ||
        config.has("other_layers_sequence_choice"))
        return false;

    const ConfigOptionInts *sequence_op =
        config.option<ConfigOptionInts>("other_layers_print_sequence");
    const ConfigOptionInt *sequence_count_op =
        config.option<ConfigOptionInt>("other_layers_print_sequence_nums");
    if (sequence_op == nullptr || sequence_count_op == nullptr ||
        sequence_count_op->value <= 0)
        return false;

    const size_t sequence_count = size_t(sequence_count_op->value);
    if (sequence_op->values.empty() ||
        sequence_op->values.size() % sequence_count != 0 ||
        sequence_op->values.size() / sequence_count <= 2)
        return false;

    const std::vector<LayerPrintSequence> sequences =
        get_other_layers_print_sequence(sequence_count_op->value,
                                        sequence_op->values);
    return std::any_of(sequences.begin(), sequences.end(),
                       [](const LayerPrintSequence &sequence) {
                           return sequence.first.first <= 1 &&
                                  sequence.first.second >= 1;
                       });
}

// BBS
std::vector<unsigned int> ToolOrdering::generate_first_layer_tool_order(const Print& print)
{
    std::vector<unsigned int> tool_order;
    int initial_extruder_id = -1;
    std::map<int, double> min_areas_per_extruder;

    for (auto object : print.objects()) {
        auto first_layer = object->get_layer(0);
        for (auto layerm : first_layer->regions()) {
            int extruder_id = scheduled_wall_filament_1based(*layerm, m_num_physical);
            
            for (auto expoly : layerm->raw_slices) {
                const size_t nozzle_index = resolve_flow_nozzle_index(print, unsigned(extruder_id));
                const double nozzle_diameter = print.config().nozzle_diameter.get_at(nozzle_index);
                const coordf_t initial_layer_line_width = Flow::width_for_nozzle(
                    nozzle_variant_option(print.config().initial_layer_line_width, nozzle_index),
                    primary_nozzle_diameter(print.full_print_config()), nozzle_diameter,
                    multi_nozzle_diameter_mode_enabled(print.full_print_config())).get_abs_value(nozzle_diameter);

                if (offset_ex(expoly, -0.2 * scale_(initial_layer_line_width)).empty())
                    continue;

                double contour_area = expoly.contour.area();
                auto iter = min_areas_per_extruder.find(extruder_id);
                if (iter == min_areas_per_extruder.end()) {
                    min_areas_per_extruder.insert({ extruder_id, contour_area });
                }
                else {
                    if (contour_area < min_areas_per_extruder.at(extruder_id)) {
                        min_areas_per_extruder[extruder_id] = contour_area;
                    }
                }
            }
        }
    }

    double max_minimal_area = 0.;
    for (auto ape : min_areas_per_extruder) {
        auto iter = tool_order.begin();
        for (; iter != tool_order.end(); iter++) {
            if (min_areas_per_extruder.at(*iter) < min_areas_per_extruder.at(ape.first))
                break;
        }

        tool_order.insert(iter, ape.first);
    }

    const ConfigOptionInts* first_layer_print_sequence_op = print.full_print_config().option<ConfigOptionInts>("first_layer_print_sequence");
    if (first_layer_print_sequence_op &&
        layer_sequence_mode(m_print_full_config, "first_layer_sequence_choice",
                            sequence_has_filament_ids(first_layer_print_sequence_op)) == flsCutomize &&
        !first_layer_print_sequence_op->values.empty() &&
        first_layer_print_sequence_op->values.front() != 0 &&
        !other_layer_sequence_overrides_first_layer(
            print.full_print_config())) {
        const std::vector<int>& print_sequence_1st = first_layer_print_sequence_op->values;
        if (print_sequence_1st.size() >= tool_order.size()) {
            std::sort(tool_order.begin(), tool_order.end(), [&print_sequence_1st](int lh, int rh) {
                auto lh_it = std::find(print_sequence_1st.begin(), print_sequence_1st.end(), lh);
                auto rh_it = std::find(print_sequence_1st.begin(), print_sequence_1st.end(), rh);

                if (lh_it == print_sequence_1st.end() || rh_it == print_sequence_1st.end())
                    return false;

                return lh_it < rh_it;
            });
        }
    }

    return tool_order;
}

std::vector<unsigned int> ToolOrdering::generate_first_layer_tool_order(const PrintObject& object)
{
    std::vector<unsigned int> tool_order;
    int initial_extruder_id = -1;
    std::map<int, double> min_areas_per_extruder;
    auto first_layer = object.get_layer(0);
    for (auto layerm : first_layer->regions()) {
        int extruder_id = scheduled_wall_filament_1based(*layerm, m_num_physical);
        for (auto expoly : layerm->raw_slices) {
            const size_t nozzle_index = resolve_flow_nozzle_index(*object.print(), unsigned(extruder_id));
            const double nozzle_diameter = object.print()->config().nozzle_diameter.get_at(nozzle_index);
            const coordf_t line_width = Flow::width_for_nozzle(
                nozzle_variant_option(object.config().line_width, nozzle_index),
                primary_nozzle_diameter(object.print()->full_print_config()), nozzle_diameter,
                multi_nozzle_diameter_mode_enabled(object.print()->full_print_config())).get_abs_value(nozzle_diameter);

            if (offset_ex(expoly, -0.2 * scale_(line_width)).empty())
                continue;

            double contour_area = expoly.contour.area();
            auto iter = min_areas_per_extruder.find(extruder_id);
            if (iter == min_areas_per_extruder.end()) {
                min_areas_per_extruder.insert({ extruder_id, contour_area });
            }
            else {
                if (contour_area < min_areas_per_extruder.at(extruder_id)) {
                    min_areas_per_extruder[extruder_id] = contour_area;
                }
            }
        }
    }

    double max_minimal_area = 0.;
    for (auto ape : min_areas_per_extruder) {
        auto iter = tool_order.begin();
        for (; iter != tool_order.end(); iter++) {
            if (min_areas_per_extruder.at(*iter) < min_areas_per_extruder.at(ape.first))
                break;
        }

        tool_order.insert(iter, ape.first);
    }

    const ConfigOptionInts* first_layer_print_sequence_op = object.print()->full_print_config().option<ConfigOptionInts>("first_layer_print_sequence");
    if (first_layer_print_sequence_op &&
        layer_sequence_mode(m_print_full_config, "first_layer_sequence_choice",
                            sequence_has_filament_ids(first_layer_print_sequence_op)) == flsCutomize &&
        !first_layer_print_sequence_op->values.empty() &&
        first_layer_print_sequence_op->values.front() != 0 &&
        !other_layer_sequence_overrides_first_layer(
            object.print()->full_print_config())) {
        const std::vector<int>& print_sequence_1st = first_layer_print_sequence_op->values;
        if (print_sequence_1st.size() >= tool_order.size()) {
            std::sort(tool_order.begin(), tool_order.end(), [&print_sequence_1st](int lh, int rh) {
                auto lh_it = std::find(print_sequence_1st.begin(), print_sequence_1st.end(), lh);
                auto rh_it = std::find(print_sequence_1st.begin(), print_sequence_1st.end(), rh);

                if (lh_it == print_sequence_1st.end() || rh_it == print_sequence_1st.end())
                    return false;

                return lh_it < rh_it;
            });
        }
    }

    return tool_order;
}

void ToolOrdering::initialize_layers(std::vector<coordf_t> &zs)
{
    sort_remove_duplicates(zs);
    // Merge numerically very close Z values.
    for (size_t i = 0; i < zs.size();) {
        // Find the last layer with roughly the same print_z.
        size_t j = i + 1;
        coordf_t zmax = zs[i] + EPSILON;
        for (; j < zs.size() && zs[j] <= zmax; ++ j) ;
        // Assign an average print_z to the set of layers with nearly equal print_z.
        m_layer_tools.emplace_back(LayerTools(0.5 * (zs[i] + zs[j-1])));
        i = j;
    }
}

void ToolOrdering::initialize_mixed_context()
{
    const size_t total_layers = m_layer_tools.size();
    for (size_t layer_index = 0; layer_index < total_layers; ++layer_index) {
        LayerTools &layer_tools = m_layer_tools[layer_index];
        layer_tools.layer_index             = int(layer_index);
        layer_tools.mixed_mgr                = m_mixed_mgr;
        layer_tools.num_physical             = m_num_physical;
        layer_tools.has_mixed_filaments      = m_has_mixed_filaments;
        layer_tools.mixed_layer_height_a     = m_mixed_layer_height_a;
        layer_tools.mixed_layer_height_b     = m_mixed_layer_height_b;
        layer_tools.mixed_base_layer_height  = m_mixed_base_layer_height;
        layer_tools.enable_mixed_color_sublayer = m_enable_mixed_color_sublayer;
        layer_tools.total_layer_count        = total_layers;
    }
}

// Collect extruders reuqired to print layers.
void ToolOrdering::collect_extruders(const PrintObject &object, const std::vector<std::pair<double, unsigned int>> &per_layer_extruder_switches)
{
    // Configuration is fixed during this collection. Build the matrix only if
    // support-tool selection needs it, and reuse it across support layers.
    std::optional<std::vector<double>> support_flush_matrix;
    // Collect the support extruders.
    for (auto support_layer : object.support_layers()) 
    {
        LayerTools   &layer_tools = this->tools_for_layer(support_layer->print_z);
        layer_tools.layer_height = support_layer->height;
        ExtrusionRole role = support_layer->support_fills.role();

        bool          has_support = false;
        bool          has_interface = false;
        for (const ExtrusionEntity* ee : support_layer->support_fills.entities) 
        {
            ExtrusionRole er = ee->role();
            if (er == erSupportMaterial || er == erSupportTransition) has_support = true;
            if (er == erSupportMaterialInterface || er == erIroning) has_interface = true;
            if (has_support && has_interface) break;
        }

        unsigned int extruder_support = 0;
        unsigned int extruder_interface = 0;
        const unsigned int configured_support =
            object.config().support_filament.value;
        const unsigned int configured_interface =
            object.config().support_interface_filament.value;
        if (has_support && configured_support > 0)
            layer_tools.active_runtime_filament_ids_1based.push_back(
                configured_support);
        if (has_interface && configured_interface > 0)
            layer_tools.active_runtime_filament_ids_1based.push_back(
                configured_interface);
        if (has_support)
        {
            extruder_support = resolve_mixed(configured_support,
                                             layer_tools.layer_index,
                                             float(support_layer->print_z),
                                             float(support_layer->height));
            if (has_interface)
                extruder_interface = resolve_mixed(configured_interface,
                                                   layer_tools.layer_index,
                                                   float(support_layer->print_z),
                                                   float(support_layer->height));
            if (extruder_support > 0 || !has_interface || extruder_interface == 0 || layer_tools.has_object)
            {
                layer_tools.extruders.push_back(extruder_support);
            }
            else 
            {
                auto all_extruders = object.print()->extruders();
                const PrintConfig& print_config = object.print()->config();
                const size_t filament_count = print_config.filament_diameter.size();
                if (!support_flush_matrix)
                    support_flush_matrix = get_flush_volumes_matrix(
                        print_config.flush_volumes_matrix.values, 0,
                        print_config.nozzle_diameter.values.size(), filament_count);
                const auto& flush_matrix = *support_flush_matrix;

                const unsigned int number_of_extruders = (unsigned int)filament_count;
                if (flush_matrix.size() != filament_count * filament_count)
                    continue;

                const unsigned int interface_extruder = resolve_matrix_extruder_1based(m_mixed_mgr,
                                                                                       m_num_physical,
                                                                                       extruder_interface,
                                                                                       layer_tools.layer_index,
                                                                                       float(support_layer->print_z),
                                                                                       float(support_layer->height),
                                                                                       m_mixed_layer_height_a,
                                                                                       m_mixed_layer_height_b,
                                                                                       m_mixed_base_layer_height,
                                                                                       number_of_extruders,
                                                                                       m_enable_mixed_color_sublayer,
                                                                                       m_layer_tools.size());
                auto get_next_extruder = [&](int current_extruder, const std::vector<unsigned int>& extruders) 
                {
                    if (interface_extruder == 0)
                        return current_extruder;

                    int   next_extruder = current_extruder;
                    float min_flush = std::numeric_limits<float>::max();
                    for (auto extruder_id : extruders)
                    {
                        const unsigned int candidate_extruder_1based = resolve_matrix_extruder_1based(m_mixed_mgr,
                                                                                                      m_num_physical,
                                                                                                      extruder_id + 1,
                                                                                                      layer_tools.layer_index,
                                                                                                      float(support_layer->print_z),
                                                                                                      float(support_layer->height),
                                                                                                      m_mixed_layer_height_a,
                                                                                                      m_mixed_layer_height_b,
                                                                                                      m_mixed_base_layer_height,
                                                                                                      number_of_extruders,
                                                                                                      m_enable_mixed_color_sublayer,
                                                                                                      m_layer_tools.size());
                        if (candidate_extruder_1based == 0)
                            continue;

                        const unsigned int candidate_extruder = candidate_extruder_1based - 1;
                        if (print_config.filament_soluble.get_at(candidate_extruder) || int(candidate_extruder) == current_extruder) continue;

                        const float candidate_flush = float(flush_matrix[(interface_extruder - 1) * number_of_extruders + candidate_extruder]);
                        if (candidate_flush < min_flush)
                        {
                            next_extruder = candidate_extruder;
                            min_flush = candidate_flush;
                        }
                    }
                    return next_extruder;
                };

                bool interface_not_for_body = object.config().support_interface_not_for_body;
                layer_tools.extruders.push_back(get_next_extruder(interface_not_for_body && interface_extruder > 0 ? int(interface_extruder - 1) : -1, all_extruders) + 1);
            }
        }
        
        if (has_interface)
        {
            if (extruder_interface == 0)
                extruder_interface = resolve_mixed(configured_interface,
                                                   layer_tools.layer_index,
                                                   float(support_layer->print_z),
                                                   float(support_layer->height));
            layer_tools.extruders.push_back(extruder_interface);
        }
        
        if (has_support || has_interface) 
        {
            layer_tools.has_support = true;
            layer_tools.wiping_extrusions().is_support_overriddable_and_mark(role, object);
        }
    }

    // Extruder overrides are ordered by print_z.
    std::vector<std::pair<double, unsigned int>>::const_iterator it_per_layer_extruder_override;
	it_per_layer_extruder_override = per_layer_extruder_switches.begin();
    unsigned int extruder_override = 0;

    // BBS: collect first layer extruders of an object's wall, which will be used by brim generator
    int layerCount = 0;
    std::vector<int> firstLayerExtruders;
    firstLayerExtruders.clear();

    bool ignore_inner_color = object.print()->config().ignore_inner_color.value;

    // Collect the object extruders.
    for (auto layer : object.layers()) {
        LayerTools &layer_tools = this->tools_for_layer(layer->print_z);
        // The global layer ordinal was assigned once in
        // initialize_mixed_context(). Keep it stable across support-only layers
        // and multiple objects sharing this print_z.
        layer_tools.layer_height = layer->height;

        // Override extruder with the next 
    	for (; it_per_layer_extruder_override != per_layer_extruder_switches.end() && it_per_layer_extruder_override->first < layer->print_z + EPSILON; ++ it_per_layer_extruder_override)
    		extruder_override = (int)it_per_layer_extruder_override->second;

        // Store the current extruder override (set to zero if no overriden), so that layer_tools.wiping_extrusions().is_overridable_and_mark() will use it.
        layer_tools.extruder_override = extruder_override;

        // What extruders are required to print this object layer?
        for (const LayerRegion *layerm : layer->regions()) {
            const PrintRegion &region = layerm->region();

            // ignore_inner_color is a legacy optimization for ordinary painted
            // regions. A Texture layer already resolved one physical component;
            // skipping it would omit that tool and silently repaint its paths.
            const bool texture_mapped_layer =
                layerm->perimeters.texture_mapping_extruder_override >= 0 ||
                layerm->fills.texture_mapping_extruder_override >= 0;
            if (ignore_inner_color && layerm->all_inner && !texture_mapped_layer)
                continue;
                
            if (layerm->has_printable_perimeters()) {
                // A mapped layer is intentionally monochromatic: the root
                // collection is the scheduling authority even if a generator
                // emitted a direct path next to nested collections.
                if (layerm->perimeters.texture_mapping_extruder_override >= 0) {
                    const unsigned int physical_tool =
                        unsigned(layerm->perimeters.texture_mapping_extruder_override);
                    assert(physical_tool < m_num_physical);
                    if (physical_tool >= m_num_physical)
                        throw SlicingError("Texture Mapping perimeter expansion produced a non-physical tool.");
                    layer_tools.extruders.emplace_back(physical_tool + 1);
                    if (layerCount == 0)
                        firstLayerExtruders.emplace_back(int(physical_tool + 1));
                } else {
                    bool has_unexpanded_perimeters = false;
                    bool something_nonoverriddable = false;

                    for (const ExtrusionEntity *entity : layerm->perimeters.entities) {
                        const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(entity);
                        if (collection == nullptr) {
                            has_unexpanded_perimeters = true;
                            something_nonoverriddable = true;
                            continue;
                        }
                        if (collection->texture_mapping_extruder_override >= 0) {
                            const unsigned int physical_tool = unsigned(collection->texture_mapping_extruder_override);
                            assert(physical_tool < m_num_physical);
                            if (physical_tool >= m_num_physical)
                                throw SlicingError("Texture Mapping perimeter expansion produced a non-physical tool.");
                            layer_tools.extruders.emplace_back(physical_tool + 1);
                            if (layerCount == 0)
                                firstLayerExtruders.emplace_back(int(physical_tool + 1));
                            continue;
                        }

                        has_unexpanded_perimeters = true;
                        if (m_print_config_ptr) {
                            if (!layer_tools.wiping_extrusions().is_overriddable_and_mark(*collection, *m_print_config_ptr, object, region))
                                something_nonoverriddable = true;
                        } else if (!layer_tools.wiping_extrusions().is_obj_overriddable_and_mark(*collection, object, region)) {
                            something_nonoverriddable = true;
                        }
                    }

                    if (has_unexpanded_perimeters && something_nonoverriddable) {
                        std::vector<unsigned int> configured_walls;
                        if (extruder_override != 0) {
                            configured_walls.emplace_back(extruder_override);
                        } else {
                            for (const ExtrusionEntity *entity : layerm->perimeters.entities) {
                                const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(entity);
                                if (collection != nullptr && (collection->entities.empty() || collection->texture_mapping_extruder_override >= 0))
                                    continue;
                                const bool only_inner_walls = collection == nullptr ? is_inner_wall_extrusion(*entity) : std::all_of(
                                    collection->entities.begin(), collection->entities.end(),
                                    [](const ExtrusionEntity *wall) { return is_inner_wall_extrusion(*wall); });
                                unsigned int configured_wall = region.config().wall_filament.value;
                                if (only_inner_walls && m_mixed_mgr != nullptr)
                                    configured_wall = m_mixed_mgr->resolve_inner_wall_filament(
                                        configured_wall, m_num_physical, collection != nullptr ? inner_wall_index(*collection) :
                                            (entity->inset_idx > 0 ? size_t(entity->inset_idx - 1) : 0));
                                configured_walls.emplace_back(configured_wall);
                            }
                        }
                        sort_remove_duplicates(configured_walls);
                        for (const unsigned int configured_wall : configured_walls) {
                            const bool is_mixed_wall = configured_wall > m_num_physical &&
                                m_mixed_mgr != nullptr && m_mixed_mgr->is_mixed(configured_wall, m_num_physical);
                            if (configured_wall > m_num_physical && !is_mixed_wall)
                                throw SlicingError("An unexpanded Texture Mapping or invalid wall filament ID reached ToolOrdering.");
                            // Keep raw virtual IDs so mixed sublayer resolution can build a
                            // separate geometry replay group for inner and outer walls.
                            layer_tools.extruders.emplace_back(configured_wall);
                            if (m_mixed_mgr && configured_wall > m_num_physical &&
                                m_mixed_mgr->is_mixed(configured_wall, m_num_physical))
                                layer_tools.raw_mixed_filament_ids_0based.push_back(configured_wall - 1);
                            if (layerCount == 0)
                                firstLayerExtruders.emplace_back(resolve_mixed(configured_wall, layer_tools.layer_index, float(layer->print_z), float(layer->height)));
                        }
                    }
                }

                layer_tools.has_object = true;
            }

            bool has_infill       = false;
            bool has_solid_infill = false;
            bool something_nonoverriddable = false;
            for (const ExtrusionEntity *ee : layerm->fills.entities) {
                // fill represents infill extrusions of a single island.
                const auto *fill = dynamic_cast<const ExtrusionEntityCollection*>(ee);
                if (fill == nullptr) {
                    something_nonoverriddable = true;
                    continue;
                }
                if (fill->texture_mapping_extruder_override >= 0) {
                    const unsigned int physical_tool =
                        unsigned(fill->texture_mapping_extruder_override);
                    if (physical_tool >= m_num_physical)
                        throw SlicingError("Texture Mapping thin fill contains a non-physical tool override.");
                    layer_tools.extruders.emplace_back(physical_tool + 1);
                    if (layerCount == 0)
                        firstLayerExtruders.emplace_back(int(physical_tool + 1));
                    // Keep the mapped tool for any fill not assigned to flushing,
                    // while registering eligible infill with the ordinary wipe planner.
                    if (m_print_config_ptr)
                        layer_tools.wiping_extrusions().is_overriddable_and_mark(*fill, *m_print_config_ptr, object, region);
                    else
                        layer_tools.wiping_extrusions().is_obj_overriddable_and_mark(*fill, object, region);
                    layer_tools.has_object = true;
                    continue;
                }
                ExtrusionRole role = fill->entities.empty() ? erNone : fill->entities.front()->role();
                if (is_solid_infill(role))
                    has_solid_infill = true;
                else if (is_infill(role))
                    has_infill = true;

                if (m_print_config_ptr) {
                    bool overridable = layer_tools.wiping_extrusions().is_overriddable_and_mark(*fill, *m_print_config_ptr, object, region);
                    if (!overridable || can_flush_into_skeleton(*fill, *m_print_config_ptr, object))
                        something_nonoverriddable = true;
                } else {
                    bool overridable = layer_tools.wiping_extrusions().is_obj_overriddable_and_mark(*fill, object, region);
                    if (!overridable || can_flush_into_skeleton(*fill, object.print()->config(), object))
                        something_nonoverriddable = true;
                }
            }

            if (something_nonoverriddable) {
                if (extruder_override == 0) {
                    if (has_solid_infill) {
                        unsigned int cfg =
                            region.config().solid_infill_filament.value;
                        if (m_mixed_mgr != nullptr)
                            cfg = m_mixed_mgr->resolve_infill_filament(cfg, m_num_physical);
                        layer_tools.extruders.emplace_back(cfg);
                        if (m_mixed_mgr != nullptr &&
                            cfg > m_num_physical &&
                            m_mixed_mgr->is_mixed(cfg, m_num_physical))
                            layer_tools.raw_mixed_filament_ids_0based.push_back(
                                cfg - 1);
                    }
                    if (has_infill) {
                        unsigned int cfg =
                            region.config().sparse_infill_filament.value;
                        if (m_mixed_mgr != nullptr)
                            cfg = m_mixed_mgr->resolve_infill_filament(cfg, m_num_physical);
                        layer_tools.extruders.emplace_back(cfg);
                        if (m_mixed_mgr != nullptr &&
                            cfg > m_num_physical &&
                            m_mixed_mgr->is_mixed(cfg, m_num_physical))
                            layer_tools.raw_mixed_filament_ids_0based.push_back(
                                cfg - 1);
                    }
                } else if (has_solid_infill || has_infill) {
                    if (extruder_override > m_num_physical) {
                        if (m_mixed_mgr != nullptr &&
                            m_mixed_mgr->is_mixed(
                                extruder_override, m_num_physical))
                            layer_tools.raw_mixed_filament_ids_0based.push_back(
                                extruder_override - 1);
                        else
                            throw SlicingError(
                                "A Texture Mapping or invalid tool-change ID reached an unexpanded infill path.");
                    }
                    layer_tools.extruders.emplace_back(extruder_override);
                }
            }
            if (has_solid_infill || has_infill)
                layer_tools.has_object = true;
        }

        // Per-object gradient tracking (Bambu-aligned port):
        // Record which mixed slots this object uses at this layer, plus this
        // object's full layer-index list (used by run detection to tell real
        // gaps from spurious ones).  m_object_all_layer_indices covers ALL
        // slots, not just gradient, so m_mixed_object_layers can be a strict
        // subset used by resolve_mixed_sublayers().
        {
            size_t layer_idx = static_cast<size_t>(&layer_tools - m_layer_tools.data());
            m_object_all_layer_indices[&object].push_back(layer_idx);
            std::set<unsigned int> seen_slots;
            for (unsigned int ext_1based : layer_tools.raw_mixed_filament_ids_0based) {
                unsigned int slot_0based = ext_1based;
                if (seen_slots.insert(slot_0based).second)
                    m_mixed_object_layers[slot_0based][&object].push_back(layer_idx);
            }
        }

        layerCount++;
    }

    sort_remove_duplicates(firstLayerExtruders);
    const_cast<PrintObject&>(object).object_first_layer_wall_extruders = firstLayerExtruders;
    
    for (auto& layer : m_layer_tools) {
        // Sort and remove duplicates
        sort_remove_duplicates(layer.extruders);

        // make sure that there are some tools for each object layer (e.g. tall wiping object will result in empty extruders vector)
        if (layer.extruders.empty() && layer.has_object)
            layer.extruders.emplace_back(0); // 0="dontcare" extruder - it will be taken care of in reorder_extruders
    }
    // Dump lt.extruders and mixed_sub_layer_groups for the first N layers
    // so we can see whether the virtual slot id is present in both the
    // extruder list AND the sub-layer group map (or only one of them).
    {
        const size_t N = std::min<size_t>(m_layer_tools.size(), 60);
        for (size_t i = 0; i < N; ++i) {
            std::string ext_str, grp_str;
            for (unsigned int e : m_layer_tools[i].extruders) {
                ext_str += " " + std::to_string(e);
            }
            for (const auto &g : m_layer_tools[i].mixed_sub_layer_groups) {
                grp_str += " slot=" + std::to_string(g.mixed_slot_0based);
            }
        }
    }
}

void WipeTowerPreviewInput::set_mixed_sublayer_groups(const DynamicPrintConfig& profile,
    const MixedFilamentManager& mixed, const std::vector<unsigned>& logical_ids)
{
    mixed_sublayer_groups.clear();
    const auto* enabled = profile.option<ConfigOptionBool>("enable_mixed_color_sublayer");
    if (!enabled || !enabled->value || logical_ids.empty() || physical_filament_ids.size() < 2 ||
        route != WipeTowerPolicy::Route::Native || is_multi_diameter_execution_candidate(config))
        return;

    const size_t count = config.filament_diameter.size();
    auto add_recipe = [&](unsigned id, const MixedFilament& recipe) {
        if (mixed_sublayer_groups.count(id - 1))
            return;
        auto tools = mixed_slot_components(recipe, count).components_0based;
        if (tools.size() < 2)
            return;
        for (unsigned tool : tools)
            if (std::find(physical_filament_ids.begin(), physical_filament_ids.end(), tool + 1) == physical_filament_ids.end())
                return;
        mixed_sublayer_groups.emplace(id - 1, std::move(tools));
    };
    for (unsigned id : logical_ids) {
        if (id <= count || !mixed.is_available(id, count))
            continue;
        const auto* recipe = mixed.mixed_filament_from_id(id, count);
        add_recipe(id, *recipe);
        // A single-colour outer wall can reference a multi-component inner wall.
        for (unsigned inner : recipe->inner_wall_filaments)
            if (inner > count)
                add_recipe(inner, *mixed.mixed_filament_from_id(inner, count));
    }
}

void ToolOrdering::apply_preview_mixed_groups(std::vector<std::vector<unsigned>>& orders, const PreviewMixedGroups& groups)
{
    std::vector<LayerTools::MixedSubLayerGroup> blocks;
    for (const auto& [slot, components] : groups) {
        auto& block = blocks.emplace_back();
        block.mixed_slot_0based = slot;
        block.components_0based = components;
    }

    // Leave the cached physical order and the first layer untouched. Reuse the
    // slicer's block order once per distinct sequence, not once per layer.
    std::map<std::vector<unsigned>, std::vector<unsigned>> projected;
    for (size_t i = 1; i < orders.size(); ++i) {
        auto [it, inserted] = projected.try_emplace(orders[i]);
        if (inserted)
            it->second = expand_mixed_component_blocks(orders[i], {}, blocks);
        orders[i] = it->second;
    }
}

// Reorder extruders to minimize layer changes.
std::vector<std::vector<unsigned int>> ToolOrdering::preview_extruder_order(
    const PrintConfig& config, const std::vector<unsigned int>& tools, size_t layer_count)
{
    if (tools.empty() || layer_count == 0)
        return {};
    // Validation and scene refreshes request the same order while the user
    // moves or resizes a tower. Cache only the order so that every edit still
    // rebuilds the geometry with the current dimensions and purge settings.
    static const t_config_option_keys order_keys{
        "enable_prime_tower", "purge_in_prime_tower", "prime_volume", "flush_volumes_matrix",
        "filament_diameter", "filament_soluble", "nozzle_diameter", "first_layer_print_sequence",
        "other_layers_print_sequence", "other_layers_print_sequence_nums"
    };
    struct CachedOrder {
        DynamicPrintConfig config;
        std::vector<unsigned int> tools;
        std::vector<std::vector<unsigned int>> layers;
    };
    // A preview worker may alternate between several plates and layer counts.
    static thread_local std::vector<CachedOrder> cache;
    DynamicPrintConfig order_config;
    order_config.apply_only(config, order_keys);
    for (const CachedOrder& entry : cache)
        if (entry.layers.size() == layer_count && entry.tools == tools && entry.config == order_config)
            return entry.layers;

    ToolOrdering ordering;
    ordering.m_print_config_ptr = &config;
    ordering.m_num_physical = config.filament_diameter.size();
    ordering.m_layer_tools.reserve(layer_count);
    for (size_t i = 0; i < layer_count; ++i) {
        ordering.m_layer_tools.emplace_back(double(i + 1));
        auto& layer = ordering.m_layer_tools.back();
        layer.layer_index = int(i);
        for (unsigned int tool : tools)
            layer.extruders.push_back(tool + 1);
    }
    std::vector<unsigned int> first_order;
    for (int id : config.first_layer_print_sequence.values)
        if (id > 0 && std::find(tools.begin(), tools.end(), unsigned(id - 1)) != tools.end())
            first_order.push_back(unsigned(id));
    auto plan = [&] {
        if (first_order.empty())
            ordering.reorder_extruders(unsigned(-1));
        else
            ordering.reorder_extruders(std::move(first_order));
    };
    // Each starting tool has its own exact DP tables. Limit concurrent
    // allocations on a cold preview while preserving the slicer's ordering.
    const int concurrency = tbb::this_task_arena::max_concurrency();
    int workers = concurrency;
    if (tools.size() <= k_tsp_exact_max_extruders) {
        constexpr size_t memory_budget = 256 * 1024 * 1024;
        const size_t bytes_per_start = (size_t(1) << tools.size()) * tools.size() * (sizeof(float) + sizeof(int8_t));
        workers = std::min(workers, int(std::max(size_t(1), memory_budget / bytes_per_start)));
    }
    if (workers < concurrency) {
        tbb::task_arena arena(workers);
        arena.execute(plan);
    } else
        plan();
    std::vector<std::vector<unsigned int>> result;
    result.reserve(layer_count);
    for (auto& layer : ordering.m_layer_tools)
        result.push_back(std::move(layer.extruders));
    if (cache.size() == 4)
        cache.erase(cache.begin());
    cache.push_back({std::move(order_config), tools, result});
    return result;
}

void ToolOrdering::reorder_extruders(unsigned int last_extruder_id)
{
    if (m_layer_tools.empty())
        return;

    if (last_extruder_id == (unsigned int)-1) {
        // The initial print extruder has not been decided yet.
        // Initialize the last_extruder_id with the first non-zero extruder id used for the print.
        last_extruder_id = 0;
        for (size_t i = 0; i < m_layer_tools.size() && last_extruder_id == 0; ++ i) {
            const LayerTools &lt = m_layer_tools[i];
            for (unsigned int extruder_id : lt.extruders)
                if (extruder_id > 0) {
                    last_extruder_id = extruder_id;
                    break;
                }
        }
        if (last_extruder_id == 0)
            // Nothing to extrude.
            return;
    } else
        // 1 based index
        ++ last_extruder_id;

    for (LayerTools &lt : m_layer_tools) {
        if (lt.extruders.empty())
            continue;
        if (lt.extruders.size() == 1 && lt.extruders.front() == 0)
            lt.extruders.front() = last_extruder_id;
        else {
            if (lt.extruders.front() == 0)
                // Pop the "don't care" extruder, the "don't care" region will be merged with the next one.
                lt.extruders.erase(lt.extruders.begin());
            // Reorder the extruders to start with the last one.
            for (size_t i = 1; i < lt.extruders.size(); ++ i)
                if (lt.extruders[i] == last_extruder_id) {
                    // Move the last extruder to the front.
                    memmove(lt.extruders.data() + 1, lt.extruders.data(), i * sizeof(unsigned int));
                    lt.extruders.front() = last_extruder_id;
                    break;
                }

            // On first layer with wipe tower, prefer a soluble extruder
            // at the beginning, so it is not wiped on the first layer.
            if (lt == m_layer_tools[0] && m_print_ptr && m_print_ptr->config().enable_prime_tower) {
                for (size_t i = 0; i < lt.extruders.size(); ++i)
                    if (m_print_ptr->filament_is_soluble_for_runtime(lt.extruders[i])) {
                        std::swap(lt.extruders[i], lt.extruders.front());
                        break;
                    }
            }
        }
        last_extruder_id = lt.extruders.back();
    }

    // Reindex the extruders, so they are zero based, not 1 based.
    for (LayerTools &lt : m_layer_tools)
        for (unsigned int &extruder_id : lt.extruders) {
            assert(extruder_id > 0);
            -- extruder_id;
        }

    // reorder the extruders for minimum flush volume
    reorder_extruders_for_minimum_flush_volume();
}

// BBS
void ToolOrdering::reorder_extruders(std::vector<unsigned int> tool_order_layer0)
{
    if (m_layer_tools.empty())
        return;

    if (tool_order_layer0.empty())
        return;

    // Reorder the extruders of first layer
    {
        LayerTools& lt = m_layer_tools[0];
        std::vector<unsigned int> layer0_extruders = lt.extruders;
        lt.extruders.clear();
        for (unsigned int extruder_id : tool_order_layer0) {
            auto iter = std::find(layer0_extruders.begin(), layer0_extruders.end(), extruder_id);
            if (iter != layer0_extruders.end()) {
                lt.extruders.push_back(extruder_id);
                *iter = (unsigned int)-1;
            }
        }

        for (unsigned int extruder_id : layer0_extruders) {
            if (extruder_id == 0)
                continue;

            if (extruder_id != (unsigned int)-1)
                lt.extruders.push_back(extruder_id);
        }

        // all extruders are zero
        if (lt.extruders.empty()) {
            lt.extruders.push_back(tool_order_layer0[0]);
        }
    }

    int last_extruder_id = m_layer_tools[0].extruders.back();
    for (int i = 1; i < m_layer_tools.size(); i++) {
        LayerTools& lt = m_layer_tools[i];

        if (lt.extruders.empty())
            continue;
        if (lt.extruders.size() == 1 && lt.extruders.front() == 0)
            lt.extruders.front() = last_extruder_id;
        else {
            if (lt.extruders.front() == 0)
                // Pop the "don't care" extruder, the "don't care" region will be merged with the next one.
                lt.extruders.erase(lt.extruders.begin());
            // Reorder the extruders to start with the last one.
            for (size_t i = 1; i < lt.extruders.size(); ++i)
                if (lt.extruders[i] == last_extruder_id) {
                    // Move the last extruder to the front.
                    memmove(lt.extruders.data() + 1, lt.extruders.data(), i * sizeof(unsigned int));
                    lt.extruders.front() = last_extruder_id;
                    break;
                }
        }
        last_extruder_id = lt.extruders.back();
    }

    // Reindex the extruders, so they are zero based, not 1 based.
    for (LayerTools& lt : m_layer_tools)
        for (unsigned int& extruder_id : lt.extruders) {
            assert(extruder_id > 0);
            --extruder_id;
        }

    // reorder the extruders for minimum flush volume
    reorder_extruders_for_minimum_flush_volume();
}

bool ToolOrdering::insert_wipe_tower_filament(const Print &print)
{
    const int filament = print.creality_wipe_tower_filament();
    if (filament == 0)
        return false;

    const unsigned int extruder = static_cast<unsigned int>(filament - 1);
    bool changed = false;
    for (LayerTools &layer : m_layer_tools) {
        if (!layer.has_wipe_tower || layer.extruders.empty() ||
            (!print.enable_timelapse_print() && layer.wipe_tower_partitions == 0) ||
            std::find(layer.extruders.begin(), layer.extruders.end(), extruder) != layer.extruders.end())
            continue;

        // Keep model/mixed component order and the final tool unchanged. Recount
        // partitions afterwards, retaining the existing tower layers and heights.
        layer.extruders.insert(layer.extruders.end() - 1, extruder);
        changed = true;
    }
    return changed;
}

void ToolOrdering::count_wipe_tower_partitions()
{
    // Count the minimum number of tool changes per layer.
    size_t last_extruder = size_t(-1);
    for (LayerTools &lt : m_layer_tools) {
        lt.wipe_tower_partitions = lt.extruders.size();
        if (! lt.extruders.empty()) {
            if (last_extruder == size_t(-1) || last_extruder == lt.extruders.front())
                // The first extruder on this layer is equal to the current one, no need to do an initial tool change.
                -- lt.wipe_tower_partitions;
            last_extruder = lt.extruders.back();
        }
    }

    // Propagate the wipe tower partitions down to support the upper partitions by the lower partitions.
    for (int i = int(m_layer_tools.size()) - 2; i >= 0; -- i)
        m_layer_tools[i].wipe_tower_partitions = std::max(m_layer_tools[i + 1].wipe_tower_partitions, m_layer_tools[i].wipe_tower_partitions);

}

void ToolOrdering::fill_wipe_tower_partitions(const PrintConfig &config, coordf_t object_bottom_z, coordf_t max_layer_height, bool full_height_tower)
{
    if (m_layer_tools.empty())
        return;

    this->count_wipe_tower_partitions();

    //FIXME this is a hack to get the ball rolling.
    for (LayerTools &lt : m_layer_tools)
        lt.has_wipe_tower = (lt.has_object && (full_height_tower || config.timelapse_type == TimelapseType::tlSmooth || lt.wipe_tower_partitions > 0))
            || lt.print_z < object_bottom_z + EPSILON;

    // Test for a raft, insert additional wipe tower layer to fill in the raft separation gap.
    for (size_t i = 0; i + 1 < m_layer_tools.size(); ++ i) {
        const LayerTools &lt      = m_layer_tools[i];
        const LayerTools &lt_next = m_layer_tools[i + 1];
        if (lt.print_z < object_bottom_z + EPSILON && lt_next.print_z >= object_bottom_z + EPSILON) {
            // lt is the last raft layer. Find the 1st object layer.
            size_t j = i + 1;
            for (; j < m_layer_tools.size() && ! m_layer_tools[j].has_wipe_tower; ++ j);
            if (j < m_layer_tools.size()) {
                const LayerTools &lt_object = m_layer_tools[j];
                coordf_t gap = lt_object.print_z - lt.print_z;
                assert(gap > 0.f);
                if (gap > max_layer_height + EPSILON) {
                    // Insert one additional wipe tower layer between lh.print_z and lt_object.print_z.
                    LayerTools lt_new(0.5f * (lt.print_z + lt_object.print_z));
                    // Find the 1st layer above lt_new.
                    for (j = i + 1; j < m_layer_tools.size() && m_layer_tools[j].print_z < lt_new.print_z - EPSILON; ++ j);
                    if (std::abs(m_layer_tools[j].print_z - lt_new.print_z) < EPSILON) {
						m_layer_tools[j].has_wipe_tower = true;
					} else {
						LayerTools &lt_extra = *m_layer_tools.insert(m_layer_tools.begin() + j, lt_new);
                        //LayerTools &lt_prev  = m_layer_tools[j];
                        LayerTools &lt_next  = m_layer_tools[j + 1];
                        assert(! m_layer_tools[j - 1].extruders.empty() && ! lt_next.extruders.empty());
                        // FIXME: Following assert tripped when running combine_infill.t. I decided to comment it out for now.
                        // If it is a bug, it's likely not critical, because this code is unchanged for a long time. It might
                        // still be worth looking into it more and decide if it is a bug or an obsolete assert.
                        //assert(lt_prev.extruders.back() == lt_next.extruders.front());
                        lt_extra.has_wipe_tower = true;
                        lt_extra.extruders.push_back(lt_next.extruders.front());
                        lt_extra.wipe_tower_partitions = lt_next.wipe_tower_partitions;
                    }
                }
            }
            break;
        }
    }

    // If the model contains empty layers (such as https://github.com/prusa3d/Slic3r/issues/1266), there might be layers
    // that were not marked as has_wipe_tower, even when they should have been. This produces a crash with soluble supports
    // and maybe other problems. We will therefore go through layer_tools and detect and fix this.
    // So, if there is a non-object layer starting with different extruder than the last one ended with (or containing more than one extruder),
    // we'll mark it with has_wipe tower.
    for (unsigned int i=0; i+1<m_layer_tools.size(); ++i) {
        LayerTools& lt = m_layer_tools[i];
        LayerTools& lt_next = m_layer_tools[i+1];
        if (lt.extruders.empty() || lt_next.extruders.empty())
            break;
        if (!lt_next.has_wipe_tower && (lt_next.extruders.front() != lt.extruders.back() || lt_next.extruders.size() > 1))
            lt_next.has_wipe_tower = true;
        // We should also check that the next wipe tower layer is no further than max_layer_height:
        unsigned int j = i+1;
        double last_wipe_tower_print_z = lt_next.print_z;
        while (++j < m_layer_tools.size()-1 && !m_layer_tools[j].has_wipe_tower)
            if (m_layer_tools[j+1].print_z - last_wipe_tower_print_z > max_layer_height + EPSILON) {
                m_layer_tools[j].has_wipe_tower = true;
                last_wipe_tower_print_z = m_layer_tools[j].print_z;
            }
    }

    if (has_nozzle_type_parameters(config) &&
        multi_nozzle_diameter_mode_enabled(config) && config.enable_prime_tower.value &&
        !config.wipe_tower_no_sparse_layers.value) {
        // Whole-region bands leave intentional empty model layers. The tower
        // still needs its fine-grid foundations through the last tower layer.
        size_t last_tower_layer = m_layer_tools.size();
        for (size_t index = m_layer_tools.size(); index > 0; --index)
            if (m_layer_tools[index - 1].has_wipe_tower) {
                last_tower_layer = index - 1;
                break;
            }
        if (last_tower_layer != m_layer_tools.size()) {
            const auto first_used = std::find_if(m_layer_tools.begin(), m_layer_tools.end(),
                [](const LayerTools &layer) { return !layer.extruders.empty(); });
            if (first_used != m_layer_tools.end()) {
                unsigned int current_tool = first_used->extruders.front();
                for (size_t index = 0; index <= last_tower_layer; ++index) {
                    LayerTools &layer = m_layer_tools[index];
                    if (layer.extruders.empty())
                        layer.extruders.push_back(current_tool);
                    else
                        current_tool = layer.extruders.back();
                    layer.has_wipe_tower = true;
                }
                // Inherited tools add no material changes; retain consistent
                // partition metadata for fixed-tower material insertion too.
                this->count_wipe_tower_partitions();
            }
        }
    }
    // Calculate the wipe_tower_layer_height values.
    coordf_t wipe_tower_print_z_last = 0.;
    std::optional<unsigned int> last_extruder;
    for (LayerTools &lt : m_layer_tools) {
        if (!lt.extruders.empty())
            last_extruder = lt.extruders.back();

        if (lt.has_wipe_tower) {
            // G-code export skips layers without an extruder, even when the tower needs support.
            if (lt.extruders.empty() && last_extruder && config.enable_prime_tower.value &&
                !config.wipe_tower_no_sparse_layers.value && lt.wipe_tower_partitions > 0)
                lt.extruders.push_back(*last_extruder);

            lt.wipe_tower_layer_height = lt.print_z - wipe_tower_print_z_last;
            wipe_tower_print_z_last = lt.print_z;
        }
    }
}

void ToolOrdering::collect_extruder_statistics(bool prime_multi_material)
{
    m_first_printing_extruder = (unsigned int)-1;
    for (const auto &lt : m_layer_tools)
        if (! lt.extruders.empty()) {
            m_first_printing_extruder = lt.extruders.front();
            break;
        }

    m_last_printing_extruder = (unsigned int)-1;
    for (auto lt_it = m_layer_tools.rbegin(); lt_it != m_layer_tools.rend(); ++ lt_it)
        if (! lt_it->extruders.empty()) {
            m_last_printing_extruder = lt_it->extruders.back();
            break;
        }

    m_all_printing_extruders.clear();
    for (const auto &lt : m_layer_tools) {
        append(m_all_printing_extruders, lt.extruders);
        sort_remove_duplicates(m_all_printing_extruders);
    }

    if (prime_multi_material && ! m_all_printing_extruders.empty()) {
        // Reorder m_all_printing_extruders in the sequence they will be primed, the last one will be m_first_printing_extruder.
        // Then set m_first_printing_extruder to the 1st extruder primed.
        m_all_printing_extruders.erase(
            std::remove_if(m_all_printing_extruders.begin(), m_all_printing_extruders.end(),
                [ this ](const unsigned int eid) { return eid == m_first_printing_extruder; }),
            m_all_printing_extruders.end());
        m_all_printing_extruders.emplace_back(m_first_printing_extruder);
        m_first_printing_extruder = m_all_printing_extruders.front();
    }
}

void ToolOrdering::reorder_extruders_for_minimum_flush_volume()
{
    const PrintConfig *print_config = m_print_config_ptr;
    if (!print_config && m_print_object_ptr) {
        print_config = &(m_print_object_ptr->print()->config());
    }

    if (!print_config || m_layer_tools.empty())
        return;

    // Sequence choices are dynamic plate settings; old projects only have
    // sequence arrays. Honor their legacy Customize representation.
    const ConfigOptionInts* first_layer_sequence =
        print_config->option<ConfigOptionInts>("first_layer_print_sequence");
    const ConfigOptionInts* other_layers_sequence =
        print_config->option<ConfigOptionInts>("other_layers_print_sequence");
    const LayerSeq first_layer_sequence_mode = layer_sequence_mode(
        m_print_full_config, "first_layer_sequence_choice", sequence_has_filament_ids(first_layer_sequence));
    const LayerSeq other_layers_sequence_mode = layer_sequence_mode(
        m_print_full_config, "other_layers_sequence_choice", sequence_has_filament_ids(other_layers_sequence));
    const bool first_layer_gray_safe = first_layer_sequence_mode == flsGraySafe;
    const bool other_layers_gray_safe = other_layers_sequence_mode == flsGraySafe;
    const bool gray_safe_enabled = first_layer_gray_safe || other_layers_gray_safe;

    std::vector<int> valid_layers;
    for (int i = 0; i < (int) m_layer_tools.size(); ++i) {
        if (!m_layer_tools[i].extruders.empty())
            valid_layers.push_back(i);
    }
    if (valid_layers.empty())
        return;

    int minFlush = 2;
    const ConfigOptionInts* first_layer_seq_op = print_config->option<ConfigOptionInts>("first_layer_print_sequence");
    std::vector<LayerPrintSequence> other_layers_seqs;
    const ConfigOptionInts*         other_layers_print_sequence_op = print_config->option<ConfigOptionInts>("other_layers_print_sequence");
    const ConfigOptionInt* other_layers_print_sequence_nums_op = print_config->option<ConfigOptionInt>("other_layers_print_sequence_nums");
    if (other_layers_sequence_mode == flsCutomize &&
        other_layers_print_sequence_op && other_layers_print_sequence_nums_op) {
        const std::vector<int>& print_sequence = other_layers_print_sequence_op->values;
        int                     sequence_nums  = other_layers_print_sequence_nums_op->value;
        if (sequence_nums < 0)
            throw SlicingError(
                "The number of other-layer print sequences cannot be negative.");
        if (sequence_nums > 0) {
            const size_t sequence_count = size_t(sequence_nums);
            if (print_sequence.empty() ||
                print_sequence.size() % sequence_count != 0 ||
                print_sequence.size() / sequence_count <= 2)
                throw SlicingError(
                    "Other-layer print sequence data is malformed.");
            other_layers_seqs = get_other_layers_print_sequence(
                sequence_nums, print_sequence);
        }
    }
    // Later other-layer ranges have priority. A winning [0] range explicitly
    // selects automatic ordering instead of exposing an older overlapping
    // range. Only legacy array-only projects allow these ranges on layer one;
    // persisted first-layer and other-layer choices are independent.
    const bool independent_layer_sequence_modes = m_print_full_config != nullptr &&
        (m_print_full_config->has("first_layer_sequence_choice") ||
         m_print_full_config->has("other_layers_sequence_choice"));
    const auto winning_other_layer_sequence =
        [&other_layers_seqs, independent_layer_sequence_modes,
         first_valid_layer = valid_layers.front()](int layer_idx) -> const std::vector<int> * {
            if (independent_layer_sequence_modes && layer_idx == first_valid_layer)
                return nullptr;
            for (auto it = other_layers_seqs.rbegin();
                 it != other_layers_seqs.rend(); ++it) {
                if (layer_idx + 1 >= it->first.first &&
                    layer_idx + 1 <= it->first.second)
                    return &it->second;
            }
            return nullptr;
        };

    const bool first_layer_sequence_configured =
        first_layer_sequence_mode == flsCutomize &&
        first_layer_seq_op != nullptr && !first_layer_seq_op->values.empty() &&
        first_layer_seq_op->values.front() != 0 &&
        first_layer_seq_op->values.size() >=
            m_layer_tools[valid_layers.front()].extruders.size();
    const bool has_first_layer_custom_sequence =
        first_layer_sequence_configured &&
        winning_other_layer_sequence(valid_layers.front()) == nullptr;
    if (has_first_layer_custom_sequence)
        minFlush -= 1;

    const bool has_other_layer_custom_sequence = std::any_of(
        valid_layers.begin(), valid_layers.end(),
        [&winning_other_layer_sequence](int layer_idx) {
            const std::vector<int> *sequence =
                winning_other_layer_sequence(layer_idx);
            return sequence != nullptr && !sequence->empty() &&
                   sequence->front() != 0;
        });
    if (has_other_layer_custom_sequence)
        minFlush -= 1;

    // Get wiping matrix to get number of extruders.
    const unsigned int number_of_extruders = (unsigned int)print_config->filament_diameter.size();
    const size_t nozzle_count = std::max<size_t>(1, print_config->nozzle_diameter.size());
    const std::vector<double> flush_matrix = get_flush_volumes_matrix(
        print_config->flush_volumes_matrix.values, 0, nozzle_count, number_of_extruders);
    // Gray safe can still order tools when the user has no flush matrix;
    // fall back to the prime volume in that case.
    const bool valid_flush_matrix = flush_matrix.size() == size_t(number_of_extruders) * number_of_extruders;
    if (number_of_extruders == 0)
        return;

    // Runtime FullSpectrum IDs must be resolved with the same layer context
    // wherever they are consumed, including user-defined print sequences.
    const auto resolve_layer_extruder_1based =
        [&](unsigned int filament_id_1based,
            const LayerTools &layer_tools) -> unsigned int {
            const size_t physical_limit =
                std::min(m_num_physical, size_t(number_of_extruders));
            if (filament_id_1based == 0 || physical_limit == 0)
                throw SlicingError(
                    "Print sequence contains an invalid filament ID.");
            if (filament_id_1based <= m_num_physical) {
                if (filament_id_1based > physical_limit)
                    throw SlicingError(
                        "Print sequence references a physical filament that is unavailable in the flush-volume matrix.");
                return filament_id_1based;
            }
            if (m_mixed_mgr == nullptr ||
                !m_mixed_mgr->is_mixed(filament_id_1based, m_num_physical))
                throw SlicingError(
                    "Print sequence contains a non-physical, non-FullSpectrum filament ID.");

            const MixedFilament *mixed = m_mixed_mgr->mixed_filament_from_id(
                filament_id_1based, m_num_physical);
            if (mixed == nullptr || !mixed->is_available(m_num_physical))
                throw SlicingError(
                    "Print sequence references an unavailable FullSpectrum filament.");

            const unsigned int slot_offset =
                filament_id_1based - unsigned(m_num_physical) - 1u;
            const unsigned int resolved = resolve_mixed_with_layer_heights(
                m_mixed_mgr, m_num_physical, filament_id_1based,
                layer_tools.layer_index, float(layer_tools.print_z),
                float(layer_tools.layer_height), m_mixed_layer_height_a,
                m_mixed_layer_height_b, m_mixed_base_layer_height,
                m_enable_mixed_color_sublayer, m_layer_tools.size(),
                slot_offset);
            if (resolved == 0 || size_t(resolved) > physical_limit)
                throw SlicingError(
                    "FullSpectrum print-sequence entry did not resolve to an available physical filament.");
            return resolved;
        };

    std::vector<std::unordered_set<unsigned int>> active_runtime_ids(
        m_layer_tools.size());
    bool has_multi_tool_layer = false;
    bool has_active_mixed_slot = false;
    for (size_t layer_index = 0; layer_index < m_layer_tools.size();
         ++layer_index) {
        LayerTools &lt = m_layer_tools[layer_index];
        lt.logical_filament_order_0based.clear();
        lt.mixed_slot_order_anchor_0based.clear();
        active_runtime_ids[layer_index].insert(
            lt.active_runtime_filament_ids_1based.begin(),
            lt.active_runtime_filament_ids_1based.end());
        for (unsigned int &extruder_id : lt.extruders) {
            const unsigned int runtime_id_0based = extruder_id;
            active_runtime_ids[layer_index].insert(extruder_id + 1);
            // For virtual mixed slots, use the virtual slot INDEX (0, 1, 2...)
            // as offset so different mixed filaments have stable opposite
            // alternation phases. Using the raw slot ID would make the phase
            // depend on the physical-filament prefix width.
            const unsigned int resolved =
                resolve_layer_extruder_1based(extruder_id + 1, lt);
            extruder_id = resolved - 1;
            if (std::find(lt.raw_mixed_filament_ids_0based.begin(),
                          lt.raw_mixed_filament_ids_0based.end(),
                          runtime_id_0based) !=
                lt.raw_mixed_filament_ids_0based.end()) {
                lt.mixed_slot_order_anchor_0based[runtime_id_0based] =
                    extruder_id;
                has_active_mixed_slot = true;
            }
        }

        // raw_mixed_filament_ids_0based is the authoritative object-geometry
        // family. Populate an anchor even if an earlier collection step folded
        // the runtime slot into another occurrence of the same physical tool.
        for (unsigned int mixed_slot : lt.raw_mixed_filament_ids_0based) {
            active_runtime_ids[layer_index].insert(mixed_slot + 1u);
            if (lt.mixed_slot_order_anchor_0based.count(mixed_slot) == 0) {
                const unsigned int resolved =
                    resolve_layer_extruder_1based(mixed_slot + 1u, lt);
                lt.mixed_slot_order_anchor_0based[mixed_slot] = resolved - 1u;
            }
            has_active_mixed_slot = true;
        }
        // Remove duplicates while preserving the existing order. We must NOT sort here,
        // because the first layer's extruders have already been arranged according to
        // first_layer_print_sequence by reorder_extruders(); sorting would discard that
        // custom order (the first layer is skipped by the reordering loop below, so it
        // would otherwise never get the custom sequence re-applied).
        {
            std::unordered_set<unsigned int> seen;
            seen.reserve(lt.extruders.size());
            auto new_end = std::remove_if(lt.extruders.begin(), lt.extruders.end(),
                                          [&seen](unsigned int id) { return !seen.insert(id).second; });
            lt.extruders.erase(new_end, lt.extruders.end());
        }
        has_multi_tool_layer = has_multi_tool_layer || lt.extruders.size() > 1;
    }

    // Resolving runtime IDs is required even when the optional flush-volume
    // optimization has no matrix. G-code and sublayers consume physical tools.
    if (!valid_flush_matrix && !gray_safe_enabled)
        return;

    // resolve_mixed_sublayers() runs after this optimization pass. Build the
    // immutable ordering subset of those groups now so every candidate path
    // can be projected to the same physical execution order that enforcement
    // will later produce. Layer zero intentionally remains a regular layer.
    std::vector<std::vector<LayerTools::MixedSubLayerGroup>> ordering_mixed_groups(
        m_layer_tools.size());
    if (m_enable_mixed_color_sublayer && m_mixed_mgr != nullptr) {
        for (size_t layer_index = 1; layer_index < m_layer_tools.size();
             ++layer_index) {
            std::vector<unsigned int> mixed_slots =
                m_layer_tools[layer_index].raw_mixed_filament_ids_0based;
            std::sort(mixed_slots.begin(), mixed_slots.end());
            mixed_slots.erase(std::unique(mixed_slots.begin(), mixed_slots.end()),
                              mixed_slots.end());

            for (unsigned int mixed_slot : mixed_slots) {
                const MixedFilament *mixed = m_mixed_mgr->mixed_filament_from_id(
                    mixed_slot + 1u, m_num_physical);
                if (mixed == nullptr || !mixed->enabled)
                    continue;

                MixedSlotComponents components =
                    mixed_slot_components(*mixed, m_num_physical);
                if (components.components_0based.size() < 2)
                    continue;
                if (std::any_of(components.components_0based.begin(),
                                components.components_0based.end(),
                                [number_of_extruders](unsigned int component) {
                                    return component >= number_of_extruders;
                                }))
                    throw SlicingError(
                        "FullSpectrum component is unavailable in the flush-volume matrix.");

                LayerTools::MixedSubLayerGroup group;
                group.mixed_slot_0based = mixed_slot;
                group.components_0based =
                    std::move(components.components_0based);
                std::sort(group.components_0based.begin(),
                          group.components_0based.end());
                ordering_mixed_groups[layer_index].emplace_back(
                    std::move(group));
            }
        }
    }
    if (!has_multi_tool_layer && !has_active_mixed_slot)
        return;

    if (first_layer_gray_safe)
        sort_tool_order_by_luminance(m_layer_tools[valid_layers.front()].extruders, *print_config);

    // Extract purging volumes for each extruder pair:
    std::vector<std::vector<float>> wipe_volumes;
    wipe_volumes.reserve(number_of_extruders);
    const bool purge_in_tower = print_config->enable_prime_tower.value && print_config->purge_in_prime_tower.value;
    if (!valid_flush_matrix) {
        for (unsigned int i = 0; i < number_of_extruders; ++i)
            wipe_volumes.push_back(std::vector<float>(number_of_extruders, print_config->prime_volume));
    } else if (purge_in_tower || m_is_BBL_printer || minFlush > 1) {
        for (unsigned int i = 0; i < number_of_extruders; ++i)
            wipe_volumes.push_back( std::vector<float>(flush_matrix.begin() + i * number_of_extruders,
                                                       flush_matrix.begin() + (i + 1) * number_of_extruders));
    } else {
        // populate wipe_volumes with prime_volume
        for (unsigned int i = 0; i < number_of_extruders; ++i)
            wipe_volumes.push_back(std::vector<float>(number_of_extruders, print_config->prime_volume));
    }

    const std::vector<std::vector<float>> gray_safe_distances = gray_safe_enabled
        ? make_gray_safe_distances(number_of_extruders, *print_config)
        : std::vector<std::vector<float>>{};
    const int  first_valid_layer    = valid_layers.front();
    const auto is_gray_safe_layer = [first_layer_gray_safe, other_layers_gray_safe, first_valid_layer](int layer_idx) {
        return layer_idx == first_valid_layer ? first_layer_gray_safe : other_layers_gray_safe;
    };

    // Resolve authored runtime IDs before either optimization path consumes
    // them. Custom physical orders are fixed states in the global DP; mixed
    // slots also keep their logical position for component-block expansion.
    const auto get_custom_path =
        [&](int layer_idx, const LayerTools &lt,
            std::vector<unsigned int> &out_path,
            std::vector<unsigned int> &out_logical_order) -> bool {
            std::vector<int> custom_extruder_seq;
            bool has_layer_custom_sequence = false;
            if (layer_idx == valid_layers.front() &&
                has_first_layer_custom_sequence) {
                custom_extruder_seq = first_layer_seq_op->values;
                has_layer_custom_sequence = true;
            }
            if (const std::vector<int> *other_layer_sequence =
                    winning_other_layer_sequence(layer_idx);
                other_layer_sequence != nullptr) {
                // The last overlapping range wins, including an explicit
                // automatic-order [0] range covering a legacy first layer.
                if (!other_layer_sequence->empty() &&
                    other_layer_sequence->front() != 0) {
                    custom_extruder_seq = *other_layer_sequence;
                    has_layer_custom_sequence = true;
                } else {
                    custom_extruder_seq.clear();
                    has_layer_custom_sequence = false;
                }
            }
            if (!has_layer_custom_sequence)
                return false;

            std::vector<unsigned int> resolved_custom_extruder_seq;
            resolved_custom_extruder_seq.reserve(lt.extruders.size());
            std::vector<unsigned int> logical_custom_extruder_seq;
            logical_custom_extruder_seq.reserve(
                custom_extruder_seq.size() + lt.extruders.size());
            std::unordered_set<unsigned int> seen_physical;
            std::unordered_set<unsigned int> seen_logical;
            seen_physical.reserve(lt.extruders.size());
            seen_logical.reserve(custom_extruder_seq.size() +
                                 lt.extruders.size());
            for (int extruder : custom_extruder_seq) {
                if (extruder <= 0)
                    throw SlicingError(
                        "Custom print sequence contains an invalid filament ID.");
                const unsigned int runtime_id_1based = unsigned(extruder);
                const bool known_runtime_family =
                    runtime_id_1based <= m_num_physical ||
                    (m_mixed_mgr != nullptr &&
                     m_mixed_mgr->is_mixed(runtime_id_1based,
                                           m_num_physical));
                if (!known_runtime_family)
                    throw SlicingError(
                        "Custom print sequence contains a Texture Mapping or out-of-range filament ID.");
                if (active_runtime_ids[size_t(layer_idx)].count(
                        runtime_id_1based) == 0)
                    continue;
                const unsigned int resolved_1based =
                    resolve_layer_extruder_1based(runtime_id_1based, lt);
                const unsigned int resolved_0based = resolved_1based - 1;
                const unsigned int runtime_id_0based = runtime_id_1based - 1u;
                const bool is_object_mixed_slot =
                    lt.mixed_slot_order_anchor_0based.count(
                        runtime_id_0based) != 0;
                const unsigned int logical_id_0based =
                    is_object_mixed_slot ? runtime_id_0based : resolved_0based;
                if (seen_logical.insert(logical_id_0based).second)
                    logical_custom_extruder_seq.emplace_back(logical_id_0based);
                if (std::find(lt.extruders.begin(), lt.extruders.end(),
                              resolved_0based) != lt.extruders.end() &&
                    seen_physical.insert(resolved_0based).second)
                    resolved_custom_extruder_seq.emplace_back(resolved_0based);
            }

            // Partial or legacy metadata must never discard an active tool.
            for (unsigned int extruder : lt.extruders)
                if (seen_physical.insert(extruder).second)
                    resolved_custom_extruder_seq.emplace_back(extruder);

            // Only object FullSpectrum geometry expands into component blocks;
            // support/interface slots keep their physical representative.
            for (unsigned int extruder : resolved_custom_extruder_seq)
                if (seen_logical.insert(extruder).second)
                    logical_custom_extruder_seq.emplace_back(extruder);
            for (unsigned int mixed_slot : lt.raw_mixed_filament_ids_0based) {
                if (lt.mixed_slot_order_anchor_0based.count(mixed_slot) != 0 &&
                    seen_logical.insert(mixed_slot).second)
                    logical_custom_extruder_seq.emplace_back(mixed_slot);
            }

            assert(lt.extruders.size() == resolved_custom_extruder_seq.size());
            out_path = std::move(resolved_custom_extruder_seq);
            out_logical_order = std::move(logical_custom_extruder_seq);
            return true;
        };

    const bool has_active_mixed_component_block = std::any_of(
        ordering_mixed_groups.begin(), ordering_mixed_groups.end(),
        [](const std::vector<LayerTools::MixedSubLayerGroup> &groups) {
            return !groups.empty();
        });

    // Custom orders are fixed paths in the global DP. A mixed-component block
    // can change both physical endpoints, so retain the projected per-layer
    // optimizer for those layers instead of indexing by a representative tool.
    if (!has_active_mixed_component_block &&
        (gray_safe_enabled || purge_in_tower || m_is_BBL_printer || minFlush > 1))
    {
        if (valid_layers.empty())
            return;

        // CompactPath: stores cost and the ordered extruder path for one TSP result.
        // Used only inside tsp_cache; dp_global no longer stores paths.
        struct CompactPath
        {
            float                cost = std::numeric_limits<float>::max();
            std::vector<uint8_t> path;
            unsigned int gray_jumps = 0;
            double gray_distance_squared = 0.;

            ToolOrderingCost planning_cost() const { return { gray_jumps, gray_distance_squared, cost }; }

            void set(const ToolOrderingCost& c, const uint8_t* p, size_t l)
            {
                gray_jumps = c.jumps;
                gray_distance_squared = c.gray_distance_squared;
                set(c.flush, p, l);
            }

            bool is_better_than(float new_cost, const uint8_t* new_p, size_t new_l) const
            {
                if (new_cost < cost - 1e-4f)
                    return true;
                if (new_cost > cost + 1e-4f)
                    return false;
                size_t curr_l = path.size();
                for (size_t i = 0; i < std::min(curr_l, new_l); ++i) {
                    if (new_p[i] < path[i])
                        return true;
                    if (new_p[i] > path[i])
                        return false;
                }
                return new_l < curr_l;
            }

            void set(float c, const uint8_t* p, size_t l)
            {
                cost = c;
                path.assign(p, p + l);
            }
        };

        const unsigned int num_ex = number_of_extruders;
        const float        INF    = std::numeric_limits<float>::max();

        // Exact DP is capped by k_tsp_exact_max_extruders; larger layers use LKH local search to keep memory bounded.
        auto compute_layer_tsp = [&](const std::vector<unsigned int>& extruders, unsigned int start_ex, bool gray_safe) -> std::vector<CompactPath> {
            const auto& ordering_volumes = wipe_volumes;
            int n = (int) extruders.size();
            if (gray_safe) {
                std::vector<CompactPath> results(num_ex);
                const float jump_limit = gray_safe_minimum_max_jump(extruders, *print_config);
                auto step_cost = [&](unsigned int from, unsigned int to) {
                    const float distance = gray_safe_distances[from][to];
                    return ToolOrderingCost{ distance > k_gray_safe_jump_threshold + k_gray_safe_distance_epsilon ? 1u : 0u,
                                             double(distance) * distance, wipe_volumes[from][to] };
                };
                auto allowed = [&](unsigned int from, unsigned int to) {
                    return gray_safe_distances[from][to] <= jump_limit + k_gray_safe_distance_epsilon;
                };
                if (n > k_gray_safe_exact_max_extruders) {
                    // Bounded fallback: follow the directed ring, greedily order
                    // equal-gray tools, and expose alternative equal-gray ends.
                    // Every emitted step still satisfies the exact jump limit.
                    std::vector<unsigned int> ring = extruders;
                    std::sort(ring.begin(), ring.end(), [&](unsigned int lhs, unsigned int rhs) {
                        const float dl = gray_safe_distances[start_ex][lhs];
                        const float dr = gray_safe_distances[start_ex][rhs];
                        return dl != dr ? dl < dr : lhs < rhs;
                    });
                    for (unsigned int end : ring) {
                        if (end == start_ex || gray_safe_distances[start_ex][end] != gray_safe_distances[start_ex][ring.back()])
                            continue;
                        std::vector<uint8_t> path{ static_cast<uint8_t>(start_ex) };
                        ToolOrderingCost cost{ 0, 0., 0.f };
                        std::vector<unsigned int> remaining = ring;
                        remaining.erase(std::find(remaining.begin(), remaining.end(), start_ex));
                        bool valid = true;
                        while (!remaining.empty()) {
                            // Stay in the earliest remaining gray group. Reserve
                            // the selected end for the final step of that group.
                            const float first_distance = gray_safe_distances[start_ex][remaining.front()];
                            auto chosen = remaining.end();
                            for (auto it = remaining.begin(); it != remaining.end(); ++it) {
                                if (gray_safe_distances[start_ex][*it] != first_distance)
                                    break;
                                if (*it == end && remaining.size() > 1)
                                    continue;
                                if (chosen == remaining.end() || wipe_volumes[path.back()][*it] < wipe_volumes[path.back()][*chosen])
                                    chosen = it;
                            }
                            if (chosen == remaining.end() || !allowed(path.back(), *chosen)) {
                                valid = false;
                                break;
                            }
                            cost = cost + step_cost(path.back(), *chosen);
                            path.push_back(static_cast<uint8_t>(*chosen));
                            remaining.erase(chosen);
                        }
                        if (valid)
                            results[end].set(cost, path.data(), path.size());
                    }
                    return results;
                }

                // The bottleneck has already been minimized for this layer.
                // Remaining criteria are additive, so one DP label per state
                // is sufficient; no minimax label can hide a better later sum.
                const int states = 1 << n;
                std::vector<ToolOrderingCost> dp(size_t(states) * n);
                std::vector<int8_t> parent(size_t(states) * n, -1);
                const auto start_it = std::find(extruders.begin(), extruders.end(), start_ex);
                if (start_it == extruders.end())
                    return results;
                const int start_idx = int(start_it - extruders.begin());
                dp[(1 << start_idx) * n + start_idx] = { 0, 0., 0.f };
                for (int mask = 1; mask < states; ++mask) {
                    for (int curr = 0; curr < n; ++curr) {
                        const ToolOrderingCost& cost = dp[mask * n + curr];
                        if (!cost.reachable())
                            continue;
                        for (int next = 0; next < n; ++next) {
                            if ((mask & (1 << next)) || !allowed(extruders[curr], extruders[next]))
                                continue;
                            const ToolOrderingCost candidate = cost + step_cost(extruders[curr], extruders[next]);
                            const int slot = (mask | (1 << next)) * n + next;
                            if (candidate.less(dp[slot], 0.f)) {
                                dp[slot] = candidate;
                                parent[slot] = static_cast<int8_t>(curr);
                            }
                        }
                    }
                }
                for (int end = 0; end < n; ++end) {
                    const ToolOrderingCost& cost = dp[(states - 1) * n + end];
                    if (!cost.reachable())
                        continue;
                    std::vector<uint8_t> path;
                    int mask = states - 1;
                    for (int curr = end; curr != -1;) {
                        path.push_back(static_cast<uint8_t>(extruders[curr]));
                        const int prev = parent[mask * n + curr];
                        mask &= ~(1 << curr);
                        curr = prev;
                    }
                    std::reverse(path.begin(), path.end());
                    results[extruders[end]].set(cost, path.data(), path.size());
                }
                return results;
            }
            // Fall back to LKH-style local search when n is too large to avoid std::bad_alloc.
            if (n > k_tsp_exact_max_extruders) {
                std::vector<CompactPath> results(num_ex);
                std::vector<unsigned int> ordered_extruders = extruders;
                auto start_it = std::find(ordered_extruders.begin(), ordered_extruders.end(), start_ex);
                if (start_it != ordered_extruders.end())
                    std::swap(ordered_extruders.front(), *start_it);

                auto record_path = [&](const std::vector<unsigned int>& path_u32, float total_cost) {
                    if (path_u32.empty() || path_u32.front() != start_ex)
                        return;
                    const unsigned int end_ex = path_u32.back();
                    if (end_ex >= (unsigned int) results.size())
                        return;
                    std::vector<uint8_t> path;
                    path.reserve(path_u32.size());
                    for (unsigned int ex : path_u32)
                        path.push_back((uint8_t) ex);
                    if (results[end_ex].is_better_than(total_cost, path.data(), path.size()))
                        results[end_ex].set(total_cost, path.data(), path.size());
                };

                float                     total_cost = 0.0f;
                std::vector<unsigned int> path_u32   = solve_extruder_order_with_lkh_local_search(ordering_volumes, ordered_extruders, &total_cost);
                record_path(path_u32, total_cost);

                struct EndpointCandidate
                {
                    unsigned int end_ex;
                    float        score;
                };
                std::vector<EndpointCandidate> endpoint_candidates;
                endpoint_candidates.reserve(extruders.size());
                for (unsigned int end_ex : extruders) {
                    if (end_ex == start_ex)
                        continue;
                    float best_out = INF;
                    float best_in  = INF;
                    float avg_out  = 0.f;
                    int   count    = 0;
                    for (unsigned int other : extruders) {
                        if (other == end_ex)
                            continue;
                        best_out = std::min(best_out, ordering_volumes[end_ex][other]);
                        best_in  = std::min(best_in, ordering_volumes[other][end_ex]);
                        avg_out += ordering_volumes[end_ex][other];
                        ++count;
                    }
                    avg_out = count > 0 ? avg_out / float(count) : 0.f;
                    endpoint_candidates.push_back({ end_ex, best_out + 0.25f * best_in + 0.001f * avg_out });
                }
                std::sort(endpoint_candidates.begin(), endpoint_candidates.end(), [](const EndpointCandidate& lhs, const EndpointCandidate& rhs) {
                    if (lhs.score != rhs.score)
                        return lhs.score < rhs.score;
                    return lhs.end_ex < rhs.end_ex;
                });

                int emitted = 0;
                for (const EndpointCandidate& candidate : endpoint_candidates) {
                    if (results[candidate.end_ex].cost < INF)
                        continue;
                    std::vector<unsigned int> fixed_end_path = solve_extruder_order_with_fixed_endpoints(
                        ordering_volumes, ordered_extruders, start_ex, candidate.end_ex);
                    if (fixed_end_path.empty() || fixed_end_path.front() != start_ex || fixed_end_path.back() != candidate.end_ex)
                        continue;
                    record_path(fixed_end_path, extruder_sequence_cost(ordering_volumes, fixed_end_path));
                    if (++emitted >= k_lkh_endpoint_candidates)
                        break;
                }
                return results;
            }
            // Opt-3: flat 1-D arrays (single allocation, cache-friendly) instead of vector-of-vector.
            const int states = 1 << n;
            std::vector<float>  dp_cost(states * n, INF);
            std::vector<int8_t> tsp_parent(states * n, -1);

            int start_idx = -1;
            for (int i = 0; i < n; ++i) {
                if (extruders[i] == start_ex)
                    start_idx = i;
            }
            if (start_idx != -1)
                dp_cost[(1 << start_idx) * n + start_idx] = 0.0f;

            for (int mask = 1; mask < states; ++mask) {
                for (int curr = 0; curr < n; ++curr) {
                    float c = dp_cost[mask * n + curr];
                    if (c == INF)
                        continue;
                    for (int next = 0; next < n; ++next) {
                        if (!(mask & (1 << next))) {
                            float        new_cost  = c + ordering_volumes[extruders[curr]][extruders[next]];
                            unsigned int next_mask = (unsigned int) mask | (1 << next);
                            float&       slot      = dp_cost[next_mask * n + next];
                            if (new_cost < slot) {
                                slot                              = new_cost;
                                tsp_parent[next_mask * n + next] = (int8_t) curr;
                            }
                        }
                    }
                }
            }

            std::vector<CompactPath> results(num_ex);
            int                      final_mask = states - 1;
            for (int i = 0; i < n; ++i) {
                float end_cost = dp_cost[final_mask * n + i];
                if (end_cost == INF)
                    continue;
                std::vector<uint8_t> path;
                int                  curr_p = i;
                int                  curr_m = final_mask;
                while (curr_p != -1) {
                    path.push_back((uint8_t) extruders[curr_p]);
                    int8_t prev_p = tsp_parent[curr_m * n + curr_p];
                    curr_m &= ~(1 << curr_p);
                    curr_p = (int) prev_p;
                }
                std::reverse(path.begin(), path.end());
                results[extruders[i]].set(end_cost, path.data(), path.size());
            }
            return results;
        };

        using uint128_t = boost::multiprecision::uint128_t;
        auto extruders_to_mask = [](const std::vector<unsigned int>& extruders) -> uint128_t {
            uint128_t mask_val = 0;
            for (auto ex : extruders)
                mask_val |= (uint128_t(1) << ex);
            return mask_val;
        };

        struct TspQuery
        {
            uint128_t                  mask_val;
            unsigned int              start_ex;
            bool                       gray_safe;
            std::vector<unsigned int> extruders;

            bool operator<(const TspQuery& other) const
            {
                if (mask_val != other.mask_val)
                    return mask_val < other.mask_val;
                if (start_ex != other.start_ex)
                    return start_ex < other.start_ex;
                return gray_safe < other.gray_safe;
            }
        };

        std::set<TspQuery> unique_queries;

        for (size_t v = 0; v < valid_layers.size(); ++v) {
            LayerTools& lt           = m_layer_tools[valid_layers[v]];
            uint128_t   current_mask = extruders_to_mask(lt.extruders);

            if (v == 0 && !first_layer_gray_safe) {
                unique_queries.insert({current_mask, lt.extruders.front(), is_gray_safe_layer(valid_layers[v]), lt.extruders});
            } else {
                for (auto start_ex : lt.extruders) {
                    unique_queries.insert({current_mask, start_ex, is_gray_safe_layer(valid_layers[v]), lt.extruders});
                }
            }
        }

        std::vector<TspQuery>                 query_vec(unique_queries.begin(), unique_queries.end());
        std::vector<std::vector<CompactPath>> query_results(query_vec.size());

        tbb::parallel_for(size_t(0), query_vec.size(),
                          [&](size_t idx) { query_results[idx] = compute_layer_tsp(query_vec[idx].extruders, query_vec[idx].start_ex, query_vec[idx].gray_safe); });

        std::map<std::tuple<uint128_t, unsigned int, bool>, std::vector<CompactPath>> tsp_cache;
        for (size_t i = 0; i < query_vec.size(); ++i) {
            tsp_cache[{query_vec[i].mask_val, query_vec[i].start_ex, query_vec[i].gray_safe}] = std::move(query_results[i]);
        }
        query_results.clear(); // release temporary memory early

        auto get_layer_tsp = [&](const std::vector<unsigned int>& extruders, unsigned int start_ex, bool gray_safe) -> const std::vector<CompactPath>& {
            return tsp_cache.at({extruders_to_mask(extruders), start_ex, gray_safe});
        };

        const size_t L = valid_layers.size();
        std::vector<std::vector<unsigned int>> custom_paths(L);
        for (size_t v = 0; v < L; ++v) {
            LayerTools& lt = m_layer_tools[valid_layers[v]];
            get_custom_path(valid_layers[v], lt, custom_paths[v],
                            lt.logical_filament_order_0based);
        }

        auto path_cost = [&wipe_volumes](const std::vector<unsigned int>& path) {
            float cost = 0.f;
            for (size_t i = 1; i < path.size(); ++i)
                cost += wipe_volumes[path[i - 1]][path[i]];
            return cost;
        };

        // Opt-1+2: replace dp_global (L x num_ex CompactPath, each storing a full path vector)
        // with two rolling cost rows + compact int8_t parent/which_start tables.
        // Gray metrics are compared before physical flushing; they are zero for Auto.
        std::vector<ToolOrderingCost> dp_prev(num_ex);
        std::vector<ToolOrderingCost> dp_curr(num_ex);
        // Preserve the first start's brightness preference through every
        // layer. It only resolves equal-cost plans when the first mode is Gray safe.
        std::vector<unsigned int> first_start_rank_prev(num_ex, num_ex);
        std::vector<unsigned int> first_start_rank_curr(num_ex, num_ex);
        std::vector<std::vector<int8_t>>  parent_ex(L, std::vector<int8_t>(num_ex, -1));
        std::vector<std::vector<uint8_t>> which_start(L, std::vector<uint8_t>(num_ex, 0xFF));

        {
            LayerTools& lt  = m_layer_tools[valid_layers[0]];
            if (!custom_paths[0].empty()) {
                const auto& path = custom_paths[0];
                dp_prev[path.back()] = { 0, 0., path_cost(path) };
                first_start_rank_prev[path.back()] = 0;
            } else {
                // Auto retains its existing start. Gray safe evaluates all
                // starts and endpoints so later layers can influence layer 1.
                const size_t start_count = first_layer_gray_safe ? lt.extruders.size() : 1;
                const auto& ordering_volumes = wipe_volumes;
                for (size_t rank = 0; rank < start_count; ++rank) {
                    const unsigned int start = lt.extruders[rank];
                    const float initial_transition = first_layer_gray_safe && m_initial_extruder < num_ex && m_initial_extruder != start
                        ? ordering_volumes[m_initial_extruder][start] : 0.f;
                    const auto& res = get_layer_tsp(lt.extruders, start, first_layer_gray_safe);
                    for (unsigned int ex : lt.extruders) {
                        if (res[ex].cost == INF)
                            continue;
                        const ToolOrderingCost total = res[ex].planning_cost().with_flush(initial_transition);
                        if (total.less(dp_prev[ex]) ||
                            (total.equivalent(dp_prev[ex]) && rank < first_start_rank_prev[ex])) {
                            dp_prev[ex]                = total;
                            which_start[0][ex]         = (uint8_t) start;
                            first_start_rank_prev[ex] = (unsigned int) rank;
                        }
                    }
                }
            }
        }

        for (size_t v = 1; v < L; ++v) {
            LayerTools& lt           = m_layer_tools[valid_layers[v]];
            uint128_t   current_mask = extruders_to_mask(lt.extruders);
            const bool gray_safe = is_gray_safe_layer(valid_layers[v]);
            const auto& ordering_volumes = wipe_volumes;

            std::fill(dp_curr.begin(), dp_curr.end(), ToolOrderingCost{});
            std::fill(first_start_rank_curr.begin(), first_start_rank_curr.end(), num_ex);

            if (!custom_paths[v].empty()) {
                const auto& path          = custom_paths[v];
                const unsigned int start  = path.front();
                const unsigned int end    = path.back();
                const float internal_cost = path_cost(path);
                for (unsigned int prev_e = 0; prev_e < num_ex; ++prev_e) {
                    if (!dp_prev[prev_e].reachable())
                        continue;
                    const float transition = (start == prev_e) ? 0.f : ordering_volumes[prev_e][start];
                    const ToolOrderingCost total = dp_prev[prev_e].with_flush(transition).with_flush(internal_cost);
                    if (total.less(dp_curr[end], first_layer_gray_safe ? 1e-4f : 0.f) ||
                        (first_layer_gray_safe && total.equivalent(dp_curr[end]) &&
                         first_start_rank_prev[prev_e] < first_start_rank_curr[end])) {
                        dp_curr[end]      = total;
                        parent_ex[v][end] = (int8_t) prev_e;
                        first_start_rank_curr[end] = first_start_rank_prev[prev_e];
                    }
                }
                std::swap(dp_prev, dp_curr);
                std::swap(first_start_rank_prev, first_start_rank_curr);
                continue;
            }

            for (unsigned int prev_e = 0; prev_e < num_ex; ++prev_e) {
                if (!dp_prev[prev_e].reachable())
                    continue;

                // Auto retains its original continuity constraint. Gray safe
                // may restart with another tool to avoid an unsafe model path;
                // the extra cross-layer change pays its real flushing cost.
                bool                      can_link = !gray_safe && (current_mask & (uint128_t(1) << prev_e)) != 0;
                std::vector<unsigned int> starts   = can_link ? std::vector<unsigned int>{prev_e} : lt.extruders;

                for (unsigned int start : starts) {
                    float       transition = (start == prev_e) ? 0.0f : ordering_volumes[prev_e][start];
                    const auto& tsp_res    = get_layer_tsp(lt.extruders, start, gray_safe);

                    for (unsigned int curr_e : lt.extruders) {
                        if (tsp_res[curr_e].cost == INF)
                            continue;
                        const ToolOrderingCost total = dp_prev[prev_e].with_flush(transition) + tsp_res[curr_e].planning_cost();
                        // Gray safety precedes flushing. Exact ties retain the
                        // brighter first start and existing path preference.
                        bool better = false;
                        if (total.less(dp_curr[curr_e])) {
                            better = true;
                        } else if (total.equivalent(dp_curr[curr_e])) {
                            if (first_layer_gray_safe && first_start_rank_prev[prev_e] != first_start_rank_curr[curr_e]) {
                                better = first_start_rank_prev[prev_e] < first_start_rank_curr[curr_e];
                            } else if (which_start[v][curr_e] != 0xFF) {
                                const auto& old_path = get_layer_tsp(lt.extruders, (unsigned int) which_start[v][curr_e], gray_safe)[curr_e].path;
                                const auto& new_path = tsp_res[curr_e].path;
                                for (size_t pi = 0; pi < std::min(old_path.size(), new_path.size()); ++pi) {
                                    if (new_path[pi] < old_path[pi]) { better = true; break; }
                                    if (new_path[pi] > old_path[pi]) break;
                                }
                                if (!better && new_path.size() < old_path.size())
                                    better = true;
                            } else {
                                better = true;
                            }
                        }
                        if (better) {
                            dp_curr[curr_e]         = total;
                            parent_ex[v][curr_e]    = (int8_t) prev_e;
                            which_start[v][curr_e]  = (uint8_t) start;
                            first_start_rank_curr[curr_e] = first_start_rank_prev[prev_e];
                        }
                    }
                }
            }
            std::swap(dp_prev, dp_curr);
            std::swap(first_start_rank_prev, first_start_rank_curr);
        }

        ToolOrderingCost min_total;
        int best_last = -1;
        for (unsigned int i = 0; i < num_ex; ++i) {
            if (dp_prev[i].less(min_total, first_layer_gray_safe ? 1e-4f : 0.f) ||
                (first_layer_gray_safe && best_last >= 0 && dp_prev[i].equivalent(min_total) &&
                 first_start_rank_prev[i] < first_start_rank_prev[best_last])) {
                min_total = dp_prev[i];
                best_last = (int) i;
            }
        }

        // Traceback: reconstruct paths by re-querying tsp_cache with which_start.
        if (best_last != -1) {
            int curr = best_last;
            for (int v = (int) L - 1; v >= 0; --v) {
                LayerTools&  lt    = m_layer_tools[valid_layers[v]];
                if (!custom_paths[v].empty()) {
                    lt.extruders = custom_paths[v];
                } else {
                    uint8_t      ws    = which_start[v][(unsigned int) curr];
                    unsigned int s_ex  = (ws != 0xFF) ? (unsigned int) ws : lt.extruders.front();
                    const auto&  tpath = get_layer_tsp(lt.extruders, s_ex, is_gray_safe_layer(valid_layers[v]))[(unsigned int) curr].path;
                    lt.extruders.assign(tpath.begin(), tpath.end());
                }
                // parent_ex stores int8_t; -1 (0xFF) means no parent (first layer).
                int8_t p = parent_ex[v][(unsigned int) curr];
                curr = (p == -1) ? -1 : (int)(unsigned int)(uint8_t) p;
            }
        }


    } else {
        using ToolOrderCacheKey = std::pair<std::vector<unsigned int>, std::optional<unsigned int>>;
        auto extruders_to_hash_key = [](const std::vector<unsigned int>& extruders,
                                        std::optional<unsigned int>      initial_extruder_id) -> ToolOrderCacheKey {
            std::vector<unsigned int> curr_set = extruders;
            std::sort(curr_set.begin(), curr_set.end());
            curr_set.erase(std::unique(curr_set.begin(), curr_set.end()), curr_set.end());
            return { std::move(curr_set), initial_extruder_id };
        };

        std::optional<unsigned int> current_extruder_id;
        for (int i = 0; i < m_layer_tools.size(); ++i) {
            LayerTools& lt = m_layer_tools[i];
            if (lt.extruders.empty())
                continue;

            std::vector<unsigned int> custom_path;
            if (get_custom_path(i, lt, custom_path,
                                lt.logical_filament_order_0based)) {
                lt.extruders = std::move(custom_path);
                const std::vector<unsigned int> execution_order =
                    expand_mixed_component_blocks(
                        lt.extruders, lt.logical_filament_order_0based,
                        ordering_mixed_groups[size_t(i)]);
                current_extruder_id = execution_order.empty() ?
                    lt.extruders.back() : execution_order.back();
                continue;
            }

            // The algorithm complexity is O(n2*2^n)
            if (i != valid_layers.front()) {
                auto hash_key = extruders_to_hash_key(lt.extruders, current_extruder_id);
                auto iter     = m_tool_order_cache.find(hash_key);
                if (iter == m_tool_order_cache.end()) {
                    lt.extruders = get_extruders_order(wipe_volumes, lt.extruders, current_extruder_id);
                    std::vector<uint8_t> hash_val;
                    hash_val.reserve(lt.extruders.size());
                    for (auto item : lt.extruders)
                        hash_val.emplace_back(static_cast<uint8_t>(item));
                    m_tool_order_cache[hash_key] = hash_val;
                } else {
                    std::vector<unsigned int> extruder_order;
                    extruder_order.reserve(iter->second.size());
                    for (auto item : iter->second)
                        extruder_order.emplace_back(static_cast<unsigned int>(item));
                    lt.extruders = std::move(extruder_order);
                }
            }
            lt.logical_filament_order_0based = logical_mixed_block_order(
                lt.extruders, lt.raw_mixed_filament_ids_0based,
                lt.mixed_slot_order_anchor_0based);
            const std::vector<unsigned int> execution_order =
                expand_mixed_component_blocks(
                    lt.extruders, lt.logical_filament_order_0based,
                    ordering_mixed_groups[size_t(i)]);
            current_extruder_id = execution_order.empty() ?
                lt.extruders.back() : execution_order.back();
        }
    }

    // Automatic ordering works on physical representatives. Reconstruct its
    // logical view with the same helper used by candidate projection.
    for (LayerTools &lt : m_layer_tools) {
        if (!lt.logical_filament_order_0based.empty() || lt.extruders.empty())
            continue;
        lt.logical_filament_order_0based = logical_mixed_block_order(
            lt.extruders, lt.raw_mixed_filament_ids_0based,
            lt.mixed_slot_order_anchor_0based);
    }
}

// Layers are marked for infinite skirt aka draft shield. Not all the layers have to be printed.
void ToolOrdering::mark_skirt_layers(const PrintConfig &config, coordf_t max_layer_height)
{
    if (m_layer_tools.empty())
        return;

    if (m_layer_tools.front().extruders.empty()) {
        // Empty first layer, no skirt will be printed.
        //FIXME throw an exception?
        return;
    }

    size_t i = 0;
    for (;;) {
        m_layer_tools[i].has_skirt = true;
        size_t j = i + 1;
        for (; j < m_layer_tools.size() && ! m_layer_tools[j].has_object; ++ j);
        // i and j are two successive layers printing an object.
        if (j == m_layer_tools.size())
            // Don't print skirt above the last object layer.
            break;
        // Mark some printing intermediate layers as having skirt.
        double last_z = m_layer_tools[i].print_z;
        for (size_t k = i + 1; k < j; ++ k) {
            if (m_layer_tools[k + 1].print_z - last_z > max_layer_height + EPSILON) {
                // Layer k is the last one not violating the maximum layer height.
                // Don't extrude skirt on empty layers.
                while (m_layer_tools[k].extruders.empty())
                    -- k;
                if (m_layer_tools[k].has_skirt) {
                    // Skirt cannot be generated due to empty layers, there would be a missing layer in the skirt.
                    //FIXME throw an exception?
                    break;
                }
                m_layer_tools[k].has_skirt = true;
                last_z = m_layer_tools[k].print_z;
            }
        }
        i = j;
    }
}

// Assign a pointer to a custom G-code to the respective ToolOrdering::LayerTools.
// Ignore color changes, which are performed on a layer and for such an extruder, that the extruder will not be printing above that layer.
// If multiple events are planned over a span of a single layer, use the last one.

// BBS: replace model custom gcode with current plate custom gcode
static CustomGCode::Info custom_gcode_per_print_z;
void ToolOrdering::assign_custom_gcodes(const Print &print)
{
	// Only valid for non-sequential print.
	assert(print.config().print_sequence == PrintSequence::ByLayer);

    custom_gcode_per_print_z = print.model().get_curr_plate_custom_gcodes();
	if (custom_gcode_per_print_z.gcodes.empty())
		return;

    // BBS
	auto 						num_filaments = unsigned(print.config().filament_diameter.size());
	CustomGCode::Mode 			mode          =
		(num_filaments == 1) ? CustomGCode::SingleExtruder :
		print.object_runtime_extruders().size() == 1 ? CustomGCode::MultiAsSingle : CustomGCode::MultiExtruder;
    CustomGCode::Mode           model_mode    = print.model().get_curr_plate_custom_gcodes().mode;
	std::vector<unsigned char> 	extruder_printing_above(num_filaments, false);
	auto 						custom_gcode_it = custom_gcode_per_print_z.gcodes.rbegin();
	// Tool changes and color changes will be ignored, if the model's tool/color changes were entered in mm mode and the print is in non mm mode
	// or vice versa.
	bool 						ignore_tool_and_color_changes = (mode == CustomGCode::MultiExtruder) != (model_mode == CustomGCode::MultiExtruder);
	// If printing on a single extruder machine, make the tool changes trigger color change (M600) events.
	bool 						tool_changes_as_color_changes = mode == CustomGCode::SingleExtruder && model_mode == CustomGCode::MultiAsSingle;

	// From the last layer to the first one:
	for (auto it_lt = m_layer_tools.rbegin(); it_lt != m_layer_tools.rend(); ++ it_lt) {
		LayerTools &lt = *it_lt;
        // LayerTools must be fully executable here: both FullSpectrum and
        // Texture runtime IDs were resolved before custom G-code assignment.
        for (const unsigned int physical_extruder : lt.extruders) {
            assert(physical_extruder < num_filaments);
            if (physical_extruder >= num_filaments)
                throw SlicingError("A virtual filament ID leaked into custom G-code tool tracking.");
            extruder_printing_above[physical_extruder] = true;
        }
		// Skip all custom G-codes above this layer and skip all extruder switches.
		for (; custom_gcode_it != custom_gcode_per_print_z.gcodes.rend() && (custom_gcode_it->print_z > lt.print_z + EPSILON || custom_gcode_it->type == CustomGCode::ToolChange); ++ custom_gcode_it);
		if (custom_gcode_it == custom_gcode_per_print_z.gcodes.rend())
			// Custom G-codes were processed.
			break;
		// Some custom G-code is configured for this layer or a layer below.
		const CustomGCode::Item &custom_gcode = *custom_gcode_it;
		// print_z of the layer below the current layer.
		coordf_t print_z_below = 0.;
		if (auto it_lt_below = it_lt; ++ it_lt_below != m_layer_tools.rend())
			print_z_below = it_lt_below->print_z;
		if (custom_gcode.print_z > print_z_below + 0.5 * EPSILON) {
			// The custom G-code applies to the current layer.
			bool color_change = custom_gcode.type == CustomGCode::ColorChange;
			bool tool_change  = custom_gcode.type == CustomGCode::ToolChange;
			bool pause_or_custom_gcode = ! color_change && ! tool_change;
			bool apply_color_change = ! ignore_tool_and_color_changes &&
				// If it is color change, it will actually be useful as the exturder above will print.
                // BBS
				(color_change ? 
					mode == CustomGCode::SingleExtruder || 
						(custom_gcode.extruder > 0 && custom_gcode.extruder <= int(num_filaments) &&
                         extruder_printing_above[unsigned(custom_gcode.extruder - 1)]) :
				 	tool_change && tool_changes_as_color_changes);
			if (pause_or_custom_gcode || apply_color_change)
        		lt.custom_gcode = &custom_gcode;
			// Consume that custom G-code event.
			++ custom_gcode_it;
		}
	}
}

const LayerTools& ToolOrdering::tools_for_layer(coordf_t print_z) const
{
    auto it_layer_tools = std::lower_bound(m_layer_tools.begin(), m_layer_tools.end(), LayerTools(print_z - EPSILON));
    assert(it_layer_tools != m_layer_tools.end());
    coordf_t dist_min = std::abs(it_layer_tools->print_z - print_z);
    for (++ it_layer_tools; it_layer_tools != m_layer_tools.end(); ++ it_layer_tools) {
        coordf_t d = std::abs(it_layer_tools->print_z - print_z);
        if (d >= dist_min)
            break;
        dist_min = d;
    }
    -- it_layer_tools;
    assert(dist_min < EPSILON);
    return *it_layer_tools;
}

// This function is called from Print::mark_wiping_extrusions and sets extruder this entity should be printed with (-1 .. as usual)
void WipingExtrusions::set_extruder_override(const ExtrusionEntity* entity, const PrintObject* object, size_t copy_id, int extruder, size_t num_of_copies)
{
    something_overridden = true;

    auto entity_map_it = (entity_map.emplace(std::make_tuple(entity, object), ExtruderPerCopy())).first; // (add and) return iterator
    ExtruderPerCopy& copies_vector = entity_map_it->second;
    copies_vector.resize(num_of_copies, -1);

    if (copies_vector[copy_id] != -1)
        std::cout << "ERROR: Entity extruder overriden multiple times!!!\n";    // A debugging message - this must never happen.

    copies_vector[copy_id] = extruder;
}

// BBS


bool WipingExtrusions::is_skeleton_flush_target(const PrintObject* object, unsigned int copy, unsigned int old_extruder, unsigned int new_extruder) const
{
    return skeleton_flush_targets.find(std::make_tuple(object, copy, old_extruder, new_extruder)) != skeleton_flush_targets.end();
}

bool WipingExtrusions::is_skeleton_flush_entity_target(const ExtrusionEntity* entity, const PrintObject* object,
                                                       unsigned int copy, unsigned int old_extruder,
                                                       unsigned int new_extruder) const
{
    return skeleton_flush_entity_targets.find(std::make_tuple(entity, object, copy, old_extruder, new_extruder)) !=
           skeleton_flush_entity_targets.end();
}

void WipingExtrusions::set_support_extruder_override(const PrintObject* object, size_t copy_id, int extruder, size_t num_of_copies)
{
    something_overridden = true;
    support_map.emplace(object, extruder);
}

void WipingExtrusions::set_support_interface_extruder_override(const PrintObject* object, size_t copy_id, int extruder, size_t num_of_copies)
{
    something_overridden = true;
    support_intf_map.emplace(object, extruder);
}

// Finds first non-soluble extruder on the layer
int WipingExtrusions::first_nonsoluble_extruder_on_layer(const PrintConfig& print_config) const
{
    const LayerTools& lt = *m_layer_tools;
    for (auto extruders_it = lt.extruders.begin(); extruders_it != lt.extruders.end(); ++extruders_it)
        if (!print_config.filament_soluble.get_at(*extruders_it) && !print_config.filament_is_support.get_at(*extruders_it))
            return (*extruders_it);

    return (-1);
}

// Finds last non-soluble extruder on the layer
int WipingExtrusions::last_nonsoluble_extruder_on_layer(const PrintConfig& print_config) const
{
    const LayerTools& lt = *m_layer_tools;
    for (auto extruders_it = lt.extruders.rbegin(); extruders_it != lt.extruders.rend(); ++extruders_it)
        if (!print_config.filament_soluble.get_at(*extruders_it) && !print_config.filament_is_support.get_at(*extruders_it))
            return (*extruders_it);

    return (-1);
}

// Decides whether this entity could be overridden
bool WipingExtrusions::is_overriddable(const ExtrusionEntityCollection& eec, const PrintConfig& print_config, const PrintObject& object, const PrintRegion& region) const
{
    if (!legacy_wiping_extrusions_enabled(*object.print()))
        return false;
    // Only explicitly enabled sparse infill may replace its mapped component
    // through the ordinary wiping overrides. Keep mapped surfaces protected.
    if (eec.texture_mapping_extruder_override >= 0 &&
        (!object.config().flush_into_infill.value || eec.role() != erInternalInfill))
        return false;

    // FullSpectrum paths must retain their virtual slot until sublayer/DRR
    // emission. If marked overridable here, collect_extruders() can omit that
    // slot and the geometry will never enter mixed replay.
    const unsigned int eec_extruder = m_layer_tools->extruder(eec, region);
    if (m_layer_tools->is_mixed_slot(eec_extruder))
        return false;

    if (print_config.filament_soluble.get_at(eec_extruder))
        return false;

    if (object.config().flush_into_objects)
        return true;

    if (can_flush_into_skeleton(eec, print_config, object))
        return true;

    if (!print_config.enable_prime_tower.value || !object.config().flush_into_infill || eec.role() != erInternalInfill)
        return false;

    return true;
}
bool WipingExtrusions::is_obj_overriddable(const ExtrusionEntityCollection &eec,
                                            const PrintObject               &object,
                                            const PrintRegion               &region) const
{
    if (!legacy_wiping_extrusions_enabled(*object.print()))
        return false;
    if (eec.texture_mapping_extruder_override >= 0 &&
        (!object.config().flush_into_infill.value || eec.role() != erInternalInfill))
        return false;

    // ByObject collection has no PrintConfig pointer, but it still has enough
    // region context to protect a FullSpectrum virtual slot from flush rewriting.
    const unsigned int eec_extruder = m_layer_tools->extruder(eec, region);
    if (m_layer_tools->is_mixed_slot(eec_extruder))
        return false;

    if (object.config().flush_into_objects)
        return true;

    if (can_flush_into_skeleton(eec, object.print()->config(), object))
        return true;

    if (object.print()->config().enable_prime_tower.value && object.config().flush_into_infill && eec.role() == erInternalInfill)
        return true;

    return false;
}

// BBS
bool WipingExtrusions::is_support_overriddable(const ExtrusionRole role, const PrintObject& object) const
{
    if (!legacy_wiping_extrusions_enabled(*object.print()))
        return false;
    // Support purging is independent of native no-tower planning. Its toggle
    // must not introduce support overrides or change the no-tower tool order.
    if (!object.config().flush_into_support || no_wipe_tower_no_purge_mode_enabled(*object.print()))
        return false;

    if (role == erMixed) {
        return object.config().support_filament == 0 || object.config().support_interface_filament == 0;
    }
    else if (role == erSupportMaterial || role == erSupportTransition) {
        return object.config().support_filament == 0;
    }
    else if (role == erSupportMaterialInterface) {
        return object.config().support_interface_filament == 0;
    }

    return false;
}

// Following function iterates through all extrusions on the layer, remembers those that could be used for wiping after toolchange
// and returns volume that is left to be wiped on the wipe tower.
float WipingExtrusions::mark_wiping_extrusions(const Print& print, unsigned int old_extruder, unsigned int new_extruder, float volume_to_wipe,
                                               float skeleton_volume_to_wipe, bool skeleton_only, bool solid_skeleton_target_old,
                                               bool solid_skeleton_entry_prime, bool require_full_skeleton_wipe,
                                               bool allow_global_skeleton_wipe)
{
    if (!legacy_wiping_extrusions_enabled(print))
        return volume_to_wipe;
    const LayerTools& lt = *m_layer_tools;
    float skeleton_volume_left = skeleton_volume_to_wipe < 0.f ? volume_to_wipe : std::min(volume_to_wipe, std::max(0.f, skeleton_volume_to_wipe));
    const float initial_skeleton_volume = skeleton_volume_left;
    const bool force_solid_skeleton = skeleton_only && print.prime_volume_uses_solid_skeleton(new_extruder);
    const bool global_skeleton_wipe = skeleton_only && allow_global_skeleton_wipe && !force_solid_skeleton;
    // Split trajectories and float region budgets may differ by a few thousandths
    // of a cubic millimeter. Treat that numerical residue as fully covered.
    const float min_infill_volume = global_skeleton_wipe ? 0.01f : 0.f;
    const bool use_skeleton_wipe_line_width = ScopedToolQueries::use_skeleton_width(print, skeleton_only, global_skeleton_wipe);
    const unsigned int skeleton_wipe_extruder = solid_skeleton_entry_prime ? new_extruder : old_extruder;
    FillTower::LayerFilamentWipePackingTransitionRegionVolumes global_skeleton_wipe_region_left;
    if (global_skeleton_wipe) {
        const auto* planned_region_volumes = print.layer_filament_wipe_packing_transition_region_volumes(
            lt.print_z, old_extruder, new_extruder);
        if (planned_region_volumes == nullptr || planned_region_volumes->empty())
            return std::max(0.f, volume_to_wipe);
        global_skeleton_wipe_region_left = *planned_region_volumes;
    }
    auto planned_region_volume_left = [](const std::map<unsigned int, float>& plate_volumes) {
        float volume = 0.f;
        for (const auto& plate_volume : plate_volumes)
            volume += std::max(0.f, plate_volume.second);
        return volume;
    };
    auto skeleton_wipe_line_width_for_region = [&](const PrintRegion& region) {
        return use_skeleton_wipe_line_width ? skeleton_wipe_line_width(print, region, skeleton_wipe_extruder) : 0.f;
    };

    const size_t num_physical = print.config().filament_diameter.values.size();
    assert(size_t(old_extruder) < num_physical && size_t(new_extruder) < num_physical);
    if (size_t(old_extruder) >= num_physical || size_t(new_extruder) >= num_physical)
        throw SlicingError("A virtual filament ID leaked into wiping extrusion selection.");

    if ((!this->something_overridable && !force_solid_skeleton && !global_skeleton_wipe) || volume_to_wipe <= 0. || print.config().filament_soluble.get_at(old_extruder) || print.config().filament_soluble.get_at(new_extruder))
        return std::max(0.f, volume_to_wipe); // Soluble filament cannot be wiped in a random infill, neither the filament after it

    // BBS
    if (print.config().filament_is_support.get_at(old_extruder) || print.config().filament_is_support.get_at(new_extruder))
        return std::max(0.f, volume_to_wipe); // Support filament cannot be used to print support, infill, wipe_tower, etc.
    // we will sort objects so that dedicated for wiping are at the beginning:
    ConstPrintObjectPtrs object_list = print.objects().vector();
    // BBS: fix the exception caused by not fixed order between different objects
    std::sort(object_list.begin(), object_list.end(), [](const PrintObject* a, const PrintObject* b) {
        if (a->config().flush_into_objects != b->config().flush_into_objects) {
            return a->config().flush_into_objects.getBool();
        }
        else {
            return a->id() < b->id();
        }
    });

    auto skeleton_instances_in_print_order = [&]() {
        std::vector<const PrintInstance*> instances;
        if (print.config().print_sequence == PrintSequence::ByLayer && print.config().print_order == PrintOrder::Default) {
            if (print.config().enable_prime_tower.value && ScopedToolQueries::multiple_tools(print)) {
                ConstPrintObjectPtrs skeleton_objects = print.objects().vector();
                const int plate_idx = print.get_plate_index();
                Point wt_pos(print.config().wipe_tower_x.get_at(plate_idx), print.config().wipe_tower_y.get_at(plate_idx));
                instances = chain_print_object_instances(skeleton_objects, &wt_pos);
                std::reverse(instances.begin(), instances.end());
            } else {
                instances = chain_print_object_instances(print);
            }
        } else {
            for (const PrintObject* object : print.objects())
                for (const PrintInstance& instance : object->instances())
                    instances.emplace_back(&instance);
        }
        return instances;
    };
    std::optional<std::vector<const PrintInstance*>> skeleton_instance_order;
    auto get_skeleton_instance_order = [&]() -> const std::vector<const PrintInstance*>& {
        if (!skeleton_instance_order) {
            // Ordinary support/infill flushing must not inventory every path just
            // to build an unused skeleton order. Mirror the consumers' object
            // eligibility checks before invoking the existing ordering algorithm.
            const bool has_skeleton_object_on_layer = std::any_of(
                object_list.begin(), object_list.end(), [&](const PrintObject* object) {
                    return (object->config().flush_into_skeleton.value || force_solid_skeleton || global_skeleton_wipe) &&
                           !object->instances().empty() &&
                           object->get_layer_at_printz(lt.print_z, EPSILON) != nullptr;
                });
            if (has_skeleton_object_on_layer)
                skeleton_instance_order.emplace(skeleton_instances_in_print_order());
            else
                skeleton_instance_order.emplace();
        }
        // Keep the full original order: objects skipped by the consumers may
        // still affect nearest-neighbour ordering. Reuse only within this call.
        return *skeleton_instance_order;
    };

    auto markable_skeleton_flush_volume = [&]() {
        float candidate_volume = 0.f;
        float simulated_volume_left = skeleton_volume_left;
        FillTower::LayerFilamentWipePackingTransitionRegionVolumes simulated_region_left = global_skeleton_wipe_region_left;
        if (simulated_volume_left <= min_infill_volume)
            return candidate_volume;

        for (const PrintInstance* instance : get_skeleton_instance_order()) {
            const PrintObject* object = instance->print_object;
            if (!object->config().flush_into_skeleton.value && !force_solid_skeleton && !global_skeleton_wipe)
                continue;

            const Layer* this_layer = object->get_layer_at_printz(lt.print_z, EPSILON);
            if (this_layer == nullptr)
                continue;

            const size_t num_of_copies = object->instances().size();
            const unsigned int copy = static_cast<unsigned int>(instance - object->instances().data());
            if (copy >= num_of_copies)
                continue;

            for (const LayerRegion* layerm : this_layer->regions()) {
                std::map<unsigned int, float>* plate_left_by_extruder = nullptr;
                if (global_skeleton_wipe) {
                    auto region_left_it = simulated_region_left.find(layerm);
                    if (region_left_it == simulated_region_left.end() ||
                        planned_region_volume_left(region_left_it->second) <= min_infill_volume)
                        continue;
                    plate_left_by_extruder = &region_left_it->second;
                }
                const auto& region = layerm->region();
                const ExtrusionEntityCollection& fills = layerm->fills;
                ExtrusionEntitiesPtr ordered_fills = fills.entities;
                for (const ExtrusionEntity* entity : ordered_fills) {
                    const auto* fill = dynamic_cast<const ExtrusionEntityCollection*>(entity);
                    const bool can_use_global_skeleton = global_skeleton_wipe &&
                        is_layer_filament_wipe_packing_skeleton(fill);
                    if (fill == nullptr ||
                        (!can_use_global_skeleton && !can_flush_into_skeleton(*fill, print.config(), *object) &&
                         !(force_solid_skeleton && fill->role() == erInternalInfill)))
                        continue;

                    const unsigned int target_extruder = force_solid_skeleton ?
                                                             (solid_skeleton_target_old ? old_extruder : new_extruder) :
                                                             old_extruder;
                    const unsigned int fill_extruder = lt.extruder(*fill, region);
                    if ((!global_skeleton_wipe && fill_extruder != target_extruder) || is_entity_overridden(fill, object, copy))
                        continue;
                    float plate_volume_left = simulated_volume_left;
                    if (global_skeleton_wipe) {
                        auto plate_left_it = plate_left_by_extruder->find(fill_extruder);
                        if (plate_left_it == plate_left_by_extruder->end() || plate_left_it->second <= min_infill_volume)
                            continue;
                        plate_volume_left = plate_left_it->second;
                    }

                    const float wipe_line_width = skeleton_wipe_line_width_for_region(region);
                    const float consumed_volume = float(skeleton_wipe_volume(*fill, wipe_line_width));
                    const float candidate_limit = std::min(simulated_volume_left, plate_volume_left);
                    if (candidate_limit <= min_infill_volume)
                        continue;

                    float usable_volume = 0.f;
                    if (!force_solid_skeleton)
                        usable_volume = std::min(consumed_volume, candidate_limit);
                    else
                        usable_volume = consumed_volume;

                    candidate_volume += usable_volume;
                    simulated_volume_left -= usable_volume;
                    if (global_skeleton_wipe)
                        (*plate_left_by_extruder)[fill_extruder] = std::max(0.f, (*plate_left_by_extruder)[fill_extruder] - usable_volume);
                    if (simulated_volume_left <= min_infill_volume)
                        return candidate_volume;
                }
            }
        }

        return candidate_volume;
    };

    if (require_full_skeleton_wipe && skeleton_only &&
        markable_skeleton_flush_volume() + min_infill_volume < skeleton_volume_left)
        return std::max(0.f, volume_to_wipe);
    auto try_mark_skeleton_flush = [&](ExtrusionEntityCollection& fills, size_t fill_idx, const PrintObject* object,
                                        unsigned int copy, const LayerRegion& layer_region, size_t num_of_copies) -> bool {
        if (fill_idx >= fills.entities.size())
            return false;

        auto* fill = dynamic_cast<const ExtrusionEntityCollection*>(fills.entities[fill_idx]);
        const bool can_use_global_skeleton = global_skeleton_wipe &&
                        is_layer_filament_wipe_packing_skeleton(fill);
        if (fill == nullptr ||
            (!can_use_global_skeleton && !can_flush_into_skeleton(*fill, print.config(), *object) &&
             !(force_solid_skeleton && fill->role() == erInternalInfill)))
            return false;
        if (is_entity_overridden(fill, object, copy))
            return false;

        if (skeleton_volume_left <= min_infill_volume)
            return false;
        const PrintRegion& region = layer_region.region();
        const unsigned int fill_extruder = lt.extruder(*fill, region);
        float region_volume_left = skeleton_volume_left;
        if (global_skeleton_wipe) {
            auto region_left_it = global_skeleton_wipe_region_left.find(&layer_region);
            if (region_left_it == global_skeleton_wipe_region_left.end())
                return false;
            auto plate_left_it = region_left_it->second.find(fill_extruder);
            if (plate_left_it == region_left_it->second.end() || plate_left_it->second <= min_infill_volume)
                return false;
            region_volume_left = plate_left_it->second;
        }
        const float volume_limit = std::min(skeleton_volume_left, region_volume_left);
        if (volume_limit <= min_infill_volume)
            return false;
        // Legacy "flush into skeleton" consumes the current/old color's own infill.
        // The independent solid-skeleton prime normally uses the incoming color's
        // skeleton. First-layer protection is the one exception: the incoming first
        // layer must remain unscarred, so the current color's second-layer skeleton
        // is used as the physical wipe path, but it is still printed after the
        // explicit old->new toolchange.
        const unsigned int target_extruder = force_solid_skeleton ?
                                                 (solid_skeleton_target_old ? old_extruder : new_extruder) :
                                                 old_extruder;
        if (!global_skeleton_wipe && fill_extruder != target_extruder)
            return false;
        const float wipe_line_width = skeleton_wipe_line_width_for_region(region);
        float consumed_volume = float(skeleton_wipe_volume(*fill, wipe_line_width));
        ExtrusionEntityCollection* wipe_fill = nullptr;
        // The independent solid skeleton was already sized geometrically from prime volume.
        // Keep its generated path collection indivisible so discretization cannot leave
        // a few model-color lines outside the post-toolchange skeleton.
        if (!force_solid_skeleton &&
            !split_skeleton_collection_for_wipe(fills, fill_idx, volume_limit, wipe_fill, consumed_volume,
                                                wipe_line_width))
            return false;
        if (wipe_fill != nullptr) {
            consumed_volume = float(skeleton_wipe_volume(*wipe_fill, wipe_line_width));
            fill = wipe_fill;
        }

        skeleton_volume_left -= consumed_volume;
        if (global_skeleton_wipe)
            global_skeleton_wipe_region_left[&layer_region][fill_extruder] =
                std::max(0.f, global_skeleton_wipe_region_left[&layer_region][fill_extruder] - consumed_volume);
        // A no-tower shared skeleton is emitted after the old-to-new toolchange,
        // so it must belong to the incoming extruder's G-code batch.
        const unsigned int override_extruder = solid_skeleton_entry_prime || global_skeleton_wipe ?
                                                   new_extruder : old_extruder;
        set_extruder_override(fill, object, copy, int(override_extruder), num_of_copies);
        skeleton_flush_targets.emplace(object, copy, old_extruder, new_extruder);
        auto register_skeleton_target = [&](auto&& self, const ExtrusionEntity* entity) -> void {
            skeleton_flush_entity_targets.emplace(entity, object, copy, old_extruder, new_extruder);
            if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(entity); collection != nullptr)
                for (const ExtrusionEntity* child : collection->entities)
                    self(self, child);
        };
        register_skeleton_target(register_skeleton_target, fill);
        skeleton_flush_volume_map[std::make_pair(old_extruder, new_extruder)] += consumed_volume;
        return true;
    };

    // Use as much of the available skeleton trajectory as the purge volume requires.
    // Mark skeletons in print order so GCode can defer them until all clean exterior
    // features of the current color are finished.
    auto mark_color_batch_skeleton_flush = [&]() {
        if (skeleton_volume_left <= min_infill_volume)
            return;

        for (const PrintInstance* instance : get_skeleton_instance_order()) {
            const PrintObject* object = instance->print_object;
            if (!object->config().flush_into_skeleton.value && !force_solid_skeleton && !global_skeleton_wipe)
                continue;

            const Layer* this_layer = object->get_layer_at_printz(lt.print_z, EPSILON);
            if (this_layer == nullptr)
                continue;

            const size_t num_of_copies = object->instances().size();
            const unsigned int copy = static_cast<unsigned int>(instance - object->instances().data());
            if (copy >= num_of_copies)
                continue;

            for (const LayerRegion* layerm : this_layer->regions()) {
                const auto& region = layerm->region();
                ExtrusionEntityCollection& fills = const_cast<ExtrusionEntityCollection&>(layerm->fills);
                for (size_t fill_idx = 0; fill_idx < fills.entities.size(); ++fill_idx) {
                    try_mark_skeleton_flush(fills, fill_idx, object, copy, *layerm, num_of_copies);
                    if (skeleton_volume_left <= min_infill_volume)
                        break;
                }
                if (skeleton_volume_left <= min_infill_volume)
                    break;
            }
        }
    };

    mark_color_batch_skeleton_flush();
    if (skeleton_only && skeleton_volume_left <= min_infill_volume)
        return std::max(0.f, volume_to_wipe - (initial_skeleton_volume - std::max(0.f, skeleton_volume_left)));
    // We will now iterate through
    //  - first the dedicated objects to mark perimeters or infills (depending on infill_first)
    //  - second through the dedicated ones again to mark infills or perimeters (depending on infill_first)
    //  - then all the others to mark infills (in case that !infill_first, we must also check that the perimeter is finished already
    // this is controlled by the following variable:
    bool perimeters_done = false;

    for (int i=0 ; i<(int)object_list.size() + (perimeters_done ? 0 : 1); ++i) {
        if (!perimeters_done && (i==(int)object_list.size() || !object_list[i]->config().flush_into_objects)) { // we passed the last dedicated object in list
            perimeters_done = true;
            i=-1;   // let's go from the start again
            continue;
        }

        const PrintObject* object = object_list[i];

        // Finds this layer:
        const Layer* this_layer = object->get_layer_at_printz(lt.print_z, EPSILON);
        if (this_layer == nullptr)
        	continue;

        size_t num_of_copies = object->instances().size();

        // iterate through copies (aka PrintObject instances) first, so that we mark neighbouring infills to minimize travel moves
        for (unsigned int copy = 0; copy < num_of_copies; ++copy) {
            for (const LayerRegion *layerm : this_layer->regions()) {
                const auto &region = layerm->region();

                if (!object->config().flush_into_infill && !object->config().flush_into_objects && !object->config().flush_into_support
                    && !object->config().flush_into_skeleton && !print.config().multicolor_method.value)
                    continue;
                bool wipe_into_infill_only = print.config().enable_prime_tower.value &&
                    !object->config().flush_into_objects && object->config().flush_into_infill;
                bool is_infill_first = region.config().is_infill_first;
                if (is_infill_first != perimeters_done || wipe_into_infill_only) {
                    ExtrusionEntityCollection& fills = const_cast<ExtrusionEntityCollection&>(layerm->fills);
                    for (size_t fill_idx = 0; fill_idx < fills.entities.size(); ++fill_idx) { // iterate through all infill Collections
                        auto* fill = dynamic_cast<const ExtrusionEntityCollection*>(fills.entities[fill_idx]);
                        if (fill == nullptr)
                            continue;

                        const bool packing_skeleton = global_skeleton_wipe &&
                            is_layer_filament_wipe_packing_skeleton(fill);
                        if (!packing_skeleton && !is_overriddable(*fill, print.config(), *object, region))
                            continue;

                        if (wipe_into_infill_only && ! is_infill_first)
                            // In this case we must check that the original extruder is used on this layer before the one we are overridding
                            // (and all perimeters will be finished before the infill is printed):
                        {
                            const std::vector<unsigned int> inner_walls = layerm->perimeters.texture_mapping_extruder_override >= 0 ?
                                std::vector<unsigned int>{scheduled_wall_extruder_0based(lt, *layerm)} :
                                lt.inner_wall_filaments(region);
                            const bool all_inner_before = std::all_of(inner_walls.begin(), inner_walls.end(),
                                [&lt, new_extruder](unsigned int wall) { return lt.is_extruder_order(wall, new_extruder); });
                            if (!lt.is_extruder_order(scheduled_wall_extruder_0based(lt, *layerm), new_extruder) || !all_inner_before)
                                continue;
                        }

                        if ((!is_entity_overridden(fill, object, copy) && fill->total_volume() > min_infill_volume))
                        {     // this infill will be used to wipe this extruder
                            const bool flush_into_skeleton = can_flush_into_skeleton(*fill, print.config(), *object);
                            if (skeleton_only && !flush_into_skeleton && !packing_skeleton)
                                continue;

                            if (flush_into_skeleton || packing_skeleton) {
                                if (!try_mark_skeleton_flush(fills, fill_idx, object, copy, *layerm, num_of_copies))
                                    continue;
                            } else {
                                float consumed_volume = float(fill->total_volume());
                                set_extruder_override(fill, object, copy, new_extruder, num_of_copies);
                                if ((volume_to_wipe -= consumed_volume) <= 0.f) {
                                    // More material was purged already than asked for.
                                    return 0.f;
                                }
                            }
                        }
                    }
                }

                // Now the same for perimeters - see comments above for explanation:
                if (!skeleton_only && object->config().flush_into_objects && is_infill_first == perimeters_done)
                {
                    for (const ExtrusionEntity* ee : layerm->perimeters.entities) {
                        auto* fill = dynamic_cast<const ExtrusionEntityCollection*>(ee);
                        if (is_overriddable(*fill, print.config(), *object, region) && !is_entity_overridden(fill, object, copy) && fill->total_volume() > min_infill_volume) {
                            set_extruder_override(fill, object, copy, new_extruder, num_of_copies);
                            if ((volume_to_wipe -= float(fill->total_volume())) <= 0.f)
                            	// More material was purged already than asked for.
	                            return 0.f;
                        }
                    }
                }
            }

            // BBS
            if (!skeleton_only && object->config().flush_into_support &&
                !no_wipe_tower_no_purge_mode_enabled(print)) {
                auto& object_config = object->config();
                const SupportLayer* this_support_layer = object->get_support_layer_at_printz(lt.print_z, EPSILON);

                do {
                    if (this_support_layer == nullptr)
                        break;

                    const bool support_overriddable = object_config.support_filament == 0;
                    const bool support_intf_overriddable = object_config.support_interface_filament == 0;
                    if (!support_overriddable && !support_intf_overriddable)
                        break;

                    bool transition_uses_fixed_interface = false;
                    if (object_config.support_interface_not_for_body.value &&
                        !support_intf_overriddable) {
                        const std::vector<unsigned int> interface_tools =
                            object->print()->physical_support_extruders_for_runtime(
                                static_cast<unsigned int>(object_config.support_interface_filament.value),
                                object->object_extruders());
                        transition_uses_fixed_interface =
                            std::find(interface_tools.begin(), interface_tools.end(), new_extruder) != interface_tools.end() ||
                            std::find(interface_tools.begin(), interface_tools.end(), old_extruder) != interface_tools.end();
                    }

                    auto &entities = this_support_layer->support_fills.entities;
                    if (support_overriddable && !is_support_overridden(object) &&
                        !transition_uses_fixed_interface) {
                        set_support_extruder_override(object, copy, new_extruder, num_of_copies);
                        for (const ExtrusionEntity* ee : entities) {
                            if (ee->role() == erSupportMaterial || ee->role() == erSupportTransition)
                                volume_to_wipe -= ee->total_volume();

                            if (volume_to_wipe <= 0.f)
                                return 0.f;
                        }
                    }

                    if (support_intf_overriddable && !is_support_interface_overridden(object)) {
                        set_support_interface_extruder_override(object, copy, new_extruder, num_of_copies);
                        for (const ExtrusionEntity* ee : entities) {
                            if (ee->role() == erSupportMaterialInterface)
                                volume_to_wipe -= ee->total_volume();

                            if (volume_to_wipe <= 0.f)
                                return 0.f;
                        }
                    }
                } while (0);
            }
        }
    }
    if (skeleton_only)
        return std::max(0.f, volume_to_wipe - (initial_skeleton_volume - std::max(0.f, skeleton_volume_left)));
	// Some purge remains to be done on the Wipe Tower.
    assert(volume_to_wipe > 0.);
    return volume_to_wipe;
}



// Called after all toolchanges on a layer were mark_infill_overridden. There might still be overridable entities,
// that were not actually overridden. If they are part of a dedicated object, printing them with the extruder
// they were initially assigned to might mean violating the perimeter-infill order. We will therefore go through
// them again and make sure we override it.
void WipingExtrusions::ensure_perimeters_infills_order(const Print& print)
{
    if (!legacy_wiping_extrusions_enabled(print))
        return;
	if (! this->something_overridable)
		return;

    const LayerTools& lt = *m_layer_tools;
    unsigned int first_nonsoluble_extruder = first_nonsoluble_extruder_on_layer(print.config());
    unsigned int last_nonsoluble_extruder = last_nonsoluble_extruder_on_layer(print.config());

    for (const PrintObject* object : print.objects()) {
        // Finds this layer:
        const Layer* this_layer = object->get_layer_at_printz(lt.print_z, EPSILON);
        if (this_layer == nullptr)
        	continue;
        size_t num_of_copies = object->instances().size();

        for (size_t copy = 0; copy < num_of_copies; ++copy) {    // iterate through copies first, so that we mark neighbouring infills to minimize travel moves
            for (const LayerRegion *layerm : this_layer->regions()) {
                const auto &region = layerm->region();
                //BBS
                if (!object->config().flush_into_infill && !object->config().flush_into_objects
                    && !object->config().flush_into_skeleton && !print.config().multicolor_method.value)
                    continue;

                bool is_infill_first = region.config().is_infill_first;
                for (const ExtrusionEntity* ee : layerm->fills.entities) {                      // iterate through all infill Collections
                    auto* fill = dynamic_cast<const ExtrusionEntityCollection*>(ee);

                    if (can_flush_into_skeleton(*fill, print.config(), *object))
                        continue;

                    if (!is_overriddable(*fill, print.config(), *object, region)
                     || is_entity_overridden(fill, object, copy) )
                        continue;

                    // Mapped infill keeps its default tool in the layer order,
                    // alongside its walls. Unused wipe candidates need no fallback.
                    if (fill->texture_mapping_extruder_override >= 0)
                        continue;

                    // This infill could have been overridden but was not - unless we do something, it could be
                    // printed before its perimeter, or not be printed at all (in case its original extruder has
                    // not been added to LayerTools
                    // Either way, we will now force-override it with something suitable:
                    //BBS
                    const std::vector<unsigned int> inner_walls = layerm->perimeters.texture_mapping_extruder_override >= 0 ?
                        std::vector<unsigned int>{scheduled_wall_extruder_0based(lt, *layerm)} :
                        lt.inner_wall_filaments(region);
                    const bool all_inner_before = std::all_of(inner_walls.begin(), inner_walls.end(),
                        [&lt, last_nonsoluble_extruder](unsigned int wall) {
                            return lt.is_extruder_order(wall, last_nonsoluble_extruder);
                        });
                    if (is_infill_first
                    //BBS
                    //|| object->config().flush_into_objects  // in this case the perimeter is overridden, so we can override by the last one safely
                    || (lt.is_extruder_order(scheduled_wall_extruder_0based(lt, *layerm), last_nonsoluble_extruder) && all_inner_before) // all perimeters are already printed
                    || ! lt.has_extruder(lt.sparse_infill_filament(region))) // we have to force override - this could violate infill_first (FIXME)
                        set_extruder_override(fill, object, copy, (is_infill_first ? first_nonsoluble_extruder : last_nonsoluble_extruder), num_of_copies);
                    else {
                        // In this case we can (and should) leave it to be printed normally.
                        // Force overriding would mean it gets printed before its perimeter.
                    }
                }

                // Now the same for perimeters - see comments above for explanation:
                for (const ExtrusionEntity* ee : layerm->perimeters.entities) {                      // iterate through all perimeter Collections
                    auto* fill = dynamic_cast<const ExtrusionEntityCollection*>(ee);
                    if (is_overriddable(*fill, print.config(), *object, region) && ! is_entity_overridden(fill, object, copy))
                        set_extruder_override(fill, object, copy, (is_infill_first ? last_nonsoluble_extruder : first_nonsoluble_extruder), num_of_copies);
                }
            }
        }
    }
}

// Following function is called from GCode::process_layer and returns pointer to vector with information about which extruders should be used for given copy of this entity.
// If this extrusion does not have any override, nullptr is returned.
// Otherwise it modifies the vector in place and changes all -1 to correct_extruder_id (at the time the overrides were created, correct extruders were not known,
// so -1 was used as "print as usual").
// The resulting vector therefore keeps track of which extrusions are the ones that were overridden and which were not. If the extruder used is overridden,
// its number is saved as is (zero-based extruder ID, matching lt.extruders and by_extruder). Regular extrusions are saved as -number-1 (unfortunately there is no negative zero).
const WipingExtrusions::ExtruderPerCopy* WipingExtrusions::get_extruder_overrides(const ExtrusionEntity* entity, const PrintObject* object, int correct_extruder_id, size_t num_of_copies)
{
	ExtruderPerCopy *overrides = nullptr;
    auto entity_map_it = entity_map.find(std::make_tuple(entity, object));
    if (entity_map_it != entity_map.end()) {
        overrides = &entity_map_it->second;
    	overrides->resize(num_of_copies, -1);
	    // Each -1 now means "print as usual" - we will replace it with actual extruder id (shifted it so we don't lose that information):
	    std::replace(overrides->begin(), overrides->end(), -1, -correct_extruder_id-1);
	}
    return overrides;
}

WipingExtrusions::ExtruderPerCopy WipingExtrusions::resolved_extruder_overrides(const ExtrusionEntity* entity, const PrintObject& object, int correct_extruder_id, size_t num_of_copies) const
{
    ExtruderPerCopy resolved;
    resolved.resize(num_of_copies, correct_extruder_id);

    auto entity_map_it = entity_map.find(std::make_tuple(entity, &object));
    if (entity_map_it == entity_map.end())
        return resolved;

    const ExtruderPerCopy& overrides = entity_map_it->second;
    for (size_t copy_id = 0; copy_id < num_of_copies; ++copy_id) {
        const int extruder = copy_id < overrides.size() ? overrides[copy_id] : -1;
        if (extruder >= 0)
            resolved[copy_id] = extruder;
        else if (extruder < -1)
            resolved[copy_id] = -extruder - 1;
        else
            resolved[copy_id] = correct_extruder_id;
    }

    return resolved;
}

// BBS
int WipingExtrusions::get_support_extruder_overrides(const PrintObject* object)
{
    auto iter = support_map.find(object);
    if (iter != support_map.end())
        return iter->second;

    return -1;
}

int WipingExtrusions::get_support_interface_extruder_overrides(const PrintObject* object)
{
    auto iter = support_intf_map.find(object);
    if (iter != support_intf_map.end())
        return iter->second;

    return -1;
}

float WipingExtrusions::skeleton_flush_volume(unsigned int old_extruder, unsigned int new_extruder) const
{
    auto it = skeleton_flush_volume_map.find(std::make_pair(old_extruder, new_extruder));
    return it == skeleton_flush_volume_map.end() ? 0.f : it->second;
}
// Resolve a 1-based filament ID through the mixed-filament manager for this layer.
unsigned int LayerTools::resolve_mixed_1based(unsigned int filament_id) const
{
    if (filament_id == 0)
        return 0;
    if (filament_id <= num_physical)
        return filament_id;
    // Legacy/detached LayerTools instances may not carry the Print-owned N/M
    // context. Preserve their historical physical-ID behavior only for a tool
    // that is already present in this layer's executable 0-based list; unknown
    // IDs remain fail-closed below.
    if (num_physical == 0 && mixed_mgr == nullptr &&
        has_extruder(filament_id - 1u))
        return filament_id;
    if (has_mixed_filaments && mixed_mgr != nullptr &&
        mixed_mgr->is_mixed(filament_id, num_physical)) {
        const unsigned int slot_offset =
            filament_id - unsigned(num_physical) - 1u;
        return resolve_mixed_with_layer_heights(mixed_mgr,
                                                num_physical,
                                                filament_id,
                                                this->layer_index,
                                                float(this->print_z),
                                                float(this->layer_height),
                                                mixed_layer_height_a,
                                                mixed_layer_height_b,
                                                mixed_base_layer_height,
                                                enable_mixed_color_sublayer,
                                                this->total_layer_count,
                                                slot_offset);
    }

    // Texture Mapping IDs must have been expanded to physical path overrides;
    // no other virtual-ID family may leak into generic tool selection.
    assert(false && "unexpanded virtual filament reached ToolOrdering");
    throw SlicingError("An unexpanded Texture Mapping or invalid filament ID reached ToolOrdering.");
}

unsigned int LayerTools::support_filament(unsigned int filament_id_1based) const
{
    // Match ToolOrdering::collect_extruders: support uses a resolved physical tool,
    // not the virtual mixed slot used by object sublayer groups.
    return filament_id_1based == 0 ? 0u : resolve_mixed_1based(filament_id_1based) - 1u;
}

// True when the given 0-based extruder ID is a virtual mixed slot.
// Checks mixed_mgr directly so it works even before mixed_sub_layer_groups
// is populated (e.g. during collect_extruders).
bool LayerTools::is_mixed_slot(unsigned int slot_id_0based) const
{
    if (mixed_mgr == nullptr || num_physical == 0)
        return false;
    if (slot_id_0based < num_physical)
        return false;
    // slot_id_0based >= num_physical => potential virtual slot.
    // Convert to 1-based filament ID and check the manager.
    const unsigned int filament_id_1based = slot_id_0based + 1u;
    const MixedFilament *mf = mixed_mgr->mixed_filament_from_id(filament_id_1based, num_physical);
    return mf != nullptr && mf->enabled;
}

const LayerTools::MixedSubLayerGroup*
LayerTools::mixed_group_by_slot(unsigned int slot_id_0based) const
{
    for (const MixedSubLayerGroup &grp : mixed_sub_layer_groups)
        if (grp.mixed_slot_0based == slot_id_0based)
            return &grp;
    return nullptr;
}

// Return a zero based extruder from the region, or extruder_override if overriden.
unsigned int LayerTools::wall_filament(const PrintRegion &region) const
{
    assert(region.config().wall_filament.value > 0);
    unsigned int id = (this->extruder_override == 0) ? region.config().wall_filament.value : this->extruder_override;
    // sublayer mode: keep the 0-based virtual slot id (extruder - 1) so the
    // Resolve to the per-layer physical filament when no sublayer group is
    // active; otherwise keep the 0-based virtual slot for sublayer replay.
    if (id > 0 && is_mixed_slot(id - 1u)) {
        return resolve_mixed_slot(id - 1u);
    }
    const unsigned int r = resolve_mixed_1based(id) - 1u;
    return r;
}

std::vector<unsigned int> LayerTools::inner_wall_filaments(const PrintRegion &region) const
{
    assert(region.config().wall_filament.value > 0);
    const size_t wall_count = this->extruder_override == 0 ?
        size_t(std::max(1, region.config().wall_loops.value - 1)) : 1;
    std::vector<unsigned int> resolved;
    resolved.reserve(wall_count);
    for (size_t wall_idx = 0; wall_idx < wall_count; ++wall_idx) {
        unsigned int id = (this->extruder_override == 0) ? region.config().wall_filament.value : this->extruder_override;
        if (this->extruder_override == 0 && mixed_mgr != nullptr)
            id = mixed_mgr->resolve_inner_wall_filament(id, num_physical, wall_idx);
        if (id > 0 && is_mixed_slot(id - 1u))
            resolved.emplace_back(resolve_mixed_slot(id - 1u));
        else
            resolved.emplace_back(resolve_mixed_1based(id) - 1u);
    }
    sort_remove_duplicates(resolved);
    return resolved;
}

unsigned int LayerTools::inner_wall_filament(const PrintRegion &region) const
{
    return inner_wall_filaments(region).front();
}

unsigned int LayerTools::sparse_infill_filament(const PrintRegion &region) const
{
    assert(region.config().sparse_infill_filament.value > 0);
    unsigned int id = (this->extruder_override == 0) ? region.config().sparse_infill_filament.value : this->extruder_override;
    if (this->extruder_override == 0 && mixed_mgr != nullptr)
        id = mixed_mgr->resolve_infill_filament(id, num_physical);
    if (id > 0 && is_mixed_slot(id - 1u)) {
        return resolve_mixed_slot(id - 1u);
    }
    const unsigned int r = resolve_mixed_1based(id) - 1u;
    return r;
}

unsigned int LayerTools::sparse_infill_filament(const LayerRegion &region) const
{
    return region.fills.texture_mapping_extruder_override < 0 ?
        sparse_infill_filament(region.region()) : extruder(region.fills, region.region());
}

unsigned int LayerTools::solid_infill_filament(const PrintRegion &region) const
{
    assert(region.config().solid_infill_filament.value > 0);
    unsigned int id = (this->extruder_override == 0) ? region.config().solid_infill_filament.value : this->extruder_override;
    if (this->extruder_override == 0 && mixed_mgr != nullptr)
        id = mixed_mgr->resolve_infill_filament(id, num_physical);
    if (id > 0 && is_mixed_slot(id - 1u)) {
        return resolve_mixed_slot(id - 1u);
    }
    const unsigned int r = resolve_mixed_1based(id) - 1u;
    return r;
}

// Resolve a 1-based filament ID through the mixed-filament manager.
unsigned int ToolOrdering::resolve_mixed(unsigned int filament_id_1based,
                                         int          layer_index,
                                         float        layer_print_z,
                                         float        layer_height) const
{
    if (filament_id_1based == 0)
        return 0;
    if (filament_id_1based <= m_num_physical)
        return filament_id_1based;
    if (m_has_mixed_filaments && m_mixed_mgr != nullptr &&
        m_mixed_mgr->is_mixed(filament_id_1based, m_num_physical)) {
        const unsigned int slot_offset =
            filament_id_1based - unsigned(m_num_physical) - 1u;
        return resolve_mixed_with_layer_heights(m_mixed_mgr,
                                                m_num_physical,
                                                filament_id_1based,
                                                layer_index,
                                                layer_print_z,
                                                layer_height,
                                                m_mixed_layer_height_a,
                                                m_mixed_layer_height_b,
                                                m_mixed_base_layer_height,
                                                m_enable_mixed_color_sublayer,
                                                m_layer_tools.size(),
                                                slot_offset);
    }

    assert(false && "unexpanded virtual filament reached ToolOrdering");
    throw SlicingError("An unexpanded Texture Mapping or invalid filament ID reached ToolOrdering.");
}

void ToolOrdering::update_mixed_layer_height_settings()
{
    const PrintConfig *cfg = m_print_config_ptr;
    if (cfg == nullptr && m_print_object_ptr != nullptr)
        cfg = &m_print_object_ptr->print()->config();

    m_mixed_layer_height_a = 0.f;
    m_mixed_layer_height_b = 0.f;
    if (m_print_full_config != nullptr &&
        m_print_full_config->has("mixed_color_layer_height_a") &&
        m_print_full_config->has("mixed_color_layer_height_b")) {
        m_mixed_layer_height_a = float(m_print_full_config->opt_float("mixed_color_layer_height_a"));
        m_mixed_layer_height_b = float(m_print_full_config->opt_float("mixed_color_layer_height_b"));
    } else if (cfg != nullptr) {
        m_mixed_layer_height_a = cfg->mixed_color_layer_height_a.value;
        m_mixed_layer_height_b = cfg->mixed_color_layer_height_b.value;
    }

    float base_height = 0.2f;
    if (m_print_object_ptr != nullptr)
        base_height = float(m_print_object_ptr->config().layer_height.value);
    m_mixed_base_layer_height = base_height;
}

// ---------------------------------------------------------------------------
// Phase A: Mixed sub-layer groups
// ---------------------------------------------------------------------------
//
// `enable_mixed_color_sublayer` is registered in PrintConfigDef with default
// `false` (Quality > Layer height > Mixed color sublayer).  The slicer reads
// it via the standard `opt_bool()` API on `DynamicPrintConfig`; the explicit
// `has()` guard is kept as belt-and-braces for older preset bundles that may
// still be missing the key.
bool ToolOrdering::read_enable_mixed_color_sublayer() const
{
    // Primary: read from the full print config (DynamicPrintConfig).
    if (m_print_full_config != nullptr &&
        m_print_full_config->has("enable_mixed_color_sublayer")) {
        bool v = m_print_full_config->opt_bool("enable_mixed_color_sublayer");
        BOOST_LOG_TRIVIAL(info) << "[MixedSublayer] read_enable_mixed_color_sublayer: "
                                << "from m_print_full_config = " << v;
        return v;
    }
    // Fallback: read from the typed PrintConfig (m_print_config_ptr).
    // This covers cases where the dynamic config may not have been synced.
    const PrintConfig *cfg = m_print_config_ptr;
    if (cfg == nullptr && m_print_object_ptr != nullptr)
        cfg = &m_print_object_ptr->print()->config();
    if (cfg != nullptr && cfg->has("enable_mixed_color_sublayer")) {
        if (auto *opt = dynamic_cast<const ConfigOptionBool*>(cfg->option("enable_mixed_color_sublayer"))) {
            BOOST_LOG_TRIVIAL(info) << "[MixedSublayer] read_enable_mixed_color_sublayer: "
                                    << "from PrintConfig fallback = " << opt->value;
            return opt->value;
        }
    }
    BOOST_LOG_TRIVIAL(info) << "[MixedSublayer] read_enable_mixed_color_sublayer: "
                            << "key not found, defaulting to false";
    return false;
}

void ToolOrdering::resolve_mixed_sublayers(const PrintConfig &config)
{
    // Clear previous state on every layer.
    for (LayerTools &layer_tools : m_layer_tools) {
        layer_tools.mixed_sub_layer_groups.clear();
        layer_tools.mixed_filament_resolution.clear();
    }

    if (m_mixed_mgr == nullptr)
        return;
    if (m_mixed_mgr->enabled_count() == 0)
        return;

    // Collect all enabled mixed filament IDs (1-based) from the manager.
    std::vector<unsigned int> enabled_mixed_1based;
    std::map<unsigned int, MixedSlotComponents> slots;
    size_t collected_enabled = 0;
    for (unsigned int id_1based = static_cast<unsigned int>(m_num_physical) + 1;
         collected_enabled < m_mixed_mgr->enabled_count(); ++id_1based) {
        const MixedFilament *mf = m_mixed_mgr->mixed_filament_from_id(id_1based, m_num_physical);
        if (mf == nullptr)
            break;
        MixedSlotComponents slot = mixed_slot_components(*mf, m_num_physical);
        if (mf->is_available(m_num_physical) && !slot.components_0based.empty()) {
            ++collected_enabled;
            if (slot.components_0based.size() >= 2)
                enabled_mixed_1based.push_back(id_1based);
            slots.emplace(id_1based - 1u, std::move(slot));
        }
    }
    if (slots.empty())
        return;

    // The minimum-flush reorder phase has already replaced virtual IDs in
    // lt.extruders with physical IDs. Keep an explicit per-layer map for the
    // geometry collector, using exactly the same resolver and phase offset.
    auto resolve_single_layer_slots = [this, &slots](LayerTools &lt) {
        for (const unsigned int mixed_slot : lt.raw_mixed_filament_ids_0based) {
            if (slots.find(mixed_slot) == slots.end())
                continue;
            const unsigned int slot_offset = mixed_slot >= m_num_physical
                ? mixed_slot - static_cast<unsigned int>(m_num_physical) : 0u;
            const unsigned int resolved_1based = resolve_mixed_with_layer_heights(
                m_mixed_mgr,
                m_num_physical,
                mixed_slot + 1u,
                lt.layer_index,
                float(lt.print_z),
                float(lt.layer_height),
                m_mixed_layer_height_a,
                m_mixed_layer_height_b,
                m_mixed_base_layer_height,
                m_enable_mixed_color_sublayer,
                m_layer_tools.size(),
                slot_offset);
            if (resolved_1based >= 1 && resolved_1based <= m_num_physical)
                lt.mixed_filament_resolution[mixed_slot] = resolved_1based - 1u;
        }
    };

    // Without sublayers, each virtual mixed slot resolves to one physical
    // component per layer. The generic resolver preserves all configured
    // components and weights for 3+ color rows.
    if (!m_enable_mixed_color_sublayer) {
        for (LayerTools &lt : m_layer_tools)
            resolve_single_layer_slots(lt);
        return;
    }

    // A one-component virtual row has no sublayers to construct, but it still
    // needs a per-layer virtual-to-physical mapping so GCode never sees the
    // virtual tool ID. Multi-component rows continue through the sublayer path.
    for (LayerTools &lt : m_layer_tools) {
        for (const unsigned int mixed_slot : lt.raw_mixed_filament_ids_0based) {
            auto slot_it = slots.find(mixed_slot);
            if (slot_it != slots.end() && slot_it->second.components_0based.size() == 1)
                lt.mixed_filament_resolution[mixed_slot] = slot_it->second.components_0based.front();
        }
    }
    if (enabled_mixed_1based.empty())
        return;

    // =====================================================================
    // Sublayer-enabled path: build MixedSubLayerGroups (existing logic)
    // =====================================================================

    // Track gradient run state for each mixed filament
    struct GradientRunState {
        int current_run = -1;
        size_t current_idx = 0;
        std::vector<size_t> run_lengths;
        bool prev_appeared = false;
    };
    std::map<unsigned int, GradientRunState> gradient_states;
    for (unsigned int id_1based : enabled_mixed_1based) {
        const MixedFilament *mf = m_mixed_mgr->mixed_filament_from_id(id_1based, m_num_physical);
        if (mf && mf->enabled && mf->gradient_enabled) {
            gradient_states[id_1based] = {};
        }
    }

    // First pass: detect gradient runs (consecutive layers where mixed filament actually appears)
    if (!gradient_states.empty()) {
        for (size_t layer_idx = 1; layer_idx < m_layer_tools.size(); ++layer_idx) {
            const LayerTools &lt_const = m_layer_tools[layer_idx];
            for (auto &[id_1based, state] : gradient_states) {
                unsigned int slot_0based = id_1based - 1;
                bool appears = std::find(lt_const.raw_mixed_filament_ids_0based.begin(),
                                         lt_const.raw_mixed_filament_ids_0based.end(),
                                         slot_0based) != lt_const.raw_mixed_filament_ids_0based.end();
                if (appears) {
                    if (!state.prev_appeared) {
                        // Start new run
                        state.run_lengths.push_back(0);
                    }
                    state.run_lengths.back()++;
                    state.prev_appeared = true;
                } else {
                    state.prev_appeared = false;
                }
            }
        }

        // Reset state for second pass
        for (auto &[id_1based, state] : gradient_states) {
            state.current_run = -1;
            state.current_idx = 0;
            state.prev_appeared = false;
        }
    }

    // ----- Per-object run segmentation (Bambu-aligned port) -----
    // For each (slot, object) pair, segment the object's layer indices into
    // runs separated by real gaps (object has its own layer that does not use
    // the gradient slot).  Run state is keyed by slot then by object.
    struct PerObjRunState {
        std::vector<size_t> run_start_offsets; // index into layer_indices where each run starts
        std::vector<size_t> run_lengths;
        int                 current_run = -1;
        size_t              current_idx  = 0;
    };
    std::map<unsigned int, std::map<const PrintObject*, PerObjRunState>> per_obj_runs;

    auto has_real_gap = [](size_t prev_idx, size_t cur_idx,
                           const std::set<size_t>& obj_set,
                           const std::set<size_t>& slot_set) -> bool {
        for (auto it = obj_set.lower_bound(prev_idx + 1);
             it != obj_set.end() && *it < cur_idx; ++it) {
            if (!slot_set.count(*it))
                return true;
        }
        return false;
    };

    auto segment_runs = [&](const std::vector<size_t>& layer_indices,
                            const std::set<size_t>& obj_set,
                            const std::set<size_t>& slot_set) -> PerObjRunState {
        PerObjRunState st;
        for (size_t i = 0; i < layer_indices.size(); ++i) {
            bool new_run = (i == 0) ||
                           has_real_gap(layer_indices[i - 1], layer_indices[i], obj_set, slot_set);
            if (new_run) {
                st.run_start_offsets.push_back(i);
                st.run_lengths.push_back(0);
            }
            st.run_lengths.back()++;
        }
        return st;
    };

    for (unsigned int id_1based : enabled_mixed_1based) {
        const MixedFilament *mf = m_mixed_mgr->mixed_filament_from_id(id_1based, m_num_physical);
        if (!mf || !mf->enabled || !mf->gradient_enabled)
            continue;
        if (!mf->per_part_gradient)
            continue; // Per-object segmentation is only needed for per-part mode.
        unsigned int slot_0based = id_1based - 1;
        auto slot_it = m_mixed_object_layers.find(slot_0based);
        if (slot_it == m_mixed_object_layers.end())
            continue;
        for (auto &[obj, layer_indices] : slot_it->second) {
            std::vector<size_t> sorted_layers = layer_indices;
            sort_remove_duplicates(sorted_layers);
            // Erase layer 0 - mirrors Bambu's mutation relied upon by the binary_search below.
            if (!sorted_layers.empty() && sorted_layers.front() == 0)
                sorted_layers.erase(sorted_layers.begin());

            auto all_obj_it = m_object_all_layer_indices.find(obj);
            if (all_obj_it == m_object_all_layer_indices.end())
                continue;
            std::set<size_t> all_obj_set(all_obj_it->second.begin(), all_obj_it->second.end());
            std::set<size_t> grad_set(sorted_layers.begin(), sorted_layers.end());

            per_obj_runs[slot_0based][obj] = segment_runs(sorted_layers, all_obj_set, grad_set);
        }
    }

    coordf_t prev_print_z = 0.;
    for (size_t layer_idx = 0; layer_idx < m_layer_tools.size(); ++layer_idx) {
        LayerTools &lt = m_layer_tools[layer_idx];

        if (layer_idx == 0) {
            // Preserve a regular first layer for bed adhesion: select one of
            // the N components instead of creating a sublayer stack.
            resolve_single_layer_slots(lt);
            prev_print_z = lt.print_z;
            continue;
        }

        // Update gradient run state: only advance for layers where the slot actually appears
        for (auto &[id_1based, state] : gradient_states) {
            unsigned int slot_0based = id_1based - 1;
            bool appears = std::find(lt.raw_mixed_filament_ids_0based.begin(),
                                     lt.raw_mixed_filament_ids_0based.end(),
                                     slot_0based) != lt.raw_mixed_filament_ids_0based.end();
            if (appears) {
                if (!state.prev_appeared) {
                    if (state.current_run < 0 || !state.run_lengths.empty()) {
                        state.current_run++;
                        state.current_idx = 0;
                    }
                }
                state.prev_appeared = true;
            } else {
                state.prev_appeared = false;
            }
        }

        for (unsigned int id_1based : enabled_mixed_1based) {
            const MixedFilament *mf = m_mixed_mgr->mixed_filament_from_id(id_1based, m_num_physical);
            if (!mf || !mf->enabled)
                continue;

            // Only create sublayer groups for layers that actually use this mixed slot
            unsigned int slot_0based = id_1based - 1;
            bool slot_in_layer = std::find(lt.raw_mixed_filament_ids_0based.begin(),
                                           lt.raw_mixed_filament_ids_0based.end(),
                                           slot_0based) != lt.raw_mixed_filament_ids_0based.end();
            if (!slot_in_layer)
                continue;

            unsigned int ext_0based = id_1based - 1; // 0-based virtual slot ID
            const MixedSlotComponents &slot = slots.at(ext_0based);

            double lh = lt.print_z - prev_print_z;
            if (lh <= 0.) lh = 0.2;

            std::vector<double> ratios = slot.ratios;
            double ratio_a = ratios[0], ratio_b = ratios[1];
            // Check if gradient is enabled for this filament
            auto grad_it = gradient_states.find(id_1based);
            if (mf->gradient_enabled && slot.components_0based.size() == 2 && grad_it != gradient_states.end() &&
                grad_it->second.current_run >= 0 && 
                static_cast<size_t>(grad_it->second.current_run) < grad_it->second.run_lengths.size()) {
                // Gradient mode: calculate ratio based on position in run
                auto &state = grad_it->second;
                size_t N = state.run_lengths[state.current_run];
                size_t idx = state.current_idx++;
                // t goes from 0 to 1 over the run
                double t = (N > 0) ? (2.0 * idx + 1.0) / (2.0 * N) : 0.5;
                // Use custom curve if present, otherwise linear interpolation.
                // Both yield component_a's ratio (the curve's y axis), so
                // ratio_b must be the complement; swapping them prints the
                // ramp upside down.
                if (!mf->gradient_curve.empty()) {
                    // Sample the custom gradient curve (y = component_a ratio)
                    ratio_a = sample_gradient_curve(mf->gradient_curve, t);
                } else {
                    // Linear fallback for the default A->B direction.
                    const double gradient_start = 0.90;
                    const double gradient_end   = 0.10;
                    ratio_a = gradient_start + (gradient_end - gradient_start) * t;
                }
                ratio_a = std::clamp(ratio_a, 0.0, 1.0);
                ratio_b = 1.0 - ratio_a;
                ratios[0] = ratio_a;
                ratios[1] = ratio_b;
            }

            LayerTools::MixedSubLayerGroup grp;
            grp.mixed_slot_0based = ext_0based;
            grp.is_gradient       = mf->gradient_enabled && slot.components_0based.size() == 2;

            std::vector<size_t> component_order(slot.components_0based.size());
            std::iota(component_order.begin(), component_order.end(), 0);
            std::sort(component_order.begin(), component_order.end(), [&slot](size_t lhs, size_t rhs) {
                return slot.components_0based[lhs] < slot.components_0based[rhs];
            });
            for (size_t idx : component_order) {
                grp.components_0based.push_back(slot.components_0based[idx]);
                grp.sub_heights.push_back(ratios[idx] * lh);
            }
            if (grp.is_gradient) {
                const auto first_it = std::find(grp.components_0based.begin(), grp.components_0based.end(), slot.components_0based[0]);
                grp.gradient_first_sorted_idx = int(first_it - grp.components_0based.begin());
            }

            // Per-object gradient (Bambu-aligned): when per_part_gradient is
            // enabled, populate per_object_gradient with the per-object
            // run-aware state so GCode.cpp can compute per-object ratios.
            if (grp.is_gradient && mf->per_part_gradient) {
                auto slot_runs_it = per_obj_runs.find(ext_0based);
                if (slot_runs_it != per_obj_runs.end()) {
                    const auto &slot_lyrs = m_mixed_object_layers[ext_0based];
                    for (auto &[obj, run_state] : slot_runs_it->second) {
                        auto lyr_it = slot_lyrs.find(obj);
                        if (lyr_it == slot_lyrs.end())
                            continue;
                        if (!std::binary_search(lyr_it->second.begin(), lyr_it->second.end(), layer_idx))
                            continue;
                        if (run_state.current_run < 0 ||
                            run_state.current_idx >= run_state.run_lengths[run_state.current_run]) {
                            run_state.current_run++;
                            run_state.current_idx = 0;
                        }
                        size_t run_N   = run_state.run_lengths[run_state.current_run];
                        size_t run_idx = run_state.current_idx++;
                        LayerTools::MixedSubLayerGroup::ObjectGradient og;
                        og.total_layers   = run_N;
                        og.current_idx    = run_idx;
                        // r1 in GCode.cpp is component_a's ratio, so the linear
                        // fallback must ramp A down (default A->B direction).
                        og.gradient_start = 0.90;
                        og.gradient_end   = 0.10;
                        og.curve          = mf->gradient_curve;
                        grp.per_object_gradient[obj] = og;
                    }
                }
            }

            lt.mixed_sub_layer_groups.push_back(std::move(grp));

            // Append physical component IDs to lt.extruders so that the GCode
            // main loop visits them and triggers sub-layer extrusion.
            for (unsigned int comp : slot.components_0based) {
                if (std::find(lt.extruders.begin(), lt.extruders.end(), comp) == lt.extruders.end())
                    lt.extruders.push_back(comp);
                if (std::find(m_all_printing_extruders.begin(), m_all_printing_extruders.end(), comp) == m_all_printing_extruders.end())
                    m_all_printing_extruders.push_back(comp);
            }
        }

        prev_print_z = lt.print_z;
    }

    // Summary
    {
        size_t total_groups = 0;
        for (const LayerTools &lt : m_layer_tools) total_groups += lt.mixed_sub_layer_groups.size();
    }
}

void ToolOrdering::enforce_mixed_component_order()
{
    for (LayerTools &lt : m_layer_tools) {
        if (lt.mixed_sub_layer_groups.empty())
            continue;
        lt.extruders = expand_mixed_component_blocks(
            lt.extruders, lt.logical_filament_order_0based,
            lt.mixed_sub_layer_groups);
    }
}

} // namespace Slic3r
