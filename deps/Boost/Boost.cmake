
set(_context_abi_line "")
set(_context_arch_line "")
set(_context_asm_flags "")
# Boost.Locale 1.84 also groups include/boost/locale.hpp, outside include/boost/locale/, and
# CMake 4.x rejects that, so the patch is needed on every platform. git init keeps git apply
# from skipping it when the Boost source sits inside another git checkout.
set(_boost_project_args
    PATCH_COMMAND ${GIT_EXECUTABLE} init && ${PATCH_CMD} ${CMAKE_CURRENT_LIST_DIR}/locale-header-group.patch
)
set(_boost_msvc_args "")
if (MSVC)
    # Use the Windows locale backend and bundled ZLIB. Auto-detection can pick
    # up Strawberry Perl's optional libraries and export dependencies that are
    # not included in our dependency bundle.
    set(_boost_msvc_args
        -DBOOST_LOCALE_ENABLE_ICONV:BOOL=OFF
        -DBOOST_LOCALE_ENABLE_WINAPI:BOOL=ON
        -DBOOST_IOSTREAMS_ENABLE_BZIP2:BOOL=OFF
        -DBOOST_IOSTREAMS_ENABLE_LZMA:BOOL=OFF
        -DBOOST_IOSTREAMS_ENABLE_ZSTD:BOOL=OFF
    )
endif ()
if (APPLE)
    # Boost 1.84 hard-codes zstd::libzstd_shared in Boost.Iostreams.  Our
    # macOS dependency bundle intentionally builds zstd as static-only, so
    # patch that target before configuring Boost and enforce the build order.
    list(APPEND _boost_project_args
        COMMAND ${CMAKE_COMMAND}
            -DBOOST_SOURCE_DIR=<SOURCE_DIR>
            -P ${CMAKE_CURRENT_LIST_DIR}/apply-static-zstd-patch.cmake
        DEPENDS dep_zstd
    )
endif ()

if (APPLE AND CMAKE_OSX_ARCHITECTURES)
    if (CMAKE_OSX_ARCHITECTURES MATCHES "x86")
        set(_context_abi_line "-DBOOST_CONTEXT_ABI:STRING=sysv")
    elseif (CMAKE_OSX_ARCHITECTURES MATCHES "arm")
        set (_context_abi_line "-DBOOST_CONTEXT_ABI:STRING=aapcs")
    endif ()
    set(_context_arch_line "-DBOOST_CONTEXT_ARCHITECTURE:STRING=${CMAKE_OSX_ARCHITECTURES}")
endif ()

if (CMAKE_SYSTEM_PROCESSOR MATCHES "loongarch" AND
    CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # Boost.Context's LoongArch assembly uses GNU assembler syntax such as
    # %plt(...), which Clang's integrated assembler does not accept.
    set(_context_asm_flags "-DCMAKE_ASM_FLAGS:STRING=-fno-integrated-as")
endif ()

orcaslicer_add_cmake_project(Boost
    URL "https://github.com/boostorg/boost/releases/download/boost-1.84.0/boost-1.84.0.tar.gz"
    URL_HASH SHA256=4d27e9efed0f6f152dc28db6430b9d3dfb40c0345da7342eaa5a987dde57bd95
    ${_boost_project_args}
    LIST_SEPARATOR |
    CMAKE_ARGS
        ${_boost_msvc_args}
        -DBOOST_EXCLUDE_LIBRARIES:STRING=contract|fiber|numpy|stacktrace|wave|test
        -DBOOST_LOCALE_ENABLE_ICU:BOOL=OFF # do not link to libicu, breaks compatibility between distros
        -DBUILD_TESTING:BOOL=OFF
        "${_context_abi_line}"
        "${_context_arch_line}"
		"${_context_asm_flags}")

if (MSVC)
    add_debug_dep(dep_Boost)
endif()
