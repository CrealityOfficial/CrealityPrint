#version 430
layout(std430,binding=2) readonly buffer Edges {uvec4 edges[];};
layout(std430,binding=5) readonly buffer Positions {float positions[];};
layout(std430,binding=6) readonly buffer Indices {uint indices[];};
uniform mat4 view_model_matrix, projection_matrix;
uniform vec4 clip_plane;
uniform bool clip_active, explicit_endpoints;
out float clipped;
vec3 vertex(uint f,uint i){uint n=indices[f*3u+i]*3u;return vec3(positions[n],positions[n+1u],positions[n+2u]);}
void main(){
 uvec4 e=edges[(gl_VertexID/2)*2];float s=float(gl_VertexID%2==0?e.w:edges[(gl_VertexID/2)*2+1].x),l=float(e.z);
 vec2 b=(e.y==0u?vec2(l,s):(e.y==1u?vec2(s,l):vec2(s,l-s)))/2147483648.;
 if(explicit_endpoints)b=vec2(gl_VertexID%2==0?e.yz:uvec2(e.w,edges[(gl_VertexID/2)*2+1].x))/2147483648.;
 vec3 p=vertex(e.x,0u)*(1.-b.x-b.y)+vertex(e.x,1u)*b.x+vertex(e.x,2u)*b.y;
 clipped=clip_active?dot(vec4(p,1),clip_plane):-1.;
 gl_Position=projection_matrix*view_model_matrix*vec4(p,1);
 // Match production mm_contour.vs: keep the NDC bias independent of camera w.
 gl_Position.z-=0.00001*abs(gl_Position.w);
}
