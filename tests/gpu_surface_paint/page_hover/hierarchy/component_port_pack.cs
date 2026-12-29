#version 430
// Stable GPU prefix scan over the source builder's deterministic canonical order.
// Serial correctness primitive; cache storage contains only header and compact rows.
layout(local_size_x=1) in;
struct Node {uint parent,degree,offset,cursor,terminal,alive,packed,state;};
layout(std430,binding=0) readonly buffer Nodes {Node nodes[];};
layout(std430,binding=3) readonly buffer Parents {uint parents[];};
layout(std430,binding=4) buffer LocalControl {uint control[];};
layout(std430,binding=6) readonly buffer Keys {uvec4 keys[];};
layout(std430,binding=7) buffer PortCache {uint cache[];};
uniform uint node_count,range_begin,range_count,material,mode,clip_active,source_identity,request_source_identity,port_capacity;
const uint BAD=0xffffffffu;
void main(){
    if(cache.length()<8||control.length()<8)return;
    cache[0]=0u;
    if(control[0]==0u||control[1]!=0u)return;
    if(mode!=0u||clip_active!=0u||source_identity!=request_source_identity){control[0]=0u;control[1]|=2u;return;}
    if(node_count>32768u||node_count>uint(nodes.length())||node_count>uint(keys.length())||
       node_count>uint(parents.length())||control[2]!=node_count||material>64u){control[0]=0u;control[1]|=32u;return;}
    uint count=0u;
    for(uint i=0u;i<node_count;++i){
        if(keys[i].x<range_begin||keys[i].x-range_begin>=range_count){control[0]=0u;control[1]|=32u;return;}
        if(nodes[i].terminal!=0u&&parents[i]!=BAD)++count;
    }
    if(count>port_capacity||count>(uint(cache.length())-8u)/5u){control[0]=0u;control[1]|=16u;return;}
    // Exclusive prefix rank increments only for a material-qualified terminal.
    uint rank=0u;
    for(uint i=0u;i<node_count;++i)if(nodes[i].terminal!=0u&&parents[i]!=BAD){
        uint at=8u+5u*rank++;uvec4 k=keys[i];
        cache[at]=k.x;cache[at+1u]=k.y;cache[at+2u]=k.z;cache[at+3u]=k.w;cache[at+4u]=parents[i];
    }
    cache[1]=range_begin;cache[2]=range_count;cache[3]=node_count;cache[4]=rank;
    cache[5]=material;cache[6]=mode;cache[7]=source_identity;control[5]=rank;
    memoryBarrierBuffer();cache[0]=2u;
}
