#version 140

// The host loads both stages as GLSL 4.30 only for this optional diagnostic
// variant. GL 3.x keeps the original 1.40 program without a storage block.
#ifdef GPU_PAINT_ENABLE_FAULT_DETAILS
#if __VERSION__ < 430
#error GPU_PAINT_FAULT_DETAILS_REQUIRES_GLSL_430
#endif
#define GPU_PAINT_FAULT_DETAILS 1
// Eight std140 uvec4 values match the tightly packed 128-byte host record;
// a std140 uint[32] would instead have a 16-byte stride and is NOT equivalent.
layout(std140) buffer PaintLookupFaultDetails { uvec4 paint_fault_words[8]; };
uniform bool gpu_paint_fault_details_enabled;
uniform int gpu_paint_fault_segment;
uniform int gpu_paint_fault_root_first;
uniform int gpu_paint_fault_root_count;
#endif

#define INTENSITY_CORRECTION 0.6

// normalized values for (-0.6/1.31, 0.6/1.31, 1./1.31)
const vec3 LIGHT_TOP_DIR = vec3(-0.4574957, 0.4574957, 0.7624929);
#define LIGHT_TOP_DIFFUSE    (0.8 * INTENSITY_CORRECTION)
#define LIGHT_TOP_SPECULAR   (0.125 * INTENSITY_CORRECTION)
#define LIGHT_TOP_SHININESS  20.0

// normalized values for (1./1.43, 0.2/1.43, 1./1.43)
const vec3 LIGHT_FRONT_DIR = vec3(0.6985074, 0.1397015, 0.6985074);
#define LIGHT_FRONT_DIFFUSE  (0.5 * INTENSITY_CORRECTION)

#define INTENSITY_AMBIENT    0.35

const vec3  ZERO    = vec3(0.0, 0.0, 0.0);
const float EPSILON = 0.0001;
const float DOMAIN_EPSILON = 0.00001;
const uint DOMAIN_FACET_DESC_WORD_STRIDE = 9u;
const int DOMAIN_MODE_MICRO_CELLS = 2;
const int DOMAIN_MODE_SOURCE_FACET_IMPLICIT = 3;
const uint HIERARCHY_RESIDENCY_MASK = 0x7u;
const uint HIERARCHY_UNIFORM = 1u;
const uint HIERARCHY_READY = 3u;
const uint HIERARCHY_INVALID_SLOT = 0xffffffffu;
const uint HIERARCHY_INVALID_GENERATION = 0u;
const uint HIERARCHY_MAX_LOOKUP_DEPTH = 31u;
const uint HIERARCHY_INHERITED_STATE = 254u;
// Mirrored by kGpuPaintCompactSubdivisionMarker in CompactSubdivision.hpp.
const uint HIERARCHY_COMPACT_SUBDIVISION_MARKER = 0x40000000u;
const uint HIERARCHY_BARYCENTRIC_DENOMINATOR = 1u << 24u;
const int HIERARCHY_ROOT_WORD_STRIDE = 4;
const int HIERARCHY_NODE_WORD_STRIDE = 4;
const int HIERARCHY_CHILD_BLOCK_WORD_STRIDE = 16;
const int HIERARCHY_POOL_SLOT_WORD_STRIDE = 4;
//BBS: add grey and orange
//const vec3 GREY = vec3(0.9, 0.9, 0.9);
const vec3 ORANGE = vec3(0.8, 0.4, 0.0);
const vec3 LightRed = vec3(0.78, 0.0, 0.0);
const vec3 LightBlue = vec3(0.73, 1.0, 1.0);
// Application material IDs 1..127 plus erase/default state 0.
// Keep in sync with kSurfacePaintMaterialCount / MeshResources.cpp.
const int FACET_STATE_COLOR_CAPACITY = 128;
uniform vec4 uniform_color;
// Display-only; mode 0 preserves ordinary scene/painter shading.
uniform int gpu_paint_thumbnail_mode;
uniform int layersCount;
uniform vec4 specificColorLayers[256]; // RGB and world Z, as in thumbnail.fs
uniform bool use_facet_state_buffer;
uniform bool use_domain_state_buffer;
// P3-W6 is display-only: these uniforms choose a complete label lookup source
// and optional fragment AA. They never change the discrete label texture, dirty
// append buffers, or committed paint state.
uniform bool sparse_preview_enabled;
uniform bool sparse_preview_display_aa_enabled;
// P4H-W2 reads only a host-verified READY persistent image. Roots own their
// categorical state; child pages and pool-slot metadata share physical slot
// indexing, and every payload fetch is preceded by READY/generation checks.
// Base samplers and the optional COW sampler are immutable for one draw. A
// STAGING/unverified image is
// rejected by the host for the whole mesh and is never bound here.
uniform bool persistent_hierarchy_preview_enabled;
uniform bool gpu_paint_compact_mixed_draw;
uniform bool gpu_paint_legacy_compact_baseline;
uniform usamplerBuffer gpu_paint_compact_group_buffer;
uniform usamplerBuffer gpu_paint_compact_group_tail_buffer;
uniform int gpu_paint_compact_group_count;
uniform int gpu_paint_compact_group_split_words;
// Structural-only overlay mode. Inherited leaves reveal the exact legacy
// TriangleSelector baseline already present in the framebuffer; they must
// never index the printable material palette.
uniform bool persistent_hierarchy_inherited_overlay_enabled;
uniform bool persistent_hierarchy_lod_heatmap_enabled;
uniform bool persistent_hierarchy_error_color_enabled;
// Fault-probe draws are wrapped in an occlusion query. Valid fragments discard;
// any surviving invalid lookup sample is polled asynchronously by the host and
// rejects this exact GPU publication tuple. Recovery must independently prove
// the current Page value; a stale CPU selector cannot substitute for it.
uniform bool persistent_hierarchy_fault_probe_only;
uniform usamplerBuffer persistent_hierarchy_root_buffer;
uniform usamplerBuffer persistent_hierarchy_child_buffer;
uniform usamplerBuffer persistent_hierarchy_slot_buffer;
uniform usamplerBuffer persistent_hierarchy_cow_override_buffer;
uniform bool persistent_hierarchy_cow_override_enabled;
// The parent sparse draw already supplies the parent-root list index through
// cow_override_index. It still performs the current-layer lookup when the
// current COW root list is non-empty, but avoids a redundant parent directory
// fetch for the common immutable-parent-only frame.
uniform bool gpu_paint_cow_parent_sparse_draw;
uniform int persistent_hierarchy_cow_root_capacity;
uniform int persistent_hierarchy_cow_root_count;
uniform int persistent_hierarchy_cow_base_page_capacity;
uniform int persistent_hierarchy_cow_page_capacity;
uniform int persistent_hierarchy_cow_page_count;
uniform usamplerBuffer persistent_hierarchy_cow_parent_override_buffer;
uniform bool persistent_hierarchy_cow_parent_override_enabled;
uniform int persistent_hierarchy_cow_parent_root_capacity;
uniform int persistent_hierarchy_cow_parent_root_count;
uniform int persistent_hierarchy_cow_parent_base_page_capacity;
uniform int persistent_hierarchy_cow_parent_page_capacity;
uniform int persistent_hierarchy_cow_parent_page_count;
uniform int persistent_hierarchy_root_count;
uniform bool persistent_hierarchy_implicit_default_roots;
uniform int persistent_hierarchy_page_capacity;
uniform usamplerBuffer facet_state_buffer;
uniform usamplerBuffer domain_facet_desc_buffer;
uniform usamplerBuffer domain_cell_state_buffer;
uniform int facet_state_color_count;
uniform int domain_facet_desc_count;
uniform int domain_mode;
uniform vec4 facet_state_colors[FACET_STATE_COLOR_CAPACITY];

uniform bool volume_mirrored;
uniform bool gpu_paint_use_source_mesh_buffer;
// Host-visible shader contract, also used by the regression's old-path probe.
// Legacy lighting retains its original smooth model_pos derivatives.
uniform bool gpu_paint_centroid_surface_position;

uniform mat4 view_model_matrix;
uniform mat3 view_normal_matrix;

in vec3 clipping_planes_dots;
in vec4 model_pos;
in vec4 world_pos;
centroid in vec3 gpu_paint_surface_position;
centroid in vec3 gpu_paint_surface_clipping_dots;
// GPU hover preview is transient. It never changes categorical paint state.
uniform bool gpu_height_preview_enabled;
uniform vec2 gpu_height_preview_z;
// Accepted stroke preview: sorted disjoint intervals, independent of READY.
uniform bool gpu_height_paint_enabled;
uniform samplerBuffer gpu_height_paint_bands;
uniform int gpu_height_paint_band_count;
uniform vec3 gpu_height_paint_z_row;
uniform vec4 gpu_height_paint_color;

bool height_paint_contains(float z)
{
    int low = 0, high = gpu_height_paint_band_count;
    while (low < high) {
        int mid = low + (high - low) / 2;
        vec2 band = texelFetch(gpu_height_paint_bands, mid).xy;
        if (z < band.x) high = mid;
        else if (z > band.y) low = mid + 1;
        else return true;
    }
    return false;
}


struct SlopeDetection
{
    bool actived;
	 float normal_z;
    mat3 volume_world_normal_matrix;
};
uniform SlopeDetection slope;

out vec4 out_color;

//BBS: add wireframe logic
// Match the vertex-stage centroid qualifier. This is essential for hierarchy
// lookup on sub-pixel sliver triangles under MSAA: default interpolation may be
// evaluated at an uncovered pixel centre and produce an out-of-simplex value.
centroid in vec3 barycentric_coordinates;
noperspective in vec3 gpu_paint_barycentric_plane;
flat in int source_facet_index;
flat in int cow_override_index;
flat in uint gpu_paint_compact_root_token;
flat in vec3 gpu_paint_source_facet_normal;
const float WIREFRAME_CORE_PIXEL_RADIUS = 0.30;
const float WIREFRAME_FADE_PIXEL_RADIUS = 0.65;
const float WIREFRAME_DENSITY_FADE_BEGIN_PX = 3.0;
const float WIREFRAME_DENSITY_FADE_END_PX = 5.0;
float edgeFactor(float lineWidth) {
    vec3 change_per_pixel = max(fwidth(barycentric_coordinates), vec3(1e-6));
    vec3 pixel_distance = max(barycentric_coordinates, vec3(0.0)) /
                          change_per_pixel;
    vec3 a3 = smoothstep(vec3(WIREFRAME_CORE_PIXEL_RADIUS * lineWidth),
                         vec3(WIREFRAME_FADE_PIXEL_RADIUS * lineWidth),
                         pixel_distance);
    return min(min(a3.x, a3.y), a3.z);
}

