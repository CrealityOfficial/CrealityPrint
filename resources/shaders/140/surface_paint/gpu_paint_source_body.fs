#version 150

#define INTENSITY_CORRECTION 0.6
const vec3 LIGHT_TOP_DIR = vec3(-0.4574957, 0.4574957, 0.7624929);
#define LIGHT_TOP_DIFFUSE    (0.8 * INTENSITY_CORRECTION)
#define LIGHT_TOP_SPECULAR   (0.125 * INTENSITY_CORRECTION)
#define LIGHT_TOP_SHININESS  20.0
const vec3 LIGHT_FRONT_DIR = vec3(0.6985074, 0.1397015, 0.6985074);
#define LIGHT_FRONT_DIFFUSE  (0.5 * INTENSITY_CORRECTION)
#define INTENSITY_AMBIENT    0.35

const vec3 LightRed = vec3(0.78, 0.0, 0.0);
const vec3 LightBlue = vec3(0.73, 1.0, 1.0);
const float EPSILON = 0.0001;

uniform mat4 view_model_matrix;
uniform mat3 view_normal_matrix;
uniform vec4 uniform_color;
// Display-only; mode 0 preserves ordinary scene/painter shading.
uniform int gpu_paint_thumbnail_mode;
uniform int layersCount;
uniform vec4 specificColorLayers[256]; // RGB and world Z, as in thumbnail.fs
uniform bool volume_mirrored;
uniform samplerBuffer gpu_paint_source_facet_normal_buffer;
uniform int gpu_paint_source_facet_base;
uniform bool gpu_paint_root_display_enabled;
uniform bool gpu_paint_flat_body_diagnostic;
uniform bool gpu_paint_compact_replacement_shade_skip;
uniform usamplerBuffer gpu_paint_root_display_buffer;
uniform int facet_state_color_count;
uniform vec4 facet_state_colors[128];
uniform bool gpu_height_preview_enabled;
// Overlay only: painted body is already present in the framebuffer.
uniform bool gpu_height_guide_only;
uniform vec2 gpu_height_preview_z;
uniform bool gpu_height_paint_enabled;
uniform samplerBuffer gpu_height_paint_bands;
uniform int gpu_height_paint_band_count;
uniform vec3 gpu_height_paint_z_row;
uniform vec4 gpu_height_paint_color;

bool height_paint_contains(float z)
{
    int low = 0, high = gpu_height_paint_band_count;
    while (low < high) {
        int mid = low + (high - low) / 2;
        vec2 band = texelFetch(gpu_height_paint_bands, mid).xy;
        if (z < band.x) high = mid;
        else if (z > band.y) low = mid + 1;
        else return true;
    }
    return false;
}

struct SlopeDetection
{
    bool actived;
    float normal_z;
    mat3 volume_world_normal_matrix;
};
uniform SlopeDetection slope;

in vec4 model_pos;
in vec4 world_pos;
centroid in vec3 gpu_paint_surface_position;
centroid in vec3 surface_clipping_dots;
out vec4 out_color;

