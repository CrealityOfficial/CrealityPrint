#include "PageFillSession.hpp"
#include "PageTrianglePreview.hpp"
#include "PageFillClickQuery.hpp"
#include "PageRegionSource.hpp"
#include "CpuPageClip.hpp"
#include "CpuPageFillBatch.hpp"
#include "CpuPageFillMembers.hpp"
#include "CpuPageRegionSession.hpp"
#include "DirectPageArchiveQuery.hpp"
#include "CpuSparsePageSource.hpp"
#include "PageFillMemory.hpp"
#include "PageContourBuffers.hpp"
#include "SeedBarycentrics.hpp"
#include "SourceNormalDiagnostics.hpp"
#include "../Integration/StrokeQueue.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/GLShader.hpp"
#include "libslic3r/PaintProfiling.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <limits>
#include <optional>
#include <cstdlib>

namespace Slic3r::GUI::PageFill {
namespace {
using Clock = std::chrono::steady_clock;
using RegionSession = cpu_sparse::RegionSession;
using PageSource = cpu_sparse::PageSource;
static_assert(sizeof(PageSource) <= 65536u, "Page fill source exceeds control reservation");

void copy_error(std::array<char, 512>& output, const char* message) noexcept
{
    size_t i = 0;
    for (; i + 1u < output.size() && message[i]; ++i) output[i] = message[i];
    output[i] = '\0';
}

// Restores every GL binding changed by the contour without touching the
// caller's program ownership in GUI_App.
struct DrawState {
    GLint program = 0, vao = 0, storage = 0, depth = 0;
    std::array<GLint, 3> buffers{};
    std::array<GLint64, 3> offsets{}, sizes{};
    GLboolean depth_write = GL_TRUE, depth_test = GL_FALSE;
    static constexpr std::array<GLuint, 3> slots{2u, 5u, 6u};
    DrawState()
    {
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &storage);
        glGetIntegerv(GL_DEPTH_FUNC, &depth);
        glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_write);
        depth_test = glIsEnabled(GL_DEPTH_TEST);
        for (size_t i = 0; i < slots.size(); ++i) {
            glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, slots[i], &buffers[i]);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, slots[i], &offsets[i]);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, slots[i], &sizes[i]);
        }
    }
    ~DrawState()
    {
        for (size_t i = 0; i < slots.size(); ++i) {
            if (buffers[i] && sizes[i] > 0)
                glBindBufferRange(GL_SHADER_STORAGE_BUFFER, slots[i], GLuint(buffers[i]), GLintptr(offsets[i]), GLsizeiptr(sizes[i]));
            else glBindBufferBase(GL_SHADER_STORAGE_BUFFER, slots[i], GLuint(buffers[i]));
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, GLuint(storage));
        glBindVertexArray(GLuint(vao));
        glDepthFunc(GLenum(depth)); glDepthMask(depth_write);
        if (depth_test) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
        glUseProgram(GLuint(program));
    }
};

using SourceInput = PageRegionSource;

bool direct_fill_enabled()
{
    // Process-local A/B escape hatch. No installed application settings change.
    const char* value=std::getenv("CREALITY_PAINT_DIRECT_PAGE_PREVIEW");
    return !value || std::string(value)!="0";
}

bool direct_fill_query(const void* pointer,cpu_sparse::Source&,const RegionSession::Request& request,
    const cpu_sparse::Key& seed,uint32_t material,cpu_sparse::Selection& output,cpu_sparse::direct::Stats& stats,
    cpu_sparse::direct::WholeFaceIndex& whole_faces)
{
    if(request.clipped)throw cpu_sparse::direct::Unsupported("direct Page clipping uses precise fallback");
    const auto& source = *static_cast<const SourceInput*>(pointer);
    DirectPageArchiveQuery input(source,request.angle,request.plane,request.predicates);
    try {
        auto result=cpu_sparse::direct::query(input,seed,material,*request.cancelled,stats,
            std::thread::hardware_concurrency(),input.whole_faces(whole_faces));
        input.copy_decode_stats(stats);
        output=std::move(result);
        return true;
    } catch (const std::exception& error) {
        if (!request.cancelled->load(std::memory_order_relaxed)) {
            input.copy_decode_stats(stats);
            const auto* scope=surface_paint_host_memory_scope();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_fill_direct result=rejected reason=\"" << error.what()
                    << "\" request=" << request.gui_request << " facet=" << seed[0] << " material=" << material
                    << " direct_phase=" << stats.phase << " candidate_roots=" << stats.candidate_roots
                    << " groups=" << stats.groups << " selected_members=" << stats.selected_members
                    << " raw_contours=" << stats.raw_contours << " contour_limit_bytes=" << ContourLimits::data_bytes
                    << " host_limit_bytes=" << (scope?scope->limit_bytes:0u)
                    << " host_peak_bytes=" << (scope?scope->peak_bytes:0u)
                    << " plan_ms=" << stats.plan_ms << " decode_connect_ms=" << stats.decode_connect_ms
                    << " seams_ms=" << stats.seams_ms << " members_ms=" << stats.members_ms
                    << " contours_ms=" << stats.contours_ms;
            });
        }
        throw;
    }
}

std::unique_ptr<cpu_sparse::Source> make_fill_source(const void* pointer,
    RegionSession::Progress progress, void* context)
{
    const auto& input = *static_cast<const SourceInput*>(pointer);
    return std::make_unique<PageSource>(*input.owner, *input.topology, progress, context,
        nullptr, 32u, 256u, true, 1u, false,
        cpu_sparse::QueryDeadline::Clock::time_point::max(), RegionSession::host_limit_bytes);
}

RegionSession::SourceStats fill_source_stats(const cpu_sparse::Source& source)
{
    const auto& page = static_cast<const PageSource&>(source);
    return {page.page_reads(), page.group_count(), page.source_content_peak_bytes(), page.configured_source_content_bytes()};
}

cpu_sparse::FillBatchSeed seed(const TriangleMesh& mesh, uint32_t facet, const Vec3f& point)
{
    if (facet >= mesh.its.indices.size()) throw std::runtime_error("Page fill seed facet unavailable");
    const auto& face = mesh.its.indices[facet];
    const auto& a = mesh.its.vertices[face[0]];
    const auto& b = mesh.its.vertices[face[1]];
    const auto& c = mesh.its.vertices[face[2]];
    std::array<float, 2> bary{};
    if (!seed_barycentrics({a.x(), a.y(), a.z()}, {b.x(), b.y(), b.z()}, {c.x(), c.y(), c.z()},
            {point.x(), point.y(), point.z()}, bary))
        throw std::runtime_error("Page fill degenerate/nonfinite seed");
    return {facet, {1.f - bary[0] - bary[1], bary[0], bary[1]}};
}

void report_hover_invalid_normal(const void* pointer, const RegionSession::Request& query,
                                 const InvalidSourceNormal& failure) noexcept
{
    const auto& source = *static_cast<const SourceInput*>(pointer);
    PaintProfiling::log_info([&](auto& log) {
        write_invalid_source_normal(log, failure, query.angle, "hover");
        log << " request=" << query.gui_request << " session_request=" << query.id
            << " parameter_generation=" << query.parameter_generation << " seed_facet=" << query.root[0]
            << " mesh_revision=" << source.mesh_revision
            << " commit_revision=" << source.baseline.revision.commit_revision
            << " source_facets=" << source.geometry->its.indices.size()
            << " authority_retained=1";
    });
}

bool effective_clip(const TriangleMesh& mesh, const Vec4f& plane)
{
    const auto bounds = mesh.bounding_box();
    return cpu_sparse::clip_may_remove_geometry({plane.x(), plane.y(), plane.z(), plane.w()},
        {bounds.min.x(), bounds.min.y(), bounds.min.z()}, {bounds.max.x(), bounds.max.y(), bounds.max.z()});
}

