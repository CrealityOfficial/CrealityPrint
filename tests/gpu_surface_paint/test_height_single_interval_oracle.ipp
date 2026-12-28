// Test-only literal, not a production Height input or future Page receipt.
#include "height_single_interval_oracle.hpp"

static void check_height_single_interval_oracle_literal()
{
    using namespace Slic3r;
    using namespace Slic3r::GUI;
    GpuPaintPersistentHierarchyWorkingSegment::HeightRoot root;
    root.facet_id = 0u;
    root.az = -10; root.bz = 10; root.cz = 10;
    GpuPaintSparseFixedPointContract fp;
    fp.quantum_world = 1.; fp.relation_dimensions = 3u;
    fp.max_lod = 1u; fp.coordinate_error_q = 3u;
    fp.inside_radius_q = 2u; fp.outside_radius_q = 8u;
    fp.precision_edge_limit_q = 10u; fp.inside_proof_enabled = 1u;
    GpuPaintPersistentHierarchyWorkingSegmentGpuRecord coverage_wire;
    coverage_wire.root_count = 1u;
    coverage_wire.relation_dimensions = 3u; coverage_wire.sample_count = 16u;
    coverage_wire.inside_radius_q = fp.inside_radius_q;
    coverage_wire.outside_radius_q = fp.outside_radius_q;
    coverage_wire.precision_edge_limit_q = fp.precision_edge_limit_q;
    coverage_wire.coverage_radius_q = 5u;
    coverage_wire.categorical_threshold_u16 = 32768u;
    coverage_wire.error_bound_u16 = 16384u; coverage_wire.target_state = 2u;
    coverage_wire.max_lod = 1u; coverage_wire.inside_proof_enabled = 1u;
    coverage_wire.operation = uint32_t(GpuPaintWorkingOperation::HeightRange);
    const HeightSingleIntervalOracleLimits limits{64u, 16u, 16u, nullptr, nullptr};

    // Independent hand calculation for WORK's frozen 16 barycentric samples:
    // at (-10,10,10), only wA=1 (indices8,9,14,15) misses nominal radius5.
    // 12/16 ->49151 coverage, less16384 ->32767 <32768: root is NOT painted.
    // Root span20>E10 and neither A2 assignment is allowed, so split once.
    // Root-first child order gives masks f3ff,0c32,a288,afff:
    // painted,old,old,painted. Child2 is ordered (bc,c,ca), not (ca,bc,c).
    // Each child span10<=E10. Different business states prevent root folding.
    constexpr uint32_t expected_root_mask = 0x3cffu;
    constexpr uint32_t expected_coverage_lower = 32767u;
    const auto result = oracle_height_uniform_root(root, fp, coverage_wire,
        SurfacePaintState::Material1, 2u, limits);
    require(result.status == HeightSingleIntervalOracleStatus::Complete &&
        result.root_coverage_mask == expected_root_mask &&
        result.root_coverage_lower_u16 == expected_coverage_lower &&
        result.canonical_mixed_count == 1u && result.raw_refinement_branches == 1u &&
        result.root_token == 0x80000000u &&
        result.token_words == SurfacePaintHostVector<uint32_t>({2u,1u,1u,2u}),
        "height single interval oracle literal requires 0x3cff/32767 -> [T,B,B,T]/M1");
    require(!result.accepted_input_verified && !result.production_work_soundness_verified &&
        !result.strict_scale_qualified,
        "test-only oracle must not mint accepted input, WORK soundness or strict scale");
}

