#include "tests/gpu_surface_paint/page_hover/hierarchy/CpuPageGpuProbeTfLayout.hpp"
#include <algorithm>
#include <cassert>
using nlohmann::json;
using Slic3r::GUI::PageHoverTest::large_oracle::cpu_page_gpu_probe_tf_layout_matches;
int main(){
    const json clipped={{"index",0},{"name","clipped"},{"length",7},{"size",1},{"type",5126},{"array_size",1},{"offset",16},{"buffer_index",0},{"error",0}};
    const json position={{"index",1},{"name","gl_Position"},{"length",11},{"size",1},{"type",35666},{"array_size",1},{"offset",0},{"buffer_index",0},{"error",0}};
    json layout={{"schema","gpu_contour_tf_layout_v1"},{"program",31},{"current_program",31},{"linked",1},{"count",2},{"mode",35980},
        {"error_before",0},{"query_error",0},{"layout_query_supported",true},{"legacy",json::array({clipped,position})},
        {"varying_resource_count",2},{"varyings",json::array({clipped,position})},{"buffer_resource_count",1},
        {"buffers",json::array({{{"index",0},{"binding",0},{"stride",20},{"active_variables",2},{"error",0}}})}};
    assert(cpu_page_gpu_probe_tf_layout_matches(layout,31));
    auto reordered=layout;std::reverse(reordered["legacy"].begin(),reordered["legacy"].end());
    reordered["varyings"][0]["index"]=1;reordered["varyings"][1]["index"]=0;
    assert(cpu_page_gpu_probe_tf_layout_matches(reordered,31));
    auto bad=layout;bad["varyings"][0]["offset"]=0;bad["varyings"][1]["offset"]=4;assert(!cpu_page_gpu_probe_tf_layout_matches(bad,31));
    bad=layout;bad["varyings"][1]=bad["varyings"][0];assert(!cpu_page_gpu_probe_tf_layout_matches(bad,31));
    bad=layout;bad["varyings"].erase(0);assert(!cpu_page_gpu_probe_tf_layout_matches(bad,31));
    bad=layout;bad["varyings"][1]["type"]=5126;assert(!cpu_page_gpu_probe_tf_layout_matches(bad,31));
    bad=layout;bad["buffers"][0]["stride"]=24;assert(!cpu_page_gpu_probe_tf_layout_matches(bad,31));
    bad=layout;bad["varyings"][0]["buffer_index"]=1;assert(!cpu_page_gpu_probe_tf_layout_matches(bad,31));
    bad=layout;bad["current_program"]=32;assert(!cpu_page_gpu_probe_tf_layout_matches(bad,31));
    bad=layout;bad["varyings"][0]["error"]=1282;assert(!cpu_page_gpu_probe_tf_layout_matches(bad,31));
}
