if (MSVC)
    # Read upstream C sources as UTF-8 even on hosts using a legacy code page.
    set(_expat_flags "-DCMAKE_C_FLAGS:STRING=${CMAKE_C_FLAGS} /utf-8")
endif ()

orcaslicer_add_cmake_project(EXPAT
    URL https://github.com/libexpat/libexpat/releases/download/R_2_10_0/expat-2.10.0.tar.gz
    URL_HASH SHA256=5466a341f9c692ef7a958a6881311be597f8e1ce345984cf78414f54793dea4c
    CMAKE_ARGS
        ${_expat_flags}
        -DEXPAT_SHARED_LIBS=OFF
        -DEXPAT_DTD=ON
        -DEXPAT_GE=ON
        -DEXPAT_BUILD_TOOLS=OFF
        -DEXPAT_BUILD_EXAMPLES=OFF
        -DEXPAT_BUILD_TESTS=OFF
        -DEXPAT_BUILD_DOCS=OFF
        -DEXPAT_BUILD_FUZZERS=OFF
        -DEXPAT_BUILD_PKGCONFIG=OFF
        -DEXPAT_ENABLE_INSTALL=ON
)

if (MSVC)
    add_debug_dep(dep_EXPAT)
    # FindEXPAT prefers the old expat.lib name, also cached in existing builds.
    set(_expat_compat
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${DESTDIR}/lib/libexpatMD.lib" "${DESTDIR}/lib/expat.lib"
    )
    if (DEP_DEBUG)
        list(APPEND _expat_compat
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${DESTDIR}/lib/libexpatdMD.lib" "${DESTDIR}/lib/expatd.lib"
        )
    endif ()
    ExternalProject_Add_Step(dep_EXPAT copy_legacy_lib
        DEPENDEES install
        ${_expat_compat}
    )
endif ()
