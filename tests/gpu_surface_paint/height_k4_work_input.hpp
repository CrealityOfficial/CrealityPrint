// Test-only frozen CPU artifact decoder and independent current-Page observer.
// No Camera, forecaster, Height builder, asset generation or authority mutation.
#pragma once
#include "slic3r/GUI/GpuSurfacePaint/Working/PersistentHierarchyWorkingRuntime.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/CanonicalPageReceipt.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/CompactDisplayCompile.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace Slic3r::GUI::StrictHeightK4Work {
using Json=nlohmann::json;
using Deadline=std::chrono::steady_clock::time_point;
namespace fs=std::filesystem;
inline constexpr const char* manifest_environment="GPU_PAINT_STRICT_HEIGHT_K4_WORK_MANIFEST";
inline constexpr uint32_t branch_bit=0x80000000u;
inline constexpr uint64_t root_nodes=262144u, root_words=1048576u, shared_cells=2000000u;
static_assert(sizeof(GpuPaintPersistentHierarchyWorkingSegmentGpuRecord)==64u);
static_assert(sizeof(GpuPaintSparseFixedPointRootGpuRecord)==64u);
struct Failure : std::runtime_error { using std::runtime_error::runtime_error; };
inline void need(bool ok,const char* reason) { if(!ok)throw Failure(reason); }
inline void time_left(Deadline deadline) { need(std::chrono::steady_clock::now()<deadline,"K4_shared_30s_deadline"); }
inline uint64_t u64(const Json& j)
{
    need(j.is_number_integer() && (j.is_number_unsigned() || j.get<int64_t>()>=0),"K4_uint_type");
    return j.get<uint64_t>();
}
inline uint32_t u32(const Json& j) { const auto n=u64(j);need(n<=UINT32_MAX,"K4_u32_range");return uint32_t(n); }
inline int32_t i32(const Json& j)
{
    need(j.is_number_integer(),"K4_i32_type");
    if(j.is_number_unsigned())need(j.get<uint64_t>()<=uint64_t(INT32_MAX),"K4_i32_range");
    const auto n=j.get<int64_t>();need(n>=INT32_MIN && n<=INT32_MAX,"K4_i32_range");return int32_t(n);
}
inline std::string text(const Json& j) { need(j.is_string(),"K4_string_type");return j.get<std::string>(); }
inline bool hex_string(const std::string& s,size_t width)
{ return s.size()==width && std::all_of(s.begin(),s.end(),[](char c){return(c>='0'&&c<='9')||(c>='a'&&c<='f');}); }
inline void false_claims(const Json& j)
{
    for(const auto* key:{"accepted_input_verified","production_work_soundness_verified","I1_verified","N1_verified","strict_scale_qualified"})
        need(j.at(key).is_boolean() && !j.at(key).get<bool>(),"K4_conditional_claims_must_remain_false");
}
inline uint64_t checked_add(uint64_t a,uint64_t b)
{ need(b<=UINT64_MAX-a,"K4_count_overflow");return a+b; }
inline uint64_t weighted(uint64_t a,uint64_t b,uint64_t n)
{ need(!n || b<=(UINT64_MAX-a)/n,"K4_count_overflow");return a+b*n; }
inline std::string fnv64(const std::string& bytes)
{
    uint64_t v=14695981039346656037ull;
    for(unsigned char c:bytes){v^=c;v*=1099511628211ull;}
    std::ostringstream out;out<<std::hex<<std::setfill('0')<<std::setw(16)<<v;return out.str();
}
inline std::string read_binary(const fs::path& path,size_t cap,Deadline deadline)
{
    need(path.is_absolute() && fs::is_regular_file(path) && !fs::is_symlink(fs::symlink_status(path)),"K4_plain_absolute_file");
    const auto bytes=fs::file_size(path);need(bytes>0u && bytes<=cap,"K4_file_size_limit");
    std::ifstream in(path,std::ios::binary);need(bool(in),"K4_file_open");
    std::string out;out.reserve(size_t(bytes));std::array<char,65536> buffer{};
    while(out.size()<bytes){
        time_left(deadline);
        const auto remaining=size_t(bytes)-out.size();
        const auto count=std::min(buffer.size(),remaining);
        in.read(buffer.data(),std::streamsize(count));const auto got=size_t(in.gcount());
        need(got<=remaining && got<=cap-out.size(),"K4_file_growth_or_cap");
        out.append(buffer.data(),got);
        if(got<count)break;
    }
    // Read at most one byte beyond the original length and never append it.
    // Concurrent growth therefore cannot allocate beyond the admitted payload.
    time_left(deadline);char probe=0;in.read(&probe,1);
    need(in.gcount()==0 && in.eof() && out.size()==bytes,"K4_file_read_size");return out;
}
inline Json parse(const std::string& bytes)
{
    // Duplicate keys must not be silently overwritten by JSON's object map.
    std::vector<std::vector<std::string>> keys;
    auto callback=[&](int,nlohmann::json::parse_event_t event,Json& value){
        if(event==Json::parse_event_t::object_start)keys.emplace_back();
        if(event==Json::parse_event_t::key){auto key=text(value);need(!keys.empty(),"K4_JSON_key_scope");
            need(std::find(keys.back().begin(),keys.back().end(),key)==keys.back().end(),"K4_duplicate_JSON_key");keys.back().push_back(std::move(key));}
        if(event==Json::parse_event_t::object_end){need(!keys.empty(),"K4_JSON_object_scope");keys.pop_back();}
        return true;
    };
    return Json::parse(bytes,callback);
}
struct Artifact { Json declared; std::string bytes; };
inline Artifact artifact(const Json& pin,Deadline deadline,size_t cap=128u<<20u)
{
    need(hex_string(text(pin.at("sha256")),64u),"K4_declared_external_SHA256");
    need(text(pin.at("fingerprint_algorithm"))=="fnv1a64_binary_v1" &&
        hex_string(text(pin.at("fingerprint")),16u),"K4_read_fingerprint_schema");
    Artifact out{pin,read_binary(fs::path(text(pin.at("path"))),cap,deadline)};
    need(out.bytes.size()==u64(pin.at("bytes")) && fnv64(out.bytes)==text(pin.at("fingerprint")),"K4_actual_read_fingerprint");
    return out;
}
inline void same_pin(const Json& a,const Json& b)
{
    need(text(a.at("path"))==text(b.at("path")) && u64(a.at("bytes"))==u64(b.at("bytes")) &&
        text(a.at("sha256"))==text(b.at("sha256")),"K4_CPU_output_pin_join");
}
template<class Record> Record record(const Json& j)
{
    static_assert(std::is_trivially_copyable_v<Record> && sizeof(Record)%4u==0u);
    need(j.is_array() && j.size()==sizeof(Record)/4u,"K4_wire_word_count");
    std::array<uint32_t,sizeof(Record)/4u> words{};
    for(size_t i=0;i<words.size();++i)words[i]=u32(j[i]);
    Record out{};std::memcpy(&out,words.data(),sizeof out);return out;
}
inline bool same_descriptor(const GpuPaintPersistentHierarchyWorkingSegmentGpuRecord& a,
    const GpuPaintPersistentHierarchyWorkingSegmentGpuRecord& b)
{return std::memcmp(&a,&b,sizeof a)==0;}

