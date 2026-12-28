set(_wx_toolkit "")
set(_wx_debug_postfix "")
set(_wx_shared -DwxBUILD_SHARED=OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(_gtk_ver 2)

    if (DEP_WX_GTK3)
        set(_gtk_ver 3)
    endif ()

    set(_wx_toolkit "-DwxBUILD_TOOLKIT=gtk${_gtk_ver}")
    if (FLATPAK)
        set(_wx_debug_postfix "d")
        set(_wx_shared -DwxBUILD_SHARED=ON -DBUILD_SHARED_LIBS:BOOL=ON)
    endif ()
endif()

if (MSVC)
    set(_wx_edge "-DwxUSE_WEBVIEW_EDGE=ON")
    set(_wx_patch_command ${CMAKE_COMMAND}
        -Dwx_SOURCE_DIR=<SOURCE_DIR>
        -Dwx_PATCH_FILE=${CMAKE_CURRENT_LIST_DIR}/0001-define-compiler-tls-in-cmake-setup.patch
        -P ${CMAKE_CURRENT_LIST_DIR}/apply-compiler-tls-patch.cmake)
    unset(_wx_msgfmt CACHE)
    unset(_wx_msgmerge CACHE)
    find_program(_wx_msgfmt msgfmt.exe PATHS
        "C:/Program Files/Poedit/GettextTools/bin"
        "C:/Program Files/Git/usr/bin"
        NO_DEFAULT_PATH)
    find_program(_wx_msgmerge msgmerge.exe PATHS
        "C:/Program Files/Poedit/GettextTools/bin"
        "C:/Program Files/Git/usr/bin"
        NO_DEFAULT_PATH)
    if (_wx_msgfmt AND _wx_msgmerge)
        set(_wx_gettext_args
            -DGETTEXT_MSGFMT_EXECUTABLE:FILEPATH=${_wx_msgfmt}
            -DGETTEXT_MSGMERGE_EXECUTABLE:FILEPATH=${_wx_msgmerge})
    endif ()
else ()
    set(_wx_edge "-DwxUSE_WEBVIEW_EDGE=OFF")
    # Linux: apply the FromDIP text-scaling patch (fonts scale with GDK text
    # scaling but the toolkit pixel values do not; GitHub #440/#516/#589).
    set(_wx_patch_command ${CMAKE_COMMAND}
        -Dwx_SOURCE_DIR=<SOURCE_DIR>
        -Dwx_PATCH_FILE=${CMAKE_CURRENT_LIST_DIR}/0004-gtk-fromdip-apply-text-scaling-factor.patch
        -P ${CMAKE_CURRENT_LIST_DIR}/apply-fromdip-text-scale-patch.cmake)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND DEP_WX_GTK3)
        list(APPEND _wx_patch_command COMMAND ${CMAKE_COMMAND}
            -Dwx_SOURCE_DIR=<SOURCE_DIR>
            -Dwx_PATCH_FILE=${CMAKE_CURRENT_LIST_DIR}/0005-gtk-wayland-sync-gl-context.patch
            -P ${CMAKE_CURRENT_LIST_DIR}/apply-wayland-gl-patch.cmake)
    endif()
    set(_wx_gettext_args "")
endif ()

if(APPLE)
    set(_wx_patch_command ${CMAKE_COMMAND}
        -Dwx_SOURCE_DIR=<SOURCE_DIR>
        -Dwx_IME_PATCH_FILE=${CMAKE_CURRENT_LIST_DIR}/0002-enable-ime-for-macos-glcanvas.patch
        -Dwx_COCOA_INIT_PATCH_FILE=${CMAKE_CURRENT_LIST_DIR}/0003-macos-dont-initialize-cocoa-early-for-gui-apps.patch
        -P ${CMAKE_CURRENT_LIST_DIR}/apply-macos-ime-patch.cmake)
endif()

orcaslicer_add_cmake_project(
    wxWidgets
    GIT_REPOSITORY "https://github.com/SoftFever/Orca-deps-wxWidgets"
    GIT_TAG v3.3.2
    GIT_SHALLOW ON
    PATCH_COMMAND ${_wx_patch_command}
    DEPENDS ${PNG_PKG} ${ZLIB_PKG} ${EXPAT_PKG} ${JPEG_PKG}
    CMAKE_ARGS
        -DwxBUILD_PRECOMP=ON
        ${_wx_toolkit}
        "-DCMAKE_DEBUG_POSTFIX:STRING=${_wx_debug_postfix}"
        -DwxBUILD_DEBUG_LEVEL=0
        -DwxBUILD_SAMPLES=OFF
        ${_wx_shared}
        -DwxUSE_MEDIACTRL=ON
        -DwxUSE_DETECT_SM=OFF
        -DwxUSE_PRIVATE_FONTS=ON
        -DwxUSE_OPENGL=ON
        -DwxUSE_GLCANVAS_EGL=ON
        -DwxUSE_WEBREQUEST=ON
        -DwxUSE_WEBVIEW=ON
        ${_wx_edge}
        -DwxUSE_WEBVIEW_IE=OFF
        -DwxUSE_REGEX=builtin
        ${_wx_gettext_args}
        -DwxUSE_LIBSDL=OFF
        -DwxUSE_XTEST=OFF
        -DwxUSE_STC=OFF
        -DwxUSE_AUI=ON
        -DwxUSE_LIBPNG=sys
        -DwxUSE_ZLIB=sys
        -DwxUSE_LIBJPEG=sys
        -DwxUSE_LIBTIFF=OFF
        -DwxUSE_LIBWEBP=builtin
        -DwxUSE_EXPAT=sys
        -DwxUSE_NANOSVG=OFF
)

# wxWidgets 3.3 cmake install doesn't include private headers.
# OrcaSlicer uses some of the private headers (for accessibility support).
# Copy the private headers directory after install.
if(MSVC)
    set(_wx_inc_dest ${DESTDIR}/include/wx)
else()
    set(_wx_inc_dest ${DESTDIR}/include/wx-3.3/wx)
endif()
ExternalProject_Add_Step(dep_wxWidgets copy_private_headers
    DEPENDEES install
    COMMENT "Copying wxWidgets private headers"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        <SOURCE_DIR>/include/wx/private
        ${_wx_inc_dest}/private
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        <SOURCE_DIR>/include/wx/generic/private
        ${_wx_inc_dest}/generic/private
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        <SOURCE_DIR>/include/wx/gtk/private
        ${_wx_inc_dest}/gtk/private
)

if (MSVC)
    add_debug_dep(dep_wxWidgets)
endif ()
