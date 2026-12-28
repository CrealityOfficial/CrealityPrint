#ifndef libslic3r_TriangleSelector_hpp_
#define libslic3r_TriangleSelector_hpp_

// #define PRUSASLICER_TRIANGLE_SELECTOR_DEBUG


#include <cfloat>
#include <cstdint>
#include <functional>
#include <memory>
#include "Point.hpp"
#include "TriangleMesh.hpp"
#include "SurfacePaint/SurfacePaintHierarchy.hpp"

namespace Slic3r {

enum class EnforcerBlockerType : int16_t {
    // Maximum is 3. The value is serialized in TriangleSelector into 2 bits.
    NONE      = 0,
    ENFORCER  = 1,
    BLOCKER   = 2,
    // For the fuzzy skin, we use just two values (NONE and FUZZY_SKIN).
    FUZZY_SKIN = ENFORCER,
    // Maximum is 15. The value is serialized in TriangleSelector into 6 bits using a 2 bit prefix code.
    Extruder1 = ENFORCER,
    Extruder2 = BLOCKER,
    Extruder3,
    Extruder4,
    Extruder5,
    Extruder6,
    Extruder7,
    Extruder8,
    Extruder9,
    Extruder10,
    Extruder11,
    Extruder12,
    Extruder13,
    Extruder14,
    Extruder15,
    Extruder16,
    ExtruderMax = 255
};

// Following class holds information about selected triangles. It also has power
// to recursively subdivide the triangles and make the selection finer.
class TriangleSelector
{
public:
    enum class SourceGeometryMode { Eager, DeferredGpuEntry };
protected:
    class Triangle;
    struct Vertex;
    // Immutable source geometry can be shared by an isolated worker snapshot.
    // Owners must be non-null and describe this exact mesh; this constructor
    // leaves the mutable triangle/vertex arrays empty for bounded copying.
    struct ImmutableGeometryTag {};
    TriangleSelector(const TriangleMesh& mesh,
        std::shared_ptr<const std::vector<Vec3i32>> neighbors,
        std::shared_ptr<const std::vector<Vec3f>> normals,
        float edge_limit, ImmutableGeometryTag);
    TriangleSelector(const TriangleSelector& source, SourceGeometryMode source_geometry, ImmutableGeometryTag);
    std::unique_ptr<TriangleSelector> make_isolated_geometry_selector() const;
    static std::unique_ptr<TriangleSelector> make_isolated_geometry_selector(const TriangleSelector& source);
    static void reserve_isolated_geometry_storage(TriangleSelector& selector,
        size_t triangles, size_t vertices);
    // Owner-thread capture; the worker receives only this independently owned copy.
    std::unique_ptr<TriangleSelector> make_isolated_state_only_selector() const;
    bool copy_isolated_state_only_snapshot_step(TriangleSelector& snapshot,
        size_t byte_budget, bool& complete) const;
    bool isolated_state_only_snapshot_current(const TriangleSelector& snapshot) const noexcept;
    static uint64_t isolated_state_only_storage_bytes(const TriangleSelector& snapshot) noexcept;

public:
    enum CursorType {
        CIRCLE,
        SPHERE,
        POINTER,
        // BBS
        HEIGHT_RANGE,
        GAP_FILL,
    };

    struct ClippingPlane
    {
        Vec3f normal;
        float offset;
        ClippingPlane() : normal{0.f, 0.f, 1.f}, offset{FLT_MAX} {};
        explicit ClippingPlane(const std::array<float, 4> &clp) : normal{clp[0], clp[1], clp[2]}, offset{clp[3]} {}

        bool is_active() const { return offset != FLT_MAX; }

        bool is_mesh_point_clipped(const Vec3f &point) const { return normal.dot(point) - offset > 0.f; }
    };

    class Cursor
    {
    public:
        Cursor()          = delete;
        virtual ~Cursor() = default;

        bool is_pointer_in_triangle(const Triangle &tr, const std::vector<Vertex> &vertices) const;

        virtual bool is_mesh_point_inside(const Vec3f &point) const = 0;
        virtual bool is_pointer_in_triangle(const Vec3f &p1, const Vec3f &p2, const Vec3f &p3) const = 0;
        virtual int  vertices_inside(const Triangle &tr, const std::vector<Vertex> &vertices) const;
        virtual bool is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const = 0;
        virtual bool is_facet_visible(int facet_idx, const std::vector<Vec3f> &face_normals) const = 0;

        static bool is_facet_visible(const Cursor &cursor, int facet_idx, const std::vector<Vec3f> &face_normals);

    protected:
        explicit Cursor(const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_);

        Transform3f trafo;
        Vec3f       source;

        bool        uniform_scaling;
        Transform3f trafo_normal;
        float       radius;
        float       radius_sqr;
        Vec3f       dir = Vec3f(0.f, 0.f, 0.f);

        ClippingPlane clipping_plane; // Clipping plane to limit painting to not clipped facets only

        friend TriangleSelector;
    };

    class SinglePointCursor : public Cursor
    {
    public:
        SinglePointCursor()           = delete;
        ~SinglePointCursor() override = default;

        bool is_pointer_in_triangle(const Vec3f &p1, const Vec3f &p2, const Vec3f &p3) const override;

        static std::unique_ptr<Cursor> cursor_factory(const Vec3f &center, const Vec3f &camera_pos, const float cursor_radius, const CursorType cursor_type, const Transform3d &trafo_matrix, const ClippingPlane &clipping_plane)
        {
            assert(cursor_type == TriangleSelector::CursorType::CIRCLE || cursor_type == TriangleSelector::CursorType::SPHERE);
            if (cursor_type == TriangleSelector::CursorType::SPHERE)
                return std::make_unique<TriangleSelector::Sphere>(center, camera_pos, cursor_radius, trafo_matrix, clipping_plane);
            else
                return std::make_unique<TriangleSelector::Circle>(center, camera_pos, cursor_radius, trafo_matrix, clipping_plane);
        }

