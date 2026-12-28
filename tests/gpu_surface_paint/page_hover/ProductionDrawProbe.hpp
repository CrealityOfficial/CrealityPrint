#pragma once
// Test-only observer of an already drawn production request. It substitutes
// reference frames; this is geometry/raster diagnosis, never hover timing or
// an independent connected-component oracle. No Page-hover arm is involved.
#include "slic3r/GUI/GpuSurfacePaint/Fill/PageFillSession.hpp"
#include "hierarchy/ProductionContourReference.hpp"
#include "hierarchy/CpuPageReferenceRaster.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"

namespace Slic3r::GUI::PageHoverTest {
class ProductionDrawProbe final : public PageFill::DrawObserver {
    using Json = nlohmann::json;
    using View = PageFill::DrawView;
    using Raster = large_oracle::CpuPageReferenceRaster;
    using Clock = std::chrono::steady_clock;
public:
    ProductionDrawProbe(uint64_t request, std::filesystem::path output, std::array<int,4> roi, bool selection_only=false)
        : m_request(request), m_output(std::move(output)), m_roi(roi), m_selection_only(selection_only),
          m_deadline(Clock::now()+std::chrono::seconds(120)) {
        require(request && m_output.is_absolute() && m_output.u8string().size() <= 4096 &&
            !std::filesystem::exists(m_output), "production probe requires a fresh absolute output");
        require(roi[0] >= 0 && roi[1] >= 0 && roi[2] > 0 && roi[3] > 0 &&
            roi[2] <= 128 && roi[3] <= 128, "production sample ROI exceeds bounded diagnosis");
        if(!m_selection_only)large_oracle::CpuPageGpuProbe::admit_new_reference();
        require(std::filesystem::create_directory(m_output), "production probe output creation");
        m_result = {{"schema","production_page_fill_draw_diagnosis_v1"},{"state","waiting"},
            {"complete",false},{"request",request},{"roi_gl",roi},{"capture_vertices",false},
            {"candidate_boundary_consumed",true},{"independent_membership",false},
            {"substitutes_reference_frames",true},{"authority_read_only",true},
            {"candidate_performance_evidence",false},{"acceptance_complete",false},
            {"host_hard_limit_bytes",16ull<<20},{"gpu_hard_limit_bytes",32ull<<20},
            {"comparison_scope","sample-capture off/on on the same completed production request"}};
    }
    bool before_draw(const View& view) noexcept override {
        bool suppress = false;
        try {
            Borrow borrow(*this, view); const auto id = identity(view);
            if (m_suppressed_frame && id.at("frame_serial").get<uint64_t>() == m_suppressed_frame) return true;
            if (m_finished) return false;
            check_current();
            if(m_selection_only) {
                // Export only after timing the complete production draw. Bounded
                // stack buffering; neither the selection nor authority is copied.
                m_result["identity"]=id;
                export_rows(view.selection.members,m_output/"members.bin");
                export_rows(view.selection.contours,m_output/"contours.bin");
                m_finished=true;
                m_result.update({{"state","complete"},{"complete",true},{"substitutes_reference_frames",false},
                    {"selection_export",true},{"host_hard_limit_bytes",65536},{"gpu_hard_limit_bytes",0}});
                save();return false;
            }
            if (m_identity.is_null()) {
                m_identity = id; m_identity.erase("frame_serial");
                m_owner = view.owner.get(); m_receipt = view.receipt.get(); m_archive = view.archive.get();
                // Generator's bounded patch scope is destroyed before either
                // Raster (8 MiB) + sample Probe (8 MiB) is constructed.
                m_manifest = large_oracle::export_production_contour_reference(*view.geometry,
                    *view.topology, *view.receipt, view.selection.contours.data(),
                    view.selection.contours.size(), m_identity, m_output/"selector-endpoints", [this]{check_current();});
                m_result["endpoint_reference"] = m_manifest;
                m_result["identity"] = m_identity;
            } else {
                auto current = id; current.erase("frame_serial");
                require(current == m_identity, "production diagnostic request/buffers/camera changed");
            }
            if (!m_raster) {
                Raster::ProbeOptions options;
                options.capture_vertices = false;
                options.capture_samples = m_samples;
                options.roi_gl = m_roi;
                m_raster = std::make_unique<Raster>(std::filesystem::u8path(m_manifest.at("manifest_path").get<std::string>()),
                    m_output/(m_samples?"samples-on":"samples-off"), [this]{check_current();}, false, options);
                m_result["state"] = m_samples?"samples_on":"samples_off";
            }
            suppress = m_raster->before_draw(id);
            if (suppress) m_suppressed_frame = id.at("frame_serial").get<uint64_t>();
            const auto status = m_raster->observation();
            if (status.value("state",std::string()) == "failed") fail(status.value("error",std::string("reference failed")));
        } catch (const std::exception& error) { fail(error.what()); }
        catch (...) { fail("unknown production draw diagnostic error"); }
        return suppress;
    }
    void after_draw(const View& view) noexcept override {
        try {
            if (m_finished || !m_raster) return;
            Borrow borrow(*this, view); check_current(); m_raster->after_draw(identity(view));
            const auto status = m_raster->observation();
            if (status.value("state",std::string()) == "failed") {
                m_result[m_samples?"samples_on":"samples_off"] = status;
                fail(status.value("error",std::string("reference failed"))); return;
            }
            if (status.value("complete",false)) {
                m_result[m_samples?"samples_on":"samples_off"] = status;
                m_suppressed_frame = status.at("reference_frame_serial").get<uint64_t>();
                m_raster.reset(); // drain or retain charged retirement debt before the next phase
                if (m_samples) {
                    m_finished = true; m_result.update({{"state","complete"},{"complete",true}}); save();
                } else m_samples = true;
            }
        } catch (const std::exception& error) { fail(error.what()); }
        catch (...) { fail("unknown production draw diagnostic completion error"); }
    }
    void cancel() noexcept override {
        if (!m_finished) fail("production request invalidated or diagnosis detached");
        m_raster.reset();
    }
    Json observation() const {
        auto result = m_result;
        if (m_raster) result["active_reference"] = m_raster->observation();
        result["retirement"] = large_oracle::CpuPageGpuProbe::retirement_observation();
        return result;
    }
private:
    template<class Rows> void export_rows(const Rows& rows,const std::filesystem::path& path) {
        using Row=typename Rows::value_type;
        std::array<Row,1024> buffer;
        std::ofstream file(path,std::ios::binary|std::ios::out);
        require(file.good(),"selection export open failed");size_t count=0;
        for(const auto& row:rows) {
            buffer[count++]=row;
            if(count==buffer.size()){check_current();file.write(reinterpret_cast<const char*>(buffer.data()),count*sizeof(Row));count=0;}
        }
        if(count)file.write(reinterpret_cast<const char*>(buffer.data()),count*sizeof(Row));
        file.close();require(!file.fail(),"selection export write failed");check_current();
    }
    struct Borrow {
        ProductionDrawProbe& self;
        Borrow(ProductionDrawProbe& owner, const View& view):self(owner){self.m_view=&view;}
        ~Borrow(){self.m_view=nullptr;}
    };
    static void require(bool ok, const char* reason) { if (!ok) throw std::runtime_error(reason); }
    void check_current() const {
        require(!m_finished && m_view && Clock::now() < m_deadline, "production diagnostic cancelled/deadline");
        const auto& view = *m_view;
        require(view.observation.request == m_request && view.observation.status == PageFill::HoverStatus::Ready &&
            view.owner && view.receipt && view.archive && view.geometry && view.topology,
            "production diagnostic source unavailable");
        if (m_owner) require(view.owner.get() == m_owner && view.receipt.get() == m_receipt &&
            view.archive.get() == m_archive, "production diagnostic Page owner changed");
        const auto current = view.owner->current_page_baseline();
        require(current.receipt == view.receipt && current.archive == view.archive &&
            current.revision.commit_revision == view.observation.commit_revision &&
            view.owner->page_history_snapshot_is_current(view.history), "production diagnostic Page/history changed");
        const auto stats = surface_paint_host_memory().stats();
        const auto budget = surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),stats.used_bytes);
        require(budget.headroom_bytes >= (64ull<<20) && stats.used_bytes < std::min(stats.limit_bytes,budget.limit_bytes),
            "production diagnostic low Host memory");
    }
    static Json identity(const View& view) {
        auto* canvas = wxGetApp().plater()?wxGetApp().plater()->get_view3D_canvas3D():nullptr;
        require(canvas && canvas->gpu_paint_test_painter_frame_active(), "production probe outside actual Painter frame");
        std::array<float,16> model{},projection{};
        std::copy_n(view.view_model.data(),16,model.begin()); std::copy_n(view.projection.data(),16,projection.begin());
        const auto& value = view.observation;
        return {{"request",value.request},{"parameter_generation",value.parameter_generation},
            {"source_mesh_revision",value.mesh_revision},{"source_commit_revision",value.commit_revision},
            {"seed_key",view.seed},{"physical_seed_key",view.physical_seed},{"material",view.material},
            {"selected",value.selected},{"edges",value.edges},{"facet",value.facet},
            {"angle_degrees",view.angle},{"clip_ratio",view.clip_ratio},{"clip_active",view.clip_active},
            {"clip_plane",{view.clip_plane.x(),view.clip_plane.y(),view.clip_plane.z(),view.clip_plane.w()}},
            {"hit",{view.hit.x(),view.hit.y(),view.hit.z()}},{"view_model",model},{"projection",projection},
            {"viewport",view.viewport},{"contour_buffer",view.contour_buffer},{"contour_buffers",view.contour_buffers},
            {"contour_buffer_count",view.contour_buffer_count},{"position_buffer",view.position_buffer},
            {"index_buffer",view.index_buffer},{"frame_serial",canvas->gpu_paint_scene_frame_serial()}};
    }
    void save() noexcept {try {std::ofstream file(m_output/"report.json");file<<m_result.dump(2);}catch(...) {}}
    void fail(const std::string& reason) noexcept {
        m_finished = true;
        try {
            if (m_raster) m_result[m_samples?"samples_on":"samples_off"] = m_raster->observation();
            m_result.update({{"state","failed"},{"complete",false},{"error",reason}});
            m_raster.reset();
            // Called inside a draw callback, these errors belong to the
            // diagnostic. Record/drain them before normal drawing resumes.
            // cancel() can run outside a current context and must not query GL.
            if (m_view) {
                Json errors = Json::array();
                for (unsigned i=0;i<16;++i) {const auto code=glGetError();if(code==GL_NO_ERROR)break;errors.push_back(code);}
                m_result["diagnostic_gl_errors"] = std::move(errors);
            }
            save();
        } catch (...) { m_raster.reset(); }
    }
    uint64_t m_request, m_suppressed_frame = 0;
    std::filesystem::path m_output;
    std::array<int,4> m_roi;
    Clock::time_point m_deadline;
    const View* m_view = nullptr; // only within one before/after callback
    const GpuPaintCanonicalStoreOwner* m_owner = nullptr;
    const GpuPaintCanonicalPageReceipt* m_receipt = nullptr;
    const GpuPaintWorkingPageArchive* m_archive = nullptr;
    Json m_result,m_identity,m_manifest;
    std::unique_ptr<Raster> m_raster;
    bool m_samples = false,m_finished = false,m_selection_only=false;
};
} // namespace Slic3r::GUI::PageHoverTest
