#pragma once
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <vector>
namespace Slic3r::GUI::PageHoverTest {
// Sparse demanded ranges only; no per-source-facet allocation.
class ComponentDirectory {
public:
    struct Entry {
        uint32_t begin=0,count=0,nodes=0,visited_offset=0,visited_words=0;
        bool split=false;
    };
    explicit ComponentDirectory(uint32_t facets,uint32_t capacity=4096)
        :m_facets(facets),m_capacity(capacity) {m_entries.reserve(capacity);}
    uint32_t locate(uint32_t root) {
        if(root>=m_facets)throw std::runtime_error("component source root range");
        for(uint32_t i=0;i<m_entries.size();++i) {
            const auto& e=m_entries[i];
            if(!e.split && root>=e.begin && root-e.begin<e.count)return i;
        }
        return add(root/256u*256u,std::min(256u,m_facets-root/256u*256u));
    }
    const Entry& at(uint32_t id)const {return m_entries.at(id);}
    void split(uint32_t id) {
        const auto e=m_entries.at(id);
        if(e.split||e.count<2||e.visited_words)throw std::runtime_error("component cannot refine bound range");
        if(m_entries.size()+2>m_capacity)throw std::runtime_error("component directory capacity");
        const auto left=e.count/2;
        add(e.begin,left);add(e.begin+left,e.count-left);m_entries[id].split=true;
    }
    void bind_nodes(uint32_t id,uint32_t nodes) {
        auto& e=m_entries.at(id);
        if(e.split||!nodes||nodes>32768)throw std::runtime_error("component canonical node capacity");
        if(e.visited_words) {
            if(e.nodes!=nodes)throw std::runtime_error("component canonical order changed");
            return;
        }
        const auto words=(nodes+31u)/32u;
        if(words>262144u-m_visited_words)throw std::runtime_error("component visited bit capacity");
        e.nodes=nodes;e.visited_offset=m_visited_words;e.visited_words=words;m_visited_words+=words;
    }
    uint32_t visited_words()const noexcept{return m_visited_words;}
    size_t size()const noexcept{return m_entries.size();}
private:
    uint32_t add(uint32_t begin,uint32_t count) {
        if(m_entries.size()==m_capacity)throw std::runtime_error("component directory capacity");
        m_entries.push_back({begin,count});return uint32_t(m_entries.size()-1);
    }
    uint32_t m_facets,m_capacity,m_visited_words=0;
    std::vector<Entry> m_entries;
};
}
