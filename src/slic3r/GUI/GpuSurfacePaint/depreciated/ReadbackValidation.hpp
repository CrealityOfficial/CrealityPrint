#ifndef slic3r_GUI_GpuPaintReadbackValidation_hpp_
#define slic3r_GUI_GpuPaintReadbackValidation_hpp_

// Module contract:
// Validates untrusted GPU paint readback data without OpenGL or GUI state. The
// validator never mutates the payload or authoritative paint state. A caller may
// commit a delta only when the returned result has error_code == Ok.

#include "../Geometry/Domain.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Slic3r::GUI {

// Stable failure classes used by profiling, fallback routing, and unit tests.
// The first detected class is reported while error_count aggregates all errors
// found in the same validation pass.
enum class GpuPaintReadbackErrorCode : uint8_t {
    Ok = 0,
    Overflow,
    CounterCorrupt,
    InvalidId,
    InvalidState,
    RevisionMismatch,
    LayoutMismatch
};

inline const char* gpu_paint_readback_error_code_name(GpuPaintReadbackErrorCode code)
{
    switch (code) {
    case GpuPaintReadbackErrorCode::Ok:               return "ok";
    case GpuPaintReadbackErrorCode::Overflow:         return "overflow";
    case GpuPaintReadbackErrorCode::CounterCorrupt:   return "counter_corrupt";
    case GpuPaintReadbackErrorCode::InvalidId:        return "invalid_id";
    case GpuPaintReadbackErrorCode::InvalidState:     return "invalid_state";
    case GpuPaintReadbackErrorCode::RevisionMismatch: return "revision_mismatch";
    case GpuPaintReadbackErrorCode::LayoutMismatch:   return "layout_mismatch";
    default:                                           return "unknown";
    }
}

inline constexpr size_t kGpuPaintReadbackNoErrorIndex = std::numeric_limits<size_t>::max();

// Identifies the immutable stroke and domain snapshot that produced a payload.
// base_commit_revision protects against applying a valid GPU delta over newer CPU
// state, while contract_version protects CPU/GPU wire-layout compatibility.
struct GpuPaintReadbackRevisionSnapshot {
    int                mesh_idx = -1;
    uint64_t           stroke_id = 0;
    uint64_t           mesh_revision = 0;
    uint64_t           domain_revision = 0;
    uint64_t           base_commit_revision = 0;
    uint32_t           contract_version = 0;
    GpuPaintDomainMode domain_mode = GpuPaintDomainMode::Disabled;
};

// Records the physical element capacities used for the dispatch. Counts above
// these values are corruption; they must never be clamped before buffer reads.
struct GpuPaintReadbackCapacitySnapshot {
    uint32_t source_facet_count = 0;
    uint32_t domain_cell_count = 0;
    uint32_t dirty_facet_capacity = 0;
    uint32_t dirty_cell_capacity = 0;
    uint32_t dirty_cell_state_capacity = 0;
};

// Raw payload copied from GPU buffers plus dispatch metadata. This type is
// intentionally not commit-safe; vector lengths and contents remain untrusted.
struct GpuPaintStrokeReadbackPayload {
    GpuPaintReadbackRevisionSnapshot revision;
    GpuPaintReadbackCapacitySnapshot capacity;
    // Number of entries published in covered_domain_cell_ids. This may exceed
    // source_facet_count in micro-cell domains but never domain_cell_count.
    uint32_t covered_domain_cell_count = 0;
    uint32_t dirty_facet_count = 0;
    uint32_t dirty_cell_count = 0;
    uint32_t dirty_facet_overflow = 0;
    uint32_t dirty_cell_overflow = 0;
    std::vector<uint32_t> dirty_facet_ids;
    std::vector<uint32_t> dirty_cell_ids;
    std::vector<uint32_t> dirty_cell_states;
};

// Current CPU-side authority against which a frozen payload is checked. The
// caller must construct this from live render/domain resources and the mirror
// immediately before readback, not from the frozen stroke session itself.
struct GpuPaintReadbackExpectation {
    GpuPaintReadbackRevisionSnapshot revision;
    uint32_t source_facet_state_count = 0;
    uint32_t domain_cell_state_count = 0;
    uint32_t max_state_value = 0;
};

// Pure validation output. first_error_index addresses the relevant payload or
// mapping vector; metadata failures use kGpuPaintReadbackNoErrorIndex.
struct GpuPaintReadbackValidationResult {
    GpuPaintReadbackErrorCode error_code = GpuPaintReadbackErrorCode::Ok;
    size_t                    first_error_index = kGpuPaintReadbackNoErrorIndex;
    uint64_t                  first_error_value = 0;
    uint32_t                  error_count = 0;
    std::vector<uint32_t>     derived_dirty_facet_ids;

    bool ok() const { return error_code == GpuPaintReadbackErrorCode::Ok; }
};

