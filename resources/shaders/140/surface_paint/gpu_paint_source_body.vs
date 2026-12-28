#version 150

// The indexed source body uses the same float positions and transform order as
// gpu_paint_gouraud. Sparse paint keeps its existing source-facet raster path.
invariant gl_Position;

uniform mat4 view_model_matrix;
uniform mat4 projection_matrix;
uniform mat4 volume_world_matrix;
uniform vec2 z_range;
uniform vec4 clipping_plane;

in vec3 v_position;

out vec4 model_pos;
out vec4 world_pos;
centroid out vec3 gpu_paint_surface_position;
centroid out vec3 surface_clipping_dots;

void main()
{
    model_pos = vec4(v_position, 1.0);
    gpu_paint_surface_position = v_position;
    world_pos = volume_world_matrix * model_pos;
    gl_Position = projection_matrix * view_model_matrix * model_pos;
    surface_clipping_dots = vec3(
        dot(world_pos, clipping_plane),
        world_pos.z - z_range.x,
        z_range.y - world_pos.z);
}