        static std::unique_ptr<Cursor> cursor_factory(float z_world, const Vec3f& camera_pos, const float height, const Transform3d& trafo_matrix, const ClippingPlane& clipping_plane)
        {
            return std::make_unique<TriangleSelector::HeightRange>(z_world, camera_pos, height, trafo_matrix, clipping_plane);
        }

    protected:
        explicit SinglePointCursor(const Vec3f &center_, const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_);

        Vec3f center;
    };

    class DoublePointCursor : public Cursor
    {
    public:
        DoublePointCursor()           = delete;
        ~DoublePointCursor() override = default;

        bool is_pointer_in_triangle(const Vec3f &p1, const Vec3f &p2, const Vec3f &p3) const override;

        static std::unique_ptr<Cursor> cursor_factory(const Vec3f &first_center, const Vec3f &second_center, const Vec3f &camera_pos, const float cursor_radius, const CursorType cursor_type, const Transform3d &trafo_matrix, const ClippingPlane &clipping_plane)
        {
            assert(cursor_type == TriangleSelector::CursorType::CIRCLE || cursor_type == TriangleSelector::CursorType::SPHERE);
            if (cursor_type == TriangleSelector::CursorType::SPHERE)
                return std::make_unique<TriangleSelector::Capsule3D>(first_center, second_center, camera_pos, cursor_radius, trafo_matrix, clipping_plane);
            else
                return std::make_unique<TriangleSelector::Capsule2D>(first_center, second_center, camera_pos, cursor_radius, trafo_matrix, clipping_plane);
        }

    protected:
        explicit DoublePointCursor(const Vec3f &first_center_, const Vec3f &second_center_, const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_);

        Vec3f first_center;
        Vec3f second_center;
    };

    class Sphere : public SinglePointCursor
    {
    public:
        Sphere() = delete;
        explicit Sphere(const Vec3f &center_, const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_)
            : SinglePointCursor(center_, source_, radius_world, trafo_, clipping_plane_){};
        ~Sphere() override = default;

        bool is_mesh_point_inside(const Vec3f &point) const override;
        bool is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const override;
        bool is_facet_visible(int facet_idx, const std::vector<Vec3f> &face_normals) const override { return true; }
    };

    class Circle : public SinglePointCursor
    {
    public:
        Circle() = delete;
        explicit Circle(const Vec3f &center_, const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_)
            : SinglePointCursor(center_, source_, radius_world, trafo_, clipping_plane_){};
        ~Circle() override = default;

        bool is_mesh_point_inside(const Vec3f &point) const override;
        bool is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const override;
        bool is_facet_visible(int facet_idx, const std::vector<Vec3f> &face_normals) const override
        {
            return TriangleSelector::Cursor::is_facet_visible(*this, facet_idx, face_normals);
        }
    };

    // BBS
    class HeightRange : public SinglePointCursor
    {
    public:
        HeightRange() = delete;
        // BBS: set cursor_radius to 0.1 for high smooth edge
        explicit HeightRange(float z_world_, const Vec3f& source_, float height_, const Transform3d& trafo_, const ClippingPlane& clipping_plane_);
        ~HeightRange() override = default;

        bool is_pointer_in_triangle(const Vec3f& p1, const Vec3f& p2, const Vec3f& p3) const override;
        bool is_mesh_point_inside(const Vec3f& point) const override;
        bool is_edge_inside_cursor(const Triangle& tr, const std::vector<Vertex>& vertices) const override;
        bool is_facet_visible(int facet_idx, const std::vector<Vec3f>& face_normals) const override
        {
            return true;
        }
    private:
        float m_z_world;
        float m_height;
    };

    class Capsule3D : public DoublePointCursor
    {
    public:
        Capsule3D() = delete;
        explicit Capsule3D(const Vec3f &first_center_, const Vec3f &second_center_, const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_)
            : TriangleSelector::DoublePointCursor(first_center_, second_center_, source_, radius_world, trafo_, clipping_plane_)
        {}
        ~Capsule3D() override = default;

        bool is_mesh_point_inside(const Vec3f &point) const override;
        bool is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const override;
        bool is_facet_visible(int facet_idx, const std::vector<Vec3f> &face_normals) const override { return true; }
    };

    class Capsule2D : public DoublePointCursor
    {
    public:
        Capsule2D() = delete;
        explicit Capsule2D(const Vec3f &first_center_, const Vec3f &second_center_, const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_)
            : TriangleSelector::DoublePointCursor(first_center_, second_center_, source_, radius_world, trafo_, clipping_plane_)
        {}
        ~Capsule2D() override = default;

        bool is_mesh_point_inside(const Vec3f &point) const override;
        bool is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const override;
        bool is_facet_visible(int facet_idx, const std::vector<Vec3f> &face_normals) const override
        {
            return TriangleSelector::Cursor::is_facet_visible(*this, facet_idx, face_normals);
        }
    };

    struct TriangleBitStreamMapping
    {
        // Index of the triangle to which we assign the bitstream containing splitting information.
        int triangle_idx        = -1;
        // Index of the first bit of the bitstream assigned to this triangle.
        int bitstream_start_idx = -1;

        TriangleBitStreamMapping() = default;
        explicit TriangleBitStreamMapping(int triangleIdx, int bitstreamStartIdx) : triangle_idx(triangleIdx), bitstream_start_idx(bitstreamStartIdx) {}

        friend bool operator==(const TriangleBitStreamMapping &lhs, const TriangleBitStreamMapping &rhs) { return lhs.triangle_idx == rhs.triangle_idx && lhs.bitstream_start_idx == rhs.bitstream_start_idx; }
        friend bool operator!=(const TriangleBitStreamMapping &lhs, const TriangleBitStreamMapping &rhs) { return !(lhs == rhs); }

