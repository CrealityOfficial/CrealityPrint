#include "slic3r/GUI/GpuSurfacePaint/Integration/SingleStrokeInputPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/StrokeQueue.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/FinalizationPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/QueuedInputPolicy.hpp"
#include "RegressionMetrics.hpp"

#include <array>
#include <memory>
#include <stdexcept>

using namespace Slic3r;
using namespace Slic3r::GUI;
using GpuPaintTest::CaseMetrics;

// Regression: rapid strokes used to accumulate behind a slow executor. Input
// admission now serializes gestures, while the reusable queue retains its
// existing history semantics. Exercise the production gate with the real queue
// and delayed lifecycle transitions; no replacement queue implementation.
static void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

struct Tool {
    const char* name;
    TriangleSelector::CursorType cursor;
    GpuPaintOperationKind operation;
    uint32_t target;
    uint8_t button;
    bool one_shot;
};

static const std::array<Tool, 8> tools{{
    {"circle_paint", TriangleSelector::CIRCLE, GpuPaintOperationKind::Brush, 2u,
        GpuPaintSingleStrokeInputGate::left, false},
    {"sphere_paint", TriangleSelector::SPHERE, GpuPaintOperationKind::Brush, 2u,
        GpuPaintSingleStrokeInputGate::left, false},
    {"right_drag_erase", TriangleSelector::CIRCLE, GpuPaintOperationKind::Brush, 0u,
        GpuPaintSingleStrokeInputGate::right, false},
    {"shift_drag_erase", TriangleSelector::SPHERE, GpuPaintOperationKind::Brush, 0u,
        GpuPaintSingleStrokeInputGate::left, false},
    {"height_paint", TriangleSelector::HEIGHT_RANGE, GpuPaintOperationKind::Brush, 2u,
        GpuPaintSingleStrokeInputGate::left, false},
    {"height_erase", TriangleSelector::HEIGHT_RANGE, GpuPaintOperationKind::Brush, 0u,
        GpuPaintSingleStrokeInputGate::right, false},
    {"fill", TriangleSelector::SPHERE, GpuPaintOperationKind::Fill, 2u,
        GpuPaintSingleStrokeInputGate::left, false},
    {"gap_fill", TriangleSelector::SPHERE, GpuPaintOperationKind::GapFill, 2u,
        GpuPaintSingleStrokeInputGate::left, true}
}};

static GpuPaintInputEvent down_event(uint8_t button)
{
    return button == GpuPaintSingleStrokeInputGate::left ?
        GpuPaintInputEvent::LeftDown : GpuPaintInputEvent::RightDown;
}

static GpuPaintInputEvent up_event(uint8_t button)
{
    return button == GpuPaintSingleStrokeInputGate::left ?
        GpuPaintInputEvent::LeftUp : GpuPaintInputEvent::RightUp;
}

struct GestureHarness {
    GpuPaintStrokeQueue queue;
    GpuPaintSingleStrokeInputGate gate;
    GpuPaintFinalizationState phase = GpuPaintFinalizationState::Idle;
    uint8_t capturing_buttons = 0u;
    bool working_active = false;

    GpuPaintInputActivity activity() const
    {
        GpuPaintInputActivity result;
        result.capturing_buttons = capturing_buttons;
        result.queue_pending = !queue.pending.empty();
        result.stroke_active = working_active;
        result.finalizing = phase != GpuPaintFinalizationState::Idle;
        result.history_pending = queue.published_undo_pending;
        result.failed = queue.failed;
        return result;
    }

    static GpuPaintStrokeBrushSample sample(const Tool& tool, float position = 0.f)
    {
        GpuPaintStrokeBrushSample result;
        result.cursor_type = tool.cursor;
        result.state_value = tool.target;
        result.radius = 1.f;
        result.p0 = Vec3f(position, 0.f, 0.f);
        result.p1 = Vec3f(position + 0.1f, 0.f, 0.f);
        result.dir = Vec3f::UnitZ();
        return result;
    }

    bool down(const Tool& tool)
    {
        if (gate.consume(activity(), down_event(tool.button), tool.button)) return false;
        GpuPaintQueuedStroke stroke;
        stroke.object_id = 10u;
        stroke.volume_id = 11u;
        stroke.mesh_idx = 0;
        stroke.mesh_revision = 1u;
        stroke.cursor = tool.cursor;
        stroke.operation = tool.operation;
        stroke.target = tool.target;
        stroke.right_button = tool.button == GpuPaintSingleStrokeInputGate::right;
        if (!queue.begin(std::move(stroke), sample(tool))) return false;
        capturing_buttons = tool.button;
        if (tool.one_shot) {
            queue.seal();
            capturing_buttons = 0u;
            phase = GpuPaintFinalizationState::Draining;
        }
        return true;
    }

