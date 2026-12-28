// Appended after #version 430 and the extracted production lookup functions.
// Deliberately serial GPU graph walk for correctness/lifecycle validation.
// Bounded dispatch slices, no CPU selector, no CPU leaf graph, no global mesh copy.
layout(local_size_x=1) in;
layout(std430,binding=0) buffer Selected { uvec4 selected[]; }; // facet,path.low,path.high,depth
layout(std430,binding=1) buffer Visited { uint visited[]; };
layout(std430,binding=2) buffer Edges { uvec4 edges[]; };
layout(std430,binding=3) buffer Status {
 uint count, head, edge_count, errors;
 uint need_root, seed_state, seed_depth, initialized;
};
layout(std430,binding=4) readonly buffer Topology { uvec4 links[]; }; // sparse: root+1, then three neighbor+1
layout(std430,binding=5) readonly buffer Positions { float positions[]; };
layout(std430,binding=6) readonly buffer Indices { uint indices[]; };
layout(std430,binding=7) buffer WorkStack { uint work_stack[]; };
// initialized is stack size + 1; zero means no seed has been installed.
uniform uint capacity, hash_capacity, edge_capacity, topology_capacity, seed_facet, dispatch_nodes;
uniform vec2 seed_bary;
uniform vec4 clip_plane;
uniform bool clip_active;
const uint INVALID=0xffffffffu;
const double D=2147483648.0;
bool pending=false;
bool dry=true;
uint dispatch_work=0u;
void fault(uint code){errors|=code;}
void demand(uint f){need_root=f;pending=true;}
struct Tri {dvec2 a;dvec2 b;dvec2 c;};
Tri root_tri(){return Tri(dvec2(0),dvec2(D,0),dvec2(0,D));}
Tri child_tri(Tri t,uint c){
 dvec2 ab=(t.a+t.b)*.5,ac=(t.a+t.c)*.5,bc=(t.b+t.c)*.5;
 if(c==0u)return Tri(t.a,ab,ac);if(c==1u)return Tri(ab,t.b,bc);
 if(c==2u)return Tri(bc,t.c,ac);return Tri(ab,bc,ac);
}
uint path_child(uvec2 p,uint k){return k<16u?((p.x>>(k*2u))&3u):((p.y>>((k-16u)*2u))&3u);}
uvec2 append_child(uvec2 p,uint k,uint c){if(k<16u)p.x|=c<<(k*2u);else p.y|=c<<((k-16u)*2u);return p;}
Tri triangle(uvec4 key){Tri t=root_tri();for(uint k=0u;k<key.w;++k)t=child_tri(t,path_child(key.yz,k));return t;}
dvec2 corner(Tri t,uint i){return i==0u?t.a:(i==1u?t.b:t.c);}
uint axis_of(dvec2 a,dvec2 b){return a.x==b.x?0u:(a.y==b.y?1u:2u);}
double coord(dvec2 p,uint a){return a==0u?p.x:(a==1u?p.y:p.x+p.y);}
double along(dvec2 p,uint a){return a==0u?p.y:p.x;}
dvec2 point(uint a,double l,double s){return a==0u?dvec2(l,s):(a==1u?dvec2(s,l):dvec2(s,l-s));}
vec3 vertex(uint f,uint i){uint n=indices[f*3u+i]*3u;return vec3(positions[n],positions[n+1u],positions[n+2u]);}
vec3 position(uint f,dvec2 p){vec2 b=vec2(p/D);return vertex(f,0u)*(1.-b.x-b.y)+vertex(f,1u)*b.x+vertex(f,2u)*b.y;}
bool clipped(uint f,Tri t){return clip_active&&(dot(vec4(position(f,t.a),1),clip_plane)>0.||dot(vec4(position(f,t.b),1),clip_plane)>0.||dot(vec4(position(f,t.c),1),clip_plane)>0.);}
bool page_ok(uvec4 r,uint f){
 if((r.y&7u)!=3u||r.z>=uint(persistent_hierarchy_page_capacity)||r.w==0u){fault(1u);return false;}
 uvec2 s=persistent_hierarchy_slot_generation_state(r.z);
 if(s==uvec2(INVALID)){demand(f);return false;}
 if(s.x!=r.w||(s.y&7u)!=3u){fault(1u);return false;}return true;
}
uint leaf_state(uvec4 key){
 uvec4 r=persistent_hierarchy_root_record(int(key.x));
 for(uint k=0u;k<key.w;++k){if(!page_ok(r,key.x))return INVALID;r=persistent_hierarchy_child_record(r.z,path_child(key.yz,k));}
 if((r.y&7u)!=1u){fault(1u);return INVALID;}return r.x;
}
void enqueue(uvec4 key){
 if(dry)return;
 uint h=(key.x*2654435761u^key.y*2246822519u^key.z*3266489917u^key.w)%hash_capacity;
 for(uint i=0u;i<hash_capacity;++i){uint slot=visited[h];
  if(slot==0u){if(count>=capacity){fault(4u);return;}selected[count]=key;work_stack[initialized-1u]=count;++initialized;visited[h]=++count;return;}
  if(selected[slot-1u]==key)return;h=(h+1u)%hash_capacity;
 }fault(4u);
}
void boundary(uint f,uint a,double line,double lo,double hi){
 if(dry||hi<=lo)return;if(edge_count>=edge_capacity){fault(8u);return;}
 edges[edge_count*2u]=uvec4(f,a,uint(line),uint(lo));edges[edge_count*2u+1u]=uvec4(uint(hi),0u,0u,0u);++edge_count;
}
uvec4 topology(uint f){
 uint h=f;h^=h>>16;h*=0x7feb352du;h^=h>>15;h*=0x846ca68bu;h^=h>>16;
 uint base=(h%(topology_capacity/8u))*8u;
 for(uint i=0u;i<8u;++i){uvec4 l=links[base+i];if(l.x==f+1u)return l;}
 demand(f|0x80000000u);return uvec4(0u);
}
int root_edge(dvec2 a,dvec2 b){if(a.y==0.&&b.y==0.)return 0;if(a.x+a.y==D&&b.x+b.y==D)return 1;if(a.x==0.&&b.x==0.)return 2;return -1;}
double parameter(uint e,dvec2 p){return e==0u?p.x:(e==1u?p.y:D-p.y);}
dvec2 edge_point(uint e,double s){return e==0u?dvec2(s,0):(e==1u?dvec2(D-s,s):dvec2(0,D-s));}
void neighbors(uvec4 cell,Tri source,uint edge,uint state){
 dvec2 a=corner(source,edge),b=corner(source,(edge+1u)%3u);
 uint oa=axis_of(a,b);double ol=coord(a,oa),olo=min(along(a,oa),along(b,oa)),ohi=max(along(a,oa),along(b,oa));
 uint f=cell.x,target=f,te=0u;int re=root_edge(a,b);
 double interior=coord(corner(source,(edge+2u)%3u),oa)-ol;bool mapped=re>=0,reversed=false;
 if(mapped){uvec4 link=topology(f);if(pending)return;uint next=link[uint(re)+1u];
  if(next==0u){boundary(f,oa,ol,olo,ohi);return;}target=next-1u;
  if(target>=uint(persistent_hierarchy_root_count)){fault(1u);return;}
  uint va=indices[f*3u+uint(re)],vb=indices[f*3u+(uint(re)+1u)%3u];bool found=false;
  for(uint e=0u;e<3u;++e){uint x=indices[target*3u+e],y=indices[target*3u+(e+1u)%3u];
   if((x==va&&y==vb)||(x==vb&&y==va)){te=e;reversed=x==vb;found=true;break;}}
  if(!found){fault(1u);return;}
  double s=parameter(uint(re),a),v=parameter(uint(re),b);a=edge_point(te,reversed?D-s:s);b=edge_point(te,reversed?D-v:v);
 }
 uint axis=axis_of(a,b);double line=coord(a,axis),lo=min(along(a,axis),along(b,axis)),hi=max(along(a,axis),along(b,axis));
 uvec4 records[94],keys[94];Tri tris[94];int top=0;
 records[0]=persistent_hierarchy_root_record(int(target));keys[0]=uvec4(target,0u,0u,0u);tris[0]=root_tri();
 double covered=0.;uint work=0u;
 while(top>=0){if(++work>200000u){fault(16u);return;}
  ++dispatch_work;
  uvec4 r=records[top],key=keys[top];Tri t=tris[top--];
  dvec3 d=dvec3(coord(t.a,axis),coord(t.b,axis),coord(t.c,axis))-line;
  double mn=min(d.x,min(d.y,d.z)),mx=max(d.x,max(d.y,d.z));
  double tl=min(along(t.a,axis),min(along(t.b,axis),along(t.c,axis))),th=max(along(t.a,axis),max(along(t.b,axis),along(t.c,axis)));
  if(mn>0.||mx<0.||th<=lo||tl>=hi)continue;
  if(!mapped&&((interior>0.&&mn>=0.)||(interior<0.&&mx<=0.)))continue;
  if((r.y&7u)==1u){for(uint e=0u;e<3u;++e){dvec2 x=corner(t,e),y=corner(t,(e+1u)%3u);
   if(coord(x,axis)!=line||coord(y,axis)!=line)continue;
   double l=max(lo,min(along(x,axis),along(y,axis))),h=min(hi,max(along(x,axis),along(y,axis)));if(h<=l)continue;covered+=h-l;
   if(r.x==state&&!clipped(target,t))enqueue(key);
   else{dvec2 p=point(axis,line,l),q=point(axis,line,h);
    if(mapped){double s=parameter(te,p),v=parameter(te,q);p=edge_point(uint(re),reversed?D-s:s);q=edge_point(uint(re),reversed?D-v:v);}
    boundary(f,oa,ol,min(along(p,oa),along(q,oa)),max(along(p,oa),along(q,oa)));}
  }}else{
   if(key.w>=31u){fault(32u);return;}if(!page_ok(r,target))return;
   for(uint c=0u;c<4u;++c){if(top+1>=94){fault(32u);return;}++top;records[top]=persistent_hierarchy_child_record(r.z,c);keys[top]=uvec4(target,append_child(key.yz,key.w,c),key.w+1u);tris[top]=child_tri(t,c);}
  }
 }
 if(covered!=hi-lo)fault(1u);
}
void main(){
 need_root=INVALID;query_fault=0u;query_path=uvec2(0u);
 if(initialized==0u){uint state,depth;vec3 local;
  bool ok=query_lookup_leaf(int(seed_facet),vec3(1.-seed_bary.x-seed_bary.y,seed_bary),state,depth,local);
  if(!ok){if(query_fault==5u)demand(seed_facet);else fault(1u);return;}
  uvec4 key=uvec4(seed_facet,query_path,depth);if(clipped(seed_facet,triangle(key))){fault(64u);return;}
  initialized=1u;dry=false;enqueue(key);seed_state=state;seed_depth=depth;
 }
 for(uint step=0u;step<dispatch_nodes&&head<count&&errors==0u;++step){
  // Yield only between completed leaves, so no partial boundary is published
  // and a single expensive leaf can still make progress within its own bound.
  if(dispatch_work>=32768u)return;
  if(initialized<2u){fault(1u);return;}
  uvec4 key=selected[work_stack[initialized-2u]];uint state=leaf_state(key);if(pending||errors!=0u)return;
  Tri t=triangle(key);dry=true;
  for(uint e=0u;e<3u;++e){neighbors(key,t,e,state);if(pending||errors!=0u)return;}
  // Pop only after the whole leaf is resident. New neighbors go on top,
  // keeping the active walk local instead of sweeping a wide BFS frontier.
  --initialized;dry=false;for(uint e=0u;e<3u;++e)neighbors(key,t,e,state);
  if(errors!=0u)return;++head;
 }
}
