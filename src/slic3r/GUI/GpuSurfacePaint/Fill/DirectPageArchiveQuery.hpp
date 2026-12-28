#pragma once

#include "CpuPageDirectQuery.hpp"
#include "CpuPagePredicate.hpp"
#include "CpuSparsePageSource.hpp"
#include "PageRegionSource.hpp"
#include "PageFillTopology.hpp"
#include "../Archive/CanonicalPageSource.hpp"
#include <optional>

namespace Slic3r::GUI::PageFill {

// Borrow the frozen current revision. Physical > cold > canonical provider
// precedence is shared with the precise reader; clipping retains precise fallback.
class DirectPageArchiveQuery final : public cpu_sparse::direct::Input {
    const PageRegionSource& m_source;
    cpu_sparse::GeometryPredicate m_predicate;
    const bool m_predicates;
    const float m_angle;
    mutable std::atomic<uint64_t> m_current_roots{0},m_physical_pages{0},m_cold_blocks{0},m_encoded_blocks{0},m_canonical_pages{0};
public:
    DirectPageArchiveQuery(const PageRegionSource& source, float angle,
        std::array<float,4> plane, bool predicates)
        : m_source(source), m_predicate(*source.geometry,angle,plane,false), m_predicates(predicates), m_angle(predicates ? angle : -1.f) {}

    cpu_sparse::direct::WholeFaceQuery whole_faces(cpu_sparse::direct::WholeFaceIndex& index) const {
        if (!m_source.baseline.archive || !cpu_sparse::direct::WholeFaceIndex::fits(m_source.baseline.root_count))
            return {};
        return {&index, m_source.baseline.root_count, m_angle};
    }

    void copy_decode_stats(cpu_sparse::direct::Stats& stats) const {
        stats.current_roots=m_current_roots.load();stats.physical_pages=m_physical_pages.load();
        stats.cold_blocks=m_cold_blocks.load();stats.encoded_blocks=m_encoded_blocks.load();
        stats.canonical_pages=m_canonical_pages.load();
    }
    cpu_sparse::direct::RootInfo describe(uint32_t facet) override
    {
        using cpu_sparse::direct::Unsupported;
        const auto& archive=*m_source.baseline.archive;
        if(facet>=archive.source_root_count)throw Unsupported("direct Page source facet range");
        const auto* root=archive.root(facet);
        if(!root)return {uint32_t(m_source.baseline.default_state),0u};
        const auto& node=root->node;
        if(!gpu_paint_sparse_node_tag_valid(node[1]))throw Unsupported("direct Page invalid root descriptor");
        if(gpu_paint_sparse_logical_tag(node[1])==1u && node[0]<=kSurfacePaintMaterialCount && node[2]==UINT32_MAX && node[3]==0u)
            return {node[0],0u};
        if((node[1]&7u)!=3u || node[0]!=255u || node[2]==UINT32_MAX || !node[3] || !root->blocks)
            throw Unsupported("direct Page unsupported root evidence");
        if(!archive.page_visit_counts_valid || !root->logical_digest.valid())
            throw Unsupported("direct Page missing current root census");
        uint64_t count=0;uint32_t previous=UINT32_MAX;
        for(const auto& block:*root->blocks) {
            if(!archive.has_block(block.block) || !block.page_visits ||
                (previous!=UINT32_MAX && block.block<=previous))
                throw Unsupported("direct Page invalid current root dependencies");
            previous=block.block;
            if(block.page_visits>=cpu_sparse::direct::branch-count)
                throw Unsupported("direct Page root group count");
            count+=block.page_visits;
        }
        // A semantic digest folds same-color subtrees; physical Page visits do not.
        // Bound the digest here and verify the exact physical census during decode.
        if(root->logical_digest.explicit_node_count>4u*count+1u)
            throw Unsupported("direct Page inconsistent current root census");
        if(!count || count>=cpu_sparse::direct::branch)
            throw Unsupported("direct Page root group count");
        return {cpu_sparse::direct::branch,uint32_t(count)};
    }