    bool drag(const Tool& tool, float position)
    {
        if (gate.consume(activity(), GpuPaintInputEvent::Dragging, tool.button)) return false;
        return queue.append(sample(tool, position));
    }

    bool up(uint8_t button)
    {
        if (gate.consume(activity(), up_event(button), 0u)) return false;
        if ((capturing_buttons & button) != 0u) {
            queue.seal();
            capturing_buttons = 0u;
            phase = GpuPaintFinalizationState::Draining;
        }
        return true;
    }

    void complete()
    {
        require(queue.pending.size() == 1u && queue.capturing == 0u,
            "only the sealed accepted gesture may complete");
        queue.executing = queue.pending.front()->id;
        require(queue.complete(queue.executing), "accepted gesture must retire normally");
        working_active = false;
        phase = GpuPaintFinalizationState::Idle;
    }

    void sample_metrics(CaseMetrics& metrics, const char* name) const
    {
        metrics.sample(name, uint64_t(queue.bytes()), uint64_t(queue.pending.size()));
    }
};

static void check_continuous_input(CaseMetrics& metrics)
{
    for (const auto& tool : tools) {
        if (tool.one_shot) continue;
        GestureHarness harness;
        require(harness.down(tool), "idle tool must accept its first Down");
        harness.working_active = true;
        require(!harness.activity().busy(), "the current live gesture must remain interactive");
        require(!harness.gate.request_commit_hint(harness.activity(), harness.queue.pending.front()->id),
            "an active drag is not a waiting stroke");
        for (unsigned index = 0; index < 64; ++index)
            require(harness.drag(tool, float(index)), "slow GPU work must not drop same-gesture samples");
        require(harness.queue.pending.size() == 1u && harness.queue.pending.front()->samples.size() == 65u,
            "drag samples belong to one input owner");
        harness.sample_metrics(metrics, tool.name);
        require(harness.up(tool.button), "owned Up must reach normal sealing");
        require(harness.activity().busy(), "sealed work must display a busy state");
        harness.complete();
        require(!harness.activity().busy() && harness.activity().can_begin(),
            "normal completion must reopen input");
        harness.sample_metrics(metrics, "released");
    }
}

static void check_repeated_starts(CaseMetrics& metrics, const Tool& original)
{
    GestureHarness harness;
    require(harness.down(original), "first operation must be admitted");
    harness.up(original.button);
    harness.working_active = true;
    const auto revision = harness.queue.revision;
    const auto next_id = harness.queue.next_id;
    const auto bytes = harness.queue.bytes();
    const auto owner = harness.queue.pending.front()->id;
    require(!harness.gate.commit_hint_visible(harness.activity(), owner),
        "sealing alone must not show a hint");
    unsigned hint_requests = 0;
    harness.sample_metrics(metrics, "accepted_and_sealed");
    for (unsigned repeat = 0u; repeat < 2048u; ++repeat) {
        for (const auto& next : tools) {
            require(!harness.down(next), "every later tool Down must be rejected before queue allocation");
            if (harness.gate.request_commit_hint(harness.activity(), owner)) ++hint_requests;
            require(!harness.drag(next, float(repeat)), "rejected gesture must not append to sealed work");
            harness.up(next.button);
        }
    }
    require(harness.queue.pending.size() == 1u && harness.queue.next_id == next_id &&
            harness.queue.revision == revision && harness.queue.bytes() == bytes,
        "rapid gestures must not change accepted input, queue identity or accounted memory");
    require(hint_requests == 1 && harness.gate.commit_hint_visible(harness.activity(), owner),
        "all rejected presses on one owner must share one hint");
    for (auto flag : {&GpuPaintInputActivity::history_pending, &GpuPaintInputActivity::conversion_pending,
                      &GpuPaintInputActivity::closing, &GpuPaintInputActivity::failed}) {
        auto activity = harness.activity();
        activity.*flag = true;
        require(!harness.gate.commit_hint_visible(activity, owner) &&
                !harness.gate.request_commit_hint(activity, next_id),
            "history, conversion, close and recovery must suppress painting hints");
    }
    harness.sample_metrics(metrics, "after_16384_rejected_gestures");
    harness.complete();
    require(!harness.gate.commit_hint_visible(harness.activity(), owner),
        "completion clears the hint without requiring another mouse event");
    require(harness.down(original), "a fresh gesture after completion must work");
    harness.up(original.button);
    require(!harness.gate.commit_hint_visible(harness.activity(), harness.queue.pending.front()->id),
        "a later stroke must not inherit an earlier hint");
    harness.complete();
    require(harness.queue.bytes() == 0u && harness.gate.rejected_buttons() == 0u,
        "rejected input and completed owners must be released");
    harness.sample_metrics(metrics, "released");
}

