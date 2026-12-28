#pragma once

// Stable declarations for incremental builds. The generated values are defined once
// in common_header.cpp so changes do not invalidate precompiled headers.
#define CREALITY_RUNTIME_BUILD_METADATA 1
namespace Slic3r {
namespace BuildMetadata {
extern const char *const build_time;
extern const char *const main_git_hash;
extern const char *const slic3r_version;
extern const char *const crealityprint_version;
extern const char *const slic3r_build_id;
} // namespace BuildMetadata
} // namespace Slic3r
