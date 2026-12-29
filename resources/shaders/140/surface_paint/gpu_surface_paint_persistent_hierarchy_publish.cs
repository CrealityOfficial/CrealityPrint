#version 430 core

// HierarchyPreview publication validator.
//
// Dispatch mode 0 over max(root_count, page_capacity) records while the global
// header remains STAGING. The CPU has already validated canonical topology; this
// pass validates the actual uploaded std430 record grammar, handle bounds, READY
// generations, and page count. Dispatch mode 1 runs one invocation after a
// GL_SHADER_STORAGE_BARRIER_BIT barrier and publishes the global header READY
// only when all records passed. Render/lookup consumers must inspect that header
// before following any handle and must use whole-mesh Legacy fallback for every
// non-READY value. The shader never modifies logical state, handles, page payload,
// Store revisions, or allocator generations.

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

const uint ABI_VERSION = 1u;
const uint HEADER_VERSION = 2u;
const uint IMAGE_VERSION = 3u;
const uint INVALID_SLOT = 0xffffffffu;
const uint INVALID_GENERATION = 0u;
const uint INVALID_LOGICAL_STATE = 255u;
// Keep in sync with kSurfacePaintMaterialCount (application filament limit).
const uint MAX_MATERIAL_STATE = 127u;
const uint INHERITED_LOGICAL_STATE = 254u;
const uint RESIDENCY_MASK = 0x7u;
const uint KNOWN_TAG_MASK = 0x33fu;
const uint RESIDENCY_EMPTY = 0u;
const uint RESIDENCY_UNIFORM = 1u;
const uint RESIDENCY_READY = 3u;
const uint PUBLICATION_STAGING = 1u;
const uint PUBLICATION_READY = 2u;
const uint PUBLICATION_FAILED = 3u;

const uint HEADER_VERSION_WORD = 0u;
const uint IMAGE_VERSION_WORD = 1u;
const uint ABI_VERSION_WORD = 2u;
const uint ROOT_COUNT_WORD = 3u;
const uint PAGE_CAPACITY_WORD = 4u;
const uint PENDING_COUNT_WORD = 14u;
const uint EXHAUSTED_WORD = 15u;
const uint ALLOCATION_COUNT_WORD = 16u;
const uint ALLOCATION_FAILURE_WORD = 17u;
const uint PUBLICATION_STATE_WORD = 18u;
const uint VALIDATION_ERROR_WORD = 19u;
const uint VALIDATION_READY_PAGE_WORD = 20u;
const uint FREE_BASE_WORD = 13u;
const uint FREE_COUNT_WORD = 21u;
const uint ALLOCATION_CURSOR_WORD = 22u;
const uint RESERVED2_WORD = 23u;

struct HierarchyRecord {
    uint state;
    uint tag;
    uvec2 child;
};

layout(std430, binding = 0) buffer HeaderBuffer { uint header_words[]; };
layout(std430, binding = 1) readonly buffer RootBuffer { HierarchyRecord roots[]; };
layout(std430, binding = 2) readonly buffer ChildBlockBuffer { HierarchyRecord child_nodes[]; };
layout(std430, binding = 3) readonly buffer PoolSlotBuffer { uvec4 pool_slots[]; };

uniform uint u_mode;
uniform uint u_implicit_default_roots;

bool state_is_valid(uint state)
{
    // 254 is structural transparency for an exact legacy-baseline overlay.
    // It is valid in hierarchy storage but never accepted as a brush target.
    return state <= MAX_MATERIAL_STATE || state == INHERITED_LOGICAL_STATE;
}

bool handle_is_invalid(uvec2 handle)
{
    return handle.x == INVALID_SLOT && handle.y == INVALID_GENERATION;
}

bool handle_is_ready(uvec2 handle, uint capacity)
{
    return handle.x < capacity && handle.y != INVALID_GENERATION;
}

