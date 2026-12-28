#ifndef slic3r_GUI_HeightRootCompletion_hpp_
#define slic3r_GUI_HeightRootCompletion_hpp_

#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

namespace Slic3r::GUI {

struct HeightRootLastUse {
    uint64_t absolute_segment = 0u; // exclusive completed-segment watermark
    uint32_t facet = 0u;
};

// Built only after every sample of this stroke has been expanded into the
// immutable input wire. Compacted prefix roots are handled separately by the
// caller; roots here may occur in several height samples and segments.
class HeightRootCompletion {
public:
    bool initialize(SurfacePaintHostVector<HeightRootLastUse>&& uses,
                    uint64_t base, uint64_t end, uint32_t facet_count)
    {
        if (base > end || facet_count == 0u) return false;
        for (const auto& use : uses)
            if (use.facet >= facet_count || use.absolute_segment <= base || use.absolute_segment > end)
                return false;
        std::sort(uses.begin(), uses.end(), [](const auto& left, const auto& right) {
            return left.facet < right.facet ||
                (left.facet == right.facet && left.absolute_segment < right.absolute_segment);
        });
        size_t count = 0u;
        for (size_t index = 0u; index < uses.size();) {
            size_t next = index + 1u;
            while (next < uses.size() && uses[next].facet == uses[index].facet) ++next;
            uses[count++] = uses[next - 1u];
            index = next;
        }
        uses.resize(count);
        m_facets.clear(); m_facets.reserve(count);
        for (const auto& use : uses) m_facets.push_back(use.facet);
        std::sort(uses.begin(), uses.end(), [](const auto& left, const auto& right) {
            return left.absolute_segment < right.absolute_segment ||
                (left.absolute_segment == right.absolute_segment && left.facet < right.facet);
        });
        m_uses = std::move(uses); m_cursor = 0u; m_base = base; m_end = end;
        m_completed = 0u; m_valid = true;
        return true;
    }
    bool valid() const noexcept { return m_valid; }
    uint64_t base() const noexcept { return m_base; }
    bool has_remaining_use(uint32_t facet) const {
        return std::binary_search(m_facets.begin(), m_facets.end(), facet);
    }
    bool take_completed(uint64_t completed, std::vector<uint32_t>& out) {
        if (!m_valid || completed < m_completed || completed > m_end) return false;
        m_completed = completed;
        while (m_cursor < m_uses.size() && m_uses[m_cursor].absolute_segment <= completed)
            out.push_back(m_uses[m_cursor++].facet);
        return true;
    }
private:
    SurfacePaintHostVector<HeightRootLastUse> m_uses;
    SurfacePaintHostVector<uint32_t> m_facets;
    size_t m_cursor = 0u;
    uint64_t m_base = 0u, m_end = 0u, m_completed = 0u;
    bool m_valid = false;
};

} // namespace Slic3r::GUI
#endif