    private:
        friend class cereal::access;
        template<class Archive> void serialize(Archive &ar) { ar(triangle_idx, bitstream_start_idx); }
    };

    struct TriangleSplittingData {
        // Vector of triangles and its indexes to the bitstream.
        std::vector<TriangleBitStreamMapping> triangles_to_split;
        // Bit stream containing splitting information.
        std::vector<bool>                     bitstream;
        // Array indicating which triangle state types are used (encoded inside bitstream).
        std::vector<bool> used_states{std::vector<bool>(static_cast<size_t>(EnforcerBlockerType::ExtruderMax) + 1, false)};

        TriangleSplittingData() = default;
        TriangleSplittingData(const TriangleSplittingData&) = default;
        TriangleSplittingData& operator=(const TriangleSplittingData&) = default;

        // Make the publication transfer explicitly allocation-free on MSVC 2019.
        TriangleSplittingData(TriangleSplittingData&& other) noexcept
            : used_states()
        {
            triangles_to_split.swap(other.triangles_to_split);
            bitstream.swap(other.bitstream);
            used_states.swap(other.used_states);
        }

        TriangleSplittingData& operator=(TriangleSplittingData&& other) noexcept
        {
            if (this != &other) {
                triangles_to_split.swap(other.triangles_to_split);
                bitstream.swap(other.bitstream);
                used_states.swap(other.used_states);
            }
            return *this;
        }

        friend bool operator==(const TriangleSplittingData &lhs, const TriangleSplittingData &rhs) {
            return lhs.triangles_to_split == rhs.triangles_to_split
                && lhs.bitstream          == rhs.bitstream
                && lhs.used_states        == rhs.used_states;
        }

        friend bool operator!=(const TriangleSplittingData &lhs, const TriangleSplittingData &rhs) { return !(lhs == rhs); }

        // Reset all used states before they are recomputed based on the bitstream.
        void reset_used_states() {
            used_states.resize(static_cast<size_t>(EnforcerBlockerType::ExtruderMax) + 1, false);
            std::fill(used_states.begin(), used_states.end(), false);
        }

        // Update used states based on the bitstream. It just iterated over the bitstream from the bitstream_start_idx till the end.
        void update_used_states(size_t bitstream_start_idx);

    private:
        friend class cereal::access;
        template<class Archive> void serialize(Archive &ar) { ar(triangles_to_split, bitstream, used_states); }
    };
    // BEGIN GPU Paint integration: atomic selector import and change tracking.
    struct PaintOpStats { enum class Operation : uint8_t { None, SelectPatch, SeedFill, BucketFill }; Operation operation = Operation::None; uint64_t elapsed_us = 0; uint64_t neighbors_precompute_us = 0; uint64_t recursive_calls = 0; uint64_t split_calls = 0; uint64_t perform_split_calls = 0; uint64_t midpoint_allocations = 0; uint64_t midpoint_reuses = 0; uint64_t remove_useless_children_calls = 0; uint64_t garbage_collect_calls = 0; uint64_t visited_facets = 0; uint64_t queue_pushes = 0; };
    struct SourceFacetStateSummary { uint32_t state = 0; bool mixed = false; };
    struct SourceFacetMicroCellState { Vec3f barycentric_center = Vec3f::Zero(); EnforcerBlockerType state = EnforcerBlockerType::NONE; };
    enum class SourceFacetMicroCellImportError : uint8_t { None, InvalidFacet, InvalidSubdivision, CellCountMismatch, InvalidState, InvalidBarycentric, LeafCountMismatch, LeafLookupFailed, DuplicateLeaf };
    struct SourceFacetMicroCellImportResult { bool success = false; SourceFacetMicroCellImportError error = SourceFacetMicroCellImportError::None; size_t first_failed_cell = size_t(-1); size_t expected_leaf_count = 0; size_t actual_leaf_count = 0; int failed_leaf_idx = -1; int duplicate_leaf_idx = -1; Vec3f first_failed_barycentric = Vec3f::Zero(); };
    struct SourceFacetMicroCellImport { int facet_idx = -1; uint32_t subdivision_level = 0; std::vector<SourceFacetMicroCellState> cell_states; };
    struct SourceFacetMicroCellBatchImportResult { bool success = false; SourceFacetMicroCellImportError error = SourceFacetMicroCellImportError::None; size_t first_failed_import = size_t(-1); int first_failed_facet = -1; size_t first_failed_cell = size_t(-1); SourceFacetMicroCellImportResult facet_result; };
    static const char* source_facet_micro_cell_import_error_name(SourceFacetMicroCellImportError error)
    {
        switch (error) {
        case SourceFacetMicroCellImportError::InvalidFacet:       return "invalid_facet";
        case SourceFacetMicroCellImportError::InvalidSubdivision: return "invalid_subdivision";
        case SourceFacetMicroCellImportError::CellCountMismatch:  return "cell_count_mismatch";
        case SourceFacetMicroCellImportError::InvalidState:       return "invalid_state";
        case SourceFacetMicroCellImportError::InvalidBarycentric: return "invalid_barycentric";
        case SourceFacetMicroCellImportError::LeafCountMismatch:  return "leaf_count_mismatch";
        case SourceFacetMicroCellImportError::LeafLookupFailed:   return "leaf_lookup_failed";
        case SourceFacetMicroCellImportError::DuplicateLeaf:      return "duplicate_leaf";
        case SourceFacetMicroCellImportError::None:
        default:                                                   return "none";
        }
    }
    // END GPU Paint integration.

    std::pair<std::vector<Vec3i32>, std::vector<Vec3i32>> precompute_all_neighbors() const;
    void precompute_all_neighbors_recursive(int facet_idx, const Vec3i32 &neighbors, const Vec3i32 &neighbors_propagated, std::vector<Vec3i32> &neighbors_out, std::vector<Vec3i32> &neighbors_normal_out) const;

