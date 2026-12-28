#include "slic3r/GUI/GpuSurfacePaint/Integration/FilamentChangePolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/FilamentPaletteState.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/CanonicalStoreValue.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintPaletteAppend.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "fixtures/cone_single_color.hpp"
#include "RegressionMetrics.hpp"

#include <array>
#include <functional>
#include <memory>
#include <stdexcept>

using namespace Slic3r;
using namespace Slic3r::GUI;
using GpuPaintTest::CaseMetrics;

static void require(bool value, const char* message)
{
    if (!value) throw std::runtime_error(message);
}

static void sample(CaseMetrics& metrics, const char* phase)
{
    metrics.sample_host(phase, surface_paint_host_memory().stats().used_bytes);
}

static bool same_baseline(const GpuPaintCanonicalPageBaseline& a,
    const GpuPaintCanonicalPageBaseline& b)
{
    return a.version == b.version && a.revision == b.revision &&
        a.semantic_identity == b.semantic_identity &&
        a.compatibility_identity == b.compatibility_identity &&
        a.compatibility_identity_available == b.compatibility_identity_available &&
        a.root_count == b.root_count && a.default_state == b.default_state &&
        a.receipt == b.receipt && a.archive == b.archive && a.canonical_source == b.canonical_source &&
        a.page_authority == b.page_authority &&
        a.cpu_store_fallback_available == b.cpu_store_fallback_available;
}

// A native Page after three accepted edits and an intentionally unmaterialized
// legacy annotation is the important regression state. No wxApp, GL context or
// compatibility worker is started. The cone geometry is the reported 720-face
// model; brush geometry and the complete 3MF importer are separate regressions.
struct NativeFixture {
    TriangleMesh mesh = gpu_paint_test_cone_single_color_mesh();
    Model model;
    ModelVolume* volume = nullptr;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner = std::make_shared<GpuPaintCanonicalStoreOwner>();
    std::vector<ColorRGBA> palette{{0.f,1.f,0.f,1.f}, {0.f,1.f,0.f,1.f}, {1.f,1.f,0.f,1.f}};
    TriangleSelectorPatch selector{mesh, palette};
    PresetBundle presets;

    NativeFixture()
    {
        volume = model.add_object()->add_volume(mesh);
        require(mesh.facets_count() == 720u, "reported cone geometry must remain unchanged");
        const auto origin = CanonicalPageSource::create_default(720u, SurfacePaintState::Unpainted);
        GpuPaintCanonicalStoreShadowReport report;
        require(origin && owner->seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(
            origin, {1u, 1u, 10u, 0u}), 8u, report) == GpuPaintCanonicalStoreShadowStatus::Seeded,
            "native implicit-default origin");
        presets.set_num_filaments(2u, "#00FF00");
        (void)presets.consume_last_filament_id_remap();
        publish(1u, {2u, 1u, 0u, 2u});
        publish(3u, {1u, 2u, 0u, 1u});
        publish(5u, {2u, 0u, 1u, 2u});
        require(owner->current_page_baseline().page_authority && !owner->current()->cpu_backed() &&
            !owner->current_page_baseline().compatibility_identity_available &&
            volume->mmu_segmentation_facets.empty(),
            "accepted Page edits must remain unpublished to the legacy consumer");
    }

    void publish(uint32_t facet, const std::array<uint32_t, 4>& states)
    {
        const auto previous = owner->current_page_baseline();
        const auto source = previous.archive->source_page_capacity;
        const auto input_base = source + previous.archive->page_capacity();
        GpuPaintArchivePage page{};
        for (unsigned child = 0u; child < 4u; ++child) {
            page[child * 4u] = states[child]; page[child * 4u + 1u] = 1u;
            page[child * 4u + 2u] = UINT32_MAX;
        }
        page[16] = UINT32_MAX; page[17] = 7u; page[18] = 3u;
        const auto archive = GpuPaintWorkingPageArchive::prepare(previous.archive, previous.root_count,
            source, {{input_base, {facet}, {{255u, 3u, input_base, 7u}}, {page}}});
        auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
        auto revision = previous.revision;
        ++revision.commit_revision; ++revision.stroke_id;
        require(archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            archive, revision, previous.root_count, previous.default_state,
            previous.revision.commit_revision, revision.stroke_id, previous.semantic_identity,
            GpuPaintCanonicalPageAuthorityOperation::Brush, *receipt) ==
                GpuPaintTerminalPageCandidateStatus::Prepared, "exact terminal Page candidate");
        auto retention = owner->preflight_page_publication(receipt, revision, receipt->page_semantic_identity());
        GpuPaintCanonicalStorePublicationToken transaction;
        GpuPaintCanonicalStoreShadowReport report;
        require(owner->publish_terminal_page_transaction(receipt, revision, receipt->page_semantic_identity(),
            8u, retention, transaction, report) == GpuPaintCanonicalStoreShadowStatus::Published &&
            owner->commit_page_publication(transaction), "real Page authority publication");
    }

    void history(GpuPaintCanonicalStoreHistoryDirection direction)
    {
        GpuPaintCanonicalStoreHistoryPreflight preflight;
        GpuPaintCanonicalPageBaseline target;
        GpuPaintCanonicalStoreShadowReport report;
        require(owner->prepare_page_history_transition(direction, preflight, target, report) ==
            GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
            owner->commit_history_transition(preflight, report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
            "real immutable Page history transition");
    }

    SurfacePaintHierarchySnapshot exact_snapshot() const
    {
        SurfacePaintSparseStructuralStore projection;
        require(owner->current_page_baseline().receipt->materialize_store(4096u, projection),
            "independent exact Page readback oracle");
        require(!owner->current()->cpu_backed(), "test oracle must not adopt a CPU projection into authority");
        return projection.hierarchy().snapshot();
    }

    GpuPaintFilamentChangeContext context() const
    {
        GpuPaintFilamentChangeContext result;
        result.scope_valid = true; result.add = true;
        result.annotation_preserved = volume->mmu_palette_append_preserves_annotation({2u, 3u});
        return result;
    }
};

