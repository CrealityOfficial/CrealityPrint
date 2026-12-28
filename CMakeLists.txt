cmake_minimum_required(VERSION 3.13)

# Data compatibility epoch; independent of the application release version.
set(CREALITYPRINT_DATA_VERSION "8.0" CACHE INTERNAL "User data directory compatibility version")

option(CREALITYPRINT_APP_STORE "Build the macOS App Store variant" OFF)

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

set(DUMPTOOL_USER $ENV{DUMPTOOL_USER})
set(DUMPTOOL_PASS $ENV{DUMPTOOL_PASS})
set(DUMPTOOL_HOST $ENV{DUMPTOOL_HOST})
set(DUMPTOOL_TO $ENV{DUMPTOOL_TO})
set(SLIC3R_BUILD_ID "")
if(CX_DEBUG)
  add_definitions(-D_DEBUG1=1)
endif()
list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake/")

include(BuildPlatformDetection)
if(BUILD_OS_WIN64)
	set(BUILD_OS "win64")
elseif(BUILD_OS_WIN32)
	set(BUILD_OS "win32")
elseif(BUILD_OS_LINUX)
	set(BUILD_OS "linux")
elseif(BUILD_OS_OSX)
	set(BUILD_OS "macx")
endif()

if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  message(STATUS "No build type selected, default to Release")
  set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build type (default Release)" FORCE)
endif()

set(CXAGENT_DEBUG_API_BASE "http://127.0.0.1:8787" CACHE STRING "CxAgent API base used for Debug/RelWithDebInfo builds")
set(CXAGENT_RELEASE_API_BASE "http://cxagent.crealitycloud.cn" CACHE STRING "CxAgent API base used for Release/MinSizeRel builds")

if (NOT "$ENV{CXAGENT_DEBUG_API_BASE}" STREQUAL "")
    set(CXAGENT_DEBUG_API_BASE "$ENV{CXAGENT_DEBUG_API_BASE}" CACHE STRING "CxAgent API base used for Debug/RelWithDebInfo builds" FORCE)
endif()
if (NOT "$ENV{CXAGENT_RELEASE_API_BASE}" STREQUAL "")
    set(CXAGENT_RELEASE_API_BASE "$ENV{CXAGENT_RELEASE_API_BASE}" CACHE STRING "CxAgent API base used for Release/MinSizeRel builds" FORCE)
endif()
if (NOT "$ENV{CXAGENT_API_BASE}" STREQUAL "")
    set(CXAGENT_DEBUG_API_BASE "$ENV{CXAGENT_API_BASE}" CACHE STRING "CxAgent API base used for Debug/RelWithDebInfo builds" FORCE)
    set(CXAGENT_RELEASE_API_BASE "$ENV{CXAGENT_API_BASE}" CACHE STRING "CxAgent API base used for Release/MinSizeRel builds" FORCE)
endif()

if ("${CMAKE_BUILD_TYPE}" STREQUAL "Debug" OR "${CMAKE_BUILD_TYPE}" STREQUAL "RelWithDebInfo")
    set(CXAGENT_DEFAULT_API_BASE "${CXAGENT_DEBUG_API_BASE}")
else()
    set(CXAGENT_DEFAULT_API_BASE "${CXAGENT_RELEASE_API_BASE}")
endif()
message(STATUS "CXAGENT_DEFAULT_API_BASE for ${CMAKE_BUILD_TYPE}: ${CXAGENT_DEFAULT_API_BASE}")

option(CREALITY_MACOS_INCREMENTAL "Isolate macOS build metadata and enable reusable Clang PCHs" OFF)
option(CREALITY_WINDOWS_INCREMENTAL "Isolate Windows build metadata for incremental packaging" OFF)
include(ConfigureAllModules)
__configure_build_info_header(
	customized
)
__get_main_git_hash(MAIN_GIT_HASH)
message("mySLIC3R_APP_NAME=${SLIC3R_APP_NAME}")
#
if (NOT ${CUSTOM_TYPE} STREQUAL "")
    message(STATUS "build customized project")
else()
    include("version.inc")
endif()
#custom
__build_info_slic3r_header()

message("mySLIC3R_APP_NAME33333=${SLIC3R_APP_NAME}")
include(GNUInstallDirs)
include(CMakeDependentOption)

# CMake probes the localized /showIncludes prefix during project(). Use the
# same console encoding for that probe and the compiler launchers below.
if(WIN32 AND CREALITY_WINDOWS_INCREMENTAL)
    include(MSVCNinjaEncoding)
endif()
project(${SOLUTION_NAME})
if(APPLE AND CREALITY_MACOS_INCREMENTAL AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # Keep cached PCH files usable after a checkout changes header mtimes.
    foreach(lang C CXX)
        list(APPEND CMAKE_${lang}_COMPILE_OPTIONS_CREATE_PCH -Xclang -fno-pch-timestamp)
    endforeach()
endif()
include(MSVCNinjaEncoding)
message("CREALITYPRINT_VERSION=${CREALITYPRINT_VERSION}")
message("PROCESS_NAME=${PROCESS_NAME}")

set(SLIC3R_RESOURCES_DIR "${CMAKE_CURRENT_SOURCE_DIR}/resources")
file(TO_NATIVE_PATH "${SLIC3R_RESOURCES_DIR}" SLIC3R_RESOURCES_DIR_WIN)

if(DEFINED ENV{SLIC3R_STATIC})
        set(SLIC3R_STATIC_INITIAL $ENV{SLIC3R_STATIC})
else()
        if (MSVC OR MINGW OR APPLE)           
                set(SLIC3R_STATIC_INITIAL 1)
        else()
                set(SLIC3R_STATIC_INITIAL 0)
        endif()
endif()

option(SLIC3R_STATIC 			"Compile CrealityPrint with static libraries (Boost, TBB, glew)" ${SLIC3R_STATIC_INITIAL})
option(SLIC3R_GUI    			"Compile CrealityPrint with GUI components (OpenGL, wxWidgets)" 1)
set(CREALITYPRINT_BUNDLE_IDENTIFIER "com.creality.crealityprint" CACHE STRING "macOS application bundle identifier")
set(CREALITYPRINT_BUILD_NUMBER "${CREALITYPRINT_VERSION}" CACHE STRING "macOS CFBundleVersion for App Store uploads")
if (APPLE AND CREALITYPRINT_APP_STORE)
    add_compile_definitions(CREALITYPRINT_APP_STORE=1)
endif()
option(SLIC3R_DEV_AUE_CUSTOM_PREVIEW "Enable development-only AUE custom preview in GCodeViewer" OFF)
option(SLIC3R_FHS               "Assume CrealityPrint is to be installed in a FHS directory structure" 0)
option(SLIC3R_WX_STABLE         "Build against wxWidgets stable (3.0) as oppsed to dev (3.1) on Linux" 0)
option(SLIC3R_PROFILE 			"Compile CrealityPrint with an invasive Shiny profiler" 0)
option(SLIC3R_PCH               "Use precompiled headers" 1)
option(SLIC3R_MSVC_COMPILE_PARALLEL "Compile on Visual Studio in parallel" 1)
set(SLIC3R_MSVC_MAX_COMPILER_PROCESSES 4 CACHE STRING "Maximum MSVC compiler processes per project")
option(SLIC3R_MSVC_PDB          "Generate PDB files on MSVC in Release mode" 1)
option(SLIC3R_PERL_XS           "Compile XS Perl module and enable Perl unit and integration tests" 0)
option(SLIC3R_ASAN              "Enable ASan on Clang and GCC" 0)
option(SLIC3R_ENABLE_TIME_ANALYTICS_EXPORT "Enable exporting slicer time analytics artifacts (layer/custom/prepare/thumbnail/meta)" 0)
option(SLIC3R_ENABLE_GCODE_IMPORT_PROFILE_OVERLAY_FOR_TEST "Enable test-only online printer profile overlay when importing G-code" 0)
option(GENERATE_ORCA_HEADER "Enable generate header" 1)

# If SLIC3R_FHS is 1 -> SLIC3R_DESKTOP_INTEGRATION is always 0, othrewise variable.
CMAKE_DEPENDENT_OPTION(SLIC3R_DESKTOP_INTEGRATION "Allow perfoming desktop integration during runtime" 1 "NOT SLIC3R_FHS" 0)

set(OPENVDB_FIND_MODULE_PATH "" CACHE PATH "Path to OpenVDB installation's find modules.")

set(SLIC3R_GTK "2" CACHE STRING "GTK version to use with wxWidgets on Linux")

set(IS_CROSS_COMPILE FALSE)

if (APPLE)
    set(CMAKE_FIND_FRAMEWORK LAST)
    set(CMAKE_FIND_APPBUNDLE LAST)
    list(FIND CMAKE_OSX_ARCHITECTURES ${CMAKE_SYSTEM_PROCESSOR} _arch_idx)
    if (CMAKE_OSX_ARCHITECTURES AND _arch_idx LESS 0)
        set(IS_CROSS_COMPILE TRUE)
    endif ()
    if (CMAKE_MACOSX_BUNDLE)
        set(CMAKE_INSTALL_RPATH @executable_path/../Frameworks)
    endif()
    set(CMAKE_XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "${CREALITYPRINT_BUNDLE_IDENTIFIER}")
    if (CREALITYPRINT_APP_STORE)
        set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGN_ENTITLEMENTS "${CMAKE_SOURCE_DIR}/scripts/app_store.entitlements")
    endif()

    message(STATUS "Orca: IS_CROSS_COMPILE: ${IS_CROSS_COMPILE}")