    // Exact leaf graph for optional GUI compute acceleration. No GL dependency,
    // state mutation, quantization or source-facet color approximation.
    struct FillRegionGraph {
        uint64_t revision = 0;
        uint64_t topology_revision = 0;
        // Independent lifetime identity for validated geometry CSR uploads.
        // Copies/state refreshes share it; every successful rebuild gets a new one.
        std::shared_ptr<const uint8_t> topology_owner;
        std::vector<int> facets; // Sorted selector leaf indices -> compact nodes.
        std::vector<uint32_t> offsets, neighbors; // Symmetric, sorted geometry CSR.
        std::vector<uint32_t> states; // Same-state barriers are evaluated by compute.
        std::vector<uint32_t> neighbor_states; // Minimum DIFFERENT adjacent state.
        std::vector<double> areas; // Local-space areas, only for gap analysis.
        bool validated_symmetric = false;
    };
    uint64_t fill_region_revision() const noexcept { return m_fill_region_revision; }
    uint64_t fill_region_topology_revision() const noexcept { return m_fill_region_topology_revision; }
    // Selection-only changes invalidate hover/contour caches, not paint graphs.
    uint64_t seed_fill_selection_revision() const noexcept { return m_seed_fill_selection_revision; }
    void notify_seed_fill_selection_changed() noexcept { ++m_seed_fill_selection_revision; }
    // Clipping remains on the original CPU traversal (its seed exception makes
    // reachability directed). Failure leaves out unchanged.
    bool build_fill_region_graph(float angle, bool gap_analysis, uint64_t byte_budget,
                                 FillRegionGraph& out, bool topology_only = false) const;
    // Refresh accepts only validated topology graphs. Failure clears their
    // revision, states and upload identity; geometry is never partially updated.
    bool refresh_fill_region_graph_states(FillRegionGraph& graph) const;
    // Maps each selected native leaf to its ordinal key in this selector revision.
    bool fill_region_cell_keys(const FillRegionGraph& graph, uint64_t byte_budget,
                               std::vector<SurfacePaintCellKey>& out) const;

    struct FillRegionSeed {
        Vec3f hit = Vec3f::Zero();
        int source_facet = -1;
    };
    struct FillRegionCellsReport {
        const char* reason = "not_started";
        uint64_t peak_workspace_bytes = 0u;
        uint64_t required_workspace_bytes = 0u;
        uint64_t neighbor_bytes = 0u;
        uint64_t bitmap_bytes = 0u;
        uint64_t frontier_peak_bytes = 0u;
        uint64_t frontier_peak_nodes = 0u;
        uint64_t output_capacity_bytes = 0u;
        uint64_t previous_output_bytes = 0u;
        uint64_t selected_leaves = 0u;
        uint64_t visited_leaves = 0u;
        // Rejected adjacency attempts, not a unique count of clipped leaves.
        uint64_t clipped_neighbor_rejections = 0u;
        uint64_t output_cells = 0u;
        uint64_t validation_us = 0u;
        uint64_t neighbor_build_us = 0u;
        uint64_t selection_us = 0u;
        uint64_t compaction_us = 0u;
        uint64_t total_us = 0u;
        uint64_t seed_leaf_bytes = 0u;
        uint64_t seed_resolution_us = 0u;
        uint64_t failed_seed_index = UINT64_MAX;
        int failed_seed_source_facet = -1;
        const char* seed_failure_stage = "none";
    };
    // Resolve only the hit path of an exact, materialized native selector.
    // No topology/paint/selection mutation or forest-sized allocation. The key
    // addresses the current leaf (not the entire original source facet).
    // Invalid/deferred/unsupported input leaves both output values unchanged.
    bool query_surface_paint_cell_at_hit(const FillRegionSeed& seed,
        SurfacePaintCellKey& out_key, EnforcerBlockerType& out_state,
        const char*& failure_stage) const;

    // Read-only connected-color selection. Adaptive trees use positive-length
    // edge contact across selector siblings and adjacent source facets. A seed
    // leaf remains eligible; propagation rejects neighbors with any clipped
    // vertex, exactly as bucket_fill_select_triangles. No selector snapshot,
    // complete leaf CSR/key table, live selection flags or paint state changes.
    // Workspace includes the retained output and admitted private capacities;
    // the source selector is borrowed. Success atomically replaces out with
    // maximal fully selected dyadic subtrees; failure leaves out unchanged.
    // A deferred selector must be materialized before it can supply these logical keys.
    bool build_fill_region_cells(const std::vector<FillRegionSeed>& seeds,
        uint32_t target, float angle, uint64_t host_byte_budget, size_t max_cells,
        std::vector<SurfacePaintCellKey>& out, FillRegionCellsReport& report,
        const ClippingPlane& clipping = ClippingPlane{}) const;

    // Set a limit to the edge length, below which the edge will not be split by select_patch().
    // Called by select_patch() internally. Made public for debugging purposes, see TriangleSelectorGUI::render_debug().
    void set_edge_limit(float edge_limit);

    // Create new object on a TriangleMesh. The referenced mesh must
    // stay valid, a ptr to it is saved and used.
    // Only an admitted GPU painted-entry candidate may opt out of mutable
    // source geometry. The ordinary CPU selector retains its eager behavior.
    explicit TriangleSelector(const TriangleMesh& mesh, float edge_limit = 0.6f,
        SourceGeometryMode source_geometry = SourceGeometryMode::Eager);
    // A deferred source has no queryable mutable triangles/vertices. Exact
    // serialization and transient-selection retirement remain available;
    // CPU consumers must prepare an admitted detached eager selector and swap.
    bool source_geometry_deferred() const noexcept { return m_source_geometry_deferred; }
    // CPU geometry views obey the same admitted-materialization boundary.
    int get_orig_size_vertices() const { return m_orig_size_vertices; }
    const std::vector<Triangle>& get_triangles() const { ensure_state_materialized(); return m_triangles; }
    const std::vector<Vertex>& get_vertices() const { ensure_state_materialized(); return m_vertices; }
    const std::vector<Vec3i32>& get_neighbors() const { return m_neighbors; }
    std::shared_ptr<const std::vector<Vec3i32>> source_neighbors_owner() const noexcept { return m_neighbors_owner; }

