// Implements capability capture, fixed pool creation, and the Phase 0 ownership
// lifecycle for the sparse surface-paint ABI. Pool creation is transactional:
// root links, child payload, and allocator metadata are either all published or
// all released. The legacy renderer remains authoritative; the allocator shader
// helper never publishes committed paint state.
#include "../Compute/ComputeBackend.hpp"
#include "SparseDomain.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <vector>

namespace Slic3r::GUI {

namespace {

uint32_t non_negative_u32(GLint value)
{
    return value > 0 ? static_cast<uint32_t>(value) : 0u;
}

void delete_owned_buffer(GLuint& buffer)
{
    if (buffer == 0u)
        return;
    ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &buffer);
    buffer = 0u;
}

bool create_ssbo(GLuint& buffer, const void* data, size_t bytes)
{
    if (bytes == 0u || bytes > static_cast<size_t>(std::numeric_limits<GLsizeiptr>::max()))
        return false;

    ::glGenBuffers(1, &buffer);
    if (buffer == 0u)
        return false;

    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    ::Slic3r::GUI::paint_compute::BufferData(
        GL_SHADER_STORAGE_BUFFER,
        static_cast<GLsizeiptr>(bytes),
        data,
        GL_DYNAMIC_DRAW);
    const GLenum error = ::Slic3r::GUI::paint_compute::GetError();
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
    if (error != GL_NO_ERROR) {
        delete_owned_buffer(buffer);
        return false;
    }
    return true;
}

void clear_owned_pool_buffers(GpuPaintSparseDomainResources& resources)
{
    // Payload and allocator metadata are deleted before the root links that can
    // make their handles reachable. Borrowed legacy buffers are never deleted.
    delete_owned_buffer(resources.child_block_pool_ssbo);
    delete_owned_buffer(resources.pool_metadata_ssbo);
    delete_owned_buffer(resources.root_link_ssbo);
    resources.pool_metadata_bytes = 0u;
    resources.child_block_capacity = 0u;
    resources.resident = false;
}

} // namespace

GpuPaintSparseGlCapabilities gpu_paint_sparse_capture_gl_capabilities()
{
    GpuPaintSparseGlCapabilities capabilities;
    GLint major = 0;
    GLint minor = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAJOR_VERSION, &major);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MINOR_VERSION, &minor);
    capabilities.gl_major = std::max(major, 0);
    capabilities.gl_minor = std::max(minor, 0);
#ifdef __APPLE__
    capabilities.metal_compute = paint_compute::available();
#endif
    capabilities.shader_storage_buffer = paint_compute::available();
    capabilities.compute_shader = paint_compute::available();

    if (!capabilities.shader_storage_buffer)
        return capabilities;

    GLint64 max_block_bytes = 0;
    GLint max_bindings = 0;
    GLint max_compute_blocks = 0;
    GLint offset_alignment = 0;
    ::Slic3r::GUI::paint_compute::GetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &max_block_bytes);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &max_bindings);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &max_compute_blocks);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &offset_alignment);
    capabilities.max_shader_storage_block_bytes = max_block_bytes > 0 ? static_cast<uint64_t>(max_block_bytes) : 0u;
    capabilities.max_shader_storage_buffer_bindings = non_negative_u32(max_bindings);
    capabilities.max_compute_shader_storage_blocks = non_negative_u32(max_compute_blocks);
    capabilities.shader_storage_buffer_offset_alignment = non_negative_u32(offset_alignment);
    return capabilities;
}

