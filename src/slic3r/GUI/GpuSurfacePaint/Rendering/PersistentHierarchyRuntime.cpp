#include "../Compute/ComputeBackend.hpp"
#include "PersistentHierarchyRuntime.hpp"
#include "../Diagnostics/MemoryDiagnostics.hpp"

#include "libslic3r/PaintProfiling.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <limits>
#include <utility>

namespace Slic3r::GUI {
namespace {

constexpr size_t kMinimumSsboBytes = 16u;
constexpr size_t kMaximumDiagnosticSamples = 64u;

void log_elapsed_us(const char* phase,
                    std::chrono::steady_clock::time_point start)
{
    const auto end = std::chrono::steady_clock::now();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=" << phase << " elapsed_us="
            << std::chrono::duration_cast<std::chrono::microseconds>(
                   end - start).count();
    });
}

uint32_t low_word(uint64_t value)
{
    return static_cast<uint32_t>(value & 0xffffffffULL);
}

uint32_t high_word(uint64_t value)
{
    return static_cast<uint32_t>(value >> 32u);
}

uint64_t join_words(uint32_t low, uint32_t high)
{
    return static_cast<uint64_t>(low) |
           (static_cast<uint64_t>(high) << 32u);
}

bool checked_multiply(size_t count, size_t stride, uint64_t& out)
{
    if (count != 0u && stride >
            static_cast<size_t>(std::numeric_limits<uint64_t>::max() / count))
        return false;
    out = static_cast<uint64_t>(count) * stride;
    return true;
}

bool checked_add(uint64_t value, uint64_t& total)
{
    if (value > std::numeric_limits<uint64_t>::max() - total)
        return false;
    total += value;
    return true;
}

GpuPaintPersistentHierarchyRuntimeStatus fail(
    GpuPaintPersistentHierarchyRuntimeStatus status,
    GpuPaintPersistentHierarchyRuntimeReport& report,
    GLenum gl_error = GL_NO_ERROR)
{
    report.status = status;
    report.gl_error = gl_error;
    return status;
}

bool bind_or_check_owner(GpuPaintPersistentHierarchyRuntime& runtime)
{
    const std::thread::id current = std::this_thread::get_id();
    if (!runtime.owner_thread_bound) {
        runtime.owner_thread = current;
        runtime.owner_thread_bound = true;
        return true;
    }
    return runtime.owner_thread == current;
}

void delete_buffer(GLuint& buffer)
{
    gpu_paint_track_buffer_retirement(buffer);
    if (buffer != 0u)
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &buffer);
    buffer = 0u;
}

void delete_texture(GLuint& texture)
{
    if (texture != 0u)
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &texture);
    texture = 0u;
}

void release_set(GpuPaintPersistentHierarchyGlBufferSet& set)
{
    if (set.publication_fence != nullptr)
        ::Slic3r::GUI::paint_compute::DeleteSync(set.publication_fence);
    set.publication_fence = nullptr;
    // Texture-buffer views are renderer-visible reachability handles. Delete
    // every view before its backing buffer, then delete the header publication
    // gate before payload buffers. GL defers physical deletion for commands
    // already in flight.
    delete_texture(set.root_tbo);
    delete_texture(set.child_block_tbo);
    delete_texture(set.pool_slot_tbo);
    delete_buffer(set.header_ssbo);
    delete_buffer(set.root_ssbo);
    delete_buffer(set.child_block_ssbo);
    delete_buffer(set.pool_slot_ssbo);
    set = GpuPaintPersistentHierarchyGlBufferSet {};
}

void release_unpublished_standby(
    GpuPaintPersistentHierarchyRuntime& runtime)
{
    if (runtime.committed_valid)
        return;
    release_set(runtime.committed);
    runtime.committed_image_valid = false;
    runtime.committed_image = GpuPaintPersistentHierarchyImage {};
}

bool create_ssbo(GLuint& buffer, const void* data, size_t logical_bytes)
{
    const size_t allocation_bytes = std::max(logical_bytes, kMinimumSsboBytes);
    if (allocation_bytes >
        static_cast<size_t>(std::numeric_limits<GLsizeiptr>::max()))
        return false;
    ::glGenBuffers(1, &buffer);
    if (buffer == 0u)
        return false;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    ::Slic3r::GUI::paint_compute::BufferData(GL_SHADER_STORAGE_BUFFER,
                   static_cast<GLsizeiptr>(allocation_bytes),
                   logical_bytes == 0u ? nullptr : data, GL_DYNAMIC_DRAW);
    gpu_paint_track_buffer_allocation("hierarchy.buffer", buffer, allocation_bytes);
    const GLenum error = ::Slic3r::GUI::paint_compute::GetError();
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
    if (error != GL_NO_ERROR) {
        delete_buffer(buffer);
        return false;
    }
    return true;
}

bool create_uint_texture_buffer(GLuint buffer, GLuint& texture)
{
    if (buffer == 0u)
        return false;
    ::glGenTextures(1, &texture);
    if (texture == 0u)
        return false;
    ::glBindTexture(GL_TEXTURE_BUFFER, texture);
    ::Slic3r::GUI::paint_compute::TexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, buffer);
    const GLenum error = ::Slic3r::GUI::paint_compute::GetError();
    ::glBindTexture(GL_TEXTURE_BUFFER, 0u);
    if (error != GL_NO_ERROR) {
        delete_texture(texture);
        return false;
    }
    return true;
}

bool copy_ssbo(GLuint source, GLuint destination, size_t logical_bytes)
{
    if (source == 0u || destination == 0u || logical_bytes == 0u ||
        logical_bytes >
            static_cast<size_t>(std::numeric_limits<GLsizeiptr>::max()))
        return false;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, source);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, destination);
    ::Slic3r::GUI::paint_compute::CopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0,
                          static_cast<GLsizeiptr>(logical_bytes));
    const GLenum error = ::Slic3r::GUI::paint_compute::GetError();
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, 0u);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, 0u);
    return error == GL_NO_ERROR;
}

bool clone_standby_set(
    const GpuPaintPersistentHierarchyGlBufferSet& source,
    const GpuPaintPersistentHierarchyGpuHeader& header,
    size_t root_bytes,
    size_t child_bytes,
    size_t slot_bytes,
    GpuPaintPersistentHierarchyGlBufferSet& standby)
{
    GpuPaintPersistentHierarchyGlBufferSet clone;
    const bool buffers_ready =
        create_ssbo(clone.header_ssbo, &header, sizeof(header)) &&
        create_ssbo(clone.root_ssbo, nullptr, root_bytes) &&
        create_ssbo(clone.child_block_ssbo, nullptr, child_bytes) &&
        create_ssbo(clone.pool_slot_ssbo, nullptr, slot_bytes) &&
        (root_bytes == 0u ||
         copy_ssbo(source.root_ssbo, clone.root_ssbo, root_bytes)) &&
        copy_ssbo(source.child_block_ssbo, clone.child_block_ssbo,
                  child_bytes) &&
        copy_ssbo(source.pool_slot_ssbo, clone.pool_slot_ssbo, slot_bytes) &&
        create_uint_texture_buffer(clone.root_ssbo, clone.root_tbo) &&
        create_uint_texture_buffer(clone.child_block_ssbo,
                                   clone.child_block_tbo) &&
        create_uint_texture_buffer(clone.pool_slot_ssbo,
                                   clone.pool_slot_tbo);
    if (!buffers_ready) {
        release_set(clone);
        return false;
    }
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT |
                      GL_TEXTURE_FETCH_BARRIER_BIT);
    clone.publication_fence =
        ::Slic3r::GUI::paint_compute::FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0u);
    const GLenum fence_error = ::Slic3r::GUI::paint_compute::GetError();
    if (clone.publication_fence == nullptr || fence_error != GL_NO_ERROR) {
        release_set(clone);
        return false;
    }
    clone.root_count = source.root_count;
    clone.page_capacity = source.page_capacity;
    clone.allocator_epoch = source.allocator_epoch;
    clone.working_revision = source.working_revision;
    clone.logical_hash = source.logical_hash;
    clone.wire_hash = source.wire_hash;
    clone.resident_bytes = source.resident_bytes;
    clone.reserve_replacement = source.reserve_replacement;
    clone.allocation_count = source.allocation_count;
    clone.implicit_default_roots = source.implicit_default_roots;
    // A standby slot is byte-initialized but never renderer-qualified. Its
    // header is overwritten with STAGING metadata before the slot is reused.
    clone.publication_dispatched = false;
    clone.publication_verified = false;
    standby = clone;
    clone = GpuPaintPersistentHierarchyGlBufferSet {};
    return true;
}

