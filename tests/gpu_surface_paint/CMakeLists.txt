if(WIN32)
    # Match the production Windows compile environment for archive .cpp files
    # compiled directly into test targets; windows.h must not define min/max.
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_executable(gpu_paint_cpu_brush_scale_tests test_cpu_brush_scale.cpp)
target_link_libraries(gpu_paint_cpu_brush_scale_tests PRIVATE libslic3r glad)
add_test(NAME gpu_paint_cpu_brush_scale COMMAND gpu_paint_cpu_brush_scale_tests)
set_tests_properties(gpu_paint_cpu_brush_scale PROPERTIES TIMEOUT 30)

add_executable(gpu_paint_acceleration_preference_tests test_acceleration_preference.cpp)
target_link_libraries(gpu_paint_acceleration_preference_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_acceleration_preference COMMAND gpu_paint_acceleration_preference_tests ${PROJECT_SOURCE_DIR}/resources)
add_test(NAME gpu_paint_acceleration_preference_environment_off
    COMMAND gpu_paint_acceleration_preference_tests ${PROJECT_SOURCE_DIR}/resources --environment-disabled)
set_tests_properties(gpu_paint_acceleration_preference gpu_paint_acceleration_preference_environment_off PROPERTIES TIMEOUT 30)

add_executable(gpu_paint_fill_normal_diagnostics_tests page_hover/host/test_cpu_page_fill_normal_diagnostics.cpp)
target_link_libraries(gpu_paint_fill_normal_diagnostics_tests PRIVATE libslic3r glad)
add_test(NAME gpu_paint_fill_normal_diagnostics COMMAND gpu_paint_fill_normal_diagnostics_tests)
set_tests_properties(gpu_paint_fill_normal_diagnostics PROPERTIES TIMEOUT 30 LABELS "gpu_surface_paint;fill_regression")

add_executable(gpu_paint_fill_collinear_cpu_compatibility_tests test_fill_collinear_cpu_compatibility.cpp)
target_link_libraries(gpu_paint_fill_collinear_cpu_compatibility_tests PRIVATE libslic3r glad)
add_test(NAME gpu_paint_fill_collinear_cpu_compatibility COMMAND gpu_paint_fill_collinear_cpu_compatibility_tests
    ${PROJECT_SOURCE_DIR}/resources/creality_models/3DBenchy.stl)
set_tests_properties(gpu_paint_fill_collinear_cpu_compatibility PROPERTIES TIMEOUT 180 LABELS "gpu_surface_paint;fill_regression")

add_executable(gpu_paint_topology_admission_tests test_topology_admission.cpp)
target_link_libraries(gpu_paint_topology_admission_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_topology_admission COMMAND gpu_paint_topology_admission_tests)
# Optional scale regression (several GB of RAM): run the executable with --large.

# Exact legacy/streamed encoding, cross-batch topology and bounded preparation.
add_executable(gpu_paint_streamed_compatibility_tests test_streamed_compatibility.cpp)
target_link_libraries(gpu_paint_streamed_compatibility_tests PRIVATE libslic3r)
if (WIN32)
    target_link_libraries(gpu_paint_streamed_compatibility_tests PRIVATE Bcrypt)
endif()
add_test(NAME gpu_paint_streamed_compatibility COMMAND gpu_paint_streamed_compatibility_tests)

# Runs real production kernels on an owned WGL/EGL/CGL context. Hardware
# absence is a failure, not a CPU substitution or a skipped passing result.
add_executable(gpu_paint_compute_backend_tests test_compute_backend.cpp)
target_link_libraries(gpu_paint_compute_backend_tests PRIVATE libslic3r_gui)
if (UNIX AND NOT APPLE)
    target_link_libraries(gpu_paint_compute_backend_tests PRIVATE OpenGL::EGL)
endif()
add_test(NAME gpu_paint_compute_backend COMMAND gpu_paint_compute_backend_tests
    ${CMAKE_SOURCE_DIR}/resources)
set_tests_properties(gpu_paint_compute_backend PROPERTIES
    LABELS "gpu_surface_paint;native_compute" RUN_SERIAL TRUE TIMEOUT 120)

add_executable(gpu_paint_append_rebase_tests test_append_rebase.cpp)
target_include_directories(gpu_paint_append_rebase_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME gpu_paint_append_rebase COMMAND gpu_paint_append_rebase_tests)

add_executable(gpu_paint_uniform_hierarchy_tests test_uniform_hierarchy.cpp)
target_link_libraries(gpu_paint_uniform_hierarchy_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_uniform_hierarchy COMMAND gpu_paint_uniform_hierarchy_tests)

add_executable(gpu_paint_working_brush_capacity_tests test_working_brush_capacity.cpp)
target_link_libraries(gpu_paint_working_brush_capacity_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_working_brush_capacity COMMAND gpu_paint_working_brush_capacity_tests)
# Opt-in real 80M retained-wire regression (about 4.77 GiB of retained roots plus growth overlap): --large.

add_executable(gpu_paint_adaptive_hierarchy_tests test_adaptive_hierarchy.cpp)
target_link_libraries(gpu_paint_adaptive_hierarchy_tests PRIVATE libslic3r)
add_test(NAME gpu_paint_adaptive_hierarchy COMMAND gpu_paint_adaptive_hierarchy_tests)

add_executable(gpu_paint_fill_dirty_tests test_fill_dirty.cpp)
target_link_libraries(gpu_paint_fill_dirty_tests PRIVATE libslic3r)
add_test(NAME gpu_paint_fill_dirty COMMAND gpu_paint_fill_dirty_tests)
if (WIN32)
    target_link_libraries(gpu_paint_fill_dirty_tests PRIVATE Bcrypt)
endif()

add_executable(gpu_paint_height_handoff_tests test_height_handoff.cpp)
target_link_libraries(gpu_paint_height_handoff_tests PRIVATE libslic3r)
add_test(NAME gpu_paint_height_handoff COMMAND gpu_paint_height_handoff_tests)
if (WIN32)
    target_link_libraries(gpu_paint_height_handoff_tests PRIVATE Bcrypt)
endif()

