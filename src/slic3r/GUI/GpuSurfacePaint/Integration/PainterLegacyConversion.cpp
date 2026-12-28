#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "AuthorityEntryImport.hpp"
#include "../Policy/CpuModeAdmission.hpp"
#include "../Policy/MemoryBudget.hpp"
#include "../Authority/SparseHierarchyStoreBridge.hpp"
#include "../Authority/AuthorityProjectRegistry.hpp"
#include "../Compatibility/CompatibilityProjectCoordinator.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosCommon.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/Utils/UndoRedo.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include <boost/log/trivial.hpp>

namespace Slic3r::GUI {
namespace {
using PaintData = TriangleSelector::TriangleSplittingData;

// Reserve the encoded copy before allocation, including vector capacity rounding.
size_t encoded_copy_budget(const PaintData& data)
{
    const uint64_t bytes = uint64_t(data.triangles_to_split.size()) * sizeof(TriangleSelector::TriangleBitStreamMapping) +
        (uint64_t(data.bitstream.size()) + 7u) / 8u + (uint64_t(data.used_states.size()) + 7u) / 8u;
    if (bytes > (128ull << 20) - 4096u) throw SurfacePaintHostMemoryExceeded();
    return size_t(bytes * 2u + 4096u);
}

struct EncodedCopyReservation {
    const size_t bytes;
    explicit EncodedCopyReservation(const PaintData& data) : bytes(encoded_copy_budget(data))
    { surface_paint_host_memory().acquire(bytes, SurfacePaintHostMemoryKind::Scratch); }
    ~EncodedCopyReservation()
    { surface_paint_host_memory().release(bytes, SurfacePaintHostMemoryKind::Scratch); }
};

// The base order retires selector storage before releasing its reservation.
class ConvertedSelector final : private EncodedCopyReservation, public TriangleSelectorPatch {
public:
    ConvertedSelector(const TriangleSelectorGUI& source, const PaintData& data)
        : EncodedCopyReservation(data), TriangleSelectorPatch(source, source.gpu_paint_palette(),
            TriangleSelector::SourceGeometryMode::DeferredGpuEntry) {}
};

std::shared_ptr<FacetsAnnotation> retain_original(const FacetsAnnotation& annotation)
{
    const auto charge = encoded_copy_budget(annotation.get_data());
    surface_paint_host_memory().acquire(charge, SurfacePaintHostMemoryKind::Scratch);
    FacetsAnnotation* copy = nullptr;
    try { copy = annotation.copy_for_rollback().release(); }
    catch (...) { surface_paint_host_memory().release(charge, SurfacePaintHostMemoryKind::Scratch); throw; }
    return std::shared_ptr<FacetsAnnotation>(copy, [charge](FacetsAnnotation* value) {
        delete value;
        surface_paint_host_memory().release(charge, SurfacePaintHostMemoryKind::Scratch);
    });
}

ModelVolume* painted_volume(ModelObject* object, size_t index)
{
    if (object) for (auto* volume : object->volumes)
        if (volume->is_model_part() && index-- == 0u) return volume;
    return nullptr;
}

bool physical_metric(const ModelObject& object, const ModelVolume& volume, Transform3d& metric)
{
    metric = volume.get_matrix();
    if (!object.instances.empty()) metric = object.instances.front()->get_matrix() * metric;
    if (!metric.matrix().allFinite()) return false;
    const Matrix3d gram = metric.linear().transpose() * metric.linear();
    for (const auto* instance : object.instances) {
        const Transform3d candidate = instance->get_matrix() * volume.get_matrix();
        if (!candidate.matrix().allFinite() ||
            !(candidate.linear().transpose() * candidate.linear()).isApprox(gram, 1e-12)) return false;
    }
    return true;
}
}

// Entry may prepare several model parts. Keep only compact originals and
// shared history payloads until the complete dialog succeeds. Timed Model
// consumers are gated by Plater::gpu_paint_preparation_pending().
struct GLGizmoPainterBase::GpuPaintEntryTransaction {
    struct Original {
        GpuPaintAuthorityModelVolumeKey key;
        std::shared_ptr<const TriangleMesh> mesh;
        std::shared_ptr<FacetsAnnotation> annotation;
        ModelVolume::GpuPaintLegacyBaseline baseline;
    };
    uint64_t project = 0u;
    bool dirty = false;
    bool cpu_only = false;
    const UndoRedo::Stack* stack = nullptr;
    std::unique_ptr<UndoRedo::Stack> history;
    GpuPaintAuthorityProjectRegistry registry;
    std::vector<Original> originals;
};

bool GLGizmoPainterBase::cpu_paint_entry_admitted(const ModelObject& object, bool notify, size_t* stream_parts)
{
    // Only the selected object's editable parts and this tool's annotation
    // will be expanded. Other objects retain their existing scene display.
    uint64_t facets = 0u, vertices = 0u, encoded_nibbles = 0u;
    size_t parts = 0;
    for (const auto* volume : object.volumes) {
        if (!volume->is_model_part()) continue;
        ++parts;
        facets = gpu_paint_entry_add(facets, volume->mesh().facets_count());
        vertices = gpu_paint_entry_add(vertices, volume->mesh().its.vertices.size());
        encoded_nibbles = gpu_paint_entry_add(encoded_nibbles,
            gpu_paint_target_annotation(*volume).get_data().bitstream.size() / 4u);
    }
    gpu_paint_refresh_host_memory_budget("cpu_paint_entry", 0u);
    const auto memory = surface_paint_query_host_memory();
    const auto ledger = surface_paint_host_memory().stats();
    // CPU painting also works on contexts without compute support. Missing
    // GPU telemetry there must not become an artificial zero-VRAM admission.
    const auto device = gpu_paint_query_memory_budget(0u);
    // SimplePaint shares the MMU annotation but constructs selectors outside
    // deserialize_gpu_paint_selector(). Only the four managed tools may opt in.
    const auto& gizmos = m_parent.get_gizmos_manager();
    using Type = GLGizmosManager::EType;
    const bool can_stream = gizmos.get_gizmo(Type::MmuSegmentation) == this ||
        gizmos.get_gizmo(Type::FdmSupports) == this || gizmos.get_gizmo(Type::Seam) == this ||
        gizmos.get_gizmo(Type::FuzzySkin) == this;
    const auto admission = gpu_paint_admit_cpu_mode(memory, ledger, facets, vertices,
        encoded_nibbles, device.telemetry.gpu_available_valid ? device.gpu_limit_bytes : UINT64_MAX,
        GpuPaintCpuScope::DirectEntry, can_stream ? parts : 0);
    if (stream_parts) *stream_parts = admission.stream_display ? parts : 0;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=cpu_paint_entry_admission object_id=" << object.id().id
            << " target=" << unsigned(gpu_paint_annotation_target())
            << " result=" << (admission.admitted ? "admitted" : "rejected")
            << " reason=" << admission.reason << " source_facets=" << facets
            << " encoded_nibbles=" << encoded_nibbles << " host_peak_bound=" << admission.host_bytes
            << " host_headroom=" << admission.host_headroom << " gpu_bound=" << admission.gpu_bytes
            << " gpu_headroom=" << device.gpu_limit_bytes
            << " gpu_observed=" << device.telemetry.gpu_available_valid
            << " host_available=" << memory.available_bytes << " model_parts=" << parts
            << " stream_display=" << admission.stream_display;
    });
    if (!admission.admitted) {
        try {
            BOOST_LOG_TRIVIAL(warning) << "phase=cpu_paint_entry_admission result=rejected reason=" << admission.reason
                << " target=" << unsigned(gpu_paint_annotation_target()) << " source_facets=" << facets
                << " encoded_nibbles=" << encoded_nibbles << " model_parts=" << parts
                << " host_peak_bound=" << admission.host_bytes << " host_headroom=" << admission.host_headroom
                << " host_available=" << memory.available_bytes << " gpu_bound=" << admission.gpu_bytes
                << " gpu_headroom=" << device.gpu_limit_bytes << " gpu_observed=" << device.telemetry.gpu_available_valid
                << " gpu_available_bytes=" << device.telemetry.gpu_available_bytes;
        } catch (...) {
            // Logging under memory pressure must never bypass the rejection.
        }
        if (notify) {
            const auto issue = std::strcmp(admission.reason, "device_headroom") == 0 ?
                PaintEntryIssue::DeviceLimit : PaintEntryIssue::Preparation;
            notify_gpu_paint_entry_failure(issue, "cpu_admission");
        }
    }
    return admission.admitted;
}

