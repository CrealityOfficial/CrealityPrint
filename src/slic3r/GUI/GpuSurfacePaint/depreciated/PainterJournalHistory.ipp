// Retired Journal-key/explicit Store history reference, archived 2026-09-28.
// Excluded from CMake and active includes. These fragments are not standalone.
// The old commit coordinator was populated exclusively by retired Journal commit;
// Page navigation, identity capture, producer cancellation, and CPU Model reload
// remain active in Integration/PainterHistory.cpp.

    if (!can_reconcile_gpu_paint_history())
        return false;

    // can_reconcile_gpu_paint_history() just proved exact geometry equality.
    // Rebind the O(1) shared mesh identity to the newly loaded Model snapshot
    // so subsequent internal Authority notifications can skip the same full
    // geometry hash and selector rebuild.
    for (size_t mesh_index = 0u;
         mesh_index < m_gpu_paint_stroke_resources.size(); ++mesh_index) {
        ModelVolume* volume =
            history_model_part_volume(history_object, mesh_index);
        if (volume == nullptr)
            return false;
        GpuPaintStrokeMeshResources& stroke =
            m_gpu_paint_stroke_resources[mesh_index];
        stroke.authority_mesh_identity =
            stroke.authority_mesh_hash_valid ?
                volume->mesh_ptr() :
                std::shared_ptr<const TriangleMesh>{};
        stroke.model_annotation_timestamp =
            gpu_paint_target_annotation(*volume).timestamp();
    }

    // update_model_object() may notify data_changed while the exact legacy
    // projection for the just-published Store is still Running (or Ready but
    // not yet consumed by the render heartbeat). Preserve the current runtime
    // and let that single producer finish. Treating this transient state as a
    // history mismatch would rebuild Phase-1, cancel the producer, and launch
    // the same whole-model calculation again on the GUI thread.
    if (hierarchy_authority_requested && !undo_redo_serialization &&
        !m_schedule_update) {
        bool all_authority_values_unchanged =
            !m_gpu_paint_stroke_resources.empty();
        size_t exact_in_flight_count = 0u;
        for (size_t mesh_index = 0u;
             mesh_index < m_gpu_paint_stroke_resources.size(); ++mesh_index) {
            GpuPaintStrokeMeshResources& stroke =
                m_gpu_paint_stroke_resources[mesh_index];
            ModelVolume* volume = history_model_part_volume(
                history_object, mesh_index);
            if (volume == nullptr ||
                !stroke.sparse_hierarchy_store.initialized ||
                !stroke.authority_mesh_hash_valid) {
                all_authority_values_unchanged = false;
                break;
            }
            const SurfacePaintSparseStructuralStore& store =
                stroke.sparse_hierarchy_store.store;
            GpuPaintHierarchyCompatibilityMaterializationSnapshot observation;
            const GpuPaintHierarchyCompatibilityPrewarmStatus status =
                gpu_paint_poll_hierarchy_compatibility_materialization(
                    stroke.hierarchy_compatibility_materialization,
                    observation);
            const bool baseline_annotation_unchanged =
                observation.source_annotation_timestamp != 0u &&
                observation.source_annotation_timestamp ==
                    gpu_paint_target_annotation(*volume).timestamp();
            const bool exact_in_flight =
                (status ==
                     GpuPaintHierarchyCompatibilityPrewarmStatus::Running ||
                 status ==
                     GpuPaintHierarchyCompatibilityPrewarmStatus::Ready) &&
                observation.volume_id == volume->id().id &&
                observation.revision == store.revision() &&
                observation.store_identity == store.identity() &&
                stroke.hierarchy_compatibility
                    .requires_compatibility_publication() &&
                stroke.authority_mesh_hash_valid &&
                stroke.authority_mesh_hash != 0u &&
                stroke.authority_mesh_hash_volume_id == volume->id().id &&
                stroke.authority_mesh_hash_mesh_revision ==
                    stroke.mesh_revision &&
                observation.mesh_hash == stroke.authority_mesh_hash &&
                baseline_annotation_unchanged;
            if (exact_in_flight) {
                ++exact_in_flight_count;
                continue;
            }
            // Do not let one busy volume hide a mutation on another model
            // part. Every other Authority volume must have an already
            // published exact tuple whose retained annotation timestamp still
            // matches the live Model value.
            if (stroke.hierarchy_compatibility.published_value_matches(
                    volume->id().id, store.revision(), store.identity(),
                    stroke.authority_mesh_hash,
                    gpu_paint_target_annotation(*volume)))
                continue;
            all_authority_values_unchanged = false;
            break;
        }
        if (all_authority_values_unchanged && exact_in_flight_count != 0u) {
            for (size_t mesh_index = 0u;
                 mesh_index < m_triangle_selectors.size(); ++mesh_index) {
                if (m_triangle_selectors[mesh_index] == nullptr)
                    continue;
                if (const MeshChunkTree* tree =
                        paint_chunk_tree(static_cast<int>(mesh_index)))
                    m_triangle_selectors[mesh_index]->set_paint_chunk_tree(
                        tree);
            }
            m_parent.set_as_dirty();
            m_parent.request_extra_frame();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_history_reconcile"
                    << " result=deferred"
                    << " reason=exact_compatibility_producer_in_flight"
                    << " exact_in_flight_count=" << exact_in_flight_count
                    << " authority_volume_count="
                    << m_gpu_paint_stroke_resources.size()
                    << " all_annotation_baselines_unchanged=1"
                    << " undo_redo_serialization=0"
                    << " phase1_rebuild=0 gui_materialization=0";
            });
            return true;
        }
    }

    // Non-serialization reloads reach this point only after the exact
    // unchanged-authority fast path above declined them. Quarantine all meshes
    // before the per-volume loop can start or defer a compatibility producer.
    quarantine_history_render_state();

    // A failed reconcile must retain every durable canonical Store. The
    // caller may rebuild transient resources, but deleting a Published record
    // here would make an application-history mismatch indistinguishable from
    // a true project reload and would allow annotation import to discard the
    // hidden sparse subtree/history. Retaining the record keeps rendering and
    // save/slice fail-closed until bounded history reconciliation succeeds.

    for (size_t mesh_index = 0u; mesh_index < m_triangle_selectors.size(); ++mesh_index) {
        GpuPaintMeshResources* render_mesh =
            m_gpu_paint_resources->mesh(static_cast<int>(mesh_index));
        if (render_mesh == nullptr)
            return false;
        if (hierarchy_preview_requested) {
            // Model reload/Undo/Redo has already changed the durable authority.
            // Do this before any reconciliation that may fail: an older READY
            // hierarchy may stay allocated, but must never render afterward.
            gpu_paint_invalidate_mesh_hierarchy(*render_mesh);
        }
        if (const MeshChunkTree* tree = paint_chunk_tree(static_cast<int>(mesh_index)))
            m_triangle_selectors[mesh_index]->set_paint_chunk_tree(tree);

        sync_cpu_facet_state_mirror_full(static_cast<int>(mesh_index));
        CpuFacetStateMirror::MeshState* mesh_state = m_cpu_facet_state_mirror->mesh(static_cast<int>(mesh_index));
        if (mesh_state == nullptr)
            return false;

        if (!m_gpu_paint_commit_coordinator.has_mesh(static_cast<int>(mesh_index))) {
            sync_gpu_paint_state_full(static_cast<int>(mesh_index));
            continue;
        }

        SurfacePaintStoreRevision live_revision;
        if (!m_gpu_paint_commit_coordinator.committed_revision(
                static_cast<int>(mesh_index), live_revision))
            return false;

        GpuPaintStoreDomainState target;
        if (!make_history_domain_state(live_revision,
                                       m_gpu_paint_stroke_resources[mesh_index],
                                       mesh_state->domain_cell_states, target))
            return false;

        GpuPaintSparseHierarchyStoreOwner& hierarchy_owner =
            m_gpu_paint_stroke_resources[mesh_index]
                .sparse_hierarchy_store;
        SparseHierarchyHistoryPreflight hierarchy_preflight;
        SparseHierarchyHistoryPreflight::Candidate*
            selected_hierarchy_candidate = nullptr;
        SparseHierarchyCompatibilityHistoryPreflight
            compatibility_preflight;
        ModelVolume* volume = hierarchy_authority_requested ?
            history_model_part_volume(history_object, mesh_index) : nullptr;
        bool application_transition_targets_volume = false;
        bool application_transition_already_published = false;
        if (hierarchy_history_requested && !hierarchy_owner.initialized) {
            // A legacy history entry without its promoted structural owner is
            // not eligible for one-sided reconciliation. Let the caller reset
            // both runtime Stores from the already-loaded Model snapshot.
            return false;
        }
        if (hierarchy_history_requested &&
            !hierarchy_authority_requested) {
            hierarchy_preflight = preflight_sparse_hierarchy_history_current(
                hierarchy_owner, target);
            if (!hierarchy_preflight.current.ready)
                return false;
            if (!select_sparse_hierarchy_history_explicit_target(
                    hierarchy_owner, target, hierarchy_preflight))
                return false;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_sparse_hierarchy_history_preflight"
                    << " mesh_idx=" << mesh_index
                    << " result="
                    << (hierarchy_preflight.armed ? "projection_ready" :
                        (hierarchy_preflight.current.ready ?
                             "current_ready" : "blocked"))
                    << " candidate_scope="
                    << (hierarchy_preflight.adjacent_candidates_prepared ?
                            "current_and_adjacent" : "current_only")
                    << " explicit_commit_revision="
                    << live_revision.commit_revision
                    << " structural_commit_revision="
                    << hierarchy_owner.store.revision().commit_revision
                    << " implicit_root_target="
                    << PaintProfiling::bool_flag(
                           target.implicit_root_projection)
                    << " target_non_default_root_count="
                    << target.keys.size()
                    << " full_facet_key_materialization="
                    << PaintProfiling::bool_flag(
                           !target.implicit_root_projection)
                    << " undo_depth=" << hierarchy_preflight.undo_depth
                    << " redo_depth=" << hierarchy_preflight.redo_depth
                    << " undo_status="
                    << surface_paint_sparse_structural_store_status_name(
                           hierarchy_preflight.undo.status)
                    << " redo_status="
                    << surface_paint_sparse_structural_store_status_name(
                           hierarchy_preflight.redo.status)
                    << " current_matches_target="
                    << PaintProfiling::bool_flag(
                           hierarchy_preflight.current.matches_target)
                    << " undo_matches_target="
                    << PaintProfiling::bool_flag(
                           hierarchy_preflight.undo.matches_target)
                    << " redo_matches_target="
                    << PaintProfiling::bool_flag(
                           hierarchy_preflight.redo.matches_target)
                    << " expected_direction="
                    << sparse_hierarchy_history_direction_name(
                           hierarchy_preflight.expected_direction)
                    << " legacy_authority_unchanged=1";
            });
            {
                selected_hierarchy_candidate =
                    sparse_hierarchy_history_candidate(
                        hierarchy_preflight,
                        hierarchy_preflight.expected_direction);
                if (selected_hierarchy_candidate == nullptr)
                    return false;
            }
        }

        if (hierarchy_authority_requested) {
            if (volume == nullptr || history_object->get_model() == nullptr)
                return false;
            GpuPaintStrokeMeshResources& history_stroke =
                m_gpu_paint_stroke_resources[mesh_index];

            SurfacePaintSparseStructuralHistoryProbe structural_probe;
            const SurfacePaintSparseStructuralStoreStatus probe_status =
                hierarchy_owner.store.probe_history_targets(structural_probe);
            if (probe_status !=
                    SurfacePaintSparseStructuralStoreStatus::Applied ||
                structural_probe.probe_version !=
                    kSurfacePaintSparseStructuralHistoryProbeVersion ||
                !structural_probe.current.available ||
                structural_probe.current.identity !=
                    hierarchy_owner.store.identity() ||
                !sparse_hierarchy_revision_matches(
                    hierarchy_owner.store.revision(), target.revision) ||
                hierarchy_owner.facet_count != target.facet_count)
                return false;
            hierarchy_preflight.undo_depth = structural_probe.history_cursor;
            hierarchy_preflight.redo_depth = structural_probe.history_size -
                structural_probe.history_cursor;
            hierarchy_preflight.undo.status =
                SurfacePaintSparseStructuralStoreStatus::NoUndo;
            hierarchy_preflight.redo.status =
                SurfacePaintSparseStructuralStoreStatus::NoRedo;

            const uint64_t annotation_timestamp =
                gpu_paint_target_annotation(*volume).timestamp();
            uint64_t annotation_token = 0u;
            if (annotation_timestamp == 0u ||
                !gpu_paint_authority_annotation_token(
                    gpu_paint_target_annotation(*volume).get_data(),
                    annotation_token) ||
                annotation_token == 0u ||
                !history_stroke.authority_mesh_hash_valid ||
                history_stroke.authority_mesh_hash == 0u ||
                history_stroke.authority_mesh_hash_volume_id !=
                    volume->id().id)
                return false;

            GpuPaintAuthorityModelVolumeKey authority_key;
            authority_key.annotation_target = gpu_paint_annotation_target();
            authority_key.project_identity =
                history_object->get_model()->id().id;
            authority_key.object_id = history_object->id().id;
            authority_key.volume_id = volume->id().id;
            authority_key.mesh_hash = history_stroke.authority_mesh_hash;
            GpuPaintAuthorityProjectRegistry& registry =
                gpu_paint_authority_project_registry(gpu_paint_annotation_target());
            if (!registry.on_owner_thread() ||
                registry.project_identity() != authority_key.project_identity)
                return false;
            const auto paint_transition =
                m_gpu_paint_history_paint_snapshot_volumes.find(
                    application_history_transition_time);
            application_transition_targets_volume =
                application_history_direction !=
                    SparseHierarchyHistoryDirection::None &&
                paint_transition !=
                    m_gpu_paint_history_paint_snapshot_volumes.end() &&
                paint_transition->second == authority_key.volume_id;
            application_transition_already_published =
                application_transition_targets_volume &&
                m_gpu_paint_history_reconcile_progress.valid &&
                m_gpu_paint_history_reconcile_progress
                        .observed_snapshot_time ==
                    observed_history_snapshot_time &&
                m_gpu_paint_history_reconcile_progress.direction ==
                    application_history_direction_code &&
                m_gpu_paint_history_reconcile_progress.project_identity ==
                    authority_key.project_identity &&
                m_gpu_paint_history_reconcile_progress.object_id ==
                    authority_key.object_id &&
                m_gpu_paint_history_reconcile_progress.volume_id ==
                    authority_key.volume_id;
            const bool application_transition_matches_volume =
                application_transition_targets_volume &&
                !application_transition_already_published;
            const uint8_t application_position =
                application_transition_matches_volume &&
                        application_history_direction ==
                            SparseHierarchyHistoryDirection::Undo ? 1u :
                application_transition_matches_volume &&
                        application_history_direction ==
                            SparseHierarchyHistoryDirection::Redo ? 2u :
                    kSparseHierarchyHistoryInvalidPosition;

            struct ReceiptObservation {
                GpuPaintAuthorityCompatibilityHistoryPosition position =
                    GpuPaintAuthorityCompatibilityHistoryPosition::Current;
                const SurfacePaintSparseStructuralHistoryTarget* target =
                    nullptr;
                GpuPaintAuthorityProjectStatus status =
                    GpuPaintAuthorityProjectStatus::NotApplicable;
                GpuPaintAuthorityCompatibilityReceipt receipt;
                bool token_match = false;
                bool receipt_missing = false;
            } receipts[3];

            for (uint8_t index = 0u; index < 3u; ++index) {
                if (index != 0u && index != application_position)
                    continue;
                ReceiptObservation& observation = receipts[index];
                observation.position =
                    static_cast<GpuPaintAuthorityCompatibilityHistoryPosition>(
                        index);
                observation.target = sparse_hierarchy_history_probe_target(
                    structural_probe, observation.position);
                if (observation.target == nullptr ||
                    !observation.target->available)
                    continue;
                GpuPaintAuthorityProjectReport receipt_report;
                observation.status = registry.compatibility_history_receipt(
                    authority_key, observation.position,
                    observation.receipt, receipt_report);
                if (observation.status ==
                    GpuPaintAuthorityProjectStatus::Ready) {
                    if (observation.receipt.store_identity !=
                        observation.target->identity)
                        return false;
                    observation.token_match =
                        observation.receipt.annotation_token ==
                        annotation_token;
                } else if (observation.status ==
                           GpuPaintAuthorityProjectStatus::NotApplicable) {
                    observation.receipt_missing = true;
                } else {
                    return false;
                }
            }

            const auto defer_history_materialization =
                [&](const char* reason, uint8_t position) {
                    m_gpu_paint_history_reconcile_retry_pending = true;
                    m_schedule_update = true;
                    m_parent.set_as_dirty();
                    m_parent.request_extra_frame();
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_sparse_hierarchy_history_selection"
                            << " mesh_idx=" << mesh_index
                            << " result=deferred"
                            << " reason=" << reason
                            << " candidate_position="
                            << static_cast<uint32_t>(position)
                            << " receipt_lookup=bounded"
                            << " structural_probe=o1"
                            << " phase1_rebuild=0 authority_retained=1"
                            << " gui_materialization=0";
                    });
                    return true;
                };

            int selected_receipt_index = -1;
            uint8_t missing_candidate_position =
                kSparseHierarchyHistoryInvalidPosition;
            // Only a snapshot transition recorded for this exact volume may
            // direct an equal-token Undo/Redo. Otherwise the loaded snapshot
            // is allowed to select Current only. A proven directed target that
            // lacks its receipt stays ahead of Current: materializing it is
            // necessary to advance a force-noop/equal-token Store cursor.
            // The bounded fallback set remains {directed, Current}; the
            // opposite adjacent state is never observed or materialized.
            if (application_position < 3u &&
                receipts[application_position].token_match)
                selected_receipt_index = application_position;
            else if (application_position < 3u &&
                     receipts[application_position].receipt_missing &&
                     receipts[application_position].target != nullptr &&
                     receipts[application_position].target->available)
                missing_candidate_position = application_position;
            else if (receipts[0].token_match)
                selected_receipt_index = 0;
            else if (receipts[0].receipt_missing &&
                     receipts[0].target != nullptr &&
                     receipts[0].target->available)
                missing_candidate_position = 0u;
            else
                return false;

            if (selected_receipt_index >= 0) {
                if (history_stroke
                        .hierarchy_compatibility_history_materialization
                        .valid()) {
                    GpuPaintHierarchyCompatibilityMaterializationSnapshot
                        obsolete;
                    const GpuPaintHierarchyCompatibilityPrewarmStatus status =
                        gpu_paint_poll_hierarchy_compatibility_materialization(
                            history_stroke
                                .hierarchy_compatibility_history_materialization,
                            obsolete);
                    if (status ==
                        GpuPaintHierarchyCompatibilityPrewarmStatus::Running) {
                        history_stroke
                            .hierarchy_compatibility_history_materialization
                            .request_cancel();
                        return defer_history_materialization(
                            "receipt_superseded_history_probe",
                            static_cast<uint8_t>(selected_receipt_index));
                    }
                    reset_sparse_hierarchy_history_materialization(
                        history_stroke);
                }

                ReceiptObservation& selected_receipt =
                    receipts[selected_receipt_index];
                const SparseHierarchyHistoryDirection direction =
                    sparse_hierarchy_history_direction(
                        selected_receipt.position);
                SparseHierarchyHistoryPreflight::Candidate* candidate =
                    sparse_hierarchy_history_candidate(
                        hierarchy_preflight, direction);
                if (candidate == nullptr ||
                    !prepare_sparse_hierarchy_history_candidate(
                        hierarchy_owner, direction, *candidate, false) ||
                    candidate->identity != selected_receipt.target->identity)
                    return false;
                candidate->matches_target = true;
                hierarchy_preflight.candidates_ready = true;
                hierarchy_preflight.adjacent_candidates_prepared =
                    direction != SparseHierarchyHistoryDirection::None;
                hierarchy_preflight.expected_direction = direction;
                hierarchy_preflight.armed = true;
                selected_hierarchy_candidate = candidate;
                if (!preflight_sparse_hierarchy_history_receipt(
                        hierarchy_stage, history_stroke, *candidate, direction,
                        authority_key, selected_receipt.receipt,
                        annotation_token, *history_object, *volume,
                        gpu_paint_target_annotation(*volume),
                        compatibility_preflight))
                    return false;
            } else {
                if (history_stroke
                        .hierarchy_compatibility_history_materialization
                        .valid()) {
                    GpuPaintHierarchyCompatibilityMaterializationSnapshot
                        observation;
                    const GpuPaintHierarchyCompatibilityPrewarmStatus status =
                        gpu_paint_poll_hierarchy_compatibility_materialization(
                            history_stroke
                                .hierarchy_compatibility_history_materialization,
                            observation);
                    const uint8_t inflight = history_stroke
                        .hierarchy_compatibility_history_inflight_position;
                    const bool request_still_exact =
                        inflight == missing_candidate_position &&
                        inflight < 3u &&
                        history_stroke
                                .hierarchy_compatibility_history_store !=
                            nullptr &&
                        history_stroke
                                .hierarchy_compatibility_history_annotation_timestamp ==
                            annotation_timestamp &&
                        history_stroke
                                .hierarchy_compatibility_history_annotation_token ==
                            annotation_token &&
                        observation.volume_id == authority_key.volume_id &&
                        observation.mesh_hash == authority_key.mesh_hash &&
                        observation.source_annotation_timestamp ==
                            annotation_timestamp &&
                        observation.revision == history_stroke
                            .hierarchy_compatibility_history_store->store
                            .revision() &&
                        receipts[inflight].target != nullptr &&
                        receipts[inflight].target->available &&
                        observation.store_identity ==
                            receipts[inflight].target->identity &&
                        history_stroke
                                .hierarchy_compatibility_history_store->store
                                .identity() ==
                            receipts[inflight].target->identity;
                    if (!request_still_exact) {
                        if (status ==
                            GpuPaintHierarchyCompatibilityPrewarmStatus::Running) {
                            history_stroke
                                .hierarchy_compatibility_history_materialization
                                .request_cancel();
                            return defer_history_materialization(
                                "stale_history_probe_cancelling", inflight);
                        }
                        reset_sparse_hierarchy_history_materialization(
                            history_stroke);
                    } else if (status ==
                               GpuPaintHierarchyCompatibilityPrewarmStatus::Running) {
                        return defer_history_materialization(
                            "history_materialization_running", inflight);
                    } else {
                        std::unique_ptr<
                            GpuPaintHierarchyCompatibilityCandidate>
                            materialized;
                        GpuPaintHierarchyCompatibilityReport report;
                        uint64_t background_total_us = 0u;
                        const GpuPaintHierarchyCompatibilityPrewarmStatus
                            terminal =
                                gpu_paint_take_hierarchy_compatibility_materialization(
                                    history_stroke
                                        .hierarchy_compatibility_history_materialization,
                                    materialized, report,
                                    background_total_us);
                        if (terminal ==
                            GpuPaintHierarchyCompatibilityPrewarmStatus::Failed) {
                            const SurfacePaintCompatibilityMemoryUsage& required =
                                report.materialization_report.required;
                            const bool learned_budget_retry_allowed =
                                !history_stroke
                                     .hierarchy_compatibility_history_budget_retry_used &&
                                report.status ==
                                    GpuPaintHierarchyCompatibilityStatus::BudgetExceeded &&
                                report.materialization_result ==
                                    SurfacePaintCompatibilityResult::BudgetExceeded &&
                                sparse_hierarchy_compatibility_usage_exceeds_budget(
                                    required, observation.budget) &&
                                !sparse_hierarchy_compatibility_usage_exceeds_budget(
                                    required, observation.retry_ceiling);
                            PaintProfiling::log_info([&](auto& log) {
                                log << "phase=gpu_paint_sparse_hierarchy_history_selection"
                                    << " mesh_idx=" << mesh_index
                                    << " result="
                                    << (learned_budget_retry_allowed ?
                                            "retrying" : "failed")
                                    << " reason=history_materialization_failed"
                                    << " candidate_position="
                                    << static_cast<uint32_t>(inflight)
                                    << " prepare_status="
                                    << gpu_paint_hierarchy_compatibility_status_name(
                                           report.status)
                                    << " background_total_us="
                                    << background_total_us
                                    << " learned_budget_retry_allowed="
                                    << PaintProfiling::bool_flag(
                                           learned_budget_retry_allowed)
                                    << " budget_retry_used="
                                    << PaintProfiling::bool_flag(
                                           history_stroke
                                             .hierarchy_compatibility_history_budget_retry_used)
                                    << " previous_budget_bytes="
                                    << observation.budget.max_accounted_bytes
                                    << " retry_ceiling_bytes="
                                    << observation.retry_ceiling.max_accounted_bytes
                                    << " gui_materialization=0 fail_closed="
                                    << PaintProfiling::bool_flag(
                                           !learned_budget_retry_allowed);
                            });
                            if (learned_budget_retry_allowed) {
                                GpuPaintHierarchyCompatibilityPrepareRequest
                                    retry_request;
                                retry_request.rollout_stage = hierarchy_stage;
                                retry_request.volume_id = authority_key.volume_id;
                                retry_request.revision = history_stroke
                                    .hierarchy_compatibility_history_store->store
                                    .revision();
                                retry_request.store_identity = history_stroke
                                    .hierarchy_compatibility_history_store->store
                                    .identity();
                                retry_request.mesh_hash = authority_key.mesh_hash;
                                retry_request.source_annotation_timestamp =
                                    annotation_timestamp;
                                retry_request.structural_store_published = true;
                                retry_request.has_pending_work = false;
                                retry_request.budget =
                                    gpu_paint_hierarchy_compatibility_default_budget();
                                if (volume->gpu_paint_legacy_baseline(gpu_paint_annotation_target()).mesh_hash ==
                                    authority_key.mesh_hash)
                                    retry_request.inherited_legacy_baseline =
                                        volume->gpu_paint_legacy_baseline(gpu_paint_annotation_target()).data;
                                if (!gpu_paint_start_hierarchy_compatibility_materialization(
                                        history_stroke
                                            .hierarchy_compatibility_history_materialization,
                                        history_stroke.hierarchy_compatibility,
                                        history_stroke
                                            .hierarchy_compatibility_history_store->store,
                                        std::nullopt, retry_request)) {
                                    reset_sparse_hierarchy_history_materialization(
                                        history_stroke);
                                    return false;
                                }
                                history_stroke
                                    .hierarchy_compatibility_history_budget_retry_used =
                                    true;
                                return defer_history_materialization(
                                    "history_materialization_budget_retry", inflight);
                            }
                            reset_sparse_hierarchy_history_materialization(
                                history_stroke);
                            return false;
                        }
                        if (terminal !=
                                GpuPaintHierarchyCompatibilityPrewarmStatus::Ready ||
                            materialized == nullptr || !materialized->ready()) {
                            reset_sparse_hierarchy_history_materialization(
                                history_stroke);
                            return false;
                        }

                        const bool exact_annotation =
                            materialized->revision() == observation.revision &&
                            materialized->store_identity() ==
                                observation.store_identity &&
                            materialized->annotation_token() ==
                                annotation_token;
                        if (exact_annotation) {
                            const SparseHierarchyHistoryDirection direction =
                                sparse_hierarchy_history_direction(
                                    receipts[inflight].position);
                            SparseHierarchyHistoryPreflight::Candidate* candidate =
                                sparse_hierarchy_history_candidate(
                                    hierarchy_preflight, direction);
                            if (candidate == nullptr)
                                return false;
                            candidate->private_owner = std::move(
                                *history_stroke
                                     .hierarchy_compatibility_history_store);
                            candidate->status =
                                direction ==
                                        SparseHierarchyHistoryDirection::None ?
                                    SurfacePaintSparseStructuralStoreStatus::NoChange :
                                    SurfacePaintSparseStructuralStoreStatus::Applied;
                            candidate->revision =
                                candidate->private_owner.store.revision();
                            candidate->identity =
                                candidate->private_owner.store.identity();
                            candidate->undo_depth =
                                candidate->private_owner.store.undo_depth();
                            candidate->redo_depth =
                                candidate->private_owner.store.redo_depth();
                            candidate->shadow_logical_hash =
                                candidate->identity.visible_hash;
                            candidate->ready =
                                candidate->private_owner.initialized &&
                                candidate->identity ==
                                    receipts[inflight].target->identity;
                            candidate->matches_target = candidate->ready;
                            hierarchy_preflight.candidates_ready =
                                candidate->ready;
                            hierarchy_preflight.adjacent_candidates_prepared =
                                direction !=
                                    SparseHierarchyHistoryDirection::None;
                            hierarchy_preflight.expected_direction = direction;
                            hierarchy_preflight.armed = candidate->ready;
                            selected_hierarchy_candidate = candidate;
                            const bool adopted = candidate->ready &&
                                preflight_sparse_hierarchy_history_materialized_candidate(
                                    hierarchy_stage, history_stroke, *candidate,
                                    authority_key, annotation_token,
                                    background_total_us, *materialized,
                                    *history_object, *volume,
                                    compatibility_preflight);
                            reset_sparse_hierarchy_history_materialization(
                                history_stroke);
                            if (!adopted)
                                return false;
                        } else {
                            PaintProfiling::log_info([&](auto& log) {
                                log << "phase=gpu_paint_sparse_hierarchy_history_selection"
                                    << " mesh_idx=" << mesh_index
                                    << " result=candidate_mismatch"
                                    << " candidate_position="
                                    << static_cast<uint32_t>(inflight)
                                    << " background_total_us="
                                    << background_total_us
                                    << " candidate_scope=directed_or_current"
                                    << " gui_materialization=0"
                                    << " fail_closed=1";
                            });
                            history_stroke
                                .hierarchy_compatibility_history_materialization
                                .reset();
                            history_stroke
                                .hierarchy_compatibility_history_store.reset();
                            history_stroke
                                .hierarchy_compatibility_history_next_position =
                                0u;
                            history_stroke
                                .hierarchy_compatibility_history_inflight_position =
                                kSparseHierarchyHistoryInvalidPosition;
                            history_stroke
                                .hierarchy_compatibility_history_budget_retry_used = false;
                            return false;
                        }
                    }
                }

                if (selected_hierarchy_candidate == nullptr) {
                    if (history_stroke
                                .hierarchy_compatibility_history_annotation_timestamp !=
                            0u &&
                        (history_stroke
                                 .hierarchy_compatibility_history_annotation_timestamp !=
                             annotation_timestamp ||
                         history_stroke
                                 .hierarchy_compatibility_history_annotation_token !=
                             annotation_token))
                        reset_sparse_hierarchy_history_materialization(
                            history_stroke);

                    const uint8_t next_position =
                        missing_candidate_position;
                    if (next_position >= 3u ||
                        !receipts[next_position].receipt_missing ||
                        receipts[next_position].target == nullptr ||
                        !receipts[next_position].target->available) {
                        reset_sparse_hierarchy_history_materialization(
                            history_stroke);
                        return false;
                    }

                    const SparseHierarchyHistoryDirection direction =
                        sparse_hierarchy_history_direction(
                            receipts[next_position].position);
                    SparseHierarchyHistoryPreflight::Candidate replayed;
                    if (!prepare_sparse_hierarchy_history_candidate(
                            hierarchy_owner, direction, replayed, false) ||
                        replayed.identity !=
                            receipts[next_position].target->identity)
                        return false;
                    try {
                        history_stroke
                            .hierarchy_compatibility_history_store =
                            std::make_unique<
                                GpuPaintSparseHierarchyStoreOwner>(
                                    std::move(replayed.private_owner));
                    } catch (...) {
                        reset_sparse_hierarchy_history_materialization(
                            history_stroke);
                        return false;
                    }

                    GpuPaintHierarchyCompatibilityPrepareRequest request;
                    request.rollout_stage = hierarchy_stage;
                    request.volume_id = authority_key.volume_id;
                    request.revision = history_stroke
                        .hierarchy_compatibility_history_store->store.revision();
                    request.store_identity = history_stroke
                        .hierarchy_compatibility_history_store->store.identity();
                    request.mesh_hash = authority_key.mesh_hash;
                    request.source_annotation_timestamp = annotation_timestamp;
                    request.structural_store_published = true;
                    request.has_pending_work = false;
                    request.budget =
                        gpu_paint_hierarchy_compatibility_default_budget();
                    if (volume->gpu_paint_legacy_baseline(gpu_paint_annotation_target()).mesh_hash ==
                        authority_key.mesh_hash)
                        request.inherited_legacy_baseline =
                            volume->gpu_paint_legacy_baseline(gpu_paint_annotation_target()).data;
                    history_stroke
                        .hierarchy_compatibility_history_budget_retry_used = false;
                    if (!gpu_paint_start_hierarchy_compatibility_materialization(
                            history_stroke
                                .hierarchy_compatibility_history_materialization,
                            history_stroke.hierarchy_compatibility,
                            history_stroke
                                .hierarchy_compatibility_history_store->store,
                            std::nullopt, request)) {
                        reset_sparse_hierarchy_history_materialization(
                            history_stroke);
                        return false;
                    }
                    history_stroke
                        .hierarchy_compatibility_history_annotation_timestamp =
                        annotation_timestamp;
                    history_stroke
                        .hierarchy_compatibility_history_annotation_token =
                        annotation_token;
                    history_stroke
                        .hierarchy_compatibility_history_next_position =
                        next_position;
                    history_stroke
                        .hierarchy_compatibility_history_inflight_position =
                        next_position;
                    return defer_history_materialization(
                        "history_materialization_started", next_position);
                }
            }

            if (selected_hierarchy_candidate == nullptr ||
                !hierarchy_preflight.armed ||
                !compatibility_preflight.armed)
                return false;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_sparse_hierarchy_history_selection"
                    << " mesh_idx=" << mesh_index
                    << " result=selected"
                    << " candidate_scope=directed_current_only"
                    << " application_direction_proven="
                    << PaintProfiling::bool_flag(
                           application_position < 3u)
                    << " application_direction_already_published="
                    << PaintProfiling::bool_flag(
                           application_transition_already_published)
                    << " expected_direction="
                    << sparse_hierarchy_history_direction_name(
                           hierarchy_preflight.expected_direction)
                    << " receipt_reused="
                    << PaintProfiling::bool_flag(
                           compatibility_preflight.registry_receipt_reused)
                    << " detached_candidate_adopted="
                    << PaintProfiling::bool_flag(
                           compatibility_preflight.detached_candidate_adopted)
                    << " structural_probe=o1"
                    << " adjacent_store_replays="
                    << (hierarchy_preflight.expected_direction ==
                                SparseHierarchyHistoryDirection::None ?
                            0u : 1u)
                    << " gui_materialization=0";
            });
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_history_compatibility_preflight"
                    << " mesh_idx=" << mesh_index
                    << " volume_id=" << volume->id().id
                    << " result=ready"
                    << " prepare_status="
                    << gpu_paint_hierarchy_compatibility_status_name(
                           compatibility_preflight.prepare_status)
                    << " private_publish_status="
                    << gpu_paint_hierarchy_compatibility_status_name(
                           compatibility_preflight.private_publish_status)
                    << " registry_claim_status="
                    << static_cast<uint32_t>(
                           compatibility_preflight.claim_status)
                    << " registry_publish_status="
                    << static_cast<uint32_t>(
                           compatibility_preflight.registry_publish_status)
                    << " annotation_token="
                    << compatibility_preflight.annotation_token
                    << " receipt_reused="
                    << PaintProfiling::bool_flag(
                           compatibility_preflight.registry_receipt_reused)
                    << " detached_candidate_adopted="
                    << PaintProfiling::bool_flag(
                           compatibility_preflight.detached_candidate_adopted)
                    << " background_total_us="
                    << compatibility_preflight.background_total_us
                    << " live_annotation_mutated=0"
                    << " live_registry_mutated=0"
                    << " legacy_authority_unchanged=1";
            });
        }

        std::shared_ptr<GpuPaintCanonicalStoreOwner>
            canonical_store_shadow_owner;
        GpuPaintCanonicalStoreHistoryPreflight
            canonical_store_history_preflight;
        SurfacePaintRevision canonical_store_target_revision;
        bool canonical_store_owner_first_prepared = false;
        if (hierarchy_history_requested &&
            hierarchy_preflight.armed &&
            selected_hierarchy_candidate != nullptr &&
            render_mesh->paged_store_residency != nullptr) {
            canonical_store_shadow_owner =
                render_mesh->paged_store_residency->
                    canonical_store_shadow_owner();
            if (canonical_store_shadow_owner != nullptr) {
                const auto canonical_direction =
                    hierarchy_preflight.expected_direction ==
                            SparseHierarchyHistoryDirection::Undo ?
                        GpuPaintCanonicalStoreHistoryDirection::Undo :
                    hierarchy_preflight.expected_direction ==
                            SparseHierarchyHistoryDirection::Redo ?
                        GpuPaintCanonicalStoreHistoryDirection::Redo :
                        GpuPaintCanonicalStoreHistoryDirection::Current;
                canonical_store_target_revision =
                    selected_hierarchy_candidate->revision;
                GpuPaintCanonicalStoreShadowReport prepare_report;
                const auto prepare_status =
                    canonical_store_shadow_owner->
                        prepare_history_transition(
                            canonical_direction,
                            canonical_store_target_revision,
                            selected_hierarchy_candidate->identity,
                            canonical_store_history_preflight,
                            prepare_report);
                canonical_store_owner_first_prepared =
                    prepare_status ==
                        GpuPaintCanonicalStoreShadowStatus::
                            HistoryPrepared;
                gpu_paint_log_canonical_store_shadow(
                    "history_owner_first_preflight",
                    canonical_store_target_revision, prepare_report);
            }
        }

        // Any structural-history preflight already resolved the exact
        // adjacent direction. Preserve that direction even before full
        // HierarchyAuthority rollout: a force-noop projection has identical
        // before/after content, so hash-based reconcile() would choose the
        // current fast path and fail to advance its revision/history cursor.
        const int explicit_direction = hierarchy_history_requested ?
            (hierarchy_preflight.expected_direction ==
                     SparseHierarchyHistoryDirection::Undo ? -1 :
             hierarchy_preflight.expected_direction ==
                     SparseHierarchyHistoryDirection::Redo ? 1 : 0) : 2;
        GpuPaintStoreHistoryResult history_result;
        if (hierarchy_authority_requested) {
            // The structural Store candidate, its exact compatibility
            // materialization, the loaded Model annotation and the project
            // registry were all validated above against the same immutable
            // revision/identity. That is a stronger current-value proof than
            // the legacy projection assembled from TriangleSelector cells.
            //
            // In particular, an adaptive hierarchy may contain a mixed source
            // facet whose exact compatibility selector carries different cell
            // values from the coordinator's historical coarse projection.
            // Asking
            // reconcile_direction(..., 0) to compare those two lossy explicit
            // encodings rejects with target_state_mismatch even though the
            // canonical hierarchy and persisted annotation are identical. On
            // tool re-entry that false rejection destroyed transient resources
            // and eventually demoted valid GPU authority to Legacy.
            //
            // Rebuild the projection Store from the exact compatibility value
            // proven above. A no-op admission is insufficient: the prior
            // projection and the loaded selector may share a revision while
            // representing adaptive mixed facets with different explicit
            // states. The next stroke would then apply a new-value journal to
            // an old-value baseline and fail its final logical-hash gate.
            history_result =
                m_gpu_paint_commit_coordinator.rebase_authority_projection(
                    static_cast<int>(mesh_index), target,
                    selected_hierarchy_candidate->revision,
                    explicit_direction);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_store_history_authority_projection"
                    << " mesh_idx=" << mesh_index
                    << " result="
                    << ((history_result.applied ||
                         history_result.already_current) ? "accepted" :
                                                           "rejected")
                    << " source=canonical_hierarchy_annotation_proof"
                    << " direction="
                    << sparse_hierarchy_history_direction_name(
                           hierarchy_preflight.expected_direction)
                    << " projection_rebased="
                    << PaintProfiling::bool_flag(
                           history_result.projection_rebased)
                    << " commit_revision="
                    << history_result.published_revision.commit_revision
                    << " logical_hash=" << history_result.logical_hash
                    << " legacy_projection_hash_compare=0"
                    << " incompatible_projection_history_retired="
                    << PaintProfiling::bool_flag(
                           history_result.projection_rebased)
                    << " authority_retained=1";
            });
        } else {
            history_result = explicit_direction == 2 ?
                m_gpu_paint_commit_coordinator.reconcile(
                    static_cast<int>(mesh_index), target) :
                m_gpu_paint_commit_coordinator.reconcile_direction(
                    static_cast<int>(mesh_index), target,
                    explicit_direction);
        }
        if (!history_result.applied && !history_result.already_current) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_store_history_reconcile"
                    << " mesh_idx=" << mesh_index
                    << " result=rejected"
                    << " error="
                    << gpu_paint_store_history_error_name(
                           history_result.error)
                    << " stroke_id=" << history_result.stroke_seq
                    << " logical_hash=" << history_result.logical_hash
                    << " commit_revision="
                    << history_result.published_revision.commit_revision
                    << " undo_depth=" << history_result.undo_depth
                    << " redo_depth=" << history_result.redo_depth;
            });
            return false;
        }

        bool hierarchy_store_synchronized = false;
        bool hierarchy_compatibility_synchronized =
            !hierarchy_authority_requested;
        bool hierarchy_project_registry_synchronized =
            !hierarchy_authority_requested;
        if (hierarchy_history_requested && hierarchy_preflight.armed) {
            const SparseHierarchyHistoryDirection direction =
                hierarchy_preflight.expected_direction;
            SparseHierarchyHistoryPreflight::Candidate* candidate =
                selected_hierarchy_candidate;
            hierarchy_store_synchronized =
                hierarchy_owner.initialized && candidate != nullptr &&
                sparse_hierarchy_history_result_matches_candidate(
                    hierarchy_preflight, history_result, direction);
            const SurfacePaintSparseStructuralStoreStatus structural_status =
                candidate != nullptr ? candidate->status :
                    SurfacePaintSparseStructuralStoreStatus::InvalidInput;
            if (hierarchy_store_synchronized) {
                // All allocating replay, identity validation, target
                // projection, and Shadow copying happened before legacy
                // reconcile. Structural publication is now one noexcept Store
                // swap; the already-built W1 value then refreshes only derived
                // Shadow metadata while renderer qualification stays empty.
                if (canonical_store_owner_first_prepared &&
                    canonical_store_shadow_owner != nullptr) {
                    GpuPaintCanonicalStoreShadowReport apply_report;
                    (void)canonical_store_shadow_owner->
                        commit_history_transition(
                            canonical_store_history_preflight,
                            apply_report);
                    // This shadow pointer/cursor swap is deliberately ordered
                    // before the already-validated no-throw structural Store
                    // swap below. Failure is diagnostic-only and never blocks
                    // the authoritative CPU Undo/Redo transaction.
                    gpu_paint_log_canonical_store_shadow(
                        "history_owner_first_apply",
                        canonical_store_target_revision, apply_report);
                }
                publish_sparse_hierarchy_history_store_candidate(
                    m_gpu_paint_stroke_resources[mesh_index], *candidate,
                    direction);
                if (hierarchy_authority_requested) {
                    // History switched the canonical Store revision. Retire
                    // any project-owned producer for the preceding revision
                    // before installing this exact compatibility/registry
                    // tuple; a late callback must not consume worker time or
                    // attempt publication against the new history cursor.
                    Model* history_model = history_object->get_model();
                    if (history_model != nullptr &&
                        compatibility_preflight.mesh_hash != 0u) {
                        GpuPaintAuthorityModelVolumeKey compatibility_key;
                        compatibility_key.annotation_target = gpu_paint_annotation_target();
                        compatibility_key.project_identity =
                            history_model->id().id;
                        compatibility_key.object_id = history_object->id().id;
                        compatibility_key.volume_id = volume->id().id;
                        compatibility_key.mesh_hash =
                            compatibility_preflight.mesh_hash;
                        gpu_paint_invalidate_project_compatibility(
                            compatibility_key);
                    }
                    // Compatibility PublishedRecord construction and registry
                    // claim/publish ran on private values before legacy
                    // reconcile. Owner, registry, and obsolete-pending
                    // publication now consist only of no-throw operations.
                    publish_sparse_hierarchy_history_compatibility(
                        m_gpu_paint_stroke_resources[mesh_index],
                        compatibility_preflight);
                    GpuPaintStrokeMeshResources& synchronized_stroke =
                        m_gpu_paint_stroke_resources[mesh_index];
                    synchronized_stroke.authority_annotation_token_valid = true;
                    synchronized_stroke.authority_annotation_token =
                        compatibility_preflight.annotation_token;
                    synchronized_stroke.authority_annotation_token_volume_id =
                        volume->id().id;
                    synchronized_stroke
                        .authority_annotation_token_commit_revision =
                        candidate->revision.commit_revision;
                    synchronized_stroke.model_annotation_timestamp =
                        gpu_paint_target_annotation(*volume).timestamp();
                    reset_sparse_hierarchy_history_materialization(
                        synchronized_stroke);
                    hierarchy_compatibility_synchronized = true;
                    hierarchy_project_registry_synchronized = true;
                }
                synchronize_sparse_hierarchy_history_shadow(
                    m_gpu_paint_stroke_resources[mesh_index], *candidate);
            }

            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_sparse_hierarchy_history_apply"
                    << " mesh_idx=" << mesh_index
                    << " result="
                    << (hierarchy_store_synchronized ?
                            "atomic_swapped" :
                            "invariant_violation_after_legacy_publish")
                    << " direction="
                    << sparse_hierarchy_history_direction_name(direction)
                    << " expected_direction="
                    << sparse_hierarchy_history_direction_name(
                           hierarchy_preflight.expected_direction)
                    << " structural_status="
                    << surface_paint_sparse_structural_store_status_name(
                           structural_status)
                    << " explicit_commit_revision="
                    << history_result.published_revision.commit_revision
                    << " structural_commit_revision="
                    << (hierarchy_owner.initialized ?
                            hierarchy_owner.store.revision().commit_revision :
                            0u)
                    << " explicit_undo_depth=" << history_result.undo_depth
                    << " explicit_redo_depth=" << history_result.redo_depth
                    << " structural_undo_depth="
                    << (hierarchy_owner.initialized ?
                            hierarchy_owner.store.undo_depth() : 0u)
                    << " structural_redo_depth="
                    << (hierarchy_owner.initialized ?
                            hierarchy_owner.store.redo_depth() : 0u)
                    << " shadow_commit_revision="
                    << m_gpu_paint_stroke_resources[mesh_index]
                           .authority_baseline_commit_revision
                    << " shadow_logical_hash="
                    << m_gpu_paint_stroke_resources[mesh_index]
                           .authority_baseline_logical_hash
                    << " compatibility_synchronized="
                    << PaintProfiling::bool_flag(
                           hierarchy_compatibility_synchronized)
                    << " project_registry_synchronized="
                    << PaintProfiling::bool_flag(
                           hierarchy_project_registry_synchronized)
                    << " registry_no_fail_swap="
                    << PaintProfiling::bool_flag(
                           hierarchy_project_registry_synchronized)
                    << " legacy_authority_published=1";
            });
            if (!hierarchy_store_synchronized ||
                !hierarchy_compatibility_synchronized ||
                !hierarchy_project_registry_synchronized)
                return false;
            if (hierarchy_authority_requested &&
                application_transition_targets_volume &&
                !application_transition_already_published &&
                hierarchy_preflight.expected_direction ==
                    application_history_direction) {
                // This volume has crossed all three no-throw publication
                // boundaries. A later sibling may still defer, so record the
                // exact application transition before leaving this iteration.
                // On retry this volume is restricted to Current and cannot
                // consume a second equal-token/force-noop history entry.
                m_gpu_paint_history_reconcile_progress.valid = true;
                m_gpu_paint_history_reconcile_progress
                    .observed_snapshot_time = observed_history_snapshot_time;
                m_gpu_paint_history_reconcile_progress.direction =
                    application_history_direction_code;
                m_gpu_paint_history_reconcile_progress.project_identity =
                    history_project_identity;
                m_gpu_paint_history_reconcile_progress.object_id =
                    history_object_id;
                m_gpu_paint_history_reconcile_progress.volume_id =
                    volume->id().id;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_hierarchy_history_progress"
                        << " result=directed_volume_published"
                        << " snapshot_time="
                        << observed_history_snapshot_time
                        << " direction="
                        << static_cast<int>(application_history_direction_code)
                        << " volume_id=" << volume->id().id;
                });
            }
        }

        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_store_history_reconcile"
                << " mesh_idx=" << mesh_index
                << " result=" << (history_result.applied ? "applied" :
                                    "already_current")
                << " error="
                << gpu_paint_store_history_error_name(history_result.error)
                << " stroke_id=" << history_result.stroke_seq
                << " logical_hash=" << history_result.logical_hash
                << " commit_revision="
                << history_result.published_revision.commit_revision
                << " undo_depth=" << history_result.undo_depth
                << " redo_depth=" << history_result.redo_depth;
        });

        mesh_state->commit_revision = history_result.published_revision.commit_revision;
        update_gpu_paint_mesh_state(static_cast<int>(mesh_index), *mesh_state);
        sync_gpu_paint_state_full(static_cast<int>(mesh_index));
        if (hierarchy_preview_requested && hierarchy_store_synchronized) {
            // Undo/Redo invalidated the older READY tuple before reconcile.
            // Restaging is best-effort derived work: failure leaves renderer
            // qualification empty and the complete mesh uses Legacy display.
            m_gpu_paint_stroke_pipeline->stage_persistent_hierarchy_preview(
                *render_mesh, m_gpu_paint_stroke_resources[mesh_index],
                history_result.published_revision.commit_revision);
        }
    }

    // Phase-1 working buffers may still contain the pre-navigation committed
    // labels. Recreate only those transient buffers after phase-0 publication.
    // All persistent CPU hierarchy state currently resides beside those GL
    // buffers, so move Store history, its synchronized Shadow, and the W4
    // compatibility owner across the rebuild as one mesh-indexed bundle.
    struct RetainedHierarchyState {
        explicit RetainedHierarchyState(GpuPaintStrokeMeshResources& mesh)
            : shadow(std::move(mesh.authority_baseline))
            , shadow_initialized(mesh.authority_baseline_initialized)
            , shadow_mesh_revision(mesh.authority_baseline_mesh_revision)
            , shadow_domain_revision(mesh.authority_baseline_domain_revision)
            , shadow_commit_revision(mesh.authority_baseline_commit_revision)
            , shadow_logical_hash(mesh.authority_baseline_logical_hash)
             , store(std::move(mesh.sparse_hierarchy_store))
             , compatibility(std::move(mesh.hierarchy_compatibility))
             , compatibility_prewarm(
                   std::move(mesh.hierarchy_compatibility_prewarm))
             , compatibility_materialization(
                   std::move(mesh.hierarchy_compatibility_materialization))
             , compatibility_history_materialization(
                   std::move(
                       mesh.hierarchy_compatibility_history_materialization))
             , compatibility_history_store(
                   std::move(mesh.hierarchy_compatibility_history_store))
             , compatibility_history_annotation_timestamp(
                   mesh.hierarchy_compatibility_history_annotation_timestamp)
             , compatibility_history_annotation_token(
                   mesh.hierarchy_compatibility_history_annotation_token)
             , compatibility_history_next_position(
                   mesh.hierarchy_compatibility_history_next_position)
             , compatibility_history_inflight_position(
                   mesh.hierarchy_compatibility_history_inflight_position)
             , compatibility_history_budget_retry_used(
                   mesh.hierarchy_compatibility_history_budget_retry_used)
             , compatibility_pending(
                   std::move(mesh.hierarchy_compatibility_pending))
             , compatibility_auto_publish_suppressed(
                   mesh.hierarchy_compatibility_auto_publish_suppressed)
             , compatibility_exact_autostart_pending(
                   mesh.hierarchy_compatibility_exact_autostart_pending)
        {}

        RetainedHierarchyState(RetainedHierarchyState&&) = default;
        RetainedHierarchyState& operator=(RetainedHierarchyState&&) = default;
        RetainedHierarchyState(const RetainedHierarchyState&) = delete;
        RetainedHierarchyState& operator=(const RetainedHierarchyState&) =
            delete;
        ~RetainedHierarchyState()
        {
            // On a successful rebuild the task has already moved into the new
            // resource and this is a no-op. If rebuild fails or mesh counts
            // diverge, cancel the orphaned generation before dropping its
             // handle; the detached worker still retires on its shared lane.
             compatibility_prewarm.reset();
             compatibility_materialization.reset();
             compatibility_history_materialization.reset();
        }

        SurfacePaintSparseHierarchy shadow;
        bool shadow_initialized = false;
        uint64_t shadow_mesh_revision = 0u;
        uint64_t shadow_domain_revision = 0u;
        uint64_t shadow_commit_revision = 0u;
        uint64_t shadow_logical_hash = 0u;
         GpuPaintSparseHierarchyStoreOwner store;
         GpuPaintHierarchyCompatibilityOwner compatibility;
         GpuPaintHierarchyCompatibilityPrewarmTask compatibility_prewarm;
         GpuPaintHierarchyCompatibilityMaterializationTask
             compatibility_materialization;
         GpuPaintHierarchyCompatibilityMaterializationTask
             compatibility_history_materialization;
         std::unique_ptr<GpuPaintSparseHierarchyStoreOwner>
             compatibility_history_store;
         uint64_t compatibility_history_annotation_timestamp = 0u;
         uint64_t compatibility_history_annotation_token = 0u;
         uint8_t compatibility_history_next_position = 0u;
         uint8_t compatibility_history_inflight_position =
             kSparseHierarchyHistoryInvalidPosition;
         bool compatibility_history_budget_retry_used = false;
         std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate>
             compatibility_pending;
         bool compatibility_auto_publish_suppressed = false;
         bool compatibility_exact_autostart_pending = false;
    };
    std::vector<RetainedHierarchyState> retained_hierarchy_states;
    if (hierarchy_history_requested) {
        retained_hierarchy_states.reserve(
            m_gpu_paint_stroke_resources.size());
        for (GpuPaintStrokeMeshResources& mesh :
             m_gpu_paint_stroke_resources)
            retained_hierarchy_states.emplace_back(mesh);
    }
    // Suppress stroke rebuild's opportunistic replacement prewarm while the exact
    // same-mesh topology task is temporarily held outside the resource vector.
    // It is moved back below; starting another queued task here would only do
    // the same whole-model topology work serially after the retained one.
    m_gpu_paint_history_reconcile_retry_pending =
        hierarchy_history_requested;
    release_gpu_paint_stroke_resources();
    rebuild_gpu_paint_stroke_resources(
        undo_redo_serialization ||
        application_history_direction != SparseHierarchyHistoryDirection::None);
    if (hierarchy_history_requested &&
        retained_hierarchy_states.size() ==
            m_gpu_paint_stroke_resources.size()) {
        for (size_t mesh_index = 0u;
             mesh_index < retained_hierarchy_states.size(); ++mesh_index) {
            RetainedHierarchyState& retained =
                retained_hierarchy_states[mesh_index];
            GpuPaintStrokeMeshResources& rebuilt =
                m_gpu_paint_stroke_resources[mesh_index];
            rebuilt.authority_baseline = std::move(retained.shadow);
            rebuilt.authority_baseline_initialized =
                retained.shadow_initialized;
            rebuilt.authority_baseline_mesh_revision =
                retained.shadow_mesh_revision;
            rebuilt.authority_baseline_domain_revision =
                retained.shadow_domain_revision;
            rebuilt.authority_baseline_commit_revision =
                retained.shadow_commit_revision;
            rebuilt.authority_baseline_logical_hash =
                retained.shadow_logical_hash;
            rebuilt.sparse_hierarchy_store = std::move(retained.store);
             rebuilt.hierarchy_compatibility =
                 std::move(retained.compatibility);
             rebuilt.hierarchy_compatibility_prewarm =
                 std::move(retained.compatibility_prewarm);
             rebuilt.hierarchy_compatibility_materialization =
                 std::move(retained.compatibility_materialization);
             rebuilt.hierarchy_compatibility_history_materialization =
                 std::move(retained.compatibility_history_materialization);
             rebuilt.hierarchy_compatibility_history_store =
                 std::move(retained.compatibility_history_store);
             rebuilt.hierarchy_compatibility_history_annotation_timestamp =
                 retained.compatibility_history_annotation_timestamp;
             rebuilt.hierarchy_compatibility_history_annotation_token =
                 retained.compatibility_history_annotation_token;
             rebuilt.hierarchy_compatibility_history_next_position =
                 retained.compatibility_history_next_position;
             rebuilt.hierarchy_compatibility_history_inflight_position =
                 retained.compatibility_history_inflight_position;
             rebuilt.hierarchy_compatibility_history_budget_retry_used =
                 retained.compatibility_history_budget_retry_used;
             rebuilt.hierarchy_compatibility_pending =
                 std::move(retained.compatibility_pending);
             rebuilt.hierarchy_compatibility_auto_publish_suppressed =
                 retained.compatibility_auto_publish_suppressed;
             rebuilt.hierarchy_compatibility_exact_autostart_pending =
                 retained.compatibility_exact_autostart_pending;
        }
    } else if (hierarchy_history_requested) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_sparse_hierarchy_history_retain"
                << " result=invalidated"
                << " retained_mesh_count="
                << retained_hierarchy_states.size()
                << " rebuilt_mesh_count="
                << m_gpu_paint_stroke_resources.size()
                << " reason=phase1_mesh_count_changed"
                << " legacy_authority_unchanged=1";
        });
    }
    m_gpu_paint_history_reconcile_retry_pending = false;
    m_gpu_paint_history_reconcile_progress = {};
    m_gpu_paint_history_snapshot_time = observed_history_snapshot_time;
    m_gpu_paint_history_snapshot_time_valid =
        wxGetApp().plater() != nullptr;
    return true;
}



