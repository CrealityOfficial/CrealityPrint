#version 430 core

// persistent hierarchy working-tree compute pass.
//
// The host supplies an immutable committed hierarchy plus a private sparse
// Copy-on-Write override and fixed-point root ranges for every accepted brush
// segment. This shader alone
// performs micro-cell classification, common-partition refinement, coverage-mask
// union, page allocation/reuse, uniform override, and categorical state writes.
// The CPU never chooses a leaf.  A fixed host pass schedule alternates the two
// frontier buffers and uses the indirect command embedded in binding 8; it never
// reads a frontier count while the pointer drag is active.
//
// Physical slots/generations are renderer residency only.  The candidate header
// remains STAGING until MODE_FINALIZE_PUBLICATION observes no capacity,
// precision, node, or allocator fault.  Consumers must never read a non-READY
// hierarchy. Uniform override intentionally leaves the old child subtree
// unreachable in this private preview candidate. Each ping-pong override advances
// from its own append-compatible prefix; a fresh override replays against
// committed source. Structural
// Store/checkpoint remains the boundary that reclaims unreachable pages.

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

const uint MODE_CLASSIFY = 0u;
const uint MODE_FINALIZE_LEVEL = 1u;
const uint MODE_PREPARE_VALIDATION = 2u;
const uint MODE_VALIDATE_RECORDS = 3u;
const uint MODE_FINALIZE_PUBLICATION = 4u;
const uint MODE_APPLY_HISTORY_PATCHES = 5u;
const uint MODE_CHECKPOINT_ROOTS = 6u;
const uint MODE_CHECKPOINT_PAGES = 7u;
const uint MODE_REBASE_SEGMENTS = 9u;
const uint MODE_REBASE_HISTORY_NODES = 10u;
const uint MODE_SEED_CANONICAL_ROOTS = 11u;
const uint MODE_BUILD_ARCHIVE_ROOT_DIRECTORY = 12u;
const uint MODE_PATCH_ARCHIVE_ROOTS = 13u;

const uint HISTORY_PATCH_FACET_HEAD = 0u;
const uint HISTORY_PATCH_NODE_NEXT = 1u;

const uint PARENT_ROOT = 0u;
const uint PARENT_CHILD_NODE = 1u;
const uint RESIDENCY_MASK = 0x7u;
const uint RESIDENCY_EMPTY = 0u;
const uint RESIDENCY_UNIFORM = 1u;
const uint RESIDENCY_ALLOCATING = 2u;
const uint RESIDENCY_READY = 3u;
// Private ordered COW only. The public tag validator rejects this bit.
const uint NODE_PENDING_ORDERED_TARGET = 1u << 6u;
const uint NODE_FLAG_DIRTY = 1u << 8u;
const uint NODE_FLAG_OVERRIDE = 1u << 9u;
const uint NODE_COVERAGE_SHIFT = 10u;
const uint NODE_COVERAGE_MASK = 0xffffu << NODE_COVERAGE_SHIFT;
const uint KNOWN_NODE_TAG_MASK = 0x33fu | NODE_COVERAGE_MASK;
const uint FRONTIER_FLAG_FULL_REPLAY = 1u << 0u;
const uint FRONTIER_FLAG_CONTINUATION = 1u << 1u;
const uint FRONTIER_FLAG_INCREMENTAL_HISTORY_START = 1u << 2u;
const uint FRONTIER_FLAG_ORDERED_BRUSH = 1u << 3u;
const uint FRONTIER_FLAG_ACCEPTED_HEIGHT_SINGLETON = 1u << 4u;
const uint FRONTIER_KNOWN_FLAGS = FRONTIER_FLAG_FULL_REPLAY |
                                  FRONTIER_FLAG_CONTINUATION |
                                  FRONTIER_FLAG_INCREMENTAL_HISTORY_START |
                                  FRONTIER_FLAG_ORDERED_BRUSH |
                                  FRONTIER_FLAG_ACCEPTED_HEIGHT_SINGLETON;
const uint ORDERED_BRUSH_INITIAL = 0u;
const uint ORDERED_BRUSH_BIRTH_REPLAY = 1u;
const uint ORDERED_BRUSH_NEW_PREDICATES = 2u;
const uint ORDERED_BRUSH_MAX_SEGMENTS = 64u;
const uint ACCUM_ANY_BOUNDARY = 1u << 0u;
const uint ACCUM_NEEDS_REFINEMENT = 1u << 1u;
const uint SLOT_INVALID = 0xffffffffu;
const uint GENERATION_INVALID = 0u;
const uint STATE_INVALID = 255u;
// Keep in sync with kSurfacePaintMaterialCount (application filament limit).
const uint MAX_MATERIAL_STATE = 127u;
const uint REGION_MAX_LEVEL = 16u;
const uint REGION_CELLS_PER_SPAN = 4096u;
const uint STATE_INHERITED = 254u;

const uint PUBLICATION_STAGING = 1u;
const uint PUBLICATION_READY = 2u;
const uint PUBLICATION_FAILED = 3u;

const uint RELATION_OUTSIDE = 0u;
const uint RELATION_INSIDE = 1u;
const uint RELATION_BOUNDARY = 2u;
const uint SAMPLE_DENOMINATOR = 8u;
const uint DISTANCE_FEATURE_MIXED = 0u;
const uint DISTANCE_FEATURE_POINT = 1u;
const uint DISTANCE_FEATURE_START_CAP = 2u;
const uint DISTANCE_FEATURE_STRAIGHT_SIDE = 3u;
const uint DISTANCE_FEATURE_END_CAP = 4u;

const uint OVERFLOW_FRONTIER = 1u << 0u;
const uint OVERFLOW_WORK = 1u << 1u;
const uint OVERFLOW_COW_OVERRIDE = 1u << 2u;
const uint ERROR_INVALID_SEGMENT = 1u << 0u;
const uint ERROR_INVALID_ROOT = 1u << 1u;
const uint ERROR_INVALID_NODE = 1u << 2u;
// Diagnostic bits (temporary): identify which INVALID_NODE site fired.
const uint ERROR_WDIAG_WRITE_READ = 1u << 20u;
const uint ERROR_WDIAG_WRITE_RESIDENCY = 1u << 21u;
const uint ERROR_WDIAG_CHILDREN_READ = 1u << 22u;
const uint ERROR_WDIAG_CHILDREN_REUSE = 1u << 23u;
const uint ERROR_WDIAG_CHILDREN_NONUNIFORM = 1u << 24u;
const uint ERROR_WDIAG_CHILDREN_CAS = 1u << 25u;
const uint ERROR_WDIAG_CLASSIFY_FRONTIER = 1u << 26u;
const uint ERROR_WDIAG_CLASSIFY_READ = 1u << 27u;
const uint ERROR_PRECISION = 1u << 3u;
const uint ERROR_ALLOCATION = 1u << 4u;


struct HierarchyHeader {
    uint header_version;
    uint image_version;
    uint sparse_abi_version;
    uint root_count;
    uint page_capacity;
    uint allocator_epoch_lo;
    uint allocator_epoch_hi;
    uint working_revision_lo;
    uint working_revision_hi;
    uint logical_hash_lo;
    uint logical_hash_hi;
    uint wire_hash_lo;
    uint wire_hash_hi;
    uint free_base;
    uint pending_request_count;
    uint exhausted;
    uint allocation_count;
    uint allocation_failure_count;
    uint publication_state;
    uint validation_error_count;
    uint validation_ready_page_count;
    uint free_count;
    uint allocation_cursor;
    uint reserved2;
};

struct Node {
    uint state;
    uint tag;
    uvec2 child;
};

struct ChildBlock { Node children[4]; };

struct PoolSlot {
    uint next_free;
    uint generation;
    uint state;
    uint reserved;
};

struct Segment {
    uint root_offset;
    uint root_count;
    uint relation_dimensions;
    uint sample_count;
    int  brush_end_q;
    uint inside_radius_q;
    uint outside_radius_q;
    uint precision_edge_limit_q;
    uint coverage_radius_q;
    uint categorical_threshold_u16;
    uint error_bound_u16;
    uint target_state;
    uint max_lod;
    uint inside_proof_enabled;
    uint operation; // 0: brush, 1: world-Z height interval, 2: exact Region spans
    uint reserved2;
};

struct FixedRoot {
    ivec3 a; uint facet_id;
    ivec3 b; uint reserved0;
    ivec3 c; uint reserved1;
    ivec3 clip_distance;
    uint clip_enabled;
};

struct FrontierNode {
    uint facet_id;
    uint level;
    uint path_lo;
    uint path_hi;
    uint node_kind;
    uint node_index;
    uint node_generation;
    uint reserved;
    uint history_cursor;
    uint union_mask;
    uint categorical_threshold_u16;
    uint error_bound_u16;
    uint sample_count;
    uint deepest_max_lod;
    uint accumulation_flags;
    uint reserved1;
    uint pending_new_mask;
    uint child_new_mask;
    uint birth_replay_end;
    uint child_birth_replay_end;
    uint virtual_residency_and_progress;
    uint virtual_coverage_mask;
    uint pending_new_mask_hi;
    uint child_new_mask_hi;
};

struct Control {
    uint current_count;
    uint next_count;
    uint frontier_capacity;
    uint segment_count;
    uint allocation_count;
    uint reused_page_count;
    uint uniform_override_count;
    uint state_write_count;
    uint max_lod_observed;
    uint overflow_flags;
    uint error_flags;
    uint exhausted;
    uvec3 indirect_args;
    uint publication_state;
    uint visited_cell_count;
    uint segment_cell_test_count;
    uint boundary_terminal_count;
    uint reserved0;
    uint level_pass_count;
    uint work_quota_pass;
    uint carried_frontier_count;
    uint work_cursor_suspended;
};

struct U64 { uint lo; uint hi; };

layout(std430, binding = 0) buffer HeaderBuffer { HierarchyHeader header; };
// Packed uint storage: root directory, compact root records, then 20-word
// override pages (16 child words + 4 slot words).
layout(std430, binding = 1) buffer CowOverrideBuffer { uint cow_words[]; };
// Segment records are immutable during ordinary paint work. A checkpoint wire
// rebase briefly enables MODE_REBASE_SEGMENTS to relocate root offsets in the
// GPU-copied live suffix, avoiding a full CPU re-upload of the descriptor list.
layout(std430, binding = 4) buffer SegmentBuffer { Segment segments[]; };
layout(std430, binding = 5) readonly buffer FixedRootBuffer { FixedRoot fixed_roots[]; };
layout(std430, binding = 6) readonly buffer CurrentFrontierBuffer { FrontierNode current_frontier[]; };
layout(std430, binding = 7) buffer NextFrontierBuffer { FrontierNode next_frontier[]; };
layout(std430, binding = 8) buffer ControlBuffer {
    Control control;
#ifdef GPU_PAINT_COPY_BIRTH_DIAGNOSTIC
    // Private diagnostic storage only: copy events, wrap, schema, reserved.
    uvec4 copy_birth_diagnostic;
#endif
};
layout(std430, binding = 11) buffer HistoryFacetHeadBuffer {
    uint facet_history_head[];
};
layout(std430, binding = 12) buffer HistoryNodeBuffer {
    // x=segment index, y=next history node, z=exact fixed-root index.
    // w is reserved so every array element has an unambiguous 16-byte std430
    // stride on all GL 4.3 drivers.
    uvec4 history_nodes[];
};
// Packed root/page dirty bits for incremental Page validation. History patch
// dispatches temporarily bind their own raw patch payload at this binding.
layout(std430, binding = 13) buffer DispatchEvidenceBuffer {
    uint dispatch_evidence_words[];
};
#define page_dirty_bitmap_words dispatch_evidence_words

uniform uint u_mode;
// Host verifies the initializer before admitting any working transaction.
// Must match kGpuPaintPersistentHierarchyWorkingAbiVersion on the host.
uniform uint u_working_abi_version = 20u;
uniform uint u_suspend_work_cursor = 1u;
// An archived parent keeps only a bounded block cache after its root metadata.
// The virtual block table precedes the cached payload; zero keeps the old ABI
// layout for ordinary resident parents.
uniform uint u_parent_archive_block_count;
uniform uint u_segment_count;
uniform uint u_fixed_root_count;
uniform uint u_frontier_capacity;
uniform uint u_target_state;
uniform uint u_max_cell_visits;
uniform uint u_max_segment_cell_tests;
// 0: linear; 1: indexed full replay; 2: indexed full and incremental.
uniform uint u_history_indexed;
uniform uint u_height_history_complete = 0u;
uniform uint u_applied_segment_count;
// Incremental validation checks new allocations and mutated seed pages.
uniform uint u_incremental_validation;
uniform uint u_seed_root_override_count;
uniform uint u_seed_page_allocation_count;
uniform uint u_dirty_root_word_count;
uniform uint u_dirty_page_word_count;
uniform uint u_history_patch_count;
uniform uint u_rebase_removed_segment_count;
uniform uint u_indexed_mode_base;
uniform uint u_indexed_mode_end;
uniform uint u_rebase_removed_root_count;
uniform uint u_rebase_segment_count;
uniform uint u_rebase_history_node_count;
uniform uint u_source_page_capacity;
uniform uint u_base_page_capacity;
uniform uint u_base_implicit_default_roots;
uniform uint u_root_override_capacity;
uniform uint u_override_page_capacity;
uniform uint u_parent_enabled;
uniform uint u_parent_root_override_capacity;
uniform uint u_parent_root_override_count;
uniform uint u_parent_override_page_count;
uniform uint u_checkpoint_root_override_count;
uniform uint u_checkpoint_root_override_capacity;
uniform uint u_checkpoint_override_page_count;
uniform uint u_checkpoint_base_page_capacity;
uniform usamplerBuffer u_base_root_buffer;
uniform usamplerBuffer u_base_child_buffer;
uniform usamplerBuffer u_base_slot_buffer;
uniform usamplerBuffer u_checkpoint_cow_buffer;
uniform usamplerBuffer u_parent_cow_buffer;

const uint COW_NODE_WORDS = 4u;
const uint COW_CHILD_WORDS = 16u;
const uint COW_PAGE_WORDS = 20u;

uint cow_root_facet_offset()
{
    return header.root_count;
}

uint cow_root_node_offset()
{
    return header.root_count + u_root_override_capacity;
}

uint cow_page_offset()
{
    return cow_root_node_offset() + u_root_override_capacity * COW_NODE_WORDS;
}

uint cow_root_node_word(uint override_index)
{
    return cow_root_node_offset() + override_index * COW_NODE_WORDS;
}

uint cow_page_word(uint local_slot)
{
    return cow_page_offset() + local_slot * COW_PAGE_WORDS;
}

U64 u64_zero() { return U64(0u, 0u); }

U64 u64_add(U64 lhs, U64 rhs)
{
    uint lo = lhs.lo + rhs.lo;
    return U64(lo, lhs.hi + rhs.hi + (lo < lhs.lo ? 1u : 0u));
}

bool u64_less_equal(U64 lhs, U64 rhs)
{
    return lhs.hi < rhs.hi || (lhs.hi == rhs.hi && lhs.lo <= rhs.lo);
}

bool u64_greater(U64 lhs, U64 rhs)
{
    return lhs.hi > rhs.hi || (lhs.hi == rhs.hi && lhs.lo > rhs.lo);
}

