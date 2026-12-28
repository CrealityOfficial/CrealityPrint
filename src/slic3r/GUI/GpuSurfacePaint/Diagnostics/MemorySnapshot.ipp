// Included outside the anonymous namespace of GpuPaintStrokePipeline.cpp.
void gpu_paint_log_memory_snapshot(const GpuPaintMeshResources* render,
    const GpuPaintStrokeMeshResources* stroke, const char* boundary, uint64_t stroke_id,
    const GpuPaintStrokeSession* session) noexcept
{
    if (!gpu_paint_memory_trace_enabled() || !GLAD_GL_VERSION_3_1 ||
        ::glGetString(GL_VERSION) == nullptr) return;
    GpuPaintMemoryInventory inventory(boundary, stroke ? stroke->mesh_idx : render ? render->mesh_idx : -1, stroke_id);
    const auto host_vector = [&](const char* role, const auto& values) {
        using Value = typename std::decay_t<decltype(values)>::value_type;
        inventory.host(role, uint64_t(values.capacity()) * sizeof(Value));
    };
    if (render) {
        const auto& r = *render;
        inventory.buffer("render.vertex_vbo", r.vertex_vbo);
        inventory.buffer("render.index_ibo", r.index_ibo);
        inventory.buffer("render.source_position_buffer", r.source_position_buffer);
        inventory.buffer("render.source_facet_index_buffer", r.source_facet_index_buffer);
        inventory.buffer("render.source_chunk_facet_buffer", r.source_chunk_facet_buffer);
        inventory.buffer("render.source_facet_normal_ssbo", r.source_facet_normal_ssbo);
        inventory.buffer("render.committed_active_root_buffer", r.committed_active_root_buffer);
        inventory.buffer("render.facet_neighbor_ssbo", r.facet_neighbor_ssbo);
        inventory.buffer("render.facet_state_tbo_buffer", r.facet_state_tbo_buffer);
        inventory.buffer("render.domain_facet_desc_ssbo", r.domain_facet_desc_ssbo);
        inventory.buffer("render.domain_page_desc_ssbo", r.domain_page_desc_ssbo);
        inventory.buffer("render.domain_cell_desc_ssbo", r.domain_cell_desc_ssbo);
        inventory.buffer("render.domain_neighbor_ssbo", r.domain_neighbor_ssbo);
        inventory.buffer("render.domain_cell_state_tbo_buffer", r.domain_cell_state_tbo_buffer);
        inventory.buffer("render.pending_input_buffer", r.pending_input_buffer);
        inventory.buffer("render.pending_reachable_buffer", r.pending_reachable_buffer);
        inventory.buffer("render.height_paint_band_buffer", r.height_paint_band_buffer);
        inventory.buffer("render.root_display_buffer", r.root_display_buffer);
        inventory.buffer("render.compact_mixed_root_buffer", r.compact_mixed_root_buffer);
        inventory.buffer("render.compact_mixed_group_buffer", r.compact_mixed_group_buffer);
        inventory.buffer("render.compact_mixed_group_tail_buffer", r.compact_mixed_group_tail_buffer);
        host_vector("render.compact_history.entries", r.compact_display_history_cache);
        for (const auto& entry : r.compact_display_history_cache) {
            inventory.buffer("render.compact_history.labels", entry.root_display_buffer);
            inventory.buffer("render.compact_history.roots", entry.mixed_root_buffer);
            inventory.buffer("render.compact_history.groups", entry.mixed_group_buffer);
            inventory.buffer("render.compact_history.tail", entry.mixed_tail_buffer);
            if (entry.projection) {
                inventory.host("render.compact_history.descriptor", sizeof(*entry.projection));
                host_vector("render.compact_history.cpu_labels", entry.projection->labels);
                host_vector("render.compact_history.cpu_roots", entry.projection->compact_mixed_roots);
                host_vector("render.compact_history.cpu_groups", entry.projection->compact_group_words);
                host_vector("render.compact_history.ranges", entry.projection->mixed_ranges);
            }
        }
        inventory.buffer("sparse.roots", r.sparse_domain.root_link_ssbo);
        inventory.buffer("sparse.children", r.sparse_domain.child_block_pool_ssbo);
        inventory.buffer("sparse.slots", r.sparse_domain.pool_metadata_ssbo);
        inventory.image("render.hierarchy.committed", r.persistent_hierarchy.committed);
        inventory.image("render.hierarchy.candidate", r.persistent_hierarchy.candidate);
        if (r.paged_store_residency) r.paged_store_residency->collect_memory(inventory);
        if (r.page_authority_residency_pending && r.page_authority_residency_pending != r.paged_store_residency)
            r.page_authority_residency_pending->collect_memory(inventory);
        inventory.renderbuffer("render.hover.color", r.hover_frame_cache_color_renderbuffer);
        inventory.renderbuffer("render.hover.depth", r.hover_frame_cache_depth_stencil_renderbuffer);
        inventory.renderbuffer("render.pending.color", r.pending_color_cache.color);
        host_vector("render.uploaded_facet_states", r.uploaded_facet_states);
        host_vector("render.uploaded_domain_cell_states", r.uploaded_domain_cell_states);
        host_vector("render.domain_facet_descs", r.domain_facet_descs);
        host_vector("render.domain_page_descs", r.domain_page_descs);
        host_vector("render.domain_cell_descs", r.domain_cell_descs);
        host_vector("render.domain_neighbors", r.domain_neighbors);
        host_vector("render.render_chunks", r.render_chunks);
        host_vector("render.source_chunk_screen_bounds", r.source_chunk_screen_bounds);
        host_vector("render.pending_input_words", r.pending_input_words);
        host_vector("render.pending_reachable_entries", r.pending_reachable_entries);
        host_vector("render.pending_reachable_record_indices", r.pending_reachable_record_indices);
        host_vector("render.pending_draw_first", r.pending_draw_first);
        host_vector("render.pending_draw_count", r.pending_draw_count);
        host_vector("render.pending_group_local_corners", r.pending_group_local_corners);
        host_vector("render.pending_color_input", r.pending_color_cache.input_words);
        const auto image_host = [&](const char* role, const auto& value) {
            host_vector(role, value.roots); host_vector(role, value.child_blocks); host_vector(role, value.pool_slots);
        };
        image_host("render.committed_image", r.persistent_hierarchy.committed_image);
        image_host("render.candidate_image", r.persistent_hierarchy.candidate_image);
        // Producer vectors are immutable only after its release publication.
        const auto projection = r.root_display_projection;
        if (projection && projection->ready.load(std::memory_order_acquire)) {
            host_vector("render.compact.labels", projection->labels);
            host_vector("render.compact.roots", projection->compact_mixed_roots);
            host_vector("render.compact.groups", projection->compact_group_words);
            host_vector("render.compact.ranges", projection->mixed_ranges);
        }
    }
    if (stroke) {
        const auto& s = *stroke;
        inventory.buffer("stroke.chunk_bbox_ssbo", s.chunk_bbox_ssbo);
        inventory.buffer("stroke.chunk_meta_ssbo", s.chunk_meta_ssbo);
        inventory.buffer("stroke.chunk_facet_ids_ssbo", s.chunk_facet_ids_ssbo);
        inventory.buffer("stroke.mesh_vertex_ssbo", s.mesh_vertex_ssbo);
        inventory.buffer("stroke.mesh_facet_index_ssbo", s.mesh_facet_index_ssbo);
        inventory.buffer("stroke.mesh_facet_normal_ssbo", s.mesh_facet_normal_ssbo);
        inventory.buffer("stroke.facet_neighbor_ssbo", s.facet_neighbor_ssbo);
        inventory.buffer("stroke.facet_chunk_id_ssbo", s.facet_chunk_id_ssbo);
        inventory.buffer("stroke.domain_facet_desc_ssbo", s.domain_facet_desc_ssbo);
        inventory.buffer("stroke.domain_page_desc_ssbo", s.domain_page_desc_ssbo);
        inventory.buffer("stroke.domain_cell_desc_ssbo", s.domain_cell_desc_ssbo);
        inventory.buffer("stroke.domain_neighbor_ssbo", s.domain_neighbor_ssbo);
        inventory.buffer("stroke.preview_domain_cell_state_buffer", s.preview_domain_cell_state_buffer);
        inventory.buffer("stroke.candidate_chunk_ssbo", s.candidate_chunk_ssbo);
        inventory.buffer("stroke.chunk_candidate_epoch_ssbo", s.chunk_candidate_epoch_ssbo);
        inventory.buffer("stroke.domain_cell_visit_epoch_ssbo", s.domain_cell_visit_epoch_ssbo);
        inventory.buffer("stroke.covered_domain_cell_ssbo", s.covered_domain_cell_ssbo);
        inventory.buffer("stroke.dirty_facet_append_ssbo", s.dirty_facet_append_ssbo);
        inventory.buffer("stroke.dirty_facet_index_ssbo", s.dirty_facet_index_ssbo);
        inventory.buffer("stroke.dirty_domain_cell_append_ssbo", s.dirty_domain_cell_append_ssbo);
        inventory.buffer("stroke.dirty_domain_cell_state_ssbo", s.dirty_domain_cell_state_ssbo);
        inventory.buffer("stroke.dirty_domain_cell_index_ssbo", s.dirty_domain_cell_index_ssbo);
        inventory.buffer("stroke.state_write_indirect_buffer", s.state_write_indirect_buffer);
        inventory.buffer("stroke.counter_ssbo", s.counter_ssbo);

        host_vector("stroke.sparse_lookup_root_states", s.sparse_lookup_root_states);
        host_vector("stroke.domain_facet_descs", s.domain_facet_descs);
        host_vector("stroke.domain_cell_facet_ids", s.domain_cell_facet_ids);
        gpu_paint_collect_working_memory(s.persistent_hierarchy_working, inventory);
    }
    if (session) {
        const auto& s = *session;
        const auto& wire = s.persistent_hierarchy_working_wire();
        host_vector("session.wire.segments", wire.segments);
        host_vector("session.wire.roots", wire.roots);
        host_vector("session.wire.frontier", wire.initial_frontier);
        host_vector("session.wire.height_frontier", wire.initial_height_facets);
        host_vector("session.wire.prefix_hashes", wire.prefix_payload_hashes);
        host_vector("session.wire.visit_epochs",
            s.persistent_hierarchy_working_wire_append_state.frontier_visit_epochs);
        host_vector("session.segments", s.persistent_hierarchy_working_segments);
        host_vector("session.replay", s.cpu_replay_samples);
        host_vector("session.height_bands", s.height_range_preview.bands);
        uint64_t roots_bytes = 0u, height_roots_bytes = 0u;
        for (const auto& segment : s.persistent_hierarchy_working_segments) {
            roots_bytes += uint64_t(segment.roots.capacity()) * sizeof(GpuPaintSparseFixedPointRootGpuRecord);
            height_roots_bytes += uint64_t(segment.height_roots.capacity()) * sizeof(GpuPaintPersistentHierarchyWorkingSegment::HeightRoot);
        }
        inventory.host("session.segment_roots", roots_bytes);
        inventory.host("session.segment_height_roots", height_roots_bytes);
    }
    inventory.finish();
}