void gpu_paint_sparse_initialize_contract(
    GpuPaintSparseDomainResources& resources,
    uint64_t                       mesh_revision,
    uint64_t                       domain_revision,
    size_t                         root_count,
    size_t                         child_block_capacity,
    GLuint                         borrowed_root_state_buffer,
    GLuint                         borrowed_source_position_buffer,
    GLuint                         borrowed_source_facet_index_buffer,
    GLuint                         borrowed_source_facet_normal_ssbo,
    GLuint                         borrowed_facet_neighbor_ssbo)
{
    gpu_paint_sparse_release_resources(resources);
    const size_t capacity = child_block_capacity;
    resources.mesh_revision = mesh_revision;
    resources.domain_revision = domain_revision;
    resources.root_count = root_count;
    resources.admission_child_block_capacity = capacity;
    resources.capabilities = gpu_paint_sparse_capture_gl_capabilities();
    resources.admission = gpu_paint_sparse_evaluate_admission(
        resources.capabilities, root_count, capacity);
    resources.telemetry.root_bytes = resources.admission.root_table_bytes;
    resources.telemetry.child_pool_bytes = resources.admission.child_pool_bytes;
    resources.telemetry.metadata_bytes = resources.admission.pool_metadata_bytes;
    resources.telemetry.total_bytes = resources.admission.total_bytes;
    resources.borrowed_root_state_buffer = borrowed_root_state_buffer;
    resources.borrowed_source_position_buffer = borrowed_source_position_buffer;
    resources.borrowed_source_facet_index_buffer = borrowed_source_facet_index_buffer;
    resources.borrowed_source_facet_normal_ssbo = borrowed_source_facet_normal_ssbo;
    resources.borrowed_facet_neighbor_ssbo = borrowed_facet_neighbor_ssbo;
    resources.contract_initialized = true;

    if (!resources.admission.supported ||
        root_count > static_cast<size_t>(std::numeric_limits<uint32_t>::max()) ||
        capacity > static_cast<size_t>(std::numeric_limits<uint32_t>::max())) {
        if (root_count > static_cast<size_t>(std::numeric_limits<uint32_t>::max()))
            resources.admission.fallback_reason = GpuPaintSparseFallbackReason::RootTableSizeOverflow;
        else if (capacity > static_cast<size_t>(std::numeric_limits<uint32_t>::max()))
            resources.admission.fallback_reason = GpuPaintSparseFallbackReason::ChildPoolSizeOverflow;
        resources.admission.supported = false;
        return;
    }

    uint64_t slot_bytes = 0u;
    if (!gpu_paint_sparse_checked_bytes(capacity, sizeof(GpuPaintSparsePoolSlot), slot_bytes) ||
        slot_bytes > std::numeric_limits<uint64_t>::max() - sizeof(GpuPaintSparsePoolHeader)) {
        resources.admission.supported = false;
        resources.admission.fallback_reason = GpuPaintSparseFallbackReason::ChildPoolSizeOverflow;
        return;
    }
    const uint64_t metadata_bytes = sizeof(GpuPaintSparsePoolHeader) + slot_bytes;

    try {
        const std::vector<GpuPaintSparseRootLink> roots =
            gpu_paint_sparse_make_uniform_root_links(root_count);
        const std::vector<GpuPaintSparseChildBlock> blocks(capacity);
        std::vector<GpuPaintSparsePoolSlot> slots(capacity);
        const GpuPaintSparsePoolHeader header = gpu_paint_sparse_make_reset_pool_header(
            static_cast<uint32_t>(capacity));
        for (size_t idx = 0; idx < capacity; ++idx)
            gpu_paint_sparse_reset_pool_slot(
                static_cast<uint32_t>(idx), static_cast<uint32_t>(capacity), slots[idx]);

        if (!create_ssbo(resources.root_link_ssbo, roots.data(), roots.size() * sizeof(roots[0])) ||
            !create_ssbo(resources.child_block_pool_ssbo, blocks.data(), blocks.size() * sizeof(blocks[0]))) {
            clear_owned_pool_buffers(resources);
            resources.admission.supported = false;
            resources.admission.fallback_reason = GpuPaintSparseFallbackReason::PoolAllocationFailed;
            resources.telemetry.allocation_failure_count = 1u;
            return;
        }

        std::vector<uint8_t> metadata(static_cast<size_t>(metadata_bytes), 0u);
        std::memcpy(metadata.data(), &header, sizeof(header));
        std::memcpy(metadata.data() + sizeof(header), slots.data(), slots.size() * sizeof(slots[0]));
        if (!create_ssbo(resources.pool_metadata_ssbo, metadata.data(), metadata.size())) {
            clear_owned_pool_buffers(resources);
            resources.admission.supported = false;
            resources.admission.fallback_reason = GpuPaintSparseFallbackReason::PoolAllocationFailed;
            resources.telemetry.allocation_failure_count = 1u;
            return;
        }
        resources.child_block_capacity = capacity;
        resources.pool_metadata_bytes = metadata.size();
        resources.telemetry.capacity_pages = static_cast<uint32_t>(capacity);
        resources.telemetry.free_pages = resources.telemetry.capacity_pages;
        resources.resident = true;
    } catch (...) {
        clear_owned_pool_buffers(resources);
        resources.admission.supported = false;
        resources.admission.fallback_reason = GpuPaintSparseFallbackReason::PoolAllocationFailed;
        resources.telemetry.allocation_failure_count = 1u;
    }
}

