#!/bin/bash
# CMake invokes this launcher with ccache, the compiler and its arguments.
set -eu
cache=$1
shift
pch=false
for arg in "$@"; do
    case "$arg" in
        -include-pch|-emit-pch) pch=true ;;
        */libslic3r/common_header/common_header.cpp)
            # This unit owns the build timestamp and must read the current clock.
            exec "$@" ;;
    esac
done
# Only relax checks for PCH creation and use, never for dependency builds.
if [[ "$pch" == true ]]; then
    export CCACHE_SLOPPINESS="${CCACHE_SLOPPINESS:+$CCACHE_SLOPPINESS,}pch_defines,time_macros"
fi
exec "$cache" "$@"
