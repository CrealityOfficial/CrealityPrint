#include "slic3r/GUI/GpuSurfacePaint/Compatibility/PageCompatibilityHandoffPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/HierarchyCompatibilityBridge.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"

#include <iostream>
#include <stdexcept>

using namespace Slic3r;
using namespace Slic3r::GUI;

static void require(bool value, const char* reason)
{
    if (!value) throw std::runtime_error(reason);
}

// Real immutable Page receipts/history are needed here: changing only a
// revision scalar must never manufacture a superseded-current scope.
struct Fixture {
    TriangleMesh mesh = make_cube(2., 2., 2.);
    Model model;
    ModelVolume* volume = nullptr;
    uint64_t mesh_hash = 0u;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner = std::make_shared<GpuPaintCanonicalStoreOwner>();

    Fixture()
    {
        volume = model.add_object()->add_volume(mesh);
        require(gpu_paint_hierarchy_compatibility_mesh_hash(mesh, mesh_hash), "fixture mesh hash");
        const auto origin = CanonicalPageSource::create_default(uint32_t(mesh.facets_count()), SurfacePaintState::Unpainted);
        GpuPaintCanonicalStoreShadowReport report;
        require(origin && owner->seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(
            origin, {1u, 1u, 10u, 0u}), 8u, report) == GpuPaintCanonicalStoreShadowStatus::Seeded,
            "fixture implicit origin");
        publish_page(11u, 1u);
    }

    void publish_page(uint64_t commit_revision, uint32_t first_state)
    {
        const auto previous = owner->current_page_baseline();
        const auto source = previous.archive->source_page_capacity;
        // New input pages follow the immutable predecessor address domain.
        const auto input_base = source + previous.archive->page_capacity();
        GpuPaintArchivePage page{};
        for (unsigned child = 0u; child < 4u; ++child) {
            page[child * 4u] = child == 0u ? first_state : child + 1u;
            page[child * 4u + 1u] = 1u;
            page[child * 4u + 2u] = UINT32_MAX;
        }
        page[16] = UINT32_MAX; page[17] = 7u; page[18] = 3u;
        const auto archive = GpuPaintWorkingPageArchive::prepare(previous.archive, previous.root_count,
            source, {{input_base, {0u}, {{255u, 3u, input_base, 7u}}, {page}}});
        require(bool(archive), "new Page archive must append beyond the predecessor address domain");
        auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
        const SurfacePaintRevision revision{1u, 1u, commit_revision, previous.revision.commit_revision};
        // A stale scalar base cannot manufacture a terminal receipt or mutate
        // the retained exact predecessor/history. This was the fixture error.
        GpuPaintCanonicalPageReceipt wrong_base;
        const auto predecessor_value = owner->current();
        const auto predecessor_cursor = owner->history_cursor();
        require(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            archive, revision, previous.root_count, previous.default_state, 1u, 1u,
            previous.semantic_identity, GpuPaintCanonicalPageAuthorityOperation::Brush, wrong_base) ==
                GpuPaintTerminalPageCandidateStatus::Rejected && !wrong_base.authority_eligible() &&
            owner->current() == predecessor_value && owner->history_cursor() == predecessor_cursor &&
            owner->current_page_baseline().revision == previous.revision,
            "wrong base commit must reject without changing the predecessor owner or history");
        require(archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            archive, revision, previous.root_count, previous.default_state, previous.revision.commit_revision, 1u,
            previous.semantic_identity, GpuPaintCanonicalPageAuthorityOperation::Brush, *receipt) ==
                GpuPaintTerminalPageCandidateStatus::Prepared, "fixture terminal receipt");
        auto retention = owner->preflight_page_publication(receipt, revision, receipt->page_semantic_identity());
        GpuPaintCanonicalStorePublicationToken transaction;
        GpuPaintCanonicalStoreShadowReport report;
        require(owner->publish_terminal_page_transaction(receipt, revision, receipt->page_semantic_identity(),
            8u, retention, transaction, report) == GpuPaintCanonicalStoreShadowStatus::Published &&
            owner->commit_page_publication(transaction), "fixture Page publication");
    }

    void history(GpuPaintCanonicalStoreHistoryDirection direction)
    {
        GpuPaintCanonicalStoreHistoryPreflight preflight;
        GpuPaintCanonicalPageBaseline target;
        GpuPaintCanonicalStoreShadowReport report;
        require(owner->prepare_page_history_transition(direction, preflight, target, report) ==
                GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
            owner->commit_history_transition(preflight, report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
            "fixture exact history transition");
    }

    GpuPaintPageCompatibilityApplicationScope scope(size_t snapshot_time) const
    {
        GpuPaintPageCompatibilityApplicationScope scope;
        scope.key.project_identity = model.id().id;
        scope.key.object_id = model.objects.front()->id().id;
        scope.key.volume_id = volume->id().id;
        scope.key.mesh_hash = mesh_hash;
        scope.owner = owner; scope.baseline = owner->current_page_baseline();
        scope.mesh = volume->mesh_ptr();
        scope.annotation_timestamp = volume->mmu_segmentation_facets.timestamp();
        scope.snapshot_time = snapshot_time;
        return scope;
    }
};