vec3 wireframe(vec3 fill, vec3 stroke, float lineWidth) {
    return mix(stroke, fill, edgeFactor(lineWidth));
	//if (any(lessThan(barycentric_coordinates, vec3(0.005, 0.005, 0.005))))
	//	return vec3(1.0, 0.0, 0.0);
	//else
	//	return fill;
}

vec3 getWireframeColor(vec3 fill) {
    float brightness = 0.2126 * fill.r + 0.7152 * fill.g + 0.0722 * fill.b;
    return (brightness > 0.75) ? vec3(0.11, 0.165, 0.208) : vec3(0.988, 0.988, 0.988);
}
uniform bool show_wireframe;

vec3 normalize_domain_barycentric(vec3 bary)
{
    vec3 clamped = max(bary, vec3(0.0));
    float sum = clamped.x + clamped.y + clamped.z;
    if (sum <= DOMAIN_EPSILON)
        return vec3(1.0, 0.0, 0.0);
    return clamped / sum;
}

uint domain_facet_desc_word(int facet_idx, uint word_offset)
{
    return texelFetch(domain_facet_desc_buffer, facet_idx * int(DOMAIN_FACET_DESC_WORD_STRIDE) + int(word_offset)).r;
}

// Returns screen-space coverage for the three barycentric line families that
// form the exact uniform micro-triangle lattice of one source facet. No line
// geometry is allocated: subdivision is fetched from the same authoritative
// facet descriptor used by domain-cell lookup. Derivative-based density fading
// hides grids whose spacing is below roughly one pixel, avoiding moire and an
// opaque dark surface while preserving the actual N-way subdivision on zoom.
float gpu_paint_micro_cell_wire_coverage(int facet_idx, vec3 bary)
{
    if (persistent_hierarchy_preview_enabled || !show_wireframe ||
        !use_domain_state_buffer ||
        domain_mode != DOMAIN_MODE_MICRO_CELLS ||
        facet_idx < 0 || facet_idx >= domain_facet_desc_count)
        return 0.0;

    uint subdivision = max(domain_facet_desc_word(facet_idx, 5u), 1u);
    if (subdivision <= 1u)
        return 0.0;

    vec3 scaled_bary = normalize_domain_barycentric(bary) * float(subdivision);
    vec3 grid_change_per_pixel = max(fwidth(scaled_bary), vec3(1e-5));
    vec3 nearest_line_grid_distance = abs(fract(scaled_bary + vec3(0.5)) - vec3(0.5));
    vec3 nearest_line_pixel_distance = nearest_line_grid_distance / grid_change_per_pixel;

    // A narrow solid core plus a short anti-aliased shoulder keeps the lattice
    // crisp without changing the categorical paint edge underneath.
    vec3 line_coverage = vec3(1.0) - smoothstep(
        vec3(WIREFRAME_CORE_PIXEL_RADIUS),
        vec3(WIREFRAME_FADE_PIXEL_RADIUS), nearest_line_pixel_distance);

    // Each barycentric family may have a different projected spacing. Fade it
    // independently so a resolvable family remains visible on skinny facets.
    vec3 pixels_per_cell = vec3(1.0) / grid_change_per_pixel;
    // Below roughly three pixels per cell the lattice aliases into the dotted
    // moire pattern of an under-sampled N=256/512 grid. Keep it fully hidden at
    // that scale, then fade it in only as individual triangles become legible.
    vec3 density_visibility = smoothstep(
        vec3(WIREFRAME_DENSITY_FADE_BEGIN_PX),
        vec3(WIREFRAME_DENSITY_FADE_END_PX), pixels_per_cell);
    return clamp(max(max(line_coverage.x * density_visibility.x,
                         line_coverage.y * density_visibility.y),
                     line_coverage.z * density_visibility.z), 0.0, 1.0);
}

uint lookup_domain_cell_id(int facet_idx, vec3 bary)
{
    if (facet_idx < 0 || facet_idx >= domain_facet_desc_count)
        return 0u;

    uint first_cell = domain_facet_desc_word(facet_idx, 3u);
    uint cell_count = domain_facet_desc_word(facet_idx, 4u);
    uint subdivision = max(domain_facet_desc_word(facet_idx, 5u), 1u);
    if (cell_count == 0u)
        return first_cell;

    vec3 normalized_bary = normalize_domain_barycentric(bary);
    float scaled_u = clamp(normalized_bary.y * float(subdivision), 0.0, float(subdivision) - DOMAIN_EPSILON);
    float scaled_v = clamp(normalized_bary.z * float(subdivision), 0.0, float(subdivision) - DOMAIN_EPSILON);

    uint row = min(uint(floor(scaled_v)), subdivision - 1u);
    uint col_limit = max(subdivision - row, 1u);
    uint col = min(uint(floor(scaled_u)), col_limit - 1u);
    float frac_u = scaled_u - float(col);
    float frac_v = scaled_v - float(row);

    uint row_start = row * (2u * subdivision - row);
    uint local_offset = 2u * col;
    if (col + row + 1u < subdivision && (frac_u + frac_v) > 1.0)
        local_offset += 1u;

    uint local_cell = min(row_start + local_offset, cell_count - 1u);
    return first_cell + local_cell;
}

vec4 domain_palette_color(uint facet_state)
{
    int color_idx = int(min(facet_state, uint(max(facet_state_color_count - 1, 0))));
    return facet_state_colors[color_idx];
}

uint sample_domain_state(int facet_idx, vec3 bary)
{
    if (domain_mode == DOMAIN_MODE_SOURCE_FACET_IMPLICIT)
        return texelFetch(domain_cell_state_buffer, facet_idx).r;

    uint cell_idx = lookup_domain_cell_id(facet_idx, bary);
    return texelFetch(domain_cell_state_buffer, int(cell_idx)).r;
}

vec4 resolve_domain_state_color(int facet_idx, vec3 bary, bool apply_display_aa)
{
    uint center_state = sample_domain_state(facet_idx, bary);
    if (!apply_display_aa)
        return domain_palette_color(center_state);

    vec3 bary_dx = dFdx(bary);
    vec3 bary_dy = dFdy(bary);
    vec3 sample_offset_a = (bary_dx + bary_dy) * 0.375;
    vec3 sample_offset_b = (bary_dx - bary_dy) * 0.375;

    uint state_a = sample_domain_state(facet_idx, bary + sample_offset_a);
    uint state_b = sample_domain_state(facet_idx, bary - sample_offset_a);
    uint state_c = sample_domain_state(facet_idx, bary + sample_offset_b);
    uint state_d = sample_domain_state(facet_idx, bary - sample_offset_b);

    if (state_a == center_state &&
        state_b == center_state &&
        state_c == center_state &&
        state_d == center_state)
        return domain_palette_color(center_state);

    vec4 accum = domain_palette_color(center_state);
    accum += domain_palette_color(state_a);
    accum += domain_palette_color(state_b);
    accum += domain_palette_color(state_c);
    accum += domain_palette_color(state_d);
    return accum * 0.2;
}

// Frozen P4H lookup-coordinate contract. q1 and q2 are floored independently
// from the fragment shader's binary32 inputs at D=2^24. Multiplication by this
// power of two only adjusts the IEEE-754 exponent, so floor has the same result
// as the CPU oracle's explicit significand shift. q1 owns clamp priority; q2 is
// restricted to the remaining simplex interval and q0 is derived. In
// particular, this function must not normalize all three floats or use largest
// remainder allocation: those paths caused one-unit CPU/GPU disagreements at
// deep dyadic boundaries. Invalid interpolants fail before any page fetch.
bool quantize_persistent_hierarchy_barycentric(
    vec3 bary, out uvec3 numerators)
{
    if (any(isnan(bary)) || any(isinf(bary)) ||
        !any(greaterThan(bary, vec3(0.0))))
        return false;

    // Never turn a genuinely extrapolated fragment coordinate into a valid but
    // remote hierarchy point. Before centroid interpolation this happened on
    // MSAA-covered, sub-pixel slivers: clamping the negative coordinate below
    // mapped the pixel to a far edge/corner and stretched paint along the whole
    // source triangle. The tolerance only admits ordinary interpolation noise.
    const float simplex_epsilon = 1e-4;
    float bary_sum = bary.x + bary.y + bary.z;
    if (any(lessThan(bary, vec3(-simplex_epsilon))) ||
        any(greaterThan(bary, vec3(1.0 + simplex_epsilon))) ||
        abs(bary_sum - 1.0) > 1e-3)
        return false;

    float clamped_y = clamp(bary.y, 0.0, 1.0);
    float clamped_z = clamp(bary.z, 0.0, 1.0);
    uint q1 = uint(floor(
        clamped_y * float(HIERARCHY_BARYCENTRIC_DENOMINATOR)));
    uint q2_unclamped = uint(floor(
        clamped_z * float(HIERARCHY_BARYCENTRIC_DENOMINATOR)));
    q1 = min(q1, HIERARCHY_BARYCENTRIC_DENOMINATOR);
    uint q2 = min(q2_unclamped,
                  HIERARCHY_BARYCENTRIC_DENOMINATOR - q1);
    numerators = uvec3(
        HIERARCHY_BARYCENTRIC_DENOMINATOR - q1 - q2, q1, q2);
    return true;
}

// The Page walker and interval preview must use identical integer ties and
// the rotated third child; different rules select the wrong side of an edge.
uint persistent_hierarchy_child(uvec3 local, out uvec3 next_local)
{
    uint denominator = HIERARCHY_BARYCENTRIC_DENOMINATOR;
    if (local.x >= denominator - local.x) {
        next_local = uvec3(local.x - (denominator - local.x), local.y * 2u, local.z * 2u);
        return 0u;
    }
    if (local.y >= denominator - local.y) {
        next_local = uvec3(local.x * 2u, local.y - (denominator - local.y), local.z * 2u);
        return 1u;
    }
    if (local.z >= denominator - local.z) {
        next_local = uvec3(local.y * 2u, local.z - (denominator - local.z), local.x * 2u);
        return 2u;
    }
    next_local = uvec3(denominator - local.z * 2u, denominator - local.x * 2u,
                      denominator - local.y * 2u);
    return 3u;
}

