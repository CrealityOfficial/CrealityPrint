// Check the production WORK relation against the accepted integer CPU oracle.
#include "slic3r/GUI/GpuSurfacePaint/Geometry/SparseFixedPoint.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTypes.hpp"

static std::string work_relation_query_source(std::string source)
{
    const std::string main = "void main()";
    const auto entry = source.find(main);
    check(entry != std::string::npos && source.find(main, entry + 1u) == std::string::npos,
        "WORK relation query requires one production main");
    source.replace(entry, main.size(), "void work_relation_original_main()");
    source += R"WORK_RELATION(
void main()
{
    if (gl_GlobalInvocationID.x != 0u) return;
    FixedRoot r = fixed_roots[0];
    control.state_write_count = classify_triangle(r.a, r.b, r.c, r.clip_enabled != 0u ? r.clip_distance : ivec3(-134217727), segments[0]);
    control.max_lod_observed = 0xaabb0002u;
}
)WORK_RELATION";
    return source;
}

static uint32_t work_relation_query(
    GLuint program, const GpuPaintPersistentHierarchyWorkingSegmentGpuRecord& segment,
    const GpuPaintSparseFixedPointRootGpuRecord& root)
{
    struct State {
        GLint program = 0, generic = 0, bindings[3]{};
        GLint64 starts[3]{}, sizes[3]{};
        GLuint buffers[3]{};
        State() {
            glGetIntegerv(GL_CURRENT_PROGRAM, &program);
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
            for (unsigned i = 0u; i < 3u; ++i) {
                const GLuint binding = std::array<GLuint,3>{4u,5u,8u}[i];
                glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, binding, &bindings[i]);
                glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, binding, &starts[i]);
                glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, binding, &sizes[i]);
            }
        }
        ~State() {
            for (unsigned i = 0u; i < 3u; ++i) {
                const GLuint binding = std::array<GLuint,3>{4u,5u,8u}[i];
                if (bindings[i] && sizes[i] > 0)
                    glBindBufferRange(GL_SHADER_STORAGE_BUFFER, binding, GLuint(bindings[i]), GLintptr(starts[i]), GLsizeiptr(sizes[i]));
                else glBindBufferBase(GL_SHADER_STORAGE_BUFFER, binding, GLuint(bindings[i]));
            }
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, GLuint(generic));
            glUseProgram(GLuint(program));
            glDeleteBuffers(3, buffers);
        }
    } saved;
    GpuPaintPersistentHierarchyWorkingControlGpuRecord result{};
    glGenBuffers(3, saved.buffers);
    check(saved.buffers[0] && saved.buffers[1] && saved.buffers[2], "WORK relation query buffers");
    const void* inputs[] = {&segment, &root, &result};
    const GLsizeiptr sizes[] = {sizeof(segment), sizeof(root), sizeof(result)};
    const GLuint bindings[] = {4u, 5u, 8u};
    for (unsigned i = 0u; i < 3u; ++i) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, saved.buffers[i]);
        glBufferData(GL_SHADER_STORAGE_BUFFER, sizes[i], inputs[i], GL_DYNAMIC_COPY);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, bindings[i], saved.buffers[i]);
    }
    glUseProgram(program);
    glDispatchCompute(1u, 1u, 1u); // Only lane0 exports a relation; no authority is constructed.
    glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, saved.buffers[2]);
    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(result), &result);
    check(glGetError() == GL_NO_ERROR && result.max_lod_observed == 0xaabb0002u,
        "WORK relation query actual shader output/readback");
    return result.state_write_count;
}

