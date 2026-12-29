#include "libslic3r/SurfacePaint/SurfacePaintAuthorityObligationRegistry.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/FilamentRemapBoundary.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityRuntimeRestore.hpp"

#include <cstdlib>
#include <iostream>
#include <new>
#include <stdexcept>
#include <vector>

// Reject real heap allocation only during retirement, after all records exist.
static bool reject_allocation = false;
static size_t allocation_attempts = 0u;
void* operator new(size_t bytes)
{
    if (reject_allocation) {
        ++allocation_attempts;
        throw std::bad_alloc();
    }
    if (void* value = std::malloc(bytes == 0u ? 1u : bytes)) return value;
    throw std::bad_alloc();
}
void operator delete(void* value) noexcept { std::free(value); }
void operator delete(void* value, size_t) noexcept { std::free(value); }
void* operator new[](size_t bytes) { return ::operator new(bytes); }
void operator delete[](void* value) noexcept { ::operator delete(value); }
void operator delete[](void* value, size_t) noexcept { ::operator delete(value); }

using namespace Slic3r;
using namespace Slic3r::GUI;
using Status = SurfacePaintAuthorityObligationStatus;
static void require(bool ok, const char* reason)
{
    if (!ok) throw std::runtime_error(reason);
}

static void allocation_free_retirement()
{
    SurfacePaintAuthorityObligationRegistry registry;
    for (uint64_t volume_id : {1u, 2u, 3u}) {
        SurfacePaintAuthorityClaim claim;
        claim.volume_id = volume_id;
        claim.mesh_hash = 123u;
        claim.store_revision = {1u, 1u, 11u, 10u};
        claim.store_identity.identity_version = kSurfacePaintSparseStructuralHashVersion;
        claim.store_identity.visible_hash = claim.store_identity.structure_hash = 42u;
        require(registry.claim(claim) == Status::Applied, "prepare real authority records");
    }
    SurfacePaintAuthorityObligationRecord kept_before;
    require(registry.query(2u, kept_before) == Status::Ready, "capture retained record");

    reject_allocation = true;
    const auto bad_mesh = registry.remove_volume(3u, 456u);
    const auto missing = registry.remove_volume(4u, 123u);
    const auto invalid = registry.remove_volume(kSurfacePaintAuthorityInvalidVolumeId, 123u);
    const auto first = registry.remove_volume(1u, 123u);
    const auto second = registry.remove_volume(3u, 123u);
    reject_allocation = false;

    require(bad_mesh == Status::MeshMismatch && missing == Status::VolumeNotFound &&
        invalid == Status::InvalidInput, "retirement must retain identity validation");
    require(first == Status::Applied && second == Status::Applied,
        "post-remap retirement must succeed even when every allocation is rejected");
    require(allocation_attempts == 0u, "retirement must not copy the registry");
    SurfacePaintAuthorityObligationRecord kept_after;
    require(registry.size() == 1u && registry.query(2u, kept_after) == Status::Ready &&
        kept_after == kept_before, "unaffected authority must remain byte-for-byte equivalent");
    require(registry.query(1u, kept_after) == Status::VolumeNotFound &&
        registry.query(3u, kept_after) == Status::VolumeNotFound, "both changed volumes retired");
    std::cout << "Authority remap retirement: zero allocations; identity guards and unrelated record retained" << std::endl;
}

