#include "slic3r/GUI/GpuSurfacePaint/Rendering/IndexedSourceVisibility.hpp"

namespace indexed_source_visibility_test {
using namespace Slic3r;
using namespace Slic3r::GUI;

static void check(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

static indexed_triangle_set source_mesh()
{
    indexed_triangle_set mesh;
    constexpr uint32_t count = kGpuPaintSourceVisibilityMinFacets;
    for (uint32_t part = 0u; part < 8u; ++part) {
        const float x = part == 0u ? -4.f : part == 3u ? 4.f : 0.f;
        std::array<Vec3f, 3> vertices{Vec3f(x-.25f,-.25f,0.f),
            Vec3f(x+.25f,-.25f,0.f), Vec3f(x,.25f,0.f)};
        if (part == 5u) vertices = {Vec3f(0.f,-.25f,-.25f),
            Vec3f(0.f,.25f,-.25f), Vec3f(0.f,0.f,.25f)};
        if (part == 6u) vertices[0].x() = std::numeric_limits<float>::quiet_NaN();
        if (part == 7u) vertices[1] = vertices[2] = vertices[0];
        const int base = int(mesh.vertices.size());
        mesh.vertices.insert(mesh.vertices.end(), vertices.begin(), vertices.end());
        for (uint32_t facet = 0u; facet < count; ++facet)
            mesh.indices.emplace_back(base, base + (part == 4u ? 2 : 1), base + (part == 4u ? 1 : 2));
    }
    return mesh;
}

static void verify_ranges(const GpuPaintIndexedSourceDrawPlan& plan,
    const std::array<bool, 8>& expected)
{
    check(plan.enabled && plan.range_count <= kGpuPaintSourceVisibilityMaxDraws,
        "conservative source range plan was not admitted");
    std::vector<bool> seen(8u * kGpuPaintSourceVisibilityMinFacets, false);
    uint32_t last_end = 0u, count = 0u;
    for (uint32_t index = 0u; index < plan.range_count; ++index) {
        const auto& range = plan.ranges[index];
        check(range.facet_count && range.first_facet >= last_end,
            "source ranges overlapped or changed original order");
        for (uint32_t primitive = 0u; primitive < range.facet_count; ++primitive) {
            // This is the shader contract: gl_PrimitiveID + source_facet_base.
            const uint32_t original_facet = range.first_facet + primitive;
            check(original_facet < seen.size() && !seen[original_facet] &&
                expected[original_facet / kGpuPaintSourceVisibilityMinFacets],
                "a range changed material/normal facet identity or retained a proven culled facet");
            seen[original_facet] = true;
            ++count;
        }
        last_end = range.first_facet + range.facet_count;
    }
    for (uint32_t facet = 0u; facet < seen.size(); ++facet)
        check(seen[facet] == expected[facet / kGpuPaintSourceVisibilityMinFacets],
            "conservative source plan omitted a possibly visible original facet");
    check(count == plan.visible_facets, "source plan count mismatch");
}

static GpuPaintIndexedSourceVisibility synthetic_directory(uint32_t count, bool alternating)
{
    GpuPaintIndexedSourceVisibility index;
    index.source_facets = count * kGpuPaintSourceVisibilityMinFacets;
    index.segments.resize(count);
    for (uint32_t i = 0u; i < count; ++i) {
        auto& segment = index.segments[i];
        segment.first_facet = i * kGpuPaintSourceVisibilityMinFacets;
        segment.facet_count = kGpuPaintSourceVisibilityMinFacets;
        const bool outside = alternating ? i % 2u == 0u : i == 0u;
        segment.low = {outside ? 3. : -.25, -.25, -.25};
        segment.high = {outside ? 4. : .25, .25, .25};
    }
    return index;
}

struct RasterSample {
    float depth = 1.f, color = .12f;
};

static std::array<RasterSample, 4> compose_source_and_compact(bool skip_source_shading)
{
    struct Facet {
        float depth, source_color, compact_color;
        uint32_t coverage;
        bool mixed;
    };
    // Masks model exact four-sample coverage after the shared centroid clip.
    // Retain an occluded mixed facet and coincident mixed/uniform facets: the
    // source LESS winner and all subsequent compact EQUAL ties stay unchanged.
    const std::array<Facet, 5> facets{{
        {.6f, .11f, .84f, 0xFu, true},
        {.2f, .33f, .71f, 0x3u, true},
        {.1f, .52f, .52f, 0x2u, false},
        {.4f, .65f, .65f, 0xCu, false},
        {.4f, .17f, .92f, 0xCu, true}
    }};
    std::array<RasterSample, 4> samples;
    for (const auto& facet : facets)
        for (uint32_t sample = 0u; sample < samples.size(); ++sample)
            if ((facet.coverage & (1u << sample)) && facet.depth < samples[sample].depth) {
                samples[sample].depth = facet.depth;
                samples[sample].color = skip_source_shading && facet.mixed ? .07f : facet.source_color;
            }
    for (const auto& facet : facets)
        if (facet.mixed)
            for (uint32_t sample = 0u; sample < samples.size(); ++sample)
                if ((facet.coverage & (1u << sample)) && facet.depth == samples[sample].depth)
                    samples[sample].color = facet.compact_color;
    return samples;
}

static void run()
{
    GpuPaintCompactSourceShadeContract shade_contract;
    check(!gpu_paint_skip_compact_replaced_source_shading(shade_contract),
        "unproven compact coverage cannot skip source shading");
    shade_contract = {true, true, true, true, true, true, true, true, true, true};
    check(gpu_paint_skip_compact_replaced_source_shading(shade_contract),
        "opaque exact compact replacement should elide redundant source shading");
    const std::array<bool GpuPaintCompactSourceShadeContract::*, 10> shade_proofs{
        &GpuPaintCompactSourceShadeContract::exact_compact,
        &GpuPaintCompactSourceShadeContract::exact_root_labels,
        &GpuPaintCompactSourceShadeContract::centroid_surface,
        &GpuPaintCompactSourceShadeContract::source_surface_depth,
        &GpuPaintCompactSourceShadeContract::opaque_palette,
        &GpuPaintCompactSourceShadeContract::overwrite_blend,
        &GpuPaintCompactSourceShadeContract::replacement_raster_state,
        &GpuPaintCompactSourceShadeContract::transient_free,
        &GpuPaintCompactSourceShadeContract::diagnostics_free,
        &GpuPaintCompactSourceShadeContract::shader_supported};
    for (const auto proof : shade_proofs) {
        auto rejected_contract = shade_contract;
        rejected_contract.*proof = false;
        check(!gpu_paint_skip_compact_replaced_source_shading(rejected_contract),
            "a missing raster/depth/opacity proof must preserve full source shading");
    }
    // The compact output is categorical opaque color, including its five-tap
    // AA average. Its standard blend must erase arbitrary source placeholders.
    for (float placeholder : {0.f, .31f, 1.f}) {
        const float compact_color = .72f;
        const float opaque_alpha = (1.f + 1.f + 1.f + 1.f + 1.f) * .2f;
        check(opaque_alpha == 1.f && compact_color * opaque_alpha +
            placeholder * (1.f - opaque_alpha) == compact_color,
            "opaque compact AA must not expose the skipped source lighting");
    }
    const auto original_samples = compose_source_and_compact(false);
    const auto elided_samples = compose_source_and_compact(true);
    for (size_t sample = 0u; sample < original_samples.size(); ++sample)
        check(original_samples[sample].depth == elided_samples[sample].depth &&
            original_samples[sample].color == elided_samples[sample].color,
            "source shade elision must preserve exact opaque MSAA depth/color and coincident ties");
    check(elided_samples[0].color == .71f && elided_samples[1].color == .52f &&
        elided_samples[2].color == .92f && elided_samples[3].color == .92f,
        "occlusion and coincident facet ordering in the reference compositor changed");
    auto mesh = source_mesh();
    GpuPaintIndexedSourceVisibility index;
    check(gpu_paint_build_indexed_source_visibility(mesh, index) &&
        index.segments.size() == 8u && index.allocated_bytes() < kGpuPaintSourceVisibilityBudget,
        "bounded indexed source directory failed");
    check(!index.segments[6u].bounds_valid && !index.segments[6u].facing_valid &&
        !index.segments[7u].facing_valid,
        "nonfinite or degenerate source facets must fail visible");
    GpuPaintIndexedSourceVisibilityQuery query;
    auto plan = gpu_paint_plan_indexed_source_visibility(index, query);
    verify_ranges(plan, {false,true,true,false,true,true,true,true});
    check(plan.range_count == 2u && plan.frustum_culled_facets == 2u * kGpuPaintSourceVisibilityMinFacets,
        "adjacent original source ranges should coalesce");
    query.allow_backface = true;
    query.perspective = false;
    query.local_to_camera = Vec3d(0.,0.,1.);
    verify_ranges(gpu_paint_plan_indexed_source_visibility(index, query),
        {false,true,true,false,false,true,true,true});
    query.clip_coefficient_error.setConstant(.1);
    check(!gpu_paint_source_segment_back_facing(index.segments[4u], query),
        "uncertain projected winding must retain even a geometrically back-facing triangle");
    query.clip_coefficient_error.setZero();

    Eigen::Matrix4d projection = Eigen::Matrix4d::Zero();
    projection(0,0) = projection(1,1) = 1.;
    projection(2,2) = -10.1 / 9.9;
    projection(2,3) = -2. / 9.9;
    projection(3,2) = -1.;
    Eigen::Matrix4d model_view = Eigen::Matrix4d::Identity();
    model_view(2,3) = -3.;
    query.local_to_clip = projection * model_view;
    query.perspective = true;
    query.local_to_camera = Vec3d(0.,0.,3.);
    verify_ranges(gpu_paint_plan_indexed_source_visibility(index, query),
        {false,true,true,false,false,true,true,true});
    // Correct winding authorization belongs to the GL caller. The helper must
    // use the mirrored local camera, not silently assume positive determinant.
    Eigen::Matrix4d mirror = Eigen::Matrix4d::Identity();
    mirror(2,2) = -1.;
    query.local_to_clip = projection * model_view * mirror;
    query.local_to_camera = Vec3d(0.,0.,-3.);
    verify_ranges(gpu_paint_plan_indexed_source_visibility(index, query),
        {false,false,false,false,true,true,true,true});
    query.allow_backface = false;
    verify_ranges(gpu_paint_plan_indexed_source_visibility(index, query),
        {false,true,true,false,true,true,true,true});

    GpuPaintIndexedSourceVisibilitySegment grazing;
    grazing.low = {1.,-.2,-.2}; grazing.high = {1.+1e-7,.2,.2};
    query = {};
    check(!gpu_paint_source_segment_outside_frustum(grazing, query),
        "grazing frustum bounds must retain the rounding margin");
    grazing.low[0] = 1.01; grazing.high[0] = 1.02;
    check(gpu_paint_source_segment_outside_frustum(grazing, query),
        "strictly separated AABB should be rejected");
    query.clip_coefficient_error.setConstant(.1);
    check(!gpu_paint_source_segment_outside_frustum(grazing, query),
        "coefficient rounding uncertainty must enlarge the retained region");
    query = {};
    query.local_to_clip = projection;
    grazing.low = {-.2,-.2,-1.}; grazing.high = {.2,.2,1.};
    check(!gpu_paint_source_segment_outside_frustum(grazing, query),
        "near-plane and homogeneous-w intersections must remain visible");

    query = {};
    query.local_to_clip(0,0) = std::numeric_limits<double>::quiet_NaN();
    check(!gpu_paint_plan_indexed_source_visibility(index, query).enabled,
        "nonfinite camera transform must fall back to the full source draw");
    query = {};
    query.clip_coefficient_error(0,0) = -1.;
    check(!gpu_paint_plan_indexed_source_visibility(index, query).enabled,
        "invalid rounding bounds must fail visible");
    query = {};
    query.allow_backface = true;
    query.local_to_camera.x() = std::numeric_limits<double>::infinity();
    verify_ranges(gpu_paint_plan_indexed_source_visibility(index, query),
        {false,true,true,false,true,true,true,true});

    query = {};
    auto fragmented = synthetic_directory(260u, true);
    check(!gpu_paint_plan_indexed_source_visibility(fragmented, query).enabled,
        "too many visible ranges must fall back instead of dropping a draw");
    auto small_saving = synthetic_directory(21u, false);
    check(!gpu_paint_plan_indexed_source_visibility(small_saving, query).enabled,
        "less than five percent saving should keep the single source draw");
    auto exact_saving = synthetic_directory(20u, false);
    check(gpu_paint_plan_indexed_source_visibility(exact_saving, query).enabled,
        "exactly five percent source saving is admissible");
    ++exact_saving.segments.back().first_facet;
    check(!gpu_paint_plan_indexed_source_visibility(exact_saving, query).enabled,
        "malformed facet directories must not omit geometry");

    GpuPaintIndexedSourceVisibility rejected;
    const auto memory = surface_paint_host_memory().stats();
    const auto rejections = surface_paint_host_memory_thread_rejections();
    struct RestoreLimit { uint64_t value; ~RestoreLimit() { surface_paint_host_memory().set_limit(value); } } restore{memory.limit_bytes};
    surface_paint_host_memory().set_limit(memory.used_bytes);
    check(!gpu_paint_build_indexed_source_visibility(mesh, rejected) && !rejected.valid() &&
        surface_paint_host_memory().stats().used_bytes == memory.used_bytes &&
        surface_paint_host_memory_thread_rejections() == rejections,
        "optional directory failure must preserve the real budget and working admission");
}
} // namespace indexed_source_visibility_test