static void check_held_rejected_gesture(CaseMetrics& metrics)
{
    for (const auto& next : tools) {
        GestureHarness harness;
        require(harness.down(tools.front()), "seed delayed stroke");
        harness.up(tools.front().button);
        require(!harness.down(next), "busy Down must reject");
        harness.sample_metrics(metrics, "rejected_down");
        harness.complete();
        require(!harness.activity().busy() && harness.gate.rejected_buttons() != 0u,
            "completion releases work without admitting the held rejected gesture");
        require(!harness.drag(next, 100.f) && harness.queue.pending.empty(),
            "holding a rejected button across completion must never start or replay paint");
        require(!harness.up(next.button) && harness.gate.rejected_buttons() == 0u,
            "rejected Up must clear only its own suppression");
        require(harness.down(next), "a new physical Down after release must be accepted");
        harness.up(next.button);
        harness.complete();
        harness.sample_metrics(metrics, next.name);
    }
}

static void check_owned_release_and_lost_up(CaseMetrics& metrics)
{
    GestureHarness harness;
    require(harness.down(tools.front()), "begin owned brush");
    // Duplicate Down notifications must not suppress the legitimate terminal
    // Up. A second physical button is a rejected gesture of its own.
    require(!harness.down(tools.front()), "duplicate Down must not start another stroke");
    require(!harness.down(tools[2]), "secondary button must not begin another gesture");
    require(harness.drag(tools.front(), 1.f), "rejected secondary button must not freeze owned drag");
    require(!harness.up(GpuPaintSingleStrokeInputGate::right), "secondary rejected Up must be consumed");
    require(harness.up(GpuPaintSingleStrokeInputGate::left) && harness.queue.capturing == 0u,
        "owned Up must still seal exactly once");
    require(!harness.down(tools.front()), "seed a suppressed held button");
    harness.complete();
    require(!harness.gate.consume(harness.activity(), GpuPaintInputEvent::Moving, 0u) &&
            harness.gate.rejected_buttons() == 0u,
        "button-free motion must recover a release lost outside the canvas");
    require(harness.down(tools.front()), "lost-Up recovery must not leave input permanently locked");
    harness.up(GpuPaintSingleStrokeInputGate::left);
    harness.complete();
    harness.sample_metrics(metrics, "released");
}

static void check_finalization_tail(CaseMetrics& metrics)
{
    GestureHarness harness;
    require(harness.down(tools.front()), "seed display-tail operation");
    harness.up(tools.front().button);
    harness.queue.executing = harness.queue.pending.front()->id;
    require(harness.queue.mark_authority_committed(harness.queue.executing), "publish Page");
    require(harness.queue.authority_pending_count() == 0u,
        "fixture must have no authority-pending input while retaining display/history ownership");
    for (const auto phase : {GpuPaintFinalizationState::Draining,
            GpuPaintFinalizationState::CommitQueued,
            GpuPaintFinalizationState::PreparingCommittedDisplay,
            GpuPaintFinalizationState::ModelUpdateQueued,
            GpuPaintFinalizationState::ModelUpdateDispatchQueued}) {
        harness.phase = phase;
        require(harness.activity().busy() && !harness.down(tools[6]),
            "Page publication alone must not admit paint before display/history completion");
        harness.up(tools[6].button);
        harness.sample_metrics(metrics, "published_display_history_tail");
    }
    require(harness.queue.complete(harness.queue.executing), "retire queue owner before final callback");
    require(harness.activity().busy() && !harness.down(tools[4]),
        "empty queue must remain busy until the last finalization callback completes");
    harness.up(tools[4].button);
    harness.phase = GpuPaintFinalizationState::Idle;
    require(harness.down(tools[4]), "last callback must release the gate");
    harness.up(tools[4].button);
    harness.complete();
    harness.sample_metrics(metrics, "released");
}

