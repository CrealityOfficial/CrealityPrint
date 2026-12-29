#pragma once
#include "../Authority/CanonicalStoreValue.hpp"
#include "../Archive/CanonicalPageSource.hpp"
#include <algorithm>

namespace Slic3r::GUI {
// The caller must already have earned every frame-cache and parent-reuse guard.
// A different checkpoint may add a private prefix, even under a common origin;
// only the exact captured immutable owner has no parent values left to repaint.
inline bool page_parent_full_cache_skip(bool parent_reuse_proven,
    const GpuPaintCanonicalPageBaseline& baseline,const GpuPaintWorkingPageArchive& current) noexcept
{
    return parent_reuse_proven&&baseline.archive.get()==&current;
}

struct PageParentCheckpointProof {
    bool accepted=false;
    uint32_t metadata_units=0u,reused_dead_slots=0u;
    const char* reason="not_requested";
};

// Prove the existing producer checkpoint manifest is complete relative to the
// exact cached ancestor. Shared immutable providers skip whole subtrees; only
// COW metadata is compared. No Page bytes, leaves, new tables or certificates.
inline PageParentCheckpointProof page_parent_checkpoint_delta(
    const GpuPaintCanonicalPageBaseline& baseline,const GpuPaintWorkingPageArchive& current) noexcept
{
    PageParentCheckpointProof proof;
    try {
        constexpr uint32_t max_units=65536u;
        const auto take=[&]() {if(proof.metadata_units==max_units){proof.reason="budget";return false;}
            ++proof.metadata_units;return true;};
        const auto same_owner=[](const auto& a,const auto& b) {
            return a.get()==b.get()&&!a.owner_before(b)&&!b.owner_before(a);
        };
        proof.reason="baseline";
        if(!baseline.valid()||!baseline.page_authority||!baseline.archive||baseline.archive.get()==&current)return proof;
        const auto& base=*baseline.archive;
        proof.reason="checkpoint_base";
        if(!same_owner(current.checkpoint_base.lock(),baseline.archive))return proof;
        proof.reason="domain";
        if(!base.canonical_source||!base.canonical_origin_token||
            !same_owner(base.canonical_source,current.canonical_source)||
            !same_owner(base.canonical_origin_token,current.canonical_origin_token)||
            base.source_root_count!=baseline.root_count||current.source_root_count!=baseline.root_count||
            !base.source_page_capacity||base.source_page_capacity!=current.source_page_capacity||
            current.revision<=base.revision||current.roots.size()<base.roots.size()||
            current.roots.size()>current.source_root_count||current.blocks.size()<base.blocks.size()||
            base.cold_blocks.size()>base.blocks.size()||current.cold_blocks.size()>current.blocks.size()||
            base.canonical_live_blocks.size()>base.blocks.size()||current.canonical_live_blocks.size()>current.blocks.size()||
            current.canonical_source->default_state()!=baseline.default_state||!current.page_semantic_tree||
            !current.page_semantic_tree->valid()||current.page_semantic_tree->identity.root_count!=baseline.root_count||
            current.page_semantic_tree->identity.default_state!=uint32_t(baseline.default_state))return proof;
        const auto& changed=current.checkpoint_changed_root_indices;
        const auto listed=[&](uint32_t index){return std::binary_search(changed.begin(),changed.end(),index);};
        proof.reason="manifest";
        if(changed.empty()||changed.size()>max_units)return proof;
        uint32_t previous=0u;bool first=true;
        for(const auto index:changed) {
            if(!take()||index>=current.roots.size()||(!first&&index<=previous))return proof;
            const auto& root=current.roots[index];
            if(root.facet>=current.source_root_count||current.root_offset(root.facet)!=index||!root.logical_digest.valid()||
                (index<base.roots.size()?(base.roots[index].facet!=root.facet||base.root_offset(root.facet)!=index):
                    base.root_offset(root.facet)!=UINT32_MAX))return proof;
            if(root.blocks)for(const auto& ref:*root.blocks)
                if(!take()||!ref.page_visits||!current.has_block(ref.block))return proof;
            previous=index;first=false;
        }
        proof.reason="page_providers";
        const std::shared_ptr<const GpuPaintColdArchiveBlock> no_cold;
        for(size_t index=0u;index<base.blocks.size();++index) {
            if(!take())return proof;
            // A preceding repaint can retire a physical slot while history
            // retains its old owner. Filling that empty slot cannot change a
            // cached P0 value: P0 has no provider or root/page visits there.
            if(!base.has_block(uint32_t(index))&&current.has_block(uint32_t(index))) {
                proof.reason="dead_slot_counts";
                if(!base.page_visit_counts_valid||base.block_root_references.size()!=base.blocks.size()||
                    base.block_page_visits.size()!=base.blocks.size()||base.block_root_references[index]!=0u||
                    base.block_page_visits[index]!=0u)return proof;
                ++proof.reused_dead_slots;proof.reason="page_providers";continue;
            }
            if(!same_owner(base.blocks[index],current.blocks[index])||
                !same_owner(index<base.cold_blocks.size()?base.cold_blocks[index]:no_cold,
                    index<current.cold_blocks.size()?current.cold_blocks[index]:no_cold)||
                (index<base.canonical_live_blocks.size()?base.canonical_live_blocks[index]:0u)!=
                    (index<current.canonical_live_blocks.size()?current.canonical_live_blocks[index]:0u))return proof;
        }
        proof.reason="root_blocks";
        const auto& old_blocks=base.roots.block_owners();
        const auto& new_blocks=current.roots.block_owners();
        const auto blocks_for=[](size_t count){return count/kGpuPaintArchiveRootsPerBlock+
            (count%kGpuPaintArchiveRootsPerBlock!=0u);};
        if(old_blocks.size()!=blocks_for(base.roots.size())||new_blocks.size()!=blocks_for(current.roots.size()))return proof;
        for(size_t block=0u;block<new_blocks.size();++block) {
            if(!take()||!new_blocks[block])return proof;
            const size_t begin=block*kGpuPaintArchiveRootsPerBlock;
            const size_t end=std::min(current.roots.size(),begin+kGpuPaintArchiveRootsPerBlock);
            if(new_blocks[block]->size()!=end-begin)return proof;
            if(block<old_blocks.size()) {
                if(!old_blocks[block]||old_blocks[block]->size()!=std::min(base.roots.size(),begin+kGpuPaintArchiveRootsPerBlock)-begin)return proof;
                if(same_owner(old_blocks[block],new_blocks[block]))continue;
            }
            for(size_t index=begin;index<end;++index) {
                if(!take())return proof;
                if(listed(uint32_t(index)))continue;
                if(index>=base.roots.size())return proof;
                const auto& a=base.roots[index];const auto& b=current.roots[index];
                if(a.facet!=b.facet||a.node!=b.node||a.logical_digest!=b.logical_digest||!same_owner(a.blocks,b.blocks))return proof;
            }
        }
        proof.reason="root_directory";
        const size_t directory_count=base.source_root_count/kGpuPaintArchiveRootDirectoryPageSize+
            (base.source_root_count%kGpuPaintArchiveRootDirectoryPageSize!=0u);
        if(base.root_directory.size()!=directory_count||current.root_directory.size()!=directory_count)return proof;
        for(size_t page=0u;page<directory_count;++page) {
            if(!take())return proof;
            const auto& a=base.root_directory[page];const auto& b=current.root_directory[page];
            if(same_owner(a,b))continue;
            for(size_t slot=0u;slot<kGpuPaintArchiveRootDirectoryPageSize;++slot) {
                if(!take())return proof;
                const uint32_t old_index=a?(*a)[slot]:UINT32_MAX,new_index=b?(*b)[slot]:UINT32_MAX;
                if(old_index==new_index)continue;
                const size_t facet=page*kGpuPaintArchiveRootDirectoryPageSize+slot;
                if(old_index!=UINT32_MAX||new_index<base.roots.size()||new_index>=current.roots.size()||
                    !listed(new_index)||facet>=current.source_root_count||current.roots[new_index].facet!=facet)return proof;
            }
        }
        proof.accepted=true;proof.reason=proof.reused_dead_slots?"qualified_dead_slot_reuse":"qualified";return proof;
    }catch(...){proof.reason="metadata_exception";return proof;}
}

// A common origin alone cannot exclude changes in a cached sibling history.
// Reuse an exact published owner, or inspect bounded cumulative change metadata;
// neither route reads Page payloads.
inline bool page_parent_manifest_covers_baseline(const GpuPaintCanonicalPageBaseline& baseline,
    const GpuPaintWorkingPageArchive& current) noexcept
{
    try {
    constexpr size_t max_manifest_entries=65536u;
    if(!baseline.valid()||!baseline.page_authority||!baseline.archive)return false;
    const auto& base=*baseline.archive;
    if(!base.canonical_source||!base.canonical_origin_token||
        base.canonical_source!=current.canonical_source||base.canonical_origin_token!=current.canonical_origin_token||
        base.source_root_count!=baseline.root_count||current.source_root_count!=baseline.root_count||
        !base.source_page_capacity||base.source_page_capacity!=current.source_page_capacity||
        current.roots.size()<base.roots.size())return false;
    const auto valid_tree=[&](const GpuPaintWorkingPageArchive& archive){
        const auto& tree=archive.page_semantic_tree;
        return tree&&tree->valid()&&tree->identity.root_count==baseline.root_count&&
            tree->identity.default_state==uint32_t(baseline.default_state);
    };
    if(!valid_tree(base)||!valid_tree(current)||current.canonical_source->default_state()!=baseline.default_state)return false;
    if(baseline.archive.get()==&current) {
        // baseline.valid() binds the authoritative receipt, semantic identity
        // and exact immutable archive. Its producer already validated the
        // cumulative manifest, so this is equality of the same retained owner,
        // not a new lineage proof from a matching origin or manifest hash.
        // Reject missing/count-changed metadata in O(1); do not rescan a large
        // published manifest or admit a copied/sibling archive through here.
        const auto& receipt=baseline.receipt;
        const auto& blocks=current.roots.block_owners();
        const size_t retained_roots=current.roots.size();
        const size_t expected_blocks=retained_roots/kGpuPaintArchiveRootsPerBlock+
            (retained_roots%kGpuPaintArchiveRootsPerBlock!=0u);
        const size_t expected_directory=current.source_root_count/kGpuPaintArchiveRootDirectoryPageSize+
            (current.source_root_count%kGpuPaintArchiveRootDirectoryPageSize!=0u);
        if(!receipt||receipt->archive().get()!=&current||
            receipt->page_semantic_tree()!=current.page_semantic_tree||
            receipt->changed_root_count()!=current.canonical_replaced_roots.size()||
            retained_roots>current.source_root_count||
            current.canonical_replaced_roots.size()>retained_roots||
            blocks.size()!=expected_blocks||current.root_directory.size()!=expected_directory)return false;
        if(retained_roots==0u)return true;
        const size_t first_block_size=retained_roots<kGpuPaintArchiveRootsPerBlock?
            retained_roots:kGpuPaintArchiveRootsPerBlock;
        const size_t last_block_size=(retained_roots-1u)%kGpuPaintArchiveRootsPerBlock+1u;
        return blocks.front()&&blocks.back()&&
            blocks.front()->size()==first_block_size&&blocks.back()->size()==last_block_size;
    }
    if(base.canonical_replaced_roots.size()>max_manifest_entries||
        current.canonical_replaced_roots.size()>max_manifest_entries-base.canonical_replaced_roots.size())return false;
    const auto valid_manifest=[](const GpuPaintWorkingPageArchive& archive){
        uint32_t previous=0;bool first=true;
        for(const auto index:archive.canonical_replaced_roots) {
            if(index>=archive.roots.size()||(!first&&index<=previous))return false;
            const auto facet=archive.roots[index].facet;
            if(facet>=archive.source_root_count||archive.root_offset(facet)!=index)return false;
            previous=index;first=false;
        }
        return true;
    };
    if(!valid_manifest(base)||!valid_manifest(current))return false;
    size_t cursor=0;
    for(const auto index:base.canonical_replaced_roots) {
        while(cursor<current.canonical_replaced_roots.size()&&current.canonical_replaced_roots[cursor]<index)++cursor;
        if(cursor==current.canonical_replaced_roots.size()||current.canonical_replaced_roots[cursor]!=index||
            current.roots[index].facet!=base.roots[index].facet)return false;
    }
    return true;
    } catch(...) {return false;}
}
}