struct Signature {
    std::array<int32_t,3> z{};
    uint32_t facet=UINT32_MAX,multiplicity=0u,token=UINT32_MAX;
    uint64_t canonical=0u,raw_upper=0u,visits=0u;
    GpuPaintPersistentHierarchyWorkingSegmentGpuRecord descriptor;
    std::vector<uint32_t> words;
};
struct Input {
    char kind='?';uint32_t facets=0u,baseline_state=0u;
    SurfacePaintSparseStructuralSnapshotReceipt baseline;
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    std::array<Signature,2> signatures;
    std::array<int8_t,32> signature_for_facet{};
    uint64_t canonical=0u,raw_upper=0u,prefix=0u;
    std::string source_fingerprint;
};
struct Pair {
    Json manifest,read_evidence;
    std::string manifest_fingerprint;
    std::array<Input,2> input;
};
inline void validate_token_graph(const Signature& s,Deadline deadline)
{
    need(s.words.size()%4u==0u && s.words.size()<=root_words && s.words.size()/4u==s.canonical,"K4_token_C_count");
    need(s.visits>0u && s.visits<=root_nodes && s.visits<=shared_cells &&
        s.raw_upper==(s.visits-1u)/4u && (s.visits-1u)%4u==0u && s.canonical<=s.raw_upper,"K4_oracle_CU_visits");
    struct Frame{uint32_t token,depth;};std::vector<Frame> stack{{s.token,0u}};
    std::vector<uint8_t> seen(s.words.size()/4u,0u);uint64_t visits=0u,mixed=0u;
    while(!stack.empty()){
        time_left(deadline);const auto f=stack.back();stack.pop_back();
        need(++visits<=root_nodes && f.depth<=16u,"K4_token_tree_bound");
        if(!(f.token&branch_bit)){need(f.token<=64u,"K4_token_material");continue;}
        const uint32_t group=f.token&~branch_bit;
        need(f.depth<16u && group<seen.size() && !seen[group],"K4_token_index");seen[group]=1u;++mixed;
        std::array<uint32_t,4> child{};
        for(uint32_t k=0;k<4u;++k){child[k]=s.words[size_t(group)*4u+k];
            if(child[k]&branch_bit)need((child[k]&~branch_bit)>group,"K4_token_forward_tree");
            stack.push_back({child[k],f.depth+1u});}
        need(!(child[0]==child[1] && child[0]==child[2] && child[0]==child[3] && !(child[0]&branch_bit)),"K4_noncanonical_uniform_children");
    }
    need(mixed==s.canonical && std::find(seen.begin(),seen.end(),0u)==seen.end(),"K4_unreachable_token_words");
}
inline Input decode_case(const Json& c,char kind,Deadline deadline)
{
    Input out;out.kind=kind;out.facets=kind=='A'?16u:32u;out.baseline_state=kind=='A'?1u:0u;
    out.signature_for_facet.fill(-1);
    need(text(c.at("template"))==std::string(1,kind),"K4_template_order");
    const auto& source=c.at("source");
    need(source.at("ordered_indices").is_array() && source.at("ordered_indices").size()==out.facets,"K4_source_facet_count");
    const auto& vertices=source.at("vertices_f32_bits");need(vertices.is_array() && vertices.size()==(kind=='A'?16u:24u),"K4_source_vertex_count");
    for(const auto& v:vertices){need(v.is_array() && v.size()==3u,"K4_vertex_shape");for(const auto& b:v){const auto bits=u32(b);float f=0.f;
        std::memcpy(&f,&bits,sizeof f);need(std::isfinite(f),"K4_source_nonfinite");}}
    for(const auto& f:source.at("ordered_indices")){need(f.is_array()&&f.size()==3u,"K4_facet_shape");for(const auto& v:f)need(u32(v)<vertices.size(),"K4_facet_index");}
    need(text(c.at("source_fingerprint_algorithm"))=="fnv1a64_json_v1" &&
        text(c.at("source_fingerprint"))==fnv64(source.dump()),"K4_source_read_fingerprint");out.source_fingerprint=text(c.at("source_fingerprint"));
    const auto& b=c.at("cpu_baseline");SurfacePaintHierarchySnapshot baseline;
    baseline.snapshot_version=u32(b.at("snapshot_version"));
    const auto raw_default=u32(b.at("default_state"));
    need(raw_default==0u,"K4_actual_baseline_default");
    baseline.default_state=SurfacePaintState(raw_default);
    need(b.at("nodes").is_array() &&
        b.at("nodes").size()==(kind=='A'?16u:0u),"K4_actual_baseline_inventory");
    for(size_t i=0;i<b.at("nodes").size();++i){const auto& n=b.at("nodes")[i];need(n.is_array()&&n.size()==5u,"K4_baseline_node_shape");
        need(u32(n[0])==i && u32(n[1])==0u && u64(n[2])==0u && u32(n[3])==0u && u32(n[4])==1u,"K4_actual_baseline_value");
        SurfacePaintHierarchyNodeSnapshot value;value.key=surface_paint_root_cell_key(uint32_t(i));value.state=SurfacePaintState::Material1;baseline.nodes.push_back(value);}
    need(SurfacePaintSparseStructuralSnapshotReceipt::validate(baseline,out.baseline),"K4_actual_baseline_grammar");
    const auto& w=c.at("wire");out.wire.abi_version=u32(w.at("abi_version"));out.wire.target_state=u32(w.at("target_state"));
    need(out.wire.abi_version==kGpuPaintPersistentHierarchyWorkingAbiVersion && out.wire.target_state==2u,"K4_wire_target_or_ABI");
    need(w.at("descriptors_u32x16").is_array() && !w.at("descriptors_u32x16").empty() && w.at("descriptors_u32x16").size()<=32u,"K4_descriptor_count");
    need(w.at("roots_u32x16").is_array() && w.at("roots_u32x16").size()==(kind=='A'?12u:24u),"K4_full_admitted_root_count");
    for(const auto& j:w.at("roots_u32x16")){auto r=record<GpuPaintSparseFixedPointRootGpuRecord>(j);
        need(r.facet_id<out.facets && gpu_paint_sparse_fixed_point_root_is_valid(r),"K4_root_range_or_ABI");
        need(!r.ax&&!r.ay&&!r.bx&&!r.by&&!r.cx&&!r.cy,"K4_Height_root_dimension");out.wire.roots.push_back(r);}
    std::array<bool,32> covered{},facet_seen{};
    for(const auto& j:w.at("descriptors_u32x16")){auto d=record<GpuPaintPersistentHierarchyWorkingSegmentGpuRecord>(j);
        need(d.operation==uint32_t(GpuPaintWorkingOperation::HeightRange) && d.target_state==2u && d.relation_dimensions==3u &&
            d.sample_count==16u && !d.brush_end_q && d.inside_proof_enabled==1u && d.max_lod==16u && !d.reserved2 &&
            d.error_bound_u16==16384u && d.categorical_threshold_u16==32768u && d.root_count &&
            uint64_t(d.root_offset)+d.root_count<=out.wire.roots.size(),"K4_descriptor_Height_contract");
        for(uint32_t k=0;k<d.root_count;++k){const auto at=d.root_offset+k;const auto facet=out.wire.roots[at].facet_id;
            need(!covered[at]&&!facet_seen[facet],"K4_descriptor_overlap");covered[at]=facet_seen[facet]=true;}
        out.wire.segments.push_back(d);}
    need(std::all_of(covered.begin(),covered.begin()+out.wire.roots.size(),[](bool x){return x;}),"K4_wire_uncovered_roots");
    need(w.at("initial_frontier_u32x24").is_array() && w.at("initial_frontier_u32x24").empty(),"K4_Height_frontier_storage");
    need(w.at("initial_height_facets").is_array() && w.at("initial_height_facets").size()==out.wire.roots.size(),"K4_Height_frontier_count");
    std::array<bool,32> initial_seen{};
    for(const auto& f:w.at("initial_height_facets")){const auto id=u32(f);need(id<out.facets&&facet_seen[id]&&!initial_seen[id],"K4_Height_frontier_ids");initial_seen[id]=true;out.wire.initial_height_facets.push_back(id);}
    need(w.at("prefix_payload_hashes").is_array() && w.at("prefix_payload_hashes").size()==out.wire.segments.size(),"K4_prefix_state_count");
    for(const auto& h:w.at("prefix_payload_hashes"))out.wire.prefix_payload_hashes.push_back(u64(h));
    need(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(out.wire,uint32_t(out.wire.segments.size()),out.prefix) &&
        out.prefix==u64(w.at("actual_recomputed_prefix_hash")),"K4_actual_wire_prefix");
    // Reconstruct only the append bookkeeping of the frozen admitted payload.
    // No Height builder/classifier is called. The original wire remains const;
    // production checkpoint handling may later prove/rebase an exact suffix.
    const auto& coverage=c.at("segment").at("coverage");
    need(u32(coverage.at("sample_count"))==16u && u32(coverage.at("categorical_threshold_u16"))==32768u,
        "K4_actual_append_coverage");
    out.append.source_facet_count=out.facets;out.append.target_state=2u;
    out.append.coverage_pattern_version=u32(coverage.at("pattern_version"));
    out.append.coverage_sample_count=16u;out.append.coverage_threshold_u16=32768u;out.append.max_lod=16u;
    out.append.initialized=true;out.append.frontier_visit_epochs.assign(out.facets,0u);
    for(const auto facet:out.wire.initial_height_facets)out.append.frontier_visit_epochs[facet]=out.append.frontier_epoch;
    const auto& sample=c.at("sample");need(u32(sample.at("target"))==2u,"K4_sample_target");
    need(sample.at("region_present").is_boolean()&&!sample.at("region_present").get<bool>() &&
        u32(sample.at("cursor_type"))==uint32_t(TriangleSelector::HEIGHT_RANGE),"K4_sample_operation");
    need(u32(c.at("signature_count"))==2u && c.at("signatures").is_array()&&c.at("signatures").size()==2u,"K4_four_signature_count");
    for(uint32_t index=0;index<2u;++index){const auto& j=c.at("signatures")[index];auto& s=out.signatures[index];
        need(j.at("z").is_array()&&j.at("z").size()==3u,"K4_signature_z_shape");for(size_t k=0;k<3u;++k)s.z[k]=i32(j.at("z")[k]);
        s.facet=u32(j.at("facet"));s.multiplicity=u32(j.at("multiplicity_K4"));
        need(s.facet<out.facets && s.multiplicity==(kind=='A'?(index?4u:8u):12u),"K4_signature_binding");
        s.canonical=u64(j.at("canonical_mixed"));s.raw_upper=u64(j.at("raw_refinement_upper"));s.visits=u64(j.at("visited_cells"));
        need(u32(j.at("oracle_status"))==1u,"K4_oracle_not_complete");s.token=u32(j.at("root_token"));
        need(j.at("token_words").is_array()&&j.at("token_words").size()<=root_words,"K4_token_word_limit");
        for(const auto& word:j.at("token_words"))s.words.push_back(u32(word));
        for(const auto* flag:{"accepted_input_verified","production_work_soundness_verified","strict_scale_qualified"})
            need(j.at(flag).is_boolean()&&!j.at(flag).get<bool>(),"K4_oracle_cannot_award_authority");
        s.descriptor=record<GpuPaintPersistentHierarchyWorkingSegmentGpuRecord>(j.at("actual_descriptor_u32x16"));
        uint32_t found=0u;for(const auto& d:out.wire.segments)for(uint32_t k=0;k<d.root_count;++k){
            const auto& r=out.wire.roots[d.root_offset+k];if(r.facet_id==s.facet){need(same_descriptor(d,s.descriptor)&&s.z==std::array<int32_t,3>{{r.az,r.bz,r.cz}},"K4_signature_actual_descriptor");++found;}}
        need(found==1u,"K4_signature_representative_not_unique");validate_token_graph(s,deadline);
        uint32_t multiplicity=0u;for(const auto& r:out.wire.roots)if(s.z==std::array<int32_t,3>{{r.az,r.bz,r.cz}}){
            need(out.signature_for_facet[r.facet_id]==-1,"K4_signature_overlap");out.signature_for_facet[r.facet_id]=int8_t(index);++multiplicity;}
        need(multiplicity==s.multiplicity,"K4_signature_multiplicity");
        out.canonical=weighted(out.canonical,s.canonical,s.multiplicity);out.raw_upper=weighted(out.raw_upper,s.raw_upper,s.multiplicity);
    }
    for(const auto& r:out.wire.roots)need(out.signature_for_facet[r.facet_id]>=0,"K4_unclassified_reached_root");
    need(out.canonical==u64(c.at("canonical_mixed_K4")) && out.raw_upper==u64(c.at("raw_refinement_upper_K4")) &&
        out.canonical%4u==0u && out.raw_upper%4u==0u && out.canonical/4u==u64(c.at("canonical_mixed_per_component")) &&
        out.raw_upper/4u==u64(c.at("raw_refinement_upper_per_component")),"K4_weighted_CU_binding");
    return out;
}

