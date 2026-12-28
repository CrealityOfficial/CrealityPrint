// Included in GpuPaintStrokePipeline.cpp's anonymous namespace. Only the
// legacy/shadow dispatch consumes this journal; authority uses its own evidence.
bool lazy_legacy_journal_enabled()
{
    static const bool enabled = [] {
        const char* value = std::getenv("CREALITY_GPU_PAINT_LAZY_LEGACY_JOURNAL");
        return value == nullptr || std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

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

bool ensure_legacy_journal(GpuPaintStrokeMeshResources& dst) try
{
    if (dst.journal_ready) return true;
    release_legacy_journal(dst);
    const uint64_t count = dst.domain_cell_count;
    if (!dst.legacy_state_layout_ready || count == 0u || count > UINT32_MAX)
        return false;
    const uint64_t key_bytes = count * sizeof(GpuPaintJournalLogicalKeyRecord);
    const uint64_t index_bytes = count * sizeof(uint32_t);
    const uint64_t delta_bytes = count * sizeof(GpuPaintJournalDeltaGpuRecord);
    const uint64_t total = key_bytes + index_bytes + delta_bytes + sizeof(GpuPaintJournalControlGpuRecord);
    GLint64 block_limit = 0;
    ::glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &block_limit);
    const auto budget = gpu_paint_query_memory_budget(0u);
    if (block_limit <= 0 || key_bytes > uint64_t(block_limit) ||
        index_bytes > uint64_t(block_limit) || delta_bytes > uint64_t(block_limit) ||
        total > budget.budget_bytes || delta_bytes > uint64_t(std::numeric_limits<GLsizeiptr>::max()) ||
        key_bytes > uint64_t(std::numeric_limits<size_t>::max())) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_legacy_journal result=rejected mesh_idx=" << dst.mesh_idx
                << " required_gl_bytes=" << total << " budget_bytes=" << budget.budget_bytes
                << " block_limit_bytes=" << block_limit << " authority_unchanged=1";
        });
        return false;
    }
    dst.journal_logical_keys.resize(static_cast<size_t>(count));
    const auto* render = dst.render_mesh_resources;
    bool valid = true;
    for (size_t i = 0; valid && i < count; ++i) {
        SurfacePaintCellKey key;
        if (gpu_paint_domain_mode_uses_implicit_source_facets(dst.domain_mode)) {
            if (i >= dst.source_facet_count) { valid = false; break; }
            key = surface_paint_root_cell_key(static_cast<uint32_t>(i));
        } else if (render && i < render->domain_cell_descs.size()) {
            const auto& cell = render->domain_cell_descs[i];
            if (cell.facet_id >= dst.domain_facet_descs.size()) { valid = false; break; }
            const auto local = gpu_paint_unpack_local_coord(cell.local_coord_packed);
            valid = surface_paint_journal_micro_cell_key(cell.facet_id,
                gpu_paint_domain_subdivision_level(dst.domain_facet_descs[cell.facet_id]),
                local[0], local[1], gpu_paint_domain_cell_is_flipped(cell), key);
            if (!valid) break;
        } else { valid = false; break; }
        auto& record = dst.journal_logical_keys[i];
        record.facet_id = key.facet_id; record.level = key.level;
        record.child_path_lo = static_cast<uint32_t>(key.child_path);
        record.child_path_hi = static_cast<uint32_t>(key.child_path >> 32u);
    }
    if (valid) {
        const GpuPaintJournalControlGpuRecord control {};
        allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, dst.journal_logical_key_ssbo,
            dst.journal_logical_keys.data(), static_cast<size_t>(key_bytes), GL_STATIC_DRAW);
        allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, dst.journal_first_touch_ssbo,
            nullptr, static_cast<size_t>(index_bytes), GL_DYNAMIC_DRAW);
        allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, dst.journal_delta_ssbo,
            nullptr, static_cast<size_t>(delta_bytes), GL_DYNAMIC_READ);
        allocate_or_upload_buffer(GL_SHADER_STORAGE_BUFFER, dst.journal_control_ssbo,
            &control, sizeof(control), GL_DYNAMIC_READ);
        valid = buffer_has_size(dst.journal_logical_key_ssbo, static_cast<size_t>(key_bytes)) &&
            buffer_has_size(dst.journal_first_touch_ssbo, static_cast<size_t>(index_bytes)) &&
            buffer_has_size(dst.journal_delta_ssbo, static_cast<size_t>(delta_bytes)) &&
            buffer_has_size(dst.journal_control_ssbo, sizeof(control));
    }
    if (!valid) release_legacy_journal(dst);
    dst.journal_ready = dst.gpu_facet_state_write_ready = valid;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_legacy_journal result=" << (valid ? "allocated" : "rejected")
            << " mesh_idx=" << dst.mesh_idx << " required_gl_bytes=" << total
            << " host_key_capacity_bytes=" << dst.journal_logical_keys.capacity() * sizeof(GpuPaintJournalLogicalKeyRecord)
            << " allocation=on_legacy_demand authority_unchanged=1";
    });
    return valid;
} catch (...) {
    release_legacy_journal(dst);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_legacy_journal result=rejected reason=host_allocation mesh_idx=" << dst.mesh_idx;
    });
    return false;
}
