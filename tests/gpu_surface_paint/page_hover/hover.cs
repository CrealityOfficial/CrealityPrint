#version 430
// Experimental selector-free query. Input nodes are the production Page ABI:
// four (state,tag,page,generation) children + four slot metadata words.
layout(local_size_x=64) in;
layout(std430,binding=0) readonly buffer Roots { uvec4 roots[]; };
layout(std430,binding=1) readonly buffer Pages { uint pages[]; };
layout(std430,binding=2) readonly buffer Topology { uvec2 topology[]; };
layout(std430,binding=3) buffer Selection { uvec4 selected[]; };
layout(std430,binding=4) buffer Visited { uint visited[]; };
layout(std430,binding=5) buffer Edges { uvec4 edges[]; }; // facet, axis, line, low; second record holds high
layout(std430,binding=6) buffer Status { uint count; uint edge_count; uint errors; uint missing; };
layout(std430,binding=7) readonly buffer Vertices { float vertices[]; };
layout(std430,binding=8) readonly buffer Indices { uint indices[]; };
layout(std430,binding=10) buffer Owners { uint owners[]; };
uniform uint root_count, page_count, capacity, edge_capacity, hash_capacity;
uniform uint begin_node, end_node, phase, seed_facet, work_limit;
uniform vec2 seed_bary;
uniform float angle_cos;
uniform vec4 clip_plane;
uniform bool clip_active;
const int D=65536;
const uint INVALID=0xffffffffu;
// Errors: 1 invalid data, 2 missing page, 4 frontier/hash budget, 8 edge budget,
// 16 traversal work budget, 32 depth bound. No error permits Ready publication.
void fault(uint bit) { atomicOr(errors,bit); }
struct Tri { ivec2 a; ivec2 b; ivec2 c; };
Tri root_tri() { return Tri(ivec2(0),ivec2(D,0),ivec2(0,D)); }
Tri child_tri(Tri t,uint c) {
    ivec2 ab=(t.a+t.b)/2,ac=(t.a+t.c)/2,bc=(t.b+t.c)/2;
    if(c==0u)return Tri(t.a,ab,ac);
    if(c==1u)return Tri(ab,t.b,bc);
    if(c==2u)return Tri(bc,t.c,ac);
    return Tri(ab,bc,ac);
}
Tri triangle(uint path,uint depth) {
    Tri t=root_tri();
    for(uint k=0u;k<depth;++k)t=child_tri(t,(path>>(2u*k))&3u);
    return t;
}
ivec2 corner(Tri t,uint i) {return i==0u?t.a:(i==1u?t.b:t.c);}
uint axis_of(ivec2 a,ivec2 b) {return a.x==b.x?0u:(a.y==b.y?1u:2u);}
int coord(ivec2 p,uint axis) {return axis==0u?p.x:(axis==1u?p.y:p.x+p.y);}
int along(ivec2 p,uint axis) {return axis==0u?p.y:p.x;}
ivec2 point(uint axis,int line,int s) {return axis==0u?ivec2(line,s):(axis==1u?ivec2(s,line):ivec2(s,line-s));}
vec3 vertex(uint f,uint i) {
    uint n=indices[f*3u+i]*3u;
    return vec3(vertices[n],vertices[n+1u],vertices[n+2u]);
}
vec3 position(uint f,ivec2 p) {
    vec2 q=vec2(p)/float(D);
    return vertex(f,0u)*(1.-q.x-q.y)+vertex(f,1u)*q.x+vertex(f,2u)*q.y;
}
bool clipped(uint f,Tri t) {
    return clip_active && (dot(vec4(position(f,t.a),1),clip_plane)>0. ||
        dot(vec4(position(f,t.b),1),clip_plane)>0. || dot(vec4(position(f,t.c),1),clip_plane)>0.);
}
bool angle_ok(uint f,uint g) {
    if(angle_cos<0.)return true;
    vec3 n=cross(vertex(f,1u)-vertex(f,0u),vertex(f,2u)-vertex(f,0u));
    vec3 m=cross(vertex(g,1u)-vertex(g,0u),vertex(g,2u)-vertex(g,0u));
    return clamp(dot(normalize(n),normalize(m)),0.,1.)>=angle_cos;
}
bool page_ok(uvec4 r,uint facet,uint path,uint depth) {
    if((r.y&7u)!=3u || r.z>=page_count) { fault(1u);return false; }
    if(depth>=16u){fault(32u);return false;}
    // Reject shared physical pages under different logical locations. This
    // prototype uses physical leaf IDs only within a unique pinned tree.
    uint logical=((1u<<(2u*depth))-1u)/3u+path+1u;
    uint root_owner=atomicCompSwap(owners[r.z*2u],0u,facet+1u);
    uint path_owner=atomicCompSwap(owners[r.z*2u+1u],0u,logical);
    if((root_owner!=0u&&root_owner!=facet+1u)||(path_owner!=0u&&path_owner!=logical)) {
        fault(128u);return false;
    }
    uint o=r.z*20u;
    if(pages[o+18u]==INVALID) { atomicCompSwap(missing,0u,r.z+1u);fault(2u);return false; }
    if((pages[o+18u]&7u)!=3u || pages[o+17u]!=r.w) {fault(1u);return false;}
    return true;
}
uvec4 child_record(uint page,uint c) {
    uint i=page*20u+c*4u;return uvec4(pages[i],pages[i+1u],pages[i+2u],pages[i+3u]);
}
void enqueue(uint f,uint path,uint depth,uint id) {
    uint key=id+1u;
    if(key==0u){fault(1u);return;}
    uint h=(key*2654435761u)%hash_capacity;
    for(uint n=0u;n<hash_capacity;++n) {
        uint previous=atomicCompSwap(visited[h],0u,key);
        if(previous==key)return;
        if(previous==0u) {
            uint at=atomicAdd(count,1u);
            if(at>=capacity){fault(4u);return;}
            selected[at]=uvec4(f,path,depth,id);return;
        }
        h=(h+1u)%hash_capacity;
    }
    fault(4u);
}
void boundary(uint f,uint axis,int line,int lo,int hi) {
    if(hi<=lo)return;
    uint at=atomicAdd(edge_count,1u);
    if(at>=edge_capacity){fault(8u);return;}
    edges[at*2u]=uvec4(f,axis,uint(line),uint(lo));
    edges[at*2u+1u]=uvec4(uint(hi),0u,0u,0u);
}
uint leaf_state(uvec4 cell) {
    uvec4 r=roots[cell.x];
    for(uint k=0u;k<cell.z;++k) {
        if(!page_ok(r,cell.x,cell.y&((1u<<(2u*k))-1u),k))return INVALID;
        r=child_record(r.z,(cell.y>>(2u*k))&3u);
    }
    if((r.y&7u)!=1u || r.x==INVALID){fault(1u);return INVALID;}
    return r.x;
}
// Root boundary mapping uses the source-facet half-edge, never screen pixels.
int root_edge(ivec2 a,ivec2 b) {
    if(a.y==0&&b.y==0)return 0;
    if(a.x+a.y==D&&b.x+b.y==D)return 1;
    if(a.x==0&&b.x==0)return 2;
    return -1;
}
int edge_parameter(int edge,ivec2 p) {return edge==0?p.x:(edge==1?p.y:D-p.y);}
ivec2 edge_point(uint edge,int s) {return edge==0u?ivec2(s,0):(edge==1u?ivec2(D-s,s):ivec2(0,D-s));}
void neighbors(uvec4 cell,Tri source,uint edge,uint state) {
    ivec2 a=corner(source,edge),b=corner(source,(edge+1u)%3u);
    uint out_axis=axis_of(a,b);int out_line=coord(a,out_axis);
    int out_lo=min(along(a,out_axis),along(b,out_axis)),out_hi=max(along(a,out_axis),along(b,out_axis));
    uint f=cell.x;
    int re=root_edge(a,b);uint target=f;
    int interior=coord(corner(source,(edge+2u)%3u),out_axis)-out_line;
    bool mapped=re>=0;
    uint target_edge=0u; bool reversed=false;
    if(mapped) {
        uvec2 link=topology[f*3u+uint(re)];
        if(link.x==INVALID) {boundary(f,out_axis,out_line,out_lo,out_hi);return;}
        if(link.x>=root_count || (link.y&3u)>=3u){fault(1u);return;}
        if(!angle_ok(f,link.x)) {boundary(f,out_axis,out_line,out_lo,out_hi);return;}
        target=link.x;target_edge=link.y&3u;reversed=(link.y&4u)!=0u;
        int s0=edge_parameter(re,a),s1=edge_parameter(re,b);
        a=edge_point(target_edge,reversed?D-s0:s0);b=edge_point(target_edge,reversed?D-s1:s1);
    }
    uint axis=axis_of(a,b);int line=coord(a,axis);
    int lo=min(along(a,axis),along(b,axis)),hi=max(along(a,axis),along(b,axis));
    // A depth-first walk stores at most 3*16+1 siblings, not all leaves.
    uvec4 records[49];uvec3 keys[49];Tri tris[49];
    int top=0;records[0]=roots[target];keys[0]=uvec3(0u,0u,target);tris[0]=root_tri();
    uint work=0u;int covered=0;
    while(top>=0) {
        if(++work>work_limit){fault(16u);return;}
        uvec4 r=records[top];uvec3 key=keys[top];Tri t=tris[top--];
        ivec3 d=ivec3(coord(t.a,axis),coord(t.b,axis),coord(t.c,axis))-line;
        int mn=min(d.x,min(d.y,d.z)),mx=max(d.x,max(d.y,d.z));
        int tl=min(along(t.a,axis),min(along(t.b,axis),along(t.c,axis)));
        int th=max(along(t.a,axis),max(along(t.b,axis),along(t.c,axis)));
        if(mn>0||mx<0||th<=lo||tl>=hi)continue;
        if(!mapped && ((interior>0&&mn>=0)||(interior<0&&mx<=0)))continue;
        if((r.y&7u)==1u) {
            for(uint e=0u;e<3u;++e) {
                ivec2 x=corner(t,e),y=corner(t,(e+1u)%3u);
                if(coord(x,axis)!=line||coord(y,axis)!=line)continue;
                int l=max(lo,min(along(x,axis),along(y,axis))),h=min(hi,max(along(x,axis),along(y,axis)));
                if(h<=l)continue;
                covered+=h-l;
                if(r.x==state && !clipped(target,t))enqueue(target,key.x,key.y,key.z);
                else {
                    ivec2 p=point(axis,line,l),q=point(axis,line,h);
                    if(mapped) {
                        int s=edge_parameter(int(target_edge),p),v=edge_parameter(int(target_edge),q);
                        p=edge_point(uint(re),reversed?D-s:s);q=edge_point(uint(re),reversed?D-v:v);
                    }
                    boundary(f,out_axis,out_line,min(along(p,out_axis),along(q,out_axis)),max(along(p,out_axis),along(q,out_axis)));
                }
            }
        } else {
            if(key.y>=16u){fault(32u);return;}
            if(!page_ok(r,target,key.x,key.y))return;
            for(uint c=0u;c<4u;++c) {
                if(top+1>=49){fault(32u);return;}
                ++top;records[top]=child_record(r.z,c);
                keys[top]=uvec3(key.x|(c<<(2u*key.y)),key.y+1u,root_count+r.z*4u+c);
                tris[top]=child_tri(t,c);
            }
        }
    }
    if(covered!=hi-lo)fault(1u); // missing topology may never look like a complete region
}
void main() {
    uint n=begin_node+gl_GlobalInvocationID.x;
    if(phase==0u) {
        if(n!=0u)return;
        if(seed_facet>=root_count){fault(1u);return;}
        uvec4 r=roots[seed_facet];uint path=0u,depth=0u,id=seed_facet;
        vec3 p=vec3(1.-seed_bary.x-seed_bary.y,seed_bary);
        if(any(lessThan(p,vec3(0)))){fault(1u);return;}
        while((r.y&7u)!=1u) {
            if(depth>=16u){fault(32u);return;}
            if(!page_ok(r,seed_facet,path,depth))return;
            uint c=3u;
            if(p.x>=.5){c=0u;p=vec3(2*p.x-1.,2*p.y,2*p.z);}
            else if(p.y>=.5){c=1u;p=vec3(2*p.x,2*p.y-1.,2*p.z);}
            else if(p.z>=.5){c=2u;p=vec3(2*p.y,2*p.z-1.,2*p.x);}
            else p=vec3(1.-2*p.z,1.-2*p.x,1.-2*p.y);
            path|=c<<(2u*depth);++depth;id=root_count+r.z*4u+c;r=child_record(r.z,c);
        }
        if(r.x==INVALID){fault(1u);return;}
        if(clipped(seed_facet,triangle(path,depth))){fault(64u);return;}
        enqueue(seed_facet,path,depth,id);
    } else if(n<end_node && n<capacity) {
        uvec4 c=selected[n];uint state=leaf_state(c);if(state==INVALID)return;
        Tri t=triangle(c.y,c.z);
        for(uint e=0u;e<3u;++e)neighbors(c,t,e,state);
    }
}