static void append_retains_native_page_and_history(CaseMetrics& metrics)
{
    NativeFixture f;
    const auto baseline = f.owner->current_page_baseline();
    const auto current = f.owner->current();
    const auto cursor = f.owner->history_cursor();
    const auto depth = f.owner->history_size();
    const auto annotation = f.volume->mmu_segmentation_facets.get_data();
    const auto timestamp = f.volume->mmu_segmentation_facets.timestamp();
    const auto exact = f.exact_snapshot();
    const auto selector_data = f.selector.serialize();
    unsigned appends = 0u, boundaries = 0u, observations = 0u;
    sample(metrics, "three_native_strokes_before_append");
    GpuPaintFilamentChangeCallbacks callbacks;
    callbacks.observe = [&] { ++observations; return f.context(); };
    callbacks.append_palette = [&] {
        ++appends;
        f.presets.set_num_filaments(3u, "#FF8000");
        SurfacePaintPhysicalPaletteAppend proof;
        const auto remap = f.presets.consume_last_filament_id_remap(&proof);
        require(proof.valid() && proof.old_physical_count == 2u && proof.new_physical_count == 3u &&
            remap == std::vector<unsigned int>({1u, 2u}),
            "real PresetBundle append must supply an identity proof");
        f.volume->remap_mmu_painting_states(remap, proof);
        f.volume->update_extruder_count(3u, proof);
        f.palette.emplace_back(1.f, .5f, 0.f, 1.f);
        f.selector.set_ebt_colors(f.palette);
    };
    callbacks.remap_boundary = [&] {
        ++boundaries;
        throw std::runtime_error("plain append reached reset/compatibility/Save-consumer boundary");
    };
    GpuPaintFilamentChangeAction action(callbacks);
    const auto duplicate = action;
    {
        SurfacePaintHostMemoryScope no_paint_materialization(0u);
        require(action.dispatch() == GpuPaintFilamentChangeRoute::PaletteAppend &&
            no_paint_materialization.used_bytes == 0u && no_paint_materialization.peak_bytes == 0u,
            "pure append must not allocate tracked Page/compatibility materialization");
    }
    sample(metrics, "palette_append_complete");
    require(duplicate.dispatch() == GpuPaintFilamentChangeRoute::AlreadyClaimed &&
        appends == 1u && boundaries == 0u && observations == 1u,
        "copies of the posted action must share an exactly-once claim");
    require(f.presets.filament_presets.size() == 3u && f.selector.gpu_paint_palette() == f.palette &&
        f.selector.serialize() == selector_data && f.owner->current() == current &&
        same_baseline(f.owner->current_page_baseline(), baseline) &&
        f.owner->history_size() == depth && f.owner->history_cursor() == cursor &&
        f.volume->mmu_segmentation_facets.get_data() == annotation &&
        f.volume->mmu_segmentation_facets.timestamp() == timestamp && !f.owner->current()->cpu_backed(),
        "palette expansion must retain exact selector, native Page owners, legacy annotation and history");
    require(f.exact_snapshot() == exact, "appending a material changed the exact Page tree");

    f.publish(7u, {3u, 2u, 1u, 3u});
    const auto next = f.exact_snapshot();
    require(next != exact && f.owner->history_size() == depth + 1u &&
        f.owner->history_cursor() == cursor + 1u, "new material must commit through the real Page owner");
    for (uint8_t child = 0u; child < 4u; ++child) {
        SurfacePaintCellKey key;
        SurfacePaintState state;
        require(surface_paint_child_cell_key(surface_paint_root_cell_key(7u), SurfacePaintChild(child), key),
            "exact child key");
        SurfacePaintSparseHierarchy tree(next.default_state);
        require(surface_paint_hierarchy_from_canonical_snapshot(next, tree) && tree.resolve_visible_state(key, state) &&
            unsigned(state) == std::array<unsigned, 4>{3u, 2u, 1u, 3u}[child],
            "new material ID and both previous IDs must survive exact Page encoding");
    }
    sample(metrics, "new_material_page_commit");
    f.history(GpuPaintCanonicalStoreHistoryDirection::Undo);
    require(f.exact_snapshot() == exact && f.owner->history_cursor() == cursor &&
        f.selector.gpu_paint_palette() == f.palette, "Undo must restore prior paint while retaining the expanded palette");
    sample(metrics, "undo_exact_prior_paint");
    f.history(GpuPaintCanonicalStoreHistoryDirection::Redo);
    require(f.exact_snapshot() == next && f.owner->history_cursor() == cursor + 1u &&
        f.volume->mmu_segmentation_facets.get_data() == annotation &&
        f.volume->mmu_segmentation_facets.timestamp() == timestamp,
        "Redo must restore the new material without legacy conversion");
    sample(metrics, "redo_exact_new_material");
}

static void busy_and_stale_dispatch_are_atomic(CaseMetrics& metrics)
{
    NativeFixture f;
    const auto current = f.owner->current();
    const auto baseline = f.owner->current_page_baseline();
    const auto cursor = f.owner->history_cursor();
    const auto depth = f.owner->history_size();
    const auto timestamp = f.volume->mmu_segmentation_facets.timestamp();
    auto context = f.context();
    unsigned append = 0u, boundary = 0u;
    const auto reject = [&] {
        GpuPaintFilamentChangeAction action({[&] { return context; }, [&] { ++append; }, [&] { ++boundary; }});
        const auto duplicate = action;
        require(action.dispatch() == GpuPaintFilamentChangeRoute::Rejected, "busy or stale request was admitted");
        context = f.context();
        require(duplicate.dispatch() == GpuPaintFilamentChangeRoute::AlreadyClaimed,
            "a rejected physical request must not replay when the painter becomes ready");
        require(append == 0u && boundary == 0u && f.owner->current() == current &&
            same_baseline(f.owner->current_page_baseline(), baseline) &&
            f.owner->history_cursor() == cursor && f.owner->history_size() == depth &&
            f.volume->mmu_segmentation_facets.timestamp() == timestamp && f.presets.filament_presets.size() == 2u,
            "rejection changed the Page, history, Model or material configuration");
    };
    context.scope_valid = false; reject();
    context.project_publication_pending = true; reject();
    context.input.capturing_buttons = GpuPaintSingleStrokeInputGate::left; reject();
    for (auto member : {&GpuPaintInputActivity::queue_pending, &GpuPaintInputActivity::stroke_active,
            &GpuPaintInputActivity::finalizing, &GpuPaintInputActivity::history_pending,
            &GpuPaintInputActivity::conversion_pending, &GpuPaintInputActivity::closing,
            &GpuPaintInputActivity::failed}) {
        context.input.*member = true; reject();
    }
    // Observation must happen when the posted action runs, rather than when a
    // UI click first captured a valid context.
    GpuPaintFilamentChangeAction delayed({[&] { return context; }, [&] { ++append; }, [&] { ++boundary; }});
    context.scope_valid = false;
    require(delayed.dispatch() == GpuPaintFilamentChangeRoute::Rejected && append == 0u && boundary == 0u,
        "delayed dispatch accepted an expired live scope");
    sample(metrics, "all_busy_flags_and_expired_callback_rejected");
}

