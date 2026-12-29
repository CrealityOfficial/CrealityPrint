#include "SurfacePaintHierarchy.hpp"

#include <array>
#include <cassert>
#include <stdexcept>
#include <vector>

namespace Slic3r {
namespace {

SurfacePaintDyadicBarycentric doubled(const SurfacePaintDyadicBarycentric& value)
{
    return {{{value.numerator[0] * 2u, value.numerator[1] * 2u, value.numerator[2] * 2u}}};
}

SurfacePaintDyadicBarycentric midpoint(const SurfacePaintDyadicBarycentric& first, const SurfacePaintDyadicBarycentric& second)
{
    return {
        {{first.numerator[0] + second.numerator[0], first.numerator[1] + second.numerator[1], first.numerator[2] + second.numerator[2]}}};
}

bool at_least_half(uint64_t numerator, uint64_t denominator)
{
    // numerator >= denominator / 2 without multiplying numerator. Avoiding the
    // multiplication keeps lookup valid for the complete uint64_t rational
    // input range rather than introducing an otherwise unnecessary overflow.
    return numerator >= denominator - numerator;
}

} // namespace

bool surface_paint_subdivision_child_triangle(const SurfacePaintDyadicTriangle& parent,
                                              SurfacePaintSubdivision           split,
                                              SurfacePaintChild                 child,
                                              SurfacePaintDyadicTriangle&       out_triangle)
{
    const auto ordinal = static_cast<uint8_t>(child);
    if (ordinal >= surface_paint_subdivision_child_count(split) || parent.level >= kSurfacePaintMaxLevel)
        return false;
    const auto                 special = surface_paint_subdivision_special_side(split);
    const auto&                a       = parent.vertices[special];
    const auto&                b       = parent.vertices[(special + 1) % 3];
    const auto&                c       = parent.vertices[(special + 2) % 3];
    SurfacePaintDyadicTriangle result;
    result.level = parent.level + 1;
    switch (surface_paint_subdivision_split_sides(split)) {
    case 1:
        if (ordinal == 0)
            result.vertices = {doubled(a), doubled(b), midpoint(b, c)};
        else
            result.vertices = {midpoint(b, c), doubled(c), doubled(a)};
        break;
    case 2:
        if (ordinal == 0)
            result.vertices = {doubled(a), midpoint(a, b), midpoint(c, a)};
        else if (ordinal == 1)
            result.vertices = {midpoint(a, b), doubled(b), midpoint(c, a)};
        else
            result.vertices = {doubled(b), doubled(c), midpoint(c, a)};
        break;
    case 3:
        if (ordinal == 0)
            result.vertices = {doubled(a), midpoint(a, b), midpoint(c, a)};
        else if (ordinal == 1)
            result.vertices = {midpoint(a, b), doubled(b), midpoint(b, c)};
        else if (ordinal == 2)
            result.vertices = {midpoint(b, c), doubled(c), midpoint(c, a)};
        else
            result.vertices = {midpoint(a, b), midpoint(b, c), midpoint(c, a)};
        break;
    default: return false;
    }
    out_triangle = result;
    return true;
}

bool surface_paint_subdivision_select_child(SurfacePaintSubdivision                split,
                                            const SurfacePaintRationalBarycentric& point,
                                            SurfacePaintChild&                     out_child,
                                            SurfacePaintRationalBarycentric&       out_local)
{
    if (!surface_paint_subdivision_is_valid(split) || !surface_paint_rational_barycentric_is_valid(point))
        return false;
    const auto              special = surface_paint_subdivision_special_side(split);
    const auto              a = point.numerator[special], b = point.numerator[(special + 1) % 3], c = point.numerator[(special + 2) % 3];
    const auto              d = point.denominator;
    std::array<uint64_t, 3> local;
    uint8_t                 ordinal;
    // The inequalities ensure each doubled coordinate fits in the unchanged
    // denominator, including UINT64_MAX. Each equality belongs to the first child.
    if (surface_paint_subdivision_split_sides(split) == 1) {
        if (b >= c) {
            ordinal = 0;
            local   = {a, b - c, c + c};
        } else {
            ordinal = 1;
            local   = {b + b, c - b, a};
        }
    } else if (at_least_half(a, d)) {
        ordinal = 0;
        local   = {a - (d - a), b + b, c + c};
    } else if (surface_paint_subdivision_split_sides(split) == 2) {
        if (a >= c) {
            ordinal = 1;
            local   = {(a - c) + (a - c), b - (a - c), c + c};
        } else {
            ordinal = 2;
            local   = {b, c - a, a + a};
        }
    } else if (at_least_half(b, d)) {
        ordinal = 1;
        local   = {a + a, b - (d - b), c + c};
    } else if (at_least_half(c, d)) {
        ordinal = 2;
        local   = {b + b, c - (d - c), a + a};
    } else {
        ordinal = 3;
        local   = {d - c - c, d - a - a, d - b - b};
    }
    out_child = static_cast<SurfacePaintChild>(ordinal);
    out_local = {local, d};
    return true;
}

bool surface_paint_child_is_valid(SurfacePaintChild child) { return static_cast<uint8_t>(child) < kSurfacePaintChildCount; }

bool surface_paint_rational_barycentric_is_valid(const SurfacePaintRationalBarycentric& point)
{
    if (point.denominator == 0u || point.numerator[0] > point.denominator)
        return false;
    const uint64_t after_first = point.denominator - point.numerator[0];
    if (point.numerator[1] > after_first)
        return false;
    return point.numerator[2] == after_first - point.numerator[1];
}

SurfacePaintCellKey surface_paint_root_cell_key(uint32_t facet_id) { return {facet_id, 0u, 0u}; }

bool surface_paint_child_cell_key(const SurfacePaintCellKey& parent, SurfacePaintChild child, SurfacePaintCellKey& out_child)
{
    if (!surface_paint_cell_key_is_valid(parent) || !surface_paint_child_is_valid(child) || parent.level >= kSurfacePaintMaxLevel)
        return false;

    SurfacePaintCellKey result = parent;
    result.child_path |= static_cast<uint64_t>(child) << (2u * parent.level);
    result.level = static_cast<uint16_t>(parent.level + 1u);
    out_child    = result;
    return true;
}

bool surface_paint_parent_cell_key(const SurfacePaintCellKey& child, SurfacePaintCellKey& out_parent)
{
    if (!surface_paint_cell_key_is_valid(child) || child.level == 0u)
        return false;

    SurfacePaintCellKey result = child;
    result.level               = static_cast<uint16_t>(child.level - 1u);
    if (result.level == 0u)
        result.child_path = 0u;
    else
        result.child_path &= (uint64_t{1u} << (2u * result.level)) - 1u;
    out_parent = result;
    return true;
}

bool surface_paint_cell_child_at_depth(const SurfacePaintCellKey& key, uint16_t depth, SurfacePaintChild& out_child)
{
    if (!surface_paint_cell_key_is_valid(key) || depth == 0u || depth > key.level)
        return false;
    out_child = static_cast<SurfacePaintChild>((key.child_path >> (2u * (depth - 1u))) & 0x3u);
    return true;
}

bool surface_paint_cell_is_ancestor(const SurfacePaintCellKey& ancestor, const SurfacePaintCellKey& descendant)
{
    if (!surface_paint_cell_key_is_valid(ancestor) || !surface_paint_cell_key_is_valid(descendant) ||
        ancestor.facet_id != descendant.facet_id || ancestor.level > descendant.level)
        return false;
    if (ancestor.level == 0u)
        return true;
    const uint64_t ancestor_mask = (uint64_t{1u} << (2u * ancestor.level)) - 1u;
    return (descendant.child_path & ancestor_mask) == ancestor.child_path;
}

bool surface_paint_cell_dyadic_triangle(const SurfacePaintCellKey& key, SurfacePaintDyadicTriangle& out_triangle)
{
    if (!surface_paint_cell_key_is_valid(key))
        return false;

    SurfacePaintDyadicTriangle result;
    result.level    = 0u;
    result.vertices = {{SurfacePaintDyadicBarycentric{{{1u, 0u, 0u}}}, SurfacePaintDyadicBarycentric{{{0u, 1u, 0u}}},
                        SurfacePaintDyadicBarycentric{{{0u, 0u, 1u}}}}};
    for (uint16_t depth = 1u; depth <= key.level; ++depth) {
        SurfacePaintChild child = SurfacePaintChild::Invalid;
        if (!surface_paint_cell_child_at_depth(key, depth, child))
            return false;
        if (!surface_paint_subdivision_child_triangle(result, SurfacePaintSubdivision::Red, child, result)) return false;
    }

    out_triangle = result;
    return true;
}

bool surface_paint_lookup_cell_key(uint32_t                               facet_id,
                                   uint16_t                               target_level,
                                   const SurfacePaintRationalBarycentric& point,
                                   SurfacePaintCellKey&                   out_key)
{
    if (target_level > kSurfacePaintMaxLevel || !surface_paint_rational_barycentric_is_valid(point))
        return false;

    SurfacePaintCellKey     result      = surface_paint_root_cell_key(facet_id);
    auto local = point;
    for (uint16_t level = 0u; level < target_level; ++level) {
        SurfacePaintChild child;
        if (!surface_paint_subdivision_select_child(SurfacePaintSubdivision::Red, local, child, local)) return false;
        SurfacePaintCellKey child_key;
        if (!surface_paint_child_cell_key(result, child, child_key))
            return false;
        result = child_key;
    }

    out_key = result;
    return true;
}

uint8_t surface_paint_triangle_selector_child_index(SurfacePaintChild child)
{
    // Version 1 intentionally mirrors TriangleSelector::perform_split() for a
    // three-side split. Keep this table explicit so future selector changes do
    // not silently alter persistence traversal.
    static constexpr std::array<uint8_t, kSurfacePaintChildCount> permutation{{0u, 1u, 2u, 3u}};
    return surface_paint_child_is_valid(child) ? permutation[static_cast<uint8_t>(child)] : kSurfacePaintInvalidChildIndex;
}

bool SurfacePaintHierarchyNodeSnapshot::operator==(const SurfacePaintHierarchyNodeSnapshot& other) const
{
    return key == other.key && kind == other.kind && state == other.state && subdivision == other.subdivision;
}

bool SurfacePaintHierarchySnapshot::operator==(const SurfacePaintHierarchySnapshot& other) const
{
    return snapshot_version == other.snapshot_version && default_state == other.default_state && nodes == other.nodes;
}

SurfacePaintSparseHierarchy::SurfacePaintSparseHierarchy(SurfacePaintState default_state) : m_default_state(default_state)
{
    if (!surface_paint_hierarchy_state_is_valid(default_state))
        throw std::invalid_argument("SurfacePaintSparseHierarchy requires a valid hierarchy state");
}

void SurfacePaintSparseHierarchy::materialize_reference_nodes()
{
    if (!m_compact) return;
    NodeMap candidate;
    for (const auto& node : m_compact->nodes)
        candidate.emplace_hint(candidate.end(), node.key, Node{node.kind, node.state, node.subdivision});
    m_nodes.swap(candidate);
    m_compact.reset();
}

bool SurfacePaintSparseHierarchy::find_node(const SurfacePaintCellKey& key, Node& out) const
{
    if (m_compact) {
        const auto found = std::lower_bound(m_compact->nodes.begin(), m_compact->nodes.end(), key,
            [](const SurfacePaintHierarchyNodeSnapshot& node, const SurfacePaintCellKey& target) { return node.key < target; });
        if (found == m_compact->nodes.end() || found->key != key) return false;
        out = {found->kind, found->state, found->subdivision};
    } else {
        const auto found = m_nodes.find(key);
        if (found == m_nodes.end()) return false;
        out = found->second;
    }
    return true;
}

SurfacePaintSparseHierarchy::NodeMap::iterator SurfacePaintSparseHierarchy::materialize(const SurfacePaintCellKey& key,
                                                                                        SurfacePaintSubdivision leaf_split)
{
    auto compact_source = m_compact;
    if (compact_source) {
        // An absent key below a uniform ancestor is materializable. An absent
        // key below an inactive ordinal must fail before any allocation.
        Node exact;
        SurfacePaintState inherited;
        if (!find_node(key, exact) && !resolve_visible_state(key, inherited))
            return m_nodes.end();
    }
    const auto root = surface_paint_root_cell_key(key.facet_id);
    bool inserted_root = false;
    // Only one pre-existing uniform ancestor can be modified on a mutable path.
    auto first_split = m_nodes.end();
    Node original;
    try {
        materialize_reference_nodes();
        first_split = m_nodes.end();
        auto insertion = m_nodes.try_emplace(root, Node{SurfacePaintHierarchyNodeKind::Uniform, m_default_state});
        auto current = insertion.first;
        inserted_root = insertion.second;
        for (;;) {
            const bool target = current->first == key;
            if (current->second.kind == SurfacePaintHierarchyNodeKind::Uniform &&
                (!target || leaf_split != SurfacePaintSubdivision::Invalid)) {
                if (first_split == m_nodes.end()) {
                    first_split = current;
                    original = current->second;
                }
                split_uniform(current, target ? leaf_split : SurfacePaintSubdivision::Red);
            }
            if (target) return current;
            SurfacePaintChild ordinal;
            SurfacePaintCellKey next;
            surface_paint_cell_child_at_depth(key, current->first.level + 1, ordinal);
            if (static_cast<uint8_t>(ordinal) >= surface_paint_subdivision_child_count(current->second.subdivision))
                return m_nodes.end(); // Existing adaptive parent, before any edits.
            surface_paint_child_cell_key(current->first, ordinal, next);
            current = m_nodes.find(next);
            if (current == m_nodes.end()) return current;
        }
    } catch (...) {
        if (compact_source) {
            m_nodes.clear();
            m_compact = std::move(compact_source);
        } else {
            if (first_split != m_nodes.end()) {
                erase_descendants(first_split->first);
                first_split->second = original;
            }
            if (inserted_root) m_nodes.erase(root);
        }
        throw;
    }
}

void SurfacePaintSparseHierarchy::split_uniform(NodeMap::iterator node, SurfacePaintSubdivision subdivision)
{
    assert(node != m_nodes.end() && node->second.kind == SurfacePaintHierarchyNodeKind::Uniform &&
           node->first.level < kSurfacePaintMaxLevel && surface_paint_subdivision_is_valid(subdivision));
    const SurfacePaintState inherited_state = node->second.state;
    for (uint8_t child_idx = 0u; child_idx < surface_paint_subdivision_child_count(subdivision); ++child_idx) {
        SurfacePaintCellKey child_key;
        surface_paint_child_cell_key(node->first, static_cast<SurfacePaintChild>(child_idx), child_key);
        m_nodes.emplace(child_key, Node{SurfacePaintHierarchyNodeKind::Uniform, inherited_state});
    }
    node->second.subdivision = subdivision;
    node->second.kind  = SurfacePaintHierarchyNodeKind::Mixed;
    node->second.state = SurfacePaintState::Invalid;
}

void SurfacePaintSparseHierarchy::erase_descendants(const SurfacePaintCellKey& key)
{
    // Cell-key order starts with facet_id and then level. Every descendant is
    // therefore at or after lower_bound(key), and no descendant can cross the
    // end of this facet. Restricting the scan is semantically identical while
    // preventing one local write/collapse from walking every other facet in a
    // multi-million-facet model.
    for (auto node = m_nodes.lower_bound(key);
         node != m_nodes.end() && node->first.facet_id == key.facet_id;) {
        if (node->first != key && surface_paint_cell_is_ancestor(key, node->first))
            node = m_nodes.erase(node);
        else
            ++node;
    }
}

bool SurfacePaintSparseHierarchy::refine(const SurfacePaintCellKey& key, SurfacePaintSubdivision subdivision)
{
    if (!surface_paint_subdivision_is_valid(subdivision) || !surface_paint_cell_key_is_valid(key) || key.level >= kSurfacePaintMaxLevel)
        return false;
    Node existing;
    if (find_node(key, existing) && existing.kind == SurfacePaintHierarchyNodeKind::Mixed)
        return true;
    return materialize(key, subdivision) != m_nodes.end();
}

bool SurfacePaintSparseHierarchy::write_uniform(const SurfacePaintCellKey& key, SurfacePaintState state)
{
    if (!surface_paint_cell_key_is_valid(key) || !surface_paint_hierarchy_state_is_valid(state))
        return false;
    NodeMap::iterator node = materialize(key);
    if (node == m_nodes.end())
        return false;

    erase_descendants(key);
    node               = m_nodes.find(key);
    node->second.subdivision = SurfacePaintSubdivision::Red;
    node->second.kind  = SurfacePaintHierarchyNodeKind::Uniform;
    node->second.state = state;
    return true;
}

bool SurfacePaintSparseHierarchy::write_leaf(const SurfacePaintCellKey& key, SurfacePaintState state)
{
    if (!surface_paint_cell_key_is_valid(key) || !surface_paint_hierarchy_state_is_valid(state))
        return false;
    Node existing;
    if (find_node(key, existing) && existing.kind == SurfacePaintHierarchyNodeKind::Mixed)
        return false;

    NodeMap::iterator node = materialize(key);
    if (node == m_nodes.end() || node->second.kind == SurfacePaintHierarchyNodeKind::Mixed)
        return false;
    node->second.state = state;
    return true;
}

bool SurfacePaintSparseHierarchy::resolve_visible_state(const SurfacePaintCellKey& key, SurfacePaintState& out_state) const
{
    if (!surface_paint_cell_key_is_valid(key))
        return false;

    SurfacePaintCellKey     current_key = surface_paint_root_cell_key(key.facet_id);
    Node current;
    if (!find_node(current_key, current)) {
        out_state = m_default_state;
        return true;
    }

    for (;;) {
        if (current.kind == SurfacePaintHierarchyNodeKind::Uniform) {
            out_state = current.state;
            return true;
        }
        if (current_key.level == key.level)
            return false;

        SurfacePaintChild   child = SurfacePaintChild::Invalid;
        SurfacePaintCellKey child_key;
        const uint16_t      next_depth = static_cast<uint16_t>(current_key.level + 1u);
        if (!surface_paint_cell_child_at_depth(key, next_depth, child) || !surface_paint_child_cell_key(current_key, child, child_key))
            return false;
        if (!find_node(child_key, current))
            return false;
        current_key = child_key;
    }
}

bool SurfacePaintSparseHierarchy::query(uint32_t                               facet_id,
                                        const SurfacePaintRationalBarycentric& point,
                                        SurfacePaintCellKey&                   out_key,
                                        SurfacePaintState&                     out_state) const
{
    auto local = point;
    if (!surface_paint_rational_barycentric_is_valid(local))
        return false;

    SurfacePaintCellKey     current_key = surface_paint_root_cell_key(facet_id);
    Node current;
    if (!find_node(current_key, current)) {
        out_key   = current_key;
        out_state = m_default_state;
        return true;
    }

    for (;;) {
        if (current.kind == SurfacePaintHierarchyNodeKind::Uniform) {
            out_key   = current_key;
            out_state = current.state;
            return true;
        }
        if (current_key.level >= kSurfacePaintMaxLevel)
            return false;

        SurfacePaintChild   child = SurfacePaintChild::Invalid;
        SurfacePaintCellKey child_key;
        if (!surface_paint_subdivision_select_child(current.subdivision, local, child, local) ||
            !surface_paint_child_cell_key(current_key, child, child_key))
            return false;
        if (!find_node(child_key, current))
            return false;
        current_key = child_key;
    }
}

bool SurfacePaintSparseHierarchy::cell_dyadic_triangle(const SurfacePaintCellKey& key, SurfacePaintDyadicTriangle& out_triangle) const
{
    if (!surface_paint_cell_key_is_valid(key)) return false;
    auto parent = surface_paint_root_cell_key(key.facet_id);
    SurfacePaintDyadicTriangle triangle;
    surface_paint_cell_dyadic_triangle(parent, triangle);
    for (uint16_t depth = 1; depth <= key.level; ++depth) {
        Node node;
        SurfacePaintChild ordinal;
        if (!find_node(parent, node) || node.kind != SurfacePaintHierarchyNodeKind::Mixed ||
            !surface_paint_cell_child_at_depth(key, depth, ordinal) ||
            !surface_paint_subdivision_child_triangle(triangle, node.subdivision, ordinal, triangle) ||
            !surface_paint_child_cell_key(parent, ordinal, parent)) return false;
    }
    out_triangle = triangle;
    return true;
}

bool SurfacePaintSparseHierarchy::collapse_recursive(const SurfacePaintCellKey& key)
{
    NodeMap::iterator node = m_nodes.find(key);
    if (node == m_nodes.end())
        return false;
    if (node->second.kind == SurfacePaintHierarchyNodeKind::Uniform) {
        if (key.level == 0u && node->second.state == m_default_state) {
            m_nodes.erase(node);
            return true;
        }
        return false;
    }

    bool                                                     changed = false;
    std::array<SurfacePaintCellKey, kSurfacePaintChildCount> children;
    const auto arity = surface_paint_subdivision_child_count(node->second.subdivision);
    for (uint8_t child_idx = 0u; child_idx < arity; ++child_idx) {
        if (!surface_paint_child_cell_key(key, static_cast<SurfacePaintChild>(child_idx), children[child_idx]))
            return changed;
        changed |= collapse_recursive(children[child_idx]);
    }

    SurfacePaintState uniform_state = SurfacePaintState::Invalid;
    for (size_t child_idx = 0u; child_idx < arity; ++child_idx) {
        const NodeMap::const_iterator child = m_nodes.find(children[child_idx]);
        if (child == m_nodes.end() || child->second.kind != SurfacePaintHierarchyNodeKind::Uniform)
            return changed;
        if (child_idx == 0u)
            uniform_state = child->second.state;
        else if (child->second.state != uniform_state)
            return changed;
    }

    erase_descendants(key);
    node               = m_nodes.find(key);
    node->second.subdivision = SurfacePaintSubdivision::Red;
    node->second.kind  = SurfacePaintHierarchyNodeKind::Uniform;
    node->second.state = uniform_state;
    if (key.level == 0u && uniform_state == m_default_state)
        m_nodes.erase(node);
    return true;
}

bool SurfacePaintSparseHierarchy::collapse_uniform_subtree(const SurfacePaintCellKey& key)
{
    if (!surface_paint_cell_key_is_valid(key))
        return false;
    // A compact value is already canonical; this operation cannot change it.
    if (m_compact) return false;
    return collapse_recursive(key);
}

void SurfacePaintSparseHierarchy::canonicalize()
{
    std::vector<SurfacePaintCellKey> roots;
    for (const auto& node : m_nodes) {
        if (node.first.level == 0u)
            roots.push_back(node.first);
    }
    for (const SurfacePaintCellKey& root : roots)
        collapse_recursive(root);
}

SurfacePaintHierarchySnapshot SurfacePaintSparseHierarchy::snapshot() const
{
    if (m_compact) return *m_compact;
    SurfacePaintSparseHierarchy canonical = *this;
    canonical.canonicalize();

    SurfacePaintHierarchySnapshot result;
    result.default_state = canonical.m_default_state;
    result.nodes.reserve(canonical.m_nodes.size());
    for (const auto& node : canonical.m_nodes) {
        result.nodes.push_back(
            {node.first, node.second.kind,
             node.second.kind == SurfacePaintHierarchyNodeKind::Uniform ? node.second.state : SurfacePaintState::Invalid, node.second.subdivision});
    }
    return result;
}

SurfacePaintHierarchySnapshot
SurfacePaintSparseHierarchy::snapshot_assuming_canonical() const
{
    if (m_compact) return *m_compact;
    SurfacePaintHierarchySnapshot result;
    result.default_state = m_default_state;
    result.nodes.reserve(m_nodes.size());
    for (const auto& node : m_nodes) {
        result.nodes.push_back(
            {node.first, node.second.kind,
             node.second.kind == SurfacePaintHierarchyNodeKind::Uniform ?
                 node.second.state : SurfacePaintState::Invalid, node.second.subdivision});
    }
    return result;
}

bool SurfacePaintSparseHierarchy::shares_canonical_snapshot(
    const SurfacePaintHierarchySnapshot& snapshot) const
{
    return m_compact && m_compact->snapshot_version == snapshot.snapshot_version &&
        m_compact->default_state == snapshot.default_state &&
        m_compact->nodes.shares_sequence_with(snapshot.nodes.begin(), snapshot.nodes.end());
}

bool SurfacePaintSparseHierarchy::replace_from_canonical_snapshot(
    const SurfacePaintHierarchySnapshot& snapshot)
{
    if (snapshot.default_state != m_default_state)
        return false;
    auto compact = std::allocate_shared<const SurfacePaintHierarchySnapshot>(
        SurfacePaintHostAllocator<SurfacePaintHierarchySnapshot, SurfacePaintHostMemoryKind::Directory>{}, snapshot);
    m_nodes.clear();
    m_compact = std::move(compact);
    return true;
}

uint64_t SurfacePaintSparseHierarchy::logical_hash() const
{
    return surface_paint_hierarchy_snapshot_logical_hash(snapshot());
}

} // namespace Slic3r
