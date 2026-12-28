#ifndef slic3r_SurfaceColorData_hpp_
#define slic3r_SurfaceColorData_hpp_

#include "ObjectID.hpp"
#include "Point.hpp"

#include <cereal/access.hpp>
#include <cereal/types/base_class.hpp>
#include <cereal/types/string.hpp>
#include <cereal/types/vector.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

struct indexed_triangle_set;

namespace Slic3r {

class ModelVolume;

// This enum is the only authority for selecting a surface color payload.  In
// particular, consumers must not infer a source from a non-empty container.
enum class SurfaceColorSourceKind : uint8_t {
    None = 0,
    RgbaFacets,
    ImageTexture,
    VertexColors,
    RawAtlas
};

// Packed colors in this module use the project format RRGGBBAA.
struct SurfaceColorFacetMapping
{
    int32_t triangle_idx        = -1;
    int32_t bitstream_start_idx = -1;
    int32_t color_start_idx     = -1;

    bool operator==(const SurfaceColorFacetMapping &rhs) const
    {
        return triangle_idx == rhs.triangle_idx &&
               bitstream_start_idx == rhs.bitstream_start_idx &&
               color_start_idx == rhs.color_start_idx;
    }
    bool operator!=(const SurfaceColorFacetMapping &rhs) const { return !(*this == rhs); }

    template<class Archive> void serialize(Archive &ar)
    {
        ar(triangle_idx, bitstream_start_idx, color_start_idx);
    }
};

// Adaptive per-facet RGBA data.  Each four-bit tree code stores the number of
// split sides in bits 0..1 and the special side in bits 2..3.  A zero code is
// a leaf and consumes one RRGGBBAA entry.
struct RgbaFacetsData
{
    std::vector<SurfaceColorFacetMapping> triangles_to_split;
    std::vector<bool>                     bitstream;
    std::vector<uint32_t>                 colors_rgba;
    std::string                           metadata_json;

    bool empty() const;
    bool valid() const;

    bool operator==(const RgbaFacetsData &rhs) const
    {
        return triangles_to_split == rhs.triangles_to_split &&
               bitstream == rhs.bitstream &&
               colors_rgba == rhs.colors_rgba &&
               metadata_json == rhs.metadata_json;
    }
    bool operator!=(const RgbaFacetsData &rhs) const { return !(*this == rhs); }

    template<class Archive> void serialize(Archive &ar)
    {
        ar(triangles_to_split, bitstream, colors_rgba, metadata_json);
    }
};

// One decoded leaf of an adaptive RGBA facet tree. Geometry remains in the
// source mesh's local coordinate system and rgba uses packed RRGGBBAA. The
// bounded preview API also uses this carrier for a collapsed internal node.
struct RgbaFacetLeafTriangle
{
    std::array<Vec3f, 3> vertices { Vec3f::Zero(), Vec3f::Zero(), Vec3f::Zero() };
    uint32_t             rgba = 0;
};

// Expands all mapped facet trees into renderable leaf triangles. Unmapped mesh
// triangles are omitted. The operation is atomic: on failure, output is left
// unchanged. Malformed streams, excessive tree depth, and invalid mapped mesh
// indices are rejected.
bool expand_rgba_facets_to_leaf_triangles(const RgbaFacetsData &data,
                                          const indexed_triangle_set &mesh,
                                          std::vector<RgbaFacetLeafTriangle> &output);

struct RgbaFacetPreviewLodOptions
{
    // Root facet nodes are depth zero. Nodes at this depth are retained, but
    // their descendants are folded into an area-weighted representative color.
    uint32_t max_subdivision_depth = 0;
    size_t   max_output_triangles  = 0;
};

// Produces a bounded preview without first materializing every leaf. If a tree
// exceeds max_subdivision_depth, or expanding it would exceed the global output
// budget, its descendants are fully parsed and folded into their parent. The
// representative is straight RRGGBBAA computed from area-weighted premultiplied
// RGB and alpha, preserving source-over averaging over a uniform background.
//
// Every mapped source facet requires at least one output triangle. Therefore a
// budget smaller than triangles_to_split.size() is rejected. The operation is
// atomic and otherwise guarantees output.size() <= max_output_triangles.
bool expand_rgba_facets_to_preview_triangles(const RgbaFacetsData &data,
                                             const indexed_triangle_set &mesh,
                                             const RgbaFacetPreviewLodOptions &options,
                                             std::vector<RgbaFacetLeafTriangle> &output);

// OrcaSlicer ImageMap compatibility codec used by the BBS 3MF triangle
// attribute `texture_mapping_color`. Decoding is atomic and rejects malformed
// hex, trees, ordering, sizes, and indices.
struct RgbaFacets3mfTriangleView
{
    int32_t          triangle_idx = -1;
    std::string_view encoded;
};

std::string encode_rgba_facets_3mf_triangle(const RgbaFacetsData &data, int32_t triangle_idx);
// Fast path for a caller that has already established data.valid().
std::string encode_validated_rgba_facets_3mf_triangle(const RgbaFacetsData &data, int32_t triangle_idx);
bool decode_rgba_facets_3mf_triangle(RgbaFacetsData &data, int32_t triangle_idx, std::string_view encoded);
bool decode_rgba_facets_3mf(const std::vector<RgbaFacets3mfTriangleView> &encoded_facets,
                            RgbaFacetsData &data);

enum class RgbaRasterAlphaMode : uint8_t {
    Straight = 0,
    Opaque
};

// Immutable-by-convention worker input and model payload: tightly packed,
// row-major RGBA8 pixels with the first row at the top of the image.
struct RgbaRaster
{
    uint32_t                  width      = 0;
    uint32_t                  height     = 0;
    RgbaRasterAlphaMode       alpha_mode = RgbaRasterAlphaMode::Straight;
    std::vector<uint8_t>      pixels_rgba;

