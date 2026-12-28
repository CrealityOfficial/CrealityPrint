#pragma once
#include <array>
#include <cstdint>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string_view>

namespace Slic3r::GUI {
enum class GpuPaintQueueFailureKind {
    Unknown, Allocation, HostBudget, GpuBudget, Capacity, Timeout,
    Adjacency, InvalidData, SourceChanged, GpuExecution, MemoryBudget, VisibilityOccluded
};

// Project the sample with the current view, never a cached mouse position.
// A point outside the clip volume must not be shown on an unrelated surface.
inline bool gpu_paint_visibility_screen_point(double x, double y, double z, double w,
    float width, float height, float& px, float& py) noexcept
{
    if (!(w > 0. && std::isfinite(w) && std::abs(x) <= w && std::abs(y) <= w && std::abs(z) <= w &&
          width > 0.f && height > 0.f && std::isfinite(width) && std::isfinite(height)))
        return false;
    px = float((1. + x / w) * .5 * width);
    py = float((1. - y / w) * .5 * height);
    return true;
}

// Capture before cancelling workers/session state. Fixed storage also works
// when allocating the queue owner or a preview buffer was the original error.
struct GpuPaintQueueFailure {
    std::array<char, 96> reason{};
    std::array<char, 512> detail{};
    bool memory_snapshot_valid = false;
    uint64_t used_bytes = 0, limit_bytes = 0, requested_bytes = 0;
    void capture(const char* source, const char* explanation = nullptr) noexcept {
        const auto copy = [](auto& out, const char* text) {
            out.fill(0);
            if (text) std::memcpy(out.data(), text, std::min(out.size() - 1u, std::strlen(text)));
        };
        copy(reason, source); copy(detail, explanation);
        memory_snapshot_valid = false;
        used_bytes = limit_bytes = requested_bytes = 0;
    }
    GpuPaintQueueFailureKind kind() const noexcept {
        if (memory_snapshot_valid) return GpuPaintQueueFailureKind::HostBudget;
        const std::string_view text = detail[0] ? detail.data() : reason.data();
        if (text == "visibility_occluded") return GpuPaintQueueFailureKind::VisibilityOccluded;
        const auto has = [text](std::string_view token) { return text.find(token) != text.npos; };
        if (text == "runtime_memory_budget") return GpuPaintQueueFailureKind::MemoryBudget;
        if (has("bad_alloc") || has("bad allocation")) return GpuPaintQueueFailureKind::Allocation;
        const bool gpu = has("gpu") || has("GPU");
        const bool allocation = has("allocation_failed") || has("_allocation");
        if (has("deadline") || has("timeout")) return GpuPaintQueueFailureKind::Timeout;
        if (has("adjacen") || has("neighbor") || has("neighbour") || has("topology") ||
            has("reciprocal") || has("edge index")) return GpuPaintQueueFailureKind::Adjacency;
        const bool limit = has("budget") || has("limit") || has("capacity") || has("/cap") || has(" cap");
        // Scratch can be on either device. A failed GL allocation alone is not proof of low RAM.
        if (limit && gpu) return GpuPaintQueueFailureKind::GpuBudget;
        if (limit && (has("host") || has("Host"))) return GpuPaintQueueFailureKind::HostBudget;
        if (limit) return GpuPaintQueueFailureKind::Capacity;
        if (allocation) return gpu ? GpuPaintQueueFailureKind::GpuExecution : GpuPaintQueueFailureKind::Allocation;
        if (has("source_changed") || has("source changed") || has("transform_changed") ||
            has("instance_changed")) return GpuPaintQueueFailureKind::SourceChanged;
        if (has("invalid") || has("out of range") || has("bounds") || has("semantic_error"))
            return GpuPaintQueueFailureKind::InvalidData;
        if (has("program_unavailable") || has("shader") || has("upload_failed") ||
            has("runtime_failure")) return GpuPaintQueueFailureKind::GpuExecution;
        return GpuPaintQueueFailureKind::Unknown; // Do not invent OOM from generic admission failures.
    }
};
} // namespace Slic3r::GUI