bool GLGizmoPainterBase::can_reconcile_gpu_paint_history() const
{
    if (m_gpu_paint_resources == nullptr || m_cpu_facet_state_mirror == nullptr ||
        m_gpu_paint_stroke_pipeline == nullptr || m_gpu_paint_stroke_resources.empty())
        return false;

    const ModelObject* object = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const std::vector<const ModelVolume*> volumes = history_model_part_volumes(object);
    if (volumes.size() != m_gpu_paint_history_volume_ids.size() ||
        volumes.size() != m_gpu_paint_history_mesh_signatures.size() ||
        volumes.size() != m_triangle_selectors.size() ||
        volumes.size() != m_gpu_paint_stroke_resources.size())
        return false;

    bool has_store = false;
    for (size_t mesh_index = 0u; mesh_index < volumes.size(); ++mesh_index) {
        const GpuPaintMeshResources* mesh = m_gpu_paint_resources->mesh(static_cast<int>(mesh_index));
        const GpuPaintStrokeMeshResources& stroke =
            m_gpu_paint_stroke_resources[mesh_index];
        const bool shared_mesh_identity_exact =
            stroke.authority_mesh_hash_valid &&
            stroke.authority_mesh_identity != nullptr &&
            stroke.authority_mesh_identity.get() ==
                volumes[mesh_index]->mesh_ptr().get() &&
            stroke.authority_mesh_hash_volume_id == volumes[mesh_index]->id().id &&
            stroke.authority_mesh_hash_mesh_revision == stroke.mesh_revision &&
            stroke.authority_mesh_hash ==
                m_gpu_paint_history_mesh_signatures[mesh_index];
        const bool mesh_geometry_matches = shared_mesh_identity_exact ||
            history_mesh_signature(volumes[mesh_index]->mesh()) ==
                m_gpu_paint_history_mesh_signatures[mesh_index];
        if (mesh == nullptr || m_triangle_selectors[mesh_index] == nullptr ||
            volumes[mesh_index]->id().id != m_gpu_paint_history_volume_ids[mesh_index] ||
            !mesh_geometry_matches ||
            mesh->source_facet_count != volumes[mesh_index]->mesh().facets_count())
            return false;
        has_store = has_store || m_gpu_paint_commit_coordinator.has_mesh(static_cast<int>(mesh_index));
    }
    return has_store;
}

