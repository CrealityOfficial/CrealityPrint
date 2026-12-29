#include "slic3r/GUI/GpuSurfacePaint/Integration/BrushInputPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/StrokeQueue.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/QueuedInputPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/PersistentHierarchySegmentBuilder.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "RegressionMetrics.hpp"

#include <array>
#include <cmath>
#include <memory>
#include <stdexcept>

using namespace Slic3r;
using namespace Slic3r::GUI;
using GpuPaintTest::CaseMetrics;

namespace {
void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

GpuPaintBrushScope supported_scope()
{
    GpuPaintBrushScope scope;
    scope.gpu_available = scope.authority_tool = scope.brush_tool = scope.surface_cursor = true;
    return scope;
}

// An independent orthographic screen/plane fixture. Its plane and object axes
// are rotated differently, so locking mesh X/Y/Z cannot satisfy screen locking.
// Actual GUI raycast and GL execution are deliberately outside this test scope.
struct PlaneFixture {
    Transform3d screen_to_world = Transform3d::Identity();
    Transform3d local_to_world = Transform3d::Identity();
    TriangleMesh mesh;
    SurfacePaintFacetTopology topology;
    SurfacePaintTransformMetric metric;
    GpuPaintPersistentHierarchySegmentGeometry geometry;
    Vec2d anchor{11., -7.};

    PlaneFixture()
    {
        screen_to_world.translate(Vec3d(17., -23., 31.));
        screen_to_world.rotate(Eigen::AngleAxisd(.71, Vec3d(1., 2., 3.).normalized()));
        local_to_world.translate(Vec3d(-4., 6., 13.));
        local_to_world.rotate(Eigen::AngleAxisd(-.43, Vec3d(2., -1., 1.).normalized()));
        local_to_world.scale(Vec3d(1.25, .75, 1.5));
        indexed_triangle_set source;
        for (const Vec2d& point : std::array<Vec2d, 3>{
                Vec2d(-100., -100.), Vec2d(200., -100.), Vec2d(-100., 200.)})
            source.vertices.emplace_back(local(point + anchor));
        source.indices.emplace_back(0, 1, 2);
        mesh = TriangleMesh(source);
        PaintTopologyBuildReport topology_report;
        require(surface_paint_build_facet_topology(mesh.its, topology, topology_report) ==
            PaintTopologyBuildResult::Success, "real source topology must build");
        metric = make_surface_paint_transform_metric(local_to_world);
        GpuPaintPersistentHierarchySegmentBuildReport report;
        require(gpu_paint_prepare_persistent_hierarchy_segment_geometry(mesh, topology,
            metric, geometry, report) == GpuPaintPersistentHierarchySegmentBuildStatus::Success,
            "real transform-bound segment geometry must build");
    }

    Vec3f local(const Vec2d& screen) const
    {
        const Vec2d relative = (screen - anchor) * .1;
        return (local_to_world.inverse() *
            (screen_to_world * Vec3d(relative.x(), relative.y(), 0.))).cast<float>();
    }

    Vec2d screen(const Vec3f& local_point) const
    {
        const Vec3d point = screen_to_world.inverse() *
            (local_to_world * local_point.cast<double>());
        return point.head<2>() * 10. + anchor;
    }