static bool prepare_allowed(const Fixture& f,
    const GpuPaintPageCompatibilityApplicationScope& requested,
    const GpuPaintPageCompatibilityApplicationScope& previous,
    GpuPaintProjectPageState state = GpuPaintProjectPageState::Failed, bool store_proven = true)
{
    return gpu_paint_page_compatibility_superseded_preparation_allowed(
        requested, previous, state, f.model, 8u, store_proven);
}

static bool retire_allowed(const Fixture& f,
    const GpuPaintPageCompatibilityApplicationScope& requested,
    const GpuPaintPageCompatibilityApplicationScope& previous,
    GpuPaintProjectPageState state = GpuPaintProjectPageState::Failed, bool published = true)
{
    return gpu_paint_page_compatibility_terminal_retirement_allowed(
        requested, previous, state, f.model, 8u, published);
}

static void terminal_changed_page_test()
{
    Fixture f;
    const auto previous = f.scope(7u);
    f.publish_page(12u, 5u);
    const auto current = f.scope(8u);
    const auto value_before = f.owner->current();
    const auto annotation_before = f.volume->mmu_segmentation_facets.get_data();
    for (const auto state : {GpuPaintProjectPageState::Failed, GpuPaintProjectPageState::Superseded}) {
        require(prepare_allowed(f, current, previous, state),
            "a proven different current Page may prepare while the terminal old obligation remains retained");
        require(!prepare_allowed(f, current, previous, state, false),
            "Page scalars alone cannot prove a current Store projection");
        require(!retire_allowed(f, current, previous, state, false),
            "successful preparation alone cannot retire a terminal obligation");
        require(retire_allowed(f, current, previous, state),
            "completed current publication may retire a terminal old Page obligation");
    }
    for (const auto state : {GpuPaintProjectPageState::NotRequired,
            GpuPaintProjectPageState::Pending, GpuPaintProjectPageState::Ready}) {
        require(!prepare_allowed(f, current, previous, state) && !retire_allowed(f, current, previous, state),
            "neither preparation nor publication can steal a nonterminal coordinator entry");
    }
    require(previous.baseline.revision.commit_revision == 11u && previous.baseline.receipt &&
        f.owner->current() == value_before && f.volume->mmu_segmentation_facets.get_data() == annotation_before,
        "pure admission/retirement policies must not consume the old receipt or modify authority/Model");
}

static void same_value_and_application_epoch_test()
{
    Fixture f;
    const auto previous = f.scope(7u);
    auto current = f.scope(8u);
    for (const auto state : {GpuPaintProjectPageState::Failed, GpuPaintProjectPageState::Superseded}) {
        require(!prepare_allowed(f, current, previous, state),
            "a newer snapshot alone cannot bypass same-value terminal failure");
        require(retire_allowed(f, current, previous, state) && !retire_allowed(f, current, previous, state, false),
            "a fresh durable publication may satisfy the same-value old failure; a candidate cannot");
    }
    f.volume->mmu_segmentation_facets.touch();
    require(!prepare_allowed(f, current, previous) && !retire_allowed(f, current, previous),
        "a captured application scope becomes invalid after live annotation mutation");
    current.annotation_timestamp = f.volume->mmu_segmentation_facets.timestamp();
    require(!prepare_allowed(f, current, previous) && retire_allowed(f, current, previous),
        "observing a new timestamp is no preparation bypass; independent fresh publication proof may retire");
    current.snapshot_time = 7u;
    require(!prepare_allowed(f, current, previous) && !retire_allowed(f, current, previous),
        "a stale snapshot cannot consume even a purported publication proof");
}

