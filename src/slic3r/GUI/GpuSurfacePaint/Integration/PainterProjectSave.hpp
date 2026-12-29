#ifndef slic3r_GUI_GpuPaintPainterProjectSave_hpp_
#define slic3r_GUI_GpuPaintPainterProjectSave_hpp_

#include "../Rendering/SceneOverlayRenderer.hpp"

#include <wx/timer.h>
#include <functional>
#include <memory>

namespace Slic3r::GUI {
class Plater;

// One request per Plater. Publication stays in the painter. Only the synchronous
// export can consume the prepared thumbnails, never an ordinary scene frame.
class GpuPaintProjectSave final : private wxTimer {
public:
    GpuPaintProjectSave() = default;
    ~GpuPaintProjectSave() override;
    static bool applies(Plater& plater);
    bool busy() const { return bool(m_request); }
    bool exporting() const;
    bool thumbnail_failed() const;
    int start(Plater& plater, std::function<int()> save, std::function<void(Plater&)> save_as);
    bool notify_prepare_failure() noexcept;
    bool render(const GLVolume& volume, const Transform3d& view, const Transform3d& projection,
                const std::array<float, 2>& z_range, const std::array<double, 4>& clipping,
                const GpuPaintSceneThumbnailOptions& options);

private:
    struct Request;
    std::shared_ptr<Request> m_request;
    uint64_t m_request_serial = 0;
    void Notify() override;
    int advance();
    void finish(bool failed);
};

} // namespace Slic3r::GUI
#endif