namespace detail {

inline void gpu_paint_record_readback_error(
    GpuPaintReadbackValidationResult& result,
    GpuPaintReadbackErrorCode         code,
    size_t                            index,
    uint64_t                          value)
{
    if (result.error_code == GpuPaintReadbackErrorCode::Ok) {
        result.error_code = code;
        result.first_error_index = index;
        result.first_error_value = value;
    }
    ++result.error_count;
}

inline bool gpu_paint_readback_domain_mode_is_known(GpuPaintDomainMode mode)
{
    switch (mode) {
    case GpuPaintDomainMode::FacetCompat:
    case GpuPaintDomainMode::MicroCells:
    case GpuPaintDomainMode::SourceFacetImplicit:
    case GpuPaintDomainMode::HybridOnDemand:
        return true;
    case GpuPaintDomainMode::Disabled:
    default:
        return false;
    }
}

} // namespace detail

// Validates metadata and counts before any variable-length GPU buffer is read.
// A failure here prevents out-of-bounds glGetBufferSubData calls.
inline GpuPaintReadbackValidationResult validate_gpu_paint_readback_header(
    const GpuPaintStrokeReadbackPayload& payload,
    const GpuPaintReadbackExpectation&   expected,
    size_t                               cell_to_facet_count)
{
    GpuPaintReadbackValidationResult result;
    const auto metadata_error = [&](GpuPaintReadbackErrorCode code, uint64_t value) {
        detail::gpu_paint_record_readback_error(result, code, kGpuPaintReadbackNoErrorIndex, value);
    };

    if (payload.revision.mesh_idx != expected.revision.mesh_idx)
        metadata_error(GpuPaintReadbackErrorCode::RevisionMismatch, static_cast<uint64_t>(payload.revision.mesh_idx));
    if (payload.revision.stroke_id == 0 || payload.revision.stroke_id != expected.revision.stroke_id)
        metadata_error(GpuPaintReadbackErrorCode::RevisionMismatch, payload.revision.stroke_id);
    if (payload.revision.mesh_revision != expected.revision.mesh_revision)
        metadata_error(GpuPaintReadbackErrorCode::RevisionMismatch, payload.revision.mesh_revision);
    if (payload.revision.domain_revision != expected.revision.domain_revision)
        metadata_error(GpuPaintReadbackErrorCode::RevisionMismatch, payload.revision.domain_revision);
    if (payload.revision.base_commit_revision != expected.revision.base_commit_revision)
        metadata_error(GpuPaintReadbackErrorCode::RevisionMismatch, payload.revision.base_commit_revision);

    if (payload.revision.contract_version != expected.revision.contract_version)
        metadata_error(GpuPaintReadbackErrorCode::LayoutMismatch, payload.revision.contract_version);
    if (!detail::gpu_paint_readback_domain_mode_is_known(payload.revision.domain_mode) ||
        payload.revision.domain_mode != expected.revision.domain_mode)
        metadata_error(GpuPaintReadbackErrorCode::LayoutMismatch, static_cast<uint32_t>(payload.revision.domain_mode));

    const uint32_t expected_facets = expected.source_facet_state_count;
    const uint32_t expected_cells = expected.domain_cell_state_count;
    if (payload.capacity.source_facet_count != expected_facets ||
        payload.capacity.dirty_facet_capacity != expected_facets)
        metadata_error(GpuPaintReadbackErrorCode::LayoutMismatch, payload.capacity.source_facet_count);
    if (payload.capacity.domain_cell_count != expected_cells ||
        payload.capacity.dirty_cell_capacity != expected_cells ||
        payload.capacity.dirty_cell_state_capacity != expected_cells)
        metadata_error(GpuPaintReadbackErrorCode::LayoutMismatch, payload.capacity.domain_cell_count);

    if (gpu_paint_domain_mode_uses_implicit_source_facets(payload.revision.domain_mode)) {
        if (expected_cells != expected_facets || cell_to_facet_count != 0)
            metadata_error(GpuPaintReadbackErrorCode::LayoutMismatch, cell_to_facet_count);
    } else if (cell_to_facet_count != expected_cells) {
        metadata_error(GpuPaintReadbackErrorCode::LayoutMismatch, cell_to_facet_count);
    }

    if (payload.dirty_facet_overflow != 0 || payload.dirty_cell_overflow != 0) {
        metadata_error(
            GpuPaintReadbackErrorCode::Overflow,
            (static_cast<uint64_t>(payload.dirty_facet_overflow) << 32) | payload.dirty_cell_overflow);
    }

    if (payload.covered_domain_cell_count > expected_cells)
        metadata_error(GpuPaintReadbackErrorCode::CounterCorrupt, payload.covered_domain_cell_count);
    if (payload.dirty_facet_count > payload.capacity.dirty_facet_capacity)
        metadata_error(GpuPaintReadbackErrorCode::CounterCorrupt, payload.dirty_facet_count);
    if (payload.dirty_cell_count > payload.capacity.dirty_cell_capacity ||
        payload.dirty_cell_count > payload.capacity.dirty_cell_state_capacity)
        metadata_error(GpuPaintReadbackErrorCode::CounterCorrupt, payload.dirty_cell_count);

    return result;
}

