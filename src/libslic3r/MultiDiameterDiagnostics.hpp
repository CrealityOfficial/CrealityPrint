#ifndef slic3r_MultiDiameterDiagnostics_hpp_
#define slic3r_MultiDiameterDiagnostics_hpp_

#include <filesystem>
#include <functional>
#include <iosfwd>
#include <string>
#include <vector>

namespace Slic3r::MultiDiameter {

// Scope around one execution-planning attempt on the calling thread.
class DiagnosticAttempt {
public:
    DiagnosticAttempt() noexcept;
    ~DiagnosticAttempt() noexcept;
    DiagnosticAttempt(const DiagnosticAttempt &) = delete;
    DiagnosticAttempt &operator=(const DiagnosticAttempt &) = delete;

    void archive_rejected() noexcept;

private:
    friend void write_diagnostics(const std::string &, const std::function<void(std::ostream &)> &, bool);
    DiagnosticAttempt *previous = nullptr;
    std::vector<std::filesystem::path> snapshots;
};

// Explicit diagnostics keep each snapshot. A failure can also retain the latest
// snapshot for its label in the application log directory during ordinary slicing.
void write_diagnostics(const std::string &label, const std::function<void(std::ostream &)> &write,
                       bool keep_failure_in_log = false);

} // namespace Slic3r::MultiDiameter

#endif
