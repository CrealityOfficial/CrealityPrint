#pragma once
#include "CpuSparseCore.hpp"
#include <nlohmann/json.hpp>
#include <string>

namespace Slic3r::GUI::PageHoverTest::cpu_sparse {
namespace self_test_detail {
using Json = nlohmann::json;
inline uint32_t word(const Json& value) {
    if ((!value.is_number_unsigned() && !value.is_number_integer()) ||
        (value.is_number_integer() && value.get<int64_t>() < 0) ||
        value.get<uint64_t>() > UINT32_MAX)
        throw std::runtime_error("fixture word out of range");
    return value.get<uint32_t>();
}
class FixtureSource final : public Source {
public:
    explicit FixtureSource(const Json& input) : data(input) {
        if (!data.at("labels").is_array() || !data.at("groups").is_array() ||
            !data.at("mixed_roots").is_array() || !data.at("topology").is_array() ||
            data.at("labels").size() > UINT32_MAX || data.at("groups").size() > 0x7fffffffu ||
            data.at("topology").size() != data.at("labels").size() * 3)
            throw std::runtime_error("fixture source shape");
        for (const auto& pair : data.at("mixed_roots")) {
            if (!pair.is_array() || pair.size() != 2 || word(pair[0]) >= facets())
                throw std::runtime_error("fixture mixed root range");
            for (const auto& other : data.at("mixed_roots"))
                if (&pair != &other && pair[0] == other[0])
                    throw std::runtime_error("fixture duplicate mixed root");
        }
    }
    uint32_t facets() const override { return uint32_t(data.at("labels").size()); }
    uint32_t group_count() const override { return uint32_t(data.at("groups").size()); }
    uint32_t root_token(uint32_t root) override {
        check();
        if (root >= facets()) throw std::runtime_error("fixture root range");
        const auto label = word(data.at("labels")[root]);
        if (label <= 64) return label;
        if (label != 255) throw std::runtime_error("fixture invalid label");
        for (const auto& pair : data.at("mixed_roots"))
            if (word(pair[0]) == root) return word(pair[1]);
        throw std::runtime_error("fixture missing mixed root");
    }
    std::array<uint32_t, 4> children(uint32_t group) override {
        check();
        if (group >= group_count()) throw std::runtime_error("fixture group range");
        const auto& row = data.at("groups")[group];
        if (!row.is_array() || row.size() != 4) throw std::runtime_error("fixture group shape");
        return {word(row[0]), word(row[1]), word(row[2]), word(row[3])};
    }
    Link neighbor(uint32_t root, uint32_t edge) override {
        check();
        if (root >= facets() || edge >= 3) throw std::runtime_error("fixture topology range");
        const auto& row = data.at("topology")[size_t(root) * 3 + edge];
        if (!row.is_array() || row.size() != 3) throw std::runtime_error("fixture topology shape");
        const auto e = word(row[1]), flip = word(row[2]);
        if (e > 255 || flip > 1) throw std::runtime_error("fixture topology metadata");
        return {word(row[0]), uint8_t(e), flip != 0};
    }
    void check() override {
        ++checks;
        if (cancel_after && checks >= cancel_after) throw std::runtime_error("fixture cancelled");
    }
    uint64_t checks = 0, cancel_after = 0;
private:
    const Json& data;
};
inline Json fixture(std::initializer_list<uint32_t> labels) {
    Json result = {{"labels", labels}, {"groups", Json::array()},
        {"mixed_roots", Json::array()}, {"topology", Json::array()}, {"seed", Key{0,0,0,0}}};
    for (size_t i = 0; i < labels.size() * 3; ++i)
        result["topology"].push_back({UINT32_MAX,255,0});
    return result;
}
inline void seam(Json& f, uint32_t a, uint32_t ae, uint32_t b, uint32_t be, bool flip) {
    f["topology"][a * 3 + ae] = {b,be,flip ? 1 : 0};
    f["topology"][b * 3 + be] = {a,ae,flip ? 1 : 0};
}
inline Selection selection(const Json& f) {
    FixtureSource source(f);
    const auto& seed = f.at("seed");
    if (!seed.is_array() || seed.size() != 4) throw std::runtime_error("fixture seed shape");
    return select(source, {word(seed[0]),word(seed[1]),word(seed[2]),word(seed[3])});
}
inline void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
}
inline nlohmann::json run_fixture(const nlohmann::json& input) {
    const auto result = self_test_detail::selection(input);
    return {{"members", result.members}, {"boundaries", result.boundaries},
        {"contours", result.contours}, {"summary_count", result.summary_count},
        {"contact_count", result.contact_count}, {"operation_count", result.operation_count}};
}
inline nlohmann::json core_self_test() {
    using namespace self_test_detail;
    Json tests = Json::array();
    const auto test = [&](const char* name, const auto& body) {
        try { body(); tests.push_back({{"name",name},{"passed",true}}); }
        catch (const std::exception& error) { tests.push_back({{"name",name},{"passed",false},{"error",error.what()}}); }
    };
    const auto rejects = [](const Json& f, const char* reason) {
        bool rejected = false;
        try { (void)selection(f); }
        catch (const std::exception& e) { rejected = std::string(e.what()).find(reason) != std::string::npos; }
        require(rejected, "expected precise source rejection");
    };
    test("uniform_two_root_connection", [&] {
        auto f = fixture({4,4}); seam(f,0,0,1,2,true);
        const auto s = selection(f);
        require(s.members.size() == 2 && s.boundaries.empty(), "uniform connected roots");
    });
    test("same_root_mixed_and_exact_draw", [&] {
        auto f = fixture({255}); f["mixed_roots"] = {{0,0x80000000u}};
        f["groups"] = {{4,1,1,1}}; f["seed"] = Key{0,0,0,1};
        const auto s = selection(f);
        require(s.members == SurfacePaintHostVector<Key>{{0,0,0,1}}, "mixed member identity");
        require(s.boundaries == SurfacePaintHostVector<Boundary>{{0,0,0,1,1,0,0x80000000u,0}}, "mixed boundary");
        require(s.contours == SurfacePaintHostVector<DrawEdge>{{0,2,0x40000000u,0,0x40000000u,0,0,0}}, "exact root draw geometry");
    });
    test("uniform_collapse_and_noncanonical_seed", [&] {
        auto f = fixture({255}); f["mixed_roots"] = {{0,0x80000000u}}; f["groups"] = {{4,4,4,4}};
        require(selection(f).members == SurfacePaintHostVector<Key>{{0,0,0,0}}, "uniform group collapse");
        f["seed"] = Key{0,0,0,1}; rejects(f,"canonical");
    });
    test("shared_dag_instance_identity", [&] {
        auto f = fixture({255,255}); f["mixed_roots"] = {{0,0x80000000u},{1,0x80000000u}};
        f["groups"] = {{4,1,1,4}}; f["seed"] = Key{0,0,0,1}; seam(f,0,0,1,0,false);
        const auto s = selection(f);
        require(s.members.size() == 4 && s.summary_count == 1, "shared DAG spatial instances");
    });
    test("coarse_fine_seams_both_directions", [&] {
        for (const bool flip : {false,true}) {
            auto f = fixture({4,255}); f["mixed_roots"] = {{1,0x80000000u}};
            f["groups"] = {{4,1,1,1}}; seam(f,0,0,1,0,flip);
            const auto s = selection(f);
            require(s.members.size() == 2 && s.boundaries.size() == 2, "coarse fine coverage");
            const auto found = std::find_if(s.boundaries.begin(),s.boundaries.end(),[](const Boundary& b){return b[0]==0;});
            require(found != s.boundaries.end() && (*found)[5] == (flip ? 0u : 0x40000000u) &&
                (*found)[6] == (flip ? 0x40000000u : 0x80000000u), "reversed seam interval");
        }
    });
    test("all_source_edge_maps_preserve_selected_geometry", [&] {
        for (uint32_t a=0; a<3; ++a) for (uint32_t b=0; b<3; ++b) for (const bool flip : {false,true}) {
            auto f = fixture({4,1}); seam(f,0,a,1,b,flip);
            const auto s = selection(f);
            require(s.boundaries == SurfacePaintHostVector<Boundary>{{0,0,0,0,a,0,0x80000000u,1}}, "source edge mapping interval");
            const std::array<DrawEdge,3> expected{{
                {0,1,0,0,0x80000000u,0,0,0},
                {0,2,0x80000000u,0,0x80000000u,0,0,0},
                {0,0,0,0,0x80000000u,0,0,0}}};
            require(s.contours == SurfacePaintHostVector<DrawEdge>{expected[a]}, "source edge mapping draw geometry");
        }
    });
    test("depth31_and_cached_height", [&] {
        auto f = fixture({255}); f["mixed_roots"] = {{0,0x80000000u}};
        for (uint32_t i = 0; i < 31; ++i) f["groups"].push_back({i == 30 ? 4u : 0x80000001u+i,1,1,1});
        f["seed"] = Key{0,0,0,31}; const auto s = selection(f);
        require(s.members.size()==1 && s.contours == SurfacePaintHostVector<DrawEdge>{{0,2,1,0,1,0,0,0}}, "depth31 exact geometry");
        f["groups"][30][0] = 0x8000001fu; f["groups"].push_back({4,1,1,1}); rejects(f,"depth");
    });
    test("invalid_tokens_cycle_missing_and_duplicate_source", [&] {
        auto f = fixture({255}); rejects(f,"missing");
        f["mixed_roots"] = {{0,0x80000000u}}; rejects(f,"group");
        f["groups"] = {{65,1,1,1}}; rejects(f,"token");
        f["groups"] = {{0x80000000u,1,1,1}}; rejects(f,"cycle");
        f["mixed_roots"].push_back({0,0x80000000u}); rejects(f,"duplicate");
    });
    test("missing_and_duplicate_contact_topology", [&] {
        auto f = fixture({4,4}); seam(f,0,0,1,0,true);
        f["topology"][3] = {UINT32_MAX,255,0}; rejects(f,"reciprocal");
        f["topology"][3] = {0,0,1}; f["topology"][1] = {1,0,1}; rejects(f,"reciprocal");
        f = fixture({4}); f["topology"][0] = {0,0,0}; rejects(f,"topology");
    });
    test("physical_coverage_complete_missing_duplicate", [&] {
        const auto check = []{};
        const std::array<detail::Contact,2> complete{{{{},1,0,10},{{},1,10,20}}};
        detail::validate_coverage(complete,0,20,check);
        for (const auto intervals : {
            std::array<detail::Contact,2>{{{{},1,0,9},{{},1,10,20}}},
            std::array<detail::Contact,2>{{{{},1,0,11},{{},1,10,20}}},
            std::array<detail::Contact,2>{{{{},1,0,10},{{},1,10,19}}}}) {
            bool rejected = false;
            try { detail::validate_coverage(intervals,0,20,check); }
            catch (const std::runtime_error& e) { rejected = std::string(e.what()).find("coverage") != std::string::npos; }
            require(rejected,"coverage guard accepts missing or overlapping interval");
        }
    });
    test("point_contact_is_not_connected", [&] {
        auto f = fixture({255}); f["mixed_roots"] = {{0,0x80000000u}};
        f["groups"] = {{4,4,4,1}}; f["seed"] = Key{0,0,0,1};
        require(selection(f).members == SurfacePaintHostVector<Key>{{0,0,0,1}}, "corner-only contact connected");
    });
    test("depth31_rotated_high_path", [&] {
        auto f = fixture({255}); f["mixed_roots"] = {{0,0x80000000u}};
        uint64_t path = 0;
        for (uint32_t i=0; i<31; ++i) {
            f["groups"].push_back({1,1,i == 30 ? 4u : 0x80000001u+i,1});
            path |= uint64_t{2} << (2*i);
        }
        const Key key{0,uint32_t(path),uint32_t(path >> 32),31}; f["seed"] = key;
        const auto s = selection(f);
        require(s.members == SurfacePaintHostVector<Key>{key}, "high word path identity");
        require(s.contours == SurfacePaintHostVector<DrawEdge>{
            {0,2,1533916892,306783378,306783379,0,0,0},
            {0,0,306783378,1227133513,1227133514,0,0,0},
            {0,1,1227133513,306783378,306783379,0,0,0}}, "rotated deep geometry");
    });
    test("cached_height_checked_at_deeper_instance", [&] {
        auto f = fixture({255}); f["mixed_roots"] = {{0,0x80000000u}};
        // Group 1 first appears shallow, then at depth31 beneath the chain 2..31.
        f["groups"] = {{0x80000001u,0x80000002u,1,1},{4,1,1,1}};
        for (uint32_t i=2; i<=31; ++i)
            f["groups"].push_back({i == 31 ? 0x80000001u : 0x80000001u+i,1,1,1});
        rejects(f,"cached group depth");
    });
    test("unvisited_invalid_root_stays_unread", [&] {
        auto f = fixture({4,255});
        const auto s = selection(f);
        require(s.members.size()==1 && s.summary_count==0, "eager disconnected source traversal");
        f["seed"] = Key{1,0,0,0}; rejects(f,"missing");
    });
    test("cancellation_and_host_budget_rollback", [&] {
        auto f = fixture({255}); f["mixed_roots"] = {{0,0x80000000u}}; f["groups"] = {{4,1,1,1}};
        const auto before = surface_paint_host_memory().stats().used_bytes;
        FixtureSource source(f); source.cancel_after = 8;
        bool cancelled = false;
        try { (void)select(source,{0,0,0,1}); }
        catch (const std::runtime_error& e) { cancelled = std::string(e.what()) == "fixture cancelled"; }
        require(cancelled && surface_paint_host_memory().stats().used_bytes == before, "cancel rollback");
        SurfacePaintHostMemoryScope scope(1); bool refused = false;
        try { (void)selection(f); }
        catch (const SurfacePaintHostMemoryScopeExceeded&) { refused = true; }
        require(refused && scope.valid && scope.used_bytes == 0 && scope.rejected_bytes > 0, "budget rollback");
    });
    test("every_checkpoint_cancellation_reclaims_allocations", [&] {
        auto f = fixture({4,255}); f["mixed_roots"] = {{1,0x80000000u}};
        f["groups"] = {{4,1,1,1}}; seam(f,0,0,1,0,true);
        FixtureSource completed(f);
        { const auto s = select(completed,{0,0,0,0}); require(s.members.size()==2,"cancellation fixture"); }
        const auto before = surface_paint_host_memory().stats().used_bytes;
        for (uint64_t checkpoint=1; checkpoint<=completed.checks; ++checkpoint) {
            FixtureSource source(f); source.cancel_after=checkpoint;
            SurfacePaintHostMemoryScope scope(128u << 20);
            bool cancelled = false;
            try { (void)select(source,{0,0,0,0}); }
            catch (const std::runtime_error& e) { cancelled=std::string(e.what())=="fixture cancelled"; }
            require(cancelled && scope.valid && scope.used_bytes==0 &&
                surface_paint_host_memory().stats().used_bytes==before,"checkpoint cancellation leak");
        }
    });
    test("result_ownership_survives_scope_close", [&] {
        auto f = fixture({255}); f["mixed_roots"] = {{0,0x80000000u}};
        f["groups"] = {{4,1,1,1}}; f["seed"] = Key{0,0,0,1};
        const auto before=surface_paint_host_memory().stats().used_bytes;
        Selection result;
        SurfacePaintHostMemoryScope scope(128u << 20);
        result=selection(f);
        require(scope.valid && scope.used_bytes>0 && scope.used_bytes==surface_paint_host_memory().stats().used_bytes-before,
            "result not charged to global and private ownership");
        scope.close();
        require(result.members.size()==1 && result.boundaries.size()==1,"scope closed result lost");
        result=Selection{};
        require(surface_paint_host_memory().stats().used_bytes==before,"closed scope global release");
    });
    bool passed = true;
    for (const auto& row : tests) passed = passed && row.at("passed").get<bool>();
    return {{"status",passed ? "passed" : "failed"},{"tests",tests}};
}
}
