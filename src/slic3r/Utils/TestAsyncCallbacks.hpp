#ifndef slic3r_TestAsyncCallbacks_hpp_
#define slic3r_TestAsyncCallbacks_hpp_

#include <cstdint>
#include <cstddef>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>

namespace Test {

// Shared by the socket producer and GUI consumer. Claiming removes only the
// exact callback before it can send a reply or enqueue a reentrant command.
// The returned callback owns its captures and is invoked without this mutex.
template<class Callback> class AsyncCallbackRegistry {
public:
    std::string add(const std::string& command, Callback callback)
    {
        if (!callback) throw std::invalid_argument("empty test callback");
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_sequence == (std::numeric_limits<uint64_t>::max)())
            throw std::overflow_error("test callback sequence exhausted");
        const std::string key = command + "#" + std::to_string(++m_sequence);
        if (!m_callbacks.emplace(key, std::move(callback)).second)
            throw std::logic_error("duplicate test callback identity");
        return key;
    }

    Callback take(const std::string& key)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_callbacks.find(key);
        if (found == m_callbacks.end()) return {};
        Callback callback = std::move(found->second);
        m_callbacks.erase(found);
        return callback;
    }

    std::size_t size() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_callbacks.size();
    }

private:
    mutable std::mutex m_mutex;
    uint64_t m_sequence = 0u;
    std::unordered_map<std::string, Callback> m_callbacks;
};

} // namespace Test
#endif