bool GLGizmoPainterBase::
defer_gpu_paint_model_reload_for_exact_authority()
{
    if (!gpu_paint_hierarchy_authority_enabled(gpu_paint_requested_hierarchy_rollout_stage()) ||
        m_gpu_paint_stroke_session.active ||
        m_gpu_paint_resources == nullptr ||
        m_cpu_facet_state_mirror == nullptr ||
        m_gpu_paint_stroke_pipeline == nullptr ||
        m_gpu_paint_stroke_resources.empty() ||
        m_triangle_selectors.size() !=
            m_gpu_paint_stroke_resources.size())
        return false;

    ModelObject* object =
        m_c != nullptr && m_c->selection_info() != nullptr ?
            m_c->selection_info()->model_object() : nullptr;
    if (object == nullptr)
        return false;

    size_t model_part_count = 0u;
    for (const ModelVolume* volume : object->volumes) {
        if (volume != nullptr && volume->is_model_part())
            ++model_part_count;
    }
    if (model_part_count != m_gpu_paint_stroke_resources.size())
        return false;

    bool saw_authority_value = false;
    size_t running_or_ready_count = 0u;
    size_t pending_candidate_count = 0u;
    size_t published_count = 0u;
    size_t legacy_volume_count = 0u;
    for (size_t mesh_index = 0u;
         mesh_index < m_gpu_paint_stroke_resources.size(); ++mesh_index) {
        GpuPaintStrokeMeshResources& stroke =
            m_gpu_paint_stroke_resources[mesh_index];
        ModelVolume* volume =
            history_model_part_volume(object, mesh_index);
        const GpuPaintMeshResources* render_mesh =
            m_gpu_paint_resources->mesh(static_cast<int>(mesh_index));

        // The fast gate belongs to the complete ModelObject notification, not
        // just to the volumes currently owned by the structural Store. Prove
        // the cheap geometry/order identity for every model-part volume before
        // considering its authority route. Otherwise an object containing one
        // Authority volume and one Legacy volume could hide a real edit or
        // reorder of the latter merely because the former remained exact.
        if (volume == nullptr || render_mesh == nullptr ||
            m_triangle_selectors[mesh_index] == nullptr ||
            !stroke.authority_mesh_hash_valid ||
            stroke.authority_mesh_hash == 0u ||
            stroke.authority_mesh_identity == nullptr ||
            stroke.authority_mesh_identity.get() !=
                volume->mesh_ptr().get() ||
            stroke.authority_mesh_hash_volume_id != volume->id().id ||
            stroke.authority_mesh_hash_mesh_revision !=
                stroke.mesh_revision ||
            stroke.source_facet_count != volume->mesh().facets_count())
            return false;

        const bool authority_owned =
            stroke.sparse_hierarchy_store.initialized ||
            stroke.hierarchy_compatibility
                .requires_compatibility_publication() ||
            stroke.hierarchy_compatibility_materialization.valid() ||
            stroke.hierarchy_compatibility_pending != nullptr;
        if (!authority_owned) {
            // A Legacy volume has no PublishedRecord against which the live
            // annotation can be checked in O(1). Phase-1 records the exact
            // annotation epoch installed in its selector, so only that exact
            // value may accompany an Authority-generated notification through
            // this fast path. Any external CPU edit fails closed and receives
            // the normal selector/model reload.
            if (stroke.model_annotation_timestamp == 0u ||
                stroke.model_annotation_timestamp !=
                    gpu_paint_target_annotation(*volume).timestamp())
                return false;
            ++legacy_volume_count;
            continue;
        }
        saw_authority_value = true;

        if (!m_gpu_paint_commit_coordinator.has_mesh(
                static_cast<int>(mesh_index)) ||
            !stroke.sparse_hierarchy_store.initialized)
            return false;

        const SurfacePaintSparseStructuralStore& store =
            stroke.sparse_hierarchy_store.store;
        const bool locally_published =
            stroke.hierarchy_compatibility.published_value_matches(
                volume->id().id, store.revision(), store.identity(),
                stroke.authority_mesh_hash,
                gpu_paint_target_annotation(*volume));
        if (locally_published ||
            sparse_hierarchy_value_matches_published_registry(
                stroke, store.revision(), store.identity(), *object,
                *volume, gpu_paint_target_annotation(*volume),
                gpu_paint_annotation_target())) {
            ++published_count;
            continue;
        }

        if (stroke.hierarchy_compatibility_pending != nullptr) {
            const GpuPaintHierarchyCompatibilityCandidate& pending =
                *stroke.hierarchy_compatibility_pending;
            const bool exact_pending = pending.ready() &&
                pending.volume_id() == volume->id().id &&
                pending.mesh_hash() == stroke.authority_mesh_hash &&
                pending.revision() == store.revision() &&
                pending.store_identity() == store.identity() &&
                pending.source_annotation_timestamp() != 0u &&
                pending.source_annotation_timestamp() ==
                    gpu_paint_target_annotation(*volume).timestamp();
            if (!exact_pending)
                return false;
            ++pending_candidate_count;
            continue;
        }

        GpuPaintHierarchyCompatibilityMaterializationSnapshot observation;
        const GpuPaintHierarchyCompatibilityPrewarmStatus task_status =
            gpu_paint_poll_hierarchy_compatibility_materialization(
                stroke.hierarchy_compatibility_materialization,
                observation);
        const bool exact_in_flight =
            (task_status ==
                 GpuPaintHierarchyCompatibilityPrewarmStatus::Running ||
             task_status ==
                 GpuPaintHierarchyCompatibilityPrewarmStatus::Ready) &&
            stroke.hierarchy_compatibility
                .requires_compatibility_publication() &&
            observation.volume_id == volume->id().id &&
            observation.mesh_hash == stroke.authority_mesh_hash &&
            observation.revision == store.revision() &&
            observation.store_identity == store.identity() &&
            observation.source_annotation_timestamp != 0u &&
            observation.source_annotation_timestamp ==
                gpu_paint_target_annotation(*volume).timestamp();
        if (!exact_in_flight)
            return false;
        ++running_or_ready_count;
    }

    if (!saw_authority_value)
        return false;

    // update_from_model_object() normally rebuilds every selector. The exact
    // Authority tuple above proves that this notification cannot change any
    // paint value, so retain existing selectors and only refresh their cheap
    // chunk-tree binding.
    for (size_t mesh_index = 0u;
         mesh_index < m_triangle_selectors.size(); ++mesh_index) {
        if (m_triangle_selectors[mesh_index] == nullptr)
            continue;
        if (const MeshChunkTree* tree =
                paint_chunk_tree(static_cast<int>(mesh_index)))
            m_triangle_selectors[mesh_index]->set_paint_chunk_tree(tree);
    }
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_hierarchy_history_preupdate"
            << " result=deferred"
            << " reason=exact_authority_value_unchanged"
            << " authority_volume_count="
            << (running_or_ready_count + pending_candidate_count +
                published_count)
            << " running_or_ready_count=" << running_or_ready_count
            << " pending_candidate_count=" << pending_candidate_count
            << " published_count=" << published_count
            << " legacy_volume_count=" << legacy_volume_count
            << " selector_rebuild=0 gui_materialization=0";
    });
    return true;
}



