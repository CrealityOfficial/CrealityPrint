#include "PrintExecutionInput.hpp"
#include "ToolOrderUtils.hpp"
#include "../ParameterUtils.hpp"
#include "PrintExecutionTower.hpp"
#include "PrintExecutionConflict.hpp"
#include "../Layer.hpp"
#include "../Flow.hpp"
#include "../MultiDiameterModel.hpp"
#include "../MultiDiameterPathClearance.hpp"
#include "../AABBTreeIndirect.hpp"
#include "../SupportMergePlan.hpp"
#include "../AdhesionPlan.hpp"
#include "../ClipperUtils.hpp"
#include "../Print.hpp"
#include "../I18N.hpp"
#include "../Utils.hpp"

#include <algorithm>
#include <array>
#include <iterator>
#include <cmath>
#include <chrono>
#include <map>
#include <numeric>
#include <set>
#include <tuple>
#include <boost/log/trivial.hpp>

namespace Slic3r::MultiDiameter {

bool automatic_filament_order(const DynamicPrintConfig &config, bool first_layer)
{
    if (const auto *mode = config.option(first_layer ? "first_layer_sequence_choice" : "other_layers_sequence_choice"))
        return mode->getInt() == flsAuto;
    // Older projects only stored the user sequence; zero denotes automatic.
    const auto *sequence = config.option<ConfigOptionInts>(first_layer ? "first_layer_print_sequence" : "other_layers_print_sequence");
    return !sequence || std::none_of(sequence->values.begin(), sequence->values.end(), [](int id) { return id > 0; });
}

// A native bed support below the nozzle minimum can start primed, but
// cannot be entered through a purge at this Z. Only move one such material
// before independent support or model brims. Never cross a skirt, support
// brim, a manual choice or an earlier support task of the same instance.
std::optional<double> thin_support_start_z(const PreparedExecutionInput &input, const DynamicPrintConfig &config)
{
    const auto *tower = config.option<ConfigOptionBool>("enable_prime_tower");
    if (!tower || !tower->value || !automatic_filament_order(config, true))
        return {};
    std::optional<double> z;
    unsigned support = invalid_tool, brim = invalid_tool;
    std::set<std::pair<size_t, size_t>> regular;
    for (const ExecutionEvent &event : input.plan.events) {
        if (!event.deposition || event.deposition->role == RegionRole::Tower) continue;
        if (!z) z = event.print_z;
        if (event.print_z - *z > EPSILON) break;
        if (!event.layer) return {};
        const auto &deposition = *event.deposition;
        if (event.layer->kind == ExecutionLayerKind::Adhesion) {
            const size_t i = event.layer->layer_index;
            if (!input.adhesion_plan || i >= input.adhesion_plan->tasks.size() ||
                input.adhesion_plan->tasks[i].kind != AdhesionTaskKind::ModelBrim)
                return {};
            if (*z < deposition.nozzle.heights.minimum - EPSILON ||
                (brim != invalid_tool && brim != deposition.nozzle.filament_id))
                return {};
            brim = deposition.nozzle.filament_id;
        } else if (event.layer->kind == ExecutionLayerKind::Support) {
            if (!deposition.bed_contact) return {};
            if (*z >= deposition.nozzle.heights.minimum - EPSILON) {
                regular.emplace(event.layer->object_id, event.layer->instance_index);
                continue;
            }
            if (regular.count({event.layer->object_id, event.layer->instance_index}) ||
                (support != invalid_tool && support != deposition.nozzle.filament_id))
                return {};
            support = deposition.nozzle.filament_id;
        }
    }
    if (support == invalid_tool || support == brim) return {};
    if (brim == invalid_tool && regular.empty()) return {};
    return z;
}

int execution_source_phase(const PreparedExecutionInput &input, const ExecutionEvent &event, std::optional<double> support_start)
{
    if (event.layer && event.layer->kind == ExecutionLayerKind::Adhesion)
        return input.adhesion_plan->tasks[event.layer->layer_index].kind == AdhesionTaskKind::Skirt ? 0 : 1;
    if (event.layer && event.layer->kind == ExecutionLayerKind::Support)
        return support_start && std::abs(event.print_z - *support_start) <= EPSILON && event.deposition &&
               *support_start < event.deposition->nozzle.heights.minimum - EPSILON ? 0 : 2;
    return 3;
}

namespace {

double grid_bottom(const LayerGrid &grid, size_t layer)
{
    return layer == 0 ? grid.bottom_z : grid.print_z[layer - 1];
}

PlanError model_error(PlanErrorCode code, const char *message)
{
    return {code, message};
}

struct ModelTask {
    ModelPathKind kind;
    size_t index;
    size_t layer;
    size_t region;
    unsigned phase;
};

RegionRole fill_role(const Surface &surface)
{
    return surface.is_bridge() ? RegionRole::Bridge :
        surface.is_solid() ? RegionRole::SolidInfill : RegionRole::SparseInfill;
}

struct SourceRun {
    size_t begin, end;
    unsigned filament, nozzle;
    unsigned prerequisites = 0;
    std::optional<Vec2d> start, finish;
};

std::optional<Vec2d> placed_source_point(const PreparedExecutionInput &input, const ExecutionEvent &event, bool start)
{
    if (!event.layer || !event.deposition || event.deposition->path.index >= input.paths.size())
        return std::nullopt;
    const auto &entity = input.paths[event.deposition->path.index].entity;
    const auto *owner = input.find_object(event.layer->object_id);
    if (!entity || !owner || event.layer->instance_index >= owner->instances.size())
        return std::nullopt;
    const Point placed = (start ? entity->first_point() : entity->last_point()) + owner->instances[event.layer->instance_index].shift;
    return unscale(placed);
}

struct SourceOrderState {
    unsigned filament = invalid_tool, nozzle = invalid_tool;
    std::map<unsigned, unsigned> residents;
    std::optional<Vec2d> position;
};

struct SourceChanges {
    unsigned visits = 0, replacements = 0, switches = 0;
    double travel = 0.;