struct FillHandoff {
    std::weak_ptr<GpuPaintQueuedStroke> input;
    std::shared_ptr<SourceInput> source;
    std::shared_ptr<const cpu_sparse::FillMembers> members;
    cpu_sparse::Key seed{};
    uint32_t material=0;
    float angle=-1.f;
    SelectionMode mode=SelectionMode::Connected;
    SmartFillParameters smart_fill;
    Vec4f plane=Vec4f::Zero();
    Transform3d transform=Transform3d::Identity();
    int mesh=-1;
    bool clipped=false;

    bool cold_rebound=false, component_reusable=false;
    const char* miss_reason(const GpuPaintQueuedStroke& stroke,const SourceInput& current,const Vec4f& clip,bool clipping) const {
        if(stroke.operation!=GpuPaintOperationKind::Fill || stroke.mesh_idx!=mesh)return "tool_or_mesh";
        if(stroke.mesh_revision!=source->mesh_revision)return "mesh_revision";
        if(stroke.fill_angle!=angle || stroke.fill_mode!=mode ||
           (mode==SelectionMode::SmartFill && stroke.smart_fill!=smart_fill))return "fill_parameters";
        if(stroke.transform.matrix()!=transform.matrix())return "transform";
        if(clipping!=clipped || (clipped && clip!=plane))return "clipping";
        if(current.geometry!=source->geometry || current.topology!=source->topology || current.owner!=source->owner)
            return "source_owner";
        if(current.mesh_revision!=source->mesh_revision || current.baseline.revision!=source->baseline.revision)
            return "source_revision";
        if(current.baseline.receipt!=source->baseline.receipt || current.baseline.archive!=source->baseline.archive)
            return "source_storage";
        if(!source->owner->page_history_snapshot_is_current(source->history))return "history_snapshot";
        for(const auto& sample:stroke.samples) {
            if(sample.facet_hint<0)return "seed_unavailable";
            const auto hit=PageFill::seed(*source->geometry,uint32_t(sample.facet_hint),sample.p0);
            if(cpu_sparse::frozen_selection_member(members->selection,hit.root,hit.bary)!=std::optional<cpu_sparse::Key>(seed))return "seed_outside_member";
        }
        return stroke.samples.empty()?"empty_stroke":nullptr;
    }
    bool matches(const GpuPaintQueuedStroke& stroke,const SourceInput& current,const Vec4f& clip,bool clipping) const {
        return miss_reason(stroke,current,clip,clipping)==nullptr;
    }
};

struct FillWork {
    std::atomic<bool> cancelled{false};
    std::shared_ptr<SourceInput> source;
    std::shared_ptr<const GpuPaintQueuedStroke> stroke;
    std::shared_ptr<GpuPaintRegionEdit> region;
    cpu_sparse::FillBatchStats stats;
    std::shared_ptr<FillHandoff> handoff;
    bool reused=false, direct_used=false;
    ClickQueryStats direct_stats;
    std::array<char,512> direct_fallback{};
    const char* route="precise";
    uint64_t cold_reads=0, cold_read_bytes=0;
    uint64_t handoff_bytes=0;
    std::array<char, 512> error{};
    Vec4f plane = Vec4f::Zero();
    Clock::time_point began;
    double elapsed_ms = 0;
    uint64_t host_peak = 0, page_reads = 0;
    size_t sample_index = 0;
    bool complete = false, clipped = false;