bool sparse_hierarchy_compatibility_usage_exceeds_budget(
    const SurfacePaintCompatibilityMemoryUsage& required,
    const SurfacePaintCompatibilityBudget& budget) noexcept
{
    return required.materialized_facets > budget.max_materialized_facets ||
        required.nodes > budget.max_nodes ||
        required.leaves > budget.max_leaves ||
        required.leaf_edges > budget.max_leaf_edges ||
        required.stitch_pairs > budget.max_stitch_pairs ||
        required.selector_nibbles > budget.max_selector_nibbles ||
        required.total_accounted_bytes > budget.max_accounted_bytes;
}

SparseHierarchyHistoryDirection sparse_hierarchy_history_direction(
    GpuPaintAuthorityCompatibilityHistoryPosition position)
{
    switch (position) {
    case GpuPaintAuthorityCompatibilityHistoryPosition::Current:
        return SparseHierarchyHistoryDirection::None;
    case GpuPaintAuthorityCompatibilityHistoryPosition::Undo:
        return SparseHierarchyHistoryDirection::Undo;
    case GpuPaintAuthorityCompatibilityHistoryPosition::Redo:
        return SparseHierarchyHistoryDirection::Redo;
    }
    return SparseHierarchyHistoryDirection::None;
}

const SurfacePaintSparseStructuralHistoryTarget*
sparse_hierarchy_history_probe_target(
    const SurfacePaintSparseStructuralHistoryProbe& probe,
    GpuPaintAuthorityCompatibilityHistoryPosition position)
{
    switch (position) {
    case GpuPaintAuthorityCompatibilityHistoryPosition::Current:
        return &probe.current;
    case GpuPaintAuthorityCompatibilityHistoryPosition::Undo:
        return &probe.undo;
    case GpuPaintAuthorityCompatibilityHistoryPosition::Redo:
        return &probe.redo;
    }
    return nullptr;
}