bool update_ssbo(GLuint buffer, const void* data, size_t logical_bytes)
{
    if (buffer == 0u || logical_bytes == 0u ||
        logical_bytes > static_cast<size_t>(std::numeric_limits<GLsizeiptr>::max()))
        return false;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                      static_cast<GLsizeiptr>(logical_bytes), data);
    const GLenum error = ::Slic3r::GUI::paint_compute::GetError();
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
    return error == GL_NO_ERROR;
}

bool gl_wait_fence_nonblocking(GLsync fence)
{
    if (fence == nullptr)
        return false;
    const GLenum wait = ::Slic3r::GUI::paint_compute::ClientWaitSync(fence, 0u, 0u);
    return wait == GL_ALREADY_SIGNALED || wait == GL_CONDITION_SATISFIED;
}

bool update_ssbo_range(GLuint buffer, size_t offset_bytes,
                       const void* data, size_t logical_bytes)
{
    if (buffer == 0u || data == nullptr || logical_bytes == 0u ||
        offset_bytes > static_cast<size_t>(std::numeric_limits<GLintptr>::max()) ||
        logical_bytes > static_cast<size_t>(std::numeric_limits<GLsizeiptr>::max()))
        return false;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER,
                      static_cast<GLintptr>(offset_bytes),
                      static_cast<GLsizeiptr>(logical_bytes), data);
    const GLenum error = ::Slic3r::GUI::paint_compute::GetError();
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
    return error == GL_NO_ERROR;
}

struct ChangedRun {
    uint32_t begin = 0u;
    uint32_t end = 0u;
};

template <class T>
std::vector<ChangedRun> build_changed_runs(
    const std::vector<T>& old_values,
    const std::vector<T>& new_values,
    size_t record_count)
{
    std::vector<ChangedRun> runs;
    record_count = std::min(record_count,
                            std::min(old_values.size(), new_values.size()));
    uint32_t run_begin = 0u;
    bool in_run = false;
    for (uint32_t idx = 0u; idx < record_count; ++idx) {
        // These are std430 ABI records without operator!=. Byte comparison
        // detects every field change; value-initialized padding stays stable,
        // and any padding difference only over-reports a change, which safely
        // falls back to a bulk upload instead of missing a real difference.
        const bool changed = std::memcmp(
            static_cast<const void*>(&old_values[idx]),
            static_cast<const void*>(&new_values[idx]),
            sizeof(T)) != 0;
        if (changed && !in_run) {
            run_begin = idx;
            in_run = true;
        } else if (!changed && in_run) {
            runs.emplace_back(ChangedRun {run_begin, idx});
            in_run = false;
        }
    }
    if (in_run)
        runs.emplace_back(ChangedRun {run_begin,
                                      static_cast<uint32_t>(record_count)});
    return runs;
}

uint64_t run_bytes(const std::vector<ChangedRun>& runs, size_t element_bytes)
{
    uint64_t total = 0u;
    for (const ChangedRun& run : runs)
        total += static_cast<uint64_t>(run.end - run.begin) * element_bytes;
    return total;
}

template <class T>
bool upload_runs(GLuint buffer, const std::vector<T>& values,
                 const std::vector<ChangedRun>& runs)
{
    for (const ChangedRun& run : runs) {
        const size_t offset = static_cast<size_t>(run.begin) * sizeof(T);
        const size_t bytes =
            static_cast<size_t>(run.end - run.begin) * sizeof(T);
        if (!update_ssbo_range(buffer, offset, values.data() + run.begin, bytes))
            return false;
    }
    return true;
}

bool read_ssbo(GLuint buffer, size_t offset, size_t bytes, void* output)
{
    if (buffer == 0u || bytes == 0u || output == nullptr ||
        offset > static_cast<size_t>(std::numeric_limits<GLintptr>::max()) ||
        bytes > static_cast<size_t>(std::numeric_limits<GLsizeiptr>::max()))
        return false;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    ::Slic3r::GUI::paint_compute::GetBufferSubData(GL_SHADER_STORAGE_BUFFER,
                         static_cast<GLintptr>(offset),
                         static_cast<GLsizeiptr>(bytes), output);
    const GLenum error = ::Slic3r::GUI::paint_compute::GetError();
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
    return error == GL_NO_ERROR;
}

void clear_publish_state()
{
    for (GLuint binding = 0u;
         binding < kGpuPaintPersistentHierarchyPublishRequiredBindings;
         ++binding)
        ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, binding, 0u);
    ::Slic3r::GUI::paint_compute::UseProgram(0u);
}

bool roots_equal(const GpuPaintPersistentHierarchyRoot& lhs,
                 const GpuPaintPersistentHierarchyRoot& rhs)
{
    return lhs.state == rhs.state && lhs.tag == rhs.tag &&
           lhs.child.slot == rhs.child.slot &&
           lhs.child.generation == rhs.child.generation;
}

bool nodes_equal(const GpuPaintSparseNode& lhs, const GpuPaintSparseNode& rhs)
{
    return lhs.state == rhs.state && lhs.tag == rhs.tag &&
           lhs.child.slot == rhs.child.slot &&
           lhs.child.generation == rhs.child.generation;
}

bool blocks_equal(const GpuPaintSparseChildBlock& lhs,
                  const GpuPaintSparseChildBlock& rhs)
{
    for (size_t child = 0u; child < kGpuPaintSparseChildrenPerBlock; ++child) {
        if (!nodes_equal(lhs.children[child], rhs.children[child]))
            return false;
    }
    return true;
}

bool slots_equal(const GpuPaintSparsePoolSlot& lhs,
                 const GpuPaintSparsePoolSlot& rhs)
{
    return lhs.next_free == rhs.next_free &&
           lhs.generation == rhs.generation && lhs.state == rhs.state &&
           lhs.reserved == rhs.reserved;
}

bool set_matches_renderer_qualification(
    const GpuPaintPersistentHierarchyRuntime& runtime,
    const GpuPaintPersistentHierarchyGlBufferSet& set)
{
    const GpuPaintPersistentHierarchyRendererQualification& qualification =
        runtime.renderer_qualification;
    return qualification.valid &&
           set.working_revision == qualification.commit_revision &&
           set.allocator_epoch == qualification.allocator_epoch &&
           set.logical_hash == qualification.logical_hash &&
           set.wire_hash == qualification.wire_hash;
}

