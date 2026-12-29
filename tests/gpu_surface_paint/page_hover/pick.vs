#version 430
layout(std430,binding=7) readonly buffer Vertices { float vertices[]; };
layout(std430,binding=8) readonly buffer Indices { uint indices[]; };
out vec2 bary;
flat out uint facet;
void main() {
    uint i=uint(gl_VertexID),k=i%3u,n=indices[i]*3u;
    vec3 p=vec3(vertices[n],vertices[n+1u],vertices[n+2u]);
    gl_Position=vec4(p.x*.25-.875,p.y*.5-.75,p.z*.1,1.);
    facet=i/3u;
    bary=k==0u?vec2(0):k==1u?vec2(1,0):vec2(0,1);
}