    // Returns the facet_idx of the unsplit triangle containing the "hit". Returns -1 if the triangle isn't found.
    [[nodiscard]] int select_unsplit_triangle(const Vec3f &hit, int facet_idx) const;
    [[nodiscard]] int select_unsplit_triangle(const Vec3f &hit, int facet_idx, const Vec3i32 &neighbors) const;

    // Select all triangles fully inside the circle, subdivide where needed.
    void select_patch(int                       facet_start,                   // facet of the original mesh (unsplit) that the hit point belongs to
                      std::unique_ptr<Cursor> &&cursor,                        // Cursor containing information about the point where to start, camera position (mesh coords), matrix to get from mesh to world, and its shape and type.
                      EnforcerBlockerType       new_state,                     // enforcer or blocker?
                      const Transform3d        &trafo_no_translate,            // matrix to get from mesh to world without translation
                      bool                      triangle_splitting,            // If triangles will be split base on the cursor or not
                      float                     highlight_by_angle_deg = 0.f, // The maximal angle of overhang. If it is set to a non-zero value, it is possible to paint only the triangles of overhang defined by this angle in degrees.

                      bool                      red_refinement = false);     // Force four-child midpoint topology for explicit reference callers.

    void seed_fill_select_triangles(const Vec3f        &hit,                          // point where to start
                                    int                 facet_start,                  // facet of the original mesh (unsplit) that the hit point belongs to
                                    const Transform3d  &trafo_no_translate,           // matrix to get from mesh to world without translation
                                    const ClippingPlane &clp,                         // Clipping plane to limit painting to not clipped facets only
                                    float               seed_fill_angle,              // the maximal angle between two facets to be painted by the same color
                                    float               highlight_by_angle_deg = 0.f, // The maximal angle of overhang. If it is set to a non-zero value, it is possible to paint only the triangles of overhang defined by this angle in degrees.
                                    bool                force_reselection = false);   // force reselection of the triangle mesh even in cases that mouse is pointing on the selected triangle

    void bucket_fill_select_triangles(const Vec3f         &hit,                        // point where to start
                                      int                  facet_start,                // facet of the original mesh (unsplit) that the hit point belongs to
                                      const ClippingPlane &clp,                        // Clipping plane to limit painting to not clipped facets only
                                      float                seed_fill_angle,            // BBS: the maximal angle between two facets to be painted by the same color
                                      bool                 propagate,                  // if bucket fill is propagated to neighbor faces or if it fills the only facet of the modified mesh that the hit point belongs to.
                                      bool                 force_reselection = false); // force reselection of the triangle mesh even in cases that mouse is pointing on the selected triangle

    bool                 has_facets(EnforcerBlockerType state) const;
    static bool          has_facets(const TriangleSplittingData &data, EnforcerBlockerType test_state);
    int                  num_facets(EnforcerBlockerType state) const;
    // Get facets at a given state. Don't triangulate T-joints.
    indexed_triangle_set get_facets(EnforcerBlockerType state) const;
    // Get facets at a given state. Triangulate T-joints.
    indexed_triangle_set get_facets_strict(EnforcerBlockerType state) const;
    // Get edges around the selected area by seed fill.
    std::vector<Vec2i32> get_seed_fill_contour() const;
    void get_seed_fill_contour_for_facet(int facet_idx, std::vector<Vec2i32>& edges_out) const;
    void get_leaf_triangles_for_source_facet(int facet_idx, std::vector<int>& out_leaf_triangles) const;

    // BBS
    void get_facets(std::vector<indexed_triangle_set>& facets_per_type) const;

    // Set facet of the mesh to a given state. Only works for original triangles.
    void set_facet(int facet_idx, EnforcerBlockerType state);

    struct FacetSubdivisionMeasurement {
        EnforcerBlockerType dominant_state { EnforcerBlockerType::NONE };
        double surface_area { 0.0 };
        double error_area { 0.0 };
    };
    struct FacetSubdivisionResult {
        double surface_area { 0.0 };
        double error_area { 0.0 };
        size_t nodes_created { 0 };
        bool node_budget_exhausted { false };
        bool depth_limit_reached { false };
        bool canceled { false };
    };
    using FacetSubdivisionEvaluator =
        std::function<FacetSubdivisionMeasurement(int, const std::array<Vec3f, 3>&)>;
    using FacetSubdivisionCancelCallback = std::function<bool()>;

    FacetSubdivisionResult set_facets_with_subdivision(
        const std::vector<int> &facet_indices,
        const FacetSubdivisionEvaluator &evaluator,
        size_t node_budget,
        double relative_error_limit,
        double absolute_error_epsilon,
        int max_depth,
        const FacetSubdivisionCancelCallback &cancel = nullptr);

    enum class RegionCoverage {
        None,
        Partial,
        Full
    };
    using RegionCoverageEvaluator =
        std::function<RegionCoverage(const std::array<Vec3f, 3> &)>;

    // Only new splits follow this policy. Existing colored subtrees are never
    // re-partitioned to make their topology GPU-admissible.
    enum class RegionRefinementPolicy { Adaptive, FullRed };

    struct RegionPaintResult {
        size_t nodes_created { 0 };
        size_t facets_touched { 0 };
        bool   node_budget_exhausted { false };
        bool   canceled { false };
    };

    RegionPaintResult paint_region(const std::vector<int>         &start_facets,
                                   const RegionCoverageEvaluator  &coverage,
                                   EnforcerBlockerType             new_state,
                                   float                           edge_limit,
                                   size_t                          node_budget,
                                   int                             max_depth,
                                   const FacetSubdivisionCancelCallback &cancel = nullptr,
                                   const std::vector<char>        *paintable_facets = nullptr,
                                   const Transform3f              *trafo = nullptr);