endif ()

option(ENABLE_MODEL_PAINT_PROFILING "Enable paint profiling logs" OFF)
add_compile_definitions(
    ENABLE_MODEL_PAINT_PROFILING=$<BOOL:${ENABLE_MODEL_PAINT_PROFILING}>
)
# Proposal for C++ unit tests and sandboxes
option(SLIC3R_BUILD_SANDBOXES   "Build development sandboxes" OFF)
option(SLIC3R_BUILD_TESTS       "Build unit tests" OFF)
option(SLIC3R_BUILD_GPU_PAINT_TESTS "Build the GPU surface paint regression suite" OFF)
option(ORCA_TOOLS       "Build Orca tools" OFF)

if (IS_CROSS_COMPILE)
    message("Detected cross compilation setup. Tests and encoding checks will be forcedly disabled!")
    set(SLIC3R_PERL_XS OFF CACHE BOOL "" FORCE)
    set(SLIC3R_BUILD_TESTS OFF CACHE BOOL "" FORCE)
endif ()

# Print out the SLIC3R_* cache options
get_cmake_property(_cache_vars CACHE_VARIABLES)
list (SORT _cache_vars)
foreach (_cache_var ${_cache_vars})
    if("${_cache_var}" MATCHES "^SLIC3R_")
        message(STATUS "${_cache_var}: ${${_cache_var}}")
    endif ()
endforeach()

if (SLIC3R_GUI)
    add_definitions(-DSLIC3R_GUI)
endif ()

if(SLIC3R_DESKTOP_INTEGRATION)
    add_definitions(-DSLIC3R_DESKTOP_INTEGRATION)
endif ()

if (SLIC3R_ENABLE_TIME_ANALYTICS_EXPORT)
    add_definitions(-DSLIC3R_ENABLE_TIME_ANALYTICS_EXPORT)
endif ()

if (SLIC3R_ENABLE_GCODE_IMPORT_PROFILE_OVERLAY_FOR_TEST)
    add_definitions(-DSLIC3R_ENABLE_GCODE_IMPORT_PROFILE_OVERLAY_FOR_TEST)
endif ()

if (MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL Clang)
    set(IS_CLANG_CL TRUE)

    # clang-cl can interpret SYSTEM header paths if -imsvc is used
    set(CMAKE_INCLUDE_SYSTEM_FLAG_CXX "-imsvc")

    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall \
        -Wno-old-style-cast -Wno-reserved-id-macro -Wno-c++98-compat-pedantic")
else ()
    set(IS_CLANG_CL FALSE)
endif ()

if (MSVC)
    set(SLIC3R_MSVC_COMPILE_JOBS "${SLIC3R_MSVC_MAX_COMPILER_PROCESSES}" CACHE STRING "Maximum MSVC compiler processes per project")
    if (SLIC3R_MSVC_COMPILE_PARALLEL AND NOT IS_CLANG_CL)
        if (NOT SLIC3R_MSVC_COMPILE_JOBS MATCHES "^[1-9][0-9]*$" OR
            SLIC3R_MSVC_COMPILE_JOBS GREATER 65536)
            message(FATAL_ERROR "SLIC3R_MSVC_COMPILE_JOBS must be an integer from 1 to 65536")
        endif ()
        # Unbounded /MP multiplies the IDE's parallel project count by every CPU.
        # Set a project default that also applies in Visual Studio, while allowing
        # an explicit MSBuild /p:CL_MPCount or toolchain setting to override it.
        if (CMAKE_GENERATOR MATCHES "^Visual Studio ")
            if (NOT CMAKE_VS_GLOBALS MATCHES "(^|;)CL_MPCount=")
                list(APPEND CMAKE_VS_GLOBALS "CL_MPCount=${SLIC3R_MSVC_COMPILE_JOBS}")
            endif ()
            add_compile_options(/MP /FS)
        else ()
            add_compile_options(/MP${SLIC3R_MSVC_COMPILE_JOBS} /FS)
        endif ()
    endif ()
    # /bigobj (Increase Number of Sections in .Obj file)
    # error C3859: virtual memory range for PCH exceeded; please recompile with a command line option of '-Zm90' or greater
    # Generate symbols at every build target, even for the release.
    # ccache cannot cache MSVC compilations using /Zi or /ZI. /Z7 keeps the
    # debug information in the object file and is cacheable.
    set(_msvc_debug_info_option /Zi)
    if (CMAKE_C_COMPILER_LAUNCHER MATCHES "ccache" OR
        CMAKE_CXX_COMPILER_LAUNCHER MATCHES "ccache")
        set(_msvc_debug_info_option /Z7)
    endif ()
    add_compile_options(-bigobj -Zm520 ${_msvc_debug_info_option})
    # Disable STL4007: Many result_type typedefs and all argument_type, first_argument_type, and second_argument_type typedefs are deprecated in C++17.
    #FIXME Remove this line after eigen library adapts to the new C++17 adaptor rules.
    add_compile_options(-D_SILENCE_CXX17_ADAPTOR_TYPEDEFS_DEPRECATION_WARNING)
    # Disable warnings on conversion from unsigned to signed (possible loss of data)
    # C4244: 'conversion' conversion from 'type1' to 'type2', possible loss of data. An integer type is converted to a smaller integer type.
    # C4267: The compiler detected a conversion from size_t to a smaller type.
    add_compile_options(/wd4244 /wd4267)