// Performs full payload validation after the caller has safely copied the exact
// counter-declared lengths. Dirty cells are authoritative; facet append IDs are
// required to be a unique, exact cross-check of the facets derived from cells.
inline GpuPaintReadbackValidationResult validate_gpu_paint_stroke_readback(
    const GpuPaintStrokeReadbackPayload& payload,
    const GpuPaintReadbackExpectation&   expected,
    const std::vector<uint32_t>&         cell_to_facet)
{
    GpuPaintReadbackValidationResult result =
        validate_gpu_paint_readback_header(payload, expected, cell_to_facet.size());
    if (!result.ok())
        return result;

    const auto length_error = [&](size_t actual) {
        detail::gpu_paint_record_readback_error(
            result, GpuPaintReadbackErrorCode::CounterCorrupt,
            kGpuPaintReadbackNoErrorIndex, actual);
    };
    if (payload.dirty_facet_ids.size() != payload.dirty_facet_count)
        length_error(payload.dirty_facet_ids.size());
    if (payload.dirty_cell_ids.size() != payload.dirty_cell_count)
        length_error(payload.dirty_cell_ids.size());
    if (payload.dirty_cell_states.size() != payload.dirty_cell_count)
        length_error(payload.dirty_cell_states.size());
    if (!result.ok())
        return result;

    const uint32_t source_facet_count = payload.capacity.source_facet_count;
    const uint32_t domain_cell_count = payload.capacity.domain_cell_count;
    std::unordered_set<uint32_t> seen_cells;
    std::unordered_set<uint32_t> derived_facets;
    seen_cells.reserve(payload.dirty_cell_ids.size());
    derived_facets.reserve(payload.dirty_cell_ids.size());

    for (size_t idx = 0; idx < payload.dirty_cell_ids.size(); ++idx) {
        const uint32_t cell_id = payload.dirty_cell_ids[idx];
        if (cell_id >= domain_cell_count) {
            detail::gpu_paint_record_readback_error(result, GpuPaintReadbackErrorCode::InvalidId, idx, cell_id);
            continue;
        }
        if (!seen_cells.insert(cell_id).second)
            detail::gpu_paint_record_readback_error(result, GpuPaintReadbackErrorCode::InvalidId, idx, cell_id);

        const uint32_t state = payload.dirty_cell_states[idx];
        if (state > expected.max_state_value)
            detail::gpu_paint_record_readback_error(result, GpuPaintReadbackErrorCode::InvalidState, idx, state);

        const uint32_t facet_id = gpu_paint_domain_mode_uses_implicit_source_facets(payload.revision.domain_mode) ?
            cell_id : cell_to_facet[cell_id];
        if (facet_id >= source_facet_count) {
            detail::gpu_paint_record_readback_error(result, GpuPaintReadbackErrorCode::InvalidId, idx, facet_id);
            continue;
        }
        derived_facets.insert(facet_id);
    }

    std::unordered_set<uint32_t> reported_facets;
    reported_facets.reserve(payload.dirty_facet_ids.size());
    for (size_t idx = 0; idx < payload.dirty_facet_ids.size(); ++idx) {
        const uint32_t facet_id = payload.dirty_facet_ids[idx];
        if (facet_id >= source_facet_count) {
            detail::gpu_paint_record_readback_error(result, GpuPaintReadbackErrorCode::InvalidId, idx, facet_id);
            continue;
        }
        if (!reported_facets.insert(facet_id).second)
            detail::gpu_paint_record_readback_error(result, GpuPaintReadbackErrorCode::InvalidId, idx, facet_id);
    }

    for (uint32_t facet_id : derived_facets) {
        if (reported_facets.count(facet_id) == 0)
            detail::gpu_paint_record_readback_error(result, GpuPaintReadbackErrorCode::InvalidId, kGpuPaintReadbackNoErrorIndex, facet_id);
    }
    for (uint32_t facet_id : reported_facets) {
        if (derived_facets.count(facet_id) == 0)
            detail::gpu_paint_record_readback_error(result, GpuPaintReadbackErrorCode::InvalidId, kGpuPaintReadbackNoErrorIndex, facet_id);
    }

    if (result.ok()) {
        result.derived_dirty_facet_ids.assign(derived_facets.begin(), derived_facets.end());
        std::sort(result.derived_dirty_facet_ids.begin(), result.derived_dirty_facet_ids.end());
    }
    return result;
}

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintReadbackValidation_hpp_