static void remapping_retains_its_boundary(CaseMetrics& metrics)
{
    auto context = GpuPaintFilamentChangeContext{};
    context.scope_valid = true; context.annotation_preserved = true;
    unsigned append = 0u, guarded = 0u;
    const auto dispatch_boundary = [&] {
        GpuPaintFilamentChangeAction action({[&] { return context; }, [&] { ++append; }, [&] { ++guarded; }});
        require(action.dispatch() == GpuPaintFilamentChangeRoute::RemapBoundary && append == 0u,
            "an ID-changing or unproven mutation bypassed close and consumer admission");
    };
    context.add = false; dispatch_boundary();
    context.add = true; context.virtual_slots_present = true; dispatch_boundary();
    context.virtual_slots_present = false; context.annotation_preserved = false; dispatch_boundary();
    require(guarded == 3u, "all remapping cases must retain their existing guarded continuation");
    GpuPaintFilamentChangeAction missing_boundary({[&] { return context; }, {}, {}});
    require(missing_boundary.dispatch() == GpuPaintFilamentChangeRoute::Rejected,
        "missing mandatory boundary callback must fail closed");
    context.annotation_preserved = true;
    GpuPaintFilamentChangeAction missing_append({[&] { return context; }, {}, {}});
    require(missing_append.dispatch() == GpuPaintFilamentChangeRoute::Rejected,
        "missing mandatory append callback must fail closed");
    sample(metrics, "delete_mixed_and_unproven_annotation_keep_boundary");
}

// Annotation backing is a real allocation lease and inherited baseline, not
// just equal bytes. Weak ownership proves whether a consumer invalidated it.
struct AnnotationFixture {
    TriangleMesh mesh = make_cube(2., 2., 2.);
    Model model;
    ModelVolume* volume = model.add_object()->add_volume(mesh);
    std::weak_ptr<const void> lease;
    std::shared_ptr<const TriangleSelector::TriangleSplittingData> inherited;

    void seed(unsigned state, bool unknown = false, bool partial = false)
    {
        TriangleSelector selector(mesh);
        selector.set_facet(0, EnforcerBlockerType(state));
        auto data = selector.serialize();
        if (unknown) data.used_states.assign(256u, false);
        if (partial) data.used_states.resize(3u);
        auto backing = std::make_shared<unsigned>(42u);
        lease = backing;
        volume->mmu_segmentation_facets.set_serialized_prevalidated(data, true, backing);
        inherited = std::make_shared<const TriangleSelector::TriangleSplittingData>(data);
        volume->gpu_paint_legacy_baseline(SurfacePaintAnnotationTarget::MmuSegmentation) = {inherited, 731u};
    }

    void require_baseline_retained() const
    {
        const auto& baseline = volume->gpu_paint_legacy_baseline(SurfacePaintAnnotationTarget::MmuSegmentation);
        require(baseline.data == inherited && baseline.mesh_hash == 731u && !lease.expired(),
            "proven append lost inherited baseline or admitted annotation backing");
    }

    void require_baseline_invalidated() const
    {
        const auto& baseline = volume->gpu_paint_legacy_baseline(SurfacePaintAnnotationTarget::MmuSegmentation);
        require(!baseline.data && baseline.mesh_hash == 0u,
            "unproven remap bypassed legacy invalidation");
    }

    unsigned state() const
    {
        TriangleSelector selector(mesh);
        selector.deserialize(volume->mmu_segmentation_facets.get_data(), false);
        const auto data = selector.serialize();
        if (data.triangles_to_split.empty()) return 0u;
        std::vector<TriangleSelector::SourceFacetStateSummary> states;
        selector.build_source_facet_state_summary(states);
        return unsigned(states.front().state);
    }
};

static void preset_proof_preserves_annotation_owners(CaseMetrics& metrics)
{
    PresetBundle bundle;
    bundle.set_num_filaments(2u, "#00FF00");
    (void)bundle.consume_last_filament_id_remap();
    AnnotationFixture f;
    f.seed(2u);
    const auto before = f.volume->mmu_segmentation_facets.get_data();
    const auto timestamp = f.volume->mmu_segmentation_facets.timestamp();
    // The value copy above has separate storage. Capture the original vector
    // backing too, so exact bytes alone cannot hide a replacement allocation.
    const auto original_mapping_address = f.volume->mmu_segmentation_facets.get_data().triangles_to_split.data();
    sample(metrics, "encoded_annotation_before_real_preset_append");
    bundle.set_num_filaments(3u, "#FF8000");
    SurfacePaintPhysicalPaletteAppend proof;
    const auto remap = bundle.consume_last_filament_id_remap(&proof);
    require(proof.valid() && proof.old_physical_count == 2u && proof.new_physical_count == 3u &&
        remap == std::vector<unsigned int>({1u, 2u}) &&
        f.volume->mmu_palette_append_preserves_annotation(proof),
        "PresetBundle must produce a qualified physical append from the real ID-map builder");
    {
        SurfacePaintHostMemoryScope no_materialization(0u);
        f.volume->remap_mmu_painting_states(remap, proof);
        f.volume->update_extruder_count(3u, proof);
        require(no_materialization.used_bytes == 0u && no_materialization.peak_bytes == 0u,
            "proven append must not allocate tracked paint materialization");
    }
    f.require_baseline_retained();
    require(f.volume->mmu_segmentation_facets.timestamp() == timestamp &&
        f.volume->mmu_segmentation_facets.get_data() == before &&
        f.volume->mmu_segmentation_facets.get_data().triangles_to_split.data() == original_mapping_address,
        "proven append copied/replaced annotation backing or touched its epoch");
    SurfacePaintPhysicalPaletteAppend consumed_again{1u, 99u};
    require(bundle.consume_last_filament_id_remap(&consumed_again).empty() && !consumed_again.valid(),
        "consuming the real remap must also consume its append proof exactly once");
    sample(metrics, "real_preset_append_kept_annotation_baseline_and_lease");

    // The ordinary API still decodes/validates the map. If exact annotation
    // bytes and epoch remain unchanged, its inherited baseline remains valid.
    f.volume->remap_mmu_painting_states({1u, 2u});
    f.require_baseline_retained();
    require(f.state() == 2u, "legacy identity remap changed a legal color");
    sample(metrics, "unchanged_identity_retains_valid_inherited_baseline");
}

