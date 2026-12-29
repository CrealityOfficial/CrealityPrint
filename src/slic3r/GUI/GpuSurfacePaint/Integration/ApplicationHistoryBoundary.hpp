#pragma once

#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "ApplicationHistoryRetention.hpp"
#include "LegacyAnnotationConsumerAdmission.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintDomainPreflight.hpp"

namespace Slic3r::GUI {

inline bool gpu_paint_valid_snapshot_annotation(const ModelVolume& volume, SurfacePaintAnnotationTarget target)
{
    const auto& data = volume.surface_paint_annotation(target).get_data();
    if (data.triangles_to_split.empty()) return data.bitstream.empty();
    const auto facets = volume.mesh().facets_count();
    if (!facets || facets > UINT32_MAX) return false;
    SurfacePaintLegacyVolumeInput input;
    input.volume_id = volume.id().id;
    input.facet_count = static_cast<uint32_t>(facets);
    input.legacy_data = &data;
    PaintDomainPreflightReport proof;
    return surface_paint_validate_exact_legacy_volume(input, proof) == PaintDomainPreflightFailure::None &&
           proof.exact_legacy_value_validated;
}

inline bool gpu_paint_valid_model_projection(const Model& model)
{
    for (const auto* object : model.objects) {
        if (!object) return false;
        for (const auto* volume : object->volumes) {
            if (!volume) return false;
            for (auto target : surface_paint_annotation_targets)
                if (!gpu_paint_valid_snapshot_annotation(*volume, target)) return false;
        }
    }
    return !model.objects.empty();
}

// Admission can prune deleted volumes. Speculative recovery and CPU entry
// must not mutate the live graph even when the last channel rejects.
inline bool gpu_paint_verify_projection_owners(const Model& model, GpuPaintLegacyAnnotationConsumerReport& report)
{
    std::array<std::optional<GpuPaintAuthorityProjectRegistry>, 4> candidates;
    std::array<GpuPaintAuthorityProjectRegistry*, 4> registries{};
    for (size_t i = 0; i < candidates.size(); ++i) {
        const auto& registry = gpu_paint_authority_project_registry(surface_paint_annotation_targets[i]);
        registries[i] = &candidates[i].emplace(registry);
    }
    return gpu_paint_admit_model_legacy_annotations(model, registries, report);
}

// A late rollback can restore an already retired owner after Stack::load.
// Only a successful history boundary can issue this receipt. It never owns
// a Page, mesh or history branch, and cannot authorize a newer GPU edit.
class GpuPaintHistoryRecovery {
    friend class GpuPaintHistoryBoundary;
    using Registry = GpuPaintAuthorityProjectRegistry;
    using Key = GpuPaintAuthorityModelVolumeKey;
    using Status = GpuPaintAuthorityProjectStatus;
    struct Item {
        size_t index;
        GpuPaintAuthorityProjectObservation source;
        SurfacePaintAuthorityAdmissionToken admission;
        std::weak_ptr<const TriangleMesh> mesh;
        uint64_t timestamp, token;
    };
    uint64_t m_project = 0;
    size_t m_snapshot = 0;
    std::vector<Item> m_items;
    std::vector<Key> m_retired;

    static bool matches_target(const Model& model, const Item& item)
    {
        const auto& key = item.source.key;
        for (const auto* object : model.objects) {
            if (!object || object->id().id != key.object_id) continue;
            for (const auto* volume : object->volumes) {
                if (!volume || volume->id().id != key.volume_id) continue;
                const auto& annotation = volume->surface_paint_annotation(key.annotation_target);
                uint64_t hash = 0, token = 0;
                return volume->is_model_part() && item.mesh.lock() == volume->mesh_ptr() &&
                    annotation.timestamp() == item.timestamp &&
                    gpu_paint_hierarchy_compatibility_mesh_hash(volume->mesh(), hash) && hash == key.mesh_hash &&
                    gpu_paint_authority_annotation_token(annotation.get_data(), token) && token == item.token &&
                    gpu_paint_valid_snapshot_annotation(*volume, key.annotation_target);
            }
        }
        return false;
    }

public:
    enum class Result { NotApplicable, Recovered, Rejected, AllocationFailure };
    const std::vector<Key>& retired() const noexcept { return m_retired; }
    bool empty() const noexcept { return m_items.empty(); }

