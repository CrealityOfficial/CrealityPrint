#
# This CMake project downloads, configures and builds OrcaSlicer dependencies on Unix and Windows.
#
# When using this script, it's recommended to perform an out-of-source build using CMake.
#
# All the dependencies are installed in a `destdir` directory in the root of the build directory,
# in a traditional Unix-style prefix structure. The destdir can be used directly by CMake
# when building OrcaSlicer - to do this, set the CMAKE_PREFIX_PATH to ${destdir}/usr/local.
# Warning: On UNIX/Linux, you also need to set -DSLIC3R_STATIC=1 when building OrcaSlicer.
#
# For better clarity of console output, it's recommended to _not_ use a parallelized build
# for the top-level command, ie. use `make -j 1` or `ninja -j 1` to force single-threaded top-level
# build. This doesn't degrade performance as individual dependencies are built in parallel fashion
# if supported by the dependency.
#
# On Windows, architecture (64 vs 32 bits) is judged based on the compiler variant.
# To build dependencies for either 64 or 32 bit OS, use the respective compiler command line.
#
# WARNING: On UNIX platforms wxWidgets hardcode the destdir path into its `wx-conffig` utility,
# therefore, unfortunatelly, the installation cannot be copied/moved elsewhere without re-installing wxWidgets.
#

cmake_minimum_required(VERSION 3.2)
if (APPLE)
    if (NOT CMAKE_OSX_DEPLOYMENT_TARGET)
        if (CREALITYPRINT_APP_STORE)
            set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum OS X deployment version" FORCE)
        else()
            set(CMAKE_OSX_DEPLOYMENT_TARGET "11.3" CACHE STRING "Minimum OS X deployment version" FORCE)
        endif()
    endif ()
    message(STATUS "CMAKE_OSX_DEPLOYMENT_TARGET: ${CMAKE_OSX_DEPLOYMENT_TARGET}")

endif ()

project(OrcaSlicer-deps)

include(ExternalProject)
include(ProcessorCount)

ProcessorCount(NPROC)
if (NPROC EQUAL 0)
    set(NPROC 1)
endif ()

set(DESTDIR "${CMAKE_CURRENT_BINARY_DIR}/destdir" CACHE PATH "Destination directory")
set(DEP_DOWNLOAD_DIR ${CMAKE_CURRENT_BINARY_DIR}/../DL_CACHE CACHE PATH "Path for downloaded source packages.")
set(FLATPAK FALSE CACHE BOOL "Toggles various build settings for flatpak, like /usr/local in DESTDIR or not building wxwidgets")
option(DEP_BUILD_LIBHARU "Compile libharu for assembly guide PDF export" ON)
if (NOT FLATPAK)
    set(DESTDIR "${DESTDIR}/usr/local/")
endif()

get_property(_is_multi GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)

if (_is_multi)
    option(DEP_DEBUG "Build debug variants (only applicable on Windows)" OFF)
    option(ORCA_INCLUDE_DEBUG_INFO "Includes debug information in a release build (like RelWithDebInfo) in a way that works with multi-configuration generators and incompatible dependencies. DEP_DEBUG option takes priority over this." OFF)
endif ()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    option(DEP_WX_GTK3 "Build wxWidgets against GTK3" OFF)
    option(DEP_PANGO_RUNTIME "Build the private Pango runtime used by Linux GUI packaging" ON)
else() 
    if(POLICY CMP0135) # DOWNLOAD_EXTRACT_TIMESTAMP
        cmake_policy(SET CMP0135 NEW)
    endif()
endif()

set(IS_CROSS_COMPILE FALSE)

