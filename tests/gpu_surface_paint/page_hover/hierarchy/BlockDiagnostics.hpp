#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r::GUI::PageHoverTest {
struct BlockDiagnosticConfig {
    bool enabled=false,retain_valid=false;
    std::string artifact_directory;
    std::vector<std::pair<uint32_t,uint32_t>> final_ranges;
};
enum class BlockDisposition { accepted,discarded,failed,replayed };
struct BlockAttempt {
    uint32_t begin=0,count=0;
    std::array<uint32_t,8> status{};
    std::array<uint64_t,6> gpu_ns{};
    BlockDisposition disposition=BlockDisposition::failed;
    bool retained=false;
    uint32_t artifact=UINT32_MAX;
};
struct BlockDiagnosticTotals {
    uint64_t attempted_blocks=0,attempted_roots=0,attempted_leaves=0,attempted_edges=0;
    uint64_t accepted_blocks=0,accepted_roots=0,accepted_leaves=0,accepted_edges=0;
    uint64_t discarded_blocks=0,discarded_roots=0,discarded_leaves=0,discarded_edges=0;
    uint64_t replayed_blocks=0,replayed_roots=0,replayed_leaves=0,replayed_edges=0;
    uint64_t failures=0;
};
inline bool block_diagnostic_submission_allowed(uint64_t elapsed_us,uint32_t deadline_ms) {
    return deadline_ms && elapsed_us<uint64_t(deadline_ms)*1000u;
}
inline uint64_t block_diagnostic_packed_bytes(uint32_t nodes,uint32_t links) {
    return 24u+uint64_t(nodes)*20u+uint64_t(links)*12u;
}
inline uint32_t block_diagnostic_batch_slots(uint64_t available,uint64_t slot,uint64_t copy_reserve,uint32_t capacity) {
    if(!slot || available<copy_reserve)return 0;
    return uint32_t(std::min<uint64_t>(capacity,(available-copy_reserve)/slot));
}
struct BlockCachedArtifact {
    uint32_t begin=0,count=0,buffer=0;
    uint64_t bytes=0,lease=0;
    uint32_t artifact=UINT32_MAX;
    std::array<uint32_t,8> status{};
};
class BlockDiagnosticCache {
public:
    void remember(uint32_t begin,uint32_t count,uint32_t buffer,uint64_t bytes,uint64_t lease,uint32_t artifact,
        const std::array<uint32_t,8>& status={}) {
        if(!count || !buffer || !bytes || !lease || find(begin,count) || m_size==m_entries.size())
            throw std::runtime_error("unsupported diagnostic cache capacity/duplicate");
        m_entries[m_size++]={begin,count,buffer,bytes,lease,artifact,status};m_bytes+=bytes;
    }
    const BlockCachedArtifact* find(uint32_t begin,uint32_t count)const {
        for(size_t i=0;i<m_size;++i)if(m_entries[i].begin==begin && m_entries[i].count==count)return &m_entries[i];
        return nullptr;
    }
    const BlockCachedArtifact& at(size_t i)const {return m_entries.at(i);}
    size_t size()const{return m_size;}
    uint64_t live_bytes()const{return m_bytes;}
private:
    std::array<BlockCachedArtifact,64> m_entries{};
    size_t m_size=0;
    uint64_t m_bytes=0;
};
class BlockDiagnosticLedger {
public:
    static constexpr size_t capacity=1024;
    void bind_identity(const std::vector<uint64_t>& identity) {
        if(identity.empty() || (!m_identity.empty() && identity!=m_identity))
            throw std::runtime_error("block diagnostic source changed; rearm required");
        if(m_identity.empty())m_identity=identity;
    }
    void complete_batch(const BlockAttempt* rows,size_t count,bool retain) {
        if(count>capacity-m_size)throw std::runtime_error("unsupported diagnostic attempt ledger capacity");
        bool failed=false;
        for(size_t i=0;i<count;++i) {
            auto row=rows[i];
            ++m_totals.attempted_blocks;m_totals.attempted_roots+=row.count;
            m_totals.attempted_leaves+=row.status[4];m_totals.attempted_edges+=row.status[5];
            if(row.status[2]) {failed=true;row.disposition=BlockDisposition::failed;++m_totals.failures;}
            else if(failed) {
                row.disposition=BlockDisposition::discarded;row.retained=retain;
                ++m_totals.discarded_blocks;m_totals.discarded_roots+=row.count;
                m_totals.discarded_leaves+=row.status[4];m_totals.discarded_edges+=row.status[5];
            } else {row.disposition=BlockDisposition::accepted;row.retained=retain;accepted(row);}
            m_rows[m_size++]=row;
        }
    }
    void replay(const BlockCachedArtifact& artifact,const std::array<uint32_t,8>& status) {
        if(m_size==capacity || status[2])throw std::runtime_error("unsupported diagnostic replay");
        BlockAttempt row;row.begin=artifact.begin;row.count=artifact.count;row.status=status;
        row.disposition=BlockDisposition::replayed;row.retained=true;row.artifact=artifact.artifact;
        ++m_totals.replayed_blocks;m_totals.replayed_roots+=row.count;
        m_totals.replayed_leaves+=status[4];m_totals.replayed_edges+=status[5];accepted(row);
        m_rows[m_size++]=row;
    }
    const BlockAttempt& at(size_t i)const{return m_rows.at(i);}
    void mark_retained(size_t i) {m_rows.at(i).retained=true;}
    void mark_artifact(size_t i,uint32_t artifact) {m_rows.at(i).artifact=artifact;}
    const BlockDiagnosticTotals& totals()const{return m_totals;}
    size_t size()const{return m_size;}
private:
    void accepted(const BlockAttempt& row) {
        ++m_totals.accepted_blocks;m_totals.accepted_roots+=row.count;
        m_totals.accepted_leaves+=row.status[4];m_totals.accepted_edges+=row.status[5];
    }
    std::array<BlockAttempt,capacity> m_rows{};
    std::vector<uint64_t> m_identity;
    BlockDiagnosticTotals m_totals;
    size_t m_size=0;
};
}
