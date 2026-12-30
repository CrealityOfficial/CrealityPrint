get_filename_component(_TEST_NAME ${CMAKE_CURRENT_LIST_DIR} NAME)
add_executable(${_TEST_NAME}_tests 
	${_TEST_NAME}_tests.cpp
	test_expat.cpp
	test_3mf.cpp
	test_3mf_archive.cpp
	test_double_wall_3mf.cpp
	test_double_wall_coverage.cpp
	test_dual_wall_fallback.cpp
	test_aabbindirect.cpp
	test_arrange.cpp
	test_assembly_json.cpp
	test_assembly_sync.cpp
	test_clipper_offset.cpp
	test_clipper_utils.cpp
	test_infill_config.cpp
	test_hilbert_infill.cpp
	test_hilbert_gap_fill.cpp
	test_config.cpp
	test_conflict_checker.cpp
	test_cloud_preset_serialization.cpp
	test_color_decompose_metric.cpp
	test_creality_version.cpp
	test_elephant_foot_compensation.cpp
	test_filament_change_topology.cpp
	test_filament_colour_state.cpp
	test_filament_manager_initialization.cpp
	test_geometry.cpp
	test_multi_diameter_ownership.cpp
	test_multi_diameter_execution_order.cpp
	test_multi_diameter_bridge.cpp
	test_multi_diameter_material_recovery.cpp
	test_multi_diameter_tower.cpp
	test_multi_diameter_tree.cpp
	test_placeholder_parser.cpp
	test_gcode_processor.cpp
	test_toolpath_outside.cpp
	test_zaa_preview.cpp
	test_preset_config_cache.cpp
	test_mixed_filament.cpp
	test_preset_normalize.cpp
	test_prime_tower_options.cpp
	test_flush_option_migration.cpp

	test_wipe_tower_timing.cpp
	test_shared_wipe_tower.cpp
	test_project_variant_restore.cpp
	test_sequential_tip_clearance.cpp
	test_preset_project_reset.cpp
	test_wall_overlap.cpp
	test_live_profile_update.cpp
	test_polygon.cpp
	test_mutable_polygon.cpp
	test_mutable_priority_queue.cpp
	test_stl.cpp
	test_support_risk.cpp
	test_meshboolean.cpp
	test_marchingsquares.cpp
	test_timeutils.cpp
	test_texture_mapping_support_geometry.cpp
	test_texture_mapping_line_width_geometry.cpp
	test_texture_mapping_gcode.cpp
	test_texture_mapping_line_width_weight_field.cpp
	test_texture_mapping_target_color.cpp
	test_texture_mapping_object_binding.cpp
	test_surface_texture_target_preview.cpp
	test_imagemap_raw_filament_offset_atlas.cpp
	test_voronoi.cpp
    test_optimizers.cpp
    test_png_io.cpp
    test_indexed_triangle_set.cpp
    test_triangle_selector.cpp
    ../libnest2d/printer_parts.cpp
	)

if (TARGET OpenVDB::openvdb)
    target_sources(${_TEST_NAME}_tests PRIVATE test_hollowing.cpp)
endif()
    
target_link_libraries(${_TEST_NAME}_tests test_common libslic3r)
set_property(TARGET ${_TEST_NAME}_tests PROPERTY FOLDER "tests")

if (WIN32)
    if ("${CMAKE_BUILD_TYPE}" STREQUAL "Debug")
        crealityprint_copy_dlls(COPY_DLLS "Debug" "d" "")
    else()
        crealityprint_copy_dlls(COPY_DLLS "Release" "" "")
    endif()
endif()

# catch_discover_tests(${_TEST_NAME}_tests TEST_PREFIX "${_TEST_NAME}: ")
add_test(${_TEST_NAME}_tests ${_TEST_NAME}_tests ${CATCH_EXTRA_ARGS})

# Keep the assembly migration checks isolated from legacy tests which may not
# compile while the split Model headers are being reconciled.
add_executable(assembly_json_tests
    test_assembly_json_main.cpp
    test_assembly_json.cpp
    test_assembly_sync.cpp)
target_link_libraries(assembly_json_tests test_common libslic3r)
set_property(TARGET assembly_json_tests PROPERTY FOLDER "tests")
add_test(NAME assembly_json COMMAND assembly_json_tests)

# Small runner for ZAA material planning and opt-in external project export.
add_executable(zaa_material_motion_tests
    ../fff_print/fff_print_tests.cpp
    test_zaa_material_motion.cpp
    test_zaa_preview.cpp)
target_link_libraries(zaa_material_motion_tests test_common libslic3r)
set_property(TARGET zaa_material_motion_tests PROPERTY FOLDER "tests")
add_test(NAME zaa_material_motion COMMAND zaa_material_motion_tests)

# Focused runner: production support generation, policy compatibility and export.
add_executable(support_flush_receiver_tests
    ../fff_print/fff_print_tests.cpp
    test_flush_receiver_config.cpp
    test_prime_tower_options.cpp
    test_wipe_tower_timing.cpp
    test_shared_wipe_tower.cpp
    test_flush_option_migration.cpp
    test_preset_project_reset.cpp
    test_automatic_no_tower_packing.cpp
    test_texture_mapping_gcode.cpp
    test_texture_mapping_support_geometry.cpp
    test_flush_receiver_processor.cpp
    test_gcode_processor.cpp
    test_flush_receiver_execution.cpp
    test_flush_receiver_export_session.cpp
    test_flush_receiver_selection.cpp
    test_flush_receiver_density_policy.cpp
    test_flush_receiver_gcode_state.cpp
    test_flush_receiver_template.cpp
    test_tree_joint_density.cpp
    test_no_wipe_model_motion.cpp
    test_tree_program_protocol.cpp
    test_tree_program_geometry.cpp
    test_ordinary_support_program.cpp
    test_organic_support_program.cpp
    test_ordinary_support_planning.cpp
    test_tree_support_receiver_config.cpp
    test_tree_support_receiver_cache.cpp
    test_tree_support_foundation.cpp
    test_tree_support_protection.cpp
    test_support_flush_source.cpp
    test_flush_receiver_integration.cpp)
target_link_libraries(support_flush_receiver_tests test_common libslic3r)
set_property(TARGET support_flush_receiver_tests PROPERTY FOLDER "tests")
add_test(NAME support_flush_receiver COMMAND support_flush_receiver_tests)

# Focused regression runner for two-wall recipes and filament routing.
add_executable(double_wall_tests
    ../fff_print/fff_print_tests.cpp
    ../fff_print/test_data.cpp
    ../fff_print/test_print.cpp
    ../fff_print/test_printobject.cpp
    test_color_decompose_metric.cpp
    test_base_color_spectra_cache.cpp
    test_measured_color_recipes.cpp
    ../../src/slic3r/GUI/BaseColorSpectraCache.cpp
    test_mixed_filament.cpp
    test_wall_overlap.cpp
    test_double_wall_3mf.cpp
    test_double_wall_coverage.cpp
    test_dual_wall_fallback.cpp)
target_link_libraries(double_wall_tests test_common libslic3r)
set_property(TARGET double_wall_tests PROPERTY FOLDER "tests")
add_test(NAME measured_color_recipes COMMAND double_wall_tests "[MeasuredColorRecipes]")
add_test(NAME double_wall_3mf COMMAND double_wall_tests "[DoubleWall3MF],[DualWallFallback]")
add_test(NAME double_wall COMMAND double_wall_tests
    "[DoubleWall],[DoubleWallCoverage],[ColorDecomposeMetric],[MixedFilament],[WallOverlap],[InnerWall],[FilamentMap],[WallFilament]")
