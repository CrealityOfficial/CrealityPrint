#ifndef slic3r_GUI_GpuPaintRecoveryCopy_hpp_
#define slic3r_GUI_GpuPaintRecoveryCopy_hpp_

#include <boost/filesystem/path.hpp>
#include <string>

namespace Slic3r {
class Model;
struct StoreParams;

namespace GUI {
// The caller must first prove that the snapshot is the desired paint revision.
// Only config, plate_data_list, project_presets and project are borrowed from params.
// A recovery copy is a new native project, never a save of the open document.
bool gpu_paint_write_verified_recovery_copy(
    const Model& verified_model, const StoreParams& params,
    const boost::filesystem::path& destination, std::string& failure_reason,
    const boost::filesystem::path& source_auxiliaries) noexcept;
} // namespace GUI
} // namespace Slic3r
#endif
