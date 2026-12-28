        // TakeSnapshot serializes the Model annotation that precedes this
        // stroke. A previous structural commit may still be materializing that
        // derived value while the user paints the next stroke. Advancing Store
        // again would then make two structural transactions share one stale
        // application snapshot, so one Undo could skip both. Keep the sealed
        // GPU result private until the predecessor's exact annotation and
        // project receipt have crossed their publication boundary.
        GpuPaintStrokeMeshResources* predecessor =
            gpu_paint_stroke_mesh(m_gpu_paint_finalization_mesh_idx);
        const bool predecessor_gate_required =
            predecessor != nullptr &&
            predecessor->sparse_hierarchy_store.initialized &&
            predecessor->sparse_hierarchy_store.store.undo_depth() != 0u &&
            gpu_paint_hierarchy_authority_enabled(
                gpu_paint_requested_hierarchy_rollout_stage());
        if (predecessor_gate_required) {
            ModelObject* object =
                m_c != nullptr && m_c->selection_info() != nullptr ?
                    m_c->selection_info()->model_object() : nullptr;
            ModelVolume* volume = nullptr;
            if (object != nullptr) {
                int model_part_index = -1;
                for (ModelVolume* candidate : object->volumes) {
                    if (candidate == nullptr || !candidate->is_model_part())
                        continue;
                    if (++model_part_index == m_gpu_paint_finalization_mesh_idx) {
                        volume = candidate;
                        break;
                    }
                }
            }

            const auto predecessor_is_published = [&]() {
                predecessor = gpu_paint_stroke_mesh(
                    m_gpu_paint_finalization_mesh_idx);
                if (predecessor == nullptr || volume == nullptr ||
                    object == nullptr || object->get_model() == nullptr ||
                    !predecessor->sparse_hierarchy_store.initialized ||
                    !predecessor->authority_mesh_hash_valid ||
                    predecessor->authority_mesh_hash == 0u ||
                    predecessor->authority_mesh_hash_volume_id !=
                        volume->id().id)
                    return false;

                const auto& store =
                    predecessor->sparse_hierarchy_store.store;
                const auto& compatibility =
                    predecessor->hierarchy_compatibility;
                if (!compatibility.published_value_matches(
                        volume->id().id, store.revision(), store.identity(),
                        predecessor->authority_mesh_hash,
                        gpu_paint_target_annotation(*volume)))
                    return false;

                GpuPaintAuthorityModelVolumeKey key;
                key.annotation_target = gpu_paint_annotation_target();
                key.project_identity = object->get_model()->id().id;
                key.object_id = object->id().id;
                key.volume_id = volume->id().id;
                key.mesh_hash = predecessor->authority_mesh_hash;
                GpuPaintAuthorityCompatibilityReceipt receipt;
                GpuPaintAuthorityProjectReport report;
                const auto receipt_status =
                    gpu_paint_authority_project_registry(
                        gpu_paint_annotation_target())
                        .compatibility_history_receipt(
                            key,
                            GpuPaintAuthorityCompatibilityHistoryPosition::
                                Current,
                            receipt, report);
                return receipt_status ==
                           GpuPaintAuthorityProjectStatus::Ready &&
                    receipt.store_identity == store.identity() &&
                    receipt.annotation_token ==
                        compatibility.published_annotation_token();
            };

            bool predecessor_published = predecessor_is_published();
            bool producer_accepted = true;
            bool publication_attempted = false;
            bool annotation_changed = false;
            if (!predecessor_published && volume != nullptr) {
                producer_accepted =
                    drive_gpu_paint_hierarchy_compatibility_producer(
                        m_gpu_paint_finalization_mesh_idx, *volume,
                        "snapshot_predecessor");
                predecessor = gpu_paint_stroke_mesh(
                    m_gpu_paint_finalization_mesh_idx);
                if (producer_accepted && predecessor != nullptr &&
                    predecessor->hierarchy_compatibility_pending != nullptr) {
                    bool had_pending = false;
                    publication_attempted = true;
                    (void)publish_pending_gpu_paint_hierarchy_compatibility(
                        m_gpu_paint_finalization_mesh_idx, *volume,
                        had_pending, annotation_changed, false);
                }
                predecessor_published = predecessor_is_published();
            } else if (!predecessor_published) {
                producer_accepted = false;
            }

            const GpuPaintSnapshotPredecessorAction predecessor_action =
                gpu_paint_snapshot_predecessor_action(
                    predecessor_gate_required, predecessor_published,
                    producer_accepted, publication_attempted);
            if (predecessor_action !=
                GpuPaintSnapshotPredecessorAction::Proceed) {
                predecessor = gpu_paint_stroke_mesh(
                    m_gpu_paint_finalization_mesh_idx);
                const bool producer_pending =
                    predecessor_action ==
                    GpuPaintSnapshotPredecessorAction::Wait;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_snapshot_predecessor_gate"
                        << " result="
                        << (producer_pending ? "deferred" : "rejected")
                        << " stroke_id=" << stroke_id
                        << " mesh_idx="
                        << m_gpu_paint_finalization_mesh_idx
                        << " predecessor_commit_revision="
                        << (predecessor != nullptr &&
                                    predecessor->sparse_hierarchy_store
                                        .initialized ?
                                predecessor->sparse_hierarchy_store.store
                                    .revision().commit_revision :
                                0u)
                        << " producer_accepted="
                        << PaintProfiling::bool_flag(producer_accepted)
                        << " publication_attempted="
                        << PaintProfiling::bool_flag(publication_attempted)
                        << " annotation_changed="
                        << PaintProfiling::bool_flag(annotation_changed)
                        << " store_commit_deferred=1"
                        << " snapshot_created=0"
                        << " ui_yielding=1";
                });
                if (producer_pending) {
                    m_gpu_paint_finalization_state =
                        GpuPaintFinalizationState::Draining;
                    m_gpu_paint_finalization_background_wait = true;
                    m_gpu_paint_finalization_schedule.wait =
                        GpuPaintProgressWait::CpuWorker;
                    m_gpu_paint_finalization_schedule.immediate_requested =
                        false;
                    m_gpu_paint_finalization_poll_interval_ms =
                        kGpuPaintCpuWaitIntervalMs;
                    request_gpu_paint_finalization_progress();
                    return;
                }

                if (m_paint_stroke_active)
                    m_stroke_profile.gpu_commit_route =
                        GpuPaintCommitRoute::Aborted;
                accumulate_gpu_preview_stroke_profile(
                    m_gpu_paint_stroke_session);
                cancel_gpu_paint_preview_stroke();
                if (m_paint_stroke_active)
                    finish_stroke_profile(
                        "snapshot_predecessor_publication_failed", 0u);
                reset_gpu_paint_finalization();
                if (!m_gpu_paint_queue.pending.empty())
                    fail_gpu_paint_queue(
                        "snapshot_predecessor_publication_failed");
                m_parent.set_as_dirty();
                m_parent.request_extra_frame();
                return;
            }

            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_snapshot_predecessor_gate"
                    << " result=ready"
                    << " stroke_id=" << stroke_id
                    << " mesh_idx=" << m_gpu_paint_finalization_mesh_idx
                    << " predecessor_commit_revision="
                    << predecessor->sparse_hierarchy_store.store.revision()
                           .commit_revision
                    << " publication_attempted="
                    << PaintProfiling::bool_flag(publication_attempted)
                    << " annotation_changed="
                    << PaintProfiling::bool_flag(annotation_changed)
                    << " snapshot_predecessor_exact=1";
            });
        }

        const uint64_t commit_started_us = PaintProfiling::timestamp_us();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_commit_state_machine"
                << " result=authority_begin"
                << " stroke_id=" << stroke_id
                << " mesh_idx=" << m_gpu_paint_finalization_mesh_idx
                << " synchronous_drain=0"
                << " journal_background_complete=1";
        });
        m_gpu_paint_finalization_commit_result =
            commit_gpu_paint_preview_stroke_to_cpu(
                wxGetApp().plater()->get_camera(), {}, {},
                &m_gpu_paint_finalization_camera_position);
        m_gpu_paint_finalization_authority_commit_us =
            PaintProfiling::timestamp_us() - commit_started_us;
        m_gpu_paint_finalization_state =
            GpuPaintFinalizationState::ModelUpdateQueued;

        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_commit_state_machine"
                << " result=authority_complete"
                << " stroke_id=" << stroke_id
                << " authority_commit_us="
                << m_gpu_paint_finalization_authority_commit_us
                << " next_state=model_update_queued"
                << " ui_yielding=1 preview_retained=1";
        });

        // Do not queue Model/undo work from this callback. The next render of
        // this mesh advances ModelUpdateQueued through an explicit frame
        // barrier, then queues the owner-thread mutation after that paint event.
        m_parent.set_as_dirty();
        m_parent.request_extra_frame();
        // Authority completion runs in a queued GUI callback, where merely
        // preserving an existing extra-frame loop is not sufficient. Wake wx
        // idle explicitly so the renderer-independent barrier above is reached.
        m_parent.schedule_extra_frame(0);
        return;
    }

