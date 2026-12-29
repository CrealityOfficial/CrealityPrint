#ifndef slic3r_GUI_AuthorityBaselinePolicy_hpp_
#define slic3r_GUI_AuthorityBaselinePolicy_hpp_

// Pure revision and capacity checks for exact initial baseline preparation.

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace Slic3r::GUI {

struct GpuPaintSparseHierarchySeedEvidence
{
    uint64_t session_mesh_revision = 0u;
    uint64_t session_domain_revision = 0u;
    uint64_t owner_mesh_revision = 0u;
    uint64_t owner_domain_revision = 0u;
    size_t source_facet_count = 0u;
    size_t root_state_count = 0u;
    bool exact_uniform_source_facets = false;
    bool implicit_default_source_facets = false;
};

inline bool gpu_paint_sparse_hierarchy_seed_allowed(
    const GpuPaintSparseHierarchySeedEvidence& evidence)
{
    const bool exact_root_representation =
        evidence.root_state_count == evidence.source_facet_count ||
        (evidence.root_state_count == 0u &&
         evidence.implicit_default_source_facets);
    return evidence.source_facet_count > 0u && exact_root_representation &&
           evidence.owner_mesh_revision == evidence.session_mesh_revision &&
           evidence.owner_domain_revision == evidence.session_domain_revision &&
           evidence.exact_uniform_source_facets;
}

// Exact mixed-state reseeding is admitted only from a complete explicit-domain
// mirror tagged at the same mesh/domain/commit revision as the stroke. The
// commit revision is essential: renderer vectors can survive long enough to
// have the right size while containing the previous categorical snapshot.
struct GpuPaintSparseHierarchyExplicitSeedEvidence
{
    uint64_t session_mesh_revision = 0u;
    uint64_t session_domain_revision = 0u;
    uint64_t session_commit_revision = 0u;
    uint64_t mirror_mesh_revision = 0u;
    uint64_t mirror_domain_revision = 0u;
    uint64_t mirror_commit_revision = 0u;
    size_t source_facet_count = 0u;
    size_t facet_descriptor_count = 0u;
    size_t cell_descriptor_count = 0u;
    size_t cell_state_count = 0u;
    size_t input_cell_budget = 0u;
    bool exact_cell_states = false;
};

inline bool gpu_paint_sparse_hierarchy_explicit_seed_allowed(
    const GpuPaintSparseHierarchyExplicitSeedEvidence& evidence)
{
    return evidence.exact_cell_states &&
           evidence.source_facet_count > 0u &&
           evidence.facet_descriptor_count == evidence.source_facet_count &&
           evidence.cell_descriptor_count > 0u &&
           evidence.input_cell_budget > 0u &&
           evidence.cell_descriptor_count <= evidence.input_cell_budget &&
           evidence.cell_state_count == evidence.cell_descriptor_count &&
           evidence.mirror_mesh_revision == evidence.session_mesh_revision &&
           evidence.mirror_domain_revision == evidence.session_domain_revision &&
           evidence.mirror_commit_revision == evidence.session_commit_revision;
}

// Pure pre-allocation guard for a uniform-root seed. Runtime counts non-default
// roots before calling write_uniform(), so an oversized model cannot transiently
// allocate beyond the initial import budget and reject only afterwards.
inline bool gpu_paint_sparse_hierarchy_seed_node_budget_allows(
    uint64_t non_default_root_count,
    uint64_t node_budget)
{
    return non_default_root_count <= node_budget;
}

} // namespace Slic3r::GUI

#endif