namespace height_single_interval_oracle_test_detail {
struct Input {
    Slic3r::GUI::GpuPaintPersistentHierarchyWorkingSegment::HeightRoot root;
    Slic3r::GUI::GpuPaintSparseFixedPointContract fp;
    Slic3r::GUI::GpuPaintPersistentHierarchyWorkingSegmentGpuRecord wire;
};
inline Input literal()
{
    using namespace Slic3r::GUI;
    Input v;
    v.root.facet_id = 0u; v.root.az = -10; v.root.bz = 10; v.root.cz = 10;
    v.fp.quantum_world = 1.; v.fp.relation_dimensions = 3u;
    v.fp.max_lod = 1u; v.fp.coordinate_error_q = 3u;
    v.fp.inside_radius_q = 2u; v.fp.outside_radius_q = 8u;
    v.fp.precision_edge_limit_q = 10u; v.fp.inside_proof_enabled = 1u;
    v.wire.root_count = 1u; v.wire.relation_dimensions = 3u; v.wire.sample_count = 16u;
    v.wire.inside_radius_q = 2u; v.wire.outside_radius_q = 8u;
    v.wire.precision_edge_limit_q = 10u; v.wire.coverage_radius_q = 5u;
    v.wire.categorical_threshold_u16 = 32768u; v.wire.error_bound_u16 = 16384u;
    v.wire.target_state = 2u; v.wire.max_lod = 1u; v.wire.inside_proof_enabled = 1u;
    v.wire.operation = uint32_t(GpuPaintWorkingOperation::HeightRange);
    return v;
}
inline bool stop_now(void*) noexcept { return true; }
} // namespace height_single_interval_oracle_test_detail

