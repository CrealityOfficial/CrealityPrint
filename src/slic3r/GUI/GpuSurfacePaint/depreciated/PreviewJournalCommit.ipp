bool GLGizmoPainterBase::commit_gpu_paint_preview_stroke_to_cpu(const Camera& camera, const std::vector<Transform3d>& trafo_matrices, const std::vector<Transform3d>& trafo_matrices_not_translate, const Vec3d* camera_position_override)
{
    if (!m_gpu_paint_stroke_session.active || m_gpu_paint_stroke_session.mesh_idx < 0)
        return false;

    const int mesh_idx = m_gpu_paint_stroke_session.mesh_idx;
    if (mesh_idx >= static_cast<int>(m_triangle_selectors.size()) || m_triangle_selectors[mesh_idx] == nullptr) {
        if (m_paint_stroke_active)
            m_stroke_profile.gpu_commit_route = GpuPaintCommitRoute::Aborted;
        accumulate_gpu_preview_stroke_profile(m_gpu_paint_stroke_session);
        cancel_gpu_paint_preview_stroke();
        return false;
    }

    TriangleSelectorGUI* selector = m_triangle_selectors[mesh_idx].get();
    CpuFacetStateMirror::MeshState* mesh_state = m_cpu_facet_state_mirror != nullptr ? m_cpu_facet_state_mirror->mesh(mesh_idx) : nullptr;
    GpuPaintMeshResources* render_mesh = m_gpu_paint_resources != nullptr ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    GpuPaintStrokeMeshResources* stroke_mesh = gpu_paint_stroke_mesh(mesh_idx);
    const std::vector<GpuPaintStrokeBrushSample> replay_samples = m_gpu_paint_stroke_session.cpu_replay_samples;
    const bool uses_working_evidence = gpu_paint_uses_working_commit_evidence(
        m_gpu_paint_stroke_session.resolved_path);
    GpuPaintStrokeReadbackResult readback_result;
    const bool readback_ok = !uses_working_evidence && stroke_mesh != nullptr &&
                             m_gpu_paint_stroke_pipeline != nullptr &&
                             m_gpu_paint_stroke_pipeline->readback_stroke_result(
                                 *stroke_mesh, m_gpu_paint_stroke_session,
                                 readback_result);
    // Working authority has its own validated journal. Its legacy preview
    // journal is deliberately absent under lazy allocation, including on a
    // restored Store or with Page-native rollout disabled. Never allocate a
    // model-sized preview journal here or treat its absence as lost authority.
    if (stroke_mesh != nullptr && m_gpu_paint_stroke_pipeline != nullptr &&
        uses_working_evidence && m_gpu_paint_stroke_session.persistent_hierarchy_working_requested &&
        !m_gpu_paint_stroke_session.persistent_hierarchy_journal_ready)
        m_gpu_paint_stroke_pipeline->finalize_persistent_hierarchy_working_journal(
            *stroke_mesh, m_gpu_paint_stroke_session);
    const auto working_gate = gpu_paint_persistent_hierarchy_journal_commit_gate_reason(
        m_gpu_paint_stroke_session);
    const bool evidence_ready = uses_working_evidence ?
        working_gate == GpuPaintPersistentHierarchyJournalCommitGateReason::Ready : readback_ok;
    const bool resources_ready = stroke_mesh != nullptr && render_mesh != nullptr &&
        mesh_state != nullptr && m_gpu_paint_stroke_pipeline != nullptr &&
        m_gpu_paint_stroke_pipeline->is_mesh_ready(*stroke_mesh) &&
        stroke_mesh->mesh_idx == mesh_idx &&
        stroke_mesh->mesh_revision == m_gpu_paint_stroke_session.mesh_revision &&
        stroke_mesh->domain_revision == m_gpu_paint_stroke_session.domain_revision &&
        render_mesh->mesh_revision == m_gpu_paint_stroke_session.mesh_revision &&
        render_mesh->domain_revision == m_gpu_paint_stroke_session.domain_revision &&
        mesh_state->commit_revision == m_gpu_paint_stroke_session.base_commit_revision &&
        has_domain_cell_mapping(render_mesh);
    if (uses_working_evidence) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_commit_evidence mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " source=working_journal gate="
                << gpu_paint_persistent_hierarchy_journal_commit_gate_reason_name(working_gate)
                << " ready=" << PaintProfiling::bool_flag(evidence_ready)
                << " resources_ready=" << PaintProfiling::bool_flag(resources_ready)
                << " legacy_readback_required=0 legacy_journal_ready="
                << PaintProfiling::bool_flag(stroke_mesh != nullptr && stroke_mesh->journal_ready);
        });
    }
    bool commit_fallback_recorded = false;

    // Evidence and pointer/mapping checks occur before the
    // authority coordinator can return its structured replay gate. Cover that
    // outer failure boundary as well: after streaming retired any GPU journal
    // prefix, the Store transaction is the only exact continuation and CPU
    // TriangleSelector replay must not be exposed as a recovery route.
    const bool authority_commit_preconditions_ready =
        m_gpu_paint_stroke_session.resolved_path.commit == CommitBackend::StructuralStore &&
        evidence_ready && resources_ready;
    const bool streaming_transaction_fail_closed =
        !authority_commit_preconditions_ready && stroke_mesh != nullptr &&
        m_gpu_paint_stroke_session
            .persistent_hierarchy_working_requested &&
        gpu_paint_hierarchy_authority_enabled(gpu_paint_requested_hierarchy_rollout_stage()) &&
        gpu_paint_persistent_hierarchy_working_journal_transaction_fail_closed(
            stroke_mesh->persistent_hierarchy_working);
    const bool published_base_authority_fail_closed =
        !authority_commit_preconditions_ready &&
        gpu_paint_session_started_from_published_hierarchy_authority(
            stroke_mesh, m_gpu_paint_stroke_session);
    if (streaming_transaction_fail_closed ||
        published_base_authority_fail_closed) {
        const bool transaction_aborted =
            streaming_transaction_fail_closed &&
            gpu_paint_persistent_hierarchy_working_abort_journal_transaction(
                stroke_mesh->persistent_hierarchy_working);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_authority_commit_replay_gate"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " result=aborted_uncommitted_stroke"
                << " reason="
                << (published_base_authority_fail_closed ?
                        "published_base_precondition_failed" :
                        "streaming_transaction_precondition_failed")
                << " readback_ok="
                << PaintProfiling::bool_flag(readback_ok)
                << " evidence_source=" << (uses_working_evidence ? "working_journal" : "legacy_preview")
                << " evidence_ready=" << PaintProfiling::bool_flag(evidence_ready)
                << " resources_ready=" << PaintProfiling::bool_flag(resources_ready)
                << " working_gate="
                << gpu_paint_persistent_hierarchy_journal_commit_gate_reason_name(working_gate)
                << " transaction_aborted="
                << PaintProfiling::bool_flag(transaction_aborted)
                << " authority_retained=1 cpu_replay_forbidden=1";
        });
        if (m_paint_stroke_active) {
            m_stroke_profile.gpu_commit_route = GpuPaintCommitRoute::Aborted;
            m_stroke_profile.gpu_commit_failure_stage =
                GpuPaintAuthorityCommitStage::Preconditions;
            m_stroke_profile.gpu_commit_failure_detail =
                !resources_ready ? GpuPaintAuthorityCommitFailureReason::DomainStateInvalid :
                uses_working_evidence ? GpuPaintAuthorityCommitFailureReason::WorkingJournalMissing :
                    GpuPaintAuthorityCommitFailureReason::LegacyJournalInvalid;
        }
        accumulate_gpu_preview_stroke_profile(
            m_gpu_paint_stroke_session);
        // cancel_gpu_paint_preview_stroke() must see active=true so it can
        // restore any first-touch preview journal before clearing the session.
        // Calling end_stroke() first skips that rollback and may leak a
        // speculative derived buffer across this fail-closed boundary.
        cancel_gpu_paint_preview_stroke();
        return false;
    }

    if (authority_commit_preconditions_ready) {
        if (mesh_state->source_facet_states.empty())
            sync_cpu_facet_state_mirror_full(mesh_idx);
        if (mesh_state->domain_cell_states.size() != render_mesh->domain_cell_count &&
            !rebuild_domain_cell_states_from_selector(render_mesh, *selector, *mesh_state))
            rebuild_domain_cell_states_from_facet_states(render_mesh, *mesh_state);

        const GpuPaintAuthorityCommitResult authority_commit_result = commit_gpu_paint_store_journal(
            mesh_idx, *selector, *mesh_state, *render_mesh, *stroke_mesh);
        const bool committed = authority_commit_result.committed;
        if (m_paint_stroke_active) {
            m_stroke_profile.gpu_commit_failure_stage = authority_commit_result.stage;
            m_stroke_profile.gpu_commit_failure_detail = authority_commit_result.reason;
        }
        if (committed)
            return true;

        const bool published_base_authority_replay_forbidden =
            gpu_paint_session_started_from_published_hierarchy_authority(
                stroke_mesh, m_gpu_paint_stroke_session);
        // A streaming Journal Store owns immutable history that was
        // deliberately retired from the bounded GPU working window. Replaying
        // TriangleSelector here would create a second authority path from a
        // different representation, not recover the failed Store transaction.
        // The commit coordinator already moved the journal to Aborted; retain
        // the preceding authority and end this stroke fail-closed.
        // The same rule applies even without streaming when this stroke began
        // on an already-published canonical revision. CPU replay would be a new
        // mutation and authority transfer, not recovery of the failed GPU
        // transaction. Abort only the speculative stroke and preserve the
        // exact base Store for the next GPU stroke.
        if ((authority_commit_result.replay_forbidden ||
             published_base_authority_replay_forbidden)) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_authority_commit_replay_gate"
                    << " mesh_idx=" << mesh_idx
                    << " stroke_id="
                    << m_gpu_paint_stroke_session.stroke_id
                    << " result=aborted_uncommitted_stroke"
                    << " reason="
                    << (published_base_authority_replay_forbidden ?
                            "published_base_authority" :
                            "streaming_journal_transaction")
                    << " commit_stage="
                    << gpu_paint_authority_commit_stage_name(
                           authority_commit_result.stage)
                    << " commit_reason="
                    << gpu_paint_authority_commit_failure_reason_name(
                           authority_commit_result.reason)
                    << " authority_retained=1 cpu_replay_forbidden=1";
            });
            if (m_paint_stroke_active)
                m_stroke_profile.gpu_commit_route =
                    GpuPaintCommitRoute::Aborted;
            accumulate_gpu_preview_stroke_profile(
                m_gpu_paint_stroke_session);
            cancel_gpu_paint_preview_stroke();
            return false;
        }

        // A previously published canonical Store with an unpublished derived
        // annotation cannot safely fall back to geometry replay: the live
        // TriangleSelector is not an exact baseline for that Store. Abort this
        // uncommitted stroke and retain the older Authority obligation instead
        // of double-applying onto a stale compatibility view.
        const bool replay_forbidden_by_deferred_compatibility =
            stroke_mesh->sparse_hierarchy_store.initialized &&
            (stroke_mesh->hierarchy_compatibility
                 .requires_compatibility_publication() ||
             stroke_mesh->hierarchy_compatibility_pending != nullptr);
        if (replay_forbidden_by_deferred_compatibility) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_authority_commit_replay_gate"
                    << " mesh_idx=" << mesh_idx
                    << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                    << " result=aborted_uncommitted_stroke"
                    << " reason=compatibility_publication_required"
                    << " authority_retained=1"
                    << " cpu_replay_forbidden=1";
            });
            if (m_paint_stroke_active)
                m_stroke_profile.gpu_commit_route =
                    GpuPaintCommitRoute::Aborted;
            accumulate_gpu_preview_stroke_profile(
                m_gpu_paint_stroke_session);
            // Keep active=true through cancellation. The deferred-compatibility
            // gate preserves the preceding Store, so the current stroke's
            // first-touch preview journal must be rolled back before the
            // session is cleared; end_stroke() would suppress that rollback.
            cancel_gpu_paint_preview_stroke();
            return false;
        }

        if (m_paint_stroke_active) {
            m_stroke_profile.gpu_commit_fallback_count += 1;
            m_stroke_profile.gpu_commit_fallback_reason =
                GpuPaintCommitFallbackReason::StoreCommitFailed;
            commit_fallback_recorded = true;
        }
    }
    if (!commit_fallback_recorded && m_paint_stroke_active) {
        m_stroke_profile.gpu_commit_fallback_count += 1;
        m_stroke_profile.gpu_commit_fallback_reason = evidence_ready ?
            GpuPaintCommitFallbackReason::CommitPreconditionFailed :
            GpuPaintCommitFallbackReason::ReadbackFailed;
        m_stroke_profile.gpu_commit_failure_stage =
            GpuPaintAuthorityCommitStage::Preconditions;
        m_stroke_profile.gpu_commit_failure_detail = evidence_ready ?
            GpuPaintAuthorityCommitFailureReason::DomainStateInvalid :
            uses_working_evidence ? GpuPaintAuthorityCommitFailureReason::WorkingJournalMissing :
                GpuPaintAuthorityCommitFailureReason::LegacyJournalInvalid;
    }

    std::vector<Transform3d> local_trafo_matrices = trafo_matrices;
    std::vector<Transform3d> local_trafo_not_translate = trafo_matrices_not_translate;
    if (local_trafo_matrices.empty() || local_trafo_not_translate.empty()) {
        const ModelObject* mo = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
        const Selection& selection = m_parent.get_selection();
        if (mo == nullptr || !selection.is_from_single_instance()) {
            if (m_paint_stroke_active)
                m_stroke_profile.gpu_commit_route = GpuPaintCommitRoute::Aborted;
            accumulate_gpu_preview_stroke_profile(m_gpu_paint_stroke_session);
            cancel_gpu_paint_preview_stroke();
            return false;
        }

        const ModelInstance* mi = mo->instances[selection.get_instance_idx()];
        const Transform3d instance_trafo = m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView ?
            mi->get_assemble_transformation().get_matrix() :
            mi->get_transformation().get_matrix();
        const Transform3d instance_trafo_not_translate = m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView ?
            mi->get_assemble_transformation().get_matrix_no_offset() :
            mi->get_transformation().get_matrix_no_offset();

        for (const ModelVolume* mv : mo->volumes) {
            if (!mv->is_model_part())
                continue;

            if (m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView) {
                Transform3d temp = instance_trafo * mv->get_matrix();
                temp.translate(mv->get_transformation().get_offset() * (GLVolume::explosion_ratio - 1.0) + mi->get_offset_to_assembly() * (GLVolume::explosion_ratio - 1.0));
                local_trafo_matrices.emplace_back(temp);
            } else {
                local_trafo_matrices.emplace_back(instance_trafo * mv->get_matrix());
            }

            local_trafo_not_translate.emplace_back(instance_trafo_not_translate * mv->get_matrix_no_offset());
        }
    }

    if (mesh_idx >= static_cast<int>(local_trafo_matrices.size()) || mesh_idx >= static_cast<int>(local_trafo_not_translate.size())) {
        if (m_paint_stroke_active)
            m_stroke_profile.gpu_commit_route = GpuPaintCommitRoute::Aborted;
        accumulate_gpu_preview_stroke_profile(m_gpu_paint_stroke_session);
        cancel_gpu_paint_preview_stroke();
        return false;
    }

    const Transform3d& trafo_matrix = local_trafo_matrices[mesh_idx];
    const Transform3d& trafo_matrix_not_translate = local_trafo_not_translate[mesh_idx];
    const TriangleSelector::ClippingPlane clp = get_clipping_plane_in_volume_coordinates(trafo_matrix);
    const Vec3d camera_position = camera_position_override != nullptr ?
        *camera_position_override : camera.get_position();
    const Vec3f camera_pos =
        (trafo_matrix.inverse() * camera_position).cast<float>();

    if (m_paint_stroke_active)
        m_stroke_profile.gpu_commit_route = GpuPaintCommitRoute::CpuReplayFallback;
    // CPU replay is an external publication relative to the coordinator's
    // immutable Store. Drop that old CAS baseline before the mirror revision
    // advances, otherwise one fallback makes every later GPU commit stale.
    invalidate_gpu_paint_commit_baseline(mesh_idx, "cpu_replay_fallback");
    accumulate_gpu_preview_stroke_profile(m_gpu_paint_stroke_session);
    if (m_gpu_paint_stroke_pipeline != nullptr)
        m_gpu_paint_stroke_pipeline->end_stroke(m_gpu_paint_stroke_session);
    cancel_gpu_paint_preview_stroke();

    for (const GpuPaintStrokeBrushSample& sample : replay_samples) {
        if (sample.facet_hint < 0)
            continue;

        std::unique_ptr<TriangleSelector::Cursor> cursor;
        if (sample.cursor_type == TriangleSelector::HEIGHT_RANGE) {
            cursor = TriangleSelector::SinglePointCursor::cursor_factory(
                float((trafo_matrix * sample.p0.cast<double>()).z()), camera_pos,
                sample.radius, trafo_matrix, clp);
        } else if (sample.mode == GpuPaintStrokeBrushMode::Sphere) {
            cursor = TriangleSelector::SinglePointCursor::cursor_factory(sample.p0, camera_pos, sample.radius, sample.cursor_type, trafo_matrix, clp);
        } else {
            cursor = TriangleSelector::DoublePointCursor::cursor_factory(sample.p0, sample.p1, camera_pos, sample.radius, sample.cursor_type, trafo_matrix, clp);
        }

        selector->select_patch(sample.facet_hint, std::move(cursor), static_cast<EnforcerBlockerType>(sample.state_value), trafo_matrix_not_translate, m_triangle_splitting_enabled, m_paint_on_overhangs_only ? m_highlight_by_angle_threshold_deg : 0.f);
        accumulate_selector_stroke_profile(mesh_idx);
    }

    std::vector<int> dirty_chunks;
    std::vector<int> dirty_source_facets;
    const bool has_render_change = consume_selector_changed_chunks(mesh_idx, true, dirty_chunks, &dirty_source_facets);
    if (!dirty_source_facets.empty()) {
        sync_cpu_facet_state_mirror_dirty(mesh_idx, dirty_source_facets);
        sync_gpu_paint_state_dirty(mesh_idx, dirty_source_facets);
    } else {
        sync_cpu_facet_state_mirror_full(mesh_idx);
        sync_gpu_paint_state_full(mesh_idx);
    }

    if (m_paint_stroke_active && mesh_state != nullptr)
        m_stroke_profile.gpu_domain_authoritative = mesh_state->domain_cell_states_authoritative;

    request_selector_render_update(mesh_idx, dirty_chunks, dirty_source_facets, true, has_render_change);
    return true;
}

