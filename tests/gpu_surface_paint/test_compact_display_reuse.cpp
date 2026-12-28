#include "slic3r/GUI/GpuSurfacePaint/Rendering/CompactDisplayCompile.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/CompactDisplayPreparationPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/LegacyCompactCompile.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include <iostream>
#include <stdexcept>
#include <thread>
#include <string>
using namespace Slic3r;
using namespace Slic3r::GUI;
using Seed = GpuPaintCompactDisplayReuse;
using Compile = GpuPaintCompactDisplayCompile;
static void check(bool condition, const char* reason) { if (!condition) throw std::runtime_error(reason); }
static GpuPaintArchiveNode uniform(uint32_t state) { return {state, 1u, UINT32_MAX, 0u}; }
static GpuPaintArchiveNode branch(uint32_t slot) { return {255u, 3u, slot, 7u}; }
static GpuPaintArchivePage page(uint32_t state) {
    GpuPaintArchivePage p{};
    for (uint32_t c = 0u; c < 4u; ++c) {
        const auto n = uniform((state + c) % 6u);
        std::copy(n.begin(), n.end(), p.begin() + c * 4u);
    }
    p[16] = UINT32_MAX; p[17] = 7u; p[18] = 3u;
    return p;
}
struct Output {
    Seed::Roots roots;
    Seed::Words words;
    uint64_t cold_blocks = 0u, cold_bytes = 0u, reused_roots = 0u, physical_groups = 0u;
    uint32_t max_material = 0u;
};
static Output build(const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
    const std::shared_ptr<const Seed>& seed = {}, bool use_dedup = true) {
    Output output;
    auto previous = seed ? seed->source() : nullptr;
    uint64_t groups = 0u, mixed = 0u;
    for (uint64_t visits : archive->block_page_visits) groups += visits;
    for (size_t i = 0u; i < archive->roots.size(); ++i)
        if ((archive->roots[i].node[1] & 7u) == 3u) ++mixed;
    std::atomic<bool> cancel{false};
    Seed::Roots reused;
    reused.reserve(size_t(mixed));
    uint64_t reusable_groups = 0u;
    if (seed && previous)
        check(Compile::select_reused(*archive, *previous, *seed, groups, cancel,
            reused, reusable_groups), "reuse selection cancelled");
    const uint64_t compile_groups = reused.empty() ? groups :
        groups - reusable_groups + seed->words().size() / 4u;
    const auto plan = gpu_paint_compact_display_allocation_plan(compile_groups, mixed,
        size_t(1u << 27u), 0u, UINT64_MAX, UINT64_MAX, !reused.empty());
    check(plan.admitted(), "shared seed group count must not be mistaken for raw physical count");
    output.words.reserve(plan.word_count);
    output.roots.reserve(size_t(mixed));
    GpuPaintArchiveReadCursor reader(*archive, 1u);
    GpuPaintCompactGroupDedup dedup;
    check(!use_dedup || dedup.initialize(256u), "dedup initialization");
    const char* reason = "none";
    uint64_t visited = 0u, physical_words = 0u;
    const auto status = Compile::compile(*archive, reader, seed.get(), reused,
        reusable_groups, groups, size_t(mixed), size_t(compile_groups * 4u),
        output.words, output.roots, output.max_material,
        use_dedup ? &dedup : nullptr, cancel, visited, physical_words, reason);
    if (status != Compile::Result::Complete) throw std::runtime_error(reason);
    output.physical_groups = physical_words / 4u;
    output.cold_blocks = reader.stats().cold_blocks;
    output.cold_bytes = reader.stats().cold_read_bytes;
    output.reused_roots = reused.size();
    return output;
}
// Independent oracle expands both streams into exact facet / hierarchy bytes;
// shared compact pool indices are deliberately irrelevant to equality.
static void compact_bytes(const Seed::Words& words, uint32_t token, std::string& out,
    uint32_t depth = 0u) {
    check(depth < 31u, "compact cycle/depth");
    if ((token & 0x80000000u) == 0u) { out.push_back(char(token)); return; }
    out.push_back(char(255u));
    const size_t group = token & 0x7fffffffu;
    check(group < words.size() / 4u, "compact group bounds");
    for (uint32_t c = 0u; c < 4u; ++c) compact_bytes(words, words[group * 4u + c], out, depth + 1u);
}
static void archive_bytes(GpuPaintArchiveReadCursor& reader, const GpuPaintArchiveNode& node,
    std::string& out, uint32_t depth = 0u) {
    check(depth < 31u, "archive cycle/depth");
    if ((node[1] & 7u) == 1u) { out.push_back(char(node[0])); return; }
    out.push_back(char(255u));
    GpuPaintArchivePage p;
    check(reader.read_page(node[2], p) && p[17] == node[3], "oracle generation");
    for (uint32_t c = 0u; c < 4u; ++c) archive_bytes(reader,
        {p[c*4u], p[c*4u+1u], p[c*4u+2u], p[c*4u+3u]}, out, depth + 1u);
}
static void verify(const GpuPaintWorkingPageArchive& archive, const Output& output) {
    GpuPaintArchiveReadCursor reader(archive);
    for (size_t i = 0u; i < archive.roots.size(); ++i) {
        const auto& root = archive.roots[i];
        if ((root.node[1] & 7u) != 3u) continue;
        const auto token = std::find_if(output.roots.begin(), output.roots.end(),
            [&](const auto& entry) { return entry[0] == root.facet; });
        check(token != output.roots.end(), "missing mixed facet");
        std::string actual, expected;
        compact_bytes(output.words, (*token)[1], actual);
        archive_bytes(reader, root.node, expected);
        check(actual == expected, "compact exact hierarchy bytes differ");
    }
}
static std::shared_ptr<const Seed> remember(const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
    Output& output) {
    auto seed = Seed::create(archive, output.roots, output.words, output.max_material);
    check(bool(seed), "small verified seed not admitted");
    check(output.words.empty() && output.roots.empty(), "seed did not transfer existing allocations");
    return seed;
}
static std::shared_ptr<const GpuPaintWorkingPageArchive> cold(
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive) {
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> result;
    check(GpuPaintWorkingPageArchive::prepare_cold_history({archive}, {}, result) &&
        result.size() == 1u, "real cold conversion");
    return result.front();
}
static std::shared_ptr<const GpuPaintWorkingPageArchive> fixture() {
    auto origin = CanonicalPageSource::create_default(8u, SurfacePaintState::Unpainted);
    check(bool(origin), "default origin");
    GpuPaintArchiveInput input;
    input.base_page_capacity = origin->source_page_capacity;
    input.facets = {0u, 1u, 2u};
    input.roots = {branch(input.base_page_capacity),
        branch(input.base_page_capacity + 4096u), branch(input.base_page_capacity + 8192u)};
    input.pages.resize(12288u, page(1u));
    for (uint32_t root = 0u; root < 3u; ++root) {
        // Parent plus two nested branches exercises seeded relocation and
        // exact hierarchy equality, rather than only four uniform tokens.
        input.pages[root*4096u] = page(root);
        const auto child = branch(input.base_page_capacity + root*4096u + 1u);
        std::copy(child.begin(), child.end(), input.pages[root*4096u].begin());
        input.pages[root*4096u+1u] = page(root+1u);
        input.pages[root*4096u+2u] = page(root+2u);
        const auto other = branch(input.base_page_capacity + root*4096u + 2u);
        std::copy(other.begin(), other.end(), input.pages[root*4096u].begin()+4u);
    }
    GpuPaintArchivePrepareOptions stable; stable.stable_page_addresses = true;
    auto result = GpuPaintWorkingPageArchive::prepare(origin, 8u,
        origin->source_page_capacity, {input}, stable);
    check(result && result->blocks.size() == 3u && result->stable_page_end ==
        input.base_page_capacity + 12288u, "stable cold fixture");
    return result;
}
static std::shared_ptr<const GpuPaintWorkingPageArchive> edit(
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& baseline,
    std::initializer_list<uint32_t> facets, Seed::Words states) {
    GpuPaintArchiveInput input;
    input.base_page_capacity = baseline->source_page_capacity + baseline->page_capacity();
    input.facets.assign(facets);
    for (uint32_t state : states) {
        if (state == UINT32_MAX) { input.roots.push_back(uniform(0u)); continue; }
        input.roots.push_back(branch(input.base_page_capacity + uint32_t(input.pages.size())));
        input.pages.push_back(page(state));
    }
    GpuPaintArchivePrepareOptions stable; stable.stable_page_addresses = true;
    auto result = GpuPaintWorkingPageArchive::prepare(baseline, 8u,
        baseline->source_page_capacity, {input}, stable);
    check(bool(result), "archive edit");
    return result;
}
static void cold_incremental_regression() {
    auto hot = fixture();
    auto initial = build(hot); verify(*hot, initial);
    auto seed = remember(hot, initial);
    auto baseline = cold(hot);
    check(!Seed::same_root(*hot, *baseline, *baseline->root(0u)), "raw/cold owner mismatch silently accepted");
    check(seed->rebind_cold(hot, baseline), "same-value committed cold rebind");
    auto unchanged = build(baseline, seed); verify(*baseline, unchanged);
    check(unchanged.reused_roots == 3u && unchanged.cold_blocks == 0u && unchanged.cold_bytes == 0u,
        "unchanged cold roots must perform no reads");
    auto full = build(baseline); verify(*baseline, full);
    check(full.cold_blocks == 3u && full.cold_bytes != 0u, "full cold baseline did not read all roots");
    auto changed = cold(edit(baseline, {1u}, {4u}));
    check(changed->cold_blocks[0u] == baseline->cold_blocks[0u] &&
        changed->cold_blocks[2u] == baseline->cold_blocks[2u], "cold conversion lost unchanged owners");
    check(!seed->rebind_cold(baseline, changed), "changed cold value must not receive same-value rebind");
    auto delta = build(changed, seed); verify(*changed, delta);
    auto delta_plain = build(changed, seed, false); verify(*changed, delta_plain);
    check(delta.reused_roots == 2u && delta.cold_blocks == 1u && delta.cold_bytes < full.cold_bytes,
        "changed cold root must read only delta blocks");
    auto replacement = remember(changed, delta);
    auto erased_added = cold(edit(changed, {2u, 3u}, {UINT32_MAX, 5u}));
    check(erased_added->root(2u)->node == uniform(0u), "erase did not restore default uniform state");
    auto after_erase = build(erased_added, replacement); verify(*erased_added, after_erase);
    check(after_erase.reused_roots == 2u && after_erase.cold_blocks == 1u && after_erase.roots.size() == 3u,
        "erase/add must preserve all unchanged roots and read only addition");
    // Undo branch shares root 0 and restores ancestor root 1, which must never
    // consume the newer seed's color just because the facet/hash matches.
    auto undo_branch = cold(edit(baseline, {2u}, {4u}));
    auto branch_output = build(undo_branch, replacement); verify(*undo_branch, branch_output);
    check(branch_output.reused_roots == 1u && branch_output.cold_blocks == 2u,
        "Undo branch did not reject changed immutable backing");
    auto forged = std::make_shared<GpuPaintWorkingPageArchive>(*baseline);
    auto mutable_block = std::make_shared<GpuPaintWorkingPageArchive::Block>();
    check(baseline->cold_blocks[0u]->read_block(*mutable_block), "forged proof fixture read");
    (*mutable_block)[0u][8u] = 6u;
    forged->blocks[0u] = mutable_block;
    check(!Seed::same_root(*baseline, *forged, *forged->root(0u)),
        "unchanged digest/node must not override a changed raw owner");
    auto transient = std::make_shared<GpuPaintWorkingPageArchive>(*baseline);
    auto transient_output = build(transient);
    auto expired_seed = remember(transient, transient_output);
    transient.reset();
    check(!expired_seed->source(), "display seed retained strong archive ownership");
    auto expired_output = build(baseline, expired_seed); verify(*baseline, expired_output);
    check(expired_output.reused_roots == 0u && expired_output.cold_blocks == 3u,
        "expired proof must safely fall back to complete read");
    std::cout << "cold reads full=" << full.cold_blocks << " unchanged=" << unchanged.cold_blocks
        << " delta=" << delta.cold_blocks << " undo_branch=" << branch_output.cold_blocks << '\n';
}
static void heavily_shared_root_regression() {
    auto origin = CanonicalPageSource::create_default(100u, SurfacePaintState::Unpainted);
    GpuPaintArchiveInput input;
    input.base_page_capacity = origin->source_page_capacity;
    for (uint32_t facet = 0u; facet < 100u; ++facet) {
        input.facets.push_back(facet);
        input.roots.push_back(branch(input.base_page_capacity));
    }
    input.pages.push_back(page(2u));
    auto hot = GpuPaintWorkingPageArchive::prepare(origin, 100u,
        origin->source_page_capacity, {input});
    check(bool(hot), "shared group archive");
    auto initial = build(hot); verify(*hot, initial);
    check(initial.roots.size() == 100u && initial.words.size() == 4u,
        "100 roots did not deduplicate into one group");
    auto seed = remember(hot, initial);
    auto archive = cold(hot);
    check(seed->rebind_cold(hot, archive), "shared seed cold rebind");
    auto output = build(archive, seed); verify(*archive, output);
    check(output.reused_roots == 100u && output.words.size() == 4u &&
        output.cold_blocks == 0u && output.physical_groups == 100u,
        "shared incremental reservation or physical coverage rejected 100 roots / one group");
    std::cout << "shared roots=100 encoded_groups=1 physical_groups=" << output.physical_groups
        << " cold_reads=" << output.cold_blocks << '\n';
}
// Reproduces the third-height-stroke admission cliff with the production
// archive, allocation planner, compiler and independent hierarchy-byte oracle.
// Physical visits are work, while the small shared token pool is the output.
static void streaming_physical_visit_regression() {
    auto origin = CanonicalPageSource::create_default(100u, SurfacePaintState::Unpainted);
    GpuPaintArchiveInput input;
    input.base_page_capacity = origin->source_page_capacity;
    for (uint32_t facet = 0u; facet < 100u; ++facet) {
        input.facets.push_back(facet);
        input.roots.push_back(branch(input.base_page_capacity));
    }
    input.pages.push_back(page(2u));
    const auto archive = GpuPaintWorkingPageArchive::prepare(origin, 100u,
        origin->source_page_capacity, {input});
    check(bool(archive), "bounded streaming archive fixture");
    uint64_t physical_groups = 0u;
    for (const uint64_t visits : archive->block_page_visits) physical_groups += visits;
    constexpr size_t word_limit = 16u;
    check(physical_groups * 4u > word_limit, "streaming fixture did not exceed physical limit");
    const auto plan = gpu_paint_compact_display_streaming_plan(physical_groups, 100u,
        word_limit, GpuPaintCompactGroupDedup::scratch_limit_bytes,
        GpuPaintCompactGroupDedup::scratch_limit_bytes + 4096u, 4096u);
    check(plan.admitted(), "raw physical visits denied a compact output that fits the hard limit");
    Output output;
    output.words.reserve(plan.word_count);
    output.roots.reserve(plan.mixed_root_count);
    GpuPaintArchiveReadCursor reader(*archive, 1u);
    GpuPaintCompactGroupDedup dedup;
    check(dedup.initialize(256u), "streaming dedup initialization");
    std::atomic<bool> cancel{false};
    uint64_t visited = 0u, physical_words = 0u;
    const char* reason = "none";
    const auto result = Compile::compile(*archive, reader, nullptr, {}, 0u,
        physical_groups, 100u, plan.word_limit, output.words, output.roots,
        output.max_material, &dedup, cancel, visited, physical_words, reason, &plan);
    check(result == Compile::Result::Complete, reason);
    check(physical_words == physical_groups * 4u && output.words.size() == 4u &&
        output.words.capacity() <= word_limit && output.roots.size() == 100u,
        "bounded streaming lost physical coverage or exceeded the shared-output cap");
    verify(*archive, output);
}
static void streaming_full_output_repeat_regression() {
    constexpr uint32_t count = 10000u;
    auto origin = CanonicalPageSource::create_default(count, SurfacePaintState::Unpainted);
    GpuPaintArchiveInput input;
    input.base_page_capacity = origin->source_page_capacity;
    for (uint32_t facet = 0u; facet < count; ++facet) {
        input.facets.push_back(facet);
        input.roots.push_back(branch(input.base_page_capacity));
    }
    input.pages.push_back(page(2u));
    auto archive = GpuPaintWorkingPageArchive::prepare(origin, count,
        origin->source_page_capacity, {input});
    check(bool(archive), "full-pool repeated-root archive fixture");
    uint64_t groups = 0u;
    for (const auto visits : archive->block_page_visits) groups += visits;
    const auto plan = gpu_paint_compact_display_streaming_plan(groups, count, 4u,
        GpuPaintCompactGroupDedup::scratch_limit_bytes,
        GpuPaintCompactGroupDedup::scratch_limit_bytes + (256u << 10u), 128u << 10u);
    check(plan.admitted() && plan.word_limit == 4u && plan.word_count == 4u,
        "full shared-output pool was rejected before bounded root compilation");
    Output output;
    output.words.reserve(plan.word_count); output.roots.reserve(plan.mixed_root_count);
    GpuPaintArchiveReadCursor reader(*archive, 1u);
    GpuPaintCompactGroupDedup dedup;
    check(dedup.initialize(256u), "full-pool repeated-root dedup initialization");
    std::atomic<bool> cancel{false};
    uint64_t visited = 0u, physical_words = 0u;
    const char* reason = "none";
    check(Compile::compile(*archive, reader, nullptr, {}, 0u, groups, count,
        plan.word_limit, output.words, output.roots, output.max_material, &dedup,
        cancel, visited, physical_words, reason, &plan) == Compile::Result::Complete, reason);
    check(output.words.size() == 4u && output.roots.size() == count &&
        physical_words == groups * 4u && output.words.capacity() < physical_words &&
        output.words.capacity() <= plan.work_word_limit,
        "full output pool expanded into a raw physical reservation or lost coverage");
    verify(*archive, output);
    auto seed = remember(archive, output);
    GpuPaintArchiveInput edit_input;
    edit_input.base_page_capacity = archive->source_page_capacity + archive->page_capacity();
    edit_input.facets = {7u}; edit_input.roots = {branch(edit_input.base_page_capacity)};
    edit_input.pages = {page(4u)};
    const auto changed = GpuPaintWorkingPageArchive::prepare(archive, count,
        archive->source_page_capacity, {edit_input});
    check(bool(changed), "streaming seeded successor archive");
    uint64_t changed_groups = 0u;
    for (const auto visits : changed->block_page_visits) changed_groups += visits;
    Seed::Roots reused;
    uint64_t reusable_groups = 0u;
    check(Compile::select_reused(*changed, *archive, *seed, changed_groups, cancel,
        reused, reusable_groups) && reused.size() == count - 1u,
        "streaming seed accepted changed backing or lost unchanged roots");
    const auto seeded_plan = gpu_paint_compact_display_streaming_plan(changed_groups, count,
        16u, GpuPaintCompactGroupDedup::scratch_limit_bytes + seed->retained_bytes() +
        uint64_t(reused.capacity()) * 8u, GpuPaintCompactGroupDedup::scratch_limit_bytes +
        (1024u << 10u), 128u << 10u, seed->words().size());
    check(seeded_plan.admitted(), "streaming seed plan");
    Output delta;
    delta.words.reserve(seeded_plan.word_count); delta.roots.reserve(seeded_plan.mixed_root_count);
    GpuPaintArchiveReadCursor next_reader(*changed, 1u);
    GpuPaintCompactGroupDedup next_dedup;
    check(next_dedup.initialize(256u), "streaming successor dedup initialization");
    check(Compile::compile(*changed, next_reader, seed.get(), reused, reusable_groups,
        changed_groups, count, seeded_plan.word_limit, delta.words, delta.roots,
        delta.max_material, &next_dedup, cancel, visited, physical_words, reason,
        &seeded_plan) == Compile::Result::Complete, reason);
    check(physical_words == changed_groups * 4u && delta.words.size() == 8u &&
        seed->words().size() == 4u, "streaming successor changed its immutable seed or lost physical visits");
    verify(*changed, delta);
}

