#pragma once

#include <algorithm>
#include <cstddef>
#include <memory>

namespace Slic3r {
class GCode;
class SeamPlacer;
class LayerTools;

// The owner outlives its timing candidates and is never shared between exports.
// Cache pre-filter layer text and intermediate overhang speeds. Pressure, cooling, time and final
// receiver checks run on each candidate in their normal order.
class IdlePurgeReplay
{
public:
    // The limit covers raw G-code and both serialized signatures. If a
    // layer does not fit it is generated normally on the following pass.
    explicit IdlePurgeReplay(std::size_t max_bytes = 256u * 1024u * 1024u);
    std::size_t cached_bytes() const;
    ~IdlePurgeReplay();
    IdlePurgeReplay(const IdlePurgeReplay&) = delete;
    IdlePurgeReplay& operator=(const IdlePurgeReplay&) = delete;

    void attach(GCode& candidate, SeamPlacer* prepared = nullptr, std::size_t previous_moves = 0);
    // With a tower, count each layer with replayed model text only once.
    // Tool changes and tower visits are always emitted by the live generator.
    std::size_t reused_layers() const { return m_reused; }

    // Recipe availability is project-wide. Reuse depends on the paths in the layer.
    static bool uses_mixed_paths(const LayerTools& tools);

    // Half-open task interval. The two extra layers are a minimum guard.
    // Continue generating past end until the live entry state matches.
    struct Window {
        std::size_t first, end;
        bool contains(std::size_t layer) const { return layer >= first && layer < end; }
    };
    static Window expand(std::size_t size, std::size_t first, std::size_t end)
    {
        if (first >= end) return {size, size};
        return {first > 2 ? first - 2 : 0, end + std::min<std::size_t>(2, size - end)};
    }

private:
    friend class GCode;
    friend class Print;
    // Only Print can guarantee the previous model contours are frozen between
    // timing candidates. A full replan invalidates all borrowed layer keys.
    void attach_timing(GCode& candidate, SeamPlacer* prepared, std::size_t previous_moves);
    void invalidate_motion();
    struct Cache;
    std::unique_ptr<Cache> m_cache;
    std::size_t m_reused = 0;
    std::size_t m_previous_moves = 0;
    bool m_prepared_seams = false;
};
} // namespace Slic3r
