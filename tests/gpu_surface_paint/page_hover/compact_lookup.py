"""Borrow the renderer's certified exact compact projection of the Page value."""
from production_shader import lookup_source, function


def source():
    text=lookup_source()
    declarations='''
uniform bool hover_compact_enabled;
uniform usamplerBuffer hover_compact_labels;
uniform usamplerBuffer hover_compact_roots;
uniform uint hover_compact_root_count,hover_compact_hash_capacity;
uint hover_compact_entry(uint facet);
uvec4 hover_compact_record(uint token){
 if((token&0x80000000u)!=0u){uint group=token&0x7fffffffu;
  if(group<uint(gpu_paint_compact_group_count))return uvec4(0u,3u,group,1u);
 }else if(token<=64u)return uvec4(token,1u,0xffffffffu,0u);
 return uvec4(0xffffffffu);
}
'''
    # The group uniforms precede the original functions in the production extract.
    anchor='uvec4 persistent_hierarchy_root_record('
    text=text.replace(anchor,declarations+'\n'+anchor,1)
    body=function(text,'persistent_hierarchy_root_record')
    replacement=body.replace('persistent_hierarchy_root_record','hover_raw_root_record',1)+'''
uvec4 persistent_hierarchy_root_record(int facet){
 if(!hover_compact_enabled)return hover_raw_root_record(facet);
 if(facet<0||facet>=persistent_hierarchy_root_count)return uvec4(0xffffffffu);
 uint label=texelFetch(hover_compact_labels,facet).r;
 if(label<=64u)return hover_compact_record(label);
 if(label!=255u)return uvec4(0xffffffffu);
 uint entry=hover_compact_entry(uint(facet));
 if(entry>=hover_compact_root_count)return uvec4(0xffffffffu);
 return hover_compact_record(texelFetch(hover_compact_roots,int(entry)).g);
}
'''
    text=text.replace(body,replacement)
    body=function(text,'persistent_hierarchy_slot_generation_state')
    text=text.replace(body,body.replace('persistent_hierarchy_slot_generation_state','hover_raw_generation',1)+'''
uvec2 persistent_hierarchy_slot_generation_state(uint slot){
 if(!hover_compact_enabled)return hover_raw_generation(slot);
 return slot<uint(gpu_paint_compact_group_count)?uvec2(1u,3u):uvec2(0xffffffffu);
}
''')
    body=function(text,'persistent_hierarchy_child_record')
    text=text.replace(body,body.replace('persistent_hierarchy_child_record','hover_raw_child',1)+'''
uvec4 persistent_hierarchy_child_record(uint slot,uint child){
 if(!hover_compact_enabled)return hover_raw_child(slot,child);
 if(child>=4u||slot>=uint(gpu_paint_compact_group_count))return uvec4(0xffffffffu);
 uint word=slot*4u+child;
 uint token=word<uint(gpu_paint_compact_group_split_words)?
  texelFetch(gpu_paint_compact_group_buffer,int(word)).r:
  texelFetch(gpu_paint_compact_group_tail_buffer,int(word-uint(gpu_paint_compact_group_split_words))).r;
 return hover_compact_record(token);
}
''')
    return text
