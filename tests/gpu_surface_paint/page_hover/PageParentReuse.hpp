#pragma once
#include <cstdint>

namespace Slic3r::GUI::PageHoverTest {
// One link image owns these C++17 inline counters. They are written only at
// actual renderer operations on its GL thread, not from reuse policy decisions.
struct PageParentDrawEvidence {
    uint64_t prepare_calls=0u,visible_roots=0u,probe_roots=0u,full_skips=0u;
    uint64_t current_visible_roots=0u,current_probe_roots=0u;
};
inline PageParentDrawEvidence page_parent_draw_evidence;

}