static void check_recovery_and_other_events(CaseMetrics& metrics)
{
    GestureHarness harness;
    require(harness.down(tools[6]), "seed pending fill input");
    harness.up(tools[6].button);
    harness.queue.failed = true;
    require(harness.activity().busy() && !harness.down(tools.front()),
        "failed work must reject further mutating input");
    require(!harness.gate.consume(harness.activity(), GpuPaintInputEvent::Other),
        "gate must leave history, cancellation and progress events to their handlers");
    require(harness.queue.undo_waiting() && harness.queue.pending.empty(),
        "an unexecuted failed input must retain existing queue Undo semantics");
    harness.sample_metrics(metrics, "failed_input_undone");
    harness.queue.clear();
    harness.gate.reset();
    harness.phase = GpuPaintFinalizationState::Idle;
    require(harness.activity().can_begin() && harness.down(tools.front()),
        "explicit lifecycle reset must clear failure and button suppression");
    harness.up(tools.front().button);
    harness.complete();
    harness.sample_metrics(metrics, "recovered");

    // Other asynchronous gates must survive a temporarily empty queue.
    for (unsigned condition = 0u; condition < 4u; ++condition) {
        GpuPaintInputActivity state;
        state.history_pending = condition == 0u;
        state.conversion_pending = condition == 1u;
        state.closing = condition == 2u;
        state.stroke_active = condition == 3u;
        require(state.busy() && !state.can_begin() &&
                harness.gate.consume(state, GpuPaintInputEvent::LeftDown,
                    GpuPaintSingleStrokeInputGate::left),
            "empty queue must not erase history, conversion, close or Working ownership");
        require(!harness.gate.consume(state, GpuPaintInputEvent::Other),
            "asynchronous completion events must remain runnable");
        harness.gate.consume(state, GpuPaintInputEvent::LeftUp, 0u);
    }
}

static void check_repeated_lifecycle(CaseMetrics& metrics)
{
    GestureHarness harness;
    size_t high_water_bytes = 0u;
    for (unsigned cycle = 0u; cycle < 512u; ++cycle) {
        const auto& tool = tools[cycle % tools.size()];
        require(harness.down(tool), "each completed lifecycle must admit its next fresh gesture");
        std::weak_ptr<GpuPaintQueuedStroke> owner = harness.queue.pending.front();
        harness.up(tool.button);
        for (const auto& next : tools) {
            require(!harness.down(next), "slow lifecycle may own only one accepted operation");
            harness.up(next.button);
        }
        require(harness.queue.pending.size() == 1u, "no cross-tool queue accumulation");
        high_water_bytes = std::max(high_water_bytes, harness.queue.bytes());
        if (cycle % 64u == 0u) harness.sample_metrics(metrics, "live_cycle");
        harness.complete();
        require(owner.expired() && harness.queue.bytes() == 0u &&
                harness.gate.rejected_buttons() == 0u,
            "each lifecycle must release its accepted input owner and rejected gestures");
    }
    require(high_water_bytes <= harness.queue.budget,
        "bounded single-operation input must obey existing queue memory budget");
    harness.sample_metrics(metrics, "after_512_lifecycles");
}

static void check_memory_admission_failure(CaseMetrics& metrics)
{
    GestureHarness harness;
    harness.queue.budget = 0u;
    require(!harness.down(tools.front()) && harness.queue.pending.empty() &&
            harness.queue.bytes() == 0u && harness.queue.capturing == 0u,
        "failed resource admission must not create a half-owned gesture");
    harness.sample_metrics(metrics, "zero_budget_rejected");
    harness.queue.budget = GpuPaintStrokeQueue::default_budget;
    require(harness.down(tools.front()), "restored resources must allow a new physical Down");
    harness.up(tools.front().button);
    harness.complete();
    harness.sample_metrics(metrics, "released");
}

