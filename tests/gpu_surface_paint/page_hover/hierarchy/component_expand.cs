#version 430
// Bounded serial local correctness primitive, not an interactive/full query.
// Borrow the fine source graph BEFORE block_build.cs prunes/sorts it.
layout(local_size_x=1) in;
struct Node {uint parent,degree,offset,cursor,terminal,alive,packed,state;};
layout(std430,binding=0) readonly buffer Nodes {Node nodes[];};
layout(std430,binding=1) readonly buffer Edges {uvec4 edges[];};
layout(std430,binding=2) writeonly buffer Membership {uvec2 result[];};
layout(std430,binding=3) buffer Parents {uint parents[];};
layout(std430,binding=5) buffer Status {
    uint complete,errors,selected_count,port_count,source_nodes,source_edges,seed_index,work_count;
};
layout(std430,binding=6) readonly buffer Keys {uvec4 keys[];};
uniform uint node_count,edge_count,material,threshold_bits,selected_capacity,port_capacity;
uniform uint seed_root,seed_lo,seed_hi,seed_depth,clip_active,source_clip_tag,request_clip_tag;
const uint BAD=0xffffffffu;

uint find_root(uint i) {
    for(uint step=0u;step<node_count;++step) {
        ++work_count;
        if(parents[i]==i)return i;
        parents[i]=parents[parents[i]];i=parents[i];
    }
    errors=64u;return BAD;
}

void main() {
    // Status is private to this attempt. Result is untouched on every rejection.
    complete=0u;errors=0u;selected_count=0u;port_count=0u;
    source_nodes=node_count;source_edges=edge_count;seed_index=BAD;work_count=0u;
    if(node_count>32768u || edge_count>98304u){errors=64u;return;}
    if(source_clip_tag!=request_clip_tag){errors=2u;return;}
    if(clip_active!=0u || source_clip_tag!=0u){errors=1u;return;}
    float threshold=uintBitsToFloat(threshold_bits);
    if(isnan(threshold)||isinf(threshold)||material>64u ||
       node_count>uint(nodes.length()) || node_count>uint(keys.length()) ||
       node_count>uint(result.length()) || node_count>uint(parents.length()) ||
       edge_count>uint(edges.length())){errors=32u;return;}
    uvec4 seed=uvec4(seed_root,seed_lo,seed_hi,seed_depth);
    for(uint i=0u;i<node_count;++i) {
        if(nodes[i].state>64u || nodes[i].terminal>1u || keys[i].w>31u){errors=32u;return;}
        parents[i]=i;
        if(all(equal(keys[i],seed))) {
            if(seed_index!=BAD){errors=32u;return;}
            seed_index=i;
        }
    }
    if(seed_index==BAD){errors=4u;return;}
    if(nodes[seed_index].state!=material){errors=8u;return;}
    for(uint i=0u;i<edge_count;++i) {
        uvec4 edge=edges[i];float weight=uintBitsToFloat(edge.z);++work_count;
        if(edge.x>=node_count || edge.y>=node_count || isnan(weight)||isinf(weight)||weight<0.||weight>1.){
            errors=32u;return;
        }
        if(nodes[edge.x].state!=material || nodes[edge.y].state!=material || weight<threshold)continue;
        uint a=find_root(edge.x),b=find_root(edge.y);if(errors!=0u)return;
        if(a!=b)parents[max(a,b)]=min(a,b);
    }
    uint origin=find_root(seed_index);if(errors!=0u)return;
    for(uint i=0u;i<node_count;++i) {
        uint root=find_root(i);if(errors!=0u)return;
        // Flatten now so final output publication has no fallible work.
        parents[i]=root;
        if(root==origin){++selected_count;if(nodes[i].terminal!=0u)++port_count;}
    }
    if(selected_count>selected_capacity || port_count>port_capacity){errors=16u;return;}
    for(uint i=0u;i<node_count;++i) {
        uint selected=parents[i]==origin?1u:0u;
        result[i]=uvec2(selected,selected!=0u?nodes[i].terminal:0u);
    }
    memoryBarrierBuffer();complete=1u;
}
