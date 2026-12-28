#version 140

// Committed roots and pending replacements share the same rasterized depth.
invariant gl_Position;

const vec3 ZERO = vec3(0.0, 0.0, 0.0);

uniform mat4 view_model_matrix;
uniform mat4 projection_matrix;

uniform mat4 volume_world_matrix;
// Clipping plane, x = min z, y = max z. Used by the FFF and SLA previews to clip with a top / bottom plane.
uniform vec2 z_range;
// Clipping plane - general orientation. Used by the SLA gizmo.
uniform vec4 clipping_plane;
uniform bool gpu_paint_use_source_mesh_buffer;
// Indexed source positions are used only while building geometric depth.
uniform bool gpu_paint_indexed_source_depth;
// The active-root sampler also holds the immutable chunk-to-source map during
// geometric depth and pending-only draws; neither reads committed root lists.
uniform bool gpu_paint_chunk_source_draw;
// Unit 18 is rebound from the committed root map only for the pending pass.
uniform bool gpu_paint_reachable_source_draw;
// A live COW preview is rendered over a cached immutable base. The current
// layer and, after a streaming checkpoint, its immutable parent layer each own
// a compact root list. Selecting the list in the vertex shader lets the host
// submit only touched source facets; no source-mesh scan or merged-list upload
// is needed when a checkpoint rotates the mutable COW layer.
uniform bool gpu_paint_cow_sparse_draw;
uniform bool gpu_paint_cow_parent_sparse_draw;
// Capability contract for borrowing compute-pin residency during parent draws.
// The host resets this before every current-layer/full-mesh consumer.
uniform bool gpu_paint_parent_only_residency;
uniform bool gpu_paint_committed_sparse_draw;
uniform bool gpu_paint_compact_mixed_draw;
uniform bool gpu_paint_legacy_compact_baseline;
uniform bool gpu_paint_root_display_enabled;
uniform usamplerBuffer gpu_paint_root_display_buffer;
uniform samplerBuffer gpu_paint_source_position_buffer;
uniform usamplerBuffer gpu_paint_source_facet_index_buffer;
uniform samplerBuffer gpu_paint_source_facet_normal_buffer;
uniform usamplerBuffer gpu_paint_committed_active_root_buffer;
uniform usamplerBuffer persistent_hierarchy_cow_override_buffer;
uniform usamplerBuffer persistent_hierarchy_cow_parent_override_buffer;
uniform int persistent_hierarchy_root_count;
uniform int persistent_hierarchy_cow_root_capacity;
uniform int persistent_hierarchy_cow_root_count;
uniform int persistent_hierarchy_cow_parent_root_capacity;
uniform int persistent_hierarchy_cow_parent_root_count;
uniform bool gpu_paint_archive_enabled;
uniform bool gpu_paint_archive_base_draw;

in vec3 v_position;
in vec3 v_barycentric;
in float v_source_facet;

out vec3 clipping_planes_dots;
out vec4 model_pos;
out vec4 world_pos;
// With framebuffer MSAA a sub-pixel sliver may cover a sample while the pixel
// centre lies outside the triangle. Centroid interpolation keeps the lookup
// coordinate at a covered location instead of extrapolating it along the long
// source facet.
centroid out vec3 barycentric_coordinates;
// Affine screen-space planes for (bary / clip.w). Unlike derivatives of a
// centroid varying, their gradients do not jump between covered sample points.
// Used only to bound exceptional edge-coordinate repairs in screen pixels.
noperspective out vec3 gpu_paint_barycentric_plane;
// Accepted input and its coarse bounds must use a covered point too. A smooth
// pixel-centre position can lie far outside a steep sub-pixel source facet.
centroid out vec3 gpu_paint_surface_position;
centroid out vec3 gpu_paint_surface_clipping_dots;
flat out int source_facet_index;
flat out int gpu_paint_reachable_record_index;
flat out int cow_override_index;
flat out uint gpu_paint_compact_root_token;
flat out vec3 gpu_paint_source_facet_normal;

struct SlopeDetection
{
    bool actived;
	float normal_z;
    mat3 volume_world_normal_matrix;
};
uniform SlopeDetection slope;

vec3 gpu_paint_load_position(uint vertex_idx)
{
    int base_idx = int(vertex_idx * 3u);
    return vec3(
        texelFetch(gpu_paint_source_position_buffer, base_idx + 0).r,
        texelFetch(gpu_paint_source_position_buffer, base_idx + 1).r,
        texelFetch(gpu_paint_source_position_buffer, base_idx + 2).r);
}

vec3 gpu_paint_load_facet_normal(uint facet_idx)
{
    return texelFetch(
        gpu_paint_source_facet_normal_buffer, int(facet_idx)).rgb;
}

vec3 gpu_paint_barycentric_for_corner(uint corner)
{
    if (corner == 0u)
        return vec3(1.0, 0.0, 0.0);
    if (corner == 1u)
        return vec3(0.0, 1.0, 0.0);
    return vec3(0.0, 0.0, 1.0);
}

