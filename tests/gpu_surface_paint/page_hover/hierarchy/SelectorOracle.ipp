// Included inside the existing test-only ConnectedFillProbe subclass.
void export_hierarchy_selector_oracle() {
    const char* path = std::getenv("GPU_PAINT_HIERARCHY_SELECTOR_EXPORT");
    if (!path || !*path) return;
    if (std::ifstream(path).good()) throw std::runtime_error("selector oracle refuses overwrite");
    ensure_state_materialized();
    if (m_triangles.size() > 30000u) throw std::runtime_error("small selector oracle budget");
    nlohmann::json output;
    output["origin"] = "production Page compatibility receipt -> TriangleSelector original bucket/contour";
    output["cells"] = nlohmann::json::array();
    std::vector<int> leaves, cell_index(m_triangles.size(), -1);
    auto point = [](const Vec3f& v) { return nlohmann::json::array({v.x(), v.y(), v.z()}); };
    for (size_t i = 0; i < m_triangles.size(); ++i) {
        const auto& tr = m_triangles[i];
        if (!tr.valid() || tr.is_split()) continue;
        cell_index[i] = int(leaves.size()); leaves.push_back(int(i));
        nlohmann::json vertices = nlohmann::json::array();
        for (int k = 0; k < 3; ++k) vertices.push_back(point(m_vertices[tr.verts_idxs[k]].v));
        output["cells"].push_back({{"root", tr.source_triangle}, {"state", uint32_t(tr.get_state())}, {"vertices", vertices}});
    }
    output["cases"] = nlohmann::json::array();
    for (size_t sample = 0; sample < std::min(size_t(8), leaves.size()); ++sample) {
        const int seed = leaves[sample*(leaves.size()-1)/std::max(size_t(1), std::min(size_t(8), leaves.size())-1)];
        const auto& tr = m_triangles[seed];
        const Vec3f hit = (m_vertices[tr.verts_idxs[0]].v + m_vertices[tr.verts_idxs[1]].v +
                          m_vertices[tr.verts_idxs[2]].v) / 3.f;
        for (float angle : {-1.f, 0.f, 30.f, 90.f}) {
            for (int clipping = 0; clipping < 3; ++clipping) {
                const std::array<float, 4> plane = clipping == 1 ? std::array<float, 4>{1,0,0,.75f} :
                                                                  std::array<float, 4>{-1,-1,0,-1.f};
                const ClippingPlane clp = clipping ? ClippingPlane(plane) : ClippingPlane{};
                TriangleSelector::bucket_fill_select_triangles(hit, tr.source_triangle, clp, angle, true, true);
                const int actual = select_unsplit_triangle(hit, tr.source_triangle);
                require(actual == seed, "oracle centroid resolved a different canonical leaf");
                nlohmann::json selected = nlohmann::json::array(), edges = nlohmann::json::array();
                for (int leaf : leaves) if (m_triangles[leaf].is_selected_by_seed_fill()) selected.push_back(cell_index[leaf]);
                for (const auto& edge : get_seed_fill_contour())
                    edges.push_back({point(m_vertices[edge[0]].v), point(m_vertices[edge[1]].v)});
                output["cases"].push_back({{"seed", cell_index[seed]}, {"angle", angle},
                    {"clip", clipping ? nlohmann::json::array({plane[0],plane[1],plane[2],-plane[3]}) : nlohmann::json(nullptr)},
                    {"selected", selected}, {"boundary", edges}});
            }
        }
    }
    TriangleSelector::seed_fill_unselect_all_triangles();
    // Deliberately near the CPU's float dot / EPSILON threshold. Recomputing
    // these scalar predicates from double geometry changes connectivity.
    indexed_triangle_set folded;
    folded.vertices = {{0,0,0}, {2,0,0}, {0,2,0}, {0,-31814,31823}};
    folded.indices = {{0,1,2}, {1,0,3}};
    const TriangleMesh mesh(folded);
    ConnectedFillProbe probe(mesh, std::vector<ColorRGBA>{{0.f,1.f,0.f,1.f}});
    probe.TriangleSelector::bucket_fill_select_triangles(Vec3f(.5f,.5f,0.f), 0, {}, 45.f, true, true);
    nlohmann::json chosen = nlohmann::json::array();
    for (size_t i = 0; i < probe.m_triangles.size(); ++i)
        if (probe.m_triangles[i].is_selected_by_seed_fill()) chosen.push_back(i);
    output["critical_angle"] = {{"weight", std::clamp(probe.m_face_normals[0].dot(probe.m_face_normals[1]), 0.f, 1.f)},
        {"threshold", cos(Geometry::deg2rad(45.f)) - EPSILON}, {"selected", chosen}};
    using namespace ::Slic3r::GUI::PageHoverTest;
    output["critical_angle"]["block_source_weight"]=block_source_edge_weight(
        block_source_normal(mesh.its,0u),block_source_normal(mesh.its,1u));
    bool invalid_rejected=false;
    try{block_source_edge_weight(Vec3f(std::numeric_limits<float>::quiet_NaN(),0,0),Vec3f(0,0,1));}
    catch(const std::runtime_error&){invalid_rejected=true;}
    output["block_nonfinite_normal_rejected"]=invalid_rejected;
    output["block_zero_normal_weight"]=block_source_edge_weight(Vec3f::Zero(),Vec3f(0,0,1));
    std::ofstream out(path, std::ios::binary);
    out << output.dump() << '\n'; out.flush();
    if (!out) throw std::runtime_error("selector oracle export failed");
}
