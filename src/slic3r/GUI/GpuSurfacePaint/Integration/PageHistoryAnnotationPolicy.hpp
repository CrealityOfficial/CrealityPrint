#pragma once

#include "../Authority/AuthorityProjectRegistry.hpp"
#include "../Compatibility/HierarchyCompatibilityBridge.hpp"

namespace Slic3r::GUI {

// These classify actual annotation/checkpoint preparation results, never GPU
// polling duration. A permanent proof mismatch cannot improve on another frame;
// a producer/quota/allocation transition remains explicitly retryable.
inline GpuPaintHierarchyCompatibilityAdmission gpu_paint_page_history_annotation_project_admission(
    const GpuPaintAuthorityProjectReport& report) noexcept
{
    if (report.status == GpuPaintAuthorityProjectStatus::Ready ||
        report.status == GpuPaintAuthorityProjectStatus::Applied)
        return GpuPaintHierarchyCompatibilityAdmission::Ready;
    if (report.core_status == SurfacePaintAuthorityObligationStatus::AllocationFailure ||
        report.core_status == SurfacePaintAuthorityObligationStatus::PendingWork)
        return GpuPaintHierarchyCompatibilityAdmission::Deferred;
    return GpuPaintHierarchyCompatibilityAdmission::Rejected;
}

inline GpuPaintHierarchyCompatibilityAdmission gpu_paint_page_history_annotation_compatibility_admission(
    GpuPaintHierarchyCompatibilityStatus status) noexcept
{
    if (status == GpuPaintHierarchyCompatibilityStatus::Published)
        return GpuPaintHierarchyCompatibilityAdmission::Ready;
    if (status == GpuPaintHierarchyCompatibilityStatus::PendingWork ||
        status == GpuPaintHierarchyCompatibilityStatus::BudgetExceeded)
        return GpuPaintHierarchyCompatibilityAdmission::Deferred;
    return GpuPaintHierarchyCompatibilityAdmission::Rejected;
}

// Before any Page compatibility publication, an implicit/CPU-origin route may
// legitimately lack a registered Page checkpoint. Preserve only that existing
// local-empty contract; registered Published failures must prove their target.
inline bool gpu_paint_page_history_annotation_unpublished_predecessor_allowed(
    bool local_owner_empty, const GpuPaintAuthorityProjectReport& checkpoint,
    const GpuPaintAuthorityProjectReport& cpu_origin) noexcept
{
    if (!local_owner_empty) return false;
    if (checkpoint.status == GpuPaintAuthorityProjectStatus::CoreRejected &&
        checkpoint.core_status == SurfacePaintAuthorityObligationStatus::PublicationRequired)
        return true;
    // No registered Page may still mean a real Published CPU Store. Its actual
    // annotation token must pass core admission; NotApplicable alone is no seal.
    return checkpoint.status == GpuPaintAuthorityProjectStatus::NotApplicable &&
        (cpu_origin.status == GpuPaintAuthorityProjectStatus::Ready ||
         cpu_origin.status == GpuPaintAuthorityProjectStatus::NotApplicable ||
         (cpu_origin.status == GpuPaintAuthorityProjectStatus::CoreRejected &&
          cpu_origin.core_status == SurfacePaintAuthorityObligationStatus::PublicationRequired));
}

inline bool gpu_paint_page_history_annotation_automatic_retry(
    GpuPaintHierarchyCompatibilityAdmission admission) noexcept
{
    return admission != GpuPaintHierarchyCompatibilityAdmission::Rejected;
}

} // namespace Slic3r::GUI