endif ()

if (${CMAKE_CXX_COMPILER_ID} STREQUAL "AppleClang" AND ${CMAKE_CXX_COMPILER_VERSION} VERSION_GREATER 15)
    add_compile_definitions(BOOST_NO_CXX98_FUNCTION_BASE _HAS_AUTO_PTR_ETC=0)
endif()

if (MINGW)
    add_compile_options(-Wa,-mbig-obj)
endif ()

if (NOT MSVC)
    # ARMs (Raspberry PI) use an unsigned char by default. Let's make it consistent for CrealityPrint on all platforms.
    add_compile_options(-fsigned-char)
endif ()

# Display and check CMAKE_PREFIX_PATH
message(STATUS "SLIC3R_STATIC: ${SLIC3R_STATIC}")
if (NOT "${CMAKE_PREFIX_PATH}" STREQUAL "")
    message(STATUS "CMAKE_PREFIX_PATH: ${CMAKE_PREFIX_PATH} (from cache or command line)")
    set(PREFIX_PATH_CHECK ${CMAKE_PREFIX_PATH})
elseif (NOT "$ENV{CMAKE_PREFIX_PATH}" STREQUAL "")
    message(STATUS "CMAKE_PREFIX_PATH: $ENV{CMAKE_PREFIX_PATH} (from environment)")
    set(PREFIX_PATH_CHECK $ENV{CMAKE_PREFIX_PATH})
else ()
    message(STATUS "CMAKE_PREFIX_PATH: (default)")
endif ()

foreach (DIR ${PREFIX_PATH_CHECK})
    if (NOT EXISTS "${DIR}")
        message(WARNING "CMAKE_PREFIX_PATH element doesn't exist: ${DIR}")
    endif ()
endforeach ()

# Add our own cmake module path.
list(APPEND CMAKE_MODULE_PATH ${PROJECT_SOURCE_DIR}/cmake/modules/)
message(STATUS "PROJECT_SOURCE_DIR: ${PROJECT_SOURCE_DIR}")
message(STATUS "CMAKE_MODULE_PATH: ${CMAKE_MODULE_PATH}")

enable_testing ()

# Enable C++17 language standard.
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT WIN32)
    # Add DEBUG flags to debug builds.
    add_compile_options("$<$<CONFIG:DEBUG>:-DDEBUG>")
endif()

# To be able to link libslic3r with the Perl XS module.
# Once we get rid of Perl and libslic3r is linked statically, we can get rid of -fPIC
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# WIN10SDK_PATH is used to point CMake to the WIN10 SDK installation directory.
# We pick it from environment if it is not defined in another way
if(WIN32)
    if(NOT DEFINED WIN10SDK_PATH)
        if(DEFINED ENV{WIN10SDK_PATH})
                set(WIN10SDK_PATH "$ENV{WIN10SDK_PATH}")
                message(STATUS "WIN10SDK_PATH: ${WIN10SDK_INCLUDE_PATH}")
        endif()
    endif()
    if(DEFINED WIN10SDK_PATH)
        #BBS: modify win10sdk_path
        if (EXISTS "${WIN10SDK_PATH}/winrt/windows.graphics.printing3d.h")
            set(WIN10SDK_INCLUDE_PATH "${WIN10SDK_PATH}")
        else()
            message("WIN10SDK_PATH is invalid: ${WIN10SDK_PATH}")
            message("${WIN10SDK_PATH}/winrt/windows.graphics.printing3d.h was not found")
            message("STL fixing by the Netfabb service will not be compiled")
            unset(WIN10SDK_PATH)
        endif()
    else()
        # Try to use the default Windows 10 SDK path.
        set(WIN10SDK_INCLUDE_PATH "$ENV{WindowsSdkDir}/Include/$ENV{WindowsSDKVersion}")
        message(STATUS "default WIN10SDK_INCLUDE_PATH: ${WIN10SDK_INCLUDE_PATH}")
        if (NOT EXISTS "${WIN10SDK_INCLUDE_PATH}/winrt/windows.graphics.printing3d.h")
            message("${WIN10SDK_INCLUDE_PATH}/winrt/windows.graphics.printing3d.h was not found")
            message("STL fixing by the Netfabb service will not be compiled")
            unset(WIN10SDK_INCLUDE_PATH)
        endif()
    endif()
    if(WIN10SDK_INCLUDE_PATH)
        message("Building with Win10 Netfabb STL fixing service support")
        add_definitions(-DHAS_WIN10SDK)
        include_directories("${WIN10SDK_INCLUDE_PATH}")
    else()
        #try find
        # 查找Windows SDK
        find_package(WindowsSDK 10.0 REQUIRED)
        if(WINDOWSSDK_FOUND)
            message(STATUS "WINDOWSSDK_LATEST_DIR ${WINDOWSSDK_LATEST_DIR} ")
            message(STATUS "WINDOWSSDK_LATEST_NAME ${WINDOWSSDK_LATEST_NAME} ")
            #message(STATUS "WINDOWSSDK_PREFERRED_NAME ${WINDOWSSDK_PREFERRED_NAME} ")
            #message(STATUS "WINDOWSSDK_FOUND_PREFERENCE ${WINDOWSSDK_FOUND_PREFERENCE} ")
            #message(STATUS "WINDOWSSDK_PREFERRED_DIR ${WINDOWSSDK_PREFERRED_DIR} ")
            #
            #message(STATUS "WINDOWSSDK_DIRS ${WINDOWSSDK_DIRS} ")
            #message(STATUS "WINDOWSSDK_PREFERRED_FIRST_DIRS ${WINDOWSSDK_PREFERRED_FIRST_DIRS} ")
            
            get_latest_windowssdk(${WINDOWSSDK_LATEST_DIR} FIND_WINSDK_INC)
            message(STATUS "FIND_WINSDK_INC ${FIND_WINSDK_INC} ")
            
            if(EXISTS "${FIND_WINSDK_INC}/winrt/windows.graphics.printing3d.h")
                message("Building with Win10 Netfabb STL fixing service support")
                add_definitions(-DHAS_WIN10SDK)
                include_directories("${FIND_WINSDK_INC}")
            else()
                message("Building without Win10 Netfabb STL fixing service support")
            endif()
        else()
            message("Building without Win10 Netfabb STL fixing service support")
        endif()
    endif()
endif()

option(SLIC3R_ENABLE_IMATISTL "Enable ImatiSTL mesh repair backend on Linux/macOS" ON)

set(HAS_IMATISTL FALSE)
unset(IMATISTL_INCLUDE_DIR)
unset(IMATISTL_LIBRARY)
unset(IMATISTL_DEP_LIBRARIES)

