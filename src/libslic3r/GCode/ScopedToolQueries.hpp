#pragma once

#include <optional>

namespace Slic3r::ScopedToolQueries {

// Without Texture Mapping, both queries expand configured runtime tools and
// mixed recipes. Wiping may split/tag or regenerate infill paths, but does not
// change those references, recipes or print settings during this planning pass.
// Texture queries also inspect mutable path overrides, so keep them uncached.
template<class Print> bool eligible(const Print& print)
{
    return print.texture_mapping_manager().zone_count() == 0 &&
           !print.texture_mapping_manager().read_only_protected();
}

struct PlanningFrame {
    const void* owner;
    bool enabled;
    std::optional<bool> has_tower;
    std::optional<bool> multiple_tools;
};

// _make_wipe_tower and mark_wiping_extrusions run on the calling thread.
// Never use this TLS scope for process_layer's TBB export workers.
inline thread_local PlanningFrame* current_planning_frame = nullptr;

class PlanningScope {
public:
    template<class Print> explicit PlanningScope(const Print& print)
        : m_frame{&print, eligible(print), {}, {}},
          m_previous(current_planning_frame)
    {
        current_planning_frame = &m_frame;
    }

    ~PlanningScope() noexcept { current_planning_frame = m_previous; }
    PlanningScope(const PlanningScope&) = delete;
    PlanningScope& operator=(const PlanningScope&) = delete;
    PlanningScope(PlanningScope&&) = delete;
    PlanningScope& operator=(PlanningScope&&) = delete;

private:
    PlanningFrame m_frame;
    PlanningFrame* m_previous;
};

template<class Print> PlanningFrame* frame_for(const Print& print)
{
    PlanningFrame* frame = current_planning_frame;
    return frame && frame->owner == &print && frame->enabled ? frame : nullptr;
}

template<class Print> bool has_tower(const Print& print)
{
    PlanningFrame* frame = frame_for(print);
    if (!frame)
        return print.has_wipe_tower();
    // A failed query leaves the cache disengaged and propagates its exception.
    if (!frame->has_tower.has_value())
        frame->has_tower = print.has_wipe_tower();
    return *frame->has_tower;
}

template<class Print> bool use_skeleton_width(const Print& print, bool skeleton_only, bool global_skeleton_wipe)
{
    if (!frame_for(print))
        // Keep evaluation order for complex routing and unscoped callers.
        return !print.has_wipe_tower() && skeleton_only && !global_skeleton_wipe;
    // Do not scan all paths when these cheap conditions already rule it out.
    return skeleton_only && !global_skeleton_wipe && !has_tower(print);
}

template<class Print> bool multiple_tools(const Print& print)
{
    PlanningFrame* frame = frame_for(print);
    if (!frame)
        return print.extruders().size() > 1;
    if (!frame->multiple_tools.has_value())
        frame->multiple_tools = print.extruders().size() > 1;
    return *frame->multiple_tools;
}

} // namespace Slic3r::ScopedToolQueries
