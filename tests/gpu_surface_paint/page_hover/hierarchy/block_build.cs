#version 430
// One bounded block per invocation. No global leaf-to-region table.
layout(local_size_x=1) in;
struct Node { uint parent, degree, offset, cursor, terminal, alive, packed, pad; };
layout(std430,binding=0) buffer Nodes { Node nodes[]; };
layout(std430,binding=1) buffer Edges { uvec4 edges[]; };
layout(std430,binding=2) buffer Adjacency { uvec2 adjacent[]; };
layout(std430,binding=3) buffer Queue { uint queue[]; };
layout(std430,binding=4) buffer Links { uvec4 links[]; };
layout(std430,binding=5) buffer Status { uint kept_count, link_count, errors, forest_count;
#ifdef SOURCE_GRAPH
uint source_nodes,source_edges,pad0,pad1;
#endif
};
#ifdef SOURCE_GRAPH
uint node_count,edge_count;
#else
uniform uint node_count, edge_count;
#endif
const uint BAD=0xffffffffu;
bool worse(uvec4 a,uvec4 b) {
    return a.z<b.z || (a.z==b.z && (a.x>b.x || (a.x==b.x && a.y>b.y)));
}
void sift(uint root,uint count) {
    for(uint guard=0u;guard<32u;++guard) {
        uint child=root*2u+1u;if(child>=count)break;
        if(child+1u<count && worse(edges[child+1u],edges[child]))++child;
        if(!worse(edges[child],edges[root]))break;
        uvec4 tmp=edges[root];edges[root]=edges[child];edges[child]=tmp;root=child;
    }
}
uint find(uint i) {
    for(uint step=0u;step<node_count && nodes[i].parent!=i;++step) {
        nodes[i].parent=nodes[nodes[i].parent].parent;i=nodes[i].parent;
    }
    if(nodes[i].parent!=i)errors|=2u;return i;
}
void main() {
#ifdef SOURCE_GRAPH
    node_count=kept_count;edge_count=link_count;source_nodes=node_count;source_edges=edge_count;pad1=forest_count;
    if(errors!=0u){errors|=0x10000u;return;}
#endif
    kept_count=0u;link_count=0u;errors=0u;forest_count=0u;
    if(node_count==0u || node_count>32768u || edge_count>98304u){errors=4u;return;}
    for(uint i=0u;i<node_count;++i) {
        nodes[i].parent=i;nodes[i].degree=0u;nodes[i].cursor=0u;
        nodes[i].alive=1u;nodes[i].packed=BAD;
    }
    for(uint i=0u;i<edge_count;++i) {
        uvec4 e=edges[i];float w=uintBitsToFloat(e.z);
        if(e.x>=node_count || e.y>=node_count || isnan(w)||isinf(w)||w<0.||w>1.){errors=8u;return;}
        // IEEE -0 compares equal to +0, but its unsigned bits sort above +1.
        if(w==0.)edges[i].z=0u;
        if(e.x>e.y)edges[i].xy=e.yx;
    }
    for(uint i=edge_count/2u;i>0u;--i)sift(i-1u,edge_count);
    for(uint end=edge_count;end>1u;--end) {
        uvec4 tmp=edges[0];edges[0]=edges[end-1u];edges[end-1u]=tmp;sift(0u,end-1u);
    }
    for(uint i=0u;i<edge_count;++i) {
        uvec4 e=edges[i];uint a=find(e.x),b=find(e.y);
        if(a!=b){nodes[b].parent=a;edges[forest_count++]=e;++nodes[e.x].degree;++nodes[e.y].degree;}
    }
    uint offset=0u;
    for(uint i=0u;i<node_count;++i){nodes[i].offset=offset;offset+=nodes[i].degree;}
    if(offset>node_count*2u){errors|=16u;return;}
    for(uint i=0u;i<forest_count;++i) {
        uvec4 e=edges[i];
        adjacent[nodes[e.x].offset+nodes[e.x].cursor++]=e.yz;
        adjacent[nodes[e.y].offset+nodes[e.y].cursor++]=e.xz;
    }
    uint head=0u,tail=0u;
    for(uint i=0u;i<node_count;++i)if(nodes[i].terminal==0u && nodes[i].degree<=1u)queue[tail++]=i;
    while(head<tail) {
        uint i=queue[head++];nodes[i].alive=0u;
        for(uint k=0u;k<nodes[i].cursor;++k) {
            uint j=adjacent[nodes[i].offset+k].x;
            if(nodes[j].alive!=0u) {
                --nodes[j].degree;
                if(nodes[j].terminal==0u && nodes[j].degree==1u) {
                    if(tail>=node_count){errors|=32u;return;}queue[tail++]=j;
                }
            }
        }
    }
    for(uint i=0u;i<node_count;++i)
        if(nodes[i].alive!=0u && (nodes[i].terminal!=0u || nodes[i].degree!=2u))nodes[i].packed=kept_count++;
    for(uint i=0u;i<node_count;++i)if(nodes[i].packed!=BAD) {
        for(uint k=0u;k<nodes[i].cursor;++k) {
            uvec2 edge=adjacent[nodes[i].offset+k];uint j=edge.x,previous=i,weight=edge.y;
            if(nodes[j].alive==0u)continue;
            for(uint step=0u;nodes[j].packed==BAD && step<node_count;++step) {
                uint next=BAD;
                for(uint t=0u;t<nodes[j].cursor;++t) {
                    uvec2 candidate=adjacent[nodes[j].offset+t];
                    if(candidate.x!=previous && nodes[candidate.x].alive!=0u){next=candidate.x;weight=min(weight,candidate.y);break;}
                }
                if(next==BAD){errors|=64u;return;}previous=j;j=next;
            }
            if(nodes[j].packed==BAD){errors|=128u;return;}
            if(i<j){if(link_count>=node_count){errors|=256u;return;}links[link_count++]=uvec4(i,j,weight,0u);}
        }
    }
}
