#version 430
// Physical contacts only. The request controller publishes only after global errors==0.
layout(local_size_x=64) in;
struct Node {uint parent,degree,offset,cursor,terminal,alive,packed,state;};
struct Topology {uvec4 peer;uvec4 weight;};
layout(std430,binding=0) readonly buffer Nodes {Node nodes[];};
layout(std430,binding=1) buffer GlobalArena {uint arena[];};
layout(std430,binding=3) readonly buffer Parents {uint parents[];};
layout(std430,binding=4) readonly buffer LocalControls {uint local_control[];};
layout(std430,binding=5) readonly buffer SourceStatus {uint graph_source_status[];};
layout(std430,binding=6) readonly buffer Keys {uvec4 keys[];};
layout(std430,binding=7) readonly buffer Roots {Topology roots[];};
uniform usamplerBuffer labels,mixed_roots,group_head,group_tail,canonical;
uniform uint mixed_count,group_count,split_words,root_begin,root_count;
uniform uint node_count,seed_count,material,clip_active,request_mode,work_capacity;
uniform uint frontier_word_offset,frontier_capacity,boundary_word_offset,boundary_capacity;
const uint BAD=0xffffffffu;
const double D=2147483648.0;
const uint SOURCE_ERROR=0x10000u,WORK_ERROR=0x20000u,TOPOLOGY_ERROR=0x40000u;
const uint CAPACITY_ERROR=0x80000u,REQUEST_ERROR=0x100000u,GRAPH_ERROR=0x200000u;
struct Tri {dvec2 a,b,c;};
// SHARED_BLOCK_SOURCE_HELPERS