static void invalid_annotations_keep_legacy_repair(CaseMetrics& metrics)
{
    const SurfacePaintPhysicalPaletteAppend proof{2u, 3u};
    const auto repair = [&](unsigned state, bool unknown, bool partial, unsigned expected) {
        AnnotationFixture f;
        f.seed(state, unknown, partial);
        require(!f.volume->mmu_palette_append_preserves_annotation(proof),
            "an illegal or incomplete state index manufactured append permission");
        f.volume->remap_mmu_painting_states({1u, 2u}, proof);
        f.require_baseline_invalidated();
        require(f.state() == expected && f.lease.expired(),
            "legacy repair did not clear an out-of-range ID or rebuild incomplete annotation backing");
    };
    repair(3u, false, false, 0u); // A new physical slot cannot inherit an old illegal ID.
    repair(2u, true, false, 2u);  // No used-state cache: decode through the old repair path.
    repair(2u, false, true, 2u);  // A partial cache is not a complete range proof.
    {
        AnnotationFixture f; f.seed(2u);
        f.volume->remap_mmu_painting_states({2u, 1u}, proof);
        f.require_baseline_invalidated();
        require(f.state() == 1u && f.lease.expired(),
            "actual nonidentity map must override a purported append context");
    }
    {
        AnnotationFixture f; f.seed(2u);
        f.volume->update_extruder_count(1u, proof);
        f.require_baseline_invalidated();
        require(f.state() == 0u && f.lease.expired(),
            "count shrink must preserve existing out-of-range clearing semantics");
    }
    {
        AnnotationFixture f; f.seed(4u);
        f.volume->update_extruder_count(3u, proof);
        f.require_baseline_invalidated();
        require(f.state() == 0u && f.lease.expired(),
            "explicit append context cannot preserve an illegal high annotation state");
    }
    sample(metrics, "illegal_unknown_partial_nonidentity_and_shrink_repaired");
}

static void append_proof_requires_the_full_operation(CaseMetrics& metrics)
{
    const std::vector<unsigned int> identity{1u, 2u};
    const auto make = [&](size_t old_count, size_t new_count, size_t old_virtual,
                          size_t new_virtual, bool deleting, const std::vector<unsigned int>& remap) {
        return surface_paint_physical_palette_append(old_count, new_count, old_virtual, new_virtual, deleting, remap);
    };
    const auto proof = make(2u, 3u, 0u, 0u, false, identity);
    require(proof.valid(), "strict physical append proof");
    require(!make(0u, 3u, 0u, 0u, false, {}).valid() &&
        !make(2u, 2u, 0u, 0u, false, identity).valid() &&
        !make(2u, 1u, 0u, 0u, false, identity).valid() &&
        !make(2u, 3u, 1u, 0u, false, identity).valid() &&
        !make(2u, 3u, 0u, 1u, false, identity).valid() &&
        !make(2u, 3u, 0u, 0u, true, identity).valid() &&
        !make(2u, 3u, 0u, 0u, false, {1u}).valid() &&
        !make(2u, 3u, 0u, 0u, false, {1u, 2u, 3u}).valid() &&
        !make(2u, 3u, 0u, 0u, false, {2u, 1u}).valid(),
        "append permission must require strict counts, exact map coverage and no remap/virtual IDs");
    std::vector<bool> states(256u, false); states[1] = true; states[2] = true;
    require(surface_paint_palette_append_preserves_states(proof, false, states, 256u),
        "complete legal state index must qualify");
    states[3] = true;
    require(!surface_paint_palette_append_preserves_states(proof, false, states, 256u),
        "a state outside the old physical palette must not qualify");
    states.assign(256u, false);
    require(!surface_paint_palette_append_preserves_states(proof, false, states, 256u),
        "unknown used-state index must not qualify a nonempty annotation");
    require(surface_paint_palette_append_preserves_states(proof, true, {}, 256u),
        "a genuinely empty annotation needs no legacy tree decode");
    states.assign(255u, false); states[1] = true;
    require(!surface_paint_palette_append_preserves_states(proof, false, states, 256u),
        "partial state index must not qualify");
    sample(metrics, "strict_append_operation_and_state_index_proofs");
}

static void unused_physical_tail_keeps_only_proven_paint(CaseMetrics& metrics)
{
    AnnotationFixture f;
    f.seed(2u);
    const auto timestamp = f.volume->mmu_segmentation_facets.timestamp();
    const auto eligible = [&] { return gpu_paint_unused_physical_tail(f.model, 3u, true, true, true); };
    require(eligible(), "unused last physical slot must qualify after exact publication");
    require(!gpu_paint_unused_physical_tail(f.model, 1u, true, true, true) &&
            !gpu_paint_unused_physical_tail(f.model, 3u, false, true, true) &&
            !gpu_paint_unused_physical_tail(f.model, 3u, true, false, true) &&
            !gpu_paint_unused_physical_tail(f.model, 3u, true, true, false),
        "last slot, virtual namespace, unpublished Page or retained history must force a full refresh");

    PresetBundle bundle;
    bundle.set_num_filaments(3u, "#00FF00");
    (void)bundle.consume_last_filament_id_remap();
    require(bundle.update_num_filaments(2u), "real tail deletion");
    SurfacePaintPhysicalPaletteAppend proof;
    const auto remap = bundle.consume_last_filament_id_remap(&proof);
    require(!proof.valid() && remap == std::vector<unsigned int>({1u, 2u, 0u}),
        "an unused tail must still use the real delete map");
    f.volume->remap_mmu_painting_states(remap, proof);
    f.volume->update_extruder_count(2u);
    require(f.state() == 2u && f.volume->mmu_segmentation_facets.timestamp() == timestamp,
        "unused tail deletion changed the paint epoch");
    f.require_baseline_retained();

    auto* sibling = f.model.add_object()->add_volume(f.mesh);
    sibling->get_object()->config.set_key_value("extruder", new ConfigOptionInt(3));
    require(!eligible(), "a base assignment on another object uses the tail");
    sibling->get_object()->config.erase("extruder");
    f.seed(2u, true);
    require(!eligible(), "unknown painted-state index must require refresh");
    f.seed(2u, false, true);
    require(!eligible(), "partial painted-state index must require refresh");
    f.seed(3u);
    require(!eligible(), "painted tail must require refresh");
    f.volume->remap_mmu_painting_states(remap, proof);
    require(f.state() == 0u, "deleting a used tail must still clear its facets");
    sample(metrics, "unused_tail_requires_exact_history_free_physical_prefix");
}

