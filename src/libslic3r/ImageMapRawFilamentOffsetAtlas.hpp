// original author: sentientstardust

#ifndef slic3r_ImageMapRawFilamentOffsetAtlas_hpp_
#define slic3r_ImageMapRawFilamentOffsetAtlas_hpp_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Slic3r {

struct ImageMapRawFilament
{
    unsigned int slot { 0 };
    std::string  color;
    std::string  hex;
};

struct ImageMapRawExpectedLineWidth
{
    double min_mm { 0.0 };
    double max_mm { 0.0 };
    bool   warn_if_differs { false };
    bool   valid { false };
};

struct ImageMapRawTopSurfaceFilamentValue
{
    uint8_t      value { 0 };
    unsigned int slot { 0 };
};

struct ImageMapRawTopSurfaceLayer
{
    int depth { 0 };
    std::vector<uint16_t> filament_slots;
};

struct ImageMapRawFilamentOffsetAtlas
{
    uint32_t width { 0 };
    uint32_t height { 0 };
    uint32_t channels { 0 };
    std::vector<ImageMapRawFilament> filaments;
    std::vector<uint8_t> offsets;
    std::vector<ImageMapRawTopSurfaceFilamentValue> top_surface_filament_values;
    std::vector<ImageMapRawTopSurfaceLayer> top_surface_layers;
    std::vector<uint8_t> mask;
    std::string metadata_json;
    ImageMapRawExpectedLineWidth expected_line_width_mm;

    bool valid() const;
};

// The magic is encoded in the first 224 pixels. Check it before resizing or
// treating a PNG as an ordinary color image.
// Use this before scaling a wxImage, whose RGB buffer is stored separately
// from its alpha buffer.
bool image_map_raw_filament_offset_atlas_has_magic_rgb(const uint8_t *rgb,
                                                       size_t pixel_count);
bool image_map_raw_filament_offset_atlas_has_magic(const std::vector<uint8_t> &rgba,
                                                   uint32_t atlas_width,
                                                   uint32_t atlas_height);
bool decode_image_map_raw_filament_offset_atlas(const std::vector<uint8_t> &rgba,
                                                uint32_t atlas_width,
                                                uint32_t atlas_height,
                                                ImageMapRawFilamentOffsetAtlas &out,
                                                std::string *error = nullptr);

bool encode_image_map_raw_filament_offset_atlas(const ImageMapRawFilamentOffsetAtlas &atlas,
                                                std::vector<uint8_t> &rgba,
                                                uint32_t &atlas_width,
                                                uint32_t &atlas_height,
                                                std::string *error = nullptr);

bool image_map_raw_filament_is_standard_color(const std::string &color);

std::string image_map_raw_filament_channel_key(const ImageMapRawFilament &filament, size_t channel_idx);

std::vector<ImageMapRawFilament> image_map_raw_filaments_for_channels(const std::vector<ImageMapRawFilament> &filaments,
                                                                      uint32_t channels);

std::vector<ImageMapRawFilament> image_map_raw_filaments_from_metadata_json(const std::string &metadata_json);

std::vector<ImageMapRawFilament> image_map_raw_filaments_from_metadata_json(const std::string &metadata_json,
                                                                            uint32_t channels);

ImageMapRawExpectedLineWidth image_map_raw_expected_line_width_from_metadata_json(const std::string &metadata_json);

std::vector<std::string> image_map_raw_filament_channel_keys(const std::vector<ImageMapRawFilament> &filaments);

// Reorder decoded channels to the selected Texture Mapping zone's physical
// filament IDs. Returns false when a zone component has no encoded slot.
bool image_map_raw_filament_offset_align_channels(ImageMapRawFilamentOffsetAtlas &atlas,
                                                  const std::vector<unsigned int> &component_ids);

std::vector<uint8_t> image_map_raw_filament_offset_preview_rgba(const ImageMapRawFilamentOffsetAtlas &atlas);

} // namespace Slic3r

#endif