    void visit(SourceOrderState &state, const SourceRun &run)
    {
        if (state.filament != run.filament) {
            ++visits;
            const auto loaded = state.residents.find(run.nozzle);
            replacements += loaded != state.residents.end() && loaded->second != run.filament;
            switches += state.nozzle != invalid_tool && state.nozzle != run.nozzle;
            state.residents[run.nozzle] = run.filament;
            state.filament = run.filament;
            state.nozzle = run.nozzle;
        }
        if (state.position && run.start) travel += (*state.position - *run.start).norm();
        state.position = run.finish;
    }
};

// At most eight distinct contiguous runs and 64 feasible orders per phase.
// Over the limit the existing automatic order remains available for this phase.
constexpr size_t max_order_runs = 8;
using RunOrder = std::array<size_t, max_order_runs>;

RunOrder choose_source_runs(const std::vector<SourceRun> &runs, const SourceOrderState &incoming,
    const SourceRun *outgoing, ExecutionOrderCandidate strategy)
{
    RunOrder path{}, best{};
    size_t completed = 0;
    std::tuple<unsigned, unsigned, unsigned, double> best_cost;
    const auto search = [&](const auto &self, size_t depth, unsigned used) -> void {
        if (completed >= 64) return;
        if (depth == runs.size()) {
            SourceOrderState state = incoming;
            SourceChanges changes;
            for (size_t i = 0; i < depth; ++i) changes.visit(state, runs[path[i]]);
            if (outgoing) changes.visit(state, *outgoing);
            const auto cost = strategy == ExecutionOrderCandidate::PreferFewerVisits ?
                std::make_tuple(changes.visits, changes.replacements, changes.switches, 0.) :
                std::make_tuple(changes.replacements, changes.switches, changes.visits, changes.travel);
            if (completed++ == 0 || cost < best_cost) {
                best = path;
                best_cost = cost;
            }
            return;
        }
        for (size_t i = 0; i < runs.size(); ++i) {
            const unsigned bit = 1u << i;
            if ((used & bit) || (runs[i].prerequisites & ~used) ||
                (depth == 0 && incoming.filament == invalid_tool && i != 0)) continue;
            path[depth] = i;
            self(self, depth + 1, used | bit);
        }
    };
    search(search, 0, 0);
    return best;
}

using EventIterator = std::vector<ExecutionEvent>::iterator;

void group_ready_filaments(EventIterator first, EventIterator last, unsigned incoming, unsigned outgoing)
{
    const auto owner = [](const ExecutionEvent &event) {
        return std::make_pair(event.layer->object_id, event.layer->instance_index);
    };
    if (std::all_of(first, last, [&](const ExecutionEvent &event) { return owner(event) == owner(*first); }))
        return;

    const size_t count = size_t(last - first);
    const auto filament = [&](size_t i) { return first[i].deposition->nozzle.filament_id; };
    const auto switch_cost = [](unsigned a, unsigned b) { return a != invalid_tool && b != invalid_tool && a != b; };
    unsigned native_filament = incoming;
    size_t native_changes = 0;
    for (size_t i = 0; i < count; ++i) {
        native_changes += switch_cost(native_filament, filament(i));
        native_filament = filament(i);
    }
    native_changes += switch_cost(native_filament, outgoing);
    if (native_changes <= 1)
        return;

    // Each placed instance keeps its entire native order, including wall/fill dependencies.
    // Only its first unfinished path is eligible. Use original indices to break ties.
    std::vector<size_t> next_for_instance(count, count);
    std::map<std::pair<size_t, size_t>, size_t> tails;
    std::map<unsigned, std::set<size_t>> ready;
    for (size_t i = 0; i < count; ++i) {
        auto [tail, inserted] = tails.emplace(owner(first[i]), i);
        if (inserted)
            ready[filament(i)].insert(i);
        else {
            next_for_instance[tail->second] = i;
            tail->second = i;
        }
    }

    unsigned current = incoming;
    size_t changes = 0;
    std::vector<size_t> order;
    order.reserve(count);
    while (!ready.empty()) {
        auto group = ready.find(current);
        if (group == ready.end()) {
            group = std::min_element(ready.begin(), ready.end(), [](const auto &a, const auto &b) {
                return *a.second.begin() < *b.second.begin();
            });
            changes += switch_cost(current, group->first);
            current = group->first;
        }
        auto &indices = group->second;
        const size_t index = *indices.begin();
        order.push_back(index);
        indices.erase(indices.begin());
        if (indices.empty())
            ready.erase(group);
        const size_t next = next_for_instance[index];
        if (next != count)
            ready[filament(next)].insert(next);
    }

    // Count both boundaries. A tie only changes travel and seam choices for no purge saving.
    if (changes + switch_cost(current, outgoing) >= native_changes)
        return;
    std::vector<ExecutionEvent> ordered;
    ordered.reserve(count);
    for (size_t index : order)
        ordered.push_back(std::move(first[index]));
    std::move(ordered.begin(), ordered.end(), first);
}

// Source runs are indivisible contiguous portions of one native region. Repeated portions
// of that region keep their order. Earlier heights (including bridge anchors and support)
// are complete; touching beads at this same height retain the original dependency.
using SegmentTree = AABBTreeIndirect::Tree<3, double>;

struct RegionSegment {
    Line line;
    double radius_mm;
    SegmentTree::BoundingBox bounds;
    double spacing_radius_mm;
};

using RegionKey = std::tuple<size_t, size_t, size_t>;
struct RegionRun {
    size_t begin, end;
    RegionKey key;
    unsigned material, nozzle;
    uint64_t predecessors = 0;
    SegmentTree::BoundingBox bounds;
    std::vector<RegionSegment> segments;
    SegmentTree tree;
    bool has_support_contact = false;
};

struct RegionWork {
    const std::function<void()> &cancel;
    size_t &count;
    size_t segment_count = 0;
    static constexpr size_t limit = 1000000;
    // Bound both tree storage and the longest single balanced-tree build.
    static constexpr size_t max_segments = 65536;
    bool exhausted() const { return count >= limit || segment_count >= max_segments; }
    bool take() {
        if (exhausted()) return false;
        if ((++count % 512) == 0 && cancel) cancel();
        return true;
    }
};

enum class SupportMove { None, AcrossSupport, AcrossInterface, AcrossModel };

// Contact tasks can absorb other native support rows. The generated support
// uses the model grid, so check every retained reference, including folded
// contacts. A floor below this slab is already complete; a roof above it
// still follows this entire layer. XY clearance is checked separately.
bool contacts_outside_slab(const ExecutionObjectBinding &owner, const SupportTask &task)
{
    if (!owner.model_plan || owner.support_plan->native_tree_paths || task.sources.empty() ||
        task.area.empty() || task.bed_contact || task.cross_section != DepositionCrossSection::Ordinary) return false;
    const auto &grid = owner.model_plan->grid;
    bool contact = false;
    for (const auto &s : task.sources) {
        if (task.contact_layer != invalid_index && task.contact_layer != s.contact_layer) return false;
        if (s.kind != SupportTaskKind::TopContact && s.kind != SupportTaskKind::BottomContact) {
            if (s.contact_layer != invalid_index) return false;
            continue;
        }
        if (s.contact_layer >= grid.print_z.size()) return false;
        const double bottom = grid_bottom(grid, s.contact_layer), top = grid.print_z[s.contact_layer];
        if (!std::isfinite(bottom) || !std::isfinite(top) || !(bottom < top)) return false;
        if (s.kind == SupportTaskKind::BottomContact ? top > task.span.bottom_z + EPSILON :
            bottom < task.span.top_z - EPSILON) return false;
        contact = true;
    }
    return contact;
}

bool add_region_segments(const PreparedExecutionInput &input, const ExecutionEvent &event, RegionRun &run,
    RegionWork &work, SupportMove move = SupportMove::None, const SegmentTree::BoundingBox *filter = nullptr)
{
    const auto &d = *event.deposition;
    const auto *owner = input.find_object(event.layer->object_id);
    if (!owner || event.layer->instance_index >= owner->instances.size() || d.path.index >= input.paths.size() ||
        !std::isfinite(d.actual_height) || d.actual_height <= 0. || !std::isfinite(d.span.bottom_z) ||
        !std::isfinite(d.span.top_z) || d.span.bottom_z >= d.span.top_z || std::abs(event.print_z - d.span.top_z) > EPSILON)
        return false;
    const auto &binding = input.paths[d.path.index];
    std::vector<const ExtrusionPath *> paths;
    const bool support = event.layer->kind == ExecutionLayerKind::Support;
    if (support) {
        if (!owner->support_plan || !binding.support_source || d.bed_contact ||
            d.cross_section != DepositionCrossSection::Ordinary) return false;
        const auto id = binding.support_source->task_id;
        const auto &tasks = owner->support_plan->tasks;
        if (!id || id > tasks.size()) return false;
        const auto &task = tasks[id - 1];
        if (task.id != id || task.role != d.role) return false;
        // Crossing another support requires the final owned area for folded rows.
        // A disjoint instance can still be proved clear using its placed paths.
        if (move != SupportMove::AcrossModel && !task.sources.empty() && task.area.empty()) return false;
        if (move != SupportMove::None) {
            const auto allowed = [&](SupportTaskKind kind) {
                return kind == SupportTaskKind::Base || (move != SupportMove::AcrossSupport &&
                    (kind == SupportTaskKind::Transition || kind == SupportTaskKind::Interface));
            };
            if (task.contact_layer != invalid_index || !allowed(task.kind) ||
                std::any_of(task.sources.begin(), task.sources.end(), [&](const auto &s) {
                    return s.contact_layer != invalid_index || !allowed(s.kind);
                })) {
                if (move == SupportMove::AcrossSupport) return false;
                if (!contacts_outside_slab(*owner, task)) {
                    if (move != SupportMove::AcrossModel) return false;
                    run.has_support_contact = true;
                }
            }
        }
    } else if (!binding.model_source) return false;
    if (!binding.entity || !collect_native_execution_paths(*binding.entity, paths)) return false;
    const Point &shift = owner->instances[event.layer->instance_index].shift;
    const double bottom = deposited_bottom_z(d.span, d.cross_section, d.actual_height);
    bool has_segment = false;
    for (const ExtrusionPath *path : paths) {
        if (path->is_force_no_extrusion()) continue;
        if (support && move != SupportMove::None && path->role() != erSupportMaterial &&
            !(move != SupportMove::AcrossSupport && path->role() == erSupportTransition) &&
            !(move != SupportMove::AcrossSupport && path->role() == erSupportMaterialInterface)) return false;
        const Points &points = path->polyline.points;
        if (path->has_path3() || !path->polyline.fitting_result.empty() || points.size() < 2 ||
            !std::isfinite(path->width) || path->width <= 0.) return false;
        const double radius = 0.5 * path->width, padded = radius + EPSILON;
        // Native neighbors are designed to fuse at the specified line spacing.
        // Keep the full bead width for bridges, repairs, inner walls and fill.
        const bool tree = support && owner->support_plan->native_tree_paths;
        const bool wall = !support && binding.model_source->kind == ModelPathKind::WallPerimeter &&
            d.role == RegionRole::Wall && path->role() == erExternalPerimeter && owner->has_validated_model_geometry() &&
            d.height_policy == ModelHeightPolicy::Normal && !d.height_recovery;
        const double spacing = (tree || wall) && !d.bed_contact && d.cross_section == DepositionCrossSection::Ordinary &&
            path->height > 0.f && path->height <= path->width && std::abs(path->height - d.actual_height) <= EPSILON ?
            0.5 * Flow::rounded_rectangle_extrusion_spacing(path->width, path->height) : 0.;
        for (size_t i = 1; i < points.size(); ++i) {
            if (!work.take()) return false;
            if (points[i-1] == points[i]) continue;
            const Line line(points[i-1] + shift, points[i] + shift);
            const Vec2d lo = unscale(Point(line.a.cwiseMin(line.b)));
            const Vec2d hi = unscale(Point(line.a.cwiseMax(line.b)));
            SegmentTree::BoundingBox box{Vec3d(lo.x()-padded, lo.y()-padded, bottom-EPSILON),
                                         Vec3d(hi.x()+padded, hi.y()+padded, d.span.top_z+EPSILON)};
            has_segment = true;
            if (filter && !filter->intersects(box)) continue;
            run.bounds.extend(box);
            run.segments.push_back({line, radius, box, spacing});
            ++work.segment_count;
        }
    }
    return has_segment;
}

enum class Clearance { Bead, NativeSpacing, Partition };

// Boxes include the actual vertical interval, including round bridges. Build a segment
// index only for runs with a potential neighbor. A leaf hit still requires testing the
// finite centerlines and bead radii, including parallel edges and bridge endpoints.
bool region_runs_touch(RegionRun &a, RegionRun &b, RegionWork &work, Clearance check = Clearance::Bead)
{
    if (!a.bounds.intersects(b.bounds)) return false;
    RegionRun &indexed = a.segments.size() >= b.segments.size() ? a : b;
    const auto &query = &indexed == &a ? b : a;
    if (indexed.tree.empty()) {
        struct Entry {
            size_t index;
            const RegionSegment *segment;
            size_t idx() const { return index; }
            const SegmentTree::BoundingBox &bbox() const { return segment->bounds; }
            Vec3d centroid() const { return bbox().center(); }
        };
        std::vector<Entry> entries;
        entries.reserve(indexed.segments.size());
        for (size_t i = 0; i < indexed.segments.size(); ++i) {
            if (!work.take()) return true;
            entries.push_back({i, &indexed.segments[i]});
        }
        indexed.tree.build(std::move(entries));
    }
    for (const RegionSegment &seg : query.segments) {
        if (!work.take()) return true;
        if (!indexed.bounds.intersects(seg.bounds)) continue;
        bool contact = false;
        AABBTreeIndirect::traverse(indexed.tree, [&](const SegmentTree::Node &node) {
            return work.take() && node.bbox.intersects(seg.bounds);
        }, [&](const SegmentTree::Node &node) {
            const RegionSegment &other = indexed.segments[node.idx];
            const Line &x = seg.line, &y = other.line;
            double separation = seg.radius_mm + other.radius_mm;
            if (check == Clearance::Partition) separation = 0.;
            if (check == Clearance::NativeSpacing && seg.spacing_radius_mm > 0. && other.spacing_radius_mm > 0.)
                separation = seg.spacing_radius_mm + other.spacing_radius_mm;
            const double reach = scale_(separation + EPSILON);
            const double squared = reach * reach;
            Point crossing;
            contact = x.intersection(y, &crossing) || x.distance_to_squared(y.a) <= squared ||
                x.distance_to_squared(y.b) <= squared || y.distance_to_squared(x.a) <= squared ||
                y.distance_to_squared(x.b) <= squared;
            return !contact;
        });
        if (contact || work.exhausted()) return true;
    }
    return false;
}

using LayerSources = std::vector<const ExecutionEvent *>;

bool same_source_tool(const ExecutionEvent &a, const ExecutionEvent &b)
{
    const auto &x = a.deposition->nozzle, &y = b.deposition->nozzle;
    return x.filament_id == y.filament_id && x.physical_nozzle_id == y.physical_nozzle_id;
}

// Ordinary support in one instance is a partition of the same slab, checked
// by validate_support_merge_plan. Beads may touch along tile boundaries. A
// body/transition can follow an interface if their centerlines do not cross.
// Tree envelopes do not partition space. Retain their actual line spacing.
Clearance support_clearance(const PreparedExecutionInput &input, const LayerSources &layer,
    size_t first, size_t last, size_t other, size_t end)
{
    const auto &ref = *layer[first]->layer;
    const auto *owner = input.find_object(ref.object_id);
    if (!owner || !owner->support_plan) return Clearance::Bead;
    const bool tree = owner->support_plan->native_tree_paths;
    const auto &tasks = owner->support_plan->tasks;
    const auto check = [&](const ExecutionEvent *e) {
        const auto &d = *e->deposition;
        if (e->layer->object_id != ref.object_id || e->layer->instance_index != ref.instance_index ||
            e->layer->layer_index != ref.layer_index || d.path.index >= input.paths.size() ||
            (!tree && std::abs(d.span.bottom_z - layer[first]->deposition->span.bottom_z) > EPSILON)) return false;
        const auto &source = input.paths[d.path.index].support_source;
        if (!source || !source->task_id || source->task_id > tasks.size()) return false;
        const auto &task = tasks[source->task_id - 1];
        return !task.area.empty() && task.role == d.role && task.id == source->task_id &&
               task.nozzle.filament_id == d.nozzle.filament_id && task.nozzle.physical_nozzle_id == d.nozzle.physical_nozzle_id &&
               task.cross_section == DepositionCrossSection::Ordinary && !task.bed_contact &&
               std::abs(task.span.top_z - e->print_z) <= EPSILON && std::abs(task.span.bottom_z - d.span.bottom_z) <= EPSILON;
    };
    for (size_t i = first; i < last; ++i)
        if (!check(layer[i])) return Clearance::Bead;
    for (size_t i = other; i < end; ++i)
        if (layer[i]->deposition->role != RegionRole::SupportInterface || !check(layer[i])) return Clearance::Bead;
    return tree ? Clearance::NativeSpacing : Clearance::Partition;
}

// Prove one whole block may cross the intervening source paths. Retain dependencies
// within each native region, on touching beads and on a shared physical nozzle.
bool independent_source_blocks(const PreparedExecutionInput &input, const LayerSources &layer,
    size_t first, size_t last, size_t cross_first, size_t cross_last, const std::function<void()> &cancel, size_t &count)
{
    RegionWork work{cancel, count};
    RegionRun moving{}, crossed{};
    std::set<RegionKey> regions;
    const auto &tool = layer[first]->deposition->nozzle;
    const bool model = layer[cross_first]->layer->kind == ExecutionLayerKind::Model;
    auto clearance = model ? Clearance::Bead : support_clearance(input, layer, first, last, cross_first, cross_last);
    if (model && layer[first]->layer->kind == ExecutionLayerKind::Model)
        clearance = Clearance::NativeSpacing;
    const auto move = model ? SupportMove::AcrossModel :
        clearance == Clearance::Bead ? SupportMove::AcrossSupport : SupportMove::AcrossInterface;
    const auto same_instance = [&](const ExecutionEvent *e) {
        return e->layer->object_id == layer[first]->layer->object_id &&
               e->layer->instance_index == layer[first]->layer->instance_index;
    };
    const auto region = [](const ExecutionEvent &e) {
        return RegionKey{e.layer->object_id, e.layer->instance_index, e.deposition->region->region_id};
    };
    for (size_t i = first; i < last; ++i) {
        const auto &e = *layer[i];
        if (!same_source_tool(*layer[first], e) || e.deposition->bed_contact) return false;
        if (e.layer->kind == ExecutionLayerKind::Model) {
            if (!same_instance(&e)) clearance = Clearance::Bead;
            if (!e.deposition->region || e.deposition->region->region_id == invalid_index) return false;
            regions.insert(region(e));
        }
        if (!add_region_segments(input, e, moving, work, move)) return false;
    }
    if (moving.has_support_contact) {
        // Contacts (including folded ones) stay before their own instance's
        // model. No part of another instance may enter the whole contact box.
        if (!std::all_of(layer.begin() + first, layer.begin() + last, same_instance) ||
            std::any_of(layer.begin() + cross_first, layer.begin() + cross_last, same_instance)) return false;
    }
    for (size_t i = cross_first; i < cross_last; ++i) {
        const auto &e = *layer[i];
        const bool support = e.layer->kind == ExecutionLayerKind::Support;
        if (support) {
            if (layer[first]->layer->kind != ExecutionLayerKind::Support) return false;
        } else if (e.layer->kind != ExecutionLayerKind::Model || !e.deposition->region ||
                   e.deposition->region->region_id == invalid_index || regions.count(region(e))) return false;
        if (!same_instance(&e)) clearance = Clearance::Bead;
        if (e.deposition->bed_contact || e.deposition->nozzle.physical_nozzle_id == tool.physical_nozzle_id ||
            e.deposition->nozzle.filament_id == tool.filament_id ||
            !add_region_segments(input, e, crossed, work, SupportMove::None, &moving.bounds))
            return false;
    }
    if (work.exhausted()) return false;
    return crossed.segments.empty() || (!moving.has_support_contact && !region_runs_touch(moving, crossed, work, clearance));
}

void visit_region_tool(SourceOrderState &state, SourceChanges &changes, unsigned material, unsigned nozzle)
{
    if (state.filament != material) {
        changes.visits += state.filament != invalid_tool;
        const auto loaded = state.residents.find(nozzle);
        changes.replacements += loaded != state.residents.end() && loaded->second != material;
        changes.switches += state.nozzle != invalid_tool && state.nozzle != nozzle;
    }
    state.residents[nozzle] = material;
    state.filament = material;
    state.nozzle = nozzle;
}

const char *collect_region_dependencies(const PreparedExecutionInput &input, size_t first, size_t last,
    const std::function<void()> &cancel, ExecutionOrderSearchStats &stats, size_t &geometry_work,
    std::vector<RegionRun> &runs)
{
    auto &events = input.plan.events;
    for (size_t i = first; i < last; ++i) {
        if (((i-first) % 512) == 0 && cancel) cancel();
        const auto &d = *events[i].deposition;
        if (!d.region || d.region->region_id == invalid_index || d.region->object_id != events[i].layer->object_id) {
            ++stats.geometry_fallbacks;
            return "missing_geometry";
        }
        const RegionKey key{d.region->object_id, events[i].layer->instance_index, d.region->region_id};
        if (runs.empty() || runs.back().key != key || runs.back().material != d.nozzle.filament_id ||
            runs.back().nozzle != d.nozzle.physical_nozzle_id) {
            if (runs.size() == 64) { ++stats.budget_fallbacks; return "run_budget"; }
            runs.push_back({i, i, key, d.nozzle.filament_id, d.nozzle.physical_nozzle_id});
        }
        runs.back().end = i + 1;
    }
    if (std::all_of(runs.begin(), runs.end(), [&](const auto &r) { return r.material == runs.front().material; }))
        return "single_material";

    RegionWork work{cancel, geometry_work};
    for (size_t i = 0; i < runs.size(); ++i) {
        auto &r = runs[i];
        for (size_t j = r.begin; j < r.end; ++j)
            if (!add_region_segments(input, events[j], r, work)) {
                if (work.exhausted()) { ++stats.budget_fallbacks; return "geometry_budget"; }
                ++stats.geometry_fallbacks;
                return "missing_geometry";
            }
        for (size_t j = 0; j < i; ++j)
            if (runs[j].key == r.key || region_runs_touch(runs[j], r, work))
                r.predecessors |= uint64_t(1) << j;
        if (work.exhausted()) { ++stats.budget_fallbacks; return "geometry_budget"; }
    }

    return nullptr;
}

const char *order_region_window(PreparedExecutionInput &input, size_t first, size_t last, const SourceOrderState &incoming,
    ExecutionOrderCandidate strategy, const std::function<void()> &cancel, ExecutionOrderSearchStats &stats,
    ExecutionOrderSearchStats::Window &window)
{
    using OrderCost = std::array<size_t, 5>;
    auto &events = input.plan.events;
    std::vector<RegionRun> runs;
    if (const char *reason = collect_region_dependencies(input, first, last, cancel, stats, window.geometry_work, runs))
        return reason;
    const ExecutionDeposition *outgoing = last < events.size() && events[last].deposition ? &*events[last].deposition : nullptr;
    std::vector<size_t> best(runs.size()), path;
    std::iota(best.begin(), best.end(), size_t(0));
    const auto cost = [&](const std::vector<size_t> &order) {
        SourceOrderState state = incoming;
        SourceChanges changes;
        size_t same_layer_changes = 0;
        unsigned previous = invalid_tool;
        for (size_t i : order) {
            same_layer_changes += previous != invalid_tool && previous != runs[i].material;
            visit_region_tool(state, changes, runs[i].material, runs[i].nozzle);
            previous = runs[i].material;
        }
        if (outgoing) visit_region_tool(state, changes, outgoing->nozzle.filament_id, outgoing->nozzle.physical_nozzle_id);
        const size_t new_entry = runs[order.front()].material != runs.front().material;
        if (strategy == ExecutionOrderCandidate::GroupRegionMaterials)
            return OrderCost{same_layer_changes, new_entry, changes.visits, changes.replacements, changes.switches};
        return OrderCost{changes.replacements, changes.visits, same_layer_changes, changes.switches, new_entry};
    };
    OrderCost best_cost = cost(best);
    size_t nodes = 0;
    constexpr size_t max_nodes = 1024;
    bool exhausted = false;
    const auto search = [&](const auto &self, uint64_t used) -> void {
        if (nodes == max_nodes) { exhausted = true; return; }
        ++nodes;
        if ((nodes % 64) == 0 && cancel) cancel();
        if (path.size() == runs.size()) {
            const auto score = cost(path);
            if (score < best_cost) { best_cost = score; best = path; }
            return;
        }
        std::set<unsigned> tried;
        for (size_t i = 0; i < runs.size() && !exhausted; ++i) {
            const auto &r = runs[i];
            if ((used & (uint64_t(1) << i)) || (r.predecessors & ~used) ||
                (path.empty() && incoming.filament == invalid_tool && i != 0) || !tried.insert(r.material).second)
                continue;
            const size_t start = path.size();
            uint64_t next = used;
            // Native order is a topological order. One pass drains all ready runs of
            // the selected material, including later runs newly unlocked in this pass.
            for (size_t j = i; j < runs.size(); ++j) {
                const uint64_t bit = uint64_t(1) << j;
                if (runs[j].material == r.material && !(next & bit) && !(runs[j].predecessors & ~next)) {
                    path.push_back(j);
                    next |= bit;
                }
            }
            self(self, next);
            path.resize(start);
        }
    };
    search(search, 0);
    stats.nodes += nodes;
    window.nodes = nodes;
    if (exhausted) { ++stats.budget_fallbacks; return "search_budget"; }
    if (std::is_sorted(best.begin(), best.end())) return "native_best";
    std::vector<ExecutionEvent> ordered;
    ordered.reserve(last - first);
    for (size_t i : best)
        std::move(events.begin() + runs[i].begin, events.begin() + runs[i].end, std::back_inserter(ordered));
    std::move(ordered.begin(), ordered.end(), events.begin() + first);
    ++stats.reordered_groups;
    return "reordered";
}

bool reorder_region_materials(PreparedExecutionInput &input, const DynamicPrintConfig &config,
    ExecutionOrderCandidate strategy, const std::function<void()> &cancel, ExecutionOrderSearchStats &stats)
{
    auto &events = input.plan.events;
    const auto first_source = std::find_if(events.begin(), events.end(), [](const auto &e) { return bool(e.deposition); });
    if (first_source == events.end() || input.tower_plan || input.tower_input) return false;
    const bool first_auto = automatic_filament_order(config, true), other_auto = automatic_filament_order(config, false);
    if (!first_auto && !other_auto && !stats.collect_windows) return false;
    const double first_z = first_source->print_z;
    SourceOrderState state;
    for (size_t i = 0; i < input.initial_residents.size(); ++i)
        if (input.initial_residents[i] >= 0) state.residents[unsigned(i)] = unsigned(input.initial_residents[i]);
    const auto movable = [](const ExecutionEvent &e) {
        return e.kind == ExecutionEventKind::Extrusion && e.deposition && e.layer &&
            e.layer->kind == ExecutionLayerKind::Model && !e.transaction_id && !e.pause_index;
    };
    for (size_t first = 0; first < events.size();) {
        if (cancel) cancel();
        const double z = events[first].print_z;
        size_t last = first + 1;
        if (movable(events[first])) {
            while (last < events.size() && movable(events[last]) && events[last].print_z == z) {
                if ((last-first) % 512 == 0 && cancel) cancel();
                ++last;
            }
            ++stats.groups;
            ExecutionOrderSearchStats::Window window;
            window.z_mm = z;
            window.first_id = events[first].id;
            window.path_count = last - first;
            const auto start = stats.collect_windows ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            window.reason = (z == first_z ? first_auto : other_auto) ?
                order_region_window(input, first, last, state, strategy, cancel, stats, window) : "user_locked";
            if (stats.collect_windows) {
                window.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                stats.windows.push_back(window);
            }
        }
        for (size_t i = first; i < last; ++i)
            if (events[i].deposition) {
                const auto &tool = events[i].deposition->nozzle;
                state.residents[tool.physical_nozzle_id] = tool.filament_id;
                state.nozzle = tool.physical_nozzle_id;
                state.filament = tool.filament_id;
            }
        first = last;
    }
    return stats.reordered_groups != 0;
}

// Bambu ToolOrderUtils groups by mapped nozzle, orders the filaments on each nozzle
// by its own flush matrix, then puts the last active nozzle first on the next layer.
using NozzleMaterials = std::map<unsigned, std::vector<unsigned>>;
using FlushMatrix = std::vector<std::vector<float>>;
struct NozzleOrderCache {
    FlushMatrix matrix;
    std::map<std::pair<unsigned, std::vector<unsigned>>, std::vector<unsigned>> orders;
};

const std::vector<unsigned> &nozzle_filament_order(const PrintConfig &config, unsigned nozzle,
    const std::vector<unsigned> &materials, unsigned resident, NozzleOrderCache &cache)
{
    if (materials.size() == 1) return materials;
    auto [entry, inserted] = cache.orders.try_emplace({resident, materials}, materials);
    auto &order = entry->second;
    if (!inserted) return order;
    const size_t n = config.filament_diameter.size();
    if (cache.matrix.empty()) {
        const auto flat = get_flush_volumes_matrix(config.flush_volumes_matrix.values, nozzle, config.nozzle_diameter.size(), n);
        if (n > 0 && flat.size() / n == n && flat.size() % n == 0 &&
            std::all_of(flat.begin(), flat.end(), [n](double x) { return x >= 0. && x < std::numeric_limits<float>::max() / (n + 1); })) {
            cache.matrix.reserve(n);
            for (size_t i = 0; i < n; ++i)
                cache.matrix.emplace_back(flat.begin() + i * n, flat.begin() + (i + 1) * n);
        }
    }
    const auto start = resident < n ? std::optional<unsigned>(resident) : std::nullopt;
    if (!cache.matrix.empty() && materials.back() < n)
        order = minimum_flush_nozzle_order(cache.matrix, materials, start);
    else if (const auto loaded = std::find(order.begin(), order.end(), resident); loaded != order.end())
        std::rotate(order.begin(), loaded, loaded + 1);
    return order;
}

// Neither end of A | B C | A may be able to cross the whole gap.
// At a boundary between intact visits, try B A A C or C A A B.
// The latter also reverses the relative order of B and C, so it
// needs proof for that crossing as well. Each side may span several
// materials. No search over permutations is needed.
template<class Same, class Savings, class Independent, class Accept>
std::optional<size_t> join_inside_gap(std::vector<size_t> &order, size_t a, size_t b, size_t c, size_t d,
    const Same &same, const Savings &savings, const Independent &independent, const Accept &accept)
{
    if (c <= b + 1) return std::nullopt;
    for (bool swap_sides : {false, true}) {
        for (size_t mid = b + 1; mid < c; ++mid) {
            if (same(mid - 1, mid)) continue;
            const int saved = swap_sides ? savings(mid, mid - 1) : savings(b, c - 1);
            if (saved < 0) continue;
            if (swap_sides) {
                if (!independent(a, mid, c) || !independent(b, mid, d)) continue;
            } else if (!independent(a, b, mid) || !independent(mid, c, d)) continue;

            auto trial = order;
            if (swap_sides) {
                std::rotate(trial.begin() + a, trial.begin() + mid, trial.begin() + c);
                // C A B A -> C A A B. The first A starts just after C.
                std::rotate(trial.begin() + b + (c - mid), trial.begin() + c, trial.begin() + d);
            } else {
                std::rotate(trial.begin() + a, trial.begin() + b, trial.begin() + mid);
                std::rotate(trial.begin() + mid, trial.begin() + c, trial.begin() + d);
            }
            if (!accept(trial)) continue;
            order.swap(trial);
            return size_t(saved);
        }
    }
    return std::nullopt;
}

// A ranked A-B-A can still cost two trips to A when only the last A depends
// on B. Cross whole runs using the existing dependency graph (at most 64 runs).
// Preserve the order of both A blocks and the resident order on every nozzle.
std::optional<size_t> join_model_visits(std::vector<RegionRun> &runs, std::vector<size_t> &order,
    unsigned incoming, unsigned outgoing, RegionWork *check = nullptr)
{
    const size_t n = order.size();
    const auto run = [&](size_t i) -> const RegionRun & { return runs[order[i]]; };
    const auto independent = [&](size_t first, size_t middle, size_t last) {
        uint64_t left = 0;
        for (size_t i = first; i < middle; ++i) left |= uint64_t(1) << order[i];
        for (size_t i = middle; i < last; ++i) {
            const uint64_t edges = run(i).predecessors & left;
            if (!edges) continue;
            if (!check || check->exhausted()) return false;
            // Only revisit a blocked merge. Two distinct regions of a single
            // placed object may share a side boundary, never an ordered wall
            // and its own fill or a touching bridge/overhang.
            auto &a = runs[order[i]];
            for (size_t j = first; j < middle; ++j) {
                if (!(edges & (uint64_t(1) << order[j]))) continue;
                auto &b = runs[order[j]];
                if (a.key == b.key || std::get<0>(a.key) != std::get<0>(b.key) ||
                    std::get<1>(a.key) != std::get<1>(b.key) ||
                    region_runs_touch(a, b, *check, Clearance::NativeSpacing)) return false;
            }
        }
        return true;
    };
    for (size_t a = 0, b; a + 2 < n; a = b) {
        const auto &tool = run(a);
        b = a + 1;
        while (b < n && run(b).material == tool.material) ++b;
        size_t c = b;
        while (c < n && run(c).nozzle != tool.nozzle && run(c).material != tool.material) ++c;
        if (c == n || run(c).material != tool.material || run(c).nozzle != tool.nozzle) continue;
        size_t d = c + 1;
        while (d < n && run(d).material == tool.material) ++d;

        // Include both boundaries. Zero still removes a return on this layer.
        const unsigned prev = a ? run(a - 1).material : incoming;
        const unsigned next = d < n ? run(d).material : outgoing;
        const int delay = 1 + int(prev == run(b).material) - int(prev == tool.material);
        const int advance = 1 + int(next == run(c - 1).material) - int(next == tool.material);
        const bool can_delay = independent(a, b, c);
        if ((!can_delay || advance > delay) && independent(b, c, d)) {
            std::rotate(order.begin() + b, order.begin() + c, order.begin() + d);
            return size_t(advance);
        }
        if (can_delay) {
            std::rotate(order.begin() + a, order.begin() + b, order.begin() + c);
            return size_t(delay);
        }
        const auto savings = [&](size_t left, size_t right) {
            return 1 + int(prev == run(left).material) - int(prev == tool.material) +
                int(next == run(right).material) - int(next == tool.material);
        };
        const auto can_pass = [&](size_t first, size_t middle, size_t last) {
            for (size_t i = first; i < middle; ++i)
                for (size_t j = middle; j < last; ++j)
                    if (run(i).nozzle == run(j).nozzle || run(i).material == run(j).material) return false;
            return independent(first, middle, last);
        };
        if (const auto saved = join_inside_gap(order, a, b, c, d,
                [&](size_t i, size_t j) { return run(i).material == run(j).material; },
                savings, can_pass, [](const auto &) { return true; })) return saved;
    }
    return std::nullopt;
}

bool groupable_source(const ExecutionEvent &e)
{
    return e.kind == ExecutionEventKind::Extrusion && e.deposition && e.layer && !e.pause_index &&
        !e.transaction_id && e.layer->kind != ExecutionLayerKind::Adhesion && !e.deposition->bed_contact;
}

// For each deferred tool check the complete preceding model prefix, not
// just the last model. A group of separately movable support runs can have
// different contact references, instance offsets, or a larger union box.
// Use the same proof for a tentative layer and for the frozen schedule.
bool check_support_visits(const PreparedExecutionInput &input, const LayerSources &layer,
    size_t target, const std::function<void()> &cancel, size_t &work)
{
    LayerSources models;
    const ExecutionEvent *previous_support = nullptr;
    bool joined_previous = false;
    for (size_t i = 0; i < layer.size();) {
        if (layer[i]->layer->kind == ExecutionLayerKind::Model) {
            joined_previous &= previous_support && same_source_tool(*previous_support, *layer[i]);
            models.push_back(layer[i++]);
            continue;
        }
        const size_t begin = i;
        while (i < layer.size() && layer[i]->layer->kind == ExecutionLayerKind::Support) ++i;
        if (begin == i) return false;
        if (!models.empty() && (target == invalid_index || target == begin)) {
            const bool joined_next = i < layer.size() && same_source_tool(*layer[begin], *layer[i]);
            if (!joined_next && !joined_previous) return false;
            // An unpaired support may close a pair, but must not block
            // the next model from reaching its own earlier support.
            if (!joined_next && i < layer.size())
                for (size_t j = 0; j < begin; ++j)
                    if (layer[j]->layer->kind == ExecutionLayerKind::Support &&
                        same_source_tool(*layer[j], *layer[i])) return false;
            const size_t count = models.size();
            models.insert(models.end(), layer.begin() + begin, layer.begin() + i);
            if (!independent_source_blocks(input, models, count, models.size(), 0, count, cancel, work)) return false;
            if (target != invalid_index) return true;
            models.resize(count);
        }
        previous_support = layer[i - 1];
        joined_previous = true;
    }
    return target == invalid_index;
}

// A visit can span both support and model. Keep the native order inside
// each run. Join two visits of A at either end or inside the gap, without
// splitting an already joined pair.
void join_layer_visits(PreparedExecutionInput &input, const LayerSources &layer, size_t first,
    TowerSourceOrder &result, const std::function<void()> &cancel)
{
    struct Run {
        size_t begin, end;
        bool support;
        uint64_t tested = 0, independent = 0;
    };
    std::vector<Run> runs;
    for (size_t i = 0; i < layer.size(); ++i) {
        const bool support = layer[i]->layer->kind == ExecutionLayerKind::Support;
        if (!i || runs.back().support != support || !same_source_tool(*layer[i - 1], *layer[i])) {
            if (runs.size() == 64) return;
            runs.push_back({i, i, support});
        }
        runs.back().end = i + 1;
    }
    const size_t n = runs.size();
    if (n < 3) return;
    auto &events = input.plan.events;
    const auto *next = first + layer.size() < events.size() ? &events[first + layer.size()] : nullptr;
    std::vector<size_t> order(n);
    std::iota(order.begin(), order.end(), size_t(0));
    const auto event = [&](size_t i) -> const ExecutionEvent & { return *layer[runs[order[i]].begin]; };
    const auto same = [&](size_t a, size_t b) { return same_source_tool(event(a), event(b)); };
    // Cache checks in the original source order, independent of which visit
    // would move. Share one geometry budget across all joins at this height.
    size_t work = 0;
    const auto can_pass = [&](size_t i, size_t j) {
        const size_t a = std::min(order[i], order[j]), b = std::max(order[i], order[j]);
        auto &x = runs[a];
        const auto &y = runs[b];
        if (x.support != y.support) return true; // Checked together by check_support_visits.
        const uint64_t bit = uint64_t(1) << b;
        if (!(x.tested & bit)) {
            x.tested |= bit;
            if (independent_source_blocks(input, layer, x.begin, x.end, y.begin, y.end, cancel, work))
                x.independent |= bit;
        }
        return (x.independent & bit) != 0;
    };
    struct Join {
        size_t begin, split, end;
        int within, total;
        bool advance;
    };
    std::vector<Join> choices;
    LayerSources proposal;
    bool changed = false;
    for (;;) {
        if (cancel) cancel();
        choices.clear();
        for (size_t a = 0, b; a + 2 < n; a = b) {
            b = a + 1;
            while (b < n && same(a, b)) ++b;
            // Model-only returns are handled by the region dependency graph.
            if (!runs[order[b - 1]].support) continue;
            size_t c = b;
            while (c < n && !same(a, c)) ++c;
            if (c == n) continue;
            size_t d = c + 1;
            while (d < n && same(c, d)) ++d;
            // Each move removes at least one visit. Count switches at both
            // boundaries so a tie may remove a return but never add a change.
            const auto &prev = a ? event(a - 1) : events[first - 1];
            const auto *after = d < n ? &event(d) : next;
            const int delay = 1 + int(same_source_tool(prev, event(b))) - int(same_source_tool(prev, event(a)));
            const int advance = 1 + (after && after->deposition ?
                int(same_source_tool(*after, event(c - 1))) - int(same_source_tool(*after, event(c))) : 0);
            choices.push_back({a, b, c, a ? delay : 1, delay, false});
            choices.push_back({b, c, d, d < n ? advance : 1, advance, true});
        }
        // Break ties by how many native runs lose their position. Delaying
        // moves the leading support run out of its phase. Advancing the model
        // puts it ahead of every intervening model. Keep the entry on a tie.
        const auto score = [&](const Join &j) {
            const auto displaced = std::count_if(order.begin() + j.begin, order.begin() + j.split,
                [&](size_t r) { return runs[r].support != j.advance; });
            return std::make_tuple(j.within, j.total, -displaced, j.begin != 0, !j.advance);
        };
        std::stable_sort(choices.begin(), choices.end(), [&](const Join &a, const Join &b) {
            return score(a) > score(b);
        });
        const auto independent = [&](size_t a, size_t b, size_t c) {
            for (size_t i = a; i < b; ++i)
                for (size_t j = b; j < c; ++j)
                    if (!can_pass(i, j)) return false;
            return true;
        };
        const auto accept = [&](const std::vector<size_t> &trial) {
            proposal.clear();
            for (size_t r : trial)
                proposal.insert(proposal.end(), layer.begin() + runs[r].begin, layer.begin() + runs[r].end);
            return check_support_visits(input, proposal, invalid_index, cancel, work);
        };
        const auto apply = [&](const Join &join) {
            const size_t a = join.begin, b = join.split, c = join.end;
            if (!independent(a, b, c)) return false;
            const bool moved_model = join.advance && !runs[order[b - 1]].support;
            auto pos = std::rotate(order.begin() + a, order.begin() + b, order.begin() + c);
            if (!accept(order)) {
                std::rotate(order.begin() + a, pos, order.begin() + c);
                return false;
            }
            if (moved_model) ++result.model_advanced;
            else ++result.support_deferred;
            result.saved_changes += join.total;
            return true;
        };
        bool joined = false;
        for (const Join &choice : choices)
            if (apply(choice)) { joined = true; break; }
        // Use the same crossing and whole-layer checks for two-sided joins.
        for (const Join &choice : choices) {
            if (joined || work >= RegionWork::limit) break;
            if (choice.advance) continue;
            const size_t a = choice.begin, b = choice.split, c = choice.end;
            if (c <= b + 1) continue;
            size_t d = c + 1;
            while (d < n && same(c, d)) ++d;
            const auto &prev = a ? event(a - 1) : events[first - 1];
            const auto *after = d < n ? &event(d) : next;
            const auto savings = [&](size_t left, size_t right) {
                return 1 + int(same_source_tool(prev, event(left))) - int(same_source_tool(prev, event(a))) +
                    (after && after->deposition ? int(same_source_tool(*after, event(right))) -
                        int(same_source_tool(*after, event(c))) : 0);
            };
            if (const auto saved = join_inside_gap(order, a, b, c, d, same, savings, independent, accept)) {
                ++result.support_deferred;
                result.saved_changes += *saved;
                joined = true;
                break;
            }
        }
        if (!joined) break;
        changed = true;
    }
    if (!changed) return;
    std::vector<ExecutionEvent> ordered;
    ordered.reserve(layer.size());
    for (size_t r : order)
        std::move(events.begin() + first + runs[r].begin, events.begin() + first + runs[r].end, std::back_inserter(ordered));
    std::move(ordered.begin(), ordered.end(), events.begin() + first);
}

// A preferred filament can move only when all of its native predecessors are complete.
void apply_nozzle_priority(PreparedExecutionInput &input, size_t first, size_t last,
    const std::map<unsigned, size_t> &rank, bool batch_ready, TowerSourceOrder *grouping,
    const std::function<void()> &cancel)
{
    auto &events = input.plan.events;
    const auto material = [&](size_t i) { return events[i].deposition->nozzle.filament_id; };
    if (std::is_sorted(events.begin() + first, events.begin() + last, [&](const auto &a, const auto &b) {
            return rank.at(a.deposition->nozzle.filament_id) < rank.at(b.deposition->nozzle.filament_id);
        })) return;

    std::vector<RegionRun> runs;
    ExecutionOrderSearchStats stats;
    size_t work = 0;
    std::vector<size_t> order;
    if (events[first].layer->kind == ExecutionLayerKind::Model &&
        !collect_region_dependencies(input, first, last, cancel, stats, work, runs)) {
        uint64_t used = 0;
        for (size_t step = 0; step < runs.size(); ++step) {
            size_t best = runs.size();
            for (size_t i = 0; i < runs.size(); ++i) {
                if ((used & (uint64_t(1) << i)) || (runs[i].predecessors & ~used)) continue;
                // Rank selects the next material. A newly unlocked fill must not
                // preempt ready walls of the other instances on every iteration.
                if (batch_ready && !order.empty() && runs[i].material == runs[order.back()].material) {
                    best = i;
                    break;
                }
                if (best == runs.size() || rank.at(runs[i].material) < rank.at(runs[best].material)) best = i;
            }
            assert(best < runs.size());
            used |= uint64_t(1) << best;
            order.push_back(best);
        }
        if (grouping && order.size() >= 3) {
            const unsigned prev = first && events[first - 1].deposition ? material(first - 1) : invalid_tool;
            const unsigned next = last < events.size() && events[last].deposition ? material(last) : invalid_tool;
            // Each rotation removes at least one material run. Reuse the same graph.
            RegionWork adjacency{cancel, work};
            for (RegionWork *pass : std::array<RegionWork *, 2>{nullptr, &adjacency})
                while (const auto saved = join_model_visits(runs, order, prev, next, pass)) {
                    ++grouping->model_joined;
                    grouping->saved_changes += *saved;
                }
        }
    } else {
        // Support, adhesion, or a model without proven region independence:
        // interleave separate instances, preserving every path within each instance.
        runs.clear();
        using Owner = std::pair<size_t, size_t>;
        std::map<Owner, std::vector<size_t>> queues;
        for (size_t i = first; i < last; ++i) {
            if (cancel && (i - first) % 512 == 0) cancel();
            const auto &layer = *events[i].layer;
            auto &queue = queues[{layer.object_id, layer.instance_index}];
            if (queue.empty() || runs[queue.back()].end != i || runs[queue.back()].material != material(i)) {
                queue.push_back(runs.size());
                runs.push_back({i, i, {}, material(i), events[i].deposition->nozzle.physical_nozzle_id});
            }
            runs[queue.back()].end = i + 1;
        }
        using Cursor = std::tuple<size_t, size_t, Owner, size_t>;
        std::set<Cursor> ready;
        const auto enqueue = [&](const Owner &owner, size_t index) {
            const auto &queue = queues.at(owner);
            if (index < queue.size()) {
                const size_t r = queue[index];
                ready.emplace(rank.at(runs[r].material), r, owner, index);
            }
        };
        for (const auto &queue : queues) enqueue(queue.first, 0);
        while (!ready.empty()) {
            auto next = ready.begin();
            if (batch_ready && !order.empty()) {
                const size_t current = rank.at(runs[order.back()].material);
                const auto same = ready.lower_bound(Cursor{current, 0, {}, 0});
                if (same != ready.end() && std::get<0>(*same) == current) next = same;
            }
            const auto [priority, r, owner, index] = *next;
            ready.erase(next);
            order.push_back(r);
            enqueue(owner, index + 1);
        }
    }
    if (std::is_sorted(order.begin(), order.end())) return;
    std::vector<ExecutionEvent> reordered;
    reordered.reserve(last - first);
    for (size_t r : order)
        std::move(events.begin() + runs[r].begin, events.begin() + runs[r].end, std::back_inserter(reordered));
    std::move(reordered.begin(), reordered.end(), events.begin() + first);
}

} // namespace

void order_execution_by_nozzle(PreparedExecutionInput &input, const PrintConfig &config,
    const DynamicPrintConfig &profile, const std::function<void()> &cancel, TowerSourceOrder *grouping)
{
    auto &events = input.plan.events;
    const bool join_models = grouping && config.enable_prime_tower.value && !input.tower_input &&
                             !input.tower_plan && automatic_filament_order(profile, false);
    const size_t nozzle_count = config.nozzle_diameter.size();
    std::vector<unsigned> residents(nozzle_count, invalid_tool);
    for (size_t i = 0; i < std::min(nozzle_count, input.initial_residents.size()); ++i)
        if (input.initial_residents[i] >= 0) residents[i] = unsigned(input.initial_residents[i]);
    std::vector<NozzleOrderCache> caches(nozzle_count);
    unsigned active = invalid_tool;
    bool startup = true;
    const auto support_start = thin_support_start_z(input, profile);
    const auto &seq = config.other_layers_print_sequence.values;
    const int count = config.other_layers_print_sequence_nums.value;
    std::vector<LayerPrintSequence> custom;
    if (count > 0 && seq.size() / size_t(count) >= 3 && seq.size() % size_t(count) == 0)
        custom = get_other_layers_print_sequence(count, seq);
    for (size_t first = 0, layer = 1; first < events.size(); ++layer) {
        if (cancel) cancel();
        size_t last = first;
        NozzleMaterials groups;
        bool join_layer = join_models && layer > 1 && !startup;
        for (; last < events.size() && events[last].print_z == events[first].print_z; ++last) {
            if (cancel && (last - first) % 512 == 0) cancel();
            join_layer = join_layer && groupable_source(events[last]);
            if (!events[last].deposition) continue;
            const auto &tool = events[last].deposition->nozzle;
            if (tool.physical_nozzle_id >= nozzle_count) throw SlicingError("Execution order refers to an unmapped nozzle.");
            auto &materials = groups[tool.physical_nozzle_id];
            if (std::find(materials.begin(), materials.end(), tool.filament_id) == materials.end())
                materials.push_back(tool.filament_id);
        }
        bool automatic = automatic_filament_order(profile, layer == 1);
        std::map<unsigned, size_t> rank;
        if (!automatic) {
            const auto *mode = profile.option(layer == 1 ? "first_layer_sequence_choice" : "other_layers_sequence_choice");
            if (!mode || mode->getInt() == flsCutomize) {
                const std::vector<int> *user = layer == 1 ? &config.first_layer_print_sequence.values : nullptr;
                if (layer > 1)
                    for (auto it = custom.rbegin(); it != custom.rend(); ++it)
                        if (int(layer) >= it->first.first && int(layer) <= it->first.second) { user = &it->second; break; }
                automatic = !user || user->empty();
                if (user)
                    for (int filament : *user)
                        if (filament > 0) rank.try_emplace(unsigned(filament - 1), rank.size());
            }
        }
        if (automatic || !rank.empty()) {
            const auto append = [&](unsigned nozzle, std::vector<unsigned> &materials) {
                std::sort(materials.begin(), materials.end());
                for (unsigned f : nozzle_filament_order(config, nozzle, materials, residents[nozzle], caches[nozzle]))
                    rank.try_emplace(f, rank.size());
            };
            if (groups.count(active)) append(active, groups.at(active));
            for (auto &[nozzle, materials] : groups)
                if (nozzle != active) append(nozzle, materials);
        }
        for (size_t i = first; i < last;) {
            if (!events[i].layer || !events[i].deposition) { ++i; continue; }
            const size_t begin = i;
            const int phase = execution_source_phase(input, events[i], support_start);
            while (++i < last && events[i].deposition && events[i].layer && execution_source_phase(input, events[i], support_start) == phase) {}
            size_t movable = begin;
            // Keep the automatic machine-start prime on the first ordinary source filament.
            while (automatic && startup && movable < i) {
                const unsigned f = events[movable++].deposition->nozzle.filament_id;
                startup = !config.filament_is_support.values.empty() && config.filament_is_support.get_at(f);
            }
            // With two dedicated nozzles, exhausting the ready material before switching
            // minimizes visits for the chosen start. Preserve authored and shared-nozzle orders.
            const bool batch_ready = automatic && groups.size() == 2 && rank.size() == 2 &&
                                     events[begin].layer->kind == ExecutionLayerKind::Model;
            if (!rank.empty() && movable < i)
                apply_nozzle_priority(input, movable, i, rank, batch_ready, join_layer ? grouping : nullptr, cancel);
            // Ranking can split a ready support tool into one visit per
            // instance. A return to a native thin bed span has no legal
            // purge height. Preserve the start tool and each instance's
            // dependencies while coalescing ready, independent supports.
            if (automatic && events[begin].layer->kind == ExecutionLayerKind::Support &&
                groups.size() > 1 && groups.size() == rank.size()) {
                const unsigned outgoing = i == events.size() || !events[i].deposition ? invalid_tool :
                                          events[i].deposition->nozzle.filament_id;
                group_ready_filaments(events.begin() + begin, events.begin() + i, invalid_tool, outgoing);
            }
            for (size_t j = begin; j < i; ++j) {
                const auto &tool = events[j].deposition->nozzle;
                active = tool.physical_nozzle_id;
                residents[active] = tool.filament_id;
                if (config.filament_is_support.values.empty() || !config.filament_is_support.get_at(tool.filament_id))
                    startup = false;
            }
        }
        first = last;
    }
}

void group_support_with_model(PreparedExecutionInput &input, const DynamicPrintConfig &profile,
    TowerSourceOrder &result, const std::function<void()> &cancel)
{
    auto &events = input.plan.events;
    if (events.empty() || input.tower_input || input.tower_plan || !automatic_filament_order(profile, false))
        return;

    const auto *support_only = profile.option<ConfigOptionBools>("filament_is_support");
    bool startup = true;
    LayerSources layer;
    for (size_t first = 0, last; first < events.size(); first = last) {
        if (cancel) cancel();
        last = first + 1;
        while (last < events.size() && events[last].print_z == events[first].print_z) ++last;
        if (startup) {
            // Keep the first ordinary source after support-only raft layers.
            startup = support_only && !support_only->values.empty() &&
                std::all_of(events.begin() + first, events.begin() + last, [&](const ExecutionEvent &e) {
                    return !e.deposition || support_only->get_at(e.deposition->nozzle.filament_id);
                });
            continue;
        }
        if (!events[first].layer || events[first].layer->kind != ExecutionLayerKind::Support ||
            !events[first - 1].deposition) continue;
        layer.clear();
        for (size_t i = first; i < last; ++i) {
            const auto &e = events[i];
            if (!groupable_source(e)) break;
            layer.push_back(&e);
        }
        if (layer.size() != last - first) continue;
        size_t model = 0;
        while (model < layer.size() && layer[model]->layer->kind == ExecutionLayerKind::Support) ++model;
        if (!std::all_of(layer.begin() + model, layer.end(), [](const auto *e) {
                return e->layer->kind == ExecutionLayerKind::Model;
            })) continue;

        join_layer_visits(input, layer, first, result, cancel);
    }
}

bool valid_deferred_support(const PreparedExecutionInput &input, size_t first_support,
    const std::function<void()> &cancel)
{
    const auto &events = input.plan.events;
    if (first_support >= events.size() || !events[first_support].layer ||
        events[first_support].layer->kind != ExecutionLayerKind::Support || !events[first_support].deposition ||
        (events[first_support].deposition->role != RegionRole::SupportBase &&
         events[first_support].deposition->role != RegionRole::SupportInterface)) return false;
    const double z = events[first_support].print_z;
    size_t begin = first_support;
    while (begin && events[begin - 1].print_z == z) --begin;
    if (!begin) return false;
    LayerSources layer;
    size_t target = invalid_index;
    for (size_t i = begin; i < events.size() && events[i].print_z == z; ++i) {
        const auto &e = events[i];
        if (e.kind != ExecutionEventKind::Extrusion || !e.deposition || e.pause_index) return false;
        if (e.deposition->role == RegionRole::Tower) continue;
        if (!e.layer || e.deposition->bed_contact) return false;
        if (i == first_support) target = layer.size();
        layer.push_back(&e);
        if (i > first_support && e.layer->kind == ExecutionLayerKind::Model) break;
    }
    size_t work = 0;
    return target != invalid_index && check_support_visits(input, layer, target, cancel, work);
}

void order_execution_depositions(PreparedExecutionInput &input, const DynamicPrintConfig &config,
                                 const std::function<void()> &cancel)
{
    // Sort by numeric Z first: an epsilon-based comparator is not a strict
    // weak ordering. Anchor each group at its minimum Z, never at its preceding
    // event, so a chain of roundoff differences cannot join distinct layers.
    std::stable_sort(input.plan.events.begin(), input.plan.events.end(),
        [](const ExecutionEvent &a, const ExecutionEvent &b) { return a.print_z < b.print_z; });
    const auto support_start = thin_support_start_z(input, config);
    const auto phase = [&](const ExecutionEvent &event) { return execution_source_phase(input, event, support_start); };
    for (auto first = input.plan.events.begin(); first != input.plan.events.end();) {
        if (cancel) cancel();
        const double group_z = first->print_z;
        auto last = first + 1;
        while (last != input.plan.events.end() && last->print_z - group_z <= EPSILON) ++last;
        // Share the execution coordinate, preserving actual spans and Flow heights.
        std::stable_sort(first, last, [&phase](const ExecutionEvent &a, const ExecutionEvent &b) {
            return phase(a) < phase(b);
        });
        for (auto event = first; event != last; ++event) event->print_z = group_z;
        first = last;
    }

    const bool automatic_first = automatic_filament_order(config, true);
    const bool automatic_other = automatic_filament_order(config, false);
    unsigned incoming = invalid_tool;
    auto &events = input.plan.events;
    for (auto first = events.begin(); first != events.end();) {
        if (cancel) cancel();
        const int current_phase = phase(*first);
        const auto last = std::find_if(first + 1, events.end(), [&](const ExecutionEvent &event) {
            return event.print_z != first->print_z || phase(event) != current_phase;
        });
        if (first->print_z == events.front().print_z ? automatic_first : automatic_other) {
            const unsigned outgoing = last == events.end() ? invalid_tool : last->deposition->nozzle.filament_id;
            group_ready_filaments(first, last, incoming, outgoing);
        }
        incoming = (last - 1)->deposition->nozzle.filament_id;
        first = last;
    }
}

bool reorder_execution_source_candidate(PreparedExecutionInput &input, const DynamicPrintConfig &config,
    ExecutionOrderCandidate strategy, const std::function<void()> &cancel)
{
    if (strategy == ExecutionOrderCandidate::GroupRegionMaterials || strategy == ExecutionOrderCandidate::GroupRegionResidents) {
        ExecutionOrderSearchStats stats;
        return reorder_execution_source_candidate(input, config, strategy, cancel, stats);
    }
    auto &events = input.plan.events;
    if (events.empty() || input.tower_plan || input.tower_input) return false;
    const bool automatic_first = automatic_filament_order(config, true);
    const bool automatic_other = automatic_filament_order(config, false);
    if (!automatic_first && !automatic_other) return false;
    SourceOrderState incoming;
    const auto first_source = std::find_if(events.begin(), events.end(), [](const ExecutionEvent &e) { return bool(e.deposition); });
    if (first_source == events.end()) return false;
    const double first_z = first_source->print_z;
    const auto support_start = thin_support_start_z(input, config);
    bool changed = false;
    for (size_t first = 0; first < events.size();) {
        if (cancel) cancel();
        if (!events[first].deposition || !events[first].layer) { ++first; continue; }
        const double z = events[first].print_z;
        const int phase = execution_source_phase(input, events[first], support_start);
        size_t last = first;
        std::vector<SourceRun> runs;
        for (; last < events.size(); ++last) {
            const auto &event = events[last];
            if (!event.deposition || !event.layer || event.print_z != z || execution_source_phase(input, event, support_start) != phase) break;
            const auto &tool = event.deposition->nozzle;
            if (runs.empty() || runs.back().filament != tool.filament_id)
                runs.push_back({last, last + 1, tool.filament_id, tool.physical_nozzle_id});
            else runs.back().end = last + 1;
        }
        for (auto &run : runs) {
            run.start = placed_source_point(input, events[run.begin], true);
            run.finish = placed_source_point(input, events[run.end - 1], false);
        }
        const bool automatic = z == first_z ? automatic_first : automatic_other;
        if (automatic && runs.size() > 1 && runs.size() <= max_order_runs) {
            std::map<std::pair<size_t, size_t>, unsigned> seen;
            for (size_t i = 0; i < runs.size(); ++i) {
                for (size_t index = runs[i].begin; index < runs[i].end; ++index) {
                    const auto &owner = *events[index].layer;
                    unsigned &previous = seen[{owner.object_id, owner.instance_index}];
                    runs[i].prerequisites |= previous & ~(1u << i);
                    previous |= 1u << i;
                }
            }
            std::optional<SourceRun> outgoing;
            if (last < events.size() && events[last].deposition) {
                const auto &tool = events[last].deposition->nozzle;
                outgoing = SourceRun{last, last + 1, tool.filament_id, tool.physical_nozzle_id};
                outgoing->start = placed_source_point(input, events[last], true);
            }
            const auto order = choose_source_runs(runs, incoming, outgoing ? &*outgoing : nullptr, strategy);
            bool different_visits = false;
            for (size_t i = 0; i < runs.size(); ++i)
                different_visits |= runs[order[i]].filament != runs[i].filament;
            if (different_visits) {
                std::vector<ExecutionEvent> ordered;
                ordered.reserve(last - first);
                SourceChanges changes;
                for (size_t i = 0; i < runs.size(); ++i) {
                    const auto &run = runs[order[i]];
                    changes.visit(incoming, run);
                    std::move(events.begin() + run.begin, events.begin() + run.end, std::back_inserter(ordered));
                }
                std::move(ordered.begin(), ordered.end(), events.begin() + first);
                changed = true;
                first = last;
                continue;
            }
        }
        SourceChanges changes;
        for (const auto &run : runs) changes.visit(incoming, run);
        first = last;
    }
    return changed;
}

bool reorder_execution_source_candidate(PreparedExecutionInput &input, const DynamicPrintConfig &config,
    ExecutionOrderCandidate strategy, const std::function<void()> &cancel, ExecutionOrderSearchStats &stats)
{
    const bool collect_windows = stats.collect_windows;
    stats = {};
    stats.collect_windows = collect_windows;
    const auto start = std::chrono::steady_clock::now();
    const bool changed = strategy == ExecutionOrderCandidate::GroupRegionMaterials || strategy == ExecutionOrderCandidate::GroupRegionResidents ?
        reorder_region_materials(input, config, strategy, cancel, stats) : reorder_execution_source_candidate(input, config, strategy, cancel);
    stats.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    return changed;
}

// A separate, owned view for native seam/overhang/travel code. It never replaces
// live fine layers and is never accepted as source evidence for the model plan.
class ExecutionModelWorkspace {
public:
    static std::shared_ptr<const ModelWallPlan> freeze(ModelWallPlan &&draft, CheckedModelPlans &checked)
    {
        auto model = std::make_shared<const ModelWallPlan>(std::move(draft));
        // Every successful build validates the final bands, including a sparse
        // floor replan. Generating paths alone leaves those domains unchanged.
        // Zero-gap support can retype a face, so recheck that case at capture.
        if (model->support_contacts.empty()) checked.m_plans.insert(model);
        return model;
    }