U64 u64_multiply(uint lhs, uint rhs)
{
    uint lhs0 = lhs & 0xffffu, lhs1 = lhs >> 16u;
    uint rhs0 = rhs & 0xffffu, rhs1 = rhs >> 16u;
    uint p00 = lhs0 * rhs0, p01 = lhs0 * rhs1;
    uint p10 = lhs1 * rhs0, p11 = lhs1 * rhs1;
    uint middle = (p00 >> 16u) + (p01 & 0xffffu) + (p10 & 0xffffu);
    return U64((p00 & 0xffffu) | (middle << 16u),
               p11 + (p01 >> 16u) + (p10 >> 16u) + (middle >> 16u));
}

U64 u64_sub(U64 lhs, U64 rhs)
{
    uint lo = lhs.lo - rhs.lo;
    return U64(lo, lhs.hi - rhs.hi - (lhs.lo < rhs.lo ? 1u : 0u));
}

U64 u64_shift_right_one(U64 value)
{
    return U64((value.lo >> 1u) | (value.hi << 31u), value.hi >> 1u);
}

U64 u64_min(U64 lhs, U64 rhs) { return u64_less_equal(lhs, rhs) ? lhs : rhs; }
U64 u64_max(U64 lhs, U64 rhs) { return u64_less_equal(lhs, rhs) ? rhs : lhs; }

uint signed_magnitude(int value) { return value < 0 ? uint(-value) : uint(value); }
U64 square_signed(int value)
{
    uint magnitude = signed_magnitude(value);
    return u64_multiply(magnitude, magnitude);
}

ivec3 midpoint(ivec3 lhs, ivec3 rhs) { return (lhs + rhs) / 2; }

uint path_child(FrontierNode node, uint depth)
{
    uint bit = depth * 2u;
    return bit < 32u ? (node.path_lo >> bit) & 3u :
                       (node.path_hi >> (bit - 32u)) & 3u;
}

void set_path_child(inout FrontierNode node, uint depth, uint child)
{
    uint bit = depth * 2u;
    if (bit < 32u)
        node.path_lo |= (child & 3u) << bit;
    else
        node.path_hi |= (child & 3u) << (bit - 32u);
}

uint subdivision_arity(uint split) { return split == 0u ? 4u : (split < 4u ? 2u : 3u); }

uvec3 ancestor_splits;
uint ancestor_split(uint depth)
{
    uint bit = depth * 3u, index = bit / 32u, shift = bit % 32u;
    uint code = ancestor_splits[index] >> shift;
    if (shift > 29u) code |= ancestor_splits[index + 1u] << (32u - shift);
    return code & 7u;
}

void refine_triangle(uint split, uint child, inout ivec3 a, inout ivec3 b, inout ivec3 c)
{
    uint special = split == 0u ? 0u : (split - 1u) % 3u;
    ivec3 old_a = a, old_b = b;
    if (special == 1u) { a = b; b = c; c = old_a; }
    if (special == 2u) { a = c; b = old_a; c = old_b; }
    ivec3 ab = midpoint(a, b), bc = midpoint(b, c), ca = midpoint(c, a);
    if (split != 0u && split < 4u) {
        if (child == 0u) c = bc;
        else { old_a = a; a = bc; b = c; c = old_a; }
    } else if (child == 0u) { b = ab; c = ca; }
    else if (split >= 4u) {
        if (child == 1u) { a = ab; c = ca; }
        else { a = b; b = c; c = ca; }
    } else if (child == 1u) { a = ab; c = bc; }
    else if (child == 2u) { a = bc; b = c; c = ca; }
    else { a = ab; b = bc; c = ca; }
}

bool find_segment_root_index(Segment segment, uint facet_id, out uint root_index)
{
    if (segment.root_offset > u_fixed_root_count ||
        segment.root_count > u_fixed_root_count - segment.root_offset ||
        u_fixed_root_count > uint(fixed_roots.length()))
        return false;
    uint low = segment.root_offset;
    uint high = segment.root_offset + segment.root_count;
    while (low < high) {
        uint middle_index = low + (high - low) / 2u;
        uint middle_facet = fixed_roots[middle_index].facet_id;
        if (middle_facet < facet_id)
            low = middle_index + 1u;
        else
            high = middle_index;
    }
    if (low >= segment.root_offset + segment.root_count ||
        fixed_roots[low].facet_id != facet_id)
        return false;
    root_index = low; // Lower bound also selects the first packed facet head.
    return true;
}
bool valid_root_clip(FixedRoot root)
{
    return root.clip_enabled <= 1u &&
        all(greaterThanEqual(root.clip_distance, ivec3(-134217727))) &&
        all(lessThanEqual(root.clip_distance, ivec3(134217727))) &&
        (root.clip_enabled != 0u || all(equal(root.clip_distance, ivec3(0))));
}
bool find_segment_root(Segment segment, uint facet_id, out FixedRoot root)
{
    uint root_index = 0u;
    if (!find_segment_root_index(segment, facet_id, root_index)) return false;
    root = fixed_roots[root_index];
    return root.reserved0 == 0u && root.reserved1 == 0u && valid_root_clip(root);
}

uint region_morton_lo(uint path)
{
    path = (path << 16u) | (path >> 16u);
    path = ((path & 0x00ff00ffu) << 8u) | ((path & 0xff00ff00u) >> 8u);
    path = ((path & 0x0f0f0f0fu) << 4u) | ((path & 0xf0f0f0f0u) >> 4u);
    return ((path & 0x33333333u) << 2u) | ((path & 0xccccccccu) >> 2u);
}
bool region_path_interval(uint path, uint high_path, uint depth, out uvec2 interval)
{
    if (depth > REGION_MAX_LEVEL || high_path != 0u ||
        (depth < REGION_MAX_LEVEL && (path >> (depth * 2u)) != 0u))
        return false;
    uint suffix = depth == 0u ? 0xffffffffu : depth == REGION_MAX_LEVEL ? 0u :
        (1u << (32u - depth * 2u)) - 1u;
    uint low = region_morton_lo(path);
    interval = uvec2(low, low | suffix);
    return true;
}
bool region_root_interval(FixedRoot root, out uvec2 interval)
{
    if (root.a.x < 0 || root.a.x > 65535 || root.a.y < 0 || root.a.y > 65535 ||
        root.a.z != 0 || root.b.x != 0 || root.b.y < 0 ||
        root.b.z < 0 || uint(root.b.z) > MAX_MATERIAL_STATE || root.c.x < 0 ||
        root.c.x == 1 || uint(root.c.x) > REGION_CELLS_PER_SPAN ||
        root.c.y != 0 || root.c.z != 0 || root.reserved0 != 0u || root.reserved1 != 0u ||
        root.clip_enabled != 0u || !valid_root_clip(root))
        return false;
    return region_path_interval(uint(root.a.x) | (uint(root.a.y) << 16u),
        0u, uint(root.b.y), interval);
}
bool region_span_member(uint head_index, uint member, uint facet_id,
    out FixedRoot root, out uvec2 interval)
{
    root = fixed_roots[head_index + member];
    return root.facet_id == facet_id && (member == 0u || root.c.x == 0) &&
        region_root_interval(root, interval);
}
// The host proves contiguous, sorted, prefix-free spans before upload. Each
// query checks its bounded head and accessed members, then uses a binary search
// in normalized dyadic intervals instead of replaying a descriptor per cell.
bool classify_region_span(Segment segment, uint head_index, FrontierNode frontier,
    out uint relation, out uint target)
{
    relation = RELATION_OUTSIDE;
    target = 0u;
    if (segment.root_offset > u_fixed_root_count ||
        segment.root_count > u_fixed_root_count - segment.root_offset ||
        u_fixed_root_count > uint(fixed_roots.length()) ||
        head_index < segment.root_offset || head_index >= segment.root_offset + segment.root_count)
        return false;
    FixedRoot head = fixed_roots[head_index];
    uvec2 first, cell;
    if (head.facet_id != frontier.facet_id || !region_root_interval(head, first) ||
        !region_path_interval(frontier.path_lo, frontier.path_hi, frontier.level, cell))
        return false;
    uint count = head.c.x == 0 ? 1u : uint(head.c.x);
    if (count > segment.root_offset + segment.root_count - head_index)
        return false;
    FixedRoot last_root;
    uvec2 last;
    if (!region_span_member(head_index, count - 1u, head.facet_id, last_root, last) ||
        (count > 1u && first.y >= last.x))
        return false;
    if (cell.y < first.x || cell.x > last.y) return true;
    uint low = 0u, high = count;
    while (low < high) {
        uint mid = low + (high - low) / 2u;
        FixedRoot member_root;
        uvec2 member;
        if (!region_span_member(head_index, mid, head.facet_id, member_root, member)) return false;
        if (member.x <= cell.x) low = mid + 1u;
        else high = mid;
    }
    if (low != 0u) {
        FixedRoot member_root;
        uvec2 member;
        if (!region_span_member(head_index, low - 1u, head.facet_id, member_root, member)) return false;
        if (member.y >= cell.y) {
            relation = RELATION_INSIDE;
            target = uint(member_root.b.z);
            return true;
        }
        if (member.y >= cell.x) {
            relation = RELATION_BOUNDARY;
            return true;
        }
    }
    if (low < count) {
        FixedRoot member_root;
        uvec2 member;
        if (!region_span_member(head_index, low, head.facet_id, member_root, member)) return false;
        if (member.x <= cell.y) relation = RELATION_BOUNDARY;
    }
    return true;
}

void cell_triangle(FixedRoot root, FrontierNode node,
                   out ivec3 a, out ivec3 b, out ivec3 c)
{
    a = root.a; b = root.b; c = root.c;
    for (uint depth = 0u; depth < node.level; ++depth)
        refine_triangle(ancestor_split(depth), path_child(node, depth), a, b, c);
}

// Root-first interpolation keeps the same dyadic geometry in ordinary and
// ordered/FULL_REPLAY execution. Inactive roots retain the original predicate.
ivec3 cell_clip_distances(FixedRoot root, FrontierNode node)
{
    if (root.clip_enabled == 0u) return ivec3(-134217727);
    ivec3 a = ivec3(root.clip_distance.x, 0, 0);
    ivec3 b = ivec3(root.clip_distance.y, 0, 0);
    ivec3 c = ivec3(root.clip_distance.z, 0, 0);
    for (uint depth = 0u; depth < node.level; ++depth)
        refine_triangle(ancestor_split(depth), path_child(node, depth), a, b, c);
    return ivec3(a.x, b.x, c.x);
}

U64 point_segment_distance_squared(ivec3 point, Segment segment)
{
    int dx = 0;
    if (point.x < 0)
        dx = -point.x;
    else if (point.x > segment.brush_end_q)
        dx = point.x - segment.brush_end_q;
    U64 result = u64_add(square_signed(dx), square_signed(point.y));
    if (segment.relation_dimensions == 3u)
        result = u64_add(result, square_signed(point.z));
    return result;
}

int interval_distance_to_zero(int low, int high)
{
    if (high < 0) return -high;
    if (low > 0) return low;
    return 0;
}

U64 triangle_aabb_segment_distance_squared(
    ivec3 a, ivec3 b, ivec3 c, Segment segment)
{
    ivec3 low = min(a, min(b, c));
    ivec3 high = max(a, max(b, c));
    int dx = 0;
    if (high.x < 0)
        dx = -high.x;
    else if (low.x > segment.brush_end_q)
        dx = low.x - segment.brush_end_q;
    U64 result = u64_add(square_signed(dx),
        square_signed(interval_distance_to_zero(low.y, high.y)));
    if (segment.relation_dimensions == 3u)
        result = u64_add(result,
            square_signed(interval_distance_to_zero(low.z, high.z)));
    return result;
}

U64 edge_distance_squared(ivec3 lhs, ivec3 rhs)
{
    ivec3 difference = lhs - rhs;
    return u64_add(u64_add(square_signed(difference.x),
                           square_signed(difference.y)),
                   square_signed(difference.z));
}

// Only edges outside the frozen full-XYZ precision bound may be split.
uint choose_subdivision(ivec3 a, ivec3 b, ivec3 c, uint limit)
{
    U64 bound = u64_multiply(limit, limit);
    uint mask = (u64_greater(edge_distance_squared(b,c), bound) ? 1u : 0u) |
                (u64_greater(edge_distance_squared(c,a), bound) ? 2u : 0u) |
                (u64_greater(edge_distance_squared(a,b), bound) ? 4u : 0u);
    if (mask == 7u) return 0u;
    if (mask == 0u) return 7u;
    if ((mask & (mask-1u)) == 0u) return 1u + uint(findLSB(mask));
    return 4u + uint(findLSB(7u ^ mask));
}

U64 max_edge_squared(ivec3 a, ivec3 b, ivec3 c)
{
    U64 result = edge_distance_squared(a, b);
    U64 candidate = edge_distance_squared(b, c);
    if (u64_greater(candidate, result)) result = candidate;
    candidate = edge_distance_squared(c, a);
    if (u64_greater(candidate, result)) result = candidate;
    return result;
}

bool cell_bernstein_distance_bounds(ivec3 a, ivec3 b, ivec3 c,
                                    Segment segment, out U64 lower,
                                    out U64 upper);

uint classify_triangle(ivec3 a, ivec3 b, ivec3 c, ivec3 clip, Segment segment)
{
    if (segment.operation == 1u) {
        int lo = min(a.z, min(b.z, c.z));
        int hi = max(a.z, max(b.z, c.z));
        if (hi < -int(segment.outside_radius_q) || lo > int(segment.outside_radius_q))
            return RELATION_OUTSIDE;
        if (segment.inside_proof_enabled != 0u &&
            lo >= -int(segment.inside_radius_q) && hi <= int(segment.inside_radius_q))
            return RELATION_INSIDE;
        return RELATION_BOUNDARY;
    }
    int clip_error = int(segment.max_lod + 2u);
    if (min(clip.x, min(clip.y, clip.z)) > clip_error) return RELATION_OUTSIDE;
    bool clip_inside = max(clip.x, max(clip.y, clip.z)) <= -clip_error;
    U64 da = point_segment_distance_squared(a, segment);
    U64 db = point_segment_distance_squared(b, segment);
    U64 dc = point_segment_distance_squared(c, segment);
    U64 maximum = da;
    if (u64_greater(db, maximum)) maximum = db;
    if (u64_greater(dc, maximum)) maximum = dc;
    if (clip_inside && segment.inside_proof_enabled != 0u &&
        u64_less_equal(maximum,
            u64_multiply(segment.inside_radius_q, segment.inside_radius_q)))
        return RELATION_INSIDE;
    U64 outside = triangle_aabb_segment_distance_squared(a, b, c, segment);
    U64 bernstein_lower;
    U64 bernstein_upper;
    if (cell_bernstein_distance_bounds(
            a, b, c, segment, bernstein_lower, bernstein_upper))
        outside = u64_max(outside, bernstein_lower);
    return u64_greater(outside,
        u64_multiply(segment.outside_radius_q, segment.outside_radius_q)) ?
        RELATION_OUTSIDE : RELATION_BOUNDARY;
}

ivec3 coverage_sample(uint index)
{
    switch (index) {
    case 0u:  return ivec3(2,3,3);
    case 1u:  return ivec3(4,2,2);
    case 2u:  return ivec3(2,4,2);
    case 3u:  return ivec3(2,2,4);
    case 4u:  return ivec3(4,3,1);
    case 5u:  return ivec3(4,1,3);
    case 6u:  return ivec3(3,4,1);
    case 7u:  return ivec3(3,1,4);
    case 8u:  return ivec3(1,4,3);
    case 9u:  return ivec3(1,3,4);
    case 10u: return ivec3(5,2,1);
    case 11u: return ivec3(5,1,2);
    case 12u: return ivec3(2,5,1);
    case 13u: return ivec3(2,1,5);
    case 14u: return ivec3(1,5,2);
    default:  return ivec3(1,2,5);
    }
}

