#version 430
// One new, range-bound cache slice. Only phase 2 can publish complete=1.
layout(local_size_x=64) in;
struct Node {uint parent,degree,offset,cursor,terminal,alive,packed,state;};
struct Topology {uvec4 peer;uvec4 weight;};
layout(std430,binding=0) readonly buffer FineNodes {Node nodes[];};
layout(std430,binding=1) buffer Census {uint arena[];};
layout(std430,binding=2) buffer CacheSlice {uint cache[];};
layout(std430,binding=3) readonly buffer Parents {uint parents[];};
layout(std430,binding=4) readonly buffer LocalControl {uint local_control[];};
layout(std430,binding=5) readonly buffer SourceStatus {uint graph_source_status[];};
layout(std430,binding=6) readonly buffer Keys {uvec4 keys[];};
layout(std430,binding=7) readonly buffer Roots {Topology roots[];};
uniform usamplerBuffer labels,mixed_roots,group_head,group_tail,canonical;
uniform uint mixed_count,group_count,split_words,root_begin,root_count;
uniform uint phase,node_count,seed_count,material,clip_active,request_mode,work_capacity;
uniform uint source_identity,request_source_identity,source_clip_tag,request_clip_tag;
const uint BAD=0xffffffffu;
const double D=2147483648.0;
const uint SOURCE_ERROR=0x10000u,WORK_ERROR=0x20000u,TOPOLOGY_ERROR=0x40000u;
const uint CAPACITY_ERROR=0x80000u,REQUEST_ERROR=0x100000u,GRAPH_ERROR=0x200000u;
struct Tri {dvec2 a,b,c;};
// SHARED_BLOCK_SOURCE_HELPERS
void fault(uint error) {
    if(uint(arena.length())>8u)atomicOr(arena[8],error);
    if(uint(cache.length())>18u)atomicOr(cache[18],error);
}
// SHARED_CONTACT_VALIDATION
uint pack_group;
bool frontier(uvec4 key) {
    uint at=atomicAdd(arena[6],1u);
    if(at>=cache[6]){fault(CAPACITY_ERROR);return false;}
    uint offset=cache[14]+at*5u;
    for(uint k=0u;k<4u;++k)cache[offset+k]=key[k];
    cache[offset+4u]=pack_group;
    atomicAdd(arena[32u+pack_group*4u+1u],1u);
    return true;
}
bool boundary(uvec4 key,uint edge,double lo,double hi,uint other_root) {
    uint at=atomicAdd(arena[7],1u);
    if(at>=cache[7]){fault(CAPACITY_ERROR);return false;}
    uint offset=cache[15]+at*9u;
    for(uint k=0u;k<4u;++k)cache[offset+k]=key[k];
    cache[offset+4u]=edge;cache[offset+5u]=uint(lo);cache[offset+6u]=uint(hi);
    cache[offset+7u]=other_root;cache[offset+8u]=pack_group;
    atomicAdd(arena[32u+pack_group*4u+2u],1u);
    return true;
}
// SHARED_PHYSICAL_CONTACTS
bool input_valid() {
    if(clip_active!=0u || request_mode!=0u || material!=4u || source_clip_tag!=0u){fault(REQUEST_ERROR);return false;}
    if(source_identity!=request_source_identity || source_clip_tag!=request_clip_tag){fault(SOURCE_ERROR);return false;}
    if(node_count>32768u || work_capacity>200000u || seed_count>32768u){fault(WORK_ERROR);return false;}
    if(uint(arena.length())<32u+node_count*4u || uint(cache.length())<24u){fault(CAPACITY_ERROR);return false;}
    if(uint(graph_source_status.length())<4u || graph_source_status[2]!=0u){fault(SOURCE_ERROR);return false;}
    if(uint(local_control.length())<8u || local_control[0]==0u || local_control[1]!=0u ||
       graph_source_status[0]!=node_count || local_control[2]!=node_count ||
       graph_source_status[1]!=local_control[3] || local_control[4]!=seed_count ||
       node_count>uint(nodes.length()) || node_count>uint(keys.length()) || node_count>uint(parents.length()) ||
       8u+seed_count+node_count>uint(local_control.length()) || root_count>uint(roots.length()) ||
       root_begin>uint(textureSize(labels)) || root_count>uint(textureSize(labels))-root_begin){fault(GRAPH_ERROR);return false;}
    if(mixed_count>uint(textureSize(mixed_roots)) || group_count>uint(textureSize(canonical)) ||
       group_count>0x3fffffffu || split_words>group_count*4u ||
       split_words>uint(textureSize(group_head)) ||
       group_count*4u-split_words>uint(textureSize(group_tail))){fault(SOURCE_ERROR);return false;}
    return true;
}
bool node_valid(uint i) {
    uint group=parents[i];
    if(group>=node_count || group>i){fault(GRAPH_ERROR);return false;}
    if(parents[group]!=group || nodes[group].state!=material || nodes[i].terminal>1u){fault(GRAPH_ERROR);return false;}
    uvec4 key=keys[i];
    if(!valid_key(key) || key.x<root_begin || key.x-root_begin>=root_count){fault(GRAPH_ERROR);return false;}
    return source_cell(key,material);
}
bool layout_valid() {
    uint g=arena[4],m=arena[0],f=arena[2],b=arena[3];
    if(g>m || m>node_count || f>1048576u || b>1048576u ||
       ((g==0u)!=(m==0u)) || (m==0u && (f!=0u || b!=0u))){fault(GRAPH_ERROR);return false;}
    // Limits above bound every arithmetic result below 2^24 words.
    uint member=24u+g*4u,front=member+m*5u,bound=front+f*5u,total=bound+b*9u;
    if(total>uint(cache.length())){fault(CAPACITY_ERROR);return false;}
    if(phase!=0u && (cache[0]!=3u || cache[1]!=root_begin || cache[2]!=root_count ||
       cache[3]!=node_count || cache[4]!=g || cache[5]!=m || cache[6]!=f || cache[7]!=b ||
       cache[8]!=4u || cache[9]!=0u || cache[10]!=source_identity || cache[11]!=0u ||
       cache[12]!=24u || cache[13]!=member || cache[14]!=front || cache[15]!=bound ||
       cache[16]!=total || cache[17]!=0u || cache[19]!=24u)){fault(GRAPH_ERROR);return false;}
    return true;
}
void initialize() {
    if(uint(cache.length())>17u)cache[17]=0u;
    if(uint(cache.length())>18u)cache[18]=0u;
    if(uint(arena.length())<32u){fault(CAPACITY_ERROR);return;}
    arena[6]=0u;arena[7]=0u;arena[8]=0u;arena[9]=0u;arena[11]=0u;
    if(!input_valid())return;
    if(arena[1]!=0u){fault(arena[1]);return;}
    if(!layout_valid())return;
    uint g=arena[4],m=arena[0],f=arena[2],b=arena[3];
    for(uint k=0u;k<24u;++k)cache[k]=0u;
    cache[0]=3u;cache[1]=root_begin;cache[2]=root_count;cache[3]=node_count;
    cache[4]=g;cache[5]=m;cache[6]=f;cache[7]=b;cache[8]=4u;cache[10]=source_identity;
    cache[12]=24u;cache[13]=24u+4u*g;cache[14]=cache[13]+5u*m;
    cache[15]=cache[14]+5u*f;cache[16]=cache[15]+9u*b;cache[19]=24u;
    uint gi=0u,sum_m=0u,sum_f=0u,sum_b=0u;
    for(uint gid=0u;gid<node_count;++gid) {
        uint at=32u+gid*4u,n=arena[at];
        if(n==0u) {
            if(arena[at+1u]!=0u || arena[at+2u]!=0u || arena[at+3u]!=0u){fault(GRAPH_ERROR);return;}
            continue;
        }
        if(gi>=g || parents[gid]!=gid || n>m-sum_m || arena[at+1u]>f-sum_f ||
           arena[at+2u]>b-sum_b || arena[at+3u]>n){fault(GRAPH_ERROR);return;}
        uint target=24u+gi*4u;
        cache[target]=gid;cache[target+1u]=n;cache[target+2u]=arena[at+1u];cache[target+3u]=arena[at+2u];
        sum_m+=n;sum_f+=arena[at+1u];sum_b+=arena[at+2u];
        arena[at]=0u;arena[at+1u]=0u;arena[at+2u]=0u;arena[at+3u]=gi++;
    }
    if(gi!=g || sum_m!=m || sum_f!=f || sum_b!=b){fault(GRAPH_ERROR);return;}
    uint written=0u;
    for(uint i=0u;i<node_count;++i) {
        if(nodes[i].state!=material) {
            if(parents[i]!=BAD){fault(GRAPH_ERROR);return;}
            continue;
        }
        if(!node_valid(i))return;
        uint gid=parents[i],slot=arena[32u+gid*4u+3u];
        if(slot>=g || cache[24u+slot*4u]!=gid || written>=m){fault(GRAPH_ERROR);return;}
        uint offset=cache[13]+written++*5u;
        for(uint k=0u;k<4u;++k)cache[offset+k]=keys[i][k];
        cache[offset+4u]=gid;++arena[32u+gid*4u];
    }
    if(written!=m){fault(GRAPH_ERROR);return;}
    arena[11]=written;arena[9]=1u;
}
void finalize() {
    if(arena[6]!=cache[6] || arena[7]!=cache[7] || arena[11]!=cache[5]){fault(GRAPH_ERROR);return;}
    for(uint k=0u;k<cache[4];++k) {
        uint at=24u+k*4u,gid=cache[at];
        if(gid>=node_count){fault(GRAPH_ERROR);return;}
        uint count=32u+gid*4u;
        if(arena[count]!=cache[at+1u] || arena[count+1u]!=cache[at+2u] ||
           arena[count+2u]!=cache[at+3u] || arena[count+3u]!=k){fault(GRAPH_ERROR);return;}
    }
    if(arena[8]!=0u || cache[18]!=0u)return;
    memoryBarrierBuffer();cache[17]=1u;
}
void main() {
    uint i=gl_GlobalInvocationID.x;
    if(phase==0u){if(i==0u)initialize();return;}
    if(uint(arena.length())<32u || uint(cache.length())<24u)return;
    if(arena[9]!=1u || arena[8]!=0u || cache[18]!=0u)return;
    if(phase==2u && i!=0u)return;
    if(!input_valid() || !layout_valid())return;
    if(phase==2u){if(i==0u)finalize();return;}
    if(phase!=1u){fault(REQUEST_ERROR);return;}
    if(i>=node_count || nodes[i].state!=material)return;
    if(!node_valid(i))return;
    pack_group=parents[i];physical_contacts(i);
}