bool sparse_hierarchy_value_matches_published_registry(
    GpuPaintStrokeMeshResources& stroke_mesh,
    const SurfacePaintRevision& revision,
    const SurfacePaintSparseStructuralIdentity& identity,
    ModelObject& object,
    ModelVolume& volume,
    const Slic3r::FacetsAnnotation& annotation,
    SurfacePaintAnnotationTarget annotation_target,
    SurfacePaintAuthorityAdmissionToken* out_admission = nullptr)
{
    if (object.get_model() == nullptr ||
        volume.get_object() != &object ||
        !stroke_mesh.sparse_hierarchy_store.initialized ||
        !stroke_mesh.authority_mesh_hash_valid ||
        stroke_mesh.authority_mesh_hash == 0u ||
        stroke_mesh.authority_mesh_hash_volume_id != volume.id().id ||
        revision !=
            stroke_mesh.sparse_hierarchy_store.store.revision() ||
        identity !=
            stroke_mesh.sparse_hierarchy_store.store.identity())
        return false;

    const uint64_t annotation_timestamp =
        annotation.timestamp();
    uint64_t annotation_token = 0u;
    const bool cached_token_exact =
        stroke_mesh.authority_annotation_token_valid &&
        stroke_mesh.authority_annotation_token != 0u &&
        stroke_mesh.authority_annotation_token_volume_id == volume.id().id &&
        stroke_mesh.authority_annotation_token_commit_revision ==
            revision.commit_revision &&
        stroke_mesh.model_annotation_timestamp != 0u &&
        stroke_mesh.model_annotation_timestamp == annotation_timestamp;
    if (cached_token_exact) {
        annotation_token = stroke_mesh.authority_annotation_token;
    } else if (!gpu_paint_authority_annotation_token(
                   annotation.get_data(),
                   annotation_token) ||
               annotation_token == 0u) {
        return false;
    }

    GpuPaintAuthorityModelVolumeKey key;
    key.annotation_target = annotation_target;
    key.project_identity = object.get_model()->id().id;
    key.object_id = object.id().id;
    key.volume_id = volume.id().id;
    key.mesh_hash = stroke_mesh.authority_mesh_hash;

    GpuPaintAuthorityProjectRegistry& registry =
        gpu_paint_authority_project_registry(key.annotation_target);
    GpuPaintAuthorityProjectObservation observation;
    GpuPaintAuthorityProjectReport observation_report;
    if (registry.observe_volume(key, annotation_token, false, observation,
                                observation_report) !=
            GpuPaintAuthorityProjectStatus::Ready ||
        observation.authority.store_revision != revision ||
        observation.authority.store_identity != identity)
        return false;

    SurfacePaintAuthorityAdmissionToken admission;
    GpuPaintAuthorityProjectReport admission_report;
    if (registry.admit_volume(observation, admission, admission_report) !=
            GpuPaintAuthorityProjectStatus::Ready ||
        admission.volume_id != key.volume_id ||
        admission.mesh_hash != key.mesh_hash ||
        admission.store_revision != revision ||
        admission.store_identity != identity ||
        admission.annotation_token != annotation_token ||
        admission_report.published_barrier != admission.barrier ||
        admission_report.published_annotation_token != annotation_token)
        return false;

    // Admission tied the token to this exact Published Store. Updating these
    // scalar fields is safe even when the token had to be recovered after an
    // Off-state project worker published the annotation.
    stroke_mesh.authority_annotation_token_valid = true;
    stroke_mesh.authority_annotation_token = annotation_token;
    stroke_mesh.authority_annotation_token_volume_id = key.volume_id;
    stroke_mesh.authority_annotation_token_commit_revision =
        revision.commit_revision;
    stroke_mesh.model_annotation_timestamp = annotation_timestamp;
    if (out_admission != nullptr)
        *out_admission = admission;
    return true;
}