    // Explicit new-split policy; retain the original adaptive entry point ABI.
    RegionPaintResult paint_region(const std::vector<int>         &start_facets,
                                   const RegionCoverageEvaluator  &coverage,
                                   EnforcerBlockerType             new_state,
                                   float                           edge_limit,
                                   size_t                          node_budget,
                                   int                             max_depth,
                                   const FacetSubdivisionCancelCallback &cancel,
                                   const std::vector<char>        *paintable_facets,
                                   const Transform3f              *trafo,
                                   RegionRefinementPolicy          refinement);

    // Clear everything and make the tree empty.
    void reset();

    // Remove all unnecessary data.
    void garbage_collect();
    const PaintOpStats& last_paint_op_stats() const noexcept { return m_paint_op_stats; }
    void reset_last_paint_op_stats();
    void consume_pending_paint_changed_source_facets(std::vector<int>& out_source_facets);
    void consume_pending_render_changed_source_facets(std::vector<int>& out_source_facets);
    void build_source_facet_state_summary(std::vector<SourceFacetStateSummary>& out_states) const;
    bool query_source_facet_state_summary(int facet_idx, SourceFacetStateSummary& out_state) const;
    bool query_source_facet_state_at_barycentric(int facet_idx, const Vec3f& barycentric, EnforcerBlockerType& out_state) const;
    SourceFacetMicroCellBatchImportResult import_source_facet_micro_cells_atomic(const std::vector<SourceFacetMicroCellImport>& imports);

    // Store the division trees in compact form (a long stream of bits for each triangle of the original mesh).
    // First vector contains pairs of (triangle index, first bit in the second vector).
    TriangleSplittingData serialize() const;

    // Retain canonical serialized paint without allocating its subdivision tree.
    // Validates the stream and state limit; rejection leaves this selector intact.
    // Geometry/paint consumers materialize on demand. Serialization stays exact
    // without materializing; reset and replacement discard/transfer the payload.
    bool defer_deserialize(const TriangleSplittingData& data,
        EnforcerBlockerType max_ebt = EnforcerBlockerType::ExtruderMax);
    bool has_deferred_state() const noexcept { return m_deferred_data != nullptr; }
    // The historical eager selector may materialize its deferred paint here.
    // DeferredGpuEntry rejects implicit materialization before any mutation;
    // the GUI's bounded exact-selector job owns CPU admission/publication.
    void ensure_state_materialized() const;

    // Load serialized data. Assumes that correct mesh is loaded.
    //void deserialize(const TriangleSplittingData& data,
    //                 bool                         needs_reset = true,
    //                 EnforcerBlockerType          max_ebt     = EnforcerBlockerType::ExtruderMax);

    void deserialize(const TriangleSplittingData& data,
        bool                                                                  needs_reset = true,
        EnforcerBlockerType                                                   max_ebt = EnforcerBlockerType::ExtruderMax,
        EnforcerBlockerType                                                   to_delete_filament = EnforcerBlockerType::NONE,
        EnforcerBlockerType                                                   replace_filament = EnforcerBlockerType::NONE);

    // A validated recolor can keep every existing geometry/leaf index and its
    // topology revision. Preparation proves the complete canonical tree and
    // prepares dirty queues; apply is allocation-free and rejects stale plans.
    enum class StateOnlySyncFailure {
        None, TopologyMismatch, UnavailableGeometry, InvalidGeometryOrInput, HostBudget, HostAllocation
    };
    class StateOnlySyncPlan {
    public:
        bool ready() const noexcept { return m_owner != nullptr; }
        size_t changed_leaf_count() const noexcept { return m_changes.size(); }
        size_t verified_leaf_count() const noexcept { return m_verified_leaves; }
        size_t verified_node_count() const noexcept { return m_verified_nodes; }
        uint64_t owned_bytes() const noexcept;
    private:
        friend class TriangleSelector;
        struct LeafStateChange { int facet; EnforcerBlockerType state; };
        const TriangleSelector* m_owner = nullptr;
        uint64_t m_revision = 0, m_topology_revision = 0, m_dirty_revision = 0;
        uint64_t m_selection_revision = 0;
        size_t m_verified_leaves = 0, m_verified_nodes = 0;
        std::vector<LeafStateChange> m_changes;
        std::vector<int> m_selected;
        std::vector<int> m_paint_pending, m_render_pending;
        std::vector<uint8_t> m_paint_mask, m_render_mask;
    };
    // Failure preserves both this selector and the caller's previous plan.
    // Deferred/changed topology uses the ordinary full-selector fallback.
    bool prepare_state_only_deserialize(const TriangleSplittingData& data,
        StateOnlySyncPlan& out, uint64_t byte_budget = uint64_t(-1),
        StateOnlySyncFailure* failure = nullptr) const;
    bool state_only_sync_plan_current(const StateOnlySyncPlan& plan) const noexcept;
    bool apply_state_only_deserialize(StateOnlySyncPlan& plan) noexcept;

    bool can_replace_mutable_state_from(const TriangleSelector& prepared) const noexcept;
    bool replace_mutable_state_from(TriangleSelector& prepared) noexcept;

    // Extract all used facet states from the given TriangleSplittingData.
    static std::vector<EnforcerBlockerType> extract_used_facet_states(const TriangleSplittingData &data);

    // Remap all triangle states according to remap table: new_state = remap[old_state - 1] for state >= 1.
    // remap[i] corresponds to old filament ID (i+1). Value 0 in remap means "clear to NONE".
    void remap_states(const std::vector<unsigned int> &remap);

    // For all triangles, remove the flag indicating that the triangle was selected by seed fill.
    void seed_fill_unselect_all_triangles();

