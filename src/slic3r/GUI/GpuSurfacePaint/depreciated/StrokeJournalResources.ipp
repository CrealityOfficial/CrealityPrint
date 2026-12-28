// Retired preview-Journal types/resources, archived 2026-09-28.
// Reference fragments only; excluded from active includes and CMake.
// Persistent Page shader ABI placeholders are separate and remain active.

// From StrokePipeline.hpp
struct GpuPaintStrokeReadbackResult {
    bool                             success = false;
    GpuPaintReadbackErrorCode        error_code = GpuPaintReadbackErrorCode::Ok;
    GpuPaintReadbackRevisionSnapshot revision;
    GpuPaintReadbackCapacitySnapshot capacity;
    uint32_t                         dirty_facet_overflow = 0;
    uint32_t                         dirty_cell_overflow = 0;
    size_t                           first_error_index = kGpuPaintReadbackNoErrorIndex;
    uint64_t                         first_error_value = 0;
    uint32_t                         error_count = 0;
    uint32_t                         dirty_facet_count = 0;
    uint32_t                         dirty_cell_count = 0;
    // Published length of the covered-domain-cell queue. It is bounded by the
    // domain capacity and may exceed source facet count in micro-cell modes.
    uint32_t                         covered_domain_cell_count = 0;
    std::vector<uint32_t>            dirty_facet_ids;
    std::vector<uint32_t>            dirty_cell_ids;
    std::vector<uint32_t>            dirty_cell_states;
    uint32_t                         journal_delta_count = 0;
    uint64_t                         journal_logical_hash = 0;
};

// P4-W1 GPU journal ABI. LogicalKeyRecord is immutable per mesh/domain
// revision. DeltaRecord is stroke-owned transient data and deliberately keeps
// the working cell index separate from logical identity; rollback may use that
// index only while the same mesh/domain revision remains live.
struct alignas(16) GpuPaintJournalLogicalKeyRecord {
    uint32_t facet_id = 0;
    uint32_t level = 0;
    uint32_t child_path_lo = 0;
    uint32_t child_path_hi = 0;
};

struct alignas(16) GpuPaintJournalDeltaGpuRecord {
    uint32_t facet_id = 0;
    uint32_t level = 0;
    uint32_t child_path_lo = 0;
    uint32_t child_path_hi = 0;
    uint32_t kind = 0;
    uint32_t old_header = 0;
    uint32_t new_header = 0;
    uint32_t old_state = 0;
    uint32_t new_state = 0;
    uint32_t old_child_version = 0;
    uint32_t new_child_version = 0;
    uint32_t working_cell_idx = 0;
    uint32_t physical_slot = 0xffffffffu;
    uint32_t physical_generation = 0;
    uint32_t physical_present = 0;
    uint32_t reserved = 0;
};

struct alignas(16) GpuPaintJournalControlGpuRecord {
    uint32_t delta_count = 0;
    uint32_t overflow_count = 0;
    uint32_t generation_mismatch_count = 0;
    uint32_t claim_conflict_count = 0;
    uint32_t rollback_count = 0;
    uint32_t rollback_error_count = 0;
    uint32_t reserved0 = 0;
    uint32_t reserved1 = 0;
};

static_assert(sizeof(GpuPaintJournalLogicalKeyRecord) == 16u);
static_assert(sizeof(GpuPaintJournalDeltaGpuRecord) == 64u);
static_assert(sizeof(GpuPaintJournalControlGpuRecord) == 32u);



// From StrokePipeline.hpp
    // P4-W1 first-touch journal resources. The key table is immutable for one
    // domain revision; index/delta/control are reset per stroke and owned by the
    // GL render thread. They never become CPU Store or Model authority.
    GLuint                 journal_logical_key_ssbo  = 0;
    GLuint                 journal_first_touch_ssbo  = 0;
    GLuint                 journal_delta_ssbo        = 0;
    GLuint                 journal_control_ssbo      = 0;
    bool                   journal_ready             = false;
    SurfacePaintHostVector<GpuPaintJournalLogicalKeyRecord, SurfacePaintHostMemoryKind::Journal> journal_logical_keys;


// From StrokePipeline.cpp
void release_legacy_journal(GpuPaintStrokeMeshResources& dst)
{
    const uint32_t names = uint32_t(dst.journal_logical_key_ssbo != 0u) +
        uint32_t(dst.journal_first_touch_ssbo != 0u) + uint32_t(dst.journal_delta_ssbo != 0u) +
        uint32_t(dst.journal_control_ssbo != 0u);
    const uint64_t host_bytes = dst.journal_logical_keys.capacity() * sizeof(GpuPaintJournalLogicalKeyRecord);
    // GL deletion retires the names; OpenGL retains any storage still needed by
    // already queued commands. No glFinish or fence wait on the GUI thread.
    delete_buffer(dst.journal_logical_key_ssbo);
    delete_buffer(dst.journal_first_touch_ssbo);
    delete_buffer(dst.journal_delta_ssbo);
    delete_buffer(dst.journal_control_ssbo);
    decltype(dst.journal_logical_keys){}.swap(dst.journal_logical_keys);
    dst.journal_ready = dst.gpu_facet_state_write_ready = false;
    if (names || host_bytes) PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_legacy_journal result=retired mesh_idx=" << dst.mesh_idx
            << " gl_names_retired=" << names << " host_capacity_released_bytes=" << host_bytes
            << " driver_reclaim_may_be_deferred=1 synchronous_wait=0";
    });
}



// From StrokePipeline.cpp
    if (dst.journal_first_touch_ssbo != 0) {
        ::glBindBuffer(GL_SHADER_STORAGE_BUFFER, dst.journal_first_touch_ssbo);
        ::glClearBufferData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, &kGpuPaintDirtySlotInvalid);
        ::glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }
    if (dst.journal_control_ssbo != 0) {
        const GpuPaintJournalControlGpuRecord control {};
        ::glBindBuffer(GL_SHADER_STORAGE_BUFFER, dst.journal_control_ssbo);
        ::glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(control), &control);
        ::glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }


// From GLGizmoPainterBase.hpp
    // Reuses Store history only when every durable ModelVolume id and exact
    // mesh geometry signature still match. Reconciliation consumes at most one
    // adjacent undo/redo journal per mesh and then refreshes GPU working state.
    bool               can_reconcile_gpu_paint_history() const;
    // O(1) pre-update admission for an internal Authority notification. It is
    // evaluated before update_from_model_object(), whose MMU implementation
    // rebuilds/deserializes every TriangleSelector. Exact Store, mesh-owner and
    // annotation epochs let that redundant whole-model GUI work be skipped.
    bool               defer_gpu_paint_model_reload_for_exact_authority();


// From PainterHistory.cpp
// Proves that the value is the exact Store/annotation tuple already
// Published by the project registry. The common path is allocation-free and
// O(1): compatibility publication or runtime restore cached the annotation
// token together with its FacetsAnnotation timestamp. A project-level worker
// may have published while this gizmo was Off, in which case the local cache is
// necessarily stale; hash only the compact legacy annotation once, admit it,
// then hydrate the cache for every later gate. Neither path snapshots the
// hierarchy, builds compatibility topology, or materializes selector cells.


// Former GpuPaintStrokeReadbackResult documentation:
// CPU-owned, commit-safe dirty delta. The pipeline exposes metadata and the first
// validation failure even when success=false, but payload vectors are populated
// for commit only after strict validation succeeds.