void fault(uint error){atomicOr(arena[1],error);}
bool range_ok(uint offset,uint count,uint stride) {
    uint size=uint(arena.length());
    return offset>=32u && offset<=size && count<=(size-offset)/stride;
}
uint checked_token(uint root) {
    if(root>=uint(textureSize(labels))){fault(SOURCE_ERROR);return BAD;}
    uint value=token(root);
    if(value==BAD){fault(SOURCE_ERROR);return BAD;}
    return value;
}
uint resolve(uint value) {
    if(value<=64u)return value;
    uint group=value&0x7fffffffu;
    if((value&0x80000000u)==0u || group>=group_count){fault(SOURCE_ERROR);return BAD;}
    uint result=texelFetch(canonical,int(group)).r;
    // A nonuniform canonical group keeps its original identity.
    if(result>64u && result!=value){fault(SOURCE_ERROR);return BAD;}
    return result;
}
bool valid_key(uvec4 key) {
    if(key.w>31u)return false;
    if(key.w<16u)return key.z==0u && (key.y>>(key.w*2u))==0u;
    if(key.w==16u)return key.z==0u;
    return (key.z>>((key.w-16u)*2u))==0u;
}
bool source_cell(uvec4 key,uint state) {
    uint value=checked_token(key.x);
    for(uint k=0u;k<=key.w;++k) {
        value=resolve(value);if(value==BAD)return false;
        if(k==key.w) {
            if(value!=state){fault(SOURCE_ERROR);return false;}
            return true;
        }
        if(value<=64u){fault(SOURCE_ERROR);return false;}
        uint c=k<16u?(key.y>>(2u*k))&3u:(key.z>>(2u*(k-16u)))&3u;
        value=child_token(value&0x7fffffffu,c);
    }
    return false;
}
bool frontier(uvec4 key) {
    uint at=atomicAdd(arena[2],1u);
    if(at>=frontier_capacity){fault(CAPACITY_ERROR);return false;}
    uint offset=frontier_word_offset+at*4u;
    for(uint k=0u;k<4u;++k)arena[offset+k]=key[k];
    return true;
}
bool boundary(uvec4 key,uint edge,double lo,double hi,uint other_root) {
    uint at=atomicAdd(arena[3],1u);
    if(at>=boundary_capacity){fault(CAPACITY_ERROR);return false;}
    uint offset=boundary_word_offset+at*8u;
    for(uint k=0u;k<4u;++k)arena[offset+k]=key[k];
    arena[offset+4u]=edge;arena[offset+5u]=uint(lo);
    arena[offset+6u]=uint(hi);arena[offset+7u]=other_root;
    return true;
}
void physical_contacts(uint i) {
    uvec4 key=keys[i];Tri t=triangle(key);uint local=key.x-root_begin;
    for(uint edge=0u;edge<3u;++edge) {
        dvec2 a=corner(t,edge),b=corner(t,(edge+1u)%3u);
        uint axis=axis_of(a,b);double line=coord(a,axis);
        double interior=coord(corner(t,(edge+2u)%3u),axis)-line;
        int re=root_edge(a,b);uint target=key.x;bool mapped=re>=0;
        if(mapped) {
            uint peer=roots[local].peer[uint(re)];
            if(peer==BAD)continue; // Open source edge has no material contact.
            target=peer>>3u;uint target_edge=peer&3u;bool reversed=(peer&4u)!=0u;
            if(target_edge>=3u || target==key.x){fault(TOPOLOGY_ERROR);return;}
            double x=parameter(uint(re),a),y=parameter(uint(re),b);
            a=edge_point(target_edge,reversed?D-x:x);b=edge_point(target_edge,reversed?D-y:y);
            axis=axis_of(a,b);line=coord(a,axis);
        }
        double first=along(a,axis),last=along(b,axis),lo=min(first,last),hi=max(first,last);
        uvec4 stack[94];uint tokens[94];int top=0;uint visited=0u;double covered=0.;
        stack[0]=uvec4(target,0u,0u,0u);tokens[0]=checked_token(target);
        if(tokens[0]==BAD)return;
        while(top>=0) {
            if(++visited>work_capacity){fault(WORK_ERROR);return;}
            uvec4 other_key=stack[top];uint value=tokens[top--];Tri other=triangle(other_key);
            dvec3 d=dvec3(coord(other.a,axis),coord(other.b,axis),coord(other.c,axis));
            double low=min(d.x,min(d.y,d.z)),high=max(d.x,max(d.y,d.z));
            if(line<low || line>high)continue;
            if(!mapped && ((interior>0.&&low>=line)||(interior<0.&&high<=line)))continue;
            dvec3 s=dvec3(along(other.a,axis),along(other.b,axis),along(other.c,axis));
            if(max(s.x,max(s.y,s.z))<=lo || min(s.x,min(s.y,s.z))>=hi)continue;
            value=resolve(value);if(value==BAD)return;
            if(value>64u) {
                uint group=value&0x7fffffffu;
                if(other_key.w>=31u){fault(WORK_ERROR);return;}
                for(uint c=0u;c<4u;++c) {
                    if(top+1>=94){fault(WORK_ERROR);return;}
                    ++top;stack[top]=uvec4(target,append(other_key.yz,other_key.w,c),other_key.w+1u);
                    tokens[top]=child_token(group,c);
                }
                continue;
            }
            for(uint e=0u;e<3u;++e) {
                dvec2 x=corner(other,e),y=corner(other,(e+1u)%3u);
                if(coord(x,axis)!=line || coord(y,axis)!=line)continue;
                double l=max(lo,min(along(x,axis),along(y,axis))),h=min(hi,max(along(x,axis),along(y,axis)));
                if(h<=l)continue;
                covered+=h-l;
                if(value==material) {
                    if(target<root_begin || target-root_begin>=root_count)
                        if(!frontier(other_key))return;
                } else {
                    // Mapping and reversal are affine; recover selected-cell edge units directly.
                    double p=(l-first)/(last-first)*D,q=(h-first)/(last-first)*D;
                    if(!boundary(key,edge,min(p,q),max(p,q),target))return;
                }
            }
        }
        if(covered!=hi-lo){fault(TOPOLOGY_ERROR);return;}
    }
}
void main() {
    uint i=gl_GlobalInvocationID.x;
    if(uint(arena.length())<32u)return; // Host must always supply the fixed header.
    if(arena[1]!=0u)return;
    if(clip_active!=0u || request_mode!=0u || material!=4u){fault(REQUEST_ERROR);return;}
    if(node_count>32768u || work_capacity>200000u || seed_count>32768u){fault(WORK_ERROR);return;}
    if(uint(graph_source_status.length())<4u || graph_source_status[2]!=0u){fault(SOURCE_ERROR);return;}
    if(uint(local_control.length())<8u || local_control[0]==0u || local_control[1]!=0u ||
       graph_source_status[0]!=node_count || local_control[2]!=node_count ||
       local_control[4]!=seed_count || node_count>uint(nodes.length()) ||
       node_count>uint(keys.length()) || node_count>uint(parents.length()) ||
       8u+seed_count+node_count>uint(local_control.length()) ||
       root_count>uint(roots.length()) || root_begin>uint(textureSize(labels)) ||
       root_count>uint(textureSize(labels))-root_begin){fault(GRAPH_ERROR);return;}
    if(mixed_count>uint(textureSize(mixed_roots)) || group_count>uint(textureSize(canonical)) ||
       group_count>0x3fffffffu || split_words>group_count*4u ||
       split_words>uint(textureSize(group_head)) ||
       group_count*4u-split_words>uint(textureSize(group_tail))){fault(SOURCE_ERROR);return;}
    if(!range_ok(frontier_word_offset,frontier_capacity,4u) ||
       !range_ok(boundary_word_offset,boundary_capacity,8u) ||
       frontier_capacity>65536u || boundary_capacity>131072u) {fault(CAPACITY_ERROR);return;}
    if(frontier_capacity!=0u && boundary_capacity!=0u &&
       frontier_word_offset<boundary_word_offset+boundary_capacity*8u &&
       boundary_word_offset<frontier_word_offset+frontier_capacity*4u){fault(CAPACITY_ERROR);return;}
    if(i>=node_count)return;
    uint group=parents[i];
    if(group==BAD && nodes[i].state!=material)return;
    if(group>=node_count){fault(GRAPH_ERROR);return;}
    if(local_control[8u+seed_count+group]==0u)return;
    uvec4 key=keys[i];
    if(!valid_key(key) || key.x<root_begin || key.x-root_begin>=root_count || nodes[i].state!=material){
        fault(GRAPH_ERROR);return;
    }
    if(!source_cell(key,material))return;
    physical_contacts(i);
}
