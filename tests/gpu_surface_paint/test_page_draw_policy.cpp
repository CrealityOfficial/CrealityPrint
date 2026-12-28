#include "slic3r/GUI/GpuSurfacePaint/Archive/WorkingPageDrawPolicy.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <unordered_set>
#include <vector>

using namespace Slic3r::GUI;
using Blocks = std::unordered_set<uint32_t>;
using Roots = std::vector<std::vector<uint32_t>>;
static void check(bool value, const char* why)
{
    if (!value) throw std::runtime_error(why);
}
static uint32_t plan(const Roots& roots, uint32_t first, uint32_t limit,
    uint32_t capacity, const Blocks& pins, GpuPaintPageDrawAccess access,
    Blocks& needed)
{
    return gpu_paint_plan_page_draw_batch(first, limit, capacity, pins, access,
        [&](uint32_t root) { return &roots.at(root); }, needed);
}

struct Traffic { uint64_t loaded = 0u, batches = 0u; };
static Traffic sweep(const Roots& roots, const Blocks& pins,
    GpuPaintPageDrawAccess access)
{
    // Mirror the cache's physical slot replacement, driven by the production
    // planner. This deliberately reproduces the 176 pins / 192 slots witness.
    constexpr uint32_t empty = UINT32_MAX;
    std::vector<uint32_t> slots(192u, empty);
    std::copy(pins.begin(), pins.end(), slots.begin());
    Traffic traffic;
    for (uint32_t first = 0u; first < roots.size();) {
        Blocks needed;
        const uint32_t count = plan(roots, first, uint32_t(roots.size()),
            uint32_t(slots.size()), pins, access, needed);
        check(count != 0u && needed.size() <= slots.size(), "draw stalled");
        for (uint32_t root = first; root < first + count; ++root)
            for (uint32_t block : roots[root])
                check(needed.count(block) != 0u, "transitive dependency omitted");
        std::vector<uint32_t> ordered(needed.begin(), needed.end());
        std::sort(ordered.begin(), ordered.end());
        size_t slot = 0u;
        for (uint32_t block : ordered) {
            if (std::find(slots.begin(), slots.end(), block) != slots.end()) continue;
            while (slot < slots.size() && needed.count(slots[slot])) ++slot;
            check(slot < slots.size(), "resident batch cannot fit physical slots");
            slots[slot++] = block;
            ++traffic.loaded;
        }
        ++traffic.batches;
        first += count;
    }
    return traffic;
}

int main() try
{
    const auto preserve = GpuPaintPageDrawAccess::PreserveComputePins;
    const auto parent = GpuPaintPageDrawAccess::ParentOnly;
    Blocks pins{100u, 101u, 102u};
    const auto original = pins;
    Roots roots{{0u, 1u}, {1u, 2u}, {2u, 3u}, {4u}};
    Blocks needed;
    check(plan(roots, 0u, 4u, 2u, pins, preserve, needed) == 0u,
        "over-cap compute pins accepted");
    check(plan(roots, 0u, 4u, 1u, pins, parent, needed) == 0u,
        "over-cap single root accepted");
    check(plan(roots, 0u, 4u, 3u, pins, parent, needed) == 2u &&
        needed == Blocks({0u, 1u, 2u}), "shared transitive dependencies lost");
    check(plan(roots, 2u, 4u, 3u, pins, parent, needed) == 2u &&
        needed == Blocks({2u, 3u, 4u}), "next batch dependency closure lost");
    check(plan(roots, 0u, 1u, 5u, pins, preserve, needed) == 1u &&
        needed.size() == 5u && needed.count(100u), "preserve mode lost compute pins");
    check(plan(roots, 0u, 1u, 2u, pins,
        static_cast<GpuPaintPageDrawAccess>(255u), needed) == 0u,
        "unknown access mode borrowed pins");
    check(plan(roots, 4u, 4u, 3u, pins, parent, needed) == 0u && pins == original,
        "empty range or planning changed pin ownership");
    Roots uniform(3u);
    check(plan(uniform, 0u, 3u, 0u, {}, parent, needed) == 3u && needed.empty(),
        "uniform roots unexpectedly require residency");

    pins.clear();
    for (uint32_t block = 1000u; block < 1176u; ++block) pins.insert(block);
    const auto pinned = pins;
    Roots alternating(512u);
    for (uint32_t root = 0u; root < alternating.size(); ++root)
        for (uint32_t offset = 0u; offset < 16u; ++offset)
            alternating[root].push_back((root % 2u) * 16u + offset);
    const auto conservative = sweep(alternating, pins, preserve);
    const auto borrowed = sweep(alternating, pins, parent);
    check(pins == pinned && pins.size() == 176u, "draw borrowing mutated pins");
    check(conservative.batches == 512u && conservative.loaded == 8192u &&
        borrowed.batches == 1u && borrowed.loaded == 32u,
        "bounded borrowing did not remove repeated dependency uploads");
    std::cout << "Page draw policy passed: pins=" << pins.size()
        << " batches=" << conservative.batches << "->" << borrowed.batches
        << " loaded=" << conservative.loaded << "->" << borrowed.loaded
        << " slots=192 (unchanged)\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