static void mixed_and_delete_presets_do_not_issue_append_proof(CaseMetrics& metrics)
{
    unused_physical_tail_keeps_only_proven_paint(metrics);
    PresetBundle bundle;
    bundle.set_num_filaments(2u, "#00FF00");
    (void)bundle.consume_last_filament_id_remap();
    bundle.mixed_filaments.add_custom_filament(1u, 2u, 50, {"#00FF00", "#FFFF00"});
    require(bundle.mixed_filaments.virtual_count() != 0u, "real mixed virtual slot fixture");
    bundle.project_config.set_key_value("mixed_filament_definitions",
        new ConfigOptionString(bundle.mixed_filaments.serialize_custom_entries()));
    bundle.set_num_filaments(3u, "#FF8000");
    SurfacePaintPhysicalPaletteAppend proof{2u, 3u};
    const auto mixed_remap = bundle.consume_last_filament_id_remap(&proof);
    require(!proof.valid() && mixed_remap.size() > 2u && mixed_remap[2] == 4u &&
        bundle.mixed_filaments.virtual_count() != 0u,
        "adding a physical filament must remap old virtual ID 3 to 4 and forbid palette-only permission");
    bundle.update_num_filaments(1u);
    const auto deleted_remap = bundle.consume_last_filament_id_remap(&proof);
    require(!proof.valid() && !deleted_remap.empty(),
        "real filament deletion must retain its guarded remapping boundary");
    sample(metrics, "actual_mixed_and_delete_remaps_have_no_append_permission");
}

static void patch_color_handles_stale_palette(CaseMetrics& metrics)
{
    const std::vector<ColorRGBA> colors{{0.f, 1.f, 0.f, 1.f}, {0.f, 0.f, 1.f, 1.f}};
    TrianglePatch patch;
    patch.type = EnforcerBlockerType(1);
    require(patch.render_color(colors) == colors[1], "last valid palette entry");
    patch.type = EnforcerBlockerType(2);
    require(patch.render_color(colors) == colors.front(), "missing paint ID must use the volume color");
    require(patch.render_color({}) == ColorRGBA{}, "empty palette must remain visible");

    const float previous_gap = TriangleSelectorPatch::gap_area;
    TriangleSelectorPatch::gap_area = 1.f;
    patch.neighbor_types = {EnforcerBlockerType(1)};
    const ColorRGBA valid = patch.render_color(colors);
    patch.neighbor_types = {EnforcerBlockerType(2)};
    const ColorRGBA missing = patch.render_color(colors);
    TriangleSelectorPatch::gap_area = previous_gap;
    require(valid == ColorRGBA(0.f, 0.f, 1.f, 0.85f), "fragment must use a valid neighbor color");
    require(missing == colors.front(), "invalid neighbor ID must fall back to opaque volume color");
    sample(metrics, "patch_palette_bounds");
}

static void deferred_selector_palette_never_materializes_paint(CaseMetrics& metrics)
{
    const auto mesh = make_cube(2., 2., 2.);
    TriangleSelector eager(mesh);
    TriangleSelector::SourceFacetMicroCellImport split;
    split.facet_idx = 0; split.subdivision_level = 2;
    split.cell_states = {{Vec3f(4,1,1)/6.f, EnforcerBlockerType(2)},
        {Vec3f(1,4,1)/6.f, EnforcerBlockerType(1)},
        {Vec3f(1,1,4)/6.f, EnforcerBlockerType(0)},
        {Vec3f(1,1,1)/3.f, EnforcerBlockerType(1)}};
    require(eager.import_source_facet_micro_cells_atomic({split}).success, "real split selector fixture");
    eager.set_facet(1, EnforcerBlockerType(2));
    const auto data = eager.serialize();
    std::vector<ColorRGBA> palette{{0.f,1.f,0.f,1.f}, {0.f,1.f,0.f,1.f}, {1.f,1.f,0.f,1.f}};
    TriangleSelectorPatch selector(mesh, palette);
    require(selector.defer_deserialize(data, EnforcerBlockerType(2)) && selector.has_deferred_state(),
        "painted selector must enter with real deferred serialization");
    const auto revision = selector.fill_region_revision();
    const auto old_palette = selector.gpu_paint_palette();
    GpuPaintFilamentChangeContext context;
    context.scope_valid = true; context.add = true; context.annotation_preserved = true;
    GpuPaintFilamentChangeAction action({[&] { return context; }, [&] {
        palette.emplace_back(1.f, .5f, 0.f, 1.f);
        selector.set_ebt_colors(palette);
    }, [] { throw std::runtime_error("palette redraw reached a compatibility boundary"); }});
    sample(metrics, "deferred_painted_selector_before_palette_append");
    require(action.dispatch() == GpuPaintFilamentChangeRoute::PaletteAppend &&
        selector.has_deferred_state() && selector.serialize() == data &&
        selector.fill_region_revision() == revision,
        "updating the palette materialized, reinitialized or changed exact painted selector data");
    const auto current_palette = selector.gpu_paint_palette();
    require(current_palette.size() == old_palette.size() + 1u &&
        std::equal(old_palette.begin(), old_palette.end(), current_palette.begin()) &&
        current_palette.back() == palette.back(),
        "palette[0] legacy base and old Material1/2 colors must remain at their existing indices");
    sample(metrics, "deferred_paint_and_old_material_indices_unchanged");
    eager.set_facet(2, EnforcerBlockerType(3));
    selector.set_facet(2, EnforcerBlockerType(3));
    require(!selector.has_deferred_state() && selector.serialize() == eager.serialize(),
        "painting with the new material must preserve all original deferred split colors");
    sample(metrics, "new_material_edit_matches_independent_eager_selector");
}

