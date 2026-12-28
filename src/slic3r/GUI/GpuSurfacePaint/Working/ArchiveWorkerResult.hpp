#ifndef slic3r_GUI_GpuPaintArchiveWorkerResult_hpp_
#define slic3r_GUI_GpuPaintArchiveWorkerResult_hpp_

#include <future>
#include <memory>
#include <utility>

namespace Slic3r::GUI {

// The owner consumes a result once; completion observers only test readiness.
// Invalidate before get(), including its exceptional path, so checkpoint replay
// and memory-pressure recovery keep the original std::future semantics. Move
// the payload out of its box: an observer may retain the shared future, but it
// must not retain the prepared archive while the owner replays or reclaims it.
template<class T>
T gpu_paint_take_archive_worker_result(std::shared_future<std::unique_ptr<T>>& pending)
{
    auto completed = std::exchange(pending, {});
    const auto& box = completed.get();
    if (!box) throw std::future_error(std::future_errc::broken_promise);
    return std::move(*box);
}

} // namespace Slic3r::GUI
#endif
