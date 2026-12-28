#include "../hierarchy/BlockBudget.hpp"
#include <iostream>
#include <limits>
#include <stdexcept>

using namespace Slic3r::GUI::PageHoverTest;
static void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
template<class F> static void rejects(F f) {
    bool rejected = false;
    try { f(); } catch (const std::exception&) { rejected = true; }
    require(rejected, "expected rejection");
}
int main() {
    try {
        BlockBudget budget(block_budget_limit());
        auto previous = budget.reserve(33554432);
        rejects([&] { budget.reserve(1); });
        require(budget.live_bytes() == 33554432, "rejection damaged retained result");
        budget.retire(previous, 2);
        rejects([&] { budget.reserve(1); });
        budget.collect(1);
        require(budget.retired_bytes() == 33554432, "pending work freed early");
        budget.collect(2);
        require(budget.live_bytes() == 0, "completed work not freed");
        rejects([&] { budget.retire(previous, 3); });
        auto a = budget.reserve(16), b = budget.reserve(32);
        budget.retire(a, 4);
        rejects([&] { budget.retire(a, 5); });
        require(budget.live_bytes() == 48 && budget.retired_bytes() == 16, "candidate + retired accounting");
        budget.collect(3);
        require(budget.live_bytes() == 48, "uncompleted candidate freed");
        budget.collect(4);
        require(budget.live_bytes() == 32 && budget.peak_bytes() == 33554432, "peak or live accounting");
        rejects([&] { budget.collect(3); });
        rejects([&] { budget.reserve(std::numeric_limits<uint64_t>::max()); });
        rejects([&] { budget.reserve(0); });
        rejects([&] { budget.retire(9999, 5); });
        budget.retire(b, 4); budget.collect(4);
        for (auto mib : {64u, 128u}) {
            BlockBudget diagnostic(block_budget_limit(mib));
            diagnostic.reserve(uint64_t(mib)*1024*1024);
            require(budget.live_bytes() == 0, "diagnostic polluted mainline");
        }
        for (auto mib : {0u, 31u, 33u, 65u, 129u}) rejects([&] { block_budget_limit(mib); });
        std::cout << "block budget: admission, retirement, overflow, isolation passed\n";
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