GpuPaintPersistentHierarchyGlView make_view(
    const GpuPaintPersistentHierarchyRuntime& runtime,
    const GpuPaintPersistentHierarchyGlBufferSet& set,
    bool valid,
    bool require_verification)
{
    GpuPaintPersistentHierarchyGlView view;
    view.header_ssbo = set.header_ssbo;
    view.root_ssbo = set.root_ssbo;
    view.child_block_ssbo = set.child_block_ssbo;
    view.pool_slot_ssbo = set.pool_slot_ssbo;
    view.root_tbo = set.root_tbo;
    view.child_block_tbo = set.child_block_tbo;
    view.pool_slot_tbo = set.pool_slot_tbo;
    view.root_count = set.root_count;
    view.page_capacity = set.page_capacity;
    view.allocator_epoch = set.allocator_epoch;
    view.working_revision = set.working_revision;
    view.logical_hash = set.logical_hash;
    view.wire_hash = set.wire_hash;
    view.publication_serial = runtime.publication_serial;
    view.resident_bytes = set.resident_bytes;
    uint64_t owner_resident_bytes = 0u;
    if (!checked_add(runtime.committed.resident_bytes, owner_resident_bytes) ||
        !checked_add(runtime.candidate.resident_bytes, owner_resident_bytes))
        owner_resident_bytes = std::numeric_limits<uint64_t>::max();
    if (set.reserve_replacement) {
        uint64_t double_buffer_reserve = 0u;
        if (!checked_add(set.resident_bytes, double_buffer_reserve) ||
            !checked_add(set.resident_bytes, double_buffer_reserve))
            double_buffer_reserve = std::numeric_limits<uint64_t>::max();
        owner_resident_bytes = std::max(owner_resident_bytes,
                                        double_buffer_reserve);
    }
    view.owner_resident_bytes = owner_resident_bytes;
    view.implicit_default_roots = set.implicit_default_roots;
    view.publication_verified = set.publication_verified;
    view.resident = valid && set_matches_renderer_qualification(runtime, set) &&
        set.publication_dispatched &&
        (!require_verification || set.publication_verified) &&
        set.header_ssbo != 0u && set.root_ssbo != 0u &&
        set.child_block_ssbo != 0u && set.pool_slot_ssbo != 0u &&
        set.root_tbo != 0u && set.child_block_tbo != 0u &&
        set.pool_slot_tbo != 0u;
    return view;
}

} // namespace

const char* gpu_paint_persistent_hierarchy_staging_reuse_reason_name(
    GpuPaintPersistentHierarchyStagingReuseReason reason)
{
    switch (reason) {
    case GpuPaintPersistentHierarchyStagingReuseReason::Reused:
        return "reused";
    case GpuPaintPersistentHierarchyStagingReuseReason::SlotMissing:
        return "slot_missing";
    case GpuPaintPersistentHierarchyStagingReuseReason::SlotBusy:
        return "slot_busy";
    case GpuPaintPersistentHierarchyStagingReuseReason::FenceMissing:
        return "fence_missing";
    case GpuPaintPersistentHierarchyStagingReuseReason::RootCountMismatch:
        return "root_count_mismatch";
    case GpuPaintPersistentHierarchyStagingReuseReason::CapacityInsufficient:
        return "capacity_insufficient";
    case GpuPaintPersistentHierarchyStagingReuseReason::FencePending:
        return "fence_pending";
    }
    return "unknown";
}

const char* gpu_paint_persistent_hierarchy_upload_mode_name(
    GpuPaintPersistentHierarchyUploadMode mode)
{
    switch (mode) {
    case GpuPaintPersistentHierarchyUploadMode::NewAllocationFull:
        return "new_allocation_full";
    case GpuPaintPersistentHierarchyUploadMode::ReusedAllocationFull:
        return "reused_allocation_full";
    case GpuPaintPersistentHierarchyUploadMode::ReusedAllocationPartial:
        return "reused_allocation_partial";
    }
    return "unknown";
}

const char* gpu_paint_persistent_hierarchy_partial_upload_reason_name(
    GpuPaintPersistentHierarchyPartialUploadReason reason)
{
    switch (reason) {
    case GpuPaintPersistentHierarchyPartialUploadReason::Eligible:
        return "eligible";
    case GpuPaintPersistentHierarchyPartialUploadReason::StagingNotReused:
        return "staging_not_reused";
    case GpuPaintPersistentHierarchyPartialUploadReason::CpuMirrorInvalid:
        return "cpu_mirror_invalid";
    case GpuPaintPersistentHierarchyPartialUploadReason::ImageShapeMismatch:
        return "image_shape_mismatch";
    case GpuPaintPersistentHierarchyPartialUploadReason::DenseChanges:
        return "dense_changes";
    }
    return "unknown";
}

GpuPaintPersistentHierarchyGpuHeader gpu_paint_persistent_hierarchy_make_gpu_header(
    const GpuPaintPersistentHierarchyImage& image,
    GpuPaintPersistentHierarchyPublicationState publication_state)
{
    GpuPaintPersistentHierarchyGpuHeader header;
    header.image_version = image.image_version;
    header.sparse_abi_version = image.sparse_abi_version;
    header.root_count = image.root_count;
    header.page_capacity = image.page_capacity;
    header.allocator_epoch_lo = low_word(image.allocator_epoch);
    header.allocator_epoch_hi = high_word(image.allocator_epoch);
    header.working_revision_lo = low_word(image.working_revision);
    header.working_revision_hi = high_word(image.working_revision);
    header.logical_hash_lo = low_word(image.logical_hash);
    header.logical_hash_hi = high_word(image.logical_hash);
    header.wire_hash_lo = low_word(image.wire_hash);
    header.wire_hash_hi = high_word(image.wire_hash);
    header.free_base = image.free_base;
    header.pending_request_count = image.pool_header.pending_request_count;
    header.exhausted = image.pool_header.exhausted;
    header.allocation_count = image.pool_header.allocation_count;
    header.allocation_failure_count =
        image.pool_header.allocation_failure_count;
    header.free_count = image.free_count;
    header.allocation_cursor = image.allocation_cursor;
    header.publication_state = static_cast<uint32_t>(publication_state);
    return header;
}