    GpuPaintStrokeBrushSample sample(const Vec2d& screen_point,
        TriangleSelector::CursorType cursor, uint32_t target) const
    {
        GpuPaintStrokeBrushSample result;
        result.cursor_type = cursor;
        result.state_value = target;
        result.radius = .4f;
        result.p0 = result.p1 = local(screen_point);
        const Vec3d direction_world = screen_to_world.linear() * -Vec3d::UnitZ();
        result.dir = (local_to_world.linear().inverse() * direction_world).cast<float>().normalized();
        result.facet_hint = result.seed_cell_id = 0;
        require(gpu_paint_compute_facet_barycentric(mesh, 0u, result.p0, result.hit_barycentric),
            "fixture hits must carry the production facet barycentric contract");
        return result;
    }
};

void check_brush_wire(CaseMetrics& metrics, TriangleSelector::CursorType cursor,
    uint32_t target, bool vertical)
{
    PlaneFixture fixture;
    GpuPaintBrushInputConstraint input;
    input.begin(fixture.anchor, vertical, !vertical);
    require(input.active(), "an accepted first hit must establish an explicit axis anchor");
    GpuPaintStrokeQueue queue;
    GpuPaintQueuedStroke stroke;
    stroke.object_id = 10u; stroke.volume_id = 11u;
    stroke.mesh_idx = 0; stroke.mesh_revision = 1u;
    stroke.transform = fixture.local_to_world;
    stroke.cursor = cursor; stroke.target = target; stroke.radius = .4f;
    require(queue.begin(std::move(stroke), fixture.sample(fixture.anchor, cursor, target)),
        "the real queue must accept the constrained brush");
    std::weak_ptr<GpuPaintQueuedStroke> owner = queue.pending.front();
    for (unsigned index = 1u; index <= 64u; ++index) {
        const Vec2d raw = fixture.anchor + Vec2d(
            std::sin(double(index) * .73) * 20. + double(index) * .6,
            std::cos(double(index) * .41) * 17. + double(index) * .5);
        const Vec2d constrained = input.project(raw);
        require(vertical ? constrained.x() == fixture.anchor.x() :
            constrained.y() == fixture.anchor.y(), "raw orthogonal motion must not move the locked screen axis");
        require(vertical ? constrained.y() == raw.y() : constrained.x() == raw.x(),
            "the unlocked screen axis must preserve the actual pointer position");
        auto sample = fixture.sample(constrained, cursor, target);
        sample.mode = GpuPaintStrokeBrushMode::Capsule;
        sample.p1 = queue.pending.back()->samples.back().p0;
        require(queue.append(sample), "same-gesture constrained samples must remain accepted");
    }
    metrics.sample("captured_65_constrained_samples", uint64_t(queue.bytes()), queue.pending.size());
    queue.seal();
    require(queue.pending.size() == 1u && queue.pending.front()->sealed &&
        !queue.pending.front()->cpu_only, "accepted GPU input must stay one sealed immutable queue owner");

    std::vector<GpuPaintPersistentHierarchyWorkingSegment> segments;
    segments.reserve(queue.pending.front()->samples.size());
    PaintFacetReachabilityScratch scratch;
    for (const auto& sample : queue.pending.front()->samples) {
        const Vec2d projected = fixture.screen(sample.p0);
        require(std::abs(vertical ? projected.x() - fixture.anchor.x() :
            projected.y() - fixture.anchor.y()) < 1e-4,
            "transformed mesh samples must reproject onto the chosen screen axis");
        GpuPaintPersistentHierarchyWorkingSegment segment;
        GpuPaintPersistentHierarchySegmentBuildReport report;
        require(gpu_paint_build_persistent_hierarchy_working_segment(fixture.mesh,
            fixture.topology, fixture.geometry, sample, surface_paint_default_precision_contract(),
            segment, report, &scratch) == GpuPaintPersistentHierarchySegmentBuildStatus::Success,
            "constrained input must build a real GPU hierarchy segment");
        require(segment.operation == GpuPaintWorkingOperation::Brush &&
            segment.roots.size() == 1u && segment.roots.front().facet_id == 0u,
            "GPU brush preprocessing must retain the source facet, without CPU leaf selection");
        require(segment.fixed_point.relation_dimensions == (cursor == TriangleSelector::CIRCLE ? 2u : 3u),
            "circle and sphere must retain their respective GPU footprint dimensions");
        segments.emplace_back(std::move(segment));
    }
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingReport report;
    require(gpu_paint_build_persistent_hierarchy_working_wire(segments, target, wire, report) ==
        GpuPaintPersistentHierarchyWorkingStatus::Success && wire.segments.size() == 65u &&
        wire.target_state == target, "all constrained paint/erase samples must reach the production GPU wire");
    for (const auto& descriptor : wire.segments)
        require(descriptor.target_state == target && descriptor.operation == uint32_t(GpuPaintWorkingOperation::Brush),
            "Shift erase must preserve target zero through the Brush ABI");
    metrics.sample("production_gpu_wire_built", uint64_t(queue.bytes()), queue.pending.size());
    queue.executing = queue.pending.front()->id;
    require(queue.complete(queue.executing) && owner.expired() && queue.bytes() == 0u,
        "completion must release the constrained queue owner and its samples");
    input.reset();
    require(!input.active(), "completion cleanup must clear the input anchor");
    metrics.sample("queue_owner_released", uint64_t(queue.bytes()), queue.pending.size());
}

void check_projected_circle_rays(CaseMetrics&)
{
    PlaneFixture fixture;
    const Vec3d forward = fixture.screen_to_world.linear() * -Vec3d::UnitZ();
    auto sample = fixture.sample(fixture.anchor, TriangleSelector::CIRCLE, 1u);
    const Vec3f off_axis_eye = sample.p0 - 10.f * sample.dir + Vec3f(120.f, -10.f, 0.f);
    GpuPaintQueuedStroke frozen;
    frozen.projection = GpuPaintBrushProjection::orthographic(fixture.local_to_world, forward);
    const auto& projection = frozen.projection;
    for (const Vec3f& eye : std::array<Vec3f, 2>{off_axis_eye, -off_axis_eye}) {
        const Vec3f origin = projection.cursor_source(sample.p0, eye);
        require((sample.p0 - origin).normalized().isApprox(sample.dir, 1e-5f) &&
                projection.direction(sample.p0, eye).isApprox(sample.dir, 1e-5f),
            "panning must not change the projected cursor or frozen sample direction");
    }
    Transform3d mirrored = fixture.local_to_world;
    mirrored.scale(Vec3d(-1., 1., 1.));
    const auto reflected = GpuPaintBrushProjection::orthographic(mirrored, forward);
    const Vec3d world_ray = mirrored.linear() * reflected.direction(sample.p0, off_axis_eye).cast<double>();
    require(world_ray.normalized().isApprox(forward, 1e-5), "mirrored instance must preserve the world ray");
    const GpuPaintBrushProjection perspective;
    require(perspective.cursor_source(sample.p0, off_axis_eye) == off_axis_eye &&
            perspective.direction(sample.p0, off_axis_eye).isApprox((sample.p0 - off_axis_eye).normalized()),
        "perspective still uses the ray through the hit");

    using Status = GpuPaintPersistentHierarchySegmentBuildStatus;
    const auto build = [&]() {
        GpuPaintPersistentHierarchyWorkingSegment segment;
        GpuPaintPersistentHierarchySegmentBuildReport report;
        const auto status = gpu_paint_build_persistent_hierarchy_working_segment(fixture.mesh,
            fixture.topology, fixture.geometry, sample, surface_paint_default_precision_contract(),
            segment, report);
        if (status == Status::VisibilityFiltered)
            require(segment.roots.empty() && report.rejected_front_most == 1u,
                "skipped sample must not publish geometry");
        return status;
    };
    sample.dir = projection.direction(sample.p0, off_axis_eye);
    require(build() == Status::Success, "front-facing circle should build");
    sample.dir = -sample.dir;
    require(build() == Status::VisibilityFiltered, "reverse-facing circle should skip just this sample");
    sample.cursor_type = TriangleSelector::SPHERE;
    require(build() == Status::Success, "sphere must not inherit the circle gate");
    sample.cursor_type = TriangleSelector::CIRCLE;
    sample.facet_hint = 1;
    require(build() == Status::FacetHintOutOfRange, "invalid seed must still fail");
    sample.facet_hint = 0;
    // A 0.0005 mm right triangle has an unnormalized normal of length 2.5e-7.
    auto& normal = fixture.geometry.facet_normals_world[0];
    normal.normalize();
    normal *= 2.5e-7f;
    require(build() == Status::VisibilityFiltered, "a tiny back face is still a visibility rejection");
    sample.dir = -sample.dir;
    require(build() == Status::Success, "tiny visible facets must not be filtered by area");
    normal.setZero();
    require(build() == Status::ReachabilityFailed, "invalid normal must not be treated as hidden");
}

void check_free_brush(CaseMetrics&)
{
    GpuPaintBrushInputConstraint input;
    const Vec2d anchor(12., 34.);
    input.begin(anchor, false, false);
    for (unsigned index = 0u; index < 1024u; ++index) {
        const Vec2d raw(double(index) - 400., std::sin(double(index)) * 300.);
        require(input.project(raw) == raw, "unconstrained brushes must preserve both pointer coordinates");
    }
    input.reset();
    require(input.project(Vec2d(-7., 0.)) == Vec2d(-7., 0.), "reset input must pass through raw coordinates");
}

void check_origin_and_negative_anchor(CaseMetrics&)
{
    for (const Vec2d& anchor : std::array<Vec2d, 4>{
            Vec2d::Zero(), Vec2d(-1., -1.), Vec2d(0., -900.), Vec2d(-1200., 0.)}) {
        for (const bool vertical : {false, true}) {
            GpuPaintBrushInputConstraint input;
            input.begin(anchor, vertical, !vertical);
            require(input.active(), "origin and off-canvas coordinates are valid explicit anchors");
            const Vec2d raw = anchor + Vec2d(417., -233.);
            const Vec2d expected = vertical ? Vec2d(anchor.x(), raw.y()) : Vec2d(raw.x(), anchor.y());
            require(input.project(raw) == expected, "no valid coordinate may be mistaken for an empty-anchor sentinel");
        }
    }
}

void check_miss_and_surface_gap(CaseMetrics& metrics)
{
    GpuPaintBrushInputConstraint input;
    GpuPaintStrokeQueue queue;
    require(!input.active() && input.project(Vec2d(77., 33.)) == Vec2d(77., 33.),
        "hover or an initial miss must not establish a painting anchor");
    PlaneFixture fixture;
    input.begin(fixture.anchor, true, false);
    GpuPaintQueuedStroke stroke;
    stroke.cursor = TriangleSelector::CIRCLE; stroke.target = 2u;
    require(queue.begin(std::move(stroke), fixture.sample(fixture.anchor, TriangleSelector::CIRCLE, 2u)),
        "first valid hit must start the real brush queue");
    const Vec2d miss = input.project(fixture.anchor + Vec2d(900., 1000.));
    require(miss.x() == fixture.anchor.x() && queue.pending.front()->samples.size() == 1u,
        "a surface miss must retain the axis while producing no sample");
    // A missing ray breaks the capsule independently of the axis anchor. A
    // later valid point uses the same anchor but starts a point primitive.
    auto resumed = fixture.sample(input.project(fixture.anchor + Vec2d(15., 8.)), TriangleSelector::CIRCLE, 2u);
    require(resumed.mode == GpuPaintStrokeBrushMode::Sphere && queue.append(resumed),
        "re-entry after a gap must start a point footprint without joining unrelated surfaces");
    require(std::abs(fixture.screen(queue.pending.front()->samples.back().p0).x() - fixture.anchor.x()) < 1e-4,
        "re-entry must not re-anchor to the raw orthogonal mouse position");
    metrics.sample("surface_gap_then_reentry", queue.bytes(), queue.pending.size());
    queue.clear(); input.reset();
}

void check_frozen_mode(CaseMetrics&)
{
    GpuPaintBrushInputConstraint input;
    const Vec2d anchor(50., 60.);
    bool ui_vertical = true, ui_horizontal = false;
    input.begin(anchor, ui_vertical, ui_horizontal);
    ui_vertical = false; ui_horizontal = true;
    require(input.project(Vec2d(80., 90.)) == Vec2d(50., 90.),
        "a UI direction change must not alter the captured gesture's frozen axis");
    input.reset();
    input.begin(Vec2d(17., 23.), ui_vertical, ui_horizontal);
    require(input.project(Vec2d(-80., -90.)) == Vec2d(-80., 23.),
        "the next accepted gesture must capture the new UI direction and anchor");
}

void check_release_and_new_anchor(CaseMetrics&)
{
    GpuPaintBrushInputConstraint input;
    for (unsigned index = 0u; index < 512u; ++index) {
        const Vec2d anchor(double(index) - 100., double(index) * 2.);
        const bool vertical = (index % 2u) != 0u;
        input.begin(anchor, vertical, !vertical);
        const Vec2d raw = anchor + Vec2d(12., 17.);
        require(input.project(raw) == (vertical ? Vec2d(anchor.x(), raw.y()) : Vec2d(raw.x(), anchor.y())),
            "each accepted gesture must use its own first hit");
        input.reset();
        require(!input.active() && input.project(raw) == raw,
            "release/cancel/reset must not leak the old anchor into the next gesture");
    }
}

void check_outside_release_and_rejected_input(CaseMetrics& metrics)
{
    for (const bool lost_up : {false, true}) {
        GpuPaintBrushInputConstraint input;
        GpuPaintStrokeQueue queue;
        GpuPaintSingleStrokeInputGate gate;
        GpuPaintQueuedStroke stroke;
        stroke.cursor = TriangleSelector::SPHERE; stroke.target = 2u;
        GpuPaintStrokeBrushSample first;
        first.cursor_type = stroke.cursor; first.state_value = stroke.target;
        first.radius = 1.f; first.dir = -Vec3f::UnitZ();
        require(queue.begin(std::move(stroke), first), "accepted gesture must own one real queue item");
        input.begin(Vec2d(0., 0.), true, false);
        bool rejected = false, region_capture = false;
        // The production release cleanup owns sealing even when Up is outside
        // the surface or inferred from a button-free Moving event.
        gpu_paint_stop_queued_input(queue, gate, rejected, region_capture, 0u);
        input.reset();
        require(queue.capturing == 0u && queue.pending.front()->sealed && !input.active(),
            "outside/lost Up cleanup must seal accepted input and release the axis anchor");
        GpuPaintInputActivity activity;
        activity.queue_pending = true;
        require(gate.consume(activity, GpuPaintInputEvent::LeftDown, GpuPaintSingleStrokeInputGate::left),
            "a later Down must remain rejected while the constrained stroke is pending");
        queue.executing = queue.pending.front()->id;
        require(queue.complete(queue.executing), "the accepted pending stroke must complete normally");
        activity.queue_pending = false;
        require(gate.consume(activity, GpuPaintInputEvent::Dragging, GpuPaintSingleStrokeInputGate::left),
            "a rejected held gesture must not establish a new axis after completion");
        require(!input.active(), "rejected input must not own an axis anchor");
        const auto release = lost_up ? GpuPaintInputEvent::Moving : GpuPaintInputEvent::LeftUp;
        gate.consume(activity, release, 0u);
        require(!gate.consume(activity, GpuPaintInputEvent::LeftDown, GpuPaintSingleStrokeInputGate::left),
            "only a fresh gesture after real/inferred release may start");
        input.begin(Vec2d(71., 19.), false, true);
        require(input.project(Vec2d(-40., 90.)) == Vec2d(-40., 19.),
            "fresh input after outside release must use its new anchor");
        input.reset();
        metrics.sample(lost_up ? "lost_up_recovered" : "outside_up_recovered", queue.bytes(), queue.pending.size());
    }
}

void check_gpu_scope_axis_admission(CaseMetrics&)
{
    for (const bool vertical : {false, true}) {
        auto scope = supported_scope();
        scope.vertical_only = vertical; scope.horizontal_only = !vertical;
        require(scope.supported(),
            "vertical/horizontal circle or sphere must keep the GPU authority scope enabled");
    }
    auto height = supported_scope();
    height.surface_cursor = false; height.height_cursor = true;
    height.vertical_only = true;
    require(height.supported(), "height's existing GPU eligibility must stay independent of brush-axis controls");
}

void check_gpu_scope_negative_guards(CaseMetrics&)
{
    for (const bool vertical : {false, true}) {
        auto base = supported_scope();
        base.vertical_only = vertical; base.horizontal_only = !vertical;
        auto candidate = base; candidate.gpu_available = false;
        require(!candidate.supported(), "axis controls must not bypass unavailable GPU capability");
        candidate = base; candidate.authority_tool = false;
        require(!candidate.supported(), "unsupported painter types must remain excluded");
        candidate = base; candidate.brush_tool = false;
        require(!candidate.supported(), "a non-brush operation must not enter the brush authority scope");
        candidate = base; candidate.surface_cursor = false;
        require(!candidate.supported(), "pointer and unsupported cursors must remain excluded");
        candidate = base; candidate.overhang_only = true;
        require(candidate.supported(), "surface brushes retain GPU authority with frozen overhang filtering");
        candidate.surface_cursor = false; candidate.height_cursor = true;
        require(!candidate.supported(), "height overhang remains excluded");
    }
}
void check_overhang_source_roots(CaseMetrics& metrics)
{
    // Adjacent horizontal and 60-degree undersides within one large footprint.
    indexed_triangle_set source;
    source.vertices = {Vec3f(0,0,0), Vec3f(2,0,0), Vec3f(0,2,0), Vec3f(0,-1,std::sqrt(3.f))};
    source.indices = {Vec3i32(0,2,1), Vec3i32(0,1,3)};
    TriangleMesh mesh(source);
    SurfacePaintFacetTopology topology;
    PaintTopologyBuildReport topology_report;
    require(surface_paint_build_facet_topology(mesh.its, topology, topology_report) ==
        PaintTopologyBuildResult::Success, "folded fixture topology");
    using Status = GpuPaintPersistentHierarchySegmentBuildStatus;
    for (int variant = 0; variant != 4; ++variant) {
        Transform3d transform = Transform3d::Identity();
        if (variant != 0) {
            transform.rotate(Eigen::AngleAxisd(variant == 3 ? 2.6 : .15, Vec3d::UnitX()));
            transform.scale(Vec3d(variant == 2 ? -1.4 : 1.4, .7, 1.8));
        }
        const auto metric = make_surface_paint_transform_metric(transform);
        GpuPaintPersistentHierarchySegmentGeometry geometry;
        GpuPaintPersistentHierarchySegmentBuildReport report;
        require(gpu_paint_prepare_persistent_hierarchy_segment_geometry(mesh, topology, metric,
            geometry, report) == Status::Success, "transformed geometry cache");
        for (const auto cursor : {TriangleSelector::CIRCLE, TriangleSelector::SPHERE}) {
            for (float angle : {0.f, 22.f, 45.f, 90.f}) {
                for (int seed = 0; seed != 2; ++seed) {
                    GpuPaintStrokeBrushSample sample;
                    sample.cursor_type = cursor; sample.radius = 20.f;
                    sample.p0 = Vec3f(.5f,.25f,0); sample.p1 = sample.p0;
                    const Vec3f view = -geometry.facet_normals_world[seed].normalized();
                    sample.dir = (metric.world_to_local_linear * view.cast<double>()).cast<float>();
                    sample.facet_hint = seed; sample.seed_cell_id = seed; sample.state_value = 1u;
                    sample.overhang_angle = angle;
                    GpuPaintPersistentHierarchyWorkingSegment segment;
                    const auto status = gpu_paint_build_persistent_hierarchy_working_segment(mesh,
                        topology, geometry, sample, surface_paint_default_precision_contract(), segment, report);
                    // Independent legacy equation using local normals and inverse-transpose.
                    const auto admits = [&](int facet) {
                        const auto& tri = mesh.its.indices[facet];
                        const Vec3f normal = (mesh.its.vertices[tri[1]]-mesh.its.vertices[tri[0]]).cross(
                            mesh.its.vertices[tri[2]]-mesh.its.vertices[tri[0]]).normalized();
                        const Vec3f world = (transform.linear().inverse().transpose().cast<float>() * normal).normalized();
                        return world.z() < -std::cos(Geometry::deg2rad(angle));
                    };
                    if (!admits(seed)) {
                        require(status == Status::OverhangFiltered && segment.roots.empty(),
                            "filtered seed must be a no-op without paint roots");
                    } else {
                        require(status == Status::Success && !segment.roots.empty(), "eligible seed reaches GPU roots");
                        for (const auto& root : segment.roots)
                            require(admits(int(root.facet_id)), "GPU roots obey the legacy world-normal equation");
                        if (variant == 0 && seed == 0 && angle == 45.f)
                            require(segment.roots.size() == 1u && report.rejected_overhang != 0u,
                                "ineligible neighbor stops traversal inside the footprint");
                    }
                }
            }
        }
    }
    metrics.sample("transformed_mixed_angle_roots_checked", 0, 64u);
}

void check_overhang_frozen_queue(CaseMetrics&)
{
    PlaneFixture fixture;
    auto sample = fixture.sample(fixture.anchor, TriangleSelector::SPHERE, 1u);
    GpuPaintQueuedStroke stroke;
    stroke.cursor = sample.cursor_type; stroke.target = sample.state_value;
    stroke.overhang_angle = sample.overhang_angle = 45.f;
    const auto hash = gpu_paint_stroke_input_hash({sample});
    GpuPaintStrokeQueue queue;
    require(queue.begin(stroke, sample), "queue accepts frozen overhang input");
    sample.overhang_angle = 22.f;
    require(!queue.append(sample) && queue.pending.front()->samples.front().overhang_angle == 45.f,
        "control changes cannot replace the queued predicate");
    require(gpu_paint_stroke_input_hash({sample}) != hash, "filter changes invalidate replay identity");
    queue.seal();
    require(queue.undo_waiting() && queue.redo_waiting() && queue.pending.front()->overhang_angle == 45.f,
        "pending undo/redo retains the filter");
    require(!gpu_paint_brush_overhang_valid(std::numeric_limits<float>::quiet_NaN()),
        "invalid filter cannot become unfiltered input");
}
} // namespace

