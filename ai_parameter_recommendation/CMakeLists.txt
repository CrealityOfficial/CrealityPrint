# Independent C++ calculation. Native adapters are registered separately by
# src/slic3r/CMakeLists.txt; no chat/workflow hooks or Python runtime installed.
option(AI_PARAMETER_RECOMMENDATION_PACKAGE "Package AI parameter calculation executable, rule data and runtime dependencies" ON)
set(_recommendation_install_dir "ai_parameter_recommendation")
if(APPLE AND CMAKE_MACOSX_BUNDLE)
    set(_recommendation_install_dir "${PROCESS_NAME}.app/Contents/MacOS/ai_parameter_recommendation")
endif()
add_subdirectory(native)
if(AI_PARAMETER_RECOMMENDATION_PACKAGE)
    install(FILES SOURCE_MANIFEST.json DESTINATION "${_recommendation_install_dir}")
else()
    message(STATUS "AI parameter calculation: packaging disabled")
endif()

option(AI_PARAMETER_RECOMMENDATION_BUILD_TESTS "Build independent parameter recommendation adapter tests" OFF)
if(AI_PARAMETER_RECOMMENDATION_BUILD_TESTS)
    set(_adapter "${PROJECT_SOURCE_DIR}/src/slic3r/GUI/simple/parameterRecommendation")
    add_executable(ai_parameter_recommendation_tests tests/native_adapter.cpp
        "${_adapter}/RecommendationMeshSnapshot.cpp" "${_adapter}/RecommendationComputeClient.cpp"
        tests/native_link_support.cpp)
    find_package(assimp CONFIG REQUIRED)
    find_library(_parameter_tpms_library cr_tpms_library REQUIRED)
    target_include_directories(ai_parameter_recommendation_tests PRIVATE "${PROJECT_SOURCE_DIR}/src" "${_adapter}" ${Boost_INCLUDE_DIRS})
    target_link_libraries(ai_parameter_recommendation_tests PRIVATE libslic3r
        OpenSSL::SSL OpenSSL::Crypto assimp::assimp ${_parameter_tpms_library})
    if(WIN32)
        target_link_libraries(ai_parameter_recommendation_tests PRIVATE bcrypt)
    endif()
    target_compile_features(ai_parameter_recommendation_tests PRIVATE cxx_std_17)
endif()