    static void progress(void* pointer)
    {
        const auto& work = *static_cast<FillWork*>(pointer);
        if (work.cancelled.load(std::memory_order_relaxed)) throw std::runtime_error("Page fill cancelled");
        // Deadline, source and low-memory checks are batched by PageSource.
        // Geometry operations only need the cheap cancellation test here.
    }
    template<class Log> void write_query_diagnostics(Log& log) const
    {
        const auto& q=direct_stats.query;
        log << " route=" << route << " direct_used=" << direct_used
            << " page_reads=" << page_reads << " cold_blocks=" << cold_reads << " cold_read_bytes=" << cold_read_bytes
            << " visited_members=" << stats.visited_members << " discovered_members=" << stats.discovered_members
            << " progress_sample_members=256 seed_root=" << stats.seed_root
            << " seed_depth=" << stats.seed_depth << " seed_material=" << stats.seed_material
            << " direct_stage=" << q.phase << " direct_candidates=" << q.candidate_roots
            << " whole_faces=" << q.whole_faces
            << " indexed_splits=" << q.indexed_splits << " patch_roots=" << q.patch_roots
            << " direct_groups=" << q.groups << " direct_members=" << q.selected_members
            << " direct_seed_page_reads=" << direct_stats.page_reads
            << " direct_physical_pages=" << q.physical_pages << " direct_canonical_pages=" << q.canonical_pages
            << " direct_encoded_blocks=" << q.encoded_blocks << " direct_cold_blocks=" << q.cold_blocks
            << " direct_query_ms=" << direct_stats.elapsed_ms << " direct_plan_ms=" << q.plan_ms
            << " direct_decode_connect_ms=" << q.decode_connect_ms << " direct_seams_ms=" << q.seams_ms
            << " direct_members_ms=" << q.members_ms << " direct_host_peak_bytes=" << direct_stats.host_peak_bytes
            << " direct_host_limit_bytes=" << ContourLimits::hover_host_bytes
            << " direct_fallback=\"" << direct_fallback.data() << "\"";
    }
    void run() noexcept
    {
        ClickSelection direct_selection;
        const char* ineligible=handoff?"completed_handoff":
            stroke->operation!=GpuPaintOperationKind::Fill?"not_fill":
            stroke->fill_mode!=SelectionMode::Connected?"selection_mode":
            clipped?"clipping":stroke->samples.size()!=1u?"multiple_seeds":
            !direct_fill_enabled()?"direct_disabled":nullptr;
        if(ineligible)copy_error(direct_fallback,ineligible);
        if(!ineligible) {
            struct RecordSeedReads {FillWork& work;~RecordSeedReads(){work.page_reads=work.direct_stats.page_reads;}} reads{*this};
            route="direct";stats.phase="direct_query";
            try {
                const auto& sample=stroke->samples.front();
                if(sample.facet_hint<0)throw std::runtime_error("Page fill frozen facet unavailable");
                const auto hit=seed(*source->geometry,uint32_t(sample.facet_hint),sample.p0);
                direct_selection=query_click_members(*source,hit.root,hit.bary,stroke->target,stroke->fill_angle,
                    cancelled,began+std::chrono::seconds(30),direct_stats);
                direct_used=!direct_stats.exact_fallback;
                if(direct_stats.exact_fallback)route="precise_fallback";
            } catch(const cpu_sparse::direct::Unsupported& failure) {
                copy_error(direct_fallback,failure.what());route="precise_fallback";
            } catch(const std::bad_alloc& failure) {
                copy_error(direct_fallback,failure.what());route="precise_fallback";
            } catch(const std::exception& failure) {
                copy_error(error,failure.what());
                elapsed_ms=std::chrono::duration<double,std::milli>(Clock::now()-began).count();return;
            } catch(...) {
                copy_error(error,"Page fill direct query failure");
                elapsed_ms=std::chrono::duration<double,std::milli>(Clock::now()-began).count();return;
            }
        }
        SurfacePaintHostMemoryScope scope(cpu_sparse::kFillHostLimitBytes);
        bool charged = false;
        try {
            surface_paint_host_memory().acquire(RegionSession::control_reserve_bytes, SurfacePaintHostMemoryKind::Scratch); charged = true;
            progress(this);
            SourceInput::check(source.get());
            std::optional<cpu_sparse::FillMembers::Admission> retained;
            if(handoff) {
                retained.emplace(scope,*handoff->members);handoff_bytes=handoff->members->bytes;
            } else if(direct_selection.members)retained.emplace(scope,*direct_selection.members);
            const auto check=[&] {
                progress(this);
                if(Clock::now()-began>=std::chrono::seconds(30))throw std::runtime_error("Page fill gesture deadline");
                SourceInput::check(source.get());page_host_memory_checkpoint();
            };
            if(handoff && handoff->matches(*stroke,*source,plane,clipped)) {
                route="hover_members";
                stats.seeds=stroke->samples.size();stats.queries=0;stats.phase="hover_member_adapter";
                const uint32_t material=handoff->mode==SelectionMode::SmartFill ?
                    (stroke->target==0u?1u:0u) : handoff->material;
                stats.selected=stroke->target==material?0u:handoff->members->selection.members.size();
                stats.noop_seeds=stats.selected?0u:stats.seeds;
                stats.covered_seeds=stats.selected?stats.seeds:0u;
                region=cpu_sparse::make_fill_region(handoff->members->selection,material,stroke->target,
                    uint32_t(source->geometry->its.indices.size()),source->baseline.revision,scope.used_bytes,check);
                check();reused=true;complete=true;
            } else if(direct_selection.members) {
                stats.seeds=1u;stats.queries=1u;stats.phase="direct_member_adapter";
                stats.selected=stroke->target==direct_selection.material?0u:direct_selection.members->selection.members.size();
                stats.noop_seeds=stats.selected?0u:1u;stats.queries=stats.selected?1u:0u;
                region=cpu_sparse::make_fill_region(direct_selection.members->selection,direct_selection.material,
                    stroke->target,uint32_t(source->geometry->its.indices.size()),source->baseline.revision,
                    scope.used_bytes,check);
                check();complete=true;
            } else {
                // GUI validation normally discards incompatible packets before launch.
                // Retain its private admission even if a late mismatch reaches here.
                PageSource page(*source->owner, *source->topology, progress, this, nullptr, 32u, 256u, true, 1u, false,
                    began+std::chrono::seconds(30), cpu_sparse::kFillHostLimitBytes);
                SourceInput::check(source.get());
                std::optional<cpu_sparse::GeometryPredicate> predicate;
                const auto mode = stroke->operation == GpuPaintOperationKind::Triangle ?
                    SelectionMode::Triangle : stroke->fill_mode;
                if (mode == SelectionMode::SmartFill || (mode == SelectionMode::Connected && (clipped || stroke->fill_angle >= 0.f)))
                    predicate.emplace(*source->geometry, stroke->fill_angle,
                        std::array<float, 4>{plane.x(), plane.y(), plane.z(), plane.w()}, clipped);
                const auto get_seed = [&](size_t index) {
                    progress(this);
                    sample_index = index;
                    const auto& sample = stroke->samples[index];
                    if (sample.facet_hint < 0) throw std::runtime_error("Page fill frozen facet unavailable");
                    return seed(*source->geometry, uint32_t(sample.facet_hint), sample.p0);
                };
                const auto record_reads=[&] {
                    page_reads=page.page_reads();cold_reads=page.stats().cold_blocks;
                    cold_read_bytes=page.stats().cold_read_bytes;
                };
                try {
                    region = cpu_sparse::build_fill_batch(page, stroke->samples.size(), get_seed, stroke->target,
                        source->baseline.revision, predicate ? &*predicate : nullptr, stats, [&] { progress(this); }, mode,
                        source->geometry.get(), &stroke->smart_fill);
                    page.check(); progress(this); SourceInput::check(source.get());
                } catch(...){record_reads();throw;}
                record_reads();
                check();complete = true;
            }
        } catch (const InvalidSourceNormal& failure) {
            copy_error(error, failure.what());
            PaintProfiling::log_info([&](auto& log) {
                write_invalid_source_normal(log, failure, stroke->fill_angle, "click");
                log << " queue_id=" << stroke->id << " object_id=" << stroke->object_id
                    << " volume_id=" << stroke->volume_id << " mesh_idx=" << stroke->mesh_idx
                    << " mesh_revision=" << source->mesh_revision
                    << " commit_revision=" << source->baseline.revision.commit_revision
                    << " source_facets=" << source->geometry->its.indices.size()
                    << " sample_index=" << sample_index
                    << " seed_facet=" << (sample_index < stroke->samples.size() ? stroke->samples[sample_index].facet_hint : -1)
                    << " samples=" << stroke->samples.size() << " authority_retained=1";
            });
        } catch (const std::exception& failure) { copy_error(error, failure.what()); }
        catch (...) { copy_error(error, "Page fill worker failure"); }
        if (charged) surface_paint_host_memory().release(RegionSession::control_reserve_bytes, SurfacePaintHostMemoryKind::Scratch);
        host_peak = scope.peak_bytes;
        if (!scope.valid || host_peak > cpu_sparse::kFillHostLimitBytes) {
            complete = false; copy_error(error, "Page fill joint Host ownership/cap");
        }
        elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - began).count();
        scope.close(); // RegionCells retains its global allocation charge until executor retirement.
    }
};
} // namespace

struct PageFillSession::Impl {
    Observation observed;
    std::shared_ptr<DrawObserver> draw_observer;
    Vec3f hit = Vec3f::Zero(), submitted_hit = Vec3f::Zero();
    bool hit_needs_check = false;
    float angle = -1.f;
    SmartFillParameters smart_fill;
    double clip_ratio = 0;
    Vec4f clip = Vec4f::Zero();
    Transform3d transform = Transform3d::Identity();
    Matrix4d view = Matrix4d::Identity(), projection = Matrix4d::Identity();
    std::array<int, 4> viewport{};
    std::weak_ptr<const TriangleMesh> parameter_geometry;
    std::weak_ptr<const SurfacePaintFacetTopology> parameter_topology;
    std::weak_ptr<const GpuPaintCanonicalPageReceipt> parameter_receipt;
    std::weak_ptr<const GpuPaintWorkingPageArchive> parameter_archive;
    uint64_t parameter_mesh_revision = 0;
    bool parameters_valid = false, dirty = false, clipped = false;
    Clock::time_point requested{};
    uint64_t query_id = 0;
    uint32_t submitted_facet = UINT32_MAX;
    bool coalesce_motion = false;
    std::shared_ptr<SourceInput> source;
    std::shared_ptr<RegionSession> session;
    std::optional<RegionSession::Lease> lease;
    std::shared_ptr<GpuPaintPagedStoreResidency> residency;
    SurfacePaintRevision residency_revision{};
    GLuint positions = 0, indices = 0, vao = 0;
    PageContourBuffers contours;
    GLsync fence = nullptr;
    bool contour_retired = false;
    Clock::time_point contour_retired_at{};
    std::unique_ptr<GLShaderProgram> shader;
    std::shared_ptr<FillWork> fill;
    std::unique_ptr<PageTrianglePreview> triangle_preview;
    std::shared_ptr<FillHandoff> handoff, cold_members;
    std::shared_ptr<SourceInput> preparing_fill_source;
    std::future<void> fill_future;
    std::weak_ptr<GpuPaintQueuedStroke> fill_input;
    Clock::time_point fill_requested{};

