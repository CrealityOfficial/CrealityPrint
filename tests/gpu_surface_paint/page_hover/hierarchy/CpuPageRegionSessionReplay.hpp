#pragma once
#include "CpuPageRegionSession.hpp"
#include "CpuPageRegionGraphReplay.hpp"

namespace Slic3r::GUI::PageHoverTest::cpu_sparse::region_session_replay {
inline void require(bool value,const char* reason){if(!value)throw std::runtime_error(reason);}
struct Input:region_graph_replay::Input {
    std::atomic<bool> hold{false},entered{false},pressure{false},pressure_after_selection{false},fail_publication{false};
    std::atomic<uint64_t> child_reads{0};
    std::atomic<uint64_t> pause_after{UINT64_MAX},scratch_words{32},generation{0},created{0},destroyed{0},wrong_thread{0};
    std::thread::id worker,creator=std::this_thread::get_id();
    SurfacePaintHostVector<uint32_t> foreign_input;
    Input(){foreign_input.resize(16384u);}
    struct Reader final:Source {
        Input& input;RegionSession::Progress progress;void* context;uint64_t checks=0;
        SurfacePaintHostVector<uint32_t> scratch;
        Reader(Input& input,RegionSession::Progress progress,void* context):input(input),progress(progress),context(context) {
            if(input.worker==std::thread::id{})input.worker=std::this_thread::get_id();
            ++input.created;scratch.resize(size_t(input.scratch_words.load()));
        }
        ~Reader(){++input.destroyed;if(std::this_thread::get_id()!=input.worker)++input.wrong_thread;}
        uint32_t facets()const override{return uint32_t(input.labels.size());}
        uint32_t group_count()const override{return uint32_t(input.groups.size());}
        uint32_t root_token(uint32_t r)override{return input.labels.at(r);}
        std::array<uint32_t,4> children(uint32_t g)override{++input.child_reads;return input.groups.at(g);}
        Link neighbor(uint32_t r,uint32_t e)override{return input.links.at(r).at(e);}
        SourceCacheIdentity cache_identity()const noexcept override{return {&input,&input,&input};}
        void check()override {
            ++checks;progress(context);
            if(input.pressure.load())throw std::runtime_error("fixture session low memory");
            if(checks>=input.pause_after.load())while(input.hold.load()) {
                input.entered=true;progress(context);std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
    };
    static void current(const void* p){require(static_cast<const Input*>(p)->generation.load()==0,"fixture session history/ABA changed");}
    static std::unique_ptr<Source> make(const void* p,RegionSession::Progress progress,void* context) {
        return std::make_unique<Reader>(*const_cast<Input*>(static_cast<const Input*>(p)),progress,context);
    }
    static RegionSession::SourceStats stats(const Source& source) {
        auto& input=static_cast<const Reader&>(source).input;
        if(input.pressure_after_selection.load())input.pressure=true;
        return {0u,0u,160u,160u};
    }
    static void publish(const void* p){if(static_cast<const Input*>(p)->fail_publication.load())throw std::bad_alloc();}
    RegionSession::Input session_input(const std::shared_ptr<Input>& owner) {
        return {{std::shared_ptr<const TriangleMesh>(owner,&mesh),owner,current},make,stats,publish};
    }
};
template<class Predicate>inline void until(Predicate&& predicate) {
    const auto deadline=RegionSession::Clock::now()+std::chrono::seconds(5);
    while(!predicate()) {
        require(RegionSession::Clock::now()<deadline,"finite session fixture deadline");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
inline RegionSession::Request request(float angle=30.f,uint32_t root=0u) {
    RegionSession::Request value;value.root={root,0u,0u,0u};value.bary={.2f,.3f,.5f};value.angle=angle;return value;
}
inline RegionSession::Lease await(const std::shared_ptr<RegionSession>& session,uint64_t id) {
    std::optional<RegionSession::Lease> result;until([&]{result=session->poll(id);return bool(result);});return std::move(*result);
}
inline void exact(const RegionSession::Result& result,const std::shared_ptr<Input>& input,float angle,uint32_t root=0u,
                  std::array<float,4> plane={0.f,0.f,0.f,0.f},bool clip=false) {
    require(result.complete,result.error.data());region_graph_replay::Fixture source(input);
    GeometryPredicate predicate(input->mesh,angle,plane,clip);const auto expected=cpu_sparse::select(source,{root,0u,0u,0u},4u,&predicate);
    require(result.selected.members==expected.members&&result.selected.boundaries==expected.boundaries&&
        result.selected.contours==expected.contours,"worker lease changed exact query output");
}
inline void closed(const std::shared_ptr<RegionSession>& session) {
    session->shutdown();const auto stats=session->metrics();
    require(stats.session_closed&&stats.session_valid&&stats.session_live_bytes==0&&stats.session_live_leases==0&&
        stats.cache_bytes==0&&stats.session_peak_bytes<=RegionSession::host_limit_bytes,"session shutdown did not close original joint scope");
}
inline void run() {
    const auto beginning=surface_paint_host_memory().stats().used_bytes;
    {
        auto input=std::make_shared<Input>();
        const auto tree=[&](auto&& self,uint32_t depth)->uint32_t {
            const uint32_t group=uint32_t(input->groups.size());input->groups.push_back({});
            for(uint32_t child=0;child<4u;++child)
                input->groups[group][child]=depth==1u?(child==3u?2u:4u):self(self,depth-1u);
            return 0x80000000u|group;
        };
        input->labels[0]=tree(tree,7u);
        auto config=input->session_input(input);config.graph_cache_limit_bytes=(3ull<<20)+(192ull<<10);
        auto session=RegionSession::create(config);auto q=request(120.f);q.bary={1.f,0.f,0.f};
        auto result=await(session,session->submit(q));
        require(result.result().complete,result.result().error.data());
        require(!session->metrics().cache_ready&&session->metrics().session_fallbacks==1u,
            "partial graph fixture did not exceed its actual byte budget");
        region_graph_replay::Fixture oracle(input);const auto physical=page_hit(oracle,0u,q.bary);
        GeometryPredicate predicate(input->mesh,q.angle,q.plane,q.clipped);
        const auto expected=cpu_sparse::select(oracle,physical.key,physical.material,&predicate);
        require(expected.members==result.result().selected.members&&expected.contours==result.result().selected.contours,
            "partial graph fallback changed exact membership/contours");
        require(input->child_reads<=2u*input->groups.size()+512u,
            "graph capacity fallback rebuilt canonical summaries and adjacency");
        result=RegionSession::Lease{};closed(session);
    }
    {
        auto input=std::make_shared<Input>();input->pressure_after_selection=true;
        auto session=RegionSession::create(input->session_input(input));
        auto q=request();q.compact_render_contours=true;
        auto error=await(session,session->submit(q));
        require(!error.result().complete && std::string(error.result().error.data()).find("low memory")!=std::string::npos,
                "contour sort skipped source pressure after selection");
        error=RegionSession::Lease{};closed(session);
    }
    {
        auto input=std::make_shared<Input>();auto config=input->session_input(input);
        config.graph_cache_limit_bytes=1ull<<20; // Force real graph allocator cap rejection.
        input->links.assign(3u,{});input->join(0,0,1,0); // Root 2 is disconnected, despite the same color.
        auto session=RegionSession::create(config);
        auto first=await(session,session->submit(request()));exact(first.result(),input,30.f);
        const auto builds=session->metrics().cache_builds;
        require(builds==1u&&session->metrics().session_fallbacks==1u,"forced cap did not use exact fallback");
        first=RegionSession::Lease{};
        auto again=await(session,session->submit(request(31.f)));exact(again.result(),input,31.f);
        require(session->metrics().cache_builds==builds,"same canonical seed rebuilt a known oversized graph");
        again=RegionSession::Lease{};
        auto other=await(session,session->submit(request(31.f,1u)));exact(other.result(),input,31.f,1u);
        require(session->metrics().cache_builds==builds,"another proven member rebuilt the same oversized component");
        other=RegionSession::Lease{};
        auto disconnected=await(session,session->submit(request(31.f,2u)));exact(disconnected.result(),input,31.f,2u);
        require(session->metrics().cache_builds==builds+1u,"capacity memo disabled a disconnected same-color region");
        disconnected=RegionSession::Lease{};closed(session);
    }
    {
        auto input=std::make_shared<Input>();
        input->scratch_words=(144ull<<20)/sizeof(uint32_t);
        auto session=RegionSession::create(input->session_input(input));
        auto retained=await(session,session->submit(request()));
        exact(retained.result(),input,30.f);
        require(session->metrics().cache_ready && session->metrics().session_peak_bytes>(128ull<<20),
            "hover did not admit the expanded joint budget");
        input->scratch_words=RegionSession::host_limit_bytes/sizeof(uint32_t);
        auto failed=await(session,session->submit(request(31.f)));
        require(!failed.result().complete,"hover exceeded its bounded joint budget");
        exact(retained.result(),input,30.f);
        failed=RegionSession::Lease{};retained=RegionSession::Lease{};
        closed(session);
    }
    {
        // Child 0 contains four physical leaves, all blue. Corner 1 is also blue, across the center leaf.
        auto input=std::make_shared<Input>();
        input->labels[0]=0x80000000u;
        input->groups={{0x80000001u,4u,2u,3u},{4u,4u,4u,4u}};
        auto session=RegionSession::create(input->session_input(input));
        auto query=request();query.bary={.8f,.1f,.1f};
        auto lease=await(session,session->submit(query));
        const auto& result=lease.result();
        require(result.complete && result.physical_seed==Key{0u,0u,0u,2u} && result.seed==Key{0u,0u,0u,1u},
            "connected hover failed to normalize homogeneous children");
        region_graph_replay::Fixture source(input);
        const std::array<float,3> inside{.55f,.4f,.05f}, outside{.1f,.8f,.1f};
        require(page_hit(source,0u,inside).key!=result.physical_seed && page_seed_contains(result.seed,0u,inside),
            "motion between physical leaves of the same homogeneous triangle restarted selection");
        require(page_hit(source,0u,outside).material==result.material && !page_seed_contains(result.seed,0u,outside),
            "same material in a different logical leaf incorrectly reused selection");
        lease=RegionSession::Lease{};closed(session);
    }
    {
        auto input=std::make_shared<Input>();auto session=RegionSession::create(input->session_input(input));
        require(session->metrics().session_live_bytes==RegionSession::control_reserve_bytes,
            "GUI histories and Source/control objects are missing their joint worker reservation");
        input->hold=true;input->pause_after=50;
        const auto obsolete=session->submit(request());until([&]{return input->entered.load();});
        std::optional<Key> seed;
        require(!session->poll(obsolete, &seed) && seed == Key{0u,0u,0u,0u},
            "pending connected hover did not publish its normalized seed before graph completion");
        input->pause_after=UINT64_MAX;const auto latest=session->submit(request(31.f));input->hold=false;
        require(!session->poll(obsolete, &seed) && !seed, "obsolete request still exposed its seed");
        auto first=await(session,latest);exact(first.result(),input,31.f);
        require(!session->poll(obsolete)&&session->metrics().session_cancelled>0,"cancelled partial request became publishable");
        require(session->metrics().cache_builds>=2,"partial cancelled graph incorrectly survived as a ready cache");
        const auto builds=session->metrics().cache_builds;
        for(float angle:{32.f,45.f,60.f}) {
            first=RegionSession::Lease{};auto id=session->submit(request(angle));first=await(session,id);exact(first.result(),input,angle);
            require(session->metrics().cache_builds==builds,"unseen angle rebuilt a ready graph");
        }
        first=RegionSession::Lease{};input->entered=false;input->hold=true;input->pause_after=10;
        const auto cancelled=session->submit(request(35.f));until([&]{return input->entered.load();});session->cancel(cancelled);
        input->pause_after=UINT64_MAX;input->hold=false;until([&]{return !session->metrics().session_pending;});
        require(!session->poll(cancelled, &seed) && !seed,"cancelled query still exposed a seed or result");
        auto id=session->submit(request(45.f,2u));first=await(session,id);exact(first.result(),input,45.f,2u);
        require(session->metrics().cache_builds==builds,"cancelled query destroyed the ready graph");
        auto clipped=request(60.f);clipped.clipped=true;clipped.plane={1.f,0.f,0.f,-.25f};
        auto second=await(session,session->submit(clipped));exact(second.result(),input,60.f,0u,clipped.plane,true);
        require(session->metrics().session_live_leases==2,"two-slot retained-output inventory missing");
        const auto queued=session->submit(request(32.f));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        require(!session->poll(queued, &seed) && !seed, "queued request exposed a stale seed or a third result");
        first=RegionSession::Lease{};first=await(session,queued);exact(first.result(),input,32.f);
        exact(second.result(),input,60.f,0u,clipped.plane,true);
        region_graph_replay::rejects([&]{session->shutdown();},"release region session leases");
        first=RegionSession::Lease{};second=RegionSession::Lease{};
        input->pressure=true;auto error=await(session,session->submit(request()));
        require(!error.result().complete&&std::string(error.result().error.data()).find("low memory")!=std::string::npos,
            "cache hit skipped source pressure protection");error=RegionSession::Lease{};input->pressure=false;
        auto retained=await(session,session->submit(request()));exact(retained.result(),input,30.f);
        input->scratch_words=RegionSession::host_limit_bytes/sizeof(uint32_t);
        error=await(session,session->submit(request(32.f)));
        require(!error.result().complete,"new query escaped joint cache+retained-output Host cap");
        exact(retained.result(),input,30.f);error=RegionSession::Lease{};input->scratch_words=32;
        retained=RegionSession::Lease{};closed(session);
        require(input->worker!=input->creator&&input->wrong_thread.load()==0,"Source/Selection scope did not stay on the worker");
    }
    {
        auto input=std::make_shared<Input>();input->labels.push_back(4u);input->links.push_back({});
        input->mesh.its.indices.push_back(input->mesh.its.indices[0]);
        auto session=RegionSession::create(input->session_input(input));
        auto old=await(session,session->submit(request()));exact(old.result(),input,30.f);
        const auto before=session->metrics().cache_builds;
        auto other=await(session,session->submit(request(45.f,3u)));exact(other.result(),input,45.f,3u);
        require(session->metrics().cache_builds==before+1,"cross-component seed did not perform one bounded rebuild");
        exact(old.result(),input,30.f);old=RegionSession::Lease{};other=RegionSession::Lease{};
        input->generation=1;auto stale=await(session,session->submit(request()));
        require(!stale.result().complete,"old source cohort survived history ABA");stale=RegionSession::Lease{};closed(session);
    }
    {
        auto input=std::make_shared<Input>();auto session=RegionSession::create(input->session_input(input));
        auto old=await(session,session->submit(request()));exact(old.result(),input,30.f);
        input->fail_publication=true;const auto failed=session->submit(request(32.f));
        bool terminal=false;until([&]{try{(void)session->poll(failed);}catch(const std::exception&){terminal=true;}return terminal;});
        exact(old.result(),input,30.f); // A fatal worker must retain this payload until lease release.
        old=RegionSession::Lease{};session->shutdown();const auto stats=session->metrics();
        require(stats.session_closed&&!stats.session_valid&&stats.session_live_bytes==0,"terminal worker did not safely drain leases");
    }
    {
        auto input=std::make_shared<Input>();std::weak_ptr<Input> witness=input;
        auto session=RegionSession::create(input->session_input(input));
        auto last=await(session,session->submit(request()));
        session.reset();input.reset();require(!witness.expired()&&!last.result().selected.members.empty(),
            "last GUI lease lost its owning worker or immutable input");
        last=RegionSession::Lease{};require(witness.expired(),"last lease failed to join and release its source outside worker scope");
    }
    require(surface_paint_host_memory().stats().used_bytes==beginning,"worker session or foreign Input memory leaked/mischarged");
}
} // namespace Slic3r::GUI::PageHoverTest::cpu_sparse::region_session_replay