bool point_inside_coverage(ivec3 point, Segment segment)
{
    if (segment.operation == 1u)
        return uint(abs(point.z)) <= segment.coverage_radius_q;
    int dx = point.x < 0 ? point.x :
        (point.x > segment.brush_end_q ? point.x - segment.brush_end_q : 0);
    U64 squared = u64_add(square_signed(dx), square_signed(point.y));
    if (segment.relation_dimensions == 3u)
        squared = u64_add(squared, square_signed(point.z));
    return u64_less_equal(squared,
        u64_multiply(segment.coverage_radius_q, segment.coverage_radius_q));
}

uint coverage_mask(ivec3 a, ivec3 b, ivec3 c, ivec3 clip, Segment segment)
{
    uint mask = 0u;
    for (uint sample_index = 0u; sample_index < segment.sample_count; ++sample_index) {
        ivec3 w = coverage_sample(sample_index);
        ivec3 point = (w.x * a + w.y * b + w.z * c) / int(SAMPLE_DENOMINATOR);
        if (w.x * clip.x + w.y * clip.y + w.z * clip.z <= 0 &&
            point_inside_coverage(point, segment))
            mask |= 1u << sample_index;
    }
    return mask;
}

bool coverage_mask_reaches_target(uint mask, uint sample_count,
                                  uint error_bound, uint threshold)
{
    uint inside_count = uint(bitCount(mask));
    uint coverage =
        (inside_count * 65535u + sample_count / 2u) / sample_count;
    uint lower_bound = coverage > error_bound ? coverage - error_bound : 0u;
    return lower_bound >= threshold;
}

Node read_base_root(uint facet_id)
{
    int word = u_base_implicit_default_roots != 0u ? 0 :
        int(facet_id * COW_NODE_WORDS);
    return Node(texelFetch(u_base_root_buffer, word).r,
                texelFetch(u_base_root_buffer, word + 1).r,
                uvec2(texelFetch(u_base_root_buffer, word + 2).r,
                      texelFetch(u_base_root_buffer, word + 3).r));
}

Node read_cow_node(uint word)
{
    return Node(cow_words[word], cow_words[word + 1u],
                uvec2(cow_words[word + 2u], cow_words[word + 3u]));
}

uint checkpoint_root_facet_offset()
{
    return header.root_count;
}

uint checkpoint_root_node_offset()
{
    return header.root_count + u_checkpoint_root_override_capacity;
}

uint checkpoint_page_offset()
{
    return checkpoint_root_node_offset() +
           u_checkpoint_root_override_capacity * COW_NODE_WORDS;
}

uint parent_root_node_offset()
{
    return header.root_count + u_parent_root_override_capacity;
}

uint parent_page_offset()
{
    return header.root_count +
           u_parent_root_override_capacity * (1u + COW_NODE_WORDS);
}

uint parent_payload_word(uint local_page, uint field)
{
    uint words = uint(textureSize(u_parent_cow_buffer));
    if (field > COW_CHILD_WORDS || local_page >= u_parent_override_page_count ||
        header.root_count > words ||
        u_parent_root_override_capacity > (words - header.root_count) / 5u)
        return SLOT_INVALID;
    uint begin = parent_page_offset();
    uint available = words - begin;
    if (u_parent_archive_block_count == 0u) {
        // Flat compatibility storage is bounded by its actual signed TBO size.
        if (available < field + COW_NODE_WORDS ||
            local_page > (available - field - COW_NODE_WORDS) / COW_PAGE_WORDS)
            return SLOT_INVALID;
        return begin + local_page * COW_PAGE_WORDS + field;
    }
    // Never multiply a virtual page handle by COW_PAGE_WORDS. Its unsigned
    // block identity selects a bounded resident slot before texel arithmetic.
    uint block = local_page / 4096u;
    if (u_parent_archive_block_count > available || block >= u_parent_archive_block_count)
        return SLOT_INVALID;
    uint resident = texelFetch(u_parent_cow_buffer, int(begin + block)).r;
    available -= u_parent_archive_block_count;
    if (resident >= available / 81920u)
        return SLOT_INVALID;
    return begin + u_parent_archive_block_count + resident * 81920u +
           (local_page % 4096u) * COW_PAGE_WORDS + field;
}

Node read_parent_node(uint word)
{
    // This function also reads the root metadata region; payload callers must
    // translate their Page handle first, never pass a flattened virtual word.
    uint words = uint(textureSize(u_parent_cow_buffer));
    if (words < COW_NODE_WORDS || word > words - COW_NODE_WORDS) {
        atomicOr(control.error_flags, ERROR_INVALID_NODE);
        return Node(STATE_INVALID, 0u, uvec2(SLOT_INVALID, 0u));
    }
    return Node(texelFetch(u_parent_cow_buffer, int(word)).r,
                texelFetch(u_parent_cow_buffer, int(word + 1u)).r,
                uvec2(texelFetch(u_parent_cow_buffer,
                                 int(word + 2u)).r,
                      texelFetch(u_parent_cow_buffer,
                                 int(word + 3u)).r));
}

Node read_parent_child(uint local_page, uint child)
{
    if (child >= 4u) {
        atomicOr(control.error_flags, ERROR_INVALID_NODE);
        return Node(STATE_INVALID, 0u, uvec2(SLOT_INVALID, 0u));
    }
    return read_parent_node(parent_payload_word(local_page, child * COW_NODE_WORDS));
}

bool parent_page_local(uint slot, out uint local_slot)
{
    if (u_parent_enabled == 0u || slot < u_source_page_capacity ||
        slot >= u_base_page_capacity)
        return false;
    local_slot = slot - u_source_page_capacity;
    return local_slot < u_parent_override_page_count;
}

Node read_checkpoint_node(uint word)
{
    return Node(texelFetch(u_checkpoint_cow_buffer, int(word)).r,
                texelFetch(u_checkpoint_cow_buffer, int(word + 1u)).r,
                uvec2(texelFetch(u_checkpoint_cow_buffer,
                                 int(word + 2u)).r,
                      texelFetch(u_checkpoint_cow_buffer,
                                 int(word + 3u)).r));
}

Node read_checkpoint_root_node(uint override_index)
{
    return read_checkpoint_node(checkpoint_root_node_offset() +
                                override_index * COW_NODE_WORDS);
}

Node read_checkpoint_child_node(uint slot, uint child)
{
    if (slot >= u_checkpoint_base_page_capacity) {
        uint local_slot = slot - u_checkpoint_base_page_capacity;
        return read_checkpoint_node(checkpoint_page_offset() +
                                    local_slot * COW_PAGE_WORDS +
                                    child * COW_NODE_WORDS);
    }
    uint parent_local_slot = slot - u_source_page_capacity;
    return read_parent_child(parent_local_slot, child);
}

void write_cow_node(uint word, Node node)
{
    cow_words[word] = node.state;
    cow_words[word + 1u] = node.tag;
    cow_words[word + 2u] = node.child.x;
    cow_words[word + 3u] = node.child.y;
}

bool override_root_index(uint facet_id, out uint override_index)
{
    if (facet_id >= header.root_count)
        return false;
    override_index = cow_words[facet_id];
    return override_index < min(header.reserved2, u_root_override_capacity) &&
           cow_words[cow_root_facet_offset() + override_index] == facet_id;
}

bool parent_override_root_index(uint facet_id, out uint override_index)
{
    if (u_parent_enabled == 0u || facet_id >= header.root_count)
        return false;
    override_index = texelFetch(u_parent_cow_buffer, int(facet_id)).r;
    return override_index < min(u_parent_root_override_count,
                                u_parent_root_override_capacity) &&
        texelFetch(u_parent_cow_buffer,
                   int(header.root_count + override_index)).r == facet_id;
}

Node read_effective_root(uint facet_id)
{
    uint override_index = 0u;
    if (override_root_index(facet_id, override_index))
        return read_cow_node(cow_root_node_word(override_index));
    if (parent_override_root_index(facet_id, override_index))
        return read_parent_node(parent_root_node_offset() +
                                override_index * COW_NODE_WORDS);
    return read_base_root(facet_id);
}

bool ensure_root_override(uint facet_id, out uint override_index)
{
    if (override_root_index(facet_id, override_index))
        return true;
    override_index = atomicAdd(header.reserved2, 1u);
    if (override_index >= u_root_override_capacity) {
        atomicOr(control.overflow_flags, OVERFLOW_COW_OVERRIDE);
        return false;
    }
    cow_words[cow_root_facet_offset() + override_index] = facet_id;
    write_cow_node(cow_root_node_word(override_index),
                   read_effective_root(facet_id));
    memoryBarrierBuffer();
    atomicExchange(cow_words[facet_id], override_index);
    return true;
}

bool override_page_local(uint slot, out uint local_slot)
{
    if (slot < u_base_page_capacity)
        return false;
    local_slot = slot - u_base_page_capacity;
    return local_slot < u_override_page_capacity;
}

PoolSlot read_pool_slot(uint slot)
{
    if (slot < u_source_page_capacity) {
        int word = int(slot * 4u);
        return PoolSlot(texelFetch(u_base_slot_buffer, word).r,
                        texelFetch(u_base_slot_buffer, word + 1).r,
                        texelFetch(u_base_slot_buffer, word + 2).r,
                        texelFetch(u_base_slot_buffer, word + 3).r);
    }
    uint parent_local_slot = 0u;
    if (parent_page_local(slot, parent_local_slot)) {
        uint word = parent_payload_word(parent_local_slot, COW_CHILD_WORDS);
        if (word == SLOT_INVALID) {
            atomicOr(control.error_flags, ERROR_INVALID_NODE);
            return PoolSlot(SLOT_INVALID, 0u, 0u, 0u);
        }
        return PoolSlot(texelFetch(u_parent_cow_buffer, int(word)).r,
                        texelFetch(u_parent_cow_buffer, int(word + 1u)).r,
                        texelFetch(u_parent_cow_buffer, int(word + 2u)).r,
                        texelFetch(u_parent_cow_buffer, int(word + 3u)).r);
    }
    uint local_slot = slot - u_base_page_capacity;
    uint word = cow_page_word(local_slot) + COW_CHILD_WORDS;
    return PoolSlot(cow_words[word], cow_words[word + 1u],
                    cow_words[word + 2u], cow_words[word + 3u]);
}

Node read_child_node(uint slot, uint child)
{
    if (slot < u_source_page_capacity) {
        int word = int(slot * COW_CHILD_WORDS + child * COW_NODE_WORDS);
        return Node(texelFetch(u_base_child_buffer, word).r,
                    texelFetch(u_base_child_buffer, word + 1).r,
                    uvec2(texelFetch(u_base_child_buffer, word + 2).r,
                          texelFetch(u_base_child_buffer, word + 3).r));
    }
    uint parent_local_slot = 0u;
    if (parent_page_local(slot, parent_local_slot))
        return read_parent_child(parent_local_slot, child);
    uint local_slot = slot - u_base_page_capacity;
    return read_cow_node(cow_page_word(local_slot) + child * COW_NODE_WORDS);
}

bool read_node(FrontierNode frontier, out Node node)
{
    if (frontier.node_kind == PARENT_ROOT) {
        if (frontier.node_index >= header.root_count ||
            frontier.node_index != frontier.facet_id)
            return false;
        node = read_effective_root(frontier.facet_id);
        return true;
    }
    if (frontier.node_kind != PARENT_CHILD_NODE ||
        frontier.node_index >= header.page_capacity * 4u)
        return false;
    uint slot = frontier.node_index / 4u;
    PoolSlot pool_slot = read_pool_slot(slot);
    if ((pool_slot.state & RESIDENCY_MASK) != RESIDENCY_READY ||
        pool_slot.generation != frontier.node_generation)
        return false;
    node = read_child_node(slot, frontier.node_index & 3u);
    return true;
}

// The path ordinals alone do not determine geometry. Resolve the immutable
// ancestor choices once for all history predicates evaluated by this invocation.
bool capture_ancestor_splits(FrontierNode frontier)
{
    ancestor_splits = uvec3(0u);
    if (frontier.level == 0u) return true;
    Node node = read_effective_root(frontier.facet_id);
    for (uint depth = 0u; depth < frontier.level; ++depth) {
        uint split = (node.tag >> 3u) & 7u;
        uint child = path_child(frontier, depth);
        if ((node.tag & RESIDENCY_MASK) != RESIDENCY_READY || split == 7u ||
            child >= subdivision_arity(split) || node.child.x >= header.page_capacity) return false;
        PoolSlot slot = read_pool_slot(node.child.x);
        if ((slot.state & RESIDENCY_MASK) != RESIDENCY_READY || slot.generation != node.child.y) return false;
        uint bit = depth * 3u, index = bit / 32u, shift = bit % 32u;
        ancestor_splits[index] |= split << shift;
        if (shift > 29u) ancestor_splits[index + 1u] |= split >> (32u-shift);
        if (depth + 1u == frontier.level)
            return frontier.node_index == node.child.x * 4u + child && frontier.node_generation == node.child.y;
        node = read_child_node(node.child.x, child);
    }
    return false;
}

bool mutable_node_word(FrontierNode frontier, out uint word)
{
    if (frontier.node_kind == PARENT_ROOT) {
        uint override_index = 0u;
        if (!ensure_root_override(frontier.facet_id, override_index))
            return false;
        if (u_incremental_validation != 0u) {
            uint dirty_word = override_index >> 5u;
            if (dirty_word >= u_dirty_root_word_count ||
                dirty_word >= uint(page_dirty_bitmap_words.length())) {
                atomicOr(control.error_flags, ERROR_INVALID_ROOT);
                return false;
            }
            atomicOr(page_dirty_bitmap_words[dirty_word],
                     1u << (override_index & 31u));
        }
        word = cow_root_node_word(override_index);
        return true;
    }
    if (frontier.node_kind != PARENT_CHILD_NODE) {
        atomicOr(control.error_flags, ERROR_INVALID_NODE);
        return false;
    }
    uint local_slot = 0u;
    if (!override_page_local(frontier.node_index / 4u, local_slot)) {
        atomicOr(control.error_flags, ERROR_INVALID_NODE);
        return false;
    }
    if (u_incremental_validation != 0u) {
        uint dirty_word = local_slot >> 5u;
        uint evidence_word = u_dirty_root_word_count + dirty_word;
        if (dirty_word >= u_dirty_page_word_count ||
            evidence_word >= uint(page_dirty_bitmap_words.length())) {
            atomicOr(control.error_flags, ERROR_INVALID_NODE);
            return false;
        }
        atomicOr(page_dirty_bitmap_words[evidence_word],
                 1u << (local_slot & 31u));
    }
    word = cow_page_word(local_slot) +
           (frontier.node_index & 3u) * COW_NODE_WORDS;
    return true;
}

bool compare_swap_node_tag(FrontierNode frontier, uint compare, uint value, out uint previous)
{
    uint word = 0u;
    // Allocation pressure already has its overflow flag. It is not a failed
    // CAS: no compare/exchange happened when the mutable address is unavailable.
    if (!mutable_node_word(frontier, word))
        return false;
    previous = atomicCompSwap(cow_words[word + 1u], compare, value);
    return true;
}

bool publish_node_ready(FrontierNode frontier, uint state, uvec2 handle,
                        uint tag)
{
    uint word = 0u;
    if (!mutable_node_word(frontier, word))
        return false;
    cow_words[word] = state;
    cow_words[word + 2u] = handle.x;
    cow_words[word + 3u] = handle.y;
    memoryBarrierBuffer();
    atomicExchange(cow_words[word + 1u], tag);
    return true;
}

