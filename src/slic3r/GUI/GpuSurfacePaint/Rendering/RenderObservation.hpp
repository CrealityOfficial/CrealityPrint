#ifndef slic3r_GUI_GpuPaintRenderObservation_hpp_
#define slic3r_GUI_GpuPaintRenderObservation_hpp_

#include <array>
#include <cstdint>
#include <type_traits>

namespace Slic3r::GUI {

enum class GpuPaintRenderConsumer : uint8_t { Scene, Painter };

enum class GpuPaintRenderPageRoute : uint8_t { None, Pending, Published };
enum class GpuPaintRenderOperation : uint8_t { Unavailable, FreshCompactIndexed, CheckedCacheRestore, CompletePageFallback };
enum class GpuPaintRenderCountSource : uint8_t { None, ArchivePageVisits, VerifiedPageWalk };

// Process-local diagnostics only: no Page, geometry, GL or request ownership.
struct GpuPaintRenderBinding {
    uint64_t canvas=0, context=0, project=0, object=0, volume=0;
    uint64_t geometry_id=0, geometry_owner=0, facets=0, vertices=0, instance_id=0;
    uint64_t annotation_id=0, live_annotation_timestamp=0, published_annotation_timestamp=0;
    std::array<uint64_t,16> page{};
    int instance=-1;
    GpuPaintRenderPageRoute page_route=GpuPaintRenderPageRoute::None;
    bool lease_current=false;
    GpuPaintRenderConsumer consumer=GpuPaintRenderConsumer::Scene;

    bool valid() const noexcept {
        return (consumer==GpuPaintRenderConsumer::Scene || consumer==GpuPaintRenderConsumer::Painter) &&
            canvas && context && project && object && volume && geometry_owner &&
            facets && vertices && instance_id && instance>=0 && annotation_id &&
            live_annotation_timestamp && lease_current && page_route!=GpuPaintRenderPageRoute::None &&
            page[4]==facets && page[15]!=0u;
    }
    bool same_value(const GpuPaintRenderBinding& b) const noexcept {
        return valid() && b.valid() && consumer==b.consumer && canvas==b.canvas && context==b.context &&
            project==b.project && object==b.object && volume==b.volume &&
            geometry_id==b.geometry_id && geometry_owner==b.geometry_owner && facets==b.facets &&
            vertices==b.vertices && instance==b.instance && instance_id==b.instance_id &&
            annotation_id==b.annotation_id && live_annotation_timestamp==b.live_annotation_timestamp &&
            published_annotation_timestamp==b.published_annotation_timestamp && page_route==b.page_route && page==b.page;
    }
};

// The original indexed color producer, distinct from this frame's operation.
struct GpuPaintRenderProducerCertificate {
    GpuPaintRenderBinding binding;
    uint64_t G=0, S=0, source_roots=0, uniform_roots=0, mixed_roots=0;
    uint64_t uploaded_label_bytes=0, uploaded_mixed_root_bytes=0, uploaded_group_bytes=0;
    uint64_t publication_serial=0, working_revision=0, logical_hash=0;
    uint64_t archive_owner=0, semantic_tree_owner=0;
    GpuPaintRenderCountSource count_source=GpuPaintRenderCountSource::None;
    bool available=false, coverage_verified=false, source_surface_depth=false;
    bool indexed_body_drawn=false, lookup_fault_free=false;
};

struct GpuPaintCachedColorCertificate {
    GpuPaintRenderProducerCertificate producer;
    uint64_t capture_count=0, signature=0, capture_context=0;
    uint64_t storage_fbo=0, storage_color_renderbuffer=0, storage_depth_renderbuffer=0;
    int width=0, height=0, samples=0;
    bool available=false;
};

struct GpuPaintRenderObservation {
    GpuPaintRenderProducerCertificate producer;
    GpuPaintCachedColorCertificate cache;
    GpuPaintRenderOperation operation=GpuPaintRenderOperation::Unavailable;
    bool complete_value=false, current_new_indexed_draw=false, producer_inherited=false;
    bool depth_restored=false;
};

static_assert(std::is_trivially_copyable_v<GpuPaintCachedColorCertificate>);
static_assert(std::is_trivially_copyable_v<GpuPaintRenderObservation>);
static_assert(sizeof(GpuPaintRenderBinding)<=256u);
static_assert(sizeof(GpuPaintRenderProducerCertificate)<=384u);
static_assert(sizeof(GpuPaintCachedColorCertificate)<=512u);
static_assert(sizeof(GpuPaintRenderObservation)<=1024u);

} // namespace Slic3r::GUI
#endif
