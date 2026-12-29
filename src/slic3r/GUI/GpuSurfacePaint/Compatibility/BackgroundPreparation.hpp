#ifndef slic3r_GUI_GpuPaintBackgroundPreparation_hpp_
#define slic3r_GUI_GpuPaintBackgroundPreparation_hpp_

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Slic3r::GUI {
// Called only inside disposable optional preparation workers.
inline void gpu_paint_lower_optional_thread_priority() noexcept
{
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
}
}
#endif
