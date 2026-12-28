#version 110

const float FILAMENT_STEP_DIMMING = 0.15;
const float FILAMENT_STEP_HIGHLIGHT_SCALE = 0.25;

uniform vec4 uniform_color;
uniform float emission_factor;
uniform float step_highlight;
uniform float step_history_highlight;
uniform bool filament_step_tuning;
uniform vec2 preview_shading; // Legend color weight and RGB dimming, both zero outside preview.
uniform bool neutral_history;
uniform vec2 band_camera_factors; // Camera-only diffuse base and projected footprint scale.
uniform vec4 band_eye_direction; // xyz: normalized direction, w: nondegenerate direction.
uniform vec4 color_band;
uniform vec4 band_gradient;
uniform vec4 band_color_first;
uniform vec4 band_color_second;
uniform float minimum_band_width;
uniform float color_cycle_scale;
uniform float sublayer_filter_extra;
uniform float wall_layer_height;
varying vec2 intensity;
varying float physical_z;
varying float resolved_sublayer;
varying float layer_offset;
varying vec4 band_wall_side;

float band_integral(float position, float duty)
{
    float cycle = floor(position);
    return cycle * duty + clamp(position - cycle, 0.0, duty);
}

// Sum a clamped arithmetic progression without looping over visible layers.
float gradient_duty_sum(float first, float step, float count)
{
    if (count <= 0.0)
        return 0.0;
    if (step < 0.0) {
        first += step * (count - 1.0);
        step = -step;
    }
    if (step < 1e-6)
        return count * clamp(first, 0.0, 1.0);
    float begin = clamp(ceil(-first / step), 0.0, count);
    float end = clamp(ceil((1.0 - first) / step), begin, count);
    return (end - begin) * (first + 0.5 * step * (begin + end - 1.0)) + count - end;
}

float gradient_coverage(float position, float footprint, float duty, float slope)
{
    float left = position - 0.5 * footprint, right = position + 0.5 * footprint;
    float first = floor(left), last = floor(right);
    float first_duty = clamp(duty + slope * (first + 0.5 - position), 0.0, 1.0);
    if (first == last)
        return (min(right - first, first_duty) - min(left - first, first_duty)) / footprint;
    float last_duty = clamp(duty + slope * (last + 0.5 - position), 0.0, 1.0);
    float middle_duty = duty + slope * (first + 1.5 - position);
    float covered = max(first_duty - (left - first), 0.0) + min(right - last, last_duty)
        + gradient_duty_sum(middle_duty, slope, last - first - 1.0);
    return clamp(covered / footprint, 0.0, 1.0);
}

// Keep the seam narrow when resolved, but at least a pixel wide while
// fading it out over 16..6 pixels per layer. The smooth notch integrates
// to radius, so its average lighting contribution over a layer is zero.
float seam_visibility(float footprint)
{
    return 1.0 - smoothstep(1.0 / 16.0, 1.0 / 6.0, footprint);
}

float seam_detail(float distance_to_seam, float footprint)
{
    // The bead is already darkest here. Spread the extra shading over at
    // least two pixel footprints per side before it fades at low resolution.
    float radius = clamp(2.0 * footprint, 0.085, 0.25);
    float notch = 1.0 - smoothstep(0.0, radius, distance_to_seam);
    return 0.06 * (radius - notch);
}

float filtered_layer_wave(float z, float period, float footprint)
{
    float visibility = 1.0 - smoothstep(1.0 / 3.0, 1.0 / 2.0, footprint);
    float half_angle = 3.14159265 * max(footprint, 1e-5);
    float pixel_average = sin(half_angle) / half_angle;
    return -cos(6.28318531 * fract(z / period)) * pixel_average * visibility;
}

// A small second harmonic narrows the shaded flanks without moving the
// trough or changing its depth or the mean light over a complete layer.
float bead_wave()
{
    float wave = cos(6.28318531 * layer_offset);
    const float narrowing = 0.12;
    return mix(wave, 1.0 - 2.0 * wave * wave, narrowing);
}

// Reduce mixed-layer contrast near the two-pixel sampling limit.
float mixed_layer_visibility(float footprint)
{
    return 1.0 - smoothstep(1.0 / 2.5, 1.0 / 1.8, footprint);
}