GpuPaintPersistentHierarchyRuntimeStatus gpu_paint_persistent_hierarchy_stage_candidate(
    GpuPaintPersistentHierarchyRuntime& runtime,
    const GpuPaintPersistentHierarchyImage& image,
    GLuint publish_program,
    const GpuPaintPersistentHierarchyStageOptions& options,
    GpuPaintPersistentHierarchyRuntimeReport& out_report)
{
    GpuPaintPersistentHierarchyRuntimeReport report;
    report.previous_committed_preserved = runtime.committed_valid;
    if (!bind_or_check_owner(runtime)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::WrongThread,
                    out_report);
    }
    // Staging a replacement revokes renderer visibility of the previous
    // authority immediately. Failure may preserve its GL allocation, but no
    // caller can keep drawing it after a newer CPU authority requested staging.
    runtime.renderer_qualification = {};
    if (publish_program == 0u) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::MissingPublishProgram,
                    out_report);
    }

    const bool image_has_implicit_default_roots =
        gpu_paint_persistent_hierarchy_has_implicit_default_roots(image);
    const bool image_reserved_flags_valid =
        (image.reserved &
         ~kGpuPaintPersistentHierarchyImageImplicitDefaultRoots) == 0u;
    const bool image_root_shape_valid = image_has_implicit_default_roots ?
        (image.roots.empty() &&
         surface_paint_hierarchy_state_is_valid(
             static_cast<SurfacePaintState>(image.default_state))) :
        image.roots.size() == image.root_count;
    if (!image_reserved_flags_valid || !image_root_shape_valid) {
        report.cpu_image_status = !image_reserved_flags_valid ?
            GpuPaintPersistentHierarchyImageStatus::InvalidArgument :
            GpuPaintPersistentHierarchyImageStatus::SizeMismatch;
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::CpuImageInvalid,
                    out_report);
    }

    GpuPaintPersistentHierarchyImageReport image_report;
    if (gpu_paint_persistent_hierarchy_full_image_verify_enabled()) {
        report.cpu_image_status =
            gpu_paint_validate_persistent_hierarchy_image(image, image_report);
        if (report.cpu_image_status !=
            GpuPaintPersistentHierarchyImageStatus::Success) {
            out_report = report;
            return fail(GpuPaintPersistentHierarchyRuntimeStatus::CpuImageInvalid,
                        out_report);
        }
    } else {
        report.cpu_image_status = GpuPaintPersistentHierarchyImageStatus::Success;
    }
    if (!(paint_compute::available())) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::MissingOpenGl43,
                    out_report);
    }
    if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::CandidateCreateFailed,
                    out_report);
    }

    // The implicit image has one GPU root carrying its default state. Both
    // compute and rendering broadcast this record to all source facets.
    GpuPaintPersistentHierarchyRoot uniform_root;
    uniform_root.state = image.default_state;
    const auto* root_payload = image_has_implicit_default_roots ?
        &uniform_root : image.roots.data();
    const size_t stored_root_count = image_has_implicit_default_roots ?
        1u : image.roots.size();
    uint64_t root_bytes = 0u;
    uint64_t child_bytes = 0u;
    uint64_t slot_bytes = 0u;
    uint64_t requested_bytes = sizeof(GpuPaintPersistentHierarchyGpuHeader);
    if (!checked_multiply(stored_root_count, sizeof(image.roots[0]), root_bytes) ||
        !checked_multiply(image.child_blocks.size(),
                          sizeof(image.child_blocks[0]), child_bytes) ||
        !checked_multiply(image.pool_slots.size(),
                          sizeof(image.pool_slots[0]), slot_bytes) ||
        !checked_add(std::max<uint64_t>(root_bytes, kMinimumSsboBytes),
                     requested_bytes) ||
        !checked_add(std::max<uint64_t>(child_bytes, kMinimumSsboBytes),
                     requested_bytes) ||
        !checked_add(std::max<uint64_t>(slot_bytes, kMinimumSsboBytes),
                     requested_bytes)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::AdmissionRejected,
                    out_report);
    }
    report.requested_bytes = requested_bytes;
    report.full_payload_bytes = sizeof(GpuPaintPersistentHierarchyGpuHeader) +
        root_bytes + child_bytes + slot_bytes;

    // The budget is a live-allocation contract, not a per-image size limit.
    // A submitted candidate and the renderer-visible committed image remain
    // resident while this replacement is created, so admission must cover the
    // true staging peak before the first glGenBuffers call below.
    uint64_t retained_resident_bytes = 0u;
    if (!checked_add(runtime.committed.resident_bytes,
                     retained_resident_bytes) ||
        !checked_add(runtime.candidate.resident_bytes,
                     retained_resident_bytes)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::AdmissionRejected,
                    out_report);
    }
    // Shadow-only users keep the legacy A/B reserve. Recoverable Store
    // derivatives use actual overlap: their next stroke is a bounded COW
    // transaction, not an obligatory second full image.
    if (options.reserve_replacement)
        retained_resident_bytes = std::max(retained_resident_bytes,
                                           requested_bytes);
    if (!checked_add(options.external_resident_bytes, retained_resident_bytes)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::AdmissionRejected, out_report);
    }
    report.retained_resident_bytes = retained_resident_bytes;
    const bool peak_admitted =
        gpu_paint_persistent_hierarchy_admit_peak_residency(
            retained_resident_bytes, requested_bytes, options.budget_bytes,
            report.peak_resident_bytes);

    GLint64 max_block_bytes = 0;
    GLint max_bindings = 0;
    GLint max_compute_blocks = 0;
    GLint max_texture_buffer_texels = 0;
    ::Slic3r::GUI::paint_compute::GetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &max_block_bytes);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &max_bindings);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS,
                    &max_compute_blocks);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_texture_buffer_texels);
    const uint64_t root_texels =
        std::max<uint64_t>(root_bytes, kMinimumSsboBytes) / sizeof(uint32_t);
    const uint64_t child_texels =
        std::max<uint64_t>(child_bytes, kMinimumSsboBytes) / sizeof(uint32_t);
    const uint64_t slot_texels =
        std::max<uint64_t>(slot_bytes, kMinimumSsboBytes) / sizeof(uint32_t);
    if (max_block_bytes <= 0 || max_bindings < 4 || max_compute_blocks < 4 ||
        max_texture_buffer_texels <= 0 ||
        !peak_admitted ||
        std::max<uint64_t>(root_bytes, kMinimumSsboBytes) >
            static_cast<uint64_t>(max_block_bytes) ||
        std::max<uint64_t>(child_bytes, kMinimumSsboBytes) >
            static_cast<uint64_t>(max_block_bytes) ||
        std::max<uint64_t>(slot_bytes, kMinimumSsboBytes) >
            static_cast<uint64_t>(max_block_bytes) ||
        root_texels > static_cast<uint64_t>(max_texture_buffer_texels) ||
        child_texels > static_cast<uint64_t>(max_texture_buffer_texels) ||
        slot_texels > static_cast<uint64_t>(max_texture_buffer_texels)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::AdmissionRejected,
                    out_report, ::Slic3r::GUI::paint_compute::GetError());
    }

    GpuPaintPersistentHierarchyGlBufferSet candidate;
    // Reuse the previous committed image's GL names as the private staging
    // set when their allocation still covers this image (same mesh root
    // count, capacity bucket unchanged or smaller). The swapped-out set is
    // guarded by a fence created at promotion, so reuse only proceeds after
    // the driver finished every command that could reference the previous
    // renderer-visible image.
    const bool staging_slot_present =
        runtime.candidate.header_ssbo != 0u &&
        runtime.candidate.root_ssbo != 0u &&
        runtime.candidate.child_block_ssbo != 0u &&
        runtime.candidate.pool_slot_ssbo != 0u;
    const bool staging_fence_present =
        runtime.candidate.publication_fence != nullptr;
    const bool staging_root_count_matches =
        runtime.candidate.root_count == image.root_count &&
        runtime.candidate.implicit_default_roots ==
            image_has_implicit_default_roots;
    const bool staging_capacity_sufficient =
        runtime.candidate.page_capacity >= image.page_capacity;
    bool staging_fence_signaled = false;
    if (staging_slot_present && !runtime.candidate_valid &&
        staging_fence_present && staging_root_count_matches &&
        staging_capacity_sufficient) {
        staging_fence_signaled = gl_wait_fence_nonblocking(
            runtime.candidate.publication_fence);
    }
    report.staging_slot_page_capacity = runtime.candidate.page_capacity;
    report.staging_fence_signaled = staging_fence_signaled;
    report.staging_reuse_reason =
        gpu_paint_persistent_hierarchy_classify_staging_reuse(
            staging_slot_present, runtime.candidate_valid,
            staging_fence_present, staging_root_count_matches,
            staging_capacity_sufficient, staging_fence_signaled);
    const bool reuse_staging =
        report.staging_reuse_reason ==
        GpuPaintPersistentHierarchyStagingReuseReason::Reused;
    report.staging_slot_reused = reuse_staging;
    if (reuse_staging) {
        ::Slic3r::GUI::paint_compute::DeleteSync(runtime.candidate.publication_fence);
        runtime.candidate.publication_fence = nullptr;
        candidate = runtime.candidate;
        candidate.publication_fence = nullptr;
        candidate.publication_dispatched = false;
        candidate.publication_verified = false;
    }
    candidate.root_count = image.root_count;
    candidate.page_capacity = image.page_capacity;
    candidate.allocator_epoch = image.allocator_epoch;
    candidate.working_revision = image.working_revision;
    candidate.logical_hash = image.logical_hash;
    candidate.wire_hash = image.wire_hash;
    candidate.resident_bytes = requested_bytes;
    candidate.reserve_replacement = options.reserve_replacement;
    candidate.allocation_count = image.pool_header.allocation_count;
    candidate.implicit_default_roots = image_has_implicit_default_roots;
    const GpuPaintPersistentHierarchyGpuHeader header =
        gpu_paint_persistent_hierarchy_make_gpu_header(
            image, GpuPaintPersistentHierarchyPublicationState::Staging);

    // The retained CPU mirror belongs to this exact ping-pong staging slot.
    // Comparing against a process-wide "last image" is incorrect after A/B
    // promotion because the reusable slot then contains the image from two
    // publications ago. Only changed roots/pages are uploaded; dense changes
    // (>80%) still fall back to one bulk transfer.
    //
    // Compare the complete physical page range. Occupied pages are cyclically
    // rotated and therefore are not guaranteed to occupy [0, allocation_count).
    // Limiting the comparison to that prefix can leave valid tail pages stale.
    bool partial_upload = false;
    if (!reuse_staging) {
        report.partial_upload_reason =
            GpuPaintPersistentHierarchyPartialUploadReason::StagingNotReused;
    } else if (!runtime.candidate_image_valid) {
        report.partial_upload_reason =
            GpuPaintPersistentHierarchyPartialUploadReason::CpuMirrorInvalid;
    } else {
        partial_upload =
            runtime.candidate_image.root_count == image.root_count &&
            runtime.candidate_image.page_capacity == image.page_capacity &&
            runtime.candidate_image.allocator_epoch ==
                runtime.candidate.allocator_epoch &&
            runtime.candidate_image.working_revision ==
                runtime.candidate.working_revision &&
            runtime.candidate_image.logical_hash ==
                runtime.candidate.logical_hash &&
            runtime.candidate_image.wire_hash == runtime.candidate.wire_hash &&
            runtime.candidate_image.roots.size() == image.roots.size() &&
            runtime.candidate_image.child_blocks.size() ==
                image.child_blocks.size() &&
            runtime.candidate_image.pool_slots.size() ==
                image.pool_slots.size();
        report.partial_upload_reason = partial_upload ?
            GpuPaintPersistentHierarchyPartialUploadReason::Eligible :
            GpuPaintPersistentHierarchyPartialUploadReason::ImageShapeMismatch;
    }
    std::vector<ChangedRun> root_runs;
    std::vector<ChangedRun> child_runs;
    std::vector<ChangedRun> slot_runs;
    if (partial_upload) {
        root_runs = build_changed_runs(
            runtime.candidate_image.roots, image.roots, image.roots.size());
        child_runs = build_changed_runs(
            runtime.candidate_image.child_blocks, image.child_blocks,
            image.child_blocks.size());
        slot_runs = build_changed_runs(
            runtime.candidate_image.pool_slots, image.pool_slots,
            image.pool_slots.size());
        const uint64_t changed_bytes =
            run_bytes(root_runs, sizeof(GpuPaintPersistentHierarchyRoot)) +
            run_bytes(child_runs, sizeof(GpuPaintSparseChildBlock)) +
            run_bytes(slot_runs, sizeof(GpuPaintSparsePoolSlot));
        const uint64_t total_bytes = root_bytes + child_bytes + slot_bytes;
        report.changed_payload_bytes = changed_bytes +
            (image_has_implicit_default_roots ? sizeof(uniform_root) : 0u);
        report.root_run_count = static_cast<uint32_t>(root_runs.size());
        report.child_run_count = static_cast<uint32_t>(child_runs.size());
        report.slot_run_count = static_cast<uint32_t>(slot_runs.size());
        if (total_bytes != 0u && changed_bytes * 5u > total_bytes * 4u) {
            partial_upload = false;  // >80% changed: bulk upload is cheaper
            report.partial_upload_reason =
                GpuPaintPersistentHierarchyPartialUploadReason::DenseChanges;
        }
    }

    report.upload_mode = !reuse_staging ?
        GpuPaintPersistentHierarchyUploadMode::NewAllocationFull :
        (partial_upload ?
            GpuPaintPersistentHierarchyUploadMode::ReusedAllocationPartial :
            GpuPaintPersistentHierarchyUploadMode::ReusedAllocationFull);
    report.uploaded_payload_bytes = partial_upload ?
        sizeof(GpuPaintPersistentHierarchyGpuHeader) +
            report.changed_payload_bytes :
        report.full_payload_bytes;

    const auto upload_start = std::chrono::steady_clock::now();
    bool upload_ok = false;
    if (partial_upload) {
        upload_ok =
            update_ssbo(candidate.header_ssbo, &header, sizeof(header)) &&
            (image_has_implicit_default_roots ?
                 update_ssbo(candidate.root_ssbo, &uniform_root, sizeof(uniform_root)) :
                 upload_runs(candidate.root_ssbo, image.roots, root_runs)) &&
            upload_runs(candidate.child_block_ssbo, image.child_blocks,
                        child_runs) &&
            upload_runs(candidate.pool_slot_ssbo, image.pool_slots, slot_runs);
    } else if (reuse_staging) {
        upload_ok =
            update_ssbo(candidate.header_ssbo, &header, sizeof(header)) &&
            (root_bytes == 0u ||
             update_ssbo(candidate.root_ssbo, root_payload,
                         static_cast<size_t>(root_bytes))) &&
            update_ssbo(candidate.child_block_ssbo, image.child_blocks.data(),
                        static_cast<size_t>(child_bytes)) &&
            update_ssbo(candidate.pool_slot_ssbo, image.pool_slots.data(),
                        static_cast<size_t>(slot_bytes));
    } else {
        upload_ok =
            create_ssbo(candidate.header_ssbo, &header, sizeof(header)) &&
            create_ssbo(candidate.root_ssbo, root_payload,
                        static_cast<size_t>(root_bytes)) &&
            create_ssbo(candidate.child_block_ssbo, image.child_blocks.data(),
                        static_cast<size_t>(child_bytes)) &&
            create_ssbo(candidate.pool_slot_ssbo, image.pool_slots.data(),
                        static_cast<size_t>(slot_bytes));
    }
    if (!upload_ok) {
        const GLenum error = ::Slic3r::GUI::paint_compute::GetError();
        release_set(candidate);
        release_set(runtime.candidate);
        runtime.candidate = GpuPaintPersistentHierarchyGlBufferSet {};
        runtime.candidate_image_valid = false;
        runtime.candidate_image = GpuPaintPersistentHierarchyImage {};
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::CandidateUploadFailed,
                    out_report, error);
    }
    if (!reuse_staging &&
        (!create_uint_texture_buffer(candidate.root_ssbo, candidate.root_tbo) ||
         !create_uint_texture_buffer(candidate.child_block_ssbo,
                                     candidate.child_block_tbo) ||
         !create_uint_texture_buffer(candidate.pool_slot_ssbo,
                                     candidate.pool_slot_tbo))) {
        const GLenum error = ::Slic3r::GUI::paint_compute::GetError();
        release_set(candidate);
        release_set(runtime.candidate);
        runtime.candidate = GpuPaintPersistentHierarchyGlBufferSet {};
        runtime.candidate_image_valid = false;
        runtime.candidate_image = GpuPaintPersistentHierarchyImage {};
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::CandidateCreateFailed,
                    out_report, error);
    }
    log_elapsed_us("gpu_paint_commit_stage_tail_shadow_ssbo_upload",
                   upload_start);

    const auto dispatch_start = std::chrono::steady_clock::now();
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT |
                      GL_SHADER_STORAGE_BARRIER_BIT);
    ::Slic3r::GUI::paint_compute::UseProgram(publish_program);
    const GLint mode_location = ::Slic3r::GUI::paint_compute::GetUniformLocation(publish_program, "u_mode");
    const GLint implicit_roots_location = ::Slic3r::GUI::paint_compute::GetUniformLocation(
        publish_program, "u_implicit_default_roots");
    if (mode_location < 0 || implicit_roots_location < 0 ||
        ::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) {
        clear_publish_state();
        release_set(candidate);
        release_set(runtime.candidate);
        runtime.candidate = GpuPaintPersistentHierarchyGlBufferSet {};
        runtime.candidate_image_valid = false;
        runtime.candidate_image = GpuPaintPersistentHierarchyImage {};
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::PublishDispatchFailed,
                    out_report);
    }
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0u, candidate.header_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1u, candidate.root_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2u,
                       candidate.child_block_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 3u,
                       candidate.pool_slot_ssbo);

    const uint64_t record_count =
        std::max<uint64_t>(image.roots.size(), image.page_capacity);
    const uint64_t group_count = std::max<uint64_t>(
        1u, (record_count + kGpuPaintPersistentHierarchyPublishWorkgroupSize -
             1u) /
                kGpuPaintPersistentHierarchyPublishWorkgroupSize);
    GLint max_group_count = 0;
    ::Slic3r::GUI::paint_compute::GetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0u, &max_group_count);
    if (max_group_count <= 0 ||
        group_count > static_cast<uint64_t>(max_group_count)) {
        clear_publish_state();
        release_set(candidate);
        release_set(runtime.candidate);
        runtime.candidate = GpuPaintPersistentHierarchyGlBufferSet {};
        runtime.candidate_image_valid = false;
        runtime.candidate_image = GpuPaintPersistentHierarchyImage {};
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::AdmissionRejected,
                    out_report);
    }

    ::Slic3r::GUI::paint_compute::Uniform1ui(implicit_roots_location,
                   image_has_implicit_default_roots ? 1u : 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(mode_location, 0u);
    ::Slic3r::GUI::paint_compute::DispatchCompute(static_cast<GLuint>(group_count), 1u, 1u);
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) {
        clear_publish_state();
        release_set(candidate);
        release_set(runtime.candidate);
        runtime.candidate = GpuPaintPersistentHierarchyGlBufferSet {};
        runtime.candidate_image_valid = false;
        runtime.candidate_image = GpuPaintPersistentHierarchyImage {};
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::PublishDispatchFailed,
                    out_report);
    }
    ::Slic3r::GUI::paint_compute::Uniform1ui(mode_location, 1u);
    ::Slic3r::GUI::paint_compute::DispatchCompute(1u, 1u, 1u);
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT |
                      GL_BUFFER_UPDATE_BARRIER_BIT);
    log_elapsed_us("gpu_paint_commit_stage_tail_shadow_publish_dispatch",
                   dispatch_start);
    const GLenum dispatch_error = ::Slic3r::GUI::paint_compute::GetError();
    clear_publish_state();
    if (dispatch_error != GL_NO_ERROR) {
        release_set(candidate);
        release_set(runtime.candidate);
        runtime.candidate = GpuPaintPersistentHierarchyGlBufferSet {};
        runtime.candidate_image_valid = false;
        runtime.candidate_image = GpuPaintPersistentHierarchyImage {};
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::PublishDispatchFailed,
                    out_report, dispatch_error);
    }

    candidate.publication_fence =
        ::Slic3r::GUI::paint_compute::FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0u);
    const GLenum fence_error = ::Slic3r::GUI::paint_compute::GetError();
    if (candidate.publication_fence == nullptr || fence_error != GL_NO_ERROR) {
        release_set(candidate);
        release_set(runtime.candidate);
        runtime.candidate = GpuPaintPersistentHierarchyGlBufferSet {};
        runtime.candidate_image_valid = false;
        runtime.candidate_image = GpuPaintPersistentHierarchyImage {};
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::PublicationFenceFailed,
                    out_report, fence_error);
    }
    candidate.publication_dispatched = true;

    // The first publication previously created only one GL set. After its
    // promotion the inactive side of the A/B ping-pong was empty, forcing the
    // first painted commit to allocate and upload a second full image. Build a
    // byte-identical private standby now with GPU-to-GPU copies. It is never
    // renderer-qualified; promotion swaps it into the inactive candidate slot,
    // where its fence and CPU mirror make the very next commit reusable.
    GpuPaintPersistentHierarchyGlBufferSet standby;
    GpuPaintPersistentHierarchyImage standby_image;
    const bool prepare_initial_standby =
        options.reserve_replacement &&
        !runtime.committed_valid && runtime.committed.header_ssbo == 0u &&
        !runtime.committed_image_valid;
    report.standby_preallocation_attempted = prepare_initial_standby;
    if (prepare_initial_standby) {
        report.standby_preallocation_bytes = requested_bytes;
        bool mirror_copied = false;
        try {
            standby_image = image;
            mirror_copied = true;
        } catch (...) {
            mirror_copied = false;
        }
        report.standby_preallocated = mirror_copied &&
            clone_standby_set(
                candidate, header, static_cast<size_t>(root_bytes),
                static_cast<size_t>(child_bytes),
                static_cast<size_t>(slot_bytes), standby);
        if (report.standby_preallocated)
            report.standby_clone_copy_bytes =
                root_bytes + child_bytes + slot_bytes;
        else
            standby_image = GpuPaintPersistentHierarchyImage {};
    }

    // Only a fully submitted replacement is allowed to evict an older inactive
    // candidate. A successfully cloned initial standby occupies committed's GL
    // storage while committed_valid stays false; it cannot become visible and
    // will move to the inactive side during the first promotion.
    if (!reuse_staging)
        release_set(runtime.candidate);
    if (report.standby_preallocated) {
        runtime.committed = standby;
        standby = GpuPaintPersistentHierarchyGlBufferSet {};
        runtime.committed_image = std::move(standby_image);
        runtime.committed_image_valid = true;
    }
    runtime.candidate = candidate;
    candidate = GpuPaintPersistentHierarchyGlBufferSet {};
    // This mirror now describes runtime.candidate, not whichever slot happened
    // to be staged most recently. It will swap with the GL set at promotion.
    runtime.candidate_image = image;
    runtime.candidate_image_valid = true;
    runtime.candidate_valid = true;
    out_report = report;
    out_report.status = GpuPaintPersistentHierarchyRuntimeStatus::Success;
    return out_report.status;
}