// Future real-data controls. No synthetic positive can certify the native path.
inline void decoder_rejection_controls(const Json& actual,char kind,Deadline deadline)
{
    const auto rejects=[&](Json j,const char* reason){bool rejected=false;
        try{(void)decode_case(j,kind,deadline);}catch(const Failure& e){rejected=std::string(e.what())==reason;}
        need(rejected,"K4_decoder_negative_did_not_reject_at_expected_boundary");};
    auto j=actual;j["cpu_baseline"]["default_state"]=256u;rejects(j,"K4_actual_baseline_default");
    j=actual;j["wire"]["target_state"]=3u;rejects(j,"K4_wire_target_or_ABI");
    j=actual;j["sample"]["target"]=3u;rejects(j,"K4_sample_target");
    j=actual;j["wire"]["descriptors_u32x16"][0][14]=0u;rejects(j,"K4_descriptor_Height_contract");
    j=actual;j["wire"]["roots_u32x16"][0][3]=uint32_t(kind=='A'?16u:32u);rejects(j,"K4_root_range_or_ABI");
    j=actual;j["source"]["ordered_indices"].erase(j["source"]["ordered_indices"].end()-1);rejects(j,"K4_source_facet_count");
    j=actual;j["signatures"][0]["canonical_mixed"]=true;rejects(j,"K4_uint_type");
}