// TriangleSelector's ordered one- and two-edge midpoint templates. All
// coordinates retain the same denominator and equality goes to the first child.
uint subdivision_child(uint split, uvec3 local, out uvec3 next_local)
{
    if (split == 0u) return persistent_hierarchy_child(local, next_local);
    uint special = (split - 1u) % 3u;
    uint a = local[special], b = local[(special + 1u) % 3u], c = local[(special + 2u) % 3u];
    if (split < 4u) {
        if (b >= c) { next_local = uvec3(a, b-c, 2u*c); return 0u; }
        next_local = uvec3(2u*b, c-b, a); return 1u;
    }
    uint d = HIERARCHY_BARYCENTRIC_DENOMINATOR;
    if (a >= d-a) { next_local = uvec3(a-(d-a), 2u*b, 2u*c); return 0u; }
    if (a >= c) { next_local = uvec3(2u*(a-c), b-(a-c), 2u*c); return 1u; }
    next_local = uvec3(b, c-a, 2u*a); return 2u;
}

uint trail_subdivision(uvec3 words, uint depth)
{
    uint bit = 3u * depth;
    uint index = bit / 32u, shift = bit % 32u;
    uint value = words[index] >> shift;
    if (shift > 29u) value |= words[index + 1u] << (32u - shift);
    return value & 7u;
}

uniform usamplerBuffer gpu_gap_preview_buffer;
uniform int gpu_gap_preview_count;

int gap_preview_state(int facet_idx, vec3 bary)
{
    if (gpu_gap_preview_count <= 0 || facet_idx < 0) return -1;
    uvec3 local;
    if (!quantize_persistent_hierarchy_barycentric(bary, local)) return -1;
    int lo = 0, hi = gpu_gap_preview_count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        uvec4 row = texelFetch(gpu_gap_preview_buffer, 2 * mid);
        if (row.x < uint(facet_idx)) { lo = mid + 1; continue; }
        if (row.x > uint(facet_idx)) { hi = mid; continue; }
        uvec4 trail = texelFetch(gpu_gap_preview_buffer, 2 * mid + 1);
        if (trail.w > 16u) return -1;
        // Compare only through the first differing ordinal. Beyond that
        // point this member's captured templates belong to a different path.
        uvec3 point = local;
        int comparison = 0;
        for (uint depth = 0u; depth < trail.w; ++depth) {
            uint split = trail_subdivision(trail.xyz, depth);
            if (split == 7u) return -1;
            uvec3 next_local;
            uint child = subdivision_child(split, point, next_local);
            uint expected = (row.y >> (30u - 2u * depth)) & 3u;
            if (child != expected) { comparison = child < expected ? -1 : 1; break; }
            point = next_local;
        }
        if (comparison == 0) return row.w < uint(FACET_STATE_COLOR_CAPACITY) ? int(row.w) : -1;
        if (comparison < 0) hi = mid;
        else lo = mid + 1;
    }
    return -1;
}

// Both endpoints have unit sum. Bound their final perspective-correct
// displacement, including ill-conditioned thin facets, in screen pixels.
bool persistent_center_offset_bounded(vec3 origin, vec3 candidate, vec3 dx, vec3 dy)
{
    const float max_distance_px = 1.0 / 32.0;
    vec3 a = dx - candidate * (dx.x + dx.y + dx.z);
    vec3 b = dy - candidate * (dy.x + dy.y + dy.z);
    vec3 c = candidate - origin;
    vec3 determinants = cross(a, b);
    vec3 sizes = abs(determinants);
    int axis = sizes.x >= sizes.y && sizes.x >= sizes.z ? 0 :
        (sizes.y >= sizes.z ? 1 : 2);
    int j = (axis + 1) % 3;
    int k = (axis + 2) % 3;
    float determinant = determinants[axis];
    float product_scale = abs(a[j] * b[k]) + abs(a[k] * b[j]);
    if (!(abs(determinant) > product_scale * 1e-5)) return false;
    vec3 numerator_x = cross(c, b);
    vec3 numerator_y = cross(a, c);
    vec2 verified_offset = vec2(numerator_x[axis], numerator_y[axis]) / determinant;
    return !any(isnan(verified_offset)) && !any(isinf(verified_offset)) &&
        dot(verified_offset, verified_offset) <= max_distance_px * max_distance_px;
}

// A rasterized edge can still produce a slightly negative centroid weight.
// Repair only the centre lookup of source geometry, never an AA neighbour.
// Keep the quantizer above frozen: valid binary32 inputs pass through unchanged.
// Screen-space distance is essential here. A barycentric-only clamp can move
// far along a long thin facet and stretch a remote paint label across it.
bool persistent_center_edge_candidate(vec3 bary, vec3 dx, vec3 dy,
    vec2 offset, int edge, int other_edge, out vec3 candidate)
{
    const float max_distance_px = 1.0 / 32.0;
    if (any(isnan(offset)) || any(isinf(offset)) ||
        dot(offset, offset) > max_distance_px * max_distance_px)
        return false;
    vec3 weights = bary + dx * offset.x + dy * offset.y;
    // Only remove the rounding residue at an analytically intersected edge.
    // Bound that residue in pixels too, not in the aspect-dependent simplex.
    if (edge == 0 || other_edge == 0) {
        if (abs(weights.x) > length(vec2(dx.x, dy.x)) / 1024.0)
            return false;
        weights.x = 0.0;
    }
    if (edge == 1 || other_edge == 1) {
        if (abs(weights.y) > length(vec2(dx.y, dy.y)) / 1024.0)
            return false;
        weights.y = 0.0;
    }
    if (edge == 2 || other_edge == 2) {
        if (abs(weights.z) > length(vec2(dx.z, dy.z)) / 1024.0)
            return false;
        weights.z = 0.0;
    }
    float sum = weights.x + weights.y + weights.z;
    if (any(isnan(weights)) || any(isinf(weights)) ||
        any(lessThan(weights, vec3(0.0))) || !(sum > 0.0) || isinf(sum))
        return false;
    candidate = weights / sum;
    // Verify the FINAL normalized point too: snapping even rounding residue
    // can move far along an ill-conditioned, very thin facet.
    return persistent_center_offset_bounded(bary, candidate, dx, dy);
}

vec3 persistent_center_lookup_barycentric(vec3 bary, vec3 plane,
    vec3 plane_dx, vec3 plane_dy)
{
    // This is the same acceptance envelope as the frozen quantizer. Do not
    // normalize ordinary coordinates, including its existing edge tolerance.
    if (any(isnan(bary)) || any(isinf(bary))) return bary;
    float sum = bary.x + bary.y + bary.z;
    float sum_error = abs(sum - 1.0);
    if (all(greaterThanEqual(bary, vec3(-1e-4))) &&
        all(lessThanEqual(bary, vec3(1.0 + 1e-4))) && sum_error <= 1e-3)
        return bary;
    // Sum-only interpolation drift has a separate bounded repair. Do not
    // combine it with an extrapolated edge or relax the hierarchy quantizer.
    bool repair_sum = sum_error > 1e-3 && sum_error <= 1.0 / 256.0 &&
        all(greaterThanEqual(bary, vec3(0.0))) &&
        all(lessThanEqual(bary, vec3(1.0)));
    // A covered MSAA centroid can drift by more than 1/1024 at a thin edge
    // (#19214: -0.00118185). This limit only admits candidates for the
    // 1/32-pixel projection test below. The hierarchy quantizer stays strict.
    const float edge_repair_limit = 1.0 / 512.0;
    if ((!repair_sum && (any(lessThan(bary, vec3(-edge_repair_limit))) ||
        any(greaterThan(bary, vec3(1.0 + edge_repair_limit))) ||
        sum_error > 1e-5)) ||
        any(isnan(plane)) || any(isinf(plane)) ||
        any(isnan(plane_dx)) || any(isinf(plane_dx)) ||
        any(isnan(plane_dy)) || any(isinf(plane_dy)))
        return bary;

    // sum(plane) is reciprocal clip.w. Its maximum over this pixel bounds
    // reciprocal w at ANY centroid location, including perspective views.
    // Scaling the gradients by that maximum makes the computed displacement
    // conservative; actual displacement is no larger. No viewport uniform,
    // extra source-mesh fetch or per-facet allocation is needed.
    // Use a full pixel per axis so the bound also holds if the non-centroid
    // varying is evaluated away from the centre within the pixel.
    float reciprocal_w_bound = abs(plane.x + plane.y + plane.z) +
        abs(plane_dx.x + plane_dx.y + plane_dx.z) +
        abs(plane_dy.x + plane_dy.y + plane_dy.z);
    if (!(reciprocal_w_bound > 0.0) || isinf(reciprocal_w_bound))
        return bary;
    vec3 dx = plane_dx / reciprocal_w_bound;
    vec3 dy = plane_dy / reciprocal_w_bound;
    vec3 area = cross(dx, dy);
    if (any(isnan(dx)) || any(isinf(dx)) ||
        any(isnan(dy)) || any(isinf(dy)) ||
        any(isnan(area)) || any(isinf(area)) || all(equal(area, vec3(0.0))))
        return bary;
    if (repair_sum) {
        // The frozen quantizer uses Y/Z and reconstructs X. Retain those exact
        // coordinates, rather than rescaling them across a paint boundary.
        vec3 candidate = vec3(1.0 - bary.y - bary.z, bary.y, bary.z);
        vec3 from_xz = vec3(bary.x, 1.0 - bary.x - bary.z, bary.z);
        vec3 from_xy = vec3(bary.x, bary.y, 1.0 - bary.x - bary.y);
        // We cannot infer which interpolated component drifted. Require ALL
        // three pair-preserving interpretations to agree within 1/32 pixel.
        // Using raw non-unit-sum bary here would not describe a surface point.
        if (any(lessThan(candidate, vec3(0.0))) ||
            any(lessThan(from_xz, vec3(0.0))) || any(lessThan(from_xy, vec3(0.0))) ||
            !persistent_center_offset_bounded(from_xz, candidate, dx, dy) ||
            !persistent_center_offset_bounded(from_xy, candidate, dx, dy))
            return bary;
        return candidate;
    }
    vec3 origin = bary / sum;
    vec3 result = bary;
    float best_distance_sq = 1.0 / (32.0 * 32.0);
    // The nearest point in a triangle is on an edge or at a vertex. Work in
    // screen space instead of clamping and renormalizing the original weights.
    for (int edge = 0; edge < 3; ++edge) {
        vec2 gradient = vec2(dx[edge], dy[edge]);
        float norm_sq = dot(gradient, gradient);
        vec3 candidate;
        if (norm_sq > 0.0 && !isinf(norm_sq)) {
            vec2 offset = -origin[edge] * gradient / norm_sq;
            if (dot(offset, offset) <= best_distance_sq &&
                persistent_center_edge_candidate(origin, dx, dy,
                    offset, edge, -1, candidate)) {
                best_distance_sq = dot(offset, offset);
                result = candidate;
            }
        }
        int next = (edge + 1) % 3;
        float determinant = dx[edge] * dy[next] - dy[edge] * dx[next];
        if (determinant != 0.0 && !isinf(determinant)) {
            vec2 offset = vec2(
                dy[edge] * origin[next] - dy[next] * origin[edge],
                dx[next] * origin[edge] - dx[edge] * origin[next]) / determinant;
            if (dot(offset, offset) <= best_distance_sq &&
                persistent_center_edge_candidate(origin, dx, dy,
                    offset, edge, next, candidate)) {
                best_distance_sq = dot(offset, offset);
                result = candidate;
            }
        }
    }
    // If no nearby point is demonstrable, keep the original value. The normal
    // invalid_barycentric fault path will retain its original diagnostic.
    return result;
}

