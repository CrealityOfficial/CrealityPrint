#version 430
layout(local_size_x=128) in;
layout(std430,binding=0) readonly buffer Jumps { uint jumps[]; };
layout(std430,binding=1) readonly buffer Nodes { uvec4 nodes[]; };
layout(std430,binding=2) readonly buffer Cells { uvec2 cells[]; };
layout(std430,binding=3) readonly buffer Edges { uvec2 edges[]; };
layout(std430,binding=4) buffer Result { uint flags[]; };
uniform uint node_count, cell_count, edge_count, levels, seed_region, phase;
uniform double threshold;
const uint INVALID=0xffffffffu;
void main() {
    uint i=gl_GlobalInvocationID.x;
    if(phase==0u) {
        if(i>=cell_count)return;
        if(cells[i].x==INVALID){flags[i]=0u;return;}
        uint root=seed_region;
        for(uint k=levels;k>0u;--k) {
            uint ancestor=jumps[(k-1u)*node_count+root];
            if(packDouble2x32(nodes[ancestor].zw)>=threshold)root=ancestor;
        }
        flags[i]=uint(cells[i].y>=nodes[root].x && cells[i].y<nodes[root].y);
    } else {
        if(i>=edge_count)return;
        // Match TriangleSelector::append_touching_edges: a missing mesh
        // neighbor is not a selected/unselected fill contour.
        if(edges[i].y==INVALID){flags[cell_count+i]=0u;return;}
        uint a=flags[edges[i].x];
        uint b=flags[edges[i].y];
        flags[cell_count+i]=a^b;
    }
}
