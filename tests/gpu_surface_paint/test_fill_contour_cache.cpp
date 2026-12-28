#include "slic3r/GUI/GpuSurfacePaint/Integration/FillContourCache.hpp"
#include <iostream>
#include <stdexcept>

using namespace Slic3r;
using namespace Slic3r::GUI;
using Cache = GpuPaintFillContourCache;

static void require(bool ok, const char* message)
{
    if (!ok) throw std::runtime_error(message);
}

static void check_switching_and_empty_contours()
{
    Cache cache;
    const auto owner = std::make_shared<const uint8_t>(0u);
    const Cache::Key a{owner, 7u, 10u}, b{owner, 7u, 20u};
    size_t extractions = 0u;
    const auto resolve = [&](const Cache::Key& key) {
        if (const auto* hit = cache.find(key)) return hit;
        ++extractions;
        Cache::Edges edges;
        if (key.component == a.component)
            edges = {Vec2i32(4, 9), Vec2i32(9, 12)};
        return cache.store(key, edges, key.component == a.component ? 1684889u : 1022178u);
    };
    const auto* first_a = resolve(a);
    const auto* first_b = resolve(b);
    require(first_a && first_b && first_b->edges.empty(), "empty contour was not admitted");
    const auto* edge_data = first_a->edges.data();
    for (size_t i = 0u; i < 128u; ++i) {
        const auto* hit_a = resolve(a);
        const auto* hit_b = resolve(b);
        require(hit_a == first_a && hit_b == first_b && hit_a->edges.data() == edge_data,
            "A/B hover copied/replaced a cached contour");
        require(hit_a->edges.size() == 2u && hit_a->edges[0] == Vec2i32(4, 9) &&
            hit_a->selected_roots == 1684889u && hit_b->selected_roots == 1022178u,
            "cached exact contour/root metadata changed");
    }
    require(extractions == 2u && cache.entry_count() == 2u,
        "A/B hover repeated root traversal, including an empty contour");
}

static void check_lru_and_capacity_budget()
{
    Cache cache;
    const auto owner = std::make_shared<const uint8_t>(0u);
    const Cache::Key a{owner, 1u, 1u}, b{owner, 1u, 2u}, c{owner, 1u, 3u};
    Cache::Edges edges_a, edges_b, edges_c;
    edges_a.reserve(16u); edges_a.emplace_back(1, 2);
    edges_b.reserve(24u); edges_b.emplace_back(2, 3);
    edges_c.reserve(8u); edges_c.emplace_back(3, 4);
    const auto bytes_a = uint64_t(edges_a.capacity()) * sizeof(Vec2i32);
    const auto bytes_b = uint64_t(edges_b.capacity()) * sizeof(Vec2i32);
    const auto bytes_c = uint64_t(edges_c.capacity()) * sizeof(Vec2i32);
    const auto* data_a = edges_a.data();
    cache.set_limits(2u, bytes_a + bytes_b);
    const auto* stored_a = cache.store(a, edges_a, 1u);
    require(stored_a && stored_a->edges.data() == data_a && edges_a.empty(),
        "admission copied edges instead of transferring ownership");
    require(cache.store(b, edges_b, 2u) && cache.owned_bytes() == bytes_a + bytes_b,
        "budget counted logical size instead of allocated capacity");
    require(cache.find(a), "LRU touch missed a resident component");
    require(cache.store(c, edges_c, 3u) && !cache.find(b) && cache.find(a) && cache.find(c),
        "entry limit evicted the recently used component");
    require(cache.owned_bytes() == bytes_a + bytes_c && cache.entry_count() == 2u,
        "LRU eviction retained an old edge allocation");
    cache.set_limits(1u, bytes_a + bytes_b);
    require(cache.entry_count() == 1u && !cache.find(a) && cache.find(c),
        "shrinking entry count did not evict the LRU entry");
    cache.set_limits(4u, bytes_c - 1u);
    require(cache.entry_count() == 0u && cache.owned_bytes() == 0u && !cache.find(c),
        "shrinking byte budget did not release oversized resident capacity");

    cache.set_limits(4u, sizeof(Vec2i32));
    Cache::Edges empty;
    require(cache.store(a, empty, 0u), "empty result consumed unnecessary edge budget");
    Cache::Edges oversized;
    oversized.reserve(128u); oversized.emplace_back(7, 8);
    const auto* oversized_data = oversized.data();
    const auto oversized_capacity = oversized.capacity();
    require(!cache.store(b, oversized, 1u) && oversized.data() == oversized_data &&
        oversized.capacity() == oversized_capacity && oversized.size() == 1u && cache.find(a),
        "oversized admission consumed caller data or evicted an existing useful entry");
    cache.set_limits(0u, Cache::default_byte_budget);
    require(cache.owned_bytes() == 0u && cache.entry_count() == 0u && !cache.find(a),
        "disabled cache retained entries");
}