    bool collect_contour(bool wait = false)
    {
        if (!contour_retired) return true;
        if (fence) {
            const GLenum status = glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
            if (status == GL_WAIT_FAILED) throw std::runtime_error("Page fill contour retirement failed");
            if (status == GL_TIMEOUT_EXPIRED) {
                if (!wait) {
                    if (Clock::now() - contour_retired_at >= std::chrono::seconds(30))
                        throw std::runtime_error("Page fill contour retirement deadline");
                    return false;
                }
                glFinish();
            }
            glDeleteSync(fence); fence = nullptr;
        }
        contours.release(); contour_retired = false;
        return true;
    }
    void invalidate(HoverStatus state = HoverStatus::Inactive) noexcept
    {
        if (draw_observer) { draw_observer->cancel(); draw_observer.reset(); }
        if (session && query_id) session->cancel(query_id);
        lease.reset(); query_id = 0; hit_needs_check = false;
        if (!contour_retired && (contours.count() != 0 || fence != nullptr))
            contour_retired_at = Clock::now();
        contour_retired = contours.count() != 0 || fence != nullptr;
        observed.status = state; observed.selected = observed.edges = 0; observed.first_draw_ms = 0;
        observed.first_draw_us = 0; observed.upload_cpu_ms = observed.draw_submit_cpu_ms = 0;
        observed.selection_ready = false; observed.raw_edges = observed.contour_data_bytes = 0;
        observed.contour_compaction_ms = 0;
        dirty = state == HoverStatus::Pending;
    }
    void close_source()
    {
        invalidate();
        if (session) session->shutdown();
        session.reset(); source.reset(); residency.reset(); cold_members.reset();
    }
    std::shared_ptr<FillHandoff> completed_members(std::shared_ptr<SourceInput> input,bool rebound)
    {
        if(!observed.selection_ready || !lease || !source)return {};
        const auto& result=lease->result();
        if(!result.complete || result.selected.members.empty())return {};
        auto packet=std::make_shared<FillHandoff>();
        packet->source=std::move(input);packet->seed=result.seed;packet->material=result.material;
        packet->angle=angle;packet->plane=clip;packet->clipped=clipped;
        packet->mode=observed.selection_mode;packet->smart_fill=smart_fill;
        packet->transform=transform;packet->mesh=observed.mesh;packet->cold_rebound=rebound;
        packet->component_reusable=result.component_reusable;
        packet->members=cpu_sparse::FillMembers::share(result.selected,[&]{
            SourceInput::check(packet->source.get());page_host_memory_checkpoint();
        });
        return packet;
    }
    std::shared_ptr<FillHandoff> retain_cold_members()
    {
        if(!source || !lease || !observed.selection_ready)return {};
        auto rebound=source->rebind_exact_cold();
        if(!rebound)return {};
        auto packet=completed_members(std::move(rebound),true);
        if(packet)PaintProfiling::log_info([&](auto& log){
            log << "phase=gpu_paint_fill_handoff result=cold_rebound reason=verified_exact_storage"
                << " request=" << observed.request << " selected=" << packet->members->selection.members.size()
                << " retained_bytes=" << packet->members->bytes
                << " commit_revision=" << packet->source->baseline.revision.commit_revision;
        });
        return packet;
    }
    void cancel_fill() noexcept
    {
        if (fill) fill->cancelled.store(true, std::memory_order_relaxed);
        if (fill_future.valid()) try { fill_future.get(); } catch (...) {}
        fill.reset(); preparing_fill_source.reset(); fill_input.reset(); handoff.reset();
    }
    bool current(const GpuPaintMeshResources& resources,
        const std::shared_ptr<const TriangleMesh>& geometry,
        const std::shared_ptr<const SurfacePaintFacetTopology>& topology) const
    {
        return source && source->matches(resources, geometry, topology) &&
            resources.paged_store_residency == residency && residency->revision() == residency_revision &&
            resources.source_position_buffer == positions && resources.source_facet_index_buffer == indices;
    }
    void request()
    {
        invalidate(HoverStatus::Pending); ++observed.request;
        requested = Clock::now(); observed.error = {};
    }
    void check(const GpuPaintMeshResources& resources,
        const std::shared_ptr<const TriangleMesh>& geometry,
        const std::shared_ptr<const SurfacePaintFacetTopology>& topology) const
    {
        if (!current(resources, geometry, topology)) throw std::runtime_error("Page fill hover source changed");
        // A completed worker lease has already passed the query deadline. Its
        // remaining upload deadline is a display failure, not selection loss.
        if (!lease && Clock::now() - requested >= std::chrono::seconds(30))
            throw std::runtime_error("Page fill hover deadline");
        page_host_memory_checkpoint();
    }
    void fence_contour()
    {
        if (fence) glDeleteSync(fence);
        fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0); glFlush();
        if (!fence) { glFinish(); throw std::runtime_error("Page fill contour fence"); }
    }
    void reject_display() noexcept
    {
        // Cover any partial upload/draw that followed the last successful fence.
        if (contours.count()) try { fence_contour(); } catch (...) {}
        if (draw_observer) { draw_observer->cancel(); draw_observer.reset(); }
        contour_retired = contours.count() != 0 || fence != nullptr;
        contour_retired_at = Clock::now(); observed.status = HoverStatus::Rejected;
    }
    bool upload(const GpuPaintMeshResources& resources)
    {
        if (Clock::now() - requested >= std::chrono::seconds(30))
            throw std::runtime_error("Page fill contour upload deadline");
        const auto& selected = lease->result().selected;
        if (fence) {
            const auto status = glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
            if (status == GL_TIMEOUT_EXPIRED) return false;
            if (status == GL_WAIT_FAILED) throw std::runtime_error("Page fill contour upload wait failed");
            glDeleteSync(fence); fence = nullptr;
        }
        const auto before = contours.bytes();
        const bool complete = contours.append(selected.contours.data(), selected.contours.size(), [&](uint64_t bytes) {
            uint64_t retained = 0, peak = 0;
            if (!admit_current_contour(resources, bytes, residency->staged_budget_bytes(), retained, peak))
                throw std::runtime_error("Page fill contour residency admission");
        });
        if (contours.bytes() != before) fence_contour();
        if (!shader) {
            auto candidate = std::make_unique<GLShaderProgram>();
            GLShaderProgram::ShaderFilenames files{};
            files[size_t(GLShaderProgram::EShaderType::Vertex)] = "140/surface_paint/gpu_page_fill_contour.vs";
            files[size_t(GLShaderProgram::EShaderType::Fragment)] = "140/surface_paint/gpu_page_fill_contour.fs";
            if (!candidate->init_from_files("gpu_page_fill_contour", files))
                throw std::runtime_error("Page fill contour shader unavailable");
            shader = std::move(candidate);
        }
        if (!vao) glGenVertexArrays(1, &vao);
        if (!vao || glGetError() != GL_NO_ERROR) throw std::runtime_error("Page fill contour upload failed");
        if (Clock::now() - requested >= std::chrono::seconds(30))
            throw std::runtime_error("Page fill contour upload deadline");
        return complete;
    }
};

PageFillSession::PageFillSession() : m_impl(std::make_unique<Impl>()) {}
PageFillSession::~PageFillSession() { release(); }

bool PageFillSession::supported(const GpuPaintMeshResources* resources) noexcept
{
    if (!GLAD_GL_VERSION_4_3 || !glBindBufferBase || !glFenceSync || !resources)
        return false;
    if (resources->page_authority_residency_pending &&
        resources->page_authority_residency_pending->status() != GpuPaintPagedStoreResidencyStatus::Rejected) return true;
    if (!resources->paged_store_residency) return false;
    const auto& residency = resources->paged_store_residency;
    if (residency->status() == GpuPaintPagedStoreResidencyStatus::Pending) return true;
    if (residency->status() != GpuPaintPagedStoreResidencyStatus::Ready) return false;
    if (!resources->source_position_buffer || !resources->source_facet_index_buffer) return false;
    const auto owner = residency->canonical_store_owner();
    if (!owner) return false;
    const auto page = owner->current_page_baseline();
    // valid() also authenticates the receipt-free, immutable default Page.
    return page.valid() && page.archive && page.root_count == resources->source_facet_count;
}

