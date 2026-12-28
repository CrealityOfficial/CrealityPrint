#version 140

const vec3 back_color_dark  = vec3(0.235, 0.235, 0.235);
const vec3 back_color_light = vec3(0.365, 0.365, 0.365);

uniform sampler2D in_texture;
uniform bool transparent_background;
uniform bool svg_source;
uniform float plate_action_feedback;
uniform bool plate_action_padded_surface;
uniform bool plate_action_backplate;
uniform bool plate_action_dark_surface;
uniform int plate_action_glyph_tint;

in vec2 tex_coord;
out vec4 frag_color;

vec4 svg_color()
{
    // takes foreground from texture
    vec4 fore_color = texture(in_texture, tex_coord);

    // calculates radial gradient
    vec3 back_color = vec3(mix(back_color_light, back_color_dark, smoothstep(0.0, 0.5, length(abs(tex_coord.xy) - vec2(0.5)))));

    // blends foreground with background
    return vec4(mix(back_color, fore_color.rgb, fore_color.a), transparent_background ? fore_color.a : 1.0);
}

vec4 non_svg_color()
{
    // takes foreground from texture
    vec4 color = texture(in_texture, plate_action_backplate ? vec2(tex_coord.x, tex_coord.y + 1.0) : tex_coord);
    if (plate_action_glyph_tint == 1)
        color.rgb = vec3(50.0, 54.0, 64.0) / 255.0;
    else if (plate_action_glyph_tint == 2)
        color.rgb = vec3(238.0 / 255.0);
    if (plate_action_feedback != 0.0) {
        // Keep the rim out of the overlay and mask the glyph in legacy baked textures.
        float brightest_channel = max(color.r, max(color.g, color.b));
        float radius = length(vec2(tex_coord.x, 1.0 + tex_coord.y) - vec2(0.5));
        float background = 1.0 - smoothstep(103.0 / 255.0, 140.0 / 255.0, brightest_channel);
        if (plate_action_padded_surface)
            background = 1.0 - smoothstep(0.365, 0.375, radius);
        else if (plate_action_dark_surface)
            background = 1.0 - smoothstep(0.46, 0.475, radius);
        vec3 overlay = vec3(plate_action_feedback > 0.0 ? 1.0 : 0.0);
        color.rgb = mix(color.rgb, overlay, abs(plate_action_feedback) * background);
    }
    return vec4(color.rgb, transparent_background ? color.a * 0.25 : color.a);
}

void main()
{
    frag_color = svg_source ? svg_color() : non_svg_color();
}
