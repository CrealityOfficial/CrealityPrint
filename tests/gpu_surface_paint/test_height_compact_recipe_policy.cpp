#include "slic3r/GUI/GpuSurfacePaint/Rendering/HeightCompactRecipePolicy.hpp"

#include <iostream>
#include <stdexcept>

using namespace Slic3r::GUI;

static void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

static GpuPaintHeightCompactRecipeAdmission sealed_height()
{
    GpuPaintHeightCompactRecipeAdmission p;
    p.snapshot_complete = p.exact_input = p.predecessor_exact = true;
    p.receipt_height = p.receipt_complete = p.receipt_target_exact = true;
    p.serial_exact = p.consecutive_revision = p.same_scope = true;
    p.geometry_complete = p.fault_unchanged = p.current_residency = true;
    return p;
}

static GpuPaintHeightCompactRecipeFrame current_geometry()
{
    GpuPaintHeightCompactRecipeFrame p;
    p.target_exact = p.predecessor_live = p.geometry_complete = true;
    p.no_new_input = p.shader_ready = p.fault_unchanged = true;
    return p;
}

static void check_sealed_height_is_the_only_admission()
{
    require(!gpu_paint_height_compact_recipe_admitted({}),
        "an unsealed recipe cannot authorize a committed value");
    const auto exact = sealed_height();
    require(gpu_paint_height_compact_recipe_admitted(exact),
        "a complete exact HeightRange transition must admit geometry reuse");

    struct Rejected {
        bool GpuPaintHeightCompactRecipeAdmission::* gate;
        const char* message;
    };
    const Rejected cases[] = {
        {&GpuPaintHeightCompactRecipeAdmission::snapshot_complete, "a partial predecessor image cannot seal a recipe"},
        {&GpuPaintHeightCompactRecipeAdmission::exact_input, "changed bands, affine Z row or target material must reject"},
        {&GpuPaintHeightCompactRecipeAdmission::predecessor_exact, "a previous recipe's older geometry cannot masquerade as the new predecessor"},
        {&GpuPaintHeightCompactRecipeAdmission::receipt_height, "a brush or erase operation cannot reuse the HeightRange proof"},
        {&GpuPaintHeightCompactRecipeAdmission::receipt_complete, "an incomplete Page operation cannot seal a recipe"},
        {&GpuPaintHeightCompactRecipeAdmission::receipt_target_exact, "another current Page receipt must reject"},
        {&GpuPaintHeightCompactRecipeAdmission::serial_exact, "a different accepted input serial must reject"},
        {&GpuPaintHeightCompactRecipeAdmission::consecutive_revision, "an unrelated revision or Undo branch must reject"},
        {&GpuPaintHeightCompactRecipeAdmission::same_scope, "a changed mesh, domain or root count must reject"},
        {&GpuPaintHeightCompactRecipeAdmission::geometry_complete, "a partial compact upload cannot seal a recipe"},
        {&GpuPaintHeightCompactRecipeAdmission::fault_unchanged, "a lookup fault after capture must reject"},
        {&GpuPaintHeightCompactRecipeAdmission::current_residency, "an uninstalled Page cannot authorize display reuse"}
    };
    for (const auto& test : cases) {
        auto changed = exact;
        changed.*(test.gate) = false;
        require(!gpu_paint_height_compact_recipe_admitted(changed), test.message);
    }
}

static void check_camera_miss_requires_a_fresh_complete_draw()
{
    auto frame = current_geometry();
    // A camera/context change invalidates pixels, while the sealed geometry
    // remains usable. These are the production inputs before a fresh draw.
    require(gpu_paint_height_compact_recipe_can_draw(frame),
        "a pixel-cache miss must still allow exact geometry to be redrawn");
    require(!gpu_paint_height_compact_recipe_can_ack(frame),
        "ready geometry and an old framebuffer cannot acknowledge a new frame");
    frame.draw_succeeded = true;
    require(!gpu_paint_height_compact_recipe_can_ack(frame),
        "a provisional draw cannot pass the committed display barrier");
    frame.provisional = false;
    require(gpu_paint_height_compact_recipe_can_ack(frame),
        "only a fresh successful complete current-value draw can acknowledge");
    frame.draw_succeeded = false;
    require(!gpu_paint_height_compact_recipe_can_ack(frame),
        "a subsequent camera draw failure cannot inherit an earlier acknowledgement");
}

static void check_retired_or_changed_inputs_fail_closed()
{
    const auto current = current_geometry();
    struct Rejected {
        bool GpuPaintHeightCompactRecipeFrame::* gate;
        const char* message;
    };
    const Rejected cases[] = {
        {&GpuPaintHeightCompactRecipeFrame::target_exact, "Undo, Redo, owner or annotation changes require a new exact target"},
        {&GpuPaintHeightCompactRecipeFrame::predecessor_live, "an expired weak predecessor or evicted geometry must reject"},
        {&GpuPaintHeightCompactRecipeFrame::geometry_complete, "partial or failed compact buffers must reject"},
        {&GpuPaintHeightCompactRecipeFrame::no_new_input, "accepted successor input cannot be hidden by a committed recipe"},
        {&GpuPaintHeightCompactRecipeFrame::shader_ready, "an unsupported shader or material palette cannot authorize a draw"},
        {&GpuPaintHeightCompactRecipeFrame::fault_unchanged, "a changed lookup-fault certificate must reject"}
    };
    for (const auto& test : cases) {
        auto changed = current;
        changed.*(test.gate) = false;
        changed.draw_succeeded = true;
        changed.provisional = false;
        require(!gpu_paint_height_compact_recipe_can_draw(changed), test.message);
        require(!gpu_paint_height_compact_recipe_can_ack(changed), test.message);
    }
}

int main()
{
    try {
        check_sealed_height_is_the_only_admission();
        check_camera_miss_requires_a_fresh_complete_draw();
        check_retired_or_changed_inputs_fail_closed();
        std::cout << "PASS: sealed height compact geometry reuse keeps the current-frame publication barrier\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
