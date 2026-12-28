#pragma once
#include <chrono>
#include <cstdint>

namespace Slic3r::GUI::PageFill::cpu_sparse {
// Seed, membership, boundary and sort scopes do not overlap. With no predicate,
// the existing one-pass algorithm generates boundaries inside membership.
// Source and predicate timings are inclusive children of these phases; do not
// add them to phase times, or add leaf_vertices_ns to admissible_ns.
struct QueryCosts {
    uint64_t seed_calls=0,seed_ns=0,membership_calls=0,membership_ns=0;
    uint64_t boundary_calls=0,boundary_ns=0,sort_calls=0,sort_ns=0;
    uint64_t membership_members=0,membership_contacts=0,boundary_members=0,boundary_contacts=0;
    uint64_t canonical_calls=0,summary_hits=0,summary_misses=0,clock_reads=0;
};
struct PredicateCosts {
    uint64_t admissible_calls=0,admissible_ns=0,leaf_vertices_calls=0,leaf_vertices_ns=0;
    uint64_t cross_calls=0,cross_ns=0,normal_cache_hits=0,normal_cache_misses=0,clock_reads=0;
};
namespace detail {
inline uint64_t query_cost_clock_ns() noexcept {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
template<class Costs> class ScopedQueryCost {
public:
    using Now=uint64_t(*)() noexcept;
    ScopedQueryCost(Costs* costs,uint64_t Costs::*calls,uint64_t Costs::*nanoseconds,
                    Now now=query_cost_clock_ns) noexcept
        :m_costs(costs),m_nanoseconds(nanoseconds),m_now(now) {
        if(m_costs) {++(m_costs->*calls);++m_costs->clock_reads;m_started=m_now();}
    }
    ~ScopedQueryCost() noexcept {
        if(m_costs) {++m_costs->clock_reads;m_costs->*m_nanoseconds+=m_now()-m_started;}
    }
    ScopedQueryCost(const ScopedQueryCost&)=delete;
    ScopedQueryCost& operator=(const ScopedQueryCost&)=delete;
private:
    Costs* m_costs;
    uint64_t Costs::*m_nanoseconds;
    Now m_now;
    uint64_t m_started=0;
};
} // namespace detail
} // namespace Slic3r::GUI::PageFill::cpu_sparse
