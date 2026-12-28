# TODO Add individual tests as executables in separate directories
# add_subirectory(<testcase>)
message("lisugui good")
set(TEST_DATA_DIR ${CMAKE_CURRENT_SOURCE_DIR}/data)
file(TO_NATIVE_PATH "${TEST_DATA_DIR}" TEST_DATA_DIR)

add_library(Catch2 INTERFACE)
list (APPEND CMAKE_MODULE_PATH ${PROJECT_SOURCE_DIR}/cmake/modules/Catch2)
target_include_directories(Catch2 INTERFACE ${CMAKE_CURRENT_LIST_DIR})
add_library(Catch2::Catch2 ALIAS Catch2)
if (APPLE)
	# OSX builds targeting OSX 10.9 do not support new std::uncought_exception()
	# see https://github.com/catchorg/Catch2/issues/1218
	target_compile_definitions(Catch2 INTERFACE -DCATCH_CONFIG_NO_CPP17_UNCAUGHT_EXCEPTIONS)
endif()
include(Catch)

set(CATCH_EXTRA_ARGS "" CACHE STRING "Extra arguments for catch2 test suites.")

add_library(test_common INTERFACE)
target_compile_definitions(test_common INTERFACE TEST_DATA_DIR=R"\(${TEST_DATA_DIR}\)" CATCH_CONFIG_FAST_COMPILE)
target_link_libraries(test_common INTERFACE Catch2::Catch2)

if (APPLE)
    target_link_libraries(test_common INTERFACE "-liconv -framework IOKit" "-framework CoreFoundation" -lc++)
endif()

set_property(GLOBAL PROPERTY USE_FOLDERS ON)
add_subdirectory(engine)
add_subdirectory(libnest2d)
add_subdirectory(libslic3r)
add_subdirectory(slic3rutils)
add_subdirectory(fff_print)
add_subdirectory(sla_print)
add_subdirectory(cpp17 EXCLUDE_FROM_ALL)    # does not have to be built all the time
add_subdirectory(example)