bool GLGizmoPainterBase::prepare_gpu_paint_entry_snapshot()
{
    const bool cpu_only = !gpu_paint_acceleration_enabled();
    if (cpu_only) {
        const auto* plater = wxGetApp().plater();
        const int index = m_parent.get_selection().get_object_idx();
        if (!plater || index < 0 || size_t(index) >= plater->model().objects.size() ||
            !m_parent.make_current_for_postinit()) return false;
        if (!cpu_paint_entry_admitted(*plater->model().objects[size_t(index)], true)) return false;
    } else if (!m_gpu_paint_config.gpu_first_enabled || !m_gpu_paint_stroke_config.gpu_stroke_enabled)
        return true;
    try {
        // The entry rollback snapshot must never capture a retired history owner.
        if (auto* plater = wxGetApp().plater(); !cpu_only && plater && !plater->recover_gpu_paint_history_before_entry()) {
            notify_gpu_paint_entry_failure(PaintEntryIssue::History);
            return false;
        }
        begin_gpu_paint_entry_transaction();
        return true;
    } catch (const std::bad_alloc&) {
        notify_gpu_paint_entry_failure(PaintEntryIssue::ResourceLimit);
        return false;
    }
}

void GLGizmoPainterBase::begin_gpu_paint_entry_transaction()
{
    auto* plater = wxGetApp().plater();
    if (plater && !m_parent.get_gizmos_manager().is_serializing() && !m_gpu_paint_entry_transaction) {
        auto candidate = std::make_shared<GpuPaintEntryTransaction>();
        candidate->project = plater->model().id().id;
        candidate->stack = &plater->undo_redo_stack_active();
        candidate->history = candidate->stack->checkpoint();
        candidate->dirty = plater->is_plater_dirty();
        // CPU selector construction cannot publish GPU owners. Only the shared
        // Undo/Redo checkpoint is needed to undo the EnteringGizmo snapshot.
        candidate->cpu_only = !gpu_paint_acceleration_enabled();
        if (!candidate->cpu_only)
            candidate->registry = gpu_paint_authority_project_registry(gpu_paint_annotation_target());
        m_gpu_paint_entry_transaction = std::move(candidate);
    }
}

