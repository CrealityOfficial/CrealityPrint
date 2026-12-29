#pragma once
#include "libslic3r/SurfacePaint/SurfacePaintArea.hpp"
#include "CpuPagePhysical.hpp"
#include "CpuPagePredicate.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Operations/RegionEdit.hpp"
#include <memory>
#include <set>

namespace Slic3r::GUI::PageFill::cpu_sparse {
struct GapStats : detail::PhysicalTraversalStats {
    uint64_t scanned_roots=0,small_components=0,excluded_prefixes=0,leaves=0,contacts=0;
    uint64_t enumerated_nodes=0,component_leaves=0;
    uint64_t enumeration_batches=0,enumeration_reloads=0;
    uint64_t skipped_uniform_roots=0;
    uint64_t work_peak_bytes=0,mixed_peak_bytes=0;
};
struct GapComponent { uint32_t first=0,count=0,target=0;float area=0.f; };
struct GapOptions {
    float maximum=5.f;
    Matrix3d area_transform = Matrix3d::Identity();
    uint64_t cache_limit_bytes=32ull<<20;
    uint32_t token_reset_groups=32768u;
    // Copied once on success or exception unwind. The caller owns this on the
    // producer thread; it is not a concurrent progress polling interface.
    GapStats* progress=nullptr;
};

namespace gap_detail {
constexpr uint64_t TaskLimit=128ull<<20,CacheLimit=32ull<<20;
// Standard-vector payloads outlive the producer thread. Publishing transfers
// the private quota charge, while retaining the global charge until deletion.
class Charge {
public:
    Charge()=default;
    Charge(const Charge&)=delete;
    Charge& operator=(const Charge&)=delete;
    ~Charge() { release(bytes); }
    void acquire(uint64_t count) {
        detail::require(!detached && count<=SIZE_MAX,"Gap charge cannot grow after publication");
        surface_paint_host_memory().acquire(size_t(count),SurfacePaintHostMemoryKind::Scratch);bytes+=count;
    }
    void release(uint64_t count) noexcept {
        auto*& current=surface_paint_host_memory_scope();auto* saved=current;
        if(detached)current=nullptr;
        surface_paint_host_memory().release(size_t(count),SurfacePaintHostMemoryKind::Scratch);
        current=saved;bytes-=count;
    }
    void publish() noexcept {
        if(detached)return;
        if(auto* scope=surface_paint_host_memory_scope())scope->released(bytes);
        detached=true;
    }
    uint64_t bytes=0;
private:
    bool detached=false;
};
inline SurfacePaintHostMemoryScope& quota() {
    auto* scope=surface_paint_host_memory_scope();
    detail::require(scope && scope->valid && scope->limit_bytes<=TaskLimit,"Gap requires a bounded Host task scope");
    return *scope;
}
struct Progress {
    GapStats& stats;GapStats* sink;Source& source;
    ~Progress() noexcept {
        if(auto* scope=surface_paint_host_memory_scope())stats.work_peak_bytes=scope->peak_bytes;
        try {stats.token_groups_peak=std::max(stats.token_groups_peak,uint64_t(source.group_count()));}catch(...){}
        if(sink)*sink=stats;
    }
};
template<class T>
void grow(std::vector<T>& vector,size_t count,Charge& charge,uint64_t cache_limit)
{
    if(count<=vector.capacity())return;
    detail::require(count<=UINT32_MAX,"Gap cache entry count limit");
    const size_t wanted=std::max(count,vector.capacity()?vector.capacity()*2u:size_t(16u));
    const uint64_t old=vector.capacity()?uint64_t(vector.capacity())*sizeof(T)+32u:0u;
    const uint64_t planned=uint64_t(wanted)*sizeof(T)+32u;
    detail::require(planned<=cache_limit && charge.bytes-old<=cache_limit-planned,"Gap complete cache budget");
    // Charge old/new overlap before allocation; reserve is exact on supported
    // standard libraries, but any unexpected larger capacity rejects safely.
    charge.acquire(planned);
    try { vector.reserve(wanted); }
    catch(...) {charge.release(planned);throw;}
    const uint64_t actual=uint64_t(vector.capacity())*sizeof(T)+32u;
    if(actual>planned) {
        // Keep the unexpected allocation covered until destruction, or fail
        // its admission without publishing this private candidate.
        charge.acquire(actual-planned);
    } else charge.release(planned-actual);
    charge.release(old);
    detail::require(charge.bytes<=cache_limit,"Gap complete cache capacity");
}
}

struct GapAnalysis {
    GapAnalysis() { charge.acquire(sizeof(GapAnalysis)+256u); }
    ~GapAnalysis() {
        std::vector<Key>().swap(members);std::vector<GapComponent>().swap(components);
    }
    GapAnalysis(const GapAnalysis&)=delete;
    GapAnalysis& operator=(const GapAnalysis&)=delete;
    uint64_t accounted_bytes() const noexcept {return charge.bytes;}
    std::vector<Key> members;
    std::vector<GapComponent> components;
    SourceCacheIdentity identity;
    GapStats stats;
    uint32_t facets=0;
    float maximum=5.f;
    // Internal publication bookkeeping, not a second source of paint truth.
    gap_detail::Charge charge;
};

namespace gap_detail {
template<class Check>
class Analysis {
public:
    Analysis(Source& source,const TriangleMesh& mesh,Check& check,GapAnalysis& output,GapOptions options)
        :source(source),check(check),output(output),options(options),geometry(mesh,-1.f,{},false)
    {
        fixed.acquire(16384u); // Pending enumeration frames plus physical-contact/control stacks.
        batch.reserve(4096u);
        flags.resize((uint64_t(source.facets())+3u)/4u,0u);
    }
    void run() {
        for(uint32_t root=0u;root<source.facets();++root) {
            checkpoint();
            if((flag(root)&UniformExcluded)!=0u) {
                // This bit is written only for a witnessed physical depth-zero
                // leaf in a connected non-candidate proof of this same source.
                set_flag(root,Done);++output.stats.scanned_roots;++output.stats.leaves;
                ++output.stats.skipped_uniform_roots;continue;
            }
            // Only the prefetch traversal borrows Page tokens. Components may
            // reset them, so pending mixed frames keep a key and reload later.
            struct Pending { Key key;uint32_t token;bool valid;SplitTrail trail{}; };
            std::array<Pending,94> stack{};size_t count=1u;
            stack[0]={{root,0u,0u,0u},source.root_token(root),true};
            while(count) {
                batch.clear();
                while(count && batch.size()<4096u) {
                    checkpoint();auto frame=stack[--count];++output.stats.enumerated_nodes;
                    if(!frame.valid) {
                        frame.token=detail::physical_token(source,frame.key);
                        ++output.stats.enumeration_reloads;
                    }
                    if(frame.token>kSurfacePaintMaterialCount) {
                        detail::require((frame.token&0x80000000u)!=0u &&
                            (frame.token&0x7fffffffu)<source.group_count(),"Gap invalid enumeration group");
                        detail::require(frame.key[3]<31u && count+4u<=stack.size(),"Gap enumeration depth limit");
                        const auto children=source.children(frame.token&0x7fffffffu);
                        const auto split=detail::row_split(children);frame.trail.set(frame.key[3],split);
                        for(uint32_t child=0;child<surface_paint_subdivision_child_count(split);++child) {
                            const auto path=detail::path(frame.key)|(uint64_t(child)<<(2u*frame.key[3]));
                            stack[count++]={{root,uint32_t(path),uint32_t(path>>32u),frame.key[3]+1u},children[child],true,frame.trail};
                        }
                    } else {
                        ++output.stats.leaves;batch.push_back({frame.key,frame.token,frame.trail});
                    }
                }
                for(size_t i=0u;i<count;++i) {
                    checkpoint();if(stack[i].token>kSurfacePaintMaterialCount)stack[i].valid=false;
                }
                detail::physical_token_boundary(source,options.token_reset_groups,output.stats);
                ++output.stats.enumeration_batches;
                for(const auto& leaf:batch) {
                    checkpoint();if(classification(leaf.key)==Unknown)component(leaf.key,leaf.state,leaf.trail);
                }
            }
            set_flag(root,Done);
            auto first=excluded.lower_bound(Key{root,0u,0u,0u});
            while(first!=excluded.end() && (*first)[0]==root) {
                checkpoint();const auto before=quota().used_bytes;
                first=excluded.erase(first);mixed_bytes-=before-quota().used_bytes;
            }
            ++output.stats.scanned_roots;
        }
        detail::physical_token_boundary(source,options.token_reset_groups,output.stats,true);source.check();check();
        output.stats.small_components=output.components.size();
        output.stats.work_peak_bytes=quota().peak_bytes;
    }
private:
    enum : uint8_t {Done=1u,UniformExcluded=2u};
    enum Classification {Unknown,Small,NonCandidate};
    uint8_t flag(uint32_t root) const {return (flags[root/4u]>>(2u*(root%4u)))&3u;}
    void set_flag(uint32_t root,uint8_t value) {flags[root/4u]|=value<<(2u*(root%4u));}
    void checkpoint() {check();source.step();}
    Classification classification(const Key& key) const {
        if(cached.find(key)!=cached.end())return Small;
        if((flag(key[0])&Done)!=0u || (key[3]==0u && (flag(key[0])&UniformExcluded)!=0u) ||
            excluded.find(key)!=excluded.end())return NonCandidate;
        return Unknown;
    }
    void exclude_prefix() {
        for(const auto& member:members) {const auto& key=member.key;
            checkpoint();
            if((flag(key[0])&Done)!=0u)continue;
            if(key[3]==0u)set_flag(key[0],UniformExcluded);
            else {
                const auto before=quota().used_bytes;excluded.insert(key);
                mixed_bytes+=quota().used_bytes-before;
                output.stats.mixed_peak_bytes=std::max(output.stats.mixed_peak_bytes,mixed_bytes);
            }
        }
        ++output.stats.excluded_prefixes;
    }
    void component(const Key& seed,uint32_t material,const SplitTrail& seed_trail) {
        members.clear();visited.clear();members.push_back({seed,seed_trail});visited.insert(seed);
        double area=0.;uint32_t target=UINT32_MAX;bool rejected=false;
        for(size_t index=0u;index<members.size() && !rejected;++index) {
            checkpoint();const auto member=members[index];const Key key=member.key;++output.stats.component_leaves;
            const auto vertices=geometry.leaf_vertices({key[0],0,0,0});
            const auto triangle=detail::triangle(key,member.trail);
            const auto& a=triangle[0];const auto& b=triangle[1];const auto& c=triangle[2];
            const int64_t determinant=(b[0]-a[0])*(c[1]-a[1])-(c[0]-a[0])*(b[1]-a[1]);
            const double leaf_area=surface_paint_triangle_area(
                vertices[0].template cast<double>(), vertices[1].template cast<double>(),
                vertices[2].template cast<double>(), options.area_transform)*std::ldexp(double(determinant),-62);
            detail::require(std::isfinite(leaf_area) && leaf_area>=0.,"Gap nonfinite leaf area");
            area+=leaf_area;
            if(area>=double(options.maximum)) {rejected=true;break;}
            detail::physical_contacts(source,key,contacts,[&]{checkpoint();},[&](const detail::PhysicalContact& contact){
                ++output.stats.contacts;
                if(contact.state!=material)target=std::min(target,contact.state);
                else if(!rejected && visited.find(contact.key)==visited.end()) {
                    const auto state=classification(contact.key);
                    if(state==NonCandidate)rejected=true;
                    else {
                        detail::require(state!=Small,"Gap closed component has an unclassified same-color neighbor");
                        visited.insert(contact.key);members.push_back({contact.key,contact.trail});
                    }
                }
                return !rejected;
            },output.stats,options.token_reset_groups,&member.trail);
        }
        if(rejected || !(float(area)<options.maximum) || target==UINT32_MAX) {exclude_prefix();return;}
        detail::require(output.members.size()+members.size()<=UINT32_MAX,"Gap member range");
        for(const auto& member:members) {const auto& key=member.key;
            checkpoint();detail::require(key[3]<=kSurfacePaintMaxLevel,"Gap small component exceeds edit depth");
        }
        grow(output.members,output.members.size()+members.size(),output.charge,options.cache_limit_bytes);
        grow(output.components,output.components.size()+1u,output.charge,options.cache_limit_bytes);
        const GapComponent component{uint32_t(output.members.size()),uint32_t(members.size()),target,float(area)};
        for(const auto& member:members) {const auto& key=member.key;checkpoint();output.members.push_back(key);cached.insert(key);}
        output.components.push_back(component);
        output.stats.small_components=output.components.size();
    }
    Source& source;Check& check;GapAnalysis& output;GapOptions options;GeometryPredicate geometry;
    Charge fixed;
    SurfacePaintHostVector<uint8_t> flags;
    struct PhysicalLeaf {Key key;uint32_t state;SplitTrail trail;};
    static_assert(sizeof(PhysicalLeaf)==32u,"Gap enumeration leaf batch must remain bounded");
    SurfacePaintHostVector<PhysicalLeaf> batch;
    struct Member {Key key;SplitTrail trail;};
    SurfacePaintHostVector<Member> members;
    SurfacePaintHostVector<detail::PhysicalContact> contacts;
    std::unordered_set<Key,detail::KeyHash,std::equal_to<Key>,detail::Allocator<Key>> visited,cached;
    std::set<Key,std::less<Key>,detail::Allocator<Key>> excluded;
    uint64_t mixed_bytes=0u;
};
}

template<class Check>
std::shared_ptr<GapAnalysis> analyze_gaps(Source& source,const TriangleMesh& mesh,Check&& check,GapOptions options={})
{
    if(options.progress)*options.progress={};
    gap_detail::quota();check();source.check();
    detail::require(source.facets()>0u && source.facets()<UINT32_MAX && source.facets()==mesh.its.indices.size(),
        "Gap source/mesh root mismatch");
    detail::require(std::isfinite(options.maximum) && options.maximum>0.f && options.maximum<=5.f &&
        options.cache_limit_bytes<=gap_detail::CacheLimit && options.token_reset_groups>=1u &&
        options.token_reset_groups<=131072u,"Gap invalid maximum/cache/token budget");
    detail::require(options.area_transform.allFinite(), "Gap nonfinite area transform");
    auto output=std::make_shared<GapAnalysis>();
    gap_detail::Progress progress{output->stats,options.progress,source};
    detail::require(output->accounted_bytes()<=options.cache_limit_bytes,"Gap cache control budget");
    output->identity=source.cache_identity();output->facets=source.facets();output->maximum=options.maximum;
    {
        gap_detail::Analysis<std::remove_reference_t<Check>> traversal(source,mesh,check,*output,options);
        traversal.run();
    }
    source.check();check();output->charge.publish();return output;
}

namespace gap_detail {
struct Region final : GpuPaintRegionEdit {
    ~Region() {std::vector<GpuPaintRegionCell>().swap(cells);}
    Charge charge;
};
}
template<class Check>
std::shared_ptr<GpuPaintRegionEdit> make_gap_region(const GapAnalysis& analysis,float threshold,
    const SurfacePaintRevision& revision,Check&& check)
{
    const auto& scope=gap_detail::quota();check();
    detail::require(std::isfinite(threshold) && threshold>=0.f && threshold<=analysis.maximum &&
        analysis.stats.scanned_roots==analysis.facets,"Gap invalid threshold/incomplete analysis");
    size_t count=0u;
    for(const auto& component:analysis.components) {
        check();detail::require(component.first<=analysis.members.size() &&
            component.count<=analysis.members.size()-component.first && component.target<=kSurfacePaintMaterialCount &&
            std::isfinite(component.area) && component.area>=0.f,"Gap invalid cached component");
        if(component.area<threshold) {
            detail::require(component.count<=kGpuPaintPersistentHierarchyWorkingMaxRoots &&
                count<=kGpuPaintPersistentHierarchyWorkingMaxRoots-component.count,"Gap edit cell limit");
            count+=component.count;
        }
    }
    detail::require(count<=kGpuPaintPersistentHierarchyWorkingMaxRoots,"Gap edit cell limit");
    const uint64_t reservation=sizeof(gap_detail::Region)+256u+uint64_t(count)*sizeof(GpuPaintRegionCell)+32u;
    detail::require(analysis.accounted_bytes()<=gap_detail::TaskLimit &&
        reservation<=gap_detail::TaskLimit-analysis.accounted_bytes() &&
        scope.used_bytes<=gap_detail::TaskLimit-analysis.accounted_bytes()-reservation,"Gap analysis/output joint Host cap");
    auto output=std::make_shared<gap_detail::Region>();output->charge.acquire(reservation);
    output->base_revision=revision;output->cells.reserve(count);
    detail::require(output->cells.capacity()<=count,"Gap output capacity exceeds reservation");
    for(const auto& component:analysis.components)if(component.area<threshold) {
        for(size_t i=component.first;i<size_t(component.first)+component.count;++i) {
            check();const auto& key=analysis.members[i];
            detail::require(key[0]<analysis.facets && key[3]<=kSurfacePaintMaxLevel,"Gap invalid edit key");
            const SurfacePaintCellKey logical{key[0],uint16_t(key[3]),detail::path(key)};
            detail::require(surface_paint_cell_key_is_valid(logical),"Gap invalid edit path");
            output->cells.push_back({logical,component.target});
        }
    }
    std::sort(output->cells.begin(),output->cells.end(),[&](const auto& a,const auto& b){
        check();return a.key.facet_id!=b.key.facet_id?a.key.facet_id<b.key.facet_id:
            gpu_paint_region_morton_lo(uint32_t(a.key.child_path))<gpu_paint_region_morton_lo(uint32_t(b.key.child_path));});
    uint32_t facet=UINT32_MAX;GpuPaintRegionInterval previous{};
    for(const auto& cell:output->cells) {
        check();GpuPaintRegionInterval interval;
        detail::require(gpu_paint_region_key_interval(cell.key,interval) &&
            (facet!=cell.key.facet_id || previous.hi<interval.lo),"Gap overlapping edit cells");
        facet=cell.key.facet_id;previous=interval;
    }
    check();output->charge.publish();return output;
}
}