static void pending_append_permission_never_crosses_preset_lifecycle(CaseMetrics& metrics)
{
    const auto create_pending = [](PresetBundle& bundle) {
        bundle.set_num_filaments(2u, "#00FF00");
        (void)bundle.consume_last_filament_id_remap();
        bundle.set_num_filaments(3u, "#FF8000");
    };
    const auto require_no_pending = [](PresetBundle& bundle) {
        SurfacePaintPhysicalPaletteAppend proof{2u, 3u};
        require(bundle.consume_last_filament_id_remap(&proof).empty() && !proof.valid(),
            "a stale operation map or append proof crossed a preset lifecycle boundary");
    };
    const auto require_pending = [](PresetBundle& bundle) {
        SurfacePaintPhysicalPaletteAppend proof;
        require(bundle.consume_last_filament_id_remap(&proof) == std::vector<unsigned int>({1u, 2u}) &&
            proof.valid() && proof.old_physical_count == 2u && proof.new_physical_count == 3u,
            "copying a preset must not consume or alter the source's pending operation");
    };
    {
        PresetBundle source; create_pending(source);
        PresetBundle copy(source);
        require_no_pending(copy);
        require_pending(source);
    }
    sample(metrics, "copy_constructor_drops_transient_append_permission");
    {
        PresetBundle source; create_pending(source);
        PresetBundle destination; create_pending(destination);
        destination = source;
        require_no_pending(destination);
        require_pending(source);
    }
    sample(metrics, "assignment_retires_destination_permission_without_stealing_source");
    {
        PresetBundle bundle; create_pending(bundle);
        bundle.reset(false);
        require_no_pending(bundle);
    }
    sample(metrics, "reset_clears_remap_and_append_permission");
    {
        PresetBundle bundle; create_pending(bundle);
        require(bundle.consume_last_filament_id_remap() == std::vector<unsigned int>({1u, 2u}),
            "legacy no-output consumer must still receive the real remap");
        require_no_pending(bundle);
    }
    sample(metrics, "legacy_noarg_consume_also_retires_append_permission");
    {
        PresetBundle bundle; create_pending(bundle);
        bundle.printers.get_edited_preset().printer_technology_ref() = ptSLA;
        bundle.update_multi_material_filament_presets();
        require_no_pending(bundle);
    }
    sample(metrics, "unsupported_technology_early_return_clears_old_permission");
}

static void pending_request_tokens_follow_their_own_callback(CaseMetrics& metrics)
{
    GpuPaintFilamentChangeRequestGate gate;
    GpuPaintFilamentChangeContext context;
    context.scope_valid = true; context.add = true; context.annotation_preserved = true;
    unsigned mutations = 0u;
    const auto make_action = [&] {
        return GpuPaintFilamentChangeAction({[&] { return context; }, [&] { ++mutations; },
            [] { throw std::runtime_error("request token fixture unexpectedly remapped IDs"); }});
    };
    const auto expired = gate.begin();
    require(expired != 0u && gate.pending() && gate.owns(expired) && gate.begin() == 0u &&
        !gate.owns(0u) && !gate.complete(0u), "only one physical filament request may own pending state");
    auto old_action = make_action();
    const auto old_duplicate = old_action;
    context.scope_valid = false; // The posted request's generation/snapshot expired.
    require(old_action.dispatch() == GpuPaintFilamentChangeRoute::Rejected && gate.complete(expired) &&
        !gate.pending() && mutations == 0u,
        "generation rejection must retire its own pending request without mutating the palette");
    sample(metrics, "expired_scope_releases_its_own_pending_token");

    const auto newer = gate.begin();
    require(newer != 0u && newer != expired && gate.owns(newer), "fresh request needs a distinct token");
    require(old_duplicate.dispatch() == GpuPaintFilamentChangeRoute::AlreadyClaimed &&
        !gate.complete(expired) && gate.pending() && gate.owns(newer),
        "duplicate old callback must not clear a later pending request");
    auto cancelled_action = make_action();
    gate.cancel();
    require(!gate.pending() && !gate.owns(newer), "shutdown must cancel the current pending token");
    const auto after_shutdown = gate.begin();
    require(after_shutdown != 0u && after_shutdown != newer, "reopened painter must use a fresh request token");
    require(cancelled_action.dispatch() == GpuPaintFilamentChangeRoute::Rejected &&
        !gate.complete(newer) && gate.owns(after_shutdown) && mutations == 0u,
        "a late callback from before shutdown must not clear the reopened painter's request");
    sample(metrics, "cancel_and_reopen_keep_new_request_owned");

    auto fresh_action = make_action();
    const auto fresh_duplicate = fresh_action;
    context.scope_valid = true;
    require(fresh_action.dispatch() == GpuPaintFilamentChangeRoute::PaletteAppend && gate.complete(after_shutdown) &&
        !gate.pending() && mutations == 1u, "fresh valid request must append and release once");
    const auto newest = gate.begin();
    require(fresh_duplicate.dispatch() == GpuPaintFilamentChangeRoute::AlreadyClaimed &&
        !gate.complete(after_shutdown) && gate.owns(newest) && mutations == 1u,
        "duplicate successful callback must not mutate twice or release a subsequent request");
    gate.cancel();
    require(!gate.pending() && !gate.complete(newest) && !gate.complete(after_shutdown),
        "late completions must not resurrect a request cancelled by shutdown");
    sample(metrics, "successful_duplicate_and_shutdown_late_completion_are_harmless");
}

static void old_palette_must_already_contain_the_volume_base_material(CaseMetrics& metrics)
{
    AnnotationFixture f; f.seed(2u);
    const SurfacePaintPhysicalPaletteAppend append{2u, 3u};
    auto& config = f.volume->config;
    for (int legal : {1, 2}) {
        config.set_key_value("extruder", new ConfigOptionInt(legal));
        require(f.volume->mmu_palette_append_preserves_annotation(append),
            "an already-valid physical base material should retain palette-only permission");
    }
    unsigned palette_mutations = 0u, boundaries = 0u;
    const auto guarded_dispatch = [&] {
        GpuPaintFilamentChangeContext context;
        context.scope_valid = true; context.add = true;
        context.annotation_preserved = f.volume->mmu_palette_append_preserves_annotation(append);
        require(!context.annotation_preserved,
            "OLD_PLUS_ONE_RED: a base extruder outside the old physical palette cannot gain append permission");
        GpuPaintFilamentChangeAction action({[&] { return context; }, [&] { ++palette_mutations; }, [&] { ++boundaries; }});
        require(action.dispatch() == GpuPaintFilamentChangeRoute::RemapBoundary && palette_mutations == 0u,
            "an invalid old volume base extruder must keep the guarded remap boundary");
        f.require_baseline_retained();
    };
    // The real Plater assignment remapper treats IDs absent from the old map
    // as removed and falls back to physical ID 1. In particular old+1 must not
    // retain an active selector whose base color was chosen for a different ID.
    config.set_key_value("extruder", new ConfigOptionInt(3)); guarded_dispatch();
    config.set_key_value("extruder", new ConfigOptionInt(4)); guarded_dispatch();
    config.erase("extruder");
    f.volume->get_object()->config.set_key_value("extruder", new ConfigOptionInt(3));
    require(f.volume->extruder_id() == 3, "inherited object extruder fixture");
    guarded_dispatch();
    require(boundaries == 3u && palette_mutations == 0u,
        "volume and inherited object base IDs must use the same old-palette proof");
    sample(metrics, "old_plus_one_and_inherited_base_ids_keep_boundary");
}

