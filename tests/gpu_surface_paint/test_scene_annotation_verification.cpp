#include "slic3r/GUI/GpuSurfacePaint/Rendering/SceneAnnotationVerificationPolicy.hpp"

#include <iostream>
#include <stdexcept>

using namespace Slic3r::GUI;
using Key = GpuPaintSceneAnnotationVerificationKey;
using Verification = GpuPaintSceneAnnotationVerification;
using Result = Verification::Result;

namespace {
void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

Key make_key(const std::shared_ptr<const void>& geometry)
{
    Key key;
    key.project_id = 7u;
    key.object_id = 83u;
    key.volume_id = 86u;
    key.annotation_id = 90u;
    key.annotation_timestamp = 9u;
    key.published_token = 15198428397981429786ull;
    key.geometry = geometry;
    return key;
}

void check_terminal_mismatch_and_success()
{
    const auto geometry = std::make_shared<const int>(1);
    const auto key = make_key(geometry);
    Verification mismatch(key);
    require(mismatch.result() == Result::Pending && mismatch.matched_token() == 0u,
        "unverified annotation authorized a GPU replacement");
    // The observed Undo value differs from the still-published newer value.
    mismatch.complete(true, 6218447165861353476ull);
    for (unsigned pass = 0u; pass < 128u; ++pass) {
        require(mismatch.key().matches(key) && mismatch.result() == Result::Mismatched &&
            mismatch.matched_token() == 0u &&
            mismatch.computed_token() == 6218447165861353476ull,
            "a completed mismatch became pending or authorized the published Store");
    }
    Verification matched(key);
    matched.complete(true, key.published_token);
    require(matched.result() == Result::Matched &&
        matched.matched_token() == key.published_token,
        "an exact verified annotation did not supply its token");
    Verification launch_failure(key);
    launch_failure.complete(false, 0u);
    require(launch_failure.result() == Result::Invalid && launch_failure.matched_token() == 0u,
        "worker startup/proof failure remained permanently pending or qualified a token");
}

void check_model_and_publication_changes_invalidate()
{
    const auto geometry = std::make_shared<const int>(1);
    const auto key = make_key(geometry);
    auto changed = key;
    ++changed.project_id;
    require(!key.matches(changed), "project change reused a verification");
    changed = key; ++changed.object_id;
    require(!key.matches(changed), "object change reused a verification");
    changed = key; ++changed.volume_id;
    require(!key.matches(changed), "volume change reused a verification");
    changed = key; ++changed.annotation_id;
    require(!key.matches(changed), "replacement annotation reused a verification");
    changed = key; ++changed.annotation_timestamp;
    require(!key.matches(changed), "changed annotation content reused a verification");
    changed = key; ++changed.published_token;
    require(key.same_annotation(changed) && !key.matches(changed),
        "publication changes were not independently fenced from Model content");
    changed = key; changed.published_token = 0u;
    require(!key.matches(changed), "missing publication reused a verification");
    const auto replacement_geometry = std::make_shared<const int>(2);
    changed = key; changed.geometry = replacement_geometry;
    require(!key.matches(changed), "same-version replacement mesh reused a verification");
    changed = key; changed.annotation_timestamp = 0u;
    require(!changed.matches(changed), "unreliable zero timestamp qualified content");
}

void check_stale_worker_completion_and_weak_ownership()
{
    auto geometry = std::make_shared<const int>(1);
    const auto old_key = make_key(geometry);
    auto old_worker = std::make_shared<Verification>(old_key);
    auto current_key = old_key;
    ++current_key.annotation_timestamp;
    auto current_worker = std::make_shared<Verification>(current_key);
    old_worker->complete(true, old_key.published_token);
    require(old_worker->result() == Result::Matched &&
        !old_worker->key().matches(current_key) && current_worker->result() == Result::Pending,
        "stale worker completion qualified a replacement annotation");
    require(geometry.use_count() == 1,
        "verification retained model-sized geometry through a strong owner");
    geometry.reset();
    require(!old_key.matches(old_key) && !current_key.matches(current_key),
        "expired geometry owner retained qualification");
}

void check_current_legacy_cache_qualification()
{
    const auto geometry = std::make_shared<const int>(1);
    const std::weak_ptr<const void> cached_geometry = geometry;
    require(gpu_paint_scene_legacy_cache_current(true, 9u, 9u, cached_geometry, geometry),
        "current Legacy cache could not survive annotation verification");
    require(!gpu_paint_scene_legacy_cache_current(false, 9u, 9u, cached_geometry, geometry) &&
        !gpu_paint_scene_legacy_cache_current(true, 0u, 0u, cached_geometry, geometry) &&
        !gpu_paint_scene_legacy_cache_current(true, 8u, 9u, cached_geometry, geometry),
        "missing or stale Legacy cache was treated as the current Model");
    const auto replaced_geometry = std::make_shared<const int>(2);
    require(!gpu_paint_scene_legacy_cache_current(true, 9u, 9u,
        cached_geometry, replaced_geometry), "Legacy triangles survived replacement geometry");
    // The same raw address under another control block is not the same owner.
    const std::shared_ptr<const void> foreign_owner(geometry.get(), [](const void*) {});
    require(!gpu_paint_scene_geometry_owner_matches(cached_geometry, foreign_owner) &&
        !gpu_paint_scene_legacy_cache_current(true, 9u, 9u, cached_geometry, foreign_owner),
        "raw geometry pointer equality substituted for exact ownership");
    const std::shared_ptr<const void> shared_alias(geometry, geometry.get());
    require(gpu_paint_scene_geometry_owner_matches(cached_geometry, shared_alias),
        "the same immutable shared owner lost cache qualification");
    std::weak_ptr<const void> expired;
    {
        const auto temporary = std::make_shared<const int>(3);
        expired = temporary;
    }
    require(!gpu_paint_scene_legacy_cache_current(true, 9u, 9u, expired, geometry),
        "an expired Legacy mesh owner remained usable");
}
} // namespace

int main() try
{
    check_terminal_mismatch_and_success();
    check_model_and_publication_changes_invalidate();
    check_stale_worker_completion_and_weak_ownership();
    check_current_legacy_cache_qualification();
    std::cout << "scene annotation verification policy passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
