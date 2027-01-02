#version 110

uniform vec4 uniform_color;

#ifdef BED_FRAME
varying float frame_mix;
varying vec2 frame_position;
uniform vec2 frame_x_bounds;
uniform vec2 frame_y_bounds;
uniform bool frame_dark;
uniform float frame_ui_scale;
uniform float frame_alpha;
#endif

#ifdef PLATE_SURFACE
varying float plate_height;
varying vec2 plate_grid_coord;
uniform vec4 plate_top_color;
uniform vec4 plate_bottom_color;
uniform vec4 minor_grid_color;
uniform vec4 major_grid_color;
uniform bool grid_visible;
uniform float grid_scale;

// Distance to the nearest grid line, measured in screen pixels.
float grid_coverage(vec2 coord, vec2 pixel_span, float width)
{
    vec2 distance_px = abs(fract(coord + 0.5) - 0.5) / pixel_span;
    return clamp(0.5 + width * 0.5 - min(distance_px.x, distance_px.y), 0.0, 1.0);
}

#endif

void main()
{
#ifdef BED_FRAME
    vec3 color;
    if (frame_dark) {
        color = mix(vec3(59, 67, 78), vec3(78, 86, 98), frame_mix);
    } else {
        color = mix(vec3(248, 250, 255), vec3(255), frame_mix);
        float edge_x = min(frame_position.x - frame_x_bounds.x, frame_x_bounds.y - frame_position.x);
        float edge_y = min(frame_position.y - frame_y_bounds.x, frame_y_bounds.y - frame_position.y);
        float edge = min(edge_x, edge_y) * 740.0 / max(frame_x_bounds.y - frame_x_bounds.x, 0.001);
        float stroke = 1.0 - smoothstep(0.5, 1.5, edge);
        color = mix(color, mix(vec3(248, 249, 253), vec3(255), frame_mix), stroke);
        // Project the frame bounds into pixel distances before shifting the inset highlight down.
        const float inset_offset_y = 1.0;
        const float inset_blur = 1.0;
        const float inset_opacity = 0.95;
        vec2 local_dx = dFdx(frame_position);
        vec2 local_dy = dFdy(frame_position);
        vec2 local_per_pixel = max(vec2(length(vec2(local_dx.x, local_dy.x)),
                                        length(vec2(local_dx.y, local_dy.y))), vec2(0.0001));
        vec2 shifted = frame_position + local_dy * (inset_offset_y * frame_ui_scale);
        vec2 bounds_min = vec2(frame_x_bounds.x, frame_y_bounds.x);
        vec2 bounds_max = vec2(frame_x_bounds.y, frame_y_bounds.y);
        vec2 distance_px = min(shifted - bounds_min, bounds_max - shifted) / local_per_pixel;
        float blur_px = inset_blur * frame_ui_scale;
        float inner_light = 1.0 - smoothstep(-blur_px, blur_px, min(distance_px.x, distance_px.y));
        color = mix(color, vec3(255), inner_light * inset_opacity);
    }
    gl_FragColor = vec4(color / 255.0, frame_alpha);
#elif defined(PLATE_SURFACE)
    vec3 surface = mix(plate_bottom_color.rgb, plate_top_color.rgb, plate_height);
    if (grid_visible) {
        vec2 pixel_span = max(fwidth(plate_grid_coord), vec2(0.00001));
        float minor = grid_coverage(plate_grid_coord, pixel_span, grid_scale);
        float major = grid_coverage(plate_grid_coord / 5.0, pixel_span / 5.0, 1.6 * grid_scale);
        // Major lines replace minor lines, so their opacity is applied only once.
        surface = mix(surface, minor_grid_color.rgb, minor_grid_color.a * max(minor - major, 0.0));
        surface = mix(surface, major_grid_color.rgb, major_grid_color.a * major);
    }
    gl_FragColor = vec4(surface, 1.0);
#else
    gl_FragColor = uniform_color;
#endif
}