void PageFillSession::move(int mesh, uint32_t facet, const Vec3f& hit)
{
    auto& state = *m_impl;
    const bool same_mesh = state.observed.mesh == mesh;
    const bool same_facet = same_mesh && state.observed.facet == facet;
    if (same_facet && state.hit == hit) return;
    state.observed.mesh = mesh; state.observed.facet = facet; state.hit = hit;
    if (mesh < 0 || facet == UINT32_MAX) {
        state.invalidate();
    } else if (same_mesh && state.observed.selection_mode == SelectionMode::Connected &&
               state.observed.selection_ready && state.lease && state.observed.status != HoverStatus::Rejected) {
        // Keep the immutable result and GL buffers until render validates the
        // current source/parameters and proves membership of this latest hit.
        state.hit_needs_check = true;
    } else if (same_mesh && state.observed.selection_mode == SelectionMode::Connected &&
               state.observed.status == HoverStatus::Pending && (!state.query_id || state.coalesce_motion)) {
        // Preserve the running component query. Before submission render takes
        // the latest hit directly. Afterwards it must prove membership first.
        state.hit_needs_check = state.query_id != 0;
    } else if (same_facet && state.observed.selection_mode != SelectionMode::Triangle &&
               (state.observed.status == HoverStatus::Pending || state.observed.selection_ready)) {
        // Before submit, the next render takes the latest hit. Afterwards it must prove leaf membership.
        state.hit_needs_check = state.query_id != 0 && state.hit != state.submitted_hit;
    } else {
        state.request();
    }
}

bool PageFillSession::pending() const noexcept
{
    return m_impl->hit_needs_check || m_impl->observed.status == HoverStatus::Pending ||
        m_impl->contour_retired;
}
void PageFillSession::prepare_fill(const std::shared_ptr<GpuPaintQueuedStroke>& stroke) noexcept
{
    auto& state=*m_impl;
    state.handoff.reset();
    const auto miss=[&](const char* reason) {
        PaintProfiling::log_info([&](auto& log){log << "phase=gpu_paint_fill_handoff result=recompute reason=" << reason
            << " queue_id=" << (stroke?stroke->id:0u) << " request=" << state.observed.request
            << " selection_ready=" << state.observed.selection_ready;
        });
    };
    try {
        if(!stroke || stroke->operation!=GpuPaintOperationKind::Fill){miss("not_fill");return;}
        if(state.observed.selection_mode==SelectionMode::Triangle){miss("triangle_hover");return;}
        std::shared_ptr<FillHandoff> packet;
        if(state.observed.selection_ready && state.lease && state.source) {
            if(state.source->owner->page_history_snapshot_is_current(state.source->history))
                packet=state.completed_members(state.source,false);
            else packet=state.retain_cold_members();
        }
        if(!packet && state.cold_members)packet=std::make_shared<FillHandoff>(*state.cold_members);
        if(!packet){miss("no_current_completed_members");return;}
        packet->input=stroke;
        if(packet->component_reusable && !stroke->samples.empty() && stroke->samples.front().facet_hint>=0) {
            const auto& sample=stroke->samples.front();
            const auto hit=PageFill::seed(*packet->source->geometry,uint32_t(sample.facet_hint),sample.p0);
            const auto member=cpu_sparse::frozen_selection_member(packet->members->selection,hit.root,hit.bary);
            if(!member){miss("seed_outside_component");return;}
            packet->seed=*member;
        }
        const auto& c=stroke->clipping;
        const Vec4f plane=c.is_active()?Vec4f(c.normal.x(),c.normal.y(),c.normal.z(),-c.offset):Vec4f::Zero();
        if(const auto* reason=packet->miss_reason(*stroke,*packet->source,plane,effective_clip(*packet->source->geometry,plane))) {
            miss(reason);return;
        }
        state.handoff=std::move(packet);state.cold_members.reset();
        PaintProfiling::log_info([&](auto& log){log << "phase=gpu_paint_fill_handoff result=retained queue_id=" << stroke->id
            << " cold_rebound=" << state.handoff->cold_rebound
            << " retained_bytes=" << state.handoff->members->bytes;
        });
    } catch(const std::exception& failure) {try{miss(failure.what());}catch(...){}}
    catch(...) {}
}

void PageFillSession::cancel() noexcept { m_impl->invalidate(); }
ContourRetirement PageFillSession::poll_contour_retirement() noexcept
{
    try {
        return m_impl->collect_contour() ? ContourRetirement::Ready : ContourRetirement::Pending;
    } catch (const std::exception& failure) {
        m_impl->observed.status = HoverStatus::Rejected;
        copy_error(m_impl->observed.error, failure.what());
        return ContourRetirement::Rejected;
    }
}
void PageFillSession::cancel_fill() noexcept { m_impl->cancel_fill(); }
void PageFillSession::release() noexcept
{
    auto& state = *m_impl;
    state.cancel_fill();
    state.triangle_preview.reset();
    try { state.close_source(); state.collect_contour(true); } catch (...) {
        if (state.contours.count()) { glFinish(); state.contours.release(); }
        if (state.fence) { glDeleteSync(state.fence); state.fence = nullptr; }
        state.contour_retired = false;
    }
    if (state.vao) glDeleteVertexArrays(1, &state.vao);
    state.vao = 0; state.shader.reset(); state.parameters_valid = false;
}

bool PageFillSession::update_triangle_preview(const std::shared_ptr<GpuPaintQueuedStroke>& stroke,
    const GpuPaintMeshResources& resources,
    const std::shared_ptr<const TriangleMesh>& geometry,
    const std::shared_ptr<const SurfacePaintFacetTopology>& topology, size_t budget)
{
    auto& preview = m_impl->triangle_preview;
    if (!stroke) return preview && preview->cancel();
    try {
        if (!preview) preview = std::make_unique<PageTrianglePreview>();
        return preview->update(stroke, resources, geometry, topology, budget);
    } catch (const std::bad_alloc&) {
        return false; // Optional feedback cannot turn allocation failure into a GUI exception.
    }
}

Observation PageFillSession::observation() const
{
    auto result = m_impl->observed;
    result.contour_bytes = m_impl->contours.bytes();
    result.contour_chunks = m_impl->contours.count();
    result.contour_retirement_pending = m_impl->contour_retired;
    if (m_impl->session) {
        const auto stats = m_impl->session->metrics();
        result.cache_builds = stats.cache_builds; result.cache_queries = stats.cache_queries;
        result.cache_bytes = stats.cache_bytes + stats.whole_index_bytes; result.host_peak_bytes = stats.session_peak_bytes;
    }
    return result;
}

bool PageFillSession::observe_draw(uint64_t request, std::shared_ptr<DrawObserver> observer) noexcept
{
    auto& state = *m_impl;
    if (observer && (state.observed.status != HoverStatus::Ready || !state.lease ||
        state.observed.request != request || state.observed.first_draw_ms <= 0)) return false;
    if (state.draw_observer) state.draw_observer->cancel();
    state.draw_observer = std::move(observer);
    return true;
}