    bool empty() const;
    bool valid() const;

    bool operator==(const RgbaRaster &rhs) const
    {
        return width == rhs.width && height == rhs.height &&
               alpha_mode == rhs.alpha_mode && pixels_rgba == rhs.pixels_rgba;
    }
    bool operator!=(const RgbaRaster &rhs) const { return !(*this == rhs); }

    template<class Archive> void serialize(Archive &ar)
    {
        ar(width, height, alpha_mode, pixels_rgba);
    }
};

struct SurfaceTriangleUv
{
    std::array<Vec2f, 3> uv { Vec2f::Zero(), Vec2f::Zero(), Vec2f::Zero() };
    uint8_t              valid = 0;

    bool finite() const;

    bool operator==(const SurfaceTriangleUv &rhs) const
    {
        return valid == rhs.valid && uv[0] == rhs.uv[0] && uv[1] == rhs.uv[1] && uv[2] == rhs.uv[2];
    }
    bool operator!=(const SurfaceTriangleUv &rhs) const { return !(*this == rhs); }

    template<class Archive> void serialize(Archive &ar)
    {
        ar(uv[0], uv[1], uv[2], valid);
    }
};

enum class SurfaceTextureAddressMode : uint8_t {
    Clamp = 0,
    Repeat
};

enum class SurfaceTextureFilterMode : uint8_t {
    Nearest = 0,
    Bilinear
};

enum class SurfaceUvOrigin : uint8_t {
    BottomLeft = 0,
    TopLeft
};

struct ImageTextureSamplingOptions
{
    SurfaceTextureAddressMode address_u = SurfaceTextureAddressMode::Clamp;
    SurfaceTextureAddressMode address_v = SurfaceTextureAddressMode::Clamp;
    SurfaceTextureFilterMode  filter    = SurfaceTextureFilterMode::Bilinear;
    SurfaceUvOrigin           uv_origin = SurfaceUvOrigin::BottomLeft;

    bool operator==(const ImageTextureSamplingOptions &rhs) const
    {
        return address_u == rhs.address_u && address_v == rhs.address_v &&
               filter == rhs.filter && uv_origin == rhs.uv_origin;
    }
    bool operator!=(const ImageTextureSamplingOptions &rhs) const { return !(*this == rhs); }

    template<class Archive> void serialize(Archive &ar)
    {
        ar(address_u, address_v, filter, uv_origin);
    }
};

struct ImageTextureData
{
    RgbaRaster                         image;
    std::vector<SurfaceTriangleUv>     triangle_uvs;
    ImageTextureSamplingOptions        sampling;
    int32_t                            uv_map_generator_version = 0;

    bool empty() const;
    bool valid() const;

    bool operator==(const ImageTextureData &rhs) const
    {
        return image == rhs.image && triangle_uvs == rhs.triangle_uvs &&
               sampling == rhs.sampling && uv_map_generator_version == rhs.uv_map_generator_version;
    }
    bool operator!=(const ImageTextureData &rhs) const { return !(*this == rhs); }

    template<class Archive> void serialize(Archive &ar)
    {
        ar(image, triangle_uvs, sampling, uv_map_generator_version);
    }
};

struct VertexColorData
{
    std::vector<uint32_t> colors_rgba;

