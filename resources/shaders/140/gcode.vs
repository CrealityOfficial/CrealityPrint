#version 140

uniform mat4 view_model_matrix;
uniform mat4 projection_matrix;

uniform samplerBuffer s_position_texture;
uniform samplerBuffer s_width_height_data_texture;
uniform samplerBuffer s_segment_texture;

out float moveId;
out vec3 frag_normal;
out vec3 frag_pos;

#ifdef ADVANCED_COLOR_BAND_LOD
uniform samplerBuffer s_color_band_moves;
uniform samplerBuffer s_color_band_patterns;
uniform mat3 view_normal_matrix;
uniform bool wall_lod_enabled;
uniform int wall_lod_roles;
uniform bool band_recolor_enabled;
uniform bool neutral_history;
uniform float minimum_band_width;
uniform float color_cycle_scale;
uniform float sublayer_filter_extra;
uniform vec2 band_camera_factors;
uniform vec2 wall_lod_z_range;
flat out vec4 color_band;
flat out vec4 band_gradient;
flat out vec4 band_color_first;
flat out vec4 band_color_second;
flat out float wall_layer_height;
out float physical_z;
flat out float resolved_sublayer;
out float layer_offset;
centroid out vec4 band_wall_side;
#endif

void main()
{
    vec4 seg_startEnd_hasPrev_prevIndex = texelFetch(s_segment_texture, gl_InstanceID);
    int start_index = int(seg_startEnd_hasPrev_prevIndex.x);
    int end_index = int(seg_startEnd_hasPrev_prevIndex.y);
    bool hasPrev = seg_startEnd_hasPrev_prevIndex.z > 0.5;

    vec4 startPos_mid = texelFetch(s_position_texture, start_index);
    vec4 endPos_mid = texelFetch(s_position_texture, end_index);

    vec3 line = endPos_mid.xyz - startPos_mid.xyz;
    vec3 line_dir = vec3(1.0, 0.0, 0.0);
    float line_len = length(line);
    line_dir = line / max(line_len, 1e-6);

    vec3 right_dir = vec3(line_dir.y, -line_dir.x, 0.0);
    vec3 up = vec3(0.0, 0.0, 1.0);
    if (length(right_dir)  < 1e-4)
    {
        up = vec3(1.0, 0.0, 0.0);
        right_dir = cross(line_dir, up);
    }
    else
    {
        right_dir = normalize(right_dir);
        line_dir = normalize(line_dir);
        up = cross(right_dir, line_dir);
    }

    vec3 base_pos = gl_VertexID < 4 ? startPos_mid.xyz : endPos_mid.xyz;
    moveId = endPos_mid.w + 0.5;

    vec2 width_height = texelFetch(s_width_height_data_texture, int(moveId)).rg;
    float width = width_height.x;
    float height = width_height.y;

    float half_width = 0.5 * width;
    float half_height = 0.5 * height;
    vec3 d_right = half_width * right_dir;
    vec3 d_down = -half_height * up;
    vec3 d_left = -half_width * right_dir;

    vec3 position = base_pos - half_height * up;
    if (0 == gl_VertexID || 4 == gl_VertexID)
    {
        position = base_pos;
        frag_normal = up;
    }
    else if (1 == gl_VertexID || 5 == gl_VertexID)
    {
        position = position + d_right;
        frag_normal = right_dir;
    }
    else if (2 == gl_VertexID || 6 == gl_VertexID)
    {
        position = position + d_down;
        frag_normal = -up;
    }
    else if (3 == gl_VertexID || 7 == gl_VertexID)
    {
        position = position + d_left;
        frag_normal = -right_dir;
    }

    if (gl_VertexID > 7) {
        int prev_start_index = int(seg_startEnd_hasPrev_prevIndex.w);
        vec4 prevPos_mid = texelFetch(s_position_texture, prev_start_index);
        if (hasPrev) {
            vec3 prev_dir = startPos_mid.xyz - prevPos_mid.xyz;
            prev_dir = prev_dir / max(length(prev_dir), 1e-6);
            prev_dir = normalize(prev_dir);
            vec3 prev_right_dir = vec3(prev_dir.y, -prev_dir.x, 0.0);
            prev_right_dir = normalize(prev_right_dir);
            vec3 prev_left_dir = -prev_right_dir;
            vec3 prev_up = cross(prev_right_dir, prev_dir);

            vec3 prev_second_pos = startPos_mid.xyz - half_height * prev_up;
            if (8 == gl_VertexID)
            {
                position = prev_second_pos + half_width * prev_left_dir;
                frag_normal = prev_left_dir;
            }

            else if (9 == gl_VertexID)
            {
                position = prev_second_pos + half_width * prev_right_dir;
                frag_normal = prev_right_dir;
            }
        }
    }

#ifdef ADVANCED_COLOR_BAND_LOD
    vec3 metadata = wall_lod_enabled ? texelFetch(s_color_band_moves, int(moveId)).rgb : vec3(0.0);
    int preserve_path_boundary = int(metadata.z);
    // Physical-color views supply a pattern index. Other views encode the role as -(role + 1).
    int pattern_index = max(int(metadata.x), 0) * 4;
    bool selected = metadata.x >= 0.0 || (wall_lod_roles & (1 << int(max(-metadata.x - 1.0, 0.0)))) != 0;
    wall_layer_height = selected ? abs(metadata.y) : 0.0;
    color_band = wall_lod_enabled && band_recolor_enabled && !neutral_history
        ? texelFetch(s_color_band_patterns, pattern_index) : vec4(0.0);
    band_color_first = texelFetch(s_color_band_patterns, pattern_index + 1);
    band_color_second = texelFetch(s_color_band_patterns, pattern_index + 2);
    band_gradient = color_band.y > 0.0 ? texelFetch(s_color_band_patterns, pattern_index + 3) : vec4(0.0);
    // Local layer phase is independent of the first layer's Z and variable heights.
    layer_offset = 0.5 * normalize(frag_normal).z;
    // Only side vertices contribute to wall lighting. Interpolate their weight with the direction.
    band_wall_side = frag_normal.z == 0.0 ? vec4(view_normal_matrix * frag_normal, 1.0) : vec4(0.0);
    // Use one decision for the entire fitted run, not just the current slider layer.
    // At 2.5 pixels its narrowest stripe is fully resolved (mixed_layer_visibility).
    float z_per_pixel = max(minimum_band_width * band_camera_factors.y, 1e-6);
    resolved_sublayer = sublayer_filter_extra > 0.0 && band_gradient.w >= 2.5 * z_per_pixel ? 1.0 : 0.0;
    if (resolved_sublayer < 0.5 && wall_layer_height > 0.0 && (preserve_path_boundary == 0 || color_band.y > 0.0)
        && wall_lod_z_range.y > wall_lod_z_range.x) {
        float coverage_lod = 1.0;
        vec2 coverage_range = wall_lod_z_range;
        if (color_band.y > 0.0) {
            float available_cycles = floor((color_band.w - color_band.x) / color_band.y + 0.001);
            float group = min(max(1.0, ceil(minimum_band_width * color_cycle_scale / color_band.y)), available_cycles);
            float period = color_band.y * group;
            float grouped_end = band_gradient.w > 0.0 ? color_band.w
                : color_band.x + floor(available_cycles / group + 0.001) * period;
            float center_z = position.z - layer_offset * wall_layer_height;
            if (center_z < color_band.x || center_z >= grouped_end)
                coverage_lod = 0.0;
            coverage_range = vec2(max(coverage_range.x, color_band.x), min(coverage_range.y, grouped_end));
        }
        float dz = layer_offset * wall_layer_height * coverage_lod;
        if (metadata.y < 0.0) // Keep the physical top of an ironed terrace.
            dz = min(dz, 0.0);
        dz = dz > 0.0 ? min(dz, max(0.0, coverage_range.y - position.z))
                      : max(dz, min(0.0, coverage_range.x - position.z));
        layer_offset += dz / wall_layer_height;
        position.z += dz;
    }
    physical_z = position.z;
#endif
    vec4 final_position = view_model_matrix * vec4(position, 1.0);
    frag_pos = final_position.xyz;
    frag_normal = normalize(frag_normal);
    gl_Position = projection_matrix * final_position;
}