# CPU input/ABI regression only; shader execution is covered by manual GL checks.
add_executable(gpu_paint_height_range_input_tests test_height_range_gpu_input.cpp)
target_link_libraries(gpu_paint_height_range_input_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_height_range_input COMMAND gpu_paint_height_range_input_tests)

add_executable(gpu_paint_height_publication_tests test_height_publication.cpp)
target_link_libraries(gpu_paint_height_publication_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_height_publication COMMAND gpu_paint_height_publication_tests)

add_executable(gpu_paint_stroke_queue_tests test_stroke_queue.cpp)
target_link_libraries(gpu_paint_stroke_queue_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_stroke_queue COMMAND gpu_paint_stroke_queue_tests)
# Serialized GUI admission with the real queue; emits CPU/queue memory and time.
add_executable(gpu_paint_single_stroke_input_tests test_single_stroke_input.cpp)
target_link_libraries(gpu_paint_single_stroke_input_tests PRIVATE libslic3r_gui)
target_compile_definitions(gpu_paint_single_stroke_input_tests PRIVATE
    GPU_PAINT_TEST_BUILD_CONFIG="$<CONFIG>")
if (WIN32)
    target_link_libraries(gpu_paint_single_stroke_input_tests PRIVATE Psapi)
endif()
add_test(NAME gpu_paint_single_stroke_input COMMAND gpu_paint_single_stroke_input_tests
    --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/single_stroke_input_$<CONFIG>.json)
set_tests_properties(gpu_paint_single_stroke_input PROPERTIES
    LABELS "gpu_surface_paint;input_regression" TIMEOUT 60)

# Frozen screen-axis input, real queue and production GPU segment/wire ABI.
add_executable(gpu_paint_axis_constrained_brush_input_tests test_axis_constrained_brush_input.cpp)
target_link_libraries(gpu_paint_axis_constrained_brush_input_tests PRIVATE libslic3r_gui)
target_compile_definitions(gpu_paint_axis_constrained_brush_input_tests PRIVATE
    GPU_PAINT_TEST_BUILD_CONFIG="$<CONFIG>")
if (WIN32)
    target_link_libraries(gpu_paint_axis_constrained_brush_input_tests PRIVATE Psapi)
endif()
add_test(NAME gpu_paint_axis_constrained_brush_input COMMAND gpu_paint_axis_constrained_brush_input_tests
    --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/axis_constrained_brush_input_$<CONFIG>.json)
set_tests_properties(gpu_paint_axis_constrained_brush_input PROPERTIES
    LABELS "gpu_surface_paint;input_regression" TIMEOUT 60)

# Pen-up progress under scratch pressure: exact archive overlap and frontier budgets.
add_executable(gpu_paint_cone_penup_scratch_recovery_tests test_cone_penup_scratch_recovery.cpp)
target_link_libraries(gpu_paint_cone_penup_scratch_recovery_tests PRIVATE libslic3r_gui)
target_compile_definitions(gpu_paint_cone_penup_scratch_recovery_tests PRIVATE
    GPU_PAINT_TEST_BUILD_CONFIG="$<CONFIG>")
if (WIN32)
    target_link_libraries(gpu_paint_cone_penup_scratch_recovery_tests PRIVATE Psapi)
endif()
add_test(NAME gpu_paint_cone_penup_scratch_recovery COMMAND gpu_paint_cone_penup_scratch_recovery_tests
    --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/cone_penup_scratch_recovery_$<CONFIG>.json)
set_tests_properties(gpu_paint_cone_penup_scratch_recovery PROPERTIES
    LABELS "gpu_surface_paint;penup_regression" TIMEOUT 60)

# Read-only bounded connected selection and exact maximal subtree addressing.
add_executable(gpu_paint_connected_fill_cells_tests test_connected_fill_cells.cpp)
target_link_libraries(gpu_paint_connected_fill_cells_tests PRIVATE libslic3r)
target_compile_definitions(gpu_paint_connected_fill_cells_tests PRIVATE GPU_PAINT_TEST_BUILD_CONFIG="$<CONFIG>")
if (WIN32)
    target_link_libraries(gpu_paint_connected_fill_cells_tests PRIVATE Psapi)
endif()
add_test(NAME gpu_paint_connected_fill_cells COMMAND gpu_paint_connected_fill_cells_tests
    --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/connected_fill_cells_$<CONFIG>.json)
set_tests_properties(gpu_paint_connected_fill_cells PROPERTIES
    LABELS "gpu_surface_paint;fill_regression" TIMEOUT 120)

# Region span transport: bounded logical packets and exact validation/memory.
add_executable(gpu_paint_region_span_transport_tests test_region_span_transport.cpp)
target_link_libraries(gpu_paint_region_span_transport_tests PRIVATE libslic3r_gui)
target_compile_definitions(gpu_paint_region_span_transport_tests PRIVATE GPU_PAINT_TEST_BUILD_CONFIG="$<CONFIG>")
if (WIN32)
    target_link_libraries(gpu_paint_region_span_transport_tests PRIVATE Psapi)
endif()
add_test(NAME gpu_paint_region_span_transport COMMAND gpu_paint_region_span_transport_tests
    --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/region_span_transport_$<CONFIG>.json)
set_tests_properties(gpu_paint_region_span_transport PROPERTIES
    LABELS "gpu_surface_paint;fill_regression;transport_performance" TIMEOUT 120)

# Large-domain Brush batching and bounded recovery policy.
add_executable(gpu_paint_large_brush_performance_tests test_large_brush_performance.cpp)
target_link_libraries(gpu_paint_large_brush_performance_tests PRIVATE libslic3r_gui)
target_compile_definitions(gpu_paint_large_brush_performance_tests PRIVATE GPU_PAINT_TEST_BUILD_CONFIG="$<CONFIG>")
if (WIN32)
    target_link_libraries(gpu_paint_large_brush_performance_tests PRIVATE Psapi)
endif()
add_test(NAME gpu_paint_large_brush_performance COMMAND gpu_paint_large_brush_performance_tests
    --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/large_brush_performance_$<CONFIG>.json)
set_tests_properties(gpu_paint_large_brush_performance PROPERTIES
    LABELS "gpu_surface_paint;brush_performance;large_model" TIMEOUT 120)