bool record_is_valid(HierarchyRecord record, uint capacity)
{
    uint split = (record.tag >> 3u) & 7u;
    if (split == 7u || ((record.tag & RESIDENCY_MASK) == RESIDENCY_UNIFORM && split != 0u) ||
        (record.tag & ~KNOWN_TAG_MASK) != 0u)
        return false;
    const uint residency = record.tag & RESIDENCY_MASK;
    if (residency == RESIDENCY_UNIFORM)
        return state_is_valid(record.state) && handle_is_invalid(record.child);
    if (residency == RESIDENCY_READY && record.state == INVALID_LOGICAL_STATE &&
        handle_is_ready(record.child, capacity)) {
        uint arity = split == 0u ? 4u : (split < 4u ? 2u : 3u);
        for (uint c = arity; c < 4u; ++c) {
            HierarchyRecord padding = child_nodes[record.child.x * 4u + c];
            if (padding.state != 0u || padding.tag != RESIDENCY_UNIFORM ||
                !handle_is_invalid(padding.child)) return false;
        }
        return true;
    }
    return false;
}

void report_error()
{
    atomicAdd(header_words[VALIDATION_ERROR_WORD], 1u);
}

void validate_records()
{
    const uint index = gl_GlobalInvocationID.x;
    const uint root_count = header_words[ROOT_COUNT_WORD];
    const uint capacity = header_words[PAGE_CAPACITY_WORD];
    if (u_implicit_default_roots == 0u && index < root_count) {
        const HierarchyRecord root = roots[index];
        if (!record_is_valid(root, capacity)) {
            report_error();
        } else if ((root.tag & RESIDENCY_MASK) == RESIDENCY_READY) {
            const uvec4 root_slot = pool_slots[root.child.x];
            if ((root_slot.z & RESIDENCY_MASK) != RESIDENCY_READY ||
                root_slot.y != root.child.y)
                report_error();
        }
    }

    if (index >= capacity)
        return;
    const uvec4 slot = pool_slots[index];
    const uint residency = slot.z & RESIDENCY_MASK;
    if ((slot.z & ~RESIDENCY_MASK) != 0u || slot.w != 0u) {
        report_error();
        return;
    }
    if (residency == RESIDENCY_EMPTY) {
        if (slot.x != INVALID_SLOT && slot.x >= capacity)
            report_error();
        return;
    }
    if (residency != RESIDENCY_READY || slot.x != INVALID_SLOT ||
        slot.y == INVALID_GENERATION) {
        report_error();
        return;
    }
    atomicAdd(header_words[VALIDATION_READY_PAGE_WORD], 1u);
    const uint child_base = index * 4u;
    for (uint child = 0u; child < 4u; ++child) {
        const HierarchyRecord record = child_nodes[child_base + child];
        if (!record_is_valid(record, capacity))
            report_error();
        else if ((record.tag & RESIDENCY_MASK) == RESIDENCY_READY) {
            const uvec4 child_slot = pool_slots[record.child.x];
            if ((child_slot.z & RESIDENCY_MASK) != RESIDENCY_READY ||
                child_slot.y != record.child.y)
                report_error();
        }
    }
}

void finalize_publication()
{
    if (gl_GlobalInvocationID.x != 0u)
        return;
    memoryBarrierBuffer();
    bool valid = header_words[HEADER_VERSION_WORD] == HEADER_VERSION &&
                 header_words[IMAGE_VERSION_WORD] == IMAGE_VERSION &&
                 header_words[ABI_VERSION_WORD] == ABI_VERSION &&
                 header_words[PUBLICATION_STATE_WORD] == PUBLICATION_STAGING &&
                 header_words[PENDING_COUNT_WORD] == 0u &&
                 header_words[EXHAUSTED_WORD] == 0u &&
                 header_words[ALLOCATION_FAILURE_WORD] == 0u &&
                 header_words[VALIDATION_ERROR_WORD] == 0u &&
                 header_words[VALIDATION_READY_PAGE_WORD] ==
                     header_words[ALLOCATION_COUNT_WORD] &&
                 header_words[FREE_COUNT_WORD] <=
                     header_words[PAGE_CAPACITY_WORD] &&
                 (header_words[FREE_COUNT_WORD] == 0u ||
                  header_words[FREE_BASE_WORD] <
                      header_words[PAGE_CAPACITY_WORD]) &&
                 header_words[ALLOCATION_CURSOR_WORD] == 0u &&
                 header_words[RESERVED2_WORD] == 0u;
    atomicExchange(header_words[PUBLICATION_STATE_WORD],
                   valid ? PUBLICATION_READY : PUBLICATION_FAILED);
}

void main()
{
    if (u_mode == 0u)
        validate_records();
    else if (u_mode == 1u)
        finalize_publication();
}
