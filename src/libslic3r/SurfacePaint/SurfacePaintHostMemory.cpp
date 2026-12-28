#include "SurfacePaintHostMemory.hpp"

#include <fstream>
#include <sstream>
#include <string>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif

namespace Slic3r {
namespace {
static void query_host_memory(SurfacePaintHostMemoryTelemetry& t)
{
#if defined(_WIN32)
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (::GlobalMemoryStatusEx(&status)) {
        t.total_bytes = status.ullTotalPhys;
        t.available_bytes = status.ullAvailPhys;
        t.available_valid = true;
    }
#elif defined(__linux__)
    // MemAvailable includes reclaimable cache; MemFree alone can report severe
    // false pressure on a healthy Linux desktop. Do not add swap capacity.
    std::ifstream input("/proc/meminfo");
    std::string line;
    uint64_t free_bytes = 0;
    bool free_valid = false;
    while (std::getline(input, line)) {
        std::istringstream fields(line);
        std::string key, unit;
        uint64_t value = 0;
        if (!(fields >> key >> value >> unit) || unit != "kB" ||
            value > std::numeric_limits<uint64_t>::max() / 1024u)
            continue;
        if (key == "MemTotal:") t.total_bytes = value * 1024u;
        else if (key == "MemAvailable:") {
            t.available_bytes = value * 1024u;
            t.available_valid = true;
        } else if (key == "MemFree:") {
            free_bytes = value * 1024u;
            free_valid = true;
        }
    }
    if (!t.available_valid && free_valid) {
        t.available_bytes = free_bytes;
        t.available_valid = true;
    }
#elif defined(__APPLE__)
    uint64_t total = 0;
    size_t size = sizeof(total);
    if (::sysctlbyname("hw.memsize", &total, &size, nullptr, 0) == 0)
        t.total_bytes = total;
    const mach_port_t host = ::mach_host_self();
    vm_size_t page_size = 0;
    vm_statistics64_data_t stats{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (::host_page_size(host, &page_size) == KERN_SUCCESS &&
        ::host_statistics64(host, HOST_VM_INFO64,
            reinterpret_cast<host_info64_t>(&stats), &count) == KERN_SUCCESS) {
        // These are a conservative hint, not another dedicated VRAM pool.
        const uint64_t pages = uint64_t(stats.free_count) + stats.inactive_count;
        if (page_size != 0 && pages <= std::numeric_limits<uint64_t>::max() / page_size) {
            t.available_bytes = pages * page_size;
            t.available_valid = true;
        }
    }
    ::mach_port_deallocate(::mach_task_self(), host);
#endif
}
}

SurfacePaintHostMemoryTelemetry surface_paint_query_host_memory() noexcept
{
    SurfacePaintHostMemoryTelemetry telemetry;
    try { query_host_memory(telemetry); }
    catch (...) { /* Partial / absent telemetry remains finite and conservative. */ }
    return telemetry;
}

SurfacePaintHostMemoryScope*& surface_paint_host_memory_scope() noexcept
{
    static thread_local SurfacePaintHostMemoryScope* scope = nullptr;
    return scope;
}

uint64_t& surface_paint_host_memory_thread_rejections() noexcept
{
    static thread_local uint64_t rejections = 0;
    return rejections;
}

SurfacePaintHostMemory& surface_paint_host_memory() noexcept
{
    // No background thread or heap ownership; trivial destruction.
    // This object must outlive allocator releases from static paint owners.
    static SurfacePaintHostMemory memory;
    return memory;
}
}
