#version 430
// Probe never claims a group: an unvisited match must rebuild/expand fine data.
layout(local_size_x=1) in;
layout(std430,binding=1) readonly buffer GlobalArena {uint arena[];};
layout(std430,binding=2) readonly buffer Seeds {uvec4 seeds[];};
layout(std430,binding=4) buffer LocalControl {uint control[];};
layout(std430,binding=7) readonly buffer PortCache {uint cache[];};
uniform uint seed_count,node_count,range_begin,range_count,material,mode,clip_active;
uniform uint source_identity,request_source_identity,source_clip_tag,request_clip_tag,visited_word_offset,visited_word_count;
const uint BAD=0xffffffffu;
uvec4 key(uint i){uint at=8u+5u*i;return uvec4(cache[at],cache[at+1u],cache[at+2u],cache[at+3u]);}
uint digit(uvec4 a,uint k){return k<16u?(a.y>>(2u*k))&3u:(a.z>>(2u*(k-16u)))&3u;}
bool before(uvec4 a,uvec4 b){
    if(a.x!=b.x)return a.x<b.x;
    for(uint k=0u;k<min(a.w,b.w);++k){uint x=digit(a,k),y=digit(b,k);if(x!=y)return x>y;}
    return a.w<b.w;
}
void main(){
    if(control.length()<8)return;
    control[0]=0u;control[1]=0u;control[2]=node_count;control[3]=0u;control[4]=seed_count;control[5]=0u;
    // Diagnostic seed-row counts; a found unvisited group still requires expansion.
    control[6]=0u;control[7]=0u;
    if(source_identity!=request_source_identity||source_clip_tag!=request_clip_tag){control[1]=2u;return;}
    if(mode!=0u||clip_active!=0u||source_clip_tag!=0u){control[1]=1u;return;}
    if(node_count>32768u||seed_count>65536u||material>64u||seed_count>uint(seeds.length())||
       8u+seed_count>uint(control.length())||cache.length()<8||arena.length()<32||
       visited_word_offset<32u||visited_word_offset>uint(arena.length())||visited_word_count>uint(arena.length())-visited_word_offset||
       visited_word_count<(node_count+31u)/32u){control[1]=32u;return;}
    uint ports=cache[4];
    if(cache[7]!=source_identity){control[1]=2u;return;}
    if(cache[0]!=2u||cache[1]!=range_begin||cache[2]!=range_count||cache[3]!=node_count||
       cache[5]!=material||cache[6]!=0u||ports>node_count||ports>(uint(cache.length())-8u)/5u){control[1]=32u;return;}
    for(uint i=0u;i<ports;++i){
        uvec4 k=key(i);uint g=cache[8u+5u*i+4u];
        if(k.w>31u||k.x<range_begin||k.x-range_begin>=range_count||g>=node_count||
           (i>0u&&!before(key(i-1u),k))){control[1]=32u;return;}
        for(uint d=k.w;d<32u;++d)if(digit(k,d)!=0u){control[1]=32u;return;}
        if(i>0u){
            uvec4 prev=key(i-1u);
            if(prev.x==k.x&&prev.w<k.w){
                bool prefix=true;
                for(uint d=0u;d<prev.w;++d)if(digit(prev,d)!=digit(k,d))prefix=false;
                if(prefix){control[1]=32u;return;}
            }
        }
    }
    for(uint s=0u;s<seed_count;++s){
        uint lo=0u,hi=ports;control[8u+s]=BAD;
        while(lo<hi){uint mid=lo+(hi-lo)/2u;if(before(key(mid),seeds[s]))lo=mid+1u;else hi=mid;}
        if(lo<ports&&all(equal(key(lo),seeds[s]))){
            uint g=cache[8u+5u*lo+4u];
            if((arena[visited_word_offset+g/32u]&(1u<<(g%32u)))!=0u)control[8u+s]=g;
            else ++control[6];
        }else ++control[7];
    }
    control[5]=ports;memoryBarrierBuffer();control[0]=1u;
}