#ifdef GPU_PAINT_MACOS_CENTER_REPAIR
// On grazing MSAA facets the two steep weights can lose their sum together.
// Check an independently interpolated covered position before trusting a pair.
// These are the same source buffers and matrices used by the vertex shader.
uniform samplerBuffer gpu_paint_source_position_buffer;
uniform usamplerBuffer gpu_paint_source_facet_index_buffer;
uniform mat4 projection_matrix;
uniform vec4 gpu_paint_viewport;

vec3 macos_source_corner(int index)
{
    int p = int(texelFetch(gpu_paint_source_facet_index_buffer, index).r) * 3;
    return vec3(texelFetch(gpu_paint_source_position_buffer, p).r,
        texelFetch(gpu_paint_source_position_buffer, p + 1).r,
        texelFetch(gpu_paint_source_position_buffer, p + 2).r);
}

vec3 macos_checked_center(vec3 bary, vec3 dx, vec3 dy)
{
    // Leave the shared quantizer, its successful repairs and AA taps alone.
    float error = abs(bary.x + bary.y + bary.z - 1.0);
    if (!(error > 1e-5 && error <= 1.0 / 256.0) ||
        any(lessThan(bary, vec3(-1.0 / 1024.0))) ||
        any(greaterThan(bary, vec3(1.0 + 1.0 / 1024.0))) ||
        source_facet_index < 0 || any(lessThanEqual(gpu_paint_viewport.zw, vec2(0.0))))
        return bary;
    // At least one weight must change by over 16 per pixel at this depth.
    vec3 slope = max(abs(dx), abs(dy));
    if (!(gl_FragCoord.w > 0.0) ||
        !(max(max(slope.x, slope.y), slope.z) > 16.0 * gl_FragCoord.w) ||
        any(isnan(slope)) || any(isinf(slope))) return bary;

    uvec3 ignored;
    if (quantize_persistent_hierarchy_barycentric(bary, ignored)) return bary;

    int first = source_facet_index * 3;
    vec3 a = macos_source_corner(first);
    vec3 ab = macos_source_corner(first + 1) - a;
    vec3 ac = macos_source_corner(first + 2) - a;
    mat4 mvp = projection_matrix * view_model_matrix;
    vec4 reference = mvp * vec4(gpu_paint_surface_position, 1.0);
    if (!(reference.w > 0.0)) return bary;
    vec2 ndc = reference.xy / reference.w;
    vec2 scale = 0.5 * gpu_paint_viewport.zw;
    vec2 pixel = gpu_paint_viewport.xy + (ndc + 1.0) * scale;
    const float limit = 1.0 / 32.0;
    if (!all(lessThanEqual(abs(pixel - gl_FragCoord.xy), vec2(0.5 + limit)))) return bary;

    // Prefer the original Y/Z pair. If that point is invalid or too far
    // away, keep the closer of the other two bounded interpretations.
    vec3 best = bary;
    float best_d2 = limit * limit;
    for (int i = 0; i < 3; ++i) {
        vec3 candidate = i == 0 ? vec3(1.0 - bary.y - bary.z, bary.y, bary.z) :
                         i == 1 ? vec3(bary.x, 1.0 - bary.x - bary.z, bary.z) :
                                  vec3(bary.x, bary.y, 1.0 - bary.x - bary.y);
        if (any(lessThan(candidate, vec3(0.0)))) continue;
        vec4 projected = mvp * vec4(a + candidate.y * ab + candidate.z * ac, 1.0);
        if (!(projected.w > 0.0)) continue;
        vec2 delta = (projected.xy / projected.w - ndc) * scale;
        float d2 = dot(delta, delta);
        if (d2 <= best_d2) {
            if (i == 0) return candidate;
            best = candidate;
            best_d2 = d2;
        }
    }
    return best;
}
#endif

// Resolves the deepest terminal leaf for one source-facet barycentric point.
// Child order and the central-child orientation exactly mirror
// gpu_paint_sparse_lookup_reference(). The loop is statically bounded; it does
// not spin on ALLOCATING/invalid data. A defensive failure returns false before
// reading the suspect page, even though the host publication Gate has already
// validated the full reachable image.
uvec4 persistent_hierarchy_root_record(int facet_idx)
{
    if (persistent_hierarchy_cow_override_enabled &&
        (!gpu_paint_cow_parent_sparse_draw ||
         persistent_hierarchy_cow_root_count > 0)) {
        // The compact override draw already knows the published override-list
        // index. Full-mesh compatibility draws retain the directory lookup.
        uint override_index = !gpu_paint_cow_parent_sparse_draw &&
            cow_override_index >= 0 ?
            uint(cow_override_index) :
            texelFetch(persistent_hierarchy_cow_override_buffer, facet_idx).r;
        if (override_index < uint(persistent_hierarchy_cow_root_count) &&
            override_index < uint(persistent_hierarchy_cow_root_capacity) &&
            texelFetch(persistent_hierarchy_cow_override_buffer,
                persistent_hierarchy_root_count +
                    int(override_index)).r == uint(facet_idx)) {
            int word = persistent_hierarchy_root_count +
                persistent_hierarchy_cow_root_capacity +
                int(override_index) * HIERARCHY_NODE_WORD_STRIDE;
            return uvec4(
                texelFetch(persistent_hierarchy_cow_override_buffer, word).r,
                texelFetch(persistent_hierarchy_cow_override_buffer, word + 1).r,
                texelFetch(persistent_hierarchy_cow_override_buffer, word + 2).r,
                texelFetch(persistent_hierarchy_cow_override_buffer, word + 3).r);
        }
    }
    if (persistent_hierarchy_cow_parent_override_enabled) {
        // Parent-only facets are submitted by the checkpoint-prefix sparse
        // pass. The current layer is queried above first, so a facet repeated
        // in both root lists still resolves to the newest state irrespective
        // of depth-test early rejection between the two geometry passes.
        uint override_index = gpu_paint_cow_parent_sparse_draw &&
            cow_override_index >= 0 ? uint(cow_override_index) :
            texelFetch(persistent_hierarchy_cow_parent_override_buffer,
                       facet_idx).r;
        if (override_index <
                uint(persistent_hierarchy_cow_parent_root_count) &&
            override_index <
                uint(persistent_hierarchy_cow_parent_root_capacity) &&
            texelFetch(persistent_hierarchy_cow_parent_override_buffer,
                       persistent_hierarchy_root_count +
                           int(override_index)).r == uint(facet_idx)) {
            int word = persistent_hierarchy_root_count +
                persistent_hierarchy_cow_parent_root_capacity +
                int(override_index) * HIERARCHY_NODE_WORD_STRIDE;
            return uvec4(
                texelFetch(persistent_hierarchy_cow_parent_override_buffer,
                           word).r,
                texelFetch(persistent_hierarchy_cow_parent_override_buffer,
                           word + 1).r,
                texelFetch(persistent_hierarchy_cow_parent_override_buffer,
                           word + 2).r,
                texelFetch(persistent_hierarchy_cow_parent_override_buffer,
                           word + 3).r);
        }
    }
    int word = persistent_hierarchy_implicit_default_roots ? 0 :
        facet_idx * HIERARCHY_ROOT_WORD_STRIDE;
    return uvec4(texelFetch(persistent_hierarchy_root_buffer, word).r,
                 texelFetch(persistent_hierarchy_root_buffer, word + 1).r,
                 texelFetch(persistent_hierarchy_root_buffer, word + 2).r,
                 texelFetch(persistent_hierarchy_root_buffer, word + 3).r);
}

int persistent_hierarchy_cow_page_offset()
{
    return persistent_hierarchy_root_count +
        persistent_hierarchy_cow_root_capacity * 5;
}

int persistent_hierarchy_cow_parent_page_offset()
{
    // Root metadata and the resident cache are real signed TBO coordinates.
    // Page handles remain unsigned virtual addresses until block translation.
    int words = textureSize(persistent_hierarchy_cow_parent_override_buffer);
    if (persistent_hierarchy_root_count < 0 ||
        persistent_hierarchy_cow_parent_root_capacity < 0 ||
        persistent_hierarchy_root_count > words ||
        persistent_hierarchy_cow_parent_root_capacity >
            (words - persistent_hierarchy_root_count) / 5)
        return -1;
    return persistent_hierarchy_root_count +
        persistent_hierarchy_cow_parent_root_capacity * 5;
}