static void streaming_canonical_retry_regression() {
    SurfacePaintHierarchySnapshot snapshot;
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    const auto root = surface_paint_root_cell_key(0u);
    nodes.push_back({root, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
    for (uint32_t child = 0u; child < 4u; ++child) {
        SurfacePaintCellKey key;
        check(surface_paint_child_cell_key(root, static_cast<SurfacePaintChild>(child), key), "canonical child key");
        nodes.push_back({key, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
        for (uint32_t grandchild = 0u; grandchild < 4u; ++grandchild) {
            SurfacePaintCellKey leaf;
            check(surface_paint_child_cell_key(key, static_cast<SurfacePaintChild>(grandchild), leaf), "canonical leaf key");
            nodes.push_back({leaf, SurfacePaintHierarchyNodeKind::Uniform,
                static_cast<SurfacePaintState>(1u + (child + grandchild) % 5u)});
        }
    }
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    snapshot.nodes.assign(nodes.begin(), nodes.end());
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    check(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot, receipt), "canonical retry receipt");
    const auto archive = CanonicalPageSource::create(receipt, 1u);
    check(archive && archive->roots.size() == 1u, "canonical retry archive");
    const auto& archived_root = archive->roots[0u];
    uint64_t groups = 0u;
    for (const auto visits : archive->block_page_visits) groups += visits;
    check(groups == 5u, "canonical retry group count");
    GpuPaintArchiveReadCursor reader(*archive, 1u);
    Seed::Words prefix{1u, 2u, 3u, 4u}; prefix.reserve(8u);
    const auto prefix_copy = prefix;
    std::atomic<bool> cancel{false};
    uint32_t token = UINT32_MAX, material = 0u;
    const char* reason = "none";
    check(reader.append_canonical_compact_root(archived_root, prefix, 8u, token,
        material, cancel, reason) == GpuPaintCanonicalCompactStatus::Failed &&
        prefix == prefix_copy && std::string(reason) == "physical_count_mismatch",
        "canonical failed append did not roll back the existing output prefix");
    auto plan = gpu_paint_compact_display_streaming_plan(groups, 1u, 64u,
        GpuPaintCompactGroupDedup::scratch_limit_bytes,
        GpuPaintCompactGroupDedup::scratch_limit_bytes + (64u << 10u), 64u << 10u);
    check(plan.admitted(), "canonical retry plan");
    plan.word_count = 4u; // Forces the first direct append to fail atomically.
    Output output;
    output.words.reserve(plan.word_count); output.roots.reserve(plan.mixed_root_count);
    GpuPaintCompactGroupDedup dedup;
    check(dedup.initialize(256u), "canonical retry dedup initialization");
    uint64_t visited = 0u, physical_words = 0u;
    check(Compile::compile(*archive, reader, nullptr, {}, 0u, groups, 1u,
        plan.word_limit, output.words, output.roots, output.max_material, &dedup,
        cancel, visited, physical_words, reason, &plan) == Compile::Result::Complete, reason);
    check(physical_words == 20u && reader.stats().canonical_compact_failed_roots == 2u &&
        reader.stats().canonical_compact_roots == 1u &&
        output.words.size() <= plan.word_limit,
        "canonical retry appended a partial root twice or bypassed the hard cap");
    verify(*archive, output);
}

static void streaming_single_root_alias_regression() {
    auto origin = CanonicalPageSource::create_default(1u, SurfacePaintState::Unpainted);
    GpuPaintArchiveInput input;
    input.base_page_capacity = origin->source_page_capacity;
    input.facets = {0u}; input.roots = {branch(input.base_page_capacity)};
    input.pages = {page(0u), page(0u), page(1u)};
    for (uint32_t level = 0u; level < 2u; ++level) {
        const auto child = branch(input.base_page_capacity + level + 1u);
        for (uint32_t index = 0u; index < 4u; ++index)
            std::copy(child.begin(), child.end(), input.pages[level].begin() + index * 4u);
    }
    const auto archive = GpuPaintWorkingPageArchive::prepare(origin, 1u,
        origin->source_page_capacity, {input});
    check(bool(archive), "single-root alias archive fixture");
    uint64_t groups = 0u;
    for (const auto visits : archive->block_page_visits) groups += visits;
    check(groups == 21u, "single-root alias physical evidence");
    const auto plan = gpu_paint_compact_display_streaming_plan(groups, 1u, 12u,
        GpuPaintCompactGroupDedup::scratch_limit_bytes,
        GpuPaintCompactGroupDedup::scratch_limit_bytes + (64u << 10u), 64u << 10u);
    check(plan.admitted() && plan.word_limit == 12u, "single-root alias plan");
    Output output;
    output.words.reserve(plan.word_count); output.roots.reserve(plan.mixed_root_count);
    GpuPaintArchiveReadCursor reader(*archive, 1u);
    GpuPaintCompactGroupDedup dedup;
    check(dedup.initialize(256u), "single-root alias dedup initialization");
    std::atomic<bool> cancel{false};
    uint64_t visited = 0u, physical_words = 0u;
    const char* reason = "none";
    check(Compile::compile(*archive, reader, nullptr, {}, 0u, groups, 1u,
        plan.word_limit, output.words, output.roots, output.max_material, &dedup,
        cancel, visited, physical_words, reason, &plan) == Compile::Result::Complete, reason);
    check(physical_words == 84u && output.words.size() == 12u &&
        dedup.reused_groups == 18u && output.words.capacity() <= plan.work_word_limit,
        "single-root temporary compilation lost levels or bypassed final output admission");
    verify(*archive, output);
}

static std::shared_ptr<const GpuPaintWorkingPageArchive> streaming_unique_fixture(uint32_t count) {
    auto origin = CanonicalPageSource::create_default(count, SurfacePaintState::Unpainted);
    GpuPaintArchiveInput input;
    input.base_page_capacity = origin->source_page_capacity;
    for (uint32_t facet = 0u; facet < count; ++facet) {
        input.facets.push_back(facet);
        input.roots.push_back(branch(input.base_page_capacity + facet));
        auto encoded = page(0u);
        for (uint32_t child = 0u; child < 4u; ++child) {
            const auto value = uniform(child == 3u ? 63u : (facet >> (child * 6u)) & 63u);
            std::copy(value.begin(), value.end(), encoded.begin() + child * 4u);
        }
        input.pages.push_back(encoded);
    }
    auto archive = GpuPaintWorkingPageArchive::prepare(origin, count,
        origin->source_page_capacity, {input});
    check(bool(archive), "unique streaming archive fixture");
    return archive;
}

static void streaming_growth_and_protection_regression() {
    // 1,300 distinct four-token roots force a real reallocation past the
    // 4,096-word initial reserve. The oracle does not assume token ordering.
    const auto archive = streaming_unique_fixture(1300u);
    const auto immutable_first = archive->roots[0u].node;
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    const uint64_t workspace = GpuPaintCompactGroupDedup::scratch_limit_bytes;
    const auto run = [&](uint64_t host_limit, uint64_t gpu_limit,
                         bool cancelled, bool wrong_count, bool expect_complete,
                         const char* expected_reason, bool use_dedup = true) {
        const auto plan = gpu_paint_compact_display_streaming_plan(1300u, 1300u,
            8192u, workspace, host_limit, gpu_limit);
        check(plan.admitted(), "streaming protection fixture admission");
        uint64_t measured_peak = 0u;
        {
            SurfacePaintHostMemoryScope memory(host_limit);
            {
                Output output;
                output.words.reserve(plan.word_count);
                output.roots.reserve(plan.mixed_root_count);
                GpuPaintArchiveReadCursor reader(*archive, 1u);
                GpuPaintCompactGroupDedup dedup;
                check(dedup.initialize(), "streaming growth dedup initialization");
                std::atomic<bool> cancel{cancelled};
                uint64_t visited = 0u, physical_words = 0u;
                const char* reason = "none";
                const auto result = Compile::compile(*archive, reader, nullptr, {},
                    0u, wrong_count ? 1301u : 1300u, 1300u, plan.word_limit,
                    output.words, output.roots, output.max_material, use_dedup ? &dedup : nullptr,
                    cancel, visited, physical_words, reason, &plan);
                if (expect_complete) {
                    check(result == Compile::Result::Complete, reason);
                    check(output.words.size() == 5200u && output.words.capacity() > plan.word_count &&
                        output.words.capacity() <= plan.word_limit && physical_words == 5200u,
                        "streaming growth lost the exact physical/output bounds");
                    verify(*archive, output);
                } else if (cancelled) {
                    check(result == Compile::Result::Cancelled && output.words.empty() && output.roots.empty() &&
                        reader.stats().cold_blocks == 0u, "cancelled streaming compile read or published data");
                } else {
                    check(result == Compile::Result::Failed && std::string(reason) == expected_reason,
                        "streaming compile bypassed host overlap, output cap, or physical-count protection");
                }
            }
            measured_peak = memory.peak_bytes;
            check(memory.valid && memory.used_bytes == 0u && measured_peak <= memory.limit_bytes,
                "streaming private workspace escaped accounting or exceeded its limit");
        }
        check(archive->roots[0u].node == immutable_first &&
            surface_paint_host_memory().stats().used_bytes == ledger_before,
            "streaming failure changed authority or leaked global ledger bytes");
    };
    const uint64_t normal_host_limit = workspace + (128u << 10u);
    run(normal_host_limit, 128u << 10u, false, false, true, "none");
    run(normal_host_limit, 128u << 10u, false, false, true, "none", false);
    run(normal_host_limit, 128u << 10u, true, false, false, "none");
    run(normal_host_limit, 128u << 10u, false, true, false, "physical_count_mismatch");
    // Final output would fit, but its new reserve must coexist with the old
    // capacity. Refusing that peak is required, rather than raising the quota.
    run(workspace + 1300u * 8u + 32u + 33000u, 128u << 10u,
        false, false, false, "compact_growth_host_limit");
    // The GPU grant admits only 4,096 output words; distinct roots must fail
    // even though the larger host quota would permit continued compilation.
    run(normal_host_limit, 1300u * 8u + 4096u * 4u,
        false, false, false, "word_limit");
}
static void compiler_failure_regression() {
    auto archive = fixture();
    uint64_t groups = 0u;
    for (uint64_t visits : archive->block_page_visits) groups += visits;
    Seed::Words words; words.reserve(size_t(groups * 4u));
    Seed::Roots roots, reused; roots.reserve(3u);
    GpuPaintArchiveReadCursor reader(*archive);
    std::atomic<bool> cancel{true};
    uint32_t max_material = 0u;
    uint64_t visited = 0u, physical = 0u;
    const char* reason = "none";
    check(Compile::compile(*archive, reader, nullptr, reused, 0u, groups, 3u,
        size_t(groups*4u), words, roots, max_material, nullptr, cancel,
        visited, physical, reason) == Compile::Result::Cancelled && words.empty() &&
        roots.empty() && reader.stats().cold_blocks == 0u, "cancelled compile must not read/publish");
    cancel.store(false);
    check(Compile::compile(*archive, reader, nullptr, reused, 0u, groups+1u, 3u,
        size_t(groups*4u), words, roots, max_material, nullptr, cancel,
        visited, physical, reason) == Compile::Result::Failed &&
        std::string(reason) == "physical_count_mismatch", "incomplete physical coverage was accepted");
    words.clear(); roots.clear();
    Seed::Roots invalid_roots{{0u, 0x80000000u}};
    Seed::Words invalid_words{0x800000ffu, 1u, 2u, 3u};
    auto invalid = Seed::create(archive, invalid_roots, invalid_words, 3u);
    check(bool(invalid), "invalid seed fixture admission");
    reused.push_back({0u, 0x80000000u});
    GpuPaintCompactGroupDedup dedup; check(dedup.initialize(256u), "invalid seed dedup init");
    check(Compile::compile(*archive, reader, invalid.get(), reused, 3u, groups, 3u,
        size_t(groups*4u), words, roots, max_material, &dedup, cancel,
        visited, physical, reason) == Compile::Result::Failed &&
        std::string(reason) == "compact_seed_invalid", "invalid seed must fail rather than remain pending");
}
static void cap_and_cross_scope_regression() {
    check(Seed::globally_retained_bytes() == 0u, "previous seed leaked");
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    auto archive = CanonicalPageSource::create_default(1u, SurfacePaintState::Unpainted);
    Seed::Roots roots; Seed::Words words;
    words.reserve((17u << 20u)/4u); words.assign({1u, 2u, 3u, 4u});
    auto seed = Seed::create(archive, roots, words, 4u);
    check(seed && Seed::globally_retained_bytes() > (17u << 20u), "global seed accounting");
    auto worker_lease = seed;
    seed.reset();
    Seed::Roots next_roots; Seed::Words next_words;
    next_words.reserve((17u << 20u)/4u); next_words.assign({1u, 2u, 3u, 4u});
    const auto capacity = next_words.capacity();
    check(!Seed::create(archive, next_roots, next_words, 4u) && next_words.capacity() == capacity,
        "old worker lease was omitted from cap or rejected input was moved");
    worker_lease.reset();
    auto replacement = Seed::create(archive, next_roots, next_words, 4u);
    check(bool(replacement), "retired previous seed still blocked replacement admission");
    replacement.reset();
    Seed::Words oversized; Seed::Roots no_roots;
    oversized.reserve(Seed::process_limit_bytes/4u);
    check(!Seed::create(archive, no_roots, oversized, 0u), "oversized seed bypassed global cap");
    Seed::Words().swap(oversized);
    archive.reset();
    // Last weak tracked archive control block retires under another producer
    // scope. Its release must not debit or corrupt that producer's workspace.
    auto weak_archive = surface_paint_host_shared<GpuPaintWorkingPageArchive>();
    Seed::Words small; Seed::Roots small_roots; small.assign({1u, 2u, 3u, 4u});
    auto cross_scope = Seed::create(weak_archive, small_roots, small, 4u);
    weak_archive.reset();
    bool scope_ok = false;
    std::thread worker([owned = std::move(cross_scope), &scope_ok]() mutable {
        SurfacePaintHostMemoryScope scope(4096u);
        SurfacePaintHostVector<uint32_t> sentinel(4u, 7u);
        const auto used = scope.used_bytes;
        owned.reset();
        scope_ok = scope.valid && scope.used_bytes == used;
    });
    worker.join();
    check(scope_ok && Seed::globally_retained_bytes() == 0u, "cross-thread seed retirement corrupts private scope");
    check(surface_paint_host_memory().stats().used_bytes == ledger_before, "seed ledger charge did not retire");
}
// Break caught: the real cold compiler rejects a shareable repeated-root
// value by reserving all G*16 bytes before bounded root deduplication.
static TriangleSelector::TriangleSplittingData legacy_compact_wire_fixture(uint32_t roots) {
    TriangleSelector::TriangleSplittingData data;
    data.used_states.resize(65u, false);
    for (uint32_t facet = 0u; facet < roots; ++facet) {
        data.triangles_to_split.emplace_back(int(facet), int(data.bitstream.size()));
        // Independent hand-written stream: branch, then children 3,2,1,0.
        // States 5 and 4 use the real nibble extension after base state 3.
        for (const uint32_t code : {3u, 12u, 2u, 12u, 1u, 8u, 4u})
            for (uint32_t bit = 0u; bit < 4u; ++bit)
                data.bitstream.push_back((code & (1u << bit)) != 0u);
    }
    data.used_states[1u] = data.used_states[2u] = true;
    data.used_states[4u] = data.used_states[5u] = true;
    return data;
}
static void legacy_compact_flat_bytes_regression() {
    auto data = legacy_compact_wire_fixture(2u);
    std::atomic<bool> cancel{false};
    GpuPaintLegacyCompactCompileReport report;
    SurfacePaintHostVector<uint32_t> roots, groups;
    SurfacePaintHostMemoryScope scope(64u << 10u);
    check(gpu_paint_compile_legacy_compact(data, 2u, cancel, 64u << 10u,
        64u << 10u, report, roots, groups), "legacy cold flat fixture rejected");
    check((roots == SurfacePaintHostVector<uint32_t>{0x80000000u, 0x80000001u}) &&
        (groups == SurfacePaintHostVector<uint32_t>{1u,2u,4u,5u,1u,2u,4u,5u}) &&
        report.planned_groups == 2u && report.planned_gpu_bytes == 40u &&
        report.max_material == 5u && scope.valid,
        "flat-fit cold output bytes/order or counts changed");
    scope.close();
}
static void legacy_compact_adaptive_regression()
{
    TriangleSelector::TriangleSplittingData data;
    data.triangles_to_split.emplace_back(0, 0);
    for (uint8_t nibble : {5, 10, 0, 4, 8, 4})
        for (uint8_t bit = 0; bit < 4; ++bit) data.bitstream.push_back((nibble >> bit) & 1);
    std::atomic<bool> cancel{false};
    GpuPaintLegacyCompactCompileReport report;
    SurfacePaintHostVector<uint32_t> roots, groups;
    check(gpu_paint_compile_legacy_compact(data, 1, cancel, 65536, 65536, report, roots, groups) &&
        roots == SurfacePaintHostVector<uint32_t>{0x80000000u} &&
        groups == SurfacePaintHostVector<uint32_t>{1, 0x80000001u, 0, 0x40000002u, 2, 1, 0, 0x40000006u},
        "nested adaptive compact wire lost its selector order, marker or padding");
}

static void legacy_compact_failure_atomic_regression() {
    auto data = legacy_compact_wire_fixture(2u);
    std::atomic<bool> cancel{true};
    GpuPaintLegacyCompactCompileReport report;
    SurfacePaintHostVector<uint32_t> roots{17u}, groups{23u};
    const auto preserved = [&] { return roots.size()==1u && roots[0]==17u &&
        groups.size()==1u && groups[0]==23u; };
    check(!gpu_paint_compile_legacy_compact(data,2u,cancel,65536u,65536u,
        report,roots,groups) && std::string(report.failure_reason)=="cancelled" && preserved(),
        "cancelled cold compile replaced old output");
    cancel.store(false);
    report = {};
    check(!gpu_paint_compile_legacy_compact(data,2u,cancel,1u,65536u,
        report,roots,groups) && std::string(report.failure_reason)=="host_plan_rejected" && preserved(),
        "cold output quota denial replaced old output");
    report = {};
    check(!gpu_paint_compile_legacy_compact(data,2u,cancel,65536u,16u,
        report,roots,groups) && std::string(report.failure_reason)=="gpu_plan_rejected" && preserved(),
        "cold GPU denial replaced old output");
    data.bitstream.pop_back();
    report = {};
    check(!gpu_paint_compile_legacy_compact(data,2u,cancel,65536u,65536u,
        report,roots,groups) && preserved(), "corrupt cold stream replaced old output");
}
static void legacy_compact_streaming_repeated_roots_regression() {
    // Small fixed worker quota, NOT a strict-scale asset/qualification. The
    // immutable 28-bit-per-facet source is built before the private worker scope.
    constexpr uint32_t count = 500000u;
    constexpr uint64_t host_limit = 9u << 20u, gpu_limit = 16u << 20u;
    static_assert(uint64_t(count)*20u + 64u > host_limit,
        "old root + G*16 plan must exceed this quota");
    static_assert(uint64_t(count)*4u + 16u +
        GpuPaintCompactGroupDedup::scratch_limit_bytes + 256u < host_limit,
        "bounded shared output and the unchanged dedup workspace must fit");
    auto data = legacy_compact_wire_fixture(count);
    std::atomic<bool> cancel{false};
    GpuPaintLegacyCompactCompileReport report;
    SurfacePaintHostVector<uint32_t> roots, groups;
    SurfacePaintHostMemoryScope scope(host_limit);
    const bool complete = gpu_paint_compile_legacy_compact(data,count,cancel,
        host_limit,gpu_limit,report,roots,groups);
    if (!complete)
        throw std::runtime_error(std::string("legacy cold repeated roots must fit shared output: ")+
            report.failure_reason);
    check(report.planned_groups==count && roots.size()==count && groups.size()==4u &&
        (groups==SurfacePaintHostVector<uint32_t>{1u,2u,4u,5u}) &&
        std::all_of(roots.begin(),roots.end(),[](uint32_t token){return token==0x80000000u;}) &&
        scope.valid && scope.peak_bytes<=host_limit,
        "streaming cold compile lost full G/semantics or escaped quota");
    scope.close();
}
// These small CPU regressions never certify a strict-scale asset or native draw.
static void legacy_compact_append_nibble(TriangleSelector::TriangleSplittingData& data,
    uint32_t code) {
    for (uint32_t bit=0u;bit<4u;++bit) data.bitstream.push_back((code&(1u<<bit))!=0u);
}
static void legacy_compact_append_leaf(TriangleSelector::TriangleSplittingData& data,
    uint32_t state) {
    if (state<3u) legacy_compact_append_nibble(data,state<<2u);
    else {
        legacy_compact_append_nibble(data,12u);
        uint32_t remainder=state-3u;
        while(remainder>=15u) { legacy_compact_append_nibble(data,15u); remainder-=15u; }
        legacy_compact_append_nibble(data,remainder);
    }
    if(state<data.used_states.size()) data.used_states[state]=true;
}
static TriangleSelector::TriangleSplittingData legacy_compact_nested_fixture(uint32_t count) {
    TriangleSelector::TriangleSplittingData data;
    for(uint32_t facet=0u;facet<count;++facet) {
        data.triangles_to_split.emplace_back(int(facet),int(data.bitstream.size()));
        legacy_compact_append_nibble(data,3u);
        legacy_compact_append_leaf(data,5u);
        legacy_compact_append_leaf(data,4u);
        legacy_compact_append_leaf(data,2u);
        legacy_compact_append_nibble(data,3u);
        for(uint32_t state : {4u,3u,2u,1u}) legacy_compact_append_leaf(data,state);
    }
    return data;
}
static TriangleSelector::TriangleSplittingData legacy_compact_full_root_fixture(
    uint32_t depth,uint32_t roots) {
    TriangleSelector::TriangleSplittingData data;
    const auto append=[&](auto&& self,uint32_t remaining,uint32_t state)->void {
        if(!remaining) { legacy_compact_append_leaf(data,state); return; }
        legacy_compact_append_nibble(data,3u);
        for(int child=3;child>=0;--child) self(self,remaining-1u,1u+uint32_t(child&1));
    };
    for(uint32_t facet=0u;facet<roots;++facet) {
        data.triangles_to_split.emplace_back(int(facet),int(data.bitstream.size()));
        append(append,depth,1u);
    }
    return data;
}
static void legacy_compact_nested_stream_regression() {
    // G=600,000 needs 10,800,064 old-plan bytes. Identical exact nested roots
    // need two shared groups; no hash or compiler computes the expected words.
    constexpr uint32_t count=300000u;
    auto data=legacy_compact_nested_fixture(count);
    SurfacePaintHostVector<uint32_t> roots,groups;
    std::atomic<bool> cancel{false};
    GpuPaintLegacyCompactCompileReport report;
    SurfacePaintHostMemoryScope scope(9u<<20u);
    check(gpu_paint_compile_legacy_compact(data,count,cancel,9u<<20u,16u<<20u,
        report,roots,groups),"nested cold streaming compile rejected");
    check(report.streaming && report.planned_groups==600000u && report.stored_groups==2u &&
        report.planned_gpu_bytes==uint64_t(count)*4u+32u && report.max_material==5u &&
        (groups==SurfacePaintHostVector<uint32_t>{1u,2u,3u,4u,0x80000000u,2u,4u,5u}) &&
        roots.size()==count && std::all_of(roots.begin(),roots.end(),
            [](uint32_t token){return token==0x80000001u;}) && scope.valid,
        "nested cold intern relocation changed exact content/G/S");
    scope.close();
}
static void legacy_compact_dedup_collision_regression() {
    // The real one-slot API deliberately evicts child/parent at every step.
    // Repeating a signature is not permission to merge different token words.
    SurfacePaintHostVector<uint32_t> words;
    words.reserve(16u);
    words.assign({0x80000001u,2u,4u,5u,1u,2u,3u,4u});
    std::atomic<bool> cancel{false};
    GpuPaintCompactGroupDedup dedup;
    check(dedup.initialize(1u),"collision workspace init");
    uint32_t first=0x80000000u;
    check(dedup.compact_root(words,0u,first,cancel)==GpuPaintCompactGroupDedup::Result::Complete &&
        first==0x80000001u && words.size()==8u,"first collision root relocation");
    words.insert(words.end(),{0x80000003u,2u,4u,5u,1u,2u,3u,4u});
    uint32_t second=0x80000002u;
    check(dedup.compact_root(words,8u,second,cancel)==GpuPaintCompactGroupDedup::Result::Complete &&
        second==0x80000003u && dedup.physical_groups==4u && words.size()==16u &&
        (words==SurfacePaintHostVector<uint32_t>{1u,2u,3u,4u,0x80000000u,2u,4u,5u,
            1u,2u,3u,4u,0x80000002u,2u,4u,5u}),
        "collision merged foreign children or promised impossible compression");
}
static void legacy_compact_stored_limit_regression() {
    constexpr uint32_t count=500000u;
    auto data=legacy_compact_wire_fixture(count);
    // The second root has child3=6 rather than 5; all other raw roots stay exact.
    data.bitstream[28u+8u]=true;
    data.used_states[6u]=true;
    SurfacePaintHostVector<uint32_t> roots{17u},groups{23u};
    const auto baseline=surface_paint_host_memory().stats().used_bytes;
    std::atomic<bool> cancel{false};
    GpuPaintLegacyCompactCompileReport report;
    SurfacePaintHostMemoryScope scope(9u<<20u);
    check(!gpu_paint_compile_legacy_compact(data,count,cancel,9u<<20u,
        uint64_t(count)*4u+16u,report,roots,groups) && report.streaming &&
        std::string(report.failure_reason)=="shared_word_limit" &&
        roots.size()==1u && roots[0]==17u && groups.size()==1u && groups[0]==23u &&
        scope.valid && scope.used_bytes==0u && scope.peak_bytes<=scope.limit_bytes &&
        surface_paint_host_memory().stats().used_bytes==baseline,
        "non-shareable S escaped original GPU output cap or replaced old output");
    scope.close();
}
static void legacy_compact_oversized_root_regression() {
    // One real depth10 root: (4^10-1)/3=349,525 branches, 1,398,100 words.
    // It exceeds the unchanged 1,048,576-word root workspace. A small GPU
    // output grant chooses streaming; count rejects before allocating scratch.
    auto data=legacy_compact_full_root_fixture(10u,1u);
    SurfacePaintHostVector<uint32_t> roots{17u},groups{23u};
    std::atomic<bool> cancel{false};
    GpuPaintLegacyCompactCompileReport report;
    SurfacePaintHostMemoryScope scope(9u<<20u);
    check(!gpu_paint_compile_legacy_compact(data,1u,cancel,9u<<20u,4096u,
        report,roots,groups) && report.planned_groups==349525u && report.streaming &&
        std::string(report.failure_reason)=="root_window_limit" &&
        roots.size()==1u && roots[0]==17u && groups.size()==1u && groups[0]==23u &&
        scope.valid && scope.peak_bytes==0u,
        "oversized cold root allocated an unbounded temporary or replaced old output");
    scope.close();
}
static void legacy_compact_count_address_boundary_regression() {
    // Seed only the internal count state of the genuine two-root parser.
    // This tests arithmetic/guard separation, not a real strict-size traversal.
    auto data=legacy_compact_wire_fixture(2u);
    std::atomic<bool> cancel{false};
    using Parser=legacy_compact_compile_detail::LegacyCompactParser<decltype(data)>;
    Parser count{data,nullptr,cancel};
    count.group_count=67108863u;
    check(count.parse(2u,nullptr) && count.group_count==67108865u,
        "logical G still uses the old storage-address boundary");
    uint64_t groups=UINT64_MAX-1u;
    check(legacy_compact_compile_detail::add_groups(groups,1u) && groups==UINT64_MAX &&
        !legacy_compact_compile_detail::add_groups(groups,1u) && groups==UINT64_MAX,
        "logical group count wrapped or changed on overflow refusal");
}
static void legacy_compact_growth_overlap_regression() {
    SurfacePaintHostMemoryScope scope(800u);
    SurfacePaintHostVector<uint32_t> words;
    words.reserve(128u);
    words.assign(128u,7u);
    legacy_compact_compile_detail::LegacyCompactGrowth growth{1024u,1024u,0u,800u};
    const char* failure="none";
    check(!growth.ensure(words,129u,failure) && words.capacity()==128u && words.size()==128u &&
        words.front()==7u && words.back()==7u && scope.valid && scope.used_bytes==544u &&
        scope.rejected_bytes==0u,
        "cold growth ignored live old capacity or tried an over-budget replacement");
    scope.close();
}
static void legacy_compact_allocation_denial_regression() {
    auto data=legacy_compact_wire_fixture(500000u);
    SurfacePaintHostVector<uint32_t> roots{17u},groups{23u};
    const auto preserved=[&]{return roots.size()==1u && roots[0]==17u &&
        groups.size()==1u && groups[0]==23u;};
    const auto baseline=surface_paint_host_memory().stats().used_bytes;
    std::atomic<bool> cancel{false};
    GpuPaintLegacyCompactCompileReport report;
    {
        // Dense roots fit, the next dedup reserve does not. initialize() must
        // retire its real partial allocation under the same caller scope.
        SurfacePaintHostMemoryScope scope(4u<<20u);
        check(!gpu_paint_compile_legacy_compact(data,500000u,cancel,9u<<20u,16u<<20u,
            report,roots,groups) && std::string(report.failure_reason)=="dedup_workspace_rejected" &&
            preserved() && scope.valid && scope.used_bytes==0u && scope.rejected_bytes>0u,
            "cold dedup workspace denial leaked/credited a foreign allocation");
        scope.close();
    }
    struct RestoreLimit {
        uint64_t old;
        ~RestoreLimit(){surface_paint_host_memory().set_limit(old);}
    } restore{surface_paint_host_memory().stats().limit_bytes};
    surface_paint_host_memory().set_limit(baseline+64u);
    bool denied=false;
    try {
        SurfacePaintHostMemoryScope scope(9u<<20u);
        gpu_paint_compile_legacy_compact(data,500000u,cancel,9u<<20u,16u<<20u,
            report,roots,groups);
    } catch(const SurfacePaintHostMemoryExceeded&) { denied=true; }
    check(denied && preserved() && surface_paint_host_memory().stats().used_bytes==baseline,
        "cold compile bypassed global ledger denial or damaged retained output");
}
static void legacy_compact_cancel_during_fill_regression() {
    auto source=legacy_compact_full_root_fixture(7u,100u);
    std::atomic<bool> cancel{false};
    using Mappings=decltype(source.triangles_to_split);
    struct ObservedData {
        const Mappings& triangles_to_split;
        struct Bits {
            const std::vector<bool>& values;
            std::atomic<bool>& cancel;
            size_t cancel_after;
            mutable size_t reads=0u;
            size_t size()const{return values.size();}
            bool empty()const{return values.empty();}
            bool operator[](size_t index)const{
                if(++reads==cancel_after)cancel.store(true,std::memory_order_relaxed);
                return values[index];
            }
        } bitstream;
    } data{source.triangles_to_split,{source.bitstream,cancel,source.bitstream.size()+16u}};
    SurfacePaintHostVector<uint32_t> roots{17u},groups{23u};
    GpuPaintLegacyCompactCompileReport report;
    SurfacePaintHostMemoryScope scope(7u<<20u);
    check(!gpu_paint_compile_legacy_compact(data,100u,cancel,7u<<20u,16u<<20u,
        report,roots,groups) && report.streaming &&
        std::string(report.failure_reason)=="cancelled" &&
        data.bitstream.reads>source.bitstream.size() &&
        roots.size()==1u && roots[0]==17u && groups.size()==1u && groups[0]==23u &&
        scope.valid && scope.used_bytes==0u,
        "cancellation inside a real cold fill published partial output or escaped quota");
    scope.close();
}
int main() {
    try { cold_incremental_regression(); heavily_shared_root_regression(); streaming_physical_visit_regression(); streaming_full_output_repeat_regression(); streaming_canonical_retry_regression(); streaming_single_root_alias_regression(); streaming_growth_and_protection_regression(); compiler_failure_regression(); cap_and_cross_scope_regression(); legacy_compact_flat_bytes_regression(); legacy_compact_adaptive_regression(); legacy_compact_failure_atomic_regression(); legacy_compact_nested_stream_regression(); legacy_compact_dedup_collision_regression(); legacy_compact_stored_limit_regression(); legacy_compact_oversized_root_regression(); legacy_compact_count_address_boundary_regression(); legacy_compact_growth_overlap_regression(); legacy_compact_allocation_denial_regression(); legacy_compact_cancel_during_fill_regression(); legacy_compact_streaming_repeated_roots_regression();
        std::cout << "compact display reuse PASS\n"; return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