    static std::shared_ptr<const PrintObject> make(const PrintObject &source, const ModelWallPlan &plan,
                                                  const SupportMergePlan &support,
                                                  const std::function<void()> &cancel)
    {
        const auto &settled = ModelPlanning::settled_model_geometry(plan);
        std::vector<size_t> regions(plan.regions.size());
        std::iota(regions.begin(), regions.end(), size_t(0));
        std::shared_ptr<PrintObject> object(new PrintObject(source, PrintObject::DetachedSurfaceTag{}, regions),
                                          [](PrintObject *value) { delete value; });
        for (size_t i = 0; i < plan.grid.print_z.size(); ++i) {
            cancel();
            Layer *layer = object->add_layer(int(source.layers()[i]->id()),
                plan.grid.print_z[i] - grid_bottom(plan.grid, i), plan.grid.print_z[i],
                plan.slice_z[i], plan.outer_wall_width[i]);
            if (i > 0) {
                layer->lower_layer = object->get_layer(int(i - 1));
                layer->lower_layer->upper_layer = layer;
            }
            for (size_t r = 0; r < regions.size(); ++r) {
                LayerRegion *target = layer->add_region(&object->printing_region(r));
                target->slices.set(settled[r][i], stInternal);
                target->raw_slices = settled[r][i];
                target->fill_surfaces = plan.fine_surfaces[r][i].surfaces;
                target->fill_no_overlap_expolygons = plan.fine_surfaces[r][i].no_overlap;
            }
            layer->make_slices();
        }
        for (size_t i = 0; i < plan.wall_patches().size(); ++i) {
            cancel();
            const ModelWallPatch &patch = plan.wall_patches()[i];
            const ModelWallOutput &wall = plan.walls[i];
            if (wall.wall_carrier_patch_id != patch.id)
                continue;
            LayerRegion *target = object->get_layer(int(patch.band.top_layer))->get_region(int(patch.region));
            target->perimeters.append(wall.perimeters.entities);
            target->thin_fills.append(wall.thin_fills.entities);
        }
        for (size_t i = 0; i < plan.fill_patches.size(); ++i) {
            cancel();
            const ModelFillPatch &patch = plan.fill_patches[i];
            object->get_layer(int(patch.band.top_layer))->get_region(int(patch.region))->fills.append(plan.fills[i].fills.entities);
        }
        // Support has an independent Z schedule. Keep its native role paths on
        // actual support layers, including Z levels without any model event.
        std::vector<size_t> order(support.tasks.size());
        std::iota(order.begin(), order.end(), size_t(0));
        std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            return support.tasks[a].span.top_z < support.tasks[b].span.top_z;
        });
        SupportLayer *layer = nullptr;
        for (size_t index : order) {
            cancel();
            const auto &task = support.tasks[index];
            if (!layer || std::abs(layer->print_z - task.span.top_z) > EPSILON) {
                SupportLayer *previous = layer;
                const size_t id = object->support_layer_count();
                layer = object->add_support_layer(int(id), int(id), task.span.height, task.span.top_z);
                if (previous) {
                    layer->lower_layer = previous;
                    previous->upper_layer = layer;
                }
            } else layer->height = std::min(layer->height, task.span.height);
            layer->support_fills.append(task.paths.entities);
            append(layer->support_islands, task.area);
        }
        for (const SupportLayer *support_layer : object->support_layers()) {
            SupportLayer *target = object->get_support_layer(int(support_layer->id()));
            target->support_islands = union_ex(target->support_islands);
            target->lslices = target->support_islands;
        }
        return object;
    }
};