void PageFillSession::render(int mesh, const GpuPaintMeshResources* resources,
    const std::shared_ptr<const TriangleMesh>& geometry,
    const std::shared_ptr<const SurfacePaintFacetTopology>& topology,
    const Transform3d& transform, const Vec4f& clip, float angle, double clip_ratio,
    bool eligible, const Camera& camera, SelectionMode mode, const SmartFillParameters& smart_fill)
{
    auto& state = *m_impl;
    bool display_work = false;
    try {
        if (mode != SelectionMode::Connected && mode != SelectionMode::Triangle && mode != SelectionMode::SmartFill)
            throw std::runtime_error("Page fill invalid selection mode");
        if (mode == SelectionMode::Triangle) angle = -1.f;
        if (state.observed.selection_mode != mode) {
            // Tool changes release the old component cache even while the mouse
            // remains over the toolbar. New source/query work still needs a hit.
            state.close_source();
            state.observed.selection_mode = mode;
            state.parameters_valid = false;
        }
        if (!eligible || !resources || !geometry || mesh != state.observed.mesh || state.observed.facet >= geometry->its.indices.size()) {
            if (mesh == state.observed.mesh)
                cancel();
            if (mesh == state.observed.mesh || state.observed.mesh < 0)
                (void)poll_contour_retirement();
            return;
        }
        if (!GLAD_GL_VERSION_4_3) return;
        DrawState bindings;
        if (!std::isfinite(angle) || angle < -1.f || angle > 90.f ||
            !std::isfinite(clip_ratio) || clip_ratio < 0. || clip_ratio > 1. || !clip.allFinite())
            throw std::runtime_error("Page fill invalid predicate");
        if (resources->page_authority_residency_pending) {
            if (state.observed.status != HoverStatus::Pending) state.request();
            if (Clock::now() - state.requested >= std::chrono::seconds(30))
                throw std::runtime_error("Page fill source preparation deadline");
            return;
        }
        const auto& viewport = camera.get_viewport();
        const std::array<int, 4> dimensions{viewport[0], viewport[1], viewport[2], viewport[3]};
        const Matrix4d view = camera.get_view_matrix().matrix(), projection = camera.get_projection_matrix().matrix();
        const auto page_owner = resources->paged_store_residency ? resources->paged_store_residency->canonical_store_owner() : nullptr;
        const auto page = page_owner ? page_owner->current_page_baseline() : GpuPaintCanonicalPageBaseline{};
        const bool changed = !state.parameters_valid || state.angle != angle || state.clip_ratio != clip_ratio ||
            (mode == SelectionMode::SmartFill && state.smart_fill != smart_fill) ||
            state.clip != clip || state.transform.matrix() != transform.matrix() || state.view != view ||
            state.projection != projection || state.viewport != dimensions || state.parameter_geometry.lock() != geometry ||
            state.parameter_topology.lock() != topology || state.parameter_mesh_revision != resources->mesh_revision ||
            state.parameter_receipt.lock() != page.receipt || state.parameter_archive.lock() != page.archive;
        if (state.source && !state.current(*resources, geometry, topology)) {
            std::shared_ptr<FillHandoff> retained;
            try {if(state.source->geometry==geometry && state.source->topology==topology &&
                    state.source->owner==page_owner && state.source->mesh_revision==resources->mesh_revision)
                    retained=state.retain_cold_members();}
            catch(const std::exception& failure){PaintProfiling::log_info([&](auto& log){
                log << "phase=gpu_paint_fill_handoff result=recompute reason=" << failure.what()
                    << " boundary=cold_rebind";});}
            state.close_source();state.cold_members=std::move(retained);state.request();
        }
        if (changed) {
            state.request(); ++state.observed.parameter_generation;
            state.angle = angle; state.clip = clip; state.clip_ratio = clip_ratio; state.transform = transform;
            state.smart_fill = smart_fill;
            state.view = view; state.projection = projection; state.viewport = dimensions;
            state.parameter_geometry = geometry; state.parameter_topology = topology;
            state.parameter_receipt = page.receipt;
            state.parameter_archive = page.archive;
            state.parameter_mesh_revision = resources->mesh_revision;
            state.clipped = effective_clip(*geometry, clip); state.parameters_valid = true;
        }
        if (state.observed.status == HoverStatus::Inactive) state.request();
        if (state.observed.status == HoverStatus::Rejected && state.contour_retired) {
            display_work = true;
            if (!state.collect_contour()) return;
            display_work = false;
        }
        if (state.observed.status == HoverStatus::Rejected && !state.observed.selection_ready) return;
        if (state.observed.status == HoverStatus::Pending && !state.query_id &&
            Clock::now() - state.requested >= std::chrono::seconds(30))
            throw std::runtime_error("Page fill hover deadline");
        if (state.dirty) {
            if (!state.collect_contour() || !topology || resources->page_authority_residency_pending || !resources->paged_store_residency ||
                resources->paged_store_residency->status() == GpuPaintPagedStoreResidencyStatus::Pending) return;
            if (!supported(resources)) throw std::runtime_error("Page fill source unavailable");
            if (!state.session) {
                state.source = SourceInput::capture(*resources, geometry, topology);
                RegionSession::Input input{{geometry, state.source, SourceInput::check},
                    make_fill_source, fill_source_stats, nullptr, report_hover_invalid_normal};
                if(direct_fill_enabled())input.direct_query=direct_fill_query;
                if(state.cold_members) {
                    input.reserved_host_bytes=state.cold_members->members->bytes;
                    input.reserved_host_owner=state.cold_members->members;
                }
                state.session = RegionSession::create(std::move(input));
                state.residency = resources->paged_store_residency;
                state.residency_revision = state.residency->revision();
                state.positions = resources->source_position_buffer; state.indices = resources->source_facet_index_buffer;
            }
            const auto hit = seed(*geometry, state.observed.facet, state.hit);
            RegionSession::Request query; query.root = {hit.root, 0u, 0u, 0u}; query.bary = hit.bary;
            query.gui_request = state.observed.request; query.parameter_generation = state.observed.parameter_generation;
            query.mode = mode; query.compact_render_contours = true;
            query.smart_fill = smart_fill;
            query.angle = angle; query.plane = {clip.x(), clip.y(), clip.z(), clip.w()};
            query.clipped = state.clipped; query.predicates = true; query.submitted = state.requested;
            state.query_id = state.session->submit(std::move(query));
            state.submitted_facet = hit.root;
            // Pending connected queries are safe to share independently of
            // mesh subdivision. Recheck the latest leaf before publishing.
            state.coalesce_motion = mode == SelectionMode::Connected && !state.clipped;
            state.submitted_hit = state.hit; state.dirty = false;
        }
        std::optional<cpu_sparse::Key> selection_seed;cpu_sparse::SplitTrail seed_trail;
        std::optional<RegionSession::Lease> result;
        if (!state.lease) {
            result = state.session->poll(state.query_id, state.hit_needs_check ? &selection_seed : nullptr,&seed_trail);
            if (result && !result->result().complete) {
                // A failure for an older hit must not reject the current one.
                if (state.hit_needs_check && state.observed.facet != state.submitted_facet) {
                    state.request();
                    return;
                }
                throw std::runtime_error(result->result().error.data());
            }
            if (!result && Clock::now() - state.requested >= std::chrono::seconds(30))
                throw std::runtime_error("Page fill hover deadline");
        } else if (state.hit_needs_check) {
            selection_seed = state.lease->result().seed;seed_trail=state.lease->result().seed_trail;
        }
        if (state.hit_needs_check) {
            if (!selection_seed) return; // Keep only the latest cursor hit while the worker identifies the leaf.
            const auto hit = seed(*geometry, state.observed.facet, state.hit);
            if (!cpu_sparse::page_seed_contains(*selection_seed, hit.root, hit.bary,seed_trail)) {
                const auto* completed=state.lease?&state.lease->result():(result?&result->result():nullptr);
                if (!completed && state.coalesce_motion) return;
                const auto began=Clock::now();
                const bool reuse=state.observed.status!=HoverStatus::Rejected && completed &&
                    completed->complete && completed->component_reusable &&
                    cpu_sparse::frozen_selection_member(completed->selected,hit.root,hit.bary).has_value();
                if(!reuse) { state.request(); return; }
                state.observed.last_reuse_lookup_us=std::chrono::duration<double,std::micro>(Clock::now()-began).count();
                ++state.observed.completed_selection_reuses;
                PaintProfiling::log_info([&](auto& log){log<<"phase=gpu_paint_page_fill_hover result=reused_selection request="
                    <<state.observed.request<<" facet="<<hit.root<<" selected="<<completed->selected.members.size()
                    <<" lookup_us="<<state.observed.last_reuse_lookup_us<<" new_query=0 retained_contour="
                    <<(state.observed.status==HoverStatus::Ready);});
            }
            state.hit_needs_check = false;
        }
        if (!state.lease) {
            if (!result) return;
            state.lease.emplace(std::move(*result));
            state.cold_members.reset();
            state.check(*resources, geometry, topology);
            const auto& data = state.lease->result();
            state.observed.selected = data.selected.members.size(); state.observed.edges = data.selected.contours.size();
            state.observed.selection_ms = data.selection_ms; state.observed.page_reads = data.source.page_reads;
            state.observed.commit_revision = state.source->baseline.revision.commit_revision;
            state.observed.mesh_revision = resources->mesh_revision; state.observed.selection_ready = true;
            state.observed.raw_edges = data.raw_contour_count;
            state.observed.contour_data_bytes = data.selected.contours.size() * sizeof(cpu_sparse::DrawEdge);
            state.observed.contour_compaction_ms = data.contour_compaction_ms;
        }
        if (state.observed.status == HoverStatus::Rejected) return;
        if (state.observed.status != HoverStatus::Ready) {
            state.check(*resources, geometry, topology);
            display_work = true;
            const auto upload_began=Clock::now();
            const bool uploaded = state.upload(*resources);
            state.observed.upload_cpu_ms+=std::chrono::duration<double,std::milli>(Clock::now()-upload_began).count();
            display_work = false;
            state.check(*resources, geometry, topology);
            if (!uploaded) return;
            state.observed.status = HoverStatus::Ready;
        }
        if (!state.current(*resources, geometry, topology)) throw std::runtime_error("Page fill stale contour");
        display_work = true;
        const auto draw_began=Clock::now();
        state.shader->start_using();
        const Matrix4f view_model = (camera.get_view_matrix() * transform).matrix().cast<float>();
        const Matrix4f projection_float = projection.cast<float>();
        state.shader->set_uniform("view_model_matrix", view_model);
        state.shader->set_uniform("projection_matrix", projection_float);
        state.shader->set_uniform("clip_active", state.clipped);
        state.shader->set_uniform("clip_plane", clip);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, state.contours.names()[0]);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, state.positions);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, state.indices);
        glBindVertexArray(state.vao); glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL); glDepthMask(GL_FALSE);
        if (state.draw_observer) {
            // Establish ownership of subsequent errors before diagnostics may
            // query GL. A production setup failure must remain a paint failure.
            if (glGetError() != GL_NO_ERROR) throw std::runtime_error("Page fill contour setup failed");
            const auto observer = state.draw_observer;
            const auto& result = state.lease->result();
            auto query_observation=state.observed;
            query_observation.facet=result.seed[0]; // Identity belongs to the submitted selection, not the latest cursor.
            const DrawView observed{query_observation, result.selected, geometry, topology, state.source->owner,
                state.source->baseline.receipt, state.source->baseline.archive, state.source->history,
                result.seed, result.physical_seed, result.material, state.submitted_hit, angle, clip_ratio,
                state.clipped, clip, view_model, projection_float, dimensions, state.contours.names()[0], state.positions, state.indices,
                state.contours.names(), state.contours.count()};
            const bool reference_frame = observer->before_draw(observed);
            GLenum draw_error = GL_NO_ERROR;
            if (!reference_frame) {
                state.contours.draw();
                draw_error = glGetError();
            }
            observer->after_draw(observed);
            if (reference_frame) return;
            if (draw_error != GL_NO_ERROR) throw std::runtime_error("Page fill contour draw failed");
        } else state.contours.draw();
        if (glGetError() != GL_NO_ERROR) throw std::runtime_error("Page fill contour draw failed");
        state.fence_contour();
        ++state.observed.draws;
        if (state.observed.first_draw_ms == 0) {
            const auto drawn=Clock::now();
            state.observed.first_draw_ms = std::chrono::duration<double, std::milli>(drawn - state.requested).count();
            state.observed.first_draw_us=uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(drawn.time_since_epoch()).count());
            state.observed.draw_submit_cpu_ms=std::chrono::duration<double,std::milli>(drawn-draw_began).count();
            const auto cache = state.session->metrics();
            PaintProfiling::log_info([&](auto& log) { log << "phase=gpu_paint_page_fill_hover result=drawn request=" << state.observed.request
                << " mode=" << (mode == SelectionMode::Triangle ? "triangle" : mode == SelectionMode::SmartFill ? "smart_fill" : "connected")
                << " selected=" << state.observed.selected << " edges=" << state.observed.edges << " page_reads=" << state.observed.page_reads
                << " selection_ms=" << state.observed.selection_ms << " first_draw_ms=" << state.observed.first_draw_ms
                << " raw_edges=" << state.observed.raw_edges << " contour_bytes=" << state.contours.bytes()
                << " contour_limit_bytes=" << ContourLimits::data_bytes << " contour_chunks=" << state.contours.count()
                << " contour_compaction_ms=" << state.observed.contour_compaction_ms << " selection_ready=1"
                << " graph_build_ms=" << state.lease->result().graph_build_ms
                << " direct_used=" << state.lease->result().direct_used
                << " whole_faces=" << state.lease->result().direct_stats.whole_faces
                << " whole_index_reused=" << state.lease->result().direct_stats.index_reused
                << " whole_index_bytes=" << cache.whole_index_bytes
                << " indexed_splits=" << state.lease->result().direct_stats.indexed_splits
                << " patch_roots=" << state.lease->result().direct_stats.patch_roots
                << " direct_candidates=" << state.lease->result().direct_stats.candidate_roots
                << " direct_groups=" << state.lease->result().direct_stats.groups
                << " direct_current_roots=" << state.lease->result().direct_stats.current_roots
                << " direct_physical_pages=" << state.lease->result().direct_stats.physical_pages
                << " direct_cold_blocks=" << state.lease->result().direct_stats.cold_blocks
                << " direct_encoded_blocks=" << state.lease->result().direct_stats.encoded_blocks
                << " direct_canonical_pages=" << state.lease->result().direct_stats.canonical_pages
                << " direct_plan_ms=" << state.lease->result().direct_stats.plan_ms
                << " direct_decode_connect_ms=" << state.lease->result().direct_stats.decode_connect_ms
                << " direct_seams_ms=" << state.lease->result().direct_stats.seams_ms
                << " direct_members_ms=" << state.lease->result().direct_stats.members_ms
                << " direct_contours_ms=" << state.lease->result().direct_stats.contours_ms
                << " direct_fallback=\"" << state.lease->result().direct_fallback.data() << "\""
                << " fallback_ms=" << state.lease->result().fallback_ms
                << " boundary_candidates_used=" << state.lease->result().selected.boundary_candidates_used
                << " boundary_candidates=" << state.lease->result().selected.boundary_candidates
                << " boundary_candidate_peak_bytes=" << state.lease->result().selected.boundary_candidate_peak_bytes
                << " boundary_candidate_retry=" << state.lease->result().selected.boundary_candidate_retry
                << " boundary_requery_members=" << state.lease->result().selected.boundary_requery_members
                << " fallback_workspace_reused=" << state.lease->result().fallback_workspace_reused
                << " reused_summaries=" << state.lease->result().reused_summaries
                << " capacity_memo_hits=" << cache.capacity_memo_hits
                << " capacity_memo_bytes=" << cache.capacity_memo_bytes
                << " capacity_memo_ranges=" << cache.capacity_memo_ranges
                << " cache_ready=" << cache.cache_ready << " cache_builds=" << cache.cache_builds << " cache_queries=" << cache.cache_queries
                << " cache_limit_bytes=" << cpu_sparse::RegionGraph::cache_limit_bytes << " cache_bytes=" << cache.cache_bytes
                << " cache_nodes=" << cache.cache_nodes << " cache_contacts=" << cache.cache_contacts
                << " host_limit_bytes=" << RegionSession::host_limit_bytes << " host_admitted_bytes=" << cache.session_limit_bytes
                << " host_peak_bytes=" << cache.session_peak_bytes << " cache_fallbacks=" << cache.session_fallbacks
                << " cache_fallback_reason=\"" << cache.fallback_reason.data() << "\" selector_materialized=0"; });
        }
    } catch (const std::exception& failure) {
        const auto evidence = state.observed;
        bool retain = false;
        try {
            retain = display_work && evidence.selection_ready && state.lease && resources &&
                state.current(*resources, geometry, topology);
            if (retain) { SourceInput::check(state.source.get()); page_host_memory_checkpoint(); }
        } catch (...) { retain = false; }
        if (retain) state.reject_display(); else state.invalidate(HoverStatus::Rejected);
        copy_error(state.observed.error, failure.what());
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_fill_hover result=rejected reason=" << failure.what()
                << " request=" << evidence.request << " facet=" << evidence.facet << " angle=" << angle
                << " selected=" << evidence.selected << " raw_edges=" << evidence.raw_edges << " edges=" << evidence.edges
                << " contour_data_bytes=" << evidence.contour_data_bytes << " contour_limit_bytes=" << ContourLimits::data_bytes
                << " contour_uploaded_bytes=" << state.contours.bytes() << " contour_chunks=" << state.contours.count()
                << " selection_retained=" << retain << " failure_stage=" << (display_work ? "display" : "query")
                << " authority_retained=1";
        });
    }
}