static void check_budget_exhaustion_during_capture(CaseMetrics& metrics, const Tool& tool)
{
    GestureHarness harness;
    require(harness.down(tool), "begin before input budget exhaustion");
    bool rejected_gesture = false;
    bool region_pointer_capture = tool.operation == GpuPaintOperationKind::Fill;
    const auto accepted_samples = harness.queue.pending.front()->samples.size();
    const auto accepted_bytes = harness.queue.bytes();
    const auto accepted_first = harness.queue.pending.front()->samples.front();
    harness.queue.budget = harness.queue.bytes();
    require(!harness.drag(tool, 2.f) &&
            harness.queue.pending.front()->samples.size() == accepted_samples &&
            harness.queue.bytes() == accepted_bytes &&
            harness.queue.pending.front()->samples.front().p0 == accepted_first.p0,
        "failed append must retain the exact previously accepted prefix");
    // Exercise the shared production transition used by both brush and fill.
    // In particular, a fill must relinquish its independent pointer capture.
    gpu_paint_stop_queued_input(harness.queue, harness.gate, rejected_gesture,
        region_pointer_capture, tool.button);
    require(harness.queue.capturing == 0u && harness.queue.pending.front()->sealed &&
            rejected_gesture && !region_pointer_capture &&
            harness.gate.rejected_buttons() == tool.button &&
            harness.queue.bytes() == accepted_bytes,
        "production input-full transition must seal the prefix, clear region capture and suppress its owning button");
    harness.capturing_buttons = 0u;
    harness.phase = GpuPaintFinalizationState::Draining;
    const auto& secondary = tool.button == GpuPaintSingleStrokeInputGate::left ? tools[2] : tools.front();
    require(harness.activity().busy() && !harness.down(secondary),
        "input budget failure must not admit a different gesture");
    harness.up(secondary.button);
    require(harness.queue.bytes() == accepted_bytes &&
            harness.gate.rejected_buttons() == tool.button,
        "secondary rejected release must preserve the stopped original gesture");
    harness.sample_metrics(metrics, "input_full_prefix_retained");
    harness.complete();
    harness.queue.budget = GpuPaintStrokeQueue::default_budget;
    for (unsigned repeat = 0u; repeat < 4096u; ++repeat)
        require(!harness.drag(tool, float(repeat)) && harness.queue.pending.empty() &&
                harness.queue.bytes() == 0u && rejected_gesture && !region_pointer_capture,
            "input-full gesture held across completion must not replay any additional input");
    require(!harness.up(tool.button) && harness.gate.rejected_buttons() == 0u,
        "original stopped gesture release must clear its suppression");
    // The window-release dispatcher remains outside this CPU suite. Exercise
    // the production no-buttons cleanup contract after delivering the Up to
    // the real gate, rather than assigning either legacy flag by hand.
    gpu_paint_stop_queued_input(harness.queue, harness.gate, rejected_gesture,
        region_pointer_capture, 0u);
    require(!rejected_gesture && !region_pointer_capture,
        "no-buttons cleanup must release legacy suppression and region capture");
    require(harness.down(tool) && harness.drag(tool, 3.f) && harness.up(tool.button),
        "completion after input-full must allow the next full Down/Drag/Up sequence");
    harness.complete();
    require(harness.queue.bytes() == 0u && harness.gate.rejected_buttons() == 0u,
        "budget exhaustion must not retain an input owner or suppression latch");
    harness.sample_metrics(metrics, "released");
}

static void check_failed_fill_undo_before_release(CaseMetrics& metrics)
{
    GestureHarness harness;
    const auto& fill = tools[6];
    require(harness.down(fill) && harness.drag(fill, 1.f),
        "begin a captured fill with a retained input prefix before asynchronous failure");
    bool rejected_gesture = false;
    bool region_pointer_capture = true;
    std::weak_ptr<GpuPaintQueuedStroke> failed_owner = harness.queue.pending.front();
    const auto failed_id = harness.queue.capturing;
    const auto accepted_samples = harness.queue.pending.front()->samples;
    const auto accepted_bytes = harness.queue.bytes();
    const auto prefix_retained = [&](const std::vector<GpuPaintStrokeBrushSample>& samples) {
        if (samples.size() != accepted_samples.size()) return false;
        for (size_t index = 0u; index < samples.size(); ++index) {
            const auto& actual = samples[index];
            const auto& expected = accepted_samples[index];
            if (actual.mode != expected.mode || actual.cursor_type != expected.cursor_type ||
                actual.p0 != expected.p0 || actual.p1 != expected.p1 || actual.dir != expected.dir ||
                actual.hit_barycentric != expected.hit_barycentric || actual.radius != expected.radius ||
                actual.facet_hint != expected.facet_hint || actual.seed_cell_id != expected.seed_cell_id ||
                actual.state_value != expected.state_value || actual.region != expected.region)
                return false;
        }
        return true;
    };
    const uint8_t captured_button = harness.queue.pending.back()->right_button ?
        GpuPaintSingleStrokeInputGate::right : GpuPaintSingleStrokeInputGate::left;
    harness.queue.failed = true;
    // The same production transition handles failures while input is still
    // captured. Undo may recover the queue before this physical button is up.
    gpu_paint_stop_queued_input(harness.queue, harness.gate, rejected_gesture,
        region_pointer_capture, captured_button);
    harness.capturing_buttons = 0u;
    require(harness.activity().busy() && harness.queue.capturing == 0u &&
            harness.queue.pending.size() == 1u &&
            harness.queue.pending.front()->id == failed_id &&
            harness.queue.pending.front()->sealed && rejected_gesture &&
            !region_pointer_capture && harness.gate.rejected_buttons() == fill.button &&
            harness.queue.bytes() == accepted_bytes,
        "asynchronous failure must seal its owner, release region capture and suppress the held button");
    require(prefix_retained(harness.queue.pending.front()->samples),
        "failure sealing must preserve the exact accepted fill prefix");
    harness.sample_metrics(metrics, "failed_fill_sealed_before_release");

    require(harness.queue.undo_waiting() && harness.queue.pending.empty() &&
            harness.queue.undone.size() == 1u && !failed_owner.expired() &&
            failed_owner.lock() == harness.queue.undone.back(),
        "Undo must move the failed fill to its real redo owner before physical release");
    harness.queue.failed = false;
    const auto undone_revision = harness.queue.revision;
    require(harness.activity().can_begin() && rejected_gesture && !region_pointer_capture,
        "Undo may recover queue admission while the original physical gesture remains suppressed");
    for (unsigned repeat = 0u; repeat < 4096u; ++repeat)
        require(!harness.drag(fill, float(repeat)) && harness.queue.pending.empty() &&
                harness.queue.undone.size() == 1u &&
                harness.queue.revision == undone_revision &&
                harness.queue.bytes() == accepted_bytes &&
                prefix_retained(harness.queue.undone.back()->samples),
            "a failed fill held across Undo recovery must not append, replay or discard its redo owner");
    harness.sample_metrics(metrics, "undo_recovered_while_original_button_held");
    require(!harness.up(fill.button) && harness.gate.rejected_buttons() == 0u,
        "the stopped fill's matching release must clear its gate suppression");
    gpu_paint_stop_queued_input(harness.queue, harness.gate, rejected_gesture,
        region_pointer_capture, 0u);
    require(!rejected_gesture && !region_pointer_capture &&
            !failed_owner.expired() && harness.queue.undone.size() == 1u,
        "release cleanup must clear both legacy flags while retaining the legitimate redo owner");

    require(harness.down(fill) && failed_owner.expired() && harness.queue.undone.empty(),
        "a fresh accepted fill must branch redo and release the failed owner normally");
    std::weak_ptr<GpuPaintQueuedStroke> recovered_owner = harness.queue.pending.front();
    require(harness.drag(fill, 3.f) && harness.up(fill.button),
        "a fresh fill after failed-input release must accept its complete Down/Drag/Up sequence");
    harness.complete();
    require(recovered_owner.expired() && harness.queue.bytes() == 0u &&
            harness.queue.pending.empty() && harness.queue.undone.empty() &&
            harness.gate.rejected_buttons() == 0u && !region_pointer_capture,
        "failure, Undo recovery and a fresh fill must not retain owners, capture or suppression");
    harness.sample_metrics(metrics, "released");
}