void main()
{
    vec3 local_position = v_position;
    vec3 local_barycentric = v_barycentric;
    int local_source_facet = int(v_source_facet + 0.5);
    cow_override_index = -1;
    gpu_paint_compact_root_token = 0xffffffffu;
    gpu_paint_reachable_record_index = -1;
    gpu_paint_source_facet_normal = vec3(0.0, 0.0, 1.0);

    if (gpu_paint_use_source_mesh_buffer && gpu_paint_indexed_source_depth) {
        local_position = gpu_paint_load_position(uint(gl_VertexID));
    } else if (gpu_paint_use_source_mesh_buffer) {
        uint global_vertex = uint(gl_VertexID);
        uint draw_facet_idx = global_vertex / 3u;
        uint corner = global_vertex - draw_facet_idx * 3u;
        uint facet_idx = draw_facet_idx;
        if (gpu_paint_reachable_source_draw) {
            uvec2 entry = texelFetch(gpu_paint_committed_active_root_buffer,
                int(draw_facet_idx)).rg;
            facet_idx = entry.x;
            gpu_paint_reachable_record_index = int(entry.y);
        } else if (gpu_paint_chunk_source_draw) {
            facet_idx = texelFetch(gpu_paint_committed_active_root_buffer,
                int(draw_facet_idx)).r;
        } else if (gpu_paint_cow_sparse_draw) {
            int root_list_word = persistent_hierarchy_root_count +
                int(draw_facet_idx);
            facet_idx = texelFetch(
                persistent_hierarchy_cow_override_buffer,
                root_list_word).r;
            cow_override_index = int(draw_facet_idx);
        } else if (gpu_paint_cow_parent_sparse_draw) {
            int root_list_word = persistent_hierarchy_root_count +
                int(draw_facet_idx);
            facet_idx = texelFetch(
                persistent_hierarchy_cow_parent_override_buffer,
                root_list_word).r;
            // Pass the parent-list index directly to the fragment stage. The
            // fragment stage still checks the current layer first whenever it
            // has roots; with an empty current list this avoids a redundant
            // directory lookup for every parent fragment.
            cow_override_index = int(draw_facet_idx);
        } else if (gpu_paint_committed_sparse_draw) {
            uvec4 entry = texelFetch(
                gpu_paint_committed_active_root_buffer,
                int(draw_facet_idx));
            facet_idx = entry.r;
            if (gpu_paint_compact_mixed_draw)
                gpu_paint_compact_root_token = entry.g;
        }
        // A verified uniform parent root is already shaded by the indexed
        // source body. Reject its triangle before fetching source vertices or
        // invoking the Page fragment lookup. Mutable/current COW is separate.
        if (gpu_paint_cow_parent_sparse_draw &&
            gpu_paint_root_display_enabled &&
            texelFetch(gpu_paint_root_display_buffer, int(facet_idx)).r != 255u) {
            gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
            return;
        }
        if (gpu_paint_archive_enabled &&
            (!gpu_paint_compact_mixed_draw ||
             (gpu_paint_parent_only_residency && gpu_paint_cow_parent_sparse_draw)) &&
            !gpu_paint_cow_sparse_draw) {
            uint current_index = texelFetch(
                persistent_hierarchy_cow_override_buffer,
                int(facet_idx)).r;
            bool current = current_index <
                    uint(persistent_hierarchy_cow_root_count) &&
                current_index <
                    uint(persistent_hierarchy_cow_root_capacity) &&
                texelFetch(persistent_hierarchy_cow_override_buffer,
                    persistent_hierarchy_root_count +
                        int(current_index)).r == facet_idx;
            uint parent_index = texelFetch(
                persistent_hierarchy_cow_parent_override_buffer,
                int(facet_idx)).r;
            bool parent = !gpu_paint_cow_parent_sparse_draw &&
                parent_index <
                    uint(persistent_hierarchy_cow_parent_root_count) &&
                parent_index <
                    uint(persistent_hierarchy_cow_parent_root_capacity) &&
                texelFetch(persistent_hierarchy_cow_parent_override_buffer,
                    persistent_hierarchy_root_count +
                        int(parent_index)).r == facet_idx;
            // Each source facet is submitted by its newest owner only. A
            // baseline or parent draw must never follow another range's pages.
            if ((gpu_paint_cow_parent_sparse_draw || gpu_paint_committed_sparse_draw ||
                 gpu_paint_archive_base_draw) && (current || parent)) {
                gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
                return;
            }
        }
        uint face_base = facet_idx * 3u;
        uint vertex_idx = texelFetch(gpu_paint_source_facet_index_buffer, int(face_base + corner)).r;
        // Keep the source mesh geometry bit-identical to the model. Offsetting
        // every facet along its own normal separates shared vertices on curved
        // or sliver-heavy meshes and exposes the cached base as long cracks.
        // The renderer resolves depth equality with polygon offset instead.
        local_position = gpu_paint_load_position(vertex_idx);
        local_barycentric = gpu_paint_barycentric_for_corner(corner);
        local_source_facet = int(facet_idx);
        if (gpu_paint_legacy_compact_baseline)
            gpu_paint_compact_root_token = texelFetch(
                gpu_paint_root_display_buffer, int(facet_idx)).r;
        // The same object-space normal already used by GPU coverage is stable
        // even when this facet projects to a sub-pixel sliver. Passing it flat
        // avoids normalizing near-zero screen derivatives in the fragment pass.
        gpu_paint_source_facet_normal = gpu_paint_load_facet_normal(facet_idx);
    }

    model_pos = vec4(local_position, 1.0);
    gpu_paint_surface_position = local_position;
    // Point in homogenous coordinates.
    world_pos = volume_world_matrix * model_pos;

    gl_Position = projection_matrix * view_model_matrix * model_pos;
    // Fill in the scalars for fragment shader clipping. Fragments with any of these components lower than zero are discarded.
    clipping_planes_dots = vec3(dot(world_pos, clipping_plane), world_pos.z - z_range.x, z_range.y - world_pos.z);

    //compute the Barycentric Coordinates
    gpu_paint_surface_clipping_dots = clipping_planes_dots;
    barycentric_coordinates = local_barycentric;
    gpu_paint_barycentric_plane = local_barycentric / gl_Position.w;
    source_facet_index = local_source_facet;
}