SparseHierarchyHistoryPreflight preflight_sparse_hierarchy_history_current(
    const GpuPaintSparseHierarchyStoreOwner& owner,
    const GpuPaintStoreDomainState& target)
{
    SparseHierarchyHistoryPreflight preflight;
    if (!owner.initialized ||
        owner.bridge_version != kGpuPaintSparseHierarchyStoreBridgeVersion ||
        !sparse_hierarchy_revision_matches(owner.store.revision(),
                                           target.revision) ||
        owner.facet_count != target.facet_count)
        return preflight;

    preflight.undo_depth = owner.store.undo_depth();
    preflight.redo_depth = owner.store.redo_depth();
    preflight.undo.status = SurfacePaintSparseStructuralStoreStatus::NoUndo;
    preflight.redo.status = SurfacePaintSparseStructuralStoreStatus::NoRedo;
    preflight.candidates_ready = prepare_sparse_hierarchy_history_candidate(
        owner, SparseHierarchyHistoryDirection::None, preflight.current);
    return preflight;
}

bool select_sparse_hierarchy_history_explicit_target(
    const GpuPaintSparseHierarchyStoreOwner& owner,
    const GpuPaintStoreDomainState& target,
    SparseHierarchyHistoryPreflight& preflight)
{
    if (!preflight.current.ready)
        return false;
    preflight.current.matches_target =
        sparse_hierarchy_candidate_matches_target(preflight.current, target);
    if (preflight.current.matches_target) {
        preflight.expected_direction = SparseHierarchyHistoryDirection::None;
        preflight.armed = true;
        return true;
    }

    if (!prepare_sparse_hierarchy_history_adjacent_candidates(owner, preflight))
        return false;
    preflight.undo.matches_target =
        sparse_hierarchy_candidate_matches_target(preflight.undo, target);
    preflight.redo.matches_target =
        sparse_hierarchy_candidate_matches_target(preflight.redo, target);

    // Current was already ruled out. Match the explicit coordinator's
    // remaining deterministic priority: undo, then redo.
    if (preflight.undo.matches_target) {
        preflight.expected_direction = SparseHierarchyHistoryDirection::Undo;
    } else if (preflight.redo.matches_target) {
        preflight.expected_direction = SparseHierarchyHistoryDirection::Redo;
    } else {
        return false;
    }
    preflight.armed = true;
    return true;
}

SparseHierarchyHistoryPreflight::Candidate* sparse_hierarchy_history_candidate(
    SparseHierarchyHistoryPreflight& preflight,
    SparseHierarchyHistoryDirection direction)
{
    switch (direction) {
    case SparseHierarchyHistoryDirection::None: return &preflight.current;
    case SparseHierarchyHistoryDirection::Undo: return &preflight.undo;
    case SparseHierarchyHistoryDirection::Redo: return &preflight.redo;
    }
    return nullptr;
}

bool sparse_hierarchy_history_result_matches_candidate(
    const SparseHierarchyHistoryPreflight& preflight,
    const GpuPaintStoreHistoryResult& explicit_result,
    SparseHierarchyHistoryDirection direction)
{
    if (!preflight.armed)
        return false;
    const SparseHierarchyHistoryPreflight::Candidate* candidate = nullptr;
    switch (direction) {
    case SparseHierarchyHistoryDirection::None: candidate = &preflight.current; break;
    case SparseHierarchyHistoryDirection::Undo: candidate = &preflight.undo; break;
    case SparseHierarchyHistoryDirection::Redo: candidate = &preflight.redo; break;
    }
    if (candidate == nullptr || !candidate->ready ||
        !candidate->matches_target ||
        direction != preflight.expected_direction)
        return false;
    const bool result_kind_matches =
        direction == SparseHierarchyHistoryDirection::None ?
            (explicit_result.already_current && !explicit_result.applied) :
            (explicit_result.applied && !explicit_result.already_current);
    // The two Stores may have different retained history horizons when the
    // hierarchy rollout was enabled after legacy commits already existed, so
    // their absolute undo/redo depths are deliberately not compared. Both
    // direction selectors observed the same complete target using the same
    // current/undo/redo priority before legacy publication.
    return result_kind_matches &&
           explicit_result.error == GpuPaintStoreHistoryError::None &&
           sparse_hierarchy_revision_matches(
               candidate->revision, explicit_result.published_revision);
}

bool preflight_sparse_hierarchy_history_receipt(
    GpuPaintHierarchyRolloutStage hierarchy_stage,
    GpuPaintStrokeMeshResources& stroke,
    const SparseHierarchyHistoryPreflight::Candidate& hierarchy_candidate,
    SparseHierarchyHistoryDirection direction,
    const GpuPaintAuthorityModelVolumeKey& key,
    const GpuPaintAuthorityCompatibilityReceipt& project_receipt,
    uint64_t annotation_token, ModelObject& object, ModelVolume& volume,
    const Slic3r::FacetsAnnotation& live_annotation,
    SparseHierarchyCompatibilityHistoryPreflight& out_preflight)
{
    SparseHierarchyCompatibilityHistoryPreflight preflight;
    preflight.replaced_pending_candidate =
        stroke.hierarchy_compatibility_pending != nullptr;
    preflight.mesh_hash = key.mesh_hash;
    preflight.annotation_token = annotation_token;
    preflight.revision = hierarchy_candidate.revision;
    preflight.identity = hierarchy_candidate.identity;
    preflight.registry_receipt_reused = true;

    try {
        Model* model = object.get_model();
        GpuPaintAuthorityProjectRegistry& registry =
            gpu_paint_authority_project_registry(key.annotation_target);
        if (model == nullptr || volume.get_object() != &object ||
            !registry.on_owner_thread() ||
            registry.project_identity() != model->id().id ||
            !hierarchy_candidate.ready ||
            project_receipt.store_identity != hierarchy_candidate.identity ||
            project_receipt.annotation_token != annotation_token)
            return false;
        preflight.live_registry = &registry;

        if (direction == SparseHierarchyHistoryDirection::None &&
            stroke.hierarchy_compatibility.published_value_matches(
                key.volume_id, hierarchy_candidate.revision,
                hierarchy_candidate.identity, key.mesh_hash,
                live_annotation)) {
            const SurfacePaintCompatibilityBarrierToken* live_barrier =
                stroke.hierarchy_compatibility.published_barrier_token();
            if (live_barrier == nullptr)
                return false;
            preflight.already_published = true;
            preflight.selector_matches_loaded_annotation = true;
            preflight.barrier = *live_barrier;
            preflight.prepare_status =
                GpuPaintHierarchyCompatibilityStatus::Published;
            preflight.require_status =
                GpuPaintHierarchyCompatibilityStatus::Published;
            preflight.private_publish_status =
                GpuPaintHierarchyCompatibilityStatus::Published;
            preflight.reset_status = GpuPaintAuthorityProjectStatus::NoChange;
            preflight.claim_status = GpuPaintAuthorityProjectStatus::NoChange;
            preflight.registry_publish_status =
                GpuPaintAuthorityProjectStatus::NoChange;
            preflight.armed = true;
            out_preflight = std::move(preflight);
            return true;
        }

        preflight.private_registry =
            std::make_unique<GpuPaintAuthorityProjectRegistry>(registry);
        GpuPaintAuthorityCompatibilityReceipt receipt = project_receipt;
        if (direction != SparseHierarchyHistoryDirection::None) {
            GpuPaintAuthorityCompatibilityHistoryReuse reuse;
            GpuPaintAuthorityProjectReport registry_report;
            preflight.registry_publish_status =
                preflight.private_registry->advance_compatibility_history(
                    key, sparse_hierarchy_registry_history_position(direction),
                    hierarchy_candidate.private_owner, annotation_token, reuse,
                    registry_report);
            if (!gpu_paint_authority_project_mutation_succeeded(
                    preflight.registry_publish_status))
                return false;
            receipt = std::move(reuse.receipt);
            preflight.barrier = reuse.rebased_barrier;
        } else {
            preflight.registry_publish_status =
                GpuPaintAuthorityProjectStatus::NoChange;
        }

        GpuPaintHierarchyCompatibilityHistoryReceipt bridge_receipt;
        if (!make_hierarchy_compatibility_bridge_receipt(
                key, receipt, bridge_receipt))
            return false;
        preflight.private_owner = stroke.hierarchy_compatibility;
        preflight.require_status =
            gpu_paint_require_hierarchy_compatibility_publication(
                preflight.private_owner, hierarchy_stage);
        if (preflight.require_status !=
                GpuPaintHierarchyCompatibilityStatus::StoreUnpublished)
            return false;

        const GpuPaintHierarchyCompatibilityHistoryAdoptionRequest request =
            make_hierarchy_compatibility_history_adoption_request(
                hierarchy_stage, stroke, hierarchy_candidate, volume,
                live_annotation,
                key.mesh_hash, annotation_token);
        GpuPaintHierarchyCompatibilityReport report;
        preflight.private_publish_status =
            gpu_paint_adopt_hierarchy_compatibility_history_receipt(
                preflight.private_owner, hierarchy_candidate.private_owner.store,
                volume.mesh(), live_annotation, request,
                bridge_receipt, report);
        const SurfacePaintCompatibilityBarrierToken* adopted_barrier =
            preflight.private_owner.published_barrier_token();
        if (preflight.private_publish_status !=
                GpuPaintHierarchyCompatibilityStatus::Published ||
            adopted_barrier == nullptr ||
            !preflight.private_owner.published_value_matches(
                key.volume_id, hierarchy_candidate.revision,
                hierarchy_candidate.identity, key.mesh_hash,
                live_annotation))
            return false;
        if (direction == SparseHierarchyHistoryDirection::None)
            preflight.barrier = *adopted_barrier;
        else if (*adopted_barrier != preflight.barrier)
            return false;

        preflight.selector_matches_loaded_annotation = true;
        preflight.prepare_status =
            GpuPaintHierarchyCompatibilityStatus::Prepared;
        preflight.reset_status = GpuPaintAuthorityProjectStatus::NoChange;
        preflight.claim_status = GpuPaintAuthorityProjectStatus::NoChange;
        preflight.armed = true;
        out_preflight = std::move(preflight);
        return true;
    } catch (...) {
        return false;
    }
}

