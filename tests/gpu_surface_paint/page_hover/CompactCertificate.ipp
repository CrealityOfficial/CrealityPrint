// Included only by the test build, inside MeshResources.cpp's GUI namespace.
// Reuse the SAME complete coverage rule used by the formal compact draw. The
// initial Store projection has a compatibility hash in its GL view, while Page
// history uses a semantic hash; do not compare those two identity domains.
namespace PageHoverTest {
bool exact_compact_current(const GpuPaintMeshResources& src) noexcept {
    const auto residency=src.paged_store_residency;
    if(!residency||residency->status()!=GpuPaintPagedStoreResidencyStatus::Ready)return false;
    const auto baseline=residency->page_baseline();
    const auto owner=residency->canonical_store_owner();
    if(!owner||owner->page_authority_circuit_broken()||!baseline.valid()||!baseline.archive)return false;
    const auto current=owner->current_page_baseline();
    if(!current.valid()||baseline.archive!=current.archive||baseline.receipt!=current.receipt||
       baseline.canonical_source!=current.canonical_source||baseline.revision!=current.revision||
       baseline.semantic_identity!=current.semantic_identity||baseline.default_state!=current.default_state||
       baseline.page_authority!=current.page_authority||baseline.root_count!=current.root_count||
       baseline.root_count!=src.source_facet_count||baseline.revision.mesh_revision!=src.mesh_revision||
       baseline.revision.domain_revision!=src.domain_revision)return false;
    if(baseline.page_authority)return GpuPaintRenderer{}.has_exact_ready_compact_display(src,baseline);
    if(!baseline.receipt||!baseline.receipt->renderer_eligible())return false;
    const auto projection=src.root_display_projection;
    return projection&&compact_value_draw_coverage_complete(src,*baseline.archive,
        residency->view(),projection->mixed_roots);
}
}
