#ifndef slic3r_PaintBVH_hpp_
#define slic3r_PaintBVH_hpp_

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/enum_bitmask.hpp"

#include <cstdint>
#include <vector>

namespace Slic3r {

class TriangleMesh;

enum class PaintChunkDirtyFlag : uint8_t {
    SelectionDirty = 0,
    PreviewDirty,
    GeometryDirty,
    ContourDirty,
    TopologyDirty
};

using PaintChunkDirtyFlags = enum_bitmask<PaintChunkDirtyFlag>;
ENABLE_ENUM_BITMASK_OPERATORS(PaintChunkDirtyFlag)

enum class PaintChunkSplitStrategy : uint8_t {
    LongestAxisMedian = 0,
    ContiguousFacetRange
};

struct PaintBVHQueryStats {
    int      mesh_idx         = -1;
    uint64_t node_bbox_tests  = 0;
    uint64_t node_hits        = 0;
    uint64_t chunk_bbox_tests = 0;
    uint64_t candidate_chunks = 0;
    uint64_t emitted_chunks   = 0;

    void reset(int new_mesh_idx = -1)
    {
        mesh_idx = new_mesh_idx;
        node_bbox_tests = 0;
        node_hits = 0;
        chunk_bbox_tests = 0;
        candidate_chunks = 0;
        emitted_chunks = 0;
    }
};

struct PaintChunkBuildParams {
    uint32_t                target_facets_per_chunk = 256;
    uint32_t                max_tree_depth          = 16;
    PaintChunkSplitStrategy split_strategy          = PaintChunkSplitStrategy::LongestAxisMedian;
    bool                    allow_material_split    = false;
    bool                    build_neighbor_chunks   = true;
    bool                    build_vertex_indices    = true;
};

struct PaintBVHNode {
    BoundingBoxf3 bbox_local;
    int32_t       left_child  = -1;
    int32_t       right_child = -1;
    uint32_t      chunk_begin = 0;
    uint32_t      chunk_count = 0;
    uint16_t      depth       = 0;

    bool is_leaf() const { return left_child < 0 && right_child < 0; }
};

struct PaintChunk {
    uint32_t             chunk_id                = 0;
    BoundingBoxf3        bbox_local;
    std::vector<int>     facet_indices;
    std::vector<int>     vertex_indices;
    std::vector<int>     neighbor_chunks;
    PaintChunkDirtyFlags dirty_flags;
    uint64_t             last_update_epoch       = 0;
    int32_t              render_cache_slot       = -1;
    uint32_t             triangle_count_estimate = 0;

    bool has_dirty_flags(PaintChunkDirtyFlags required_flags = PaintChunkDirtyFlags()) const;
    void clear_dirty_flags();
};

class MeshChunkTree {
public:
    void clear();
    void set_mesh_index(int mesh_idx) { m_mesh_idx = mesh_idx; }
    void build_from_mesh(const TriangleMesh& mesh, const PaintChunkBuildParams& params);

    bool empty() const { return m_chunks.empty(); }
    int mesh_index() const { return m_mesh_idx; }

    const BoundingBoxf3& mesh_bbox() const { return m_mesh_bbox_local; }
    const PaintChunkBuildParams& build_params() const { return m_chunk_build_params; }
    const std::vector<PaintBVHNode>& nodes() const { return m_nodes; }
    const std::vector<PaintChunk>& chunks() const { return m_chunks; }
    const std::vector<uint32_t>& facet_to_chunk() const { return m_facet_to_chunk; }

    int chunk_for_facet(int facet_idx) const;

    const PaintChunk* chunk_ptr(int chunk_id) const;
    PaintChunk*       chunk_ptr(int chunk_id);
    const PaintChunk& chunk(int chunk_id) const;
    PaintChunk&       chunk(int chunk_id);

