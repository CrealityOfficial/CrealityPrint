#ifndef slic3r_SurfacePaintHostMemory_hpp_
#define slic3r_SurfacePaintHostMemory_hpp_

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <vector>
#include <type_traits>
#include <utility>

namespace Slic3r {

// Paint-owned allocations, not process RSS. Allocation sizes include container
// capacity, tree/hash links and buckets (via allocator rebind), plus a small
// allocator overhead allowance. Shared allocations are charged once, until the
// LAST owner releases them, including cancelled candidates and old Undo values.
enum class SurfacePaintHostMemoryKind : size_t {
    // Keep the surviving allocation-category ordinals stable. Slot 3 is retired.
    Nodes, Directory, ReferenceTree, Archive = 4u, Scratch, Count
};

struct SurfacePaintHostMemoryStats {
    uint64_t used_bytes = 0, peak_bytes = 0, limit_bytes = 0, rejected_bytes = 0;
    std::array<uint64_t, size_t(SurfacePaintHostMemoryKind::Count)> by_kind{};
};

// OS physical-memory hints only: no GL calls, swap capacity or guessed VRAM.
struct SurfacePaintHostMemoryTelemetry {
    uint64_t total_bytes = 0, available_bytes = 0;
    bool available_valid = false;
};
SurfacePaintHostMemoryTelemetry surface_paint_query_host_memory() noexcept;

inline constexpr uint32_t kSurfacePaintHostMemoryBudgetPolicyVersion = 3;

struct SurfacePaintHostMemoryBudget {
    SurfacePaintHostMemoryTelemetry telemetry;
    uint64_t owned_bytes = 0, reserve_bytes = 0, headroom_bytes = 0;
    uint64_t cap_bytes = 0, limit_bytes = 0;
};

// Pure policy for the shared CPU paint ledger, independent of GL residency and
// logical node identity. Available RAM already excludes live paint allocations:
// grant a fraction of NEW headroom on top of those allocations, counted once.
inline SurfacePaintHostMemoryBudget surface_paint_select_host_memory_budget(
    const SurfacePaintHostMemoryTelemetry& telemetry, uint64_t owned_bytes) noexcept
{
    constexpr uint64_t gib = 1ull << 30;
    const uint64_t address_cap = uint64_t(std::numeric_limits<size_t>::max()) / 4u;
    SurfacePaintHostMemoryBudget b;
    b.telemetry = telemetry;
    b.owned_bytes = owned_bytes;
    b.cap_bytes = std::min(address_cap, telemetry.total_bytes ? telemetry.total_bytes / 2u : gib);
    // Other applications already reduce available RAM. On large machines,
    // an uncapped total/16 reserve can withhold several extra GiB before
    // the separate 25% spare reserve and per-operation gates apply.
    // Keep the 1 GiB floor and bound this system reserve at 2 GiB.
    b.reserve_bytes = std::min(2u * gib, std::max(gib, telemetry.total_bytes / 16u));
    if (telemetry.available_valid) {
        const uint64_t available = telemetry.total_bytes ?
            std::min(telemetry.total_bytes, telemetry.available_bytes) : telemetry.available_bytes;
        const uint64_t spare = available > b.reserve_bytes ? available - b.reserve_bytes : 0u;
        // Leave the reserve AND at least a quarter of the remaining headroom
        // for model/render/compatibility allocations and other applications.
        b.headroom_bytes = (spare / 4u) * 3u + (spare % 4u) * 3u / 4u;
        // Under the normal capped reserve, clamping to current usage blocks
        // even one 320 KiB cache miss. Allow a bounded working window, leaving
        // at least 1 GiB and three quarters of the memory above it untouched.
        const uint64_t pressure_headroom = std::min(uint64_t(128u) << 20,
            available > gib ? (available - gib) / 4u : 0u);
        if (pressure_headroom > b.headroom_bytes) {
            b.reserve_bytes = gib;
            b.headroom_bytes = pressure_headroom;
        }
        const uint64_t room_to_cap = b.cap_bytes > owned_bytes ? b.cap_bytes - owned_bytes : 0u;
        b.limit_bytes = std::min(owned_bytes, b.cap_bytes) + std::min(room_to_cap, b.headroom_bytes);
    } else {
        // Missing telemetry is NOT zero pressure, and never means unlimited.
        // Retain the former physical-memory fallback only when no live hint is available.
        b.limit_bytes = std::min(b.cap_bytes, telemetry.total_bytes ? telemetry.total_bytes / 8u : gib);
    }
    // A lower limit affects future admission only; Store / Undo owners survive.
    return b;
}

// Capture the rejecting ledger before stack unwinding releases its allocations.
// Default-constructed pressure/test exceptions have no allocation snapshot.
enum class SurfacePaintHostMemoryRejectionKind : uint8_t { None, PrivateScope, HostBudget };
struct SurfacePaintHostMemoryRejection {
    SurfacePaintHostMemoryRejectionKind kind = SurfacePaintHostMemoryRejectionKind::None;
    uint64_t used_bytes = 0, limit_bytes = 0, requested_bytes = 0;
    bool snapshot_valid = false;
};
inline const char* surface_paint_host_memory_rejection_name(SurfacePaintHostMemoryRejectionKind kind) noexcept
{
    switch (kind) {
    case SurfacePaintHostMemoryRejectionKind::PrivateScope: return "private_scope";
    case SurfacePaintHostMemoryRejectionKind::HostBudget: return "host_budget";
    default: return "none";
    }
}
class SurfacePaintHostMemoryExceeded : public std::bad_alloc {
public:
    SurfacePaintHostMemoryRejection rejection{SurfacePaintHostMemoryRejectionKind::HostBudget};
    SurfacePaintHostMemoryExceeded() noexcept = default;
    explicit SurfacePaintHostMemoryExceeded(SurfacePaintHostMemoryRejection value) noexcept : rejection(value) {}
    const char* what() const noexcept override { return "surface paint host byte budget exceeded"; }
};

// A private CPU producer quota observes real allocator charges, including
// vector capacity, transient reallocation overlap and control blocks. Shared
// snapshot/Store aliases allocate no payload and are counted only once.
// All allocations released inside this scope must have originated in it; close
// BEFORE publishing the result or replacing an older externally owned value.
class SurfacePaintHostMemoryScopeExceeded : public std::bad_alloc {
public:
    SurfacePaintHostMemoryRejection rejection{SurfacePaintHostMemoryRejectionKind::PrivateScope};
    SurfacePaintHostMemoryScopeExceeded() noexcept = default;
    explicit SurfacePaintHostMemoryScopeExceeded(SurfacePaintHostMemoryRejection value) noexcept : rejection(value) {}
    const char* what() const noexcept override { return "surface paint private preparation budget exceeded"; }
};
class SurfacePaintHostMemoryScope;
SurfacePaintHostMemoryScope*& surface_paint_host_memory_scope() noexcept;
class SurfacePaintHostMemoryScope {
public:
    explicit SurfacePaintHostMemoryScope(uint64_t limit) noexcept
        : limit_bytes(limit), previous(surface_paint_host_memory_scope())
    { surface_paint_host_memory_scope() = this; }
    ~SurfacePaintHostMemoryScope() { close(); }
    SurfacePaintHostMemoryScope(const SurfacePaintHostMemoryScope&) = delete;
    SurfacePaintHostMemoryScope& operator=(const SurfacePaintHostMemoryScope&) = delete;
    void close() noexcept {
        if (surface_paint_host_memory_scope() == this)
            surface_paint_host_memory_scope() = previous;
    }
    void check(uint64_t bytes) {
        if (bytes > limit_bytes || used_bytes > limit_bytes - bytes) {
            rejected_bytes = bytes;
            throw SurfacePaintHostMemoryScopeExceeded({SurfacePaintHostMemoryRejectionKind::PrivateScope,
                used_bytes, limit_bytes, bytes, true});
        }
        if (previous) previous->check(bytes);
    }
    void acquired(uint64_t bytes) noexcept {
        used_bytes += bytes; peak_bytes = std::max(peak_bytes, used_bytes);
        if (previous) previous->acquired(bytes);
    }
    void released(uint64_t bytes) noexcept {
        if (bytes > used_bytes) valid = false;
        else used_bytes -= bytes;
        if (previous) previous->released(bytes);
    }
    uint64_t limit_bytes, used_bytes = 0, peak_bytes = 0, rejected_bytes = 0;
    bool valid = true;
private:
    SurfacePaintHostMemoryScope* previous;
};

uint64_t& surface_paint_host_memory_thread_rejections() noexcept;

class SurfacePaintHostMemory {
public:
    SurfacePaintHostMemory() noexcept {
        for (auto& value : m_by_kind) value.store(0, std::memory_order_relaxed);
    }
    // Policy is configured by the GUI bridge; CPU reference users have no
    // implicit machine policy. Lowering the limit never invalidates live data.
    void set_limit(uint64_t bytes) noexcept { m_limit.store(bytes); }
    void acquire(size_t bytes, SurfacePaintHostMemoryKind kind) {
        auto* scope = surface_paint_host_memory_scope();
        if (scope) scope->check(bytes);
        uint64_t used = m_used.load();
        for (;;) {
            const uint64_t limit = m_limit.load();
            if (used > limit || bytes > limit - used) {
                m_rejected.store(bytes);
                ++surface_paint_host_memory_thread_rejections();
                throw SurfacePaintHostMemoryExceeded({SurfacePaintHostMemoryRejectionKind::HostBudget,
                    used, limit, bytes, true});
            }
            if (m_used.compare_exchange_weak(used, used + bytes)) break;
        }
        m_by_kind[size_t(kind)].fetch_add(bytes);
        if (scope) scope->acquired(bytes);
        uint64_t peak = m_peak.load();
        while (peak < used + bytes && !m_peak.compare_exchange_weak(peak, used + bytes)) {}
    }
    void release(size_t bytes, SurfacePaintHostMemoryKind kind) noexcept {
        if (auto* scope = surface_paint_host_memory_scope()) scope->released(bytes);
        m_by_kind[size_t(kind)].fetch_sub(bytes);
        m_used.fetch_sub(bytes);
    }
    SurfacePaintHostMemoryStats stats() const noexcept {
        SurfacePaintHostMemoryStats result;
        result.used_bytes = m_used.load(); result.peak_bytes = m_peak.load();
        result.limit_bytes = m_limit.load(); result.rejected_bytes = m_rejected.load();
        for (size_t i = 0; i < result.by_kind.size(); ++i) result.by_kind[i] = m_by_kind[i].load();
        return result; // Concurrent observations are telemetry, not admission.
    }
private:
    std::atomic<uint64_t> m_used{0}, m_peak{0}, m_rejected{0};
    std::atomic<uint64_t> m_limit{std::numeric_limits<uint64_t>::max()};
    std::array<std::atomic<uint64_t>, size_t(SurfacePaintHostMemoryKind::Count)> m_by_kind{};
};

// Out-of-line singleton: GUI and libslic3r must use the SAME ledger, including
// when linked through the Windows DLL. No allocator owns the policy object.
SurfacePaintHostMemory& surface_paint_host_memory() noexcept;

template<class T, SurfacePaintHostMemoryKind Kind>
class SurfacePaintHostAllocator {
public:
    using value_type = T;
    using is_always_equal = std::true_type;
    using propagate_on_container_move_assignment = std::true_type;
    template<class U> struct rebind { using other = SurfacePaintHostAllocator<U, Kind>; };
    SurfacePaintHostAllocator() noexcept = default;
    template<class U> SurfacePaintHostAllocator(const SurfacePaintHostAllocator<U, Kind>&) noexcept {}
    T* allocate(size_t count) {
        constexpr size_t overhead = 32;
        if (count > (std::numeric_limits<size_t>::max() - overhead) / sizeof(T)) throw std::bad_alloc();
        const size_t bytes = count * sizeof(T) + overhead;
        surface_paint_host_memory().acquire(bytes, Kind);
        try { return std::allocator<T>{}.allocate(count); }
        catch (...) { surface_paint_host_memory().release(bytes, Kind); throw; }
    }
    void deallocate(T* ptr, size_t count) noexcept {
        std::allocator<T>{}.deallocate(ptr, count);
        surface_paint_host_memory().release(count * sizeof(T) + 32, Kind);
    }
    template<class U> bool operator==(const SurfacePaintHostAllocator<U, Kind>&) const noexcept { return true; }
    template<class U> bool operator!=(const SurfacePaintHostAllocator<U, Kind>&) const noexcept { return false; }
};

template<class T, class... Args>
std::shared_ptr<T> surface_paint_host_shared(Args&&... args) {
    return std::allocate_shared<T>(SurfacePaintHostAllocator<std::remove_const_t<T>, SurfacePaintHostMemoryKind::Directory>{},
                                   std::forward<Args>(args)...);
}

template<class T, SurfacePaintHostMemoryKind Kind = SurfacePaintHostMemoryKind::Scratch>
using SurfacePaintHostVector = std::vector<T, SurfacePaintHostAllocator<T, Kind>>;

} // namespace Slic3r
#endif
