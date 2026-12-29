#ifndef slic3r_GUI_StrokeQueue_hpp_
#define slic3r_GUI_StrokeQueue_hpp_
#include "../Working/StrokePipeline.hpp"
#include "BrushInputPolicy.hpp"
#include "../Rendering/PendingPreviewFormat.hpp"
#include "../Fill/SelectionMode.hpp"
#include "../Fill/SmartFillParameters.hpp"
#include <cmath>
#include <deque>
#include <memory>

namespace Slic3r::GUI {
class GpuPaintProgressWakeup;
struct GpuPaintMultipartHeight;
struct GpuPaintHistoryCheckpoint;
// GUI-owned immutable input, independent of the one GPU working transaction.
// Replay cursors are private to the executor. No Model/GL pointers cross the queue.
struct GpuPaintQueuedStroke {
    uint64_t id = 0, object_id = 0, volume_id = 0, mesh_revision = 0;
    int mesh_idx = -1;
    Transform3d transform = Transform3d::Identity();
    Vec3f camera = Vec3f::Zero();
    GpuPaintBrushProjection projection;
    TriangleSelector::ClippingPlane clipping;
    PaintPrecisionContract precision;
    TriangleSelector::CursorType cursor = TriangleSelector::CIRCLE;
    uint32_t target = 0;
    float radius = 1.f;
    float overhang_angle = -1.f;
    GpuPaintOperationKind operation = GpuPaintOperationKind::Brush;
    float fill_angle = -1.f, gap_area = 0.f;
    PageFill::SelectionMode fill_mode = PageFill::SelectionMode::Connected;
    PageFill::SmartFillParameters smart_fill;
    std::vector<GpuPaintStrokeBrushSample> samples;
    std::vector<std::vector<uint32_t>> brush_preview_reachable_facets;
    uint64_t preview_owner_stroke_id = 0;
    // Only the parent owns the gesture. A part borrows one projected sample
    // sequence at a time from the sealed, immutable input.
    std::shared_ptr<GpuPaintMultipartHeight> multipart;
    size_t multipart_bytes = 0u;
    size_t next_sample = 0;
    // One immutable selection and one history owner across bounded GPU windows.
    std::shared_ptr<const GpuPaintRegionEdit> region_members;
    size_t next_region_cell = 0u;
    uint64_t region_wait_started_us = 0u;
    bool region_progress_enabled = false;
    int region_poll_interval_ms = 1;
    uint64_t region_progress_ticks = 0u;
    void reset_region_execution() {
        region_members.reset(); next_region_cell = 0u; region_wait_started_us = 0u;
        region_progress_enabled = false; region_poll_interval_ms = 1; region_progress_ticks = 0u;
    }
    bool sealed = false, already_submitted = false, original_authority_stroke = false;
    // Page authority may commit before compatibility/model/undo work releases
    // this queue owner. UI pending state follows this boundary; ownership and
    // ordered execution continue to follow complete().
    bool authority_committed = false;
    // Published Page already contains this input. Keep the queue/history owner
    // until complete(), but never apply its footprint over the new Page again.
    bool needs_input_preview() const noexcept { return !authority_committed; }
    // Chosen before the first GPU sample. Never set on an executing GPU stroke.
    bool cpu_only = false;
    // Private prerequisite work retries independently of canvas presentation.
    uint64_t preparation_poll_after_us = 0u, preparation_retry_count = 0u;
    // Private empty candidate retained across nonblocking residency polls.
    // Its predecessor is checked again immediately before publication.
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> clear_all_receipt;
    // Prepared before TakeSnapshot and bound synchronously to the actual branch timestamp.
    std::shared_ptr<GpuPaintHistoryCheckpoint> clear_all_checkpoint;
    std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation> clear_all_cold_history;
    GpuPaintCanonicalStoreColdHistoryReport clear_all_cold_report;
    uint64_t clear_all_started_us = 0u;
    uint64_t clear_all_poll_after_us = 0u, clear_all_cold_poll_count = 0u;
    bool clear_all_cold_waiting = false;
    bool clear_all_cold_notified = false;
    uint64_t clear_all_cold_notification_ticket = 0u;
    bool triangle_splitting = true;
    bool right_button = false;
};
class GpuPaintStrokeQueue {
public:
    static constexpr size_t default_budget = 4u * 1024u * 1024u;
    std::deque<std::shared_ptr<GpuPaintQueuedStroke>> pending;
    std::vector<std::shared_ptr<GpuPaintQueuedStroke>> undone;
    std::shared_ptr<GpuPaintProgressWakeup> wakeup;
    uint64_t wakeup_ticket = 0u, wakeup_owner_generation = 0u;
    bool wakeup_region_progress = false;
    uint64_t revision = 1, next_id = 1, capturing = 0, executing = 0;
    bool failed = false;
    // Retain one Undo aimed at the published executor until display and its
    // application snapshot are complete; later input cannot change its target.
    bool published_undo_pending = false;
    size_t budget = default_budget;
    // At most one eight-texel rejection header per sample, in addition to
    // its eight-texel footprint. Usually a header covers eight samples.
    size_t bytes() const {
        size_t n = 0;
        for (const auto& s : pending) n += sizeof(*s) + s->multipart_bytes + s->samples.capacity() * (sizeof(GpuPaintStrokeBrushSample) + kGpuPaintPendingSampleTexels * sizeof(std::array<float, 4>));
        for (const auto& s : undone) n += sizeof(*s) + s->multipart_bytes + s->samples.capacity() * (sizeof(GpuPaintStrokeBrushSample) + kGpuPaintPendingSampleTexels * sizeof(std::array<float, 4>));
        return n;
    }
    bool begin(GpuPaintQueuedStroke stroke, const GpuPaintStrokeBrushSample& first) {
        if (published_undo_pending) return false;
        if (!gpu_paint_brush_overhang_valid(first.overhang_angle) || first.overhang_angle != stroke.overhang_angle || first.state_value != stroke.target || first.cursor_type != stroke.cursor || !first.p0.allFinite() || !first.dir.allFinite() || !std::isfinite(first.radius) || first.radius <= 0.f) return false;
        size_t retained_bytes = bytes();
        // A new stroke branches history. Redo input will be released only
        // after acceptance succeeds, but must not permanently block admission.
        for (const auto& item : undone)
            retained_bytes -= sizeof(*item) + item->multipart_bytes + item->samples.capacity() * (sizeof(first) + kGpuPaintPendingSampleTexels * sizeof(std::array<float, 4>));
        if (capturing || failed || retained_bytes + sizeof(stroke) + stroke.multipart_bytes + sizeof(first) + kGpuPaintPendingSampleTexels * sizeof(std::array<float, 4>) > budget) return false;
        auto value = std::make_shared<GpuPaintQueuedStroke>(std::move(stroke));
        value->id = next_id++; value->samples.push_back(first);
        pending.push_back(std::move(value));
        capturing = pending.back()->id; undone.clear(); ++revision; return true;
    }
    bool append(const GpuPaintStrokeBrushSample& sample) {
        if (!capturing || pending.empty() || pending.back()->id != capturing || failed || published_undo_pending) return false;
        if (!gpu_paint_brush_overhang_valid(sample.overhang_angle) || sample.overhang_angle != pending.back()->overhang_angle || sample.state_value != pending.back()->target || sample.cursor_type != pending.back()->cursor || !sample.p0.allFinite() || !sample.p1.allFinite() || !sample.dir.allFinite() || !std::isfinite(sample.radius) || sample.radius <= 0.f) return false;
        auto& samples = pending.back()->samples;
        // Account for vector growth and display records before accepting input.
        const size_t growth = samples.size() == samples.capacity() ? std::max(size_t(1), samples.capacity()) : 0;
        if (bytes() + growth * (sizeof(sample) + kGpuPaintPendingSampleTexels * sizeof(std::array<float, 4>)) > budget) return false;
        samples.push_back(sample); ++revision; return true;
    }
    void seal() {
        if (capturing && !pending.empty() && pending.back()->id == capturing) pending.back()->sealed = true;
        capturing = 0; ++revision;
    }
    bool undo_waiting() {
        if (published_undo_pending || pending.empty() || pending.back()->id == executing) return false;
        if (pending.back()->id == capturing) seal();
        undone.push_back(pending.back()); pending.pop_back(); ++revision; return true;
    }
    bool redo_waiting() {
        if (undone.empty() || capturing || failed || published_undo_pending) return false;
        pending.push_back(undone.back()); undone.pop_back(); ++revision; return true;
    }
    bool complete(uint64_t id) {
        if (pending.empty() || pending.front()->id != id || executing != id) return false;
        pending.pop_front(); executing = 0; ++revision; return true;
    }
    bool mark_authority_committed(uint64_t id) {
        if (id == 0u || pending.empty() || pending.front()->id != id ||
            executing != id)
            return false;
        if (!pending.front()->authority_committed) {
            pending.front()->authority_committed = true;
            ++revision; // Invalidate packed preview before the completion callback.
        }
        return true;
    }
    size_t authority_pending_count() const {
        size_t count = 0u;
        for (const auto& stroke : pending)
            if (stroke->needs_input_preview())
                ++count;
        return count;
    }
    void cancel_cold_history(const char* reason = "queue_cleared") noexcept {
        const auto cancel = [reason](auto& items) {
            for (auto& stroke : items) {
                if (!stroke || !stroke->clear_all_cold_history) continue;
                stroke->clear_all_cold_history->cancel(reason);
                stroke->clear_all_cold_history.reset();
            }
        };
        cancel(pending);
        cancel(undone);
    }
    // Recovery discards speculative input, never an application Undo unit.
    // Keep the published executor until its exact display/history finish. No
    // allocation is needed, including when the original failure was bad_alloc.
    bool discard_uncommitted(bool preserve_executor) noexcept {
        const bool keep = preserve_executor && executing != 0u;
        if (keep && (pending.empty() || pending.front()->id != executing)) return false;
        for (size_t i = 0; i < pending.size(); ++i)
            if (pending[i]->authority_committed && !(keep && i == 0u)) return false;
        cancel_wakeup();
        capturing = 0u;
        while (pending.size() > (keep ? 1u : 0u)) {
            if (pending.back()->clear_all_cold_history)
                pending.back()->clear_all_cold_history->cancel("automatic_recovery");
            pending.pop_back();
        }
        for (auto& stroke : undone)
            if (stroke->clear_all_cold_history) stroke->clear_all_cold_history->cancel("automatic_recovery");
        undone.clear();
        if (!keep) executing = 0u;
        ++revision;
        return true; // Caller releases failed only after private work retires.
    }
    void cancel_wakeup() noexcept { wakeup.reset(); ++wakeup_ticket; }
    void clear() { cancel_wakeup(); cancel_cold_history(); pending.clear(); undone.clear(); capturing = executing = 0; failed = published_undo_pending = false; ++revision; }
};
} // namespace Slic3r::GUI
#endif