if (TARGET libslic3r_gui)
    add_subdirectory(gpu_surface_paint)
    add_subdirectory(sagent_mqtt)

    # Build real font atlases without a window or OpenGL context.
    add_executable(imgui_font_tests gui/imgui_font_tests.cpp)
    target_compile_features(imgui_font_tests PRIVATE cxx_std_17)
    target_include_directories(imgui_font_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(imgui_font_tests PRIVATE imgui boost_libs)
    add_test(NAME imgui_font_tests COMMAND imgui_font_tests "${PROJECT_SOURCE_DIR}/resources/fonts/")
endif()

add_subdirectory(cloud_device_mqtt)

# Toolbar layout policy has no GUI or slicing dependencies.
add_executable(topbar_layout_tests gui/topbar_layout_tests.cpp)
target_compile_features(topbar_layout_tests PRIVATE cxx_std_17)
add_test(NAME topbar_layout_tests COMMAND topbar_layout_tests)

# Exercise Beta startup defaults and manual environment switching without GUI dependencies.
add_executable(cxagent_endpoint_policy_tests
    gui/cxagent_endpoint_policy_tests.cpp
    ${PROJECT_SOURCE_DIR}/src/slic3r/GUI/CxAgentEndpointPolicy.cpp)
target_compile_features(cxagent_endpoint_policy_tests PRIVATE cxx_std_17)
add_test(NAME cxagent_endpoint_policy_tests COMMAND cxagent_endpoint_policy_tests)

add_executable(preview_layer_range_tests gui/preview_layer_range_tests.cpp)
target_compile_features(preview_layer_range_tests PRIVATE cxx_std_17)
add_test(NAME preview_layer_range_tests COMMAND preview_layer_range_tests)

# CFS invalidation filters have no GUI dependencies.
add_executable(cfs_device_changes_tests gui/cfs_device_changes_tests.cpp)
target_compile_features(cfs_device_changes_tests PRIVATE cxx_std_17)
target_include_directories(cfs_device_changes_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME cfs_device_changes_tests COMMAND cfs_device_changes_tests)

# Wipe tower gap merging has no GUI or slicing dependencies.
add_executable(wipe_tower_wall_intervals_tests libslic3r/wipe_tower_wall_intervals_tests.cpp)
target_compile_features(wipe_tower_wall_intervals_tests PRIVATE cxx_std_17)
add_test(NAME wipe_tower_wall_intervals_tests COMMAND wipe_tower_wall_intervals_tests)

# Pre-flush geometry and budget planning have no GUI or slicing dependencies.
add_executable(wipe_tower_pre_flush_tests libslic3r/wipe_tower_pre_flush_tests.cpp)
target_compile_features(wipe_tower_pre_flush_tests PRIVATE cxx_std_17)
add_test(NAME wipe_tower_pre_flush_tests COMMAND wipe_tower_pre_flush_tests)

# Windows GUI tests use the same wxWidgets configuration as the desktop app.
if (WIN32 AND SLIC3R_GUI)
    find_package(wxWidgets 3.3 CONFIG REQUIRED COMPONENTS core base aui)
    add_executable(software_wakeup_tests gui/software_wakeup_tests.cpp)
    target_compile_features(software_wakeup_tests PRIVATE cxx_std_17)
    target_link_libraries(software_wakeup_tests PRIVATE slic3r_wx_config ${wxWidgets_LIBRARIES})
    add_test(NAME software_wakeup_tests COMMAND software_wakeup_tests)

    # Hidden real-control regression for window buttons disappearing during resize.
    add_executable(topbar_wx_resize_tests gui/topbar_wx_resize_tests.cpp)
    target_compile_features(topbar_wx_resize_tests PRIVATE cxx_std_17)
    target_link_libraries(topbar_wx_resize_tests PRIVATE slic3r_wx_config ${wxWidgets_LIBRARIES})
    add_test(NAME topbar_wx_resize_tests COMMAND topbar_wx_resize_tests)

    add_executable(dialog_raster_tests gui/dialog_raster_tests.cpp)
    target_compile_features(dialog_raster_tests PRIVATE cxx_std_17)
    target_link_libraries(dialog_raster_tests PRIVATE slic3r_wx_config ${wxWidgets_LIBRARIES})
    add_test(NAME dialog_raster_tests COMMAND dialog_raster_tests)

    add_executable(dialog_scroll_tests gui/dialog_scroll_tests.cpp ../src/slic3r/GUI/Widgets/DialogScroll.cpp)
    if (MSVC)
        # Layered child windows require the same Windows compatibility declaration as the slicer.
        target_sources(dialog_scroll_tests PRIVATE "${CMAKE_BINARY_DIR}/src/CrealityPrint.manifest")
    endif()
    target_compile_features(dialog_scroll_tests PRIVATE cxx_std_17)
    target_link_libraries(dialog_scroll_tests PRIVATE slic3r_wx_config ${wxWidgets_LIBRARIES})
    add_test(NAME dialog_scroll_tests COMMAND dialog_scroll_tests)

    add_executable(parameter_window_lifetime_tests gui/parameter_window_lifetime_tests.cpp)
    target_compile_features(parameter_window_lifetime_tests PRIVATE cxx_std_17)
    target_link_libraries(parameter_window_lifetime_tests PRIVATE slic3r_wx_config ${wxWidgets_LIBRARIES})
    add_test(NAME parameter_window_lifetime_tests COMMAND parameter_window_lifetime_tests)

    add_executable(file_import_close_tests gui/file_import_close_tests.cpp)
    target_compile_features(file_import_close_tests PRIVATE cxx_std_17)
    target_link_libraries(file_import_close_tests PRIVATE slic3r_wx_config ${wxWidgets_LIBRARIES})
    # wxWidgets uses the same dynamic zlib as the GUI even in an isolated test build.
    foreach(prefix IN LISTS CMAKE_PREFIX_PATH)
        if(EXISTS "${prefix}/bin/ffmpeg/zlib1.dll")
            foreach(wx_test IN ITEMS file_import_close_tests dialog_raster_tests dialog_scroll_tests)
                add_custom_command(TARGET ${wx_test} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${prefix}/bin/ffmpeg/zlib1.dll"
                            "$<TARGET_FILE_DIR:${wx_test}>" VERBATIM)
            endforeach()
            break()
        endif()
    endforeach()
    add_test(NAME file_import_close_tests COMMAND file_import_close_tests)

    add_executable(config_relate_encoding_tests gui/config_relate_encoding_tests.cpp)
    target_compile_features(config_relate_encoding_tests PRIVATE cxx_std_17)
    target_link_libraries(config_relate_encoding_tests PRIVATE slic3r_wx_config ${wxWidgets_LIBRARIES})
    add_test(NAME config_relate_encoding_tests COMMAND config_relate_encoding_tests)

    add_executable(one_click_mix_double_wall_tests gui/one_click_mix_double_wall_tests.cpp)
    target_compile_features(one_click_mix_double_wall_tests PRIVATE cxx_std_17)
    target_link_libraries(one_click_mix_double_wall_tests PRIVATE libslic3r slic3r_wx_config ${wxWidgets_LIBRARIES} crypt32)
    add_test(NAME one_click_mix_double_wall_tests COMMAND one_click_mix_double_wall_tests)
endif()
# Dependency-free arithmetic and reservation invariants for receiver allocation.
add_executable(flush_receiver_plan_tests libslic3r/test_flush_receiver_plan.cpp
    ${PROJECT_SOURCE_DIR}/src/libslic3r/FDM/FlushReceiver/Plan.cpp)
target_include_directories(flush_receiver_plan_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(flush_receiver_plan_tests PRIVATE cxx_std_17)
add_test(NAME flush_receiver_plan COMMAND flush_receiver_plan_tests)

# Exercise message-size fallback across real asynchronous WebSocket connections.
add_executable(websocket_read_limit_tests websocket_proxy/websocket_read_limit_test.cpp)
target_compile_features(websocket_read_limit_tests PRIVATE cxx_std_17)
target_include_directories(websocket_read_limit_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_definitions(websocket_read_limit_tests PRIVATE BOOST_ALL_NO_LIB)
find_package(Threads REQUIRED)
target_link_libraries(websocket_read_limit_tests PRIVATE Boost::headers Threads::Threads)
if (WIN32)
    target_link_libraries(websocket_read_limit_tests PRIVATE ws2_32 mswsock)
endif()
add_test(NAME websocket_read_limit_tests COMMAND websocket_read_limit_tests)
set_tests_properties(websocket_read_limit_tests PROPERTIES TIMEOUT 30)

# Local AI history storage has no GUI dependency. Keep assertions active in Release.
add_executable(ai_conversation_store_tests
    gui/ai_conversation_store_tests.cpp
    ${PROJECT_SOURCE_DIR}/src/slic3r/GUI/simple/AIConversationStore.cpp)
target_compile_features(ai_conversation_store_tests PRIVATE cxx_std_17)
target_include_directories(ai_conversation_store_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(ai_conversation_store_tests PRIVATE Boost::headers Threads::Threads)
if (MSVC)
    target_compile_options(ai_conversation_store_tests PRIVATE /utf-8 /UNDEBUG)
else()
    target_compile_options(ai_conversation_store_tests PRIVATE -UNDEBUG)
endif()
add_test(NAME ai_conversation_store_tests COMMAND ai_conversation_store_tests)

# Standalone motion-simulator regressions, including invalid-time termination.
add_subdirectory(klipper_sim)