bool write_node_tag(FrontierNode frontier, uint tag)
{
    uint word = 0u;
    if (!mutable_node_word(frontier, word))
        return false;
    cow_words[word + 1u] = tag;
    memoryBarrierBuffer();
    return true;
}
void write_uniform_state(FrontierNode frontier, uint target_state)
{
    Node before;
    if (!read_node(frontier, before)) {
        atomicOr(control.error_flags, ERROR_WDIAG_WRITE_READ);
        return;
    }
    uint old_residency = before.tag & RESIDENCY_MASK;
    if (old_residency != RESIDENCY_UNIFORM && old_residency != RESIDENCY_READY) {
        atomicOr(control.error_flags, ERROR_WDIAG_WRITE_RESIDENCY);
        return;
    }
    if (old_residency == RESIDENCY_UNIFORM && before.state == target_state &&
        all(equal(before.child, uvec2(SLOT_INVALID, GENERATION_INVALID))))
        return;
    Node after;
    after.state = target_state;
    after.tag = RESIDENCY_UNIFORM | NODE_FLAG_DIRTY | NODE_FLAG_OVERRIDE;
    after.child = uvec2(SLOT_INVALID, GENERATION_INVALID);
    if (!publish_node_ready(frontier, target_state,
                            uvec2(SLOT_INVALID, GENERATION_INVALID),
                            after.tag))
        return;
    atomicAdd(control.state_write_count, 1u);
    if (old_residency == RESIDENCY_READY)
        atomicAdd(control.uniform_override_count, 1u);
}

void write_uniform(FrontierNode frontier) { write_uniform_state(frontier, u_target_state); }

uint allocate_slot()
{
    uint local_slot = atomicAdd(header.allocation_cursor, 1u);
    if (local_slot >= u_override_page_capacity) {
        atomicOr(control.overflow_flags, OVERFLOW_COW_OVERRIDE);
        return SLOT_INVALID;
    }
    return u_base_page_capacity + local_slot;
}

void begin_override_page(uint local_slot)
{
    uint word = cow_page_word(local_slot) + COW_CHILD_WORDS;
    cow_words[word] = SLOT_INVALID;
    cow_words[word + 1u] = 1u;
    cow_words[word + 2u] = RESIDENCY_ALLOCATING;
    cow_words[word + 3u] = 0u;
}

void finish_override_page(uint local_slot)
{
    memoryBarrierBuffer();
    atomicExchange(cow_words[cow_page_word(local_slot) +
                             COW_CHILD_WORDS + 2u], RESIDENCY_READY);
    memoryBarrierBuffer();
}

void count_override_page()
{
    atomicAdd(header.allocation_count, 1u);
    atomicAdd(control.allocation_count, 1u);
}

// P2-B checkpoint pairs keep the source's global virtual page handle in
// node_index and the compact destination-local page in node_generation. The
// global handle can identify either the immutable shared base or the READY
// delta without a seed copy or an old-to-new hash table.
bool checkpoint_enqueue_page(uint source_slot, uint level,
                             out uint destination_slot)
{
    destination_slot = SLOT_INVALID;
    bool source_is_parent = u_parent_enabled != 0u &&
        source_slot >= u_source_page_capacity &&
        source_slot < u_checkpoint_base_page_capacity &&
        source_slot - u_source_page_capacity < u_parent_override_page_count;
    bool source_is_primary = source_slot >= u_checkpoint_base_page_capacity &&
        source_slot - u_checkpoint_base_page_capacity <
            u_checkpoint_override_page_count;
    if (!source_is_parent && !source_is_primary) {
        atomicOr(control.error_flags, ERROR_INVALID_NODE);
        return false;
    }
    uint slot = allocate_slot();
    if (slot == SLOT_INVALID)
        return false;
    uint destination_local_slot = slot - u_base_page_capacity;
    atomicAdd(header.allocation_count, 1u);
    atomicAdd(control.allocation_count, 1u);

    uint frontier_index = atomicAdd(control.next_count, 1u);
    if (frontier_index >= u_frontier_capacity) {
        atomicOr(control.overflow_flags, OVERFLOW_FRONTIER);
        return false;
    }
    FrontierNode pair;
    pair.facet_id = 0u;
    pair.level = level;
    pair.path_lo = 0u;
    pair.path_hi = 0u;
    pair.node_kind = PARENT_CHILD_NODE;
    pair.node_index = source_slot;
    pair.node_generation = destination_local_slot;
    pair.reserved = 0u;
    pair.history_cursor = SLOT_INVALID;
    pair.union_mask = 0u;
    pair.categorical_threshold_u16 = 0u;
    pair.error_bound_u16 = 0u;
    pair.sample_count = 0u;
    pair.deepest_max_lod = 0u;
    pair.accumulation_flags = 0u;
    pair.reserved1 = 0u;
    pair.pending_new_mask = 0u;
    pair.child_new_mask = 0u;
    pair.birth_replay_end = 0u;
    pair.child_birth_replay_end = 0u;
    pair.virtual_residency_and_progress = 0u;
    pair.virtual_coverage_mask = 0u;
    pair.pending_new_mask_hi = 0u;
    pair.child_new_mask_hi = 0u;
    next_frontier[frontier_index] = pair;
    destination_slot = slot;
    return true;
}

bool checkpoint_remap_node(inout Node node, uint child_level)
{
    uint residency = node.tag & RESIDENCY_MASK;
    if (residency == RESIDENCY_UNIFORM)
        return (node.state <= MAX_MATERIAL_STATE || node.state == STATE_INHERITED) &&
               all(equal(node.child,
                         uvec2(SLOT_INVALID, GENERATION_INVALID)));
    if (residency != RESIDENCY_READY || node.state != STATE_INVALID ||
        node.child.y == GENERATION_INVALID) {
        atomicOr(control.error_flags, ERROR_INVALID_NODE);
        return false;
    }
    // Phase-0 pages retain their handles. Every override page, regardless of
    // whether it belongs to the shared base or READY delta, is flattened into
    // the new standalone checkpoint image.
    if (node.child.x < u_source_page_capacity)
        return true;
    uint destination_slot = SLOT_INVALID;
    if (!checkpoint_enqueue_page(node.child.x, child_level,
                                 destination_slot))
        return false;
    node.child = uvec2(destination_slot, 1u);
    return true;
}

bool checkpoint_source_override_root_index(
    uint facet_id, out uint override_index)
{
    if (facet_id >= header.root_count)
        return false;
    override_index = texelFetch(u_checkpoint_cow_buffer, int(facet_id)).r;
    return override_index < min(u_checkpoint_root_override_count,
                                u_checkpoint_root_override_capacity) &&
        texelFetch(u_checkpoint_cow_buffer,
                   int(checkpoint_root_facet_offset() + override_index)).r ==
            facet_id;
}

void checkpoint_copy_root(uint index)
{
    uint parent_count = u_parent_enabled != 0u ?
        min(u_parent_root_override_count,
            u_parent_root_override_capacity) : 0u;
    uint source_count = parent_count + u_checkpoint_root_override_count;
    if (index >= source_count)
        return;

    uint facet_id = SLOT_INVALID;
    Node node;
    if (index < parent_count) {
        facet_id = texelFetch(
            u_parent_cow_buffer, int(header.root_count + index)).r;
        uint local_override = 0u;
        // The child is newer than the immutable parent. A parent root hidden
        // by a local root must not be copied twice into the flat checkpoint.
        if (checkpoint_source_override_root_index(
                facet_id, local_override))
            return;
        node = read_parent_node(parent_root_node_offset() +
                                index * COW_NODE_WORDS);
    } else {
        uint local_index = index - parent_count;
        facet_id = texelFetch(
            u_checkpoint_cow_buffer,
            int(checkpoint_root_facet_offset() + local_index)).r;
        node = read_checkpoint_root_node(local_index);
    }
    if (facet_id >= header.root_count) {
        atomicOr(control.error_flags, ERROR_INVALID_ROOT);
        return;
    }
    if (!checkpoint_remap_node(node, 1u))
        return;
    uint destination_index = atomicAdd(header.reserved2, 1u);
    if (destination_index >= u_root_override_capacity) {
        atomicOr(control.overflow_flags, OVERFLOW_COW_OVERRIDE);
        return;
    }
    cow_words[cow_root_facet_offset() + destination_index] = facet_id;
    write_cow_node(cow_root_node_word(destination_index), node);
    memoryBarrierBuffer();
    atomicExchange(cow_words[facet_id], destination_index);
}

void checkpoint_copy_page(uint index)
{
    if (index >= control.current_count)
        return;
    FrontierNode pair = current_frontier[index];
    uint source_slot = pair.node_index;
    uint destination_local_slot = pair.node_generation;
    bool source_is_parent = u_parent_enabled != 0u &&
        source_slot >= u_source_page_capacity &&
        source_slot < u_checkpoint_base_page_capacity &&
        source_slot - u_source_page_capacity < u_parent_override_page_count;
    bool source_is_primary = source_slot >= u_checkpoint_base_page_capacity &&
        source_slot - u_checkpoint_base_page_capacity <
            u_checkpoint_override_page_count;
    if ((!source_is_parent && !source_is_primary) ||
        destination_local_slot >= u_override_page_capacity) {
        atomicOr(control.error_flags, ERROR_INVALID_NODE);
        return;
    }

    begin_override_page(destination_local_slot);
    uint destination_word = cow_page_word(destination_local_slot);
    for (uint child = 0u; child < 4u; ++child) {
        Node node = read_checkpoint_child_node(source_slot, child);
        if (!checkpoint_remap_node(node, pair.level + 1u))
            return;
        write_cow_node(destination_word + child * COW_NODE_WORDS, node);
    }
    finish_override_page(destination_local_slot);
}

bool ensure_children(FrontierNode frontier, inout uint split, out uint result_slot,
                     out uint result_generation)
{
    Node node;
    if (!read_node(frontier, node)) {
        atomicOr(control.error_flags, ERROR_WDIAG_CHILDREN_READ);
        return false;
    }
    uint residency = node.tag & RESIDENCY_MASK;
    if (residency == RESIDENCY_READY) {
        split = (node.tag >> 3u) & 7u;
        if (split == 7u) { atomicOr(control.error_flags, ERROR_INVALID_NODE); return false; }
        uint slot = node.child.x;
        uint generation = node.child.y;
        if (slot >= header.page_capacity || generation == GENERATION_INVALID) {
            control.reserved0 = (slot & 0x000fffffu) | (1u << 24u);
            atomicOr(control.error_flags, ERROR_WDIAG_CHILDREN_REUSE);
            return false;
        }
        PoolSlot existing_slot = read_pool_slot(slot);
        if ((existing_slot.state & RESIDENCY_MASK) != RESIDENCY_READY ||
            existing_slot.generation != generation) {
            uint diag = slot & 0x000fffffu;
            if ((existing_slot.state & RESIDENCY_MASK) != RESIDENCY_READY)
                diag |= 1u << 26u;
            if (existing_slot.generation != generation)
                diag |= 1u << 27u;
            control.reserved0 = diag;
            atomicOr(control.error_flags, ERROR_WDIAG_CHILDREN_REUSE);
            return false;
        }
        if (slot >= u_base_page_capacity) {
            result_slot = slot;
            result_generation = generation;
            atomicAdd(control.reused_page_count, 1u);
            return true;
        }

        // Copy a committed page only when traversal is about to enter it. The
        // parent is then redirected to the virtual override page, so every child
        // frontier produced below is mutable without touching committed bytes.
        uint copied_slot = allocate_slot();
        if (copied_slot == SLOT_INVALID)
            return false;
        uint local_slot = copied_slot - u_base_page_capacity;
        begin_override_page(local_slot);
        uint page_word = cow_page_word(local_slot);
        for (uint child = 0u; child < 4u; ++child)
            write_cow_node(page_word + child * COW_NODE_WORDS,
                           read_child_node(slot, child));
        finish_override_page(local_slot);
        uint copied_tag = node.tag | NODE_FLAG_DIRTY;
        if (!publish_node_ready(frontier, STATE_INVALID,
                                uvec2(copied_slot, 1u), copied_tag))
            return false;
        count_override_page();
#ifdef GPU_PAINT_COPY_BIRTH_DIAGNOSTIC
        // Match the accounted-success boundary, after parent publication.
        uint previous_copy_events = atomicAdd(copy_birth_diagnostic.x, 1u);
        if (previous_copy_events == 0xffffffffu)
            atomicOr(copy_birth_diagnostic.y, 1u);
#endif
        result_slot = copied_slot;
        result_generation = 1u;
        return true;
    }
    if (residency != RESIDENCY_UNIFORM) {
        atomicOr(control.error_flags, ERROR_WDIAG_CHILDREN_NONUNIFORM);
        return false;
    }

    if (split == 7u) { atomicOr(control.error_flags, ERROR_PRECISION); return false; }
    uint claimed_tag = (node.tag & ~RESIDENCY_MASK) | RESIDENCY_ALLOCATING;
    uint previous_tag = 0u;
    if (!compare_swap_node_tag(frontier, node.tag, claimed_tag, previous_tag))
        return false;
    if (previous_tag != node.tag) {
        atomicOr(control.error_flags, ERROR_WDIAG_CHILDREN_CAS);
        return false;
    }
    uint slot = allocate_slot();
    if (slot == SLOT_INVALID) {
        publish_node_ready(frontier, node.state,
            uvec2(SLOT_INVALID, GENERATION_INVALID),
            (node.tag & ~RESIDENCY_MASK) | RESIDENCY_UNIFORM);
        return false;
    }

    uint local_slot = slot - u_base_page_capacity;
    begin_override_page(local_slot);
    uint page_word = cow_page_word(local_slot);
    for (uint child = 0u; child < 4u; ++child) {
        Node child_node;
        child_node.state = child < subdivision_arity(split) ? node.state : 0u;
        child_node.tag = RESIDENCY_UNIFORM;
        child_node.child = uvec2(SLOT_INVALID, GENERATION_INVALID);
        write_cow_node(page_word + child * COW_NODE_WORDS, child_node);
    }
    finish_override_page(local_slot);
    if (!publish_node_ready(frontier, STATE_INVALID, uvec2(slot, 1u),
                            (node.tag & ~RESIDENCY_MASK) |
                                (split << 3u) | RESIDENCY_READY | NODE_FLAG_DIRTY))
        return false;
    count_override_page();
    result_slot = slot;
    result_generation = 1u;
    return true;
}
void append_children(FrontierNode parent, uint split, uint slot, uint generation,
                     uint replay_flags, uint height_segment_index,
                     ivec3 height_z)
{
    // A single effective height interval is two affine half-space tests.
    // Resolve proven interior/exterior children here; only boundary children
    // need another history lookup, cell test and frontier dispatch. The page
    // still owns all four children, preserving dyadic keys and inherited state.
    // Multiple overlapping intervals / suspended history retain full replay.
    bool height_only = height_segment_index != SLOT_INVALID;
    uint arity = subdivision_arity(split);
    uint base = 0u;
    if (!height_only) {
        base = atomicAdd(control.next_count, arity);
        if (base > u_frontier_capacity || u_frontier_capacity - base < arity) {
            atomicOr(control.overflow_flags, OVERFLOW_FRONTIER);
            return;
        }
    }
    for (uint child = 0u; child < arity; ++child) {
        FrontierNode next = parent;
        set_path_child(next, parent.level, child);
        next.level = parent.level + 1u;
        next.node_kind = PARENT_CHILD_NODE;
        next.node_index = slot * 4u + child;
        next.node_generation = generation;
        next.reserved = replay_flags |
            (parent.reserved & (FRONTIER_FLAG_INCREMENTAL_HISTORY_START |
                                FRONTIER_FLAG_ACCEPTED_HEIGHT_SINGLETON));
        next.history_cursor = SLOT_INVALID;
        next.union_mask = 0u;
        next.categorical_threshold_u16 = 0u;
        next.error_bound_u16 = 0u;
        next.sample_count = 0u;
        next.deepest_max_lod = 0u;
        next.accumulation_flags = 0u;
        // Keep the frozen first-new cursor for ordinary incremental children.
        // FULL_REPLAY children retain the hint but always start at the old head.
        next.reserved1 = parent.reserved1;
        if (height_only) {
            ivec3 a = ivec3(0, 0, height_z.x);
            ivec3 b = ivec3(0, 0, height_z.y);
            ivec3 c = ivec3(0, 0, height_z.z);
            refine_triangle(split, child, a, b, c);
            uint relation = classify_triangle(a, b, c, ivec3(-134217727),
                segments[height_segment_index]);
            if (relation == RELATION_OUTSIDE)
                continue;
            if (relation == RELATION_INSIDE) {
                write_uniform(next);
                continue;
            }
        }
        uint index = height_only ? atomicAdd(control.next_count, 1u) : base + child;
        if (index >= u_frontier_capacity) {
            atomicOr(control.overflow_flags, OVERFLOW_FRONTIER);
            return;
        }
        next_frontier[index] = next;
    }
}

