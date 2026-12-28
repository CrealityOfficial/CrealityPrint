#version 110

const vec3 LIGHT_TOP_DIR = vec3(-0.4574957, 0.4574957, 0.7624929);
const vec3 LIGHT_FRONT_DIR = vec3(0.6985074, 0.1397015, 0.6985074);

uniform mat4 view_model_matrix;
uniform mat4 projection_matrix;
uniform mat3 view_normal_matrix;
uniform mat3 world_normal_matrix;
uniform mat4 volume_world_matrix;
uniform vec2 z_range;
uniform vec4 clipping_plane;

attribute vec3 v_position;
attribute vec3 v_normal;
attribute vec2 v_tex_coord;

varying float light_intensity;
varying float world_normal_z;
varying vec3 clipping_planes_dots;
varying vec4 world_pos;
varying vec2 tex_coord;

void main()
{
    world_normal_z = normalize(world_normal_matrix * v_normal).z;
    vec3 eye_normal = normalize(view_normal_matrix * v_normal);
    float top_diffuse = max(dot(eye_normal, LIGHT_TOP_DIR), 0.0);
    float front_diffuse = max(dot(eye_normal, LIGHT_FRONT_DIR), 0.0);
    light_intensity = clamp(0.80 + 0.15 * top_diffuse + 0.05 * front_diffuse, 0.0, 1.0);

    vec4 position = view_model_matrix * vec4(v_position, 1.0);
    world_pos = volume_world_matrix * vec4(v_position, 1.0);
    tex_coord = v_tex_coord;
    gl_Position = projection_matrix * position;
    clipping_planes_dots = vec3(dot(world_pos, clipping_plane), world_pos.z - z_range.x, z_range.y - world_pos.z);
}
