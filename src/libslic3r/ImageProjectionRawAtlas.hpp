#ifndef slic3r_ImageProjectionRawAtlas_hpp_
#define slic3r_ImageProjectionRawAtlas_hpp_

#include "ImageMapRawFilamentOffsetAtlas.hpp"
#include "ImageProjectionCore.hpp"
#include "TextureMappingOffset.hpp"

namespace Slic3r {

struct ImageProjectionRawAtlasResult {
    ImageProjectionStatus status { ImageProjectionStatus::InvalidParameters };
    RawAtlasInput atlas;
    size_t projected_triangle_count { 0 };

    bool succeeded() const { return status == ImageProjectionStatus::Success; }
};

// The source image remains a four-channel value raster. For box sidewalls,
// camera-facing triangles receive source-image UVs; no RGB solver runs here.
ImageProjectionRawAtlasResult project_raw_filament_offset_atlas_to_mesh(
    const ImageMapRawFilamentOffsetAtlas &source,
    const indexed_triangle_set &mesh,
    const ImageProjectionParameters &parameters,
    const ImageProjectionCancelFn &should_cancel = {});

// Keep the first face when an opposite-face projection is added. Both images
// occupy disjoint horizontal regions in the merged source raster.
std::optional<RawAtlasInput> merge_raw_atlas_projections(
    const RawAtlasInput &current, RawAtlasInput incoming);

TextureMappingRgbSampleResult sample_projected_raw_atlas(
    const RawAtlasInput &atlas,
    const indexed_triangle_set &mesh,
    size_t triangle_index,
    const Vec3f &mesh_local_point);

TextureMappingRgbSampleResult sample_projected_raw_atlas_barycentric(
    const RawAtlasInput &atlas,
    const indexed_triangle_set &mesh,
    size_t triangle_index,
    const Vec3d &weights);

// Compact, bounded payload stored as a private 3MF part. The 3MF volume
// metadata points to this part so both sides survive save and reopen.
bool encode_projected_raw_atlas(const RawAtlasInput &atlas, std::vector<uint8_t> &bytes);
bool decode_projected_raw_atlas(const std::vector<uint8_t> &bytes, RawAtlasInput &atlas);

} // namespace Slic3r

#endif
