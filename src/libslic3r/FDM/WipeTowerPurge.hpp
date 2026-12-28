#ifndef slic3r_WipeTowerPurge_hpp_
#define slic3r_WipeTowerPurge_hpp_

namespace Slic3r {

// Ratios, not percentages. The width determines the bead cross-section once.
// Each engine supplies its normal pitch (bead width or bonded Flow spacing).
struct WipeTowerPurge {
    double flow = 1.;
    double spacing = 1.;

    constexpr bool valid() const { return flow >= 1. && flow <= 2. && spacing >= 1. && spacing <= 3.; }

    template<class T> constexpr T width(T base, bool first_layer) const
    {
        return first_layer ? base : base * T(flow);
    }

    template<class T> constexpr T pitch(T normal, bool first_layer) const
    {
        return first_layer ? normal : normal * T(spacing);
    }
};

} // namespace Slic3r
#endif
