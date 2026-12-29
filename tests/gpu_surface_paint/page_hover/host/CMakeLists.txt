cmake_minimum_required(VERSION 3.16)
project(page_hover_host_regression LANGUAGES CXX)
add_executable(page_hover_host_tests test_seed.cpp)
target_compile_features(page_hover_host_tests PRIVATE cxx_std_17)
target_include_directories(page_hover_host_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../../../src)
enable_testing()
add_test(NAME page_hover_host_seed COMMAND page_hover_host_tests)
add_executable(page_hover_page_seed_tests test_page_seed.cpp)
target_compile_features(page_hover_page_seed_tests PRIVATE cxx_std_17)
target_include_directories(page_hover_page_seed_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../src/glad/include)
add_test(NAME page_hover_page_seed COMMAND page_hover_page_seed_tests)
set_tests_properties(page_hover_page_seed PROPERTIES TIMEOUT 15)
add_executable(page_hover_cpu_predicate_tests test_cpu_predicate_core.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../src/libslic3r/SurfacePaint/SurfacePaintHostMemory.cpp)
target_compile_features(page_hover_cpu_predicate_tests PRIVATE cxx_std_17)
target_include_directories(page_hover_cpu_predicate_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../../../src)
add_test(NAME page_hover_cpu_predicate COMMAND page_hover_cpu_predicate_tests)
set_tests_properties(page_hover_cpu_predicate PROPERTIES TIMEOUT 15)
add_executable(page_hover_block_budget_tests test_block_budget.cpp)
target_compile_features(page_hover_block_budget_tests PRIVATE cxx_std_17)
add_test(NAME page_hover_block_budget COMMAND page_hover_block_budget_tests)
add_executable(page_hover_block_refinement_tests test_block_refinement.cpp)
target_compile_features(page_hover_block_refinement_tests PRIVATE cxx_std_17)
add_test(NAME page_hover_block_refinement COMMAND page_hover_block_refinement_tests)
set_tests_properties(page_hover_host_seed page_hover_block_budget page_hover_block_refinement PROPERTIES TIMEOUT 15)
add_executable(page_hover_block_window test_block_window.cpp)
target_compile_features(page_hover_block_window PRIVATE cxx_std_17)
add_test(NAME page_hover_block_window COMMAND page_hover_block_window)
set_tests_properties(page_hover_block_window PROPERTIES TIMEOUT 15)
add_executable(page_hover_block_diagnostics test_block_diagnostics.cpp)
target_compile_features(page_hover_block_diagnostics PRIVATE cxx_std_17)
add_test(NAME page_hover_block_diagnostics COMMAND page_hover_block_diagnostics)
set_tests_properties(page_hover_block_diagnostics PROPERTIES TIMEOUT 15)
add_executable(page_hover_component_directory test_component_directory.cpp)
target_compile_features(page_hover_component_directory PRIVATE cxx_std_17)
add_test(NAME page_hover_component_directory COMMAND page_hover_component_directory)
set_tests_properties(page_hover_component_directory PROPERTIES TIMEOUT 15)
add_executable(page_hover_cache_arena test_cache_arena.cpp)
target_compile_features(page_hover_cache_arena PRIVATE cxx_std_17)
add_test(NAME page_hover_cache_arena COMMAND page_hover_cache_arena)
set_tests_properties(page_hover_cache_arena PROPERTIES TIMEOUT 15)
add_executable(page_hover_complete_group_layout test_complete_group_layout.cpp)
target_compile_features(page_hover_complete_group_layout PRIVATE cxx_std_17)
add_test(NAME page_hover_complete_group_layout COMMAND page_hover_complete_group_layout)
set_tests_properties(page_hover_complete_group_layout PROPERTIES TIMEOUT 15)
add_executable(page_hover_owner_retirement test_owner_retirement.cpp)
target_compile_features(page_hover_owner_retirement PRIVATE cxx_std_17)
add_test(NAME page_hover_owner_retirement COMMAND page_hover_owner_retirement)
set_tests_properties(page_hover_owner_retirement PROPERTIES TIMEOUT 15)

add_executable(page_hover_query_checkpoint_tests test_page_query_checkpoint.cpp)
target_compile_features(page_hover_query_checkpoint_tests PRIVATE cxx_std_17)
target_compile_definitions(page_hover_query_checkpoint_tests PRIVATE BOOST_ALL_NO_LIB)
target_include_directories(page_hover_query_checkpoint_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../src/eigen
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../src/glad/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../dep_Release/usr/local/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../dep_Release/usr/local/include/boost-1_84
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../out/vscode-win-release/build/src/libslic3r)
add_test(NAME page_hover_query_checkpoint COMMAND page_hover_query_checkpoint_tests)
set_tests_properties(page_hover_query_checkpoint PROPERTIES TIMEOUT 15)

foreach(case IN ITEMS selection triangle region_session fill_batch fill_region gap fill_normal_diagnostics direct_query)
    add_executable(page_hover_${case}_tests test_cpu_page_${case}.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../../src/libslic3r/SurfacePaint/SurfacePaintHostMemory.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../../src/libslic3r/SurfacePaint/SurfacePaintCoverage.cpp)
    target_compile_features(page_hover_${case}_tests PRIVATE cxx_std_17)
    target_compile_definitions(page_hover_${case}_tests PRIVATE BOOST_ALL_NO_LIB)
    target_include_directories(page_hover_${case}_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../../src
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../../src/eigen
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../../src/glad/include
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../../dep_Release/usr/local/include
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../../dep_Release/usr/local/include/boost-1_84
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../../out/vscode-win-release/build/src/libslic3r)
    add_test(NAME page_hover_${case} COMMAND page_hover_${case}_tests)
    set_tests_properties(page_hover_${case} PROPERTIES TIMEOUT 15)
endforeach()

target_sources(page_hover_fill_region_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../src/slic3r/GUI/GpuSurfacePaint/Operations/RegionEdit.cpp)

# The Page hit path shares the exact rational selector with the canonical hierarchy.
set(paint_src "${CMAKE_CURRENT_SOURCE_DIR}/../../../../src/libslic3r/SurfacePaint")
add_library(page_hover_split_geometry STATIC
    "${paint_src}/SurfacePaintHierarchy.cpp"
    "${paint_src}/SurfacePaintHierarchySnapshot.cpp"
    "${paint_src}/SurfacePaintCoverage.cpp"
    "${paint_src}/SurfacePaintHostMemory.cpp")
target_compile_features(page_hover_split_geometry PUBLIC cxx_std_17)
target_compile_definitions(page_hover_split_geometry PUBLIC BOOST_ALL_NO_LIB)
target_include_directories(page_hover_split_geometry PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../src/eigen
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../dep_Release/usr/local/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../dep_Release/usr/local/include/boost-1_84
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../out/vscode-win-release/build/src/libslic3r)
foreach(case IN ITEMS page_seed cpu_predicate query_checkpoint selection triangle region_session fill_batch fill_region gap fill_normal_diagnostics direct_query)
    target_link_libraries(page_hover_${case}_tests PRIVATE page_hover_split_geometry)
endforeach()