if (SLIC3R_ENABLE_IMATISTL AND (APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    find_path(IMATISTL_INCLUDE_DIR
        NAMES imatistl.h ImatiSTL/imatistl.h
        PATH_SUFFIXES include include/ImatiSTL)
    find_library(IMATISTL_LIBRARY
        NAMES ImatiSTL imatiSTL imatistl
        PATH_SUFFIXES lib)
    find_library(IMATISTL_GMP_LIBRARY
        NAMES gmp libgmp
        PATH_SUFFIXES lib)
    find_library(IMATISTL_MPFR_LIBRARY
        NAMES mpfr libmpfr
        PATH_SUFFIXES lib)

    if (IMATISTL_INCLUDE_DIR)
        get_filename_component(_imatistl_include_leaf "${IMATISTL_INCLUDE_DIR}" NAME)
        if (_imatistl_include_leaf STREQUAL "ImatiSTL")
            get_filename_component(IMATISTL_INCLUDE_DIR "${IMATISTL_INCLUDE_DIR}" DIRECTORY)
        endif()
    endif()

    if (IMATISTL_INCLUDE_DIR AND IMATISTL_LIBRARY)
        set(HAS_IMATISTL TRUE)
        if (IMATISTL_MPFR_LIBRARY)
            list(APPEND IMATISTL_DEP_LIBRARIES ${IMATISTL_MPFR_LIBRARY})
        endif()
        if (IMATISTL_GMP_LIBRARY)
            list(APPEND IMATISTL_DEP_LIBRARIES ${IMATISTL_GMP_LIBRARY})
        endif()
        message("Building with ImatiSTL mesh repair support (deps/system library)")
    else()
        message("Building without ImatiSTL mesh repair support")
    endif()
endif()

if (HAS_IMATISTL)
    add_definitions(-DHAS_IMATISTL)
endif()

if (APPLE)
    message("OS X SDK Path: ${CMAKE_OSX_SYSROOT}")
    if (CMAKE_OSX_DEPLOYMENT_TARGET)
        message("OS X Deployment Target: ${CMAKE_OSX_DEPLOYMENT_TARGET}")
    else ()
        message("OS X Deployment Target: (default)")
    endif ()
endif ()

if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(PkgConfig REQUIRED)

    if (CMAKE_VERSION VERSION_LESS "3.1")
        # Workaround for an old CMake, which does not understand CMAKE_CXX_STANDARD.
        set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -std=c++11")
    endif()

    # Boost on Raspberry-Pi does not link to pthreads.
    set(THREADS_PREFER_PTHREAD_FLAG ON)
    find_package(Threads REQUIRED)

    find_package(DBus REQUIRED)
    include_directories(${DBUS_INCLUDE_DIRS})
endif()

if (CMAKE_COMPILER_IS_GNUCC OR CMAKE_COMPILER_IS_GNUXX)
    # Adding -fext-numeric-literals to enable GCC extensions on definitions of quad float literals, which are required by Boost.
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fext-numeric-literals" )
endif()

if (NOT MSVC AND ("${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU" OR "${CMAKE_CXX_COMPILER_ID}" MATCHES "Clang"))
    if (NOT MINGW)
        set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall" )
    endif ()
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-reorder" )

    # On GCC and Clang, no return from a non-void function is a warning only. Here, we make it an error.
    add_compile_options(-Werror=return-type)

    # removes LOTS of extraneous Eigen warnings (GCC only supports it since 6.1)
    # https://eigen.tuxfamily.org/bz/show_bug.cgi?id=1221
    if("${CMAKE_CXX_COMPILER_ID}" MATCHES "Clang" OR CMAKE_CXX_COMPILER_VERSION VERSION_GREATER 6.0)
        add_compile_options(-Wno-ignored-attributes) # Tamas: Eigen include dirs are marked as SYSTEM
    endif()

    # Clang reports legacy OpenGL calls as deprecated. Turn off the warning for now
    # to reduce the clutter, we know about this one. It should be reenabled after
    # we finally get rid of the deprecated code.
    if("${CMAKE_CXX_COMPILER_ID}" MATCHES "Clang")
        add_compile_options(-Wno-deprecated-declarations)
        if ("${CMAKE_BUILD_TYPE}" STREQUAL "Debug")
            add_compile_options(-glldb)
        endif()
    endif()

    if (${CMAKE_CXX_COMPILER_ID} STREQUAL "AppleClang" AND ${CMAKE_CXX_COMPILER_VERSION} VERSION_GREATER 15)
        add_compile_options(-Wno-error=enum-constexpr-conversion)
    endif()

    #GCC generates loads of -Wunknown-pragmas when compiling igl. The fix is not easy due to a bug in gcc, see
    # https://gcc.gnu.org/bugzilla/show_bug.cgi?id=66943 or
    # https://gcc.gnu.org/bugzilla/show_bug.cgi?id=53431
    # We will turn the warning of for GCC for now:
    if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU")
        # GCC generates loads of -Wunknown-pragmas when compiling igl. The fix is not easy due to a bug in gcc, see
        # https://gcc.gnu.org/bugzilla/show_bug.cgi?id=66943 or
        # https://gcc.gnu.org/bugzilla/show_bug.cgi?id=53431
        # We will turn the warning of for GCC for now:
        add_compile_options(-Wno-unknown-pragmas)
    endif()

    # Bit of a hack for flatpak building: compress the debug info with zstd to save space in CI 
    if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER 13.0)
        add_compile_options(-gz=zstd)
    endif()

endif()

if (SLIC3R_ASAN)
    # ASAN should be available on MSVC starting with Visual Studio 2019 16.9
    # https://devblogs.microsoft.com/cppblog/address-sanitizer-for-msvc-now-generally-available/
    add_compile_options(-fsanitize=address)

    if (NOT MSVC)
        add_compile_options(-fno-omit-frame-pointer)
        set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=address")
        set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -fsanitize=address")
        set(CMAKE_MODULE_LINKER_FLAGS "${CMAKE_MODULE_LINKER_FLAGS} -fsanitize=address")
    endif ()

    if ("${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU")
        set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -lasan")
    endif ()
endif ()

if (APPLE)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Werror=partial-availability -Werror=unguarded-availability -Werror=unguarded-availability-new")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Werror=partial-availability -Werror=unguarded-availability -Werror=unguarded-availability-new")
	    
    # Add debug information for Release builds to generate dSYM files
	# 同时确保 C 和 C++ 都有完整的调试信息
	set(CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE} -g -fno-omit-frame-pointer")
	set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} -g -fno-omit-frame-pointer")

	# 链接器也要保留调试信息
	set(CMAKE_EXE_LINKER_FLAGS_RELEASE "${CMAKE_EXE_LINKER_FLAGS_RELEASE} -g")

	# Clang 特定优化
	if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
		set(CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE} -fstandalone-debug")
		set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} -fstandalone-debug")
	endif()
endif ()

if(MSVC)
# 添加编译选项，忽略警告 C4305 （格式转换截断）
add_compile_options(/wd4305)
endif()

# Where all the bundled libraries reside?
set(LIBDIR ${CMAKE_CURRENT_SOURCE_DIR}/src)
set(LIBDIR_BIN ${CMAKE_CURRENT_BINARY_DIR}/src)
message(STATUS "LIBDIR: ${LIBDIR}")
message(STATUS "LIBDIR_BIN: ${LIBDIR_BIN}")

# For the bundled boost libraries (boost::nowide)
include_directories(${LIBDIR})
# For generated header files
include_directories(${LIBDIR_BIN}/platform)
# For ligigl
include_directories(${LIBDIR}/libigl)

if(WIN32)
    add_definitions(-D_USE_MATH_DEFINES -D_WIN32 -D_CRT_SECURE_NO_WARNINGS -D_SCL_SECURE_NO_WARNINGS)
    if(MSVC)
        # BOOST_ALL_NO_LIB: Avoid the automatic linking of Boost libraries on Windows. Rather rely on explicit linking.
        add_definitions(-DBOOST_ALL_NO_LIB -DBOOST_USE_WINAPI_VERSION=0x602 -DBOOST_SYSTEM_USE_UTF8 )
        # Force the source code encoding to UTF-8. See CrealityPrint GH pull request #5583
        add_compile_options("$<$<C_COMPILER_ID:MSVC>:/utf-8>")
        add_compile_options("$<$<CXX_COMPILER_ID:MSVC>:/utf-8>")
    endif(MSVC)