static void check_work_relation_boundaries(const std::string& work_source)
{
    using Slic3r::PaintFootprintRelation;
    struct Program {
        GLuint id = 0u;
        ~Program() { glDeleteProgram(id); }
    } program;
    program.id = link({compile(GL_COMPUTE_SHADER, work_relation_query_source(work_source))});
    enum class Kind { Inside, AabbEqual, AabbOutside, BernsteinOnly, MixedBoundary, HighLimbOutside };
    struct Case {
        const char* name;
        std::array<int32_t,3> a, b, c;
        uint32_t dimensions;
        int32_t end;
        Kind kind;
        PaintFootprintRelation relation;
    };
    const Case cases[] = {
        {"inside", {-20,0,0}, {20,0,0}, {0,20,0}, 2u, 0, Kind::Inside, PaintFootprintRelation::Inside},
        {"aabb_equal", {-20,500,0}, {20,500,0}, {0,500,10}, 2u, 0, Kind::AabbEqual, PaintFootprintRelation::Boundary},
        {"aabb_outside", {-20,501,0}, {20,501,0}, {0,501,10}, 2u, 0, Kind::AabbOutside, PaintFootprintRelation::Outside},
        {"bernstein_only", {500,300,0}, {300,500,0}, {500,500,0}, 2u, 0, Kind::BernsteinOnly, PaintFootprintRelation::Outside},
        {"mixed_cap", {-200,300,0}, {200,300,0}, {0,600,0}, 2u, 1000, Kind::MixedBoundary, PaintFootprintRelation::Boundary},
        {"high_limb_3d_outside", {67108864,67108864,67108864}, {67108865,67108864,67108864}, {67108864,67108865,67108864}, 3u, 0, Kind::HighLimbOutside, PaintFootprintRelation::Outside}
    };
    for (const auto& fixture : cases) {
        GpuPaintSparseFixedPointContract fp;
        fp.quantum_world = 1. / 1024.; fp.relation_dimensions = fixture.dimensions;
        fp.brush_end_q = fixture.end; fp.inside_radius_q = 480u; fp.outside_radius_q = 500u;
        fp.precision_edge_limit_q = 128u; fp.max_lod = 6u; fp.coordinate_error_q = 8u; fp.inside_proof_enabled = 1u;
        GpuPaintSparseFixedPointRootGpuRecord root;
        root.ax=fixture.a[0]; root.ay=fixture.a[1]; root.az=fixture.a[2];
        root.bx=fixture.b[0]; root.by=fixture.b[1]; root.bz=fixture.b[2];
        root.cx=fixture.c[0]; root.cy=fixture.c[1]; root.cz=fixture.c[2];
        GpuPaintSparseFixedPointTriangle triangle;
        triangle.vertices = {{fixture.a, fixture.b, fixture.c}};
        GpuPaintSparseFixedPointDiagnostics quantities;
        check(fp.valid() && gpu_paint_sparse_fixed_point_root_is_valid(root), "WORK relation fixture accepted numeric range");
        const auto legacy = gpu_paint_sparse_fixed_point_relation(triangle, fp, &quantities);
        const auto cpu = gpu_paint_sparse_fixed_point_working_relation(triangle, fp);
        GpuPaintSparseBernsteinDiagnostics bounds;
        const bool homogeneous = gpu_paint_sparse_fixed_point_bernstein_distance_bounds(triangle, fp, bounds);
        const uint64_t square = uint64_t(fp.outside_radius_q) * fp.outside_radius_q;
        check(cpu == fixture.relation, "WORK relation fixture independent CPU result");
        if (fixture.kind == Kind::AabbEqual)
            check(legacy == PaintFootprintRelation::Boundary && quantities.triangle_aabb_distance_squared_q == square,
                "WORK AABB tie fixture must hit strict equality");
        if (fixture.kind == Kind::BernsteinOnly)
            check(legacy == PaintFootprintRelation::Boundary && quantities.triangle_aabb_distance_squared_q <= square &&
                homogeneous && bounds.lower_distance_squared_q > square, "WORK Bernstein-only fixture must need the unresolved relation proof");
        if (fixture.kind == Kind::MixedBoundary)
            check(legacy == PaintFootprintRelation::Boundary && !homogeneous, "WORK mixed cap fixture must deny homogeneous proof");
        if (fixture.kind == Kind::AabbOutside || fixture.kind == Kind::HighLimbOutside)
            check(legacy == PaintFootprintRelation::Outside && quantities.triangle_aabb_distance_squared_q > square,
                "WORK AABB outside fixture must be independently proved before shader dispatch");
        if (fixture.kind == Kind::HighLimbOutside)
            check((quantities.triangle_aabb_distance_squared_q >> 32u) != 0u, "WORK large fixture must exercise nonzero U64 high limb");
        GpuPaintPersistentHierarchyWorkingSegmentGpuRecord segment;
        segment.root_count = 1u; segment.relation_dimensions = fp.relation_dimensions; segment.sample_count = 16u;
        segment.brush_end_q = fp.brush_end_q; segment.inside_radius_q = fp.inside_radius_q;
        segment.outside_radius_q = fp.outside_radius_q; segment.precision_edge_limit_q = fp.precision_edge_limit_q;
        segment.coverage_radius_q = 490u; segment.categorical_threshold_u16 = 32768u;
        segment.max_lod = fp.max_lod; segment.inside_proof_enabled = fp.inside_proof_enabled; segment.target_state = 2u;
        const uint32_t gpu = work_relation_query(program.id, segment, root);
        check(gpu == uint32_t(cpu), "production WORK relation must match independent CPU working oracle");
        std::cout << "WorkRelationBoundary name=" << fixture.name << " cpu=" << uint32_t(cpu) << " gpu=" << gpu
            << " aabb=" << quantities.triangle_aabb_distance_squared_q << " radius_squared=" << square << '\n';
    }
}
