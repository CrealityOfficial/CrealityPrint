#version 430
layout(std430,binding=5) readonly buffer Edges { uvec4 edges[]; };
layout(std430,binding=7) readonly buffer Vertices { float vertices[]; };
layout(std430,binding=8) readonly buffer Indices { uint indices[]; };
layout(std430,binding=9) readonly buffer Reference { float reference_points[]; };
uniform bool reference_draw;
vec3 vertex(uint f,uint i) {
    uint n=indices[f*3u+i]*3u;
    return vec3(vertices[n],vertices[n+1u],vertices[n+2u]);
}
void main() {
    vec3 p;
    if(reference_draw) {
        uint n=uint(gl_VertexID)*3u;
        p=vec3(reference_points[n],reference_points[n+1u],reference_points[n+2u]);
    } else {
        uvec4 e=edges[(gl_VertexID/2)*2];
        float s=float((gl_VertexID%2)==0?e.w:edges[(gl_VertexID/2)*2+1].x);
        float line=float(e.z);
        vec2 b=(e.y==0u?vec2(line,s):(e.y==1u?vec2(s,line):vec2(s,line-s)))/65536.;
        p=vertex(e.x,0u)*(1.-b.x-b.y)+vertex(e.x,1u)*b.x+vertex(e.x,2u)*b.y;
    }
    gl_Position=vec4(p.x*.25-.875,p.y*.5-.75,p.z*.1,1.);
}