bool preflight_sparse_hierarchy_history_materialized_candidate(
    GpuPaintHierarchyRolloutStage hierarchy_stage,
    GpuPaintStrokeMeshResources& stroke,
    const SparseHierarchyHistoryPreflight::Candidate& hierarchy_candidate,
    const GpuPaintAuthorityModelVolumeKey& key, uint64_t annotation_token,
    uint64_t background_total_us,
    GpuPaintHierarchyCompatibilityCandidate& materialized,
    ModelObject& object, ModelVolume& volume,
    SparseHierarchyCompatibilityHistoryPreflight& out_preflight)
{
    SparseHierarchyCompatibilityHistoryPreflight preflight;
    preflight.replaced_pending_candidate =
        stroke.hierarchy_compatibility_pending != nullptr;
    preflight.mesh_hash = key.mesh_hash;
    preflight.annotation_token = annotation_token;
    preflight.revision = hierarchy_candidate.revision;
    preflight.identity = hierarchy_candidate.identity;
    preflight.detached_candidate_adopted = true;
    preflight.background_total_us = background_total_us;

    try {
        Model* model = object.get_model();
        Slic3r::FacetsAnnotation& annotation =
            volume.surface_paint_annotation(key.annotation_target);
        GpuPaintAuthorityProjectRegistry& registry =
            gpu_paint_authority_project_registry(key.annotation_target);
        if (model == nullptr || volume.get_object() != &object ||
            !registry.on_owner_thread() ||
            registry.project_identity() != model->id().id ||
            !hierarchy_candidate.ready || !materialized.ready() ||
            materialized.volume_id() != key.volume_id ||
            materialized.mesh_hash() != key.mesh_hash ||
            materialized.revision() != hierarchy_candidate.revision ||
            materialized.store_identity() != hierarchy_candidate.identity ||
            materialized.annotation_token() != annotation_token)
            return false;
        preflight.selector_matches_loaded_annotation = true;
        preflight.live_registry = &registry;

        GpuPaintHierarchyCompatibilityHistoryReceipt bridge_receipt;
        GpuPaintAuthorityCompatibilityReceipt project_receipt;
        if (!gpu_paint_capture_hierarchy_compatibility_history_receipt(
                materialized, bridge_receipt) ||
            !make_authority_compatibility_receipt(
                bridge_receipt, key,
                hierarchy_candidate.private_owner.facet_count,
                project_receipt))
            return false;

        preflight.private_registry =
            std::make_unique<GpuPaintAuthorityProjectRegistry>(registry);
        GpuPaintAuthorityProjectClaim claim;
        claim.key = key;
        claim.authority.volume_id = key.volume_id;
        claim.authority.mesh_hash = key.mesh_hash;
        claim.authority.store_revision = hierarchy_candidate.revision;
        claim.authority.store_identity = hierarchy_candidate.identity;
        GpuPaintAuthorityProjectReport registry_report;
        preflight.claim_status =
            preflight.private_registry->claim_canonical_store(
                claim, hierarchy_candidate.private_owner, registry_report);
        if (!gpu_paint_authority_project_mutation_succeeded(
                preflight.claim_status))
            return false;

        GpuPaintAuthorityProjectPublication publication;
        publication.key = key;
        publication.authority.claim = claim.authority;
        publication.authority.barrier = bridge_receipt.barrier;
        publication.authority.annotation_token = annotation_token;
        publication.compatibility_receipt = std::move(project_receipt);
        preflight.registry_publish_status =
            preflight.private_registry->publish(publication, registry_report);
        if (!gpu_paint_authority_project_mutation_succeeded(
                preflight.registry_publish_status))
            return false;

        preflight.private_owner = stroke.hierarchy_compatibility;
        preflight.require_status =
            gpu_paint_require_hierarchy_compatibility_publication(
                preflight.private_owner, hierarchy_stage);
        if (preflight.require_status !=
                GpuPaintHierarchyCompatibilityStatus::StoreUnpublished)
            return false;
        const GpuPaintHierarchyCompatibilityHistoryAdoptionRequest request =
            make_hierarchy_compatibility_history_adoption_request(
                hierarchy_stage, stroke, hierarchy_candidate, volume,
                annotation, key.mesh_hash, annotation_token);
        GpuPaintHierarchyCompatibilityReport report;
        preflight.private_publish_status =
            gpu_paint_adopt_hierarchy_compatibility_history_candidate(
                preflight.private_owner, materialized,
                hierarchy_candidate.private_owner.store, volume.mesh(),
                annotation, request, report);
        const SurfacePaintCompatibilityBarrierToken* adopted_barrier =
            preflight.private_owner.published_barrier_token();
        if (preflight.private_publish_status !=
                GpuPaintHierarchyCompatibilityStatus::Published ||
            adopted_barrier == nullptr ||
            *adopted_barrier != bridge_receipt.barrier ||
            !preflight.private_owner.published_value_matches(
                key.volume_id, hierarchy_candidate.revision,
                hierarchy_candidate.identity, key.mesh_hash,
                annotation))
            return false;

        preflight.barrier = *adopted_barrier;
        preflight.prepare_status =
            GpuPaintHierarchyCompatibilityStatus::Prepared;
        preflight.reset_status = GpuPaintAuthorityProjectStatus::NoChange;
        preflight.armed = true;
        out_preflight = std::move(preflight);
        return true;
    } catch (...) {
        return false;
    }
}

void publish_sparse_hierarchy_history_store_candidate(
    GpuPaintStrokeMeshResources& stroke_mesh,
    SparseHierarchyHistoryPreflight::Candidate& candidate,
    SparseHierarchyHistoryDirection direction) noexcept
{
    static_assert(
        std::is_nothrow_swappable<GpuPaintSparseHierarchyStoreSlot>::value,
        "History Store publication must remain an allocation-free swap");

    using std::swap;
    if (direction != SparseHierarchyHistoryDirection::None)
        swap(stroke_mesh.sparse_hierarchy_store.store,
             candidate.private_owner.store);
}

void publish_sparse_hierarchy_history_compatibility(
    GpuPaintStrokeMeshResources& stroke_mesh,
    SparseHierarchyCompatibilityHistoryPreflight& preflight) noexcept
{
    if (preflight.already_published) {
        // Current-value reconciliation is a publication no-op. Retire only
        // redundant derived work that may have been queued before the exact
        // project proof was observed; Store, annotation, compatibility owner
        // and registry remain byte-for-byte unchanged.
        stroke_mesh.hierarchy_compatibility_pending.reset();
        stroke_mesh.hierarchy_compatibility_prewarm.reset();
        stroke_mesh.hierarchy_compatibility_materialization.reset();
        stroke_mesh.hierarchy_compatibility_lane_wait.reset();
        stroke_mesh.hierarchy_compatibility_exact_autostart_pending = false;
        stroke_mesh.hierarchy_compatibility_auto_publish_suppressed = false;
        return;
    }

    static_assert(
        std::is_nothrow_swappable<
            GpuPaintHierarchyCompatibilityOwner>::value,
        "History compatibility owner publication must remain no-throw");
    static_assert(
        std::is_nothrow_swappable<
            GpuPaintAuthorityProjectRegistry>::value,
        "History project-registry publication must remain no-throw");
    static_assert(
        std::is_nothrow_destructible<
            GpuPaintHierarchyCompatibilityCandidate>::value,
        "Cancelling an obsolete pending compatibility value must not throw");

    using std::swap;
    swap(stroke_mesh.hierarchy_compatibility, preflight.private_owner);
    stroke_mesh.hierarchy_compatibility_pending.reset();
    stroke_mesh.hierarchy_compatibility_auto_publish_suppressed = false;
    // History publication replaces the Store/compatibility tuple atomically.
    // A worker captured from the pre-Undo revision must become unreachable
    // before the new tuple is visible.
    stroke_mesh.hierarchy_compatibility_materialization.reset();
    stroke_mesh.hierarchy_compatibility_lane_wait.reset();
    stroke_mesh.hierarchy_compatibility_exact_autostart_pending = false;
    swap(*preflight.live_registry, *preflight.private_registry);
}

void synchronize_sparse_hierarchy_history_shadow(
    GpuPaintStrokeMeshResources& stroke_mesh,
    SparseHierarchyHistoryPreflight::Candidate& candidate)
{
    if (!candidate.shadow_ready) {
        // HierarchyAuthority consumers lease the canonical Store value directly.
        // Do not duplicate its potentially multi-million-node map merely to
        // keep the older diagnostic W1 mirror warm after History navigation.
        stroke_mesh.authority_baseline = SurfacePaintSparseHierarchy {};
        stroke_mesh.authority_baseline_initialized = false;
        stroke_mesh.authority_baseline_mesh_revision = 0u;
        stroke_mesh.authority_baseline_domain_revision = 0u;
        stroke_mesh.authority_baseline_commit_revision = 0u;
        stroke_mesh.authority_baseline_logical_hash = 0u;
        return;
    }
    // The complete value was copied and hashed during preflight. Move it into
    // the derived W1 slot without rebuilding any hierarchy after authority
    // publication; renderer qualification remains invalid until restaging.
    stroke_mesh.authority_baseline = std::move(candidate.shadow);
    stroke_mesh.authority_baseline_initialized = true;
    stroke_mesh.authority_baseline_mesh_revision =
        candidate.revision.mesh_revision;
    stroke_mesh.authority_baseline_domain_revision =
        candidate.revision.domain_revision;
    stroke_mesh.authority_baseline_commit_revision =
        candidate.revision.commit_revision;
    stroke_mesh.authority_baseline_logical_hash =
        candidate.shadow_logical_hash;
}

bool make_history_domain_state(const SurfacePaintStoreRevision&      revision,
                               const GpuPaintStrokeMeshResources&    stroke_mesh,
                               const std::vector<uint32_t>&           raw_states,
                               GpuPaintStoreDomainState&              out_state)
{
    if (stroke_mesh.source_facet_count == 0u ||
        stroke_mesh.source_facet_count > std::numeric_limits<uint32_t>::max() ||
        stroke_mesh.journal_logical_keys.size() != raw_states.size())
        return false;

    GpuPaintStoreDomainState state;
    state.revision = revision;
    state.volume_id = 0u;
    state.facet_count = static_cast<uint32_t>(stroke_mesh.source_facet_count);
    state.implicit_root_projection =
        gpu_paint_domain_mode_uses_implicit_source_facets(
            stroke_mesh.domain_mode);
    if (state.implicit_root_projection) {
        if (raw_states.size() != stroke_mesh.source_facet_count)
            return false;
        state.keys.reserve(std::min(
            raw_states.size(), size_t {4096u}));
        state.states.reserve(state.keys.capacity());
        for (uint32_t facet_id = 0u; facet_id < state.facet_count;
             ++facet_id) {
            const GpuPaintJournalLogicalKeyRecord& raw_key =
                stroke_mesh.journal_logical_keys[facet_id];
            if (raw_key.facet_id != facet_id || raw_key.level != 0u ||
                raw_key.child_path_lo != 0u ||
                raw_key.child_path_hi != 0u ||
                raw_states[facet_id] > static_cast<uint32_t>(
                    kSurfacePaintMaterialCount))
                return false;
            if (raw_states[facet_id] == static_cast<uint32_t>(
                    SurfacePaintState::Unpainted))
                continue;
            state.keys.emplace_back(
                surface_paint_root_cell_key(facet_id));
            state.states.emplace_back(static_cast<SurfacePaintState>(
                raw_states[facet_id]));
        }
        out_state = std::move(state);
        return true;
    }

    state.keys.reserve(stroke_mesh.journal_logical_keys.size());
    state.states.reserve(raw_states.size());
    for (size_t index = 0u; index < raw_states.size(); ++index) {
        const GpuPaintJournalLogicalKeyRecord& raw_key = stroke_mesh.journal_logical_keys[index];
        if (raw_key.level > kSurfacePaintMaxLevel ||
            raw_states[index] > static_cast<uint32_t>(kSurfacePaintMaterialCount))
            return false;
        SurfacePaintCellKey key;
        key.facet_id = raw_key.facet_id;
        key.level = static_cast<uint16_t>(raw_key.level);
        key.child_path = uint64_t(raw_key.child_path_lo) | (uint64_t(raw_key.child_path_hi) << 32u);
        if (!surface_paint_cell_key_is_valid(key))
            return false;
        state.keys.emplace_back(key);
        state.states.emplace_back(static_cast<SurfacePaintState>(raw_states[index]));
    }
    out_state = std::move(state);
    return true;
}

GpuPaintAuthorityCompatibilityHistoryPosition
sparse_hierarchy_registry_history_position(
    SparseHierarchyHistoryDirection direction)
{
    switch (direction) {
    case SparseHierarchyHistoryDirection::None:
        return GpuPaintAuthorityCompatibilityHistoryPosition::Current;
    case SparseHierarchyHistoryDirection::Undo:
        return GpuPaintAuthorityCompatibilityHistoryPosition::Undo;
    case SparseHierarchyHistoryDirection::Redo:
        return GpuPaintAuthorityCompatibilityHistoryPosition::Redo;
    }
    return GpuPaintAuthorityCompatibilityHistoryPosition::Current;
}

bool make_hierarchy_compatibility_bridge_receipt(
    const GpuPaintAuthorityModelVolumeKey& key,
    const GpuPaintAuthorityCompatibilityReceipt& source,
    GpuPaintHierarchyCompatibilityHistoryReceipt& out_receipt) noexcept
{
    if (source.receipt_version !=
            kGpuPaintAuthorityCompatibilityReceiptVersion ||
        key.volume_id == kSurfacePaintAuthorityInvalidVolumeId ||
        key.mesh_hash == 0u || source.annotation_token == 0u ||
        source.topology == nullptr || source.canonical_topology == nullptr ||
        source.source_topology_hash == 0u ||
        source.barrier.volume_id != key.volume_id ||
        source.barrier.mesh_revision != source.source_revision.mesh_revision ||
        source.barrier.domain_revision !=
            source.source_revision.domain_revision ||
        source.barrier.commit_revision !=
            source.source_revision.commit_revision ||
        source.barrier.store_logical_hash !=
            source.store_identity.visible_hash ||
        source.barrier.hierarchy_hash != source.store_identity.visible_hash ||
        source.barrier.materialization_plan_hash == 0u)
        return false;

    GpuPaintHierarchyCompatibilityHistoryReceipt receipt;
    receipt.volume_id = key.volume_id;
    receipt.revision = source.source_revision;
    receipt.store_identity = source.store_identity;
    receipt.mesh_hash = key.mesh_hash;
    receipt.composed_projection = source.composed_projection;
    receipt.topology = source.topology;
    receipt.canonical_topology = source.canonical_topology;
    receipt.topology_hash = source.source_topology_hash;
    receipt.annotation_token = source.annotation_token;
    receipt.selector_bit_count = source.barrier.selector_bit_count;
    receipt.barrier = source.barrier;
    out_receipt = std::move(receipt);
    return true;
}