// A1: a boundary cell fully inside a projected capsule's straight side
// (0 < x < brush_end) has an x-invariant boundary, so its coverage error is
// bounded by the lateral (y) extent instead of the max edge. This removes the
// thin-triangle aspect-ratio multiplier for the common brush direction while
// keeping endpoint/cap cells on the conservative max-edge path.
bool cell_in_capsule_straight_side(ivec3 a, ivec3 b, ivec3 c,
                                   Segment segment)
{
    int min_x = min(min(a.x, b.x), c.x);
    int max_x = max(max(a.x, b.x), c.x);
    int guard = int(segment.max_lod + 2u);
    return segment.relation_dimensions == 2u &&
           segment.brush_end_q > 2 * guard &&
           min_x >= guard && max_x <= segment.brush_end_q - guard;
}

uint cell_lateral_extent(ivec3 a, ivec3 b, ivec3 c)
{
    int min_y = min(min(a.y, b.y), c.y);
    int max_y = max(max(a.y, b.y), c.y);
    return uint(max_y - min_y);
}

uint cell_distance_feature(ivec3 a, ivec3 b, ivec3 c, Segment segment)
{
    if (segment.brush_end_q == 0)
        return DISTANCE_FEATURE_POINT;
    int min_x = min(min(a.x, b.x), c.x);
    int max_x = max(max(a.x, b.x), c.x);
    int guard = int(segment.max_lod + 2u);
    if (max_x <= -guard)
        return DISTANCE_FEATURE_START_CAP;
    if (min_x >= segment.brush_end_q + guard)
        return DISTANCE_FEATURE_END_CAP;
    if (segment.brush_end_q > 2 * guard && min_x >= guard &&
        max_x <= segment.brush_end_q - guard)
        return DISTANCE_FEATURE_STRAIGHT_SIDE;
    return DISTANCE_FEATURE_MIXED;
}

ivec3 cell_distance_feature_vector(ivec3 vertex, Segment segment,
                                   uint feature)
{
    ivec3 result = vertex;
    if (segment.relation_dimensions == 2u)
        result.z = 0;
    if (feature == DISTANCE_FEATURE_STRAIGHT_SIDE)
        result.x = 0;
    else if (feature == DISTANCE_FEATURE_END_CAP)
        result.x -= segment.brush_end_q;
    return result;
}

U64 feature_vector_squared(ivec3 value)
{
    return u64_add(u64_add(square_signed(value.x), square_signed(value.y)),
                   square_signed(value.z));
}

U64 nonnegative_bernstein_pair(U64 lhs_squared, U64 rhs_squared,
                               U64 edge_squared)
{
    U64 sum = u64_add(lhs_squared, rhs_squared);
    if (!u64_greater(sum, edge_squared))
        return u64_zero();
    return u64_shift_right_one(u64_sub(sum, edge_squared));
}

bool cell_bernstein_distance_bounds(ivec3 a, ivec3 b, ivec3 c,
                                    Segment segment, out U64 lower,
                                    out U64 upper)
{
    uint feature = cell_distance_feature(a, b, c, segment);
    if (feature == DISTANCE_FEATURE_MIXED) {
        lower = u64_zero();
        upper = u64_zero();
        return false;
    }

    ivec3 ua = cell_distance_feature_vector(a, segment, feature);
    ivec3 ub = cell_distance_feature_vector(b, segment, feature);
    ivec3 uc = cell_distance_feature_vector(c, segment, feature);
    U64 qa = feature_vector_squared(ua);
    U64 qb = feature_vector_squared(ub);
    U64 qc = feature_vector_squared(uc);
    U64 pair_ab = nonnegative_bernstein_pair(
        qa, qb, feature_vector_squared(ua - ub));
    U64 pair_bc = nonnegative_bernstein_pair(
        qb, qc, feature_vector_squared(ub - uc));
    U64 pair_ca = nonnegative_bernstein_pair(
        qc, qa, feature_vector_squared(uc - ua));
    lower = u64_min(u64_min(u64_min(qa, qb), qc),
        u64_min(pair_ab, u64_min(pair_bc, pair_ca)));
    upper = u64_max(u64_max(qa, qb), qc);
    return true;
}

bool cell_bernstein_precision_complete(ivec3 a, ivec3 b, ivec3 c,
                                       Segment segment)
{
    U64 lower;
    U64 upper;
    if (!cell_bernstein_distance_bounds(a, b, c, segment, lower, upper))
        return false;
    uint epsilon = segment.precision_edge_limit_q;
    uint radial_floor = segment.coverage_radius_q > epsilon ?
        segment.coverage_radius_q - epsilon : 0u;
    U64 radial_floor_squared = u64_multiply(radial_floor, radial_floor);
    if (!u64_less_equal(radial_floor_squared, lower))
        return false;
    U64 allowed_span = u64_add(
        u64_add(u64_multiply(radial_floor, epsilon),
                u64_multiply(radial_floor, epsilon)),
        u64_multiply(epsilon, epsilon));
    return u64_less_equal(u64_sub(upper, lower), allowed_span);
}

// A categorical decision can be precise even when the whole triangle is tall:
// only its small corner crosses a height plane. Bound the *misclassified*
// region by the frozen height epsilon instead of subdividing the entire span.
// The caller must prove a single retained interval and use the existing sample
// mask/threshold decision. The fixed-point epsilon already reserves rounding
// error; this neither enlarges the band nor changes the dyadic topology.
bool cell_height_assignment_precision_complete(ivec3 a, ivec3 b, ivec3 c,
                                               Segment segment, bool painted)
{
    int lo = min(a.z, min(b.z, c.z));
    int hi = max(a.z, max(b.z, c.z));
    int radius = int(segment.coverage_radius_q);
    int epsilon = int(segment.precision_edge_limit_q);
    return painted ? (lo >= -radius - epsilon && hi <= radius + epsilon) :
                     (hi <= -radius + epsilon || lo >= radius - epsilon);
}

bool facet_has_single_height_interval(uint facet_id, uint segment_index, uint frontier_flags)
{
    // The host must cover the whole accepted wire, not only this GPU prefix.
    // Zero is the safe default when that optional proof is unavailable.
    if (u_height_history_complete == 0u &&
        (frontier_flags & FRONTIER_FLAG_ACCEPTED_HEIGHT_SINGLETON) == 0u)
        return false;
    if (u_history_indexed == 0u)
        return u_segment_count == 1u;
    uint head = facet_history_head[facet_id];
    return head != SLOT_INVALID && head < uint(history_nodes.length()) &&
        history_nodes[head].x == segment_index &&
        history_nodes[head].y == SLOT_INVALID;
}

bool cell_boundary_precision_complete(ivec3 a, ivec3 b, ivec3 c,
                                      ivec3 clip, Segment segment)
{
    if (segment.operation == 1u)
        return uint(max(a.z, max(b.z, c.z)) - min(a.z, min(b.z, c.z))) <=
            segment.precision_edge_limit_q;
    int clip_lo = min(clip.x, min(clip.y, clip.z));
    int clip_hi = max(clip.x, max(clip.y, clip.z));
    int clip_error = int(segment.max_lod + 2u);
    // Radial/lateral brush proofs alone do not bound a crossing clip edge.
    if (clip_lo <= clip_error && clip_hi > -clip_error &&
        uint(clip_hi - clip_lo) > segment.precision_edge_limit_q) return false;
    // Only clip is unresolved when the brush contains the complete cell.
    // In particular a plane-coincident visible face must not refine its interior.
    if (clip_hi > -clip_error &&
        classify_triangle(a, b, c, ivec3(-134217727), segment) == RELATION_INSIDE) return true;
    if (cell_in_capsule_straight_side(a, b, c, segment) &&
        cell_lateral_extent(a, b, c) <= segment.precision_edge_limit_q)
        return true;
    U64 edge = max_edge_squared(a, b, c);
    U64 precision_limit_sq = u64_multiply(
        segment.precision_edge_limit_q, segment.precision_edge_limit_q);
    if (u64_less_equal(edge, precision_limit_sq))
        return true;
    return cell_bernstein_precision_complete(a, b, c, segment);
}

bool enqueue_continuation(FrontierNode frontier)
{
    uint next_index = atomicAdd(control.next_count, 1u);
    if (next_index >= u_frontier_capacity) {
        atomicOr(control.overflow_flags, OVERFLOW_FRONTIER);
        return false;
    }
    next_frontier[next_index] = frontier;
    return true;
}

void suspend_cell(FrontierNode frontier, uint cursor, uint union_mask,
                  uint threshold, uint error_bound, uint sample_count,
                  uint deepest_max_lod, bool any_boundary,
                  bool needs_refinement, uint split)
{
    frontier.reserved |= FRONTIER_FLAG_CONTINUATION;
    frontier.history_cursor = cursor;
    frontier.union_mask = union_mask;
    frontier.categorical_threshold_u16 = threshold;
    frontier.error_bound_u16 = error_bound;
    frontier.sample_count = sample_count;
    frontier.deepest_max_lod = deepest_max_lod;
    frontier.accumulation_flags =
        (any_boundary ? ACCUM_ANY_BOUNDARY : 0u) |
        (needs_refinement ? (ACCUM_NEEDS_REFINEMENT | (split << 2u)) : 0u);
    // reserved1 belongs to the frozen slice; history_cursor above owns the
    // precise first unconsumed record when this cell resumes.
    enqueue_continuation(frontier);
    atomicOr(control.overflow_flags, OVERFLOW_WORK);
}

// Exact ordered Brush fusion. A packet changes each node as if descriptors had
// been submitted one at a time, then traverses its children once. Birth replay
// is the original FULL_REPLAY union over a fixed prefix, never the final packet.
void suspend_ordered_brush(FrontierNode frontier)
{
    frontier.reserved |= FRONTIER_FLAG_CONTINUATION;
    enqueue_continuation(frontier);
    atomicOr(control.overflow_flags, OVERFLOW_WORK);
}

bool reserve_ordered_brush_test(FrontierNode frontier)
{
    if (atomicAdd(control.segment_cell_test_count, 1u) >= u_max_segment_cell_tests) {
        suspend_ordered_brush(frontier);
        return false;
    }
    return true;
}

bool evaluate_ordered_brush(FrontierNode frontier, uint segment_index,
                            uint history_root_index, bool mixed, out Segment segment,
                            out uint relation, out uint mask,
                            out bool precision_complete, out uint proposed_split)
{
    if (segment_index >= u_segment_count || segment_index >= uint(segments.length())) {
        atomicOr(control.error_flags, ERROR_INVALID_SEGMENT);
        return false;
    }
    segment = segments[segment_index];
    if (segment.operation != 0u || segment.target_state != u_target_state ||
        (segment.relation_dimensions != 2u && segment.relation_dimensions != 3u) ||
        (segment.sample_count != 4u && segment.sample_count != 16u) ||
        segment.inside_proof_enabled > 1u || segment.reserved2 != 0u) {
        atomicOr(control.error_flags, ERROR_INVALID_SEGMENT);
        return false;
    }
    FixedRoot root;
    if (history_root_index != SLOT_INVALID) {
        if (history_root_index >= uint(fixed_roots.length()) ||
            history_root_index < segment.root_offset ||
            history_root_index - segment.root_offset >= segment.root_count ||
            fixed_roots[history_root_index].facet_id != frontier.facet_id) {
            atomicOr(control.error_flags, ERROR_INVALID_ROOT);
            return false;
        }
        root = fixed_roots[history_root_index];
    } else if (!find_segment_root(segment, frontier.facet_id, root)) {
        atomicOr(control.error_flags, ERROR_INVALID_ROOT);
        return false;
    }
    if (!valid_root_clip(root)) {
        atomicOr(control.error_flags, ERROR_INVALID_ROOT);
        return false;
    }
    ivec3 a, b, c;
    cell_triangle(root, frontier, a, b, c);
    ivec3 clip = cell_clip_distances(root, frontier);
    relation = classify_triangle(a, b, c, clip, segment);
    mask = 0u;
    precision_complete = true;
    proposed_split = 0u;
    if (relation == RELATION_BOUNDARY) {
        precision_complete = cell_boundary_precision_complete(a, b, c, clip, segment);
        if (!precision_complete && !mixed) proposed_split = choose_subdivision(a,b,c,segment.precision_edge_limit_q);
        if (!precision_complete && !mixed && (frontier.level >= segment.max_lod || proposed_split == 7u)) {
            // A later target predicate cannot hide a failure that a preceding
            // single-descriptor publication would already have reported.
            atomicOr(control.error_flags, ERROR_PRECISION);
            return false;
        }
        if (precision_complete)
            mask = coverage_mask(a, b, c, clip, segment);
    }
    return true;
}

// The layout stays24words/96bytes. Validate raw packed bits before
// consuming these accessors or updating a saved WORK record.
uint ordered_residency(FrontierNode frontier)
    { return frontier.virtual_residency_and_progress & 7u; }
uint ordered_stage(FrontierNode frontier)
    { return (frontier.virtual_residency_and_progress >> 3u) & 3u; }
uint ordered_child_visit(FrontierNode frontier)
    { return (frontier.virtual_residency_and_progress >> 5u) & 1u; }
void set_ordered_residency(inout FrontierNode frontier, uint value)
    { frontier.virtual_residency_and_progress = (frontier.virtual_residency_and_progress & ~7u) | (value & 7u); }
void set_ordered_stage(inout FrontierNode frontier, uint value)
    { frontier.virtual_residency_and_progress = (frontier.virtual_residency_and_progress & ~24u) | ((value & 3u) << 3u); }
void set_ordered_child_visit(inout FrontierNode frontier, uint value)
    { frontier.virtual_residency_and_progress = (frontier.virtual_residency_and_progress & ~32u) | ((value & 1u) << 5u); }
uint ordered_low_mask(uint count)
{
    if (count == 0u) return 0u;
    if (count >= 32u) return 0xffffffffu;
    return 0xffffffffu >> (32u - count);
}
// Call only for a nonempty pair. Low bits always precede high bits.
uint ordered_first_bit(uint low, uint high)
    { return low != 0u ? uint(findLSB(low)) : 32u + uint(findLSB(high)); }

void append_ordered_brush_children(FrontierNode parent, uint split, uint slot, uint generation);