    Result recover(const Model& model, size_t snapshot, const std::array<Registry*, 4>& live) try
    {
        m_retired.clear();
        if (empty() || snapshot != m_snapshot || model.id().id != m_project)
            return Result::NotApplicable;

        // Normally commit already removed every old owner. Do not scan the
        // Model, copy registries or touch caches on that path.
        std::array<std::optional<Registry>, 4> candidates;
        std::array<Registry*, 4> staging{};
        std::array<size_t, 4> removed{};
        std::vector<Key> retired;
        for (const auto& item : m_items) {
            const auto& key = item.source.key;
            const auto* registry = live[item.index];
            if (!registry || !registry->on_owner_thread() || registry->annotation_target() != key.annotation_target)
                return Result::Rejected;
            if (!registry->authority_volume_count()) continue;
            SurfacePaintAuthorityAdmissionToken published;
            GpuPaintAuthorityProjectReport report;
            if (registry->admit_volume(item.source, published, report) != Status::Ready ||
                published != item.admission) continue;
            if (!matches_target(model, item)) return Result::Rejected;
            auto& candidate = candidates[item.index];
            if (!candidate) candidate.emplace(*registry);
            if (candidate->forget_volume(m_project, key.object_id, key.volume_id, report) != Status::Applied)
                return Result::Rejected;
            ++removed[item.index];
            retired.push_back(key);
        }
        if (retired.empty()) return Result::NotApplicable;

        // Admission reconciles deleted volumes. Work only on private copies,
        // and never let this repair prune an unrelated owner.
        for (size_t i = 0; i < live.size(); ++i) {
            if (!live[i] || !live[i]->on_owner_thread()) return Result::Rejected;
            if (!candidates[i]) candidates[i].emplace(*live[i]);
            staging[i] = &*candidates[i];
        }
        GpuPaintLegacyAnnotationConsumerReport report;
        if (!gpu_paint_admit_model_legacy_annotations(model, staging, report))
            return report.project_report.core_status == SurfacePaintAuthorityObligationStatus::AllocationFailure ?
                Result::AllocationFailure : Result::Rejected;
        for (size_t i = 0; i < live.size(); ++i)
            if (staging[i]->authority_volume_count() + removed[i] != live[i]->authority_volume_count())
                return Result::Rejected;
        for (size_t i = 0; i < live.size(); ++i)
            if (removed[i]) live[i]->swap(*staging[i]);
        m_retired.swap(retired);
        m_items.clear();
        return Result::Recovered;
    } catch (const std::bad_alloc&) { return Result::AllocationFailure; }
};

// Short-lived, GUI-thread transaction around one synchronous Stack load. A
// reduced gizmo session is an application Model snapshot, not a direction in
// the current painter's Page history. Never infer this permission from a
// failed import, from annotation equality alone, or from a Save request.
class GpuPaintHistoryBoundary {
public:
    using Registries = std::array<GpuPaintAuthorityProjectRegistry*, 4>;
    using Key = GpuPaintAuthorityModelVolumeKey;
    using Status = GpuPaintAuthorityProjectStatus;

    bool capture(const Model& model, Registries registries, GpuPaintApplicationHistoryNavigation navigation) try
    {
        m_armed = false;
        m_records.clear();
        m_changed.clear();
        m_recovery = {};
        if (!navigation.valid || !navigation.crosses_boundary || navigation.source == navigation.target ||
            !model.id().id) return false;
        m_registries = registries;
        m_project = model.id().id;
        m_target = navigation.target;
        for (size_t i = 0; i < registries.size(); ++i) {
            const auto* registry = registries[i];
            if (!registry || !registry->on_owner_thread() ||
                registry->annotation_target() != surface_paint_annotation_targets[i]) return false;
            if (!registry->authority_volume_count()) continue;
            if (registry->project_identity() != m_project) return false;
            for (const auto id : registry->authority_volume_ids()) {
                Record record;
                record.index = i;
                auto& key = record.observation.key;
                key.project_identity = m_project;
                key.volume_id = id;
                key.annotation_target = registry->annotation_target();
                const ModelVolume* volume = find(model, id, key.object_id);
                uint64_t token = 0;
                GpuPaintAuthorityProjectReport report;
                if (!volume || !gpu_paint_hierarchy_compatibility_mesh_hash(volume->mesh(), key.mesh_hash) ||
                    !gpu_paint_authority_annotation_token(
                        volume->surface_paint_annotation(key.annotation_target).get_data(), token) ||
                    registry->observe_volume(key, token, false, record.observation, report) != Status::Ready ||
                    registry->admit_volume(record.observation, record.admission, report) != Status::Ready)
                    return false;
                m_records.emplace_back(std::move(record));
            }
        }
        m_armed = true;
        return true;
    } catch (const std::bad_alloc&) { return false; }

