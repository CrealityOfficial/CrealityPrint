#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageRegionSession.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageFillBatch.hpp"
#include <iostream>

using namespace Slic3r;
using namespace Slic3r::GUI;
namespace page = Slic3r::GUI::PageFill::cpu_sparse;
using Slic3r::GUI::PageFill::SelectionMode;

void require(bool value, const char* reason) { if (!value) throw std::runtime_error(reason); }
template<class Action> void rejects(Action&& action, const char* reason) {
    bool rejected = false;
    try { action(); } catch (const std::exception&) { rejected = true; }
    require(rejected, reason);
}
struct Input {
    TriangleMesh mesh;
    std::vector<uint32_t> roots{0x80000000u};
    std::vector<std::array<uint32_t, 4>> groups{{3u, 3u, 3u, 3u}};
    std::atomic<uint64_t> generation{0}, children{0}, neighbors{0};
    std::atomic<bool> hold{false}, entered{false}, pressure{false};
    Input() {
        mesh.its.vertices = {{0.f, 0.f, 0.f}, {2.f, 0.f, 0.f}, {0.f, 2.f, 0.f}};
        mesh.its.indices = {{0, 1, 2}};
    }
    static void current(const void* value) {
        require(static_cast<const Input*>(value)->generation.load() == 0, "Triangle source/history changed");
    }
};
struct Source final : page::Source {
    Input& input;
    page::RegionSession::Progress progress = nullptr;
    void* context = nullptr;
    explicit Source(Input& input, page::RegionSession::Progress progress = nullptr, void* context = nullptr)
        : input(input), progress(progress), context(context) {}
    uint32_t facets() const override { return uint32_t(input.roots.size()); }
    uint32_t group_count() const override { return uint32_t(input.groups.size()); }
    uint32_t root_token(uint32_t root) override { return input.roots.at(root); }
    std::array<uint32_t, 4> children(uint32_t group) override { ++input.children; return input.groups.at(group); }
    page::Link neighbor(uint32_t, uint32_t) override { ++input.neighbors; return {}; }
    void check() override {
        if (progress) progress(context);
        require(!input.pressure.load(), "Triangle low memory");
        while (input.hold.load()) {
            input.entered = true;
            if (progress) progress(context);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        Input::current(&input);
    }
};
page::RegionSession::Input binding(const std::shared_ptr<Input>& input) {
    return {{std::shared_ptr<const TriangleMesh>(input, &input->mesh), input, Input::current},
        [](const void* value, page::RegionSession::Progress progress, void* context) -> std::unique_ptr<page::Source> {
            return std::make_unique<Source>(*const_cast<Input*>(static_cast<const Input*>(value)), progress, context);
        }, [](const page::Source&) -> page::RegionSession::SourceStats { return {}; }};
}
template<class Predicate> void until(Predicate&& predicate) {
    const auto deadline = page::RegionSession::Clock::now() + std::chrono::seconds(5);
    while (!predicate()) {
        require(page::RegionSession::Clock::now() < deadline, "Triangle native test deadline");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
page::RegionSession::Lease await(const std::shared_ptr<page::RegionSession>& session, uint64_t id) {
    std::optional<page::RegionSession::Lease> lease;
    until([&] { lease = session->poll(id); return bool(lease); });
    return std::move(*lease);
}
page::RegionSession::Request request(std::array<float, 3> bary = {.8f, .1f, .1f}) {
    page::RegionSession::Request result; result.root = {0u, 0u, 0u, 0u}; result.bary = bary;
    result.mode = SelectionMode::Triangle; return result;
}
void one_leaf(const page::RegionSession::Result& result, page::Key key) {
    require(result.complete, result.error.data());
    require(result.seed == key && result.physical_seed == key && result.selected.members.size() == 1u &&
        result.selected.members.front() == key, "Triangle hover coalesced a same-color physical child");
    require(result.selected.contours.size() == 3u && result.selected.boundaries.size() == 3u,
        "Triangle hover did not return its three leaf edges");
}
void hover_cases() {
    auto input = std::make_shared<Input>(); auto session = page::RegionSession::create(binding(input));
    auto first = await(session, session->submit(request())); one_leaf(first.result(), {0u, 0u, 0u, 1u});
    require(input->children == 1u && input->neighbors == 0u && session->metrics().cache_builds == 0u &&
        session->metrics().cache_queries == 0u && session->metrics().cache_bytes == 0u,
        "Triangle hover traversed siblings/neighbors or built a component graph");
    const auto edges = first.result().selected.contours; first = {};
    constexpr uint32_t half = uint32_t(page::detail::D / 2);
    const std::array<page::DrawEdge, 3> expected{{
        {0u, 0u, 0u, half, 0u, 0u, 0u, 0u},
        {0u, 0u, half, half, 0u, 0u, 0u, 0u},
        {0u, 0u, 0u, 0u, half, 0u, 0u, 0u}}};
    require(std::equal(edges.begin(), edges.end(), expected.begin()), "Triangle leaf edge endpoints changed source UV geometry");
    auto clipped = request(); clipped.angle = 90.f; clipped.clipped = true; clipped.plane = {1.f, 0.f, 0.f, -.8f};
    first = await(session, session->submit(clipped)); one_leaf(first.result(), {0u, 0u, 0u, 1u});
    require(first.result().selected.contours == edges, "Triangle clip or fill angle changed the complete hit leaf"); first = {};
    first = await(session, session->submit(request({.5f, .5f, 0.f})));
    one_leaf(first.result(), {0u, 0u, 0u, 1u}); first = {};
    input->hold = true;
    const auto obsolete = session->submit(request()); until([&] { return input->entered.load(); });
    const auto latest = session->submit(request({.1f, .8f, .1f})); input->hold = false;
    first = await(session, latest); one_leaf(first.result(), {0u, 1u, 0u, 1u}); first = {};
    require(!session->poll(obsolete) && session->metrics().session_cancelled > 0u, "Cancelled Triangle request was published");
    input->generation = 1;
    first = await(session, session->submit(request()));
    require(!first.result().complete, "Triangle hover accepted a stale authority/history cohort"); first = {}; input->generation = 0;
    input->pressure = true; first = await(session, session->submit(request()));
    require(!first.result().complete, "Triangle hover bypassed source low-memory protection"); first = {}; input->pressure = false;
    session->shutdown();
    require(session->metrics().session_valid && session->metrics().session_live_bytes == 0u,
        "Triangle worker leaked or transferred scope ownership");
    // Only child zero is hit. The unrelated sibling deliberately points past
    // the available groups: any whole-root summary would wrongly read it.
    auto deep = std::make_shared<Input>(); deep->groups = {{0x80000001u, 0x80000002u, 3u, 3u}, {4u, 4u, 4u, 4u}};
    auto local = page::RegionSession::create(binding(deep));
    auto selected = await(local, local->submit(request({.9f, .05f, .05f})));
    one_leaf(selected.result(), {0u, 0u, 0u, 2u});
    require(deep->children == 2u && deep->neighbors == 0u && selected.result().material == 4u,
        "Triangle query read more than its physical path");
    selected = {}; local->shutdown();
}
template<class Check>
std::shared_ptr<GpuPaintRegionEdit> batch(Source& source, const std::vector<page::FillBatchSeed>& seeds,
    uint32_t target, page::FillBatchStats& stats, Check&& check, const page::RegionSession::Request& request,
    const page::Predicate* predicate = nullptr) {
    SurfacePaintRevision revision; revision.mesh_revision = 7; revision.commit_revision = 11;
    const auto get = [&](size_t index) { return seeds.at(index); };
    return page::build_fill_batch(source, seeds.size(), get, target, revision, predicate, stats,
        std::forward<Check>(check), request.mode);
}
void batch_cases() {
    Input input; Source source(input); page::FillBatchStats stats;
    const std::vector<page::FillBatchSeed> seeds{{0u, {.8f, .1f, .1f}}, {0u, {.1f, .8f, .1f}}, {0u, {.8f, .1f, .1f}}};
    {
        SurfacePaintHostMemoryScope scope(128ull << 20);
        auto result = batch(source, seeds, 5u, stats, [] {}, request());
        require(result->cell_count() == 2u && result->cell_at(0).key == SurfacePaintCellKey{0u, 1u, 0u} &&
            result->cell_at(1).key == SurfacePaintCellKey{0u, 1u, 1u}, "Triangle batch coalesced same-color physical children");
        require(stats.seeds == 3u && stats.queries == 2u && stats.covered_seeds == 1u && stats.selected == 2u,
            "Triangle batch lost exact-key duplicate accounting");
        require(input.neighbors == 0u && input.children == seeds.size(), "Triangle batch scanned unhit subtrees/components");
        require(result->base_revision.mesh_revision == 7u && result->base_revision.commit_revision == 11u,
            "Triangle batch lost its frozen source revision");
    }
    input.groups[0] = {3u, 5u, 4u, 6u};
    {
        SurfacePaintHostMemoryScope scope(128ull << 20);
        auto all = seeds; all.push_back({0u, {.1f, .1f, .8f}});
        auto result = batch(source, all, 5u, stats, [] {}, request());
        require(result->cell_count() == 2u && result->cell_at(0).target == 5u && result->cell_at(1).target == 5u &&
            result->cell_at(0).key.child_path == 0u && result->cell_at(1).key.child_path == 2u && stats.noop_seeds == 1u,
            "Triangle mixed-material drag skipped a non-target leaf or wrote the target-colored leaf");
        auto noop = batch(source, {{0u, {.1f, .8f, .1f}}}, 5u, stats, [] {}, request());
        require(noop->empty() && stats.queries == 0u && stats.noop_seeds == 1u, "Triangle no-op was not empty");
        auto erase = batch(source, seeds, 0u, stats, [] {}, request());
        require(erase->cell_count() == 2u && erase->cell_at(0).target == 0u && erase->cell_at(1).target == 0u,
            "Triangle erase lost categorical state zero");
        auto tie = batch(source, {{0u, {.5f, .5f, 0.f}}}, 7u, stats, [] {}, request());
        require(tie->cell_count() == 1u && tie->cell_at(0u).key.child_path == 0u, "Triangle tie differs from rendered leaf");
        struct NoFillPredicate final : page::Predicate {
            bool admissible(const page::Key&) const override { throw std::runtime_error("Triangle consumed Fill predicate"); }
            bool cross(uint32_t, uint32_t) const override { throw std::runtime_error("Triangle traversed Fill edge"); }
        } predicate;
        auto unfiltered = batch(source, seeds, 7u, stats, [] {}, request(), &predicate);
        require(unfiltered->cell_count() == 2u, "Triangle inherited a Fill geometry predicate");
    }
    {
        SurfacePaintHostMemoryScope scope(128ull << 20);
        size_t checks = 0;
        rejects([&] { batch(source, seeds, 7u, stats, [&] { if (++checks == 8u) throw std::runtime_error("cancelled"); }, request()); },
            "Triangle batch ignored cancellation");
        checks = 0;
        rejects([&] { batch(source, seeds, 7u, stats, [&] { if (++checks == 12u) input.generation = 1u; }, request()); },
            "Triangle batch published after source change"); input.generation = 0u;
        require(scope.valid && scope.used_bytes == 0u, "Triangle partial batch leaked or published retained storage");
        rejects([&] { batch(source, {}, 7u, stats, [] {}, request()); }, "Triangle accepted empty intent");
        rejects([&] { batch(source, seeds, 99u, stats, [] {}, request()); }, "Triangle accepted invalid target");
    }
    rejects([&] { batch(source, seeds, 7u, stats, [] {}, request()); }, "Triangle accepted missing Host scope");
    {
        SurfacePaintHostMemoryScope scope(8192u);
        rejects([&] { batch(source, seeds, 7u, stats, [] {}, request()); }, "Triangle bypassed joint Host limit");
        require(scope.valid && scope.used_bytes == 0u, "Triangle budget failure leaked storage");
    }
}
int main(int argc, char** argv) try {
    const auto baseline = surface_paint_host_memory().stats().used_bytes;
    const std::string selected = argc > 1 ? argv[1] : "all";
    if (selected == "all" || selected == "hover") hover_cases();
    if (selected == "all" || selected == "batch") batch_cases();
    require(surface_paint_host_memory().stats().used_bytes == baseline, "Triangle regression leaked Host charges");
    std::cout << "Triangle Page " << selected << ": physical leaves, three edges, tie order, no graph, mixed seeds, guards passed\n";
    return 0;
} catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