    cpu_sparse::Link neighbor(uint32_t facet,uint32_t edge) override
    {
        return cpu_sparse::page_topology_neighbor(*m_source.topology,facet,edge);
    }
    bool cross(uint32_t from,uint32_t to) override {return !m_predicates || m_predicate.cross(from,to);}
    void check() override {
        PageRegionSource::check(&m_source);
        const auto stats=surface_paint_host_memory().stats();
        cpu_sparse::PageSource::admit_host_budget(
            surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),stats.used_bytes),stats,
            ContourLimits::hover_host_bytes);
    }

    void decode(uint32_t facet,cpu_sparse::direct::Row* rows,uint32_t count,uint32_t base,
        const std::atomic<bool>& cancelled,cpu_sparse::direct::SharedLedger& ledger) const override
    {
        using namespace cpu_sparse::direct;
        const auto& archive=*m_source.baseline.archive;
        const auto* root=archive.root(facet);
        if(!root || !rows || !count || uint64_t(base)+count>=branch)
            throw Unsupported("direct Page mixed root range");
        // Destruction also participates in the captured session scope. In
        // particular an admission failure half-way through reserve must free
        // its earlier slots under the same ledger, including on worker threads.
        struct Reader {
            SharedLedger& ledger;
            const DirectPageArchiveQuery& query;
            std::optional<GpuPaintArchiveReadCursor> cursor;
            Reader(SharedLedger& l,const DirectPageArchiveQuery& q,const GpuPaintWorkingPageArchive& a)
                :ledger(l),query(q),cursor(std::in_place,a){}
            ~Reader(){
                // Failed/cancelled roots consumed these reads too.
                query.m_physical_pages.fetch_add(cursor->stats().materialized_pages,std::memory_order_relaxed);
                query.m_cold_blocks.fetch_add(cursor->stats().cold_blocks,std::memory_order_relaxed);
                query.m_encoded_blocks.fetch_add(cursor->stats().encoded_blocks,std::memory_order_relaxed);
                query.m_canonical_pages.fetch_add(cursor->stats().direct_canonical_pages,std::memory_order_relaxed);
                SharedLedger::Guard guard(ledger);cursor.reset();
            }
        } reader(ledger,*this,archive);
        uint32_t token=0,material=0;const char* reason=nullptr;
        const auto status=reader.cursor->emit_canonical_compact_root(*root,rows,count,base,token,material,cancelled,reason);
        if(cancelled.load(std::memory_order_relaxed))throw Cancelled();
        if(status==GpuPaintCanonicalCompactStatus::Complete) {
            if(token!=(branch|base))throw Unsupported("direct Page canonical root token");
            return;
        }
        if(status!=GpuPaintCanonicalCompactStatus::NotApplicable)
            throw Unsupported(reason?reason:"direct Page canonical decode failed");

        uint32_t written=0;bool cache_reserved=false;
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
        const auto checkpoint=[&] {
            if(cancelled.load(std::memory_order_relaxed))throw Cancelled();
            if(std::chrono::steady_clock::now()>=deadline)throw Unsupported("direct Page decode deadline");
            SharedLedger::Guard guard(ledger);ledger.check_locked(false);
        };
        const auto is_cold=[&](uint32_t block) {
            return (block>=archive.blocks.size() || !archive.blocks[block]) &&
                block<archive.cold_blocks.size() && archive.cold_blocks[block];
        };
        const bool has_cold=std::any_of(root->blocks->begin(),root->blocks->end(),
            [&](const auto& dependency){return is_cold(dependency.block);});
        // Permit a second pass over dependencies, but do not spend the entire
        // request deadline rereading cold blocks when a revision points backwards.
        const uint64_t cold_read_limit=2u*uint64_t(root->blocks->size())+8u;
        const auto validate=[&](const GpuPaintArchiveNode& node,uint32_t depth) {
            if(depth>=30u || written>=count || !gpu_paint_sparse_node_tag_valid(node[1]) || (node[1]&7u)!=3u || node[0]!=255u ||
                node[2]<archive.source_page_capacity || node[2]==UINT32_MAX || !node[3])
                throw Unsupported("direct Page invalid current branch/depth/count");
        };
        const auto uniform_child=[](const GpuPaintArchiveNode& node) {
            if(!gpu_paint_sparse_node_tag_valid(node[1]))
                throw Unsupported("direct Page invalid child tag");
            return (node[1]&7u)==1u && node[0]<=kSurfacePaintMaterialCount && node[2]==UINT32_MAX && node[3]==0u;
        };
        const auto read=[&](uint32_t slot,uint32_t generation,GpuPaintArchivePage& page) {
            const auto block=(slot-archive.source_page_capacity)/kGpuPaintArchivePagesPerBlock;
            if(!cache_reserved && is_cold(block)) {
                SharedLedger::Guard guard(ledger);
                ledger.check_locked(true,reader.cursor->cache_limit_bytes());
                reader.cursor->reserve_private_cache();cache_reserved=true;
            }
            const auto cold_before=reader.cursor->stats().cold_blocks;
            const bool loaded=reader.cursor->read_query_page(slot,page);
            if(reader.cursor->stats().cold_blocks!=cold_before) {
                checkpoint();
                if(reader.cursor->stats().cold_blocks>cold_read_limit)
                    throw Unsupported("direct Page cold read amplification");
            }
            if(!loaded || page[17]!=generation || (page[18]&7u)!=3u || page[19]!=0u)
                throw Unsupported("direct Page current payload/generation/kind");
        };
        if(has_cold) {
            // IDs are assigned on discovery, always after the parent. Process
            // their payloads in address order to keep verified cold reads local.
            // Unexpanded rows hold generation/depth until their Page is read.
            using Pending=std::array<uint32_t,2>; // Page slot, output row
            std::vector<Pending,ParallelAllocator<Pending>> pending{ParallelAllocator<Pending>(ledger)};
            pending.reserve(count);
            const auto later=[](const Pending& a,const Pending& b){return a>b;};
            const auto enqueue=[&](const GpuPaintArchiveNode& node,uint32_t depth) {
                validate(node,depth);const auto row=written++;
                rows[row]={node[3],depth,uint32_t(gpu_paint_sparse_subdivision(node[1])),0u};
                pending.push_back({node[2],row});std::push_heap(pending.begin(),pending.end(),later);
                return branch|(base+row);
            };
            enqueue(root->node,0u);
            uint32_t processed=0;
            while(!pending.empty()) {
                if((processed&1023u)==0u)checkpoint();
                std::pop_heap(pending.begin(),pending.end(),later);
                const auto entry=pending.back();pending.pop_back();
                const auto row=entry[1],generation=rows[row][0],depth=rows[row][1];
                GpuPaintArchivePage page;read(entry[0],generation,page);
                const auto split=static_cast<SurfacePaintSubdivision>(rows[row][2]);
                if(!gpu_paint_archive_padding_valid(page,split))throw Unsupported("direct Page invalid child padding");
                gpu_paint_compact_pad_row(rows[row].data(),split);
                for(uint32_t child=0;child<surface_paint_subdivision_child_count(split);++child) {
                    GpuPaintArchiveNode node{};std::copy_n(page.data()+4u*child,4u,node.data());
                    if(uniform_child(node))
                        rows[row][child]=node[0];
                    else rows[row][child]=enqueue(node,depth+1u);
                }
                ++processed;
            }
            if(processed!=written)throw Unsupported("direct Page pending census mismatch");
        } else {
            // Hot/lazy trees need no variable-size traversal workspace.
            struct Frame {GpuPaintArchivePage page;uint32_t row,next,arity;};
            std::array<Frame,31> stack{};uint32_t size=0;
            const auto push=[&](const GpuPaintArchiveNode& node) {
                validate(node,size);
                if((written&1023u)==0u)checkpoint();
                auto& frame=stack[size];read(node[2],node[3],frame.page);
                const auto split=gpu_paint_sparse_subdivision(node[1]);
                if(!gpu_paint_archive_padding_valid(frame.page,split))throw Unsupported("direct Page invalid child padding");
                frame.row=written++;frame.next=0;frame.arity=surface_paint_subdivision_child_count(split);++size;
                gpu_paint_compact_pad_row(rows[frame.row].data(),split);
                return branch|(base+frame.row);
            };
            push(root->node);
            while(size) {
                auto& frame=stack[size-1u];
                if(frame.next==frame.arity){--size;continue;}
                const auto child=frame.next++,row=frame.row;
                GpuPaintArchiveNode node{};std::copy_n(frame.page.data()+4u*child,4u,node.data());
                if(uniform_child(node))
                    rows[row][child]=node[0];
                else rows[row][child]=push(node);
            }
        }
        checkpoint();
        if(written!=count)throw Unsupported("direct Page current census mismatch");
        m_current_roots.fetch_add(1,std::memory_order_relaxed);
    }
};

} // namespace Slic3r::GUI::PageFill
