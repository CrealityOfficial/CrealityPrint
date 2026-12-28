#include "MultiDiameterDiagnostics.hpp"
#include "Utils.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/log/trivial.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>

namespace Slic3r::MultiDiameter {

namespace {
thread_local DiagnosticAttempt *current_attempt = nullptr;

auto diagnostics_directory() noexcept
{
#ifdef _WIN32
    return _wgetenv(L"CREALITY_K3_DIAGNOSTICS_DIR");
#else
    return std::getenv("CREALITY_K3_DIAGNOSTICS_DIR");
#endif
}
} // namespace

DiagnosticAttempt::DiagnosticAttempt() noexcept : previous(current_attempt)
{
    const auto *directory = diagnostics_directory();
    if (directory && *directory) current_attempt = this;
}

DiagnosticAttempt::~DiagnosticAttempt() noexcept
{
    current_attempt = previous;
}

void DiagnosticAttempt::archive_rejected() noexcept
{
    if (snapshots.empty()) return;
    try {
        const auto name = boost::filesystem::unique_path("rejected-%%%%%%%%-%%%%%%%%-%%%%%%%%").string();
        for (const auto &source : snapshots) {
            const auto archive = source.parent_path() / name;
            std::error_code error;
            std::filesystem::create_directory(archive, error);
            if (!error)
                std::filesystem::rename(source, archive / source.filename(), error);
            if (error)
                BOOST_LOG_TRIVIAL(warning) << "[K3 diagnostics] could not archive " << source << ": " << error.message();
        }
        snapshots.clear();
    } catch (const std::exception &error) {
        BOOST_LOG_TRIVIAL(warning) << "[K3 diagnostics] could not archive rejected attempt: " << error.what();
    }
}

void write_diagnostics(const std::string &label, const std::function<void(std::ostream &)> &write, bool keep_failure_in_log)
{
    const auto *directory = diagnostics_directory();
    const bool explicit_directory = directory && *directory;
    if (!explicit_directory && (!keep_failure_in_log || data_dir().empty()))
        return;

    std::filesystem::path temporary;
    try {
        const auto root = explicit_directory ? std::filesystem::path(directory) : std::filesystem::u8path(data_dir()) / "log";
        std::filesystem::create_directories(root);
        const auto suffix = boost::filesystem::unique_path("%%%%%%%%-%%%%%%%%-%%%%%%%%").string();
        const auto filename = explicit_directory ? label + "-" + suffix : label;
        const auto destination = root / (filename + ".json");
        temporary = root / (label + "-" + suffix + ".json.tmp");
        std::ofstream out;
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out.open(temporary, std::ios::binary);
        out.imbue(std::locale::classic());
        out << std::setprecision(std::numeric_limits<double>::max_digits10);
        write(out);
        out.close();
        std::filesystem::rename(temporary, destination);
        if (keep_failure_in_log)
            BOOST_LOG_TRIVIAL(error) << "[K3 diagnostics] " << label << " saved to " << destination;
        if (current_attempt && explicit_directory)
            current_attempt->snapshots.push_back(destination);
    } catch (const std::exception &error) {
        std::error_code ignored;
        if (!temporary.empty())
            std::filesystem::remove(temporary, ignored);
        BOOST_LOG_TRIVIAL(warning) << "[K3 diagnostics] " << label << ": " << error.what();
    }
}

} // namespace Slic3r::MultiDiameter
