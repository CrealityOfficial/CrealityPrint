#version 430
in float clipped;
out vec4 color;
void main() { if (clipped > 0.) discard; color = vec4(1); }