void gpu_paint_sparse_release_resources(GpuPaintSparseDomainResources& resources)
{
    clear_owned_pool_buffers(resources);
    resources = GpuPaintSparseDomainResources {};
}

bool gpu_paint_sparse_dispatch_allocation(
    const GpuPaintSparseDomainResources& resources,
    GLuint                               compute_program,
    GLuint                               root_state_buffer,
    GLuint                               request_buffer,
    uint32_t                             request_count)
{
    if (!resources.resident || !resources.admission.supported || compute_program == 0u ||
        root_state_buffer == 0u || resources.root_link_ssbo == 0u ||
        resources.child_block_pool_ssbo == 0u || resources.pool_metadata_ssbo == 0u ||
        request_buffer == 0u || request_count == 0u)
        return false;

    ::Slic3r::GUI::paint_compute::UseProgram(compute_program);
    const GLint mode_location = ::Slic3r::GUI::paint_compute::GetUniformLocation(compute_program, "u_mode");
    if (mode_location >= 0)
        ::Slic3r::GUI::paint_compute::Uniform1ui(mode_location, static_cast<GLuint>(GpuPaintSparseAllocatorMode::Allocate));
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0u, resources.root_link_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1u, resources.child_block_pool_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2u, resources.pool_metadata_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 3u, root_state_buffer);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 4u, request_buffer);
    const GLint root_count_location = ::Slic3r::GUI::paint_compute::GetUniformLocation(compute_program, "u_root_count");
    if (root_count_location >= 0)
        ::Slic3r::GUI::paint_compute::Uniform1ui(root_count_location, static_cast<GLuint>(resources.root_count));
    const GLint request_count_location = ::Slic3r::GUI::paint_compute::GetUniformLocation(compute_program, "u_request_count");
    if (request_count_location >= 0)
        ::Slic3r::GUI::paint_compute::Uniform1ui(request_count_location, request_count);
    const GLuint groups = static_cast<GLuint>(
        (request_count + kGpuPaintSparseAllocationWorkgroupSize - 1u) /
        kGpuPaintSparseAllocationWorkgroupSize);
    ::Slic3r::GUI::paint_compute::DispatchCompute(groups, 1u, 1u);
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 3u, 0u);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2u, 0u);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1u, 0u);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0u, 0u);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 4u, 0u);
    ::Slic3r::GUI::paint_compute::UseProgram(0u);
    return ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
}

