#version 110
varying vec2 tex_coord;

uniform sampler2D backdrop;
uniform vec2 capture_size;
uniform vec2 card_center;
uniform vec2 card_size;
uniform vec2 printer_options_size;
uniform float pixel_scale;
uniform bool dark;
uniform bool prepare_toolbar;
uniform vec4 surface_tint;
uniform vec4 visible_rect;

float rounded_distance(vec2 p, vec2 half_size, float radius)
{
    vec2 q = abs(p) - half_size + radius;
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - radius;
}

vec2 contour_normal(vec2 p, vec2 half_size, float radius)
{
    vec2 q = abs(p) - half_size + radius;
    vec2 corner = max(q, 0.0);
    float corner_length = length(corner);
    // Blend the two nearest directions where the inside corner meets the flat faces.
    vec2 nearest_faces = max(q - max(q.x, q.y) + 1.0, 0.0);
    vec2 direction = mix(nearest_faces, corner, smoothstep(0.0, 1.0, corner_length));
    return sign(p) * normalize(direction);
}

vec3 filter_backdrop(vec2 uv, vec2 offset, vec2 dispersion)
{
    vec3 center = texture2D(backdrop, uv).rgb;
    if (dispersion != vec2(0.0)) {
        // Blue bends farther inward than red. The backdrop supplies the colors.
        center.r = texture2D(backdrop, uv + dispersion).r;
        center.b = texture2D(backdrop, uv - dispersion).b;
    }
    vec3 result = center * 0.25;
    result += (texture2D(backdrop, uv + vec2(offset.x, 0.0)).rgb
             + texture2D(backdrop, uv - vec2(offset.x, 0.0)).rgb
             + texture2D(backdrop, uv + vec2(0.0, offset.y)).rgb
             + texture2D(backdrop, uv - vec2(0.0, offset.y)).rgb) * 0.125;
    result += (texture2D(backdrop, uv + offset).rgb
             + texture2D(backdrop, uv - offset).rgb
             + texture2D(backdrop, uv + vec2(offset.x, -offset.y)).rgb
             + texture2D(backdrop, uv + vec2(-offset.x, offset.y)).rgb) * 0.0625;
    return result;
}

// Use the combined silhouette for both the glass and its offset shadow.
float glass_distance(vec2 p, vec2 half_size, float radius, out vec2 normal)
{
    vec2 edge_pos = p;
    vec2 edge_half_size = half_size;
    float edge_radius = radius;
    bool expanded = printer_options_size.x > 0.0 && printer_options_size.y > 0.0;
    if (expanded && p.x < 0.0 && p.y < 0.0)
        edge_radius = 0.0;

    float d = rounded_distance(p, half_size, edge_radius);
    if (expanded) {
        // Overlap the two shapes beyond the bevel so the join has no inner rim.
        float overlap = min(half_size.y, 24.0);
        vec2 options_half = vec2(printer_options_size.x, printer_options_size.y + overlap) * 0.5;
        vec2 options_center = vec2(options_half.x - half_size.x, -half_size.y + overlap - options_half.y);
        vec2 options_pos = p - options_center;
        float options_radius = options_pos.y < 0.0 ? min(radius, min(options_half.x, options_half.y)) : 0.0;
        float options_distance = rounded_distance(options_pos, options_half, options_radius);
        if (options_distance < d) {
            d = options_distance;
            edge_pos = options_pos;
            edge_half_size = options_half;
            edge_radius = options_radius;
        }
    }
    normal = contour_normal(edge_pos, edge_half_size, edge_radius);
    return d;
}