static void check_height_single_interval_oracle_controls()
{
    using namespace Slic3r;
    using namespace Slic3r::GUI;
    using namespace height_single_interval_oracle_test_detail;
    using Status = HeightSingleIntervalOracleStatus;
    const HeightSingleIntervalOracleLimits normal{64u, 16u, 16u, nullptr, nullptr};
    const auto run = [&](const Input& v, const HeightSingleIntervalOracleLimits& limits,
                         SurfacePaintState baseline = SurfacePaintState::Material1) {
        return oracle_height_uniform_root(v.root, v.fp, v.wire, baseline, 2u, limits);
    };
    const auto no_credit = [](const HeightSingleIntervalOracleResult& r) {
        return r.canonical_mixed_count == 0u && r.raw_refinement_branches == 0u &&
            r.root_token == std::numeric_limits<uint32_t>::max() && r.token_words.empty() &&
            !r.accepted_input_verified && !r.production_work_soundness_verified && !r.strict_scale_qualified;
    };
    const auto is_leaf = [](const HeightSingleIntervalOracleResult& r, uint32_t state, uint64_t raw) {
        return r.status == Status::Complete && r.root_token == state && r.token_words.empty() &&
            r.canonical_mixed_count == 0u && r.raw_refinement_branches == raw &&
            !r.accepted_input_verified && !r.production_work_soundness_verified && !r.strict_scale_qualified;
    };

    // A split can fold canonically without reclaiming the raw refinement Page.
    auto fold = literal();
    fold.fp.inside_radius_q = fold.wire.inside_radius_q = 0u;
    fold.fp.outside_radius_q = fold.wire.outside_radius_q = 12u;
    fold.wire.coverage_radius_q = 1u;
    const auto folded = run(fold, normal);
    require(is_leaf(folded, 1u, 1u) && folded.visited_cells == 5u &&
        folded.root_coverage_mask == 0x32u && folded.root_coverage_lower_u16 == 0u,
        "single interval canonical C0 must retain raw refinement U1");

    // A2's inclusive endpoints stop before a split, but do not enlarge the band.
    auto a2_old = fold;
    a2_old.fp.precision_edge_limit_q = a2_old.wire.precision_edge_limit_q = 11u;
    require(is_leaf(run(a2_old, normal), 1u, 0u), "Height A2 unpainted equality must be terminal");
    auto a2_target = literal();
    a2_target.root.bz = a2_target.root.cz = 0;
    a2_target.fp.precision_edge_limit_q = a2_target.wire.precision_edge_limit_q = 5u;
    require(is_leaf(run(a2_target, normal), 2u, 0u), "Height A2 painted equality must be terminal");

    // Every negative weighted sum is strictly between -2 and -1: /8 trunc0
    // gives -1 and paints; floor division would incorrectly keep the old state.
    auto negative = literal();
    negative.root.az = -2; negative.root.bz = negative.root.cz = -1;
    negative.fp.inside_radius_q = negative.wire.inside_radius_q = 0u;
    negative.fp.outside_radius_q = negative.wire.outside_radius_q = 3u;
    negative.fp.precision_edge_limit_q = negative.wire.precision_edge_limit_q = 2u;
    negative.wire.coverage_radius_q = 1u;
    const auto negative_result = run(negative, normal);
    require(is_leaf(negative_result, 2u, 0u) && negative_result.root_coverage_mask == 0xffffu &&
        negative_result.root_coverage_lower_u16 == 49151u,
        "Height coverage must use signed trunc0 before the inclusive nominal radius test");

    auto edge = literal();
    edge.wire.coverage_radius_q = 8u;
    edge.root.az = edge.root.bz = edge.root.cz = 8;
    require(is_leaf(run(edge, normal), 2u, 0u), "outside radius equality must remain Boundary");
    edge.root.az = edge.root.bz = edge.root.cz = 9;
    require(is_leaf(run(edge, normal), 1u, 0u), "outside radius strict exceed must retain B");
    edge = literal(); edge.root.az = -2; edge.root.bz = edge.root.cz = 2;
    const auto inner = run(edge, normal);
    require(is_leaf(inner, 2u, 0u) && inner.root_coverage_mask == 0u,
        "inside radius inclusive proof must bypass sampling");
    require(is_leaf(run(literal(), normal, SurfacePaintState::Material2), 2u, 0u),
        "clean normal Uniform B equals T must complete without allocation");

    auto precision = literal();
    precision.fp.max_lod = 0u; precision.fp.coordinate_error_q = 2u; precision.wire.max_lod = 0u;
    const auto precision_result = run(precision, normal);
    require(precision_result.status == Status::ErrorPrecision && no_credit(precision_result),
        "incomplete Height cell at maxLOD must fail without partial C U or tokens");
    auto cell_cap = normal; cell_cap.max_cell_visits = 1u;
    auto node_cap = normal; node_cap.max_root_nodes = 4u;
    auto word_cap = normal; word_cap.max_root_words = 3u;
    auto cancelled = normal; cancelled.stop = stop_now;
    for (const auto& limits : {cell_cap, node_cap, word_cap, cancelled}) {
        const auto stopped = run(literal(), limits);
        require(stopped.status == Status::Stopped && no_credit(stopped),
            "finite cell node word or cancellation stop must discard all qualification credit");
    }
    {
        SurfacePaintHostMemoryScope denied(0u);
        const auto refused = run(literal(), normal);
        require(refused.status == Status::Stopped && no_credit(refused) && denied.valid && denied.used_bytes == 0u,
            "private host quota refusal must be caught with no leaked candidate output");
    }
    for (const auto sentinel : {SurfacePaintState::Inherited, SurfacePaintState::Invalid}) {
        const auto invalid = run(literal(), normal, sentinel);
        require(invalid.status == Status::Invalid && no_credit(invalid), "structural baseline sentinel is not business B");
    }
    auto bad = literal(); bad.wire.precision_edge_limit_q += 1u;
    require(run(bad, normal).status == Status::Invalid, "wire must match the actual fixed point contract");
    bad = literal(); bad.fp.quantum_world = 3.;
    require(run(bad, normal).status == Status::Invalid, "non power of two Q is outside the oracle contract");
    bad = literal(); bad.wire.sample_count = 4u; bad.wire.error_bound_u16 = 32768u;
    require(run(bad, normal).status == Status::Invalid, "sample4 is not the restricted actual Height16 contract");
    bad = literal(); bad.root.az = -kGpuPaintSparseFixedPointCoordinateLimit - 1;
    require(run(bad, normal).status == Status::Invalid, "out of ABI coordinate must fail before arithmetic");
}
