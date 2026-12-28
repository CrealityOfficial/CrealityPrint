#version 430
// Compact source-range descriptor, canonical keys/flags and threshold links.
layout(local_size_x=64) in;
struct Node {uint parent,degree,offset,cursor,terminal,alive,packed,state;};
layout(std430,binding=0) readonly buffer Nodes {Node nodes[];};
layout(std430,binding=2) writeonly buffer Packed {uint words[];};
layout(std430,binding=4) readonly buffer Links {uvec4 links[];};
layout(std430,binding=5) buffer Status {uint kept_count,link_count,errors,forest_count,source_nodes,source_edges,pad0,pad1;};
layout(std430,binding=6) readonly buffer Keys {uvec4 keys[];};
uniform uint root_begin,root_count;
void main() {
    if(errors!=0u)return;
    uint i=gl_GlobalInvocationID.x;
    if(i==0u){uint size=6u+kept_count*5u+link_count*3u;words[0]=1u;words[1]=root_begin;words[2]=root_count;words[3]=kept_count;words[4]=link_count;words[5]=size;pad0=size*4u;}
    if(i<source_nodes && nodes[i].packed!=0xffffffffu) {
        uint offset=6u+nodes[i].packed*5u;uvec4 key=keys[i];
        words[offset]=key.x;words[offset+1u]=key.y;words[offset+2u]=key.z;words[offset+3u]=key.w;
        words[offset+4u]=(nodes[i].state<<1u)|(nodes[i].terminal!=0u?1u:0u);
    }
    if(i<link_count) {
        uint offset=6u+kept_count*5u+i*3u;uvec4 link=links[i];
        words[offset]=nodes[link.x].packed;words[offset+1u]=nodes[link.y].packed;words[offset+2u]=link.z;
    }
}
