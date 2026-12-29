if(NOT DEFINED wx_SOURCE_DIR OR NOT DEFINED wx_PATCH_FILE)
    message(FATAL_ERROR "wx_SOURCE_DIR and wx_PATCH_FILE are required")
endif()

# The dependency may already contain the patch on incremental builds.
execute_process(
    COMMAND git apply --reverse --check --ignore-space-change "${wx_PATCH_FILE}"
    WORKING_DIRECTORY "${wx_SOURCE_DIR}"
    RESULT_VARIABLE _applied
    ERROR_QUIET
)
if(_applied EQUAL 0)
    message(STATUS "wxWidgets Wayland EGL context patch already applied")
    return()
endif()

execute_process(
    COMMAND git apply --ignore-space-change "${wx_PATCH_FILE}"
    WORKING_DIRECTORY "${wx_SOURCE_DIR}"
    RESULT_VARIABLE _result
)
if(NOT _result EQUAL 0)
    message(FATAL_ERROR "Failed to apply wxWidgets Wayland EGL context patch: ${wx_PATCH_FILE}")
endif()
