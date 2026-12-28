#version 430
layout(local_size_x=128) in;
#ifdef BORROWED_GROUPS
uniform usamplerBuffer group_head, group_tail;
uniform uint split_words;
uvec4 read_group(uint i) {
    uvec4 value;
    for(uint k=0u;k<4u;++k){uint w=i*4u+k;value[k]=w<split_words?
        texelFetch(group_head,int(w)).r:texelFetch(group_tail,int(w-split_words)).r;}
    return value;
}
#else
layout(std430,binding=0) readonly buffer Groups { uvec4 groups[]; };
uvec4 read_group(uint i){return groups[i];}
#endif
layout(std430,binding=1) readonly buffer Previous { uint previous[]; };
layout(std430,binding=2) writeonly buffer Next { uint next_value[]; };
layout(std430,binding=3) buffer Status { uint pending_count, errors, unused0, unused1; };
uniform uint group_count;
const uint INVALID=0xffffffffu, BRANCH=0x80000000u;
void main() {
    uint i=gl_GlobalInvocationID.x;
    if(i>=group_count)return;
    uvec4 child=read_group(i);
    bool ready=true;
    for(uint k=0u;k<4u;++k) {
        uint token=child[k];
        if((token&BRANCH)!=0u) {
            uint j=token&0x7fffffffu;
            if(j>=group_count){atomicOr(errors,1u);ready=false;}
            else {child[k]=previous[j];if(child[k]==INVALID)ready=false;}
        } else if(token>64u){atomicOr(errors,2u);ready=false;}
    }
    if(!ready){next_value[i]=INVALID;atomicAdd(pending_count,1u);return;}
    next_value[i]=child.x<=64u && all(equal(child,uvec4(child.x))) ? child.x : BRANCH|i;
}
