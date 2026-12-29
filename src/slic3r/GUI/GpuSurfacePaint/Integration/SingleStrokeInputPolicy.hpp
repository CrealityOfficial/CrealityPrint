#ifndef slic3r_GUI_GpuPaintSingleStrokeInputPolicy_hpp_
#define slic3r_GUI_GpuPaintSingleStrokeInputPolicy_hpp_

#include <cstdint>

namespace Slic3r::GUI {

enum class GpuPaintInputEvent : uint8_t {
    Other, LeftDown, RightDown, LeftUp, RightUp, Dragging, Moving
};

// A read-only owner-thread snapshot. Display counters and optional compatibility
// prewarming do not determine whether another operation may start.
struct GpuPaintInputActivity {
    uint8_t capturing_buttons = 0;
    bool queue_pending = false;
    bool stroke_active = false;
    bool finalizing = false;
    bool history_pending = false;
    bool conversion_pending = false;
    bool closing = false;
    bool failed = false;

    bool busy() const noexcept {
        return finalizing || history_pending || conversion_pending || closing || failed ||
            ((queue_pending || stroke_active) && capturing_buttons == 0u);
    }
    bool waiting_for_stroke() const noexcept {
        return queue_pending && !capturing_buttons && !history_pending &&
            !conversion_pending && !closing && !failed;
    }
    bool can_begin() const noexcept {
        return !busy() && capturing_buttons == 0u && !queue_pending && !stroke_active;
    }
};

// Rejected physical gestures remain rejected through their matching release,
// even if GPU completion arrives while the mouse button is still held.
class GpuPaintSingleStrokeInputGate {
public:
    static constexpr uint8_t left = 1u;
    static constexpr uint8_t right = 2u;

    bool consume(const GpuPaintInputActivity& activity, GpuPaintInputEvent event,
                 uint8_t buttons_down = 0u) noexcept {
        const uint8_t button = event == GpuPaintInputEvent::LeftDown || event == GpuPaintInputEvent::LeftUp ? left :
            event == GpuPaintInputEvent::RightDown || event == GpuPaintInputEvent::RightUp ? right : 0u;
        if (event == GpuPaintInputEvent::Moving) {
            // An Up may have been delivered to an ImGui panel or another window.
            m_rejected_buttons &= buttons_down;
            return false;
        }
        if (event == GpuPaintInputEvent::LeftDown || event == GpuPaintInputEvent::RightDown) {
            // Ignore duplicate Down without swallowing the accepted stroke's Up.
            if ((activity.capturing_buttons & button) != 0u)
                return true;
            if (!activity.can_begin() || m_rejected_buttons != 0u) {
                m_rejected_buttons |= button;
                return true;
            }
        } else if (event == GpuPaintInputEvent::LeftUp || event == GpuPaintInputEvent::RightUp) {
            if ((activity.capturing_buttons & button) != 0u)
                return false;
            if ((m_rejected_buttons & button) != 0u) {
                m_rejected_buttons &= uint8_t(~button);
                return true;
            }
            return activity.busy();
        } else if (event == GpuPaintInputEvent::Dragging) {
            if ((activity.capturing_buttons & buttons_down) != 0u)
                return false;
            return activity.busy() || m_rejected_buttons != 0u;
        }
        return false;
    }

    // Bind the hint to the sealed queue owner. It expires on completion even
    // without another motion event, and repeat presses cannot stack messages.
    bool request_commit_hint(const GpuPaintInputActivity& activity, uint64_t owner) noexcept {
        if (!owner || owner == m_commit_hint_owner || !activity.waiting_for_stroke()) return false;
        m_commit_hint_owner = owner;
        return true;
    }
    bool commit_hint_visible(const GpuPaintInputActivity& activity, uint64_t owner) const noexcept {
        return owner && owner == m_commit_hint_owner && activity.waiting_for_stroke();
    }

    void reset() noexcept { m_rejected_buttons = 0u; m_commit_hint_owner = 0u; }
    void reject_until_release(uint8_t buttons) noexcept { m_rejected_buttons |= buttons; }
    uint8_t rejected_buttons() const noexcept { return m_rejected_buttons; }

private:
    uint8_t m_rejected_buttons = 0u;
    uint64_t m_commit_hint_owner = 0u;
};

} // namespace Slic3r::GUI
#endif
