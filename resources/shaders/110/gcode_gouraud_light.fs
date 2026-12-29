#version 110

uniform vec4 uniform_color;
uniform float emission_factor;
uniform vec2 preview_shading; // Legend color weight and RGB dimming, both zero outside preview.

// x = tainted, y = specular;
varying vec2 intensity;

void main()
{
    vec3 shaded = vec3(intensity.y) + uniform_color.rgb * (intensity.x + emission_factor);
    gl_FragColor = vec4(mix(shaded, uniform_color.rgb, preview_shading.x) * (1.0 - preview_shading.y), uniform_color.a);
}
