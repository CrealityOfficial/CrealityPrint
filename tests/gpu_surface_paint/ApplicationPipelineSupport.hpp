#ifndef GPU_PAINT_APPLICATION_PIPELINE_SUPPORT_HPP
#define GPU_PAINT_APPLICATION_PIPELINE_SUPPORT_HPP

#include "RegressionMetrics.hpp"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

// Test infrastructure only: launch this test executable, never attach to or
// terminate an existing application. All output belongs to a new test directory.
namespace ApplicationPipeline {
namespace afs = std::filesystem;
inline void require(bool value, const std::string& reason)
{
    if (!value) throw std::runtime_error(reason);
}
inline uint64_t pid()
{
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return uint64_t(getpid());
#endif
}
inline uint64_t file_hash(const afs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    require(bool(in), "cannot read artifact " + path.string());
    uint64_t value = 14695981039346656037ull;
    char buffer[65536];
    while (in) {
        in.read(buffer, sizeof(buffer));
        for (std::streamsize i = 0; i < in.gcount(); ++i) {
            value ^= static_cast<unsigned char>(buffer[i]); value *= 1099511628211ull;
        }
    }
    require(in.eof(), "artifact read failed " + path.string());
    return value;
}
inline std::string tail(const afs::path& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input) return "(child log unavailable)";
    input.seekg(0, std::ios::end);
    const auto size = input.tellg();
    input.seekg(size > std::streampos(4096) ? size - std::streamoff(4096) : std::streampos(0));
    return std::string(std::istreambuf_iterator<char>(input), {});
}
#ifdef _WIN32
inline std::wstring quote(const std::wstring& value)
{
    std::wstring result = L"\"";
    size_t slashes = 0;
    for (wchar_t c : value) {
        if (c == L'\\') { ++slashes; continue; }
        if (c == L'\"') { result.append(slashes * 2 + 1, L'\\'); result += c; }
        else { result.append(slashes, L'\\'); result += c; }
        slashes = 0;
    }
    result.append(slashes * 2, L'\\'); result += L'\"';
    return result;
}
#endif
inline uint64_t run_child(const afs::path& executable, const std::vector<afs::path>& arguments,
    std::chrono::seconds timeout = std::chrono::seconds(180))
{
    require(executable.is_absolute() && afs::is_regular_file(executable), "child must be this absolute executable");
#ifdef _WIN32
    std::wstring command = quote(executable.wstring());
    for (const auto& arg : arguments) { command += L' '; command += quote(arg.wstring()); }
    std::vector<wchar_t> writable(command.begin(), command.end()); writable.push_back(L'\0');
    STARTUPINFOW startup{}; startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    require(CreateProcessW(executable.c_str(), writable.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child) != FALSE, "CreateProcessW owned application-pipeline child");
    const uint64_t child_pid = child.dwProcessId;
    CloseHandle(child.hThread);
    const DWORD waited = WaitForSingleObject(child.hProcess, DWORD(timeout.count() * 1000));
    if (waited != WAIT_OBJECT_0) {
        // Only the handle returned by this exact test launch is eligible.
        TerminateProcess(child.hProcess, 124u);
        WaitForSingleObject(child.hProcess, 5000u); CloseHandle(child.hProcess);
        throw std::runtime_error("owned application-pipeline child timed out or wait failed");
    }
    DWORD code = 0u;
    const bool read = GetExitCodeProcess(child.hProcess, &code) != FALSE;
    CloseHandle(child.hProcess);
    require(read && code == 0u, "application-pipeline child failed, exit=" + std::to_string(code));
    return child_pid;
#else
    std::vector<std::string> values{executable.string()};
    for (const auto& arg : arguments) values.push_back(arg.string());
    std::vector<char*> argv;
    for (auto& value : values) argv.push_back(value.data());
    argv.push_back(nullptr);
    const auto child = fork(); require(child >= 0, "fork application-pipeline child");
    if (child == 0) { execv(argv[0], argv.data()); _exit(127); }
    const auto end = std::chrono::steady_clock::now() + timeout;
    int status = 0; pid_t waited = 0;
    while ((waited = waitpid(child, &status, WNOHANG)) == 0) {
        if (std::chrono::steady_clock::now() >= end) {
            kill(child, SIGKILL); waitpid(child, &status, 0);
            throw std::runtime_error("owned application-pipeline child timed out");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    require(waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0, "application-pipeline child failed");
    return uint64_t(child);
#endif
}
} // namespace ApplicationPipeline
#endif
