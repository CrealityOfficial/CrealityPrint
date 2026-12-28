#version 110

#define INTENSITY_CORRECTION 0.6

// normalized values for (-0.6/1.31, 0.6/1.31, 1./1.31)
const vec3 LIGHT_TOP_DIR = vec3(-0.4574957, 0.4574957, 0.7624929);
#define LIGHT_TOP_DIFFUSE    (0.8 * INTENSITY_CORRECTION)
#define LIGHT_TOP_SPECULAR   (0.125 * INTENSITY_CORRECTION)
#define LIGHT_TOP_SHININESS  20.0

// normalized values for (1./1.43, 0.2/1.43, 1./1.43)
const vec3 LIGHT_FRONT_DIR = vec3(0.6985074, 0.1397015, 0.6985074);
#define LIGHT_FRONT_DIFFUSE  (0.3 * INTENSITY_CORRECTION)

#define INTENSITY_AMBIENT    0.3

uniform mat4 view_model_matrix;
uniform mat4 projection_matrix;
uniform mat3 view_normal_matrix;
uniform vec3 position_origin;

attribute vec3 v_position;
attribute vec3 v_normal;

// x = tainted, y = specular;
varying vec2 intensity;

#ifdef COLOR_BAND_LOD
uniform vec4 color_band;
uniform vec4 band_gradient;
uniform float minimum_band_width;
uniform float color_cycle_scale;
uniform float sublayer_filter_extra;
uniform vec2 band_camera_factors;
uniform float wall_layer_height;
uniform bool preserve_path_boundary;
uniform vec2 wall_lod_z_range;
uniform vec2 packed_sublayer; // Unquantized top Z and height, or zero.
varying float physical_z;
varying float resolved_sublayer;
varying float layer_offset;
varying vec4 band_wall_side;
#endif

void main()
{
    // First transform the normal into camera space and normalize the result.
    vec3 normal = normalize(view_normal_matrix * v_normal);
    
    // Compute the cos of the angle between the normal and lights direction. The light is directional so the direction is constant for every vertex.
    // Since these two are normalized the cosine is the dot product. We also need to clamp the result to the [0,1] range.
    float NdotL = max(dot(normal, LIGHT_TOP_DIR), 0.0);

    intensity.x = INTENSITY_AMBIENT + NdotL * LIGHT_TOP_DIFFUSE;
    vec4 position = view_model_matrix * vec4(v_position * 0.02 + position_origin, 1.0);
    intensity.y = LIGHT_TOP_SPECULAR * pow(max(dot(-normalize(position.xyz), reflect(-LIGHT_TOP_DIR, normal)), 0.0), LIGHT_TOP_SHININESS);

    // Perform the same lighting calculation for the 2nd light source (no specular applied).
    NdotL = max(dot(normal, LIGHT_FRONT_DIR), 0.0);
    intensity.x += NdotL * LIGHT_FRONT_DIFFUSE;

#ifdef COLOR_BAND_LOD
    physical_z = (v_position * 0.02 + position_origin).z;
    // Local layer phase is independent of the first layer's Z and variable heights.
    layer_offset = 0.5 * normalize(v_normal).z;
    // Only side vertices contribute to wall lighting. Interpolate their weight with the direction.
    band_wall_side = v_normal.z == 0.0 ? vec4(normal, 1.0) : vec4(0.0);

    float layer_height = abs(wall_layer_height);
    // Use one decision for the entire fitted run, not just the current slider layer.
    // At 2.5 pixels its narrowest stripe is fully resolved (mixed_layer_visibility).
    float z_per_pixel = max(minimum_band_width * band_camera_factors.y, 1e-6);
    resolved_sublayer = sublayer_filter_extra > 0.0 && band_gradient.w >= 2.5 * z_per_pixel ? 1.0 : 0.0;
    if (packed_sublayer.y > 0.0 && (resolved_sublayer > 0.5 || color_band.y <= 0.0)) {
        // Undo both the packed Z rounding and the minimum thickness of thin beads.
        physical_z = packed_sublayer.x + (layer_offset - 0.5) * packed_sublayer.y;
        position = view_model_matrix * vec4(v_position.xy * 0.02 + position_origin.xy, physical_z, 1.0);
    } else if (resolved_sublayer < 0.5 && layer_height > 0.0 && (!preserve_path_boundary || color_band.y > 0.0)
               && wall_lod_z_range.y > wall_lod_z_range.x) {
        float coverage_lod = 1.0;
        vec2 coverage_range = wall_lod_z_range;
        if (color_band.y > 0.0) {
            float available_cycles = floor((color_band.w - color_band.x) / color_band.y + 0.001);
            float group = min(max(1.0, ceil(minimum_band_width * color_cycle_scale / color_band.y)), available_cycles);
            float period = color_band.y * group;
            float grouped_end = band_gradient.w > 0.0 ? color_band.w
                : color_band.x + floor(available_cycles / group + 0.001) * period;
            float center_z = physical_z - layer_offset * layer_height;
            if (center_z < color_band.x || center_z >= grouped_end)
                coverage_lod = 0.0;
            coverage_range = vec2(max(coverage_range.x, color_band.x),
                                  min(coverage_range.y, grouped_end));
        }
        vec3 display_position = v_position * 0.02 + position_origin;
        float dz = layer_offset * layer_height * coverage_lod;
        if (wall_layer_height < 0.0) // Keep the physical top of an ironed terrace.
            dz = min(dz, 0.0);
        dz = dz > 0.0 ? min(dz, max(0.0, coverage_range.y - display_position.z))
                      : max(dz, min(0.0, coverage_range.x - display_position.z));
        layer_offset += dz / layer_height;
        display_position.z += dz;
        physical_z = display_position.z;
        position = view_model_matrix * vec4(display_position, 1.0);
    }
#endif
    gl_Position = projection_matrix * position;
}
