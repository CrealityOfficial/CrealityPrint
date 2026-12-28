#version 430
// Enumerate canonical leaves and exact logical contacts within one source block.
// CPU input contains only bounded source adjacency and original float edge weights.
layout(local_size_x=64) in;
struct Node { uint parent, degree, offset, cursor, terminal, alive, packed, state; };
struct Topology { uvec4 peer; uvec4 weight; };
layout(std430,binding=0) buffer Nodes { Node nodes[]; };
layout(std430,binding=1) buffer Edges { uvec4 edges[]; };
layout(std430,binding=5) buffer Status { uint node_count, edge_count, errors, reserved; };
layout(std430,binding=6) buffer Keys { uvec4 keys[]; };
layout(std430,binding=7) buffer Roots { Topology roots[]; };
uniform usamplerBuffer labels, mixed_roots, group_head, group_tail, canonical;
uniform uint mixed_count, group_count, split_words, root_begin, root_count, node_capacity, edge_capacity, phase;
const uint BAD=0xffffffffu;
const double D=2147483648.0;
struct Tri { dvec2 a,b,c; };
Tri child(Tri t,uint c) {
    dvec2 ab=(t.a+t.b)*.5,ac=(t.a+t.c)*.5,bc=(t.b+t.c)*.5;
    if(c==0u)return Tri(t.a,ab,ac);if(c==1u)return Tri(ab,t.b,bc);
    if(c==2u)return Tri(bc,t.c,ac);return Tri(ab,bc,ac);
}
uvec2 append(uvec2 path,uint depth,uint c) {
    if(depth<16u)path.x|=c<<(depth*2u);else path.y|=c<<((depth-16u)*2u);return path;
}
Tri triangle(uvec4 key) {
    Tri t=Tri(dvec2(0),dvec2(D,0),dvec2(0,D));
    for(uint k=0u;k<key.w;++k)t=child(t,k<16u?(key.y>>(2u*k))&3u:(key.z>>(2u*(k-16u)))&3u);
    return t;
}
uint token(uint f) {
    uint state=texelFetch(labels,int(f)).r;if(state<=64u)return state;
    if(state!=255u)return BAD;
    uint lo=0u,hi=mixed_count;
    while(lo<hi){uint mid=lo+(hi-lo)/2u;uint r=texelFetch(mixed_roots,int(mid)).r;if(r<f)lo=mid+1u;else hi=mid;}
    return lo<mixed_count && texelFetch(mixed_roots,int(lo)).r==f ? texelFetch(mixed_roots,int(lo)).g:BAD;
}
uint child_token(uint group,uint c) {
    uint word=group*4u+c;
    return word<split_words?texelFetch(group_head,int(word)).r:texelFetch(group_tail,int(word-split_words)).r;
}
void enumerate(uint root) {
    uvec4 stack[94];uint tokens[94];int top=0;
    stack[0]=uvec4(root_begin+root,0u,0u,0u);tokens[0]=token(root_begin+root);
    uint count=0u,base=roots[root].peer.w;
    // Separate dispatches count, prefix-scan, then write deterministic root ranges.
    uint pass=phase==0u?0u:1u;
    {
        top=0;stack[0]=uvec4(root_begin+root,0u,0u,0u);tokens[0]=token(root_begin+root);
        uint visited=0u,written=0u;
        while(top>=0) {
            if(++visited>200000u){atomicOr(errors,1u);return;}
            uvec4 key=stack[top];uint value=tokens[top--];
            if((value&0x80000000u)!=0u && (value&0x7fffffffu)<group_count)
                value=texelFetch(canonical,int(value&0x7fffffffu)).r;
            if(value<=64u) {
                if(pass==0u)++count;
                else {uint at=base+written++;keys[at]=key;nodes[at].terminal=0u;nodes[at].state=value;}
            } else {
                uint group=value&0x7fffffffu;
                if((value&0x80000000u)==0u || group>=group_count || key.w>=31u){atomicOr(errors,2u);return;}
                for(uint c=0u;c<4u;++c) {
                    if(top+1>=94){atomicOr(errors,4u);return;}
                    ++top;stack[top]=uvec4(key.x,append(key.yz,key.w,c),key.w+1u);tokens[top]=child_token(group,c);
                }
            }
        }
        if(pass==0u) {
            if(count>node_capacity){atomicMax(reserved,count);atomicOr(errors,8u);return;}
            roots[root].weight.w=count;
        }
    }
}
dvec2 corner(Tri t,uint i){return i==0u?t.a:i==1u?t.b:t.c;}
uint axis_of(dvec2 a,dvec2 b){return a.x==b.x?0u:a.y==b.y?1u:2u;}
double coord(dvec2 p,uint axis){return axis==0u?p.x:axis==1u?p.y:p.x+p.y;}
double along(dvec2 p,uint axis){return axis==0u?p.y:p.x;}
int root_edge(dvec2 a,dvec2 b){if(a.y==0.&&b.y==0.)return 0;if(a.x+a.y==D&&b.x+b.y==D)return 1;if(a.x==0.&&b.x==0.)return 2;return -1;}
double parameter(uint e,dvec2 p){return e==0u?p.x:e==1u?p.y:D-p.y;}
dvec2 edge_point(uint e,double s){return e==0u?dvec2(s,0):e==1u?dvec2(D-s,s):dvec2(0,D-s);}
bool before(uvec4 a,uvec4 b) {
    for(uint k=0u;k<min(a.w,b.w);++k) {
        uint x=k<16u?(a.y>>(2u*k))&3u:(a.z>>(2u*(k-16u)))&3u;
        uint y=k<16u?(b.y>>(2u*k))&3u:(b.z>>(2u*(k-16u)))&3u;
        if(x!=y)return x>y; // Enumeration visits children 3,2,1,0.
    }
    return a.w<b.w;
}
uint leaf_index(uvec4 key,uint target) {
    uint lo=roots[target].peer.w,hi=lo+roots[target].weight.w;
    while(lo<hi){uint mid=lo+(hi-lo)/2u;if(before(keys[mid],key))lo=mid+1u;else hi=mid;}
    if(lo>=node_count || any(notEqual(keys[lo],key))){atomicOr(errors,64u);return BAD;}
    return lo;
}
void contacts(uint i) {
    uvec4 key=keys[i];Tri t=triangle(key);uint local=key.x-root_begin;
    for(uint edge=0u;edge<3u;++edge) {
        dvec2 a=corner(t,edge),b=corner(t,(edge+1u)%3u);uint axis=axis_of(a,b);
        double line=coord(a,axis),interior=coord(corner(t,(edge+2u)%3u),axis)-line;
        int re=root_edge(a,b);uint target=local;bool mapped=re>=0;uint weight=floatBitsToUint(1.);
        if(mapped) {
            uint peer=roots[local].peer[uint(re)];
            if(peer==BAD)continue;
            // Packed source link uses root offset in high bits, target edge + reversal in low bits.
            uint f=peer>>3u,te=peer&3u;bool reversed=(peer&4u)!=0u;
            if(f<root_begin || f>=root_begin+root_count){nodes[i].terminal=1u;continue;}
            target=f-root_begin;weight=roots[local].weight[uint(re)];
            double x=parameter(uint(re),a),y=parameter(uint(re),b);
            a=edge_point(te,reversed?D-x:x);b=edge_point(te,reversed?D-y:y);
            axis=axis_of(a,b);line=coord(a,axis);
        }
        double lo=min(along(a,axis),along(b,axis)),hi=max(along(a,axis),along(b,axis));
        uint start=roots[target].peer.w,count=roots[target].weight.w;
        if(start>node_capacity || count>node_capacity-start){atomicOr(errors,16u);return;}
        // Traverse only canonical subtrees touching this edge. Scanning every
        // leaf of a fragmented root would require quadratic pair comparisons.
        uvec4 stack[94];uint tokens[94];int top=0;uint visited=0u;
        stack[0]=uvec4(root_begin+target,0u,0u,0u);tokens[0]=token(root_begin+target);
        while(top>=0) {
            if(++visited>200000u){atomicOr(errors,1u);return;}
            uvec4 other_key=stack[top];uint value=tokens[top--];
            Tri other=triangle(other_key);
            dvec3 d=dvec3(coord(other.a,axis),coord(other.b,axis),coord(other.c,axis));
            double low=min(d.x,min(d.y,d.z)),high=max(d.x,max(d.y,d.z));
            if(line<low || line>high)continue;
            if(!mapped && ((interior>0.&&low>=line)||(interior<0.&&high<=line)))continue;
            dvec3 s=dvec3(along(other.a,axis),along(other.b,axis),along(other.c,axis));
            if(max(s.x,max(s.y,s.z))<=lo || min(s.x,min(s.y,s.z))>=hi)continue;
            if((value&0x80000000u)!=0u && (value&0x7fffffffu)<group_count)
                value=texelFetch(canonical,int(value&0x7fffffffu)).r;
            if(value>64u) {
                uint group=value&0x7fffffffu;
                if((value&0x80000000u)==0u || group>=group_count || other_key.w>=31u){atomicOr(errors,2u);return;}
                for(uint c=0u;c<4u;++c) {
                    if(top+1>=94){atomicOr(errors,4u);return;}
                    ++top;stack[top]=uvec4(other_key.x,append(other_key.yz,other_key.w,c),other_key.w+1u);
                    tokens[top]=child_token(group,c);
                }
                continue;
            }
            if(value!=nodes[i].state)continue;
            uint j=leaf_index(other_key,target);if(j==BAD)return;if(j<=i)continue;
            for(uint e=0u;e<3u;++e) {
                dvec2 x=corner(other,e),y=corner(other,(e+1u)%3u);
                if(coord(x,axis)!=line || coord(y,axis)!=line)continue;
                double l=max(lo,min(along(x,axis),along(y,axis))),h=min(hi,max(along(x,axis),along(y,axis)));
                if(h>l) {
                    uint at=atomicAdd(edge_count,1u);
                    if(at>=edge_capacity){atomicOr(errors,32u);return;}
                    edges[at]=uvec4(i,j,weight,0u);
                }
            }
        }
    }
    if(nodes[i].terminal!=0u)atomicAdd(reserved,1u);
}
void main() {
    uint i=gl_GlobalInvocationID.x;
    if(phase==0u){if(i<root_count)enumerate(i);}
    else if(phase==1u && i==0u && errors==0u) {
        uint sum=0u;
        for(uint root=0u;root<root_count;++root) {
            uint n=roots[root].weight.w;
            if(n>node_capacity || sum>node_capacity-n){atomicMax(reserved,sum+n);atomicOr(errors,8u);return;}
            roots[root].peer.w=sum;sum+=n;
        }
        node_count=sum;
    } else if(phase==2u){if(errors==0u && i<root_count)enumerate(i);}
    else if(phase==3u && errors==0u && i<node_count && i<node_capacity)contacts(i);
}