void write_ordered_brush_target(FrontierNode frontier, Node existing)
{
    if (ordered_child_visit(frontier) != 0u) {
        // Keep the original child geometry and inherited state accessible to
        // earlier predicates. An absorbing assignment takes effect only after
        // every descendant has completed without a precision or storage error.
        uint split = (frontier.virtual_residency_and_progress >> 8u) & 7u;
        uint slot, generation;
        if (!ensure_children(frontier, split, slot, generation))
            return;
        uint word;
        if (!mutable_node_word(frontier, word))
            return;
        cow_words[word + 1u] |= NODE_PENDING_ORDERED_TARGET | NODE_FLAG_DIRTY;
        memoryBarrierBuffer();
        append_ordered_brush_children(frontier, split, slot, generation);
        return;
    }
    if (ordered_residency(frontier) == RESIDENCY_READY &&
        (existing.tag & RESIDENCY_MASK) == RESIDENCY_UNIFORM &&
        existing.state == u_target_state) {
        // The reference physically split before absorbing the target and thus
        // cleared coverage. Keep that hidden state even though fusion deferred
        // the allocation and the ordinary write_uniform would early-return.
        if (write_node_tag(frontier,
                RESIDENCY_UNIFORM | NODE_FLAG_DIRTY | NODE_FLAG_OVERRIDE)) {
            atomicAdd(control.state_write_count, 1u);
            atomicAdd(control.uniform_override_count, 1u);
        }
        return;
    }
    write_uniform(frontier);
}

void write_ordered_brush_coverage(FrontierNode frontier, Node existing)
{
    uint tag = (existing.tag & ~NODE_COVERAGE_MASK) |
        ((frontier.virtual_coverage_mask & 0xffffu) << NODE_COVERAGE_SHIFT);
    if (tag != existing.tag)
        write_node_tag(frontier, tag);
}

void append_ordered_brush_children(FrontierNode parent, uint split, uint slot, uint generation)
{
    uint arity = subdivision_arity(split);
    uint base = atomicAdd(control.next_count, arity);
    if (base > u_frontier_capacity || u_frontier_capacity - base < arity) {
        atomicOr(control.overflow_flags, OVERFLOW_FRONTIER);
        return;
    }
    for (uint child = 0u; child < arity; ++child) {
        FrontierNode next = parent;
        set_path_child(next, parent.level, child);
        next.level = parent.level + 1u;
        next.node_kind = PARENT_CHILD_NODE;
        next.node_index = slot * 4u + child;
        next.node_generation = generation;
        next.reserved = FRONTIER_FLAG_ORDERED_BRUSH |
            (parent.reserved & FRONTIER_FLAG_INCREMENTAL_HISTORY_START) |
            (parent.child_birth_replay_end != 0u ? FRONTIER_FLAG_FULL_REPLAY : 0u);
        next.history_cursor = SLOT_INVALID;
        next.union_mask = 0u;
        next.categorical_threshold_u16 = 0u;
        next.error_bound_u16 = 0u;
        next.sample_count = 0u;
        next.deepest_max_lod = 0u;
        next.accumulation_flags = 0u;
        next.pending_new_mask = parent.child_new_mask;
        next.child_new_mask = 0u;
        next.birth_replay_end = parent.child_birth_replay_end;
        next.child_birth_replay_end = 0u;
        next.virtual_residency_and_progress = 0u;
        next.virtual_coverage_mask = 0u;
        next.pending_new_mask_hi = parent.child_new_mask_hi;
        next.child_new_mask_hi = 0u;
        next_frontier[base + child] = next;
    }
}

bool ordered_brush_frontier_valid(FrontierNode frontier)
{
    if (u_history_indexed != 2u || u_segment_count <= u_applied_segment_count ||
        u_segment_count - u_applied_segment_count > ORDERED_BRUSH_MAX_SEGMENTS ||
        (frontier.reserved & FRONTIER_FLAG_INCREMENTAL_HISTORY_START) == 0u ||
        (frontier.virtual_residency_and_progress & ~0x73fu) != 0u ||
        ((frontier.virtual_residency_and_progress >> 8u) & 7u) == 7u ||
        ordered_stage(frontier) > ORDERED_BRUSH_NEW_PREDICATES ||
        frontier.virtual_coverage_mask > 0xffffu ||
        frontier.birth_replay_end > u_segment_count ||
        frontier.child_birth_replay_end > u_segment_count)
        return false;
    uint length = u_segment_count - u_applied_segment_count;
    uint valid_low = ordered_low_mask(min(length, 32u));
    uint valid_high = ordered_low_mask(length > 32u ? length - 32u : 0u);
    if (((frontier.pending_new_mask | frontier.child_new_mask) & ~valid_low) != 0u ||
        ((frontier.pending_new_mask_hi | frontier.child_new_mask_hi) & ~valid_high) != 0u ||
        (frontier.pending_new_mask & frontier.child_new_mask) != 0u ||
        (frontier.pending_new_mask_hi & frontier.child_new_mask_hi) != 0u ||
        ((frontier.reserved & FRONTIER_FLAG_FULL_REPLAY) != 0u) !=
            (frontier.birth_replay_end != 0u) ||
        (ordered_child_visit(frontier) != 0u) !=
            (frontier.child_new_mask != 0u || frontier.child_new_mask_hi != 0u ||
             frontier.child_birth_replay_end != 0u))
        return false;
    if (frontier.birth_replay_end != 0u &&
        (frontier.pending_new_mask != 0u || frontier.pending_new_mask_hi != 0u) &&
        u_applied_segment_count + ordered_first_bit(frontier.pending_new_mask, frontier.pending_new_mask_hi) <
            frontier.birth_replay_end)
        return false;
    if (frontier.child_birth_replay_end != 0u &&
        (frontier.child_new_mask != 0u || frontier.child_new_mask_hi != 0u) &&
        u_applied_segment_count + ordered_first_bit(frontier.child_new_mask, frontier.child_new_mask_hi) <
            frontier.child_birth_replay_end)
        return false;
    bool replay_accumulator_empty = frontier.union_mask == 0u &&
        frontier.categorical_threshold_u16 == 0u && frontier.error_bound_u16 == 0u &&
        frontier.sample_count == 0u && frontier.deepest_max_lod == 0u &&
        frontier.accumulation_flags == 0u;
    if (ordered_stage(frontier) == ORDERED_BRUSH_INITIAL)
        return ordered_residency(frontier) == 0u && (frontier.virtual_residency_and_progress & 0x700u) == 0u && replay_accumulator_empty &&
            frontier.history_cursor == SLOT_INVALID &&
            frontier.virtual_coverage_mask == 0u && frontier.child_new_mask == 0u &&
            frontier.child_new_mask_hi == 0u &&
            frontier.child_birth_replay_end == 0u && ordered_child_visit(frontier) == 0u &&
            (frontier.pending_new_mask != 0u || frontier.pending_new_mask_hi != 0u ||
             frontier.birth_replay_end != 0u);
    if (ordered_stage(frontier) == ORDERED_BRUSH_NEW_PREDICATES &&
        (!replay_accumulator_empty || frontier.history_cursor != SLOT_INVALID))
        return false;
    if (ordered_stage(frontier) == ORDERED_BRUSH_BIRTH_REPLAY &&
        (frontier.history_cursor == SLOT_INVALID ||
         frontier.history_cursor >= uint(history_nodes.length()) ||
         history_nodes[frontier.history_cursor].x >= frontier.birth_replay_end))
        return false;
    return (ordered_residency(frontier) == RESIDENCY_UNIFORM ||
            ordered_residency(frontier) == RESIDENCY_READY) &&
        (ordered_residency(frontier) != RESIDENCY_READY ||
            frontier.virtual_coverage_mask == 0u) &&
        (ordered_stage(frontier) != ORDERED_BRUSH_BIRTH_REPLAY ||
            frontier.birth_replay_end != 0u);
}

void classify_ordered_brush(FrontierNode frontier, Node existing)
{
    uint original_residency = existing.tag & RESIDENCY_MASK;
    if (original_residency != RESIDENCY_UNIFORM && original_residency != RESIDENCY_READY) {
        atomicOr(control.error_flags, ERROR_WDIAG_CLASSIFY_FRONTIER);
        return;
    }
    if (ordered_stage(frontier) == ORDERED_BRUSH_INITIAL) {
        frontier.virtual_residency_and_progress |= ((existing.tag >> 3u) & 7u) << 8u;
        set_ordered_residency(frontier, original_residency);
        frontier.virtual_coverage_mask = original_residency == RESIDENCY_UNIFORM ?
            ((existing.tag >> NODE_COVERAGE_SHIFT) & 0xffffu) : 0u;
        if (frontier.birth_replay_end != 0u) {
            set_ordered_stage(frontier, ORDERED_BRUSH_BIRTH_REPLAY);
            frontier.history_cursor = facet_history_head[frontier.facet_id];
        } else {
            set_ordered_stage(frontier, ORDERED_BRUSH_NEW_PREDICATES);
        }
    }

    if (ordered_stage(frontier) == ORDERED_BRUSH_BIRTH_REPLAY) {
        // Preserve the original FULL union and its precise suspended cursor,
        // but stop at this node's birth rather than the packet's final prefix.
        while (frontier.history_cursor != SLOT_INVALID) {
            if (frontier.history_cursor >= uint(history_nodes.length())) {
                atomicOr(control.error_flags, ERROR_INVALID_ROOT);
                return;
            }
            uvec4 history = history_nodes[frontier.history_cursor];
            if (history.x >= frontier.birth_replay_end)
                break;
            if (!reserve_ordered_brush_test(frontier))
                return;
            frontier.history_cursor = history.y;
            Segment segment;
            uint relation, mask, proposed_split;
            bool precision_complete;
            if (!evaluate_ordered_brush(frontier, history.x, history.z, original_residency == RESIDENCY_READY,
                    segment, relation, mask, precision_complete, proposed_split))
                return;
            if (frontier.sample_count == 0u) {
                frontier.categorical_threshold_u16 = segment.categorical_threshold_u16;
                frontier.error_bound_u16 = segment.error_bound_u16;
                frontier.sample_count = segment.sample_count;
            } else if (frontier.categorical_threshold_u16 != segment.categorical_threshold_u16 ||
                       frontier.error_bound_u16 != segment.error_bound_u16 ||
                       frontier.sample_count != segment.sample_count) {
                atomicOr(control.error_flags, ERROR_INVALID_SEGMENT);
                return;
            }
            frontier.deepest_max_lod = max(frontier.deepest_max_lod, segment.max_lod);
            if (relation == RELATION_INSIDE) {
                write_ordered_brush_target(frontier, existing);
                return;
            }
            if (relation == RELATION_BOUNDARY) {
                frontier.accumulation_flags |= ACCUM_ANY_BOUNDARY;
                if (!precision_complete || original_residency == RESIDENCY_READY) {
                    if (original_residency == RESIDENCY_UNIFORM &&
                        (frontier.accumulation_flags & ACCUM_NEEDS_REFINEMENT) == 0u)
                        frontier.virtual_residency_and_progress |= proposed_split << 8u;
                    frontier.accumulation_flags |= ACCUM_NEEDS_REFINEMENT;
                } else {
                    frontier.union_mask |= mask;
                    if (coverage_mask_reaches_target(frontier.union_mask,
                            frontier.sample_count, frontier.error_bound_u16,
                            frontier.categorical_threshold_u16)) {
                        write_ordered_brush_target(frontier, existing);
                        return;
                    }
                }
            }
        }
        if ((frontier.accumulation_flags & ACCUM_ANY_BOUNDARY) != 0u) {
            if ((frontier.accumulation_flags & ACCUM_NEEDS_REFINEMENT) != 0u) {
                if (original_residency != RESIDENCY_READY && frontier.level >= frontier.deepest_max_lod) {
                    atomicOr(control.error_flags, ERROR_PRECISION);
                    return;
                }
                set_ordered_residency(frontier, RESIDENCY_READY);
                frontier.virtual_coverage_mask = 0u;
                frontier.child_birth_replay_end = frontier.birth_replay_end;
                frontier.child_new_mask = 0u;
                frontier.child_new_mask_hi = 0u;
                set_ordered_child_visit(frontier, 1u);
            } else {
                atomicAdd(control.boundary_terminal_count, 1u);
                // FULL on an existing Mixed node does not manufacture Uniform
                // state or visit its children when no refinement was needed.
                if (ordered_residency(frontier) == RESIDENCY_UNIFORM)
                    frontier.virtual_coverage_mask = frontier.union_mask;
            }
        }
        set_ordered_stage(frontier, ORDERED_BRUSH_NEW_PREDICATES);
        frontier.history_cursor = SLOT_INVALID;
        frontier.union_mask = 0u;
        frontier.categorical_threshold_u16 = 0u;
        frontier.error_bound_u16 = 0u;
        frontier.sample_count = 0u;
        frontier.deepest_max_lod = 0u;
        frontier.accumulation_flags = 0u;
    }

    while (frontier.pending_new_mask != 0u || frontier.pending_new_mask_hi != 0u) {
        if (ordered_residency(frontier) == RESIDENCY_UNIFORM && existing.state == u_target_state) {
            // A completed Birth FULL may have updated coverage before the next
            // incremental predicate observes its absorbing target state.
            write_ordered_brush_coverage(frontier, existing);
            return;
        }
        uint bit = ordered_first_bit(frontier.pending_new_mask, frontier.pending_new_mask_hi);
        uint segment_index = u_applied_segment_count + bit;
        if (!reserve_ordered_brush_test(frontier))
            return; // Neither the bit nor the virtual state has been consumed.
        Segment segment;
        uint relation, mask, proposed_split;
        bool precision_complete;
        if (!evaluate_ordered_brush(frontier, segment_index, SLOT_INVALID, ordered_residency(frontier) == RESIDENCY_READY,
                segment, relation, mask, precision_complete, proposed_split))
            return;
        if (relation == RELATION_INSIDE) {
            write_ordered_brush_target(frontier, existing);
            return;
        }
        if (relation == RELATION_BOUNDARY) {
            if (!precision_complete || ordered_residency(frontier) == RESIDENCY_READY) {
                if (ordered_residency(frontier) == RESIDENCY_UNIFORM) {
                    frontier.virtual_residency_and_progress |= proposed_split << 8u;
                    set_ordered_residency(frontier, RESIDENCY_READY);
                    frontier.virtual_coverage_mask = 0u;
                    frontier.child_birth_replay_end = segment_index + 1u;
                    // Earlier predicates are already represented by birth's
                    // FULL union. Only later Mixed refinements reach children.
                    frontier.child_new_mask = 0u;
                    frontier.child_new_mask_hi = 0u;
                } else {
                    if (bit < 32u) frontier.child_new_mask |= 1u << bit;
                    else frontier.child_new_mask_hi |= 1u << (bit - 32u);
                }
                set_ordered_child_visit(frontier, 1u);
            } else {
                uint combined_mask = mask | (ordered_residency(frontier) == RESIDENCY_UNIFORM ?
                    frontier.virtual_coverage_mask : 0u);
                if (coverage_mask_reaches_target(combined_mask, segment.sample_count,
                        segment.error_bound_u16, segment.categorical_threshold_u16)) {
                    write_ordered_brush_target(frontier, existing);
                    return;
                }
                atomicAdd(control.boundary_terminal_count, 1u);
                if (ordered_residency(frontier) == RESIDENCY_UNIFORM)
                    frontier.virtual_coverage_mask = combined_mask;
                // Mixed precise masks neither accumulate nor reach children.
            }
        }
        if (bit < 32u) frontier.pending_new_mask &= ~(1u << bit);
        else frontier.pending_new_mask_hi &= ~(1u << (bit - 32u));
    }

    if (ordered_residency(frontier) == RESIDENCY_UNIFORM) {
        write_ordered_brush_coverage(frontier, existing);
        return;
    }
    if (ordered_child_visit(frontier) != 0u) {
        uint slot, generation;
        uint split = (frontier.virtual_residency_and_progress >> 8u) & 7u;
        if (ensure_children(frontier, split, slot, generation))
            append_ordered_brush_children(frontier, split, slot, generation);
    }
}