inline std::unique_ptr<Pair> load_requested(Deadline deadline)
{
    const char* env=std::getenv(manifest_environment);if(!env)return {};
    need(*env!='\0',"K4_requested_manifest_missing");const fs::path path(env);
    auto pair=std::make_unique<Pair>();const auto raw=read_binary(path,128u<<10u,deadline);pair->manifest_fingerprint=fnv64(raw);
    const auto manifest=parse(raw);pair->manifest=manifest;
    need(text(manifest.at("schema"))=="strict_height_K4_WORK_qualification_manifest_v1","K4_manifest_schema");
    const auto source_sha=text(manifest.at("official_source_manifest_sha256"));need(hex_string(source_sha,64u),"K4_source_sha_schema");
    const auto& pins=manifest.at("artifacts");
    const auto pre=artifact(pins.at("pre_K4_input"),deadline),result=artifact(pins.at("conditional_result"),deadline),
        complete=artifact(pins.at("controls_complete"),deadline),cpu=artifact(pins.at("owned_CPU_exit"),deadline,1u<<20u),
        a=artifact(pins.at("A_K4_seed"),deadline),b=artifact(pins.at("B_K4_seed"),deadline);
    const auto pj=parse(pre.bytes),rj=parse(result.bytes),cj=parse(complete.bytes),ej=parse(cpu.bytes);
    need(text(pj.at("schema"))=="strict_height_pre_K4_inputs_v1" && text(pj.at("status"))=="ready_conditional_inputs_only" &&
        u64(pj.at("forecast_calls"))==0u && pj.at("K4_written").is_boolean()&&!pj.at("K4_written").get<bool>(),"K4_pre_input_not_established");false_claims(pj);
    need(text(pj.at("context").at("clip_provenance"))=="predeclared_source_condition" &&
        pj.at("observed_GUI_clip_available").is_boolean()&&!pj.at("observed_GUI_clip_available").get<bool>(),"K4_clip_not_GUI_observation");
    need(text(rj.at("schema"))=="strict_height_K4_conditional_result_v1"&&text(rj.at("status"))=="ConditionalComplete","K4_conditional_result_schema");false_claims(rj);
    need(u64(rj.at("signature_cell_visits"))<=shared_cells && u64(rj.at("limits").at("shared_cells"))==shared_cells &&
        u64(rj.at("limits").at("per_root_nodes"))==root_nodes && u64(rj.at("limits").at("per_root_words"))==root_words,"K4_original_oracle_caps");
    const auto& receipt=rj.at("pre_K4_input").at("receipt");need(text(receipt.at("path"))==text(pre.declared.at("path")) &&
        u64(receipt.at("bytes"))==pre.bytes.size() && text(receipt.at("fingerprint"))==fnv64(pre.bytes) &&
        text(rj.at("pre_K4_input").at("configuration_fingerprint"))==text(pj.at("configuration_fingerprint")) &&
        rj.at("pre_K4_input").at("context").dump()==pj.at("context").dump(),"K4_pre_input_receipt_join");
    need(text(cj.at("schema"))=="strict_height_forecaster_controls_v1"&&text(cj.at("status"))=="conditional_CPU_controls_completed" &&
        cj.at("result_scope_retired").is_boolean()&&cj.at("result_scope_retired").get<bool>()&&u64(cj.at("forecast_positive_calls"))==1u,"K4_CPU_controls_incomplete");
    const auto& cr=cj.at("conditional_result");need(text(cr.at("path"))==text(result.declared.at("path")) &&
        u64(cr.at("bytes"))==result.bytes.size()&&text(cr.at("fingerprint"))==fnv64(result.bytes),"K4_controls_result_join");
    need(text(ej.at("schema"))=="strict_height_forecaster_owned_CPU_exit_v1" && text(ej.at("status"))=="completed_forecaster_CPU_once" &&
        u64(ej.at("exit_code"))==0u && ej.at("timed_out").is_boolean()&&!ej.at("timed_out").get<bool>() &&
        u64(ej.at("owned_pid"))>0u && text(ej.at("official_source_manifest_sha256"))==source_sha,"K4_actual_owned_CPU_exit");
    const auto& command=ej.at("command");need(command.is_array()&&command.size()==6u&&
        text(command[1])=="--strict-height-cpu-forecast-v1" && text(command[2])==text(pj.at("resources")) &&
        text(command[3])==text(pj.at("seed_data")) && text(command[5])==text(pre.declared.at("path")),"K4_actual_CPU_command");
    need(fs::path(text(command[0])).is_absolute()&&fs::path(text(command[2])).is_absolute()&&
        fs::path(text(command[3])).is_absolute()&&fs::path(text(command[4])).is_absolute()&&
        fs::path(text(command[5])).is_absolute()&&hex_string(text(ej.at("executable_sha256")),64u),"K4_CPU_executable_pin");
    for(const auto* key:{"pre_K4_input","conditional_result","controls_complete","A_K4_seed","B_K4_seed"})same_pin(pins.at(key),ej.at("artifacts").at(key));
    need(rj.at("cases").is_array()&&rj.at("cases").size()==2u,"K4_exact_two_cases");
    uint64_t visits=0u;
    for(size_t index=0;index<2u;++index){const auto& c=rj.at("cases")[index];const auto& seed=index?b:a;
        const auto& fp=c.at("K4_3mf");need(text(fp.at("path"))==text(seed.declared.at("path"))&&u64(fp.at("bytes"))==seed.bytes.size()&&
            text(fp.at("fingerprint"))==fnv64(seed.bytes),"K4_actual_seed_read_join");
        need(fs::path(text(fp.at("path"))).parent_path()==fs::path(text(command[4])) &&
            fs::path(text(fp.at("path"))).filename()==(index?"B-K4.3mf":"A-K4.3mf")&&
            fs::path(text(result.declared.at("path"))).parent_path()==fs::path(text(command[4])),"K4_CPU_output_directory_join");
        pair->input[index]=decode_case(c,index?'B':'A',deadline);decoder_rejection_controls(c,index?'B':'A',deadline);
        for(const auto& s:pair->input[index].signatures)visits=checked_add(visits,s.visits);
    }
    need(visits==u64(rj.at("signature_cell_visits"))&&visits<=shared_cells,"K4_shared_signature_visit_join");
    pair->read_evidence={{"manifest_path",path.generic_string()},{"manifest_fnv1a64",pair->manifest_fingerprint},
        {"authentication","external_immutable_SHA256_bookends_required_not_reimplemented_in_CPP"},{"actual_file_read_checks","bytes_and_fnv1a64"},
        {"declared_SHA256_pins",pins},{"official_source_manifest_sha256",source_sha},{"CPU_positive_calls",1},{"decoder_controls_per_case",7}};
    return pair;
}