// A Page handle is not a flattened texel offset. Select its virtual block
// first; only a checked resident cache slot may become a signed TBO address.
uniform int persistent_hierarchy_cow_parent_archive_block_count;
int persistent_hierarchy_parent_payload_word(uint local_page, uint field)
{
    int signed_offset = persistent_hierarchy_cow_parent_page_offset();
    int signed_blocks = persistent_hierarchy_cow_parent_archive_block_count;
    if (signed_offset < 0 || signed_blocks < 0 || field > 16u)
        return -1;
    uint offset = uint(signed_offset);
    uint available = uint(textureSize(persistent_hierarchy_cow_parent_override_buffer)) - offset;
    if (signed_blocks == 0) {
        // Unpaged compatibility buffers keep the signed, actual-texel limit.
        if (available < field + 4u ||
            local_page > (available - field - 4u) / 20u)
            return -1;
        return int(offset + local_page * 20u + field);
    }
    uint blocks = uint(signed_blocks);
    uint block = local_page / 4096u;
    if (blocks > available || block >= blocks)
        return -1;
    uint resident = texelFetch(persistent_hierarchy_cow_parent_override_buffer,
                              int(offset + block)).r;
    available -= blocks;
    if (resident >= available / 81920u)
        return -1;
    return int(offset + blocks + resident * 81920u +
               (local_page % 4096u) * 20u + field);
}

uvec2 persistent_hierarchy_slot_generation_state(uint slot)
{
    if (persistent_hierarchy_cow_override_enabled &&
        slot >= uint(persistent_hierarchy_cow_base_page_capacity)) {
        uint local_slot = slot -
            uint(persistent_hierarchy_cow_base_page_capacity);
        if (local_slot >= uint(persistent_hierarchy_cow_page_count) ||
            local_slot >= uint(persistent_hierarchy_cow_page_capacity))
            return uvec2(HIERARCHY_INVALID_SLOT);
        int word = persistent_hierarchy_cow_page_offset() +
            int(local_slot) * 20 + 16;
        return uvec2(
            texelFetch(persistent_hierarchy_cow_override_buffer, word + 1).r,
            texelFetch(persistent_hierarchy_cow_override_buffer, word + 2).r);
    }
    if (persistent_hierarchy_cow_parent_override_enabled &&
        slot >= uint(persistent_hierarchy_cow_parent_base_page_capacity) &&
        slot < uint(persistent_hierarchy_cow_base_page_capacity)) {
        uint local_slot = slot -
            uint(persistent_hierarchy_cow_parent_base_page_capacity);
        if (local_slot >= uint(persistent_hierarchy_cow_parent_page_count) ||
            local_slot >= uint(persistent_hierarchy_cow_parent_page_capacity))
            return uvec2(HIERARCHY_INVALID_SLOT);
        int word = persistent_hierarchy_parent_payload_word(local_slot, 16u);
        if (word < 0) return uvec2(HIERARCHY_INVALID_SLOT);
        return uvec2(
            texelFetch(persistent_hierarchy_cow_parent_override_buffer,
                       word + 1).r,
            texelFetch(persistent_hierarchy_cow_parent_override_buffer,
                       word + 2).r);
    }
    int word = int(slot) * HIERARCHY_POOL_SLOT_WORD_STRIDE;
    return uvec2(texelFetch(persistent_hierarchy_slot_buffer, word + 1).r,
                 texelFetch(persistent_hierarchy_slot_buffer, word + 2).r);
}

uvec4 persistent_hierarchy_child_record(uint slot, uint child)
{
    int word = 0;
    if (persistent_hierarchy_cow_override_enabled &&
        slot >= uint(persistent_hierarchy_cow_base_page_capacity)) {
        uint local_slot = slot -
            uint(persistent_hierarchy_cow_base_page_capacity);
        if (local_slot >= uint(persistent_hierarchy_cow_page_count) ||
            local_slot >= uint(persistent_hierarchy_cow_page_capacity))
            return uvec4(HIERARCHY_INVALID_SLOT);
        word = persistent_hierarchy_cow_page_offset() +
            int(local_slot) * 20 + int(child) * HIERARCHY_NODE_WORD_STRIDE;
        return uvec4(
            texelFetch(persistent_hierarchy_cow_override_buffer, word).r,
            texelFetch(persistent_hierarchy_cow_override_buffer, word + 1).r,
            texelFetch(persistent_hierarchy_cow_override_buffer, word + 2).r,
            texelFetch(persistent_hierarchy_cow_override_buffer, word + 3).r);
    }
    if (persistent_hierarchy_cow_parent_override_enabled &&
        slot >= uint(persistent_hierarchy_cow_parent_base_page_capacity) &&
        slot < uint(persistent_hierarchy_cow_base_page_capacity)) {
        uint local_slot = slot -
            uint(persistent_hierarchy_cow_parent_base_page_capacity);
        if (local_slot >= uint(persistent_hierarchy_cow_parent_page_count) ||
            local_slot >= uint(persistent_hierarchy_cow_parent_page_capacity))
            return uvec4(HIERARCHY_INVALID_SLOT);
        if (child >= 4u) return uvec4(HIERARCHY_INVALID_SLOT);
        word = persistent_hierarchy_parent_payload_word(local_slot,
            child * uint(HIERARCHY_NODE_WORD_STRIDE));
        if (word < 0) return uvec4(HIERARCHY_INVALID_SLOT);
        return uvec4(
            texelFetch(persistent_hierarchy_cow_parent_override_buffer,
                       word).r,
            texelFetch(persistent_hierarchy_cow_parent_override_buffer,
                       word + 1).r,
            texelFetch(persistent_hierarchy_cow_parent_override_buffer,
                       word + 2).r,
            texelFetch(persistent_hierarchy_cow_parent_override_buffer,
                       word + 3).r);
    }
    word = int(slot) * HIERARCHY_CHILD_BLOCK_WORD_STRIDE +
           int(child) * HIERARCHY_NODE_WORD_STRIDE;
    return uvec4(texelFetch(persistent_hierarchy_child_buffer, word).r,
                 texelFetch(persistent_hierarchy_child_buffer, word + 1).r,
                 texelFetch(persistent_hierarchy_child_buffer, word + 2).r,
                 texelFetch(persistent_hierarchy_child_buffer, word + 3).r);
}
// Page handles and generations were checked by the background compiler.
// Display bounds still fail visibly rather than becoming a default color.
uint compact_group_word(uint word)
{
    uint split = uint(gpu_paint_compact_group_split_words);
    if (word < split) return texelFetch(gpu_paint_compact_group_buffer, int(word)).r;
    return texelFetch(gpu_paint_compact_group_tail_buffer, int(word - split)).r;
}

bool lookup_compact_display_leaf(
    vec3 bary, out uint leaf_state, out uint leaf_depth,
    out vec3 leaf_bary)
{
    leaf_state = 0u;
    leaf_depth = 0u;
    leaf_bary = vec3(1.0, 0.0, 0.0);
    uint token = gpu_paint_compact_root_token;
    if ((token & 0x80000000u) == 0u) {
        if (token >= uint(FACET_STATE_COLOR_CAPACITY)) return false;
        leaf_state = token;
        return true;
    }
    uvec3 local;
    if (!quantize_persistent_hierarchy_barycentric(bary, local))
        return false;
    leaf_bary = vec3(local) /
        float(HIERARCHY_BARYCENTRIC_DENOMINATOR);
    for (uint depth = 0u; depth < HIERARCHY_MAX_LOOKUP_DEPTH; ++depth) {
        uint group = token & 0x7fffffffu;
        if (group >= uint(gpu_paint_compact_group_count)) return false;
        uvec3 next_local;
        uint denominator = HIERARCHY_BARYCENTRIC_DENOMINATOR;
        uint base = group * 4u;
        uint tail = compact_group_word(base + 3u);
        uint split = 0u;
        if ((tail & 0xc0000000u) == HIERARCHY_COMPACT_SUBDIVISION_MARKER) {
            split = tail & 7u;
            if (split == 0u || split == 7u || tail != (HIERARCHY_COMPACT_SUBDIVISION_MARKER | split) ||
                (split < 4u && compact_group_word(base + 2u) != 0u)) return false;
        } else if ((tail & 0x80000000u) == 0u && tail >= uint(FACET_STATE_COLOR_CAPACITY)) return false;
        uint child = subdivision_child(split, local, next_local);
        token = child == 3u ? tail : compact_group_word(base + child);
        local = next_local;
        leaf_depth = depth + 1u;
        leaf_bary = vec3(local) / float(denominator);
        if ((token & 0x80000000u) == 0u) {
            if (token >= uint(FACET_STATE_COLOR_CAPACITY)) return false;
            leaf_state = token;
            return true;
        }
    }
    return false;
}

// Diagnostic records never authorize paint, change lookup decisions, or supply
// a fallback material. The occlusion query remains the independent fault gate.
void record_persistent_lookup_fault(uint reason, int facet, vec3 bary,
    uvec4 root, uint depth, uvec2 path, uint slot, uint generation,
    uvec2 observed)
{
#ifdef GPU_PAINT_FAULT_DETAILS
    if (!persistent_hierarchy_fault_probe_only || !gpu_paint_fault_details_enabled)
        return;
    if (atomicCompSwap(paint_fault_words[0].x, 0u, 1u) != 0u) return;
    paint_fault_words[0].y = reason;
    paint_fault_words[0].z = uint(facet);
    paint_fault_words[0].w = depth;
    paint_fault_words[1].x = slot;
    paint_fault_words[1].y = generation;
    paint_fault_words[1].z = observed.x;
    paint_fault_words[1].w = observed.y;
    paint_fault_words[2].x = path.x;
    paint_fault_words[2].y = path.y;
    paint_fault_words[2].z = root.x;
    paint_fault_words[2].w = root.y;
    paint_fault_words[3].x = root.z;
    paint_fault_words[3].y = root.w;
    paint_fault_words[3].z = floatBitsToUint(bary.x);
    paint_fault_words[3].w = floatBitsToUint(bary.y);
    paint_fault_words[4].x = floatBitsToUint(bary.z);
    paint_fault_words[4].y = uint(gl_FragCoord.x);
    paint_fault_words[4].z = uint(gl_FragCoord.y);
    paint_fault_words[4].w = uint(gpu_paint_fault_segment);
    paint_fault_words[5].x = uint(persistent_hierarchy_cow_parent_base_page_capacity);
    paint_fault_words[5].y = uint(persistent_hierarchy_cow_base_page_capacity);
    paint_fault_words[5].z = uint(persistent_hierarchy_page_capacity);
    paint_fault_words[5].w = uint(persistent_hierarchy_cow_parent_page_count);
    uint block = HIERARCHY_INVALID_SLOT;
    uint physical = HIERARCHY_INVALID_SLOT;
    uint region = 0u;
    uint local_slot = slot;
    if (persistent_hierarchy_cow_override_enabled &&
        slot >= uint(persistent_hierarchy_cow_base_page_capacity)) {
        region = 1u;
        local_slot -= uint(persistent_hierarchy_cow_base_page_capacity);
    } else if (persistent_hierarchy_cow_parent_override_enabled &&
               slot >= uint(persistent_hierarchy_cow_parent_base_page_capacity)) {
        region = 2u;
        local_slot -= uint(persistent_hierarchy_cow_parent_base_page_capacity);
        block = local_slot / 4096u;
        int offset = persistent_hierarchy_cow_parent_page_offset();
        int words = textureSize(persistent_hierarchy_cow_parent_override_buffer);
        if (offset >= 0 && persistent_hierarchy_cow_parent_archive_block_count > 0 &&
            uint(persistent_hierarchy_cow_parent_archive_block_count) <= uint(words - offset) &&
            block < uint(persistent_hierarchy_cow_parent_archive_block_count))
            physical = texelFetch(persistent_hierarchy_cow_parent_override_buffer,
                offset + int(block)).r;
    }
    paint_fault_words[6].x = block;
    paint_fault_words[6].y = physical;
    paint_fault_words[6].z = local_slot;
    paint_fault_words[6].w = gpu_paint_cow_parent_sparse_draw ? 1u : 0u;
    paint_fault_words[7].x = uint(cow_override_index);
    paint_fault_words[7].y = uint(gpu_paint_fault_root_first);
    paint_fault_words[7].z = uint(gpu_paint_fault_root_count);
    paint_fault_words[7].w = region;
#endif
}

