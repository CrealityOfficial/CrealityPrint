#include "SupportRiskAnalysis.hpp"
#include "ClipperUtils.hpp"
#include "Geometry/ConvexHull.hpp"
#include "BoundingBox.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <numeric>
#include <set>
#include <unordered_set>

namespace Slic3r::SupportRisk {
namespace {
Vec2d  xy(const Point& p) { return Vec2d(unscale<double>(p.x()), unscale<double>(p.y())); }
double mm2(double a) { return a * SCALING_FACTOR * SCALING_FACTOR; }
bool   overlaps(const ExPolygon& a, const ExPolygon& b, double eps)
{
    return get_extents(a).overlap(get_extents(b)) && mm2(area(intersection_ex(a, b))) > eps;
}
// Signed polygon integrals preserve holes. Return area and area first moments.
std::array<double, 3> polygon_moment(const Polygon& p)
{
    double a = 0., x = 0., y = 0.;
    for (size_t i = 0, j = p.points.size() - 1; i < p.points.size(); j = i++) {
        Vec2d  u = xy(p.points[j]), v = xy(p.points[i]);
        double c = u.x() * v.y() - v.x() * u.y();
        a += c;
        x += (u.x() + v.x()) * c;
        y += (u.y() + v.y()) * c;
    }
    return {a / 2., x / 6., y / 6.};
}
ExPolygons footprint(const std::vector<Path>& paths, double close, const std::function<void()>& cancel)
{
    Polygons polygons;
    for (const auto& p : paths) {
        cancel();
        if (p.width_mm <= 0. || p.line.points.size() < 2)
            continue;
        auto q = offset(Polylines{p.line}, float(scale_(p.width_mm / 2.)), ClipperLib::jtRound, double(scale_(0.005)));
        append(polygons, std::move(q));
    }
    auto result = union_ex(polygons);
    if (close > 0.)
        result = offset_ex(offset_ex(result, float(scale_(close))), float(-scale_(close)));
    return result;
}
struct DepositionBottom
{
    double     z = 0.;
    ExPolygons regions;
};
struct ModelLanding
{
    size_t     model_node = 0;
    ExPolygons regions;
};
struct Node
{
    bool                          support = false;
    double                        z = 0., height = 0.;
    ExPolygon                     geom;
    Moment                        moment;
    std::vector<size_t>           parents;
    std::set<size_t>              roots;
    std::optional<size_t>         group;
    bool                          reliable = false, unsupported = false, plate = false;
    std::vector<DepositionBottom> bottoms;
    std::vector<ModelLanding>     landings;
};
struct DSU
{
    std::vector<size_t>              p;
    std::vector<Moment>              moments;
    std::vector<std::vector<size_t>> members;
    std::vector<bool>                reliable;
    explicit DSU(size_t n) : p(n), moments(n), members(n), reliable(n, false) { std::iota(p.begin(), p.end(), 0); }
    size_t root(size_t i)
    {
        while (p[i] != i) {
            p[i] = p[p[i]];
            i    = p[i];
        }
        return i;
    }
    void join(size_t i, size_t j)
    {
        i = root(i);
        j = root(j);
        if (i == j)
            return;
        if (members[i].size() < members[j].size())
            std::swap(i, j);
        p[j] = i;
        moments[i] += moments[j];
        members[i].insert(members[i].end(), members[j].begin(), members[j].end());
        members[j].clear();
        reliable[i] = reliable[i] || reliable[j];
    }
};
struct Contact
{
    size_t     model, support;
    ExPolygons patch;
};
bool set_intersects(const std::set<size_t>& a, const std::set<size_t>& b)
{
    auto i = a.begin(), j = b.begin();
    while (i != a.end() && j != b.end()) {
        if (*i == *j)
            return true;
        if (*i < *j)
            ++i;
        else
            ++j;
    }
    return false;
}
} // namespace

Moment integrate(const Path& path, double z, const ExPolygons* clip)
{
    Moment result;
    if (path.mm3_per_mm <= 0.)
        return result;
    Polylines pieces = clip ? intersection_pl(Polylines{path.line}, *clip) : Polylines{path.line};
    for (const auto& line : pieces)
        for (size_t i = 1; i < line.points.size(); ++i) {
            Vec2d  a = xy(line.points[i - 1]), b = xy(line.points[i]);
            double v = (a - b).norm() * path.mm3_per_mm;
            result.volume += v;
            result.first += v * Vec3d((a.x() + b.x()) / 2., (a.y() + b.y()) / 2., z - path.height_mm / 2.);
        }
    return result;
}

EdgeResult evaluate(const ExPolygons& base, const Moment& combined, const Options& options)
{
    EdgeResult r;
    if (combined.volume <= 0. || !combined.first.allFinite()) {
        r.reason = "InvalidVolume";
        return r;
    }
    double A = 0., px = 0., py = 0.;
    for (const auto& e : base) {
        auto add = [&](const Polygon& p, double sign) {
            if (p.points.size() < 3)
                return;
            auto   m = polygon_moment(p);
            double s = (m[0] >= 0 ? 1. : -1.) * sign;
            A += s * m[0];
            px += s * m[1];
            py += s * m[2];
        };
        add(e.contour, 1.);
        for (const auto& h : e.holes)
            add(h, -1.);
    }
    auto hull = Geometry::convex_hull(base);
    if (A <= 1e-10 || hull.points.size() < 3) {
        r.reason = "DegenerateBase";
        return r;
    }
    r.area_mm2    = A;
    r.base_center = Vec2d(px / A, py / A);
    Vec2d  C      = (combined.first / combined.volume).head<2>();
    double peak = 0., max_signed = -std::numeric_limits<double>::infinity();
    for (size_t i = 0; i < hull.points.size(); ++i) {
        Vec2d a = xy(hull.points[i]), b = xy(hull.points[(i + 1) % hull.points.size()]), e = b - a;
        if (e.norm() < 1e-10)
            continue;
        Vec2d n(e.y(), -e.x());
        n.normalize();
        if (n.dot(r.base_center - a) > 0.)
            n = -n;
        double boundary = n.dot(a), d = n.dot(C) - boundary, J = A * (boundary - n.dot(r.base_center));
        if (J <= 1e-12 || !std::isfinite(J)) {
            r.reason = "DegenerateBase";
            return r;
        }
        double K = combined.volume * std::max(0., d) / J;
        if (K > peak || (peak == 0. && d > max_signed)) {
            peak         = K;
            r.outside_mm = std::max(0., d);
            r.J_mm3      = J;
            r.normal     = n;
        }
        max_signed = std::max(max_signed, d);
    }
    r.signed_margin_mm = -max_signed;
    r.outside_base     = max_signed > 1e-6;
    r.K_mm             = r.outside_base ? peak : 0.;
    r.evaluation       = r.outside_base && *r.K_mm >= options.eccentric_threshold_mm ? Evaluation::HighRisk : Evaluation::NotMatched;
    r.reason           = "Evaluated";
    return r;
}

std::optional<double> payload_offset_ratio(const EdgeResult& edge, const Moment& model, const Moment& support)
{
    if (model.volume <= 0. || support.volume <= 0. || edge.area_mm2 <= 0. || edge.J_mm3 <= 0.)
        return {};
    const Vec2d  displacement = (model.first / model.volume - support.first / support.volume).head<2>();
    const double ratio        = edge.normal.dot(displacement) / (edge.J_mm3 / edge.area_mm2);
    return std::isfinite(ratio) ? std::optional<double>(ratio) : std::nullopt;
}

EdgeResult evaluate_payload(const ExPolygons& base, const Moment& model, const Moment& support, const Options& options)
{
    Moment combined = model;
    combined += support;
    return evaluate(base, combined, options);
}

// A wide tree base can conceal a locally overloaded interface. Keep the original
// base K and margin for diagnostics, even when a separate contact test fires.
static void check_island_contacts(Evidence& e, double first_z, double last_z, bool unbraced_plate, const Options& options)
{
    if (e.edge.evaluation != Evaluation::NotMatched || e.contacts.empty() || e.model.volume <= 0.)
        return;

    if (unbraced_plate) {
        const EdgeResult local = evaluate(e.contacts, e.model, options);
        if (local.outside_base && local.K_mm && *local.K_mm >= Options::contact_threshold_mm) {
            e.edge.evaluation = Evaluation::HighRisk;
            e.edge.reason     = "EccentricIslandContact";
            return;
        }
    }

    // At high Z a small contact span can leave a growing island vulnerable
    // even with a centered load. New contact resets the free growth interval.
    if (e.z - last_z + options.z_epsilon_mm < Options::min_free_growth_mm)
        return;
    const double hull_area = mm2(Geometry::convex_hull(e.contacts).area());
    if (hull_area > options.overlap_epsilon_mm2 && first_z >= Options::contact_height_ratio * std::sqrt(hull_area)) {
        e.edge.evaluation = Evaluation::HighRisk;
        e.edge.reason     = "TallIslandContact";
    }
}

Analysis analyze(const IndependentIslands::Analysis& broad, const Input& input, const Options& options, const std::function<void()>& cancel)
{
    auto     start = std::chrono::steady_clock::now();
    Analysis out;
    out.options           = options;
    out.base_influence_mm = input.base_influence_mm;
    for (const auto& g : broad.island_groups)
        if (g.candidate) {
            GroupResult r;
            r.group  = g.id;
            r.reason = "NoMatchingContact";
            out.groups.push_back(r);
        }
    out.candidate_count = out.groups.size();
    auto finish         = [&]() {
        out.high_risk_count = out.unresolved_count = out.not_applicable_count = 0;
        for (auto& g : out.groups) {
            if (g.evaluation == Evaluation::HighRisk)
                ++out.high_risk_count;
            else if (g.evaluation == Evaluation::Unevaluable)
                ++out.unresolved_count;
            else if (g.evaluation == Evaluation::NotApplicable)
                ++out.not_applicable_count;
        }
        out.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        return out;
    };
    if (out.groups.empty())
        return finish();
    std::string unsupported = input.unsupported_reason;
    if (broad.status != IndependentIslands::Status::Complete)
        unsupported = "InvalidBroadPhase";
    if (input.support.empty() && unsupported.empty())
        unsupported = "NoSupport";
    if (!unsupported.empty()) {
        for (auto& g : out.groups)
            g.reason = unsupported;
        return finish();
    }
    std::vector<Node>                     nodes;
    std::set<double>                      model_path_layers;
    std::map<double, std::vector<size_t>> model_layers, support_layers, layer_events;
    nodes.reserve(broad.nodes.size() + input.support.size() * 12);
    auto build_model_nodes = [&]() {
        // Preserve exact broad-phase model IDs. The volume source is paths, not solid slices.
        for (size_t i = 0; i < broad.nodes.size(); ++i) {
            const auto& n = broad.nodes[i];
            const auto& l = broad.slices[n.layer];
            Node        v;
            v.z        = l.print_z;
            v.height   = l.height;
            v.geom     = l.regions[n.region];
            v.parents  = n.parents;
            v.group    = n.island_group;
            v.reliable = n.state != IndependentIslands::State::Independent;
            nodes.push_back(std::move(v));
            model_layers[l.print_z].push_back(i);
            layer_events[l.print_z].push_back(i);
        }
    };
    build_model_nodes();

    auto assign_model_paths = [&]() {
        for (const auto& layer : input.model) {
            cancel();
            auto it = model_layers.lower_bound(layer.print_z - options.z_epsilon_mm);
            if (it == model_layers.end() || std::abs(it->first - layer.print_z) > options.z_epsilon_mm)
                continue;
            model_path_layers.insert(it->first);
            for (size_t i : it->second)
                nodes[i].unsupported = layer.unsupported;
            std::map<size_t, std::map<double, std::vector<Path>>> paths_by_model_node;
            for (const auto& path : layer.paths) {
                auto                box = get_extents(path.line);
                std::vector<size_t> candidates;
                for (size_t i : it->second)
                    if (box.overlap(get_extents(nodes[i].geom)))
                        candidates.push_back(i);
                if (candidates.size() == 1) {
                    nodes[candidates[0]].moment += integrate(path, layer.print_z);
                    paths_by_model_node[candidates[0]][path.height_mm].push_back(path);
                } else
                    for (size_t i : candidates) {
                        ExPolygons clip{nodes[i].geom};
                        nodes[i].moment += integrate(path, layer.print_z, &clip);
                        for (auto& line : intersection_pl(Polylines{path.line}, clip)) {
                            Path piece = path;
                            piece.line = std::move(line);
                            paths_by_model_node[i][path.height_mm].push_back(std::move(piece));
                        }
                    }
            }
            // Compensated extrusion can protrude beyond its raw slice. Preserve its
            // actual bead footprint once ownership is established.
            for (const auto& owner : paths_by_model_node)
                for (const auto& part : owner.second) {
                    auto material = footprint(part.second, options.geometry_close_mm, cancel);
                    if (!material.empty())
                        nodes[owner.first].bottoms.push_back({layer.print_z - part.first, std::move(material)});
                }
        }
    };
    assign_model_paths();
    auto build_support_nodes = [&]() {
        // Support bead components; the first layer never merges unrelated structural roots.
        for (const auto& layer : input.support) {
            cancel();
            auto                pieces = footprint(layer.paths, options.geometry_close_mm, cancel);
            std::vector<size_t> support_node_ids;
            for (auto& p : pieces) {
                Node n;
                n.support     = true;
                n.z           = layer.print_z;
                n.height      = layer.height;
                n.geom        = std::move(p);
                n.unsupported = layer.unsupported;
                support_node_ids.push_back(nodes.size());
                nodes.push_back(std::move(n));
            }
            for (const auto& path : layer.paths) {
                auto                box = get_extents(path.line);
                std::vector<size_t> candidates;
                for (size_t i : support_node_ids)
                    if (box.overlap(get_extents(nodes[i].geom)))
                        candidates.push_back(i);
                if (candidates.size() == 1)
                    nodes[candidates[0]].moment += integrate(path, layer.print_z);
                else
                    for (size_t i : candidates) {
                        ExPolygons clip{nodes[i].geom};
                        nodes[i].moment += integrate(path, layer.print_z, &clip);
                    }
            }
            // A merged SupportLayer stores the minimum height, while its paths
            // may have several actual deposition bottoms. Match each real bottom.
            std::map<double, std::vector<Path>> paths_by_height;
            for (const auto& path : layer.paths)
                paths_by_height[path.height_mm].push_back(path);
            for (const auto& part : paths_by_height) {
                auto         material = footprint(part.second, options.geometry_close_mm, cancel);
                const double bottom   = layer.print_z - part.first;
                auto         lower    = support_layers.lower_bound(bottom - options.z_epsilon_mm);
                for (size_t i : support_node_ids) {
                    auto patch = intersection_ex(material, ExPolygons{nodes[i].geom});
                    if (patch.empty())
                        continue;
                    nodes[i].bottoms.push_back({bottom, std::move(patch)});
                    if (std::abs(bottom) < options.z_epsilon_mm)
                        nodes[i].plate = true;
                    if (lower != support_layers.end() && std::abs(lower->first - bottom) <= options.z_epsilon_mm)
                        for (size_t j : lower->second)
                            if (mm2(area(intersection_ex(nodes[i].bottoms.back().regions, ExPolygons{nodes[j].geom}))) >
                                options.overlap_epsilon_mm2)
                                nodes[i].parents.push_back(j);
                }
            }
            for (size_t i : support_node_ids) {
                auto& n = nodes[i];
                std::sort(n.parents.begin(), n.parents.end());
                n.parents.erase(std::unique(n.parents.begin(), n.parents.end()), n.parents.end());
                if (n.plate) {
                } else if (n.parents.empty() || std::all_of(n.parents.begin(), n.parents.end(), [&](size_t j) { return nodes[j].plate; }))
                    n.roots.insert(i);
                else
                    for (size_t j : n.parents)
                        n.roots.insert(nodes[j].roots.begin(), nodes[j].roots.end());
                layer_events[n.z].push_back(i);
            }
            support_layers[layer.print_z] = std::move(support_node_ids);
        }
    };
    build_support_nodes();
    std::vector<Contact>                  contacts;
    std::map<double, std::vector<size_t>> contact_events;
    auto                                  match_model_support_contacts = [&]() {
        for (const auto& level : model_layers)
            for (size_t m : level.second) {
                cancel();
                const auto& n = nodes[m];
                for (const auto& bottom : n.bottoms) {
                    const double expected = bottom.z - input.top_gap_mm;
                    auto         it       = support_layers.lower_bound(expected - options.z_epsilon_mm);
                    if (it != support_layers.end() && std::abs(it->first - expected) <= options.z_epsilon_mm)
                        for (size_t s : it->second) {
                            auto patch = intersection_ex(bottom.regions, ExPolygons{nodes[s].geom});
                            if (mm2(area(patch)) > options.overlap_epsilon_mm2) {
                                contact_events[n.z].push_back(contacts.size());
                                contacts.push_back({m, s, std::move(patch)});
                            }
                        }
                }
            }
    };
    match_model_support_contacts();
    auto match_support_model_landings = [&]() {
        // Geometry is immutable; do not recompute the same model landing for
        // every candidate and every later height.
        for (auto& n : nodes)
            if (n.support)
                for (const auto& bottom : n.bottoms) {
                    const double expected = bottom.z - input.bottom_gap_mm;
                    auto         landing  = model_layers.lower_bound(expected - options.z_epsilon_mm);
                    if (landing != model_layers.end() && std::abs(landing->first - expected) <= options.z_epsilon_mm)
                        for (size_t m : landing->second)
                            if (get_extents(n.geom).overlap(get_extents(nodes[m].geom))) {
                                auto patch = intersection_ex(bottom.regions, ExPolygons{nodes[m].geom});
                                if (mm2(area(patch)) > options.overlap_epsilon_mm2)
                                    n.landings.push_back({m, std::move(patch)});
                            }
                }
    };
    // A passing branch may overlap the model in XY even when it can only root on the plate.
    if (!input.support_on_build_plate_only)
        match_support_model_landings();
    auto evaluate_layer_events = [&]() {
        DSU                 connectivity(nodes.size());
        std::vector<size_t> active_support, active_contacts;
        for (const auto& level : layer_events) {
            cancel();
            double z = level.first;
            for (size_t i : level.second) {
                connectivity.moments[i]  = nodes[i].moment;
                connectivity.members[i]  = {i};
                connectivity.reliable[i] = nodes[i].reliable;
                for (size_t j : nodes[i].parents)
                    if (!nodes[i].support)
                        connectivity.join(i, j);
                if (nodes[i].support)
                    active_support.push_back(i);
            }
            auto layer_contacts = contact_events.find(z);
            if (layer_contacts != contact_events.end())
                append(active_contacts, layer_contacts->second);
            std::set<size_t> candidate_components;
            auto             model_layer = model_layers.find(z);
            if (model_layer == model_layers.end())
                continue;
            for (size_t i : model_layer->second)
                if (nodes[i].group && broad.island_groups[*nodes[i].group].candidate && !connectivity.reliable[connectivity.root(i)])
                    candidate_components.insert(connectivity.root(i));
            std::set<size_t> evaluated_components;
            for (size_t component : candidate_components) {
                if (evaluated_components.count(component))
                    continue;
                std::set<size_t> model_components{component}, roots;
                bool             changed = true;
                while (changed) {
                    changed = false;
                    for (size_t ci : active_contacts) {
                        const auto& c = contacts[ci];
                        if (model_components.count(connectivity.root(c.model))) {
                            size_t before = roots.size();
                            roots.insert(nodes[c.support].roots.begin(), nodes[c.support].roots.end());
                            changed |= before != roots.size();
                        }
                    }
                    for (size_t i : active_support)
                        if (set_intersects(roots, nodes[i].roots)) {
                            size_t before = roots.size();
                            roots.insert(nodes[i].roots.begin(), nodes[i].roots.end());
                            changed |= before != roots.size();
                        }
                    for (size_t ci : active_contacts) {
                        const auto& c = contacts[ci];
                        if (!connectivity.reliable[connectivity.root(c.model)] && set_intersects(roots, nodes[c.support].roots))
                            changed |= model_components.insert(connectivity.root(c.model)).second;
                    }
                }
                evaluated_components.insert(model_components.begin(), model_components.end());
                Evidence e;
                e.z = z;
                e.roots.assign(roots.begin(), roots.end());
                std::set<size_t> group_ids;
                bool             has_unsupported_paths = false, has_missing_paths = false;
                for (size_t m : model_components) {
                    e.model += connectivity.moments[m];
                    for (size_t i : connectivity.members[m]) {
                        has_unsupported_paths |= nodes[i].unsupported;
                        has_missing_paths |= !model_path_layers.count(nodes[i].z);
                        if (nodes[i].group && broad.island_groups[*nodes[i].group].candidate)
                            group_ids.insert(*nodes[i].group);
                    }
                }
                e.groups.assign(group_ids.begin(), group_ids.end());
                ExPolygons       first, base_reach, model_anchors;
                std::set<size_t> plate_nodes;
                bool             is_model_anchored = false, has_missing_anchor = false, has_reliable_brace = false;
                for (size_t i : active_support)
                    if (set_intersects(roots, nodes[i].roots)) {
                        const auto& n = nodes[i];
                        has_unsupported_paths |= n.unsupported;
                        e.support += n.moment;
                        {
                            bool found = false;
                            for (const auto& landing : n.landings)
                                if (connectivity.reliable[connectivity.root(landing.model_node)]) {
                                    append(model_anchors, landing.regions);
                                    found = true;
                                }
                            is_model_anchored |= found;
                            has_missing_anchor |= n.parents.empty() && !found;
                        }
                        for (size_t j : n.parents)
                            if (nodes[j].plate) {
                                plate_nodes.insert(j);
                                auto q = offset_ex(n.geom, float(scale_(input.base_influence_mm)));
                                append(base_reach, std::move(q));
                            }
                    }
                for (size_t i : plate_nodes)
                    first.push_back(nodes[i].geom);
                e.base = intersection_ex(union_ex(first), union_ex(base_reach));
                // Model landings provide contacts, but no calibrated adhesion.
                const bool has_model_landing = !model_anchors.empty();
                const auto plate_base        = e.base;
                append(e.base, std::move(model_anchors));
                e.base = union_ex(e.base);
                // Restrict shared first-layer mass to the plate anchor geometry only.
                if (!plate_base.empty())
                    for (const auto& layer : input.support)
                        if (std::abs(layer.print_z - layer.height) < options.z_epsilon_mm)
                            for (const auto& path : layer.paths)
                                e.support += integrate(path, layer.print_z, &plate_base);
                double first_contact_z = z, last_contact_z = 0.;
                for (size_t ci : active_contacts) {
                    const auto& c = contacts[ci];
                    if (model_components.count(connectivity.root(c.model))) {
                        first_contact_z = std::min(first_contact_z, nodes[c.model].z);
                        last_contact_z  = std::max(last_contact_z, nodes[c.model].z);
                        append(e.contacts, c.patch);
                    }
                    if (set_intersects(roots, nodes[c.support].roots) && connectivity.reliable[connectivity.root(c.model)])
                        has_reliable_brace = true;
                }
                e.contacts        = union_ex(e.contacts);
                is_model_anchored = is_model_anchored && has_model_landing;
                e.anchor_mode     = is_model_anchored ? (plate_nodes.empty() ? "model" : "mixed") :
                                                        (plate_nodes.empty() ? "unresolved" : "plate");
                Moment combined   = e.model;
                combined += e.support;
                if (combined.volume > 0.)
                    e.center = combined.first / combined.volume;
                const auto unconstrained = evaluate_payload(e.base, e.model, e.support, options);
                e.payload_ratio          = payload_offset_ratio(unconstrained, e.model, e.support);
                if (has_missing_paths)
                    e.edge.reason = "IncompletePrerequisites";
                else if (has_unsupported_paths)
                    e.edge.reason = "UnsupportedExtrusion";
                else if (e.model.volume <= 0.) {
                    // A raw slice may precede its first printable bead.
                    e.edge.evaluation = Evaluation::NotMatched;
                    e.edge.K_mm       = 0.;
                    e.edge.reason     = "NoDepositedCandidateMaterial";
                } else if (roots.empty() && std::any_of(input.support.begin(), input.support.end(),
                                                        [&](const LayerInput& l) { return l.print_z <= z && l.unsupported; }))
                    e.edge.reason = "UnsupportedExtrusion";
                else if (roots.empty()) {
                    // Complete deposited-path input proves there is no load-bearing
                    // tree associated at this height. Keep the broad candidate.
                    e.edge.evaluation = Evaluation::NotApplicable;
                    e.edge.reason     = "NoLoadBearingSupport";
                } else if (has_missing_anchor && e.base.empty())
                    e.edge.reason = "UnresolvedSupportLanding";
                else if (is_model_anchored) {
                    if (unconstrained.evaluation == Evaluation::NotMatched) {
                        e.edge = unconstrained;
                        if (!unconstrained.outside_base)
                            e.edge.reason = "InsideSupportingContacts";
                    } else
                        e.edge.reason = "UnsupportedAnchorMode";
                } else if (has_reliable_brace) {
                    // Ignoring an extra passive restraint gives a conservative
                    // gravity/adhesion check. An unconstrained hit stays unresolved.
                    if (unconstrained.evaluation == Evaluation::NotMatched) {
                        e.edge        = unconstrained;
                        e.edge.reason = "BelowThresholdWithoutBrace";
                    } else
                        e.edge.reason = "ReliableModelBrace";
                } else
                    e.edge = unconstrained;
                if (e.edge.evaluation == Evaluation::Unevaluable || e.edge.evaluation == Evaluation::NotApplicable) {
                    const auto evaluation = e.edge.evaluation;
                    auto       reason     = e.edge.reason;
                    e.edge                = unconstrained;
                    e.edge.evaluation     = evaluation;
                    e.edge.K_mm.reset();
                    e.edge.reason = std::move(reason);
                }
                // A shared contact set cannot identify which of several islands
                // is at risk. Never propagate a local hit across such a set.
                if (group_ids.size() == 1 && model_components.size() == 1 && !plate_nodes.empty())
                    check_island_contacts(e, first_contact_z, last_contact_z, !is_model_anchored && !has_reliable_brace, options);
                e.edge.unconstrained_K_mm = unconstrained.K_mm;
                for (auto& result : out.groups)
                    if (group_ids.count(result.group)) {
                        if (e.edge.evaluation == Evaluation::NotApplicable) {
                            ++result.not_applicable_layers;
                            if (!result.evaluated_layers && !result.unresolved_layers) {
                                result.evaluation = Evaluation::NotApplicable;
                                result.reason     = e.edge.reason;
                            }
                            continue;
                        }
                        if (e.edge.evaluation == Evaluation::Unevaluable) {
                            ++result.unresolved_layers;
                            if (!result.evaluated_layers)
                                result.reason = e.edge.reason;
                            continue;
                        }
                        ++result.evaluated_layers;
                        if (result.evaluation != Evaluation::HighRisk) {
                            result.evaluation = Evaluation::NotMatched;
                            result.reason     = "Evaluated";
                        }
                        if (!result.peak_K || *e.edge.K_mm > *result.peak_K) {
                            result.peak_K = e.edge.K_mm;
                            result.peak_z = z;
                        }
                        if (e.edge.evaluation == Evaluation::HighRisk) {
                            result.evaluation = Evaluation::HighRisk;
                            if (!result.first_hit_z) {
                                result.first_hit_z = z;
                                result.reason      = e.edge.reason;
                            }
                        }
                    }
                out.evidence.push_back(std::move(e));
            }
        }
    };
    evaluate_layer_events();
    // A partial interval cannot silently certify an otherwise unresolved group.
    for (auto& g : out.groups)
        if (g.evaluation != Evaluation::HighRisk && g.unresolved_layers) {
            g.evaluation = Evaluation::Unevaluable;
            if (g.evaluated_layers)
                g.reason = "IncompleteEvaluation";
        }
    return finish();
}

ExPolygons protection_regions(const IndependentIslands::Analysis& broad, const Analysis& risk, double z)
{
    ExPolygons regions;
    for (const auto& zone : protection_zones(broad, risk, z))
        regions.insert(regions.end(), zone.regions.begin(), zone.regions.end());
    return union_ex(regions);
}

std::vector<ProtectionRamp> protection_ramps(const IndependentIslands::Analysis& broad, const Analysis& risk)
{
    std::vector<ProtectionRamp> ramps;
    if (broad.status != IndependentIslands::Status::Complete)
        return ramps;
    for (const auto& result : risk.groups) {
        if (result.evaluation != Evaluation::HighRisk)
            continue;
        const auto group = std::find_if(broad.island_groups.begin(), broad.island_groups.end(),
                                        [&](const IndependentIslands::IslandGroup& g) { return g.id == result.group; });
        if (group == broad.island_groups.end() || group->birth_layer >= broad.slices.size())
            continue;
        const double birth = broad.slices[group->birth_layer].print_z;
        if (!std::isfinite(birth))
            continue;
        // Missing/invalid timing must not postpone protection of a known high-risk group.
        const double hit = result.first_hit_z && std::isfinite(*result.first_hit_z) ? std::max(birth, *result.first_hit_z) : birth;
        ramps.push_back({result.group, birth, hit});
    }
    return ramps;
}

double protection_progress(double z, double start, double full)
{
    if (!std::isfinite(z) || !std::isfinite(start) || !std::isfinite(full) || full <= start)
        return 1.;
    return std::clamp((z - start) / (full - start), 0., 1.);
}

std::vector<ProtectionZone> protection_zones(const IndependentIslands::Analysis& broad, const Analysis& risk, double z)
{
    std::vector<ProtectionZone> zones;
    if (broad.status != IndependentIslands::Status::Complete || !std::isfinite(z))
        return zones;
    const auto layer = std::lower_bound(broad.slices.begin(), broad.slices.end(), z - 0.003,
                                        [](const IndependentIslands::Slice& s, double value) { return s.print_z < value; });
    if (layer == broad.slices.end() || std::abs(layer->print_z - z) > 0.003)
        return zones;
    const size_t li = size_t(layer - broad.slices.begin());
    if (li + 1 >= broad.layer_offsets.size())
        return zones;
    std::map<size_t, size_t> zone_ids;
    for (const auto& ramp : protection_ramps(broad, risk)) {
        zone_ids.emplace(ramp.group, zones.size());
        zones.push_back({ramp.group, {}, protection_progress(layer->print_z, ramp.start_z, ramp.full_z)});
    }
    for (size_t i = broad.layer_offsets[li]; i < broad.layer_offsets[li + 1]; ++i) {
        const auto& n = broad.nodes[i];
        if (n.state == IndependentIslands::State::Independent && n.island_group) {
            const auto zone = zone_ids.find(*n.island_group);
            if (zone != zone_ids.end())
                zones[zone->second].regions.push_back(layer->regions[n.region]);
        }
    }
    for (auto& zone : zones)
        zone.regions = union_ex(zone.regions);
    zones.erase(std::remove_if(zones.begin(), zones.end(), [](const ProtectionZone& zone) { return zone.regions.empty(); }), zones.end());
    return zones;
}

bool protection_intersects(const Polyline& path, const ExPolygons& regions, double width)
{
    if (path.points.size() < 2 || regions.empty())
        return false;
    // Include compensated outer beads whose centerline lies just outside the raw slice.
    const auto mask = width > 0. ? offset_ex(regions, float(scale_(width / 2. + 0.001))) : regions;
    if (!get_extents(path).overlap(get_extents(mask)))
        return false;
    return !intersection_pl(Polylines{path}, mask).empty();
}

double progressive_factor(double factor, double progress)
{
    if (!std::isfinite(factor) || factor < 0. || factor >= 1.)
        return 1.;
    if (!std::isfinite(progress))
        return factor;
    const double p = std::clamp(progress, 0., 1.);
    return (1. - p) + p * factor;
}

double protection_factor(const Polyline& path, const std::vector<ProtectionZone>& zones, double factor, double width)
{
    if (!std::isfinite(factor) || factor < 0. || factor >= 1.)
        return 1.;
    double selected = 1.;
    for (const auto& zone : zones) {
        const double candidate = progressive_factor(factor, zone.progress);
        if (candidate < selected && protection_intersects(path, zone.regions, width))
            selected = candidate;
    }
    return selected;
}

double protected_acceleration(double current, double normal, double factor)
{
    if (current <= 0. || normal <= 0. || !std::isfinite(factor) || factor < 0. || factor >= 1.)
        return current;
    // An existing lower role/machine limit must never be raised. Avoid zero, which
    // means "do not emit an acceleration command" to the G-code writer.
    return std::min(current, std::max(1., normal * factor));
}

} // namespace Slic3r::SupportRisk
