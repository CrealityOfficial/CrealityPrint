#version 430
// Counts only. Host clears all words, then accepts the census only if errors==0.
layout(local_size_x=64) in;
struct Node {uint parent,degree,offset,cursor,terminal,alive,packed,state;};
struct Topology {uvec4 peer;uvec4 weight;};
layout(std430,binding=0) readonly buffer FineNodes {Node nodes[];};
layout(std430,binding=1) buffer Census {uint arena[];};
layout(std430,binding=3) readonly buffer Parents {uint parents[];};
layout(std430,binding=4) readonly buffer LocalControl {uint local_control[];};
layout(std430,binding=5) readonly buffer SourceStatus {uint graph_source_status[];};
layout(std430,binding=6) readonly buffer Keys {uvec4 keys[];};
layout(std430,binding=7) readonly buffer Roots {Topology roots[];};
uniform usamplerBuffer labels,mixed_roots,group_head,group_tail,canonical;
uniform uint mixed_count,group_count,split_words,root_begin,root_count;
uniform uint node_count,seed_count,material,clip_active,request_mode,work_capacity;
uniform uint frontier_capacity,boundary_capacity;
uniform uint source_identity,request_source_identity,source_clip_tag,request_clip_tag;
const uint BAD=0xffffffffu;
const double D=2147483648.0;
const uint SOURCE_ERROR=0x10000u,WORK_ERROR=0x20000u,TOPOLOGY_ERROR=0x40000u;
const uint CAPACITY_ERROR=0x80000u,REQUEST_ERROR=0x100000u,GRAPH_ERROR=0x200000u;
struct Tri {dvec2 a,b,c;};
// SHARED_BLOCK_SOURCE_HELPERS
void fault(uint error){atomicOr(arena[1],error);}
// SHARED_CONTACT_VALIDATION
// Invocation-local root ID: callbacks retain the unmodified contact traversal.
uint census_group;
bool frontier(uvec4 key) {
    uint at=atomicAdd(arena[2],1u);
    if(at>=frontier_capacity){fault(CAPACITY_ERROR);return false;}
    atomicAdd(arena[32u+4u*census_group+1u],1u);
    return true;
}
bool boundary(uvec4 key,uint edge,double lo,double hi,uint other_root) {
    uint at=atomicAdd(arena[3],1u);
    if(at>=boundary_capacity){fault(CAPACITY_ERROR);return false;}
    atomicAdd(arena[32u+4u*census_group+2u],1u);
    return true;
}
// SHARED_PHYSICAL_CONTACTS
void main() {
    uint i=gl_GlobalInvocationID.x;
    if(uint(arena.length())<32u)return;
    if(clip_active!=0u || request_mode!=0u || material!=4u || source_clip_tag!=0u){fault(REQUEST_ERROR);return;}
    if(source_identity!=request_source_identity || source_clip_tag!=request_clip_tag){fault(SOURCE_ERROR);return;}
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
    if(node_count>(uint(arena.length())-32u)/4u ||
       frontier_capacity>1048576u || boundary_capacity>1048576u){fault(CAPACITY_ERROR);return;}
    if(i>=node_count)return;
    uint group=parents[i];
    if(nodes[i].state!=material) {
        if(group!=BAD)fault(GRAPH_ERROR);
        return;
    }
    if(group>=node_count || group>i){fault(GRAPH_ERROR);return;}
    if(parents[group]!=group || nodes[group].state!=material || nodes[i].terminal>1u){fault(GRAPH_ERROR);return;}
    uvec4 key=keys[i];
    if(!valid_key(key) || key.x<root_begin || key.x-root_begin>=root_count){fault(GRAPH_ERROR);return;}
    if(!source_cell(key,material))return;
    census_group=group;
    atomicAdd(arena[0],1u);
    atomicAdd(arena[32u+4u*group],1u);
    if(group==i)atomicAdd(arena[4],1u);
    if(nodes[i].terminal!=0u){atomicAdd(arena[5],1u);atomicAdd(arena[32u+4u*group+3u],1u);}
    physical_contacts(i);
}