static void exact_scope_and_ownership_test()
{
    Fixture f;
    const auto previous = f.scope(7u);
    f.publish_page(12u, 5u);
    const auto current = f.scope(8u);
    const auto rejected = [&](const GpuPaintPageCompatibilityApplicationScope& requested,
                              const GpuPaintPageCompatibilityApplicationScope& old) {
        require(!prepare_allowed(f, requested, old) && !retire_allowed(f, requested, old),
            "terminal admission/retirement must retain exact scope, Page and shared ownership");
    };
    auto wrong = current; ++wrong.key.project_identity; rejected(wrong, previous);
    wrong = current; ++wrong.key.object_id; rejected(wrong, previous);
    wrong = current; ++wrong.key.volume_id; rejected(wrong, previous);
    wrong = current; ++wrong.key.bridge_version; rejected(wrong, previous);
    wrong = current; ++wrong.key.mesh_hash; rejected(wrong, previous);
    wrong = current; wrong.key.annotation_target = SurfacePaintAnnotationTarget::FdmSupports; rejected(wrong, previous);
    wrong = current; ++wrong.baseline.revision.commit_revision; rejected(wrong, previous);
    wrong = current; ++wrong.baseline.semantic_identity.visible_hash; rejected(wrong, previous);
    wrong = current; wrong.baseline = previous.baseline; rejected(wrong, previous);
    wrong = current; wrong.owner = std::make_shared<GpuPaintCanonicalStoreOwner>(); rejected(wrong, previous);
    wrong = current; wrong.mesh = std::make_shared<const TriangleMesh>(f.mesh); rejected(wrong, previous);
    auto old = previous; old.baseline = {}; rejected(current, old);
    old = previous; old.owner = std::make_shared<GpuPaintCanonicalStoreOwner>(); rejected(current, old);
    old = previous; old.mesh = std::make_shared<const TriangleMesh>(f.mesh); rejected(current, old);
    old = previous;
    old.owner = std::shared_ptr<GpuPaintCanonicalStoreOwner>(f.owner.get(), [](GpuPaintCanonicalStoreOwner*) {});
    rejected(current, old);
    old = previous;
    old.mesh = std::shared_ptr<const TriangleMesh>(current.mesh.get(), [](const TriangleMesh*) {});
    rejected(current, old);
    wrong = current; wrong.mesh = old.mesh;
    require(!gpu_paint_page_compatibility_scope_is_current(wrong, f.model, 8u),
        "a foreign controlblock around the same mesh address is not the live Model geometry owner");
    rejected(wrong, old);
}

static void history_direction_and_implicit_origin_test()
{
    Fixture f;
    f.publish_page(12u, 5u);
    const auto newer_terminal = f.scope(7u);
    f.history(GpuPaintCanonicalStoreHistoryDirection::Undo);
    const auto older_current = f.scope(8u);
    require(gpu_paint_page_final_eligible(older_current.baseline),
        "an exact Page restored by Undo must be eligible for packed publication");
    require(older_current.baseline.revision.commit_revision == 11u &&
        prepare_allowed(f, older_current, newer_terminal) && retire_allowed(f, older_current, newer_terminal),
        "a proven current native Page after Undo may supersede a numerically newer failed Page");
    f.history(GpuPaintCanonicalStoreHistoryDirection::Redo);
    require(prepare_allowed(f, f.scope(8u), older_current),
        "a proven native Page after Redo follows the same ownership rule");
    f.history(GpuPaintCanonicalStoreHistoryDirection::Undo);
    f.history(GpuPaintCanonicalStoreHistoryDirection::Undo);
    const auto origin = f.scope(8u);
    require(!gpu_paint_page_final_eligible(origin.baseline),
        "an implicit origin has no terminal receipt for packed publication");
    require(origin.baseline.valid() && !origin.baseline.page_authority &&
        !prepare_allowed(f, origin, newer_terminal) && !retire_allowed(f, origin, newer_terminal),
        "implicit-default origin needs separate provenance qualification and cannot gain native Page permission");
}

static void page_final_fallback_test()
{
    using Failure = GpuPaintPageMaterializationFailure;
    for (auto failure : {Failure::RootScratchLimit, Failure::HostMemory, Failure::Allocation})
        require(gpu_paint_page_final_projection_fallback(failure), "resource pressure permits Store fallback");
    for (auto failure : {Failure::None, Failure::Cancelled, Failure::InvalidReceipt,
                         Failure::ArchiveRead, Failure::SemanticIdentity, Failure::NodeBudget})
        require(!gpu_paint_page_final_projection_fallback(failure), "a rejected Page must not be retried as a Store");
}

int main()
{
    try {
        terminal_changed_page_test();
        same_value_and_application_epoch_test();
        exact_scope_and_ownership_test();
        history_direction_and_implicit_origin_test();
        page_final_fallback_test();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