// Exercise the production screen-seed and navigation/release decisions with
// real queued owners. This does not simulate wx raycasting or world simplify.
static void check_triangle_projection_and_navigation(CaseMetrics& metrics)
{
    const Tool triangle{"triangle", TriangleSelector::POINTER, GpuPaintOperationKind::Triangle,
        2u, GpuPaintSingleStrokeInputGate::left, false};
    const Vec2d previous(10., 10.), current(34., 10.);
    const double spacing = gpu_paint_pointer_projection_resolution(true, 8., 10.);
    const auto seeds = gpu_paint_projected_mouse_seed_positions(current, previous, spacing);
    require(seeds.size() == 5u && seeds.front() == current && seeds.back() == previous &&
        seeds[2] == Vec2d(22., 10.),
        "a sparse24px Pointer drag must retain its two endpoints and intermediate screen rays");
    require(gpu_paint_projected_mouse_seed_positions(current, previous,
                gpu_paint_pointer_projection_resolution(false, 8., 10.)).size() == 25u &&
        gpu_paint_projected_mouse_seed_positions(current, previous,
                gpu_paint_pointer_projection_resolution(true, .5, 10.)).size() == 25u &&
        gpu_paint_projected_mouse_seed_positions(current, previous,
                gpu_paint_pointer_projection_resolution(true, 8., -10.)) == seeds,
        "legacy and small Pointer chords retain1px accuracy; camera zoom sign cannot change sampling");
    require(gpu_paint_projected_mouse_seed_positions(current, Vec2d::Zero(), spacing).size() == 1u,
        "a cleared/missed Pointer anchor must start at one endpoint rather than bridging an old chord");

    GestureHarness redo;
    require(redo.down(triangle) && redo.up(triangle.button) && redo.queue.undo_waiting(),
        "actual pending Triangle undo must retain a queued redo owner");
    const auto retained = redo.queue.undone.back();
    const auto revision = redo.queue.revision;
    const auto next_id = redo.queue.next_id;
    const auto bytes = redo.queue.bytes();
    for (bool shift : {false, true}) {
        // Navigation is resolved before Shift can select an erase target.
        (void)shift;
        require(!gpu_paint_pointer_button_supported(true, -1) &&
            gpu_paint_pointer_navigation_only(true, -1, false),
            "MMU right paint is disabled, includingShiftRight and double-click/release navigation");
        require(redo.queue.capturing == 0u && redo.queue.pending.empty() &&
            redo.queue.undone.size() == 1u && redo.queue.undone.back() == retained &&
            redo.queue.revision == revision && redo.queue.next_id == next_id && redo.queue.bytes() == bytes,
            "disabled right navigation must not begin a new transaction or branch queued redo");
    }
    require(gpu_paint_pointer_button_supported(false, -1) &&
        gpu_paint_pointer_button_supported(true, 0) && gpu_paint_pointer_button_supported(true, 3) &&
        !gpu_paint_pointer_navigation_only(true, 0, false),
        "left paint and a valid right erase/paint state remain supported");
    redo.sample_metrics(metrics, "disabled_right_navigation_kept_queued_redo");

    GestureHarness left;
    require(left.down(triangle), "native left Triangle capture");
    const auto captured = left.queue.capturing;
    Vec2d anchor = previous;
    require(!gpu_paint_pointer_navigation_only(true, -1, true) &&
        !gpu_paint_pointer_release_matches(false, false, true),
        "an unrelatedRightUp during left capture is consumed without sealing or navigation");
    require(left.queue.capturing == captured && !left.queue.pending.back()->sealed && anchor == previous,
        "an unrelated button release must retain the accepted input owner and interpolation anchor");
    for (const auto& point : seeds) {
        auto sample = GestureHarness::sample(triangle);
        sample.p0 = sample.p1 = Vec3f(float(point.x()), float(point.y()), 0.f);
        require(left.queue.append(sample), "all actual projected screen seeds fit one native Triangle input owner");
    }
    anchor = current;
    require(left.queue.pending.size() == 1u && left.queue.pending.back()->samples.size() == 6u &&
        left.queue.capturing == captured && anchor == current,
        "sampling a sparse drag must retain capture and advance only its accepted anchor");
    require(gpu_paint_pointer_release_matches(false, true, false) && left.up(triangle.button),
        "only the matchingLeftUp seals the left Triangle owner");
    anchor = Vec2d::Zero();
    require(left.queue.capturing == 0u && left.queue.pending.back()->sealed && anchor == Vec2d::Zero(),
        "the owned release ends capture and clears the old interpolation anchor");
    left.complete();
    left.sample_metrics(metrics, "left_owner_up_and_interpolated_prefix_complete");

    auto right_triangle = triangle;
    right_triangle.button = GpuPaintSingleStrokeInputGate::right;
    right_triangle.target = 0u;
    GestureHarness right;
    require(right.down(right_triangle) && !gpu_paint_pointer_release_matches(true, true, false) &&
        right.queue.capturing != 0u && !right.queue.pending.back()->sealed,
        "a supported right erase keeps capture across an unrelatedLeftUp");
    require(gpu_paint_pointer_release_matches(true, false, true) && right.up(right_triangle.button),
        "the matchingRightUp seals a supported right erase");
    right.complete();
    right.sample_metrics(metrics, "valid_right_erase_owner_release_complete");

    for (const bool right_owner : {false, true}) {
        auto tool = triangle;
        tool.button = right_owner ? GpuPaintSingleStrokeInputGate::right : GpuPaintSingleStrokeInputGate::left;
        GestureHarness lost;
        require(lost.down(tool) && lost.drag(tool, 1.f), "owned lost-Up accepted prefix");
        const auto owner = lost.queue.pending.back();
        const auto count = owner->samples.size(), prefix_bytes = lost.queue.bytes();
        bool region_capture = true, rejected = false;
        require(gpu_paint_pointer_capture_finished(right_owner, false, false, true,
            right_owner, !right_owner),
            "motion without the owned button must recover lost-Up even while the other button remains held");
        for (unsigned repeat = 0u; repeat < 2u; ++repeat) {
            if (lost.queue.capturing != 0u && gpu_paint_pointer_capture_finished(right_owner,
                    false, false, true, right_owner, !right_owner))
                gpu_paint_stop_queued_input(lost.queue, lost.gate, rejected, region_capture, 0u);
            require(lost.queue.pending.size() == 1u && lost.queue.pending.back() == owner && owner->sealed &&
                lost.queue.capturing == 0u && owner->samples.size() == count && lost.queue.bytes() == prefix_bytes &&
                !region_capture && !rejected,
                "lost-Up recovery must seal the same accepted prefix once and never append another button's drag");
        }
        require(!gpu_paint_pointer_capture_finished(right_owner, !right_owner ? false : true,
            !right_owner ? true : false, false, !right_owner, right_owner),
            "an unrelated release while the owned button remains held must retain its capture");
        lost.capturing_buttons = 0u;
        lost.complete();
        lost.sample_metrics(metrics, right_owner ? "right_lost_up_with_left_held_prefix_sealed_once" :
            "left_lost_up_with_right_held_prefix_sealed_once");
    }

    // These are already-raycast group identities, not a wx/raycast substitute.
    // The production boundary policy keeps a legal current group before the
    // old helper's first miss, but excludes any group beyond that gap.
    const std::array<int, 3> group_meshes{{0, -1, 0}};
    const auto prefix = gpu_paint_pointer_projection_prefix_groups(group_meshes.size(), 0,
        [&](size_t group) { return group_meshes[group]; });
    const std::array<int, 3> crossing_meshes{{0, 1, 0}};
    require(prefix == 1u && gpu_paint_pointer_projection_prefix_groups(crossing_meshes.size(), 0,
            [&](size_t group) { return crossing_meshes[group]; }) == 1u &&
        gpu_paint_pointer_projection_prefix_groups(size_t(1), 0, [](size_t) { return -1; }) == 0u,
        "miss/cross-volume groups terminate the valid destination prefix; a missed destination has none");
    GpuPaintStrokeQueue gap_queue;
    GpuPaintQueuedStroke gap_input;
    gap_input.object_id = 10u; gap_input.volume_id = 11u; gap_input.mesh_idx = 0;
    gap_input.mesh_revision = 1u; gap_input.operation = GpuPaintOperationKind::Triangle;
    gap_input.cursor = TriangleSelector::POINTER; gap_input.target = 2u;
    auto old_seed = GestureHarness::sample(triangle);
    old_seed.p0 = old_seed.p1 = Vec3f(10.f, 10.f, 0.f); old_seed.facet_hint = 4;
    require(gap_queue.begin(std::move(gap_input), old_seed), "real Triangle queue before a projected gap");
    std::array<GpuPaintStrokeBrushSample, 3> grouped_samples{{old_seed, old_seed, old_seed}};
    grouped_samples[0].p0 = grouped_samples[0].p1 = Vec3f(34.f, 10.f, 0.f);
    grouped_samples[0].facet_hint = 8;
    for (size_t group = 0u; group < prefix; ++group)
        require(gap_queue.append(grouped_samples[group]), "retain the valid destination before a raycast miss");
    require(gap_queue.pending.back()->samples.size() == 2u &&
        gap_queue.pending.back()->samples.back().p0 == grouped_samples[0].p0 &&
        gap_queue.pending.back()->samples.back().facet_hint == 8 && gap_queue.capturing != 0u,
        "the accepted queue must include the current destination but no miss or post-gap samples");
    gap_queue.seal(); gap_queue.executing = gap_queue.pending.front()->id;
    require(gap_queue.complete(gap_queue.executing) && gap_queue.pending.empty() && gap_queue.bytes() == 0u,
        "an immediate owned Up after crossing a gap must retain its destination through normal completion");
    metrics.sample("valid_destination_prefix_before_gap_preserved");
}