static void check_exact_identity_and_release()
{
    Cache cache;
    auto owner = std::make_shared<const uint8_t>(0u);
    const auto second_owner = std::make_shared<const uint8_t>(0u);
    Cache::Key key{owner, 1u, 42u};
    Cache::Edges edges{Vec2i32(1, 2)};
    require(cache.store(key, edges, 1u), "identity fixture admission");
    Cache::Key recolored{owner, 2u, 42u};
    require(!cache.find(recolored) && cache.entry_count() == 0u && cache.owned_bytes() == 0u,
        "recolored page/selector reused an old contour or retained its allocation");
    edges = {Vec2i32(2, 3)};
    require(cache.store(recolored, edges, 1u), "recolored identity admission");
    require(!cache.find(Cache::Key{second_owner, 2u, 42u}) && cache.owned_bytes() == 0u,
        "new graph with equal revision/component reused a previous graph contour");
    edges = {Vec2i32(3, 4)};
    require(cache.store(key, edges, 1u), "invalid-key fixture admission");
    require(!cache.find(Cache::Key{}) && cache.owned_bytes() == 0u && cache.entry_count() == 0u,
        "unqualified selection failed to release the exact-contour cache");
    edges = {Vec2i32(4, 5)};
    require(cache.store(key, edges, 1u), "clear fixture admission");
    std::weak_ptr<const uint8_t> retired = owner;
    key.topology_owner.reset();
    recolored.topology_owner.reset();
    owner.reset();
    require(!retired.expired(), "cache did not retain its graph identity lifetime");
    cache.clear();
    require(retired.expired() && cache.owned_bytes() == 0u && cache.entry_count() == 0u,
        "deactivation clear retained graph identity or edge allocations");
}

static void check_incremental_contour_slices()
{
    uint32_t cursor = 0u;
    uint64_t tick = 0u;
    size_t visits = 0u;
    Cache::Edges partial;
    const auto visit = [&](uint32_t node) {
        ++tick; ++visits;
        if (node % 1024u == 0u) partial.emplace_back(int(node), int(node + 1u));
        return node + 1u == 8192u ? UINT32_MAX : node + 1u;
    };
    const auto clock = [&] { return tick; };
    const auto first = gpu_paint_fill_contour_slice(cursor, visit, clock);
    require(!first.complete && first.visited_nodes > 64u && first.visited_nodes < 8192u &&
        cursor == first.visited_nodes && partial.size() == 2u,
        "slice did not advance multiple blocks or falsely completed a partial contour");
    while (cursor != UINT32_MAX) gpu_paint_fill_contour_slice(cursor, visit, clock);
    require(visits == 8192u && partial.size() == 8u && partial.back() == Vec2i32(7168, 7169),
        "resuming slices skipped/duplicated exact contour edges");
    const auto done = gpu_paint_fill_contour_slice(cursor, visit, clock);
    require(done.complete && done.visited_nodes == 0u && visits == 8192u,
        "completed empty/terminal slice repeated traversal");
}

int main() try {
    check_switching_and_empty_contours();
    check_lru_and_capacity_budget();
    check_exact_identity_and_release();
    check_incremental_contour_slices();
    std::cout << "PASS fill contour A/B reuse, empty hits, LRU capacity, exact identity and release\n";
} catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
}