endif(WIN32)

add_definitions(-DwxUSE_UNICODE -D_UNICODE -DUNICODE -DWXINTL_NO_GETTEXT_MACRO)

# Disable unsafe implicit wxString to const char* / std::string and vice versa. This implicit conversion breaks the UTF-8 encoding quite often.
add_definitions(-DwxNO_UNSAFE_WXSTRING_CONV)

if (SLIC3R_PROFILE)
    message("CrealityPrint will be built with a Shiny invasive profiler")
    add_definitions(-DSLIC3R_PROFILE)
endif ()

# Find and configure boost
if(SLIC3R_STATIC)
    # Use static boost libraries.
    MESSAGE(STATUS "Using static boost libraries")
    set(Boost_USE_STATIC_LIBS ON)
    # Use boost libraries linked statically to the C++ runtime.
    # set(Boost_USE_STATIC_RUNTIME ON)
endif()
#set(Boost_DEBUG ON)
# set(Boost_COMPILER "-mgw81")
# boost::process was introduced first in version 1.64.0,
# boost::beast::detail::base64 was introduced first in version 1.66.0

# if(APPLE)
#     set(ZSTD_USE_STATIC_LIBS ON)  # 强制使用静态库
#     find_package(zstd REQUIRED CONFIG)
#     # add_library(zstd::libzstd_shared INTERFACE IMPORTED)
# endif()
find_package(Boost 1.66 REQUIRED COMPONENTS system filesystem thread log locale regex chrono atomic date_time iostreams program_options)

add_library(boost_libs INTERFACE)
add_library(boost_headeronly INTERFACE)

if (APPLE)
    # BOOST_ASIO_DISABLE_KQUEUE : prevents a Boost ASIO bug on OS X: https://svn.boost.org/trac/boost/ticket/5339
    target_compile_definitions(boost_headeronly INTERFACE BOOST_ASIO_DISABLE_KQUEUE)
endif()

if(NOT SLIC3R_STATIC)
    target_compile_definitions(boost_headeronly INTERFACE BOOST_LOG_DYN_LINK)
endif()

function(slic3r_remap_configs targets from_Cfg to_Cfg)
    if(MSVC)
        string(TOUPPER ${from_Cfg} from_CFG)
    
        foreach(tgt ${targets})
            if(TARGET ${tgt})
                set_target_properties(${tgt} PROPERTIES MAP_IMPORTED_CONFIG_${from_CFG} ${to_Cfg})
            endif()
        endforeach()
    endif()
endfunction()

target_include_directories(boost_headeronly INTERFACE ${Boost_INCLUDE_DIRS})
target_link_libraries(boost_libs INTERFACE boost_headeronly ${Boost_LIBRARIES})

# Find and configure intel-tbb
if(SLIC3R_STATIC)
    set(TBB_STATIC 1)
endif()
set(TBB_DEBUG 1)
set(CMAKE_MAP_IMPORTED_CONFIG_RELWITHDEBINFO RelWithDebInfo Release "")
find_package(TBB REQUIRED)

add_library(tbb_libs INTERFACE)
target_link_libraries(tbb_libs INTERFACE TBB::tbb TBB::tbbmalloc)

if (APPLE)
    find_package(zstd REQUIRED CONFIG)
endif()

# include_directories(${TBB_INCLUDE_DIRS})
# add_definitions(${TBB_DEFINITIONS})
# if(MSVC)
#     # Suppress implicit linking of the TBB libraries by the Visual Studio compiler.
#     add_definitions(-D__TBB_NO_IMPLICIT_LINKAGE)
# endif()
# The Intel TBB library will use the std::exception_ptr feature of C++11.
# add_definitions(-DTBB_USE_CAPTURED_EXCEPTION=0)

find_package(OpenSSL REQUIRED)
find_package(CURL REQUIRED)


add_library(libcurl INTERFACE)
target_link_libraries(libcurl INTERFACE CURL::libcurl)

find_package(ZLIB REQUIRED)
target_link_libraries(libcurl INTERFACE ZLIB::ZLIB)

# Fixing curl's cmake config script bugs
if (NOT WIN32)
    # Required by libcurl
    #find_package(ZLIB REQUIRED)
    #target_link_libraries(libcurl INTERFACE ZLIB::ZLIB)
    #find_package(Libssh2 REQUIRED)
    #target_link_libraries(libcurl INTERFACE Libssh2::libssh2)
else()
    target_link_libraries(libcurl INTERFACE crypt32)
endif()

if (SLIC3R_STATIC AND NOT SLIC3R_STATIC_EXCLUDE_CURL)
    if (NOT APPLE)
        # libcurl is always linked dynamically to the system libcurl on OSX.
        # On other systems, libcurl is linked statically if SLIC3R_STATIC is set.
        target_compile_definitions(libcurl INTERFACE CURL_STATICLIB)
    endif()
    if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # As of now, our build system produces a statically linked libcurl,
        # which links the OpenSSL library dynamically.
        find_package(OpenSSL REQUIRED)
        message("OpenSSL include dir: ${OPENSSL_INCLUDE_DIR}")
        message("OpenSSL libraries: ${OPENSSL_LIBRARIES}")
        target_include_directories(libcurl INTERFACE ${OPENSSL_INCLUDE_DIR})
        target_link_libraries(libcurl INTERFACE ${OPENSSL_LIBRARIES})
    endif()
endif()

## OPTIONAL packages

# Find eigen3 or use bundled version
if (NOT SLIC3R_STATIC)
    find_package(Eigen3 3.3)
endif ()
if (NOT EIGEN3_FOUND)
    set(EIGEN3_FOUND 1)
    set(EIGEN3_INCLUDE_DIR ${LIBDIR}/eigen/)
endif ()
include_directories(BEFORE SYSTEM ${EIGEN3_INCLUDE_DIR})

# Expat 2.7.0 fixes CVE-2024-8176 in XML entity processing.
find_package(EXPAT 2.7.0 REQUIRED)

find_package(PNG REQUIRED)

set(OpenGL_GL_PREFERENCE "LEGACY")
find_package(OpenGL REQUIRED)

set(GLEW_ROOT "${CMAKE_PREFIX_PATH}")
message("GLEW_ROOT: ${GLEW_ROOT}")
# Find glew or use bundled version
if (SLIC3R_STATIC AND NOT SLIC3R_STATIC_EXCLUDE_GLEW)
    set(GLEW_USE_STATIC_LIBS ON)
    set(GLEW_VERBOSE ON)
endif()

find_package(GLEW REQUIRED)

find_package(glfw3 REQUIRED)

# Find the Cereal serialization library
find_package(cereal REQUIRED)
if (NOT TARGET cereal::cereal)
    set_target_properties(cereal PROPERTIES IMPORTED_GLOBAL TRUE)
    add_library(cereal::cereal ALIAS cereal)
else ()
    set_target_properties(cereal::cereal PROPERTIES IMPORTED_GLOBAL TRUE)
endif ()