    bool empty() const { return colors_rgba.empty(); }
    bool valid() const { return !colors_rgba.empty(); }

    bool operator==(const VertexColorData &rhs) const { return colors_rgba == rhs.colors_rgba; }
    bool operator!=(const VertexColorData &rhs) const { return !(*this == rhs); }

    template<class Archive> void serialize(Archive &ar) { ar(colors_rgba); }
};

// Raw Atlas remains a separate strong type: its bytes are filament-offset
// channels, not an RGBA image.  A derived preview is deliberately not stored
// here as a second color authority.
struct RawAtlasInput
{
    uint32_t                        width    = 0;
    uint32_t                        height   = 0;
    uint32_t                        channels = 0;
    std::vector<uint8_t>            bytes;
    // Empty means fully opaque; a zero mask leaves geometry unmodulated.
    std::vector<uint8_t>            mask;
    std::vector<std::string>        channel_semantics;
    std::vector<uint32_t>           top_surface_slots;
    std::vector<float>              top_surface_depths;
    std::vector<SurfaceTriangleUv>  triangle_uvs;
    std::string                     metadata_json;

    bool empty() const;
    bool valid() const;

    bool operator==(const RawAtlasInput &rhs) const
    {
        return width == rhs.width && height == rhs.height && channels == rhs.channels &&
               bytes == rhs.bytes && mask == rhs.mask && channel_semantics == rhs.channel_semantics &&
               top_surface_slots == rhs.top_surface_slots && top_surface_depths == rhs.top_surface_depths &&
               triangle_uvs == rhs.triangle_uvs && metadata_json == rhs.metadata_json;
    }
    bool operator!=(const RawAtlasInput &rhs) const { return !(*this == rhs); }

    template<class Archive> void serialize(Archive &ar)
    {
        ar(width, height, channels, bytes, channel_semantics, top_surface_slots,
           top_surface_depths, triangle_uvs, metadata_json, mask);
    }
};

enum class SurfaceColorValidationStatus : uint8_t {
    Valid = 0,
    NoActiveSource,
    InconsistentPayload,
    InvalidPayload,
    MeshMismatch
};

enum class SurfaceColorSampleStatus : uint8_t {
    Ok = 0,
    NoActiveSource,
    InvalidSource,
    UnsupportedSource,
    TriangleOutOfRange,
    InvalidSamplePoint,
    NoColorAtPoint
};

struct SurfaceColorSample
{
    SurfaceColorSampleStatus status = SurfaceColorSampleStatus::NoActiveSource;
    Vec3f                    rgb    = Vec3f::Zero();
    float                    alpha  = 0.f;

    bool has_color() const { return status == SurfaceColorSampleStatus::Ok; }
    explicit operator bool() const { return has_color(); }
};

class SurfaceColorData final : public ObjectWithTimestamp
{
public:
    SurfaceColorData() = default;

    SurfaceColorSourceKind source_kind() const { return m_source_kind; }
    bool has_active_source() const { return m_source_kind != SurfaceColorSourceKind::None; }

    // Accessors return a payload only when its kind is explicitly active.
    const RgbaFacetsData* rgba_facets() const;
    const ImageTextureData* image_texture() const;
    std::shared_ptr<const ImageTextureData> image_texture_shared() const;
    const VertexColorData* vertex_colors() const;
    const RawAtlasInput* raw_atlas() const;

    // Invalid replacement data is rejected without changing this object.
    bool replace_rgba_facets(RgbaFacetsData data, const indexed_triangle_set &mesh);
    bool replace_image_texture(ImageTextureData data, const indexed_triangle_set &mesh);
    bool replace_vertex_colors(VertexColorData data, const indexed_triangle_set &mesh);
    bool replace_raw_atlas(RawAtlasInput data, const indexed_triangle_set &mesh);
    void clear();

    bool payload_consistent() const;
    SurfaceColorValidationStatus validate_for_mesh(const indexed_triangle_set &mesh) const;
    bool equals(const SurfaceColorData &rhs) const;

    void assign(const SurfaceColorData &rhs);
    void assign(SurfaceColorData &&rhs);

private:
    explicit SurfaceColorData(int) : ObjectWithTimestamp(-1) {}
    SurfaceColorData(const SurfaceColorData &rhs) = default;
    SurfaceColorData(SurfaceColorData &&rhs) = default;
    SurfaceColorData& operator=(const SurfaceColorData &rhs) = default;
    SurfaceColorData& operator=(SurfaceColorData &&rhs) = default;

    void clear_payloads();