static void configured_mixed_rows_must_match_the_live_manager_before_append(CaseMetrics& metrics)
{
    const auto seed_two_physical = [](PresetBundle& bundle) {
        bundle.set_num_filaments(2u, "#00FF00");
        (void)bundle.consume_last_filament_id_remap();
        require(bundle.mixed_filaments.virtual_count() == 0u, "initial physical-only preset fixture");
    };
    {
        PresetBundle bundle; seed_two_physical(bundle);
        bundle.project_config.set_key_value("mixed_filament_definitions", new ConfigOptionString("1,3,1,1,50"));
        require(bundle.mixed_filaments.virtual_count() == 0u &&
            !gpu_paint_filament_palette_configuration_preserved(bundle),
            "PENDING_DEFINITIONS_RED: raw mixed configuration may activate a virtual slot after physical append");
        AnnotationFixture f; f.seed(2u);
        unsigned appended = 0u, boundaries = 0u;
        GpuPaintFilamentChangeContext context;
        context.scope_valid = true; context.add = true;
        context.annotation_preserved = gpu_paint_filament_palette_configuration_preserved(bundle) &&
            f.volume->mmu_palette_append_preserves_annotation({2u, 3u});
        GpuPaintFilamentChangeAction action({[&] { return context; }, [&] { ++appended; }, [&] { ++boundaries; }});
        require(action.dispatch() == GpuPaintFilamentChangeRoute::RemapBoundary && appended == 0u && boundaries == 1u,
            "pending mixed definitions must keep the existing guarded close/remap route");
        f.require_baseline_retained();
        sample(metrics, "pending_project_mixed_definition_rejected_before_mutation");
        // The main transaction hydrates against the OLD physical count.
        // An out-of-range legacy component is discarded before N grows; it
        // must not silently become a newly enabled virtual material.
        bundle.set_num_filaments(3u, "#FF8000");
        SurfacePaintPhysicalPaletteAppend proof;
        const auto remap = bundle.consume_last_filament_id_remap(&proof);
        require(bundle.mixed_filaments.virtual_count() == 0u && proof.valid() &&
            remap == std::vector<unsigned int>({1u, 2u}),
            "main transaction must normalize invalid legacy components before issuing append permission");
        sample(metrics, "detached_transaction_normalizes_old_namespace_before_append");
    }
    {
        PresetBundle bundle; seed_two_physical(bundle);
        bundle.project_config.erase("mixed_filament_definitions");
        bundle.prints.get_edited_preset().config.set_key_value("mixed_filament_definitions",
            new ConfigOptionString("1,3,1,1,50"));
        require(!gpu_paint_filament_palette_configuration_preserved(bundle),
            "an absent project key must observe the real edited-print fallback definition");
        bundle.project_config.set_key_value("mixed_filament_definitions", new ConfigOptionString(""));
        require(gpu_paint_filament_palette_configuration_preserved(bundle),
            "an explicitly empty project definition must override the edited-print fallback");
        bundle.set_num_filaments(3u, "#FF8000");
        SurfacePaintPhysicalPaletteAppend proof;
        (void)bundle.consume_last_filament_id_remap(&proof);
        require(bundle.mixed_filaments.virtual_count() == 0u && proof.valid(),
            "preflight configuration precedence must match the actual PresetBundle mutation");
        sample(metrics, "project_empty_override_matches_actual_preset_precedence");
    }
    {
        PresetBundle bundle; seed_two_physical(bundle);
        bundle.project_config.set_key_value("mixed_filament_definitions", new ConfigOptionString("1,2,0,1,50"));
        bundle.update_multi_material_filament_presets();
        const auto rows = bundle.mixed_filaments.mixed_filaments();
        const auto configured = bundle.project_config.option<ConfigOptionString>("mixed_filament_definitions")->value;
        require(!rows.empty() && bundle.mixed_filaments.virtual_count() == 0u &&
            gpu_paint_filament_palette_configuration_preserved(bundle) &&
            bundle.mixed_filaments.mixed_filaments() == rows &&
            bundle.project_config.option<ConfigOptionString>("mixed_filament_definitions")->value == configured,
            "a synchronized disabled row must qualify without changing the live manager or definitions");
        bundle.set_num_filaments(3u, "#FF8000");
        SurfacePaintPhysicalPaletteAppend proof;
        (void)bundle.consume_last_filament_id_remap(&proof);
        require(proof.valid() && bundle.mixed_filaments.virtual_count() == 0u,
            "synchronized disabled rows must not force an unnecessary remapping boundary");
        sample(metrics, "synchronized_disabled_rows_keep_physical_append_permission");
    }
}

// The ordinary remap API must preserve an inherited baseline when the exact
// annotation did not change. Also available as an isolated diagnostic.
static void legacy_remap_loss_diagnostic(CaseMetrics& metrics)
{
    AnnotationFixture f; f.seed(2u);
    const auto before = f.volume->mmu_segmentation_facets.get_data();
    const auto timestamp = f.volume->mmu_segmentation_facets.timestamp();
    sample(metrics, "before_legacy_public_identity_remap");
    f.volume->remap_mmu_painting_states({1u, 2u});
    sample(metrics, "after_legacy_public_identity_remap");
    const auto& baseline = f.volume->gpu_paint_legacy_baseline(SurfacePaintAnnotationTarget::MmuSegmentation);
    require(f.volume->mmu_segmentation_facets.get_data() == before &&
        f.volume->mmu_segmentation_facets.timestamp() == timestamp,
        "legacy diagnostic fixture must retain legal bytes and annotation epoch");
    require(baseline.data == f.inherited && baseline.mesh_hash == 731u,
        "LEGACY_PATH_RED: identity remap invalidated the inherited baseline needed by palette-only append");
}