std::shared_ptr<const PaintData> GLGizmoPainterBase::checkpoint_gpu_paint_entry(ModelVolume& volume)
{
    if (!m_gpu_paint_entry_conversion_active) return {};
    begin_gpu_paint_entry_transaction();
    if (!m_gpu_paint_entry_transaction) return {};
    auto& transaction = *m_gpu_paint_entry_transaction;
    for (const auto& original : transaction.originals)
        if (original.key.volume_id == volume.id().id)
            return std::shared_ptr<const PaintData>(original.annotation, &original.annotation->get_data());
    GpuPaintEntryTransaction::Original original;
    original.key.annotation_target = SurfacePaintAnnotationTarget::MmuSegmentation;
    original.key.project_identity = transaction.project;
    original.key.object_id = volume.get_object()->id().id;
    original.key.volume_id = volume.id().id;
    original.mesh = volume.mesh_ptr();
    original.annotation = retain_original(volume.mmu_segmentation_facets);
    original.baseline = volume.gpu_paint_legacy_baseline(original.key.annotation_target);
    transaction.originals.push_back(std::move(original));
    const auto& saved = transaction.originals.back().annotation;
    return std::shared_ptr<const PaintData>(saved, &saved->get_data());
}

void GLGizmoPainterBase::finish_gpu_paint_entry_transaction(bool commit)
{
    auto transaction = std::move(m_gpu_paint_entry_transaction);
    if (!transaction || commit) return;
    auto* plater = wxGetApp().plater();
    if (!plater || plater->model().id().id != transaction->project ||
        &plater->undo_redo_stack_active() != transaction->stack) return;
    if (transaction->cpu_only) {
        plater->restore_gpu_paint_preparation_history(*transaction->history, transaction->dirty);
        return;
    }
    // Drain workers first. Retire derivatives before restoring the exact compact
    // value, so no later renderer/publication callback can overwrite rollback.
    release_gpu_paint_mesh_resources();
    for (auto& original : transaction->originals) {
        gpu_paint_invalidate_project_compatibility(original.key);
        for (auto* object : plater->model().objects) {
            if (object->id().id != original.key.object_id) continue;
            for (auto* volume : object->volumes) {
                if (volume->id().id != original.key.volume_id || volume->mesh_ptr() != original.mesh) continue;
                volume->mmu_segmentation_facets.assign(std::move(*original.annotation));
                volume->gpu_paint_legacy_baseline(original.key.annotation_target) = std::move(original.baseline);
            }
        }
    }
    gpu_paint_authority_project_registry(transaction->registry.annotation_target()).swap(transaction->registry);
    plater->restore_gpu_paint_preparation_history(*transaction->history, transaction->dirty);
}