    // For all triangles selected by seed fill, set new EnforcerBlockerType and remove flag indicating that triangle was selected by seed fill.
    // The operation may merge split triangles if they are being assigned the same color.
    void seed_fill_apply_on_triangles(EnforcerBlockerType new_state);

protected:
    // Derived GUI tools also mutate leaf colors and must notify both mirrors.
    void mark_paint_source_facet_changed(int facet_idx);
    // Triangle and info about how it's split.
    class Triangle {
    public:
        // Use TriangleSelector::push_triangle to create a new triangle.
        // It increments/decrements reference counter on vertices.
        Triangle(int a, int b, int c, int source_triangle, const EnforcerBlockerType init_state)
            : verts_idxs{a, b, c},
              source_triangle{source_triangle},
              state{init_state}
        {
            // Initialize bit fields. Default member initializers are not supported by C++17.
            number_of_splits = 0;
            special_side_idx = 0;
            m_selected_by_seed_fill = false;
            m_valid = true;
        }
        // Indices into m_vertices.
        std::array<int, 3> verts_idxs;

        // Index of the source triangle at the initial (unsplit) mesh.
        int source_triangle;

        // Children triangles.
        std::array<int, 4> children;

        // Set the division type.
        void set_division(int sides_to_split, int special_side_idx);

        // Get/set current state.
        void set_state(EnforcerBlockerType type) { assert(!is_split()); state = type; }
        EnforcerBlockerType get_state() const { assert(! is_split()); return state; }

        // Set if the triangle has been selected or unselected by seed fill.
        void select_by_seed_fill() { assert(! is_split()); m_selected_by_seed_fill = true; }
        void unselect_by_seed_fill() { assert(! is_split()); m_selected_by_seed_fill = false; }
        // Get if the triangle has been selected or not by seed fill.
        bool is_selected_by_seed_fill() const { assert(! is_split()); return m_selected_by_seed_fill; }

        // Is this triangle valid or marked to be removed?
        bool valid() const noexcept { return m_valid; }
        // Get info on how it's split.
        bool is_split() const noexcept { return number_of_split_sides() != 0; }
        int number_of_split_sides() const noexcept { return number_of_splits; }
        int special_side() const noexcept { assert(is_split()); return special_side_idx; }

    private:
        friend TriangleSelector;

        // Keep flags in one allocation unit, followed by the full int16 state.
        // The old two chars + state + bool flags required 8 bytes after padding.
        // Never serialize this layout: the wire format uses explicit bit fields.
        unsigned char number_of_splits : 2;
        // Index of a vertex opposite to the split edge (for number_of_splits == 1)
        // or index of a vertex shared by the two split edges (for number_of_splits == 2).
        // For number_of_splits == 3, special_side_idx is always zero.
        unsigned char special_side_idx : 2;
        unsigned char m_selected_by_seed_fill : 1;
        // Is this triangle valid or marked to be removed?
        unsigned char m_valid : 1;
        EnforcerBlockerType state;
    };
    static_assert(sizeof(Triangle) == 9u * sizeof(int), "Triangle flags must fit in the final 4 bytes");

    struct Vertex {
        explicit Vertex(const stl_vertex& vert)
            : v{vert},
              ref_cnt{0}
        {}
        stl_vertex v;
        int ref_cnt;
    };

    void append_touching_subtriangles(int itriangle, int vertexi, int vertexj, std::vector<int>& touching_subtriangles_out) const;
    bool append_touching_subtriangles_bounded(int itriangle, int vertexi, int vertexj,
        std::vector<int>& touching_subtriangles_out, size_t max_triangles) const;
    bool append_adaptive_edge_contacts(int facet, int edge, const std::vector<int>& parents,
        std::vector<int>& touching, size_t max_triangles) const;
    bool verify_triangle_neighbors(const Triangle& tr, const Vec3i32& neighbors) const;


    // Lists of vertices and triangles, both original and new
    std::vector<Vertex> m_vertices;
    std::vector<Triangle> m_triangles;
    const TriangleMesh &m_mesh;
    std::shared_ptr<const std::vector<Vec3i32>> m_neighbors_owner;
    std::shared_ptr<const std::vector<Vec3f>> m_face_normals_owner;
    const std::vector<Vec3i32>& m_neighbors;
    const std::vector<Vec3f>& m_face_normals;

    // BBS
    float m_edge_limit = 0.6f;

    // Number of invalid triangles (to trigger garbage collection).
    int m_invalid_triangles;

    // Limiting length of triangle side (squared).
    float m_edge_limit_sqr = 1.f;

    // Number of original vertices and triangles.
    int m_orig_size_vertices = 0;
    int m_orig_size_indices = 0;

    std::unique_ptr<Cursor> m_cursor;
    mutable PaintOpStats    m_paint_op_stats;
    uint64_t m_fill_region_revision = 1;
    uint64_t m_fill_region_topology_revision = 1;
    uint64_t m_seed_fill_selection_revision = 1;
    // Zero indicates an uninitialized state.
    float m_old_cursor_radius_sqr = 0;
    std::vector<int> m_pending_paint_changed_source_facets;
    std::vector<uint8_t> m_pending_paint_changed_source_facet_mask;
    std::vector<int> m_pending_render_changed_source_facets;
    std::vector<uint8_t> m_pending_render_changed_source_facet_mask;
    uint64_t m_pending_changed_source_facets_revision = 0;