if (APPLE)
    set(CMAKE_FIND_FRAMEWORK LAST)
    set(CMAKE_FIND_APPBUNDLE LAST)
    list(FIND CMAKE_OSX_ARCHITECTURES ${CMAKE_SYSTEM_PROCESSOR} _arch_idx)
    message(STATUS "prusaslicer_add_cmake_project for Apple")
    if (CMAKE_OSX_ARCHITECTURES AND _arch_idx LESS 0)
        message(STATUS "prusaslicer_add_cmake_project for Apple crosscompiling")
        set(IS_CROSS_COMPILE TRUE)
        set(CMAKE_CXX_COMPILER_ID "Clang")
        string(REPLACE ";" "$<SEMICOLON>" CMAKE_OSX_ARCHS "${CMAKE_OSX_ARCHITECTURES}")
        set(_cmake_osx_arch -DCMAKE_OSX_ARCHITECTURES:STRING=${CMAKE_OSX_ARCHS})
        set(_cmake_args_osx_arch CMAKE_ARGS -DCMAKE_OSX_ARCHITECTURES:STRING=${CMAKE_OSX_ARCHS})
        message(STATUS "Detect Cross-compilation. Will build for target ${CMAKE_OSX_ARCHS}" )
    endif ()
endif ()


# On developer machines, it can be enabled to speed up compilation and suppress warnings coming from IGL. 
# FIXME:
# Enabling this option is not safe. IGL will compile itself with its own version of Eigen while
# Slic3r compiles with a different version which will cause runtime errors.
# option(DEP_BUILD_IGL_STATIC "Build IGL as a static library. Might cause link errors and increase binary size." OFF)

message(STATUS "OrcaSlicer deps DESTDIR: ${DESTDIR}")
message(STATUS "OrcaSlicer dowload dir for source packages: ${DEP_DOWNLOAD_DIR}")
message(STATUS "OrcaSlicer deps debug build: ${DEP_DEBUG}")

find_package(Git REQUIRED)

# The default command line for patching. Only works for newer 
set(PATCH_CMD ${GIT_EXECUTABLE} apply --verbose --ignore-space-change --whitespace=fix)