bool lookup_persistent_hierarchy_leaf(
    int facet_idx,
    vec3 bary,
    out uint leaf_state,
    out uint leaf_depth,
    out vec3 leaf_bary)
{
    leaf_state = 0u;
    leaf_depth = 0u;
    leaf_bary = vec3(1.0, 0.0, 0.0);
    if (gpu_paint_compact_mixed_draw)
        return lookup_compact_display_leaf(
            bary, leaf_state, leaf_depth, leaf_bary);
    if (!persistent_hierarchy_preview_enabled || facet_idx < 0 ||
        facet_idx >= persistent_hierarchy_root_count ||
        persistent_hierarchy_page_capacity < 0) {
        record_persistent_lookup_fault(1u, facet_idx, bary, uvec4(0u),
            0u, uvec2(0u), HIERARCHY_INVALID_SLOT, 0u, uvec2(0u));
        return false;
    }

    uvec4 root_record = persistent_hierarchy_root_record(facet_idx);
    uint state = root_record.x;
    uint tag = root_record.y;
    uint slot = root_record.z;
    uint generation = root_record.w;
    uint residency = tag & HIERARCHY_RESIDENCY_MASK;
    if (residency == HIERARCHY_UNIFORM && (tag & 0x38u) == 0u) {
        leaf_state = state;
        return true;
    }
    if (residency != HIERARCHY_READY) {
        record_persistent_lookup_fault(2u, facet_idx, bary, root_record,
            0u, uvec2(0u), slot, generation, uvec2(0u, tag));
        return false;
    }

    // Quantize once, then keep every child decision and local-frame transform
    // integer-only for the rest of the path.
    uvec3 local;
    if (!quantize_persistent_hierarchy_barycentric(bary, local)) {
        record_persistent_lookup_fault(3u, facet_idx, bary, root_record,
            0u, uvec2(0u), slot, generation, uvec2(0u));
        return false;
    }
    uvec2 path = uvec2(0u);
    leaf_bary = vec3(local) /
                float(HIERARCHY_BARYCENTRIC_DENOMINATOR);

    for (uint depth = 0u; depth < HIERARCHY_MAX_LOOKUP_DEPTH; ++depth) {
        if (slot == HIERARCHY_INVALID_SLOT ||
            generation == HIERARCHY_INVALID_GENERATION ||
            slot >= uint(persistent_hierarchy_page_capacity)) {
            record_persistent_lookup_fault(4u, facet_idx, bary, root_record,
                depth, path, slot, generation, uvec2(0u));
            return false;
        }

        uvec2 slot_record = persistent_hierarchy_slot_generation_state(slot);
        uint resident_generation = slot_record.x;
        uint slot_state = slot_record.y;
        if ((slot_state & HIERARCHY_RESIDENCY_MASK) != HIERARCHY_READY ||
            resident_generation != generation) {
            record_persistent_lookup_fault(
                slot_record == uvec2(HIERARCHY_INVALID_SLOT) ? 5u :
                (resident_generation != generation ? 6u : 7u),
                facet_idx, bary, root_record, depth, path, slot,
                generation, slot_record);
            return false;
        }

        uvec3 next_local;
        uint denominator = HIERARCHY_BARYCENTRIC_DENOMINATOR;
        uint split = (tag >> 3u) & 7u;
        if (split == 7u) return false;
        uint child = subdivision_child(split, local, next_local);

        if (depth < 16u) path.x |= child << (depth * 2u);
        else path.y |= child << ((depth - 16u) * 2u);
        uvec4 child_record = persistent_hierarchy_child_record(slot, child);
        state = child_record.x;
        tag = child_record.y;
        slot = child_record.z;
        generation = child_record.w;
        local = next_local;
        leaf_depth = depth + 1u;
        leaf_bary = vec3(local) / float(denominator);
        residency = tag & HIERARCHY_RESIDENCY_MASK;
        if (residency == HIERARCHY_UNIFORM && (tag & 0x38u) == 0u) {
            leaf_state = state;
            return true;
        }
        if (residency != HIERARCHY_READY) {
            record_persistent_lookup_fault(8u, facet_idx, bary, root_record,
                depth + 1u, path, slot, generation, uvec2(0u, tag));
            return false;
        }
    }
    record_persistent_lookup_fault(9u, facet_idx, bary, root_record,
        HIERARCHY_MAX_LOOKUP_DEPTH, path, slot, generation, uvec2(0u));
    return false;
}

vec3 persistent_hierarchy_lod_color(uint depth)
{
    float t = clamp(float(depth) / float(HIERARCHY_MAX_LOOKUP_DEPTH), 0.0, 1.0);
    return mix(vec3(0.08, 0.32, 0.96), vec3(1.0, 0.12, 0.02), t);
}

// Display AA taps are expressed in screen pixels but the hierarchy lookup is
// constrained to one source facet. Never clamp an out-of-facet tap back onto
// the same triangle: on a long, thin triangle that maps a neighbouring pixel
// to a remote edge/corner and repeats that remote paint state along the whole
// facet. A tiny tolerance only absorbs interpolation round-off at the edge.
bool persistent_hierarchy_aa_tap_is_local(vec3 bary)
{
    const float edge_epsilon = 1e-5;
    float sum = bary.x + bary.y + bary.z;
    return all(greaterThanEqual(bary, vec3(-edge_epsilon))) &&
           all(lessThanEqual(bary, vec3(1.0 + edge_epsilon))) &&
           abs(sum - 1.0) <= 1e-3;
}

vec4 resolve_persistent_hierarchy_color(
    int facet_idx,
    vec3 bary,
    bool apply_display_aa,
    out bool lookup_valid,
    out bool center_inherited,
    out uint center_depth,
    out vec3 center_leaf_bary)
{
    uint center_state = 0u;
    center_inherited = false;
    lookup_valid = lookup_persistent_hierarchy_leaf(
        facet_idx, bary, center_state, center_depth, center_leaf_bary);
    if (!lookup_valid)
        // A hierarchy fault must never masquerade as a valid Unpainted label.
        // GLSL 1.40 cannot atomically veto other fragments in the same draw. The
        // publication Gate rejects structural faults before drawing; a separate
        // host feedback channel is still required before a lookup-time fault can
        // select whole-mesh Legacy on a later frame. Until then this fixed color
        // fails visibly instead of masquerading as a valid Unpainted label.
        return vec4(1.0, 0.0, 1.0, 1.0);
    center_inherited = persistent_hierarchy_inherited_overlay_enabled &&
        center_state == HIERARCHY_INHERITED_STATE;
    if (center_inherited)
        // main() discards this structurally valid fragment after the fault
        // probe has had a chance to classify the lookup as successful.
        return vec4(0.0);
    if (persistent_hierarchy_lod_heatmap_enabled)
        return vec4(persistent_hierarchy_lod_color(center_depth), 1.0);
    if (!apply_display_aa)
        return domain_palette_color(center_state);

    vec3 bary_dx = dFdx(bary);
    vec3 bary_dy = dFdy(bary);
    vec3 bary_change_per_pixel = abs(bary_dx) + abs(bary_dy);
    float max_bary_change_per_pixel = max(
        max(bary_change_per_pixel.x, bary_change_per_pixel.y),
        bary_change_per_pixel.z);
    // One pixel spanning at least a quarter of a barycentric axis means the
    // source facet is screen-space small/slender. Centre-only categorical
    // sampling is stable there; framebuffer multisampling still covers the
    // geometric edge. This is the guard used by the actual P4H render path.
    if (max_bary_change_per_pixel >= 0.25)
        return domain_palette_color(center_state);

    vec3 sample_offset_a = (bary_dx + bary_dy) * 0.375;
    vec3 sample_offset_b = (bary_dx - bary_dy) * 0.375;
    vec3 sample_bary_a = bary + sample_offset_a;
    vec3 sample_bary_b = bary - sample_offset_a;
    vec3 sample_bary_c = bary + sample_offset_b;
    vec3 sample_bary_d = bary - sample_offset_b;
    uint state_a = center_state;
    uint state_b = center_state;
    uint state_c = center_state;
    uint state_d = center_state;
    uint sample_depth = 0u;
    vec3 sample_leaf_bary;
    bool valid_a = !persistent_hierarchy_aa_tap_is_local(sample_bary_a) ||
        lookup_persistent_hierarchy_leaf(
            facet_idx, sample_bary_a,
            state_a, sample_depth, sample_leaf_bary);
    bool valid_b = !persistent_hierarchy_aa_tap_is_local(sample_bary_b) ||
        lookup_persistent_hierarchy_leaf(
            facet_idx, sample_bary_b,
            state_b, sample_depth, sample_leaf_bary);
    bool valid_c = !persistent_hierarchy_aa_tap_is_local(sample_bary_c) ||
        lookup_persistent_hierarchy_leaf(
            facet_idx, sample_bary_c,
            state_c, sample_depth, sample_leaf_bary);
    bool valid_d = !persistent_hierarchy_aa_tap_is_local(sample_bary_d) ||
        lookup_persistent_hierarchy_leaf(
            facet_idx, sample_bary_d,
            state_d, sample_depth, sample_leaf_bary);
    lookup_valid = lookup_valid && valid_a && valid_b && valid_c && valid_d;
    if (!lookup_valid)
        return vec4(1.0, 0.0, 1.0, 1.0);
    if (state_a == center_state && state_b == center_state &&
        state_c == center_state && state_d == center_state)
        return domain_palette_color(center_state);
    return (domain_palette_color(center_state) + domain_palette_color(state_a) +
            domain_palette_color(state_b) + domain_palette_color(state_c) +
            domain_palette_color(state_d)) * 0.2;
}