# l10n
set(L10N_DIR "${SLIC3R_RESOURCES_DIR}/i18n")
set(BBL_L18N_DIR "${CMAKE_CURRENT_SOURCE_DIR}/localization/i18n")
add_custom_target(gettext_make_pot
    COMMAND xgettext --keyword=L --keyword=_L --keyword=_u8L --keyword=L_CONTEXT:1,2c --keyword=_L_PLURAL:1,2 --add-comments=TRN --from-code=UTF-8 --no-location --debug --boost
        -f "${BBL_L18N_DIR}/list.txt"
        -o "${BBL_L18N_DIR}/CrealityPrint.pot"
	COMMAND hintsToPot ${SLIC3R_RESOURCES_DIR} ${BBL_L18N_DIR}	
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
    COMMENT "Generate pot file from strings in the source tree"
)
add_custom_target(gettext_merge_po_with_pot
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
    COMMENT "Merge localization po with new generted pot file"
)
file(GLOB BBL_L10N_PO_FILES "${BBL_L18N_DIR}/*/CrealityPrint*.po")
foreach(po_file ${BBL_L10N_PO_FILES})
    GET_FILENAME_COMPONENT(po_dir "${po_file}" DIRECTORY)
    SET(po_new_file "${po_dir}/CrealityPrint_.po")
    add_custom_command(
        TARGET gettext_merge_po_with_pot PRE_BUILD
        COMMAND msgmerge -N -o ${po_file} ${po_file} "${BBL_L18N_DIR}/CrealityPrint.pot"
        DEPENDS ${po_file}
    )
endforeach()
# Windows builds use the bundled host tool, including builds launched by an IDE.
set(L10N_MSGFMT msgfmt)
if(CMAKE_HOST_WIN32)
    set(L10N_MSGFMT "${CMAKE_CURRENT_SOURCE_DIR}/tools/msgfmt.exe")
endif()
set(L10N_MO_FILES)
foreach(po_file ${BBL_L10N_PO_FILES})
    GET_FILENAME_COMPONENT(SECOND_FOLDER_ABSOLUTE "${po_file}" DIRECTORY)
    string(REGEX REPLACE ".*/(.*)" "\\1" po_dir "${SECOND_FOLDER_ABSOLUTE}")
    SET(mo_file "${L10N_DIR}/${po_dir}/CrealityPrint.mo")
    add_custom_command(
        OUTPUT "${mo_file}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${L10N_DIR}/${po_dir}"
        COMMAND "${L10N_MSGFMT}" --check-format -o "${mo_file}" "${po_file}"
        DEPENDS "${po_file}"
        COMMENT "Compiling ${po_dir} translations"
        VERBATIM
    )
    list(APPEND L10N_MO_FILES "${mo_file}")
endforeach()
add_custom_target(gettext_po_to_mo DEPENDS ${L10N_MO_FILES})

find_package(NLopt 1.4 REQUIRED)

message(STATUS "SPNAV library found: ${SLIC3R_STATIC}")
if(SLIC3R_STATIC)
    set(OPENVDB_USE_STATIC_LIBS ON)
    set(USE_BLOSC TRUE)
endif ()

find_package(OpenVDB 5.0 COMPONENTS openvdb)
if(OpenVDB_FOUND)
    slic3r_remap_configs(IlmBase::Half RelWithDebInfo Release)
    slic3r_remap_configs(Blosc::blosc RelWithDebInfo Release)

    add_library(openvdb_libs INTERFACE)
    target_link_libraries(openvdb_libs INTERFACE OpenVDB::openvdb)
else ()
    message(FATAL_ERROR "OpenVDB could not be found with the bundled find module. "
                   "You can try to specify the find module location of your "
                   "OpenVDB installation with the OPENVDB_FIND_MODULE_PATH cache variable.")
endif ()

find_path(SPNAV_INCLUDE_DIR spnav.h)
if (SPNAV_INCLUDE_DIR)
    find_library(HAVE_SPNAV spnav)
    if (HAVE_SPNAV)
        add_definitions(-DHAVE_SPNAV)
        add_library(libspnav SHARED IMPORTED)
        target_link_libraries(libspnav INTERFACE spnav)
        message(STATUS "SPNAV library found")
    else()
        message(STATUS "SPNAV library NOT found, Spacenavd not supported")
    endif()
else()
    message(STATUS "SPNAV library NOT found, Spacenavd not supported")
endif()

