#version 430
layout(local_size_x=64) in;
layout(std430,binding=1) buffer GlobalArena {uint arena[];};
layout(std430,binding=3) readonly buffer Parents {uint parents[];};
layout(std430,binding=4) buffer LocalControl {uint control[];};
layout(std430,binding=6) readonly buffer Keys {uvec4 keys[];};
uniform uint phase,node_count,seed_count,member_word_offset,member_capacity,visited_word_offset,visited_word_count;
const uint BAD=0xffffffffu;
void reject(uint error){control[0]=0u;atomicOr(control[1],error);if(arena.length()>=32)atomicOr(arena[1],error);}
shared uint ready;
void preflight(){
    ready=0u;
    if(control.length()<8||control[0]==0u||control[1]!=0u)return;
    uint flags=8u+seed_count;
        if(node_count>32768u||seed_count>65536u||flags+node_count>uint(control.length())||
           node_count>uint(parents.length())||node_count>uint(keys.length())||arena.length()<32||
           member_word_offset<32u||member_word_offset>uint(arena.length())||
           member_capacity>(uint(arena.length())-member_word_offset)/4u||
           visited_word_offset<member_word_offset+4u*member_capacity||visited_word_offset>uint(arena.length())||
           visited_word_count>uint(arena.length())-visited_word_offset||visited_word_count<(node_count+31u)/32u){reject(16u);return;}
        if(arena[1]!=0u){reject(arena[1]);return;}
        for(uint j=0u;j<node_count;++j){
            uint g=parents[j];if(g!=BAD&&(g>=node_count||parents[g]!=g)){reject(32u);return;}
            control[flags+j]=0u;
        }
        for(uint s=0u;s<seed_count;++s){
            uint g=control[8u+s];if(g>=node_count||parents[g]!=g){reject(32u);return;}
            if((arena[visited_word_offset+g/32u]&(1u<<(g%32u)))==0u)control[flags+g]=2u;
        }
        uint count=0u;
        for(uint j=0u;j<node_count;++j)if(parents[j]!=BAD&&control[flags+parents[j]]==2u)++count;
        if(arena[0]>member_capacity||count>member_capacity-arena[0]){reject(16u);return;}
        ready=1u;
}
void main(){
    uint i=gl_GlobalInvocationID.x;
    uint flags=8u+seed_count;
    if(phase==0u){
        // Exactly one workgroup performs the preflight and concurrent entry claims.
        if(gl_WorkGroupID.x!=0u)return;
        if(gl_LocalInvocationID.x==0u)preflight();
        memoryBarrierBuffer();barrier();
        if(ready==0u)return;
        // Only the atomicOr winner may flag a newly expanded group, including duplicate entry seeds.
        for(uint s=gl_LocalInvocationID.x;s<seed_count;s+=64u){
            uint g=control[8u+s],mask=1u<<(g%32u);
            uint old=atomicOr(arena[visited_word_offset+g/32u],mask);
            if((old&mask)==0u){atomicExchange(control[flags+g],1u);atomicAdd(arena[4],1u);}
        }
    }else if(phase==1u&&i<node_count&&control[0]!=0u&&control[1]==0u){
        uint g=parents[i];if(g==BAD||control[flags+g]!=1u)return;
        uint at=atomicAdd(arena[0],1u);
        if(at>=member_capacity){reject(16u);return;}
        uvec4 key=keys[i];uint pos=member_word_offset+4u*at;
        arena[pos]=key.x;arena[pos+1u]=key.y;arena[pos+2u]=key.z;arena[pos+3u]=key.w;
    }
}