    SurfaceColorSourceKind m_source_kind = SurfaceColorSourceKind::None;
    RgbaFacetsData                         m_rgba_facets;
    // Model, Print and Undo snapshots share the immutable atlas payload. A
    // replacement always publishes a new object; consumers only receive const
    // access, so ordinary non-ImageMap paths never copy tens of MiB of pixels.
    std::shared_ptr<const ImageTextureData> m_image_texture;
    VertexColorData                        m_vertex_colors;
    RawAtlasInput          m_raw_atlas;

    friend class cereal::access;
    friend class ModelVolume;
    friend class SurfaceColorSourceResolver;
    friend class UndoRedo::StackImpl;

    // Keep the archive representation byte-compatible with the original
    // by-value ImageTextureData field. Runtime snapshots share the immutable
    // payload, while serialization remains independent of pointer identity.
    template<class Archive> void save(Archive &ar) const
    {
        if (m_image_texture) {
            ar(cereal::base_class<ObjectWithTimestamp>(this), m_source_kind,
               m_rgba_facets, *m_image_texture, m_vertex_colors, m_raw_atlas);
        } else {
            const ImageTextureData empty_image_texture;
            ar(cereal::base_class<ObjectWithTimestamp>(this), m_source_kind,
               m_rgba_facets, empty_image_texture, m_vertex_colors, m_raw_atlas);
        }
    }

    template<class Archive> void load(Archive &ar)
    {
        ImageTextureData image_texture;
        ar(cereal::base_class<ObjectWithTimestamp>(this), m_source_kind,
           m_rgba_facets, image_texture, m_vertex_colors, m_raw_atlas);
        m_image_texture = image_texture.empty() ? nullptr :
            std::make_shared<ImageTextureData>(std::move(image_texture));
    }
};

struct SurfaceColorSourceResolverImpl;

// Bind once and reuse while sampling sidewall geometry. RGBA facet streams are
// validated and compiled at construction. Point queries then descend only the
// geometrically selected tree branch while retaining the codec's descending
// child priority on subdivision boundaries.
class SurfaceColorSourceResolver
{
public:
    SurfaceColorSourceResolver(const SurfaceColorData &data, const indexed_triangle_set &mesh);

    SurfaceColorValidationStatus validation_status() const noexcept;
    bool valid() const noexcept { return validation_status() == SurfaceColorValidationStatus::Valid; }

    SurfaceColorSample sample_rgb(size_t triangle_idx,
                                  const Vec3f &mesh_local_point,
                                  size_t *rgba_nodes_visited = nullptr) const;
    // Known root-triangle weights avoid a lossy mesh-point round trip. All
    // components must be finite and within [-1e-4, 1 + 1e-4], and their sum
    // must differ from 1 by at most 1e-8. Accepted edge noise is clamped to
    // [0, 1] and normalized before sampling. Invalid input is rejected.
    SurfaceColorSample sample_rgb_barycentric(size_t triangle_idx,
                                              const Vec3d &barycentric_weights,
                                              size_t *rgba_nodes_visited = nullptr) const;
    size_t compiled_rgba_node_count() const noexcept;

private:
    std::shared_ptr<const SurfaceColorSourceResolverImpl> m_impl;
};

// A caller-owned cache for one immutable slicing phase. It deliberately has no
// process-global lifetime: PrintObject::make_perimeters creates one cache for
// its reverse layer prepass and releases it before normal wall generation.
class SurfaceColorSourceResolverCache final
{
public:
    SurfaceColorSourceResolverCache() = default;
    SurfaceColorSourceResolverCache(const SurfaceColorSourceResolverCache &) = delete;
    SurfaceColorSourceResolverCache &operator=(const SurfaceColorSourceResolverCache &) = delete;

    std::shared_ptr<const SurfaceColorSourceResolver> resolve(
        const SurfaceColorData &data,
        const indexed_triangle_set &mesh);
    size_t resolver_count() const noexcept { return m_entries.size(); }
    void clear() noexcept { m_entries.clear(); }

private:
    struct Entry {
        const SurfaceColorData *data = nullptr;
        const indexed_triangle_set *mesh = nullptr;
        ObjectBase::Timestamp timestamp = 0;
        std::shared_ptr<const SurfaceColorSourceResolver> resolver;
    };
    std::vector<Entry> m_entries;
};

} // namespace Slic3r

namespace cereal
{
template<class Archive>
struct specialize<Archive, Slic3r::SurfaceColorData,
                  cereal::specialization::member_load_save> {};
}

#endif // slic3r_SurfaceColorData_hpp_
