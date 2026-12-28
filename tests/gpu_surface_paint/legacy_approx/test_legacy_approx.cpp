#include "libslic3r/SurfacePaint/SurfacePaintLegacyApprox.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "LargeLegacyAnnotation.hpp"
#include "libslic3r/TriangleSelectorPreparation.hpp"

#include "nanosvg/nanosvg.h"

#include <cmath>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace Slic3r;
namespace {
void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
TriangleSelector::TriangleSplittingData from_hex(const std::string& hex)
{
    TriangleSelector::TriangleSplittingData data;
    data.triangles_to_split.emplace_back(0, 0);
    // FacetsAnnotation strings run backwards; each nibble's bits run forwards.
    for (auto it = hex.rbegin(); it != hex.rend(); ++it) {
        const unsigned n = *it <= '9' ? *it - '0' : *it - 'A' + 10;
        for (unsigned b = 0; b < 4; ++b) data.bitstream.push_back((n & (1u << b)) != 0);
    }
    return data;
}
indexed_triangle_set triangle()
{
    indexed_triangle_set mesh;
    mesh.vertices = {Vec3f(1, 0, 0), Vec3f(0, 1, 0), Vec3f(0, 0, 0)};
    mesh.indices.resize(1);
    mesh.indices[0] << 0, 1, 2;
    return mesh;
}
void cpu_preparation_cancels_each_pass()
{
    std::string tree = "88443";
    for (unsigned i = 0; i < 5; ++i) tree = tree + tree + tree + tree + "3";
    auto source = from_hex(tree);
    source.used_states.assign(size_t(EnforcerBlockerType::ExtruderMax) + 1u, false);
    source.used_states[1] = source.used_states[2] = true;
    const auto original = source;
    using Scope = TriangleSelectorPreparationScope;
    for (auto phase : {Scope::Phase::Geometry, Scope::Phase::Validation, Scope::Phase::Materialization, Scope::Phase::Verification}) {
        auto its = triangle();
        if (phase == Scope::Phase::Geometry) its.indices.resize(2048, its.indices.front());
        TriangleMesh mesh(its);
        unsigned polls = 0;
        bool caught = false;
        try {
            Scope preparation([&] { return ++polls > 1 && Scope::phase() == phase; });
            TriangleSelector candidate(mesh);
            check(candidate.defer_deserialize(source), "CPU cancellation fixture must validate");
            candidate.ensure_state_materialized();
            (void)candidate.serialize();
        } catch (const TriangleSelectorPreparationCancelled&) { caught = true; }
        check(caught && source == original, "each private CPU preparation pass must observe cancellation without changing input");
    }
    TriangleMesh mesh(triangle());
    TriangleSelector ordinary(mesh);
    check(ordinary.defer_deserialize(source), "cancel scope must not leak into ordinary CPU editing");
    ordinary.ensure_state_materialized();
    check(ordinary.serialize() == source, "ordinary CPU painting must retain its exact original behavior");
}

void bounded_grid_proof()
{
    TriangleSelector::TriangleSplittingData source;
    source.triangles_to_split.emplace_back(0, 0);
    const auto nibble = [&](unsigned code) {
        for (unsigned b = 0; b < 4; ++b) source.bitstream.push_back((code >> b) & 1u);
    };
    bool hidden_split = false;
    std::function<void(unsigned, unsigned)> node = [&](unsigned depth, unsigned color) {
        if (depth) {
            nibble(3);
            for (unsigned i = 0; i < 4; ++i) node(depth - 1, depth == 6 ? (i < 2 ? 4u : 8u) : color);
        } else if (!hidden_split) { nibble(1); nibble(color); nibble(color); hidden_split = true; }
        else nibble(color);
    };
    node(6, 4);
    SurfacePaintLegacyApprox::Options options;
    options.progress_interval_ms = 0;
    uint64_t work = 0;
    options.progress = [&](const auto& progress) { work = progress.work_units; };
    const auto result = SurfacePaintLegacyApprox::convert(source, triangle(), Transform3d::Identity(), options);
    check(bool(result) && result.metrics.mismatch_mm2 == 0, "hidden same-color split must preserve grid-aligned visible colors");
    check(work < 500000, "optional exact-boundary proof must not scan every leaf pair");
}

void exact_two_edge()
{
    const auto source = from_hex("0886");
    const auto backup = source;
    const auto result = SurfacePaintLegacyApprox::convert(source, triangle(), Transform3d::Identity());
    check(bool(result), "exact 0886 conversion must succeed");
    check(result.annotation->bitstream == from_hex("80883").bitstream, "exact 0886 reverse-DFS mapping must equal 80883");
    check(source == backup, "source annotation must remain untouched");
    check(result.metrics.approximate_roots == 0 && result.metrics.mismatch_mm2 == 0, "exact fixture must carry no approximate claim");
    SurfacePaintLegacyApprox::Options coarse; coarse.tolerance_mm = 2;
    const auto exact_first = SurfacePaintLegacyApprox::convert(source, triangle(), Transform3d::Identity(), coarse);
    check(bool(exact_first) && exact_first.metrics.approximate_roots == 0 &&
        exact_first.annotation->bitstream == from_hex("80883").bitstream,
        "coarse tolerance must retain exactly representable partial painting");
}

// Independent oracle for the one-edge source 841: material 1 occupies
// x+2*y<=1, material 2 the other half. It clips output cells against this
// one half-plane, rather than intersecting legacy and output triangles.
std::array<double, 3> partition_oracle(const TriangleSelector::TriangleSplittingData& data,
                                     double scale, double tolerance, const Transform3d& metric)
{
    using T = std::array<Vec2d, 3>;
    size_t position = 0;
    std::array<double, 3> losses{};
    const auto nibble = [&]() {
        check(position + 4 <= data.bitstream.size(), "oracle truncated output");
        unsigned n = 0;
        for (unsigned b = 0; b < 4; ++b) if (data.bitstream[position++]) n |= 1u << b;
        return n;
    };
    const auto area = [](const std::vector<Vec2d>& polygon) {
        double sum = 0;
        for (size_t i = 1; i + 1 < polygon.size(); ++i) {
            const Vec2d a = polygon[i] - polygon[0], b = polygon[i + 1] - polygon[0];
            sum += a.x()*b.y() - a.y()*b.x();
        }
        return std::abs(sum) / 2;
    };
    std::function<void(const T&)> walk = [&](const T& t) {
        const unsigned code = nibble();
        if ((code & 3u) != 0) {
            check(code == 3, "output must contain red splits only");
            const Vec2d ab = (t[0]+t[1])/2, bc = (t[1]+t[2])/2, ca = (t[2]+t[0])/2;
            const std::array<T, 4> children{{{{t[0],ab,ca}},{{ab,t[1],bc}},{{bc,t[2],ca}},{{ab,bc,ca}}}};
            for (unsigned i = 4; i-- > 0;) walk(children[i]);
            return;
        }
        const unsigned state = code >> 2;
        check(state == 1 || state == 2, "output oracle accepts discrete source materials only");
        std::vector<Vec2d> lower;
        Vec2d previous = t[2];
        double previous_value = previous.x() + 2*previous.y() - 1;
        for (const Vec2d& current : t) {
            const double value = current.x() + 2*current.y() - 1;
            if ((value <= 0) != (previous_value <= 0))
                lower.push_back(previous + (previous_value/(previous_value-value))*(current-previous));
            if (value <= 0) lower.push_back(current);
            previous = current; previous_value = value;
        }
        const double whole = area({t[0],t[1],t[2]}), low = area(lower), high = whole-low;
        check(state == (low >= high ? 1u : 2u), "each mixed terminal must choose greatest covered area; ties choose smaller state");
        if (low > 1e-14 && high > 1e-14) {
            for (unsigned i = 0; i < 3; ++i) {
                const Vec2d delta = t[i] - t[(i + 1) % 3];
                const Vec3d edge = metric.linear()*Vec3d(delta.x(), delta.y(), 0);
                check(edge.norm() <= tolerance, "oracle found a mixed cell larger than world tolerance");
            }
        }
        const unsigned lost_state = state == 1 ? 2 : 1;
        losses[lost_state] += (state == 1 ? high : low)*scale;
    };
    walk(T{{Vec2d(1,0),Vec2d(0,1),Vec2d(0,0)}});
    check(position == data.bitstream.size(), "oracle must consume complete output");
    return losses;
}

void approximate_area_and_metric()
{
    SurfacePaintLegacyApprox::Options options; options.tolerance_mm = .2;
    for (const auto& hex : {"841", "845", "849"}) {
        const auto source = from_hex(hex);
        const auto result = SurfacePaintLegacyApprox::convert(source, triangle(), Transform3d::Identity(), options);
        check(bool(result), "every legitimate one-edge special side must convert");
        check(result.metrics.approximate_roots == 1 && result.metrics.approximate_nodes > 0 &&
            result.metrics.exact_nodes > 0 && result.metrics.mismatch_mm2 > 0,
            "nonrepresentable split must report measured approximation");
        check(result.metrics.max_approx_cell_mm <= options.tolerance_mm, "all approximate cells meet requested precision");
        const auto repeated = SurfacePaintLegacyApprox::convert(source, triangle(), Transform3d::Identity(), options);
        check(bool(repeated) && *result.annotation == *repeated.annotation, "conversion and ties must be deterministic");
    }
    Transform3d metric = Transform3d::Identity();
    metric.linear()(0,0) = 2; metric.linear()(0,1) = .5; metric.linear()(1,1) = 3;
    for (const auto& hex : {"841", "8444431"}) {
        const auto result = SurfacePaintLegacyApprox::convert(from_hex(hex), triangle(), metric, options);
        check(bool(result), "anisotropic/sheared one-edge and T-junction partitions must convert");
        const auto expected = partition_oracle(*result.annotation, 6, options.tolerance_mm, metric);
        check(std::abs(result.metrics.mismatch_mm2 - expected[1] - expected[2]) < 1e-12 &&
            std::abs(result.metrics.per_state_loss_mm2[1] - expected[1]) < 1e-12 &&
            std::abs(result.metrics.per_state_loss_mm2[2] - expected[2]) < 1e-12,
            "world mismatch and per-state loss must match independent partition oracle");
        metric.translation() = Vec3d(1e17,-1e17,1e17);
        const auto translated = SurfacePaintLegacyApprox::convert(from_hex(hex), triangle(), metric, options);
        check(bool(translated) && *translated.annotation == *result.annotation &&
            translated.metrics.mismatch_mm2 == result.metrics.mismatch_mm2,
            "large affine translation must not alter physical metric");
    }
}

void exact_grammar()
{
    const char* source_hex[] = {"0882", "0886", "088A"};
    const char* expected_hex[] = {"08883", "80883", "88083"};
    for (unsigned i = 0; i < 3; ++i) {
        const auto result = SurfacePaintLegacyApprox::convert(from_hex(source_hex[i]), triangle(), Transform3d::Identity());
        check(bool(result) && result.annotation->bitstream == from_hex(expected_hex[i]).bitstream &&
            result.metrics.approximate_roots == 0, "all two-edge special sides must preserve exact native child mapping");
    }
    for (const auto& hex : {"80883", "0C", "0FC", "0FFC", "1FFFFC"}) {
        const auto source = from_hex(hex);
        const auto result = SurfacePaintLegacyApprox::convert(source, triangle(), Transform3d::Identity());
        check(bool(result) && result.annotation->bitstream == source.bitstream && result.metrics.exact_roots == 1,
            "red-only and extended states must pass exactly");
    }
    const auto uniform = SurfacePaintLegacyApprox::convert(from_hex("441"), triangle(), Transform3d::Identity());
    check(bool(uniform) && uniform.annotation->bitstream == from_hex("4").bitstream,
        "hidden non-axis subdivision of uniform state must collapse exactly");
}

void failures_are_atomic()
{
    const auto check_failure = [&](const std::string& hex, SurfacePaintLegacyApprox::Options options, SurfacePaintLegacyApprox::Failure failure) {
        const auto source = from_hex(hex), copy = source;
        const auto result = SurfacePaintLegacyApprox::convert(source, triangle(), Transform3d::Identity(), options);
        check(!result && !result.annotation && result.failure == failure && source == copy,
            "failure must return expected reason, no partial annotation, and untouched source");
    };
    for (const auto& hex : {"C", "D", "F", "883", "44"}) check_failure(hex, {}, SurfacePaintLegacyApprox::Failure::Malformed);
    check_failure("2FFFFC", {}, SurfacePaintLegacyApprox::Failure::UnsupportedState);
    SurfacePaintLegacyApprox::Options options;
    options.cancelled = [] { return true; }; check_failure("841", options, SurfacePaintLegacyApprox::Failure::Cancelled);
    options = {}; options.max_nodes = 4; check_failure("841", options, SurfacePaintLegacyApprox::Failure::NodeBudget);
    options = {}; options.max_scratch_bytes = 1; check_failure("841", options, SurfacePaintLegacyApprox::Failure::ScratchBudget);
    options = {}; options.max_time_ms = 0; check_failure("841", options, SurfacePaintLegacyApprox::Failure::TimeBudget);
    options = {}; options.max_depth = 1; check_failure("841", options, SurfacePaintLegacyApprox::Failure::PrecisionLimit);
    options = {}; options.tolerance_mm = 0; check_failure("841", options, SurfacePaintLegacyApprox::Failure::InvalidInput);
    auto growing = from_hex("4");
    for (unsigned i = 0; i < 16; ++i) {
        auto parent = from_hex("41");
        parent.bitstream.insert(parent.bitstream.end(), growing.bitstream.begin(), growing.bitstream.end());
        growing = std::move(parent);
    }
    const auto unlimited_growth = SurfacePaintLegacyApprox::convert(growing, triangle(), Transform3d::Identity());
    check(bool(unlimited_growth) && unlimited_growth.metrics.exact_roots == 1,
        "seventeen uniform legacy leaves must collapse exactly with sufficient scratch");
    options = {}; options.max_scratch_bytes = 68000;
    const auto limited_growth = SurfacePaintLegacyApprox::convert(growing, triangle(), Transform3d::Identity(), options);
    check(!limited_growth && !limited_growth.annotation && limited_growth.failure == SurfacePaintLegacyApprox::Failure::ScratchBudget,
        "leaf vector growth must charge simultaneous old and replacement buffers before reserve");
    unsigned polls = 0;
    options = {}; options.tolerance_mm = .001; options.cancelled = [&] { return ++polls > 100; };
    const auto cancelled = SurfacePaintLegacyApprox::convert(from_hex("841"), triangle(), Transform3d::Identity(), options);
    check(!cancelled && !cancelled.annotation && cancelled.failure == SurfacePaintLegacyApprox::Failure::Cancelled &&
        cancelled.metrics.output_nodes > 0, "mid-conversion cancellation must discard built output");
    auto source = from_hex("4"); source.triangles_to_split.emplace_back(1,4);
    const auto bad_tail = from_hex("3"); source.bitstream.insert(source.bitstream.end(), bad_tail.bitstream.begin(), bad_tail.bitstream.end());
    const auto backup = source;
    auto mesh = triangle(); mesh.indices.push_back(mesh.indices.front());
    const auto bad_second_root = SurfacePaintLegacyApprox::convert(source, mesh, Transform3d::Identity());
    check(!bad_second_root && !bad_second_root.annotation && bad_second_root.metrics.output_nodes == 1 && source == backup,
        "malformed later root must discard previously completed roots atomically");
}

void tiny_color_loss()
{
    auto source = from_hex("8");
    for (unsigned depth = 0; depth < 12; ++depth) {
        auto parent = from_hex("41");
        parent.bitstream.insert(parent.bitstream.end(), source.bitstream.begin(), source.bitstream.end());
        source = std::move(parent);
    }
    SurfacePaintLegacyApprox::Options options; options.tolerance_mm = 2;
    const auto result = SurfacePaintLegacyApprox::convert(source, triangle(), Transform3d::Identity(), options);
    check(bool(result) && result.annotation->bitstream == from_hex("4").bitstream &&
        std::abs(result.metrics.mismatch_mm2 - 1.0/8192) < 1e-15 &&
        std::abs(result.metrics.per_state_loss_mm2[2] - 1.0/8192) < 1e-15,
        "eliminating a tiny color must report its entire true source area as loss");
}

void canonical_deferred_admission()
{
    auto its = triangle(); its.indices.push_back(its.indices.front());
    TriangleMesh mesh(its);
    using Mode = TriangleSelector::SourceGeometryMode;
    SurfacePaintLegacyApprox::Options options; options.tolerance_mm = 2;
    auto source = from_hex("041"); // Half material1, half default0: deterministic tie chooses0.
    const auto tail = from_hex("4");
    source.triangles_to_split.emplace_back(1, int(source.bitstream.size()));
    source.bitstream.insert(source.bitstream.end(), tail.bitstream.begin(), tail.bitstream.end());
    const auto converted = SurfacePaintLegacyApprox::convert(source, its, Transform3d::Identity(), options);
    check(bool(converted), "zero-winning fixture conversion must succeed");
    TriangleSelector deferred(mesh, .6f, Mode::DeferredGpuEntry);
    check(deferred.defer_deserialize(*converted.annotation) && deferred.serialize() == *converted.annotation,
        "converted painting must pass actual production deferred-selector admission");
    check(converted.annotation->triangles_to_split.size() == 1 &&
        converted.annotation->triangles_to_split[0].triangle_idx == 1 &&
        converted.annotation->triangles_to_split[0].bitstream_start_idx == 0 &&
        converted.annotation->bitstream == tail.bitstream && !converted.annotation->used_states[0] &&
        converted.annotation->used_states[1], "omitted zero roots must neither consume bits nor pollute used states");
    auto tiny = from_hex("4");
    for (unsigned i = 0; i < 12; ++i) {
        auto parent = from_hex("01");
        parent.bitstream.insert(parent.bitstream.end(), tiny.bitstream.begin(), tiny.bitstream.end());
        tiny = std::move(parent);
    }
    for (const double tolerance : {2., .2}) {
        options.tolerance_mm = tolerance;
        const auto zero = SurfacePaintLegacyApprox::convert(tiny, triangle(), Transform3d::Identity(), options);
        check(bool(zero) && zero.annotation->triangles_to_split.empty() && zero.annotation->bitstream.empty() &&
            std::none_of(zero.annotation->used_states.begin(), zero.annotation->used_states.end(), [](bool used) { return used; }),
            "all-default approximate output, including a split tree, must use canonical empty annotation");
        TriangleSelector empty(mesh, .6f, Mode::DeferredGpuEntry);
        check(empty.serialize() == *zero.annotation && !empty.has_deferred_state() &&
            std::abs(zero.metrics.per_state_loss_mm2[1] - 1.0/8192) < 1e-15,
            "canonical empty output must equal actual default selector while retaining tiny-color loss");
    }
    const auto zero_exact = SurfacePaintLegacyApprox::convert(from_hex("00003"), triangle(), Transform3d::Identity());
    check(bool(zero_exact) && zero_exact.annotation->triangles_to_split.empty() && zero_exact.annotation->bitstream.empty(),
        "exact all-default legacy tree must omit its root too");
    options.tolerance_mm = 2;
    auto with_zero_leaf = from_hex("041"); const auto red_tail = from_hex("80883");
    with_zero_leaf.triangles_to_split.emplace_back(1, int(with_zero_leaf.bitstream.size()));
    with_zero_leaf.bitstream.insert(with_zero_leaf.bitstream.end(), red_tail.bitstream.begin(), red_tail.bitstream.end());
    const auto retained_zero = SurfacePaintLegacyApprox::convert(with_zero_leaf, its, Transform3d::Identity(), options);
    check(bool(retained_zero) && retained_zero.annotation->used_states[0], "retained mixed roots must keep their default-leaf flag");
    TriangleSelector deferred_zero(mesh, .6f, Mode::DeferredGpuEntry);
    check(deferred_zero.defer_deserialize(*retained_zero.annotation), "retained default leaf metadata must pass actual deferred admission");
}

void large_conversion_node_budget()
{
    auto mesh = triangle();
    mesh.indices.resize(7, mesh.indices.front());
    const auto source = legacy_conversion_test::large_annotation(), backup = source;
    SurfacePaintLegacyApprox::Options old_limit;
    old_limit.max_nodes = 2'000'000;
    const auto rejected = SurfacePaintLegacyApprox::convert(source, mesh, Transform3d::Identity(), old_limit);
    check(!rejected && rejected.failure == SurfacePaintLegacyApprox::Failure::NodeBudget &&
        rejected.detail == "source node quota reached" && !rejected.annotation && source == backup,
        "old node ceiling must reject the large legacy input without modifying it");
    const auto converted = SurfacePaintLegacyApprox::convert(source, mesh, Transform3d::Identity());
    check(bool(converted) && converted.metrics.source_nodes == 2'097'153 &&
        converted.metrics.output_nodes > 2'000'000 && source == backup,
        "default conversion must admit more than two million source and output nodes");

    const auto tiny = from_hex("841");
    const auto before = SurfacePaintLegacyApprox::convert(tiny, triangle(), Transform3d::Identity(), old_limit);
    const auto after = SurfacePaintLegacyApprox::convert(tiny, triangle(), Transform3d::Identity());
    check(before && after && *before.annotation == *after.annotation &&
        before.metrics.peak_scratch_bytes == after.metrics.peak_scratch_bytes &&
        before.annotation.get_deleter().charged_bytes == after.annotation.get_deleter().charged_bytes,
        "raising the node ceiling must not preallocate scratch or output capacity");
}

void progress_cancellation_inside_a_root()
{
    const auto source = from_hex("841"), backup = source;
    auto metric = Transform3d::Identity(); metric.linear() *= 64.;
    const auto baseline = surface_paint_host_memory().stats().used_bytes;
    SurfacePaintLegacyApprox::Options options;
    options.progress_interval_ms = 0;
    bool saw_inner_work = false;
    uint64_t last_work = 0;
    options.progress = [&](const SurfacePaintLegacyApprox::Progress& p) {
        check(p.total_roots == 1 && p.work_units >= last_work, "conversion progress regressed");
        last_work = p.work_units;
        if (p.completed_roots == 0 && p.output_nodes > 16) saw_inner_work = true;
    };
    options.cancelled = [&] { return saw_inner_work; };
    const auto result = SurfacePaintLegacyApprox::convert(source, triangle(), metric, options);
    if (!saw_inner_work || result.failure != SurfacePaintLegacyApprox::Failure::Cancelled)
        std::cerr << "inner progress=" << saw_inner_work << " work=" << last_work << " nodes="
            << result.metrics.output_nodes << " failure=" << SurfacePaintLegacyApprox::failure_name(result.failure) << '\n';
    check(saw_inner_work && !result && result.failure == SurfacePaintLegacyApprox::Failure::Cancelled &&
        !result.annotation && source == backup && surface_paint_host_memory().stats().used_bytes == baseline,
        "progress must allow cancellation inside a large root without retaining partial output");
    options.cancelled = {};
    bool completed = false;
    options.progress = [&](const SurfacePaintLegacyApprox::Progress& p) { completed = p.completed_roots == 1; };
    const auto ready = SurfacePaintLegacyApprox::convert(source, triangle(), metric, options);
    check(ready && completed && source == backup, "successful conversion did not publish final progress");
}

void large_conversion_is_bounded_by_memory()
{
    auto mesh = triangle();
    mesh.indices.resize(61, mesh.indices.front());
    const auto source = legacy_conversion_test::large_annotation(60), backup = source;
    const auto baseline = surface_paint_host_memory().stats().used_bytes;
    {
        const auto converted = SurfacePaintLegacyApprox::convert(source, mesh, Transform3d::Identity());
        check(bool(converted) && converted.metrics.source_nodes == 20'971'503 &&
            converted.metrics.output_nodes > 20'000'000 && source == backup,
            "memory-bounded conversion must accept a compact valid value beyond 20M logical nodes");
        check(converted.metrics.peak_scratch_bytes < (128ull << 20),
            "logical node admission must not allocate expanded model-sized trees");
    }
    check(surface_paint_host_memory().stats().used_bytes == baseline,
        "large conversion candidate leaked its allocation lease");
}

void production_memory_ownership()
{
    auto& ledger = surface_paint_host_memory();
    const auto entry = ledger.stats();
    struct RestoreLimit {
        uint64_t limit;
        ~RestoreLimit() { surface_paint_host_memory().set_limit(limit); }
    } restore{entry.limit_bytes};
    const auto source = from_hex("841"), original = source;
    auto retained = SurfacePaintLegacyApprox::convert(source, triangle(), Transform3d::Identity());
    check(bool(retained), "shared converter must produce an owned candidate");
    const auto retained_bytes = retained.annotation.get_deleter().charged_bytes;
    check(retained_bytes > 0 && ledger.stats().used_bytes == entry.used_bytes + retained_bytes,
        "only the returned annotation capacities may remain charged after conversion scratch retires");
    check(retained.metrics.peak_scratch_bytes > retained_bytes,
        "private peak must include transient scratch beyond retained output");
    auto moved = std::move(retained);
    check(!retained.annotation && ledger.stats().used_bytes == entry.used_bytes + retained_bytes,
        "moving the candidate must neither duplicate nor release its memory charge");
    const auto old_value = *moved.annotation;
    ledger.set_limit(ledger.stats().used_bytes);
    const auto blocked = SurfacePaintLegacyApprox::convert(source, triangle(), Transform3d::Identity());
    check(!blocked && blocked.failure == SurfacePaintLegacyApprox::Failure::ScratchBudget && !blocked.annotation &&
        *moved.annotation == old_value && source == original && ledger.stats().used_bytes == entry.used_bytes + retained_bytes,
        "global low-memory rejection must preserve source and prior candidate without leaking charges");
    ledger.set_limit(entry.limit_bytes);
    SurfacePaintLegacyApprox::Options options;
    unsigned polls = 0;
    options.cancelled = [&] { return ++polls > 100; };
    const auto cancelled = SurfacePaintLegacyApprox::convert(source, triangle(), Transform3d::Identity(), options);
    check(!cancelled && cancelled.failure == SurfacePaintLegacyApprox::Failure::Cancelled &&
        ledger.stats().used_bytes == entry.used_bytes + retained_bytes,
        "mid-conversion cancellation must retire all admitted scratch/output capacity");
    std::thread([owned = std::move(moved)] {}).join();
    check(ledger.stats().used_bytes == entry.used_bytes,
        "worker-produced candidate must release its one global reservation on the consuming thread");
    {
        SurfacePaintHostMemoryScope outer(1);
        const auto rejected = SurfacePaintLegacyApprox::convert(source, triangle(), Transform3d::Identity());
        check(!rejected && rejected.failure == SurfacePaintLegacyApprox::Failure::ScratchBudget &&
            outer.valid && outer.used_bytes == 0 && ledger.stats().used_bytes == entry.used_bytes,
            "shared converter must respect the enclosing producer quota atomically");
    }
}
}
int main()
{
    try {
        cpu_preparation_cancels_each_pass(); bounded_grid_proof(); exact_two_edge(); exact_grammar(); approximate_area_and_metric(); failures_are_atomic(); tiny_color_loss(); canonical_deferred_admission(); large_conversion_node_budget(); progress_cancellation_inside_a_root(); large_conversion_is_bounded_by_memory(); production_memory_ownership();
        std::cout << "legacy approximation selftests passed\n"; return 0;
    }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