GpuPaintPersistentHierarchyRuntimeStatus gpu_paint_persistent_hierarchy_poll_candidate(
    GpuPaintPersistentHierarchyRuntime& runtime,
    GpuPaintPersistentHierarchyRuntimeReport& out_report)
{
    GpuPaintPersistentHierarchyRuntimeReport report;
    report.previous_committed_preserved = runtime.committed_valid;
    if (!runtime.owner_thread_bound ||
        runtime.owner_thread != std::this_thread::get_id()) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::WrongThread,
                    out_report);
    }
    if (!runtime.candidate_valid ||
        !runtime.candidate.publication_dispatched) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::NoCandidate,
                    out_report);
    }
    if (runtime.candidate.publication_verified) {
        out_report = report;
        out_report.observed_publication_state =
            static_cast<uint32_t>(
                GpuPaintPersistentHierarchyPublicationState::Ready);
        out_report.status = GpuPaintPersistentHierarchyRuntimeStatus::Success;
        return out_report.status;
    }
    if (runtime.candidate.publication_fence == nullptr) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::PublicationFenceFailed,
                    out_report);
    }

    const GLenum wait = ::Slic3r::GUI::paint_compute::ClientWaitSync(runtime.candidate.publication_fence,
                                           0u, 0u);
    if (wait == GL_TIMEOUT_EXPIRED) {
        out_report = report;
        out_report.status = GpuPaintPersistentHierarchyRuntimeStatus::Pending;
        return out_report.status;
    }
    if (wait != GL_ALREADY_SIGNALED && wait != GL_CONDITION_SATISFIED) {
        release_set(runtime.candidate);
        release_unpublished_standby(runtime);
        runtime.candidate_valid = false;
        runtime.candidate_image_valid = false;
        runtime.candidate_image = GpuPaintPersistentHierarchyImage {};
        runtime.renderer_qualification = {};
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::PublicationFenceFailed,
                    out_report, ::Slic3r::GUI::paint_compute::GetError());
    }
    ::Slic3r::GUI::paint_compute::DeleteSync(runtime.candidate.publication_fence);
    runtime.candidate.publication_fence = nullptr;

    GpuPaintPersistentHierarchyGpuHeader header;
    if (!read_ssbo(runtime.candidate.header_ssbo, 0u, sizeof(header), &header)) {
        release_set(runtime.candidate);
        release_unpublished_standby(runtime);
        runtime.candidate_valid = false;
        runtime.candidate_image_valid = false;
        runtime.candidate_image = GpuPaintPersistentHierarchyImage {};
        runtime.renderer_qualification = {};
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::HeaderReadbackFailed,
                    out_report, ::Slic3r::GUI::paint_compute::GetError());
    }
    report.observed_publication_state = header.publication_state;
    report.validation_error_count = header.validation_error_count;
    report.validation_ready_page_count =
        header.validation_ready_page_count;
    const GpuPaintPersistentHierarchyGlBufferSet& candidate =
        runtime.candidate;
    const bool header_matches =
        header.header_version == kGpuPaintPersistentHierarchyGpuHeaderVersion &&
        header.image_version == kGpuPaintPersistentHierarchyImageVersion &&
        header.sparse_abi_version == kGpuPaintSparseAbiVersion &&
        header.root_count == candidate.root_count &&
        header.page_capacity == candidate.page_capacity &&
        join_words(header.allocator_epoch_lo, header.allocator_epoch_hi) ==
            candidate.allocator_epoch &&
        join_words(header.working_revision_lo,
                   header.working_revision_hi) ==
            candidate.working_revision &&
        join_words(header.logical_hash_lo, header.logical_hash_hi) ==
            candidate.logical_hash &&
        join_words(header.wire_hash_lo, header.wire_hash_hi) ==
            candidate.wire_hash &&
        header.publication_state == static_cast<uint32_t>(
            GpuPaintPersistentHierarchyPublicationState::Ready) &&
        header.validation_error_count == 0u &&
        header.validation_ready_page_count == candidate.allocation_count &&
        header.pending_request_count == 0u && header.exhausted == 0u &&
        header.allocation_failure_count == 0u && header.reserved2 == 0u &&
        header.free_count <= header.page_capacity &&
        (header.free_count == 0u ||
         header.free_base < header.page_capacity) &&
        header.allocation_cursor == 0u &&
        header.free_count + header.allocation_count ==
            header.page_capacity;
    if (!header_matches) {
        release_set(runtime.candidate);
        release_unpublished_standby(runtime);
        runtime.candidate_valid = false;
        runtime.candidate_image_valid = false;
        runtime.candidate_image = GpuPaintPersistentHierarchyImage {};
        runtime.renderer_qualification = {};
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::PublicationRejected,
                    out_report);
    }
    runtime.candidate.publication_verified = true;
    out_report = report;
    out_report.status = GpuPaintPersistentHierarchyRuntimeStatus::Success;
    return out_report.status;
}