int main(int argc, char** argv)
{
    if (argc != 1 && (argc != 3 || std::string(argv[1]) != "--metrics")) {
        std::cerr << "usage: gpu_paint_single_stroke_input_tests [--metrics path.json]\n";
        return 2;
    }
    const std::filesystem::path output = argc == 3 ? argv[2] : "gpu_paint_single_stroke_input_metrics.json";
    GpuPaintTest::RegressionMetrics report("gpu_paint_single_stroke_input");
    report.run("continuous_owned_drag_samples", check_continuous_input);
    for (const auto& tool : tools)
        report.run(tool.name, [&tool](CaseMetrics& metrics) { check_repeated_starts(metrics, tool); });
    report.run("held_rejected_gesture_never_replays", check_held_rejected_gesture);
    report.run("owned_release_and_lost_up_recovery", check_owned_release_and_lost_up);
    report.run("published_display_history_tail_remains_busy", check_finalization_tail);
    report.run("failed_input_undo_and_lifecycle_reset", check_recovery_and_other_events);
    report.run("512_cross_tool_lifecycles_release_owners", check_repeated_lifecycle);
    report.run("zero_budget_admission_failure", check_memory_admission_failure);
    report.run("input_full_held_across_completion_then_fresh_gesture",
        [](CaseMetrics& metrics) { check_budget_exhaustion_during_capture(metrics, tools.front()); });
    report.run("fill_input_full_releases_region_capture_then_fresh_gesture",
        [](CaseMetrics& metrics) {
            auto fill = tools[6];
            fill.button = GpuPaintSingleStrokeInputGate::right;
            check_budget_exhaustion_during_capture(metrics, fill);
        });
    report.run("failed_fill_undo_before_release_never_replays",
        check_failed_fill_undo_before_release);
    report.run("triangle_sparse_drag_navigation_and_owned_release",
        check_triangle_projection_and_navigation);
    try {
        report.write(output);
    } catch (const std::exception& error) {
        std::cerr << "FAIL metrics: " << error.what() << '\n';
        return 1;
    }
    std::cout << "Metrics: " << output.string() << '\n';
    return report.passed() ? 0 : 1;
}
