#pragma once
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuSparsePageSource.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include <chrono>
#include <iostream>
#include <thread>

namespace page_source_batch_regression {
using namespace Slic3r;
using namespace Slic3r::GUI;
namespace page = PageFill::cpu_sparse;
using Clock = std::chrono::steady_clock;
inline void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
template<class Action> void rejects(Action&& action, const char* message)
{
    bool rejected = false;
    try { action(); } catch (const std::exception&) { rejected = true; }
    require(rejected, message);
}
struct Fixture {
    SurfacePaintFacetTopology topology;
    GpuPaintCanonicalStoreOwner owner;
    GpuPaintCanonicalPageBaseline baseline;
    Fixture()
    {
        constexpr uint32_t roots = 64u;
        indexed_triangle_set mesh;
        SurfacePaintHierarchySnapshot snapshot;
        for (uint32_t root = 0; root < roots; ++root) {
            const int first = int(mesh.vertices.size());
            mesh.vertices.emplace_back(float(root * 2u), 0.f, 0.f);
            mesh.vertices.emplace_back(float(root * 2u + 1u), 0.f, 0.f);
            mesh.vertices.emplace_back(float(root * 2u), 1.f, 0.f);
            mesh.indices.emplace_back(first, first + 1, first + 2);
            snapshot.nodes.push_back({{root, 0u, 0u}, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
            for (uint32_t child = 0; child < 4u; ++child)
                snapshot.nodes.push_back({{root, 1u, child}, SurfacePaintHierarchyNodeKind::Uniform,
                    SurfacePaintState(child + 1u)});
        }
        PaintTopologyBuildReport topology_report;
        require(surface_paint_build_facet_topology(mesh, topology, topology_report) == PaintTopologyBuildResult::Success,
            "Page guard fixture topology");
        SurfacePaintSparseStructuralSnapshotReceipt verified;
        require(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot, verified), "Page guard fixture snapshot");
        const SurfacePaintRevision revision{1u, 1u, 1u, 0u};
        const auto archive = CanonicalPageSource::create(verified, roots, 17u);
        auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
        require(archive && GpuPaintCanonicalPageReceipt::prepare_store_projection(archive, verified, revision,
            verified.identity(), roots, snapshot.default_state, *receipt), "Page guard fixture Page receipt");
        GpuPaintCanonicalStoreShadowReport report;
        require(owner.seed_store_projection(receipt, revision, verified.identity(), verified.hierarchy_shared(), 8u, report) ==
            GpuPaintCanonicalStoreShadowStatus::Seeded, "Page guard fixture authority");
        baseline = owner.current_page_baseline();
        require(baseline.valid(), "Page guard fixture baseline");
    }
};
inline void read_root(page::PageSource& source, uint32_t root)
{
    // Clear lazy tokens, keeping the actual Granular cache. Every iteration
    // must reach read_page instead of being answered by children memo.
    source.reset_tokens();
    const auto token = source.root_token(root);
    require((token & 0x80000000u) != 0u, "Page guard fixture lost its mixed root");
    require(source.children(token & 0x7fffffffu) == std::array<uint32_t, 4>{1u, 2u, 3u, 4u},
        "Page guard batching changed actual child payload");
}
inline void batching_case(const char* name, uint32_t batch, bool cache_hits)
{
    Fixture fixture;
    const auto cursor = fixture.owner.history_cursor();
    SurfacePaintHostMemoryScope scope(page::PageSource::host_limit_bytes);
    page::PageSource::Costs costs; costs.timing = false;
    {
        const bool granular = batch == 256u;
        page::PageSource source(fixture.owner, fixture.topology, nullptr, nullptr, &costs,
            granular ? 32u : 8u, batch, granular, granular ? 1u : 0u, false);
        read_root(source, 0u);
        source.check();
        const auto before = costs;
        const auto stats_before = source.granular_stats();
        const auto began = Clock::now();
        constexpr uint32_t reads = 512u;
        for (uint32_t i = 0; i < reads; ++i) read_root(source, cache_hits ? 0u : (i + 1u) % 64u);
        const auto elapsed = Clock::now() - began;
        const auto checks = costs.check_calls - before.check_calls;
        const auto validations = costs.authority_calls - before.authority_calls;
        const auto pages = costs.page_calls - before.page_calls;
        const auto stats_after = source.granular_stats();
        const auto hits = stats_after.span_hits - stats_before.span_hits;
        const auto misses = stats_after.span_misses - stats_before.span_misses;
        const auto time_checks = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() / 10);
        std::cout << "Page guard " << name << " page_calls=" << pages << " check_calls=" << checks
            << " authority_calls=" << validations << " span_hits=" << hits << " span_misses=" << misses
            << " elapsed_ms=" << std::chrono::duration<double, std::milli>(elapsed).count() << '\n';
        require(pages == reads, "Page guard regression bypassed the actual Page reader");
        if (granular) {
            require(cache_hits ? hits == reads && misses == 0u : misses == reads && hits == 0u,
                "Page guard regression did not exercise the requested cache/encoding path");
            // Every validation must be due to 256 operations or an elapsed
            // 10 ms interval, not an unconditional read_page callback.
            require(validations <= checks / 256u + time_checks + 1u,
                "Page reader callbacks bypass the configured 256-operation/10-ms validation batch");
        } else require(validations == checks, "batch=1 no longer validates every Page operation");
        const auto before_force = costs.authority_calls;
        source.check();
        require(costs.authority_calls == before_force + 1u, "public final Page check is no longer forced");
    }
    require(scope.valid && fixture.owner.current_page_baseline().archive == fixture.baseline.archive &&
        fixture.owner.current_page_baseline().receipt == fixture.baseline.receipt &&
        fixture.owner.history_cursor() == cursor, "Page guard regression mutated authority/history or lost memory accounting");
}
struct Progress {
    uint64_t calls = 0, cancel_at = UINT64_MAX;
    static void check(void* context)
    {
        auto& value = *static_cast<Progress*>(context);
        if (++value.calls >= value.cancel_at) throw std::runtime_error("Page guard injected cancellation");
    }
};
inline void protection_cases()
{
    Fixture fixture;
    {
        SurfacePaintHostMemoryScope scope(page::PageSource::host_limit_bytes);
        Progress progress;
        page::PageSource::Costs costs; costs.timing = false;
        page::PageSource source(fixture.owner, fixture.topology, Progress::check, &progress, &costs,
            32u, 256u, true, 1u, false);
        read_root(source, 0u);
        source.check();
        const auto before_time = costs.authority_calls;
        std::this_thread::sleep_for(std::chrono::milliseconds(12));
        source.step();
        require(costs.authority_calls == before_time + 1u, "Page time guard did not run before 256 operations");
        for (uint32_t root : {0u, 1u}) {
            source.reset_tokens();
            const auto token = source.root_token(root);
            // children entry, reader entry, then cache-hit/scan checkpoint.
            progress.cancel_at = progress.calls + 3u;
            rejects([&] { source.children(token & 0x7fffffffu); }, "Page reader ignored per-operation cancellation");
            require(progress.calls == progress.cancel_at, "Page reader continued after cancellation");
            progress.cancel_at = UINT64_MAX;
        }
        source.check();
        const auto saved_limit = surface_paint_host_memory().stats().limit_bytes;
        struct RestoreLimit { uint64_t limit; ~RestoreLimit() { surface_paint_host_memory().set_limit(limit); } } restore{saved_limit};
        surface_paint_host_memory().set_limit(surface_paint_host_memory().stats().used_bytes);
        std::this_thread::sleep_for(std::chrono::milliseconds(12));
        rejects([&] { source.step(); }, "Page batching bypassed the actual low-memory ledger guard");
    }
    {
        SurfacePaintHostMemoryScope scope(page::PageSource::host_limit_bytes);
        page::PageSource source(fixture.owner, fixture.topology, nullptr, nullptr, nullptr, 32u, 256u, true, 1u, false);
        source.check();
        // Owner publication runs outside the reader's private Host scope.
        std::thread change_owner([&] { fixture.owner.reset(); });
        change_owner.join();
        bool rejected = false;
        for (uint32_t i = 0; i < 256u && !rejected; ++i)
            try { source.step(); } catch (const std::exception&) { rejected = true; }
        require(rejected, "Page batch did not reject an actual owner change within 256 operations");
        rejects([&] { source.check(); }, "final forced Page check accepted a stale owner");
    }
    std::cout << "Page guard protections: time, reader cancellation, low memory, stale owner and forced final check passed\n";
}
inline void run()
{
    const auto before = surface_paint_host_memory().stats().used_bytes;
    uint32_t failures = 0;
    const auto test = [&](auto action) {
        try { action(); }
        catch (const std::exception& error) { ++failures; std::cerr << "FAIL: " << error.what() << '\n'; }
    };
    test([] { batching_case("granular-hit", 256u, true); });
    test([] { batching_case("granular-encoding-miss", 256u, false); });
    test([] { batching_case("batch-one", 1u, true); });
    test(protection_cases);
    require(surface_paint_host_memory().stats().used_bytes == before, "Page batch regression leaked owned memory");
    require(failures == 0u, "PageSource batching regression failed");
}
} // namespace page_source_batch_regression
