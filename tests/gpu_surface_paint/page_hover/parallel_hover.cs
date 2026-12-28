// A bounded frontier. No inter-invocation spin or partially published key reads.
layout(local_size_x=64) in;
layout(std430,binding=0) buffer Selected { uvec4 selected[]; };
layout(std430,binding=1) buffer Visited { uint visited[]; };
layout(std430,binding=2) buffer Edges { uvec4 edges[]; };
layout(std430,binding=3) buffer Status {
 uint count, head, edge_count, errors;
 uint need_root, seed_state, seed_depth, initialized;
};
layout(std430,binding=4) readonly buffer Topology { uvec4 links[]; };
layout(std430,binding=5) readonly buffer Positions { float positions[]; };
layout(std430,binding=6) readonly buffer Indices { uint indices[]; };
layout(std430,binding=7) buffer Workspace { uint work_data[]; };
uniform uint capacity, edge_capacity, hash_capacity, topology_capacity, seed_facet;
uniform uint work_begin, work_end, known_count, query_mode, local_steps;
uniform vec2 seed_bary;
uniform bool clip_active;
uniform vec4 clip_plane;
const uint INVALID=0xffffffffu, DEMAND_CAPACITY=256u, FLAGS=528u;
const double D=2147483648.0;
uint worker=0u,phase=0u,dispatch_work=0u;
bool pending=false,busy=false,failed=false;
uint owned_ids[64],owned_count=0u;uvec4 owned_keys[64];
void fault(uint code){atomicOr(errors,code);failed=true;}
void demand(uint root){
 if(pending)return;pending=true;
 uint slot=atomicAdd(work_data[0],1u);
 if(slot>=DEMAND_CAPACITY){fault(128u);return;}
 work_data[16u+slot*2u]=worker;work_data[17u+slot*2u]=root;
}
uint hover_compact_entry(uint facet){
 if(hover_compact_hash_capacity==0u)return INVALID;
 uint h=(facet*2654435761u)%hover_compact_hash_capacity;
 for(uint i=0u;i<hover_compact_hash_capacity;++i){
  uint slot=work_data[FLAGS+capacity+h];if(slot==0u)return INVALID;
  if(slot>hover_compact_root_count)return INVALID;
  if(texelFetch(hover_compact_roots,int(slot-1u)).r==facet)return slot-1u;
  h=(h+1u)%hover_compact_hash_capacity;
 }return INVALID;
}
void index_compact_roots(){
 uint index=gl_GlobalInvocationID.x;if(index>=hover_compact_root_count)return;
 uvec2 root=texelFetch(hover_compact_roots,int(index)).rg;
 if(root.x>=uint(persistent_hierarchy_root_count)||hover_compact_hash_capacity==0u){atomicOr(work_data[7],1u);return;}
 uint h=(root.x*2654435761u)%hover_compact_hash_capacity;
 for(uint i=0u;i<hover_compact_hash_capacity;++i){
  uint slot=atomicCompSwap(work_data[FLAGS+capacity+h],0u,index+1u);
  if(slot==0u)return;
  // The referenced keys were already immutable before this dispatch.
  if(texelFetch(hover_compact_roots,int(slot-1u)).r==root.x){atomicOr(work_data[7],2u);return;}
  h=(h+1u)%hover_compact_hash_capacity;
 }atomicOr(work_data[7],4u);
}
// EXACT_GEOMETRY
uint key_hash(uvec4 key){return (key.x*2654435761u^key.y*2246822519u^key.z*3266489917u^key.w)%hash_capacity;}
void enqueue(uvec4 key){
 if(phase!=1u)return;
 uint h=key_hash(key);
 for(uint i=0u;i<hash_capacity;++i){
  uint slot=atomicAdd(visited[h],0u);
  if(slot==0u){
   slot=atomicCompSwap(visited[h],0u,INVALID);
   if(slot==0u){
    uint index=atomicAdd(count,1u);
    if(index>=capacity){fault(4u);return;}
    selected[index]=key;work_data[FLAGS+index]=0u;
    // Readers never consume keys created by this dispatch. The host GL memory
    // barrier publishes all words before the next known_count can include them.
    atomicExchange(visited[h],index+1u);
    if(owned_count<64u){owned_ids[owned_count]=index;owned_keys[owned_count++]=key;}return;
   }
  }
  if(slot==INVALID){busy=true;atomicAdd(work_data[2],1u);return;}
  if(slot-1u>=known_count){
   bool mine=false;
   for(uint j=0u;j<owned_count;++j)if(owned_ids[j]==slot-1u){if(owned_keys[j]==key)return;mine=true;break;}
   if(!mine){busy=true;atomicAdd(work_data[2],1u);return;}
  }else if(selected[slot-1u]==key)return;
  h=(h+1u)%hash_capacity;
 }
 fault(4u);
}
void boundary(uint f,uint a,double line,double lo,double hi){
 if(phase!=2u||hi<=lo)return;
 uint slot=atomicAdd(edge_count,1u);
 if(slot>=edge_capacity){fault(8u);return;}
 edges[slot*2u]=uvec4(f,a,uint(line),uint(lo));edges[slot*2u+1u]=uvec4(uint(hi),0u,0u,0u);
}
// EXACT_NEIGHBORS
void probe(){
 if(gl_GlobalInvocationID.x!=0u)return;
 query_fault=0u;query_path=uvec2(0u);
 uint state,depth;vec3 local;
 bool ok=query_lookup_leaf(int(seed_facet),vec3(1.-seed_bary.x-seed_bary.y,seed_bary),state,depth,local);
 work_data[3]=0u;work_data[4]=INVALID;
 if(!ok){work_data[3]=query_fault==5u?2u:3u;work_data[4]=seed_facet;return;}
 uvec4 key=uvec4(seed_facet,query_path,depth);
 if(clipped(seed_facet,triangle(key)))return;
 uint h=key_hash(key);
 for(uint i=0u;i<hash_capacity;++i){uint slot=visited[h];
  if(slot==0u)return;
  if(slot==INVALID||slot>known_count){work_data[3]=3u;return;}
  if(selected[slot-1u]==key){work_data[3]=1u;return;}h=(h+1u)%hash_capacity;
 }
}
void visit(uvec4 key){
 pending=false;busy=false;phase=0u;uint state=leaf_state(key);
 if(pending){atomicMin(need_root,worker);return;}if(failed)return;
 Tri t=triangle(key);phase=0u;
 for(uint e=0u;e<3u;++e){neighbors(key,t,e,state);if(pending){atomicMin(need_root,worker);return;}if(failed)return;}
 phase=1u;
 for(uint e=0u;e<3u;++e){neighbors(key,t,e,state);if(failed)return;}
 if(busy){atomicMin(need_root,worker);return;}
 phase=2u;
 for(uint e=0u;e<3u;++e){neighbors(key,t,e,state);if(failed)return;}
 work_data[FLAGS+worker]=1u;atomicAdd(head,1u);
}
void main(){
 if(query_mode==2u){index_compact_roots();return;}
 if(query_mode==1u){probe();return;}
 if(known_count==0u){
  if(gl_GlobalInvocationID.x!=0u)return;
  query_fault=0u;query_path=uvec2(0u);uint state,depth;vec3 local;
  bool ok=query_lookup_leaf(int(seed_facet),vec3(1.-seed_bary.x-seed_bary.y,seed_bary),state,depth,local);
  if(!ok){if(query_fault==5u){demand(seed_facet);atomicMin(need_root,0u);}else fault(1u);return;}
  uvec4 key=uvec4(seed_facet,query_path,depth);
  if(clipped(seed_facet,triangle(key))){fault(64u);return;}
  phase=1u;enqueue(key);seed_state=state;seed_depth=depth;initialized=1u;return;
 }
 worker=work_begin+gl_GlobalInvocationID.x;
 if(worker>=work_end||worker>=known_count||work_data[FLAGS+worker]!=0u)return;
 atomicAdd(work_data[1],1u);
 visit(selected[worker]);
 // Follow a bounded local frontier before yielding. Only keys created by this
 // invocation are read here; peers still defer until the next GL barrier.
 for(uint i=0u;i<owned_count&&i+1u<local_steps&&!pending&&!failed&&dispatch_work<32768u;++i){
  worker=owned_ids[i];atomicAdd(work_data[5],1u);visit(owned_keys[i]);
 }
}