bool make_authority_compatibility_receipt(
    const GpuPaintHierarchyCompatibilityHistoryReceipt& source,
    const GpuPaintAuthorityModelVolumeKey& key,
    uint32_t facet_count,
    GpuPaintAuthorityCompatibilityReceipt& out_receipt) noexcept
{
    if (source.bridge_version !=
            kGpuPaintHierarchyCompatibilityBridgeVersion ||
        source.volume_id != key.volume_id || source.mesh_hash != key.mesh_hash ||
        source.annotation_token == 0u || source.topology == nullptr ||
        source.canonical_topology == nullptr || source.topology_hash == 0u ||
        source.topology->facet_count != facet_count ||
        source.canonical_topology->facet_count != facet_count ||
        source.selector_bit_count != source.barrier.selector_bit_count ||
        source.barrier.facet_count != facet_count ||
        source.barrier.volume_id != key.volume_id ||
        source.barrier.mesh_revision != source.revision.mesh_revision ||
        source.barrier.domain_revision != source.revision.domain_revision ||
        source.barrier.commit_revision != source.revision.commit_revision ||
        source.barrier.store_logical_hash !=
            source.store_identity.visible_hash ||
        source.barrier.hierarchy_hash != source.store_identity.visible_hash ||
        source.barrier.materialization_plan_hash == 0u)
        return false;

    GpuPaintAuthorityCompatibilityReceipt receipt;
    receipt.source_revision = source.revision;
    receipt.store_identity = source.store_identity;
    receipt.annotation_token = source.annotation_token;
    receipt.barrier = source.barrier;
    receipt.source_topology_hash = source.topology_hash;
    receipt.topology = source.topology;
    receipt.canonical_topology = source.canonical_topology;
    receipt.composed_projection = source.composed_projection;
    out_receipt = std::move(receipt);
    return true;
}

GpuPaintHierarchyCompatibilityHistoryAdoptionRequest
make_hierarchy_compatibility_history_adoption_request(
    GpuPaintHierarchyRolloutStage hierarchy_stage,
    const GpuPaintStrokeMeshResources& stroke,
    const SparseHierarchyHistoryPreflight::Candidate& candidate,
    const ModelVolume& volume,
    const Slic3r::FacetsAnnotation& annotation, uint64_t mesh_hash,
    uint64_t annotation_token)
{
    GpuPaintHierarchyCompatibilityHistoryAdoptionRequest request;
    request.rollout_stage = hierarchy_stage;
    request.volume_id = volume.id().id;
    request.revision = candidate.revision;
    request.store_identity = candidate.identity;
    request.mesh_hash = mesh_hash;
    request.mesh_identity_prevalidated =
        stroke.authority_mesh_hash_valid &&
        stroke.authority_mesh_hash == mesh_hash &&
        stroke.authority_mesh_hash_volume_id == volume.id().id &&
        stroke.authority_mesh_hash_mesh_revision == stroke.mesh_revision &&
        stroke.authority_mesh_identity != nullptr &&
        stroke.authority_mesh_identity.get() == volume.mesh_ptr().get() &&
        candidate.revision.mesh_revision == stroke.mesh_revision;
    const uint64_t annotation_timestamp =
        annotation.timestamp();
    request.annotation_identity_prevalidated =
        annotation_timestamp != 0u && annotation_token != 0u;
    request.annotation_timestamp = annotation_timestamp;
    request.annotation_token = annotation_token;
    request.structural_store_published = true;
    request.has_pending_work = false;
    return request;
}

bool sparse_hierarchy_revision_matches(
    const SurfacePaintRevision& structural,
    const SurfacePaintStoreRevision& explicit_revision)
{
    return structural.mesh_revision == explicit_revision.mesh_revision &&
           structural.domain_revision == explicit_revision.domain_revision &&
           structural.commit_revision == explicit_revision.commit_revision;
}

bool sparse_hierarchy_candidate_matches_target(
    const SparseHierarchyHistoryPreflight::Candidate& candidate,
    const GpuPaintStoreDomainState& target)
{
    if (!candidate.ready || target.keys.size() != target.states.size() ||
        target.facet_count != candidate.private_owner.facet_count)
        return false;

    const SurfacePaintSparseHierarchy& hierarchy =
        candidate.private_owner.store.hierarchy();
    if (target.implicit_root_projection) {
        size_t sparse_index = 0u;
        for (uint32_t facet_id = 0u; facet_id < target.facet_count;
             ++facet_id) {
            SurfacePaintState expected = SurfacePaintState::Unpainted;
            if (sparse_index < target.keys.size() &&
                target.keys[sparse_index].facet_id == facet_id) {
                const SurfacePaintCellKey& key = target.keys[sparse_index];
                if (key != surface_paint_root_cell_key(facet_id) ||
                    target.states[sparse_index] ==
                        SurfacePaintState::Unpainted ||
                    !surface_paint_state_is_valid(
                        target.states[sparse_index]))
                    return false;
                expected = target.states[sparse_index++];
            }

            const SurfacePaintCellKey key =
                surface_paint_root_cell_key(facet_id);
            SurfacePaintRationalBarycentric centroid;
            SurfacePaintCellKey resolved_key;
            SurfacePaintState resolved_state = SurfacePaintState::Invalid;
            if (!sparse_hierarchy_exact_cell_centroid(key, centroid) ||
                !hierarchy.query(facet_id, centroid, resolved_key,
                                 resolved_state) ||
                resolved_state != expected)
                return false;
        }
        return sparse_index == target.keys.size();
    }

    for (size_t index = 0u; index < target.keys.size(); ++index) {
        const SurfacePaintCellKey& key = target.keys[index];
        if (key.facet_id >= candidate.private_owner.facet_count)
            return false;
        SurfacePaintRationalBarycentric centroid;
        SurfacePaintCellKey resolved_key;
        SurfacePaintState resolved_state = SurfacePaintState::Invalid;
        if (!sparse_hierarchy_exact_cell_centroid(key, centroid) ||
            !hierarchy.query(key.facet_id, centroid, resolved_key,
                             resolved_state) ||
            resolved_state != target.states[index])
            return false;
    }
    return true;
}

bool prepare_sparse_hierarchy_history_adjacent_candidates(
    const GpuPaintSparseHierarchyStoreOwner& owner,
    SparseHierarchyHistoryPreflight& preflight)
{
    if (!preflight.current.ready)
        return false;
    if (preflight.adjacent_candidates_prepared)
        return preflight.candidates_ready;

    bool valid = true;
    if (preflight.undo_depth != 0u) {
        const bool undo_valid = prepare_sparse_hierarchy_history_candidate(
            owner, SparseHierarchyHistoryDirection::Undo, preflight.undo);
        valid = valid && undo_valid;
    }
    if (preflight.redo_depth != 0u) {
        const bool redo_valid = prepare_sparse_hierarchy_history_candidate(
            owner, SparseHierarchyHistoryDirection::Redo, preflight.redo);
        valid = valid && redo_valid;
    }
    preflight.adjacent_candidates_prepared = true;
    preflight.candidates_ready = valid;
    return valid;
}

bool gpu_paint_authority_project_mutation_succeeded(
    GpuPaintAuthorityProjectStatus status)
{
    return status == GpuPaintAuthorityProjectStatus::Applied ||
           status == GpuPaintAuthorityProjectStatus::NoChange;
}

bool sparse_hierarchy_exact_cell_centroid(
    const SurfacePaintCellKey& key,
    SurfacePaintRationalBarycentric& out_centroid)
{
    SurfacePaintDyadicTriangle triangle;
    if (!surface_paint_cell_dyadic_triangle(key, triangle) || key.level >= 63u)
        return false;
    const uint64_t denominator = uint64_t {1} << key.level;
    if (denominator > std::numeric_limits<uint64_t>::max() / 3u)
        return false;

    SurfacePaintRationalBarycentric centroid;
    centroid.denominator = denominator * 3u;
    for (size_t axis = 0u; axis < 3u; ++axis) {
        const uint64_t a = triangle.vertices[0].numerator[axis];
        const uint64_t b = triangle.vertices[1].numerator[axis];
        const uint64_t c = triangle.vertices[2].numerator[axis];
        if (a > std::numeric_limits<uint64_t>::max() - b ||
            a + b > std::numeric_limits<uint64_t>::max() - c)
            return false;
        centroid.numerator[axis] = a + b + c;
    }
    if (!surface_paint_rational_barycentric_is_valid(centroid))
        return false;
    out_centroid = centroid;
    return true;
}

bool prepare_sparse_hierarchy_history_candidate(
    const GpuPaintSparseHierarchyStoreOwner& owner,
    SparseHierarchyHistoryDirection direction,
    SparseHierarchyHistoryPreflight::Candidate& out_candidate,
    bool build_shadow = true)
{
    SparseHierarchyHistoryPreflight::Candidate candidate;
    const bool reverse = direction == SparseHierarchyHistoryDirection::Undo;
    if (direction == SparseHierarchyHistoryDirection::None) {
        candidate.private_owner = owner;
        candidate.status = SurfacePaintSparseStructuralStoreStatus::NoChange;
    } else {
        // Adjacent candidates need a private copy of retained history so their
        // Undo/Redo cursor can advance without touching the live owner.
        candidate.private_owner = owner;
        candidate.status = reverse ? candidate.private_owner.store.undo() :
                                     candidate.private_owner.store.redo();
        if (candidate.status !=
                SurfacePaintSparseStructuralStoreStatus::Applied ||
            !sparse_hierarchy_probe_advanced_once(
                owner.store, candidate.private_owner.store, reverse)) {
            out_candidate = std::move(candidate);
            return false;
        }
    }

    candidate.revision = candidate.private_owner.store.revision();
    candidate.identity = candidate.private_owner.store.identity();
    candidate.undo_depth =
        direction == SparseHierarchyHistoryDirection::None ?
            owner.store.undo_depth() : candidate.private_owner.store.undo_depth();
    candidate.redo_depth =
        direction == SparseHierarchyHistoryDirection::None ?
            owner.store.redo_depth() : candidate.private_owner.store.redo_depth();
    candidate.ready = candidate.private_owner.initialized &&
        candidate.private_owner.store.identity() == candidate.identity;
    if (candidate.ready && build_shadow) {
        candidate.shadow = candidate.private_owner.store.hierarchy();
        const SurfacePaintSparseStructuralIdentity shadow_identity =
            surface_paint_sparse_structural_identity(candidate.shadow);
        candidate.shadow_logical_hash = shadow_identity.visible_hash;
        candidate.shadow_ready = shadow_identity == candidate.identity;
        candidate.ready = candidate.shadow_ready;
    } else if (candidate.ready) {
        candidate.shadow_logical_hash = candidate.identity.visible_hash;
    }
    out_candidate = std::move(candidate);
    return out_candidate.ready;
}

bool sparse_hierarchy_probe_advanced_once(
    const SurfacePaintSparseStructuralStore& before,
    const SurfacePaintSparseStructuralStore& after,
    bool reverse)
{
    if (before.revision().commit_revision ==
            std::numeric_limits<uint64_t>::max() ||
        (reverse && (before.undo_depth() == 0u ||
                     before.redo_depth() ==
                         std::numeric_limits<size_t>::max())) ||
        (!reverse && (before.redo_depth() == 0u ||
                      before.undo_depth() ==
                          std::numeric_limits<size_t>::max())))
        return false;
    const size_t expected_undo_depth =
        reverse ? before.undo_depth() - 1u : before.undo_depth() + 1u;
    const size_t expected_redo_depth =
        reverse ? before.redo_depth() + 1u : before.redo_depth() - 1u;
    return after.revision().mesh_revision == before.revision().mesh_revision &&
           after.revision().domain_revision ==
               before.revision().domain_revision &&
           after.revision().commit_revision ==
               before.revision().commit_revision + 1u &&
           after.undo_depth() == expected_undo_depth &&
           after.redo_depth() == expected_redo_depth;
}

struct SparseHierarchyHistoryPreflight {
    bool armed = false;
    // The current candidate is prepared first. Adjacent structural states are
    // replayed into private owners only when current cannot satisfy the target;
    // this avoids eagerly applying a large Undo transaction on ordinary tool
    // re-entry where the durable state is already current.
    bool candidates_ready = false;
    bool adjacent_candidates_prepared = false;
    size_t undo_depth = 0u;
    size_t redo_depth = 0u;
    SparseHierarchyHistoryDirection expected_direction =
        SparseHierarchyHistoryDirection::None;

    struct Candidate {
        bool ready = false;
        bool matches_target = false;
        bool shadow_ready = false;
        SurfacePaintSparseStructuralStoreStatus status =
            SurfacePaintSparseStructuralStoreStatus::InvalidInput;
        SurfacePaintRevision revision;
        SurfacePaintSparseStructuralIdentity identity;
        size_t undo_depth = 0u;
        size_t redo_depth = 0u;
        uint64_t shadow_logical_hash = 0u;
        GpuPaintSparseHierarchyStoreOwner private_owner;
        SurfacePaintSparseHierarchy shadow;
    } current, undo, redo;
};

struct SparseHierarchyCompatibilityHistoryPreflight {
    bool armed = false;
    bool already_published = false;
    bool selector_matches_loaded_annotation = false;
    bool replaced_pending_candidate = false;
    bool registry_receipt_reused = false;
    bool detached_candidate_adopted = false;
    uint64_t background_total_us = 0u;
    uint64_t mesh_hash = 0u;
    uint64_t annotation_token = 0u;
    SurfacePaintRevision revision;
    SurfacePaintSparseStructuralIdentity identity;
    SurfacePaintCompatibilityBarrierToken barrier;
    GpuPaintHierarchyCompatibilityStatus prepare_status =
        GpuPaintHierarchyCompatibilityStatus::InvalidInput;
    GpuPaintHierarchyCompatibilityStatus require_status =
        GpuPaintHierarchyCompatibilityStatus::InvalidInput;
    GpuPaintHierarchyCompatibilityStatus private_publish_status =
        GpuPaintHierarchyCompatibilityStatus::InvalidInput;
    GpuPaintAuthorityProjectStatus reset_status =
        GpuPaintAuthorityProjectStatus::NotApplicable;
    GpuPaintAuthorityProjectStatus claim_status =
        GpuPaintAuthorityProjectStatus::InvalidInput;
    GpuPaintAuthorityProjectStatus registry_publish_status =
        GpuPaintAuthorityProjectStatus::InvalidInput;
    GpuPaintHierarchyCompatibilityOwner private_owner;
    GpuPaintAuthorityProjectRegistry* live_registry = nullptr;
    std::unique_ptr<GpuPaintAuthorityProjectRegistry> private_registry;
};