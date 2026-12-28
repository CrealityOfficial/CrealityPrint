#version 430
layout(local_size_x=64) in;
layout(std430,binding=0) readonly buffer Tasks { uint task[]; };
layout(std430,binding=1) buffer Arena { uint arena[]; };
layout(std430,binding=2) readonly buffer Seeds { uvec4 seed[]; };
layout(std430,binding=3) readonly buffer Directory { uint dir[]; };
layout(std430,binding=4) buffer Control { uint ctl[]; };
layout(std430,binding=7) readonly buffer Cache { uint cache[]; };
uniform uint phase, task_count, directory_count;
uniform uint member_word_offset, member_capacity, frontier_word_offset, frontier_capacity;
uniform uint boundary_word_offset, boundary_capacity, visited_word_offset, visited_word_count;
const uint STRIDE=1056u, BASE=32u;
shared uint counts[6144];
uint meta(uint t){return BASE+t*STRIDE;}
uint digit(uvec4 a,uint k){return k<16u?(a.y>>(2u*k))&3u:(a.z>>(2u*(k-16u)))&3u;}
bool before(uvec4 a,uvec4 b){if(a.x!=b.x)return a.x<b.x;for(uint k=0u;k<min(a.w,b.w);++k){uint x=digit(a,k),y=digit(b,k);if(x!=y)return x>y;}return a.w<b.w;}
uvec4 key(uint p){return uvec4(cache[p],cache[p+1u],cache[p+2u],cache[p+3u]);}
bool validkey(uvec4 k){if(k.w>31u)return false;for(uint d=k.w;d<32u;++d)if(digit(k,d)!=0u)return false;return true;}
bool within(uint start,uint count,uint size){return start<=size && count<=size-start;}
bool foundgid(uint off,uint n,uint g){uint l=0u,h=n;while(l<h){uint m=l+(h-l)/2u;if(cache[off+4u*m]<g)l=m+1u;else h=m;}return l<n&&cache[off+4u*l]==g;}
bool marked(uint m,uint g){return (ctl[m+32u+g/32u]&(1u<<(g%32u)))!=0u;}
void fail(uint m,uint e){ctl[m]=e;}
void plan(uint t){
 uint m=meta(t), q=8u*t; ctl[m]=0u;for(uint j=0u;j<1024u;++j)ctl[m+32u+j]=0u;
 uint id=task[q], ss=task[q+1u], sn=task[q+2u];
 if(id>=directory_count || !within(ss,sn,uint(seed.length())) || task[q+3u]!=4u || task[q+4u]!=0u || task[q+5u]!=0u){fail(m,1u);return;}
 for(uint j=0u;j<t;++j)if(task[8u*j]==id){fail(m,4u);return;}
 uint d=8u*id, b=dir[d+2u], n=dir[d+3u], nodes=dir[d+4u], vw=dir[d+5u], vc=dir[d+6u];
 if(task[q+6u]!=dir[d+7u]){fail(m,2u);return;}
 if(nodes>32768u || !within(b,n,uint(cache.length())) || n<24u || !within(vw,vc,uint(arena.length())) || vw<visited_word_offset || vw-visited_word_offset>visited_word_count || vc>visited_word_count-(vw-visited_word_offset) || vc<(nodes+31u)/32u){fail(m,32u);return;}
 uint g=cache[b+4u], a=cache[b+5u], f=cache[b+6u], z=cache[b+7u];
 if(cache[b]!=3u||cache[b+1u]!=dir[d]||cache[b+2u]!=dir[d+1u]||cache[b+3u]!=nodes||cache[b+8u]!=4u||cache[b+9u]!=0u||cache[b+10u]!=dir[d+7u]||cache[b+11u]!=0u||cache[b+17u]!=1u||cache[b+18u]!=0u||cache[b+19u]!=24u||cache[b+20u]!=0u||cache[b+21u]!=0u||cache[b+22u]!=0u||cache[b+23u]!=0u||g>a||a>nodes||f>1048576u||z>1048576u){fail(m,32u);return;}
 uint go=24u, mo=go+4u*g, fo=mo+5u*a, bo=fo+5u*f, end=bo+9u*z;
 if(cache[b+12u]!=go||cache[b+13u]!=mo||cache[b+14u]!=fo||cache[b+15u]!=bo||cache[b+16u]!=end||end!=n){fail(m,32u);return;}
 go+=b;mo+=b;fo+=b;bo+=b;
 uint tm=0u,tf=0u,tb=0u;
 for(uint i=0u;i<g;++i){uint p=go+4u*i, idg=cache[p];if(idg>=nodes||(i>0u&&cache[p-4u]>=idg)||cache[p+1u]==0u||cache[p+1u]>a-tm||cache[p+2u]>f-tf||cache[p+3u]>z-tb){fail(m,32u);return;}tm+=cache[p+1u];tf+=cache[p+2u];tb+=cache[p+3u];}
 if(tm!=a||tf!=f||tb!=z){fail(m,32u);return;}
 for(uint i=0u;i<a;++i){uint p=mo+5u*i;uvec4 k=key(p);if(!validkey(k)||k.x<dir[d]||k.x-dir[d]>=dir[d+1u]||!foundgid(go,g,cache[p+4u])||(i>0u&&!before(key(p-5u),k))){fail(m,32u);return;}}
 for(uint i=0u;i<f;++i){uint p=fo+5u*i;if(!validkey(key(p))||!foundgid(go,g,cache[p+4u])){fail(m,32u);return;}}
 for(uint i=0u;i<z;++i)if(!foundgid(go,g,cache[bo+9u*i+8u])){fail(m,32u);return;}
 // Verify each directory count exactly. The 2048-gid chunks keep shared
 // memory below 32 KiB and bound scans even for a 32768-node block.
 for(uint chunk=0u;chunk<nodes;chunk+=2048u){
  bool used=false;for(uint i=0u;i<g;++i){uint idg=cache[go+4u*i];if(idg>=chunk&&idg-chunk<2048u){used=true;break;}}
  if(!used)continue;
  for(uint i=0u;i<6144u;++i)counts[i]=0u;
  for(uint i=0u;i<a;++i){uint idg=cache[mo+5u*i+4u];if(idg>=chunk&&idg-chunk<2048u)++counts[idg-chunk];}
  for(uint i=0u;i<f;++i){uint idg=cache[fo+5u*i+4u];if(idg>=chunk&&idg-chunk<2048u)++counts[2048u+idg-chunk];}
  for(uint i=0u;i<z;++i){uint idg=cache[bo+9u*i+8u];if(idg>=chunk&&idg-chunk<2048u)++counts[4096u+idg-chunk];}
  for(uint i=0u;i<g;++i){uint p=go+4u*i,idg=cache[p];if(idg>=chunk&&idg-chunk<2048u){uint x=idg-chunk;if(counts[x]!=cache[p+1u]||counts[2048u+x]!=cache[p+2u]||counts[4096u+x]!=cache[p+3u]){fail(m,32u);return;}}}
 }
 for(uint s=ss;s<ss+sn;++s){uvec4 k=seed[s];uint l=0u,h=a;while(l<h){uint mid=l+(h-l)/2u;if(before(key(mo+5u*mid),k))l=mid+1u;else h=mid;}if(l==a||any(notEqual(key(mo+5u*l),k))){fail(m,8u);return;}uint idg=cache[mo+5u*l+4u];if((arena[vw+idg/32u]&(1u<<(idg%32u)))==0u)ctl[m+32u+idg/32u]|=1u<<(idg%32u);}
 uint pm=0u,pf=0u,pb=0u,pg=0u;
 for(uint i=0u;i<g;++i){uint p=go+4u*i;if(marked(m,cache[p])){pm+=cache[p+1u];pf+=cache[p+2u];pb+=cache[p+3u];++pg;}}
 // Verify selected group counts against the actual rows before reserving space.
 tm=0u;tf=0u;tb=0u;for(uint i=0u;i<a;++i)if(marked(m,cache[mo+5u*i+4u]))++tm;for(uint i=0u;i<f;++i)if(marked(m,cache[fo+5u*i+4u]))++tf;for(uint i=0u;i<z;++i)if(marked(m,cache[bo+9u*i+8u]))++tb;
 if(tm!=pm||tf!=pf||tb!=pb){fail(m,32u);return;}
 ctl[m+1u]=pm;ctl[m+2u]=pf;ctl[m+3u]=pb;ctl[m+4u]=pg;
}
void main(){
 uint t=gl_WorkGroupID.x, lane=gl_LocalInvocationID.x;
 if(phase==0u){if(t<task_count&&lane==0u){
 if(task_count>16u||directory_count>4096u||task_count>uint(task.length())/8u||directory_count>uint(dir.length())/8u||uint(ctl.length())<BASE+STRIDE*task_count||uint(arena.length())<32u||member_capacity>uint(arena.length())/4u||frontier_capacity>uint(arena.length())/4u||boundary_capacity>uint(arena.length())/8u||!within(visited_word_offset,visited_word_count,uint(arena.length()))){if(uint(ctl.length())>1u)atomicOr(ctl[1],16u);return;}plan(t);}return;}
 if(phase==1u){if(t!=0u||lane!=0u)return;ctl[0]=0u;ctl[1]=0u;ctl[2]=task_count;
 if(task_count>16u||directory_count>4096u||task_count>uint(task.length())/8u||directory_count>uint(dir.length())/8u||uint(ctl.length())<BASE+STRIDE*task_count||uint(arena.length())<32u||member_capacity>uint(arena.length())/4u||frontier_capacity>uint(arena.length())/4u||boundary_capacity>uint(arena.length())/8u||member_word_offset<32u||!within(member_word_offset,4u*member_capacity,uint(arena.length()))||frontier_word_offset<member_word_offset+4u*member_capacity||!within(frontier_word_offset,4u*frontier_capacity,uint(arena.length()))||boundary_word_offset<frontier_word_offset+4u*frontier_capacity||!within(boundary_word_offset,8u*boundary_capacity,uint(arena.length()))||visited_word_offset<boundary_word_offset+8u*boundary_capacity||!within(visited_word_offset,visited_word_count,uint(arena.length()))||arena[1]!=0u){ctl[1]=16u;return;}
 ctl[8]=0u;uint positiveTaskMask=0u;
 uint seedTotal=0u;for(uint i=0u;i<task_count;++i){if(task[8u*i+2u]>32768u-seedTotal){ctl[1]=16u;return;}seedTotal+=task[8u*i+2u];}
 uint a=arena[0],f=arena[2],b=arena[3],g=arena[4];if(a>member_capacity||f>frontier_capacity||b>boundary_capacity){ctl[1]=16u;return;}
 for(uint i=0u;i<task_count;++i){uint m=meta(i);if(ctl[m]!=0u){ctl[1]|=ctl[m];continue;}uint di=8u*task[8u*i];for(uint j=0u;j<i;++j){if(ctl[meta(j)]!=0u)continue;uint dj=8u*task[8u*j];uint x=dir[di+5u],y=dir[dj+5u];if(x<y+dir[dj+6u]&&y<x+dir[di+6u])ctl[1]|=4u;}if(ctl[m+1u]>member_capacity-a||ctl[m+2u]>frontier_capacity-f||ctl[m+3u]>boundary_capacity-b){ctl[1]|=16u;continue;}if(ctl[m+4u]>0u)positiveTaskMask|=1u<<i;ctl[m+5u]=a;ctl[m+6u]=f;ctl[m+7u]=b;a+=ctl[m+1u];f+=ctl[m+2u];b+=ctl[m+3u];g+=ctl[m+4u];ctl[m+8u]=0u;ctl[m+9u]=0u;ctl[m+10u]=0u;}
 if(ctl[1]!=0u)return;ctl[8]=positiveTaskMask;ctl[3]=task_count;ctl[4]=a-arena[0];ctl[5]=f-arena[2];ctl[6]=b-arena[3];ctl[7]=g-arena[4];arena[0]=a;arena[2]=f;arena[3]=b;arena[4]=g;ctl[0]=1u;return;}
 if(phase==2u){if(t>=task_count||ctl[0]!=1u||ctl[1]!=0u)return;uint m=meta(t),d=8u*task[8u*t],b=dir[d+2u],g=cache[b+4u],a=cache[b+5u],f=cache[b+6u],z=cache[b+7u],go=b+cache[b+12u],mo=b+cache[b+13u],fo=b+cache[b+14u],bo=b+cache[b+15u];
 for(uint i=lane;i<g;i+=64u){uint idg=cache[go+4u*i];if(marked(m,idg))atomicOr(arena[dir[d+5u]+idg/32u],1u<<(idg%32u));}
 for(uint i=lane;i<a;i+=64u){uint p=mo+5u*i;if(marked(m,cache[p+4u])){uint o=member_word_offset+4u*(ctl[m+5u]+atomicAdd(ctl[m+8u],1u));for(uint j=0u;j<4u;++j)arena[o+j]=cache[p+j];}}
 for(uint i=lane;i<f;i+=64u){uint p=fo+5u*i;if(marked(m,cache[p+4u])){uint o=frontier_word_offset+4u*(ctl[m+6u]+atomicAdd(ctl[m+9u],1u));for(uint j=0u;j<4u;++j)arena[o+j]=cache[p+j];}}
 for(uint i=lane;i<z;i+=64u){uint p=bo+9u*i;if(marked(m,cache[p+8u])){uint o=boundary_word_offset+8u*(ctl[m+7u]+atomicAdd(ctl[m+10u],1u));for(uint j=0u;j<8u;++j)arena[o+j]=cache[p+j];}}return;}
 if(phase==3u&&t==0u&&lane==0u&&ctl[0]==1u){for(uint i=0u;i<task_count;++i){uint m=meta(i);if(ctl[m+1u]!=ctl[m+8u]||ctl[m+2u]!=ctl[m+9u]||ctl[m+3u]!=ctl[m+10u])ctl[1]|=64u;}ctl[0]=ctl[1]==0u?2u:0u;}
}