void classify_cell(uint index)
{
    FrontierNode frontier = current_frontier[index];
    bool incremental_history_start =
        (frontier.reserved & FRONTIER_FLAG_INCREMENTAL_HISTORY_START) != 0u;
    bool ordered_brush = (frontier.reserved & FRONTIER_FLAG_ORDERED_BRUSH) != 0u;
    if (frontier.level > 31u ||
        (frontier.reserved & ~FRONTIER_KNOWN_FLAGS) != 0u ||
        (frontier.accumulation_flags &
         ~(ACCUM_ANY_BOUNDARY | ACCUM_NEEDS_REFINEMENT | (7u << 2u))) != 0u ||
        ((frontier.accumulation_flags & ACCUM_NEEDS_REFINEMENT) == 0u &&
         (frontier.accumulation_flags >> 2u) != 0u) ||
        (frontier.accumulation_flags >> 2u) == 7u ||
        (!incremental_history_start && frontier.reserved1 != 0u)) {
        atomicOr(control.error_flags, ERROR_WDIAG_CLASSIFY_FRONTIER);
        return;
    }
    if (incremental_history_start) {
        if (u_history_indexed != 2u || u_segment_count == 0u ||
            uint(segments.length()) == 0u ||
            (segments[0].operation != 0u && segments[0].operation != 2u) ||
            frontier.reserved1 >= uint(history_nodes.length())) {
            atomicOr(control.error_flags, ERROR_INVALID_ROOT);
            return;
        }
        uvec4 start = history_nodes[frontier.reserved1];
        if (start.x < u_applied_segment_count || start.x >= u_segment_count ||
            start.z != frontier.reserved1 || start.z >= uint(fixed_roots.length()) ||
            fixed_roots[start.z].facet_id != frontier.facet_id) {
            atomicOr(control.error_flags, ERROR_INVALID_ROOT);
            return;
        }
    }

    if (ordered_brush ? !ordered_brush_frontier_valid(frontier) :
        (frontier.pending_new_mask != 0u || frontier.child_new_mask != 0u ||
         frontier.birth_replay_end != 0u || frontier.child_birth_replay_end != 0u ||
         frontier.virtual_residency_and_progress != 0u || frontier.virtual_coverage_mask != 0u ||
         frontier.pending_new_mask_hi != 0u || frontier.child_new_mask_hi != 0u)) {
        atomicOr(control.error_flags, ERROR_WDIAG_CLASSIFY_FRONTIER);
        return;
    }

    // Once any invocation reaches the quantum, later invocations carry their
    // untouched record into the output queue. The remaining fixed host passes
    // merely ping-pong that exact queue until the next GUI-frame submission.
    if ((control.overflow_flags & OVERFLOW_WORK) != 0u) {
        enqueue_continuation(frontier);
        return;
    }

    bool continuation =
        (frontier.reserved & FRONTIER_FLAG_CONTINUATION) != 0u;
    if (!continuation) {
        uint visit_index = atomicAdd(control.visited_cell_count, 1u);
        if (visit_index >= u_max_cell_visits) {
            enqueue_continuation(frontier);
            atomicOr(control.overflow_flags, OVERFLOW_WORK);
            return;
        }
    }
    atomicMax(control.max_lod_observed, frontier.level);

    bool full_replay =
        (frontier.reserved & FRONTIER_FLAG_FULL_REPLAY) != 0u;

    Node existing;
    if (!read_node(frontier, existing)) {
        atomicOr(control.error_flags, ERROR_WDIAG_CLASSIFY_READ);
        return;
    }
    if (!capture_ancestor_splits(frontier)) { atomicOr(control.error_flags, ERROR_INVALID_NODE); return; }
    if (ordered_brush) {
        classify_ordered_brush(frontier, existing);
        return;
    }
    uint existing_residency = existing.tag & RESIDENCY_MASK;
    uint old_state = existing.state;
    uint old_coverage =
        (existing.tag >> NODE_COVERAGE_SHIFT) & 0xffffu;

    bool region_operation = u_segment_count > 0u && segments[0].operation == 2u;
    uint assignment_state = u_target_state;
    if (!region_operation && !continuation && !full_replay &&
        existing_residency == RESIDENCY_UNIFORM &&
        old_state == u_target_state)
        return;

    bool any_inside = false;
    bool any_boundary = continuation &&
        (frontier.accumulation_flags & ACCUM_ANY_BOUNDARY) != 0u;
    bool needs_refinement = continuation &&
        (frontier.accumulation_flags & ACCUM_NEEDS_REFINEMENT) != 0u;
    uint split = continuation ? (frontier.accumulation_flags >> 2u) & 7u : 0u;
    uint union_mask = continuation ? frontier.union_mask :
        (full_replay ? 0u :
         (existing_residency == RESIDENCY_UNIFORM ? old_coverage : 0u));
    uint threshold = continuation ?
        frontier.categorical_threshold_u16 : 0u;
    uint error_bound = continuation ? frontier.error_bound_u16 : 0u;
    uint sample_count = continuation ? frontier.sample_count : 0u;
    uint deepest_max_lod = continuation ? frontier.deepest_max_lod : 0u;

    // Both incremental and full replay walk only this source facet's ordered
    // records. Paged brush descriptors each own one root; scanning every
    // descriptor for every cell otherwise multiplies work by unrelated roots.
    // A suspended cursor uses the same node-index space for either mode.
    bool indexed_history = u_history_indexed != 0u &&
        (full_replay || u_history_indexed == 2u);
    uint cursor = continuation ? frontier.history_cursor :
        (indexed_history ?
             (!full_replay && incremental_history_start ? frontier.reserved1 :
                  facet_history_head[frontier.facet_id]) :
             (full_replay ? 0u : u_applied_segment_count));
    uint segment_end = u_segment_count;
    uint effective_segment_count = continuation ? 2u : 0u;
    uint height_segment_index = SLOT_INVALID;
    ivec3 height_z = ivec3(0);
    while (true) {
        uint segment_index = 0u;
        uint history_root_index = SLOT_INVALID;
        uint next_cursor = SLOT_INVALID;
        if (indexed_history) {
            if (cursor == SLOT_INVALID)
                break;
            if (cursor >= uint(history_nodes.length())) {
                atomicOr(control.error_flags, ERROR_INVALID_ROOT);
                return;
            }
            segment_index = history_nodes[cursor].x;
            history_root_index = history_nodes[cursor].z;
            next_cursor = history_nodes[cursor].y;
        } else {
            if (cursor >= segment_end)
                break;
            segment_index = cursor;
            next_cursor = cursor + 1u;
        }
        if (indexed_history && segment_index >= u_segment_count)
            break;
        if (segment_index >= u_segment_count ||
            segment_index >= uint(segments.length())) {
            atomicOr(control.error_flags, ERROR_INVALID_SEGMENT);
            return;
        }

        uint test_index = atomicAdd(control.segment_cell_test_count, 1u);
        if (test_index >= u_max_segment_cell_tests) {
            suspend_cell(frontier, cursor, union_mask, threshold, error_bound,
                         sample_count, deepest_max_lod, any_boundary,
                         needs_refinement, split);
            return;
        }
        // Advance only after the budget reservation succeeds. A suspended cell
        // therefore resumes at precisely the first unconsumed history record.
        cursor = next_cursor;
        // READY already includes the applied prefix. A qualified mode-2 Brush/Region
        // start bypasses those records entirely; the legacy path still charges
        // skipped history to the watchdog and never unions it a second time.
        // FULL_REPLAY always consumes the complete retained facet history,
        // including after a checkpoint or a uniform-node split.
        if (!full_replay && segment_index < u_applied_segment_count)
            continue;

        Segment segment = segments[segment_index];
        if (segment.target_state != u_target_state ||
            (segment.relation_dimensions != 2u &&
             segment.relation_dimensions != 3u) ||
            (segment.sample_count != 4u && segment.sample_count != 16u) ||
            segment.inside_proof_enabled > 1u || segment.operation > 2u ||
            (segment.operation == 2u) != region_operation ||
            segment.reserved2 != 0u) {
            atomicOr(control.error_flags, ERROR_INVALID_SEGMENT);
            return;
        }
        if (sample_count == 0u) {
            threshold = segment.categorical_threshold_u16;
            error_bound = segment.error_bound_u16;
            sample_count = segment.sample_count;
        } else if (threshold != segment.categorical_threshold_u16 ||
                   error_bound != segment.error_bound_u16 ||
                   sample_count != segment.sample_count) {
            atomicOr(control.error_flags, ERROR_INVALID_SEGMENT);
            return;
        }
        deepest_max_lod = max(deepest_max_lod, segment.max_lod);

        FixedRoot root;
        if (indexed_history) {
            if (history_root_index >= uint(fixed_roots.length()) ||
                history_root_index < segment.root_offset ||
                history_root_index - segment.root_offset >= segment.root_count ||
                fixed_roots[history_root_index].facet_id != frontier.facet_id) {
                atomicOr(control.error_flags, ERROR_INVALID_ROOT);
                return;
            }
            root = fixed_roots[history_root_index];
        } else if (region_operation) {
            if (!find_segment_root_index(segment, frontier.facet_id, history_root_index)) continue;
            root = fixed_roots[history_root_index];
        } else if (!find_segment_root(segment, frontier.facet_id, root)) {
            continue;
        }
        if (region_operation) {
            uint relation, target;
            if (!classify_region_span(segment, history_root_index, frontier, relation, target)) {
                atomicOr(control.error_flags, ERROR_INVALID_ROOT);
                return;
            }
            if (relation == RELATION_OUTSIDE) continue;
            if (relation == RELATION_INSIDE) {
                assignment_state = target;
                any_inside = true;
                break;
            }
            any_boundary = true;
            needs_refinement = true;
            continue;
        }
        effective_segment_count = min(2u, effective_segment_count + 1u);
        if (effective_segment_count == 1u && segment.operation == 1u) {
            height_segment_index = segment_index;
        } else {
            height_segment_index = SLOT_INVALID;
        }
        if (!valid_root_clip(root) || (segment.operation != 0u && root.clip_enabled != 0u)) {
            atomicOr(control.error_flags, ERROR_INVALID_ROOT);
            return;
        }
        ivec3 a, b, c;
        cell_triangle(root, frontier, a, b, c);
        ivec3 clip = cell_clip_distances(root, frontier);
        if (height_segment_index != SLOT_INVALID)
            height_z = ivec3(a.z, b.z, c.z);
        uint relation = classify_triangle(a, b, c, clip, segment);
        if (relation == RELATION_INSIDE) {
            any_inside = true;
            break;
        }
        if (relation == RELATION_BOUNDARY) {
            any_boundary = true;
            bool precision_complete =
                cell_boundary_precision_complete(a, b, c, clip, segment);
            uint mask = 0u;
            // Complete facet history proves one interval even after a WORK cursor yield.
            bool single_height = segment.operation == 1u &&
                facet_has_single_height_interval(frontier.facet_id, segment_index, frontier.reserved);
            if (precision_complete || single_height)
                mask = coverage_mask(a, b, c, clip, segment);
            if (!precision_complete && single_height)
                precision_complete = cell_height_assignment_precision_complete(
                    a, b, c, segment, coverage_mask_reaches_target(
                        union_mask | mask, sample_count, error_bound, threshold));
            if (!precision_complete || existing_residency == RESIDENCY_READY) {
                if (!needs_refinement) split = existing_residency == RESIDENCY_READY ?
                    (existing.tag >> 3u) & 7u : choose_subdivision(a,b,c,segment.precision_edge_limit_q);
                if (split == 7u || (existing_residency != RESIDENCY_READY && frontier.level >= segment.max_lod)) {
                    atomicOr(control.error_flags, ERROR_PRECISION);
                    return;
                }
                needs_refinement = true;
            } else {
                union_mask |= mask;
                if (coverage_mask_reaches_target(
                        union_mask, sample_count, error_bound, threshold)) {
                    any_inside = true;
                    break;
                }
            }
        }
    }

    if (any_inside) {
        write_uniform_state(frontier, assignment_state);
        return;
    }
    if (!any_boundary)
        return;
    if (needs_refinement) {
        if (existing_residency != RESIDENCY_READY && frontier.level >= deepest_max_lod) {
            atomicOr(control.error_flags, ERROR_PRECISION);
            return;
        }
        uint slot = SLOT_INVALID;
        uint generation = GENERATION_INVALID;
        if (ensure_children(frontier, split, slot, generation)) {
            uint replay_flags =
                (full_replay || existing_residency == RESIDENCY_UNIFORM) ?
                FRONTIER_FLAG_FULL_REPLAY : 0u;
            // An incremental cell may replay older intervals after splitting
            // a uniform node. A single interval in this slice alone is not a
            // sufficient proof: the entire retained facet history must agree.
            if (height_segment_index != SLOT_INVALID) {
                if (!facet_has_single_height_interval(
                        frontier.facet_id, height_segment_index, frontier.reserved))
                    height_segment_index = SLOT_INVALID;
            }
            append_children(frontier, split, slot, generation, replay_flags,
                height_segment_index, height_z);
        }
        return;
    }

    atomicAdd(control.boundary_terminal_count, 1u);
    if (coverage_mask_reaches_target(
            union_mask, sample_count, error_bound, threshold)) {
        write_uniform(frontier);
        return;
    }

    if (existing_residency == RESIDENCY_UNIFORM) {
        Node updated = existing;
        updated.tag = (updated.tag & ~NODE_COVERAGE_MASK) |
                      ((union_mask & 0xffffu) << NODE_COVERAGE_SHIFT);
        if (!write_node_tag(frontier, updated.tag))
            return;
    }
}
void finalize_level()
{
    // A quota boundary already preserved the exact next queue. Remaining
    // fixed host passes submit zero classification groups and keep its owner.
    if (control.work_cursor_suspended != 0u) return;
    ++control.level_pass_count;
    uint next = control.next_count;
    bool work_only = control.overflow_flags == OVERFLOW_WORK &&
                     control.error_flags == 0u &&
                     next <= u_frontier_capacity;
    if (work_only) {
        if (control.work_quota_pass == 0u)
            control.work_quota_pass = control.level_pass_count;
        else
            control.carried_frontier_count += next;
        // WORK is a scheduling boundary, not a publication failure. Preserve
        // the exact output queue; the host resets only counters and resumes it
        // against the same private hierarchy on a later frame.
        control.current_count = next;
        control.next_count = 0u;
        if (u_suspend_work_cursor != 0u) {
            control.work_cursor_suspended = 1u;
            control.indirect_args = uvec3(0u, 1u, 1u);
        } else {
            // Retained only for the differential production-kernel oracle.
            control.indirect_args = uvec3(max(1u, (next + 63u) / 64u), 1u, 1u);
        }
        return;
    }
    if (control.overflow_flags != 0u || control.error_flags != 0u ||
        next > u_frontier_capacity) {
        control.current_count = 0u;
        control.next_count = 0u;
        control.indirect_args = uvec3(1u, 1u, 1u);
        return;
    }
    control.current_count = next;
    control.next_count = 0u;
    control.indirect_args =
        uvec3(max(1u, (next + 63u) / 64u), 1u, 1u);
}
void prepare_validation()
{
    if ((control.overflow_flags & OVERFLOW_WORK) != 0u) {
        control.indirect_args = uvec3(1u, 1u, 1u);
        return;
    }
    uint record_count = 0u;
    if (u_incremental_validation != 0u) {
        bool evidence_valid =
            u_seed_root_override_count <= header.reserved2 &&
            u_seed_page_allocation_count <= header.allocation_count &&
            u_dirty_root_word_count ==
                (u_root_override_capacity + 31u) / 32u &&
            u_dirty_page_word_count ==
                (u_override_page_capacity + 31u) / 32u &&
            u_dirty_root_word_count <= uint(page_dirty_bitmap_words.length()) &&
            u_dirty_page_word_count <=
                uint(page_dirty_bitmap_words.length()) -
                    u_dirty_root_word_count;
        if (!evidence_valid)
            atomicAdd(header.validation_error_count, 1u);
        uint new_root_count = evidence_valid ?
            header.reserved2 - u_seed_root_override_count : 0u;
        uint new_page_count = evidence_valid ?
            header.allocation_count - u_seed_page_allocation_count : 0u;
        record_count = evidence_valid ?
            max(max(new_root_count, new_page_count),
                max(u_dirty_root_word_count, u_dirty_page_word_count)) : 0u;
        header.validation_ready_page_count = evidence_valid ?
            u_seed_page_allocation_count : 0u;
    } else {
        record_count = max(header.reserved2, header.allocation_count);
        header.validation_ready_page_count = 0u;
    }
    // The indirect command remains bounded by capacities admitted by the host.
    // A READY seed is already qualified. Incremental validation covers its
    // dirty roots/pages and all new allocations; checkpoints validate the full
    // private image before publication.
    // One inert group handles a logically empty image without relying on
    // driver-specific zero-group indirect dispatch behavior.
    control.indirect_args = uvec3(
        max(1u, (record_count + 63u) / 64u), 1u, 1u);
}