void main()
{
    vec2 capture_pos = tex_coord * capture_size;
    if (any(lessThan(capture_pos, visible_rect.xy)) || any(greaterThanEqual(capture_pos, visible_rect.zw)))
        discard;

    vec2 p = (capture_pos - card_center) / pixel_scale;
    vec2 half_size = card_size * 0.5;
    bool light_toolbar = prepare_toolbar && !dark;
    float radius = min(10.0, min(half_size.x, half_size.y));
    vec2 normal;
    float d = glass_distance(p, half_size, radius, normal);
    float aa = (prepare_toolbar ? 0.5 : 0.65) / pixel_scale;
    if (d >= (light_toolbar ? 3.0 : aa))
        discard;

    vec3 scene = texture2D(backdrop, tex_coord).rgb;
    float highlight = 0.0;
    if (light_toolbar && d > -2.0 - aa) {
        // Both shadows are offset 1 DIP down in screen space (GL Y points up).
        vec2 unused_normal;
        float shifted_d = glass_distance(p + vec2(0.0, 1.0), half_size, radius, unused_normal);
        if (d > -aa) {
            float shadow = 0.05 * (1.0 - smoothstep(-2.0, 2.0, shifted_d));
            scene = mix(scene, vec3(48.0, 54.0, 75.0) / 255.0, shadow);
            if (d >= aa) {
                gl_FragColor = vec4(scene, 1.0);
                return;
            }
        }
        // Only the strip just inside the top of the stroke catches the white light.
        highlight = 0.25 * max(0.0, smoothstep(-aa, aa, shifted_d + 1.0) - smoothstep(-aa, aa, d + 1.0));
    }

    vec2 pixel = pixel_scale / capture_size;
    float inset = max(0.0, -d);

    // Keep the glass face nearly flat and pull the backdrop inward along the
    // rounded rim's normal for a convex lens effect at the edge.
    float bevel_width = clamp(min(half_size.x, half_size.y) * 0.55, 0.01, 11.0);
    float lens = 1.0 - smoothstep(0.0, bevel_width, inset);
    vec2 inward = p * 0.004 + normal * (0.52 * bevel_width * lens * lens);
    vec2 refracted_uv = tex_coord - inward * pixel;
    // Limit color dispersion to the curved rim and keep the other blur taps neutral.
    float bevel_radius = min(4.5, 0.55 * radius);
    float across_bevel = clamp(inset / bevel_radius, 0.0, 1.0);
    float bevel_mask = 1.0 - smoothstep(0.0, 1.0, across_bevel);
    vec2 dispersion = normal * pixel * (0.85 * bevel_mask);
    vec3 backdrop_color = filter_backdrop(refracted_uv, pixel * mix(2.5, 1.2, lens), dispersion);

    vec3 fill;
    if (surface_tint.a > 0.0) {
        fill = mix(backdrop_color, surface_tint.rgb, surface_tint.a);
    } else if (light_toolbar) {
        // A brighter translucent face separates the toolbar from a flat light canvas.
        float up = clamp(0.5 + p.y / card_size.y, 0.0, 1.0);
        fill = mix(backdrop_color, vec3(250.0, 252.0, 255.0) / 255.0, mix(0.46, 0.58, up));
    } else {
        // Apply extra tint only where the scene would make the controls hard to read.
        const vec3 luma = vec3(0.2126, 0.7152, 0.0722);
        float backdrop_light = dot(backdrop_color, luma);
        float contrast_load = dark ? smoothstep(0.20, 0.80, backdrop_light)
                                   : 1.0 - smoothstep(0.25, 0.76, backdrop_light);
        float down = clamp(0.5 - p.y / card_size.y, 0.0, 1.0);
        vec3 tint = dark ? mix(vec3(40.0, 47.0, 57.0), vec3(30.0, 36.0, 44.0), down)
                         : mix(vec3(249.0, 251.0, 255.0), vec3(230.0, 235.0, 242.0), down);
        float tint_strength = mix(dark ? 0.32 : 0.18, 0.74, contrast_load);
        fill = mix(backdrop_color, tint / 255.0, tint_strength * mix(1.0, 0.90, lens));
    }

    if (prepare_toolbar) {
        // Replace only the reflective rim with a 1 DIP inset stroke.
        vec3 border = vec3(220.0, 223.0, 231.0) / 255.0;
        if (dark) {
            float down = clamp(0.5 - p.y / card_size.y, 0.0, 1.0);
            border = mix(vec3(79.0, 89.0, 102.0), vec3(52.0, 61.0, 73.0), down) / 255.0;
        }
        fill = mix(fill, border, smoothstep(-aa, aa, d + 1.0)) + highlight * (vec3(1.0) - fill);
        gl_FragColor = vec4(mix(fill, scene, smoothstep(-aa, aa, d)), 1.0);
        return;
    }

    // Directional light is concentrated on opposing corners of the curved rim.
    float end_span = min(card_size.x * 0.46, 140.0);
    float left_end = 1.0 - smoothstep(0.0, end_span, half_size.x + p.x);
    float right_end = 1.0 - smoothstep(0.0, end_span, half_size.x - p.x);
    float key = pow(max(0.0, dot(normal, vec2(-0.60, 0.80))), 5.0);
    float bounce = pow(max(0.0, dot(normal, vec2(0.80, -0.60))), 6.0);
    float key_light = key * mix(0.26, 0.94, left_end);
    float bounce_light = bounce * mix(0.10, dark ? 0.71 : 0.80, right_end);
    float peak = 1.0 - smoothstep(0.45, 1.65 + aa, inset);
    float shoulder = exp(-0.85 * inset);

    // Rotate the surface normal from the vertical edge to the flat glass face.
    float slope = 1.0 - across_bevel;
    vec3 bevel_normal = vec3(normal * slope, sqrt(1.0 - slope * slope));
    float key_reflection = pow(max(0.0, dot(bevel_normal, normalize(vec3(-0.56, 0.66, 0.50)))), 9.0);
    float bounce_reflection = pow(max(0.0, dot(bevel_normal, normalize(vec3(0.66, -0.40, 0.63)))), 11.0);
    float side = max(0.0, dot(normal, vec2(0.94, -0.34)));

    vec3 edge_tone = dark ? vec3(0.46, 0.53, 0.65) : vec3(0.57, 0.63, 0.73);
    float depth = bevel_mask * (dark ? 0.09 + 0.06 * side : 0.12 + 0.16 * side);
    fill = mix(fill, edge_tone, depth);
    float reflection = bevel_mask * (0.46 * key_reflection + 0.25 * bounce_reflection);
    fill = mix(fill, vec3(0.97, 0.99, 1.0), reflection);

    // Reflections carry a little color from the content just beyond the edge.
    vec3 reflected = texture2D(backdrop, tex_coord + normal * (inset + 2.5) * pixel).rgb;
    vec3 reflected_light = clamp(reflected * 1.45 + 0.20, 0.0, 1.0);
    vec3 highlight_color = dark ? mix(vec3(0.74, 0.84, 0.96), reflected_light, 0.28)
                                : mix(vec3(1.0), reflected_light, 0.10);
    float shine = (key_light + bounce_light) * (peak + shoulder * 0.15);
    shine *= 0.18;
    fill = mix(fill, highlight_color, clamp(shine, 0.0, 0.96));

    gl_FragColor = vec4(mix(fill, scene, smoothstep(-aa, aa, d)), 1.0);
}
