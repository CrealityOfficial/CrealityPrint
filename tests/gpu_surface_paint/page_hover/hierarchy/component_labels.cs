#version 430
// Bounded serial correctness primitive. Fine graph must precede forest pruning.
layout(local_size_x=1) in;
struct Node {uint parent,degree,offset,cursor,terminal,alive,packed,state;};
layout(std430,binding=0) readonly buffer Nodes {Node nodes[];};
layout(std430,binding=1) readonly buffer Edges {uvec4 edges[];};
layout(std430,binding=2) readonly buffer Seeds {uvec4 seeds[];};
layout(std430,binding=3) buffer Parents {uint parents[];};
layout(std430,binding=4) buffer LocalControl {uint control[];};
layout(std430,binding=5) readonly buffer SourceStatus {uint source_status[];};
layout(std430,binding=6) readonly buffer Keys {uvec4 keys[];};
uniform uint node_count,edge_count,seed_count,material,mode;
uniform uint clip_active,source_clip_tag,request_clip_tag,source_identity,request_source_identity;
const uint BAD=0xffffffffu;
uint digit(uvec4 a,uint k){return k<16u?(a.y>>(2u*k))&3u:(a.z>>(2u*(k-16u)))&3u;}
bool before(uvec4 a,uvec4 b){
    if(a.x!=b.x)return a.x<b.x;
    for(uint k=0u;k<min(a.w,b.w);++k){uint x=digit(a,k),y=digit(b,k);if(x!=y)return x>y;}
    return a.w<b.w;
}
bool valid_key(uvec4 a){
    if(a.w>31u)return false;
    for(uint k=a.w;k<32u;++k)if(digit(a,k)!=0u)return false;
    return true;
}
uint root(uint i){while(parents[i]!=i){parents[i]=parents[parents[i]];i=parents[i];}return i;}
void main(){
    if(control.length()<8)return;
    control[0]=0u;control[1]=0u;control[2]=node_count;control[3]=edge_count;
    control[4]=seed_count;control[5]=0u;control[6]=0u;control[7]=0u;
    if(node_count>32768u||edge_count>98304u||seed_count>65536u){control[1]=64u;return;}
    if(source_identity!=request_source_identity||source_clip_tag!=request_clip_tag){control[1]=2u;return;}
    if(mode!=0u||clip_active!=0u||source_clip_tag!=0u){control[1]=1u;return;}
    if(material>64u||node_count>uint(nodes.length())||node_count>uint(keys.length())||
       node_count>uint(parents.length())||edge_count>uint(edges.length())||seed_count>uint(seeds.length())||
       8u+seed_count+node_count>uint(control.length())||source_status.length()<4){control[1]=32u;return;}
    if(source_status[0]!=node_count||source_status[1]!=edge_count||source_status[2]!=0u){control[1]=32u;return;}
    for(uint i=0u;i<node_count;++i){
        if(nodes[i].state>64u||nodes[i].terminal>1u||!valid_key(keys[i])){control[1]=32u;return;}
        if(i>0u&&!before(keys[i-1u],keys[i])){control[1]=32u;return;}
        if(i>0u&&keys[i-1u].x==keys[i].x&&keys[i-1u].w<keys[i].w){
            bool prefix=true;for(uint k=0u;k<keys[i-1u].w;++k)if(digit(keys[i-1u],k)!=digit(keys[i],k))prefix=false;
            if(prefix){control[1]=32u;return;}
        }
        parents[i]=nodes[i].state==material?i:BAD;control[8u+seed_count+i]=0u;
        if(nodes[i].state==material&&nodes[i].terminal!=0u)++control[5];
    }
    for(uint i=0u;i<edge_count;++i){
        uvec4 e=edges[i];float w=uintBitsToFloat(e.z);
        if(e.x>=node_count||e.y>=node_count||isnan(w)||isinf(w)||w<0.||w>1.){control[1]=32u;return;}
        if(parents[e.x]==BAD||parents[e.y]==BAD)continue;
        uint a=root(e.x),b=root(e.y);if(a!=b)parents[max(a,b)]=min(a,b);
    }
    for(uint i=0u;i<node_count;++i)if(parents[i]!=BAD)parents[i]=root(i);
    for(uint s=0u;s<seed_count;++s){
        uint lo=0u,hi=node_count;
        while(lo<hi){uint mid=lo+(hi-lo)/2u;if(before(keys[mid],seeds[s]))lo=mid+1u;else hi=mid;}
        if(lo==node_count||any(notEqual(keys[lo],seeds[s]))){control[1]=4u;return;}
        if(parents[lo]==BAD){control[1]=8u;return;}control[8u+s]=parents[lo];
    }
    memoryBarrierBuffer();control[0]=1u;
}
