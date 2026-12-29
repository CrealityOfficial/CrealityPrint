#pragma once

#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.hpp"
#include <array>
#include <optional>

namespace Slic3r::GUI::PageHoverTest {

struct HistoryRecoveryProbe {
    uint64_t project = 0;
    unsigned injected = 0, recovered = 0;
};

inline HistoryRecoveryProbe& history_recovery_for_test()
{
    static HistoryRecoveryProbe probe;
    return probe;
}

// Simulate a late rollback after a real Stack load and verified retirement.
// Deliberately retain only the old registry, never modify Model or history.
class HistoryRollbackProbe {
    std::array<std::optional<GpuPaintAuthorityProjectRegistry>, 4> m_before;
public:
    explicit HistoryRollbackProbe(uint64_t project)
    {
        if (!project || history_recovery_for_test().project != project) return;
        for (size_t i = 0; i < m_before.size(); ++i) {
            const auto& live = gpu_paint_authority_project_registry(surface_paint_annotation_targets[i]);
            if (live.authority_volume_count()) m_before[i].emplace(live);
        }
    }
    void restore(const std::vector<GpuPaintAuthorityModelVolumeKey>& changed)
    {
        for (const auto& key : changed) {
            for (auto& old : m_before) {
                if (!old || old->annotation_target() != key.annotation_target) continue;
                gpu_paint_authority_project_registry(key.annotation_target).swap(*old);
                auto& probe = history_recovery_for_test();
                probe.project = 0;
                ++probe.injected;
                return;
            }
        }
    }
};

} // namespace Slic3r::GUI::PageHoverTest
