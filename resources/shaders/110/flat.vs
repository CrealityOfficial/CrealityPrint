#version 110

uniform mat4 view_model_matrix;
uniform mat4 projection_matrix;

attribute vec3 v_position;

#ifdef BED_FRAME
uniform vec2 frame_y_bounds;
varying float frame_mix;
varying vec2 frame_position;
#endif

#ifdef PLATE_SURFACE
varying float plate_height;
varying vec2 plate_grid_coord;
uniform vec2 grid_origin;
uniform float grid_step;
uniform vec2 plate_y_bounds;
#endif

void main()
{
#ifdef BED_FRAME
    frame_position = v_position.xy;
    frame_mix = clamp((v_position.y - frame_y_bounds.x) / max(frame_y_bounds.y - frame_y_bounds.x, 0.001), 0.0, 1.0);
#endif
#ifdef PLATE_SURFACE
    plate_grid_coord = (v_position.xy - grid_origin) / grid_step;
    plate_height = clamp((v_position.y - plate_y_bounds.x) / max(plate_y_bounds.y - plate_y_bounds.x, 0.001), 0.0, 1.0);
#endif
    gl_Position = projection_matrix * view_model_matrix * vec4(v_position, 1.0);
}