void main()
{
    if (any(lessThan(surface_clipping_dots, vec3(0.0))))
        discard;
    if (gpu_height_guide_only) {
        float dz = fwidth(world_pos.z);
        float distance_to_plane = min(abs(world_pos.z - gpu_height_preview_z.x),
                                      abs(world_pos.z - gpu_height_preview_z.y));
        float line = dz > 1e-7 ? 1.0 - smoothstep(0.5 * dz, 1.5 * dz, distance_to_plane) : 0.0;
        if (line <= 0.0) discard;
        out_color = vec4(1.0, 1.0, 1.0, line);
        return;
    }
    // Diagnostic A/B only: preserve geometry, depth, clipping and MSAA while
    // removing material fetches and lighting from the indexed body.
    if (gpu_paint_flat_body_diagnostic) {
        out_color = vec4(0.7, 0.7, 0.7, 1.0);
        return;
    }

    // Contiguous draws keep original facet order. The integer base preserves
    // exact source IDs across draw ranges, including IDs above 2^23.
    int source_facet = gpu_paint_source_facet_base + gl_PrimitiveID;
    vec3 derivative_normal = cross(dFdx(model_pos.xyz), dFdy(model_pos.xyz));
    float derivative_normal_len_sq = dot(derivative_normal, derivative_normal);
    // Evaluate derivatives before the per-facet return. The exact opaque
    // compact draw later replaces every sample on these same source triangles;
    // this pass still establishes their original depth and clipping coverage.
    float height_dz = gpu_height_preview_enabled ? fwidth(world_pos.z) : 0.0;
    uint root_state = 0u;
    if (gpu_paint_root_display_enabled)
        root_state = texelFetch(gpu_paint_root_display_buffer, source_facet).r;
    if (gpu_paint_compact_replacement_shade_skip &&
        gpu_paint_root_display_enabled && root_state == 255u) {
        out_color = vec4(uniform_color.rgb, 1.0);
        return;
    }
    vec3 source_normal = texelFetch(
        gpu_paint_source_facet_normal_buffer, source_facet).rgb;
    vec3 triangle_normal = derivative_normal_len_sq > 1e-20 ?
        derivative_normal * inversesqrt(derivative_normal_len_sq) :
        vec3(0.0, 0.0, 1.0);
    float source_normal_len_sq = dot(source_normal, source_normal);
    if (source_normal_len_sq > 1e-12) {
        vec3 stable_source_normal = source_normal *
            inversesqrt(source_normal_len_sq);
        if (derivative_normal_len_sq > 1e-20 &&
            dot(stable_source_normal, triangle_normal) < 0.0)
            stable_source_normal = -stable_source_normal;
        triangle_normal = stable_source_normal;
    }
    if (volume_mirrored)
        triangle_normal = -triangle_normal;

    vec3 color = uniform_color.rgb;
    float alpha = uniform_color.a;
    if (gpu_paint_root_display_enabled) {
        // Mixed (255) is resolved by the original exact sparse overlay.
        if (root_state != 255u && root_state < uint(facet_state_color_count)) {
            vec4 material = facet_state_colors[int(root_state)];
            color = material.rgb;
            alpha = material.a;
        }
    }
    // The source body and compact mixed roots consume the same frozen union.
    if (gpu_height_paint_enabled &&
        height_paint_contains(dot(gpu_height_paint_z_row, gpu_paint_surface_position))) {
        color = gpu_height_paint_color.rgb;
        alpha = gpu_height_paint_color.a;
    }
    vec3 transformed_normal = normalize(
        slope.volume_world_normal_matrix * triangle_normal);
    if (slope.actived) {
        if (world_pos.z < 0.1 && world_pos.z > -0.1) {
            color = LightBlue;
            alpha = 1.0;
        } else if (transformed_normal.z < slope.normal_z - EPSILON) {
            color = color * 0.5 + LightRed * 0.5;
            alpha = 1.0;
        }
    }

    vec3 eye_normal = normalize(view_normal_matrix * triangle_normal);
    float NdotL = max(dot(eye_normal, LIGHT_TOP_DIR), 0.0);
    vec2 intensity = vec2(0.0);
    intensity.x = INTENSITY_AMBIENT + NdotL * LIGHT_TOP_DIFFUSE;
    vec3 position = (view_model_matrix * model_pos).xyz;
    intensity.y = LIGHT_TOP_SPECULAR * pow(
        max(dot(-normalize(position),
            reflect(-LIGHT_TOP_DIR, eye_normal)), 0.0),
        LIGHT_TOP_SHININESS);
    NdotL = max(dot(eye_normal, LIGHT_FRONT_DIR), 0.0);
    intensity.x += NdotL * LIGHT_FRONT_DIFFUSE;
    if (gpu_paint_thumbnail_mode != 0) {
        // Match thumbnail.fs: layer overrides use the lit, opaque path even for ban_light.
        if (layersCount > 0) {
            for (int i = 0; i < layersCount; ++i) {
                vec4 layer = specificColorLayers[i];
                if (world_pos.z < layer.w)
                    break;
                color = layer.rgb;
            }
            alpha = 1.0;
        }
        if (gpu_paint_thumbnail_mode == 2 && layersCount == 0) {
            out_color = vec4(color, alpha);
        } else {
            // Match thumbnail.vs/fs light strengths and emission. This source
            // renderer evaluates specular per fragment, rather than per vertex.
            float thumbnail_diffuse = 0.3 + 0.1 +
                max(dot(eye_normal, LIGHT_TOP_DIR), 0.0) * (0.8 * 0.6) +
                max(dot(eye_normal, LIGHT_FRONT_DIR), 0.0) * (0.3 * 0.6);
            out_color = vec4(vec3(intensity.y) + color * thumbnail_diffuse, alpha);
        }
        return;
    }
    out_color = vec4(vec3(intensity.y) + color * intensity.x, alpha);
    // Match the exact sparse/compact paint shader on the same world surface.
    // Moving the guide must not disable indexed body/compact tree rendering.
    if (gpu_height_preview_enabled) {
        float dz = height_dz;
        float distance_to_plane = min(abs(world_pos.z - gpu_height_preview_z.x),
                                      abs(world_pos.z - gpu_height_preview_z.y));
        float line = dz > 1e-7 ? 1.0 - smoothstep(0.5 * dz, 1.5 * dz, distance_to_plane) : 0.0;
        out_color.rgb = mix(out_color.rgb, vec3(1.0), line);
    }
}