# Production fast query: exact members/contours, cancellation and bounded ownership.
add_executable(gpu_paint_fill_click_query_tests test_fill_click_query.cpp)
target_link_libraries(gpu_paint_fill_click_query_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_fill_click_query COMMAND gpu_paint_fill_click_query_tests)
set_tests_properties(gpu_paint_fill_click_query PROPERTIES LABELS "gpu_surface_paint;fill_regression" TIMEOUT 120)

add_executable(gpu_paint_direct_page_query_tests page_hover/host/test_cpu_page_direct_query.cpp)
target_link_libraries(gpu_paint_direct_page_query_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_direct_page_query COMMAND gpu_paint_direct_page_query_tests)
set_tests_properties(gpu_paint_direct_page_query PROPERTIES LABELS "gpu_surface_paint;fill_regression" TIMEOUT 120)

# No GL context needed for immutable checkpoint ownership and remapping.
add_executable(gpu_paint_working_page_archive_tests test_working_page_archive.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Archive/WorkingPageArchive.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Authority/CanonicalPageReceipt.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Authority/CanonicalStoreValue.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Authority/SparseHierarchyStoreBridge.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.cpp)
target_include_directories(gpu_paint_working_page_archive_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_definitions(gpu_paint_working_page_archive_tests PRIVATE GPU_PAINT_ARCHIVE_TEST_HOOKS=1)
target_link_libraries(gpu_paint_working_page_archive_tests PRIVATE libslic3r glad)
if (WIN32)
    target_link_libraries(gpu_paint_working_page_archive_tests PRIVATE Bcrypt)
endif()
add_test(NAME gpu_paint_working_page_archive COMMAND gpu_paint_working_page_archive_tests)
add_test(NAME gpu_paint_fill_layout_cpu COMMAND gpu_paint_working_page_archive_tests --fill-layout-only)
set_tests_properties(gpu_paint_fill_layout_cpu PROPERTIES LABELS "gpu_surface_paint;fill_regression" TIMEOUT 60)
add_test(NAME gpu_paint_fill_commit_budget COMMAND gpu_paint_working_page_archive_tests --fill-commit-budget-only)
set_tests_properties(gpu_paint_fill_commit_budget PROPERTIES LABELS "gpu_surface_paint" TIMEOUT 300)

option(GPU_PAINT_ARCHIVE_GL_TESTS "Run hidden-context archive tests on hardware OpenGL 4.3 (Windows)" OFF)
if (WIN32 AND GPU_PAINT_ARCHIVE_GL_TESTS)
    add_executable(gpu_paint_working_page_cache_gl_tests test_working_page_cache_gl.cpp
        test_working_archive_runtime_gl.cpp)
    target_include_directories(gpu_paint_working_page_cache_gl_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
    # WorkingRuntime, PagedStoreResidency and CanonicalPageSource are production
    # dependencies supplied by libslic3r_gui; keep one GL resource implementation.
    target_link_libraries(gpu_paint_working_page_cache_gl_tests PRIVATE libslic3r_gui opengl32)
    target_compile_definitions(gpu_paint_working_page_cache_gl_tests PRIVATE GPU_PAINT_TEST_WORKING_RUNTIME)
    add_test(NAME gpu_paint_working_page_cache_gl COMMAND gpu_paint_working_page_cache_gl_tests
        ${PROJECT_SOURCE_DIR}/resources/shaders/140)
    add_test(NAME gpu_paint_adaptive_working_gl COMMAND gpu_paint_working_page_cache_gl_tests
        ${PROJECT_SOURCE_DIR}/resources/shaders/140 --adaptive-only)
    set_tests_properties(gpu_paint_adaptive_working_gl PROPERTIES
        LABELS "adaptive_regression" TIMEOUT 180)

    # Exact original cone geometry, same Sphere/radius and horizontal/vertical
    # paths, unchanged application scratch budget versus an exact larger-budget reference.
    target_compile_definitions(gpu_paint_working_page_cache_gl_tests PRIVATE
        GPU_PAINT_TEST_BUILD_CONFIG="$<CONFIG>")
    if (WIN32)
        target_link_libraries(gpu_paint_working_page_cache_gl_tests PRIVATE Psapi)
    endif()
    add_test(NAME gpu_paint_fill_layout_gl COMMAND gpu_paint_working_page_cache_gl_tests
        ${CMAKE_SOURCE_DIR}/resources/shaders/140 --fill-layout-only)
    set_tests_properties(gpu_paint_fill_layout_gl PROPERTIES
        LABELS "gpu_surface_paint;fill_regression;real_gl" RUN_SERIAL TRUE TIMEOUT 60)

    add_test(NAME gpu_paint_sealed_residency_gl COMMAND gpu_paint_working_page_cache_gl_tests
        ${CMAKE_SOURCE_DIR}/resources/shaders/140 --sealed-residency-only)
    set_tests_properties(gpu_paint_sealed_residency_gl PROPERTIES
        LABELS "gpu_surface_paint;checkpoint_regression;real_gl" RUN_SERIAL TRUE TIMEOUT 60)

    add_test(NAME gpu_paint_cow_admission_floor_gl COMMAND gpu_paint_working_page_cache_gl_tests
        ${CMAKE_SOURCE_DIR}/resources/shaders/140 --cow-admission-floor-only)
    set_tests_properties(gpu_paint_cow_admission_floor_gl PROPERTIES
        LABELS "gpu_surface_paint;checkpoint_regression;real_gl" RUN_SERIAL TRUE TIMEOUT 45)

    add_test(NAME gpu_paint_cow_root_recovery_gl COMMAND gpu_paint_working_page_cache_gl_tests
        ${CMAKE_SOURCE_DIR}/resources/shaders/140 --cow-root-recovery-only)
    set_tests_properties(gpu_paint_cow_root_recovery_gl PROPERTIES
        LABELS "gpu_surface_paint;checkpoint_regression;real_gl" RUN_SERIAL TRUE TIMEOUT 180)

    add_test(NAME gpu_paint_large_root_checkpoint_gl COMMAND gpu_paint_working_page_cache_gl_tests
        ${CMAKE_SOURCE_DIR}/resources/shaders/140 --large-root-checkpoint-only)
    set_tests_properties(gpu_paint_large_root_checkpoint_gl PROPERTIES
        LABELS "gpu_surface_paint;checkpoint_regression;real_gl" RUN_SERIAL TRUE TIMEOUT 180)

    add_test(NAME gpu_paint_cone_penup_gl COMMAND gpu_paint_working_page_cache_gl_tests
        ${PROJECT_SOURCE_DIR}/resources/shaders/140 --cone-penup-only
        --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/cone_penup_gl_$<CONFIG>.json)
    set_tests_properties(gpu_paint_cone_penup_gl PROPERTIES
        LABELS "gpu_surface_paint;penup_regression;real_gl" RUN_SERIAL TRUE TIMEOUT 600)

    # Real Brush Page -> failed optional hover -> connected RegionCells -> Undo/Redo.
    add_test(NAME gpu_paint_brush_page_connected_fill_gl COMMAND gpu_paint_working_page_cache_gl_tests
        ${PROJECT_SOURCE_DIR}/resources/shaders/140 --brush-page-fill-only
        --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/brush_page_connected_fill_gl_$<CONFIG>.json)
    set_tests_properties(gpu_paint_brush_page_connected_fill_gl PROPERTIES
        LABELS "gpu_surface_paint;fill_regression;real_gl" RUN_SERIAL TRUE TIMEOUT 120)

    add_test(NAME gpu_paint_height_triangle_gl COMMAND gpu_paint_working_page_cache_gl_tests
        ${PROJECT_SOURCE_DIR}/resources/shaders/140 --height-triangle-only
        --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/height_triangle_gl_$<CONFIG>.json)
    set_tests_properties(gpu_paint_height_triangle_gl PROPERTIES
        LABELS "gpu_surface_paint;tool_transition;real_gl" RUN_SERIAL TRUE TIMEOUT 180)

    add_test(NAME gpu_paint_height_private_scratch_gl COMMAND gpu_paint_working_page_cache_gl_tests
        ${PROJECT_SOURCE_DIR}/resources/shaders/140 --height-private-scratch-only
        --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/height_private_scratch_gl_$<CONFIG>.json)
    set_tests_properties(gpu_paint_height_private_scratch_gl PROPERTIES
        LABELS "gpu_surface_paint;height_erase;scratch_regression;real_gl" RUN_SERIAL TRUE TIMEOUT 240)

    add_test(NAME gpu_paint_clipped_fill_gl COMMAND gpu_paint_working_page_cache_gl_tests
        ${PROJECT_SOURCE_DIR}/resources/shaders/140 --clipped-fill-only
        --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/clipped_fill_gl_$<CONFIG>.json)
    set_tests_properties(gpu_paint_clipped_fill_gl PROPERTIES
        LABELS "gpu_surface_paint;clipped_fill;real_gl" RUN_SERIAL TRUE TIMEOUT 240)

    add_test(NAME gpu_paint_imported_origin_history_gl COMMAND gpu_paint_working_page_cache_gl_tests
        ${PROJECT_SOURCE_DIR}/resources/shaders/140 --imported-origin-history-only
        --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/imported_origin_history_gl_$<CONFIG>.json)
    set_tests_properties(gpu_paint_imported_origin_history_gl PROPERTIES
        LABELS "gpu_surface_paint;history_handoff;reentry;real_gl" RUN_SERIAL TRUE TIMEOUT 180)

    add_test(NAME gpu_paint_region_span_performance_gl COMMAND gpu_paint_working_page_cache_gl_tests
        ${PROJECT_SOURCE_DIR}/resources/shaders/140 --region-span-performance-only
        --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/region_span_performance_gl_$<CONFIG>.json)
    set_tests_properties(gpu_paint_region_span_performance_gl PROPERTIES
        LABELS "gpu_surface_paint;fill_regression;transport_performance;real_gl" RUN_SERIAL TRUE TIMEOUT 240)

    add_test(NAME gpu_paint_large_brush_performance_gl COMMAND gpu_paint_working_page_cache_gl_tests
        ${PROJECT_SOURCE_DIR}/resources/shaders/140 --large-brush-performance-only
        --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/large_brush_performance_gl_$<CONFIG>.json)
    set_tests_properties(gpu_paint_large_brush_performance_gl PROPERTIES
        LABELS "gpu_surface_paint;brush_performance;large_model;real_gl" RUN_SERIAL TRUE TIMEOUT 600)

    # Real renderer/publication integration with an isolated app config and no GUI loop.
    add_executable(gpu_paint_height_compact_recipe_gl_tests test_height_compact_recipe_gl.cpp)
    target_include_directories(gpu_paint_height_compact_recipe_gl_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(gpu_paint_height_compact_recipe_gl_tests PRIVATE libslic3r_gui opengl32)
    add_test(NAME gpu_paint_height_compact_recipe_gl COMMAND gpu_paint_height_compact_recipe_gl_tests
        ${PROJECT_SOURCE_DIR}/resources ${CMAKE_CURRENT_BINARY_DIR}/height_compact_recipe_app_data/$<CONFIG>)
    set_tests_properties(gpu_paint_height_compact_recipe_gl PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)
endif()

# CPU-only shared-block ownership, byte admission and Store/history regression.
add_executable(gpu_paint_compact_host_store_tests test_compact_host_store.cpp)
target_link_libraries(gpu_paint_compact_host_store_tests PRIVATE libslic3r)
add_test(NAME gpu_paint_compact_host_store COMMAND gpu_paint_compact_host_store_tests)
if (WIN32)
    target_link_libraries(gpu_paint_compact_host_store_tests PRIVATE Bcrypt)
endif()

# Pure cross-platform memory policy; no GL context or machine-dependent limits.
add_executable(gpu_paint_memory_budget_tests test_memory_budget.cpp)
target_include_directories(gpu_paint_memory_budget_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME gpu_paint_memory_budget COMMAND gpu_paint_memory_budget_tests)

# Pure worker/GUI coordination; no GL context or application startup.
add_executable(gpu_paint_background_work_tests test_background_work.cpp
    test_backup_callback.cpp
    ${PROJECT_SOURCE_DIR}/src/libslic3r/Format/bbs_3mf.cpp)
target_compile_definitions(gpu_paint_background_work_tests PRIVATE SLIC3R_BACKUP_DISPATCH_TESTING=1)
target_include_directories(gpu_paint_background_work_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src ${PROJECT_SOURCE_DIR}/src/libslic3r)
find_package(Threads REQUIRED)
target_link_libraries(gpu_paint_background_work_tests PRIVATE Threads::Threads libslic3r_gui)
add_test(NAME gpu_paint_background_work COMMAND gpu_paint_background_work_tests)
set_property(TEST gpu_paint_background_work APPEND PROPERTY LABELS backup_lifetime)

# Frozen height display qualification follows the sealed operation through drain
# and display preparation; it does not depend on a later hover tool selection.
add_executable(gpu_paint_height_frozen_display_policy_tests test_height_frozen_display_policy.cpp)
target_include_directories(gpu_paint_height_frozen_display_policy_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME gpu_paint_height_frozen_display_policy COMMAND gpu_paint_height_frozen_display_policy_tests)

# Camera changes require a fresh frame while retaining exact height geometry.
add_executable(gpu_paint_height_compact_recipe_policy_tests test_height_compact_recipe_policy.cpp)
target_include_directories(gpu_paint_height_compact_recipe_policy_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME gpu_paint_height_compact_recipe_policy COMMAND gpu_paint_height_compact_recipe_policy_tests)

# Exact parent-only batching can borrow compute residency without changing pins.
add_executable(gpu_paint_page_draw_policy_tests test_page_draw_policy.cpp)
target_include_directories(gpu_paint_page_draw_policy_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME gpu_paint_page_draw_policy COMMAND gpu_paint_page_draw_policy_tests)

# CPU-only exact chain, compact compatibility and failure-atomicity regressions.
add_executable(gpu_paint_cpu_data_chain_tests test_cpu_data_chain.cpp)
target_link_libraries(gpu_paint_cpu_data_chain_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_cpu_data_chain COMMAND gpu_paint_cpu_data_chain_tests)

add_executable(gpu_paint_fill_region_input_tests test_fill_region_input.cpp)
target_link_libraries(gpu_paint_fill_region_input_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_fill_region_input COMMAND gpu_paint_fill_region_input_tests)

# Bounded component contours, empty hits, revision isolation and owner release.
add_executable(gpu_paint_fill_contour_cache_tests test_fill_contour_cache.cpp)
target_include_directories(gpu_paint_fill_contour_cache_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gpu_paint_fill_contour_cache_tests PRIVATE libslic3r)
add_test(NAME gpu_paint_fill_contour_cache COMMAND gpu_paint_fill_contour_cache_tests)

# CPU-only raw label validation and atomic component index preparation.
add_executable(gpu_paint_fill_label_index_tests test_fill_label_index.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Operations/FillLabelIndex.cpp)
target_include_directories(gpu_paint_fill_label_index_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gpu_paint_fill_label_index_tests PRIVATE libslic3r)
if (WIN32)
    target_link_libraries(gpu_paint_fill_label_index_tests PRIVATE Bcrypt)
endif()
add_test(NAME gpu_paint_fill_label_index COMMAND gpu_paint_fill_label_index_tests)

# Exact lazy CPU selector value, editing, reset and history-swap boundaries.
add_executable(gpu_paint_deferred_selector_tests test_deferred_selector.cpp)
target_link_libraries(gpu_paint_deferred_selector_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_deferred_selector COMMAND gpu_paint_deferred_selector_tests)

# CPU-only feedback lifecycle: no GL calls, context, or shader execution.
add_executable(gpu_paint_lookup_fault_feedback_tests test_lookup_fault_feedback.cpp)
target_link_libraries(gpu_paint_lookup_fault_feedback_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_lookup_fault_feedback COMMAND gpu_paint_lookup_fault_feedback_tests)

# Complete legacy import, initial publication, target isolation and B0 history.
add_executable(gpu_paint_complete_entry_import_tests test_complete_entry_import.cpp)
target_link_libraries(gpu_paint_complete_entry_import_tests PRIVATE libslic3r_gui)
target_compile_definitions(gpu_paint_complete_entry_import_tests PRIVATE
    GPU_PAINT_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME gpu_paint_complete_entry_import COMMAND gpu_paint_complete_entry_import_tests)
add_test(NAME gpu_paint_cone_multicolor_entry
    COMMAND gpu_paint_complete_entry_import_tests --cone-multicolor-root)

# Two-phase memory admission and retained Store/Page reentry under pressure.
add_executable(gpu_paint_entry_reentry_memory_tests test_entry_reentry_memory.cpp)
target_link_libraries(gpu_paint_entry_reentry_memory_tests PRIVATE libslic3r_gui)
target_compile_definitions(gpu_paint_entry_reentry_memory_tests PRIVATE
    GPU_PAINT_TEST_BUILD_CONFIG="$<CONFIG>")
if (WIN32)
    target_link_libraries(gpu_paint_entry_reentry_memory_tests PRIVATE Psapi)
endif()
add_test(NAME gpu_paint_entry_reentry_memory COMMAND gpu_paint_entry_reentry_memory_tests
    --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/entry_reentry_memory_$<CONFIG>.json)
set_tests_properties(gpu_paint_entry_reentry_memory PROPERTIES
    LABELS "gpu_surface_paint;entry_regression" RUN_SERIAL TRUE TIMEOUT 60)

# CPU renderer compiler: cold-read delta, exact tokens and bounded display reuse.
add_executable(gpu_paint_compact_display_reuse_tests test_compact_display_reuse.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Archive/WorkingPageArchive.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.cpp)
target_include_directories(gpu_paint_compact_display_reuse_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gpu_paint_compact_display_reuse_tests PRIVATE libslic3r Threads::Threads)
if (WIN32)
    target_link_libraries(gpu_paint_compact_display_reuse_tests PRIVATE Bcrypt)
endif()
add_test(NAME gpu_paint_compact_display_reuse COMMAND gpu_paint_compact_display_reuse_tests)

# Duplicate Scene handoff admission and replacement ownership atomicity.
add_executable(gpu_paint_compact_scene_handoff_policy_tests
    test_compact_scene_handoff_policy.cpp)
target_link_libraries(gpu_paint_compact_scene_handoff_policy_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_compact_scene_handoff_policy
    COMMAND gpu_paint_compact_scene_handoff_policy_tests)

# Annotation proof lifetime and exact current-Model fallback cache qualification.
add_executable(gpu_paint_scene_annotation_verification_tests
    test_scene_annotation_verification.cpp)
target_include_directories(gpu_paint_scene_annotation_verification_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src)
add_test(NAME gpu_paint_scene_annotation_verification
    COMMAND gpu_paint_scene_annotation_verification_tests)

# Final encoded roots are tested against the independent legacy reference.
add_executable(gpu_paint_page_encoded_artifacts_tests test_page_encoded_artifacts.cpp)
target_link_libraries(gpu_paint_page_encoded_artifacts_tests PRIVATE libslic3r)
if (WIN32)
    target_link_libraries(gpu_paint_page_encoded_artifacts_tests PRIVATE Bcrypt)
endif()
add_test(NAME gpu_paint_page_encoded_artifacts COMMAND gpu_paint_page_encoded_artifacts_tests)

# Headless Page candidate publication/provenance and durable project admission.
add_executable(gpu_paint_page_final_publication_tests test_page_final_publication.cpp)
target_link_libraries(gpu_paint_page_final_publication_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_page_final_publication COMMAND gpu_paint_page_final_publication_tests)

# Post-remap authority retirement must not allocate after annotation mutation.
add_executable(gpu_paint_authority_remap_retirement_tests test_authority_remap_retirement.cpp)
target_link_libraries(gpu_paint_authority_remap_retirement_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_authority_remap_retirement COMMAND gpu_paint_authority_remap_retirement_tests)

# Physical palette append keeps native Page/selector/history without a close consumer.
add_executable(gpu_paint_filament_palette_append_tests test_filament_palette_append.cpp)
target_link_libraries(gpu_paint_filament_palette_append_tests PRIVATE libslic3r_gui)
target_compile_definitions(gpu_paint_filament_palette_append_tests PRIVATE
    GPU_PAINT_TEST_BUILD_CONFIG="$<CONFIG>")
if (WIN32)
    target_link_libraries(gpu_paint_filament_palette_append_tests PRIVATE Psapi)
endif()
add_test(NAME gpu_paint_filament_palette_append COMMAND gpu_paint_filament_palette_append_tests
    --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/filament_palette_append_$<CONFIG>.json)

# Exact active-painter admission and retirement of retained terminal Page scopes.
add_executable(gpu_paint_page_compatibility_handoff_tests
    test_page_compatibility_handoff.cpp)
target_link_libraries(gpu_paint_page_compatibility_handoff_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_page_compatibility_handoff
    COMMAND gpu_paint_page_compatibility_handoff_tests)

# Durable re-entry consumers reuse only the exact Published Page/Store barrier.
add_executable(gpu_paint_published_consumer_receipt_tests
    test_published_consumer_receipt.cpp)
target_link_libraries(gpu_paint_published_consumer_receipt_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_published_consumer_receipt
    COMMAND gpu_paint_published_consumer_receipt_tests
    --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/published_consumer_receipt_$<CONFIG>.json)

# Undo restores the exact Page publication baseline before a new branch or close.
add_executable(gpu_paint_page_history_publication_baseline_tests
    test_page_history_publication_baseline.cpp)
target_link_libraries(gpu_paint_page_history_publication_baseline_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_page_history_publication_baseline
    COMMAND gpu_paint_page_history_publication_baseline_tests)

# Page-derived Store publication, guarded Undo rebind and final-producer handoff.
add_executable(gpu_paint_page_projection_history_rebind_tests
    test_page_projection_history_rebind.cpp)
target_link_libraries(gpu_paint_page_projection_history_rebind_tests PRIVATE libslic3r_gui)
if (WIN32)
    target_link_libraries(gpu_paint_page_projection_history_rebind_tests PRIVATE Psapi)
endif()
add_test(NAME gpu_paint_page_projection_history_rebind
    COMMAND gpu_paint_page_projection_history_rebind_tests
    --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/page_projection_history_rebind_$<CONFIG>.json)

add_executable(gpu_paint_deferred_project_page_action_tests
    test_deferred_project_page_action.cpp)
target_include_directories(gpu_paint_deferred_project_page_action_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src)
add_test(NAME gpu_paint_deferred_project_page_action
    COMMAND gpu_paint_deferred_project_page_action_tests)

# Bounded archive folding, final-output reuse and exact cross-revision proofs.
add_executable(gpu_paint_page_final_artifacts_tests test_page_final_artifacts.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Archive/WorkingPageArchive.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Authority/CanonicalPageReceipt.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Authority/CanonicalStoreValue.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Authority/SparseHierarchyStoreBridge.cpp)
target_include_directories(gpu_paint_page_final_artifacts_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gpu_paint_page_final_artifacts_tests PRIVATE libslic3r Threads::Threads)
if (WIN32)
    target_link_libraries(gpu_paint_page_final_artifacts_tests PRIVATE Bcrypt)
endif()
add_test(NAME gpu_paint_page_final_artifacts COMMAND gpu_paint_page_final_artifacts_tests)

# Interleaved multi-block cold reads, exact output and both scratch/headroom limits.
add_executable(gpu_paint_page_cold_read_window_tests test_page_cold_read_window.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Archive/WorkingPageArchive.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Authority/CanonicalPageReceipt.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Authority/CanonicalStoreValue.cpp
    ../../src/slic3r/GUI/GpuSurfacePaint/Authority/SparseHierarchyStoreBridge.cpp)
target_include_directories(gpu_paint_page_cold_read_window_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gpu_paint_page_cold_read_window_tests PRIVATE libslic3r Threads::Threads)
if (WIN32)
    target_link_libraries(gpu_paint_page_cold_read_window_tests PRIVATE Bcrypt)
endif()
add_test(NAME gpu_paint_page_cold_read_window COMMAND gpu_paint_page_cold_read_window_tests)

# These integration suites reach Model/Registry runtime code in the static GUI
# library. Match the application's concrete import dependencies without starting
# wxApp or substituting test stubs for production symbols.
add_executable(gpu_paint_horizontal_camera_tests test_horizontal_camera.cpp)
target_link_libraries(gpu_paint_horizontal_camera_tests PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_horizontal_camera COMMAND gpu_paint_horizontal_camera_tests)

# Header-only policy tests use public SurfacePaint value types, which include
# the generated version header. They need the same include paths as libslic3r
# without turning pure policy checks into full-library link dependencies.
foreach(_policy_target IN ITEMS gpu_paint_memory_budget_tests
        gpu_paint_height_frozen_display_policy_tests
        gpu_paint_height_compact_recipe_policy_tests
        gpu_paint_page_draw_policy_tests
        gpu_paint_scene_annotation_verification_tests
        gpu_paint_deferred_project_page_action_tests)
    target_include_directories(${_policy_target} PRIVATE
        $<TARGET_PROPERTY:libslic3r,INTERFACE_INCLUDE_DIRECTORIES>)
endforeach()

# Full ZIP persistence and real slicer execution in a fresh child process.
add_executable(gpu_paint_application_pipeline_tests test_application_pipeline.cpp)
target_link_libraries(gpu_paint_application_pipeline_tests PRIVATE libslic3r_gui)
if(WIN32)
    target_link_libraries(gpu_paint_application_pipeline_tests PRIVATE Psapi)
endif()
add_test(NAME gpu_paint_application_pipeline COMMAND gpu_paint_application_pipeline_tests
    ${PROJECT_SOURCE_DIR}/resources
    --metrics ${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/application_pipeline_$<CONFIG>.json)
set_tests_properties(gpu_paint_application_pipeline PROPERTIES
    LABELS "gpu_surface_paint;application_pipeline;persistence;actual_slice;fresh_process"
    RUN_SERIAL TRUE TIMEOUT 300)

# Production conversion and entry/history ownership regressions, without external assets.
add_executable(gpu_paint_legacy_approx_tests legacy_approx/test_legacy_approx.cpp)
target_link_libraries(gpu_paint_legacy_approx_tests PRIVATE libslic3r)
add_test(NAME gpu_paint_legacy_approx COMMAND gpu_paint_legacy_approx_tests)
add_executable(gpu_paint_legacy_approx_asset_probe legacy_approx/test_legacy_approx_asset_probe.cpp)
target_link_libraries(gpu_paint_legacy_approx_asset_probe PRIVATE libslic3r_gui)
add_test(NAME gpu_paint_legacy_entry COMMAND gpu_paint_legacy_approx_asset_probe --entry-selftest)
set_tests_properties(gpu_paint_legacy_approx gpu_paint_legacy_entry PROPERTIES TIMEOUT 120)

# Production 3MF paint text codec; libslic3r supplies the shared NanoSVG implementation.
add_executable(gpu_paint_legacy_3mf_text_tests test_legacy_3mf_text.cpp)
target_link_libraries(gpu_paint_legacy_3mf_text_tests PRIVATE libslic3r)
add_test(NAME gpu_paint_legacy_3mf_text COMMAND gpu_paint_legacy_3mf_text_tests)

add_executable(gpu_paint_recovery_copy_tests test_recovery_copy.cpp
    ${PROJECT_SOURCE_DIR}/src/slic3r/GUI/GpuSurfacePaint/Integration/RecoveryCopy.cpp)
target_include_directories(gpu_paint_recovery_copy_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gpu_paint_recovery_copy_tests PRIVATE libslic3r)
add_test(NAME gpu_paint_recovery_copy COMMAND gpu_paint_recovery_copy_tests)

get_directory_property(_gpu_paint_registered_tests TESTS)
foreach(_gpu_paint_test IN LISTS _gpu_paint_registered_tests)
    set_tests_properties(${_gpu_paint_test} PROPERTIES ENVIRONMENT
        "CREALITY_PAINT_PROFILE_FILE=${CMAKE_CURRENT_BINARY_DIR}/regression_metrics/${_gpu_paint_test}_$<CONFIG>.profile.log")
endforeach()

# Diagnostic opt-out must win over a saved preference; opt-in must not override CPU.
set_property(TEST gpu_paint_acceleration_preference APPEND PROPERTY ENVIRONMENT "CREALITY_GPU_PAINT=1")
set_property(TEST gpu_paint_acceleration_preference_environment_off APPEND PROPERTY ENVIRONMENT "CREALITY_GPU_PAINT=0")

# The I1 builder/wire regression must execute in the existing CPU child.
set_property(TEST gpu_paint_height_range_input APPEND PROPERTY ENVIRONMENT
    "CREALITY_GPU_PAINT_I1_ACCEPTED_V2=1"
    "CREALITY_PAINT_PROFILE=1")

# Every component has an explicit backend label. Specialized labels remain.
set(_gpu_paint_real_gl_tests
    gpu_paint_adaptive_working_gl
    gpu_paint_fill_layout_gl
    gpu_paint_working_page_cache_gl gpu_paint_cone_penup_gl gpu_paint_large_root_checkpoint_gl
    gpu_paint_brush_page_connected_fill_gl gpu_paint_height_triangle_gl
    gpu_paint_height_private_scratch_gl gpu_paint_clipped_fill_gl
    gpu_paint_imported_origin_history_gl gpu_paint_region_span_performance_gl
    gpu_paint_large_brush_performance_gl gpu_paint_height_compact_recipe_gl)
foreach(_gpu_paint_test IN LISTS _gpu_paint_registered_tests)
    set_property(TEST ${_gpu_paint_test} APPEND PROPERTY LABELS gpu_surface_paint)
    if(_gpu_paint_test IN_LIST _gpu_paint_real_gl_tests)
        set_property(TEST ${_gpu_paint_test} APPEND PROPERTY LABELS real_gl)
        set_tests_properties(${_gpu_paint_test} PROPERTIES RUN_SERIAL TRUE)
    elseif(_gpu_paint_test STREQUAL "gpu_paint_compute_backend")
        set_property(TEST ${_gpu_paint_test} APPEND PROPERTY LABELS native_gpu)
    else()
        set_property(TEST ${_gpu_paint_test} APPEND PROPERTY LABELS cpu)
    endif()
endforeach()

if(WIN32)
    # Tests link the same dynamic import libraries as the application. Keep
    # their loader search path local to each CTest child process.
    set(_gpu_paint_runtime_environment
        "PATH=path_list_prepend:${PROJECT_BINARY_DIR}/src/$<CONFIG>")
    foreach(_gpu_paint_prefix IN LISTS CMAKE_PREFIX_PATH)
        list(APPEND _gpu_paint_runtime_environment
            "PATH=path_list_prepend:${_gpu_paint_prefix}/bin")
    endforeach()
    set_tests_properties(${_gpu_paint_registered_tests} PROPERTIES
        ENVIRONMENT_MODIFICATION "${_gpu_paint_runtime_environment}")
endif()

# Optional local-asset diagnostic: build with the suite, run explicitly with a 3MF path.
# It is not registered with CTest because the original 8M asset is external.
add_executable(gpu_paint_large_height_asset_probe test_large_height_asset_probe.cpp)
target_link_libraries(gpu_paint_large_height_asset_probe PRIVATE libslic3r_gui)

# Optional external-asset display/memory diagnostic. No CTest registration:
# hidden WGL + real renderer APIs, never Plater/gizmo/wx input automation.
if(WIN32 AND GPU_PAINT_ARCHIVE_GL_TESTS)
    add_executable(gpu_paint_imported_scene_display_probe test_imported_scene_display_probe.cpp)
    target_link_libraries(gpu_paint_imported_scene_display_probe PRIVATE libslic3r_gui Psapi)
endif()

# External-asset GPU conversion diagnostic (visible entry is tested separately).
if(WIN32 AND GPU_PAINT_ARCHIVE_GL_TESTS)
    add_executable(gpu_paint_legacy_approx_gpu legacy_approx/test_legacy_approx_gpu.cpp)
    target_link_libraries(gpu_paint_legacy_approx_gpu PRIVATE libslic3r_gui opengl32 Psapi)
endif()
# Original 722-face cone preparation regression (explicit read-only 3MF input).
# CPU production query/ownership coverage; does not certify GPU/GUI publication.
add_executable(gpu_paint_fill_stage1_asset_probe test_fill_stage1_asset_probe.cpp)
target_link_libraries(gpu_paint_fill_stage1_asset_probe PRIVATE libslic3r_gui)

get_directory_property(_gpu_paint_targets BUILDSYSTEM_TARGETS)
foreach(_page_integration_target IN LISTS _gpu_paint_targets)
    get_target_property(_gpu_paint_target_libraries ${_page_integration_target} LINK_LIBRARIES)
    if("libslic3r_gui" IN_LIST _gpu_paint_target_libraries)
        target_sources(${_page_integration_target} PRIVATE ../../src/CrealityrintDump.cpp)
    elseif(NOT "libslic3r" IN_LIST _gpu_paint_target_libraries)
        continue()
    endif()
    # libslic3r's RelWithDebInfo diagnostics call Tracy. As in the application,
    # compile its client once into each final executable that consumes them;
    # adding it to the static libraries would duplicate the runtime.
    set(_gpu_paint_tracy_client "${PROJECT_SOURCE_DIR}/src/tracy/public/TracyClient.cpp")
    target_sources(${_page_integration_target} PRIVATE
        $<$<CONFIG:RelWithDebInfo>:${_gpu_paint_tracy_client}>)
    set_source_files_properties(${_gpu_paint_tracy_client}
        PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
    target_link_libraries(${_page_integration_target} PRIVATE OpenSSL::Crypto)
    if (MSVC)
        target_link_libraries(${_page_integration_target} PRIVATE
            $<$<CONFIG:Debug>:${LIB_ASSIMP_DEBUG}>
            $<$<NOT:$<CONFIG:Debug>>:${LIB_ASSIMP_RELEASE}>)
    else()
        target_link_libraries(${_page_integration_target} PRIVATE ${LIB_ASSIMP})
    endif()
    if (CP_TPMS_Gradual)
        target_link_libraries(${_page_integration_target} PRIVATE ${CP_TPMS_Gradual})
    endif()
    if (WIN32)
        target_link_libraries(${_page_integration_target} PRIVATE Bcrypt)
    endif()
endforeach()

# One build entry point includes every registered executable, including future
# additions, and lets the native build system schedule independent test targets.
add_custom_target(gpu_paint_regression_tests DEPENDS ${_gpu_paint_targets})

# Test-only Page hover seam: default application behavior remains unchanged.
foreach(_hover_source
    "${CMAKE_SOURCE_DIR}/src/slic3r/GUI/GpuSurfacePaint/Rendering/MeshResources.cpp"
    "${CMAKE_SOURCE_DIR}/src/slic3r/Utils/TestHelper.cpp"
    "${CMAKE_SOURCE_DIR}/src/slic3r/GUI/Plater.cpp"
    "${CMAKE_SOURCE_DIR}/src/slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.cpp"
    "${CMAKE_SOURCE_DIR}/src/slic3r/GUI/Gizmos/GLGizmoPainterBase.cpp"
    "${CMAKE_SOURCE_DIR}/src/slic3r/GUI/GpuSurfacePaint/Integration/PainterQueue.cpp"
    "${CMAKE_SOURCE_DIR}/src/slic3r/GUI/GpuSurfacePaint/Integration/PainterHistory.cpp"
    "${CMAKE_SOURCE_DIR}/src/slic3r/GUI/GpuSurfacePaint/Integration/PainterIntegration.cpp")
    set_property(SOURCE "${_hover_source}" TARGET_DIRECTORY libslic3r_gui APPEND
        PROPERTY COMPILE_DEFINITIONS GPU_PAINT_PAGE_HOVER_TESTS=1)
    set_property(SOURCE "${_hover_source}" TARGET_DIRECTORY libslic3r_gui APPEND
        PROPERTY INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}")
endforeach()

add_executable(gpu_paint_progress_completion_tests test_progress_completion.cpp
    ${PROJECT_SOURCE_DIR}/src/slic3r/GUI/GpuSurfacePaint/Integration/ProgressWakeup.cpp)
target_include_directories(gpu_paint_progress_completion_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(gpu_paint_progress_completion_tests PRIVATE cxx_std_17)
if(WIN32)
    target_link_libraries(gpu_paint_progress_completion_tests PRIVATE user32)
else()
    target_link_libraries(gpu_paint_progress_completion_tests PRIVATE Threads::Threads)
endif()
add_test(NAME gpu_paint_progress_completion COMMAND gpu_paint_progress_completion_tests)
set_tests_properties(gpu_paint_progress_completion PROPERTIES TIMEOUT 30 LABELS "gpu_surface_paint")
