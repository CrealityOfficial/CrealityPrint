#pragma once
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <unordered_map>

namespace Slic3r::GUI::PageHoverTest {
inline uint64_t block_budget_limit(uint32_t mib = 32) {
    if (mib != 32 && mib != 64 && mib != 128)
        throw std::invalid_argument("block budget must be 32, 64 or 128 MiB");
    return uint64_t(mib)*1024*1024;
}

// The owner thread supplies monotonically completed fence serials. Retirement
// keeps the allocation charged until its last use has actually completed.
class BlockBudget {
public:
    explicit BlockBudget(uint64_t limit) : m_limit(limit) {
        if (!limit) throw std::invalid_argument("zero block budget");
    }
    uint64_t reserve(uint64_t bytes) {
        if (!bytes || bytes > m_limit - m_live || m_next == UINT64_MAX)
            throw std::runtime_error("block allocation budget rejected");
        const auto id = m_next;
        m_leases.emplace(id, Lease{bytes, 0, false});
        ++m_next;
        m_live += bytes;
        if (m_live > m_peak) m_peak = m_live;
        return id;
    }
    void retire(uint64_t id, uint64_t serial) {
        auto it = m_leases.find(id);
        if (it == m_leases.end() || it->second.retired)
            throw std::invalid_argument("unknown or already retired block lease");
        it->second.retired = true;
        it->second.serial = serial;
        m_retired += it->second.bytes;
    }
    void collect(uint64_t completed) {
        if (completed < m_completed) throw std::invalid_argument("completed fence moved backwards");
        m_completed = completed;
        for (auto it = m_leases.begin(); it != m_leases.end();) {
            if (it->second.retired && it->second.serial <= completed) {
                m_live -= it->second.bytes;
                m_retired -= it->second.bytes;
                it = m_leases.erase(it);
            } else ++it;
        }
    }
    uint64_t limit_bytes() const noexcept { return m_limit; }
    uint64_t live_bytes() const noexcept { return m_live; }
    uint64_t peak_bytes() const noexcept { return m_peak; }
    uint64_t retired_bytes() const noexcept { return m_retired; }
private:
    struct Lease { uint64_t bytes, serial; bool retired; };
    uint64_t m_limit, m_live = 0, m_peak = 0, m_retired = 0, m_next = 1, m_completed = 0;
    std::unordered_map<uint64_t, Lease> m_leases;
};
}