// True means entry still owns a pending conversion. A successful candidate
// becomes a new annotation, then the unchanged strict entry importer runs.
bool GLGizmoPainterBase::advance_gpu_paint_legacy_conversion(size_t mesh_idx, bool start_conversion) try
{
    if (mesh_idx >= m_gpu_paint_entry_imports.size() || mesh_idx >= m_triangle_selectors.size() ||
        mesh_idx >= m_gpu_paint_stroke_resources.size()) return false;
    auto task = m_gpu_paint_entry_imports[mesh_idx];
    auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    auto* volume = painted_volume(object, mesh_idx);
    auto* plater = wxGetApp().plater();
    if (!volume || !object->get_model() || !plater ||
        !m_gpu_paint_acceleration.available() || !m_gpu_paint_config.gpu_first_enabled ||
        !m_gpu_paint_stroke_config.gpu_stroke_enabled ||
        gpu_paint_annotation_target() != SurfacePaintAnnotationTarget::MmuSegmentation) {
        if (task && task->is_legacy_conversion()) { task->cancel(); m_gpu_paint_entry_imports[mesh_idx].reset(); }
        return false;
    }
    Transform3d metric;
    if (!physical_metric(*object, *volume, metric)) {
        if (task && task->is_legacy_conversion()) { task->cancel(); m_gpu_paint_entry_imports[mesh_idx].reset(); }
        return false;
    }
    auto& annotation = volume->mmu_segmentation_facets;
    const auto& source = m_gpu_paint_stroke_resources[mesh_idx];
    GpuPaintAuthorityModelVolumeKey key;
    key.annotation_target = SurfacePaintAnnotationTarget::MmuSegmentation;
    key.project_identity = object->get_model()->id().id;
    key.object_id = object->id().id; key.volume_id = volume->id().id;
    key.mesh_hash = source.authority_mesh_hash;
    SurfacePaintRevision revision;
    revision.mesh_revision = source.mesh_revision; revision.domain_revision = source.domain_revision;
    const auto* mirror = m_cpu_facet_state_mirror ? m_cpu_facet_state_mirror->mesh(int(mesh_idx)) : nullptr;
    if (!mirror || !source.authority_mesh_hash_valid) return false;
    revision.commit_revision = mirror->commit_revision;
    const uint64_t timestamp = annotation.timestamp();

    if (start_conversion) {
        // Failed candidates must fall back, not restart conversion every frame.
        const auto previous = m_gpu_paint_legacy_conversion_attempts.find(key.volume_id);
        if (previous != m_gpu_paint_legacy_conversion_attempts.end() && previous->second == timestamp) return false;
        m_gpu_paint_legacy_conversion_attempts[key.volume_id] = timestamp;
        uint64_t token = 0u;
        if (!gpu_paint_authority_annotation_token(annotation.get_data(), token)) return false;
        if (task) task->cancel();
        m_gpu_paint_entry_imports[mesh_idx] = std::make_shared<GpuPaintAuthorityEntryImport>(
            key, revision, timestamp, token, volume->mesh_ptr(), metric);
        return true;
    }
    if (!task || !task->is_legacy_conversion()) return false;
    if (!task->matches(key, revision, timestamp) || !task->conversion_source_matches(volume->mesh_ptr(), metric) ||
        plater->get_active_snapshot_time() != m_gpu_paint_entry_import_snapshot) {
        task->cancel(); m_gpu_paint_entry_imports[mesh_idx].reset(); return false;
    }
    if (!task->advance(annotation.get_data())) return true;
    auto converted = task->take_conversion();
    m_gpu_paint_entry_imports[mesh_idx].reset(); task.reset();
    if (!converted) {
        PaintProfiling::log_info([&](auto& log) { log << "phase=gpu_paint_legacy_conversion result=rejected"
            << " volume_id=" << key.volume_id << " reason=" << SurfacePaintLegacyApprox::failure_name(converted.failure)
            << " annotation_unchanged=1"; });
        return false;
    }
    try {
        // The allocation lease follows the adopted vectors into Model, keeping
        // the candidate's reservation charged until that annotation is retired.
        auto lease = std::make_shared<SurfacePaintLegacyApprox::Result>(std::move(converted));
        gpu_paint_refresh_host_memory_budget("legacy_conversion_adoption", 0u);
        uint64_t original_token = 0u, converted_token = 0u;
        if (!gpu_paint_authority_annotation_token(annotation.get_data(), original_token) ||
            !gpu_paint_authority_annotation_token(*lease->annotation, converted_token) || original_token == converted_token)
            return false;
        const auto original = checkpoint_gpu_paint_entry(*volume);
        if (!original) return false;
        const auto* selector = m_triangle_selectors[mesh_idx].get();
        std::unique_ptr<TriangleSelectorGUI> candidate = std::make_unique<ConvertedSelector>(*selector, *lease->annotation);
        candidate->set_gpu_fill_mesh_owner(volume->mesh_ptr());
        candidate->set_gpu_fill_enabled(true);
        candidate->set_wireframe_needed(true);
        const auto limit = m_gpu_paint_entry_max_states.find(key.volume_id);
        const auto max_state = limit == m_gpu_paint_entry_max_states.end() ? EnforcerBlockerType::ExtruderMax : limit->second;
        if (!lease->annotation->triangles_to_split.empty() && !candidate->defer_deserialize(*lease->annotation, max_state)) return false;
        candidate->request_update_render_data();
        const auto before_snapshot = plater->get_active_snapshot_time();
        Plater::TakeSnapshot snapshot(plater, "Convert legacy painting", UndoRedo::SnapshotType::GizmoAction);
        const auto after_snapshot = plater->get_active_snapshot_time();
        if (after_snapshot == before_snapshot) { abort_gpu_paint_entry(false); return false; }
        GpuPaintAuthorityProjectReport history_report;
        if (gpu_paint_authority_project_registry(key.annotation_target).record_legacy_conversion(
                key, volume->mesh_ptr(), original, original_token, converted_token,
                plater->undo_redo_stack_active().snapshots(), before_snapshot, after_snapshot, history_report) !=
            GpuPaintAuthorityProjectStatus::Applied) { abort_gpu_paint_entry(false); return false; }
        annotation.set_serialized_prevalidated(std::move(*lease->annotation), true, lease);
        m_triangle_selectors[mesh_idx].swap(candidate);
        m_gpu_paint_entry_import_snapshot = after_snapshot;
        m_gpu_paint_history_snapshot_time = after_snapshot;
        m_gpu_paint_history_snapshot_time_valid = true;
        try { PaintProfiling::log_info([&](auto& log) { log << "phase=gpu_paint_legacy_conversion result=adopted"
            << " volume_id=" << key.volume_id << " tolerance_mm=0.05"
            << " exact_roots=" << lease->metrics.exact_roots << " approximate_roots=" << lease->metrics.approximate_roots
            << " mismatch_mm2=" << lease->metrics.mismatch_mm2 << " elapsed_ms=" << lease->metrics.elapsed_ms
            << " undo_snapshot=1 source_token_reused=0"; }); } catch (...) {}
        m_parent.set_as_dirty(); m_parent.request_extra_frame();
    } catch (const std::exception& failure) {
        if (m_gpu_paint_entry_transaction) abort_gpu_paint_entry(false);
        PaintProfiling::log_info([&](auto& log) { log << "phase=gpu_paint_legacy_conversion result=adoption_rejected reason=" << failure.what(); });
    }
    return false;
} catch (const std::exception& failure) {
    try {
        PaintProfiling::log_info([&](auto& log) { log << "phase=gpu_paint_legacy_conversion result=preparation_rejected reason=" << failure.what(); });
    } catch (...) {}
    return false;
}
} // namespace Slic3r::GUI