int main(int argc, char** argv)
{
    if (argc != 1 && (argc != 3 || std::string(argv[1]) != "--metrics")) {
        std::cerr << "usage: gpu_paint_axis_constrained_brush_input_tests [--metrics path.json]\n";
        return 2;
    }
    const std::filesystem::path output = argc == 3 ? argv[2] : "gpu_paint_axis_constrained_brush_input_metrics.json";
    GpuPaintTest::RegressionMetrics report("gpu_paint_axis_constrained_brush_input",
        "CPU production axis/scope policies, real StrokeQueue, transformed planar input fixture and production GPU segment/wire ABI; no wx events, actual raycast, GL dispatch, GPU memory or model benchmark");
    for (const auto cursor : {TriangleSelector::CIRCLE, TriangleSelector::SPHERE})
        for (const uint32_t target : {2u, 0u})
            for (const bool vertical : {true, false}) {
                const std::string name = std::string(cursor == TriangleSelector::CIRCLE ? "circle_" : "sphere_") +
                    (target == 0u ? "erase_" : "paint_") + (vertical ? "vertical_gpu_wire" : "horizontal_gpu_wire");
                report.run(name.c_str(), [=](CaseMetrics& metrics) { check_brush_wire(metrics, cursor, target, vertical); });
            }
    report.run("projected_circle_picking_and_visibility", check_projected_circle_rays);
    report.run("free_brush_preserves_raw_coordinates", check_free_brush);
    report.run("origin_and_negative_anchor_are_valid", check_origin_and_negative_anchor);
    report.run("initial_miss_and_surface_gap_preserve_axis_contract", check_miss_and_surface_gap);
    report.run("axis_mode_is_frozen_until_next_gesture", check_frozen_mode);
    report.run("512_releases_cancel_and_new_anchors", check_release_and_new_anchor);
    report.run("outside_or_lost_up_then_rejected_held_gesture", check_outside_release_and_rejected_input);
    report.run("axis_modes_keep_gpu_authority_scope", check_gpu_scope_axis_admission);
    report.run("axis_modes_preserve_gpu_scope_negative_guards", check_gpu_scope_negative_guards);
    report.run("overhang_transformed_mixed_source_roots", check_overhang_source_roots);
    report.run("overhang_frozen_queue_and_replay_identity", check_overhang_frozen_queue);
    try {
        report.write(output);
    } catch (const std::exception& error) {
        std::cerr << "FAIL metrics: " << error.what() << '\n';
        return 1;
    }
    std::cout << "Metrics: " << output.string() << '\n';
    return report.passed() ? 0 : 1;
}