inline uint32_t expected_at(const Input& in,uint32_t facet,const SurfacePaintCellKey& key)
{
    need(facet<in.facets&&key.facet_id==facet&&key.level<=16u,"K4_actual_canonical_key");const auto index=in.signature_for_facet[facet];
    uint32_t token=index<0?in.baseline_state:in.signatures[size_t(index)].token;
    for(uint16_t depth=1u;depth<=key.level;++depth){need(index>=0&&(token&branch_bit),"K4_actual_node_below_expected_uniform");
        SurfacePaintChild child;need(surface_paint_cell_child_at_depth(key,depth,child),"K4_actual_child_key");
        token=in.signatures[size_t(index)].words[size_t(token&~branch_bit)*4u+uint32_t(child)];}
    return token;
}
inline Json observe_actual(const std::shared_ptr<const GpuPaintCanonicalPageReceipt>& receipt,const Input& in,Deadline deadline)
{
    need(receipt&&receipt->valid()&&receipt->authority_eligible()&&receipt->root_count()==in.facets&&
        receipt->default_state()==SurfacePaintState::Unpainted,"K4_actual_terminal_receipt");
    const auto archive=receipt->archive();need(archive!=nullptr,"K4_actual_terminal_archive");
    std::array<uint32_t,32> facets{};for(uint32_t i=0;i<in.facets;++i)facets[i]=i;
    std::array<bool,32> seen{};std::array<uint64_t,32> canonical{};bool mismatch=false;
    std::atomic<bool> cancelled{false};
    GpuPaintRootFragmentPrewarmOptions options;options.resident_facets=facets.data();options.resident_facet_count=in.facets;
    options.max_metadata_visits=size_t(in.facets)*6u;
    options.current_root_consumer=[&](const SurfacePaintHierarchySnapshot& actual,uint32_t facet,bool){
        bool matched=false;
        try{time_left(deadline);need(facet<in.facets&&surface_paint_hierarchy_snapshot_is_valid(actual)&&
            actual.default_state==SurfacePaintState::Unpainted,"K4_actual_root_snapshot");
            const auto index=in.signature_for_facet[facet];const uint64_t expected_mixed=index<0?0u:in.signatures[size_t(index)].canonical;
            const uint32_t root_token=index<0?in.baseline_state:in.signatures[size_t(index)].token;
            const uint64_t count=expected_mixed?4u*expected_mixed+1u:(root_token?1u:0u);
            need(actual.nodes.size()==count,"K4_actual_canonical_node_count");uint64_t mixed=0u;
            for(const auto& node:actual.nodes){time_left(deadline);const auto token=expected_at(in,facet,node.key);
                need(node.kind==((token&branch_bit)?SurfacePaintHierarchyNodeKind::Mixed:SurfacePaintHierarchyNodeKind::Uniform) &&
                    node.state==((token&branch_bit)?SurfacePaintState::Invalid:SurfacePaintState(token)),"K4_actual_categorical_node_diff");
                mixed+=node.kind==SurfacePaintHierarchyNodeKind::Mixed;}
            need(mixed==expected_mixed,"K4_actual_canonical_M_diff");
            if(seen[facet])need(canonical[facet]==mixed,"K4_duplicate_current_root_diff");
            seen[facet]=true;canonical[facet]=mixed;matched=true;
        }catch(...){mismatch=true;cancelled.store(true,std::memory_order_relaxed);}
        return matched;
    };
    GpuPaintPageMaterializationReport projection;
    const bool projected=receipt->prewarm_root_fragments(0u,size_t(in.facets)*6u,&cancelled,root_nodes,&projection,nullptr,{},options);
    need(projected&&!mismatch&&std::all_of(seen.begin(),seen.begin()+in.facets,[](bool x){return x;}),"K4_complete_actual_canonical_consumer");
    time_left(deadline);uint64_t actual_M=0u;for(uint32_t f=0;f<in.facets;++f)actual_M=checked_add(actual_M,canonical[f]);
    need(actual_M==in.canonical,"K4_actual_whole_canonical_M");
    // All keys below are physical addresses in THIS immutable archive, not
    // semantic identities and not a compact-deduplicated renderer producer G.
    GpuPaintArchiveReadCursor reader(*archive);SurfacePaintHostVector<uint64_t> raw_keys;
    Json roots=Json::array();uint64_t raw_logical=0u,total_visits=0u;
    for(uint32_t facet=0;facet<in.facets;++facet){time_left(deadline);
        // The sealed receipt's actual default is the production implicit-root
        // rule; the reader never supplies an expected oracle value as actual.
        GpuPaintArchiveNode initial{{uint32_t(receipt->default_state()),1u,UINT32_MAX,0u}};
        if(const auto* root=archive->root(facet))initial=root->node;
        const auto index=in.signature_for_facet[facet];
        const auto expected=index<0?in.baseline_state:in.signatures[size_t(index)].token;
        struct Frame{GpuPaintArchiveNode node;uint32_t depth,expected;};std::vector<Frame> stack{{initial,0u,expected}};
        uint64_t logical=0u,visits=0u;uint32_t max_material=0u;
        const uint64_t upper=index<0?0u:in.signatures[size_t(index)].raw_upper;
        while(!stack.empty()){time_left(deadline);const auto frame=stack.back();stack.pop_back();need(frame.depth<=16u&&visits<root_nodes,"K4_actual_raw_root_bound");
            GpuPaintArchivePage page{};bool branch=false;const char* why="none";
            need(read_compact_display_node(reader,frame.node,frame.depth,max_material,page,branch,cancelled,visits,why),why);
            if(!branch){need(!(frame.expected&branch_bit)&&frame.node[0]==frame.expected,"K4_actual_raw_categorical_diff");continue;}
            need(frame.depth<16u&&++logical<=upper,"K4_actual_raw_U_violation");
            raw_keys.push_back((uint64_t(frame.node[2])<<32u)|frame.node[3]);
            for(uint32_t child=0u;child<4u;++child){const size_t at=size_t(child)*4u;
                // A raw branch may refine an already Uniform canonical cell.
                // Its leaves must still have that exact state; no Mixed/raw
                // layout or group count is substituted for canonical output.
                const auto token=(frame.expected&branch_bit)?
                    in.signatures[size_t(index)].words[size_t(frame.expected&~branch_bit)*4u+child]:frame.expected;
                stack.push_back({GpuPaintArchiveNode{{page[at],page[at+1u],page[at+2u],page[at+3u]}},frame.depth+1u,token});}}
        need(canonical[facet]<=logical,"K4_actual_raw_lower_than_canonical");
        raw_logical=checked_add(raw_logical,logical);total_visits=checked_add(total_visits,visits);
        roots.push_back({{"facet",facet},{"actual_canonical_M",canonical[facet]},{"actual_raw_logical_groups",logical},{"actual_raw_node_visits",visits},{"max_material",max_material}});
    }
    std::sort(raw_keys.begin(),raw_keys.end());const auto end=std::unique(raw_keys.begin(),raw_keys.end());
    const uint64_t unique=uint64_t(end-raw_keys.begin());need(raw_logical<=in.raw_upper&&unique<=raw_logical,"K4_actual_raw_count_relation");
    time_left(deadline);
    return {{"template",std::string(1,in.kind)},{"source_facets",in.facets},{"wire_prefix",in.prefix},
        {"actual_canonical_M",actual_M},{"frozen_conditional_C",in.canonical},{"frozen_unfolded_raw_U",in.raw_upper},
        {"actual_raw_logical_groups",raw_logical},{"actual_raw_unique_physical_groups",unique},{"actual_raw_alias_visits",raw_logical-unique},
        {"raw_identity_domain","this_sealed_immutable_archive_slot_generation"},{"raw_node_visits",total_visits},{"roots",roots},
        {"renderer_compact_dedup_G_available",false},{"actual_all_roots_exact_canonical_match",true},
        {"actual_raw_categorical_relation_matched",true}};
}
} // namespace Slic3r::GUI::StrictHeightK4Work