GpuPaintPersistentHierarchyRuntimeStatus gpu_paint_persistent_hierarchy_validate_candidate_samples(
    GpuPaintPersistentHierarchyRuntime& runtime,
    const GpuPaintPersistentHierarchyImage& expected_image,
    size_t sample_count,
    GpuPaintPersistentHierarchyRuntimeReport& out_report)
{
    GpuPaintPersistentHierarchyRuntimeReport report;
    report.previous_committed_preserved = runtime.committed_valid;
    if (!runtime.owner_thread_bound ||
        runtime.owner_thread != std::this_thread::get_id()) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::WrongThread,
                    out_report);
    }
    if (!runtime.candidate_valid) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::NoCandidate,
                    out_report);
    }
    if (!runtime.candidate.publication_verified) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::CandidateNotVerified,
                    out_report);
    }
    GpuPaintPersistentHierarchyImageReport image_report;
    report.cpu_image_status = gpu_paint_validate_persistent_hierarchy_image(
        expected_image, image_report);
    const GpuPaintPersistentHierarchyGlBufferSet& candidate =
        runtime.candidate;
    if (report.cpu_image_status !=
            GpuPaintPersistentHierarchyImageStatus::Success ||
        expected_image.root_count != candidate.root_count ||
        expected_image.page_capacity != candidate.page_capacity ||
        expected_image.allocator_epoch != candidate.allocator_epoch ||
        expected_image.working_revision != candidate.working_revision ||
        expected_image.logical_hash != candidate.logical_hash ||
        expected_image.wire_hash != candidate.wire_hash) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::StaleCandidate,
                    out_report);
    }

    const size_t bounded = std::min(sample_count, kMaximumDiagnosticSamples);
    const size_t root_samples = std::min(bounded, expected_image.roots.size());
    const size_t page_samples =
        std::min(bounded, expected_image.pool_slots.size());
    const size_t root_start = expected_image.roots.empty() ? 0u :
        static_cast<size_t>(expected_image.logical_hash %
                            expected_image.roots.size());
    const size_t page_start = expected_image.pool_slots.empty() ? 0u :
        static_cast<size_t>(expected_image.wire_hash %
                            expected_image.pool_slots.size());

    for (size_t sample = 0u; sample < root_samples; ++sample) {
        const size_t index = (root_start + sample) % expected_image.roots.size();
        GpuPaintPersistentHierarchyRoot observed;
        if (!read_ssbo(candidate.root_ssbo,
                       index * sizeof(observed), sizeof(observed), &observed) ||
            !roots_equal(observed, expected_image.roots[index])) {
            release_set(runtime.candidate);
            release_unpublished_standby(runtime);
            runtime.candidate_valid = false;
            runtime.candidate_image_valid = false;
            runtime.candidate_image = GpuPaintPersistentHierarchyImage {};
            runtime.renderer_qualification = {};
            out_report = report;
            return fail(GpuPaintPersistentHierarchyRuntimeStatus::SampleReadbackFailed,
                        out_report, ::Slic3r::GUI::paint_compute::GetError());
        }
        ++report.sample_count;
    }
    for (size_t sample = 0u; sample < page_samples; ++sample) {
        const size_t index =
            (page_start + sample) % expected_image.pool_slots.size();
        GpuPaintSparsePoolSlot observed_slot;
        GpuPaintSparseChildBlock observed_block;
        if (!read_ssbo(candidate.pool_slot_ssbo,
                       index * sizeof(observed_slot), sizeof(observed_slot),
                       &observed_slot) ||
            !read_ssbo(candidate.child_block_ssbo,
                       index * sizeof(observed_block), sizeof(observed_block),
                       &observed_block) ||
            !slots_equal(observed_slot, expected_image.pool_slots[index]) ||
            !blocks_equal(observed_block,
                          expected_image.child_blocks[index])) {
            release_set(runtime.candidate);
            release_unpublished_standby(runtime);
            runtime.candidate_valid = false;
            runtime.candidate_image_valid = false;
            runtime.candidate_image = GpuPaintPersistentHierarchyImage {};
            runtime.renderer_qualification = {};
            out_report = report;
            return fail(GpuPaintPersistentHierarchyRuntimeStatus::SampleReadbackFailed,
                        out_report, ::Slic3r::GUI::paint_compute::GetError());
        }
        ++report.sample_count;
    }
    out_report = report;
    out_report.status = GpuPaintPersistentHierarchyRuntimeStatus::Success;
    return out_report.status;
}