// The final local barycentric frame describes the actual terminal leaf, so its
// three zero boundaries visualize adaptive subdivision rather than the old
// uniform N-by-N diagnostic grid. leaf_bary is intentionally discontinuous at
// leaf boundaries, so deriving line width from it makes neighboring fragments
// disagree and produces broken/dotted lines. Derive a stable screen footprint
// from the continuous source-facet barycentrics, then scale it by leaf depth.
float persistent_hierarchy_leaf_wire_coverage(
    bool lookup_valid, uint leaf_depth, vec3 source_bary, vec3 leaf_bary)
{
    // Evaluate derivatives before the fragment-varying validity/depth branch.
    // Derivatives in non-uniform control flow are undefined on some drivers.
    vec3 source_change = max(
        fwidth(normalize_domain_barycentric(source_bary)), vec3(1e-6));
    if (!show_wireframe || !persistent_hierarchy_preview_enabled ||
        !lookup_valid || leaf_depth == 0u)
        return 0.0;

    // A red split doubles the local barycentric gradient. Adaptive template
    // widths vary by edge; this display-only density estimate keeps
    // all three edge families equally stable instead of fading them piecemeal.
    float source_change_max = max(max(source_change.x, source_change.y),
                                  source_change.z);
    float depth_scale = exp2(min(float(leaf_depth), 30.0));
    float leaf_change_per_pixel = max(source_change_max * depth_scale, 1e-6);
    vec3 pixel_distance = max(leaf_bary, vec3(0.0)) /
                          leaf_change_per_pixel;
    vec3 coverage = vec3(1.0) - smoothstep(
        vec3(WIREFRAME_CORE_PIXEL_RADIUS),
        vec3(WIREFRAME_FADE_PIXEL_RADIUS), pixel_distance);
    float pixels_per_leaf = 1.0 / leaf_change_per_pixel;
    float visibility = smoothstep(WIREFRAME_DENSITY_FADE_BEGIN_PX,
                                  WIREFRAME_DENSITY_FADE_END_PX,
                                  pixels_per_leaf);
    return clamp(max(max(coverage.x, coverage.y), coverage.z) * visibility,
                 0.0, 1.0);
}

// Newest accepted operation wins. A submitted prefix can disappear from this
// transient buffer only after its exact Store and Model publication complete.
uniform samplerBuffer gpu_pending_paint_buffer;
uniform int gpu_pending_paint_count;
// Older accepted samples may already be present in a verified color snapshot.
uniform int gpu_pending_paint_first;
// Pending overlay over verified committed color and current surface depth.
uniform bool gpu_paint_pending_only_draw;
uniform bool gpu_paint_reachable_source_draw;
// An admitted stroke must never be evaluated on the full-mesh fallback draw.
uniform bool gpu_paint_pending_reachable_only;
flat in int gpu_paint_reachable_record_index;
// Rebuild current-frame geometric depth without evaluating paint or lighting.
uniform bool gpu_paint_source_depth_only;
// The committed source body is an implicit uniform layer. When no pending or
// height preview is active, skip all paint/history lookups while retaining the
// exact source geometry and lighting path used by the visible model.
uniform bool gpu_paint_default_body_draw;
// Color/depth-masked diagnostics only; normal visible draws always set 0.
// 1 bypasses group bounds, 2 bypasses circle facing, 3 probes source depth.
uniform int gpu_paint_pending_probe_mode;
// Matches CpuPageSeed::page_seed_contains, including midpoint ties and the
// rotated child 2/3 convention. Kind 4 stores uint32 keys as exact 16-bit halves.
// No Page read is needed in the fragment shader, including on a cold baseline.
bool pending_triangle_contains(vec4 a, vec4 b, uvec3 trail, vec3 bary)
{
    uint root = uint(a.x) | (uint(a.y) << 16u);
    if (source_facet_index < 0 || uint(source_facet_index) != root || b.z > 31.0) return false;
    uvec3 local;
    if (!quantize_persistent_hierarchy_barycentric(bary, local)) return false;
    uint low = uint(a.z) | (uint(a.w) << 16u);
    uint high = uint(b.x) | (uint(b.y) << 16u);
    for (uint depth = 0u; depth < uint(b.z); ++depth) {
        uvec3 next_local;
        uint split = trail_subdivision(trail, depth);
        if (split == 7u) return false;
        uint child = subdivision_child(split, local, next_local);
        uint expected = depth < 16u ? ((low >> (2u * depth)) & 3u) :
            ((high >> (2u * (depth - 16u))) & 3u);
        if (child != expected) return false;
        local = next_local;
    }
    return true;
}

int pending_paint_state(vec3 position, vec3 normal, vec3 bary)
{
    if (gpu_paint_pending_reachable_only && !gpu_paint_reachable_source_draw)
        return -1;
    if (gpu_paint_pending_probe_mode == 3) return 0;
    if (gpu_paint_reachable_source_draw &&
        (gpu_paint_reachable_record_index < gpu_pending_paint_first ||
         gpu_paint_reachable_record_index >= gpu_pending_paint_count)) return -1;
    int last = gpu_paint_reachable_source_draw ?
        gpu_paint_reachable_record_index : gpu_pending_paint_count - 1;
    int first = gpu_paint_reachable_source_draw ?
        gpu_paint_reachable_record_index : gpu_pending_paint_first;
    for (int i = last; i >= first; --i) {
        int base = i * 8; // kGpuPaintPendingRecordTexels
        vec4 a = texelFetch(gpu_pending_paint_buffer, base);
        vec4 b = texelFetch(gpu_pending_paint_buffer, base + 1);
        vec4 direction = texelFetch(gpu_pending_paint_buffer, base + 2);
        if (direction.w == 4.0) {
            uvec4 halves = uvec4(texelFetch(gpu_pending_paint_buffer, base + 3));
            uvec2 last_word = uvec2(texelFetch(gpu_pending_paint_buffer, base + 4).xy);
            uvec3 trail = uvec3(halves.x | (halves.y << 16u), halves.z | (halves.w << 16u),
                                last_word.x | (last_word.y << 16u));
            if (pending_triangle_contains(a, b, trail, bary)) return int(b.w);
            continue;
        }
        vec4 clip = texelFetch(gpu_pending_paint_buffer, base + 3);
        if (direction.w < 2.5 && dot(clip.xyz, position) > clip.w) continue;
        vec4 row0 = texelFetch(gpu_pending_paint_buffer, base + 4);
        vec4 row1 = texelFetch(gpu_pending_paint_buffer, base + 5);
        vec4 row2 = texelFetch(gpu_pending_paint_buffer, base + 6);
        vec3 world = vec3(dot(row0.xyz, position), dot(row1.xyz, position), dot(row2.xyz, position));
        if (direction.w > 2.5) {
            if (gpu_paint_pending_probe_mode != 1 &&
                (any(lessThan(world, a.xyz)) || any(greaterThan(world, b.xyz)))) i -= int(a.w);
            continue;
        }
        if (direction.w > 1.5) {
            if (world.z >= a.z - 0.02 && world.z <= a.z + a.w + 0.02) return int(b.w);
            continue;
        }
        vec4 overhang = texelFetch(gpu_pending_paint_buffer, base + 7);
        if (overhang.x >= 0.0) {
            // Transform normals, not positions: nonuniform and mirrored instances
            // use the same inverse-transpose predicate as source-root admission.
            mat3 normal_matrix = inverse(mat3(row0.xyz, row1.xyz, row2.xyz));
            vec3 world_normal = normal_matrix * normal;
            float normal_length = length(world_normal);
            if (!(normal_length > 0.0 && world_normal.z / normal_length < overhang.w)) continue;
        }
        vec3 relative = world - a.xyz;
        vec3 axis = b.xyz - a.xyz;
        if (direction.w > 0.5) {
            // Same view-oriented circle eligibility as the frozen cursor.
            if (gpu_paint_pending_probe_mode != 2 &&
                dot(normal, vec3(row0.w, row1.w, row2.w)) >= 0.0) continue;
            relative -= direction.xyz * dot(relative, direction.xyz);
            axis -= direction.xyz * dot(axis, direction.xyz);
        }
        float t = clamp(dot(relative, axis) / max(dot(axis, axis), 1e-20), 0.0, 1.0);
        vec3 delta = relative - axis * t;
        if (dot(delta, delta) <= a.w * a.w) return int(b.w);
    }
    return -1;
}