    bool source_restored(const Model& model) const
    {
        if (model.id().id != m_project) return false;
        for (const auto& record : m_records) {
            const auto& key = record.observation.key;
            uint64_t object = 0, hash = 0, token = 0;
            const auto* volume = find(model, key.volume_id, object);
            if (!volume || object != key.object_id ||
                !gpu_paint_hierarchy_compatibility_mesh_hash(volume->mesh(), hash) || hash != key.mesh_hash ||
                !gpu_paint_authority_annotation_token(
                    volume->surface_paint_annotation(key.annotation_target).get_data(), token) ||
                token != record.admission.annotation_token) return false;
        }
        return true;
    }

    bool commit(Model& model, size_t observed_target) try
    {
        if (!m_armed || observed_target != m_target || model.id().id != m_project) return false;
        std::array<std::unique_ptr<GpuPaintAuthorityProjectRegistry>, 4> candidates;
        std::vector<Key> changed;
        GpuPaintHistoryRecovery recovery;
        for (const auto& record : m_records) {
            const auto& key = record.observation.key;
            const auto& registry = *m_registries[record.index];
            SurfacePaintAuthorityAdmissionToken still_published;
            GpuPaintAuthorityProjectReport report;
            if (registry.admit_volume(record.observation, still_published, report) != Status::Ready ||
                still_published != record.admission) return false;

            uint64_t object = 0, hash = 0, token = 0;
            const auto* volume = find(model, key.volume_id, object);
            if (volume) {
                if (!gpu_paint_hierarchy_compatibility_mesh_hash(volume->mesh(), hash) ||
                    !gpu_paint_authority_annotation_token(
                        volume->surface_paint_annotation(key.annotation_target).get_data(), token))
                    return false;
                if (object == key.object_id && hash == key.mesh_hash && token == still_published.annotation_token)
                    continue;
                if (!gpu_paint_valid_snapshot_annotation(*volume, key.annotation_target)) return false;
                if (object == key.object_id && hash == key.mesh_hash) {
                    const auto& annotation = volume->surface_paint_annotation(key.annotation_target);
                    recovery.m_items.push_back({record.index, record.observation, record.admission,
                        volume->mesh_ptr(), annotation.timestamp(), token});
                }
            }
            // A deleted volume, or a validated replacement, no longer belongs
            // to the previous session. Preserve compact conversion receipts.
            auto& candidate = candidates[record.index];
            if (!candidate) candidate = std::make_unique<GpuPaintAuthorityProjectRegistry>(registry);
            if (candidate->forget_volume(m_project, key.object_id, key.volume_id, report) != Status::Applied)
                return false;
            changed.push_back(key);
        }

        // No allocation or callback after the first swap. Application Redo
        // remains in the stack. The next painter imports the exact target.
        for (size_t i = 0; i < candidates.size(); ++i)
            if (candidates[i]) m_registries[i]->swap(*candidates[i]);
        recovery.m_project = m_project;
        recovery.m_snapshot = observed_target;
        m_recovery = std::move(recovery);
        m_changed.swap(changed);
        m_armed = false;
        return true;
    } catch (const std::bad_alloc&) { return false; }