GpuPaintPersistentHierarchyRuntimeStatus gpu_paint_persistent_hierarchy_promote_candidate(
    GpuPaintPersistentHierarchyRuntime& runtime,
    uint64_t expected_allocator_epoch,
    uint64_t expected_working_revision,
    uint64_t expected_logical_hash,
    GpuPaintPersistentHierarchyRuntimeReport& out_report)
{
    GpuPaintPersistentHierarchyRuntimeReport report;
    report.previous_committed_preserved = runtime.committed_valid;
    if (!runtime.owner_thread_bound ||
        runtime.owner_thread != std::this_thread::get_id()) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::WrongThread,
                    out_report);
    }
    if (!runtime.candidate_valid) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::NoCandidate,
                    out_report);
    }
    if (!runtime.candidate.publication_verified) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::CandidateNotVerified,
                    out_report);
    }
    const GpuPaintPersistentHierarchyRendererQualification& qualification =
        runtime.renderer_qualification;
    if (runtime.candidate.allocator_epoch != expected_allocator_epoch ||
        runtime.candidate.working_revision != expected_working_revision ||
        runtime.candidate.logical_hash != expected_logical_hash ||
        !qualification.valid ||
        qualification.allocator_epoch != expected_allocator_epoch ||
        qualification.commit_revision != expected_working_revision ||
        qualification.logical_hash != expected_logical_hash ||
        qualification.wire_hash != runtime.candidate.wire_hash) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyRuntimeStatus::StaleCandidate,
                    out_report);
    }

    std::swap(runtime.committed, runtime.candidate);
    std::swap(runtime.committed_image, runtime.candidate_image);
    std::swap(runtime.committed_image_valid, runtime.candidate_image_valid);
    runtime.committed_valid = true;
    runtime.candidate_valid = false;
    // The swapped-out set becomes the persistent staging slot for the next
    // stage. Guard it with a fence so the next stage only reuses it after the
    // driver finished every command that could reference the previous
    // renderer-visible image.
    if (runtime.candidate.publication_fence != nullptr)
        ::Slic3r::GUI::paint_compute::DeleteSync(runtime.candidate.publication_fence);
    runtime.candidate.publication_fence =
        ::Slic3r::GUI::paint_compute::FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0u);
    runtime.candidate.publication_dispatched = false;
    runtime.candidate.publication_verified = false;
    ++runtime.publication_serial;
    out_report = report;
    out_report.status = GpuPaintPersistentHierarchyRuntimeStatus::Success;
    return out_report.status;
}