float layer_detail(float z, float layer_height, float footprint, float resolved)
{
    const float layer_target_pixels = 3.0;
    const float layer_contrast = 0.06;
    // Fully resolved: use the actual bead center even after a layer height change.
    if (resolved >= 1.0)
        return layer_contrast * bead_wave();
    if (color_band.y > 0.0) {
        // Color runs can span several layers. Filter each bead in its own
        // coordinates so even variable-height sublayers keep their phase.
        float visibility = mixed_layer_visibility(footprint);
        float detail = 0.0;
        if (visibility > 0.0) {
            float half_angle = 3.14159265 * footprint;
            float wave = cos(6.28318531 * layer_offset) * sin(half_angle) / half_angle;
            detail = visibility * mix(wave, bead_wave(), resolved);
        }
        // Show the parent layer only while neither sublayer is resolved.
        // Fade it equally on both sides of the split, including uneven pairs.
        if (visibility < 1.0 && sublayer_filter_extra > 0.0) {
            float pixel_height = footprint * layer_height;
            float pair_footprint = pixel_height / color_band.y;
            float taller = max(layer_height, color_band.y - layer_height);
            float parent_weight = 1.0 - mixed_layer_visibility(pixel_height / taller);
            if (parent_weight > 0.0 && pair_footprint < 0.5)
                detail += parent_weight * filtered_layer_wave(z - color_band.x, color_band.y, pair_footprint);
        }
        return layer_contrast * detail;
    }
    // At subpixel pitch, even the grouped wave can pulse during zoom.
    // Skip its trigonometry and fade it back in around one pixel per layer.
    if (footprint >= 1.0 / 0.75)
        return 0.0;
    float level = max(0.0, log2(layer_target_pixels * footprint));
    float group = exp2(floor(level));
    float blend = smoothstep(0.0, 1.0, fract(level));
    // Keep the global Z phase for grouped layers to avoid repeating a partial wave.
    float fine = filtered_layer_wave(z, layer_height * group, footprint / group);
    if (resolved > 0.0)
        fine = mix(fine, bead_wave(), resolved);
    float coarse = filtered_layer_wave(z, layer_height * group * 2.0, 0.5 * footprint / group);
    float distance_fade = smoothstep(0.75, 1.25, 1.0 / footprint);
    return layer_contrast * distance_fade * mix(fine, coarse, blend);
}

