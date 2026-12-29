#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>
namespace Slic3r::GUI::PageHoverTest {
class BlockRefinement {
public:
    explicit BlockRefinement(uint32_t nominal):m_nominal(nominal) {
        if(!nominal || (nominal&(nominal-1)))throw std::invalid_argument("block nominal power of two");
    }
    void split(uint32_t begin,uint32_t count) {
        if(count<=1 || count>m_nominal || begin>UINT32_MAX-count || m_count==m_splits.size())
            throw std::runtime_error("block cannot refine within bounded workspace");
        for(size_t i=0;i<m_count;++i)if(m_splits[i].first==begin&&m_splits[i].second==count)
            throw std::runtime_error("block refinement repeated");
        m_splits[m_count++]={begin,count};
    }
    uint32_t count_at(uint32_t begin,uint32_t total)const {
        if(begin>=total)return 0;
        uint32_t count=std::min(m_nominal-begin%m_nominal,total-begin);
        for(size_t i=0;i<m_count;++i) {
            const auto [start,size]=m_splits[i];
            if(begin>=start&&begin-start<size) {
                const auto offset=begin-start;
                count=std::min(count,offset<size/2?size/2-offset:size-offset);
            }
        }
        return count;
    }
    size_t splits()const noexcept{return m_count;}
private:
    uint32_t m_nominal;
    size_t m_count=0;
    std::array<std::pair<uint32_t,uint32_t>,4096> m_splits{};
};
}