bool handle_is_invalid(uvec2 handle)
{
    return handle.x == SLOT_INVALID && handle.y == GENERATION_INVALID;
}

bool record_is_valid(Node node)
{
    uint split = (node.tag >> 3u) & 7u;
    if (split == 7u || ((node.tag & RESIDENCY_MASK) == RESIDENCY_UNIFORM && split != 0u) ||
        (node.tag & ~KNOWN_NODE_TAG_MASK) != 0u)
        return false;
    uint residency = node.tag & RESIDENCY_MASK;
    if (residency == RESIDENCY_UNIFORM)
        return (node.state <= MAX_MATERIAL_STATE || node.state == STATE_INHERITED) &&
               handle_is_invalid(node.child);
    if (residency != RESIDENCY_READY || node.state != STATE_INVALID ||
        node.child.x >= header.page_capacity ||
        node.child.y == GENERATION_INVALID)
        return false;
    PoolSlot slot = read_pool_slot(node.child.x);
    if ((slot.state & RESIDENCY_MASK) != RESIDENCY_READY || slot.generation != node.child.y) return false;
    for (uint c = subdivision_arity(split); c < 4u; ++c) {
        Node padding = read_child_node(node.child.x, c);
        if (padding.state != 0u || padding.tag != RESIDENCY_UNIFORM ||
            !handle_is_invalid(padding.child)) return false;
    }
    return true;
}

// This validation invocation owns the private record. Other invocations may
// check its page generation and inactive padding, never another active record.
bool validate_working_record(uint word)
{
    Node node = read_cow_node(word);
    if ((node.tag & NODE_PENDING_ORDERED_TARGET) == 0u)
        return record_is_valid(node);
    node.tag &= ~NODE_PENDING_ORDERED_TARGET;
    if (u_history_indexed != 2u || u_segment_count <= u_applied_segment_count ||
        u_segment_count - u_applied_segment_count > ORDERED_BRUSH_MAX_SEGMENTS ||
        u_target_state > MAX_MATERIAL_STATE ||
        (node.tag & (RESIDENCY_MASK | NODE_FLAG_DIRTY)) != (RESIDENCY_READY | NODE_FLAG_DIRTY) ||
        !record_is_valid(node))
        return false;
    if (control.current_count == 0u && control.next_count == 0u &&
        control.work_cursor_suspended == 0u && control.error_flags == 0u && control.overflow_flags == 0u &&
        control.exhausted == 0u && header.exhausted == 0u) {
        node.state = u_target_state;
        node.tag = RESIDENCY_UNIFORM | NODE_FLAG_DIRTY | NODE_FLAG_OVERRIDE;
        node.child = uvec2(SLOT_INVALID, GENERATION_INVALID);
        write_cow_node(word, node);
        atomicAdd(control.state_write_count, 1u);
        atomicAdd(control.uniform_override_count, 1u);
    }
    return true;
}

void validate_root_record(uint root_index)
{
    bool valid = root_index < header.reserved2 &&
                 root_index < u_root_override_capacity;
    uint facet_id = valid ?
        cow_words[cow_root_facet_offset() + root_index] : SLOT_INVALID;
    valid = valid && facet_id < header.root_count &&
            cow_words[facet_id] == root_index &&
            validate_working_record(cow_root_node_word(root_index));
    if (!valid)
        atomicAdd(header.validation_error_count, 1u);
}

void validate_page_record(uint page_index, bool count_ready)
{
    bool valid = page_index < header.allocation_count &&
                 page_index < u_override_page_capacity;
    uint virtual_slot = u_base_page_capacity + page_index;
    PoolSlot slot = read_pool_slot(virtual_slot);
    uint residency = slot.state & RESIDENCY_MASK;
    if (!valid || (slot.state & ~RESIDENCY_MASK) != 0u ||
        slot.reserved != 0u || residency != RESIDENCY_READY ||
        slot.next_free != SLOT_INVALID ||
        slot.generation == GENERATION_INVALID) {
        atomicAdd(header.validation_error_count, 1u);
        return;
    }
    if (count_ready)
        atomicAdd(header.validation_ready_page_count, 1u);
    for (uint child = 0u; child < 4u; ++child) {
        if (!validate_working_record(cow_page_word(page_index) + child * COW_NODE_WORDS))
            atomicAdd(header.validation_error_count, 1u);
    }
}

void validate_records(uint index)
{
    if (u_incremental_validation == 0u) {
        if (index < header.reserved2)
            validate_root_record(index);
        if (index < header.allocation_count)
            validate_page_record(index, true);
        return;
    }

    if (u_incremental_validation != 0u) {
        if (u_seed_root_override_count > header.reserved2 ||
            u_seed_page_allocation_count > header.allocation_count)
            return;
        uint new_root_count =
            header.reserved2 - u_seed_root_override_count;
        uint new_page_count =
            header.allocation_count - u_seed_page_allocation_count;
        if (index < new_root_count)
            validate_root_record(u_seed_root_override_count + index);
        if (index < new_page_count)
            validate_page_record(
                u_seed_page_allocation_count + index, true);
        if (index < u_dirty_root_word_count) {
            uint bits = page_dirty_bitmap_words[index];
            while (bits != 0u) {
                uint bit = uint(findLSB(bits));
                uint root_index = index * 32u + bit;
                if (root_index < u_seed_root_override_count)
                    validate_root_record(root_index);
                bits &= bits - 1u;
            }
        }
        if (index < u_dirty_page_word_count) {
            uint bits = page_dirty_bitmap_words[
                u_dirty_root_word_count + index];
            while (bits != 0u) {
                uint bit = uint(findLSB(bits));
                uint page_index = index * 32u + bit;
                if (page_index < u_seed_page_allocation_count)
                    validate_page_record(page_index, false);
                bits &= bits - 1u;
            }
        }
    }
}

void finalize_publication()
{
    bool valid = header.publication_state == PUBLICATION_STAGING &&
        control.current_count == 0u && control.next_count == 0u &&
        control.overflow_flags == 0u && control.error_flags == 0u &&
        control.exhausted == 0u && header.exhausted == 0u &&
        header.pending_request_count == 0u &&
        header.allocation_failure_count == 0u &&
        header.validation_error_count == 0u &&
        header.validation_ready_page_count == header.allocation_count &&
        header.reserved2 <= u_root_override_capacity &&
        header.page_capacity == u_base_page_capacity +
                                    u_override_page_capacity &&
        header.free_base == u_base_page_capacity &&
        header.free_count == u_override_page_capacity &&
        header.allocation_cursor <= u_override_page_capacity &&
        header.allocation_count == header.allocation_cursor;
    if (!valid && header.validation_error_count == 0u)
        header.validation_error_count = 1u;
    control.publication_state = valid ? PUBLICATION_READY : PUBLICATION_FAILED;
    memoryBarrierBuffer();
    header.publication_state = control.publication_state;
}

void apply_history_patch(uint index)
{
    if (index >= u_history_patch_count)
        return;

    uint base = index * 4u;
    if (base > uint(dispatch_evidence_words.length()) ||
        uint(dispatch_evidence_words.length()) - base < 4u) {
        atomicOr(control.error_flags, ERROR_INVALID_SEGMENT);
        return;
    }

    uint target = dispatch_evidence_words[base];
    uint patch_index = dispatch_evidence_words[base + 1u];
    uint value = dispatch_evidence_words[base + 2u];
    uint reserved = dispatch_evidence_words[base + 3u];
    if (reserved != 0u) {
        atomicOr(control.error_flags, ERROR_INVALID_SEGMENT);
        return;
    }

    if (target == HISTORY_PATCH_FACET_HEAD) {
        if (patch_index >= uint(facet_history_head.length())) {
            atomicOr(control.error_flags, ERROR_INVALID_SEGMENT);
            return;
        }
        facet_history_head[patch_index] = value;
        return;
    }
    if (target == HISTORY_PATCH_NODE_NEXT) {
        if (patch_index >= uint(history_nodes.length())) {
            atomicOr(control.error_flags, ERROR_INVALID_SEGMENT);
            return;
        }
        history_nodes[patch_index].y = value;
        return;
    }
    atomicOr(control.error_flags, ERROR_INVALID_SEGMENT);
}

// Rebase operates on a freshly GPU-copied suffix. Only records that existed in
// the preceding append epoch are relocated; records appended after the copy are
// already encoded in the new epoch and must not be touched.
void rebase_segment(uint index)
{
    if (index >= u_rebase_segment_count)
        return;
    if (index >= uint(segments.length()) ||
        segments[index].root_offset < u_rebase_removed_root_count) {
        atomicOr(control.error_flags, ERROR_INVALID_SEGMENT);
        return;
    }
    segments[index].root_offset -= u_rebase_removed_root_count;
}

void rebase_history_node(uint index)
{
    if (index >= u_rebase_history_node_count)
        return;
    if (index >= uint(history_nodes.length())) {
        atomicOr(control.error_flags, ERROR_INVALID_SEGMENT);
        return;
    }

    uvec4 node = history_nodes[index];
    if ((node.x != SLOT_INVALID && node.x < u_rebase_removed_segment_count) ||
        (node.x == SLOT_INVALID && node.y != SLOT_INVALID) ||
        node.z < u_rebase_removed_root_count ||
        (node.y != SLOT_INVALID &&
         node.y < u_rebase_removed_root_count)) {
        atomicOr(control.error_flags, ERROR_INVALID_SEGMENT);
        return;
    }
    // Region span members retain a dense root-index arena slot but never
    // enter a facet chain. Their dummy segment/next must remain INVALID.
    if (node.x != SLOT_INVALID)
        node.x -= u_rebase_removed_segment_count;
    if (node.y != SLOT_INVALID)
        node.y -= u_rebase_removed_root_count;
    node.z -= u_rebase_removed_root_count;
    history_nodes[index] = node;
}

void seed_canonical_root(uint index)
{
    if (index >= header.reserved2 || index >= u_root_override_capacity) {
        atomicOr(control.error_flags, ERROR_INVALID_ROOT);
        return;
    }
    uint facet_id = cow_words[cow_root_facet_offset() + index];
    if (facet_id >= header.root_count) {
        atomicOr(control.error_flags, ERROR_INVALID_ROOT);
        return;
    }
    memoryBarrierBuffer();
    atomicExchange(cow_words[facet_id], index);
}

void patch_archive_root(uint patch_index)
{
    uint patch_word = patch_index * 6u;
    if (patch_word + 5u >= uint(dispatch_evidence_words.length()))
        return;
    uint facet_id = dispatch_evidence_words[patch_word];
    uint root_index = dispatch_evidence_words[patch_word + 1u];
    if (facet_id >= header.root_count || root_index >= u_root_override_capacity)
        return;
    cow_words[facet_id] = root_index;
    cow_words[cow_root_facet_offset() + root_index] = facet_id;
    uint node_word = cow_root_node_word(root_index);
    for (uint word = 0u; word < COW_NODE_WORDS; ++word)
        cow_words[node_word + word] =
            dispatch_evidence_words[patch_word + 2u + word];
}

void main()
{
    if (u_working_abi_version != 20u) {
        atomicOr(control.error_flags, ERROR_INVALID_SEGMENT);
        return;
    }
    uint index = gl_GlobalInvocationID.x;
    uint indexed_mode_index = u_indexed_mode_base + index;
    if (u_mode == MODE_BUILD_ARCHIVE_ROOT_DIRECTORY) {
        if (indexed_mode_index < u_indexed_mode_end && indexed_mode_index < u_root_override_capacity) {
            uint facet = cow_words[header.root_count + indexed_mode_index];
            if (facet < header.root_count)
                cow_words[facet] = indexed_mode_index;
        }
        return;
    }
    if (u_mode == MODE_PATCH_ARCHIVE_ROOTS) {
        if (indexed_mode_index < u_indexed_mode_end)
            patch_archive_root(indexed_mode_index);
        return;
    }
    if (u_mode == MODE_APPLY_HISTORY_PATCHES) {
        if (indexed_mode_index < u_indexed_mode_end)
            apply_history_patch(indexed_mode_index);
        return;
    }
    if (u_mode == MODE_REBASE_SEGMENTS) {
        if (indexed_mode_index < u_indexed_mode_end)
            rebase_segment(indexed_mode_index);
        return;
    }
    if (u_mode == MODE_REBASE_HISTORY_NODES) {
        if (indexed_mode_index < u_indexed_mode_end)
            rebase_history_node(indexed_mode_index);
        return;
    }
    if (u_mode == MODE_SEED_CANONICAL_ROOTS) {
        if (indexed_mode_index < u_indexed_mode_end)
            seed_canonical_root(indexed_mode_index);
        return;
    }
    if (u_mode == MODE_CHECKPOINT_ROOTS) {
        if (indexed_mode_index < u_indexed_mode_end)
            checkpoint_copy_root(indexed_mode_index);
        return;
    }
    if (u_mode == MODE_CHECKPOINT_PAGES) {
        checkpoint_copy_page(index);
        return;
    }
    if (u_mode == MODE_CLASSIFY) {
        if (index < control.current_count)
            classify_cell(index);
        return;
    }
    if (u_mode == MODE_VALIDATE_RECORDS) {
        validate_records(index);
        return;
    }
    if (index != 0u)
        return;
    if (u_mode == MODE_FINALIZE_LEVEL)
        finalize_level();
    else if (u_mode == MODE_PREPARE_VALIDATION)
        prepare_validation();
    else if (u_mode == MODE_FINALIZE_PUBLICATION)
        finalize_publication();
    else
        atomicOr(control.error_flags, ERROR_INVALID_SEGMENT);
}
