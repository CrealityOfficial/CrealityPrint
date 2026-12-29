#version 430
// Exact angle-qualified leaf adjacency; material state is a separate snapshot.
layout(local_size_x = 64) in;
layout(std430, binding = 0) readonly buffer Offsets { uint offsets[]; };
layout(std430, binding = 1) readonly buffer Neighbors { uint neighbors[]; };
layout(std430, binding = 2) coherent buffer Parents { uint parents[]; };
layout(std430, binding = 3) coherent buffer Status { uint changed; };
layout(std430, binding = 4) readonly buffer States { uint states[]; };
uniform uint u_fill_abi_version = 2u;
uniform bool u_filter_states;
uniform uint u_node_count;
uniform uint u_offset;
uniform int u_phase;
uint ancestor(uint node)
{
    // Bounded even for an adversarial long chain. Subsequent shortcut passes
    // finish traversal; no workgroup/global spin barrier is required.
    for (uint step = 0u; step < 32u; ++step) {
        uint next = atomicAdd(parents[node], 0u);
        if (next == node) break;
        node = next;
    }
    return node;
}
void main()
{
    uint node = u_offset + gl_GlobalInvocationID.x;
    if (u_fill_abi_version != 2u || node >= u_node_count) return;
    if (u_phase == 3) {
        if (node == 0u) changed = 0u;
    } else if (u_phase == 0) {
        parents[node] = node;
    } else if (u_phase == 1) {
        for (uint e = offsets[node]; e < offsets[node + 1u]; ++e) {
            uint other = neighbors[e];
            if (other <= node) continue; // The host verifies symmetric CSR.
            if (u_filter_states && states[node] != states[other]) continue;
            uint a = ancestor(node), b = ancestor(other);
            if (a != b) {
                uint hi = max(a, b), lo = min(a, b);
                uint old = atomicMin(parents[hi], lo);
                if (old > lo) atomicOr(changed, 1u);
            }
        }
    } else {
        uint parent = atomicAdd(parents[node], 0u);
        uint root = ancestor(parent);
        if (atomicMin(parents[node], root) > root) atomicOr(changed, 1u);
    }
}
