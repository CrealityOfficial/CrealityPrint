#version 110

uniform sampler2D uniform_texture;
uniform vec4 horizontal_edge_fade; // left/right clip positions and fade widths in framebuffer pixels

varying vec2 tex_coord;

void main()
{
    vec4 color = texture2D(uniform_texture, tex_coord);
    if (horizontal_edge_fade.z > 0.0)
        color.a *= smoothstep(0.0, horizontal_edge_fade.z, gl_FragCoord.x - horizontal_edge_fade.x);
    if (horizontal_edge_fade.w > 0.0)
        color.a *= smoothstep(0.0, horizontal_edge_fade.w, horizontal_edge_fade.y - gl_FragCoord.x);
    gl_FragColor = color;
}
