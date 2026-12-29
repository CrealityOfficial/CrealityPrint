#ifndef GPU_PAINT_TEST_CUT_GPU_REENTRY_IPP
#define GPU_PAINT_TEST_CUT_GPU_REENTRY_IPP

#include "libslic3r/CutUtils.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/PaintReproject.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/HierarchyCompatibilityBridge.hpp"
#include <cmath>
#include <numeric>
#include <sstream>

// Component regression: real brush/full-red compatibility publication, actual
// Cut::perform_with_plane, and the production exact GPU reload importer. No GL
// context or UI is simulated, and the oracle does not call PaintReproject.
namespace cut_gpu_reentry_regression {
using namespace Slic3r;
using namespace Slic3r::GUI;
using Data = TriangleSelector::TriangleSplittingData;
using ImportStatus = GpuPaintAuthorityReloadImportStatus;

static void check(bool value, const char* message)
{
    if (!value) throw std::runtime_error(message);
}

static GpuPaintAuthorityReloadImportRequest import_request(const ModelVolume& volume)
{
    GpuPaintAuthorityReloadImportRequest request;
    request.volume_id = volume.id().id;
    request.facet_count = uint32_t(volume.mesh().facets_count());
    request.new_epoch_revision = {11u, 12u, 0u, 0u};
    request.structural_node_budget = 2000000u;
    request.max_output_bytes = 128u << 20u;
    request.allow_empty_value = true;
    return request;
}

static ImportStatus import_volume(const ModelVolume& volume,
    GpuPaintSparseHierarchyStoreOwner& owner, GpuPaintAuthorityReloadImportReport& report)
{
    return gpu_paint_import_authority_store_from_annotation(
        volume.mmu_segmentation_facets.get_data(), import_request(volume), owner, report);
}

static void publish_native_gpu_annotation(ModelVolume& volume)
{
    GpuPaintSparseHierarchyStoreOwner owner;
    GpuPaintAuthorityReloadImportReport imported;
    check(import_volume(volume, owner, imported) == ImportStatus::Imported &&
        imported.semantic_equivalence_verified, "cut fixture must start with an exact GPU Store");
    GpuPaintHierarchyCompatibilityOwner compatibility;
    GpuPaintHierarchyCompatibilityPrepareRequest request;
    request.rollout_stage = GpuPaintHierarchyRolloutStage::HierarchyAuthority;
    request.volume_id = volume.id().id;
    request.revision = owner.store.revision();
    request.store_identity = owner.store.identity();
    request.source_annotation_timestamp = volume.mmu_segmentation_facets.timestamp();
    request.structural_store_published = true;
    request.has_pending_work = false;
    request.require_live_selector_repair = false;
    request.prefer_streamed_plan = true;
    request.budget = SurfacePaintCompatibilityBudget::unlimited();
    check(gpu_paint_hierarchy_compatibility_mesh_hash(volume.mesh(), request.mesh_hash),
        "cut fixture mesh identity");
    GpuPaintHierarchyCompatibilityCandidate candidate;
    GpuPaintHierarchyCompatibilityReport report;
    check(gpu_paint_prepare_hierarchy_compatibility_candidate(compatibility, owner.store,
        volume.mesh(), request, candidate, report) == GpuPaintHierarchyCompatibilityStatus::Prepared,
        "cut fixture production native GPU encoder");
    check(gpu_paint_publish_hierarchy_compatibility_candidate(compatibility, candidate,
        owner.store, volume.mesh(), volume.mmu_segmentation_facets, nullptr, report) ==
            GpuPaintHierarchyCompatibilityStatus::Published,
        "cut fixture publication into actual Model annotation");
}

struct SourceFixture {
    Model model;
    ModelObject* object = nullptr;
    ModelVolume* volume = nullptr;
    explicit SourceFixture(bool full_red = true, bool transformed = false) {
        object = model.add_object();
        // Public brush updates its floor to .05 mm. A 24 mm CPU control
        // crosses that floor between its short edge and diagonal, producing
        // actual adaptive splits. Keep the native GPU/baseline cube at 26 mm.
        const double side = full_red ? 26. : 24.;
        volume = object->add_volume(make_cube(side, side, side));
        object->add_instance();
        TriangleSelector selector(volume->mesh());
        selector.set_edge_limit(0.35f);
        const auto identity = Transform3d::Identity();
        const auto box = volume->mesh().bounding_box();
        const Vec3f center = box.center().cast<float>();
        const auto stroke = [&](const Vec3f& hit, const Vec3f& camera, float radius, unsigned state) {
            // Actual public brush traversal and actual native full-red grammar.
            // Iterating roots is the same restricted-facet consumer contract used
            // by the CPU mirror, without fabricating an encoded subdivision tree.
            for (int root = 0; root < int(volume->mesh().facets_count()); ++root) {
                auto cursor = TriangleSelector::SinglePointCursor::cursor_factory(
                    hit, camera, radius, TriangleSelector::SPHERE, identity, {});
                selector.select_patch(root, std::move(cursor), EnforcerBlockerType(state),
                    identity, true, 0.f, full_red);
            }
        };
        stroke(Vec3f(center.x()-2.f, float(box.min.y()), center.z()+1.f),
            Vec3f(center.x(), float(box.min.y())-20.f, center.z()), 5.4f, 2u);
        stroke(Vec3f(center.x()+4.f, float(box.min.y()), center.z()-2.f),
            Vec3f(center.x(), float(box.min.y())-20.f, center.z()), 3.7f, 4u);
        // This entire upper face is unchanged by the first horizontal cut, but
        // carries a genuinely mixed tree so byte-copy checks detect re-sampling.
        stroke(Vec3f(center.x()-3.f, center.y()+1.f, float(box.max.z())),
            Vec3f(center.x(), center.y(), float(box.max.z())+20.f), 3.8f, 22u);
        volume->mmu_segmentation_facets.set(selector);
        check(!volume->mmu_segmentation_facets.empty() && selector.get_triangles().size() > 12u,
            "cut fixture real brush must create mixed source leaves");
        if (full_red) publish_native_gpu_annotation(*volume);
        else {
            bool has_adaptive = false;
            for (const auto& triangle : selector.get_triangles())
                has_adaptive |= triangle.valid() && triangle.is_split() &&
                    triangle.number_of_split_sides() != 3;
            check(has_adaptive, "CPU control brush must contain a real one/two-edge split");
        }
        if (transformed) {
            Transform3d matrix = Transform3d::Identity();
            matrix.linear() = (Eigen::AngleAxisd(0.29, Vec3d::UnitZ()) *
                Eigen::AngleAxisd(-0.17, Vec3d::UnitY())).toRotationMatrix() *
                Vec3d(-1.3, 0.8, 1.6).asDiagonal();
            matrix.translation() = Vec3d(18., 11., 25.);
            volume->set_transformation(matrix);
        }
    }
};

struct Leaf {
    std::array<Vec3d, 3> vertices;
    unsigned state = 0u;
};

static double segment_distance_squared(const Vec3d& p, const Vec3d& a, const Vec3d& b)
{
    const Vec3d edge = b-a;
    const double denominator = edge.squaredNorm();
    const double t = denominator > 0. ? std::clamp((p-a).dot(edge)/denominator, 0., 1.) : 0.;
    return (p-(a+t*edge)).squaredNorm();
}

// Pure geometry oracle over the actual source Selector's decoded leaves. This
// is intentionally independent of region overlap, seed lookup, and reprojection.
static bool contains(const std::array<Vec3d, 3>& tri, const Vec3d& p, double eps = 2e-5)
{
    const Vec3d a = tri[1]-tri[0], b = tri[2]-tri[0], q = p-tri[0];
    const Vec3d normal = a.cross(b);
    if (normal.squaredNorm() < 1e-16 || std::abs(normal.normalized().dot(q)) > eps)
        return false;
    const double aa = a.dot(a), ab = a.dot(b), bb = b.dot(b);
    const double aq = a.dot(q), bq = b.dot(q), denominator = aa*bb-ab*ab;
    if (denominator <= 1e-16) return false;
    const double u = (bb*aq-ab*bq)/denominator, v = (aa*bq-ab*aq)/denominator;
    return u >= -eps && v >= -eps && u+v <= 1.+eps;
}

static std::vector<Leaf> leaves(const ModelVolume& volume, const Transform3d& transform)
{
    TriangleSelector selector(volume.mesh());
    selector.deserialize(volume.mmu_segmentation_facets.get_data(), true);
    std::vector<Leaf> result;
    const auto& vertices = selector.get_vertices();
    for (const auto& triangle : selector.get_triangles()) {
        if (!triangle.valid() || triangle.is_split()) continue;
        Leaf leaf;
        for (unsigned v = 0; v < 3u; ++v)
            leaf.vertices[v] = transform * vertices[triangle.verts_idxs[v]].v.cast<double>();
        leaf.state = unsigned(triangle.get_state());
        result.push_back(std::move(leaf));
    }
    return result;
}

static bool expected_state(const std::vector<Leaf>& source, const Vec3d& p, unsigned& state)
{
    bool found = false;
    for (const auto& leaf : source) {
        if (!contains(leaf.vertices, p)) continue;
        if (found && state != leaf.state) return false; // Exact color boundary.
        state = leaf.state;
        found = true;
    }
    if (!found) return false; // New cap, not part of the original surface.
    constexpr double boundary_margin = 0.50;
    for (const auto& leaf : source) {
        if (leaf.state == state) continue;
        const Vec3d normal = (leaf.vertices[1]-leaf.vertices[0]).cross(
            leaf.vertices[2]-leaf.vertices[0]);
        if (normal.squaredNorm() < 1e-16) continue;
        const Vec3d unit = normal.normalized();
        const double plane_distance = unit.dot(p-leaf.vertices[0]);
        const Vec3d projected = p-unit*plane_distance;
        double distance_squared = std::numeric_limits<double>::max();
        if (contains(leaf.vertices, projected)) distance_squared = plane_distance*plane_distance;
        else for (unsigned edge = 0; edge < 3u; ++edge)
            distance_squared = std::min(distance_squared, segment_distance_squared(
                p, leaf.vertices[edge], leaf.vertices[(edge+1u)%3u]));
        // Use a physical 3D margin, including differently colored leaves around
        // a crease. This also excludes the narrow reprojection slab uncertainty.
        if (distance_squared < boundary_margin*boundary_margin) return false;
    }
    return true;
}

struct Coverage {
    size_t sampled = 0u, colored = 0u, unpainted = 0u;
    size_t caps = 0u, congruent = 0u, mixed_congruent = 0u, degenerate = 0u;
};

static void check_geometry(const ModelVolume& source, const ModelVolume& destination, Coverage& coverage)
{
    const Transform3d dts = source.get_matrix().inverse() * destination.get_matrix();
    const auto source_leaves = leaves(source, Transform3d::Identity());
    TriangleSelector restored(destination.mesh());
    restored.deserialize(destination.mmu_segmentation_facets.get_data(), true);
    const auto& src = source.mesh().its;
    const auto& dst = destination.mesh().its;
    for (int facet = 0; facet < int(dst.indices.size()); ++facet) {
        std::array<Vec3d, 3> tri;
        for (unsigned v = 0; v < 3u; ++v)
            tri[v] = dts * dst.vertices[dst.indices[facet][v]].cast<double>();
        bool congruent = false;
        for (int root = 0; root < int(src.indices.size()); ++root) {
            bool same = true;
            for (unsigned v = 0; v < 3u; ++v)
                same &= (tri[v]-src.vertices[src.indices[root][v]].cast<double>()).norm() < 2e-4;
            if (!same) continue;
            congruent = true; ++coverage.congruent;
            const auto original = source.mmu_segmentation_facets.get_triangle_as_string(root);
            const auto copied = destination.mmu_segmentation_facets.get_triangle_as_string(facet);
            check(copied == original, "Cut changed the exact wire of an unchanged same-order source face");
            if (original.size() > 1u) ++coverage.mixed_congruent;
        }
        // Cut may retain an exactly collinear cap at an existing surface
        // intersection. It has no two-dimensional interior to compare with a
        // neighboring colored surface. Still check its wire above and include
        // every facet in the strict import/annotation reload outside this oracle.
        // Keep every nonzero-area sliver: this is not an area tolerance.
        if ((tri[1]-tri[0]).cross(tri[2]-tri[0]).norm() == 0.) {
            ++coverage.degenerate;
            continue;
        }
        bool on_original_surface = false;
        const Vec3d centroid = (tri[0]+tri[1]+tri[2])/3.;
        for (const auto& leaf : source_leaves)
            on_original_surface |= contains(leaf.vertices, centroid);
        if (!on_original_surface && !congruent) {
            std::vector<int> target_leaves;
            restored.get_leaf_triangles_for_source_facet(facet, target_leaves);
            check(!target_leaves.empty(), "invented Cut cap must have a real leaf");
            for (int leaf : target_leaves)
                check(restored.get_triangles()[leaf].get_state() == EnforcerBlockerType::NONE,
                    "Cut cap inherited source surface painting");
            ++coverage.caps;
            continue;
        }
        // Non-dyadic sample weights avoid resting every probe on a grid edge.
        for (int a = 1; a <= 10; ++a) for (int b = 1; b <= 10-a; ++b) {
            const Vec3f bary(float(a)/13.f, float(b)/13.f, float(13-a-b)/13.f);
            const Vec3d p = bary[0]*tri[0] + bary[1]*tri[1] + bary[2]*tri[2];
            unsigned expected = 0u;
            if (!expected_state(source_leaves, p, expected)) continue;
            EnforcerBlockerType actual;
            check(restored.query_source_facet_state_at_barycentric(facet, bary, actual),
                "cut output must resolve a physical interior sample");
            if (unsigned(actual) != expected) {
                std::ostringstream error;
                error << "Cut paint geometry mismatch on destination facet " << facet << " at "
                    << p.transpose() << ": got " << unsigned(actual) << ", source " << expected
                    << " bary=" << bary.transpose() << " tri=[" << tri[0].transpose() << "; "
                    << tri[1].transpose() << "; " << tri[2].transpose() << "] cross_area="
                    << (tri[1]-tri[0]).cross(tri[2]-tri[0]).norm();
                throw std::runtime_error(error.str());
            }
            ++coverage.sampled;
            expected ? ++coverage.colored : ++coverage.unpainted;
        }
    }
}

static void check_annotation_reload(const ModelVolume& volume)
{
    Model reloaded;
    auto* restored = reloaded.add_object()->add_volume(volume.mesh());
    // These are the same string writer/loader called by the actual 3MF parser.
    for (int facet = 0; facet < int(volume.mesh().facets_count()); ++facet) {
        const auto wire = volume.mmu_segmentation_facets.get_triangle_as_string(facet);
        if (!wire.empty()) restored->mmu_segmentation_facets.set_triangle_from_string(facet, wire);
    }
    check(restored->mmu_segmentation_facets.get_data() == volume.mmu_segmentation_facets.get_data(),
        "Cut annotation changed on the real 3MF per-facet writer/loader roundtrip");
    GpuPaintSparseHierarchyStoreOwner owner;
    GpuPaintAuthorityReloadImportReport report;
    check(import_volume(*restored, owner, report) == ImportStatus::Imported && report.semantic_equivalence_verified,
        "persisted Cut annotation cannot re-enter the exact GPU importer");
}

// Baseline-only probe is compiled before the fix. It requires the user-visible
// failure using the real Cut producer; do not change the strict importer.
static void baseline_probe()
{
    SourceFixture fixture;
    Transform3d plane = Transform3d::Identity();
    plane.translation() = fixture.volume->get_matrix() * Vec3d::Zero();
    Cut cut(fixture.object, 0, plane,
        ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower);
    const auto& pieces = cut.perform_with_plane();
    check(pieces.size() == 2u, "real plane cut must return two objects");
    size_t imported = 0u;
    for (const auto* piece : pieces) for (const auto* volume : piece->volumes) {
        GpuPaintSparseHierarchyStoreOwner owner;
        GpuPaintAuthorityReloadImportReport report;
        const auto status = import_volume(*volume, owner, report);
        if (status == ImportStatus::Imported) ++imported;
        std::cout << "BASELINE actual_cut_gpu_import status=" << unsigned(status)
            << " failure=" << unsigned(report.failure) << " facets=" << volume->mesh().facets_count()
            << " bits=" << volume->mmu_segmentation_facets.get_data().bitstream.size() << '\n';
    }
    check(imported == 2u, "real painted Cut output must remain exactly GPU-importable; adaptive fragments violate the source grammar");
}


static Transform3d cut_plane(const ModelVolume& volume, bool oblique)
{
    Transform3d plane = Transform3d::Identity();
    plane.translation() = volume.get_matrix() * Vec3d::Zero();
    if (oblique)
        plane.linear() = (Eigen::AngleAxisd(0.41, Vec3d::UnitX()) *
            Eigen::AngleAxisd(-0.28, Vec3d::UnitY())).toRotationMatrix();
    return plane;
}

static void check_exact_cut(bool transformed)
{
    SourceFixture fixture(true, transformed);
    const auto source_before = fixture.volume->mmu_segmentation_facets.get_data();
    Cut cut(fixture.object, 0, cut_plane(*fixture.volume, transformed),
        ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower |
        ModelObjectCutAttribute::PreserveCanonicalPaint);
    const auto& pieces = cut.perform_with_plane();
    check(pieces.size() == 2u, "canonical-preserving Cut must return both real halves");
    Coverage coverage;
    for (const auto* piece : pieces) for (const auto* volume : piece->volumes) {
        GpuPaintSparseHierarchyStoreOwner owner;
        GpuPaintAuthorityReloadImportReport report;
        check(import_volume(*volume, owner, report) == ImportStatus::Imported &&
            report.semantic_equivalence_verified,
            "real GPU-painted Cut half must re-enter exact GPU painting");
        check_geometry(*fixture.volume, *volume, coverage);
        check_annotation_reload(*volume);
    }
    check(coverage.sampled > 200u && coverage.colored > 10u &&
        coverage.unpainted > 50u && coverage.caps > 0u,
        "Cut oracle must check painted/unpainted physical samples and new caps");
    if (!transformed)
        check(coverage.congruent > 0u && coverage.mixed_congruent > 0u,
            "horizontal Cut must exercise a byte-exact copied mixed source tree");
    check(fixture.volume->mmu_segmentation_facets.get_data() == source_before,
        "Cut must preserve the original source annotation");
    std::cout << "PASS actual canonical GPU Cut " << (transformed ? "oblique mirrored nonuniform" : "horizontal")
        << ": samples=" << coverage.sampled << " colored=" << coverage.colored
        << " unpainted=" << coverage.unpainted << " caps=" << coverage.caps
        << " copied_mixed=" << coverage.mixed_congruent << " degenerate=" << coverage.degenerate << '\n';

    if (!transformed) {
        // Copy one actual result object and cut it again, never a synthetic mesh.
        Model repeat;
        auto* object = repeat.add_object(*pieces.front());
        auto* source = object->volumes.front();
        Transform3d plane = Transform3d::Identity();
        plane.translation() = source->get_matrix() * Vec3d::Zero();
        plane.linear() = Eigen::AngleAxisd(0.5*PI, Vec3d::UnitY()).toRotationMatrix();
        Cut second(object, 0, plane,
            ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower |
            ModelObjectCutAttribute::PreserveCanonicalPaint);
        const auto& repeated = second.perform_with_plane();
        check(repeated.size() == 2u, "repeated canonical Cut must yield two real objects");
        Coverage repeated_coverage;
        for (const auto* piece : repeated) for (const auto* volume : piece->volumes) {
            GpuPaintSparseHierarchyStoreOwner owner;
            GpuPaintAuthorityReloadImportReport report;
            check(import_volume(*volume, owner, report) == ImportStatus::Imported &&
                report.semantic_equivalence_verified, "second Cut loses exact GPU re-entry");
            check_geometry(*source, *volume, repeated_coverage);
            check_annotation_reload(*volume);
        }
        check(repeated_coverage.sampled > 100u && repeated_coverage.caps > 0u,
            "second Cut must also run actual physical paint and cap checks");
        std::cout << "PASS repeated real Cut, annotation reload and exact GPU re-entry: samples="
            << repeated_coverage.sampled << " degenerate=" << repeated_coverage.degenerate << '\n';
    }
}

static bool has_native_adaptive_annotation(const ModelVolume& volume)
{
    SurfacePaintLegacyVolumeInput input;
    input.volume_id = volume.id().id;
    input.facet_count = uint32_t(volume.mesh().facets_count());
    input.legacy_data = &volume.mmu_segmentation_facets.get_data();
    PaintDomainPreflightReport proof;
    check(surface_paint_validate_exact_legacy_volume(input, proof) == PaintDomainPreflightFailure::None,
        "default CPU producer must emit a valid native annotation");
    return proof.topology_normalized;
}

static void check_cpu_policy_and_layer_isolation()
{
    SourceFixture canonical;
    TriangleSelector support(canonical.volume->mesh());
    // This control proves independent annotation admission, using the real
    // CPU region producer with its explicit edge floor and Adaptive default.
    std::vector<int> roots(canonical.volume->mesh().facets_count());
    std::iota(roots.begin(), roots.end(), 0);
    const auto painted_support = support.paint_region(roots,
        [](const std::array<Vec3f,3>& triangle) {
            const float lo = std::min({triangle[0].x(), triangle[1].x(), triangle[2].x()});
            const float hi = std::max({triangle[0].x(), triangle[1].x(), triangle[2].x()});
            if (hi <= 1.f) return TriangleSelector::RegionCoverage::None;
            return lo >= 1.f ? TriangleSelector::RegionCoverage::Full : TriangleSelector::RegionCoverage::Partial;
        }, EnforcerBlockerType(1), 0.25f, 65536u, 10);
    check(!painted_support.canceled && !painted_support.node_budget_exhausted,
        "cross-layer CPU support fixture must finish within its unchanged node budget");
    bool support_adaptive = false;
    for (const auto& triangle : support.get_triangles())
        support_adaptive |= triangle.valid() && triangle.is_split() && triangle.number_of_split_sides() != 3;
    check(support_adaptive, "cross-layer control must contain actual adaptive support painting");
    canonical.volume->supported_facets.set(support);
    Cut legacy(canonical.object, 0, cut_plane(*canonical.volume, false),
        ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower);
    Cut enabled(canonical.object, 0, cut_plane(*canonical.volume, false),
        ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower |
        ModelObjectCutAttribute::PreserveCanonicalPaint);
    const auto& cpu_pieces = legacy.perform_with_plane();
    const auto& gpu_pieces = enabled.perform_with_plane();
    check(cpu_pieces.size() == 2u && gpu_pieces.size() == 2u, "CPU/default and GPU Cut control geometry");
    bool cpu_has_adaptive = false;
    for (size_t part = 0; part < 2u; ++part) {
        check(cpu_pieces[part]->volumes.size() == gpu_pieces[part]->volumes.size(), "Cut layer control parts");
        for (size_t v = 0; v < cpu_pieces[part]->volumes.size(); ++v) {
            const auto& cpu = *cpu_pieces[part]->volumes[v];
            const auto& gpu = *gpu_pieces[part]->volumes[v];
            check(cpu.supported_facets.get_data() == gpu.supported_facets.get_data(),
                "MMU canonical proof must not change an independent adaptive support layer");
            GpuPaintSparseHierarchyStoreOwner owner;
            GpuPaintAuthorityReloadImportReport report;
            check(import_volume(cpu, owner, report) == ImportStatus::Imported,
                "default CPU Cut annotation must remain exactly importable");
            cpu_has_adaptive |= has_native_adaptive_annotation(cpu);
            check(import_volume(gpu, owner, report) == ImportStatus::Imported,
                "valid MMU canonical source should preserve GPU reload independently of support");
        }
    }

    check(cpu_has_adaptive, "default CPU Cut annotation must contain a native one/two-edge split");

    SourceFixture adaptive(false);
    const auto before = adaptive.volume->mmu_segmentation_facets.get_data();
    Cut control(adaptive.object, 0, cut_plane(*adaptive.volume, false),
        ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower);
    Cut requested(adaptive.object, 0, cut_plane(*adaptive.volume, false),
        ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower |
        ModelObjectCutAttribute::PreserveCanonicalPaint);
    const auto& expected = control.perform_with_plane();
    const auto& actual = requested.perform_with_plane();
    check(expected.size() == actual.size() && !actual.empty(), "adaptive source Cut control");
    for (size_t part = 0; part < actual.size(); ++part) for (size_t v = 0; v < actual[part]->volumes.size(); ++v) {
        const auto& a = *actual[part]->volumes[v];
        const auto& e = *expected[part]->volumes[v];
        check(a.mmu_segmentation_facets.get_data() == e.mmu_segmentation_facets.get_data(),
            "canonical opt-in must not approximate/rewrite a CPU adaptive source");
        GpuPaintSparseHierarchyStoreOwner owner;
        GpuPaintAuthorityReloadImportReport report;
        check(import_volume(a, owner, report) == ImportStatus::Imported,
            "GPU importer must accept the unchanged adaptive CPU topology");
    }
    check(adaptive.volume->mmu_segmentation_facets.get_data() == before,
        "adaptive control cut changed the source");
    std::cout << "PASS default CPU behavior, independent support layer, and exact adaptive-source fallback\n";
}

static void check_full_red_budget_and_cancellation()
{
    indexed_triangle_set its;
    its.vertices = {Vec3f(0,0,0), Vec3f(8,0,0), Vec3f(0,0.2f,0)};
    its.indices = {Vec3i32(0,1,2)};
    TriangleMesh mesh(its);
    const auto boundary = [](const std::array<Vec3f,3>& triangle) {
        const float hi = std::max({triangle[0].x(), triangle[1].x(), triangle[2].x()});
        return hi <= 4.f ? TriangleSelector::RegionCoverage::None : TriangleSelector::RegionCoverage::Partial;
    };
    for (size_t budget : {0u, 3u, 4u}) {
        TriangleSelector selector(mesh);
        const auto result = selector.paint_region({0}, boundary, EnforcerBlockerType(2),
            0.001f, budget, 10, nullptr, nullptr, nullptr, TriangleSelector::RegionRefinementPolicy::FullRed);
        check(result.node_budget_exhausted && result.nodes_created <= budget,
            "full-red region must retain the actual node allocation budget");
        check((budget < 4u && result.nodes_created == 0u && !selector.get_triangles()[0].is_split()) ||
            (budget == 4u && result.nodes_created == 4u && selector.get_triangles()[0].number_of_split_sides() == 3),
            "full-red region must never partially allocate its four children");
    }
    struct InspectionSelector final : TriangleSelector {
        using TriangleSelector::TriangleSelector;
        float edge_limit_squared() const { return m_edge_limit_sqr; }
    };
    InspectionSelector canceled(mesh);
    canceled.set_edge_limit(0.31f);
    const auto old_limit = canceled.edge_limit_squared();
    unsigned cancel_calls = 0u;
    const auto result = canceled.paint_region({0}, [](const std::array<Vec3f,3>&) {
            return TriangleSelector::RegionCoverage::Partial;
        }, EnforcerBlockerType(2),
        0.00001f, 65536u, 16, [&] { ++cancel_calls; return true; }, nullptr, nullptr,
        TriangleSelector::RegionRefinementPolicy::FullRed);
    check(result.canceled && cancel_calls == 1u && result.nodes_created > 0u &&
        result.nodes_created <= 65536u && canceled.edge_limit_squared() == old_limit,
        "full-red region must cancel bounded traversal and restore its prior edge limit");
    Model source, destination;
    auto* src = source.add_object()->add_volume(make_cube(26.,26.,26.));
    auto* dst = destination.add_object()->add_volume(src->mesh());
    TriangleSelector prior(dst->mesh()); prior.set_facet(0, EnforcerBlockerType(2));
    dst->mmu_segmentation_facets.set(prior);
    const auto before = dst->mmu_segmentation_facets.get_data();
    std::vector<int> provenance(src->mesh().facets_count());
    std::iota(provenance.begin(), provenance.end(), 0);
    check(!reproject_paint(*src, *dst, provenance, Transform3d::Identity(), nullptr,
        [] { return true; }, PaintReprojectRefinement::PreserveCanonicalSource) &&
        dst->mmu_segmentation_facets.get_data() == before,
        "canceled canonical reprojection must preserve the destination annotation");
    std::cout << "PASS full-red actual node limits, cancellation, and destination retention\n";
}

static void check_source_proof_cancellation()
{
    SourceFixture fixture;
    const auto before = fixture.volume->mmu_segmentation_facets.get_data();
    const auto timestamp = fixture.volume->mmu_segmentation_facets.timestamp();
    SurfacePaintLegacyVolumeInput input;
    input.volume_id = fixture.volume->id().id;
    input.facet_count = uint32_t(fixture.volume->mesh().facets_count());
    input.legacy_data = &fixture.volume->mmu_segmentation_facets.get_data();
    PaintDomainPreflightReport full, canceled;
    check(surface_paint_validate_exact_legacy_volume(input, full) == PaintDomainPreflightFailure::None &&
        full.exact_legacy_value_validated && !full.topology_normalized,
        "native brush fixture must pass the unchanged two-argument exact source proof");
    canceled = full;
    unsigned calls = 0u;
    check(surface_paint_validate_exact_legacy_volume(input, canceled, [&] { return ++calls >= 3u; }) ==
        PaintDomainPreflightFailure::Cancelled && canceled.failure == PaintDomainPreflightFailure::Cancelled &&
        !canceled.exact_legacy_value_validated && calls == 3u &&
        canceled.source_node_count > 0u && canceled.source_node_count < full.source_node_count,
        "exact source validation must cancel partial real brush traversal without retaining a success proof");
    check(fixture.volume->mmu_segmentation_facets.get_data() == before &&
        fixture.volume->mmu_segmentation_facets.timestamp() == timestamp,
        "canceled source validation mutated the source Model annotation");
    Model destination;
    auto* dst = destination.add_object()->add_volume(fixture.volume->mesh());
    TriangleSelector prior(dst->mesh()); prior.set_facet(0, EnforcerBlockerType(2));
    dst->mmu_segmentation_facets.set(prior);
    const auto retained = dst->mmu_segmentation_facets.get_data();
    std::vector<int> provenance(fixture.volume->mesh().facets_count());
    std::iota(provenance.begin(), provenance.end(), 0);
    calls = 0u;
    check(!reproject_paint(*fixture.volume, *dst, provenance, Transform3d::Identity(), nullptr,
        [&] { return ++calls >= 5u; }, PaintReprojectRefinement::PreserveCanonicalSource) &&
        calls == 5u && dst->mmu_segmentation_facets.get_data() == retained,
        "canceled source proof must abort reprojection rather than silently selecting CPU adaptive policy");
    std::cout << "PASS cancelable exact source proof observed " << canceled.source_node_count << '/'
        << full.source_node_count << " nodes and retained both source and destination\n";
}

static void check_completely_unpainted_half()
{
    SourceFixture fixture;
    TriangleSelector top_only(fixture.volume->mesh());
    const auto box = fixture.volume->mesh().bounding_box();
    const Vec3f hit(-3.f, 1.f, float(box.max.z())), camera(-3.f, 1.f, float(box.max.z())+20.f);
    const auto identity = Transform3d::Identity();
    for (int root = 0; root < int(fixture.volume->mesh().facets_count()); ++root) {
        auto cursor = TriangleSelector::SinglePointCursor::cursor_factory(
            hit, camera, 3.8f, TriangleSelector::SPHERE, identity, {});
        top_only.select_patch(root, std::move(cursor), EnforcerBlockerType(2), identity, true, 0.f, true);
    }
    fixture.volume->mmu_segmentation_facets.set(top_only);
    publish_native_gpu_annotation(*fixture.volume);
    Cut cut(fixture.object, 0, cut_plane(*fixture.volume, false),
        ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower |
        ModelObjectCutAttribute::PreserveCanonicalPaint);
    const auto& pieces = cut.perform_with_plane();
    check(pieces.size() == 2u, "top-only painted Cut must produce both halves");
    size_t completely_empty = 0u, painted = 0u;
    for (const auto* piece : pieces) for (const auto* volume : piece->volumes) {
        GpuPaintSparseHierarchyStoreOwner owner;
        GpuPaintAuthorityReloadImportReport report;
        check(import_volume(*volume, owner, report) == ImportStatus::Imported && report.semantic_equivalence_verified,
            "a completely unpainted Cut half must be admitted by the real native GPU entry contract");
        if (volume->mmu_segmentation_facets.get_data().triangles_to_split.empty()) ++completely_empty;
        else ++painted;
        check_annotation_reload(*volume);
    }
    check(completely_empty == 1u && painted == 1u,
        "empty-entry control must exercise one genuinely empty cut annotation and one painted result");
    std::cout << "PASS completely unpainted real Cut half imports as an empty native GPU epoch\n";
}

// Geometry fixture only: split every actual Cut triangle into three triangles
// meeting at its centroid. Original outer edges are retained exactly, so the
// closed surface is unchanged while all source root indices/tessellation change.
// This is not an implementation of paint reprojection or its oracle.
static TriangleMesh retriangulated(const TriangleMesh& source)
{
    indexed_triangle_set changed;
    changed.vertices = source.its.vertices;
    changed.indices.reserve(source.its.indices.size()*3u);
    for (const auto& triangle : source.its.indices) {
        const int center = int(changed.vertices.size());
        changed.vertices.push_back((source.its.vertices[triangle[0]]+
            source.its.vertices[triangle[1]]+source.its.vertices[triangle[2]])/3.f);
        for (unsigned edge = 0; edge < 3u; ++edge)
            changed.indices.emplace_back(triangle[edge], triangle[(edge+1u)%3u], center);
    }
    return TriangleMesh(std::move(changed));
}

static void check_cut_piece_keep_paint_repair()
{
    SourceFixture fixture;
    Cut cut(fixture.object, 0, cut_plane(*fixture.volume, false),
        ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower |
        ModelObjectCutAttribute::PreserveCanonicalPaint);
    const auto& pieces = cut.perform_with_plane();
    check(pieces.size() == 2u && pieces.front()->volumes.size() == 1u,
        "keep-paint repair must consume a real painted cut piece");
    const ModelVolume& original = *pieces.front()->volumes.front();
    Model gpu_model, cpu_model, canceled_model;
    auto* gpu = gpu_model.add_object(*pieces.front())->volumes.front();
    auto* cpu = cpu_model.add_object(*pieces.front())->volumes.front();
    auto* canceled = canceled_model.add_object(*pieces.front())->volumes.front();
    const auto original_facets = original.mesh().facets_count();
    check(gpu->set_mesh_keep_paint(retriangulated(original.mesh()), nullptr, nullptr,
        PaintReprojectRefinement::PreserveCanonicalSource),
        "real keep-paint repair of a cut piece must finish with canonical source policy");
    check(gpu->mesh().facets_count() == 3u*original_facets,
        "keep-paint repair must actually replace all source root tessellation");
    GpuPaintSparseHierarchyStoreOwner owner;
    GpuPaintAuthorityReloadImportReport report;
    check(import_volume(*gpu, owner, report) == ImportStatus::Imported && report.semantic_equivalence_verified,
        "canonical keep-paint repair of Cut output lost exact GPU re-entry");
    Coverage coverage;
    check_geometry(original, *gpu, coverage);
    check(coverage.sampled > 300u && coverage.colored > 15u && coverage.unpainted > 50u,
        "keep-paint repair must preserve physical painted and unpainted source samples");
    check_annotation_reload(*gpu);

    // Exercise the original three-argument/default CPU ABI, independently of
    // the new explicit producer policy. No default consumer is made full-red.
    check(cpu->set_mesh_keep_paint(retriangulated(original.mesh()), nullptr, nullptr),
        "existing default CPU keep-paint repair must still finish");
    check(import_volume(*cpu, owner, report) == ImportStatus::Imported &&
        has_native_adaptive_annotation(*cpu),
        "default CPU repair must retain an exactly importable native adaptive annotation");

    uint64_t mesh_hash = 0u;
    check(gpu_paint_hierarchy_compatibility_mesh_hash(canceled->mesh(), mesh_hash), "repair cancellation mesh identity");
    const auto original_mesh = canceled->mesh_ptr();
    std::array<Data,4> annotation_before;
    std::array<decltype(canceled->mmu_segmentation_facets.timestamp()),4> timestamps;
    for (size_t target = 0; target < 4u; ++target) {
        auto& annotation = canceled->surface_paint_annotation(SurfacePaintAnnotationTarget(target));
        annotation_before[target] = annotation.get_data();
        timestamps[target] = annotation.timestamp();
        auto& baseline = canceled->gpu_surface_paint_legacy_baselines[target];
        baseline.data = std::make_shared<const Data>(annotation.get_data());
        baseline.mesh_hash = mesh_hash;
    }
    const auto baselines = canceled->gpu_surface_paint_legacy_baselines;
    unsigned cancel_calls = 0u;
    check(!canceled->set_mesh_keep_paint(retriangulated(original.mesh()), nullptr,
        [&] { return ++cancel_calls >= 3u; }, PaintReprojectRefinement::PreserveCanonicalSource) &&
        cancel_calls == 3u && canceled->mesh_ptr() == original_mesh,
        "canceled explicit keep-paint repair must retain the exact old mesh owner");
    for (size_t target = 0; target < 4u; ++target) {
        const auto& annotation = canceled->surface_paint_annotation(SurfacePaintAnnotationTarget(target));
        const auto& baseline = canceled->gpu_surface_paint_legacy_baselines[target];
        check(annotation.get_data() == annotation_before[target] && annotation.timestamp() == timestamps[target] &&
            baseline.data == baselines[target].data && baseline.mesh_hash == baselines[target].mesh_hash,
            "canceled keep-paint repair must preserve every annotation, timestamp, and inherited baseline owner");
    }
    std::cout << "PASS actual Cut piece keep-paint repair, physical oracle, annotation reload, CPU default and cancellation\n";
}


static void check_thin_wall_normal_isolation()
{
    Model source;
    auto* object = source.add_object();
    auto* volume = object->add_volume(make_cube(26.,26.,0.1));
    object->add_instance();
    check(volume->mesh().bounding_box().size().norm()/100. > 0.1,
        "thin-wall fixture must put both opposite surfaces inside the reprojection slab");
    TriangleSelector paint(volume->mesh());
    for (int facet = 0; facet < int(volume->mesh().facets_count()); ++facet) {
        const auto& face = volume->mesh().its.indices[facet];
        const auto& vertices = volume->mesh().its.vertices;
        const Vec3f normal = (vertices[face[1]]-vertices[face[0]]).cross(
            vertices[face[2]]-vertices[face[0]]).normalized();
        if (normal.z() > 0.9f) paint.set_facet(facet, EnforcerBlockerType(1));
        else if (normal.z() < -0.9f) paint.set_facet(facet, EnforcerBlockerType(2));
    }
    volume->mmu_segmentation_facets.set(paint);
    publish_native_gpu_annotation(*volume);
    Data default_result;
    for (bool explicit_policy : {false, true}) {
        Model repaired;
        auto* result = repaired.add_object(*object)->volumes.front();
        // Invoke both actual ModelVolume APIs, retaining their production node,
        // depth and allocation budgets. Do not replace signed normal agreement
        // with absolute dot product: that would paint through this thin wall.
        const bool completed = explicit_policy ? result->set_mesh_keep_paint(
            retriangulated(result->mesh()), nullptr, nullptr,
            PaintReprojectRefinement::PreserveCanonicalSource) : result->set_mesh_keep_paint(
            retriangulated(result->mesh()), nullptr, nullptr);
        check(completed && result->mesh().facets_count() == 36u,
            "thin-wall real keep-paint retriangulation must finish under the original budgets");
        TriangleSelector restored(result->mesh());
        restored.deserialize(result->mmu_segmentation_facets.get_data(), true);
        size_t top = 0u, bottom = 0u, side = 0u;
        for (int facet = 0; facet < int(result->mesh().facets_count()); ++facet) {
            const auto& face = result->mesh().its.indices[facet];
            const auto& vertices = result->mesh().its.vertices;
            const Vec3f normal = (vertices[face[1]]-vertices[face[0]]).cross(
                vertices[face[2]]-vertices[face[0]]).normalized();
            unsigned expected = 0u;
            if (normal.z() > 0.9f) { expected = 1u; ++top; }
            else if (normal.z() < -0.9f) { expected = 2u; ++bottom; }
            else ++side;
            std::vector<int> leaf_indices;
            restored.get_leaf_triangles_for_source_facet(facet, leaf_indices);
            check(!leaf_indices.empty(), "thin-wall root must retain actual paint leaves");
            for (int leaf : leaf_indices)
                check(unsigned(restored.get_triangles()[leaf].get_state()) == expected,
                    "signed normal agreement must isolate opposite thin-wall colors in both CPU/default and canonical repair");
        }
        check(top == 6u && bottom == 6u && side == 24u,
            "thin-wall isolation must inspect every top, bottom and side root");
        check_annotation_reload(*result);
        if (!explicit_policy) default_result = result->mmu_segmentation_facets.get_data();
        else check(result->mmu_segmentation_facets.get_data() == default_result,
            "uniform thin-wall source must preserve identical CPU/default and explicit-policy color partitions");
    }
    std::cout << "PASS 0.1mm thin wall: both CPU/default and canonical real repair retain distinct top/bottom colors\n";

    // Exercise the Cut-only handedness contract directly, rather than only the
    // generic Identity-frame repair path above. The slab is wider than the wall,
    // so an absolute normal dot product would overwrite the opposite face.
    Transform3d mirror = volume->get_matrix();
    mirror.linear() = Vec3d(-1.,1.,1.).asDiagonal();
    volume->set_transformation(mirror);
    TriangleSelector source_paint(volume->mesh());
    source_paint.deserialize(volume->mmu_segmentation_facets.get_data(), true);
    for (bool explicit_policy : {false, true}) {
        Transform3d plane = Transform3d::Identity();
        plane.translation() = volume->get_matrix() * Vec3d::Zero();
        plane.linear() = Eigen::AngleAxisd(0.5*PI, Vec3d::UnitY()).toRotationMatrix();
        auto attributes = ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower;
        if (explicit_policy) attributes |= ModelObjectCutAttribute::PreserveCanonicalPaint;
        Cut cut(object, 0, plane, attributes);
        const auto& pieces = cut.perform_with_plane();
        check(pieces.size() == 2u, "thin mirrored Cut must retain both halves");
        size_t top = 0u, bottom = 0u, original_side = 0u, caps = 0u, degenerate = 0u;
        for (const auto* piece : pieces) for (const auto* result : piece->volumes) {
            const Transform3d dts = volume->get_matrix().inverse() * result->get_matrix();
            TriangleSelector restored(result->mesh());
            restored.deserialize(result->mmu_segmentation_facets.get_data(), true);
            const auto& src = volume->mesh().its;
            const auto& dst = result->mesh().its;
            for (int facet = 0; facet < int(dst.indices.size()); ++facet) {
                std::array<Vec3d,3> target;
                for (unsigned v = 0; v < 3u; ++v)
                    target[v] = dts * dst.vertices[dst.indices[facet][v]].cast<double>();
                if ((target[1]-target[0]).cross(target[2]-target[0]).norm() == 0.) {
                    ++degenerate; continue;
                }
                const Vec3d center = (target[0]+target[1]+target[2])/3.;
                unsigned expected = 0u;
                bool on_source_face = false;
                for (int root = 0; root < int(src.indices.size()); ++root) {
                    std::array<Vec3d,3> source_face;
                    for (unsigned v = 0; v < 3u; ++v)
                        source_face[v] = src.vertices[src.indices[root][v]].cast<double>();
                    const Vec3d normal = (source_face[1]-source_face[0]).cross(
                        source_face[2]-source_face[0]).normalized();
                    bool coplanar = true;
                    for (const auto& vertex : target)
                        coplanar &= std::abs(normal.dot(vertex-source_face[0])) <= 2e-5;
                    // Finite source-face containment, not merely a z-plane or
                    // normal guess. The uniform source root supplies its state.
                    if (!coplanar || !contains(source_face, center)) continue;
                    expected = unsigned(source_paint.get_triangles()[root].get_state());
                    check((normal.z() > 0.9 && expected == 1u) ||
                          (normal.z() < -0.9 && expected == 2u) ||
                          (std::abs(normal.z()) < 0.1 && expected == 0u),
                        "thin mirrored Cut source must have the actual distinct top/bottom normals and labels");
                    on_source_face = true;
                    break;
                }
                if (!on_source_face) ++caps;
                else if (expected == 1u) ++top;
                else if (expected == 2u) ++bottom;
                else ++original_side;
                std::vector<int> leaf_indices;
                restored.get_leaf_triangles_for_source_facet(facet, leaf_indices);
                check(!leaf_indices.empty(), "thin mirrored Cut positive-area root must have actual leaves");
                for (int leaf : leaf_indices)
                    check(unsigned(restored.get_triangles()[leaf].get_state()) == expected,
                        "thin mirrored Cut must preserve every positive-area top/bottom leaf and leave side/caps unpainted");
            }
            check_annotation_reload(*result);
        }
        check(top > 0u && bottom > 0u && original_side > 0u && caps > 0u,
            "thin mirrored Cut must inspect both source colors, original side faces and new caps");
        std::cout << "PASS 0.1mm thin mirrored Cut " << (explicit_policy ? "canonical" : "CPU/default")
            << ": top=" << top << " bottom=" << bottom << " side=" << original_side
            << " caps=" << caps << " degenerate=" << degenerate << '\n';
    }
}

static void check_default_cpu_mirrored_cut_geometry()
{
    SourceFixture fixture(true, true);
    Cut cut(fixture.object, 0, cut_plane(*fixture.volume, true),
        ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower);
    const auto& pieces = cut.perform_with_plane();
    check(pieces.size() == 2u, "default CPU mirrored Cut must return both halves");
    Coverage coverage;
    for (const auto* piece : pieces) for (const auto* volume : piece->volumes)
        check_geometry(*fixture.volume, *volume, coverage);
    check(coverage.sampled > 200u && coverage.colored > 10u && coverage.unpainted > 50u && coverage.caps > 0u,
        "default CPU mirrored Cut must preserve physical color without requiring canonical-policy opt-in");
    std::cout << "PASS default CPU oblique mirrored nonuniform Cut geometry: samples=" << coverage.sampled
        << " colored=" << coverage.colored << " unpainted=" << coverage.unpainted
        << " caps=" << coverage.caps << " degenerate=" << coverage.degenerate << '\n';
}

static void run()
{
    check_exact_cut(false);
    check_exact_cut(true);
    check_cpu_policy_and_layer_isolation();
    check_full_red_budget_and_cancellation();
    check_source_proof_cancellation();
    check_completely_unpainted_half();
    check_cut_piece_keep_paint_repair();
    check_thin_wall_normal_isolation();
    check_default_cpu_mirrored_cut_geometry();
}
} // namespace cut_gpu_reentry_regression

#endif