GpuPaintPersistentHierarchyGlView gpu_paint_persistent_hierarchy_committed_view(
    const GpuPaintPersistentHierarchyRuntime& runtime)
{
    return make_view(runtime, runtime.committed,
                     runtime.committed_valid, true);
}

GpuPaintPersistentHierarchyGlView gpu_paint_persistent_hierarchy_candidate_view(
    const GpuPaintPersistentHierarchyRuntime& runtime)
{
    // Candidate preview is exposed only after the GPU header has been observed
    // Ready. This keeps the fragment renderer free of half-published residency;
    // the header remains available for defensive state/uniform checks.
    return make_view(runtime, runtime.candidate,
                     runtime.candidate_valid, true);
}

bool gpu_paint_persistent_hierarchy_set_renderer_qualification(
    GpuPaintPersistentHierarchyRuntime& runtime,
    uint64_t mesh_revision,
    uint64_t domain_revision,
    uint64_t commit_revision,
    uint64_t allocator_epoch,
    uint64_t logical_hash,
    uint64_t wire_hash)
{
    const GpuPaintPersistentHierarchyGlBufferSet& candidate = runtime.candidate;
    if (!runtime.candidate_valid || !candidate.publication_dispatched ||
        candidate.working_revision != commit_revision ||
        candidate.allocator_epoch != allocator_epoch ||
        candidate.logical_hash != logical_hash || candidate.wire_hash != wire_hash) {
        runtime.renderer_qualification = {};
        return false;
    }
    GpuPaintPersistentHierarchyRendererQualification qualification;
    qualification.valid = true;
    qualification.mesh_revision = mesh_revision;
    qualification.domain_revision = domain_revision;
    qualification.commit_revision = commit_revision;
    qualification.allocator_epoch = allocator_epoch;
    qualification.logical_hash = logical_hash;
    qualification.wire_hash = wire_hash;
    runtime.renderer_qualification = qualification;
    return true;
}

void gpu_paint_persistent_hierarchy_invalidate_renderer_qualification(
    GpuPaintPersistentHierarchyRuntime& runtime)
{
    runtime.renderer_qualification = {};
}

bool gpu_paint_persistent_hierarchy_discard_candidate(
    GpuPaintPersistentHierarchyRuntime& runtime)
{
    if (!bind_or_check_owner(runtime))
        return false;
    const bool discarded_renderer_qualified_candidate =
        runtime.candidate_valid &&
        set_matches_renderer_qualification(runtime, runtime.candidate);
    release_set(runtime.candidate);
    release_unpublished_standby(runtime);
    runtime.candidate_valid = false;
    runtime.candidate_image_valid = false;
    runtime.candidate_image = GpuPaintPersistentHierarchyImage {};
    if (discarded_renderer_qualified_candidate)
        runtime.renderer_qualification = {};
    return ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
}

void gpu_paint_persistent_hierarchy_abandon_context(
    GpuPaintPersistentHierarchyRuntime& runtime) noexcept
{
    const auto abandon_set = [](GpuPaintPersistentHierarchyGlBufferSet& set) {
        for (GLuint buffer : {set.header_ssbo, set.root_ssbo,
                set.child_block_ssbo, set.pool_slot_ssbo})
            if (buffer) gpu_paint_track_buffer_retirement(buffer);
        // Texture-buffer views and fences belong to the destroyed context;
        // merely forget their names. Calling any GL deletion entry point here
        // can target a replacement context that reused those names.
        set = GpuPaintPersistentHierarchyGlBufferSet {};
    };
    abandon_set(runtime.candidate);
    abandon_set(runtime.committed);
    runtime.committed_image = GpuPaintPersistentHierarchyImage {};
    runtime.candidate_image = GpuPaintPersistentHierarchyImage {};
    runtime = GpuPaintPersistentHierarchyRuntime {};
}

bool gpu_paint_persistent_hierarchy_release(
    GpuPaintPersistentHierarchyRuntime& runtime)
{
    if (runtime.owner_thread_bound &&
        runtime.owner_thread != std::this_thread::get_id())
        return false;
    if (!runtime.owner_thread_bound) {
        if (runtime.committed.header_ssbo != 0u ||
            runtime.candidate.header_ssbo != 0u)
            return false;
        runtime = GpuPaintPersistentHierarchyRuntime {};
        return true;
    }
    release_set(runtime.candidate);
    release_set(runtime.committed);
    runtime = GpuPaintPersistentHierarchyRuntime {};
    return ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
}

} // namespace Slic3r::GUI
