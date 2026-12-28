#pragma once
// Included in the private test namespace after BlockSource; source-only diagnostic export.
inline void export_component_buffer(GLuint buffer,uint64_t byte_offset,uint64_t bytes,const std::filesystem::path& path,bool append=false) {
    if(std::filesystem::exists(path)!=append)throw std::runtime_error("component export freshness");
    std::ofstream file(path,std::ios::binary|(append?std::ios::app:std::ios::out));if(!file)throw std::runtime_error("component export open");
    std::array<char,65536> chunk{};glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffer);
    for(uint64_t offset=0;offset<bytes;) {
        const auto count=std::min(uint64_t(chunk.size()),bytes-offset);
        glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,GLintptr(byte_offset+offset),GLsizeiptr(count),chunk.data());
        if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("component source export readback");
        file.write(chunk.data(),std::streamsize(count));if(!file)throw std::runtime_error("component export write");offset+=count;
    }
    file.close();if(!file)throw std::runtime_error("component export close");
}
inline void export_component_source(BlockSource& source,const GpuPaintMeshResources& r,const SurfacePaintFacetTopology& topology,const std::filesystem::path& artifacts,uint64_t annotation_token) {
    source.capture(r);
    if(!std::filesystem::is_directory(artifacts)||!std::filesystem::is_empty(artifacts)||topology.facet_count()!=r.source_facet_count)
        throw std::runtime_error("component source snapshot directory/topology");
    export_component_buffer(r.root_display_buffer,0,r.root_display_uploaded_bytes,artifacts/"labels.bin");
    export_component_buffer(r.compact_mixed_root_buffer,0,r.compact_mixed_roots_uploaded_bytes,artifacts/"mixed-roots.bin");
    export_component_buffer(r.compact_mixed_group_buffer,0,r.compact_mixed_group_split_bytes,artifacts/"groups.bin");
    if(r.compact_mixed_uploaded_bytes>r.compact_mixed_group_split_bytes)
        export_component_buffer(r.compact_mixed_group_tail_buffer,0,r.compact_mixed_uploaded_bytes-r.compact_mixed_group_split_bytes,artifacts/"groups.bin",true);
    const auto path=artifacts/"topology.bin";std::ofstream file(path,std::ios::binary);
    if(!file)throw std::runtime_error("component topology snapshot open");
    std::array<std::array<uint32_t,6>,2048> chunk{};
    for(uint32_t base=0;base<r.source_facet_count;) {
        const auto count=std::min(uint32_t(chunk.size()),uint32_t(r.source_facet_count)-base);
        for(uint32_t i=0;i<count;++i) {
            const auto* edges=topology.facet(base+i);if(!edges)throw std::runtime_error("component topology snapshot missing");
            for(size_t e=0;e<3;++e){const auto& edge=(*edges)[e];chunk[i][2*e]=edge.neighbor_facet;
                chunk[i][2*e+1]=uint32_t(edge.neighbor_edge)|(uint32_t(edge.orientation_flip)<<8)|(uint32_t(edge.manifold_flags)<<16);}
        }
        file.write(reinterpret_cast<const char*>(chunk.data()),std::streamsize(count*24));
        if(!file)throw std::runtime_error("component topology snapshot write");base+=count;
    }
    file.close();if(!file)throw std::runtime_error("component topology snapshot close");
    source.capture(r);
    const auto descriptor=[](const char* name,uint64_t bytes){return nlohmann::json{{"path",name},{"bytes",bytes}};};
    nlohmann::json manifest={{"schema","gpu_fill_component_source_v1"},{"source_facets",r.source_facet_count},
        {"group_count",r.compact_mixed_uploaded_bytes/16},{"mixed_count",r.compact_mixed_roots_uploaded_bytes/8},
        {"source_identity",source.identity},{"annotation_token",annotation_token},
        {"seed",{1141818,0,0,0}},{"material",4},{"mode","same_color"},{"clip","inactive"},
        {"files",{{"labels",descriptor("labels.bin",r.root_display_uploaded_bytes)},
            {"mixed_roots",descriptor("mixed-roots.bin",r.compact_mixed_roots_uploaded_bytes)},
            {"groups",descriptor("groups.bin",r.compact_mixed_uploaded_bytes)},
            {"topology",descriptor("topology.bin",uint64_t(r.source_facet_count)*24)}}}};
    std::ofstream output(artifacts/"source-manifest.json",std::ios::binary);output<<manifest.dump(2);output.close();
    if(!output)throw std::runtime_error("component source manifest write");
}