if (NOT _is_multi AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
    message(STATUS "Forcing CMAKE_BUILD_TYPE to Release as it was not specified.")
endif ()

function(orcaslicer_add_cmake_project projectname)
    cmake_parse_arguments(P_ARGS "" "INSTALL_DIR;BUILD_COMMAND;INSTALL_COMMAND" "CMAKE_ARGS" ${ARGN})

    set(_configs_line -DCMAKE_BUILD_TYPE:STRING=${CMAKE_BUILD_TYPE})
    if (_is_multi OR MSVC)
        if (ORCA_INCLUDE_DEBUG_INFO AND NOT DEP_DEBUG)
            set(_configs_line "-DCMAKE_C_FLAGS_RELEASE:STRING=${CMAKE_C_FLAGS_RELWITHDEBINFO} -DCMAKE_CXX_FLAGS_RELEASE:STRING=${CMAKE_CXX_FLAGS_RELWITHDEBINFO}")
        else ()
            set(_configs_line "")
        endif ()
    endif ()

    set(_gen "")
    set(_build_j "-j${NPROC}")
    if (MSVC)
        set(_gen CMAKE_GENERATOR "${DEP_MSVC_GEN}" CMAKE_GENERATOR_PLATFORM "${DEP_PLATFORM}")
        set(_build_j "/m")
    endif ()

if (NOT IS_CROSS_COMPILE OR NOT APPLE)
    ExternalProject_Add(
        dep_${projectname}
        EXCLUDE_FROM_ALL    ON
        INSTALL_DIR         ${DESTDIR}
        DOWNLOAD_DIR        ${DEP_DOWNLOAD_DIR}/${projectname}
        ${_gen}
        CMAKE_ARGS
            -DCMAKE_INSTALL_PREFIX:STRING=${DESTDIR}
            -DCMAKE_MODULE_PATH:STRING=${PROJECT_SOURCE_DIR}/../cmake/modules
            -DCMAKE_PREFIX_PATH:STRING=${DESTDIR}
            -DCMAKE_DEBUG_POSTFIX:STRING=d
            -DCMAKE_C_COMPILER:STRING=${CMAKE_C_COMPILER}
            -DCMAKE_CXX_COMPILER:STRING=${CMAKE_CXX_COMPILER}
            -DCMAKE_TOOLCHAIN_FILE:STRING=${CMAKE_TOOLCHAIN_FILE}
            -DBUILD_SHARED_LIBS:BOOL=OFF
            ${_cmake_osx_arch}
            "${_configs_line}"
            ${DEP_CMAKE_OPTS}
            ${P_ARGS_CMAKE_ARGS}
       ${P_ARGS_UNPARSED_ARGUMENTS}
       BUILD_COMMAND ${CMAKE_COMMAND} --build . --config Release -- ${_build_j}
       INSTALL_COMMAND ${CMAKE_COMMAND} --build . --target install --config Release
    )
elseif(FLATPAK)
    # the only reason this is here is because of the HACK at the bottom for ci
    #
    # note for future devs: shared libs may actually create a size reduction
    # but orcaslicer_deps tends to get really funny regarding linking after that (notably boost)
    # so, as much as I would like to use that, it's not happening
    ExternalProject_Add(
        dep_${projectname}
        EXCLUDE_FROM_ALL    ON
        INSTALL_DIR         ${DESTDIR}
        DOWNLOAD_DIR        ${DEP_DOWNLOAD_DIR}/${projectname}
        ${_gen}
        CMAKE_ARGS
            -DCMAKE_INSTALL_PREFIX:STRING=${DESTDIR}
            -DCMAKE_MODULE_PATH:STRING=${PROJECT_SOURCE_DIR}/../cmake/modules
            -DCMAKE_PREFIX_PATH:STRING=${DESTDIR}
            -DCMAKE_DEBUG_POSTFIX:STRING=d
            -DCMAKE_C_COMPILER:STRING=${CMAKE_C_COMPILER}
            -DCMAKE_CXX_COMPILER:STRING=${CMAKE_CXX_COMPILER}
            -DCMAKE_TOOLCHAIN_FILE:STRING=${CMAKE_TOOLCHAIN_FILE}
            -DBUILD_SHARED_LIBS:BOOL=OFF
            ${_cmake_osx_arch}
            "${_configs_line}"
            ${DEP_CMAKE_OPTS}
            ${P_ARGS_CMAKE_ARGS}
       ${P_ARGS_UNPARSED_ARGUMENTS}
       BUILD_COMMAND ${CMAKE_COMMAND} --build . --config Release -- ${_build_j}
       INSTALL_COMMAND ${CMAKE_COMMAND} --build . --target install --config Release
       # HACK: save space after each compile job, because CI
       # reasoning: cmake changes directory after this command, so just keep only the folders
       # so that it can navigate out
       COMMAND find "${CMAKE_BINARY_DIR}/dep_${projectname}-prefix/" -type f -delete
    )
else()
    ExternalProject_Add(
        dep_${projectname}
        EXCLUDE_FROM_ALL    ON
        INSTALL_DIR         ${DESTDIR}
        DOWNLOAD_DIR        ${DEP_DOWNLOAD_DIR}/${projectname}
        ${_gen}
        CMAKE_ARGS
            -DCMAKE_INSTALL_PREFIX:STRING=${DESTDIR}
            -DCMAKE_PREFIX_PATH:STRING=${DESTDIR}
            -DBUILD_SHARED_LIBS:BOOL=OFF
            ${_cmake_osx_arch}
            "${_configs_line}"
            ${DEP_CMAKE_OPTS}
            ${P_ARGS_CMAKE_ARGS}
       ${P_ARGS_UNPARSED_ARGUMENTS}
       BUILD_COMMAND ${CMAKE_COMMAND} --build . --config Release -- ${_build_j}
       INSTALL_COMMAND ${CMAKE_COMMAND} --build . --target install --config Release 
    )

endif()

endfunction(orcaslicer_add_cmake_project)


if (MSVC)
    set(_msvc_arch "${CMAKE_SYSTEM_PROCESSOR}")
    if (CMAKE_GENERATOR_PLATFORM)
        string(TOUPPER "${CMAKE_GENERATOR_PLATFORM}" _msvc_arch)
    endif ()

    if ("${_msvc_arch}" STREQUAL "ARM64")
        message(STATUS "\nDetected ARM64 compiler => building ARM64 deps bundle\n")
        set(DEPS_BITS ARM64)
        include("deps-windows.cmake")
    elseif ("${CMAKE_SIZEOF_VOID_P}" STREQUAL "8")
        message(STATUS "\nDetected 64-bit compiler => building 64-bit deps bundle\n")
        set(DEPS_BITS 64)
        include("deps-windows.cmake")
    elseif ("${CMAKE_SIZEOF_VOID_P}" STREQUAL "4")
        message(STATUS "\nDetected 32-bit compiler => building 32-bit deps bundle\n")
        set(DEPS_BITS 32)
        include("deps-windows.cmake")
    else ()
        message(FATAL_ERROR "Unable to detect architecture")
    endif ()
elseif (APPLE)
    message("OS X SDK Path: ${CMAKE_OSX_SYSROOT}")
    if (CMAKE_OSX_DEPLOYMENT_TARGET)
        set(DEP_OSX_TARGET "${CMAKE_OSX_DEPLOYMENT_TARGET}")
        message("OS X Deployment Target: ${DEP_OSX_TARGET}")
    else ()
        # Attempt to infer the SDK version from the CMAKE_OSX_SYSROOT,
        # this is done because wxWidgets need the min version explicitly set
        string(REGEX MATCH "[0-9]+[.][0-9]+[.]sdk$" DEP_OSX_TARGET "${CMAKE_OSX_SYSROOT}")
        string(REGEX MATCH "^[0-9]+[.][0-9]+" DEP_OSX_TARGET "${DEP_OSX_TARGET}")

        if (NOT DEP_OSX_TARGET)
            message(FATAL_ERROR "Could not determine OS X SDK version. Please use -DCMAKE_OSX_DEPLOYMENT_TARGET=<version>")
        endif ()

        message("OS X Deployment Target (inferred from SDK): ${DEP_OSX_TARGET}")
    endif ()

    include("deps-macos.cmake")
elseif (MINGW)
    message(STATUS "Building for MinGW...")
    include("deps-mingw.cmake")
else()
    include("deps-linux.cmake")
endif()

if(FLATPAK)
    # flatpak bundles some deps with the layer, so attempt to find them first
    # also, yes, this reduces CI by not needing to vendor certain deps
    find_package(ZLIB)
    find_package(PNG)
    #find_package(CURL)
    find_package(JPEG)
    find_package(TIFF)
    find_package(Freetype)
    find_package(OpenSSL 1.1...<3.2)
    #find_package(CURL)
endif()

set(ZLIB_PKG "")
if (NOT ZLIB_FOUND) 
    include(ZLIB/ZLIB.cmake)
    set(ZLIB_PKG dep_ZLIB)
endif ()
set(PNG_PKG "")
if (NOT PNG_FOUND) 
    include(PNG/PNG.cmake)
    set(PNG_PKG dep_PNG)
endif ()
set(EXPAT_PKG "")
# MSVC needs our static build, not an unrelated MinGW library on PATH.
if (NOT MSVC)
    find_package(EXPAT 2.7.0 QUIET)
endif ()
if (MSVC OR NOT EXPAT_FOUND)
    include(EXPAT/EXPAT.cmake)
    set(EXPAT_PKG dep_EXPAT)
endif ()
set(LIBHARU_PKG "")
if (DEP_BUILD_LIBHARU)
    include(libharu/libharu.cmake)
    set(LIBHARU_PKG dep_libharu)
endif ()

set(DEP_Boost_COMPONENTS system iostreams filesystem thread log locale regex date_time)

# Boost.Iostreams detects zstd while Boost is being configured.  Declare the
# macOS static zstd project first so a clean parallel build cannot configure
# Boost before zstd has been installed into DESTDIR.
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    include(ZSTD/ZSTD.cmake)
endif()

include(Boost/Boost.cmake)

# The order of includes respects the dependencies between libraries
include(Cereal/Cereal.cmake)
include(Qhull/Qhull.cmake)
include(GLEW/GLEW.cmake)

include(GLFW/GLFW.cmake)
include(OpenCSG/OpenCSG.cmake)

include(TBB/TBB.cmake)

include(Blosc/Blosc.cmake)
include(OpenEXR/OpenEXR.cmake)
include(OpenVDB/OpenVDB.cmake)

include(GMP/GMP.cmake)
include(MPFR/MPFR.cmake)
include(CR_TPMS/cr_tpms.cmake)
include(CR_KM_RECIPE/cr_km_recipe.cmake)

include(CR_CLOSED/CR_FILLTENSOR/cr_FillTensor.cmake)
include(CGAL/CGAL.cmake)

include(NLopt/NLopt.cmake)
include(Assimp/Assimp.cmake)
include(libnoise/libnoise.cmake)
if (APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    include(ImatiSTL/ImatiSTL.cmake)
endif()


# I *think* 1.1 is used for *just* md5 hashing?
# 3.1 has everything in the right place, but the md5 funcs used are deprecated
# a grep across the repo shows it is used for other things
# TODO: update openssl and everything that uses <openssl/md5.h> 
set(OPENSSL_PKG "")
if(NOT OPENSSL_FOUND)
    include(OpenSSL/OpenSSL.cmake)
    set(OPENSSL_PKG dep_OpenSSL)
endif()

# we don't want to load a "wrong" openssl when loading curl
# so, just don't even bother 
# ...i think this is how it works? change if wrong
set(CURL_PKG "")
if (NOT OPENSSL_FOUND OR NOT CURL_FOUND)
    include(CURL/CURL.cmake)
    set(CURL_PKG dep_CURL)
endif ()

set(JPEG_PKG "")
if (NOT JPEG_FOUND)
    include(JPEG/JPEG.cmake)
    set(JPEG_PKG dep_JPEG)
endif()

set(TIFF_PKG "")
if (NOT TIFF_FOUND)
    include(TIFF/TIFF.cmake)
    set(TIFF_PKG "dep_TIFF")
endif()

# flatpak builds wxwidgets separately 
set(WXWIDGETS_PKG "")
if (NOT FLATPAK)
    include(wxWidgets/wxWidgets.cmake)
    set(WXWIDGETS_PKG "dep_wxWidgets")
endif()

set(FREETYPE_PKG "")
if(NOT FREETYPE_FOUND)
    include(FREETYPE/FREETYPE.cmake)
    set(FREETYPE_PKG "dep_FREETYPE") 
endif()

execute_process(
    COMMAND ${GIT_EXECUTABLE} rev-parse --is-inside-work-tree
    RESULT_VARIABLE REV_PARSE_RESULT
    OUTPUT_VARIABLE REV_PARSE_OUTPUT
    OUTPUT_STRIP_TRAILING_WHITESPACE
)

# Will output "true" and have a 0 return code if within a git repo
if((REV_PARSE_RESULT EQUAL 0) AND (REV_PARSE_OUTPUT STREQUAL "true"))
    set(IN_GIT_REPO TRUE)
    # Find relative path from root to source used for adjusting patch command
    file(RELATIVE_PATH BINARY_DIR_REL  ${CMAKE_SOURCE_DIR}/.. ${CMAKE_BINARY_DIR})
endif ()


# FFmpeg upstream (OrcaSlicer) removed FFmpeg entirely; on Windows ARM64 we
# skip it because only an x64 prebuilt is available. The main project treats
# FFmpeg as optional (guarded by if(FFMPEG_FOUND)).
if(NOT (WIN32 AND "${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "ARM64"))
    include(FFmpeg/ffmpeg.cmake)
endif()
include(paho-mqtt/paho-mqtt.cmake)
include(OCCT/OCCT.cmake)
include(OpenCV/OpenCV.cmake)
include(aliyun-oss-cpp-sdk/aliyun-oss-cpp-sdk.cmake)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  include(metartc/metartc.cmake)
endif()

option(ENABLE_BREAKPAD "Enable Breakpad" ON)
if(ENABLE_BREAKPAD)
    message(STATUS "Breakpad is enabled...")
    add_definitions(-DUSE_BREAKPAD)
    include(breakpad/breakpad.cmake)
    set(_dep_list
        dep_Boost
        dep_TBB
        ${OPENSSL_PKG}
        ${CURL_PKG}
        ${WXWIDGETS_PKG}
        dep_Cereal
        dep_NLopt
        dep_OpenVDB
        dep_OpenCSG
        dep_OpenCV
        dep_CGAL
        dep_GLFW
        dep_OCCT
        ${FREETYPE_PKG}
        ${PNG_PKG}
        ${ZLIB_PKG}
        ${EXPAT_PKG}
        dep_OSS
        dep_BREAKPAD
        dep_Assimp
        dep_ImatiSTL
        dep_FFmpeg
        dep_MQTTC
        dep_MQTT
        dep_libnoise
        )
else()
    message(STATUS "Breakpad is disabled...")
    set(_dep_list
        dep_Boost
        dep_TBB
        ${OPENSSL_PKG}
        ${CURL_PKG}
        ${WXWIDGETS_PKG}
        dep_Cereal
        dep_NLopt
        dep_OpenVDB
        dep_OpenCSG
        dep_OpenCV
        dep_CGAL
        dep_GLFW
        dep_OCCT
        ${FREETYPE_PKG}
        ${PNG_PKG}
        ${ZLIB_PKG}
        ${EXPAT_PKG}
        dep_OSS
        dep_Assimp
        dep_ImatiSTL
        dep_MQTTC
        dep_MQTT
        dep_libnoise
        )
endif()

list(APPEND _dep_list ${LIBHARU_PKG})
    
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
	list(APPEND _dep_list "dep_metartc")
    if (NOT FLATPAK AND DEP_PANGO_RUNTIME)
        include(Pango/Pango.cmake)
        list(APPEND _dep_list dep_Pango)
    endif ()
endif()

if (${CMAKE_SYSTEM_PROCESSOR} MATCHES "loongarch|loongarch64")
    # TODO: Only the rules of uos/deepin under the Loongson architecture
    list(REMOVE_ITEM _dep_list dep_BREAKPAD)
endif()

# FFmpeg on Windows ARM64 is skipped (no arm64 prebuilt available; the main
# project treats FFmpeg as optional). Remove it from the deps build list.
if (WIN32 AND "${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "ARM64")
    list(REMOVE_ITEM _dep_list dep_FFmpeg)
endif()


if (MSVC)
    # Experimental
    #list(APPEND _dep_list "dep_qhull")
    if (NOT "${DEPS_BITS}" STREQUAL "ARM64")
	list(APPEND _dep_cr_tpms "dep_CR_TPMS")
	list(APPEND _dep_cr_filltensor "dep_CR_FILLTENSOR")
    elseif (EXISTS "${CMAKE_CURRENT_LIST_DIR}/CR_TPMS/cr_tpms/lib/winARM64/cr_tpms_library.lib")
	list(APPEND _dep_cr_tpms "dep_CR_TPMS")
    else()
        message(WARNING "Skipping CR_TPMS dependency for Windows ARM64: no winARM64 binary is present.")
    endif()
    list(APPEND _dep_cr_tpms "dep_CR_KM_RECIPE")
    if (NOT "${DEPS_BITS}" STREQUAL "ARM64")
	# dep_CR_FILLTENSOR already appended above
    elseif (EXISTS "${CMAKE_CURRENT_LIST_DIR}/CR_CLOSED/CR_FILLTENSOR/cr_FillTensor/lib/winARM64/cr_FillTensor_library.lib")
	list(APPEND _dep_cr_filltensor "dep_CR_FILLTENSOR")
    else()
        message(WARNING "Skipping CR_FILLTENSOR dependency for Windows ARM64: no winARM64 binary is present.")
    endif()
else()
    list(APPEND _dep_list "dep_Qhull")
    list(APPEND _dep_cr_tpms "dep_CR_TPMS")
    list(APPEND _dep_cr_filltensor "dep_CR_FILLTENSOR")
    list(APPEND _dep_cr_tpms "dep_CR_KM_RECIPE")
    # list(APPEND _dep_list "dep_x264")   #mac need build x264
    # Not working, static build has different Eigen
    #list(APPEND _dep_list "dep_libigl")
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    list(APPEND _dep_list_first "dep_zstd")
endif()
# Include LERC for UOS or LoongArch systems
include(${CMAKE_SOURCE_DIR}/../cmake/modules/CheckUos.cmake)
if(IS_UOS OR ${CMAKE_SYSTEM_PROCESSOR} MATCHES "loongarch")
    include(LERC/lerc.cmake)
    if(LERC_FOUND)
        list(APPEND _dep_list_first "dep_Lerc")
    endif()
endif()
add_custom_target(deps ALL DEPENDS ${_dep_list_first} ${_dep_list} ${_dep_cr_tpms} ${_dep_cr_filltensor}  )



# Note: I'm not using any of the LOG_xxx options in ExternalProject_Add() commands
# because they seem to generate bogus build files (possibly a bug in ExternalProject).