void main()
{
    // Derivatives must be evaluated before clipping/discard and fragment-varying
    // paint branches. Both the visible draw and its Page fault probe use this
    // same bounded centre coordinate; off-facet AA taps stay unmodified.
    vec3 bary_plane_dx = dFdx(gpu_paint_barycentric_plane);
    vec3 bary_plane_dy = dFdy(gpu_paint_barycentric_plane);
    vec3 hierarchy_center_bary = barycentric_coordinates;
    if (gpu_paint_use_source_mesh_buffer &&
        (persistent_hierarchy_preview_enabled || gpu_paint_legacy_compact_baseline ||
         gpu_gap_preview_count > 0 || gpu_pending_paint_count > 0))
        hierarchy_center_bary = persistent_center_lookup_barycentric(
            barycentric_coordinates, gpu_paint_barycentric_plane,
            bary_plane_dx, bary_plane_dy);
    bool covered_surface = gpu_paint_use_source_mesh_buffer && gpu_paint_centroid_surface_position;
#ifdef GPU_PAINT_MACOS_CENTER_REPAIR
    if (covered_surface && !gpu_paint_source_depth_only &&
        (persistent_hierarchy_preview_enabled || gpu_paint_legacy_compact_baseline ||
         gpu_gap_preview_count > 0 || gpu_pending_paint_count > 0))
        hierarchy_center_bary = macos_checked_center(hierarchy_center_bary, bary_plane_dx, bary_plane_dy);
#endif
    vec3 surface_position = covered_surface ? gpu_paint_surface_position : model_pos.xyz;
    vec3 surface_clipping_dots = covered_surface ? gpu_paint_surface_clipping_dots : clipping_planes_dots;
    if (any(lessThan(surface_clipping_dots, ZERO)))
        discard;
    if (gpu_paint_source_depth_only) {
        // Keep full coverage even if the caller enabled alpha-to-coverage.
        out_color = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    vec3  color = uniform_color.rgb;
    float alpha = uniform_color.a;
    bool hierarchy_lookup_valid = false;
    bool hierarchy_center_inherited = false;
    uint hierarchy_leaf_depth = 0u;
    vec3 hierarchy_leaf_bary = vec3(1.0, 0.0, 0.0);

    vec3 pending_normal = gpu_paint_use_source_mesh_buffer ? gpu_paint_source_facet_normal :
        cross(dFdx(model_pos.xyz), dFdy(model_pos.xyz)) * (gl_FrontFacing ? 1.0 : -1.0);
    int pending_state = (gpu_paint_legacy_compact_baseline ||
                         persistent_hierarchy_fault_probe_only ||
                         gpu_paint_default_body_draw) ? -1 :
        pending_paint_state(surface_position, pending_normal, hierarchy_center_bary);
    if (gpu_paint_pending_only_draw && pending_state < 0)
        discard;
    bool immediate_height = !gpu_paint_legacy_compact_baseline &&
        !gpu_paint_default_body_draw &&
        gpu_height_paint_enabled && !persistent_hierarchy_fault_probe_only &&
        height_paint_contains(dot(gpu_height_paint_z_row, surface_position));
    if (gpu_paint_legacy_compact_baseline) {
        uint state = 0u;
        if (!lookup_compact_display_leaf(hierarchy_center_bary, state,
                hierarchy_leaf_depth, hierarchy_leaf_bary)) {
            out_color = vec4(1.0, 0.0, 1.0, 1.0);
            return;
        }
        vec4 state_color = domain_palette_color(state);
        color = state_color.rgb;
        alpha = state_color.a;
    } else if (pending_state >= 0) {
        vec4 pending_color = domain_palette_color(uint(pending_state));
        color = pending_color.rgb; alpha = pending_color.a;
    } else if (immediate_height) {
        color = gpu_height_paint_color.rgb;
        alpha = gpu_height_paint_color.a;
    } else if (persistent_hierarchy_preview_enabled) {
        int facet_idx = max(source_facet_index, 0);
        vec4 state_color = resolve_persistent_hierarchy_color(
            facet_idx, hierarchy_center_bary,
            sparse_preview_display_aa_enabled &&
                !persistent_hierarchy_fault_probe_only &&
                !persistent_hierarchy_inherited_overlay_enabled,
            hierarchy_lookup_valid, hierarchy_center_inherited,
            hierarchy_leaf_depth,
            hierarchy_leaf_bary);
        color = state_color.rgb;
        alpha = state_color.a;
        if (persistent_hierarchy_fault_probe_only) {
            if (hierarchy_lookup_valid)
                discard;
            out_color = vec4(1.0, 0.0, 1.0, 1.0);
            return;
        }
        if (hierarchy_center_inherited)
            // The exact legacy selector owns this pixel. Discarding preserves
            // its color/depth without inventing a material for the sentinel.
            discard;
    } else if (use_domain_state_buffer) {
        int facet_idx = max(source_facet_index, 0);
        // Legacy overlay retains its existing five-tap appearance. SparsePreview
        // can disable the same display-only resolve without changing any label.
        bool apply_display_aa = !sparse_preview_enabled || sparse_preview_display_aa_enabled;
        vec4 state_color = resolve_domain_state_color(
            facet_idx, barycentric_coordinates, apply_display_aa);
        color = state_color.rgb;
        alpha = state_color.a;
    } else if (use_facet_state_buffer) {
        int facet_idx = max(source_facet_index, 0);
        uint facet_state = texelFetch(facet_state_buffer, facet_idx).r;
        vec4 state_color = domain_palette_color(facet_state);
        color = state_color.rgb;
        alpha = state_color.a;
    }

    int gap_state = !persistent_hierarchy_fault_probe_only &&
        !persistent_hierarchy_inherited_overlay_enabled && !gpu_paint_legacy_compact_baseline ?
        gap_preview_state(source_facet_index, hierarchy_center_bary) : -1;
    if (gap_state >= 0) {
        color = domain_palette_color(uint(gap_state)).rgb;
        alpha = 0.85;
    }

    vec3 derivative_normal = cross(dFdx(model_pos.xyz), dFdy(model_pos.xyz));
    float derivative_normal_len_sq = dot(derivative_normal, derivative_normal);
    vec3 triangle_normal = derivative_normal_len_sq > 1e-20 ?
        derivative_normal * inversesqrt(derivative_normal_len_sq) :
        vec3(0.0, 0.0, 1.0);
    if (gpu_paint_use_source_mesh_buffer) {
        float source_normal_len_sq = dot(
            gpu_paint_source_facet_normal,
            gpu_paint_source_facet_normal);
        if (source_normal_len_sq > 1e-12) {
            vec3 stable_source_normal = gpu_paint_source_facet_normal *
                inversesqrt(source_normal_len_sq);
            // Preserve the facing convention of the previous derivative path
            // while taking its magnitude/noise out of the lighting result.
            if (derivative_normal_len_sq > 1e-20 &&
                dot(stable_source_normal, triangle_normal) < 0.0)
                stable_source_normal = -stable_source_normal;
            triangle_normal = stable_source_normal;
        }
    }
#ifdef FLIP_TRIANGLE_NORMALS
    triangle_normal = -triangle_normal;
#endif

    if (volume_mirrored)
        triangle_normal = -triangle_normal;

    vec3 transformed_normal = normalize(slope.volume_world_normal_matrix * triangle_normal);
     
    if (slope.actived) {
        if(world_pos.z<0.1&&world_pos.z>-0.1)
         {
              color = LightBlue;
              alpha = 1.0;
         }
         else if( transformed_normal.z < slope.normal_z - EPSILON)
        {
            color = color * 0.5 + LightRed * 0.5;
            alpha = 1.0;
        }
    }
    // First transform the normal into camera space and normalize the result.
    vec3 eye_normal = normalize(view_normal_matrix * triangle_normal);

    // Compute the cos of the angle between the normal and lights direction. The light is directional so the direction is constant for every vertex.
    // Since these two are normalized the cosine is the dot product. We also need to clamp the result to the [0,1] range.
    float NdotL = max(dot(eye_normal, LIGHT_TOP_DIR), 0.0);

    // x = diffuse, y = specular;
    vec2 intensity = vec2(0.0);
    intensity.x = INTENSITY_AMBIENT + NdotL * LIGHT_TOP_DIFFUSE;
    vec3 position = (view_model_matrix * model_pos).xyz;
    intensity.y = LIGHT_TOP_SPECULAR * pow(max(dot(-normalize(position), reflect(-LIGHT_TOP_DIR, eye_normal)), 0.0), LIGHT_TOP_SHININESS);

    // Perform the same lighting calculation for the 2nd light source (no specular applied).
    NdotL = max(dot(eye_normal, LIGHT_FRONT_DIR), 0.0);
    intensity.x += NdotL * LIGHT_FRONT_DIFFUSE;

    if (gpu_paint_thumbnail_mode != 0) {
        // Match thumbnail.fs: layer overrides use the lit, opaque path even for ban_light.
        if (layersCount > 0) {
            for (int i = 0; i < layersCount; ++i) {
                vec4 layer = specificColorLayers[i];
                if (world_pos.z < layer.w)
                    break;
                color = layer.rgb;
            }
            alpha = 1.0;
        }
        if (gpu_paint_thumbnail_mode == 2 && layersCount == 0) {
            out_color = vec4(color, alpha);
        } else {
            // Match thumbnail.vs/fs light strengths and emission. This source
            // renderer evaluates specular per fragment, rather than per vertex.
            float thumbnail_diffuse = 0.3 + 0.1 +
                max(dot(eye_normal, LIGHT_TOP_DIR), 0.0) * (0.8 * 0.6) +
                max(dot(eye_normal, LIGHT_FRONT_DIR), 0.0) * (0.3 * 0.6);
            out_color = vec4(vec3(intensity.y) + color * thumbnail_diffuse, alpha);
        }
        return;
    }
    if (show_wireframe) {
        vec3 wireframeColor = show_wireframe ? getWireframeColor(color) : color;
        float micro_cell_wire_coverage = gpu_paint_micro_cell_wire_coverage(
            max(source_facet_index, 0), barycentric_coordinates);
        float hierarchy_leaf_wire = persistent_hierarchy_leaf_wire_coverage(
            hierarchy_lookup_valid, hierarchy_leaf_depth,
            barycentric_coordinates, hierarchy_leaf_bary);
        // Match the CPU paint wireframe: adaptive subdivision edges use a
        // translucent white overlay while source-facet edges remain explicit.
        float adaptive_wire_coverage = max(micro_cell_wire_coverage,
                                           hierarchy_leaf_wire);
        vec3 micro_cell_color = mix(color, vec3(0.988),
                                    0.72 * adaptive_wire_coverage);
        vec3 triangleColor = wireframe(micro_cell_color, wireframeColor, 1.0);
        out_color = vec4(vec3(intensity.y) + triangleColor * intensity.x, alpha);
    }
    else {
        out_color = vec4(vec3(intensity.y) + color * intensity.x, alpha);
    }
    if (gpu_height_preview_enabled) {
        float dz = fwidth(world_pos.z);
        float distance_to_plane = min(abs(world_pos.z - gpu_height_preview_z.x),
                                      abs(world_pos.z - gpu_height_preview_z.y));
        // Suppress a coplanar face: an iso-line must not whiten the whole face.
        float line = dz > 1e-7 ? 1.0 - smoothstep(0.5 * dz, 1.5 * dz, distance_to_plane) : 0.0;
        out_color.rgb = mix(out_color.rgb, vec3(1.0), line);
    }

}