    void query_bbox(const BoundingBoxf3& bbox, std::vector<int>& out_chunks) const;
    void query_sphere(const Vec3f& center, float radius, std::vector<int>& out_chunks) const;
    void query_capsule(const Vec3f& p0, const Vec3f& p1, float radius, std::vector<int>& out_chunks) const;

    void mark_chunk_dirty(int chunk_id, PaintChunkDirtyFlags flags, uint64_t epoch);
    void mark_chunks_dirty(const std::vector<int>& chunk_ids, PaintChunkDirtyFlags flags, uint64_t epoch);
    void consume_dirty_chunks(std::vector<int>& out_chunks, PaintChunkDirtyFlags required_flags = PaintChunkDirtyFlags());

    const PaintBVHQueryStats& last_query_stats() const { return m_last_query_stats; }

private:
    int  build_node_hierarchy(uint32_t chunk_begin, uint32_t chunk_end, uint16_t depth);
    void query_bbox_impl(const BoundingBoxf3& bbox, std::vector<int>& out_chunks, PaintBVHQueryStats& stats) const;
    void query_bbox_recursive(int node_idx, const BoundingBoxf3& bbox, std::vector<int>& out_chunks, PaintBVHQueryStats& stats) const;
    void refresh_query_stats(const PaintBVHQueryStats& stats) const;

private:
    int                       m_mesh_idx = -1;
    BoundingBoxf3             m_mesh_bbox_local;
    PaintChunkBuildParams     m_chunk_build_params;
    std::vector<PaintBVHNode> m_nodes;
    std::vector<PaintChunk>   m_chunks;
    std::vector<uint32_t>     m_facet_to_chunk;
    mutable PaintBVHQueryStats m_last_query_stats;
};

class PaintBVH {
public:
    void clear();
    void rebuild(const std::vector<const TriangleMesh*>& meshes, const PaintChunkBuildParams& params = PaintChunkBuildParams());

    bool empty() const { return m_mesh_trees.empty(); }
    uint64_t next_epoch();
    uint64_t global_epoch() const { return m_global_epoch; }

    const PaintChunkBuildParams& build_params() const { return m_build_params; }
    const std::vector<MeshChunkTree>& trees() const { return m_mesh_trees; }
    const std::vector<uint64_t>& mesh_revisions() const { return m_mesh_revisions; }
    uint64_t mesh_revision(int mesh_idx) const;

    const MeshChunkTree* tree(int mesh_idx) const;
    MeshChunkTree*       tree(int mesh_idx);

    int chunk_for_facet(int mesh_idx, int facet_idx) const;

    void query_bbox(int mesh_idx, const BoundingBoxf3& bbox, std::vector<int>& out_chunks) const;
    void query_sphere(int mesh_idx, const Vec3f& center, float radius, std::vector<int>& out_chunks) const;
    void query_capsule(int mesh_idx, const Vec3f& p0, const Vec3f& p1, float radius, std::vector<int>& out_chunks) const;

    void mark_chunk_dirty(int mesh_idx, int chunk_id, PaintChunkDirtyFlags flags);
    void mark_chunks_dirty(int mesh_idx, const std::vector<int>& chunk_ids, PaintChunkDirtyFlags flags);
    void consume_dirty_chunks(int mesh_idx, std::vector<int>& out_chunks, PaintChunkDirtyFlags required_flags = PaintChunkDirtyFlags());

    const PaintBVHQueryStats& last_query_stats() const { return m_last_query_stats; }

private:
    void refresh_last_query_stats(int mesh_idx, const MeshChunkTree* tree) const;
    void reset_last_query_stats(int mesh_idx = -1) const;

private:
    PaintChunkBuildParams      m_build_params;
    std::vector<MeshChunkTree> m_mesh_trees;
    std::vector<uint64_t>      m_mesh_revisions;
    uint64_t                   m_global_epoch = 0;
    mutable PaintBVHQueryStats m_last_query_stats;
};

} // namespace Slic3r

#endif // slic3r_PaintBVH_hpp_