bool gpu_paint_sparse_reset_shadow_allocation(
    const GpuPaintSparseDomainView& view,
    GLuint compute_program)
{
    if (!view.resident || !view.admission_supported || compute_program == 0u ||
        view.root_link_ssbo == 0u || view.child_block_pool_ssbo == 0u ||
        view.pool_metadata_ssbo == 0u ||
        view.root_count == 0u ||
        view.root_count > std::numeric_limits<uint32_t>::max() ||
        view.child_block_capacity > std::numeric_limits<uint32_t>::max())
        return false;

    // Refuse to mutate the pool when an earlier GL command already left the
    // context in error. One bounded read avoids an unbounded error-drain loop;
    // the caller conservatively quarantines the allocation on any failure.
    if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR)
        return false;

    const auto finish_reset = []() {
        for (GLuint binding = 0u; binding < 5u; ++binding)
            ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, binding, 0u);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
        ::Slic3r::GUI::paint_compute::UseProgram(0u);
    };

    const GpuPaintSparseRootLink uniform_root = gpu_paint_sparse_make_uniform_root_link();
    const GLuint clear_value[4] = {
        uniform_root.tag,
        uniform_root.reserved,
        uniform_root.child.slot,
        uniform_root.child.generation
    };
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, view.root_link_ssbo);
    ::Slic3r::GUI::paint_compute::ClearBufferData(
        GL_SHADER_STORAGE_BUFFER, GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT, clear_value);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
    if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR)
        return false;

    ::Slic3r::GUI::paint_compute::UseProgram(compute_program);
    const GLint mode_location = ::Slic3r::GUI::paint_compute::GetUniformLocation(compute_program, "u_mode");
    const GLint root_count_location = ::Slic3r::GUI::paint_compute::GetUniformLocation(compute_program, "u_root_count");
    const GLint request_count_location = ::Slic3r::GUI::paint_compute::GetUniformLocation(compute_program, "u_request_count");
    if (mode_location < 0 || root_count_location < 0 || request_count_location < 0 ||
        ::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) {
        finish_reset();
        return false;
    }
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0u, view.root_link_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1u, view.child_block_pool_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2u, view.pool_metadata_ssbo);
    // Bindings 3 and 4 are active in the shared allocator program. Reset modes
    // do not access them dynamically, but every active SSBO still receives valid
    // backing storage so dispatch legality never relies on branch behavior.
    // Reset modes do not read root states; pool metadata is a valid uint-backed
    // dummy for the active binding and avoids requiring a borrowed state buffer.
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 3u, view.pool_metadata_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 4u, view.pool_metadata_ssbo);
    ::Slic3r::GUI::paint_compute::Uniform1ui(root_count_location, static_cast<GLuint>(view.root_count));
    ::Slic3r::GUI::paint_compute::Uniform1ui(request_count_location, static_cast<GLuint>(view.child_block_capacity));

    if (view.child_block_capacity > 0u) {
        GLint max_group_count = 0;
        ::Slic3r::GUI::paint_compute::GetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0u, &max_group_count);
        const uint64_t required_groups =
            (static_cast<uint64_t>(view.child_block_capacity) +
             kGpuPaintSparseAllocationWorkgroupSize - 1u) /
            kGpuPaintSparseAllocationWorkgroupSize;
        if (max_group_count <= 0 ||
            required_groups > static_cast<uint64_t>(max_group_count)) {
            finish_reset();
            return false;
        }
        ::Slic3r::GUI::paint_compute::Uniform1ui(mode_location, static_cast<GLuint>(GpuPaintSparseAllocatorMode::ResetSlots));
        ::Slic3r::GUI::paint_compute::DispatchCompute(static_cast<GLuint>(required_groups), 1u, 1u);
        ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) {
            // Do not publish a rebuilt header over slots whose reset dispatch
            // was rejected. The caller will persistently quarantine the owner.
            finish_reset();
            return false;
        }
    }
    ::Slic3r::GUI::paint_compute::Uniform1ui(mode_location, static_cast<GLuint>(GpuPaintSparseAllocatorMode::ResetHeader));
    ::Slic3r::GUI::paint_compute::DispatchCompute(1u, 1u, 1u);
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);

    finish_reset();
    return ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
}

} // namespace Slic3r::GUI
