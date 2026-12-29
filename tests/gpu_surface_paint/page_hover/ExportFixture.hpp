#pragma once
// Optional diagnostic export from the existing real-GPU Brush replay. The
// consumer gets Page records, source mesh and source topology; no selector or
// leaf graph. Dense address remapping is fixture preparation, not hover work.
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <nlohmann/json.hpp>

namespace GpuPaintHoverTest {
inline void export_fixture(const Slic3r::TriangleMesh& mesh,
    const Slic3r::SurfacePaintFacetTopology& topology,
    const std::shared_ptr<const Slic3r::GUI::GpuPaintCanonicalPageReceipt>& receipt,
    const char* environment = "GPU_PAINT_PAGE_HOVER_EXPORT")
{
    const char* path = std::getenv(environment);
    if (!path || !*path) return;
    using namespace Slic3r;
    using namespace Slic3r::GUI;
    if (std::ifstream(path).good())
        throw std::runtime_error("Page hover export refuses to replace an existing fixture");
    if (!receipt || !receipt->archive() || mesh.its.indices.size() > 1024u)
        throw std::runtime_error("Page hover diagnostic accepts only small immutable Page fixtures");
    const auto& archive = *receipt->archive();
    GpuPaintArchiveReadCursor reader(archive);
    std::vector<GpuPaintArchivePage> pages;
    std::map<uint32_t, uint32_t> addresses;
    std::function<GpuPaintArchiveNode(GpuPaintArchiveNode, uint32_t)> copy_node;
    copy_node = [&](GpuPaintArchiveNode node, uint32_t depth) {
        if ((node[1] & 7u) == 1u) return node;
        if ((node[1] & 7u) != 3u || depth >= 16u || pages.size() >= 65536u)
            throw std::runtime_error("Page hover export Page/depth budget");
        const auto existing = addresses.find(node[2]);
        if (existing != addresses.end()) {
            node[2] = existing->second;
            return node;
        }
        GpuPaintArchivePage page{};
        if (!reader.read_page(node[2], page) || page[17] != node[3] || (page[18] & 7u) != 3u)
            throw std::runtime_error("Page hover export cannot read exact Page");
        const uint32_t slot = uint32_t(pages.size());
        addresses.emplace(node[2], slot);
        pages.emplace_back();
        for (uint32_t c = 0; c < 4; ++c) {
            const auto child = copy_node({page[c*4], page[c*4+1], page[c*4+2], page[c*4+3]}, depth+1);
            std::copy(child.begin(), child.end(), page.begin()+c*4);
        }
        pages[slot] = page;
        node[2] = slot;
        return node;
    };
    nlohmann::json json;
    json["origin"] = "production GPU WORK, committed immutable Page receipt";
    json["vertices"] = nlohmann::json::array();
    json["indices"] = nlohmann::json::array();
    json["roots"] = nlohmann::json::array();
    json["topology"] = nlohmann::json::array();
    for (const auto& v : mesh.its.vertices) json["vertices"].push_back({v.x(),v.y(),v.z()});
    for (uint32_t f = 0; f < mesh.its.indices.size(); ++f) {
        const auto& face = mesh.its.indices[f];
        json["indices"].push_back({face.x(),face.y(),face.z()});
        const auto* root = archive.root(f);
        const GpuPaintArchiveNode node = root ? root->node :
            GpuPaintArchiveNode{uint32_t(receipt->default_state()),1u,UINT32_MAX,0u};
        json["roots"].push_back(copy_node(node,0u));
        for (uint8_t e = 0; e < 3; ++e) {
            const auto* edge = topology.edge(f,e);
            if (!edge) throw std::runtime_error("Page hover export missing source edge");
            if (surface_paint_facet_edge_is_traversable(*edge))
                json["topology"].push_back({edge->neighbor_facet,
                    uint32_t(edge->neighbor_edge) | (edge->orientation_flip ? 4u : 0u)});
            else if (surface_paint_facet_edge_has_flag(*edge,PaintFacetEdgeFlag::Boundary))
                json["topology"].push_back({UINT32_MAX,0u});
            else
                throw std::runtime_error("Page hover export unsupported exceptional topology");
        }
    }
    json["pages"] = pages;
    std::ofstream out(path,std::ios::binary);
    out << json.dump(2) << '\n';
    out.flush();
    if (!out) throw std::runtime_error("Page hover export failed");
}
} // namespace GpuPaintHoverTest