    const std::vector<Key>& changed() const noexcept { return m_changed; }
    GpuPaintHistoryRecovery take_recovery() noexcept { return std::move(m_recovery); }

private:
    struct Record {
        size_t index = 0;
        GpuPaintAuthorityProjectObservation observation;
        SurfacePaintAuthorityAdmissionToken admission;
    };
    static const ModelVolume* find(const Model& model, uint64_t id, uint64_t& object_id)
    {
        for (const auto* object : model.objects) if (object)
            for (const auto* volume : object->volumes)
                if (volume && volume->id().id == id && volume->is_model_part()) {
                    object_id = object->id().id;
                    return volume;
                }
        return nullptr;
    }
    uint64_t m_project = 0;
    size_t m_target = 0;
    bool m_armed = false;
    Registries m_registries{};
    std::vector<Record> m_records;
    std::vector<Key> m_changed;
    GpuPaintHistoryRecovery m_recovery;
};

// A recovery receipt never owns a mesh or copies its split tree. It certifies
// the Model projection, not that later GPU-only edits have been published.
// Only issue it at a verified synchronous application boundary or save gate.
class GpuPaintVerifiedProjection {
    struct Part {
        uint64_t object, volume;
        std::weak_ptr<const TriangleMesh> mesh;
        std::array<uint64_t, 4> epochs{}, tokens{};
    };
    std::vector<Part> m_parts;
    uint64_t m_project = 0;
public:
    void remember(const Model& model) noexcept
    {
        m_project = 0;
        m_parts.clear();
        try {
            for (const auto* object : model.objects) {
                if (!object) return;
                for (const auto* volume : object->volumes) {
                    if (!volume) return;
                    if (!volume->is_model_part()) continue;
                    Part part{object->id().id, volume->id().id, volume->mesh_ptr()};
                    for (size_t i = 0; i < part.tokens.size(); ++i) {
                        const auto& annotation = volume->surface_paint_annotation(surface_paint_annotation_targets[i]);
                        part.epochs[i] = annotation.timestamp();
                        if (!gpu_paint_authority_annotation_token(annotation.get_data(), part.tokens[i])) return;
                    }
                    m_parts.emplace_back(std::move(part));
                }
            }
            if (!m_parts.empty()) m_project = model.id().id;
        } catch (const std::bad_alloc&) { m_parts.clear(); }
    }

    bool matches(const Model& model) const
    {
        if (!m_project || m_project != model.id().id) return false;
        size_t count = 0;
        for (const auto* object : model.objects) {
            if (!object) return false;
            for (const auto* volume : object->volumes) {
                if (!volume) return false;
                if (!volume->is_model_part()) continue;
                if (count == m_parts.size()) return false;
                const Part& part = m_parts[count++];
                if (object->id().id != part.object || volume->id().id != part.volume ||
                    part.mesh.lock() != volume->mesh_ptr()) return false;
                for (size_t i = 0; i < part.tokens.size(); ++i) {
                    const auto& annotation = volume->surface_paint_annotation(surface_paint_annotation_targets[i]);
                    uint64_t token = 0;
                    if (annotation.timestamp() != part.epochs[i] ||
                        !gpu_paint_authority_annotation_token(annotation.get_data(), token) ||
                        token != part.tokens[i]) return false;
                }
            }
        }
        return count == m_parts.size();
    }
};

// Only the open painter can have Page-only redo beyond its imported
// baseline. A closed gizmo's actions have already been reduced into Model
// snapshots. Retain one branch until it is consumed or a new edit forks it.
struct GpuPaintSuspendedHistory {
    struct Page {
        std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
        GpuPaintCanonicalPageHistorySnapshot history;
    };
    std::unique_ptr<GpuPaintAuthorityProjectRegistry> registry;
    GpuPaintVerifiedProjection projection;
    size_t origin = 0;
    uint64_t object = 0;
    std::map<size_t, uint64_t> transitions;
    GpuPaintApplicationHistoryProofs proofs;
    std::vector<Page> pages;

    bool current(const Model& model, size_t snapshot) const
    {
        if (!registry || snapshot != origin || pages.empty() || !projection.matches(model)) return false;
        for (const auto& page : pages)
            if (!page.owner || !page.owner->page_history_snapshot_is_current(page.history)) return false;
        return true;
    }
};

} // namespace Slic3r::GUI
