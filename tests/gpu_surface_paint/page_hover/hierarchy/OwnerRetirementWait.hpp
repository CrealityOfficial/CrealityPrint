#pragma once
#include <chrono>
#include <memory>
#include <thread>

namespace Slic3r::GUI::PageHoverTest {
template<class T, class Usage, class Baseline>
bool wait_for_owner_retirement(std::weak_ptr<T>& owner, Usage usage, Baseline baseline,
                               std::chrono::steady_clock::time_point deadline)
{
    while (!owner.expired()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    owner.reset();
    while (usage() != baseline) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}
}
