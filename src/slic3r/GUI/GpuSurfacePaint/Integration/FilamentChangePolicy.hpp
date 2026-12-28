#ifndef slic3r_GUI_GpuPaintFilamentChangePolicy_hpp_
#define slic3r_GUI_GpuPaintFilamentChangePolicy_hpp_

#include "SingleStrokeInputPolicy.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintPaletteAppend.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

namespace Slic3r::GUI {

enum class GpuPaintFilamentChangeRoute {
    Rejected,
    PaletteAppend,
    RemapBoundary,
    AlreadyClaimed
};

// Read-only range check shared by palette append and the inverse tail check.
// The model includes unselected parts and objects on other plates.
template<class ModelType>
inline bool gpu_paint_model_fits_physical_palette(const ModelType& model,
    const SurfacePaintPhysicalPaletteAppend& range)
{
    bool has_part = false;
    for (const auto* object : model.objects) {
        if (!object)
            return false;
        for (const auto* volume : object->volumes) {
            if (!volume)
                return false;
            if (!volume->is_model_part())
                continue;
            has_part = true;
            if (!volume->mmu_palette_append_preserves_annotation(range))
                return false;
        }
    }
    return has_part;
}

// Deletion still publishes the current Page, applies its real ID map and
// resets Undo. Only the editor's resources may survive. The inverse append
// below proves the smaller prefix fits, never authorizes an append mutation.
template<class ModelType>
inline bool gpu_paint_unused_physical_tail(const ModelType& model, size_t count,
    bool physical_only, bool publication_current, bool history_free)
{
    return count > 1u && physical_only && publication_current && history_free &&
        gpu_paint_model_fits_physical_palette(model, {count - 1u, count});
}

// Captured on the canvas owner thread when the posted request actually runs.
// An unpublished native Page alone is not busy: an ordinary physical append
// keeps its material IDs and never consumes the legacy annotation projection.
struct GpuPaintFilamentChangeContext {
    bool scope_valid = false;
    GpuPaintInputActivity input;
    bool project_publication_pending = false;
    bool add = false;
    bool virtual_slots_present = false;
    bool annotation_preserved = false;
};

inline GpuPaintFilamentChangeRoute gpu_paint_filament_change_route(
    const GpuPaintFilamentChangeContext& context) noexcept
{
    if (!context.scope_valid || !context.input.can_begin() || context.project_publication_pending)
        return GpuPaintFilamentChangeRoute::Rejected;
    return context.add && !context.virtual_slots_present && context.annotation_preserved ?
        GpuPaintFilamentChangeRoute::PaletteAppend : GpuPaintFilamentChangeRoute::RemapBoundary;
}

// The canvas owns the pending request, independently of GPU resource epochs.
// A rejected callback may release only its own token; shutdown invalidates it
// before a later request can begin. This gate does not allocate or mutate paint.
class GpuPaintFilamentChangeRequestGate {
public:
    using Token = uint64_t;

    Token begin() noexcept
    {
        if (pending())
            return 0u;
        m_pending = next_token();
        return m_pending;
    }
    bool complete(Token token) noexcept
    {
        if (!owns(token))
            return false;
        m_pending = 0u;
        return true;
    }
    bool owns(Token token) const noexcept
    { return token != 0u && token == m_pending; }
    bool pending() const noexcept { return m_pending != 0u; }
    void cancel() noexcept
    {
        m_pending = 0u;
        (void)next_token();
    }

private:
    Token next_token() noexcept
    {
        ++m_sequence;
        if (m_sequence == 0u)
            ++m_sequence;
        return m_sequence;
    }
    Token m_sequence = 0u;
    Token m_pending = 0u;
};

struct GpuPaintFilamentChangeCallbacks {
    std::function<GpuPaintFilamentChangeContext()> observe;
    std::function<void()> append_palette;
    std::function<void()> remap_boundary;
};

// Copies of one posted UI action share a terminal claim. Observation happens
// after that claim and immediately before dispatch; it cannot start a producer.
// Each mutation callback still owns its existing live-scope checks at execution.
class GpuPaintFilamentChangeAction {
public:
    explicit GpuPaintFilamentChangeAction(GpuPaintFilamentChangeCallbacks callbacks)
        : m_state(std::make_shared<State>(std::move(callbacks))) {}

    GpuPaintFilamentChangeRoute dispatch() const
    {
        const auto state = m_state;
        if (!state)
            return GpuPaintFilamentChangeRoute::Rejected;
        if (state->claimed.exchange(true, std::memory_order_acq_rel))
            return GpuPaintFilamentChangeRoute::AlreadyClaimed;
        const auto& callbacks = state->callbacks;
        if (!callbacks.observe)
            return GpuPaintFilamentChangeRoute::Rejected;
        const auto route = gpu_paint_filament_change_route(callbacks.observe());
        if (route == GpuPaintFilamentChangeRoute::PaletteAppend && callbacks.append_palette)
            callbacks.append_palette();
        else if (route == GpuPaintFilamentChangeRoute::RemapBoundary && callbacks.remap_boundary)
            callbacks.remap_boundary();
        else
            return GpuPaintFilamentChangeRoute::Rejected;
        return route;
    }

private:
    struct State {
        explicit State(GpuPaintFilamentChangeCallbacks value) : callbacks(std::move(value)) {}
        GpuPaintFilamentChangeCallbacks callbacks;
        std::atomic<bool> claimed {false};
    };
    std::shared_ptr<State> m_state;
};

} // namespace Slic3r::GUI

#endif
