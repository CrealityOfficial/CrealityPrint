#pragma once
#include "FillPageLayoutRegression.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PagedStoreResidency.hpp"

namespace fill_page_layout_regression {
inline void run_gl(GLuint work, GLuint publish)
{
    auto& memory = surface_paint_host_memory();
    const auto old_limit = memory.stats().limit_bytes;
    struct Restore { uint64_t limit; ~Restore() { surface_paint_host_memory().set_limit(limit); } } restore{old_limit};
    memory.set_limit(4ull << 30u);
    // Production residency uses one implicit-default source Page.
    const auto source = baseline(scattered_archive(1u));
    GLuint header = 0u;
    uint32_t words[24]{}; words[3] = 3u;
    glGenBuffers(1, &header); glBindBuffer(GL_SHADER_STORAGE_BUFFER, header);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(words), words, GL_STATIC_DRAW);
    {
        GpuPaintWorkingPageCache rejected;
        require(!rejected.create(source.archive, work, header) && rejected.buffer == 0u &&
            rejected.draw_reserve_blocks == 341u && rejected.cached_block_capacity == 192u,
            "scattered fixture must fail the real default cache before allocation");
    }
    auto previous_cache = std::make_shared<GpuPaintWorkingPageCache>();
    require(previous_cache->create(source.archive, work, header, 682u), "larger predecessor cache fixture");
    GpuPaintPagedStoreResidency previous;
    GpuPaintPagedStoreResidencyRequest request;
    request.page_baseline = source; request.revision = source.revision;
    request.root_count = 3u; request.default_state = SurfacePaintState(1u);
    request.publish_program = publish; request.working_program = work;
    request.budget_bytes = 1ull << 30u; request.reusable_page_cache = previous_cache;
    const auto ready = [](GpuPaintPagedStoreResidency& owner) {
        const auto deadline = GetTickCount64() + 10000u;
        while (owner.poll() == GpuPaintPagedStoreResidencyStatus::Pending && GetTickCount64() < deadline) Sleep(1);
        require(owner.status() == GpuPaintPagedStoreResidencyStatus::Ready, "Page residency completion");
    };
    require(previous.stage(request), "predecessor Page residency"); ready(previous);
    const auto result = produce(source);
    verify_states(source, result);
    auto target = source.revision; ++target.commit_revision; ++target.stroke_id;
    request.page_baseline = GpuPaintCanonicalPageBaseline::from_receipt(result.receipt, target);
    request.revision = target; request.reusable_page_cache.reset();
    request.external_resident_bytes = previous.resident_bytes();
    GpuPaintPagedStoreResidency next;
    require(next.stage(request), "Fill candidate must pass actual production paged residency creation");
    ready(next);
    const auto mixed_index = [](const GpuPaintWorkingPageArchive& archive) {
        for (uint32_t i = 0u; i < archive.roots.size(); ++i)
            if (archive.roots[i].facet == 0u) return i;
        throw std::runtime_error("mixed root missing");
    };
    const auto next_index = mixed_index(*result.receipt->archive());
    const auto previous_index = mixed_index(*source.archive);
    auto* cache = next.view().cow_parent_page_cache;
    require(cache && cache->cached_block_capacity == 192u && cache->prepare_draw(next_index,next_index+1u) == 1u,
        "repaired Fill must draw with the unchanged bounded cache");
    require(previous.status() == GpuPaintPagedStoreResidencyStatus::Ready &&
        previous.semantic_identity() == source.semantic_identity && previous_cache->prepare_draw(previous_index,previous_index+1u) == 1u,
        "Fill residency replaced predecessor before publication");
    {
        GpuPaintWorkingPageCache denied;
        SurfacePaintHostMemoryScope quota(1u);
        require(!denied.create(result.receipt->archive(), work, header) && quota.valid && quota.used_bytes == 0u,
            "cache private allocation rejection lost its boundary or leaked memory");
    }
    next.release(); previous.release(); previous_cache.reset();
    glDeleteBuffers(1, &header);
    require(glGetError() == GL_NO_ERROR, "Fill layout GL cleanup");
    std::cout << "Fill layout real cache rejection, residency, draw, retained predecessor and host denial passed\n";
}
}
