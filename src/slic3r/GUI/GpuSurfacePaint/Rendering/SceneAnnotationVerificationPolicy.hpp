#ifndef slic3r_GUI_GpuPaintSceneAnnotationVerificationPolicy_hpp_
#define slic3r_GUI_GpuPaintSceneAnnotationVerificationPolicy_hpp_

#include <atomic>
#include <cstdint>
#include <memory>
#include <utility>

namespace Slic3r::GUI {

inline bool gpu_paint_scene_geometry_owner_matches(
    const std::weak_ptr<const void>& cached_geometry,
    const std::shared_ptr<const void>& current_geometry) noexcept
{
    const auto owner = cached_geometry.lock();
    return owner && current_geometry && owner.get() == current_geometry.get() &&
        !owner.owner_before(current_geometry) && !current_geometry.owner_before(owner);
}

// Content qualification is independent of the optional scene GL resources.
// A weak geometry owner avoids retaining a mesh or accepting an expired owner
// whose address a later mesh could reuse.
struct GpuPaintSceneAnnotationVerificationKey {
    uint64_t project_id = 0u, object_id = 0u, volume_id = 0u;
    uint64_t annotation_id = 0u, annotation_timestamp = 0u;
    uint64_t published_token = 0u;
    std::weak_ptr<const void> geometry;

    bool same_annotation(const GpuPaintSceneAnnotationVerificationKey& current) const noexcept
    {
        return annotation_timestamp != 0u &&
            project_id == current.project_id && object_id == current.object_id &&
            volume_id == current.volume_id && annotation_id == current.annotation_id &&
            annotation_timestamp == current.annotation_timestamp &&
            gpu_paint_scene_geometry_owner_matches(geometry, current.geometry.lock());
    }

    bool matches(const GpuPaintSceneAnnotationVerificationKey& current) const noexcept
    {
        return published_token != 0u && published_token == current.published_token &&
            same_annotation(current);
    }
};

class GpuPaintSceneAnnotationVerification {
public:
    enum class Result : uint8_t { Pending, Matched, Mismatched, Invalid };

    explicit GpuPaintSceneAnnotationVerification(GpuPaintSceneAnnotationVerificationKey key)
        : m_key(std::move(key)) {}

    const GpuPaintSceneAnnotationVerificationKey& key() const noexcept { return m_key; }

    // One worker publishes its private copied annotation result. It never reads
    // the live Model, a scene entry, or any GL resources.
    void complete(bool valid, uint64_t token) noexcept
    {
        m_computed_token = token;
        m_computed_valid = valid;
        m_ready.store(true, std::memory_order_release);
    }

    Result result() const noexcept
    {
        if (!m_ready.load(std::memory_order_acquire)) return Result::Pending;
        if (!m_computed_valid || m_key.published_token == 0u) return Result::Invalid;
        return m_computed_token == m_key.published_token ? Result::Matched : Result::Mismatched;
    }

    uint64_t computed_token() const noexcept
    {
        return m_ready.load(std::memory_order_acquire) ? m_computed_token : 0u;
    }

    uint64_t matched_token() const noexcept
    {
        return result() == Result::Matched ? m_computed_token : 0u;
    }

private:
    const GpuPaintSceneAnnotationVerificationKey m_key;
    std::atomic<bool> m_ready{false};
    uint64_t m_computed_token = 0u;
    bool m_computed_valid = false;
};

// Only annotation verification may retain and draw this current Model cache.
// Page staging and successful GPU replacement keep their usual release policy.
inline bool gpu_paint_scene_legacy_cache_current(bool cache_present,
    uint64_t cached_timestamp, uint64_t current_timestamp,
    const std::weak_ptr<const void>& cached_geometry,
    const std::shared_ptr<const void>& current_geometry) noexcept
{
    return cache_present && cached_timestamp != 0u && cached_timestamp == current_timestamp &&
        gpu_paint_scene_geometry_owner_matches(cached_geometry, current_geometry);
}

} // namespace Slic3r::GUI

#endif