set(TOP_LEVEL_PROJECT_DIR ${PROJECT_SOURCE_DIR})
function(copy_vld_dlls  target config)
    get_property(_is_multi GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    get_target_property(_alt_out_dir ${target} RUNTIME_OUTPUT_DIRECTORY)
    message("------copy_vld_dlls-------")
    if (_alt_out_dir)
        set (_out_dir "${_alt_out_dir}")
        message ("set out_dir to _alt_out_dir: ${_out_dir}")
    elseif (_is_multi)
        set(_out_dir "${CMAKE_CURRENT_BINARY_DIR}/${config}")
        message ("set out_dir to CMAKE_CURRENT_BINARY_DIR/config: ${_out_dir}")
    else ()
        set(_out_dir "${CMAKE_CURRENT_BINARY_DIR}")
        message ("set out_dir to CMAKE_CURRENT_BINARY_DIR: ${_out_dir}")
    endif ()
    file(GLOB ALL_FILES "$ENV{VLD_HOME}/bin/WIN64/*")
    message("xxxx = ${ALL_FILES}")
    foreach(FILE ${ALL_FILES})
        file(COPY ${FILE} DESTINATION "${_out_dir}")
    endforeach()
    file(COPY $ENV{VLD_HOME}/vld.ini DESTINATION "${_out_dir}")
endfunction()

function(crealityprint_copy_dlls target config postfix output_dlls)
    set(_msvc_arch "${CMAKE_SYSTEM_PROCESSOR}")
    if (MSVC AND CMAKE_GENERATOR_PLATFORM)
        string(TOUPPER "${CMAKE_GENERATOR_PLATFORM}" _msvc_arch)
    endif ()

    if ("${_msvc_arch}" STREQUAL "ARM64")
        set(_bits ARM64)
        set(_gmp_bits "-arm64")
    elseif ("${CMAKE_SIZEOF_VOID_P}" STREQUAL "8")
        set(_bits 64)
        set(_gmp_bits 64)
    elseif ("${CMAKE_SIZEOF_VOID_P}" STREQUAL "4")
        set(_bits 32)
        set(_gmp_bits 32)
    endif ()

    get_property(_is_multi GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    get_target_property(_alt_out_dir ${target} RUNTIME_OUTPUT_DIRECTORY)

    if (_alt_out_dir)
        set (_out_dir "${_alt_out_dir}")
        message ("set out_dir to _alt_out_dir: ${_out_dir}")
    elseif (_is_multi)
        set(_out_dir "${CMAKE_CURRENT_BINARY_DIR}/${config}")
        message ("set out_dir to CMAKE_CURRENT_BINARY_DIR/config: ${_out_dir}")
    else ()
        set(_out_dir "${CMAKE_CURRENT_BINARY_DIR}")
        message ("set out_dir to CMAKE_CURRENT_BINARY_DIR: ${_out_dir}")
    endif ()
    message ("TOP_LEVEL_PROJECT_DIR: ${TOP_LEVEL_PROJECT_DIR}")
    file(COPY ${TOP_LEVEL_PROJECT_DIR}/deps/GMP/gmp/lib/win${_gmp_bits}/libgmp-10.dll
            ${TOP_LEVEL_PROJECT_DIR}/deps/MPFR/mpfr/lib/win${_bits}/libmpfr-4.dll
            ${TOP_LEVEL_PROJECT_DIR}/deps/WebView2/lib/win${_bits}/WebView2Loader.dll
        DESTINATION ${_out_dir})

    # The GMP/MPFR DLLs from MSYS2 clangarm64 export under their internal names
    # (gmp-10.dll, mpfr-6.dll), but the in-tree files are named with a "lib"
    # prefix (libgmp-10.dll, libmpfr-4.dll). The MSVC import libs embed the
    # internal names, so at runtime the loader looks for gmp-10.dll / mpfr-6.dll.
    # Provide copies under the expected names alongside the originals.
    if ("${_msvc_arch}" STREQUAL "ARM64")
        configure_file(${TOP_LEVEL_PROJECT_DIR}/deps/GMP/gmp/lib/win${_gmp_bits}/libgmp-10.dll ${_out_dir}/gmp-10.dll COPYONLY)
        configure_file(${TOP_LEVEL_PROJECT_DIR}/deps/MPFR/mpfr/lib/win${_bits}/libmpfr-4.dll ${_out_dir}/mpfr-6.dll COPYONLY)
    endif ()

    if ("${_msvc_arch}" STREQUAL "ARM64")
        set(_mesa_arch win-arm64)
    elseif ("${CMAKE_SIZEOF_VOID_P}" STREQUAL "8")
        set(_mesa_arch win-x64)
    elseif ("${CMAKE_SIZEOF_VOID_P}" STREQUAL "4")
        set(_mesa_arch win-x86)
    endif ()
    if (DEFINED _mesa_arch AND EXISTS "${TOP_LEVEL_PROJECT_DIR}/deps/mesa/${_mesa_arch}/opengl32.dll")
        # Mesa llvmpipe software renderer used when the host OpenGL driver is unavailable.
        file(COPY ${TOP_LEVEL_PROJECT_DIR}/deps/mesa/${_mesa_arch}/opengl32.dll DESTINATION ${_out_dir}/mesa)
    endif ()

    file(COPY ${CMAKE_PREFIX_PATH}/bin/occt/TKBO.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKBRep.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKCAF.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKCDF.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKernel.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKG2d.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKG3d.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKGeomAlgo.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKGeomBase.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKHLR.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKLCAF.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKMath.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKMesh.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKPrim.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKService.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKShHealing.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKSTEP.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKSTEP209.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKSTEPAttr.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKSTEPBase.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKTopAlgo.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKV3d.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKVCAF.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKXCAF.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKXDESTEP.dll
            ${CMAKE_PREFIX_PATH}/bin/occt/TKXSBase.dll
            ${CMAKE_PREFIX_PATH}/bin/freetype.dll
         DESTINATION ${_out_dir})
    set(_cr_tpms_output "")
    if (EXISTS "${CMAKE_PREFIX_PATH}/bin/cr_tpms_library.dll")
        file(COPY ${CMAKE_PREFIX_PATH}/bin/cr_tpms_library.dll DESTINATION ${_out_dir})
        set(_cr_tpms_output ${_out_dir}/cr_tpms_library.dll)
    endif()
    set(FFMPEG_LIBRARIES_OUTPUT_LIBS "")
    find_package(FFmpeg)
    if(FFMPEG_FOUND)
        set(FFMPEG_LIBRARIES_BIN
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/libspeex.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/avutil-57.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/avcodec-59.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/soxr.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/opus.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/openjp2.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/openh264-6.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/OpenCL.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/libxml2.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/webp.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/vorbisenc.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/vorbis.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/ogg.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/ssh.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/lzma.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/ilbc.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/pthreadVC3.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/iconv-2.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/zlib1.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/dav1d.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/bz2.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/aom.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/libmp3lame.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/modplug.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/swresample-4.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/swscale-6.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/theoradec.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/theoraenc.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/snappy.dll
            ${CMAKE_PREFIX_PATH}/bin/ffmpeg/avformat-59.dll
        )
        file(COPY ${FFMPEG_LIBRARIES_BIN} DESTINATION ${_out_dir})
        set(FFMPEG_LIBRARIES_OUTPUT_LIBS
            ${_out_dir}/libspeex.dll
            ${_out_dir}/avutil-57.dll
            ${_out_dir}/avcodec-59.dll
            ${_out_dir}/soxr.dll
            ${_out_dir}/opus.dll
            ${_out_dir}/openjp2.dll
            ${_out_dir}/openh264-6.dll
            ${_out_dir}/OpenCL.dll
            ${_out_dir}/libxml2.dll
            ${_out_dir}/webp.dll
            ${_out_dir}/vorbisenc.dll
            ${_out_dir}/vorbis.dll
            ${_out_dir}/ogg.dll
            ${_out_dir}/lzma.dll
            ${_out_dir}/ssh.dll
            ${_out_dir}/ilbc.dll
            ${_out_dir}/iconv-2.dll
            ${_out_dir}/zlib1.dll
            ${_out_dir}/dav1d.dll
            ${_out_dir}/bz2.dll
            ${_out_dir}/aom.dll
            ${_out_dir}/libmp3lame.dll
            ${_out_dir}/modplug.dll
            ${_out_dir}/theoradec.dll
            ${_out_dir}/swresample-4.dll
            ${_out_dir}/swscale-6.dll
            ${_out_dir}/theoraenc.dll
            ${_out_dir}/snappy.dll
            ${_out_dir}/pthreadVC3.dll
            ${_out_dir}/avformat-59.dll
        )
    endif()
    set(${output_dlls}
        ${_cr_tpms_output}
        ${_out_dir}/libgmp-10.dll
        ${_out_dir}/libmpfr-4.dll
        ${_out_dir}/WebView2Loader.dll

        ${_out_dir}/TKBO.dll
        ${_out_dir}/TKBRep.dll
        ${_out_dir}/TKCAF.dll
        ${_out_dir}/TKCDF.dll
        ${_out_dir}/TKernel.dll
        ${_out_dir}/TKG2d.dll
        ${_out_dir}/TKG3d.dll
        ${_out_dir}/TKGeomAlgo.dll
        ${_out_dir}/TKGeomBase.dll
        ${_out_dir}/TKHLR.dll
        ${_out_dir}/TKLCAF.dll
        ${_out_dir}/TKMath.dll
        ${_out_dir}/TKMesh.dll
        ${_out_dir}/TKPrim.dll
        ${_out_dir}/TKService.dll
        ${_out_dir}/TKShHealing.dll
        ${_out_dir}/TKSTEP.dll
        ${_out_dir}/TKSTEP209.dll
        ${_out_dir}/TKSTEPAttr.dll
        ${_out_dir}/TKSTEPBase.dll
        ${_out_dir}/TKTopAlgo.dll
        ${_out_dir}/TKV3d.dll
        ${_out_dir}/TKVCAF.dll
        ${_out_dir}/TKXCAF.dll
        ${_out_dir}/TKXDESTEP.dll
        ${_out_dir}/TKXSBase.dll
        ${_out_dir}/freetype.dll
        ${FFMPEG_LIBRARIES_OUTPUT_LIBS}
    )

    # On ARM64, also stage the GMP/MPFR DLLs under the runtime loader names
    # (gmp-10.dll / mpfr-6.dll) used by the import libraries.
    # Mesa's opengl32.dll is staged to ${_out_dir}/mesa/ by file(COPY) above,
    # but installed separately (to a mesa/ subdirectory) in src/CMakeLists.txt.
    if ("${_msvc_arch}" STREQUAL "ARM64")
        list(APPEND ${output_dlls}
            ${_out_dir}/gmp-10.dll
            ${_out_dir}/mpfr-6.dll
        )
    endif ()

    # Propagate the assembled DLL list to the caller's scope (for install()).
    set(${output_dlls} ${${output_dlls}} PARENT_SCOPE)

endfunction()

# libslic3r, CrealityPrint GUI and the CrealityPrint executable.
# gcc 8 needs an explicit -lstdc++fs for std::filesystem; gcc 9+ links it implicitly.
# The vendored prebuilt CR_CLOSED libraries additionally reference
# std::__throw_bad_array_new_length(), which the GCC 8.3 libstdc++ shipped with
# UOS 20 does not export; gcc8_compat_shim.cpp re-provides it. As a static
# archive the shim member is only pulled in when the symbol is actually
# undefined, so linking it unconditionally is harmless on newer toolchains.
if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9.0)
    link_libraries(stdc++fs)
    add_library(gcc8_compat STATIC src/platform/unix/gcc8_compat_shim.cpp)
    link_libraries(gcc8_compat)
endif ()
add_subdirectory(src)

# Independent local calculation for AI parameter recommendation.
set(PARAMETER_RECOMMENDATION_DEPS_ROOT "${CMAKE_PREFIX_PATH}")
add_subdirectory(ai_parameter_recommendation)

set_property(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY VS_STARTUP_PROJECT ${STARTUP_PROJECT_NAME})
add_dependencies(gettext_make_pot hintsToPot)

# Perl bindings, currently only used for the unit / integration tests of libslic3r.
# Also runs the unit / integration tests.
#FIXME Port the tests into C++ to finally get rid of the Perl!
if (SLIC3R_PERL_XS)
    add_subdirectory(xs)
endif ()

if(SLIC3R_BUILD_SANDBOXES)
    add_subdirectory(sandboxes)
endif()

if(SLIC3R_BUILD_TESTS)
    add_subdirectory(tests)
elseif(SLIC3R_BUILD_GPU_PAINT_TESTS)
    if(NOT TARGET libslic3r_gui)
        message(FATAL_ERROR "SLIC3R_BUILD_GPU_PAINT_TESTS requires SLIC3R_GUI")
    endif()
    add_subdirectory(tests/gpu_surface_paint)
endif()

# add_subdirectory(compare_3mf)

if (NOT WIN32 AND NOT APPLE)
    set(SLIC3R_APP_CMD ${PROCESS_NAME})
    find_path(CREALITY_PANGO_RUNTIME_DIR NAMES libpango-1.0.so.0
        PATHS ${CMAKE_PREFIX_PATH} PATH_SUFFIXES lib/creality-pango/lib
        NO_DEFAULT_PATH)
    mark_as_advanced(CREALITY_PANGO_RUNTIME_DIR)
    configure_file(${LIBDIR}/platform/unix/build_appimage.sh.in ${CMAKE_CURRENT_BINARY_DIR}/build_appimage.sh @ONLY)
endif()

option(BUILD_BBS_TEST_TOOLS          "Build bbs test tools" OFF)
if(BUILD_BBS_TEST_TOOLS)
    add_subdirectory(bbs_test_tools)
endif()

message(STATUS "CMAKE_INSTALL_FULL_DATAROOTDIR =${CMAKE_INSTALL_FULL_DATAROOTDIR}")
# Resources install target, configure fhs.hpp on UNIX
if (WIN32)
    install(DIRECTORY "${SLIC3R_RESOURCES_DIR}/" DESTINATION "./resources")
    message(STATUS "SLIC3R_RESOURCES_DIR=${SLIC3R_RESOURCES_DIR}")
    set(CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS_SKIP TRUE)
    include(InstallRequiredSystemLibraries) 
    install (PROGRAMS ${CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS} DESTINATION ".")
    message(STATUS "CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS=${CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS}")
elseif (SLIC3R_FHS)
    # CMAKE_INSTALL_FULL_DATAROOTDIR: read-only architecture-independent data root (share)
    set(SLIC3R_FHS_RESOURCES "${CMAKE_INSTALL_FULL_DATAROOTDIR}/CrealityPrint")
    install(DIRECTORY ${SLIC3R_RESOURCES_DIR}/ DESTINATION ${SLIC3R_FHS_RESOURCES}
        PATTERN "*/udev" EXCLUDE
    )
    install(FILES src/platform/unix/CrealityPrint.desktop DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/applications)
    foreach(SIZE 32 128 192)
        install(FILES ${SLIC3R_RESOURCES_DIR}/images/CrealityPrint_${SIZE}px.png
            DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/${SIZE}x${SIZE}/apps RENAME CrealityPrint.png
        )
    endforeach()
elseif (CMAKE_MACOSX_BUNDLE)
    #install(DIRECTORY "${SLIC3R_RESOURCES_DIR}/" DESTINATION "${CMAKE_INSTALL_PREFIX}/CrealityPrint.app/Contents/resources")
else ()
    install(FILES src/platform/unix/CrealityPrint.desktop DESTINATION ${CMAKE_INSTALL_PREFIX}/resources/applications)
    install(DIRECTORY "${SLIC3R_RESOURCES_DIR}/" DESTINATION "${CMAKE_INSTALL_PREFIX}/resources")
endif ()

# Keep the licenses of assembly-guide export dependencies in binary packages.
# The resource directory above already carries THIRD_PARTY_NOTICES.txt and the
# font agreements; these two licenses otherwise exist only in the source tree.
if (WIN32)
    set(SLIC3R_THIRD_PARTY_LICENSE_DESTINATION "./resources/licenses")
elseif (SLIC3R_FHS)
    set(SLIC3R_THIRD_PARTY_LICENSE_DESTINATION "${SLIC3R_FHS_RESOURCES}/licenses")
else ()
    set(SLIC3R_THIRD_PARTY_LICENSE_DESTINATION "${CMAKE_INSTALL_PREFIX}/resources/licenses")
endif ()
install(FILES "${CMAKE_SOURCE_DIR}/src/minimp4/License"
        DESTINATION "${SLIC3R_THIRD_PARTY_LICENSE_DESTINATION}"
        RENAME "minimp4-CC0.txt")
install(FILES "${CMAKE_SOURCE_DIR}/deps/libharu/libharu/LICENSE"
        DESTINATION "${SLIC3R_THIRD_PARTY_LICENSE_DESTINATION}"
        RENAME "libharu-LICENSE.txt")
unset(SLIC3R_THIRD_PARTY_LICENSE_DESTINATION)

if (NOT APPLE)
    install(FILES ${CMAKE_SOURCE_DIR}/LICENSE.txt DESTINATION ".")
endif()
configure_file(${LIBDIR}/platform/unix/fhs.hpp.in ${LIBDIR_BIN}/platform/unix/fhs.hpp)
message(STATUS "CMAKE_INSTALL_PREFIX333=${CMAKE_INSTALL_PREFIX}")

message(STATUS "SLIC3R_RESOURCES_DIR222=${SLIC3R_RESOURCES_DIR}")
message(STATUS "CMAKE_CXX_FLAGS: ${CMAKE_CXX_FLAGS}")

option(ENABLE_CPACK_PACKAGING "Enable packaging targets (CPack)" ON)

#if (NOT FLATPAK AND (ENABLE_CPACK_PACKAGING OR CPACK_GENERATOR))
    add_subdirectory(package)
#endif()