static void remap_preserves_other_authorities()
{
    Model model;
    auto* object = model.add_object();
    const TriangleMesh mesh = make_cube(2., 2., 2.);
    for (unsigned i = 0u; i < 3u; ++i) {
        auto* volume = object->add_volume(mesh);
        TriangleSelector selector(mesh);
        selector.set_facet(0, EnforcerBlockerType(i == 1u ? 2 : 7));
        volume->mmu_segmentation_facets.set_serialized(selector.serialize());
    }
    struct Retained {
        GpuPaintAuthorityRuntimeRestoreRequest request;
        SurfacePaintAuthorityAdmissionToken token;
        ModelVolume* volume;
        size_t timestamp;
    };
    std::vector<Retained> retained;
    const auto admission = [](const GpuPaintAuthorityRuntimeRestoreRequest& request, const ModelVolume& volume) {
        auto& registry = gpu_paint_authority_project_registry(request.key.annotation_target);
        GpuPaintAuthorityProjectReport report;
        GpuPaintAuthorityProjectObservation observation;
        uint64_t annotation_token = 0u;
        SurfacePaintAuthorityAdmissionToken token;
        require(gpu_paint_authority_annotation_token(volume.surface_paint_annotation(request.key.annotation_target).get_data(),
            annotation_token) && registry.observe_volume(request.key, annotation_token, false, observation, report) ==
                GpuPaintAuthorityProjectStatus::Ready && registry.admit_volume(observation, token, report) ==
                GpuPaintAuthorityProjectStatus::Ready, "retained authority must still admit the exact annotation");
        return token;
    };
    for (auto target : {SurfacePaintAnnotationTarget::MmuSegmentation, SurfacePaintAnnotationTarget::FdmSupports,
                       SurfacePaintAnnotationTarget::Seam, SurfacePaintAnnotationTarget::FuzzySkin}) {
        auto& registry = gpu_paint_authority_project_registry(target);
        GpuPaintAuthorityProjectReport report;
        require(registry.reset_project(model.id().id, report) == GpuPaintAuthorityProjectStatus::Applied, "project scope");
        const size_t count = target == SurfacePaintAnnotationTarget::MmuSegmentation ? 3u : 1u;
        for (size_t i = 0u; i < count; ++i) {
            auto* volume = object->volumes[i];
            auto& annotation = volume->surface_paint_annotation(target);
            if (target != SurfacePaintAnnotationTarget::MmuSegmentation) {
                TriangleSelector selector(mesh);
                selector.set_facet(1, EnforcerBlockerType(1));
                annotation.set_serialized(selector.serialize());
            }
            GpuPaintAuthorityRuntimeRestoreRequest request;
            request.rollout_stage = GpuPaintHierarchyRolloutStage::HierarchyAuthority;
            request.key.annotation_target = target;
            request.key.project_identity = model.id().id;
            request.key.object_id = object->id().id;
            request.key.volume_id = volume->id().id;
            require(gpu_paint_hierarchy_compatibility_mesh_hash(mesh, request.key.mesh_hash), "mesh identity");
            request.facet_count = uint32_t(mesh.facets_count());
            request.new_epoch_revision = {1u, 1u, 10u, 0u};
            request.structural_node_budget = 1024u;
            GpuPaintAuthorityRuntimeRestoreCandidate imported;
            GpuPaintAuthorityRuntimeRestoreReport import_report;
            require(gpu_paint_prepare_authority_runtime_restore(registry, mesh, annotation, request, imported, import_report) ==
                GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported && imported.private_registry &&
                import_report.published_registry_proof, "real exact import must create Published authority");
            registry.swap(*imported.private_registry);
            if (target != SurfacePaintAnnotationTarget::MmuSegmentation || i == 1u)
                retained.push_back({request, admission(request, *volume), volume, annotation.timestamp()});
        }
    }
    const auto original_epoch = object->volumes[0]->mmu_segmentation_facets.timestamp();
    // The GUI has already created its process-lifetime coordinator during
    // painter close/admission. Fault injection starts at remap preparation.
    require(gpu_paint_project_page_state(model.id().id) == GpuPaintProjectPageState::NotRequired,
        "establish the already-closed production session before allocation rejection");
    reject_allocation = true;
    const auto rejected = gpu_paint_prepare_filament_remap(model);
    reject_allocation = false;
    require(!rejected && allocation_attempts > 0u &&
        object->volumes[0]->mmu_segmentation_facets.timestamp() == original_epoch &&
        gpu_paint_authority_project_registry(SurfacePaintAnnotationTarget::MmuSegmentation).authority_volume_count() == 3u,
        "preflight allocation failure must preserve annotation and every owner");
    const auto boundary = gpu_paint_prepare_filament_remap(model);
    require(boundary.has_value(), "published remap preflight");
    Model other_project;
    require(!gpu_paint_prepare_filament_remap(other_project) &&
        !gpu_paint_finish_filament_remap(other_project, *boundary), "wrong project must reject without retirement");
    require(gpu_paint_authority_project_registry(SurfacePaintAnnotationTarget::MmuSegmentation).authority_volume_count() == 3u,
        "rejected boundary must preserve every MMU authority");
    for (auto* volume : object->volumes)
        volume->remap_mmu_painting_states({1u, 2u, 3u, 4u, 5u, 6u, 0u});
    require(gpu_paint_finish_filament_remap(model, *boundary), "real annotation remap retirement");
    for (const auto& expected : retained) {
        require(gpu_paint_authority_project_registry(expected.request.key.annotation_target).authority_volume_count() == 1u &&
            admission(expected.request, *expected.volume) == expected.token &&
            expected.volume->surface_paint_annotation(expected.request.key.annotation_target).timestamp() == expected.timestamp,
            "unchanged MMU and support/seam/fuzzy owners and Published tokens must survive");
    }
    for (const auto& expected : retained) {
        GpuPaintAuthorityProjectReport report;
        gpu_paint_authority_project_registry(expected.request.key.annotation_target).clear_project(model.id().id, report);
    }
    std::cout << "Remap boundary: two changed owners retired; unchanged MMU and three other channels retained\n";
}

int main() try {
    std::cout << "Running allocation-free retirement" << std::endl;
    allocation_free_retirement();
    std::cout << "Running remap authority preservation" << std::endl;
    remap_preserves_other_authorities();
    return 0;
} catch (const std::exception& error) {
    reject_allocation = false;
    std::cerr << error.what() << " (allocation_attempts=" << allocation_attempts << ")\n";
    return 1;
}