void main()
{
    vec4 material = uniform_color;
    vec2 lighting = intensity;
    // Camera-projected Z per pixel is stable across facets and MSAA samples.
    float z_footprint = max(minimum_band_width * band_camera_factors.y, 1e-6);
    float layer_height = abs(wall_layer_height);
    bool gradient_band = band_gradient.w > 0.0 && color_band.y > 0.0;
    float narrow_width = !neutral_history && color_band.y > 0.0
        ? (gradient_band ? band_gradient.w : color_band.y * min(color_band.z, 1.0 - color_band.z)) : layer_height;
    if (narrow_width > 0.0) {
        // Undo the ridge's interpolation weight, including signed extrapolation
        // for MSAA pixel centers outside the triangle. Never fall back to raw lighting.
        vec3 n = abs(band_wall_side.w) > 1e-6
            ? band_wall_side.xyz / band_wall_side.w : band_eye_direction.xyz;
        vec3 top_light = vec3(-0.4574957, 0.4574957, 0.7624929);
        vec3 front_light = vec3(0.6985074, 0.1397015, 0.6985074);
        float diffuse = band_camera_factors.x
            + 0.24 * max(dot(n, top_light), 0.0)
            + 0.09 * max(dot(n, front_light), 0.0);
        float filament_light = mix(0.65, 0.75, clamp((diffuse - 0.3) / 0.66, 0.0, 1.0));
        if (!neutral_history) {
            if (color_band.y <= 0.0) {
                float direction_light = band_eye_direction.w > 0.5
                    ? 0.65 * abs(dot(n, band_eye_direction.xyz))
                    : (0.48 * max(dot(n, top_light), 0.0) +
                       0.18 * max(dot(n, front_light), 0.0)) / 0.66;
                float physical_pixels = 4.0 * layer_height / max(minimum_band_width, 1e-6);
                float detail_weight = smoothstep(0.5, 2.0, physical_pixels);
                // Leave headroom for the bead highlight without clipping bright materials.
                float contrast_gain = mix(0.08, 0.14, detail_weight);
                filament_light = clamp(0.85 + contrast_gain * direction_light, 0.85, 0.94);
            } else {
                filament_light += 0.18;
            }
        }
        if (layer_height > 0.0) {
            float footprint = z_footprint / layer_height;
            float resolved = seam_visibility(footprint);
            if (!neutral_history)
                filament_light += layer_detail(physical_z, layer_height, footprint, resolved);
            // +/-0.5 are the bead boundaries, including when coverage extends past them.
            filament_light += resolved * seam_detail(abs(abs(layer_offset) - 0.5), footprint);
        }
        // All LOD views keep filtered shading without blending in raw layer lighting.
        lighting = vec2(filament_light, 0.0);
    }
    else if (!neutral_history)
        lighting = mix(lighting, vec2(1.0, 0.0), preview_shading.x);
    // Keep filtered bead lighting, but never paint a fitted transition inside a resolved sublayer.
    if (!neutral_history && color_band.y > 0.0 && resolved_sublayer < 0.5) {
        float available_cycles = floor((color_band.w - color_band.x) / color_band.y + 0.001);
        float group = min(max(1.0, ceil(minimum_band_width * color_cycle_scale / color_band.y)), available_cycles);
        float period = color_band.y * group;
        float grouped_end = color_band.x + floor(available_cycles / group + 0.001) * period;
        if (gradient_band) {
            float span = color_band.w - color_band.x;
            float target = max(color_band.y, minimum_band_width * color_cycle_scale);
            period = span / max(1.0, floor(span / max(target, 1e-6)));
            grouped_end = color_band.w;
        }
        if (narrow_width > 0.0 && physical_z >= color_band.x && physical_z < grouped_end) {
            float position = (physical_z - color_band.x) / period;
            float duty = gradient_band
                ? clamp(band_gradient.y + band_gradient.z * (physical_z - band_gradient.x), 0.0, 1.0) : color_band.z;
            float narrow_pixels = period * min(duty, 1.0 - duty)
                / z_footprint;
            float band_filter_scale = 1.15 + sublayer_filter_extra
                * (1.0 - smoothstep(1.0, 2.0, narrow_pixels));
            if (gradient_band && sublayer_filter_extra > 0.0) {
                // Include one pixel of phase slack for narrow stripes so their
                // peak coverage does not pulse as they cross pixel centers.
                float narrow_filter = 1.0 + min(narrow_pixels, 1.5);
                float narrow_weight = 1.0 - smoothstep(1.5, 2.5, narrow_pixels);
                band_filter_scale = max(band_filter_scale, mix(1.15, narrow_filter, narrow_weight));
            }
            if (!gradient_band && sublayer_filter_extra <= 0.0) {
                float minority_filter = 1.0 - smoothstep(0.25, 0.35, min(duty, 1.0 - duty));
                band_filter_scale += 0.34 * minority_filter
                    * (1.0 - smoothstep(1.1, 2.2, narrow_pixels));
            }
            float footprint = max(band_filter_scale * z_footprint / period, 1e-5);
            float half_footprint = 0.5 * footprint;
            float first_coverage = (band_integral(position + half_footprint, color_band.z)
                - band_integral(position - half_footprint, color_band.z)) / footprint;
            if (gradient_band)
                first_coverage = gradient_coverage(position, footprint, duty, band_gradient.z * period);
            vec4 filtered_material = mix(band_color_second, band_color_first, clamp(first_coverage, 0.0, 1.0));
            // Raw and synthetic bands can have different phases; blending them creates double stripes.
            material = filtered_material;
        }
    }
    if (neutral_history)
        lighting.y = 0.0;
    vec3 shaded = vec3(lighting.y) + material.rgb * (lighting.x + emission_factor);
    shaded *= neutral_history ? 1.0 : 1.0 - preview_shading.y;
    float active_highlight = neutral_history ? step_history_highlight : step_highlight;
    if (active_highlight > 0.0) {
        // A white specular lift can wash out the original filament color during step playback.
        // Keep the reflection restrained when filament_step_tuning is active.
        float material_luminance = dot(max(material.rgb, vec3(0.0)), vec3(0.2126, 0.7152, 0.0722));
        float dark_material_scale = neutral_history ? 1.0 : mix(0.25, 1.0, smoothstep(0.02, 0.20, material_luminance));
        if (filament_step_tuning && !neutral_history) {
            // Keep every filament color readable while preventing a bright step reflection from washing it out.
            shaded *= 1.0 - FILAMENT_STEP_DIMMING;
            dark_material_scale = FILAMENT_STEP_HIGHLIGHT_SCALE;
        }
        shaded += active_highlight * dark_material_scale * smoothstep(0.0, 0.5, layer_offset)
            * (vec3(1.0) - 0.8 * shaded);
    }
    gl_FragColor = vec4(shaded, material.a);
}