FillStatus PageFillSession::resolve_fill(const std::shared_ptr<GpuPaintQueuedStroke>& stroke,
    const GpuPaintMeshResources& resources,
    const std::shared_ptr<const TriangleMesh>& geometry,
    const std::shared_ptr<const SurfacePaintFacetTopology>& topology,
    std::shared_ptr<GpuPaintRegionEdit>& output)
{
    auto& state = *m_impl;
    const bool active = stroke && state.fill_input.lock() == stroke;
    if (!active && !supported(&resources)) return FillStatus::Unhandled;
    try {
        if (state.fill_input.lock() != stroke) {
            auto handoff=std::move(state.handoff);
            state.cancel_fill(); state.close_source();
            if(handoff && handoff->input.lock()==stroke)state.handoff=std::move(handoff);
            state.fill_requested = Clock::now(); state.fill_input = stroke;
            state.observed.error = {};
        }
        if (!stroke || !stroke->sealed || stroke->samples.empty() ||
            (stroke->operation != GpuPaintOperationKind::Fill && stroke->operation != GpuPaintOperationKind::Triangle) ||
            !geometry || (stroke->operation == GpuPaintOperationKind::Fill &&
                (!std::isfinite(stroke->fill_angle) || stroke->fill_angle < -1.f || stroke->fill_angle > 90.f)))
            throw std::runtime_error("Page fill frozen intent unavailable");
        if (Clock::now() - state.fill_requested >= std::chrono::seconds(30)) throw std::runtime_error("Page fill gesture deadline");
        page_host_memory_checkpoint();
        if (state.preparing_fill_source && !state.preparing_fill_source->matches(resources, geometry, topology))
            throw std::runtime_error("Page fill preparation source changed");
        if (!state.fill) {
            if (resources.page_authority_residency_pending) {
                if (resources.page_authority_residency_pending->status() == GpuPaintPagedStoreResidencyStatus::Rejected)
                    throw std::runtime_error("Page fill Page preparation rejected");
                return FillStatus::Pending;
            }
            if (!resources.paged_store_residency || !topology ||
                resources.paged_store_residency->status() == GpuPaintPagedStoreResidencyStatus::Pending)
                return FillStatus::Pending;
            if (!supported(&resources)) throw std::runtime_error("Page fill source unavailable after admission");
            if (!state.preparing_fill_source)
                state.preparing_fill_source = SourceInput::capture(resources, geometry, topology);
            if (!state.collect_contour()) return FillStatus::Pending;
            auto job = std::make_shared<FillWork>();
            job->source = std::move(state.preparing_fill_source); job->stroke = stroke; job->began = state.fill_requested;
            const auto& clipping = stroke->clipping;
            job->plane = clipping.is_active() ? Vec4f(clipping.normal.x(), clipping.normal.y(), clipping.normal.z(), -clipping.offset) : Vec4f::Zero();
            job->clipped = effective_clip(*geometry, job->plane);
            if(state.handoff) {
                const auto* reason=state.handoff->input.lock()!=stroke?"stroke_identity":
                    state.handoff->miss_reason(*stroke,*job->source,job->plane,job->clipped);
                if(!reason)job->handoff=std::move(state.handoff);
                else PaintProfiling::log_info([&](auto& log){
                    log << "phase=gpu_paint_fill_handoff result=recompute stage=worker_capture reason=" << reason
                        << " queue_id=" << stroke->id;
                });
            }
            state.handoff.reset();
            state.fill = job;
            state.fill_future = std::async(std::launch::async, [job] { job->run(); });
            return FillStatus::Pending;
        }
        if (!state.fill->source->matches(resources, geometry, topology)) throw std::runtime_error("Page fill queue source changed");
        if (state.fill_future.valid()) {
            if (state.fill_future.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return FillStatus::Pending;
            state.fill_future.get(); state.fill->stroke.reset();
            if (!state.fill->complete) throw std::runtime_error(state.fill->error.data());
            ++state.observed.fill_completed; state.observed.fill_elapsed_ms = state.fill->elapsed_ms;
            state.observed.fill_reused=state.fill->reused;
            state.observed.fill_handoff_bytes=state.fill->handoff_bytes;
            state.observed.fill_host_peak_bytes=state.fill->host_peak;
            state.observed.fill_page_reads=state.fill->page_reads;
            state.fill->handoff.reset();
            state.observed.fill_samples = state.fill->stats.seeds; state.observed.fill_queries = state.fill->stats.queries;
            PaintProfiling::log_info([&](auto& log) { log << "phase=gpu_paint_page_fill result=ready queue_id=" << stroke->id
                << " mode=" << (stroke->operation == GpuPaintOperationKind::Triangle ? "triangle" :
                    stroke->fill_mode == SelectionMode::SmartFill ? "smart_fill" : "connected")
                << " selected=" << state.fill->stats.selected << " input_samples=" << state.fill->stats.seeds
                << " queries=" << state.fill->stats.queries << " covered_seeds=" << state.fill->stats.covered_seeds
                << " noop_seeds=" << state.fill->stats.noop_seeds << " host_peak_bytes=" << state.fill->host_peak
                << " reused_hover=" << state.fill->reused << " handoff_bytes=" << state.fill->handoff_bytes
                << " compact_members=" << bool(state.fill->region && state.fill->region->member_source)
                << " members_only=1 indexed_recompute=" << !state.fill->reused
                << " elapsed_ms=" << state.fill->elapsed_ms << " selector_materialized=0";
                state.fill->write_query_diagnostics(log); });
        }
        if (!state.fill->region || state.fill->region->base_revision != state.fill->source->baseline.revision)
            throw std::runtime_error("Page fill batch result unavailable");
        SourceInput::check(state.fill->source.get()); output = state.fill->region;
        return FillStatus::Ready;
    } catch (const std::exception& failure) {
        const auto failed = state.fill;
        copy_error(state.observed.error, failure.what()); state.cancel_fill(); // Joins before reading worker diagnostics.
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_fill result=rejected reason=" << failure.what()
                << " queue_id=" << (stroke ? stroke->id : 0u) << " worker_phase=" << (failed ? failed->stats.phase : "source_capture")
                << " selected=" << (failed ? failed->stats.selected : 0u)
                << " handoff_bytes=" << (failed ? failed->handoff_bytes : 0u)
                << " host_peak_bytes=" << (failed ? failed->host_peak : 0u)
                << " host_limit_bytes=" << cpu_sparse::kFillHostLimitBytes
                << " worker_ms=" << (failed ? failed->elapsed_ms : 0.) << " authority_retained=1";
            if(failed)failed->write_query_diagnostics(log);
        });
        return FillStatus::Rejected;
    }
}
} // namespace Slic3r::GUI::PageFill