static void texture_slots_require_remap(CaseMetrics& metrics)
{
    for (bool enabled : {true, false}) {
        NativeFixture f;
        TextureMappingZone zone;
        zone.stable_id = 101u;
        zone.component_ids = {1u, 2u};
        zone.enabled = enabled;
        require(f.presets.texture_mapping.try_replace_zones({zone}, {2u, 0u}),
            "texture namespace fixture");
        f.presets.project_config.set_key_value("texture_mapping_definitions",
            new ConfigOptionString(f.presets.texture_mapping.serialize_definitions()));
        const auto page = f.owner->current();
        const auto cursor = f.owner->history_cursor();
        require(!gpu_paint_filament_palette_configuration_preserved(f.presets),
            "TEXTURE_APPEND_RED: allocated texture slots require exact remap, even when disabled");
        require(f.presets.set_num_filaments(3u, "#FF8000"), "complete physical/texture transaction");
        SurfacePaintPhysicalPaletteAppend append;
        const auto remap = f.presets.consume_last_filament_id_remap(&append);
        require(!append.valid() && remap == std::vector<unsigned int>({1u, 2u, 4u}) &&
            f.presets.texture_mapping.runtime_id_for_stable_id(101u) == std::optional<unsigned int>(4u),
            "texture suffix must move without granting a palette-only proof");
        require(f.owner->current() == page && f.owner->history_cursor() == cursor,
            "palette preflight must not mutate native Page history");
    }
    sample(metrics, "texture_suffix_requires_remap_boundary");
}

static void physical_append_keeps_undo_namespace(CaseMetrics& metrics)
{
    UndoRedo::TextureMappingUndoState old_state, appended;
    old_state.num_physical = 2u;
    appended.num_physical = 3u;
    require(texture_mapping_undo_namespace_compatible(old_state, appended),
        "APPEND_HISTORY_RED: physical-only append preserves all old material identities");
    require(!texture_mapping_undo_namespace_compatible(appended, old_state),
        "removing a physical material cannot reuse old paint history");
    appended.mixed_virtual_count = 1u;
    require(!texture_mapping_undo_namespace_compatible(old_state, appended),
        "mixed namespace changes retain the main history barrier");
    appended.num_physical = old_state.num_physical;
    require(texture_mapping_undo_namespace_compatible(old_state, appended),
        "mixed-only append without Texture leaves old paint IDs valid");
    require(!texture_mapping_undo_namespace_compatible(appended, old_state),
        "mixed deletion cannot cross the history boundary");
    appended.num_physical = 3u;
    appended.mixed_virtual_count = 0u;
    TextureMappingManager texture;
    TextureMappingZone zone; zone.stable_id = 101u; zone.component_ids = {1u, 2u};
    require(texture.try_replace_zones({zone}, {2u, 0u}), "historical texture fixture");
    old_state.definitions = texture.serialize_definitions();
    appended.definitions = old_state.definitions;
    require(!texture_mapping_undo_namespace_compatible(old_state, appended),
        "texture identities cannot cross a physical palette shift");
    sample(metrics, "physical_append_keeps_undo_namespace");
}

int main(int argc, char** argv)
{
    bool legacy_diagnostic = false;
    std::filesystem::path output = "gpu_paint_filament_palette_append_metrics.json";
    for (int index = 1; index < argc; ++index) {
        const std::string option = argv[index];
        if (option == "--legacy-remap-diagnostic") legacy_diagnostic = true;
        else if (option == "--metrics" && index + 1 < argc) output = argv[++index];
        else {
            std::cerr << "Usage: gpu_paint_filament_palette_append_tests [--metrics output.json] "
                "[--legacy-remap-diagnostic]\n";
            return 1;
        }
    }
    GpuPaintTest::RegressionMetrics report("gpu_paint_filament_palette_append",
        "Production filament dispatcher, PresetBundle, ModelVolume, native Page receipts/history and selector palette; "
        "no wx event loop, GL execution, actual dialog, full 3MF import or GPU memory measurement");
    if (legacy_diagnostic) {
        report.run("legacy_public_identity_remap_retention_failure_witness", legacy_remap_loss_diagnostic);
    } else {
        report.run("native_paint_palette_append_next_material_undo_redo", append_retains_native_page_and_history);
        report.run("busy_failed_stale_and_duplicate_callbacks_are_atomic", busy_and_stale_dispatch_are_atomic);
        report.run("deletion_mixed_and_unproven_annotations_keep_boundary", remapping_retains_its_boundary);
        report.run("actual_preset_append_preserves_annotation_backing_and_baseline", preset_proof_preserves_annotation_owners);
        report.run("illegal_unknown_partial_nonidentity_and_shrink_keep_legacy_repair", invalid_annotations_keep_legacy_repair);
        report.run("append_permission_requires_strict_operation_and_complete_state_index", append_proof_requires_the_full_operation);
        report.run("actual_mixed_and_delete_remaps_cannot_issue_append_proof", mixed_and_delete_presets_do_not_issue_append_proof);
        report.run("patch_color_handles_stale_palette", patch_color_handles_stale_palette);
        report.run("deferred_selector_palette_redraw_keeps_exact_paint", deferred_selector_palette_never_materializes_paint);
        report.run("preset_lifecycle_does_not_replay_pending_append_permission", pending_append_permission_never_crosses_preset_lifecycle);
        report.run("pending_request_tokens_do_not_clear_later_requests", pending_request_tokens_follow_their_own_callback);
        report.run("old_palette_base_extruder_must_already_exist", old_palette_must_already_contain_the_volume_base_material);
        report.run("configured_mixed_rows_require_current_manager", configured_mixed_rows_must_match_the_live_manager_before_append);
        report.run("texture_suffix_requires_remap_boundary", texture_slots_require_remap);
        report.run("physical_append_keeps_undo_namespace", physical_append_keeps_undo_namespace);
        report.run("unchanged_remap_keeps_inherited_baseline", [](CaseMetrics& metrics) {
            legacy_remap_loss_diagnostic(metrics);
            AnnotationFixture f; f.seed(2u);
            f.volume->config.set_key_value("extruder", new ConfigOptionInt(4));
            f.volume->update_extruder_count(3u);
            f.require_baseline_retained();
            f.volume->update_extruder_count_when_delete_filament(2u, 3u, 1);
            f.require_baseline_retained();
            sample(metrics, "base_assignment_limit_does_not_invalidate_unchanged_paint");
        });
    }
    try { report.write(output); }
    catch (const std::exception& error) { std::cerr << "FAIL metrics: " << error.what() << '\n'; return 1; }
    std::cout << "Metrics: " << output.string() << '\n';
    return report.passed() ? 0 : 1;
}