    // Private functions:
private:
    // Owner-thread only, just like the mutable selector arrays. This is an
    // owned snapshot, never a reference into Model or an Undo/Redo annotation.
    std::unique_ptr<const TriangleSplittingData> m_deferred_data;
    // Representation state travels with mutable arrays/payload on an exact
    // no-throw swap. It is not a persistent tool policy or a paint revision.
    bool m_source_geometry_deferred = false;
    // Identity only: an isolated worker never dereferences its source selector.
    const TriangleSelector* m_state_only_snapshot_source = nullptr;
    bool m_state_only_snapshot_complete = false;
    void clear_pending_changed_source_facets();
    void mark_render_source_facet_changed(int facet_idx);
    void mark_pending_source_facet_changed(int facet_idx, std::vector<int>& pending_facets, std::vector<uint8_t>& pending_mask);
    void consume_pending_source_facets(std::vector<int>& pending_facets, std::vector<uint8_t>& pending_mask, std::vector<int>& out_source_facets);
    bool select_triangle(int facet_idx, EnforcerBlockerType type, bool triangle_splitting, bool red_refinement);
    bool select_triangle_recursive(int facet_idx, const Vec3i32 &neighbors, EnforcerBlockerType type, bool triangle_splitting, bool red_refinement);
    void undivide_triangle(int facet_idx);
    // Refinement grammar and world-space edge measurement are independent.
    void split_triangle(int facet_idx, const Vec3i32 &neighbors, bool red_refinement,
        const Transform3f *trafo);
    void split_triangle_to_uniform_depth(int facet_idx, const Vec3i32& neighbors, uint32_t remaining_depth);
    // Shared exact region hit lookup. Connected Fill additionally validates
    // its whole forest; a single-leaf edit only needs the bounded source path.
    int select_region_seed_leaf(const FillRegionSeed& seed, const char*& failure_stage,
        SurfacePaintCellKey* out_key = nullptr) const;
    int select_unsplit_triangle_at_barycentric(const Vec3f& barycentric, int facet_idx) const;
    int select_unsplit_triangle_at_barycentric_recursive(int facet_idx, const Vec3d& source_barycentric, const std::array<Vec3d, 3>& triangle_source_barycentric) const;
    bool import_source_facet_micro_cells(int facet_idx, uint32_t subdivision_level, const std::vector<SourceFacetMicroCellState>& cell_states);
    SourceFacetMicroCellImportResult import_source_facet_micro_cells_detailed(int facet_idx, uint32_t subdivision_level, const std::vector<SourceFacetMicroCellState>& cell_states);
    SourceFacetMicroCellImportResult diagnose_source_facet_micro_cells(int facet_idx, uint32_t subdivision_level, const std::vector<SourceFacetMicroCellState>& cell_states) const;
    struct RegionPaintContext
    {
        const RegionCoverageEvaluator        &coverage;
        const FacetSubdivisionCancelCallback &cancel;
        const Transform3f                    *trafo;
        EnforcerBlockerType                   new_state;
        int                                   max_depth;
        size_t                                node_budget;
        RegionRefinementPolicy                refinement;
        size_t                                steps_since_cancel_check { 0 };
        RegionPaintResult                     result;
    };
    static bool region_paint_canceled(RegionPaintContext &ctx);
    bool paint_region_recursive(int                  facet_idx,
                                const Vec3i32       &neighbors,
                                int                  depth,
                                RegionPaintContext  &ctx);
    std::array<Vec3f, 3> facet_vertices(int facet_idx) const;
    void remove_useless_children(int facet_idx); // No hidden meaning. Triangles are meant.
    bool is_facet_clipped(int facet_idx, const ClippingPlane &clp) const;
    int  push_triangle(int a, int b, int c, int source_triangle, EnforcerBlockerType state = EnforcerBlockerType{0});
    void perform_split(int facet_idx, const Vec3i32 &neighbors, EnforcerBlockerType old_state);
    Vec3i32 child_neighbors(const Triangle &tr, const Vec3i32 &neighbors, int child_idx) const;
    Vec3i32 child_neighbors_propagated(const Triangle &tr, const Vec3i32 &neighbors_propagated, int child_idx, const Vec3i32 &child_neighbors) const;
    // Return child of itriangle at a CCW oriented side (vertexi, vertexj), either first or 2nd part.
    // If itriangle == -1 or if the side sharing (vertexi, vertexj) is not split, return -1.
    enum class Partition {
        First,
        Second,
    };
    int neighbor_child(const Triangle& tr, int vertexi, int vertexj, Partition partition) const;
    int neighbor_child(int itriangle, int vertexi, int vertexj, Partition partition) const;
    int triangle_midpoint(const Triangle& tr, int vertexi, int vertexj) const;
    int triangle_midpoint(int itriangle, int vertexi, int vertexj) const;
    int triangle_midpoint_or_allocate(int itriangle, int vertexi, int vertexj);

    static std::pair<int, int> triangle_subtriangles(const Triangle &tr, int vertexi, int vertexj);
    std::pair<int, int>        triangle_subtriangles(int itriangle, int vertexi, int vertexj) const;

    //void append_touching_subtriangles(int itriangle, int vertexi, int vertexj, std::vector<int> &touching_subtriangles_out) const;
    void append_touching_edges(int itriangle, int vertexi, int vertexj, std::vector<Vec2i32> &touching_edges_out) const;

#ifndef NDEBUG
    //bool verify_triangle_neighbors(const Triangle& tr, const Vec3i32& neighbors) const;
    bool verify_triangle_midpoints(const Triangle& tr) const;
#endif // NDEBUG

    void get_facets_strict_recursive(
        const Triangle                              &tr,
        const Vec3i32                                 &neighbors,
        EnforcerBlockerType                          state,
        std::vector<stl_triangle_vertex_indices>    &out_triangles) const;
    void get_facets_split_by_tjoints(const Vec3i32 &vertices, const Vec3i32 &neighbors, std::vector<stl_triangle_vertex_indices> &out_triangles) const;

    void get_seed_fill_contour_recursive(int facet_idx, const Vec3i32 &neighbors, const Vec3i32 &neighbors_propagated, std::vector<Vec2i32> &edges_out) const;
    void collect_leaf_triangles_recursive(int facet_idx, std::vector<int>& out_leaf_triangles) const;

    int m_free_triangles_head { -1 };
    int m_free_vertices_head { -1 };
};




} // namespace Slic3r

#endif // libslic3r_TriangleSelector_hpp_
