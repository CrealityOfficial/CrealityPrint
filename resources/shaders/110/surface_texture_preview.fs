#version 110

const vec3 ZERO = vec3(0.0, 0.0, 0.0);

struct PrintVolumeDetection
{
    int type;
    vec4 xy_data;
    vec2 z_data;
};

uniform sampler2D surface_texture;
uniform int surface_texture_uv_origin;
uniform int surface_texture_alpha_mode;
uniform vec4 uniform_color;
uniform PrintVolumeDetection print_volume;

varying float light_intensity;
varying float world_normal_z;
varying vec3 clipping_planes_dots;
varying vec4 world_pos;
varying vec2 tex_coord;

void main()
{
    // Hide only the image overlay on horizontal top/bottom faces. The small
    // tolerance handles normal roundoff; inclined sidewalls remain visible.
    if (abs(world_normal_z) >= 1.0 - 1e-6)
        discard;

    if (any(lessThan(clipping_planes_dots, ZERO - vec3(0.002))))
        discard;

    float sample_v = surface_texture_uv_origin == 0 ? 1.0 - tex_coord.y : tex_coord.y;
    vec4 color = texture2D(surface_texture, vec2(tex_coord.x, sample_v));
    if (surface_texture_alpha_mode == 1)
        color.a = 1.0;
    color.a *= uniform_color.a;
    if (color.a <= 0.001)
        discard;

    vec3 pv_check_min = ZERO;
    vec3 pv_check_max = ZERO;
    bool outside = false;
    if (print_volume.type == 0) {
        pv_check_min = world_pos.xyz - vec3(print_volume.xy_data.x, print_volume.xy_data.y, print_volume.z_data.x);
        pv_check_max = world_pos.xyz - vec3(print_volume.xy_data.z, print_volume.xy_data.w, print_volume.z_data.y);
        outside = any(lessThan(pv_check_min, ZERO)) || any(greaterThan(pv_check_max, ZERO));
    }
    else if (print_volume.type == 1) {
        float delta_radius = print_volume.xy_data.z - distance(world_pos.xy, print_volume.xy_data.xy);
        pv_check_min = vec3(delta_radius, 0.0, world_pos.z - print_volume.z_data.x);
        pv_check_max = vec3(0.0, 0.0, world_pos.z - print_volume.z_data.y);
        outside = any(lessThan(pv_check_min, ZERO)) || any(greaterThan(pv_check_max, ZERO));
    }

    color.rgb = outside ? mix(color.rgb, ZERO, 0.3333) : color.rgb;
    gl_FragColor = vec4(color.rgb * light_intensity, color.a);
}