PreparedExecutionResult make_prepared_model_execution(Print &print, PlanStamp stamp,
    ObjectPathConflictPolicy conflict_policy, int *plate_progress, ModelGeometryCache *geometry_cache,
    const std::function<bool(const ObjectPathConflict &)> &prepare_early_contact)
{
    const auto cancel = [&print] { if (print.canceled()) throw CanceledException(); };
    cancel();
    if (print.objects().empty())
        return model_error(PlanErrorCode::MissingPath, "The plate contains no printable objects.");
    for (const PrintObject *object : print.objects())
        if (object->instances().empty())
            return model_error(PlanErrorCode::InvalidReference, "A planned object has no placed instance.");
    if (print.config().z_direction_outwall_speed_continuous.value)
        return model_error(PlanErrorCode::UnsupportedMode, "Vertical wall-speed smoothing needs nodes rebuilt from the model execution plan.");
    PreparedExecutionInput input;
    input.context.stamp = stamp;
    input.plan.stamp = stamp;
    size_t active_object_id = 0;
    size_t object_index = 0;
    int last_percent = plate_progress ? *plate_progress : 75;
    const auto report_progress = [&](int percent, const std::string &message) {
        // Share the 75..79 interval across objects, keeping progress monotone across local refinements.
        const int plate_percent = active_object_id == 0 ? percent :
            75 + int((4 * object_index + size_t(percent - 75)) / print.objects().size());
        last_percent = std::max(last_percent, plate_percent);
        if (plate_progress) *plate_progress = last_percent;
        print.set_status(last_percent, message);
    };
    auto stage_started = std::chrono::steady_clock::now();
    const char *active_stage = nullptr;
    const auto begin_stage = [&](const char *name, int percent, const char *message) {
        cancel();
        report_progress(percent, I18N::translate(message));
        stage_started = std::chrono::steady_clock::now();
        active_stage = name;
        BOOST_LOG_TRIVIAL(warning) << "[K3 execution stage] object=" << active_object_id
            << " stage=" << name << " state=begin";
    };
    const auto finish_stage = [&](const char *name, const char *state) {
        BOOST_LOG_TRIVIAL(warning) << "[K3 execution stage] object=" << active_object_id
            << " stage=" << name << " state=" << state
            << " elapsed_ms=" << std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - stage_started).count();
        active_stage = nullptr;
    };
    ScopeGuard stage_guard([&] {
        if (active_stage) finish_stage(active_stage, "aborted");
    });
    CheckedModelPlans checked;
    std::vector<AdhesionObjectSource> adhesion_sources;
    input.objects.reserve(print.objects().size());
    for (const PrintObject *object : print.objects())
        if (auto error = ModelPlanning::validate_source_request(*object, stamp, cancel)) return *error;
    const bool reuse = geometry_cache && geometry_cache->matches(print);
    std::optional<ModelPlanning::PlacedModelSlices> placed_slices;
    if (reuse) {
        input.reused_geometry_stamp = geometry_cache->objects.front().model->stamp;
    } else {
        if (geometry_cache) geometry_cache->objects.clear();
        placed_slices.emplace(print, cancel);
    }
    for (; object_index < print.objects().size(); ++object_index) {
        cancel();
        PrintObject &source = *print.get_object(object_index);
        active_object_id = source.id().id;
        ExecutionObjectBinding owner;
        owner.source_object_id = source.id().id;
        const auto prepare_object = [&]() -> ValidationResult {
            begin_stage("model", 75, L("Generating walls"));
            std::function<void(const ModelWallPlan &)> walls_ready;
            if (prepare_early_contact && !input.objects.empty() &&
                !print.get_no_check_flag() && !print.config().machine_is_belt &&
                source.instances().size() == 1 && !source.has_support()) {
                walls_ready = [&](const ModelWallPlan &walls) {
                    const Point origin = Point::new_scale(print.get_plate_origin().head<2>());
                    const Point shift = source.instances().front().shift;
                    std::optional<ObjectPathConflict> candidate;
                    for (const auto &ready : input.objects) {
                        cancel();
                        const auto *lower = print.get_object(ObjectID(ready.source_object_id));
                        if (!lower || lower->instances().size() != 1 || lower->has_support()) continue;
                        const Point lower_shift = lower->instances().front().shift;
                        BoundingBox bounds = lower->bounding_box();
                        if (!bounds.defined) continue;
                        const Point delta = lower_shift - shift;
                        bounds.translate(delta.x(), delta.y());
                        if (!bounds.overlap(source.bounding_box())) continue;
                        const double fine = std::min(lower->slicing_parameters().layer_height,
                                                     source.slicing_parameters().layer_height);
                        auto hit = find_model_cap_conflict(*ready.model_plan, lower_shift - origin, walls, shift - origin, fine, cancel);
                        if (!hit) continue;
                        if (candidate) return; // The full plate must choose between competing contacts.
                        candidate = std::move(hit);
                    }
                    if (candidate && prepare_early_contact(*candidate)) {
                        BOOST_LOG_TRIVIAL(info) << "[K3 early contact] lower=" << candidate->first_object
                            << " upper=" << candidate->second_object << " before=fill_surfaces";
                        throw *candidate;
                    }
                };
            }
            auto model_result = ModelPlanning::build_model_plan_from_validated_source(
                source, stamp, cancel, *placed_slices, report_progress, walls_ready);
            finish_stage("model", std::holds_alternative<PlanError>(model_result) ? "failed" : "done");
            if (const auto *error = std::get_if<PlanError>(&model_result)) return *error;
            auto &model_draft = std::get<ModelWallPlan>(model_result);
            const char *support_stage = is_tree(source.config().support_type.value) ? "tree_support" : "ordinary_support";
            begin_stage(support_stage, 78, L("Generating support"));
            auto support_result = build_support_merge_plan(source, model_draft, cancel, &*placed_slices);
            finish_stage(support_stage, std::holds_alternative<PlanError>(support_result) ? "failed" : "done");
            if (const auto *error = std::get_if<PlanError>(&support_result)) return *error;
            auto &support_draft = std::get<SupportMergePlan>(support_result);
            begin_stage("support_contacts", 78, L("Generating support contact layers"));
            auto contact_error = ModelPlanning::apply_support_contacts(source, model_draft, support_draft, cancel);
            finish_stage("support_contacts", contact_error ? "failed" : "done");
            ModelPlanning::write_model_diagnostics(source, model_draft, "support_contacts",
                                                  contact_error ? &*contact_error : nullptr);
            if (contact_error) return *contact_error;
            const bool has_wall = std::any_of(model_draft.walls.begin(), model_draft.walls.end(), [](const ModelWallOutput &wall) {
                return execution_geometric_volume(wall.perimeters) > 0. || execution_geometric_volume(wall.thin_fills) > 0.;
            });
            if (!has_wall && std::none_of(model_draft.fills.begin(), model_draft.fills.end(), [](const ModelFillOutput &fill) {
                    return execution_geometric_volume(fill.fills) > 0.;
                }))
                return PlanError{PlanErrorCode::MissingPath,
                    source.model_object()->name + ": " + I18N::translate(L("No extrusions under current settings."))};
            // Support contacts are the last stage that can regenerate infill.
            // Cached export geometry only needs the resulting paths.
            model_draft.fill_trees = {};
            owner.model_plan = ExecutionModelWorkspace::freeze(std::move(model_draft), checked);
            owner.support_plan = std::make_shared<const SupportMergePlan>(std::move(support_draft));
            placed_slices->record_support(source, *owner.support_plan);
            return std::nullopt;
        };
        if (reuse) {
            const auto &cached = geometry_cache->objects[object_index];
            owner.model_plan = cached.model;
            owner.support_plan = cached.support;
            ModelPlanning::write_model_diagnostics(source, *owner.model_plan, "support_contacts");
            BOOST_LOG_TRIVIAL(warning) << "[K3 execution stage] object=" << active_object_id
                << " stage=model state=reused geometry_revision=" << owner.model_plan->stamp.revision;
        } else if (auto error = prepare_object()) {
            if (error->code == PlanErrorCode::ObjectGeometryConflict)
                error->message = source.model_object()->name + ": " + error->message;
            return *error;
        }
        owner.export_object = ExecutionModelWorkspace::make(source, *owner.model_plan, *owner.support_plan, cancel);
        input.context.source_slice_count += owner.model_plan->regions.size() * owner.model_plan->grid.print_z.size();
        input.context.planned_area_count += owner.model_plan->wall_patches().size() + owner.model_plan->fill_patches.size() +
            owner.support_plan->tasks.size();
        adhesion_sources.push_back({&source, owner.model_plan.get(), owner.support_plan.get()});
        input.objects.push_back(std::move(owner));
    }
    active_object_id = 0; // Plate-owned stages, independent of any first object.
    begin_stage("adhesion", 79, L("Generating skirt & brim"));
    auto adhesion_result = build_plate_adhesion_plan(adhesion_sources, input.geometry_stamp(), cancel);
    finish_stage("adhesion", std::holds_alternative<PlanError>(adhesion_result) ? "failed" : "done");
    if (const auto *error = std::get_if<PlanError>(&adhesion_result)) return *error;
    input.adhesion_plan = std::make_shared<const AdhesionPlan>(std::move(std::get<AdhesionPlan>(adhesion_result)));
    input.context.planned_area_count += input.adhesion_plan->tasks.size();
    if (auto error = capture_execution_input_source(print, input, checked)) return *error;
    begin_stage("execution_binding", 79, L("Generating G-code"));
    PlanId next_id = 1;
    for (const ExecutionObjectBinding &owner : input.objects) {
        const ModelWallPlan &model = *owner.model_plan;
        const PrintObject &source = *print.get_object(ObjectID(owner.source_object_id));
        // Preserve native local order before merging the placed tasks by actual Z.
        std::vector<ModelTask> tasks;
        for (size_t i = 0; i < model.wall_patches().size(); ++i) {
            const ModelWallPatch &patch = model.wall_patches()[i];
            if (model.walls[i].wall_carrier_patch_id != patch.id)
                continue;
            const bool fill_first = !patch.bed_contact && model.regions[patch.region].config.is_infill_first.value;
            tasks.push_back({ModelPathKind::WallPerimeter, i, patch.band.top_layer, patch.region, fill_first ? 1u : 0u});
            tasks.push_back({ModelPathKind::WallThinFill, i, patch.band.top_layer, patch.region, fill_first ? 1u : 0u});
        }
        for (size_t i = 0; i < model.fill_patches.size(); ++i) {
            const ModelFillPatch &patch = model.fill_patches[i];
            if (model.fills[i].fill_carrier_patch_id != patch.id || model.fills[i].fills.empty())
                continue;
            const bool fill_first = !patch.bed_contact && model.regions[patch.region].config.is_infill_first.value;
            tasks.push_back({ModelPathKind::Fill, i, patch.band.top_layer, patch.region, fill_first ? 0u : 1u});
        }
        std::stable_sort(tasks.begin(), tasks.end(), [](const ModelTask &a, const ModelTask &b) {
            return std::tie(a.layer, a.region, a.phase) < std::tie(b.layer, b.region, b.phase);
        });

        for (size_t instance_index = 0; instance_index < owner.instances.size(); ++instance_index) {
            std::set<std::pair<bool, PlanId>> covered_patches;
            for (const ModelTask &task : tasks) {
                cancel();
                const bool fill = task.kind == ModelPathKind::Fill;
                const ModelWallPatch *wall = fill ? nullptr : &model.wall_patches()[task.index];
                const ModelFillPatch *infill = fill ? &model.fill_patches[task.index] : nullptr;
                const LayerBand &band = fill ? infill->band : wall->band;
                const PlanId patch_id = fill ? infill->id : wall->id;
                const NozzleAssignment &nozzle = fill ? infill->nozzle : model.regions[task.region].nozzle;
                const ExtrusionEntityCollection &collection = fill ? model.fills[task.index].fills :
                    task.kind == ModelPathKind::WallPerimeter ? model.walls[task.index].perimeters : model.walls[task.index].thin_fills;
                std::vector<const ExtrusionEntity *> leaves;
                collect_execution_entities(collection, leaves);
                for (size_t leaf = 0; leaf < leaves.size(); ++leaf) {
                    cancel();
                    ExecutionPathBinding binding;
                    binding.speed_mm_s = -1.;
                    binding.entity = std::shared_ptr<const ExtrusionEntity>(owner.model_plan, leaves[leaf]);
                    binding.model_source = ModelPathRef{task.kind, patch_id, leaf};
                    ExecutionDeposition deposition;
                    deposition.region = model.regions[task.region].source;
                    deposition.role = fill ? fill_role(infill->surface) : RegionRole::Wall;
                    deposition.path = {GeometryKind::ExtrusionPath, input.paths.size(), stamp};
                    deposition.nozzle = nozzle;
                    deposition.span = band.span;
                    deposition.actual_height = fill ? model.fills[task.index].actual_height : band.span.height;
                    deposition.cross_section = fill ? model.fills[task.index].cross_section : DepositionCrossSection::Ordinary;
                    deposition.bed_contact = fill ? infill->bed_contact : wall->bed_contact;
                    deposition.height_policy = fill ? infill->height_policy : wall->height_policy;
                    if (deposition.height_policy == ModelHeightPolicy::ResidualDiameter) {
                        const size_t recovery = *(fill ? infill->recovery_index : wall->recovery_index);
                        const auto &records = fill ? model.fill_recoveries : model.recoveries;
                        deposition.height_recovery = HeightRecoveryRef{patch_id, recovery, fill, records[recovery].source_band.span};
                    }
                    ExecutionEvent event;
                    event.id = next_id++;
                    event.kind = ExecutionEventKind::Extrusion;
                    event.print_z = band.span.top_z;
                    event.layer = ExecutionLayerRef{ExecutionLayerKind::Model, source.id().id, band.top_layer, instance_index};
                    event.deposition = deposition;
                    // One actual carrier is enough to witness the swallowed vertical
                    // cells. Spatial ownership remains in the immutable model geometry.
                    if (leaf == 0 && covered_patches.emplace(fill, patch_id).second)
                        for (size_t cell = band.bottom_layer; cell < band.top_layer; ++cell) {
                            const double bottom = grid_bottom(model.grid, cell);
                            input.plan.merged_grid_coverage.push_back({*deposition.region, cell,
                                {bottom, model.grid.print_z[cell], model.grid.print_z[cell] - bottom}, event.id, deposition.path});
                        }
                    input.paths.push_back(std::move(binding));
                    input.plan.events.push_back(std::move(event));
                }
            }
            for (const auto &task : owner.support_plan->tasks) {
                cancel();
                const auto &layers = owner.export_object->support_layers();
                const auto layer = std::lower_bound(layers.begin(), layers.end(), task.span.top_z - EPSILON,
                    [](const SupportLayer *item, double z) { return item->print_z < z; });
                if (layer == layers.end() || std::abs((*layer)->print_z - task.span.top_z) > EPSILON)
                    return model_error(PlanErrorCode::InvalidReference, "Support task has no derived layer at its actual Z.");
                std::vector<const ExtrusionEntity *> leaves;
                collect_execution_entities(task.paths, leaves);
                for (size_t leaf = 0; leaf < leaves.size(); ++leaf) {
                    cancel();
                    ExecutionPathBinding binding;
                    binding.speed_mm_s = -1.;
                    binding.entity = std::shared_ptr<const ExtrusionEntity>(owner.support_plan, leaves[leaf]);
                    binding.support_source = SupportPathRef{task.id, leaf};
                    ExecutionDeposition deposition;
                    deposition.role = task.role;
                    deposition.path = {GeometryKind::ExtrusionPath, input.paths.size(), stamp};
                    deposition.nozzle = task.nozzle;
                    deposition.span = task.span;
                    deposition.actual_height = task.actual_height;
                    deposition.cross_section = task.cross_section;
                    deposition.bed_contact = task.bed_contact;
                    ExecutionEvent event;
                    event.id = next_id++;
                    event.kind = ExecutionEventKind::Extrusion;
                    event.print_z = task.span.top_z;
                    event.layer = ExecutionLayerRef{ExecutionLayerKind::Support, source.id().id,
                                                    size_t(layer - layers.begin()), instance_index};
                    event.deposition = deposition;
                    input.paths.push_back(std::move(binding));
                    input.plan.events.push_back(std::move(event));
                }
            }
        } // instances share immutable geometry, never execution events.
    } // objects
    for (size_t task_index = 0; task_index < input.adhesion_plan->tasks.size(); ++task_index) {
        cancel();
        const AdhesionTask &task = input.adhesion_plan->tasks[task_index];
        std::vector<const ExtrusionEntity *> leaves;
        collect_execution_entities(task.paths, leaves);
        for (size_t leaf = 0; leaf < leaves.size(); ++leaf) {
            cancel();
            ExecutionPathBinding binding;
            binding.speed_mm_s = -1.;
            binding.entity = std::shared_ptr<const ExtrusionEntity>(input.adhesion_plan, leaves[leaf]);
            binding.adhesion_source = AdhesionPathRef{task.id, leaf};
            ExecutionDeposition deposition;
            deposition.role = RegionRole::Adhesion;
            deposition.path = {GeometryKind::ExtrusionPath, input.paths.size(), stamp};
            deposition.nozzle = task.nozzle;
            deposition.span = task.span;
            deposition.actual_height = task.actual_height;
            deposition.bed_contact = task.bed_contact;
            ExecutionEvent event;
            event.id = next_id++;
            event.kind = ExecutionEventKind::Extrusion;
            event.print_z = task.span.top_z;
            event.layer = ExecutionLayerRef{ExecutionLayerKind::Adhesion, task.source_object_id, task_index, task.instance_index};
            event.deposition = deposition;
            input.paths.push_back(std::move(binding));
            input.plan.events.push_back(std::move(event));
        }
    }
    order_execution_depositions(input, print.full_print_config(), cancel);
    if (input.plan.events.empty())
        return model_error(PlanErrorCode::MissingPath, "The final model plan contains no printable native entities.");
    std::vector<ResolvedPause> pauses;
    if (auto error = resolve_execution_pauses(input, pauses)) return *error;
    for (const auto &resolved : pauses) {
        cancel();
        ExecutionEvent pause;
        pause.id = next_id++;
        pause.kind = ExecutionEventKind::Pause;
        pause.print_z = resolved.print_z;
        pause.pause_index = resolved.source_index;
        auto &events = input.plan.events;
        const auto position = std::upper_bound(events.begin(), events.end(), pause.print_z,
            [](double z, const ExecutionEvent &event) {
                return z < event.print_z || (z == event.print_z && event.deposition.has_value());
            });
        events.insert(position, std::move(pause));
    }
    if (!print.get_no_check_flag() && !print.config().machine_is_belt) {
        if (conflict_policy == ObjectPathConflictPolicy::Report)
            input.object_path_conflict = find_placed_execution_path_conflict(input, cancel);
        else
            check_placed_execution_paths(input, cancel);
    }
    finish_stage("execution_binding", "done");
    // Tower planning only reorders bound source events and appends its own paths.
    begin_stage("source_path_validation", 79, L("Checking model, support and adhesion paths"));
    auto source_error = validate_bound_execution_paths(print, input);
    finish_stage("source_path_validation", source_error ? "failed" : "done");
    if (source_error) return *source_error;
    if (geometry_cache && !reuse) {
        // Publish all objects together before tower placement can reject the plate.
        ModelGeometryCache complete;
        complete.plate_index = input.source_plate_index;
        complete.custom_gcodes = input.source_custom_gcodes;
        for (const auto &owner : input.objects)
            complete.objects.push_back({owner.model_plan, owner.support_plan, owner.source_step_timestamps[posSupportMaterial]});
        *geometry_cache = std::move(complete);
    }
    begin_stage("tower_coordination", 79, print.config().enable_prime_tower.value ?
        L("Planning wipe tower") : L("Generating G-code"));
    auto tower_error = prepare_execution_tower(print, input, cancel);
    finish_stage("tower_coordination", tower_error ? "failed" : "done");
    if (tower_error) return *tower_error;
    input.context.extrusion_path_count = input.paths.size();
    // Freeze startup/contact metadata only after priming, independent tower
    // bands and optional finishing tasks have joined the complete schedule.
    update_execution_bed_contacts(input);

    begin_stage("execution_validation", 79, L("Checking final print order"));
    auto validation_error = validate_frozen_execution_schedule(print, input);
    finish_stage("execution_validation", validation_error ? "failed" : "done");
    if (validation_error) return *validation_error;
    std::map<unsigned, std::pair<size_t, double>> totals;
    for (const ExecutionEvent &event : input.plan.events) {
        if (!event.deposition) continue;
        const auto &deposition = *event.deposition;
        auto &total = totals[deposition.nozzle.filament_id];
        ++total.first;
        const auto &binding = input.paths[deposition.path.index];
        total.second += execution_geometric_volume(binding.entity ? *binding.entity : binding.path);
    }
    cancel();
    BOOST_LOG_TRIVIAL(warning) << "[K3 plate execution] objects=" << input.objects.size()
        << " instances=" << std::accumulate(input.objects.begin(), input.objects.end(), size_t(0),
            [](size_t total, const ExecutionObjectBinding &object) { return total + object.instances.size(); })
        << " events=" << input.plan.events.size() << " pauses=" << pauses.size()
        << " revision=" << stamp.revision << " state=ready";
    for (const auto &[filament, total] : totals)
        BOOST_LOG_TRIVIAL(info) << "K3 model execution: filament=" << filament + 1
            << ", entities=" << total.first << ", geometric_volume_mm3=" << total.second;
    return input;
}

} // namespace Slic3r::MultiDiameter
