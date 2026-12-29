#pragma once
// Included by the native replay TU after its require() helper.
#include "page_hover/hierarchy/GranularPageReader.hpp"
#include <algorithm>
#include <array>
#include <memory>
#include <vector>

namespace {
namespace granular_replay = Slic3r::GUI::PageHoverTest::cpu_sparse;

static GpuPaintArchivePage granular_replay_page(uint32_t material)
{
    GpuPaintArchivePage result{};
    for (uint32_t child = 0; child < 4u; ++child) {
        const GpuPaintArchiveNode node{material + child, 1u, UINT32_MAX, 0u};
        std::copy(node.begin(), node.end(), result.begin() + child * 4u);
    }
    result[16] = UINT32_MAX;
    result[17] = 1u;
    result[18] = 3u;
    return result;
}

static std::shared_ptr<const GpuPaintWorkingPageArchive> granular_replay_origin()
{
    SurfacePaintHierarchySnapshot snapshot;
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    // Depth seven contributes 5461 Mixed pages and crosses a physical block.
    constexpr uint16_t depth = 7u;
    uint32_t count = 1u;
    for (uint16_t level = 0; level <= depth; ++level) {
        for (uint32_t path = 0; path < count; ++path) {
            SurfacePaintHierarchyNodeSnapshot node;
            node.key = {0u, level, path};
            node.kind = level == depth ? SurfacePaintHierarchyNodeKind::Uniform :
                SurfacePaintHierarchyNodeKind::Mixed;
            node.state = level == depth ? SurfacePaintState(1u + ((path >> (2u * (depth - 1u))) & 3u)) :
                SurfacePaintState::Invalid;
            nodes.push_back(node);
        }
        count *= 4u;
    }
    nodes.push_back({{1u, 0u, 0u}, SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(5u)});
    nodes.push_back({{3u, 0u, 0u}, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
    // Facet three has uniform siblings beside two Mixed children. Facets two,
    // four and six are implicit; facet five is an explicit uniform tail root.
    for (uint32_t child = 0; child < 4u; ++child) {
        const bool mixed = child == 0u || child == 2u;
        nodes.push_back({{3u, 1u, child}, mixed ? SurfacePaintHierarchyNodeKind::Mixed :
            SurfacePaintHierarchyNodeKind::Uniform, mixed ? SurfacePaintState::Invalid : SurfacePaintState(child + 1u)});
        if (mixed) {
            for (uint32_t grandchild = 0; grandchild < 4u; ++grandchild)
                nodes.push_back({{3u, 2u, child | (uint64_t(grandchild) << 2u)},
                    SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(child + grandchild + 1u)});
        }
    }
    nodes.push_back({{5u, 0u, 0u}, SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(6u)});
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    snapshot.nodes.assign(nodes.begin(), nodes.end());
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    require(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot, receipt),
        "granular replay real canonical receipt");
    auto archive = CanonicalPageSource::create(receipt, 7u, 17u);
    require(archive && archive->blocks.size() == 2u && archive->canonical_source &&
        archive->canonical_source->matches_archive(*archive) && !archive->blocks[0] && !archive->blocks[1] &&
        archive->root(1u) && !archive->root(2u) && archive->root(3u) && archive->root(5u) &&
        archive->root(3u)->node[2] == archive->source_page_capacity + 5461u,
        "granular replay lazy multi-root canonical forest");
    return archive;
}

static void granular_replay_parity(const std::shared_ptr<const GpuPaintWorkingPageArchive>& origin,
    uint32_t width)
{
    constexpr uint32_t pages = 5464u;
    GpuPaintArchiveReadCursor production(*origin, 32u);
    granular_replay::GranularPageReader reader(origin, origin, width);
    require(reader.canonical_available(), "granular replay did not admit its exact origin");
    const auto compare = [&](uint32_t page, uint32_t hint) {
        GpuPaintArchivePage expected{}, actual{};
        require(production.read_page(origin->source_page_capacity + page, expected) &&
            reader.read_page(origin->source_page_capacity + page, actual, hint) && actual == expected,
            "granular encoding differs from production Page bytes");
    };
    for (uint32_t page = 0; page < pages; ++page)
        compare(page, page % 2u == 0u ? UINT32_MAX : 3u);
    // Revisit evicted spans and both sides of physical/root/tail boundaries.
    for (uint32_t page : {0u, 63u, 64u, 4095u, 4096u, 5460u, 5461u, 5463u, 0u})
        compare(page, UINT32_MAX);
    GpuPaintArchivePage sentinel;
    sentinel.fill(0xa5a5a5a5u);
    for (uint32_t slot : {origin->source_page_capacity - 1u, origin->source_page_capacity + pages, UINT32_MAX}) {
        auto actual = sentinel;
        require(!reader.read_page(slot, actual) && actual == sentinel,
            "granular invalid address or tail padding changed output");
    }
    const auto stats = reader.stats();
    require(stats.unique_requested_pages == pages && stats.unique_generated_pages == pages &&
        stats.unique_blocks == 2u && stats.generated_pages >= pages && stats.successful_fills > 0u,
        "granular complete Page coverage counters differ");
    require(width == 4096u || stats.span_evictions > 0u,
        "granular regression did not exercise span eviction");
}

static void granular_replay_providers(const std::shared_ptr<const GpuPaintWorkingPageArchive>& origin)
{
    const auto cold_page = granular_replay_page(20u), raw_page = granular_replay_page(30u);
    auto raw = std::make_shared<GpuPaintWorkingPageArchive>(*origin);
    auto payload = std::make_shared<GpuPaintWorkingPageArchive::Block>();
    payload->push_back(cold_page);
    raw->blocks[0u] = payload;
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold_values;
    require(GpuPaintWorkingPageArchive::prepare_cold_history({raw}, {}, cold_values) &&
        cold_values.size() == 1u && cold_values.front()->cold_blocks[0u] && !cold_values.front()->blocks[0u],
        "granular replay real cold writer/readback fixture");
    const auto cold = cold_values.front();
    auto both = std::make_shared<GpuPaintWorkingPageArchive>(*cold);
    auto raw_override = std::make_shared<GpuPaintWorkingPageArchive::Block>();
    raw_override->push_back(raw_page);
    both->blocks[0u] = std::move(raw_override);
    auto broken = std::make_shared<GpuPaintWorkingPageArchive>(*cold);
    broken->cold_blocks[0u] = std::make_shared<GpuPaintColdArchiveBlock>();
    for (uint32_t width : {4096u, 64u, 1u}) {
        for (const auto& current : {std::shared_ptr<const GpuPaintWorkingPageArchive>(both), cold}) {
            granular_replay::GranularPageReader reader(current, origin, width);
            GpuPaintArchivePage actual{};
            require(reader.read_page(origin->source_page_capacity, actual) &&
                actual == (current == both ? raw_page : cold_page) && reader.stats().canonical_requests == 0u,
                "granular canonical encoder bypassed a raw/cold override");
            actual.fill(0xa5a5a5a5u);
            const auto sentinel = actual;
            require(!reader.read_page(origin->source_page_capacity + 1u, actual) && actual == sentinel,
                "granular short override tail fell through to canonical backing");
        }
        granular_replay::GranularPageReader failed(broken, origin, width);
        GpuPaintArchivePage actual;
        actual.fill(0xa5a5a5a5u);
        const auto sentinel = actual;
        require(!failed.read_page(origin->source_page_capacity, actual) && actual == sentinel &&
            failed.stats().canonical_requests == 0u && failed.fallback_stats().failed_blocks > 0u,
            "granular failed cold provider exposed canonical output");

        // This unpublished metadata clone deliberately retires a previously
        // cached block; the immutable origin remains intact for later readers.
        auto retired = std::make_shared<GpuPaintWorkingPageArchive>(*origin);
        granular_replay::GranularPageReader reader(retired, origin, width);
        require(reader.read_page(origin->source_page_capacity, actual), "granular live block warmup");
        retired->canonical_live_blocks[0u] = 0u;
        actual = sentinel;
        require(!reader.read_page(origin->source_page_capacity, actual) && actual == sentinel &&
            origin->canonical_live_blocks[0u] == 1u,
            "granular cache resurrected a retired canonical block");
    }
}

static void granular_replay_failures(const std::shared_ptr<const GpuPaintWorkingPageArchive>& origin,
    uint32_t width)
{
    GpuPaintArchiveReadCursor production(*origin);
    GpuPaintArchivePage expected{}, sentinel;
    require(production.read_page(origin->source_page_capacity, expected), "granular failure oracle");
    sentinel.fill(0xa5a5a5a5u);
    {
        SurfacePaintHostMemoryScope scope(uint64_t(128u) << 20u);
        {
            granular_replay::GranularPageReader reader(origin, origin, width);
            scope.limit_bytes = scope.used_bytes;
            auto actual = sentinel;
            bool refused = false;
            try { refused = !reader.read_page(origin->source_page_capacity, actual); }
            catch (const std::bad_alloc&) { refused = true; }
            require(refused && actual == sentinel && reader.stats().successful_fills == 0u &&
                reader.stats().generated_pages == 0u,
                "granular payload admission failure published output or a fill");
            scope.limit_bytes = uint64_t(128u) << 20u;
            require(reader.read_page(origin->source_page_capacity, actual) && actual == expected,
                "granular payload refusal poisoned a later exact read");
        }
        require(scope.valid && scope.used_bytes == 0u, "granular payload refusal leaked Host ownership");
    }
    struct Fault {
        granular_replay::GranularPageReader* reader = nullptr;
        SurfacePaintHostMemoryScope* scope = nullptr;
        bool armed = false, fired = false, pressure = false;
    };
    const auto checkpoint = [](void* context) {
        auto& fault = *static_cast<Fault*>(context);
        if (!fault.armed || fault.fired || !fault.reader) return;
        const bool allocated = fault.reader->stats().cache_peak_bytes > 0u ||
            fault.reader->fallback_stats().cache_peak_bytes > 0u;
        if (!allocated) return;
        fault.fired = true;
        if (fault.pressure) fault.scope->limit_bytes = fault.scope->used_bytes;
        else throw std::runtime_error("granular regression checkpoint cancellation");
    };
    for (bool pressure : {false, true}) {
        // The production 4096 cursor may publish a complete private cache
        // entry before its caller's final checkpoint; only output is atomic.
        if (pressure && width == 4096u) continue;
        SurfacePaintHostMemoryScope scope(uint64_t(128u) << 20u);
        {
            Fault fault;
            fault.scope = &scope;
            fault.pressure = pressure;
            granular_replay::GranularPageReader reader(origin, origin, width, checkpoint, &fault);
            fault.reader = &reader;
            fault.armed = true;
            auto actual = sentinel;
            bool refused = false;
            try { (void)reader.read_page(origin->source_page_capacity, actual); }
            catch (const std::bad_alloc&) { refused = pressure; }
            catch (const std::runtime_error&) { refused = !pressure; }
            require(fault.fired && refused && actual == sentinel,
                "granular in-flight checkpoint/diagnostic refusal changed output");
            const auto before = reader.stats();
            if (width != 4096u)
                require(before.successful_fills == 0u && before.generated_pages == 0u && before.unique_spans == 0u,
                    "granular failed span entered successful fill metadata");
            fault.armed = false;
            scope.limit_bytes = uint64_t(128u) << 20u;
            require(reader.read_page(origin->source_page_capacity, actual) && actual == expected,
                "granular failed checkpoint poisoned exact retry");
            if (width != 4096u)
                require(reader.stats().span_misses == before.span_misses + 1u &&
                    reader.stats().successful_fills == before.successful_fills + 1u,
                    "granular failed span published a cache key");
        }
        require(scope.valid && scope.used_bytes == 0u,
            "granular failed checkpoint/diagnostic allocation leaked Host ownership");
    }
}

static void run_granular_page_reader_tests()
{
    struct RestoreRejections {
        uint64_t value = surface_paint_host_memory_thread_rejections();
        ~RestoreRejections() { surface_paint_host_memory_thread_rejections() = value; }
    } restore_rejections;
    const auto before = surface_paint_host_memory().stats().used_bytes;
    {
        const auto origin = granular_replay_origin();
        for (uint32_t width : {4096u, 64u, 1u}) {
            granular_replay_parity(origin, width);
            granular_replay_failures(origin, width);
        }
        granular_replay_providers(origin);
    }
    require(surface_paint_host_memory().stats().used_bytes == before,
        "granular native regression retained source, cold or private reader ownership");
}
}
