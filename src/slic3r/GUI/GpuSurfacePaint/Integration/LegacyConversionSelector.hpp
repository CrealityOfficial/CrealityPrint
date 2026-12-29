#pragma once

#include "libslic3r/TriangleSelector.hpp"
#include <cstdint>
#include <memory>
#include <functional>

namespace Slic3r::GUI {
class TriangleSelectorGUI;

// CPU-only, before Model/history mutation. The mesh and conservative allocation
// reservation remain owned by the returned selector. Failure leaves input intact.
std::shared_ptr<TriangleSelector> gpu_paint_prepare_legacy_conversion_selector(
    std::shared_ptr<const TriangleMesh> mesh,
    const TriangleSelector::TriangleSplittingData& original,
    uint32_t max_state, const char*& reason,
    uint64_t gpu_headroom_bytes = UINT64_MAX, bool asynchronous_recovery = false,
    const std::function<bool()>& cancelled = {}) noexcept;

// Owner GL thread. The installed selector retains the preparation reservation
// until its actual mutable arrays are destroyed; no painter-side lease cache.
bool gpu_paint_install_legacy_conversion_selector(
    std::unique_ptr<TriangleSelectorGUI>& live,
    const std::shared_ptr<const TriangleMesh>& mesh,
    std::shared_ptr<TriangleSelector> prepared) noexcept;
}
